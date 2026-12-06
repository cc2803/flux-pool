// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// detail/event_count.hpp - lost-wakeup-free sleeping for lock-free consumers.
#pragma once

#include <atomic>
#include <cstdint>

#include <flux/config.hpp>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // structure was padded due to alignment specifier
#endif

namespace flux::detail {

/// An eventcount: a condition-variable-like primitive for waiting on a
/// condition that is published through *lock-free* data structures.
///
/// Protocol (waiter):
///
///     auto key = ec.prepare_wait();     // 1. announce intent to sleep
///     if (condition_now_true()) {        // 2. re-check the condition
///         ec.cancel_wait();
///     } else {
///         ec.wait(key);                  // 3. sleep until notified
///     }
///
/// Protocol (notifier): make the condition true (e.g. push to a queue), then
/// call notify_one()/notify_all().
///
/// Why no wakeup is lost: the waiter does `waiters++ ; fence ; check` and the
/// notifier does `publish ; fence ; read waiters`. With seq_cst fences on both
/// sides (the store-buffering / Dekker pattern), at least one side must observe
/// the other: either the waiter's re-check sees the published work, or the
/// notifier sees a registered waiter and bumps the epoch. A waiter that read
/// its key before that bump does not block (atomic::wait returns as soon as
/// the value differs from the key); one that reads the bumped epoch also
/// acquires the publication and therefore finds the work on its re-check.
///
/// The common, uncontended notify path costs one fence plus one load of a
/// read-shared cache line - no read-modify-write on shared state and no system
/// call when nobody is sleeping.
class event_count {
public:
    using key_type = std::uint32_t;

    /// Registers the caller as a prospective sleeper and returns the key to
    /// pass to wait(). Must be followed by a re-check of the wait condition
    /// and then exactly one of cancel_wait() or wait().
    [[nodiscard]] key_type prepare_wait() noexcept {
        // relaxed RMW: the fence below provides the ordering. The counter is
        // only consulted by notifiers to skip work when nobody sleeps.
        waiters_.fetch_add(1, std::memory_order_relaxed);

        // seq_cst fence: waiter half of the Dekker handshake. Orders the
        // registration above before the caller's re-check of the condition
        // (and before the epoch load below). Pairs with the fence in notify().
        std::atomic_thread_fence(std::memory_order_seq_cst);

        // acquire: if this observes a notifier's epoch bump, everything that
        // notifier published before bumping (the work) becomes visible to the
        // caller's re-check.
        return epoch_.load(std::memory_order_acquire);
    }

    /// Withdraws a prepare_wait() after the re-check found the condition true.
    void cancel_wait() noexcept {
        // relaxed: purely a counter; no data is published by leaving.
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }

    /// Sleeps until the epoch moves away from `key` (returns immediately if it
    /// already has), then deregisters.
    void wait(key_type key) noexcept {
        // acquire: synchronizes with the release bump in notify(), so work the
        // notifier published is visible once we wake.
        epoch_.wait(key, std::memory_order_acquire);
        waiters_.fetch_sub(1, std::memory_order_relaxed);
    }

    /// Wakes one sleeper, if any. Call after publishing the condition.
    void notify_one() noexcept { notify(false); }

    /// Wakes every sleeper. Call after publishing the condition.
    void notify_all() noexcept { notify(true); }

private:
    void notify(bool all) noexcept {
        // seq_cst fence: notifier half of the Dekker handshake. Orders the
        // caller's publication (queue push) before the load of `waiters_`.
        // Pairs with the fence in prepare_wait().
        std::atomic_thread_fence(std::memory_order_seq_cst);

        // relaxed: ordering is provided by the fence above.
        if (waiters_.load(std::memory_order_relaxed) == 0) {
            return;
        }

        // release: pairs with the acquire loads in prepare_wait()/wait(), so a
        // waiter that observes the new epoch also observes the publication.
        epoch_.fetch_add(1, std::memory_order_release);
        if (all) {
            epoch_.notify_all();
        } else {
            epoch_.notify_one();
        }
    }

    // Notifiers read `waiters_` on every submission while waiters write it
    // only when going to sleep; `epoch_` is written only when someone sleeps.
    // Separate lines keep the hot read-only path free of invalidations.
    alignas(cache_line_size) std::atomic<key_type> epoch_{0};
    alignas(cache_line_size) std::atomic<std::uint32_t> waiters_{0};
};

} // namespace flux::detail

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
