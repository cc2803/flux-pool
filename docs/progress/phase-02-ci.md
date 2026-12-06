# Phase 2: Continuous integration

**Status:** Done · **PR:** [#2](https://github.com/cc2803/flux-pool/pull/2) · **Branch:** `ci/github-actions`

## Goal
Gate every pull request on formatting, warnings-as-errors builds with two compilers,
and the full test suite under ThreadSanitizer and AddressSanitizer + UBSan.

## Deliverable
`.github/workflows/ci.yml`, which runs 8 jobs on every PR and on every push to `main`:

| Job | Runner | What it checks |
|---|---|---|
| `clang-format` | ubuntu-24.04 | `clang-format --dry-run --Werror` on every tracked `.hpp`/`.cpp`, pinned to 23.1.1 |
| `linux / gcc-14 / {release,tsan,asan}` | ubuntu-24.04 | Build plus all tests per preset |
| `linux / clang-18 / {release,tsan,asan}` | ubuntu-24.04 | Same, with Clang |
| `windows / mingw-gcc / release` | windows-2022 + MSYS2 UCRT64 | Parity with the dev toolchain |

## Key decisions
- **Two compilers.** This paid off immediately: Clang caught two bugs in phase 3 that
  GCC accepted.
- **Sanitizer jobs run the whole suite**, including the stress tests and the benchmark
  smoke runs. Stress iteration counts drop automatically under sanitizers (see
  [kt/testing.md](../kt/testing.md)).
- **`concurrency: cancel-in-progress`.** Pushing again to a PR cancels the stale run,
  which saves minutes on a private repository.
- **Merge policy:** squash merge after all 8 checks are green. The squash commit message
  is written by hand to summarise the PR, so the history on `main` stays one clean commit
  per phase.

## Gotcha: sanitizers on Ubuntu 24.04 runners
Ubuntu 24.04 sets `vm.mmap_rnd_bits=32`, which collides with the fixed shadow-memory
layout of the TSan/ASan runtimes shipped with GCC 14 and Clang 18. The symptom is
`FATAL: ThreadSanitizer: unexpected memory mapping`. The workflow therefore runs
`sudo sysctl -w vm.mmap_rnd_bits=28` before the sanitizer jobs.

## Verification
- PR #2 was its own test: all 8 jobs passed on the first run.
