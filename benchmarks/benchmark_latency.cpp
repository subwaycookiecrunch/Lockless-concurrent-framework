#include "lockless/array_stack.hpp"
#include "lockless/order_book.hpp"
#include "lockless/performance_monitor.hpp"
#include "lockless/ring_buffer.hpp"
#include "lockless/spsc_queue.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <stack>
#include <thread>
#include <vector>

using namespace lockless;

namespace {

void print_latency_row(const char* name, const LatencyStats& s) {
    std::cout << std::left << std::setw(32) << name
              << std::right << std::fixed << std::setprecision(1)
              << std::setw(10) << s.min_ns
              << std::setw(10) << s.p50_ns
              << std::setw(10) << s.p95_ns
              << std::setw(10) << s.p99_ns
              << std::setw(10) << s.p999_ns
              << std::setw(10) << s.max_ns
              << '\n';
}

template<typename Fn>
LatencyStats measure_amortized_ns(Fn&& fn, size_t samples = 4096, size_t batch = 64) {
    // Warm up caches and branch predictors
    for (size_t i = 0; i < 512; ++i) {
        fn(i);
    }

    std::vector<double> per_op_ns;
    per_op_ns.reserve(samples);

    for (size_t s = 0; s < samples; ++s) {
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t b = 0; b < batch; ++b) {
            fn(s * batch + b);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double total_ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count();
        per_op_ns.push_back(total_ns / static_cast<double>(batch));
    }

    return compute_latency_stats(per_op_ns);
}

LatencyStats measure_spsc_ping_pong_one_way_ns(size_t round_trips = 100000) {
    SPSCQueue<uint64_t, 1024> req;
    SPSCQueue<uint64_t, 1024> ack;

    std::thread responder([&]() {
        uint64_t val = 0;
        for (size_t i = 0; i < round_trips; ++i) {
            while (!req.try_pop(val)) {}
            while (!ack.try_push(val)) {}
        }
    });

    // Warmup
    constexpr size_t WARMUP = 2000;
    for (size_t i = 0; i < WARMUP; ++i) {
        while (!req.try_push(i)) {}
        uint64_t reply = 0;
        while (!ack.try_pop(reply)) {}
    }

    std::vector<double> one_way_ns;
    one_way_ns.reserve(round_trips - WARMUP);
    for (size_t i = WARMUP; i < round_trips; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!req.try_push(i)) {}
        uint64_t reply = 0;
        while (!ack.try_pop(reply)) {}
        const auto t1 = std::chrono::steady_clock::now();
        const double rtt_ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count();
        one_way_ns.push_back(rtt_ns * 0.5);
    }

    responder.join();
    return compute_latency_stats(one_way_ns);
}

double measure_mpmc_ring_throughput(int producers, int consumers, size_t ops_per_producer) {
    RingBuffer<uint64_t, 4096> rb;
    const size_t total_ops = static_cast<size_t>(producers) * ops_per_producer;
    std::atomic<bool> start{false};
    std::atomic<size_t> popped{0};
    std::atomic<uint64_t> sink{0};

    std::vector<std::thread> threads;
    for (int p = 0; p < producers; ++p) {
        threads.emplace_back([&, p]() {
            while (!start.load(std::memory_order_acquire)) {}
            for (size_t i = 0; i < ops_per_producer; ++i) {
                uint64_t v = static_cast<uint64_t>(p) * ops_per_producer + i;
                while (!rb.try_push(v)) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (int c = 0; c < consumers; ++c) {
        threads.emplace_back([&]() {
            uint64_t val = 0;
            uint64_t local_sum = 0;
            while (!start.load(std::memory_order_acquire)) {}
            while (popped.fetch_add(1, std::memory_order_relaxed) < total_ops) {
                while (!rb.try_pop(val)) {
                    std::this_thread::yield();
                }
                local_sum += val;
            }
            sink.fetch_add(local_sum, std::memory_order_relaxed);
        });
    }

    const auto t0 = std::chrono::steady_clock::now();
    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }
    const auto t1 = std::chrono::steady_clock::now();
    (void)sink.load();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(total_ops) / secs;
}

template<typename PushFn, typename PopFn>
double measure_stack_throughput(int num_threads, size_t ops_per_thread,
                                PushFn&& push_fn, PopFn&& pop_fn) {
    std::atomic<bool> start{false};
    std::atomic<uint64_t> sink{0};
    std::vector<std::thread> threads;

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            uint64_t local_sum = 0;
            while (!start.load(std::memory_order_acquire)) {}
            for (size_t i = 0; i < ops_per_thread; ++i) {
                push_fn(static_cast<uint64_t>(t) * ops_per_thread + i);
                uint64_t out = 0;
                if (pop_fn(out)) {
                    local_sum += out;
                }
            }
            sink.fetch_add(local_sum, std::memory_order_relaxed);
        });
    }

    const auto t0 = std::chrono::steady_clock::now();
    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }
    const auto t1 = std::chrono::steady_clock::now();
    (void)sink.load();

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(num_threads * ops_per_thread * 2) / secs;
}

} // namespace

int main() {
    std::cout << "=== Lockless Tail Latency & Throughput Benchmark ===\n\n";
    std::cout << std::left << std::setw(32) << "Workload (ns/op)"
              << std::right
              << std::setw(10) << "min"
              << std::setw(10) << "p50"
              << std::setw(10) << "p95"
              << std::setw(10) << "p99"
              << std::setw(10) << "p99.9"
              << std::setw(10) << "max"
              << '\n';
    std::cout << std::string(92, '-') << '\n';

    uint64_t accum = 0;

    SPSCQueue<uint64_t, 4096> spsc;
    auto spsc_stats = measure_amortized_ns([&](size_t i) {
        spsc.try_push(static_cast<uint64_t>(i));
        uint64_t v = 0;
        spsc.try_pop(v);
        accum ^= v;
    });
    print_latency_row("SPSCQueue push+pop (uncontend)", spsc_stats);

    RingBuffer<uint64_t, 4096> ring;
    auto ring_stats = measure_amortized_ns([&](size_t i) {
        ring.try_push(static_cast<uint64_t>(i));
        uint64_t v = 0;
        ring.try_pop(v);
        accum ^= v;
    });
    print_latency_row("RingBuffer push+pop (uncontend)", ring_stats);

    ArrayLockFreeStack<uint64_t> lstack(4096);
    auto stack_stats = measure_amortized_ns([&](size_t i) {
        lstack.try_push(static_cast<uint64_t>(i));
        uint64_t v = 0;
        lstack.try_pop(v);
        accum ^= v;
    });
    print_latency_row("ArrayLockFreeStack push+pop", stack_stats);

    OrderBook<4096> book;
    auto book_stats = measure_amortized_ns([&](size_t i) {
        const Side side = (i & 1) == 0 ? Side::BUY : Side::SELL;
        book.submit_order(Order(i, side, 10000 + (i % 16), 10, i));
        book.process_orders(1);
    });
    print_latency_row("OrderBook submit+process (1x)", book_stats);

    auto ping_pong_stats = measure_spsc_ping_pong_one_way_ns();
    print_latency_row("SPSC cross-thread 1-way RTT/2", ping_pong_stats);
    std::atomic<uint64_t> sink{accum};
    (void)sink.load(std::memory_order_relaxed);

    std::cout << "\n--- Contended Throughput ---\n";
    const double mpmc_ops = measure_mpmc_ring_throughput(4, 4, 250000);
    std::cout << std::fixed << std::setprecision(2)
              << "MPMC RingBuffer (4P/4C):        " << (mpmc_ops / 1e6) << " M ops/sec\n";

    ArrayLockFreeStack<uint64_t> contended_lf(8192);
    const double lf_ops = measure_stack_throughput(
        4, 250000,
        [&](uint64_t v) { contended_lf.try_push(v); },
        [&](uint64_t& v) { return contended_lf.try_pop(v); });

    std::stack<uint64_t> mtx_stack;
    std::mutex mtx;
    const double mtx_ops = measure_stack_throughput(
        4, 250000,
        [&](uint64_t v) {
            std::lock_guard<std::mutex> lock(mtx);
            mtx_stack.push(v);
        },
        [&](uint64_t& v) {
            std::lock_guard<std::mutex> lock(mtx);
            if (mtx_stack.empty()) return false;
            v = mtx_stack.top();
            mtx_stack.pop();
            return true;
        });

    std::cout << "ArrayLockFreeStack (4T R/W):    " << (lf_ops / 1e6) << " M ops/sec\n";
    std::cout << "std::mutex std::stack (4T R/W): " << (mtx_ops / 1e6) << " M ops/sec\n";
    std::cout << "Speedup vs std::mutex:          " << (lf_ops / mtx_ops) << "x\n";
    return 0;
}
