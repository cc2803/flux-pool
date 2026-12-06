// Shared knobs for concurrency stress tests.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <thread>

#include <flux/config.hpp>

namespace flux::test {

/// Multiplier applied to stress-test iteration counts.
///
/// Sanitizers slow execution down 5-20x, so instrumented builds run a tenth of
/// the work by default. Set FLUX_STRESS_SCALE (any positive number) to
/// override, e.g. FLUX_STRESS_SCALE=20 for a long soak run.
inline double stress_scale() {
    if (const char* env = std::getenv("FLUX_STRESS_SCALE")) {
        char* end = nullptr;
        const double value = std::strtod(env, &end);
        if (end != env && value > 0.0) {
            return value;
        }
    }
#if FLUX_HAS_TSAN || FLUX_HAS_ASAN
    return 0.1;
#else
    return 1.0;
#endif
}

/// `base` scaled by stress_scale(), never less than `minimum`.
inline std::size_t scaled(std::size_t base, std::size_t minimum = 1) {
    const auto n = static_cast<std::size_t>(static_cast<double>(base) * stress_scale());
    return std::max(n, minimum);
}

/// Number of hardware threads, never less than two.
inline unsigned hardware_threads() {
    return std::max(2U, std::thread::hardware_concurrency());
}

} // namespace flux::test
