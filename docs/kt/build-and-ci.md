# Build and CI guide

## Requirements
- A C++20 compiler (tested with GCC 14 and 16, and Clang 18), CMake ≥ 3.25, Ninja.
- Network access on the first configure: GoogleTest v1.17.0 is downloaded and verified by SHA-256.

## Presets
| Preset | Build type | Extras | Use |
|---|---|---|---|
| `release` | Release (`-O3 -DNDEBUG`) | — | default tests, benchmarks |
| `debug` | Debug | — | debugging |
| `tsan` | RelWithDebInfo | `-fsanitize=thread` | data-race detection (Linux/macOS) |
| `asan` | RelWithDebInfo | `-fsanitize=address,undefined` | memory errors and UB (Linux/macOS) |

```powershell
cmake --preset release; cmake --build --preset release; ctest --preset release
```
Build trees live in `build/<preset>/`. The test presets set `TSAN_OPTIONS`,
`ASAN_OPTIONS` and `UBSAN_OPTIONS` to halt on the first error.

## CMake options
| Option | Default | Effect |
|---|---|---|
| `FLUX_BUILD_TESTS` | ON when top-level | GoogleTest suites + CTest registration |
| `FLUX_BUILD_BENCHMARKS` | ON when top-level | `bench/` executables (+ smoke tests) |
| `FLUX_WARNINGS_AS_ERRORS` | ON when top-level | `-Werror` / `/WX` on first-party targets |
| `FLUX_ENABLE_TSAN` | OFF | global `-fsanitize=thread` |
| `FLUX_ENABLE_ASAN` | OFF | global `-fsanitize=address,undefined` |
| `FLUX_CACHE_LINE_SIZE` | 64 | Padding and alignment unit (use 128 for Apple M-series) |

## Targets
- `flux::flux`: the library, an INTERFACE target that adds C++20, the include path and
  `Threads::Threads`.
- `flux::project_options`: warnings, `-O3` and `-Werror`, for **our** targets only.
  Consumers never inherit it.

## Consuming the library
```cmake
# Option 1: add_subdirectory / FetchContent
add_subdirectory(flux-pool)        # tests/benchmarks default OFF when not top-level
target_link_libraries(app PRIVATE flux::flux)

# Option 2: install + find_package
#   cmake --install build/release --prefix <prefix>
find_package(flux_pool REQUIRED)
target_link_libraries(app PRIVATE flux::flux)
```

## Warning set (GCC/Clang)
`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast
-Wnon-virtual-dtor -Woverloaded-virtual -Wcast-align -Wnull-dereference
-Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough -Wmissing-declarations`, plus
`-Werror`. The headers are compiled under this set through the tests and benchmarks.

## Formatting
`.clang-format` (LLVM base, 100 columns). CI pins clang-format **23.1.1**. Run it
before committing:
```powershell
git ls-files '*.hpp' '*.cpp' | ForEach-Object { clang-format -i $_ }
```

## CI (`.github/workflows/ci.yml`)
8 jobs on every PR and on every push to `main`: `clang-format`; `linux / {gcc-14, clang-18} /
{release, tsan, asan}`; `windows / mingw-gcc / release`. Concurrent runs for the same
ref are cancelled.

To reproduce a Linux job locally (WSL or Linux):
```bash
export CC=clang-18 CXX=clang++-18
sudo sysctl -w vm.mmap_rnd_bits=28      # only needed for tsan/asan on newer kernels
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
```

## Known gotchas
| Symptom | Cause | Fix |
|---|---|---|
| `FATAL: ThreadSanitizer: unexpected memory mapping` | ASLR entropy of 32 bits on new kernels vs older sanitizer runtimes | `sysctl vm.mmap_rnd_bits=28` (done in CI) |
| GCC TSan: `'atomic_thread_fence' is not supported with '-fsanitize=thread'` | `-Wtsan` + `-Werror`; fences exist only in `event_count` | `-Wno-tsan` for GCC TSan builds (already set, with the reason in `FluxCompilerOptions.cmake`) |
| Sanitizer configure error on Windows | MinGW and MSVC ship no TSan/ASan runtimes | Run sanitizers on Linux/macOS or in CI |
| Clang-only error `requested alignment is less than minimum alignment` | `alignas` weaker than the type's natural alignment | Use `max(cache_line_size, alignof(T))` (phase 3) |
