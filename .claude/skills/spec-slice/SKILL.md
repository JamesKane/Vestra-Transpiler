---
name: spec-slice
description: Implement one Vestra ROADMAP or SPEC_GAPS item (a spec rule, "§N") end to end in the bootstrap and the self-hosted compiler, with fixtures, the gate, and one commit. Use when asked to "take the next ROADMAP item", "implement §N", "close gap X", or to continue the slice loop.
---

# spec-slice

One slice is one commit: a spec rule implemented in the bootstrap (`src/`,
`include/vestra/`) and, where the self-hosted compiler covers that phase, in
`selfhost/*.vst`, held to byte-identical output. This is HANDOFF.md's "How a
slice proceeds" with the details that are easy to get wrong.

## 1. Pick the item

- Take the top item of the earliest ROADMAP section that isn't blocked
  (ROADMAP, "Working with this file"), unless the user named one.
- If SPEC_GAPS lists it, read its entry: the kind (unsound, missing, weaker,
  divergent) and the probe that showed it.
- Items too big for one session ship as self-contained slices; the item stays
  in ROADMAP until its last slice lands.
- Decisions inside the slice: take the option with the least prework, the
  user's standing policy. Record the choice in the commit body. Ask only if
  the choice changes the language itself (the spec text) or the
  ROADMAP's "Decisions needed".

## 2. Read the rule in the governing document

- Core language: `VESTRA_DRAFT.md` (Draft 3.2). Sections are `## N.` and
  `### N.M`: `grep -n '^##* 19\.6 ' VESTRA_DRAFT.md`.
- Bare metal: `VESTRA_ANNEX_A.md`, headed `## §N.M` and a title (`grep -n "^## §14\.5" VESTRA_ANNEX_A.md`). It **supersedes**
  `VESTRA_DRAFT_3_3.md` and `VESTRA_DRAFT_3_4.md`; never cite or read rules
  from those two. Where the annex and the core both define a section, the
  annex's text is the newer.
- Read the whole section and any section it cites (§19 "Formal semantics"
  usually holds the precise rule behind a chapter's prose).

## 3. Probe the reference

Write a tiny program in the scratchpad and read the bootstrap's output
byte-exactly (`cat -e`, `diff`):

```
build/debug/vestra check probe.vst
build/debug/vestra build probe.vst -o OUT && cat OUT/probe.cpp
```

Read the bootstrap function that produces the output. For self-hosting work
`src/` is the spec, and each lowering or diagnostic has one owner.

## 4. Implement

- Front-end rule: implement it in the bootstrap and in `selfhost/sema.vst`
  (or `codegen.vst`) together.
- `parser.vst`, `sema.vst` and `codegen.vst` each carry **their own copy of
  the lexer and parser**. A front-end change goes into all three.
- Before adding a helper to a `.vst`, grep for it: `dotsToSlashes`,
  `tyArrayElem`, `intToStr`, `containsSub` and others exist, and a duplicate
  fails the build.
- Re-read HANDOFF's "Traps when writing Vestra-in-Vestra" before writing
  Vestra (one-expression match arms, no `?:`, reserved names, `byteAt` is
  `UInt8`, exclusivity on `env.<field>`).
- Generated text must not depend on hashing: emit in declaration order,
  never by iterating an `unordered_map`.

Iterate on the self-hosted binary directly:

```
(cd build/debug && ctest -R "e2e_selfhost_codegen_(compile|transpile)")
diff <(build/debug/_e2e/vgen FILE.vst) <(build/debug/vestra build FILE.vst -o OUT && cat OUT/FILE.cpp)
```

(`vsema` and `vparse` build the same way under `build/debug/_e2e/`.)

## 5. Fixtures

- Sema: `tests/e2e/sema/<stem>_ok.vst` and `<stem>_bad.vst`. Codegen:
  `tests/e2e/codegen/cg_<stem>.vst` (`cgh_` for header-only cases).
- The first line cites the rule: `// §19.6 a path that doesn't panic still
  owes its linear values a consumer.` This comment is the only link from
  spec to test, so make it name the section and say the rule.
- Wire the stem into `tests/CMakeLists.txt`:
  - sema: the `foreach(prog ...)` list after `set(sema_grep ...)`. A new
    diagnostic family also needs its message pattern added to `sema_grep`
    (ERE; see the comment above it for quoting).
  - codegen: three lists, the `.cpp` differential, the `.hpp` differential
    ("Header (`.hpp`) differential"), and the compile check ("The selfhost
    differential compares the fixtures' C++ as text"). Append to the end of
    each; leave a stem out of the `.hpp` list only if it has no header tail.
- Keep each test's outputs on per-test paths: shared paths race under
  `ctest -j8`.
- A fixture's reference output must compile: a `Box`-owning value passed as
  a `read` parameter can't be moved, so such fixtures take `sink`.

## 6. Compare whole families

Fixtures miss things. Over the corpus, the spike, or line-deletion mutants of
a real file, the two compilers should report the same diagnostics for the
family you touched. Do this before the gate.

## 7. Gate

Run the `vestra-gate` skill. All of it must pass, and the sweep's divergent
lines must not grow.

## 8. Commit

- In the same commit: delete the item from ROADMAP, and its entry from
  SPEC_GAPS if listed (or narrow the entry if only part closed). Nothing
  moves to a "done" section; `git log` is the record.
- Stage explicit paths only: `git add src include tests selfhost examples
  ROADMAP.md SPEC_GAPS.md` or named files. Untracked spec drafts the user
  writes must never be staged. Check `git status` first: another session may
  be working in the same checkout, and its files are not yours to commit or
  to leave out silently; ask.
- Message: subject `area: behaviour (§N)`, where area is `sema`, `codegen`,
  `codegen, sema`, `selfhost sema`, `docs`, and so on; a body giving the
  rationale and how it lowers; the `Co-Authored-By:` trailer naming the
  active Claude model. Write it with `git commit -F FILE` or `-F -` and a
  quoted heredoc so backticks survive. No `--no-verify`, no force-push;
  work goes directly on `main`.

The `git-guard` hook in `.claude/settings.json` enforces the staging and
commit rules.

## 9. After the commit

- Append a short entry for the slice to the auto-memory file
  `project_dogfood_compiler.md` only if it records something the next slice
  needs (a parked family, a measurement trap). Keep it short: the file is
  already large and loaded every session.
- Report: the item, the commit hash, the gate table, and the next ROADMAP
  item. If the user has asked for continuous work, go on to it without
  asking.
