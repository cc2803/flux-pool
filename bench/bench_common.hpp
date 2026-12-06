// Shared infrastructure for the flux-pool benchmark harness: a low-overhead
// cycle timer, latency statistics, a start gate that releases all threads at
// once, command-line parsing and result reporting.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define FLUX_BENCH_HAS_TSC 1
#elif defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#define FLUX_BENCH_HAS_TSC 1
#else
#define FLUX_BENCH_HAS_TSC 0
#endif

#include <flux/backoff.hpp>

namespace flux::bench {

// ---------------------------------------------------------------------------
// Timing
// ---------------------------------------------------------------------------

/// Timestamp taken *before* the measured operation. On x86 this is the
/// time-stamp counter behind an lfence, so earlier instructions cannot drift
/// into the measured region. Elsewhere it falls back to steady_clock (ns).
inline std::uint64_t ticks_begin() noexcept {
#if FLUX_BENCH_HAS_TSC
    _mm_lfence();
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// Timestamp taken *after* the measured operation. rdtscp waits for all
/// prior instructions to retire; the trailing lfence keeps later ones out.
inline std::uint64_t ticks_end() noexcept {
#if FLUX_BENCH_HAS_TSC
    unsigned int aux = 0;
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// Prevents the optimiser from discarding a computed value (and the work that
/// produced it) without adding any instructions of its own.
template <typename T>
inline void do_not_optimize(const T& value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r,m"(value) : "memory");
#else
    static volatile const T* sink = nullptr;
    sink = &value;
#endif
}

/// Nanoseconds per tick (calibrated against steady_clock on x86; 1.0 otherwise).
double calibrate_ns_per_tick();

/// Median cost, in ticks, of an empty ticks_begin()/ticks_end() pair. Reported
/// alongside latencies so readers can judge the measurement floor.
std::uint64_t timer_overhead_ticks();

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

struct latency_summary {
    double p50_ns = 0.0;
    double p99_ns = 0.0;
    double p999_ns = 0.0;
    double max_ns = 0.0;
};

/// Percentiles of `samples` (ticks). Reorders the vector.
latency_summary summarize_latency(std::vector<std::uint64_t>& samples, double ns_per_tick);

/// Median of a non-empty set of values.
double median(std::vector<double> values);

// ---------------------------------------------------------------------------
// Thread coordination
// ---------------------------------------------------------------------------

/// Releases a group of threads at the same instant. Workers spin rather than
/// block so they all start within nanoseconds of each other instead of being
/// woken one by one by the scheduler.
class start_gate {
public:
    explicit start_gate(std::size_t participants)
        : participants_(participants) {}

    /// Worker side: announce readiness, then spin until opened.
    void arrive_and_wait() noexcept {
        ready_.fetch_add(1, std::memory_order_acq_rel);
        flux::backoff bo;
        while (!open_.load(std::memory_order_acquire)) {
            bo.snooze();
        }
    }

    /// Coordinator side: wait for every participant, then release them all.
    void open_when_ready() noexcept {
        flux::backoff bo;
        while (ready_.load(std::memory_order_acquire) < participants_) {
            bo.snooze();
        }
        open_.store(true, std::memory_order_release);
    }

private:
    const std::size_t participants_;
    std::atomic<std::size_t> ready_{0};
    std::atomic<bool> open_{false};
};

/// Pins the calling thread to logical CPU `cpu` (best effort; returns false if
/// unsupported or refused).
bool pin_current_thread(std::size_t cpu) noexcept;

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

/// Minimal --key value / --flag parser shared by the benchmark executables.
class arguments {
public:
    arguments(int argc, char** argv);

    [[nodiscard]] bool flag(std::string_view name) const;
    [[nodiscard]] std::size_t size(std::string_view name, std::size_t fallback) const;
    [[nodiscard]] std::string text(std::string_view name, std::string fallback) const;
    [[nodiscard]] std::vector<std::size_t> size_list(std::string_view name,
                                                     std::vector<std::size_t> fallback) const;

private:
    [[nodiscard]] const std::string* find(std::string_view name) const;

    std::vector<std::string> args_;
};

// ---------------------------------------------------------------------------
// Environment report
// ---------------------------------------------------------------------------

/// Compiler identification string, e.g. "GCC 16.2.0".
std::string compiler_description();

/// Build configuration flags relevant to interpreting the numbers.
std::string build_description();

} // namespace flux::bench
