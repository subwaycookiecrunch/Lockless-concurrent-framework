#pragma once

#include <atomic>
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <memory>
#include <thread>

namespace lockless {

template<typename K, typename V, size_t Size = 1024>
class LockFreeHashMap {
    static_assert(Size > 0, "LockFreeHashMap Size must be greater than 0");

    struct Node {
        K key;
        V value;
        std::atomic<bool> occupied;
        std::atomic<bool> ready;
        
        Node() : occupied(false), ready(false) {}
    };

    std::unique_ptr<Node[]> buckets_;

    template<typename KArg, typename VArg>
    bool insert_impl(KArg&& key, VArg&& value) {
        size_t hash = std::hash<K>{}(key);
        size_t idx = hash % Size;

        for (size_t i = 0; i < Size; ++i) {
            size_t current_idx = (idx + i) % Size;
            Node& node = buckets_[current_idx];

            if (!node.occupied.load(std::memory_order_acquire)) {
                bool expected = false;
                // Claim empty slot and commit key/value before publishing ready.
                if (node.occupied.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    node.key = std::forward<KArg>(key);
                    node.value = std::forward<VArg>(value);
                    node.ready.store(true, std::memory_order_release);
                    return true;
                }
            }

            // Another thread claimed this slot; wait until its key is published
            // before deciding whether it is a duplicate or a hash collision.
            while (!node.ready.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            if (node.key == key) {
                return false; // duplicate
            }
        }
        return false; // table full
    }

public:
    LockFreeHashMap() {
        buckets_ = std::make_unique<Node[]>(Size);
    }

    ~LockFreeHashMap() = default;

    LockFreeHashMap(const LockFreeHashMap&) = delete;
    LockFreeHashMap& operator=(const LockFreeHashMap&) = delete;

    bool insert(const K& key, const V& value) {
        return insert_impl(key, value);
    }

    bool insert(K&& key, V&& value) {
        return insert_impl(std::move(key), std::move(value));
    }

    bool find(const K& key, V& result) noexcept {
        size_t hash = std::hash<K>{}(key);
        size_t idx = hash % Size;

        for (size_t i = 0; i < Size; ++i) {
            size_t current_idx = (idx + i) % Size;
            Node& node = buckets_[current_idx];
            
            if (!node.occupied.load(std::memory_order_acquire)) {
                return false; // empty slot = end of probe chain
            }
            
            // slot claimed but data not written yet — spin til ready
            if (!node.ready.load(std::memory_order_acquire)) {
                while (!node.ready.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
            
            if (node.key == key) {
                result = node.value;
                return true;
            }
        }
        return false;
    }
};

} // namespace lockless
