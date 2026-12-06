# Phase 7: Benchmark harness

**Status:** Done · **PR:** [#7](https://github.com/cc2803/flux-pool/pull/7) · **Branch:** `bench/harness`

## Goal
A custom harness comparing `flux::mpmc_queue` against `std::mutex` + `std::queue` at
1, 2, 4 and 8 threads, measuring throughput (ops/sec) and p99 latency. As a bonus, it
also compares the thread pool against a textbook pool.

## Deliverables
| File | Role |
|---|---|
| `bench/bench_common.{hpp,cpp}` | rdtsc timer, timer-overhead probe, percentiles, spinning start gate, CPU pinning, CLI parsing, environment report |
| `bench/locked_queue.hpp` | Bounded `std::mutex` + `std::queue` baseline with the same interface and retry policy as `flux::mpmc_queue` |
| `bench/bench_queue.cpp` | `flux_bench_queue` |
| `bench/bench_thread_pool.cpp` | `flux_bench_thread_pool` (vs a mutex + condvar + `std::queue<std::function>` pool) |

The methodology is described in [kt/benchmarking.md](../kt/benchmarking.md).

## Key decisions
- **Same driver, same retry policy for both queues.** The only variable is the queue
  implementation.
- **Throughput and latency are measured in separate runs.** Timing every operation
  perturbs throughput, so the two are never mixed.
- **Per-op latency uses `lfence; rdtsc … rdtscp; lfence`.** On Windows,
  `steady_clock` has 100 ns resolution, too coarse for 20–50 ns operations. The TSC is
  calibrated against `steady_clock` over 200 ms, and the timer overhead (~17 ns) is
  printed so readers know the measurement floor.
- **Spinning start gate rather than `std::latch`.** A latch wakes threads one by one
  through the OS, which skews start times.
- **Smoke-run in CTest (`--quick`)**, so the TSan and ASan jobs validate the harness itself.

## Baseline results (before any tuning)
i7-1255U (2 P-cores + 8 E-cores, 12 threads), GCC 16.2 `-O3`, Windows 11, capacity 1024,
500k ops/thread × 5 reps:

| workload | threads | flux Mops/s | mutex Mops/s | speedup | flux p99 | mutex p99 |
|---|---|---|---|---|---|---|
| balanced | 1 | 134.6 | 57.1 | 2.36× | 29 ns | 57 ns |
| balanced | 2 | 63.1 | 21.4 | 2.94× | 208 ns | 896 ns |
| balanced | 4 | 22.3 | 24.3 | **0.91×** | 1.4 µs | 12.2 µs |
| balanced | 8 | 13.0 | 9.2 | 1.41× | 8.5 µs | 24.1 µs |
| split | 2 | 135.9 | 17.2 | 7.92× | 76 ns | 911 ns |
| split | 4 | 107.5 | 14.8 | 7.26× | 911 ns | 12.3 µs |
| split | 8 | 21.4 | 8.7 | 2.46× | 4.9 µs | 30.3 µs |

**Finding:** in the `balanced` workload at 4–8 threads, the lock-free queue's
throughput only reaches parity with the mutex, and its tail latency is in the
microseconds. That became the problem statement for
[phase 8](phase-08-contention-tuning.md).
