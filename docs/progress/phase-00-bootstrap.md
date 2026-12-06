# Phase 0: Repository bootstrap

**Status:** Done · **Delivered:** commit `2987cc3`, pushed directly to `main`

## Goal
Set up an empty repository with the hygiene files that every later change relies on.

## Deliverables
| File | Purpose |
|---|---|
| `.gitignore` | Ignores build trees (`/build/`, `/out/`), `CMakeUserPresets.json`, IDE folders and scratch benchmark output |
| `.gitattributes` | `* text=auto eol=lf`: LF line endings in the repository and in working trees on every OS |
| `.editorconfig` | UTF-8, LF, 4-space indent (2 for YAML/JSON), final newline, trims trailing whitespace |
| `.clang-format` | LLVM base style, 100 columns, 4-space indent, left pointer alignment, regrouped includes (std → gtest → flux → local) |

## Decisions
- **Pushed straight to `main`.** A pull request needs a base branch, and an empty
  repository has none. This is the only commit that skips review; every later change
  goes through a PR.
- **LF everywhere.** The primary dev machine is Windows with `core.autocrlf=true`.
  Enforcing `eol=lf` in `.gitattributes` keeps diffs and the CI clang-format check stable
  across platforms.
- **The style is fixed before any code exists.** The `.clang-format` version used locally
  (23.1.1, the binary bundled with the VS Code C/C++ extension) is the same one pinned in
  CI (phase 2), so formatting is never a source of churn.
- `README.md` is intentionally not committed: it is the final review deliverable.
  It is listed in the local `.git/info/exclude`.

## Verification
- `git status` was clean after the commit. The files are inert; they are exercised by
  every later phase.
