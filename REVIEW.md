# LLVM Pipeline Review

Planning document for the LLVM backend. The migration era is over:
every Glulx routine builds direct IR, the direct backend is the
parser-state writer by default, the whole language is representable
(box, raw code bytes, bare code blocks included), and the optimization
pipeline runs on every routine. Construct coverage is done — and it
bought correctness, not speed. This document is about what comes next:
the three things that keep LLVM's passes from paying off, and the
removal work that clears the road.

Companions: `EXPLAIN.md` (single-writer mechanics, backend mixing),
`SERIOUSLY-WANT-TO-ONLY-GENERATE-IR-AND-NOT-USE-CLASSIC-FALLBACK.md`
(the full inventory of replay legs, reject paths, and per-opcode IR
contracts).

## Where the pipeline stands

Parsing builds every routine as an LLVM function in one module shared
by the whole compile. Each function runs `mem2reg, instcombine,
simplifycfg, loop-mssa(licm), gvn, jump-threading, dce, simplifycfg`
plus our legalization rewrite, then the plain-translator lowerer
(`llvm_lower.c`) turns it into Glulx instructions replayed through the
classic encoder (branch shortening, backpatch). The classic tree walk
no longer runs under the default: `code_generate` skips
`generate_code_from` while the direct backend is the parser-state
writer, running a diagnostics-only mirror walk
(`diagnose_code_from`, expressc.c) that reproduces exactly the user
errors and warnings the generation walk used to carry. Classic
generation still runs for error-recovery routines, rejects, and
`I6_LLVM_PARSER_WRITER=classic` — the fallback story is unchanged.
(Statement handlers' `assembleg_*` calls still execute but are
discarded no-ops at the capture stub; removing the calls themselves
bought nothing measurable.) The removal was pinned byte-identical with
identical diagnostics across the corpus in all three writer modes;
compile time was a wash — LLVM's passes dominate, the walk didn't.

And yet, measured by dynamic dispatch, direct output is currently
**behind** upstream's classic generator:

- optimization fixture: 601 dispatches direct vs 422 classic (pinned)
- cloak walk: 256,197 vs 164,995 upstream (+55%)
- Life: +24%; Advent: +61%

The passes are live but hemmed in on three sides. Those three issues
are the whole performance agenda.

## Issue 1 — the optimization horizon is one routine

Every source-level call lowers to an opaque `i6.callf*` with unknown
effects: a full barrier for globals and RAM, forced by Glulx semantics
as long as the callee is invisible. GVN and LICM stop dead at every
call, and IF code is call-dense — cloak's `Z__Region` alone is 17% of
all self-ops at ~9.5 ops per call, two of which are pure call/return
dispatch.

**The fix is devirtualization + inlining.** The one-module architecture
was built for exactly this: rewrite direct `i6.callf*(i6.sym)` call
sites into real IR calls between `i6fn.*` functions in the module and
let LLVM's inliner do the work. Inlining a callee dissolves its barrier
as a side effect — LLVM sees the actual global accesses instead of
assuming a full clobber — so this issue and Issue 2 partially collapse
into each other. Even without inlining, real IR calls let LLVM *infer*
function memory effects bottom-up, shrinking barriers at non-inlined
sites.

Plan:
1. Devirtualize `i6.callf*` sites whose callee is a known `i6.sym`
   routine marker (most calls in practice). Argument-count mismatch
   semantics (Glulx zero-fills missing args, drops extras) must be
   mirrored in the IR call's signature adaptation.
2. Switch the pass pipeline from per-function to module passes with the
   inliner enabled, gated by a cost model in Glulx dispatch terms —
   *not* LLVM's x86-flavored heuristics. Rank candidates by the dynamic
   attribution the benchmarks already print (calls × per-call
   overhead), starting with Z__Region-class helpers.
3. Recursion, `Replace`d routines, address-taken routines (stored to
   properties/globals) stay opaque calls — devirtualize only proven
   direct targets.

Lessons from the removed clone-and-link prototype are preserved in git
(`30f6990..a34522b`); the mistake to avoid repeating was hand-rolled
profitability with no measured cost model.

Prerequisite: a weighted per-opcode cost model (measured glulxe handler
costs fitted against whole-program timings), so the inliner trades
frame-setup savings against code growth in real units.

## Issue 2 — the effect ladder over-serializes

Everything LLVM cannot model natively is an opaque call, and its
declared memory effects are the entire license the optimizer has:

- pure: float/double math only
- readonly: `aload*`, searches, `gestalt`, `i6.deref`
- inaccessible-RW: RNG
- **everything else: full barrier** — all calls, all stream/glk output,
  `astore*`, stack ops, verbatims

The big lever here is Issue 1 (visible callees ⇒ inferred effects). The
independent improvements, in value order:

1. **Stream ops are full barriers only because of `@setiosys 1`**
   (filter mode routes every character through an arbitrary routine).
   A compile that can assume glk-only I/O could grade `streamchar`/
   `streamstr`/`streamnum` as "writes I/O state, never calls back into
   VM code", letting global/RAM accesses cross print statements — and
   print statements are everywhere. This needs a declared contract (a
   setting, or detection that the program never invokes iosys 1), not
   guesswork.
2. **`astore*` never calls back** — it could carry memory(readwrite)
   without the implied arbitrary-call clobber, ordering against loads
   and other stores but not against pure computation. Small but broad.
3. **The classification is correctness-critical and undertested.** A
   wrong entry reorders across a VM callback or an observable fault.
   Before widening any class, build focused tests: alias/callback
   traps, fault ordering, RNG-order.

Two pipeline-shape subitems live here as well:
- **Poison/undef discipline**: the lowerer resolves `undef`/`poison` to
  zero and treats `freeze` as a no-op — sound only if no pass lets
  LLVM-UB represent behavior Glulx defines. Division and shifts have
  explicit guards; prove the rest or reject poison-dependent values.
- **Unsigned-division canonicalization**: InstCombine rewrites `sdiv`
  to `udiv` for provably nonnegative dividends; Glulx has no unsigned
  divide, so the expansion costs several dispatches per site. Suppress
  the canonicalization at legalization.

## Issue 3 — the plain-translator lowering loses ground

Upstream's classic generator earns its numbers through emission
heuristics; our lowerer deliberately has none (settled policy: it
assigns slots, copies phi edges, fuses one shape — single-use same-block
compares into branches — and nothing else). Per-routine emitted counts
against what classic needed for the same fixtures show exactly where
translation loses:

- `Opt_BooleanTree` emits 15 where classic needed 5: condition-as-value
  materializes as copy/branch/copy chains (Glulx has no setcc)
- `Opt_SwitchShared` 19 vs 8: shared switch bodies duplicate edge copies
- `Opt_StoreFusion` 10 vs 7, `Opt_InductionSelect` 23 vs 13,
  `Opt_BranchLayout` 24 vs 13: store targeting, select expansion, and
  block layout each pay copies classic avoids

The policy stands — profitability lives at the IR level or in
legalization, not in the lowerer — so recovery means: better IR shapes
in (a legalization pass that sinks compares to their consumers, orders
blocks for fallthrough, and avoids value-form booleans where a branch
form suffices), plus at most *shape-local* lowerer fusions in the
spirit of the existing compare-branch fusion (e.g. compare-into-select,
store-into-destination instead of slot-then-copy). Every candidate gets
ranked by dynamic attribution on the cloak/Advent walks, not by static
counts — that rule has already prevented one wasted phase.

The `input=` metric is now the pre-optimization IR instruction count
(the classic front-end count died with the tree walk). It measures the
builder's verbosity, not classic's plan — cross-backend comparisons
need the pinned classic counts, as above.

One lesson from the tree-walk removal worth keeping: the classic walk
carried scattered user diagnostics (check_warn_symbol_type sites,
array-width warnings, strict-mode compile-time bounds checks,
system-function arity errors, `vivc_flag`), now mirrored in
`diagnose_code_from`. Any new diagnostic added to the Glulx half of
`generate_code_from` must be added to the mirror too — the
warnstress/errstress technique (a fixture firing every diagnostic,
old-vs-new log diff) is the way to verify.

## The road: removal work that clears these issues

### Next: remove the shadow stream and the classic-writer mode

The tree walk is gone; what gates this step is a broad wild-code sweep
(many titles, `I6_LLVM_PARSER_WRITER` default) showing the reject rate
is genuinely zero-or-actionable. Then delete the capture seam: shadow events, replay of
captured streams, `I6_LLVM_PARSER_WRITER`/`I6_LLVM_SHADOW`, the
parser-state cross-check, and the classic-writer suspension dance. What
must stay is the *encoding* replay — the lowerer feeds
`assembleg_instruction` through the event buffer so the classic
encoder's branch shortening and backpatching keep working. That leg is
load-bearing for the IR path itself.

Sequencing note: the wild-code sweep should precede this deletion, not
follow it — every reject found while the classic-writer escape hatch
still exists is a cheap bug report; afterward it is someone's broken
build.

## Measurement (unchanged doctrine)

Dynamic dispatch count is the primary metric: every VM instruction pays
fetch/decode/dispatch. `glulxe-counted` counts; `--opcode-histogram`
breaks down; `tests/attrib.py` joins a profiled run against a `$!asm`
trace for per-routine attribution. Rank all optimization work by
measured dynamic attribution, never static emitted counts.

Caveats that remain true:
- Count assertions must pair with backend-coverage assertions (a new
  reject silently removes its counts from aggregates).
- Fixture transcripts must never print raw object/routine/dictionary
  addresses; RAM layout shifts with code size.
- Baselines only from a clean build.

## Standing invariants

- **`jumpabs` across routines is unsupported under optimization**;
  lowers routine-locally as opaque noreturn, with a warning.
  `tests/complianceTest.nix` pins the accepted glulxercise failure set
  (1 jumpabs + 10 catch-token frame-layout checks) exactly.
- **Remaining rejects** (compile errors under the default writer):
  custom two-store opcode shapes, degenerate Z-only statements, and
  malformed tree shapes. `I6_LLVM_PARSER_WRITER=classic` restores
  graceful fallback and the parser-state cross-check.
- **Debug-file builds bypass the pipeline entirely** (sequence points
  do not survive reordering); Z-code is untouched by all of this.
- **Deferred emission**: every parse-time consumer of a routine address
  must resolve through the routine symbol (SYMBOL_MV). When touching
  emission order, hunt for reads of `symbols[].value` or pc-derived
  values between parse and end of pass — the bug class behind this
  branch's audit miscompiles.
- **Frame-layout exposure is out of contract**: catch tokens and raw
  code-byte blobs that hardcode slot offsets observe layouts that
  lowering legitimately changes.
- Track compiler peak RSS and compile time on the largest corpus game
  as first-class benchmark outputs (all IR lives to end of pass).
