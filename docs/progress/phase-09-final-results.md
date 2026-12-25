# Phase 9: Final benchmarks and handover

**Status:** Done · **PR:** [#10](https://github.com/cc2803/flux-pool/pull/10) · **Branch:** `bench/final-results`

## Goal
Record reference benchmark results for the finished library, compare them against the
mutex baselines, and close out the project documentation.

## Environment
| | |
|---|---|
| CPU | Intel Core i7-1255U: 2 P-cores (HT) + 8 E-cores = 12 threads, 15 W laptop part |
| OS | Windows 11 Pro |
| Compiler | GCC 16.2.0 (MSYS2 UCRT64), `-O3 -DNDEBUG`, Release preset |
| Library state | `main` after phase 8 (ticket-based blocking operations) |

Raw output is committed under `bench/results/` (`*_queue.csv`, `*_queue.txt`,
`*_thread_pool.txt`).

## Queue: `flux::mpmc_queue` vs `std::mutex` + `std::queue`
Capacity 1024; throughput is the median of 7 runs × 500k ops/thread; latency comes from a
separate run that times every operation (200k ops/thread).

| workload | threads | flux Mops/s | mutex Mops/s | speedup | flux p99 | mutex p99 | flux p99.9 | mutex p99.9 |
|---|---|---|---|---|---|---|---|---|
| balanced | 1 | 97.5 | 48.0 | **2.03×** | 36 ns | 61 ns | 41 ns | 105 ns |
| balanced | 2 | 47.1 | 19.7 | **2.39×** | 112 ns | 83 ns | 164 ns | 3.7 µs |
| balanced | 4 | 42.2 | 18.2 | **2.32×** | 223 ns | 1.6 µs | 274 ns | 25.9 µs |
| balanced | 8 | 19.1 | 11.1 | **1.72×** | 599 ns | 23.3 µs | 755 ns | 72.2 µs |
| split | 2 | 66.5 | 18.0 | **3.70×** | 224 ns | 175 ns | 237 ns | 51.7 µs |
| split | 4 | 37.9 | 14.0 | **2.70×** | 419 ns | 499 ns | 510 ns | 104.1 µs |
| split | 8 | 19.6 | 11.4 | **1.73×** | 562 ns | 22.0 µs | 699 ns | 208.5 µs |

Reading:
- **Throughput:** the lock-free queue wins every configuration, by 1.7–3.7×.
- **Tail latency:** with 4 or more threads, the mutex's p99 runs to tens of
  microseconds, because a thread pre-empted while holding the lock stalls everyone. The
  lock-free queue stays under 0.6 µs, up to 39× better. At 2 threads the mutex's p99 is
  slightly lower, but its p99.9 is 23–218× worse: rare, very long lock-holder stalls.
- Absolute numbers are 10–30% below the earlier A/B runs because this run happened on a
  hot machine. The ratios match the phase 8 findings.

## Thread pool: `flux::thread_pool` vs mutex/condvar pool
1M independent tasks and a depth-19 fork-join tree (1,048,575 tasks), grain = 32
xorshift rounds per task, median of 5 runs.

| workload | workers | flux Mtasks/s | mutex/condvar Mtasks/s | speedup |
|---|---|---|---|---|
| independent | 1 | 7.58 | 5.00 | 1.52× |
| independent | 2 | 5.18 | 3.40 | 1.52× |
| independent | 4 | 2.31 | 0.78 | 2.97× |
| independent | 8 | 3.29 | 0.26 | **12.65×** |
| fork-join | 1 | 8.35 | 5.70 | 1.47× |
| fork-join | 2 | 9.20 | 3.31 | 2.78× |
| fork-join | 4 | 12.30 | 1.91 | 6.46× |
| fork-join | 8 | 10.46 | 1.09 | **9.59×** |

Reading:
- **Fork-join** is where work stealing shows. Spawned tasks stay on the spawning
  worker's deque, idle workers steal the oldest (largest) subtrees, and throughput
  *rises* with workers up to 4. The naive pool's single locked queue gets *slower* with
  every added worker.
- **Independent tasks** are submitted by a single external thread, so the producer is
  the bottleneck for both pools. flux degrades gracefully; the condvar pool collapses at
  8 workers through lock convoying and wake-ups.

## Wrap-up checklist
- [x] Every brief requirement implemented
- [x] Public `README.md` and MIT `LICENSE` added
- [x] No TODO, FIXME or placeholder markers (`git grep` is clean)
- [x] 86 tests pass in release and debug locally; all 8 CI jobs green on every merged PR
- [x] Phase log and KT guides cover phases 0–9
