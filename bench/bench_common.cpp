#include "bench_common.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <string>
#include <thread>

#include <flux/config.hpp>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace flux::bench {

double calibrate_ns_per_tick() {
#if FLUX_BENCH_HAS_TSC
    using clock = std::chrono::steady_clock;
    // Spin (rather than sleep) for ~200 ms so frequency scaling has settled
    // and the measurement window is not dominated by scheduler granularity.
    const auto wall_start = clock::now();
    const std::uint64_t tick_start = ticks_begin();
    while (clock::now() - wall_start < std::chrono::milliseconds(200)) {
        flux::cpu_relax();
    }
    const std::uint64_t tick_end = ticks_end();
    const auto wall_end = clock::now();
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(wall_end - wall_start).count());
    return ns / static_cast<double>(tick_end - tick_start);
#else
    return 1.0;
#endif
}

std::uint64_t timer_overhead_ticks() {
    constexpr std::size_t samples = 10'001;
    std::vector<std::uint64_t> deltas(samples);
    for (std::uint64_t& d : deltas) {
        const std::uint64_t t0 = ticks_begin();
        const std::uint64_t t1 = ticks_end();
        d = t1 - t0;
    }
    std::nth_element(deltas.begin(), deltas.begin() + samples / 2, deltas.end());
    return deltas[samples / 2];
}

namespace {

double percentile(std::vector<std::uint64_t>& samples, double q) {
    const auto rank =
        static_cast<std::size_t>(std::ceil(q * static_cast<double>(samples.size())) - 1.0);
    const std::size_t index = std::min(rank, samples.size() - 1);
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(index),
                     samples.end());
    return static_cast<double>(samples[index]);
}

} // namespace

latency_summary summarize_latency(std::vector<std::uint64_t>& samples, double ns_per_tick) {
    latency_summary s;
    if (samples.empty()) {
        return s;
    }
    s.p50_ns = percentile(samples, 0.50) * ns_per_tick;
    s.p99_ns = percentile(samples, 0.99) * ns_per_tick;
    s.p999_ns = percentile(samples, 0.999) * ns_per_tick;
    s.max_ns = static_cast<double>(*std::max_element(samples.begin(), samples.end())) * ns_per_tick;
    return s;
}

double median(std::vector<double> values) {
    if (values.empty()) {
        throw std::invalid_argument("median of empty set");
    }
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid),
                     values.end());
    if (values.size() % 2 == 1) {
        return values[mid];
    }
    const double upper = values[mid];
    const double lower =
        *std::max_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid));
    return (lower + upper) / 2.0;
}

bool pin_current_thread(std::size_t cpu) noexcept {
#if defined(_WIN32)
    if (cpu >= sizeof(DWORD_PTR) * 8) {
        return false;
    }
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu) != 0;
#elif defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#else
    static_cast<void>(cpu);
    return false;
#endif
}

arguments::arguments(int argc, char** argv)
    : args_(argv + 1, argv + argc) {}

const std::string* arguments::find(std::string_view name) const {
    for (std::size_t i = 0; i + 1 < args_.size(); ++i) {
        if (args_[i] == name) {
            return &args_[i + 1];
        }
    }
    return nullptr;
}

bool arguments::flag(std::string_view name) const {
    return std::find(args_.begin(), args_.end(), name) != args_.end();
}

std::size_t arguments::size(std::string_view name, std::size_t fallback) const {
    const std::string* value = find(name);
    if (value == nullptr) {
        return fallback;
    }
    std::size_t result = 0;
    const auto [end, ec] = std::from_chars(value->data(), value->data() + value->size(), result);
    if (ec != std::errc{} || end != value->data() + value->size()) {
        throw std::invalid_argument("invalid number for " + std::string(name) + ": " + *value);
    }
    return result;
}

std::string arguments::text(std::string_view name, std::string fallback) const {
    const std::string* value = find(name);
    return value != nullptr ? *value : fallback;
}

std::vector<std::size_t> arguments::size_list(std::string_view name,
                                              std::vector<std::size_t> fallback) const {
    const std::string* value = find(name);
    if (value == nullptr) {
        return fallback;
    }
    std::vector<std::size_t> result;
    const char* cursor = value->data();
    const char* const end = value->data() + value->size();
    while (cursor < end) {
        std::size_t n = 0;
        const auto [next, ec] = std::from_chars(cursor, end, n);
        if (ec != std::errc{} || n == 0) {
            throw std::invalid_argument("invalid list for " + std::string(name) + ": " + *value);
        }
        result.push_back(n);
        cursor = next;
        if (cursor < end && *cursor == ',') {
            ++cursor;
        }
    }
    return result;
}

std::string compiler_description() {
#if defined(__clang__)
    return "Clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__) +
           "." + std::to_string(__clang_patchlevel__);
#elif defined(__GNUC__)
    return "GCC " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__) + "." +
           std::to_string(__GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
    return "MSVC " + std::to_string(_MSC_VER);
#else
    return "unknown compiler";
#endif
}

std::string build_description() {
    std::string desc;
#if defined(NDEBUG)
    desc += "optimised (NDEBUG)";
#else
    desc += "DEBUG (assertions on - numbers are not representative)";
#endif
#if FLUX_HAS_TSAN
    desc += ", ThreadSanitizer";
#endif
#if FLUX_HAS_ASAN
    desc += ", AddressSanitizer";
#endif
    desc += ", cache line " + std::to_string(flux::cache_line_size) + " B";
    desc += ", " + std::to_string(std::thread::hardware_concurrency()) + " hardware threads";
    return desc;
}

} // namespace flux::bench
