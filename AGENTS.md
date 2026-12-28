# Repository Guidance

## Project Stance

This is an academic fork: its generated code is still generally worse than
upstream's. Do not preserve mergeability with upstream Inform 6, in either
direction. Judge a change only by whether it makes this repository better, and
freely delete or restructure inherited code that no longer earns its place.
Upstream remains the behavioral reference that tests compare against.

## Documentation

There are exactly two documentation files. Do not add a third.

- `README.md` — durable information that stays true across optimization
  changes: project scope, build and usage instructions, architecture, how to
  run the tests, and stable limitations.
- `PLAN.md` — forward work only: the roadmap, open findings, invariants that
  constrain future changes, and measurement doctrine.

Rules:

- **Never put measured results in either file.** No benchmark counts, timings,
  percentages, opcode deltas, dispatch totals, or fallback tallies. They go
  stale immediately and are then worse than nothing. Measurements belong in
  the output of a benchmark run.
- **Delete finished work; do not archive it.** When an item in `PLAN.md` is
  done, invalidated, or verified, remove it outright. Git is the record. The
  same goes for stale comments in source.
- Keep exact test expectations in the test scripts, not in the docs.
- Avoid source line references in documentation; file-level pointers only.
  Line numbers go stale faster than they help.
- Distinguish current behavior from historical claims explicitly, and verify
  any file reference after code moves.

## Optimization Direction

- Prefer generic, deterministic optimization rules and explicit target cost
  models.
- Prefer pathwise non-worsening CFG transformations when branch frequency is
  unknown. Do not treat operand shape as evidence of runtime likelihood.
- Rank optimization work by measured dynamic attribution, never by static
  emitted instruction counts.

## Tests and Benchmarks

- Tests here check correctness only. Do not add instruction-count limits,
  timing limits, or other performance bounds that can fail a test or build.
- Measure performance with the separate `if6-bench` repository, overriding its
  `inform6-llvm` input with this working tree (command in README.md). Add new
  benchmarks there. Compare the results and reason about them; do not pin them.
