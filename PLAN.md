# Forward Plan

Everything in this file is work **not yet done**. When an item is finished,
invalidated, or verified, delete it — no strikethroughs, no "resolved"
sections, no history. Git is the record.

**This document carries no measurements** — no dispatch counts, percentages,
per-routine ceilings, fallback tallies, or profile shares. That is deliberate
and permanent: a number written here is a number nobody re-checks. Every item
below that talks about cost, ranking, or profitability means *measure it now*,
against the current build. Numbers live in pinned test assertions and in
benchmark run output, and nowhere else.

---

## Doctrine

Applies to every item below.

- **Dynamic dispatch count is the primary runtime metric.** Every VM
  instruction pays fetch/decode/dispatch. `glulxe-counted` counts;
  `--opcode-histogram` breaks it down; `tests/attrib.py` joins a profiled run
  against a `$!asm` trace for per-routine attribution.
- **Rank optimization work by measured dynamic attribution, never by static
  emitted counts.** Static counts have led this project down a dead end
  before; treat a static improvement as a hypothesis, not a result.
- **Count assertions must pair with backend-coverage assertions.** A new
  reject silently removes its counts from an aggregate.
- **Fixture transcripts must never print raw object, routine, or dictionary
  addresses.** RAM layout shifts with code size.
- **Baselines only from a clean build.**
- Prefer generic, deterministic optimization rules and explicit target cost
  models. Prefer pathwise non-worsening CFG transformations when branch
  frequency is unknown. Never treat operand shape as evidence of runtime
  likelihood.
- Neither existing static diagnostic is a target cost: `input=` is the
  pre-optimization IR instruction count (a measure of the builder's
  verbosity), and `emitted=` counts buffered lowerer events, not final
  encoded opcodes. See item 4.

## Invariants any change must preserve

1. One parser-state writer owns reachability and label-use decisions per
   compile.
2. A routine is wholly direct-lowered or wholly classic; no mixed instruction
   islands.
3. Source evaluation order is preserved even when leaf reads and subtree
   effects have different timing.
4. Native LLVM operations are used only when LLVM and Glulx semantics agree.
5. Backpatchable values remain symbolic until final layout, and branch targets
   remain symbolic until the classic transfer pass.
6. Opaque effect attributes conservatively include faults and callbacks.
7. Symbolic VM-stack values do not cross control-flow boundaries.
8. All optimized shapes are accepted or rejected before output replacement;
   lowering commits a complete validated product or nothing.
9. Phi edge copies implement parallel assignment.
10. Parameters retain the source-local calling convention.
11. Deferred routine addresses resolve through symbols, never parse-time PCs.
    When touching emission order, hunt for reads of `symbols[].value` or
    pc-derived values between parse and end of pass. This is a proven
    miscompile class here, not a theoretical one.
12. The classic encoder remains the sole owner of physical Glulx encoding and
    backpatching. Encoding replay is permanent; it is not migration
    machinery.
13. **Diagnostics stay mirrored.** The default writer skips the classic
    expression walk and runs `diagnose_code_from` (`src/expressc.c`) in its
    place. Any new diagnostic added to the Glulx half of `generate_code_from`
    must be added to the mirror too. Verify with the warnstress/errstress
    technique: a fixture that fires every diagnostic, old-vs-new log diff.

## The three performance limits

1. **The optimization horizon is one routine.** Every source-level call
   lowers to an opaque `i6.callf*` with unknown effects — a full barrier for
   globals and RAM, forced by Glulx semantics as long as the callee is
   invisible. GVN and LICM stop dead at every call, and IF code is
   call-dense.
2. **The effect ladder over-serializes.** Pure covers float math; readonly
   covers `aload*`, searches, `gestalt`, `i6.deref`; inaccessible-RW covers
   RNG; *everything else* is a full barrier — all calls, all stream/glk
   output, `astore*`, stack ops, verbatims.
3. **SSA-to-Glulx translation loses ground against upstream's classic
   generator**, which earns its numbers through emission heuristics. Value-form
   booleans, shared switch bodies, store targeting, select expansion, and block
   layout each pay copies classic avoids.

The sequence below deliberately does **not** start with limit 1. Correctness
hardening, a real target cost model, and target-aware SSA destruction come
first; interprocedural work is neither safe nor measurable until they exist.

---

## 1. Adversarial lowerer and effect tests

The repository has strong end-to-end coverage and no architectural tests. This
is the prerequisite for every later item.

- Build a lowerer harness that constructs LLVM dialect IR directly and asserts
  either a lowered event product or a Phase A rejection — without depending on
  source parsing or a particular optimizer version. Until the harness exists, a
  test-only API can construct a module and function, prepare routine context,
  invoke the lowerer, and inspect captured events.
- Force Phase B precondition failures, e.g. a malformed `catchtok`/`catchflag`
  relationship, and assert nothing reaches assembler state.
- An adversarial phi suite: swaps, cycles, critical-edge stubs, duplicate
  switch destinations, values live across non-layout edges.
- Focused tests that prove the pure / readonly / inaccessible-memory /
  full-barrier effect classes against callbacks, aliasing, observable faults,
  and RNG order. A wrong entry reorders across a VM callback or an observable
  fault; the classification is correctness-critical and currently untested in
  isolation.
- Make the classic-writer cross-check a first-class test gate. It is the only
  independent validator of the default parser-state model, and in default mode
  the cross-check is necessarily disabled because the globals *are* the model.

## 2. A verified LLVM dialect

The optimizer consumes a private dialect (`i6.g<n>` globals, `i6.sym`, opaque
`i6.<opcode>` calls with `.s`/`.br`/`.ss2` protocol suffixes, `i6.custom.*` and
`i6.raw.*` verbatims, `i6.deref`, `i6.stkpush`/`i6.stkpop`, `i6.catchtok`/
`i6.catchflag`, `i6.codebytes.<n>`). Its ABI is currently spread across producer
names, lowerer string parsers, opcode metadata accessors, flag constants,
effect lists, and emission switches in two modules. LLVM's type checker can
verify argument types but not the meaning of a form character or a store role.

Known unvalidated consumer assumptions to close:

- `i6.sym` is skipped during classification, but resolution unconditionally
  reads three constant integer operands.
- Global names are accepted by `i6.g` prefix and decoded with unchecked `atoi`.
- Verbatim form characters are counted selectively in Phase A while Phase B's
  switch has no invalid-character case.

Direction:

- Define one opcode/dialect descriptor schema: helper identity, operand roles,
  result shape, branch/store behavior, stack protocol, conservative effects.
- Share one parser/validator for any unavoidable name encoding.
- Validate every helper's exact signature and semantic operands before
  optimization and again before lowering, so version drift fails before output
  mutation.
- Derive ordinary opaque construction and reconstruction from the shared
  descriptor; keep exceptional semantic expansions explicit.
- This subsumes the duplicated opcode semantics problem: opcode arity and
  flags come from assembler tables while memory effects and native IR
  translations live in separate lists and switches, so adding an opcode can
  succeed classically while being misgraded for LLVM, rejected by the lowerer,
  or reconstructed with the wrong protocol.

## 3. A definedness policy for poison and undef

The builder correctly avoids native LLVM operations where Glulx-defined
behavior would be LLVM UB (division, oversized shifts). That policy is sound
but incomplete as a contract: the lowerer accepts `undef` and `poison` as zero,
treats `freeze` as an alias, and picks a fixed edge for poison conditions. That
is safe only if no optimized poison can represent behavior Glulx defines.
Module passes and inlining make the assumption much harder to audit, so settle
it before either.

- Direct IR construction must avoid introducing UB for all defined Glulx
  executions.
- Post-pass verification/legalization rejects poison-dependent control or
  observable values unless the chosen value is proven semantically free.
- `freeze` is lowered according to that policy rather than assumed free in all
  contexts.

## 4. Pre/post target-cost measurement

No cost model can be built on lowerer event counts. The classic encoder can
delete an unconditional jump and change branch widths after the fact; opaque
byte regions are not opcodes at all; slot numbering changes encoded operand
width.

The raw builder function is not a valid pre-opt baseline — it still contains
allocas and the lowerer requires `mem2reg`. Stage it as:

```text
builder IR
  -> mandatory lowering normalization (at least mem2reg)
  -> clone/snapshot as normalized-pre-opt
  -> optional optimization pipeline
  -> post-opt

normalized-pre-opt -> target-shape legalization -> lowerer -> isolated encoder
post-opt           -> target-shape legalization -> lowerer -> isolated encoder
```

Record legalization deltas separately on both branches. For each side collect:
lowerer event count (planning diagnostic only), final executable opcode count
after jump deletion, static opcode histogram, encoded routine bytes with header
and body separate, required frame slots and the count of local operands widened
past slot 63, branch forms and branches deleted by the encoder, and
non-instruction byte regions reported separately and excluded from opcode
counts.

That separates where a change helped or hurt: normalized IR to optimized IR is
LLVM's contribution; optimized IR to lowerer events is target selection and
SSA-destruction expansion; lowerer events to encoded output is branch
deletion, branch width, local width, and addressing-mode effects; classic
versus optimized encoded output is the remaining end-to-end gap.

Both snapshots must use the same target assumptions and commit nothing to
story or compiler state — no perturbing routine addresses, symbols, labels,
feature flags, or backpatch tables merely to collect diagnostics. That requires
an isolated encoder/counting sink with its own label, feature, and backpatch
state: exact but side-effect free.

Then promote it from diagnostics to an optimization-selection boundary:

```text
normalized baseline IR
  -> dry-run lower + dry-run encode -> baseline target cost

clone baseline IR
  -> candidate optimization/legalization
  -> dry-run lower + dry-run encode -> candidate target cost

compare under the selected deterministic policy
  -> commit only the selected lowered product
```

LLVM passes mutate in place, so rejecting a candidate requires optimizing a
cloned function/module or retaining a restorable baseline, and lowered products
must outlive the comparison instead of being committed and freed inside
`llvm_lower_routine`. Split that API into build, inspect, commit, and dispose.

Acceptance policy must match the optimization's intended guarantee: a
whole-routine opcode or byte total gates code size but does not prove runtime
non-worsening, since an optimization may improve one path and worsen another.
Profile-weighted acceptance is a separate, explicit policy.

Also track compiler peak RSS and compile time on the largest corpus game as
first-class benchmark outputs — all IR lives to end of pass.

## 5. Target-aware SSA destruction

This is the recovery plan for limit 3, and it is one project rather than a set
of peepholes.

Resist the tempting rule that profitability never belongs in the lowerer. SSA
destruction and destination selection are inherently target-lowering
responsibilities that generic IR canonicalization cannot solve, because Glulx
costs depend on whether an operation can write its final local/global
destination, whether phi input and output slots can coalesce, whether an edge
needs copies or a stub, whether a local slot is below 64 and uses a one-byte
offset, and whether a branch falls through or is later deleted by the encoder.
None of that is visible above the target.

The policy that holds:

- Generic algebraic and CFG optimization belongs in LLVM or in legalization.
- Deterministic target representation, SSA destruction, copy coalescing,
  destination forwarding, slot numbering, and block layout belong in the
  lowerer.
- With unknown branch frequency, transformations must be pathwise
  non-worsening or use the explicit target cost model from item 4.

Work:

- Copy and phi coalescing. Every phi and cross-block value currently gets a
  dedicated slot with no general coalescing.
- Destination forwarding, so a store does not routinely copy from a temporary
  slot to the final global.
- Encoding-aware slot assignment (slot < 64 is a one-byte offset).
- Shared switch-stub reuse; shared switch bodies currently duplicate edge
  copies.
- A legalization pass that sinks compares to their consumers, orders blocks for
  fallthrough, and avoids value-form booleans where a branch form suffices.
  Glulx has no setcc, so condition-as-value materializes as copy/branch/copy
  chains.
- LLVM basic-block list order is currently physical Glulx layout; give block
  layout an explicit plan.
- Suppress or reverse InstCombine's `sdiv`→`udiv` canonicalization for
  provably nonnegative dividends. Glulx has no unsigned divide, so the
  expansion costs several dispatches per site. Note this cannot be done by
  "suppressing" it in later legalization as such — legalization must recognize
  and reverse the shape, or the pipeline must change where the
  canonicalization happens.

## 6. Effect-ladder refinement

Only with proof, and only after item 1's effect tests exist. Start with
focused contracts; never mark an operation more freely because of likely
program behavior.

- **Stream ops are full barriers only because of `@setiosys 1`** (filter mode
  routes every character through an arbitrary routine). A compile that can
  assume glk-only I/O could grade `streamchar`/`streamstr`/`streamnum` as
  "writes I/O state, never calls back into VM code", letting global and RAM
  accesses cross print statements — and print statements are everywhere. This
  needs a declared contract: a setting, or detection that the program never
  invokes iosys 1. Not guesswork.
- **`astore*` never calls back.** Note the naive version of this does not
  work: adding generic `memory(readwrite)` to an otherwise unannotated call
  does not narrow its behavior enough to buy the optimization. A useful
  refinement needs a narrower modeled VM memory class, or another sound
  no-callback distinction.
- Most of this limit dissolves via items 7–9 instead: a visible callee's
  effects can be inferred rather than assumed.

## 7. Real IR calls, without inlining

Devirtualize `i6.callf*(i6.sym)` sites whose callee is a known routine marker
into real IR calls between module functions. Do this as its own step, with
inlining still off, because the architecture cannot yet lower a *surviving*
real call — the lowerer accepts known intrinsics and `i6.*` helpers and rejects
any other function call.

Prerequisites, all of which must be designed before devirtualization lands:

- Stable routine-symbol-to-function identity. LLVM names are uniquified source
  names, while retained units separately carry `routine_symbol`.
- Argument adaptation mirroring Glulx semantics: missing arguments zero-fill,
  extras are dropped.
- Explicit `Replace` semantics and deferred address mapping.
- A policy for C0 stack-argument routines, whose dynamic arguments stay on the
  real VM stack.
- Lowering or revirtualization of non-inlined direct calls.
- A module lifecycle that does not delete each callee before its callers are
  processed. Functions are currently optimized, lowered, and deleted one at a
  time; the shared module is storage today, not an optimization unit.

Separate recursion and address-taken status from call-site identity: a proven
direct recursive call can stay a real call but be excluded from inlining, and a
routine being address-taken elsewhere does not make an independently resolved
direct call site indirect. `Replace` and C0 are the stronger initial
exclusions.

## 8. A deliberate module pipeline with effect inference

Real IR calls do **not** by themselves gain inferred effects — the current
pipeline is per-function and textual, with no inference mechanism. Add module
passes with the inliner still disabled, include an appropriate effect
inference, and verify and legalize every function before any output. Bottom-up
inference shrinks barriers even at call sites that are never inlined.

## 9. Controlled inlining

Only now. Inlining a callee dissolves its barrier as a side effect — LLVM sees
the actual global accesses instead of assuming a full clobber — so limits 1 and
2 partially collapse into each other here.

- Gate on a cost model in Glulx terms, **not** LLVM's native-target heuristics:
  final opcode classes, call/frame savings, code growth, slot pressure, and
  operand-width changes, i.e. the post-encoder costs from item 4.
- Rank candidates by measured dynamic attribution — calls times per-call
  overhead — starting with the small hot veneer helpers the benchmarks already
  attribute.
- The mistake not to repeat, from the removed clone-and-link prototype
  (preserved in git at `30f6990..a34522b`): hand-rolled profitability with no
  measured cost model.

## 10. A frontend semantic boundary

Long-term, and the reason several items above are expensive. The streaming
parser is not itself a defect and rewriting the frontend into an AST compiler
would be disproportionate. The problem is that the parser consumes an
operational projection of the selected backend: direct generation has to
duplicate reachability, label-entry, constant-branch, and implicit-return
behavior, and diagnostics historically rode on emission.

The consequence is nonlocal change risk — a new statement needs parser code,
direct CFG construction, reachability transitions, label tracking, and usually
classic compatibility; a caller can consume an expression tree in the wrong
order; expression trees are a mutable destructive global arena shared with
classic-emitter annotations rather than a stable frontend IR.

The target is a small frontend semantic sink, not necessarily a retained
whole-routine AST:

- Parsing emits typed operations — value, condition, branch, label, return,
  call, validated inline opcode.
- One frontend-owned control-flow state decides reachability and label
  materialization.
- Diagnostics run during parse/semantic validation, not as an emitter side
  effect.
- Expression-tree consumption is explicit in the API.
- Classic and LLVM generation then consume the same decisions without either
  driving the parser.

## 11. Corpus and benchmark expansion

Cloak, Advent, Life, glulxercise, and the local fixtures are the current
points. Everything below is new.

**Sourcing policy.** Third-party games come in as pinned flake inputs
(`flake = false` fetches of upstream archives), never vendored into
`stories/`. Provenance and license stay attached to the pin, updates are
explicit lock-file events, and there is no "new story files must be `git
add`ed before nix sees them" footgun.

**Free first step.** Estimate the inlining ceiling from data already collected:
per-routine `self_ops` and `call_count` are in every attribution run, and each
call pair costs two dispatches (`call*` + `return`) that inlining deletes
outright. Sum over the small hot leaves. Caveats when reading it: it counts only
the call/return pair, so argument-setup savings and barrier-dissolution wins
land on top, while interpreter frame teardown is not a counted dispatch at all
(wall-clock gain may exceed the dispatch estimate); `self_ops / calls` is a
proxy for "small helper" that conflates a small body with a loopy body
averaging cheap, so real candidate selection needs emitted size per routine;
and recursive and C0 routines are not candidates.

**Call-overhead rulers.** Recursive Fibonacci, Towers of Hanoi, Takeuchi (tak),
Ackermann. These calibrate the per-call dispatch constant precisely. Deep
recursion cannot be flattened, so treat them as rulers, not win predictions.

**Helper-pattern kernels** — the realistic inlining shape, and the regression
gates once an inliner exists:

- Quicksort with `swap()`/`compare()` helpers: tiny leaf helpers called
  O(n log n) times; also a slot-pressure test after inlining.
- Sieve of Eratosthenes with `is_marked()`/`mark()` helpers; doubles as an
  array/bounds lowering test in both strict and `-~S` modes.
- Dhrystone (Inform 6 port). Historically the perfect fit — procedure
  integration famously gamed Dhrystone precisely because Proc1..Proc8 /
  Func1..Func3 is "small helpers called constantly". About a day of porting.
- Richards, the OS-simulation benchmark from the Smalltalk/V8 lineage. Written
  with Inform objects and property calls it hammers `CA__Pr`, stress-testing
  property dispatch under a load cloak never generates. Stretch goal; larger
  port than Dhrystone.

**Real-game corpora**, to test whether scale changes the picture: Balances and
the other Nelson sample games; Dungeon (mainframe Zork's Inform 6 port) if a
cleanly licensed source can be pinned; and a synthetic parser-stress story —
one room, N objects with overlapping vocabulary, a script referencing them,
sweeping N. The synthetic one scales exactly the parser and region-check paths
that dominate real play and is the most controllable proxy for a big game.

**Validate the larger corpus both ways**, recording behavior, optimization
coverage, story size, static instructions, and dynamic instructions.

**Pin glulxercise's RNG.** Its `random` test is genuinely flaky on clock-seeded
interpreters; glulxe's `--rngseed` (already used by the Advent benchmark) fixes
it. Do the same for the compliance run rather than tolerating the flake.

**Rework the test corpus around
[erkyrath/Inform6-Testing](https://github.com/erkyrath/Inform6-Testing)** — the
upstream compiler's regression suite. Compile its tests both ways and gate on
behavior, replacing the bespoke `cloak.inf` + `tests/lib` setup. The local
`computation-roundtrip`, `veneer-compliance`, `glulxercise`,
`optimization-regressions`, and `metaclass-region-regression` fixtures stay as
quick targeted gates.

**Consider typed memory and fuller Glk modeling only after** corpus validation
shows the additional optimization scope is worthwhile.

## 12. Infrastructure and smaller items

- **Linux CI that requires the real LLVM pipeline**, `glulxe`, and
  `glulxe-counted`, instead of permitting local dependency skips.
- **An LLVM version matrix.** The pass pipeline is a version-sensitive textual
  string, memory effects use private numeric masks with version conditionals,
  and attribute-kind lookup is unchecked. A pass-name or optimized-shape change
  causes a compile failure in the default no-shadow mode. Retain exact LLVM
  error messages instead of consuming them as generic failures.
- **Measure global-pointer legalization independently.** `unmerge_pointer_
  selects` is a large, optimizer-shape-sensitive surface: its store rewrite
  reads every candidate and writes every candidate with either the new or old
  value, relying on extra reads and same-value writes of Inform globals being
  unobservable. Give it adversarial phi/select tests, measure its cost as a
  potential target regression source, and ideally prevent the shapes with a
  better target-global representation or lower them as a direct target
  selection instead of expanding into many loads and stores.
- **Scale and API typing.** Lowerer value and block lookup are linear scans,
  which can go quadratic on large generated routines. The public direct API
  aliases values and blocks as `void *` over a very broad frontend-to-backend
  surface. Neither is a correctness failure today; typed opaque wrappers and
  indexed lookup tables make module work safer.

## 13. Removal work — last

Removing the shadow stream and `I6_LLVM_PARSER_WRITER=classic` reduces
conceptual and code surface but clears none of the three performance limits.
Expect no compile-time win either: default mode already stores no shadow, and
LLVM's passes dominate compile time, not the bookkeeping. Do not justify this
work as a performance item. Classic-writer mode is the only
way to independently check parser-state semantics, compile valid constructs the
direct path still rejects, isolate LLVM-version shape drift, and differentially
diagnose new module-pipeline bugs.

Gates before deletion:

1. A broad wild-code sweep across many titles under the default writer showing
   the reject rate is genuinely zero-or-actionable. **Sequencing matters:** the
   sweep must precede the deletion. Every reject found while the escape hatch
   still exists is a cheap bug report; afterward it is someone's broken build.
2. Direct lowerer tests (item 1) and a stable module pipeline (item 8), so the
   unique coverage classic-writer mode supplies is replaceable.
3. An explicit language-subset decision for the constructs that still reject
   under the default writer — custom two-store opcode shapes, the degenerate
   Z-only statements, and malformed tree shapes — either by giving each an IR
   representation or by declaring it out of contract.

Then delete the capture seam: shadow events, replay of captured streams,
`I6_LLVM_PARSER_WRITER`/`I6_LLVM_SHADOW`, the parser-state cross-check, and the
classic-writer suspension dance.

**What must stay regardless** is the *encoding* replay — the lowerer feeds
`assembleg_instruction` through the event buffer so the classic encoder's
branch shortening and backpatching keep working. That leg is load-bearing for
the IR path itself, and the deletable surface is smaller than it appears.

Product decisions this end state forces, to be taken deliberately rather than
discovered:

- `$LLVM=0` disappears as the miscompile-bisection escape hatch.
- No-LLVM builds (the stub) stop producing Glulx at all; LLVM becomes a hard
  requirement, including surviving LLVM's own breakage.
- Unrepresented constructs become compile errors until each gets an IR
  representation.

---

## Where the work lives

| Concern | Location |
|---|---|
| Capture/replay seam overview | `src/asm.c` block comment above the event record |
| Deferred lowering, routine end, fallback decision | `src/asm.c` |
| Lowered-product commit and validation | `src/asm.c` |
| Direct builder, effect model, legalization | `src/llvm_codegen.c` |
| Symbolic stack and real-stack escalation | `src/llvm_codegen.c` |
| Inline-assembly translation | `src/llvm_codegen.c` |
| Pass pipeline, retain/defer | `src/llvm_codegen.c` |
| Lowerer classify/validate (the shape contract) | `src/llvm_lower.c` |
| Slot assignment and emission | `src/llvm_lower.c` |
| Statement allowlist | `src/llvm_codegen.c` |
| Expression-tree rejects and the diagnostics mirror | `src/expressc.c` |

Line numbers are deliberately omitted; they go stale faster than they help.
