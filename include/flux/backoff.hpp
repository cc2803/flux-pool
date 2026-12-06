// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// backoff.hpp - CPU spin hints and an exponential backoff policy used by every
// retry loop in the library.
#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace flux {

/// Tell the processor that the calling thread is busy-waiting.
///
/// On x86 `pause` de-pipelines the spin loop (avoiding a memory-order
/// mis-speculation flush when the awaited cache line finally changes) and
/// yields execution resources to the sibling hyper-thread. On ARM `yield`
/// serves the same purpose. This is a pure scheduling hint: it has no effect
/// on memory ordering.
inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(_M_X64) || defined(_M_IX86)
    _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#elif defined(_M_ARM64) || defined(_M_ARM)
    __yield();
#else
    // Unknown architecture: at least stop the compiler from collapsing the
    // surrounding loop. A signal fence emits no instruction.
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

/// Exponential backoff for lock-free retry loops.
///
/// Two flavours are offered, mirroring well-established designs:
///
/// * `spin()`   - for a lost compare-and-swap race. The contending thread is
///                making progress, so we only back off with `pause` hints and
///                never give up the time slice.
/// * `snooze()` - for waiting on *another* thread (queue full/empty). Spins for
///                a while, then starts yielding the time slice so an
///                oversubscribed system can schedule the thread we wait for.
///
/// `is_completed()` reports that snoozing has escalated to the point where a
/// caller that can block (park on a futex / condition variable) should do so.
class backoff {
public:
    /// Back off after losing a CAS race; never yields the time slice.
    void spin() noexcept {
        const std::uint32_t iterations = 1U << (step_ < spin_limit ? step_ : spin_limit);
        for (std::uint32_t i = 0; i < iterations; ++i) {
            cpu_relax();
        }
        if (step_ <= spin_limit) {
            ++step_;
        }
    }

    /// Back off while waiting for another thread; escalates to yielding.
    void snooze() noexcept {
        if (step_ <= spin_limit) {
            const std::uint32_t iterations = 1U << step_;
            for (std::uint32_t i = 0; i < iterations; ++i) {
                cpu_relax();
            }
        } else {
            std::this_thread::yield();
        }
        if (step_ <= yield_limit) {
            ++step_;
        }
    }

    /// True once snoozing has exhausted both the spin and the yield budget.
    [[nodiscard]] bool is_completed() const noexcept { return step_ > yield_limit; }

    /// Restart from the shortest backoff (call after making progress).
    void reset() noexcept { step_ = 0; }

private:
    /// Up to 2^6 = 64 `pause` instructions per round before yielding.
    static constexpr std::uint32_t spin_limit = 6;
    /// Total rounds (spinning + yielding) before `is_completed()` is reported.
    static constexpr std::uint32_t yield_limit = 10;

    std::uint32_t step_ = 0;
};

} // namespace flux
