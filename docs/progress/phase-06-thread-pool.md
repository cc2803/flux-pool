# Phase 6: Work-stealing thread pool

**Status:** Done · **PR:** [#6](https://github.com/cc2803/flux-pool/pull/6) · **Branch:** `feat/thread-pool`

## Goal
A work-stealing thread pool built on the project's own primitives, as the brief asks:
the MPMC ring buffer plus per-worker Chase–Lev deques.

## Architecture
```
external submit ──► injector: flux::mpmc_queue<task*> (bounded; backpressure when full)
                          │
worker i ─ own work_stealing_deque<task*> ◄── submit() called from inside worker i
   loop: local pop → injector pop → steal(random victim) → spin (backoff) → park
```
- Every `injector_check_interval` (61) tasks, a worker polls the injector **first**, so
  a worker that keeps refilling its own deque cannot starve external submissions. The
  period is a prime, so it doesn't line up with periodic task patterns.
- Victims are chosen with a per-worker xorshift64 so thieves spread out instead of all
  hitting worker 0.
- Tasks are heap-allocated, type-erased `detail::task` objects. The queues hold raw
  `task*`, which is trivially copyable as the deque requires, and ownership returns to a
  `std::unique_ptr` as soon as a worker dequeues one.

## Parking: `detail::event_count`
Idle workers must sleep, but work is published through lock-free queues, so there is no
mutex to pair with a condition variable. The eventcount protocol:

```
waiter:   waiters++ ; fence(seq_cst) ; key = epoch ; re-check queues ; wait(epoch != key)
notifier: publish   ; fence(seq_cst) ; if waiters: epoch++ ; notify
```

The fence pair is the store-buffering (Dekker) handshake: either the waiter's re-check
sees the work, or the notifier sees the waiter. When nobody sleeps, a submit costs one
fence plus a read of a read-shared line: no RMW and no syscall.

**TSan note.** GCC warns (`-Wtsan`) that TSan does not model fences. These fences only
order the wake-up handshake; every data edge goes through release/acquire operations
that TSan does see. The warning is therefore disabled for GCC TSan builds, with the
reason recorded in `cmake/FluxCompilerOptions.cmake`.

## API and guarantees
- `submit(f, args...) -> std::future<R>`: exceptions propagate through the future.
- `post(f)`: fire-and-forget; an exception goes to `thread_pool_options::on_exception`,
  or `std::terminate` if no handler is set (like `std::thread`).
- `wait_idle()`: a release decrement / acquire load on the pending counter makes every
  task's side effects visible on return. Task captures are destroyed *before* the
  decrement. Calling it from a worker throws `std::logic_error` instead of deadlocking.
- Destructor: drains everything, including tasks spawned while draining. The argument
  that this is safe is written out in `worker_main()`.
- A task running in pool A that submits to pool B lands in B's injector. The
  thread-local context records which pool owns the current thread.

## Verification
- 27 tests: event_count (including a ping-pong that deadlocks on any lost wakeup), API
  behaviour, worker identity, cross-pool routing, visibility after `wait_idle`, capture
  lifetime, destructor draining (including spawn-during-drain), fork-join, a parallel
  sum, backpressure with an 8-slot injector, park/unpark cycles, mixed submission, and
  rapid construct/destroy.
- Park/unpark, shutdown and event_count tests repeated 15× at `FLUX_STRESS_SCALE=3`:
  no hangs. CI: green on all 8 jobs, including TSan with both compilers.
