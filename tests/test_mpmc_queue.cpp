// Functional (mostly single-threaded) tests for flux::mpmc_queue. Concurrency
// stress tests live in test_mpmc_stress.cpp.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <flux/mpmc_queue.hpp>

#include "support/lifetime_tracker.hpp"
#include "support/mpmc_queue_access.hpp"

namespace {

using flux::mpmc_queue;
using flux::detail::mpmc_queue_access;

// ---------------------------------------------------------------------------
// Compile-time contract
// ---------------------------------------------------------------------------

struct throwing_move {
    throwing_move() = default;
    throwing_move(throwing_move&&) noexcept(false) {}
};

struct throwing_destructor {
    ~throwing_destructor() noexcept(false) {}
};

static_assert(flux::mpmc_element<int>);
static_assert(flux::mpmc_element<std::string>);
static_assert(flux::mpmc_element<std::unique_ptr<int>>);
static_assert(!flux::mpmc_element<throwing_move>);
static_assert(!flux::mpmc_element<throwing_destructor>);
static_assert(!flux::mpmc_element<const int>);
static_assert(!flux::mpmc_element<int&>);

static_assert(!std::is_copy_constructible_v<mpmc_queue<int>>);
static_assert(!std::is_move_constructible_v<mpmc_queue<int>>);
static_assert(alignof(mpmc_queue<int>) >= flux::cache_line_size);

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TEST(MpmcQueue, CapacityIsRoundedUpToPowerOfTwoWithMinimumTwo) {
    EXPECT_EQ(mpmc_queue<int>(1).capacity(), 2U);
    EXPECT_EQ(mpmc_queue<int>(2).capacity(), 2U);
    EXPECT_EQ(mpmc_queue<int>(3).capacity(), 4U);
    EXPECT_EQ(mpmc_queue<int>(64).capacity(), 64U);
    EXPECT_EQ(mpmc_queue<int>(1000).capacity(), 1024U);
}

TEST(MpmcQueue, ZeroCapacityThrows) {
    EXPECT_THROW(mpmc_queue<int>{std::size_t{0}}, std::invalid_argument);
}

TEST(MpmcQueue, ExcessiveCapacityThrows) {
    EXPECT_THROW(mpmc_queue<int>{mpmc_queue<int>::max_capacity + 1}, std::length_error);
    EXPECT_THROW(mpmc_queue<int>{std::numeric_limits<std::size_t>::max()}, std::length_error);
}

TEST(MpmcQueue, NewQueueIsEmpty) {
    mpmc_queue<int> q(8);
    EXPECT_EQ(q.size_approx(), 0U);
    EXPECT_TRUE(q.empty_approx());
    EXPECT_FALSE(q.try_pop().has_value());
}

// ---------------------------------------------------------------------------
// Basic semantics
// ---------------------------------------------------------------------------

TEST(MpmcQueue, PreservesFifoOrder) {
    mpmc_queue<int> q(16);
    for (int i = 0; i < 16; ++i) {
        ASSERT_TRUE(q.try_push(i));
    }
    for (int i = 0; i < 16; ++i) {
        const std::optional<int> v = q.try_pop();
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, i);
    }
    EXPECT_FALSE(q.try_pop().has_value());
}

TEST(MpmcQueue, PushFailsWhenFullAndSucceedsAfterPop) {
    mpmc_queue<int> q(4);
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(q.try_push(i));
    }
    EXPECT_FALSE(q.try_push(99));
    EXPECT_EQ(q.size_approx(), 4U);

    EXPECT_EQ(q.try_pop(), std::optional<int>(0));
    EXPECT_TRUE(q.try_push(4));
    EXPECT_FALSE(q.try_push(5));

    for (int expected = 1; expected <= 4; ++expected) {
        EXPECT_EQ(q.try_pop(), std::optional<int>(expected));
    }
}

TEST(MpmcQueue, FailedMovePushLeavesValueIntact) {
    mpmc_queue<std::unique_ptr<int>> q(2);
    ASSERT_TRUE(q.try_push(std::make_unique<int>(1)));
    ASSERT_TRUE(q.try_push(std::make_unique<int>(2)));

    auto value = std::make_unique<int>(3);
    EXPECT_FALSE(q.try_push(std::move(value)));
    // NOLINTNEXTLINE(bugprone-use-after-move): the contract is that a failed push does not move.
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 3);
}

TEST(MpmcQueue, TryPopIntoReferenceLeavesTargetOnEmpty) {
    mpmc_queue<int> q(2);
    int out = 42;
    EXPECT_FALSE(q.try_pop(out));
    EXPECT_EQ(out, 42);

    ASSERT_TRUE(q.try_push(7));
    EXPECT_TRUE(q.try_pop(out));
    EXPECT_EQ(out, 7);
}

TEST(MpmcQueue, ManyLapsOverSmallRing) {
    // Each slot is reused 10'000 times; the per-slot sequence must advance by
    // exactly one lap each time for full/empty detection to stay correct.
    mpmc_queue<std::uint64_t> q(4);
    std::uint64_t next_push = 0;
    std::uint64_t next_pop = 0;
    for (int round = 0; round < 10'000; ++round) {
        while (q.try_push(next_push)) {
            ++next_push;
        }
        ASSERT_EQ(next_push - next_pop, q.capacity());
        while (const std::optional<std::uint64_t> v = q.try_pop()) {
            ASSERT_EQ(*v, next_pop);
            ++next_pop;
        }
        ASSERT_EQ(next_push, next_pop);
    }
}

TEST(MpmcQueue, SupportsMoveOnlyTypes) {
    mpmc_queue<std::unique_ptr<int>> q(4);
    ASSERT_TRUE(q.try_push(std::make_unique<int>(10)));
    ASSERT_TRUE(q.try_emplace(new int(20)));

    std::optional<std::unique_ptr<int>> a = q.try_pop();
    std::optional<std::unique_ptr<int>> b = q.try_pop();
    ASSERT_TRUE(a && *a);
    ASSERT_TRUE(b && *b);
    EXPECT_EQ(**a, 10);
    EXPECT_EQ(**b, 20);
}

TEST(MpmcQueue, SupportsTypesWithThrowingCopy) {
    // std::string's copy constructor may throw (allocation); try_push(const&)
    // must still work by building the copy before claiming a slot.
    mpmc_queue<std::string> q(4);
    const std::string long_text(1000, 'x');
    ASSERT_TRUE(q.try_push(long_text));
    ASSERT_TRUE(q.try_emplace(std::size_t{5}, 'y'));
    q.push(std::string("moved"));

    EXPECT_EQ(q.try_pop(), std::optional<std::string>(long_text));
    EXPECT_EQ(q.try_pop(), std::optional<std::string>("yyyyy"));
    EXPECT_EQ(q.pop(), "moved");
}

struct may_throw_on_construction {
    explicit may_throw_on_construction(int v)
        : value(v) {
        if (v < 0) {
            throw std::runtime_error("negative");
        }
    }
    may_throw_on_construction(may_throw_on_construction&&) noexcept = default;
    int value;
};

TEST(MpmcQueue, ThrowingConstructorLeavesQueueConsistent) {
    mpmc_queue<may_throw_on_construction> q(2);
    EXPECT_THROW((void)q.try_emplace(-1), std::runtime_error);
    EXPECT_EQ(q.size_approx(), 0U);

    // No slot may have been claimed by the failed attempt: the full capacity
    // is still usable and FIFO order is intact.
    ASSERT_TRUE(q.try_emplace(1));
    ASSERT_TRUE(q.try_emplace(2));
    EXPECT_FALSE(q.try_emplace(3));
    EXPECT_EQ(q.pop().value, 1);
    EXPECT_EQ(q.pop().value, 2);
}

struct alignas(128) over_aligned {
    std::uint64_t payload = 0;
};

TEST(MpmcQueue, SupportsOverAlignedTypes) {
    mpmc_queue<over_aligned> q(4);
    for (std::uint64_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(q.try_push(over_aligned{i}));
    }
    for (std::size_t i = 0; i < q.capacity(); ++i) {
        EXPECT_EQ(mpmc_queue_access::slot_address(q, i) % alignof(over_aligned), 0U);
    }
    for (std::uint64_t i = 0; i < 4; ++i) {
        EXPECT_EQ(q.pop().payload, i);
    }
}

// ---------------------------------------------------------------------------
// Object lifetime
// ---------------------------------------------------------------------------

TEST(MpmcQueue, PoppedElementsAreDestroyedExactlyOnce) {
    flux::test::lifetime_counters counters;
    {
        mpmc_queue<flux::test::tracked> q(8);
        for (std::uint64_t i = 0; i < 8; ++i) {
            ASSERT_TRUE(q.try_emplace(counters, i));
        }
        for (std::uint64_t i = 0; i < 8; ++i) {
            const std::optional<flux::test::tracked> v = q.try_pop();
            ASSERT_TRUE(v.has_value());
            EXPECT_EQ(v->value(), i);
        }
        EXPECT_EQ(counters.alive(), 0);
    }
    EXPECT_EQ(counters.alive(), 0);
}

TEST(MpmcQueue, DestructorDestroysRemainingElements) {
    flux::test::lifetime_counters counters;
    {
        mpmc_queue<flux::test::tracked> q(8);
        for (std::uint64_t i = 0; i < 6; ++i) {
            ASSERT_TRUE(q.try_emplace(counters, i));
        }
        (void)q.try_pop();
        EXPECT_EQ(counters.alive(), 5);
    }
    EXPECT_EQ(counters.alive(), 0);
}

TEST(MpmcQueue, DestructorHandlesWrappedContents) {
    // Leave elements that straddle the end of the slot array.
    flux::test::lifetime_counters counters;
    {
        mpmc_queue<flux::test::tracked> q(4);
        for (std::uint64_t i = 0; i < 3; ++i) {
            ASSERT_TRUE(q.try_emplace(counters, i));
        }
        (void)q.try_pop();
        (void)q.try_pop();
        for (std::uint64_t i = 3; i < 6; ++i) {
            ASSERT_TRUE(q.try_emplace(counters, i));
        }
        EXPECT_EQ(counters.alive(), 4);
    }
    EXPECT_EQ(counters.alive(), 0);
}

// ---------------------------------------------------------------------------
// Position counter wrap-around (the 2^64 ABA horizon)
// ---------------------------------------------------------------------------

TEST(MpmcQueue, CorrectAcrossPositionCounterWrapAround) {
    mpmc_queue<std::uint64_t> q(4);
    constexpr std::size_t start = std::numeric_limits<std::size_t>::max() - 5;
    mpmc_queue_access::seed_positions(q, start);

    std::uint64_t next_push = 0;
    std::uint64_t next_pop = 0;
    for (int round = 0; round < 64; ++round) {
        while (q.try_push(next_push)) {
            ++next_push;
        }
        ASSERT_EQ(q.size_approx(), q.capacity()) << "round " << round;
        while (const std::optional<std::uint64_t> v = q.try_pop()) {
            ASSERT_EQ(*v, next_pop) << "round " << round;
            ++next_pop;
        }
        ASSERT_EQ(next_push, next_pop);
        ASSERT_TRUE(q.empty_approx());
    }
    // The counter really did wrap past zero.
    EXPECT_LT(mpmc_queue_access::enqueue_position(q), start);
}

// ---------------------------------------------------------------------------
// Memory layout (false-sharing prevention)
// ---------------------------------------------------------------------------

TEST(MpmcQueue, HotFieldsOccupyDistinctCacheLines) {
    const auto q = std::make_unique<mpmc_queue<int>>(16);
    const auto line = [](std::uintptr_t addr) {
        return addr / flux::cache_line_size;
    };

    const std::uintptr_t mask = mpmc_queue_access::mask_address(*q);
    const std::uintptr_t enq = mpmc_queue_access::enqueue_pos_address(*q);
    const std::uintptr_t deq = mpmc_queue_access::dequeue_pos_address(*q);

    EXPECT_EQ(enq % flux::cache_line_size, 0U);
    EXPECT_EQ(deq % flux::cache_line_size, 0U);
    EXPECT_NE(line(mask), line(enq));
    EXPECT_NE(line(mask), line(deq));
    EXPECT_NE(line(enq), line(deq));

    for (std::size_t i = 0; i < q->capacity(); ++i) {
        EXPECT_EQ(mpmc_queue_access::slot_address(*q, i) % flux::cache_line_size, 0U);
    }
    EXPECT_GE(mpmc_queue_access::slot_address(*q, 1) - mpmc_queue_access::slot_address(*q, 0),
              flux::cache_line_size);
}

// ---------------------------------------------------------------------------
// Smoke test across threads (exhaustive stress lives in test_mpmc_stress.cpp)
// ---------------------------------------------------------------------------

TEST(MpmcQueue, SingleProducerSingleConsumerHandOff) {
    constexpr std::uint64_t count = 100'000;
    mpmc_queue<std::uint64_t> q(64);

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < count; ++i) {
            q.push(i);
        }
    });

    std::vector<std::uint64_t> received;
    received.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i) {
        received.push_back(q.pop());
    }
    producer.join();

    for (std::uint64_t i = 0; i < count; ++i) {
        ASSERT_EQ(received[i], i);
    }
    EXPECT_TRUE(q.empty_approx());
}

TEST(MpmcQueue, BlockingPopTakesTicketAndIsServedByTryPush) {
    // A blocking pop() on an empty queue reserves the next position (ticket)
    // and waits on that slot. A later *non-blocking* try_push() must fill
    // exactly that slot and wake it - the two claim strategies interoperate.
    mpmc_queue<int> q(4);
    std::atomic<bool> started{false};
    int received = 0;
    std::thread consumer([&] {
        started.store(true, std::memory_order_release);
        received = q.pop();
    });
    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Wait until the consumer really holds the ticket (dequeue_pos advanced).
    while (mpmc_queue_access::dequeue_position(q) == 0) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(q.try_push(5));
    consumer.join();
    EXPECT_EQ(received, 5);
    EXPECT_TRUE(q.empty_approx());
}

TEST(MpmcQueue, BlockingPushWaitsForSpaceFreedByTryPop) {
    mpmc_queue<int> q(2);
    ASSERT_TRUE(q.try_push(1));
    ASSERT_TRUE(q.try_push(2));
    std::thread producer([&] { q.push(3); }); // full: takes a ticket and waits
    while (mpmc_queue_access::enqueue_position(q) != 3) {
        std::this_thread::yield();
    }
    EXPECT_EQ(q.try_pop(), std::optional<int>(1));
    producer.join();
    EXPECT_EQ(q.try_pop(), std::optional<int>(2));
    EXPECT_EQ(q.try_pop(), std::optional<int>(3));
    EXPECT_FALSE(q.try_pop().has_value());
}

} // namespace
