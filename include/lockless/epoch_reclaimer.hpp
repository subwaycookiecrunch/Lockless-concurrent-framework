#pragma once

#include <atomic>
#include <vector>
#include <functional>
#include <thread>
#include <cstdint>
#include <array>
#include <mutex>

namespace lockless {

// Epoch-based memory reclamation
//
// The idea: instead of immediately freeing memory that other threads might
// still be reading, we defer the free until all threads have "moved past"
// the point where they could have had a reference to it.
//
// There are 3 epochs (0, 1, 2). When a thread enters a critical section
// it records the current global epoch. Objects are retired into retire lists
// tagged by epoch. When all active threads have advanced past an epoch,
// everything in that epoch's retire list can be safely freed.
//
// Based on the scheme described in:
//   K. Fraser, "Practical lock-freedom", PhD thesis, Cambridge, 2004

class EpochReclaimer {
    static constexpr size_t MAX_THREADS = 64;
    static constexpr size_t NUM_EPOCHS = 3;

    struct RetiredNode {
        void* ptr;
        std::function<void(void*)> deleter;
        uint64_t retire_epoch;
    };

    struct alignas(64) ThreadSlot {
        std::atomic<uint64_t> local_epoch{UINT64_MAX}; // UINT64_MAX = not active
        std::atomic<bool> in_use{false};
    };

    std::atomic<uint64_t> global_epoch_{0};
    std::array<ThreadSlot, MAX_THREADS> slots_{};

    // per-epoch retire lists, each protected by its own mutex
    struct EpochList {
        std::vector<RetiredNode> nodes;
        std::mutex mtx;
    };
    std::array<EpochList, NUM_EPOCHS> retire_lists_;

public:
    EpochReclaimer() = default;

    ~EpochReclaimer() {
        for (auto& el : retire_lists_) {
            std::lock_guard<std::mutex> lock(el.mtx);
            for (auto& node : el.nodes) {
                if (node.deleter) {
                    node.deleter(node.ptr);
                }
            }
        }
    }

    EpochReclaimer(const EpochReclaimer&) = delete;
    EpochReclaimer& operator=(const EpochReclaimer&) = delete;

    // each thread needs an ID, call this once at thread start
    // returns -1 if no slots left
    int register_thread() noexcept {
        for (size_t i = 0; i < MAX_THREADS; ++i) {
            bool expected = false;
            if (!slots_[i].in_use.load(std::memory_order_relaxed) &&
                slots_[i].in_use.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                slots_[i].local_epoch.store(UINT64_MAX, std::memory_order_release);
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void unregister_thread(int tid) noexcept {
        if (tid < 0 || tid >= static_cast<int>(MAX_THREADS)) return;
        slots_[tid].local_epoch.store(UINT64_MAX, std::memory_order_seq_cst);
        slots_[tid].in_use.store(false, std::memory_order_release);
    }

    // call this when entering a read-side critical section
    void enter_critical(int tid) noexcept {
        if (tid < 0 || tid >= static_cast<int>(MAX_THREADS)) return;
        while (true) {
            uint64_t epoch = global_epoch_.load(std::memory_order_acquire);
            slots_[tid].local_epoch.store(epoch, std::memory_order_seq_cst);
            if (global_epoch_.load(std::memory_order_seq_cst) == epoch) {
                return;
            }
        }
    }

    void leave_critical(int tid) noexcept {
        if (tid < 0 || tid >= static_cast<int>(MAX_THREADS)) return;
        slots_[tid].local_epoch.store(UINT64_MAX, std::memory_order_release);
    }

    // schedule ptr for deletion once it's safe
    template<typename T>
    void retire(T* ptr) {
        retire(static_cast<void*>(ptr), [](void* p) { delete static_cast<T*>(p); });
    }

    void retire(void* ptr, std::function<void(void*)> deleter) {
        uint64_t epoch = global_epoch_.load(std::memory_order_acquire);
        while (true) {
            size_t idx = epoch % NUM_EPOCHS;
            std::lock_guard<std::mutex> lock(retire_lists_[idx].mtx);
            uint64_t latest = global_epoch_.load(std::memory_order_acquire);
            if (latest == epoch) {
                retire_lists_[idx].nodes.push_back({ptr, std::move(deleter), epoch});
                break;
            }
            epoch = latest;
        }

        try_advance();
    }

    void collect() {
        try_advance();
    }

private:
    void try_advance() {
        uint64_t current = global_epoch_.load(std::memory_order_seq_cst);

        // check if all active threads have observed the current epoch
        for (size_t i = 0; i < MAX_THREADS; ++i) {
            if (!slots_[i].in_use.load(std::memory_order_acquire)) continue;

            uint64_t thread_epoch = slots_[i].local_epoch.load(std::memory_order_seq_cst);
            if (thread_epoch != UINT64_MAX && thread_epoch != current) {
                return; // someone's still in an old epoch
            }
        }

        // try to advance to next epoch via CAS (only one thread should advance)
        uint64_t new_epoch = current + 1;
        if (!global_epoch_.compare_exchange_strong(current, new_epoch,
                std::memory_order_seq_cst, std::memory_order_relaxed)) {
            return; // another thread beat us to it
        }

        // free everything at least NUM_EPOCHS old (guaranteed safe now)
        size_t old_idx = new_epoch % NUM_EPOCHS;
        std::vector<RetiredNode> to_free;

        {
            std::lock_guard<std::mutex> lock(retire_lists_[old_idx].mtx);
            std::vector<RetiredNode> remaining;
            for (auto& node : retire_lists_[old_idx].nodes) {
                if (new_epoch >= node.retire_epoch + NUM_EPOCHS) {
                    to_free.push_back(std::move(node));
                } else {
                    remaining.push_back(std::move(node));
                }
            }
            retire_lists_[old_idx].nodes.swap(remaining);
        }

        for (auto& node : to_free) {
            if (node.deleter) {
                node.deleter(node.ptr);
            }
        }
    }
};

// RAII guard for epoch critical sections
class EpochGuard {
    EpochReclaimer& reclaimer_;
    int tid_;

public:
    EpochGuard(EpochReclaimer& reclaimer, int tid) noexcept
        : reclaimer_(reclaimer), tid_(tid) {
        reclaimer_.enter_critical(tid_);
    }

    ~EpochGuard() {
        reclaimer_.leave_critical(tid_);
    }

    EpochGuard(const EpochGuard&) = delete;
    EpochGuard& operator=(const EpochGuard&) = delete;
};

} // namespace lockless
