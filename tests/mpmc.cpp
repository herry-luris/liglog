// Tests for nlqueue/mpmc.hpp (VyukovMpmc).
//
// The queue is on the hot path of AsyncTransport but had no tests at all.
// Coverage:
//   - FIFO order, wraparound past the capacity
//   - try_emplace when full, try_pop when empty
//   - size()/isEmpty()/isFull() snapshots
//   - bulk push/pop, including oversized and under-filled requests
//   - pop_till_empty
//   - close() wakes a blocked consumer
//   - 4 producers / 3 consumers: nothing lost, nothing duplicated

#include "nlqueue/mpmc.hpp"
#include "test_help.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace {

using Queue = nlqueue::VyukovMpmc<std::uint64_t, 8, nlqueue::Strategy::Wait>;
using BigQueue = nlqueue::VyukovMpmc<std::uint64_t, 256, nlqueue::Strategy::Wait>;

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds{ms}); }

} // namespace

void test_fifo_order() {
    Queue queue{};
    for (std::uint64_t i = 0; i < 8; ++i) {
        ASSERT(queue.try_emplace(i));
    }
    for (std::uint64_t i = 0; i < 8; ++i) {
        auto value = queue.try_pop();
        ASSERT(value.has_value());
        ASSERT_EQUAL(*value, i);
    }
    ASSERT(!queue.try_pop().has_value());
}

void test_wraparound() {
    Queue queue{};
    for (std::uint64_t i = 0; i < 100; ++i) {
        ASSERT(queue.try_emplace(i));
        auto value = queue.try_pop();
        ASSERT(value.has_value());
        ASSERT_EQUAL(*value, i);
    }
    ASSERT(queue.isEmpty());
}

void test_try_push_full_and_try_pop_empty() {
    Queue queue{};
    ASSERT(!queue.try_pop().has_value());

    for (std::uint64_t i = 0; i < 8; ++i) {
        ASSERT(queue.try_emplace(i));
    }
    // One slot past capacity must be refused, not block.
    ASSERT(!queue.try_emplace(std::uint64_t{99}));
    ASSERT(queue.isFull());
    ASSERT_EQUAL(queue.size(), static_cast<std::intptr_t>(8));
}

void test_size_predicates() {
    Queue queue{};
    ASSERT(queue.isEmpty());
    ASSERT(!queue.isFull());
    ASSERT_EQUAL(queue.size(), static_cast<std::intptr_t>(0));

    for (std::uint64_t i = 0; i < 3; ++i) {
        queue.try_emplace(i);
    }
    ASSERT(!queue.isEmpty());
    ASSERT(!queue.isFull());
    ASSERT_EQUAL(queue.size(), static_cast<std::intptr_t>(3));
}

void test_bulk_push_and_pop() {
    Queue queue{};
    std::array<std::uint64_t, 4> input{10, 11, 12, 13};
    ASSERT(queue.try_push_bulk(std::span<std::uint64_t>{input}));
    ASSERT_EQUAL(queue.size(), static_cast<std::intptr_t>(4));

    const auto values = queue.try_pop_bulk(4);
    ASSERT_EQUAL(values.size(), std::size_t{4});
    ASSERT_EQUAL(values[0], std::uint64_t{10});
    ASSERT_EQUAL(values[3], std::uint64_t{13});
    ASSERT(queue.isEmpty());
}

void test_bulk_rejects_oversized_and_underfilled() {
    Queue queue{};
    // len >= capacity is refused.
    std::array<std::uint64_t, 8> too_many{};
    ASSERT(!queue.try_push_bulk(std::span<std::uint64_t>{too_many}));

    std::array<std::uint64_t, 2> two{1, 2};
    ASSERT(queue.try_push_bulk(std::span<std::uint64_t>{two}));

    // Asking for more than is available yields an empty result.
    ASSERT(queue.try_pop_bulk(4).empty());
    // len == 0 is rejected for both directions.
    ASSERT(!queue.try_push_bulk(std::span<std::uint64_t>{}));
    ASSERT(queue.try_pop_bulk(0).empty());

    ASSERT_EQUAL(queue.size(), static_cast<std::intptr_t>(2));
}

void test_pop_till_empty() {
    Queue queue{};
    for (std::uint64_t i = 0; i < 5; ++i) {
        queue.try_emplace(i);
    }
    const auto values = queue.try_pop_till_empty();
    ASSERT_EQUAL(values.size(), std::size_t{5});
    ASSERT_EQUAL(values.front(), std::uint64_t{0});
    ASSERT_EQUAL(values.back(), std::uint64_t{4});
    ASSERT(queue.isEmpty());
    ASSERT(queue.try_pop_till_empty().empty());
}

void test_close_wakes_blocked_consumer() {
    // Heap-allocate so a stuck consumer can be detached without touching a
    // destroyed queue; the test then still reports failure instead of hanging.
    auto queue = std::make_shared<Queue>();
    std::atomic<bool> returned{false};
    std::atomic<bool> had_value{true};

    std::thread consumer{[queue, &returned, &had_value] {
        auto value = queue->pop();
        had_value.store(value.has_value(), std::memory_order_relaxed);
        returned.store(true, std::memory_order_release);
    }};

    sleep_ms(20);
    queue->close();
    for (int i = 0; i < 200 && !returned.load(std::memory_order_acquire); ++i) {
        sleep_ms(5);
    }
    const bool finished = returned.load(std::memory_order_acquire);
    ASSERT(finished);
    if (finished) {
        consumer.join();
    } else {
        consumer.detach();
    }
    ASSERT(finished);
    ASSERT(!had_value.load(std::memory_order_relaxed));
}

void test_close_wakes_every_blocked_consumer() {
    // close() must release all waiters, not just one: a consumer that stays
    // asleep on a closed queue would hang shutdown.
    auto queue = std::make_shared<Queue>();
    constexpr int kConsumers = 3;
    std::atomic<int> returned{0};
    std::atomic<bool> any_value{false};

    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (int i = 0; i < kConsumers; ++i) {
        consumers.emplace_back([queue, &returned, &any_value] {
            auto value = queue->pop();
            if (value.has_value()) {
                any_value.store(true, std::memory_order_relaxed);
            }
            returned.fetch_add(1, std::memory_order_release);
        });
    }

    sleep_ms(20);
    queue->close();
    for (int i = 0; i < 400 && returned.load(std::memory_order_acquire) < kConsumers; ++i) {
        sleep_ms(5);
    }
    const int finished = returned.load(std::memory_order_acquire);
    ASSERT_EQUAL(finished, kConsumers);
    for (auto &consumer : consumers) {
        if (finished == kConsumers) {
            consumer.join();
        } else {
            consumer.detach();
        }
    }
    ASSERT(!any_value.load(std::memory_order_relaxed));
}

void test_multi_producer_multi_consumer_no_loss() {
    constexpr std::uint64_t kProducers = 4;
    constexpr std::uint64_t kPerProducer = 10'000;
    constexpr std::uint64_t kConsumers = 3;
    constexpr std::uint64_t kTotal = kProducers * kPerProducer;

    auto queue = std::make_shared<BigQueue>();
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<std::uint64_t> sum{0};

    std::vector<std::thread> threads;
    threads.reserve(kProducers + kConsumers);

    // Consumers poll with try_pop() so the test does not depend on wake-up
    // latency; close() (below) wakes every waiter, and a dedicated test
    // covers that path.
    for (std::uint64_t c = 0; c < kConsumers; ++c) {
        threads.emplace_back([queue, &consumed, &sum] {
            std::uint64_t local_sum = 0;
            while (consumed.load(std::memory_order_relaxed) < kTotal) {
                if (auto value = queue->try_pop()) {
                    local_sum += *value;
                    consumed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    std::this_thread::yield();
                }
            }
            sum.fetch_add(local_sum, std::memory_order_relaxed);
        });
    }
    for (std::uint64_t p = 0; p < kProducers; ++p) {
        threads.emplace_back([queue, p] {
            for (std::uint64_t i = 0; i < kPerProducer; ++i) {
                queue->push(p * kPerProducer + i);
            }
        });
    }

    for (auto &thread : threads) {
        thread.join();
    }

    ASSERT_EQUAL(consumed.load(std::memory_order_relaxed), kTotal);
    // Sum of 0..kTotal-1 must be preserved: nothing lost, nothing duplicated.
    ASSERT_EQUAL(sum.load(std::memory_order_relaxed), (kTotal - 1) * kTotal / 2);
    ASSERT(queue->isEmpty());
}

int main() {
    TEST(test_fifo_order);
    TEST(test_wraparound);
    TEST(test_try_push_full_and_try_pop_empty);
    TEST(test_size_predicates);
    TEST(test_bulk_push_and_pop);
    TEST(test_bulk_rejects_oversized_and_underfilled);
    TEST(test_pop_till_empty);
    TEST(test_close_wakes_blocked_consumer);
    TEST(test_close_wakes_every_blocked_consumer);
    TEST(test_multi_producer_multi_consumer_no_loss);
    return test::report();
}
