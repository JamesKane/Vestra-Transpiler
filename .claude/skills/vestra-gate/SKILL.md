---
name: vestra-gate
description: Run Vestra's pre-commit verification (build, ctest, the codegen corpus sweep, and the Vestra-POC spike when freestanding output changed) and report one pass/fail table. Use before every commit, at the end of a spec slice, or when asked to "run the gate", "verify", or "check nothing regressed".
---

# vestra-gate

The checks HANDOFF.md ("Verifying a change") requires before each commit, run
in order, stopping at the first that fails. Report the result as one table;
never call a change done on a partial run.

## 0. Baseline (once, before starting work)

The sweep compares against a baseline taken before the change. If
`build/sweep/before.txt` is missing or older than the work, take it on the
unchanged tree first:

```
./scripts/sweep_codegen_corpus.sh --build --report build/sweep/before.txt
```

If the tree is already changed and there is no baseline, say so in the
report rather than inventing one; offer to take it from `git stash` or a
clean worktree.

## 1. Build

```
cmake --build build/debug -j
```

Always `build/debug` (system CMake). Never `cmake-build-debug`: CLion's CMake
rejects `cxx_std_26`. If `build/debug` doesn't exist: `cmake --preset debug`.

## 2. Tests

```
(cd build/debug && ctest -j8)
```

Run it in the background or with a long timeout; it is the slowest local
step. On failure, rerun only the failing tests for their output:

```
(cd build/debug && ctest -j8 --rerun-failed --output-on-failure)
```

`e2e_selfhost_*_diff_*` failures are byte differences between the bootstrap
and the self-hosted compiler. Read the diff and say which side is the
reference (the bootstrap, `vestra`) before characterising it.

## 3. Corpus sweep

```
./scripts/sweep_codegen_corpus.sh --build --compare build/sweep/before.txt
```

Report **TOTAL DIVERGENT LINES** before and after, not just the identical-file
count: a file only flips when its last divergent family closes. Any example
the script flags (divergence grew, or stopped being identical) is a stop: it
is either a real gap the fixtures missed or a measurement problem, and both
need a look before committing.

## 4. The spike (only when freestanding output or the kernel surface changed)

Applies when the change touches `--no-libc` lowering, Annex A features, the
freestanding prelude, or anything under `tests/e2e/freestanding`. In
`../Vestra-POC`, which is **not a git repository**: copy any file you are
about to edit there to the session scratchpad first.

```
cd ../Vestra-POC
python3 tools/build.py     # kernel and user image
python3 tools/run.py       # boot on QEMU; needs preemptions > 0
python3 tools/test.py      # host IPC tests
python3 tools/flaws.py     # injected flaws: every one must be caught
```

## Report

| Step | Result | Detail |
|---|---|---|
| build | pass / FAIL | first error, file:line |
| ctest | N passed, M failed | failing test names |
| sweep | identical X/150, divergent lines A -> B | flagged examples |
| spike | pass / FAIL / not needed | which script failed, preemptions count |

State the commit (or "uncommitted tree") the gate ran on. If anything was
skipped, say which step and why.

Do not rerun a failing test until it passes, and do not loosen a sweep
baseline to make the compare pass: retake the baseline only on an unchanged
tree.
