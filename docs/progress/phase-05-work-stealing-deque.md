# Phase 5: Chase–Lev work-stealing deque

**Status:** Done · **PR:** [#5](https://github.com/cc2803/flux-pool/pull/5) · **Branch:** `feat/work-stealing-deque`

## Goal
The per-worker queue for the thread pool. The owner pushes and pops at the bottom
(LIFO, cache-hot); thieves steal from the top (FIFO, oldest and usually largest work).

## Design summary
Chase & Lev's dynamic circular deque (SPAA 2005), using the C11 memory orderings proven
correct by Lê, Pop, Cohen and Zappa Nardelli (PPoPP 2013). Indices are signed 64-bit
(`bottom - 1` can be −1). The ring doubles when full. Full ordering table:
[kt/memory-ordering.md](../kt/memory-ordering.md#work_stealing_deque).

## Key decisions
| Decision | Why |
|---|---|
| The paper's stand-alone fences are folded into the adjacent operations | ThreadSanitizer does not model `atomic_thread_fence`. `fence(release); store(relaxed)` becomes `store(release)`. `store; fence(seq_cst); load` becomes a seq_cst store plus a seq_cst load. The result is strictly stronger, TSan can see every edge, and on x86-64 it costs the same. |
| Slots are `std::atomic<T>` accessed with relaxed ordering | A thief may read a slot the owner is overwriting; the thief's CAS then fails and it discards the value. Atomics make that benign race well-defined instead of undefined behaviour. This requires `T` to be trivially copyable and lock-free (the `deque_element` concept); the pool stores `task*`. |
| Retired rings are kept until destruction | Thieves may still be reading an old ring after a grow. Because capacity doubles, all retired rings together are smaller than the live one, so no hazard pointers or epochs are needed. |
| `top_`, `bottom_` and `ring_` each sit on their own cache line | Thieves write `top_` and the owner writes `bottom_`. |
| `steal()` returns `nullopt` both for empty and for a lost race | Callers (the pool) simply try another victim. A lost race means someone else made progress. |

## Issues found and fixed
- The deque header was committed without running clang-format. It was caught before the
  PR opened and fixed with a follow-up `style(deque)` commit (the CI format gate would
  have failed). Lesson: run the formatter on every touched file before committing; see
  [kt/workflow.md](../kt/workflow.md).

## Verification
- 12 tests: LIFO/FIFO semantics, pop/steal meeting in the middle, growth (including a
  wrapped live range), owner vs 1 and vs N thieves with exact-once accounting, growth
  while thieves steal (initial capacity 1, bursts of 4096), the contended last-element
  race, and payload publication through stolen pointers.
- Release run plus a 5× soak pass. CI: green on all 8 jobs.
