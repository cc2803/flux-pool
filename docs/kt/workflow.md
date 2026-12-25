# Engineering workflow

## Branches
One branch per phase or concern, cut from an up-to-date `main`:

| Prefix | For | Example |
|---|---|---|
| `chore/` | tooling, repository plumbing | `chore/build-system` |
| `ci/` | CI workflows | `ci/github-actions` |
| `feat/` | new library functionality | `feat/thread-pool` |
| `test/` | test-only changes | `test/mpmc-stress` |
| `bench/` | benchmark harness | `bench/harness` |
| `perf/` | performance work (always with before/after numbers) | `perf/ticket-blocking-ops` |
| `fix/` | bug fixes | — |
| `docs/` | documentation-only changes | `docs/knowledge-transfer` |

## Commits
Conventional-commit style, `type(scope): imperative summary`. Scopes include `queue`,
`deque`, `pool`, `core`, and others.
- Keep commits small and focused. Implementation and tests are usually separate commits
  within one PR, and each commit should build.
- The body explains **why**, not just what, and records alternatives that were rejected
  together with the evidence.
- Fixups found during review or CI get their own commit (`fix(queue): …`,
  `style(deque): apply clang-format`). They are squashed at merge time.

## Pull requests
Description template:
- **Summary**: what changed and the key design points.
- **Test plan**: a checklist of what was verified locally, plus the CI jobs expected to
  pass.
- Performance PRs include a before/after table produced with interleaved A/B runs (see
  [benchmarking.md](benchmarking.md)).

## Definition of done for a phase
1. Code formatted with clang-format 23.1.1, and warning-free under `-Werror` (GCC
   locally).
2. Release and debug test suites pass locally. Concurrency changes also pass a soak
   (`FLUX_STRESS_SCALE=5` or more, optionally `--gtest_repeat`).
3. **The phase document in `docs/progress/` is written or updated, the progress index is
   updated, and any affected KT guide in `docs/kt/` is updated, all in the same PR.**
4. All 8 CI jobs are green: format, GCC/Clang × release/TSan/ASan, MinGW.
5. Squash-merged with a hand-written squash message summarising the PR. The branch is
   deleted.

## Policies
- `main` only changes through PRs. The single exception was the bootstrap commit
  (phase 0), because an empty repository has no base branch.
- History on `main` is never rewritten.
- The root `README.md` is the public project page. Update it when the public API,
  supported platforms or reference benchmarks change.
