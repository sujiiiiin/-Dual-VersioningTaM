// Dual-versioned STM (see docs/dual-versioning.md).
#include <tm.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace {
constexpr size_t slots = 1u << 16;
constexpr uintptr_t offset_mask = (uintptr_t(1) << 48) - 1;

// Per-word control: | epoch (40 bits) | owner (21 bits) | multiple | written | 0 |
// A word whose epoch differs from the transaction's is unclaimed.
using Word = std::atomic<uint64_t>;
constexpr uint64_t written_bit = 2, multiple_bit = 4;
constexpr unsigned owner_shift = 3, epoch_shift = 24;
constexpr uint64_t max_owner = (uint64_t{1} << (epoch_shift - owner_shift)) - 1;
constexpr uint64_t max_epoch = UINT64_MAX >> epoch_shift;

// Busy-wait politely; yield now and then in case the CPUs are oversubscribed.
inline void relax(unsigned& spins) noexcept {
    if (++spins < 2048) {
#if defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#endif
    } else {
        spins = 0;
        std::this_thread::yield();
    }
}

// Critical sections under the gate are a few instructions long (except the
// end-of-epoch work), so spinning beats sleeping in the kernel.
struct Spin {
    std::atomic<bool> held{false};
    void lock() noexcept {
        unsigned spins = 0;
        while (held.exchange(true, std::memory_order_acquire))
            while (held.load(std::memory_order_relaxed)) relax(spins);
    }
    void unlock() noexcept { held.store(false, std::memory_order_release); }
};

constexpr size_t line = 64;
// Read on every access; written only at epoch boundaries.
struct alignas(line) Segment {
    size_t size, slot = 0;
    uint64_t creator;
    std::unique_ptr<Word[]> words;
    // copies[0] holds the committed state, immutable during an epoch;
    // copies[1] holds the tentative writes, copied back at the epoch's end.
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
    // Protects batch membership and the segment registry. It is never held
    // across user code or ordinary reads/writes. The frequently written
    // control fields are kept off the cache lines read by every access.
    alignas(line) Spin gate;
    alignas(line) std::atomic<uint64_t> epoch{1};
    alignas(line) std::atomic<uint64_t> next_id{1};
    alignas(line) size_t running = 0, waiting = 0, next_slot = 2;
    // Admission into the running epoch closes once a read-write transaction
    // has committed (for read-only ones) or ended (for read-write ones).
    bool rw_ended = false, rw_committed = false;
    Transaction* ended = nullptr;
    Segment* segments = nullptr;
    alignas(line) std::atomic<Segment*> table[slots]{};
    Region(size_t size, size_t align): size(size), align(align) {}
};
void* address(size_t slot) { return reinterpret_cast<void*>(uintptr_t(slot) << 48); }

// Called only under gate, with no transactions executing at the epoch boundary.
void remove_segment(Region* r, Segment* s) {
    r->table[s->slot].store(nullptr, std::memory_order_relaxed);
    if (s->prev) s->prev->next = s->next;
    else r->segments = s->next;
    if (s->next) s->next->prev = s->prev;
    delete s;
}

uint64_t advance_epoch(Region& r) {
    auto epoch = r.epoch.load(std::memory_order_relaxed);
    if (epoch == max_epoch) {
        // No workers are active here. Discard every claim and restart.
        for (auto* s = r.segments; s; s = s->next)
            for (size_t i = 0; i < s->size / r.align; ++i)
                s->words[i].store(0, std::memory_order_relaxed);
        return 1;
    }
    return epoch + 1;
}

void finish_epoch(Region* r) {
    // Publish every successful write before reclaiming any segment. Each word
    // has at most one writer per epoch, so the order does not matter.
    const auto align = r->align;
    for (auto t = r->ended; t; t = t->next)
        if (t->committed)
            for (auto w: t->writes) {
                auto offset = w.index * align;
                std::memcpy(w.segment->copies[0].get() + offset, w.segment->copies[1].get() + offset, align);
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
    if (!committed) {
        // Nobody else can have touched a word this transaction wrote, so its
        // claim can be dropped: others need not conflict with a dead write.
        const auto unclaimed = t->epoch << epoch_shift;
        for (auto w: t->writes) w.segment->words[w.index].store(unclaimed, std::memory_order_relaxed);
    }
    r->gate.lock();
    t->committed = committed;
    if (!t->ro) {
        r->rw_ended = true;
        if (committed) r->rw_committed = true;
    }
    t->next = r->ended;
    r->ended = t;
    if (--r->running == 0) {
        finish_epoch(r);
        r->rw_ended = r->rw_committed = false;
        r->next_id.store(1, std::memory_order_relaxed); // Unique only per epoch.
        r->running = r->waiting;
        r->waiting = 0;
        // Releases the published state to the transactions spinning in tm_begin.
        r->epoch.store(advance_epoch(*r), std::memory_order_release);
    }
    r->gate.unlock();
    return committed;
}
Segment* resolve(Region* r, Transaction* t, void const* pointer, size_t size, size_t& offset) {
    auto p = reinterpret_cast<uintptr_t>(pointer);
    offset = p & offset_mask;
    auto s = r->table[p >> 48].load(std::memory_order_acquire);
    if (!s || offset > s->size || size > s->size - offset ||
        (s->creator && s->creator != t->id)) return nullptr;
    return s;
}
uint64_t current_claim(uint64_t state, Transaction const& t) {
    return (state >> epoch_shift) == t.epoch ? state : t.epoch << epoch_shift;
}
// Register an access before touching either payload. The read copy does not
// change within an epoch; only a word's unique owner can touch its write copy.
// Several RW transactions may read a word nobody wrote; once a word is read
// by more than one, or written by another, any further access conflicts.
bool access_word(Word& word, Transaction const& t, bool write, uint64_t& prior) {
    auto observed = word.load(std::memory_order_relaxed);
    for (;;) {
        prior = current_claim(observed, t);
        const auto owner = (prior >> owner_shift) & max_owner;
        if (write ? ((prior & multiple_bit) || (owner && owner != t.id))
                  : ((prior & written_bit) && owner != t.id))
            return false;
        auto next = prior;
        if (!owner) next |= t.id << owner_shift;
        else if (owner != t.id) next |= multiple_bit;
        if (write) next |= written_bit;
        if (next == observed || word.compare_exchange_weak(observed, next, std::memory_order_relaxed))
            return true;
    }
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
    r->gate.lock();
    if (!r->running) {
        r->running = 1;
        r->gate.unlock();
    } else if (!r->waiting && !(ro ? r->rw_committed : r->rw_ended)) {
        ++r->running;
        r->gate.unlock();
    } else {
        // Wait for the epoch to end; the last leaver admits all waiters.
        const auto epoch = r->epoch.load(std::memory_order_relaxed);
        ++r->waiting;
        r->gate.unlock();
        unsigned spins = 0;
        while (r->epoch.load(std::memory_order_acquire) == epoch) relax(spins);
    }
    // This transaction is counted as running, so the epoch cannot change now.
    t->epoch = r->epoch.load(std::memory_order_acquire);
    t->id = r->next_id.fetch_add(1, std::memory_order_relaxed);
    if (t->id > max_owner) {
        // Extremely large batches may exhaust the compact per-word owner ID.
        leave(r, t, false);
        return invalid_tx;
    }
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
    const auto align = r->align;
    auto* output = static_cast<unsigned char*>(target);
    if (t->ro) {
        // The committed copy is immutable for the whole epoch.
        if (size == sizeof(uint64_t)) std::memcpy(output, s->copies[0].get() + offset, sizeof(uint64_t));
        else std::memcpy(output, s->copies[0].get() + offset, size);
        return true;
    }
    for (size_t n = 0; n < size; n += align) {
        auto i = (offset + n) / align;
        uint64_t prior;
        if (!access_word(s->words[i], *t, false, prior)) return leave(r, t, false);
        std::memcpy(output + n, s->copies[(prior & written_bit) ? 1 : 0].get() + offset + n, align);
    }
    return true;
}
bool tm_write(shared_t shared, tx_t tx, void const* source, size_t size, void* target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    size_t offset;
    auto s = resolve(r, t, target, size, offset);
    if (!s || t->ro) return leave(r, t, false);
    const auto align = r->align;
    auto const* input = static_cast<unsigned char const*>(source);
    try {
        for (size_t n = 0; n < size; n += align) {
            auto i = (offset + n) / align;
            uint64_t prior;
            if (!access_word(s->words[i], *t, true, prior)) return leave(r, t, false);
            if (!(prior & written_bit)) t->writes.push_back({s, i});
            std::memcpy(s->copies[1].get() + offset + n, input + n, align);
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
        std::lock_guard<Spin> lock(r->gate);
        size_t slot = r->next_slot;
        for (size_t count = 0; count < slots - 2; ++count) {
            if (!r->table[slot].load(std::memory_order_relaxed)) break;
            slot = slot == slots - 1 ? 2 : slot + 1;
        }
        if (r->table[slot].load(std::memory_order_relaxed)) {
            t->allocated.pop_back();
            return Alloc::nomem;
        }
        r->next_slot = slot == slots - 1 ? 2 : slot + 1;
        s->slot = slot;
        s->next = r->segments;
        if (s->next) s->next->prev = s.get();
        r->segments = s.get();
        r->table[slot].store(s.release(), std::memory_order_release);
        *target = address(slot);
        return Alloc::success;
    } catch (...) { return Alloc::nomem; }
}
bool tm_free(shared_t shared, tx_t tx, void* target) noexcept {
    auto r = static_cast<Region*>(shared);
    auto t = reinterpret_cast<Transaction*>(tx);
    size_t offset;
    auto s = resolve(r, t, target, 0, offset);
    if (!s || offset || s->slot == 1 || t->ro) return leave(r, t, false);
    // Free is a conflicting write to every word of the segment. This
    // conservative rule prevents read/free and free/free cycles between RWs.
    for (size_t i = 0; i < s->size / r->align; ++i) {
        uint64_t prior;
        if (!access_word(s->words[i], *t, true, prior)) return leave(r, t, false);
    }
    try { t->freed.push_back(s); }
    catch (...) { return leave(r, t, false); }
    return true;
}
