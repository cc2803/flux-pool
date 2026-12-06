# Phase 4: MPMC stress suite

**Status:** Done · **PR:** [#4](https://github.com/cc2803/flux-pool/pull/4) · **Branch:** `test/mpmc-stress`

## Goal
Provoke each classic failure mode of lock-free queues under real contention, and run the
same tests under TSan and ASan in CI.

## Test map (`tests/test_mpmc_stress.cpp`)
| Failure mode | Test | How it detects the failure |
|---|---|---|
| Lost / duplicated items | `MpmcConservation/*` (9 topologies, 1P1C to 8P8C, capacity 2 to 4096) | Every item is tagged `(producer << 40) \| seq` and checked off once in a global table |
| Reordering | same | Each consumer checks that items from any one producer arrive in increasing order |
| ABA through slot reuse | `AbaHammerOnTwoSlotRing` | 8 threads push and pop through 2 slots, so each slot goes through hundreds of thousands of laps |
| ABA through pointer recycling | `RecycledPointersAreNeverHandedOutTwice` | 4 nodes, 8 threads; an `owned.exchange(true)` flag catches double hand-out |
| 2^64 wrap under load | `PositionWrapAroundUnderContention` | Positions seeded 1000 below `SIZE_MAX` |
| Full/empty races | `NonBlockingOperationsAtFullEmptyBoundary` | try-ops only, on a 2-slot ring; push and pop sums must match |
| Data races / torn publication | `PayloadsAreNeverTorn` | 64-byte payloads written with plain stores; all 8 words must agree |
| Lifetime | `ElementLifetimesBalanceUnderContention` | Instrumented `tracked` type: constructions equal destructions after the queue is destroyed with leftovers |
| Ownership | `MoveOnlyOwnershipTransfersCleanly` | `unique_ptr` payloads; ASan catches leaks and double frees |
| Observer bounds | `SizeApproxStaysWithinBoundsUnderContention` | `size_approx()` never exceeds the capacity |

## Design notes
- **Non-atomic witnesses.** `RecycledPointers…` increments a plain `uint64_t` inside each
  node. The increment is safe only because the queue's release/acquire hand-off orders
  successive owners, so TSan reports a race if the queue's ordering is wrong. Tests are
  deliberately written so that a missing edge becomes a TSan error.
- **Termination without a contended counter.** Consumers stop once all producers are
  done *and* a final drain finds nothing. Once every push has been published, an empty
  result is definitive.
- **Iteration scaling.** Counts come from `flux::test::scaled(base)`:
  `FLUX_STRESS_SCALE` overrides the factor, and it defaults to 0.1 under sanitizers.
- `std::latch` releases all threads together to maximise contention.

## Issues found and fixed
- `-Wshadow` fired on GoogleTest's `INSTANTIATE_TEST_SUITE_P` name generator: the macro
  already declares a parameter named `info`. The lambda parameter was renamed to
  `param_info`.

## Verification
- Release: 17/17 pass in 2.4 s. Soak with `FLUX_STRESS_SCALE=10`: 17/17 in 18.6 s.
- CI: green under TSan and ASan+UBSan with both compilers.
