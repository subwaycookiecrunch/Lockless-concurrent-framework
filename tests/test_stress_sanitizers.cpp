#include "lockless/array_stack.hpp"
#include "lockless/epoch_reclaimer.hpp"
#include "lockless/hash_map.hpp"
#include "lockless/message_queue.hpp"
#include "lockless/order_book.hpp"
#include "lockless/performance_monitor.hpp"
#include "test_common.hpp"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace lockless;

namespace {

void test_array_stack_bounds_and_aba() {
    bool threw = false;
    try {
        ArrayLockFreeStack<int> zero_stack(0);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    LOCKLESS_CHECK(threw);

    // Small capacity under heavy multi-thread push/pop contention stresses ABA tagging.
    ArrayLockFreeStack<int> stack(4);
    constexpr int NUM_THREADS = 8;
    constexpr int ITERS = 25000;
    std::atomic<bool> start{false};
    std::atomic<int64_t> pushed{0};
    std::atomic<int64_t> popped{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < NUM_THREADS; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < ITERS; ++i) {
                if (stack.try_push(t * ITERS + i)) {
                    pushed.fetch_add(1, std::memory_order_relaxed);
                }
                int val = 0;
                if (stack.try_pop(val)) {
                    popped.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    int64_t remaining = 0;
    int leftover = 0;
    while (stack.try_pop(leftover)) {
        ++remaining;
    }
    LOCKLESS_CHECK(pushed.load() == popped.load() + remaining);
    std::cout << "ArrayLockFreeStack bounds & ABA stress passed." << std::endl;
}

struct TrackedPayload {
    std::atomic<int>* live_counter;
    uint64_t payload;

    TrackedPayload(std::atomic<int>* ctr, uint64_t v)
        : live_counter(ctr), payload(v) {
        live_counter->fetch_add(1, std::memory_order_relaxed);
    }

    ~TrackedPayload() {
        live_counter->fetch_sub(1, std::memory_order_relaxed);
    }
};

void test_epoch_reclaimer_registration_and_collect() {
    std::atomic<int> live_count{0};
    {
        EpochReclaimer reclaimer;
        constexpr int NUM_THREADS = 8;
        constexpr int ROUNDS = 400;
        std::atomic<bool> start{false};

        std::vector<std::thread> threads;
        for (int t = 0; t < NUM_THREADS; ++t) {
            threads.emplace_back([&, t]() {
                while (!start.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int r = 0; r < ROUNDS; ++r) {
                    int tid = reclaimer.register_thread();
                    if (tid >= 0) {
                        {
                            EpochGuard guard(reclaimer, tid);
                            auto* obj = new TrackedPayload(
                                &live_count,
                                static_cast<uint64_t>(t * ROUNDS + r));
                            LOCKLESS_CHECK(obj->payload ==
                                           static_cast<uint64_t>(t * ROUNDS + r));
                            reclaimer.retire(obj);
                        }
                        reclaimer.unregister_thread(tid);
                    }
                    if ((r & 15) == 0) {
                        reclaimer.collect();
                    }
                }
            });
        }

        start.store(true, std::memory_order_release);
        for (auto& th : threads) {
            th.join();
        }
    }
    LOCKLESS_CHECK(live_count.load() == 0);
    std::cout << "EpochReclaimer register/unregister/collect stress passed." << std::endl;
}

void test_hash_map_duplicate_key_contention() {
    constexpr int NUM_THREADS = 8;
    constexpr int NUM_KEYS = 64;
    LockFreeHashMap<int, int, 512> map;

    std::atomic<bool> start{false};
    std::vector<std::atomic<int>> key_insert_wins(NUM_KEYS);
    for (auto& a : key_insert_wins) {
        a.store(0, std::memory_order_relaxed);
    }
    std::atomic<int> total_wins{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < NUM_THREADS; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int round = 0; round < 50; ++round) {
                for (int k = 0; k < NUM_KEYS; ++k) {
                    if (map.insert(k, t * 1000 + k)) {
                        key_insert_wins[k].fetch_add(1, std::memory_order_relaxed);
                        total_wins.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    LOCKLESS_CHECK(total_wins.load() == NUM_KEYS);
    for (int k = 0; k < NUM_KEYS; ++k) {
        LOCKLESS_CHECK(key_insert_wins[k].load() == 1);
        int val = -1;
        LOCKLESS_CHECK(map.find(k, val));
        LOCKLESS_CHECK((val % 1000) == k);
    }
    std::cout << "LockFreeHashMap duplicate-key race stress passed." << std::endl;
}

void test_order_book_concurrent_clamped_sub() {
    OrderBook<4096> book;
    // Resting sell order of quantity 50 at price 100.
    LOCKLESS_CHECK(book.submit_order(Order(1, Side::SELL, 100, 50, 1)));
    LOCKLESS_CHECK(book.process_orders(1) == 1);
    LOCKLESS_CHECK(book.get_total_sell_quantity() == 50);

    // Flood with matching buy orders and process concurrently across threads.
    constexpr uint64_t NUM_BUYS = 1000;
    for (uint64_t i = 0; i < NUM_BUYS; ++i) {
        LOCKLESS_CHECK(book.submit_order(Order(100 + i, Side::BUY, 100, 100, 100 + i)));
    }

    constexpr int NUM_CONSUMERS = 4;
    std::atomic<bool> start{false};
    std::atomic<uint64_t> total_processed{0};
    std::vector<std::thread> consumers;
    for (int c = 0; c < NUM_CONSUMERS; ++c) {
        consumers.emplace_back([&]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            while (true) {
                uint64_t count = book.process_orders(16);
                if (count == 0) break;
                total_processed.fetch_add(count, std::memory_order_relaxed);
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : consumers) {
        th.join();
    }

    LOCKLESS_CHECK(total_processed.load() == NUM_BUYS);
    LOCKLESS_CHECK(book.get_matched_orders() == NUM_BUYS);
    LOCKLESS_CHECK(book.get_total_sell_quantity() == 0);

    // Symmetric check on buy side.
    LOCKLESS_CHECK(book.submit_order(Order(5000, Side::BUY, 90, 50, 5000)));
    LOCKLESS_CHECK(book.process_orders(1) == 1);
    for (uint64_t i = 0; i < 200; ++i) {
        LOCKLESS_CHECK(book.submit_order(Order(6000 + i, Side::SELL, 90, 100, 6000 + i)));
    }
    while (book.process_orders(16) > 0) {}
    LOCKLESS_CHECK(book.get_total_buy_quantity() == 0);
    std::cout << "OrderBook clamped subtraction stress passed." << std::endl;
}

void test_shared_memory_arena_safety() {
    SharedMemoryArena arena(256);

    bool threw_overflow = false;
    try {
        (void)arena.allocate(std::numeric_limits<size_t>::max());
    } catch (const std::runtime_error&) {
        threw_overflow = true;
    }
    LOCKLESS_CHECK(threw_overflow);

    void* p = arena.allocate(256);
    LOCKLESS_CHECK(p != nullptr);
    LOCKLESS_CHECK(arena.get_offset(p) == 0);

    bool threw_full = false;
    try {
        (void)arena.allocate(1);
    } catch (const std::runtime_error&) {
        threw_full = true;
    }
    LOCKLESS_CHECK(threw_full);

    int unrelated = 7;
    LOCKLESS_CHECK(arena.get_offset(&unrelated) == SIZE_MAX);
    LOCKLESS_CHECK(arena.get_offset(nullptr) == SIZE_MAX);

    // Sanity-check portable PerformanceMonitor timing + latency percentile stats.
    PerformanceMonitor mon;
    mon.start_profiling();
    std::vector<double> samples = {50.0, 10.0, 30.0, 20.0, 40.0};
    auto stats = compute_latency_stats(samples);
    mon.stop_profiling(samples.size());
    auto profile = mon.get_result();
    LOCKLESS_CHECK(profile.operations == 5);
    LOCKLESS_CHECK(profile.seconds >= 0.0);
    LOCKLESS_CHECK(stats.min_ns == 10.0);
    LOCKLESS_CHECK(stats.p50_ns == 30.0);
    LOCKLESS_CHECK(stats.max_ns == 50.0);

    std::cout << "SharedMemoryArena & PerformanceMonitor checks passed." << std::endl;
}

} // namespace

int main() {
    std::cout << "=== Stress & Sanitizer Regression Tests ===" << std::endl;
    test_array_stack_bounds_and_aba();
    test_epoch_reclaimer_registration_and_collect();
    test_hash_map_duplicate_key_contention();
    test_order_book_concurrent_clamped_sub();
    test_shared_memory_arena_safety();
    std::cout << "All stress & sanitizer tests passed!" << std::endl;
    return 0;
}
