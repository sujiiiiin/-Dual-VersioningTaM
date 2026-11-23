// Dual-versioned STM, following cc-project.pdf section 1.3.2.
#include <tm.hpp>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace {
constexpr size_t slots = 1u << 16;
constexpr uintptr_t offset_mask = (uintptr_t(1) << 48) - 1;
struct Word {
    uint64_t epoch;
    uint32_t owner;
    bool multiple, written, readable;
};
static_assert(sizeof(Word) == 16, "Word metadata must remain compact");
struct Segment {
    size_t size, slot = 0;
    uint64_t creator;
    // Stripes protect only individual operations, never whole transactions.
    std::mutex locks[64];
    std::unique_ptr<Word[]> words;
    std::unique_ptr<unsigned char, decltype(&std::free)> copies[2]{
        {nullptr, &std::free}, {nullptr, &std::free}};
    Segment *prev = nullptr, *next = nullptr;
    Segment(size_t size, size_t align, uint64_t creator): size(size), creator(creator) {
        words.reset(new Word[size / align]());
        // Untouched zero-filled payload pages can be backed lazily by the OS.
        copies[0].reset(static_cast<unsigned char*>(std::calloc(size, 1)));
        copies[1].reset(static_cast<unsigned char*>(std::calloc(size, 1)));
        if (!copies[0] || !copies[1]) throw std::bad_alloc();
    }
};
struct Write { Segment* segment; size_t index; };
struct Transaction {
    uint64_t id = 0, epoch = 0;
    bool ro, committed = false;
    Transaction* next = nullptr;
    std::vector<Write> writes;
    std::vector<Segment*> allocated, freed;
    explicit Transaction(bool ro): ro(ro) {}
};
struct Region {
    const size_t size, align;
    // Only batch membership and the segment registry use this mutex. It is
    // never held across user code or ordinary reads/writes.
    std::mutex gate;
    std::condition_variable changed;
    uint64_t epoch = 1, next_id = 1;
    size_t running = 0, waiting = 0, next_slot = 2;
    Transaction* ended = nullptr;
    Segment* segments = nullptr;
    std::atomic<Segment*> table[slots]{};
    Region(size_t size, size_t align): size(size), align(align) {}
};
void* address(size_t slot) { return reinterpret_cast<void*>(uintptr_t(slot) << 48); }

// Called only under gate, with no transactions executing at the epoch boundary.
void remove_segment(Region* r, Segment* s) {
    r->table[s->slot].store(nullptr);
    if (s->prev) s->prev->next = s->next;
    else r->segments = s->next;
    if (s->next) s->next->prev = s->prev;
    delete s;
}
void finish_epoch(Region* r) {
    // Publish every successful write before reclaiming any segment.
    for (auto t = r->ended; t; t = t->next)
        if (t->committed)
            for (auto w: t->writes) {
                auto& word = w.segment->words[w.index];
                word.readable = !word.readable;
            }
    for (auto t = r->ended; t; t = t->next) {
        if (t->committed) {
            for (auto s: t->allocated) s->creator = 0;
        } else {
            for (auto s: t->allocated) remove_segment(r, s);
        }
    }
    while (r->ended) {
        auto t = r->ended;
        r->ended = t->next;
        if (t->committed)
            for (auto s: t->freed) remove_segment(r, s);
        delete t;
    }
}
bool leave(Region* r, Transaction* t, bool committed) {
    std::lock_guard<std::mutex> lock(r->gate);
    t->committed = committed;
    t->next = r->ended;
    r->ended = t;
    if (--r->running == 0) {
        finish_epoch(r);
        ++r->epoch;
        r->next_id = 1; // IDs need only be unique within a single epoch.
        r->running = r->waiting;
        r->waiting = 0;
        r->changed.notify_all();
    }
    return committed;
}
Segment* resolve(Region* r, Transaction* t, void const* pointer, size_t size, size_t& offset) {
    auto p = reinterpret_cast<uintptr_t>(pointer);
    offset = p & offset_mask;
    auto s = r->table[p >> 48].load();
    if (!s || offset > s->size || size > s->size - offset ||
        (s->creator && s->creator != t->id)) return nullptr;
    return s;
}
void refresh(Word& w, Transaction* t) {
    if (w.epoch != t->epoch) {
        w.epoch = t->epoch;
        w.owner = 0;
        w.multiple = w.written = false;
    }
}
// Free is a conflicting write to every word of the segment. This conservative
// rule prevents read/free and free/free cycles between committing RWs.
bool claim(Word& w, Transaction* t) {
    refresh(w, t);
    if (w.multiple || (w.owner && w.owner != t->id)) return false;
    w.owner = t->id;
    w.written = true;
    return true;
}
}

shared_t tm_create(size_t size, size_t align) noexcept {
    if (!align || (align & (align - 1)) || !size || size % align ||
        size > offset_mask || align > (uintptr_t(1) << 48)) return invalid_shared;
    try {
        std::unique_ptr<Region> r(new Region(size, align));
        std::unique_ptr<Segment> s(new Segment(size, align, 0));
        s->slot = 1;
        r->segments = s.get();
        r->table[1].store(s.release());
        return r.release();
    } catch (...) { return invalid_shared; }
}
void tm_destroy(shared_t shared) noexcept {
    auto r = static_cast<Region*>(shared);
    while (r->segments) remove_segment(r, r->segments);
    delete r;
}
void* tm_start(shared_t) noexcept { return address(1); }
size_t tm_size(shared_t shared) noexcept { return static_cast<Region*>(shared)->size; }
size_t tm_align(shared_t shared) noexcept { return static_cast<Region*>(shared)->align; }
tx_t tm_begin(shared_t shared, bool ro) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = new (std::nothrow) Transaction(ro);
    if (!t) return invalid_tx;
    std::unique_lock<std::mutex> lock(r->gate);
    if (r->running) {
        auto epoch = r->epoch;
        ++r->waiting;
        r->changed.wait(lock, [&] { return r->epoch != epoch; });
    } else r->running = 1;
    if (r->next_id > UINT32_MAX) {
        // Extremely large batches may exhaust the compact per-word owner ID.
        lock.unlock();
        leave(r, t, false);
        return invalid_tx;
    }
    t->id = r->next_id++;
    t->epoch = r->epoch;
    return reinterpret_cast<tx_t>(t);
}
bool tm_end(shared_t shared, tx_t tx) noexcept {
    return leave(static_cast<Region*>(shared), reinterpret_cast<Transaction*>(tx), true);
}
bool tm_read(shared_t shared, tx_t tx, void const* source, size_t size, void* target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    size_t offset;
    auto s = resolve(r, t, source, size, offset);
    if (!s) return leave(r, t, false);
    for (size_t n = 0; n < size; n += r->align) {
        auto i = (offset + n) / r->align;
        auto& w = s->words[i];
        // readable and its payload are immutable for the whole epoch.
        if (t->ro) {
            std::memcpy(static_cast<char*>(target) + n, s->copies[w.readable].get() + offset + n, r->align);
            continue;
        }
        bool conflict;
        {
            std::lock_guard<std::mutex> lock(s->locks[i % 64]);
            refresh(w, t);
            conflict = w.written && w.owner != t->id;
            if (!conflict) {
                if (!w.owner) w.owner = t->id;
                else if (w.owner != t->id) w.multiple = true;
                std::memcpy(static_cast<char*>(target) + n,
                    s->copies[w.written ? !w.readable : w.readable].get() + offset + n, r->align);
            }
        }
        if (conflict) return leave(r, t, false);
    }
    return true;
}
bool tm_write(shared_t shared, tx_t tx, void const* source, size_t size, void* target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    size_t offset;
    auto s = resolve(r, t, target, size, offset);
    if (!s) return leave(r, t, false);
    try {
        for (size_t n = 0; n < size; n += r->align) {
            auto i = (offset + n) / r->align;
            auto& w = s->words[i];
            bool conflict;
            {
                std::lock_guard<std::mutex> lock(s->locks[i % 64]);
                refresh(w, t);
                // A failed log allocation aborts; the claimed word stays
                // unavailable to other RW transactions until the epoch ends.
                bool first = !w.written;
                conflict = !claim(w, t);
                if (!conflict) {
                    if (first) t->writes.push_back({s, i});
                    std::memcpy(s->copies[!w.readable].get() + offset + n,
                        static_cast<char const*>(source) + n, r->align);
                }
            }
            if (conflict) return leave(r, t, false);
        }
    } catch (...) { return leave(r, t, false); }
    return true;
}
Alloc tm_alloc(shared_t shared, tx_t tx, size_t size, void** target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    if (!size || size > offset_mask || size % r->align) return Alloc::nomem;
    try {
        std::unique_ptr<Segment> s(new Segment(size, r->align, t->id));
        t->allocated.push_back(s.get());
        std::lock_guard<std::mutex> lock(r->gate);
        size_t slot = r->next_slot;
        for (size_t count = 0; count < slots - 2; ++count) {
            if (!r->table[slot].load()) break;
            slot = slot == slots - 1 ? 2 : slot + 1;
        }
        if (r->table[slot].load()) {
            t->allocated.pop_back();
            return Alloc::nomem;
        }
        r->next_slot = slot == slots - 1 ? 2 : slot + 1;
        s->slot = slot;
        s->next = r->segments;
        if (s->next) s->next->prev = s.get();
        r->segments = s.get();
        r->table[slot].store(s.release());
        *target = address(slot);
        return Alloc::success;
    } catch (...) { return Alloc::nomem; }
}
bool tm_free(shared_t shared, tx_t tx, void* target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    size_t offset;
    auto s = resolve(r, t, target, 0, offset);
    if (!s || offset || s->slot == 1) return leave(r, t, false);
    for (size_t i = 0; i < s->size / r->align; ++i) {
        bool conflict;
        {
            std::lock_guard<std::mutex> lock(s->locks[i % 64]);
            conflict = !claim(s->words[i], t);
        }
        if (conflict) return leave(r, t, false);
    }
    try { t->freed.push_back(s); }
    catch (...) { return leave(r, t, false); }
    return true;
}
