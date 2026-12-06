# Phase 8: Queue contention tuning

**Status:** In progress · **Branch:** `perf/ticket-blocking-ops` (pushed, no PR yet)

## Problem statement
The phase 7 baseline showed that at 4–8 threads in the `balanced` workload (every thread
pushes, then pops), `flux::mpmc_queue` only matched `std::mutex` + `std::queue` in
throughput (0.91× at 4 threads), with p99 latency in the microseconds.

## Hypotheses
- **H1: CAS-retry storms.** Blocking `push`/`pop` loop on the same claim-if-ready CAS as
  `try_push`/`try_pop`. Under contention most CAS attempts fail, and each failure
  reloads and retries on the shared index line.
- **H2: Over-long backoff after a lost CAS.** After losing a CAS, the claim loop calls
  `backoff::spin()`, which escalates to 64 `pause` instructions per round. On this CPU
  that is microseconds, which would match the multi-µs p99. Vyukov's original algorithm
  retries immediately, because a failed CAS already returns the fresh position.

## Measurement protocol
The dev machine is a 15 W hybrid laptop CPU (2 P-cores + 8 E-cores), and its numbers
drift with temperature and core placement. Run-to-run differences of 2× were observed for
the *same* binary. Comparing a run from an hour ago with a fresh run is therefore
misleading. Every comparison in this phase uses **interleaved A/B runs**: binaries
A, B, A, B, each with `--reps 5`, then the mean of the per-run medians.

## Experiment E1: ticket-based blocking operations (tests H1)
Blocking calls take a position with `fetch_add`, which always succeeds, then wait on
their own slot's sequence. `try_*` keep the CAS. Both share the slot protocol, and new
tests cover their interplay. This is committed on the branch as `b69737e` and `0e4df11`.

Interleaved A/B, mean of 2 × 5 reps (flux queue only):

| workload | threads | CAS Mops/s | ticket Mops/s | ticket gain | CAS p99 | ticket p99 |
|---|---|---|---|---|---|---|
| balanced | 1 | 135.1 | 98.8 | 0.73× | 30 ns | 36 ns |
| balanced | 2 | 92.0 | 75.7 | 0.82× | 116 ns | 110 ns |
| balanced | 4 | 24.5 | 45.2 | **1.84×** | 1468 ns | 177 ns |
| balanced | 8 | 12.5 | 34.6 | **2.77×** | 8772 ns | 355 ns |
| split | 2 | 109.2 | 121.8 | 1.12× | 122 ns | 144 ns |
| split | 4 | 84.9 | 34.9 | **0.41×** | 1130 ns | 302 ns |
| split | 8 | 26.5 | 35.6 | 1.35× | 3523 ns | 337 ns |

**Reading:** tickets win big under same-kind contention, but lose in the uncontended
and pipeline cases. In `split` at 4 threads, every slot a producer writes is already
being polled by a ticket-holding consumer, so each element costs a cache-line transfer.
The CAS path's backoff naturally lets the counterpart fill or drain a batch. **Not
merged as-is.**

## Experiment E2: adaptive CAS, then ticket (rejected)
Try the CAS claim first, back off on full/empty, and switch to a ticket only after
losing a CAS. Result: `balanced` at 4 threads stayed at CAS levels (~23 Mops/s) and
`split` at 4 threads was the worst of all variants (~13 Mops/s). Mixing regimes lets
ticket holders push the shared index past published data, so CAS-path peers see
spurious "empty" and back off. The idea is recorded in the E1 commit message.

## Experiment E3: CAS with immediate retry after a lost race (tests H2)
Next step: keep the CAS-only design, but drop the `backoff::spin()` after a failed CAS.

## Decision log
_(to be completed when the phase closes)_
