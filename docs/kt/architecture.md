# Architecture

## Repository map
```
include/flux/                  the library (header-only, C++20, no dependencies)
  config.hpp                   cache-line size, sanitizer detection macros
  backoff.hpp                  cpu_relax(), backoff::spin()/snooze()
  mpmc_queue.hpp               bounded lock-free MPMC ring buffer
  work_stealing_deque.hpp      Chase–Lev deque (one owner, many thieves)
  detail/event_count.hpp       lost-wakeup-free parking for lock-free consumers
  thread_pool.hpp              work-stealing pool (uses all of the above)
  flux.hpp                     umbrella header
tests/                         GoogleTest suites, one executable per component
  support/                     test-only helpers (white-box access, lifetime tracker, stress scaling)
bench/                         benchmark harness (flux_bench_queue, flux_bench_thread_pool)
cmake/                         compiler options, sanitizers, package config template
docs/                          this documentation (progress/ = history, kt/ = how it works)
.github/workflows/ci.yml       CI: format check, GCC/Clang × release/TSan/ASan, MinGW
```

## Dependency graph
```
config.hpp ◄── backoff.hpp ◄── mpmc_queue.hpp ◄──────────┐
     ▲                                                    │
     ├──────── work_stealing_deque.hpp ◄──────────────── thread_pool.hpp
     └──────── detail/event_count.hpp  ◄─────────────────┘
```
Each header compiles on its own. Tests include exactly the headers they exercise, which
proves this.

## Components

### `flux::mpmc_queue<T>`
A bounded FIFO with any number of producers and consumers. Its capacity is rounded up to
a power of two (minimum 2).

```cpp
flux::mpmc_queue<Job> q(1024);
q.push(job);                      // blocks (spin, then yield) while full
if (q.try_push(job)) { ... }      // never blocks
Job j = q.pop();                  // blocks while empty
if (auto j = q.try_pop()) { ... } // std::optional<Job>
```
Blocking calls take a *ticket*: one `fetch_add` on the shared index, then they wait on
their own slot. Once a blocking call holds a ticket it is committed and returns only when
its slot is served. `try_*` calls claim with a CAS and never commit to anything. See
[phase 8](../progress/phase-08-contention-tuning.md) for why the two paths differ.

Requirements on `T`: nothrow move-constructible and nothrow destructible. Types whose
copy constructor can throw still work, because the copy is made before a slot is
claimed. See [phase 3](../progress/phase-03-mpmc-queue.md).

### `flux::work_stealing_deque<T>`
```cpp
flux::work_stealing_deque<Task*> d;  // T: trivially copyable, lock-free atomic
d.push(t);           // owner thread only; grows as needed
auto a = d.pop();    // owner only; LIFO
auto b = d.steal();  // any thread; FIFO; nullopt = empty or lost a race
```

### `flux::thread_pool`
```cpp
flux::thread_pool pool;                         // hardware_concurrency workers
auto f = pool.submit([](int x) { return x * 2; }, 21);
pool.post([] { /* fire and forget */ });
pool.wait_idle();                               // all scheduled work done and visible
```
Data flow:
```
external thread ── submit/post ──► injector (mpmc_queue<task*>, bounded)
worker thread   ── submit/post ──► its own work_stealing_deque<task*>

worker loop: own deque ─► injector ─► steal from random victim ─► spin ─► park (event_count)
             (every 61st task: injector first, so external work is never starved)
```
Options (`thread_pool_options`): `threads`, `injection_capacity` (default 4096),
`local_capacity` (initial deque size, default 256), `on_exception` (handler for
exceptions escaping `post()`ed tasks).

Rules for users:
- Do not destroy the pool while *external* threads are still submitting. Tasks running
  inside the pool may keep submitting; the destructor drains that work.
- Do not block on a `future` from inside a pool task unless you know another worker can
  run the task you are waiting for. `wait_idle()` called from a worker throws
  `std::logic_error` instead of deadlocking.

## Cross-cutting design rules
1. **Every atomic operation carries a comment** saying why its memory order is
   sufficient and which operation it pairs with. The full catalogue is in
   [memory-ordering.md](memory-ordering.md).
2. **Separate the hot fields of different writers.** Anything written by different
   threads gets its own cache line: `alignas(flux::cache_line_size)`, 64 by default and
   overridable with `-DFLUX_CACHE_LINE_SIZE=128`.
3. **No stand-alone fences unless unavoidable**, because TSan cannot model them. The only
   fences in the library are in `event_count`, and they are not needed for any data
   edge.
4. **Commit steps are `noexcept`.** Once a slot or position is claimed, nothing may
   throw.
5. **Backoff semantics.** `spin()` after losing a race (never yields). `snooze()` while
   waiting on a peer (escalates to `yield()`).
