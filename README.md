# flux-pool

[![CI](https://github.com/cc2803/flux-pool/actions/workflows/ci.yml/badge.svg)](https://github.com/cc2803/flux-pool/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)
![Header-only](https://img.shields.io/badge/header--only-yes-brightgreen)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)

Lock-free queues and a work-stealing thread pool for C++20. Header-only, with no
third-party dependencies.

| Component | Description |
|---|---|
| `flux::mpmc_queue<T>` | Bounded multi-producer, multi-consumer FIFO ring buffer |
| `flux::work_stealing_deque<T>` | Unbounded Chase–Lev deque with one owner and any number of thieves |
| `flux::thread_pool` | Work-stealing thread pool built on the queue and the deque |

## Features

- **Fast under contention.** 1.7–3.7× the throughput of `std::mutex` + `std::queue` from
  1 to 8 threads, with p99 latency below 0.6 µs in every configuration measured.
- **Blocking and non-blocking operations.** `push`/`pop` wait for space or data;
  `try_push`/`try_pop` return immediately.
- **Broad element support.** Move-only and over-aligned types work, as do types whose
  copy constructor can throw.
- **Cache-aware layout.** Slots and contended indices are padded to separate cache lines.
- **Backpressure and clean shutdown.** The pool bounds external submissions, parks idle
  workers, and finishes all queued work before it is destroyed.
- **Sanitizer-tested.** The full test suite runs under ThreadSanitizer, AddressSanitizer
  and UndefinedBehaviorSanitizer with both GCC and Clang.

## Usage

### Thread pool

```cpp
#include <flux/thread_pool.hpp>

flux::thread_pool pool;  // one worker per hardware thread

auto answer = pool.submit([](int x) { return x * 2; }, 21);  // std::future<int>
pool.post([] { /* fire and forget */ });

pool.wait_idle();           // all scheduled work has finished
int result = answer.get();  // 42
```

Pass `flux::thread_pool_options` to configure the worker count, queue capacities and the
handler for exceptions thrown by posted tasks.

### MPMC queue

```cpp
#include <flux/mpmc_queue.hpp>

flux::mpmc_queue<int> queue(1024);  // rounded up to a power of two

queue.push(1);                      // waits while the queue is full
bool pushed = queue.try_push(2);    // returns false if the queue is full

int first = queue.pop();                       // waits while the queue is empty
std::optional<int> second = queue.try_pop();   // empty optional if the queue is empty
```

### Work-stealing deque

```cpp
#include <flux/work_stealing_deque.hpp>

flux::work_stealing_deque<int> deque;

deque.push(1);                            // owner thread only
std::optional<int> newest = deque.pop();  // owner thread only, LIFO
std::optional<int> oldest = deque.steal();  // any thread, FIFO
```

## Installation

flux-pool requires a C++20 compiler. The CMake integration requires CMake 3.25 or later.

**FetchContent**

```cmake
include(FetchContent)
FetchContent_Declare(flux_pool
    GIT_REPOSITORY https://github.com/cc2803/flux-pool.git
    GIT_TAG        main)
FetchContent_MakeAvailable(flux_pool)

target_link_libraries(my_app PRIVATE flux::flux)
```

**Installed package**, after `cmake --install <build-dir> --prefix <prefix>`

```cmake
find_package(flux_pool REQUIRED)
target_link_libraries(my_app PRIVATE flux::flux)
```

**Without CMake**, add `include/` to the include path and compile with
`-std=c++20 -pthread`.

### Supported platforms

| Platform | Compiler |
|---|---|
| Linux | GCC 14, Clang 18 |
| Windows | GCC (MinGW-w64 UCRT) |

Other C++20 toolchains, including MSVC and Apple Clang, are not currently tested.

## Benchmarks

Measured on an Intel Core i7-1255U (2 P-cores, 8 E-cores) running Windows 11, with
GCC 16.2 at `-O3`.

### Queue

Compared with a bounded `std::mutex` + `std::queue`. Throughput is in millions of
operations per second, counting each push and each pop, and is the median of 7 runs.

| Workload | Threads | flux | Mutex | Speedup | flux p99 | Mutex p99 |
|---|---:|---:|---:|---:|---:|---:|
| Balanced | 1 | 97.5 | 48.0 | 2.03× | 36 ns | 61 ns |
| Balanced | 2 | 47.1 | 19.7 | 2.39× | 112 ns | 83 ns |
| Balanced | 4 | 42.2 | 18.2 | 2.32× | 223 ns | 1.6 µs |
| Balanced | 8 | 19.1 | 11.1 | 1.72× | 599 ns | 23.3 µs |
| Split | 2 | 66.5 | 18.0 | 3.70× | 224 ns | 175 ns |
| Split | 4 | 37.9 | 14.0 | 2.70× | 419 ns | 499 ns |
| Split | 8 | 19.6 | 11.4 | 1.73× | 562 ns | 22.0 µs |

*Balanced*: every thread pushes, then pops. *Split*: half the threads produce and half
consume.

### Thread pool

Compared with a pool that shares one mutex-protected queue and a condition variable.
Throughput is in millions of tasks per second, median of 5 runs.

| Workload | Workers | flux | Mutex pool | Speedup |
|---|---:|---:|---:|---:|
| Fork-join | 1 | 8.35 | 5.70 | 1.47× |
| Fork-join | 2 | 9.20 | 3.31 | 2.78× |
| Fork-join | 4 | 12.30 | 1.91 | 6.46× |
| Fork-join | 8 | 10.46 | 1.09 | 9.59× |
| Independent | 1 | 7.58 | 5.00 | 1.52× |
| Independent | 2 | 5.18 | 3.40 | 1.52× |
| Independent | 4 | 2.31 | 0.78 | 2.97× |
| Independent | 8 | 3.29 | 0.26 | 12.65× |

*Fork-join*: tasks recursively spawn tasks inside the pool. *Independent*: a single
external thread submits every task.

Results vary with hardware, operating system and thermal conditions. Raw output is in
[`bench/results/`](bench/results), and the methodology is described in the
[benchmarking guide](docs/kt/benchmarking.md).

## Design

The thread pool combines the other two components: a shared MPMC queue receives work from
outside the pool, and each worker owns a deque for the tasks it spawns.

```mermaid
flowchart LR
    ext["External threads"] -->|"submit / post"| shared[("Shared<br/>MPMC queue")]

    shared -->|"pop"| w1["Worker 1"]
    shared -->|"pop"| w2["Worker 2"]

    w1 <-->|"spawn / pop newest"| d1[("Deque 1")]
    w2 <-->|"spawn / pop newest"| d2[("Deque 2")]

    w1 -.->|"steal oldest"| d2
    w2 -.->|"steal oldest"| d1
```

*Shown with two workers. Dashed arrows point to the deque being stolen from; every
worker can steal from every other.*

A worker looks for its next task in this order:

1. Its own deque, newest task first.
2. The shared queue.
3. Another worker's deque, oldest task first, starting from a random worker.

If all three are empty, it spins briefly and then sleeps until new work arrives. Workers
also check the shared queue first at regular intervals, so tasks they spawn themselves
cannot starve external submissions.

**Queue.** A ring buffer based on Dmitry Vyukov's bounded MPMC design. Each slot carries
a sequence number that tracks whether it is ready to be written or read, so producers and
consumers synchronise only on the slot they exchange. Blocking operations reserve a
position with a single atomic increment and wait on their own slot, which avoids
compare-and-swap retries under contention.

**Deque.** The Chase–Lev algorithm with memory orderings based on
[Lê et al., PPoPP 2013](https://doi.org/10.1145/2442516.2442524).

The [architecture](docs/kt/architecture.md) and
[memory-ordering](docs/kt/memory-ordering.md) guides cover the details.

## Usage notes

- Queue capacity is rounded up to a power of two, with a minimum of 2.
- Queue elements must be nothrow move-constructible and nothrow destructible. Deque
  elements must be trivially copyable and small enough for lock-free atomics.
- The queue uses no locks, but it is not lock-free in the strict formal sense: a thread
  suspended partway through an operation can delay access to the slot it holds.
- `push` and `pop` spin and then yield while waiting; they do not sleep. They cannot be
  cancelled, so use `try_push` and `try_pop` where a wait must be abandoned.
- Waiting on a future inside a pool task can deadlock if every worker is waiting.
- Stop submitting from external threads before destroying a pool.

## Building from source

Building the tests and benchmarks requires CMake 3.25 or later and Ninja. GoogleTest is
downloaded during configuration.

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release
```

| Preset | Purpose |
|---|---|
| `release` | Optimised build (`-O3`) |
| `debug` | Debug build |
| `tsan` | ThreadSanitizer (not available on Windows) |
| `asan` | AddressSanitizer and UndefinedBehaviorSanitizer (not available on Windows) |

Run the benchmarks from a release build:

```sh
./build/release/bench/flux_bench_queue
./build/release/bench/flux_bench_thread_pool
```

See the [build guide](docs/kt/build-and-ci.md) for all CMake options.

## Contributing

Issues and pull requests are welcome. Please format changes with the included
`.clang-format` and make sure the test suite passes. The
[testing guide](docs/kt/testing.md) explains how to run and extend the tests.

## License

flux-pool is released under the [MIT License](LICENSE).
