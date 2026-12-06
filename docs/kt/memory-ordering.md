# Memory ordering reference

This guide catalogues every atomic operation in the library: the memory order it uses,
the operation it pairs with, and why that order is sufficient. The authoritative
comments sit next to each operation in the headers; this guide is the map.

## Vocabulary (C++ memory model, in brief)
- **relaxed**: the operation is atomic, but orders nothing else. Use it when the value
  alone matters (counters, arbitration) and no other data rides on it.
- **release (store) / acquire (load)**: if an acquire load reads the value written by a
  release store, everything the writer did before the store *happens-before* everything
  the reader does after the load. This is how data is **published**.
- **acq_rel**: both halves at once, for read-modify-write operations.
- **seq_cst**: acquire/release plus a single global order **S** over all seq_cst
  operations. It is only needed for **store→load ordering across two different
  variables**, the Dekker / store-buffering pattern, which acquire/release cannot
  express.

The general recipe used throughout:

| Purpose | Order |
|---|---|
| Deciding *who* owns a slot or element (CAS on an index) | relaxed |
| Publishing data to another thread | release store → acquire load |
| "I announced X, now I read Y" while the other side does the reverse | seq_cst (ops or fences) |
| Statistics / snapshots | relaxed |

## `mpmc_queue`

| Operation | Order | Pairs with | Why |
|---|---|---|---|
| ctor: `slot.sequence.store(i)` | relaxed | — | Not shared yet; whatever later shares the queue (thread start, mutex, …) provides happens-before. |
| `enqueue_pos_.load` / `dequeue_pos_.load` (starting guess) | relaxed | — | Only a hint. Correctness comes from the slot's sequence check and the CAS. |
| producer `slot.sequence.load` | **acquire** | consumer's recycle store | The previous occupant was moved out and destroyed before we construct into the same storage. |
| `enqueue_pos_.compare_exchange_weak` | relaxed / relaxed | — | Only arbitrates which producer owns `pos`; publishes nothing. |
| producer `slot.sequence.store(pos + 1)` | **release** | consumer's sequence load | Publishes the constructed element. |
| consumer `slot.sequence.load` | **acquire** | producer's publish store | The element's construction is visible before we read it. |
| `dequeue_pos_.compare_exchange_weak` | relaxed / relaxed | — | Arbitration only. |
| consumer `slot.sequence.store(pos + capacity)` | **release** | producer's sequence load | Our move-out and destruction happen-before the next lap's construction. |
| **ticket** `enqueue_pos_.fetch_add(1)` (blocking `push`) | relaxed | — | Only reserves a position; it always succeeds and publishes nothing. |
| ticket wait: `slot.sequence.load` until `== pos` | **acquire** | consumer's recycle store | Same role as the CAS path's acquire. A slot's sequence only advances through the awaited value, so the wait cannot miss it. |
| **ticket** `dequeue_pos_.fetch_add(1)` (blocking `pop`) | relaxed | — | Reservation only. |
| ticket wait: `slot.sequence.load` until `== pos + 1` | **acquire** | producer's publish store | The element is visible before it is moved out. |
| `size_approx()`: loads of both positions | acquire | — | Keeps the two reads in order. The result is still a clamped estimate. |
| dtor: loads | relaxed | — | Exclusive access is a precondition; the caller's join or lock already synchronised. |

Why a relaxed CAS (or fetch_add) is enough: the slot's `sequence` carries all the synchronisation.
The CAS answers only "is this position mine?". A producer that wins the CAS already
acquired the slot's prior state through the sequence load just before it.

## `work_stealing_deque`

| Operation | Order | Pairs with | Why |
|---|---|---|---|
| ring slot load/store | relaxed | — | Ordered by the top/bottom protocol. Atomicity only makes the benign steal-vs-overwrite race well-defined. |
| push: `bottom_.load` | relaxed | — | Only the owner writes `bottom_`. |
| push: `top_.load` | **acquire** | thief's CAS on `top_` (its release half) | Once we see `top` advanced, the thief's read of that slot happened before our overwrite after wrap-around. |
| push: `ring_.load` | relaxed | — | Only the owner writes `ring_`. |
| push: `bottom_.store(b + 1)` | **release** | thief's seq_cst load of `bottom_` | Publishes the element, and after a grow, the new ring's contents. |
| grow: `ring_.store(new)` | **release** | thief's acquire load of `ring_` | Thieves that pick up the new ring also see the copied elements. |
| pop: `bottom_.store(b)` then `top_.load` | **seq_cst**, **seq_cst** | thief's seq_cst `top`/`bottom` loads | Dekker handshake: either the owner sees the thief's claim, or the thief sees the reduced bottom. Replaces the paper's seq_cst fence. |
| pop: last-element CAS on `top_` | seq_cst / relaxed | thieves' CAS | Decides the winner for the final element within order S. |
| pop: restore `bottom_` | relaxed | — | Owner-private once the outcome is decided. |
| steal: `top_.load` then `bottom_.load` | **seq_cst**, **seq_cst** | owner's pop | The thief's half of the handshake. seq_cst implies acquire, so it also synchronises with push's release. |
| steal: `ring_.load` | **acquire** | grow's release | See grow. |
| steal: CAS on `top_` | seq_cst / relaxed | owner's pop CAS, other thieves | Claims the slot. Its release half orders the slot read before any later overwrite. |
| `size_approx()` | relaxed | — | Statistical snapshot. |

**Deviation from Lê et al.** The paper uses stand-alone fences
(`fence(release)` in push, `fence(seq_cst)` in pop and steal). ThreadSanitizer cannot
model fences, so each one is folded into the neighbouring access. The result is strictly
stronger and identical in cost on x86-64.

## `detail::event_count`

| Operation | Order | Why |
|---|---|---|
| `waiters_.fetch_add` (`prepare_wait`) | relaxed | The fence that follows provides the ordering. |
| `atomic_thread_fence` (`prepare_wait`) | **seq_cst** | Waiter half of the store-buffering handshake: registration before the re-check. |
| `epoch_.load` (`prepare_wait`) | acquire | If it sees a notifier's bump, the work that notifier published is visible to the re-check. |
| `atomic_thread_fence` (`notify`) | **seq_cst** | Notifier half: the publication (queue push) before reading `waiters_`. |
| `waiters_.load` (`notify`) | relaxed | Ordered by the fence. |
| `epoch_.fetch_add` (`notify`) | release | Pairs with the waiter's acquire load and wait. |
| `epoch_.wait(key)` | acquire | Work published before the bump is visible after waking. |
| `waiters_.fetch_sub` | relaxed | A counter only. |

**Why fences here, when the rest of the library avoids them?** The two sides touch
*different* variables: the notifier writes the queue and reads `waiters_`, and the
waiter writes `waiters_` and reads the queue. The queue's own operations are not
seq_cst, so only a pair of seq_cst fences can forbid both sides missing each other. TSan
does not need to see these fences: no data happens-before edge depends on them. Data
always flows through the queues' release/acquire.

**Why no wakeup is lost.** Case 1: the waiter's fence comes first in order S. Then the
notifier sees `waiters_ > 0`, bumps the epoch and notifies. A waiter that read its key
before the bump does not block, because `atomic::wait` returns as soon as the value
differs. Case 2: the notifier's fence comes first. Then the waiter's re-check sees the
published work and cancels.

## `thread_pool`

| Operation | Order | Why |
|---|---|---|
| `pending_.fetch_add` (schedule) | relaxed | Sequenced before the publishing push. The task's own decrement happens after it is popped, so the counter never under-counts unfinished tasks. |
| `pending_.fetch_sub` (rollback when a push throws) | relaxed | The task was never published. |
| `pending_.fetch_sub` (task done) | **release** | Publishes the task's side effects. RMWs extend the release sequence, so the decrement to zero carries every earlier task's effects. |
| `pending_.load` / `wait` (`wait_idle`) | **acquire** | Pairs with the release decrements. |
| `stopping_.store(true)` | release | Pairs with the workers' acquire load. Ordering against the sleepers check comes from the event_count fences. |
| `stopping_.load` (worker) | acquire | See above. |
| `pending_tasks()` | relaxed | Informational. |

## `backoff` / `cpu_relax`
`pause` (x86) and `yield` (ARM) are scheduling hints with **no** memory-ordering effect.
The fallback for unknown architectures is `atomic_signal_fence(seq_cst)`, a compiler-only
barrier that emits no instruction.
