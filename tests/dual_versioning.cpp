// White-box scheduling only: wait until all workers have entered the Batcher's
// waiting queue, rather than relying on timing or sleeps to construct a batch.
#include "../template/tm.cpp"
#include <cassert>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <thread>

using Task = std::function<void(tx_t)>;
static void batch(shared_t shared, std::vector<Task> tasks, std::vector<bool> ro = {}) {
    auto r = static_cast<Region*>(shared);
    auto blocker = tm_begin(shared, true);
    // This helper specifically tests several transactions admitted together.
    // The relaxed admission policy is exercised separately below.
    {
        std::lock_guard<Spin> guard(r->gate);
        r->rw_ended = r->rw_committed = true;
    }
    std::vector<std::thread> threads;
    for (size_t i = 0; i < tasks.size(); ++i)
        threads.emplace_back([&, i] {
            auto tx = tm_begin(shared, !ro.empty() && ro[i]);
            assert(tx != invalid_tx);
            tasks[i](tx);
        });
    for (;;) {
        {
            std::lock_guard<Spin> lock(r->gate);
            if (r->waiting == tasks.size()) break;
        }
        std::this_thread::yield();
    }
    assert(tm_end(shared, blocker));
    for (auto& thread: threads) thread.join();
}
static uint64_t read_value(shared_t r, void* p) {
    auto t = tm_begin(r, true);
    uint64_t v = ~uint64_t(0);
    assert(tm_read(r, t, p, sizeof v, &v));
    assert(tm_end(r, t));
    return v;
}
int main() {
    auto r = tm_create(4 * sizeof(uint64_t), sizeof(uint64_t));
    assert(r && tm_size(r) == 32 && tm_align(r) == 8);
    auto p = tm_start(r);
    auto q = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p) + 8);
    assert(read_value(r, p) == 0);
    auto t = tm_begin(r, false);
    uint64_t value = 42, got = 0;
    assert(tm_write(r, t, &value, 8, p));
    assert(tm_read(r, t, p, 8, &got) && got == 42);
    value = 43;
    assert(tm_write(r, t, &value, 8, p));
    assert(tm_end(r, t) && read_value(r, p) == 43);

    // An RO continues to see the snapshot after an RW has already ended.
    std::atomic<bool> ended{false};
    batch(r, {
        [&](tx_t tx) {
            uint64_t v = 99;
            assert(tm_write(r, tx, &v, 8, p));
            assert(tm_end(r, tx));
            ended.store(true);
        },
        [&](tx_t tx) {
            while (!ended.load()) std::this_thread::yield();
            uint64_t v;
            assert(tm_read(r, tx, p, 8, &v) && v == 43);
            assert(tm_end(r, tx));
        }
    }, {false, true});
    assert(read_value(r, p) == 99);

    // Two concurrent RW readers prohibit either from subsequently writing.
    std::atomic<int> readers{0};
    Task shared_reader = [&](tx_t tx) {
        uint64_t v;
        assert(tm_read(r, tx, p, 8, &v));
        ++readers;
        while (readers.load() != 2) std::this_thread::yield();
        assert(!tm_write(r, tx, &v, 8, p)); // abort performs its own leave
    };
    batch(r, {shared_reader, shared_reader});
    assert(read_value(r, p) == 99);

    // A multiword operation can abort after its first word was written; neither
    // that write nor its allocation/free may leak into the next epoch.
    std::atomic<int> phase{0};
    void* allocated = nullptr;
    t = tm_begin(r, false);
    assert(tm_alloc(r, t, 16, &allocated) == Alloc::success);
    assert(tm_end(r, t));
    batch(r, {
        [&](tx_t tx) {
            uint64_t v;
            assert(tm_read(r, tx, q, 8, &v));
            phase.store(1);
            while (phase.load() != 2) std::this_thread::yield();
            assert(tm_end(r, tx));
        },
        [&](tx_t tx) {
            while (phase.load() != 1) std::this_thread::yield();
            void* temporary;
            assert(tm_alloc(r, tx, 24, &temporary) == Alloc::success);
            assert(tm_free(r, tx, allocated));
            uint64_t v[2] = {123, 456};
            assert(!tm_write(r, tx, v, sizeof v, p));
            phase.store(2);
        }
    });
    assert(read_value(r, p) == 99 && read_value(r, q) == 0);
    assert(read_value(r, allocated) == 0);

    // Conflicting writers, free/read conflicts, and disjoint writers.
    phase.store(0);
    batch(r, {
        [&](tx_t tx) {
            uint64_t v = 7;
            assert(tm_write(r, tx, &v, 8, p));
            phase.store(1);
            while (phase.load() != 2) std::this_thread::yield();
            assert(tm_end(r, tx));
        },
        [&](tx_t tx) {
            while (phase.load() != 1) std::this_thread::yield();
            uint64_t v;
            assert(!tm_read(r, tx, p, 8, &v));
            phase.store(2);
        }
    });
    phase.store(0);
    batch(r, {
        [&](tx_t tx) {
            uint64_t v;
            assert(tm_read(r, tx, allocated, 8, &v));
            phase.store(1);
            while (phase.load() != 2) std::this_thread::yield();
            assert(tm_end(r, tx));
        },
        [&](tx_t tx) {
            while (phase.load() != 1) std::this_thread::yield();
            assert(!tm_free(r, tx, allocated));
            phase.store(2);
        }
    });
    std::atomic<int> disjoint{0};
    auto rendezvous = [&] {
        ++disjoint;
        while (disjoint.load() != 2) std::this_thread::yield();
    };
    batch(r, {
        [&](tx_t tx) { uint64_t v = 11; assert(tm_write(r, tx, &v, 8, p)); rendezvous(); assert(tm_end(r, tx)); },
        [&](tx_t tx) { uint64_t v = 22; assert(tm_write(r, tx, &v, 8, q)); rendezvous(); assert(tm_end(r, tx)); }
    });
    assert(read_value(r, p) == 11 && read_value(r, q) == 22);
    t = tm_begin(r, false);
    assert(tm_free(r, t, allocated));
    assert(tm_end(r, t));

    // Many epochs, retries, slot reuse, and region-local bookkeeping.
    auto second = tm_create(8, 8);
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) workers.emplace_back([&] {
        for (int n = 0; n < 2000; ++n) {
            for (;;) {
                auto tx = tm_begin(second, false);
                uint64_t v;
                if (!tm_read(second, tx, tm_start(second), 8, &v)) continue;
                ++v;
                if (!tm_write(second, tx, &v, 8, tm_start(second))) continue;
                if (tm_end(second, tx)) break;
            }
        }
    });
    for (auto& w: workers) w.join();
    assert(read_value(second, tm_start(second)) == 8000);
    for (int i = 0; i < 66000; ++i) {
        auto tx = tm_begin(second, false);
        void* s;
        assert(tm_alloc(second, tx, 8, &s) == Alloc::success);
        assert(tm_free(second, tx, s));
        assert(tm_end(second, tx));
    }
    tm_destroy(second);
    tm_destroy(r);
    for (size_t alignment: {size_t(1), size_t(2), size_t(64), size_t(4096)}) {
        auto region = tm_create(alignment * 2, alignment);
        assert(region && reinterpret_cast<uintptr_t>(tm_start(region)) % alignment == 0);
        auto native_align = alignment < sizeof(void*) ? sizeof(void*) : alignment;
        std::unique_ptr<unsigned char, decltype(&std::free)> input(
            static_cast<unsigned char*>(std::aligned_alloc(native_align, native_align * 2)), &std::free);
        std::unique_ptr<unsigned char, decltype(&std::free)> output(
            static_cast<unsigned char*>(std::aligned_alloc(native_align, native_align * 2)), &std::free);
        assert(input && output);
        std::memset(input.get(), 0xAB, alignment * 2);
        auto tx = tm_begin(region, false);
        assert(tm_write(region, tx, input.get(), alignment * 2, tm_start(region)));
        assert(tm_end(region, tx));
        tx = tm_begin(region, true);
        assert(tm_read(region, tx, tm_start(region), alignment * 2, output.get()));
        assert(std::memcmp(output.get(), input.get(), alignment * 2) == 0 && tm_end(region, tx));
        tm_destroy(region);
    }
    {
    auto region = tm_create(8, 8);
    assert(region);
    auto* state = static_cast<Region*>(region);
    auto initial = tm_begin(region, true);
    std::atomic<bool> joined{false};
    std::thread reader([&] {
        assert(read_value(region, tm_start(region)) == 0);
        joined.store(true);
    });
    while (!joined.load()) std::this_thread::yield();
    reader.join(); // This reader finished while the initial transaction was still open.
    assert(tm_end(region, initial));

    auto active = tm_begin(region, false);
    auto existing_reader = tm_begin(region, true);
    uint64_t updated = 55, snapshot = 1;
    assert(tm_write(region, active, &updated, 8, tm_start(region)));
    assert(tm_end(region, active));
    std::thread later([&] { assert(read_value(region, tm_start(region)) == 55); });
    for (;;) {
        {
            std::lock_guard<Spin> guard(state->gate);
            if (state->waiting == 1) break;
        }
        std::this_thread::yield();
    }
    assert(tm_read(region, existing_reader, tm_start(region), 8, &snapshot) && snapshot == 0);
    assert(tm_end(region, existing_reader));
    later.join();
    tm_destroy(region);
    }
    {
    // An RW may join a running epoch until another RW has ended in it.
    auto region = tm_create(16, 8);
    auto* state = static_cast<Region*>(region);
    auto other = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(tm_start(region)) + 8);
    auto reader = tm_begin(region, true);
    auto first = tm_begin(region, false), second = tm_begin(region, false);
    assert(state->running == 3 && state->waiting == 0);
    uint64_t one = 1, two = 2, seen = 9;
    assert(tm_write(region, first, &one, 8, tm_start(region)));
    assert(tm_write(region, second, &two, 8, other));
    assert(tm_end(region, first) && tm_end(region, second));
    std::thread late([&] { assert(read_value(region, tm_start(region)) == 1); });
    for (;;) {
        {
            std::lock_guard<Spin> guard(state->gate);
            if (state->waiting == 1) break;
        }
        std::this_thread::yield();
    }
    assert(tm_read(region, reader, other, 8, &seen) && seen == 0);
    assert(tm_end(region, reader));
    late.join();
    assert(read_value(region, other) == 2);
    tm_destroy(region);
    }
    {
    auto region = tm_create(8, 8);
    assert(region);
    auto* state = static_cast<Region*>(region);
    state->epoch = max_epoch;
    auto tx = tm_begin(region, false);
    uint64_t updated = 55;
    assert(tm_write(region, tx, &updated, 8, tm_start(region)));
    assert(tm_end(region, tx));
    assert(state->epoch == 1);
    assert(read_value(region, tm_start(region)) == 55);
    assert(tm_end(region, tm_begin(region, false)));
    tm_destroy(region);
    }
    std::cout << "dual-versioning correctness tests passed\n";
}
