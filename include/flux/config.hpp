// flux-pool: header-only lock-free MPMC ring buffer and work-stealing thread pool.
//
// config.hpp - platform detection, cache-line geometry and sanitizer detection
// shared by every other header in the library.
#pragma once

#include <cstddef>

// ---------------------------------------------------------------------------
// Cache-line size
// ---------------------------------------------------------------------------
// std::hardware_destructive_interference_size is deliberately not used: GCC
// emits -Winterference-size whenever it appears in a header because its value
// depends on -mtune and therefore is not ABI-stable across translation units.
// A fixed, overridable constant is the portable, ABI-stable choice. 64 bytes is
// correct for every mainstream x86-64 and most AArch64 parts; configure with
// -DFLUX_CACHE_LINE_SIZE=128 for Apple M-series or to defeat the adjacent-line
// prefetcher on Intel server parts.
#ifndef FLUX_CACHE_LINE_SIZE
#define FLUX_CACHE_LINE_SIZE 64
#endif

namespace flux {

/// Size in bytes used to align and pad data that is written by different
/// threads, so that independent writers never share (and ping-pong) a line.
inline constexpr std::size_t cache_line_size = FLUX_CACHE_LINE_SIZE;

static_assert(cache_line_size >= alignof(std::max_align_t),
              "cache line size must be at least the fundamental alignment");
static_assert((cache_line_size & (cache_line_size - 1)) == 0,
              "cache line size must be a power of two");

} // namespace flux

// ---------------------------------------------------------------------------
// Sanitizer detection
// ---------------------------------------------------------------------------
// GCC defines __SANITIZE_THREAD__ / __SANITIZE_ADDRESS__; Clang exposes the
// same information through __has_feature.
#if defined(__SANITIZE_THREAD__)
#define FLUX_HAS_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define FLUX_HAS_TSAN 1
#endif
#endif
#ifndef FLUX_HAS_TSAN
#define FLUX_HAS_TSAN 0
#endif

#if defined(__SANITIZE_ADDRESS__)
#define FLUX_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FLUX_HAS_ASAN 1
#endif
#endif
#ifndef FLUX_HAS_ASAN
#define FLUX_HAS_ASAN 0
#endif
