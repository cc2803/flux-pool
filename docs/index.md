# flux-pool documentation

flux-pool is a header-only C++20 library with three concurrency primitives and a
benchmark harness:

| Component | Header | One-line summary |
|---|---|---|
| `flux::mpmc_queue<T>` | `include/flux/mpmc_queue.hpp` | Bounded lock-free multi-producer/multi-consumer FIFO ring buffer |
| `flux::work_stealing_deque<T>` | `include/flux/work_stealing_deque.hpp` | Unbounded Chase–Lev deque: one owner, many thieves |
| `flux::thread_pool` | `include/flux/thread_pool.hpp` | Work-stealing pool built on the two structures above |

The documentation is split into two folders:

- **[`progress/`](progress/index.md)**: a phase-by-phase engineering log. Each phase records
  what was built, why each decision was made, what broke and how it was fixed, and how
  the result was verified. Read it to understand how the project got here.
- **[`kt/`](kt/)**: knowledge-transfer guides, organised by topic. Read them to understand
  how the project works today.

## Suggested reading order for a newcomer

1. [kt/architecture.md](kt/architecture.md): components, file map, data flow, public API.
2. [kt/memory-ordering.md](kt/memory-ordering.md): every atomic operation and why its
   memory order is sufficient. This is the core of the project.
3. [kt/testing.md](kt/testing.md): how correctness is established (unit, stress,
   sanitizers) and how to run it.
4. [kt/benchmarking.md](kt/benchmarking.md): methodology, how to run, how to read the numbers.
5. [kt/build-and-ci.md](kt/build-and-ci.md): CMake options, presets, CI matrix, known gotchas.
6. [kt/workflow.md](kt/workflow.md): branching, commits, PRs and the definition of done.
7. [progress/index.md](progress/index.md): the history, phase by phase.
