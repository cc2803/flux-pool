# Testing guide

## Layers of evidence
| Layer | What it proves | Where |
|---|---|---|
| Compile-time contracts | Concepts accept and reject the right element types; containers are non-copyable; alignment holds | `static_assert`s at the top of each test file |
| Functional tests | Single-threaded semantics, edge cases, object lifetime | `test_mpmc_queue.cpp`, `test_work_stealing_deque.cpp`, `test_thread_pool.cpp`, `test_backoff.cpp` |
| Stress tests | No loss, duplication, reordering, ABA or torn publication under real contention | `test_mpmc_stress.cpp`, `*Stress*` suites in the deque and pool tests |
| ThreadSanitizer (CI) | No data races; every happens-before edge the code relies on actually exists | `tsan` preset, GCC 14 and Clang 18 |
| AddressSanitizer + UBSan (CI) | No leaks, double frees, use-after-free, misalignment or UB | `asan` preset, GCC 14 and Clang 18 |
| Timeouts | No deadlocks or lost wakeups (a hang becomes a failure) | CTest `TIMEOUT` (300 s, 600 s for stress executables) |

## Running the tests
```powershell
cmake --preset release; cmake --build --preset release; ctest --preset release
```
Running one executable directly, with GoogleTest filters:
```powershell
./build/release/tests/flux_mpmc_stress_tests --gtest_filter='*Aba*' --gtest_repeat=20
```
Sanitizer presets (Linux or macOS only; MinGW and MSVC have no runtimes):
```bash
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
```

## Scaling stress tests
Iteration counts go through `flux::test::scaled(base, minimum)` in
`tests/support/stress_config.hpp`:
- The default factor is **1.0**, and **0.1** under TSan or ASan (both slow execution
  5–20×).
- The `FLUX_STRESS_SCALE` environment variable overrides the factor, e.g.
  `FLUX_STRESS_SCALE=10` for a soak run before merging concurrency changes.

## Techniques worth knowing
- **Unique tagging.** Items carry `(producer << 40) | sequence`, so a single table can
  detect loss, duplication and per-producer reordering at once.
- **Non-atomic witnesses.** Plain fields are written by one thread and read by another
  *only* through the structure under test (e.g. `node::uses` in the recycled-pointer
  test). If the structure's release/acquire is wrong, TSan reports a race, so tests
  double as proofs of the ordering.
- **Instrumented values.** `flux::test::tracked` counts constructions and destructions;
  `alive() == 0` after teardown proves exact-once destruction.
- **White-box seam.** `flux::detail::mpmc_queue_access` (declared a friend in the
  header, defined only in `tests/support/`) seeds the position counters near `SIZE_MAX`
  to test the 2^64 wrap. Production code never defines it.
- **Maximal contention.** `std::latch` (or a spinning gate) releases all threads
  together; tiny capacities (2) force constant full/empty transitions and slot reuse.
- **Termination without perturbation.** Consumers stop when producers are done *and* a
  final drain is empty, instead of all hammering a shared "consumed" counter (which
  would change the contention pattern being tested).
- **Deadlocks become failures.** A lost wakeup hangs the test until the CTest timeout,
  e.g. `EventCount.NoLostWakeupsInPingPong` and
  `ThreadPoolStress.NoLostWakeupsAcrossParkCycles`.

## Adding a test
1. Put it in the component's file (or a new `test_<component>.cpp` registered with
   `flux_add_test(...)` in `tests/CMakeLists.txt`).
2. Scale any loop that is meant to stress with `scaled(...)`.
3. Never assert from worker threads. Count violations in atomics and assert on the main
   thread after joining.
4. Run it locally at `FLUX_STRESS_SCALE=5` before pushing. CI covers the sanitizers.
