# Phase 8: Queue contention tuning

**Status:** Done · **PR:** [#9](https://github.com/cc2803/flux-pool/pull/9) · **Branch:** `perf/ticket-blocking-ops`

## Problem statement
The phase 7 baseline showed that at 4–8 threads in the `balanced` workload (every thread
pushes, then pops), `flux::mpmc_queue` only matched `std::mutex` + `std::queue` in
throughput (0.91× at 4 threads), with p99 latency in the microseconds.

## Hypotheses
- **H1: CAS-retry storms.** Blocking `push`/`pop` loop on the same claim-if-ready CAS as
  `try_push`/`try_pop`. Under contention most CAS attempts fail, and each failure
  reloads and retries on the shared index line.
- **H2: Over-long backoff after a lost CAS.** The claim loop calls `backoff::spin()`
  (escalating to 64 `pause` instructions per round) after every failed CAS.

## Measurement protocol (learned the hard way)
The dev machine is a 15 W hybrid laptop CPU (2 P-cores + 8 E-cores). The same binary
differed by up to 2× between back-to-back 17-second runs. The first run from idle gets
the turbo budget, and core placement varies. Two protocols were used:

1. Interleaved full runs (A, B, A, B). Better, but still biased toward whichever binary
   starts a round from a cool CPU.
2. **Rotated short runs** (`scripts/ab_compare.py`, added in this phase). For every
   (workload, threads) configuration, each variant runs a short benchmark, the starting
   variant rotates every round, and medians across rounds are reported. All conclusions
   below come from this protocol.

## Experiments
| # | Variant | Outcome |
|---|---|---|
| E1 | **Ticket blocking ops**: `push`/`pop` take a position with `fetch_add` (always succeeds) and wait on their own slot; `try_*` keep the CAS | Big win under contention; apparent losses at 1–2 threads and in split at 4 threads (see E4) |
| E2 | Adaptive: CAS first, switch to a ticket after a lost CAS | **Rejected.** Mixing regimes lets ticket holders advance the index past published data, so CAS-path peers see spurious "empty". It was worst in split at 4 threads (~13 Mops/s). |
| E3 | CAS only, retrying immediately after a lost CAS (tests H2) | **Rejected.** Balanced at 4 threads got *worse* (17 vs 23 Mops/s). H2 is false and H1 confirmed: contention on the CAS itself is the problem. |
| E4 | Rotated A/B including a "refactor only" build (CAS semantics + the new `claim_*`/`publish`/`take` helpers) | Found a **~25% single-thread regression caused by the refactor itself**, not by tickets: after the claiming RMW (a compiler barrier), recomputing `slots_[pos & mask_]` forced two dependent reloads onto the critical path. Fixed by passing the claimed slot through. |
| E5 | Gated ticket: peek whether the slot looks ready before taking a ticket | **Rejected.** Slowest single-thread variant (~70 Mops/s, extra loads on every op). It also changes semantics: a blocking `pop()` on an empty queue no longer reserves a position. |

## Decision
- **Blocking `push`/`emplace`/`pop` use tickets; `try_push`/`try_emplace`/`try_pop` use
  the CAS claim.** Both share the slot-sequence protocol and interoperate; two new unit
  tests and one stress test cover the interplay.
- **Known trade-off, documented in the header:** in the 2-producer/2-consumer pipeline
  (split, 4 threads), ticket-holding consumers poll the exact slots the producers are
  about to write, which costs a cache-line transfer per element. In that configuration
  the CAS path's backoff batches better. Callers who want that behaviour can use
  `try_*` with their own backoff.
- The pass-the-slot fix from E4 is kept. It benefits both claim paths.

## Final results (rotated A/B, flux queue only, median of 4 rounds)
`cas_main` = the queue as merged in phase 3; `ticket_final` = this phase.

| workload | threads | cas_main Mops/s | ticket_final Mops/s | change | p99 cas_main | p99 ticket_final |
|---|---|---|---|---|---|---|
| balanced | 1 | 103.7 | 90.5 | 0.87× | 45 ns | 34 ns |
| balanced | 2 | 78.9 | 80.3 | 1.02× | 192 ns | 91 ns |
| balanced | 4 | 21.2 | 45.7 | **2.16×** | 1242 ns | 190 ns |
| balanced | 8 | 9.9 | 31.9 | **3.22×** | 10242 ns | 319 ns |
| split | 2 | 84.7 | 70.6 | 0.83× | 66 ns | 93 ns |
| split | 4 | 88.2 | 35.5 | 0.40× | 1135 ns | 263 ns |
| split | 8 | 26.0 | 35.1 | 1.35× | 5938 ns | 286 ns |

Reading: under same-kind contention (balanced at 4–8 threads, split at 8 threads)
throughput rises 1.35–3.2× and p99 falls 4–32×. The costs are about 13% at one thread and
the documented split-at-4-threads pipeline case. In that case the queue still beats the
mutex baseline (~15 Mops/s). Split at 2 threads is the noisiest configuration: an earlier
rotated run measured 58 vs 99 Mops/s there, the other way round.

## Tooling added
- `scripts/ab_compare.py`: rotated A/B driver for any number of `flux_bench_queue`
  builds (see [kt/benchmarking.md](../kt/benchmarking.md#comparing-two-builds)).

## Verification
- 86 tests (3 new: ticket/CAS interplay), release and debug, all pass. MPMC stress soak
  passes at `FLUX_STRESS_SCALE=5` ×3.
- CI: GCC/Clang × release/TSan/ASan, MinGW.
