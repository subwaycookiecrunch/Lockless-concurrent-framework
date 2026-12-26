#include "lockless/stack.hpp"
#include "test_common.hpp"
#include <iostream>
#include <thread>
#include <vector>
#include <atomic>
#include <cstdint>

using namespace lockless;

void test_basic_operations() {
    std::cout << "Testing Basic Operations..." << std::endl;
    LockFreeStack<int> stack(100); 
    
    LOCKLESS_CHECK(stack.try_push(1));
    LOCKLESS_CHECK(stack.try_push(2));
    LOCKLESS_CHECK(stack.try_push(3));
    
    int val = 0;
    LOCKLESS_CHECK(stack.try_pop(val));
    LOCKLESS_CHECK(val == 3);
    LOCKLESS_CHECK(stack.try_pop(val));
    LOCKLESS_CHECK(val == 2);
    LOCKLESS_CHECK(stack.try_pop(val));
    LOCKLESS_CHECK(val == 1);
    
    LOCKLESS_CHECK(!stack.try_pop(val)); // Empty
    std::cout << "Passed." << std::endl;
}

void test_concurrent_push_pop() {
    std::cout << "Testing Concurrent Push/Pop..." << std::endl;
    constexpr int NUM_OPS = 100000;
    LockFreeStack<int> stack(NUM_OPS * 2 + 100); 
    std::atomic<int64_t> sum{0};
    
    auto push_worker = [&]() {
        for (int i = 0; i < NUM_OPS; ++i) {
            while(!stack.try_push(i)) { std::this_thread::yield(); }
        }
    };
    
    auto pop_worker = [&]() {
        int val;
        for (int i = 0; i < NUM_OPS; ++i) {
            while (!stack.try_pop(val)) { std::this_thread::yield(); }
            sum += val;
        }
    };
    
    std::thread t1(push_worker);
    std::thread t2(push_worker);
    std::thread t3(pop_worker);
    std::thread t4(pop_worker);
    
    t1.join();
    t2.join();
    t3.join();
    t4.join();
    
    int64_t expected = static_cast<int64_t>(NUM_OPS) * (NUM_OPS - 1);
    std::cout << "Sum: " << sum << " (Expected: " << expected << ")" << std::endl;
    LOCKLESS_CHECK(sum == expected);
    std::cout << "Passed." << std::endl;
}

int main() {
    std::cout << "=== LockFreeStack Tests (Array-Based) ===" << std::endl;
    
    LockFreeStack<int> stack(10);
    if (stack.is_lock_free()) {
        std::cout << "Stack is lock-free" << std::endl;
    } else {
        std::cout << "Stack is NOT lock-free" << std::endl;
    }
    
    test_basic_operations();
    test_concurrent_push_pop();
    
    std::cout << "All tests passed!" << std::endl;
    return 0;
}
