# Repository Guidance

## Documentation

There are exactly two documentation files. Do not add a third.

- `README.md` — durable information that stays true across optimization
  changes: project scope, build and usage instructions, architecture, how to
  run the tests and benchmarks, and stable limitations.
- `PLAN.md` — forward work only: the roadmap, open findings, invariants that
  constrain future changes, and measurement doctrine.

Rules:

- **Never put measured results in either file.** No benchmark counts, timings,
  percentages, opcode deltas, dispatch totals, or fallback tallies. They go
  stale immediately and are then worse than nothing. Measurements belong in
  the test scripts (as pinned assertions) or in the run output.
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
