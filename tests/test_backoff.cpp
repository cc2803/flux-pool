#include <atomic>
#include <thread>

#include <gtest/gtest.h>

#include <flux/backoff.hpp>
#include <flux/config.hpp>

namespace {

TEST(Config, CacheLineSizeIsPowerOfTwo) {
    EXPECT_EQ(flux::cache_line_size, static_cast<std::size_t>(FLUX_CACHE_LINE_SIZE));
    EXPECT_EQ(flux::cache_line_size & (flux::cache_line_size - 1), 0U);
}

TEST(Backoff, CpuRelaxIsCallable) {
    for (int i = 0; i < 1000; ++i) {
        flux::cpu_relax();
    }
    SUCCEED();
}

TEST(Backoff, SpinNeverCompletes) {
    flux::backoff b;
    for (int i = 0; i < 100; ++i) {
        b.spin();
    }
    // spin() is for CAS contention: it must never tell the caller to park.
    EXPECT_FALSE(b.is_completed());
}

TEST(Backoff, SnoozeEventuallyCompletes) {
    flux::backoff b;
    int rounds = 0;
    while (!b.is_completed()) {
        b.snooze();
        ++rounds;
        ASSERT_LT(rounds, 1000) << "snooze() never escalated to completion";
    }
    EXPECT_GT(rounds, 1);
}

TEST(Backoff, ResetRestartsEscalation) {
    flux::backoff b;
    while (!b.is_completed()) {
        b.snooze();
    }
    b.reset();
    EXPECT_FALSE(b.is_completed());
}

TEST(Backoff, SnoozeLetsAnotherThreadMakeProgress) {
    // A waiter that snoozes must not starve the thread it is waiting for, even
    // on a heavily oversubscribed machine (snooze escalates to yield()).
    std::atomic<bool> flag{false};
    std::thread setter([&] { flag.store(true, std::memory_order_release); });

    flux::backoff b;
    while (!flag.load(std::memory_order_acquire)) {
        b.snooze();
    }
    setter.join();
    EXPECT_TRUE(flag.load(std::memory_order_relaxed));
}

} // namespace
