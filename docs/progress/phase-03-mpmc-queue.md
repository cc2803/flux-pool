# Phase 3: Lock-free MPMC ring buffer

**Status:** Done · **PR:** [#3](https://github.com/cc2803/flux-pool/pull/3) · **Branch:** `feat/mpmc-ring-buffer`

## Goal
`flux::mpmc_queue<T>`: a bounded multi-producer/multi-consumer FIFO with no locks,
cache-line padding against false sharing, and a documented memory order on every
atomic operation.

## Design summary
Vyukov's bounded MPMC queue. Each slot has an atomic `sequence`, and there are two
monotonically increasing 64-bit positions, `enqueue_pos_` and `dequeue_pos_`:

```
slot.sequence == pos            -> empty, ready for the producer of pos
slot.sequence == pos + 1        -> full, ready for the consumer of pos
slot.sequence == pos + capacity -> recycled, ready for the next lap
```

A producer claims `pos` with a CAS, constructs the element, and publishes it with a
**release** store of `pos + 1`. A consumer acquires that, moves the element out, and
recycles the slot with a **release** store of `pos + capacity`. The full table of memory
orders is in [kt/memory-ordering.md](../kt/memory-ordering.md).

## Key decisions
| Decision | Why |
|---|---|
| Each slot is `alignas(64)` | Producer N and producer N+1 write neighbouring slots at the same time; sharing a line would make them ping-pong it. |
| `enqueue_pos_`, `dequeue_pos_` and the read-only `mask_`/`slots_` each sit on their own line | Producers never invalidate the consumers' index line, and vice versa. A test asserts the layout. |
| Storage is a `union { T value; }` member | Gives explicit lifetime control with `construct_at`/`destroy_at` and needs no `reinterpret_cast` or `std::launder` (`-Wcast-align` clean). |
| Minimum capacity is 2, rounded up to a power of two | With 1 slot, "full for lap n" (n+1) equals "recycled for lap n+1" (n+capacity), so the states can't be told apart. A power of two makes `pos & mask` replace a modulo. |
| `max_capacity = 2^62` | Keeps the signed wrap-around difference `seq - pos` from ever overflowing. |
| `T` must be nothrow move-constructible and nothrow destructible (`mpmc_element` concept) | A claimed slot cannot be un-claimed, so the commit step must not throw. Types with throwing copy constructors still work: the element is built as a temporary **before** claiming, then moved in. |
| `detail::mpmc_queue_access` friend seam | Lets tests seed positions near `SIZE_MAX` to prove wrap-around correctness without a production API. |
| Documented progress guarantee | The queue is not formally lock-free: a thread pre-empted between claim and publish stalls the consumer of that one slot. The header says so explicitly. |

## ABA argument
The CAS targets are 64-bit counters that only ever increase; at 1 op/ns a wrap takes
about 584 years. A slot reused on a later lap carries a different sequence value, so a
stale thread's comparison fails and it reloads. Signed wrap-around differences keep the
queue correct even across the 2^64 boundary, which a test verifies.

## Issues found and fixed (caught by Clang in CI; GCC accepted both)
1. **Over-aligned elements were ill-formed.** `alignas(64)` on the slot is invalid when
   `alignof(T) > 64`, because an alignas weaker than the natural alignment is
   ill-formed. Fix: `slot_alignment = max(cache_line_size, alignof(T))`.
2. **Most-vexing parse in a test.** Inside `EXPECT_THROW`, `mpmc_queue<int>(x)` was
   parsed as a declaration. Fix: brace initialisation.

## Verification
- 19 functional tests: capacity rules, FIFO, full/empty, a failed rvalue push leaving
  the value intact, move-only, over-aligned and throwing-constructor types, exact-once
  destruction (including wrapped contents), the 2^64 wrap, cache-line layout, and an
  SPSC hand-off.
- CI: all 8 jobs green after the two fixes.
