// Tests for flux::work_stealing_deque (Chase-Lev).

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <latch>
#include <optional>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <flux/backoff.hpp>
#include <flux/work_stealing_deque.hpp>

#include "support/stress_config.hpp"

namespace {

using flux::work_stealing_deque;
using flux::test::scaled;

struct not_trivially_copyable {
    not_trivially_copyable(const not_trivially_copyable&) {}
};

static_assert(flux::deque_element<int>);
static_assert(flux::deque_element<void*>);
static_assert(flux::deque_element<std::uint64_t>);
static_assert(!flux::deque_element<not_trivially_copyable>);

// ---------------------------------------------------------------------------
// Single-threaded semantics
// ---------------------------------------------------------------------------

TEST(WorkStealingDeque, EmptyDequeYieldsNothing) {
    work_stealing_deque<int> d;
    EXPECT_FALSE(d.pop().has_value());
    EXPECT_FALSE(d.steal().has_value());
    EXPECT_TRUE(d.empty_approx());
    // Popping an empty deque must leave it fully usable.
    d.push(1);
    EXPECT_EQ(d.pop(), std::optional<int>(1));
}

TEST(WorkStealingDeque, OwnerPopIsLifo) {
    work_stealing_deque<int> d;
    for (int i = 0; i < 10; ++i) {
        d.push(i);
    }
    for (int i = 9; i >= 0; --i) {
        EXPECT_EQ(d.pop(), std::optional<int>(i));
    }
    EXPECT_FALSE(d.pop().has_value());
}

TEST(WorkStealingDeque, StealIsFifo) {
    work_stealing_deque<int> d;
    for (int i = 0; i < 10; ++i) {
        d.push(i);
    }
    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(d.steal(), std::optional<int>(i));
    }
    EXPECT_FALSE(d.steal().has_value());
}

TEST(WorkStealingDeque, PopAndStealMeetInTheMiddle) {
    work_stealing_deque<int> d;
    for (int i = 0; i < 6; ++i) {
        d.push(i);
    }
    EXPECT_EQ(d.steal(), std::optional<int>(0));
    EXPECT_EQ(d.pop(), std::optional<int>(5));
    EXPECT_EQ(d.steal(), std::optional<int>(1));
    EXPECT_EQ(d.pop(), std::optional<int>(4));
    EXPECT_EQ(d.size_approx(), 2U);
    EXPECT_EQ(d.pop(), std::optional<int>(3));
    EXPECT_EQ(d.steal(), std::optional<int>(2));
    EXPECT_FALSE(d.pop().has_value());
    EXPECT_FALSE(d.steal().has_value());
}

TEST(WorkStealingDeque, InitialCapacityIsRoundedUp) {
    EXPECT_EQ(work_stealing_deque<int>(0).capacity(), 1U);
    EXPECT_EQ(work_stealing_deque<int>(1).capacity(), 1U);
    EXPECT_EQ(work_stealing_deque<int>(5).capacity(), 8U);
}

TEST(WorkStealingDeque, GrowsAndPreservesContents) {
    work_stealing_deque<std::uint64_t> d(2);
    constexpr std::uint64_t count = 10'000;
    for (std::uint64_t i = 0; i < count; ++i) {
        d.push(i);
    }
    EXPECT_GE(d.capacity(), count);
    EXPECT_EQ(d.size_approx(), count);
    for (std::uint64_t i = 0; i < count / 2; ++i) {
        EXPECT_EQ(d.steal(), std::optional<std::uint64_t>(i));
    }
    for (std::uint64_t i = count; i > count / 2; --i) {
        EXPECT_EQ(d.pop(), std::optional<std::uint64_t>(i - 1));
    }
    EXPECT_TRUE(d.empty_approx());
}

TEST(WorkStealingDeque, GrowsCorrectlyWhenContentsWrapAround) {
    // Advance top/bottom so the live range straddles the end of the ring at
    // the moment it grows.
    work_stealing_deque<int> d(4);
    for (int round = 0; round < 3; ++round) {
        d.push(round);
        EXPECT_EQ(d.steal(), std::optional<int>(round));
    }
    for (int i = 0; i < 9; ++i) {
        d.push(100 + i);
    }
    for (int i = 0; i < 9; ++i) {
        EXPECT_EQ(d.steal(), std::optional<int>(100 + i));
    }
}

// ---------------------------------------------------------------------------
// Concurrency
// ---------------------------------------------------------------------------

/// The owner pushes `total` unique items in bursts and pops some of them back
/// while `thieves` threads steal continuously. Every item must be taken
/// exactly once, by either the owner or a thief.
void run_owner_vs_thieves(std::size_t thieves, std::size_t total, std::size_t initial_capacity,
                          std::size_t burst) {
    work_stealing_deque<std::uint64_t> d(initial_capacity);
    std::vector<std::atomic<std::uint8_t>> seen(total);
    std::atomic<bool> owner_done{false};
    std::atomic<std::size_t> stolen{0};
    std::latch start(static_cast<std::ptrdiff_t>(thieves + 1));

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < thieves; ++t) {
        threads.emplace_back([&] {
            std::size_t local = 0;
            start.arrive_and_wait();
            flux::backoff bo;
            for (;;) {
                if (const std::optional<std::uint64_t> v = d.steal()) {
                    seen[*v].fetch_add(1, std::memory_order_relaxed);
                    ++local;
                    bo.reset();
                } else if (owner_done.load(std::memory_order_acquire) && d.empty_approx()) {
                    break;
                } else {
                    bo.snooze();
                }
            }
            stolen.fetch_add(local, std::memory_order_relaxed);
        });
    }

    std::size_t popped = 0;
    start.arrive_and_wait();
    std::uint64_t next = 0;
    while (next < total) {
        for (std::size_t i = 0; i < burst && next < total; ++i) {
            d.push(next++);
        }
        // Take back roughly half of each burst to race the thieves for the
        // bottom element (including the contended last-element case).
        for (std::size_t i = 0; i < burst / 2; ++i) {
            if (const std::optional<std::uint64_t> v = d.pop()) {
                seen[*v].fetch_add(1, std::memory_order_relaxed);
                ++popped;
            }
        }
    }
    while (const std::optional<std::uint64_t> v = d.pop()) {
        seen[*v].fetch_add(1, std::memory_order_relaxed);
        ++popped;
    }
    owner_done.store(true, std::memory_order_release);
    for (std::thread& t : threads) {
        t.join();
    }

    EXPECT_EQ(popped + stolen.load(), total);
    std::size_t wrong = 0;
    for (const std::atomic<std::uint8_t>& s : seen) {
        wrong += s.load() == 1 ? 0U : 1U;
    }
    EXPECT_EQ(wrong, 0U) << "items lost or taken twice";
    ::testing::Test::RecordProperty("stolen", std::to_string(stolen.load()));
}

TEST(WorkStealingDequeStress, OwnerAndOneThief) {
    run_owner_vs_thieves(1, scaled(500'000, 5'000), 64, 32);
}

TEST(WorkStealingDequeStress, OwnerAndManyThieves) {
    run_owner_vs_thieves(flux::test::hardware_threads() - 1, scaled(500'000, 5'000), 64, 32);
}

TEST(WorkStealingDequeStress, GrowthWhileThievesSteal) {
    // Tiny initial ring and large bursts force many grow() calls while thieves
    // hold pointers to the rings being retired.
    run_owner_vs_thieves(4, scaled(300'000, 5'000), 1, 4'096);
}

TEST(WorkStealingDequeStress, LastElementRace) {
    // The owner repeatedly pushes a single element and immediately pops it
    // while thieves hammer steal(): every round contends for the last element,
    // exercising the CAS on `top_` from both sides.
    constexpr std::size_t thieves = 3;
    const std::size_t rounds = scaled(300'000, 5'000);

    work_stealing_deque<std::uint64_t> d(2);
    std::vector<std::atomic<std::uint8_t>> seen(rounds);
    std::atomic<bool> done{false};
    std::atomic<std::size_t> stolen{0};
    std::latch start(thieves + 1);

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < thieves; ++t) {
        threads.emplace_back([&] {
            std::size_t local = 0;
            start.arrive_and_wait();
            while (!done.load(std::memory_order_acquire)) {
                if (const std::optional<std::uint64_t> v = d.steal()) {
                    seen[*v].fetch_add(1, std::memory_order_relaxed);
                    ++local;
                }
            }
            stolen.fetch_add(local, std::memory_order_relaxed);
        });
    }

    std::size_t popped = 0;
    start.arrive_and_wait();
    for (std::uint64_t i = 0; i < rounds; ++i) {
        d.push(i);
        if (const std::optional<std::uint64_t> v = d.pop()) {
            seen[*v].fetch_add(1, std::memory_order_relaxed);
            ++popped;
        }
    }
    done.store(true, std::memory_order_release);
    for (std::thread& t : threads) {
        t.join();
    }
    // Anything a thief neither took nor the owner popped is still queued.
    while (const std::optional<std::uint64_t> v = d.pop()) {
        seen[*v].fetch_add(1, std::memory_order_relaxed);
        ++popped;
    }

    EXPECT_EQ(popped + stolen.load(), rounds);
    std::size_t wrong = 0;
    for (const std::atomic<std::uint8_t>& s : seen) {
        wrong += s.load() == 1 ? 0U : 1U;
    }
    EXPECT_EQ(wrong, 0U);
    ::testing::Test::RecordProperty("stolen", std::to_string(stolen.load()));
}

TEST(WorkStealingDequeStress, StolenPointersPublishTheirPayload) {
    // Payloads are written with plain stores before push(); a thief must see
    // them fully initialised. Exercises the release store of `bottom_` against
    // the thieves' seq_cst (acquire) load. TSan flags any missing edge.
    struct payload {
        std::uint64_t a;
        std::uint64_t b;
    };
    const std::size_t count = scaled(200'000, 2'000);
    std::vector<payload> storage(count);

    work_stealing_deque<payload*> d(16);
    std::atomic<bool> done{false};
    std::atomic<std::size_t> taken{0};
    std::atomic<std::size_t> corrupt{0};
    constexpr std::size_t thieves = 3;
    std::latch start(thieves + 1);

    const auto check = [&](const payload* p) {
        if (p->b != p->a * 3 + 1) {
            corrupt.fetch_add(1, std::memory_order_relaxed);
        }
        taken.fetch_add(1, std::memory_order_relaxed);
    };

    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < thieves; ++t) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            while (!done.load(std::memory_order_acquire) || !d.empty_approx()) {
                if (const std::optional<payload*> p = d.steal()) {
                    check(*p);
                }
            }
        });
    }
    start.arrive_and_wait();
    for (std::size_t i = 0; i < count; ++i) {
        storage[i].a = i;
        storage[i].b = i * 3 + 1;
        d.push(&storage[i]);
    }
    while (const std::optional<payload*> p = d.pop()) {
        check(*p);
    }
    done.store(true, std::memory_order_release);
    for (std::thread& t : threads) {
        t.join();
    }

    EXPECT_EQ(taken.load(), count);
    EXPECT_EQ(corrupt.load(), 0U);
}

} // namespace
