# Benchmarking guide

## Executables
| Binary | Compares | Workloads |
|---|---|---|
| `flux_bench_queue` | `flux::mpmc_queue` vs bounded `std::mutex` + `std::queue` (`bench/locked_queue.hpp`) | `balanced`: every thread pushes then pops. `split`: N/2 producers → N/2 consumers. |
| `flux_bench_thread_pool` | `flux::thread_pool` vs mutex + condvar + `std::queue<std::function>` pool | `independent`: posted from outside. `fork-join`: binary task tree spawned inside the pool. |

## Running
```powershell
cmake --preset release; cmake --build --preset release
./build/release/bench/flux_bench_queue --csv results.csv
./build/release/bench/flux_bench_thread_pool
```
Common `flux_bench_queue` flags: `--threads 1,2,4,8`, `--workloads balanced,split`,
`--ops N` (per thread, throughput), `--latency-ops N`, `--reps N`, `--capacity N`,
`--pin`, `--csv FILE`, `--quick`. Run with `--help` for the full list.

Only Release (`-O3`) numbers are meaningful. The harness prints the build type, compiler,
timer calibration and timer overhead at the top of every run.

## Reference results
Committed raw output lives in `bench/results/` (file names give date, CPU and compiler).
The summarised tables are in [phase 9](../progress/phase-09-final-results.md). When you
add results from another machine, keep the same naming scheme so runs stay comparable.

## Methodology
**Throughput.** All threads wait at a spinning start gate and are released together.
Wall time runs from release until the last thread finishes. Ops/sec counts every push
and every pop as one operation. One warm-up run (1/10 size) is followed by `--reps`
measured runs, and the **median** is reported along with min and max.

**Latency.** A separate run times *every* operation:
```
lfence; t0 = rdtsc
  queue.push(x)          (or pop)
t1 = rdtscp; lfence
```
`lfence` keeps earlier instructions from drifting into the region; `rdtscp` waits for
the operation to retire. Ticks are converted to ns using a 200 ms calibration against
`steady_clock`. The p50, p99 and p99.9 are computed over all operations of all threads.
Blocking calls include their waiting time (queue full or empty), which is exactly what
a caller experiences. The printed "timer overhead" (~17 ns here) is the floor of any
single sample; it is reported, not subtracted.

**Fairness.** Both queues run through the *same* templated driver, with the same
blocking retry policy (`flux::backoff::snooze`) and the same capacity (flux's
power-of-two capacity is passed to the baseline).

## Reading the results
- `balanced` measures contention on both ends at once. The mutex suffers lock handoffs,
  and the lock-free queue suffers CAS contention on the shared indices.
- `split` measures the producer→consumer pipeline. Lock-free usually wins most here,
  because producers and consumers do not share an index.
- Tail latency (p99, p99.9) is where locks hurt most. A thread that is pre-empted while
  holding the mutex stalls everyone, which shows up as tens of microseconds.

## Comparing two builds
Never compare a fresh run against numbers from an earlier session. Build each variant,
copy its `flux_bench_queue` binary somewhere stable, then run:
```powershell
python scripts/ab_compare.py --variant base=C:/tmp/bench_base.exe --variant new=build/release/bench/flux_bench_queue.exe --rounds 4
```
For every (workload, threads) configuration the script runs each variant briefly,
rotates which variant goes first in each round, and prints the median throughput and p99
per variant. It takes about 3–6 minutes for two variants.

## Reproducibility caveats (important)
- **Hybrid CPUs** (Intel 12th gen and later: P-cores plus E-cores): results depend on
  which core types the OS scheduler picks. `--pin` fixes placement, but logical CPU
  numbering differs between machines and operating systems.
- **Laptop thermals.** On a 15 W part, the same binary can vary by 2× between runs
  minutes apart. When comparing two builds, **interleave** them (A, B, A, B) and compare
  averages of medians. Never compare against numbers from an earlier session. See
  [phase 8](../progress/phase-08-contention-tuning.md) for an example.
- **The baseline depends on the platform.** The `std::mutex` implementation comes from
  the toolchain's threading layer (e.g. glibc futexes on Linux), so baseline numbers are
  not comparable across operating systems.
- For stable numbers: use AC power, a high-performance power plan, a closed browser,
  `--reps 7` or more, and repeat the whole run.
