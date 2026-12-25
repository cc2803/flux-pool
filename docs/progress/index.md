# Progress log

Each phase is one coherent increment of work. It is delivered on its own branch and
merged through a pull request once CI is green. A phase document records the goal, the
key decisions with their reasons, the problems found, and the evidence that the phase
works.

> Phases 0–7 were documented retroactively ([#8](https://github.com/cc2803/flux-pool/pull/8)), at the
> start of phase 8, when this log was introduced. From phase 8 on, each phase's document is written and updated in the same
> pull request as the code.

| # | Phase | Status | PR | Branch |
|---|---|---|---|---|
| 0 | [Repository bootstrap](phase-00-bootstrap.md) | Done | (direct to `main`) | `main` |
| 1 | [Build system and presets](phase-01-build-system.md) | Done | [#1](https://github.com/cc2803/flux-pool/pull/1) | `chore/build-system` |
| 2 | [Continuous integration](phase-02-ci.md) | Done | [#2](https://github.com/cc2803/flux-pool/pull/2) | `ci/github-actions` |
| 3 | [Lock-free MPMC ring buffer](phase-03-mpmc-queue.md) | Done | [#3](https://github.com/cc2803/flux-pool/pull/3) | `feat/mpmc-ring-buffer` |
| 4 | [MPMC stress suite](phase-04-mpmc-stress.md) | Done | [#4](https://github.com/cc2803/flux-pool/pull/4) | `test/mpmc-stress` |
| 5 | [Chase–Lev work-stealing deque](phase-05-work-stealing-deque.md) | Done | [#5](https://github.com/cc2803/flux-pool/pull/5) | `feat/work-stealing-deque` |
| 6 | [Work-stealing thread pool](phase-06-thread-pool.md) | Done | [#6](https://github.com/cc2803/flux-pool/pull/6) | `feat/thread-pool` |
| 7 | [Benchmark harness](phase-07-benchmark-harness.md) | Done | [#7](https://github.com/cc2803/flux-pool/pull/7) | `bench/harness` |
| 8 | [Queue contention tuning](phase-08-contention-tuning.md) | Done | [#9](https://github.com/cc2803/flux-pool/pull/9) | `perf/ticket-blocking-ops` |
| 9 | [Final benchmarks and handover](phase-09-final-results.md) | Done | [#10](https://github.com/cc2803/flux-pool/pull/10) | `bench/final-results` |

## Test count over time

| After phase | Test cases (CTest) | Notes |
|---|---|---|
| 1 | 6 | backoff / config smoke tests |
| 3 | 25 | + 19 queue functional tests |
| 4 | 42 | + 17 queue stress tests |
| 5 | 54 | + 12 deque tests |
| 6 | 81 | + 27 pool / event_count tests |
| 7 | 83 | + 2 benchmark smoke runs |
| 8 | 86 | + 3 ticket/CAS interplay tests |
