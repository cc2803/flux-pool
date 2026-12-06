# Phase 1: Build system and presets

**Status:** Done · **PR:** [#1](https://github.com/cc2803/flux-pool/pull/1) · **Branch:** `chore/build-system`

## Goal
A CMake build that ships the library as a header-only target, compiles all
first-party code under a strict warning set, supports the sanitizers, and fetches
GoogleTest reproducibly.

## Deliverables
- `CMakeLists.txt`: the `flux::flux` INTERFACE target (C++20, links `Threads::Threads`),
  project options, install rules, and package export so consumers can
  `find_package(flux_pool)`.
- `cmake/FluxCompilerOptions.cmake`: the `flux::project_options` target (warnings,
  `-O3`, `-Werror`) and the global sanitizer flags.
- `cmake/flux_poolConfig.cmake.in`: the package config template.
- `CMakePresets.json`: configure/build/test presets `release`, `debug`, `tsan`, `asan`.
- `include/flux/config.hpp`: cache-line constant and sanitizer detection macros.
- `include/flux/backoff.hpp`: `cpu_relax()` and the `backoff` policy (`spin()` /
  `snooze()` / `is_completed()`).
- `tests/CMakeLists.txt` + `tests/test_backoff.cpp`: GoogleTest wiring and 6 smoke tests.

## Key decisions
| Decision | Why |
|---|---|
| Warnings live on `flux::project_options`, not on `flux::flux` | Consumers of the library must not inherit our `-Werror` or strict warning set. |
| Sanitizer flags use `add_compile_options` (global) | GoogleTest must be instrumented too. Mixing instrumented and uninstrumented code produces TSan false positives. |
| GoogleTest v1.17.0 is fetched as a URL tarball pinned by SHA-256 | Reproducible and tamper-evident, and faster than a git clone. Always built from source so it gets the same sanitizer flags. |
| `gtest_discover_tests(... DISCOVERY_MODE PRE_TEST)` | Tests are enumerated when `ctest` runs, not at build time, which is more robust for sanitizer builds. |
| `-O3` stated explicitly for Release | The brief requires it. CMake's GCC default already uses `-O3`, but stating it means it can't silently regress. |
| A fixed `FLUX_CACHE_LINE_SIZE` (64, overridable) instead of `std::hardware_destructive_interference_size` | GCC warns (`-Winterference-size`) that the standard constant is not ABI-stable across `-mtune` settings. |
| `backoff::spin()` and `backoff::snooze()` are separate | Losing a CAS means a peer made progress, so never yield. Waiting on a full/empty queue means waiting for a peer, so escalate to `yield()` (essential on oversubscribed CI runners). |

## Environment notes
- Dev machine: Windows 11, MSYS2 UCRT64 GCC 16.2, CMake 4.5, Ninja, i7-1255U.
- **MinGW has no sanitizer runtimes**, so TSan and ASan cannot run locally. They run in
  CI instead (phase 2). `FluxCompilerOptions.cmake` refuses sanitizer builds on MinGW
  and MSVC with a clear error.

## Verification
- `cmake --preset release && cmake --build --preset release && ctest --preset release`:
  6/6 pass, with zero warnings under `-Werror`.
