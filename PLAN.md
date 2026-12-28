# Forward Plan

Everything in this file is work **not yet done**. When an item is finished,
invalidated, or verified, delete it — no strikethroughs, no "resolved"
sections, no history. Git is the record.

**This document carries no measurements** — no dispatch counts, percentages,
per-routine ceilings, fallback tallies, or profile shares. That is deliberate
and permanent: a number written here is a number nobody re-checks. Every item
below that talks about cost, ranking, or profitability means *measure it now*,
against the current build. Numbers live in the output of a benchmark run
(`if6-bench`, see README.md), and nowhere else.

---

## Doctrine

Applies to every item below.

- **Dynamic dispatch count is the primary runtime metric.** Every VM
  instruction pays fetch/decode/dispatch. `if6-bench` counts it, and
  breaks it down by routine for any benchmark named on its command line.
- **Rank optimization work by measured dynamic attribution, never by static
  emitted counts.** Treat a static improvement as a hypothesis, not a result.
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

1. While a routine is parsed, the IR builder is the only writer of
   parser-visible reachability and label use. It therefore runs even after a
   source error, when its IR will be thrown away.
2. A routine is wholly lowered from IR or is a compile error; no mixed
   instruction islands.
3. Source evaluation order is preserved even when leaf reads and subtree
   effects have different timing.
4. Native LLVM operations are used only when LLVM and Glulx semantics agree.
5. Backpatchable values remain symbolic until final layout, and branch targets
   remain symbolic until the encoder's transfer pass.
6. Opaque effect attributes conservatively include faults and callbacks. An
   operation which touches memory is listed in `stories/memory-effects.py`, and
   giving one a freer rule needs a test there or in `stories/vm-state.inf` which
   fails if the rule is too free.
7. Symbolic VM-stack values do not cross control-flow boundaries.
8. All optimized shapes are accepted or rejected before output replacement;
   lowering commits a complete validated product or nothing.
9. Phi edge copies implement parallel assignment.
10. Parameters retain the source-local calling convention.
11. Deferred routine addresses resolve through symbols, never parse-time PCs.
    When touching emission order, hunt for reads of `symbols[].value` or
    pc-derived values between parse and end of pass. This is a proven
    miscompile class here, not a theoretical one.
12. The encoder in `src/asm.c` remains the sole owner of physical Glulx
    encoding and backpatching.
13. **Diagnostics match upstream.** Glulx expressions report through
    `diagnose_code_from` (`src/expressc.c`), not through code generation, and
    unreachable-code warnings through `asm_parser_warn_unreachable`
    (`src/asm.c`). Verify changes by diffing compiler messages against upstream.

## The two performance limits

1. **The optimization horizon is one routine.** Every source-level call
   lowers to an opaque `i6.callf*` with unknown effects — a full barrier for
   globals and RAM, forced by Glulx semantics as long as the callee is
   invisible. GVN and LICM stop dead at every call, and IF code is
   call-dense.
2. **The effect ladder over-serializes.** Pure covers float math; readonly
   covers `aload*`, searches, `gestalt`, `i6.deref`; inaccessible-RW covers
   RNG; *everything else* is a full barrier — all calls, all stream/glk
   output, `astore*`, stack ops, verbatims.

Correctness hardening and a real target cost model come before interprocedural
work, which is neither safe nor measurable until they exist.

---

## 1. Lowerer tests and upstream's regression suite

Both go in this repository's tests. They check correctness only.

**Direct lowerer tests.** Feed hand-written LLVM IR to the lowerer, without the
parser or the optimizer. Inform source reaches many shapes only by chance, and
some not at all, so neither the stories nor the fuzzer can cover them.

- A test-only entry point parses IR text, prepares a routine context, runs the
  lowerer, and either assembles the result into a story which can be run or
  prints the lowered events. Prefer running it: the result is what matters, not
  which instructions were chosen.
- Phis: swaps and longer cycles, one value going to several phis, critical
  edges, a switch with several cases to one block, values live across blocks
  which are not laid out next to each other.
- Globals used in place: a store, a call, or a read by address between the load
  and its uses, on one path only and around a loop; a store which cannot be done
  early because something in between reads or changes the global.
- Conditions: every way to write "and", "or" and "not" as a `select`, including
  the inverted ones which LLVM rarely produces; constant and undefined parts; a
  result which goes where one of the operands is.
- `@catch`: a value computed before the catch and needed only after a throw,
  while other values want its slot. Find out from this whether such routines
  really have to go without sharing slots.
- Rejection: a malformed `catchtok`/`catchflag` pair, unknown helpers, unsupported
  widths and wrong operand kinds are refused with a reason, and nothing reaches
  assembler state.
- Check that the tests work by breaking the lowerer on purpose: ignore
  interference when sharing slots, do phi copies one after the other, invert one
  `select` form. Each must make a test fail.

**Upstream's regression suite**,
[erkyrath/Inform6-Testing](https://github.com/erkyrath/Inform6-Testing), which
is already a flake input. Compile its programs with both compilers and compare.

- Take the list of programs, options, include paths, defines and memory settings
  from the suite's own `runtest.py`, so that updating the input updates the test.
- Compare the exit status and every error and warning. Leave out only what must
  differ: code sizes, addresses, counts of instructions, and version banners.
- Run each story which compiles and compare transcripts. Give those which wait
  for input a script, and those which never end a time limit.
- Cover the option sets which change code generation or parsing: debugging files,
  omitting unused routines, and strict mode off.
- Expected differences go in one short list in the test, with a reason for each.
- It is the independent check on parser-visible state. Once it runs, see whether
  the bespoke `cloak.inf` setup still earns its place.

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
- Variable names are accepted by `i6.g` or `i6.l` prefix and decoded with unchecked `atoi`.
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
  assemble correctly while being misgraded for LLVM, rejected by the lowerer,
  or reconstructed with the wrong protocol.

## 3. A definedness policy for poison and undef

The builder correctly avoids native LLVM operations where Glulx-defined
behavior would be LLVM UB (division, oversized shifts). That policy is sound
but incomplete as a contract: the lowerer accepts `undef` and `poison` as zero and
picks a fixed edge for poison conditions, and legalization drops `freeze`. That
is safe only if no optimized poison can represent behavior Glulx defines.
Module passes and inlining make the assumption much harder to audit, so settle
it before either.

- Direct IR construction must avoid introducing UB for all defined Glulx
  executions.
- Post-pass verification/legalization rejects poison-dependent control or
  observable values unless the chosen value is proven semantically free.
- `freeze` is legalized according to that policy rather than assumed free in
  all contexts.

## 4. Pre/post target-cost measurement

No cost model can be built on lowerer event counts. The encoder can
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
deletion, branch width, local width, and addressing-mode effects; upstream's
encoded output against ours is the end-to-end difference.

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

## 5. Better target shapes

Rank by measuring executed instructions of each kind, not by reading listings.

- **Unsigned division.** InstCombine turns `sdiv` into `udiv` for provably
  nonnegative dividends. Glulx has no unsigned divide, so the expansion costs
  several instructions per site. Legalization would have to recognize and
  reverse the shape, or the pipeline must change where it happens.
- **Pass short-lived values on the VM stack.** Most temporaries which get a slot
  are used once, soon after, in the same block. On the VM stack they would take
  space only while needed, as upstream does it, and at the same number of
  instructions. A value qualifies if nothing in between uses the stack in
  another way and values are popped in the reverse order of being pushed. A
  reader must pop it exactly once on every path, which excludes most conditions,
  selects, and expansions which read an operand twice. A mistake corrupts the
  stack silently, so do this together with the direct lowerer tests of item 1,
  and give them shapes for it: operands in the wrong order, a call or a stack
  opcode in between, a condition which stops early.
- **Smaller frames otherwise.** `tests/recursion.py` lists the routines which
  recurse less deep than with upstream, and why. Besides the above: share slots
  in routines with `@catch`, if item 1 shows that to be safe for values needed
  after a throw; and consider computing a cheap value again instead of keeping it
  across a call, which costs instructions and so needs measuring.
- **Encoding-aware slot assignment.** Slots below 64 take a one-byte offset.
  The most used values should get them.

Policy: generic algebraic and CFG optimization belongs in LLVM or in
legalization. Where values live, copies, and block layout depend on the target
and belong in the lowerer. Branch frequency is unknown, so weigh
paths by nothing but loop nesting, or use the cost model from item 4.

## 6. Effect-ladder refinement

Only with proof. Start with focused contracts; never mark an operation more
freely because of likely program behavior.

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
- Do not hand-roll profitability rules without a measured cost model.

## 10. A frontend semantic boundary

Long-term, and the reason several items above are expensive. The streaming
parser is not itself a defect and rewriting the frontend into an AST compiler
would be disproportionate. The problem is that the parser depends on the IR
builder for reachability and label state, so the builder has to reproduce
upstream's label-entry, constant-branch, and implicit-return behavior exactly.

The consequence is nonlocal change risk — a new statement needs parser code,
direct CFG construction, reachability transitions, label tracking, and its
"can never be reached" warning placed by hand; a caller can consume an
expression tree in the wrong order; expression trees are a mutable destructive
global arena rather than a stable frontend IR.

The target is a small frontend semantic sink, not necessarily a retained
whole-routine AST:

- Parsing emits typed operations — value, condition, branch, label, return,
  call, validated inline opcode.
- One frontend-owned control-flow state decides reachability and label
  materialization.
- Diagnostics run during parse/semantic validation, not as an emitter side
  effect.
- Expression-tree consumption is explicit in the API.
- LLVM generation consumes those decisions without driving the parser.

## 11. Corpus and benchmark expansion

New benchmarks belong in the `if6-bench` repository.

**Sourcing policy.** Third-party games come in as pinned flake inputs
(`flake = false` fetches of upstream archives), never vendored into
`stories/`. Provenance and license stay attached to the pin, updates are
explicit lock-file events, and there is no "new story files must be `git
add`ed before nix sees them" footgun.

**Free first step.** Estimate the inlining ceiling from data already collected:
`if6-bench` reports per-routine instruction and call counts, and each
call pair costs two dispatches (`call*` + `return`) that inlining deletes
outright. Sum over the small hot leaves. Caveats when reading it: it counts only
the call/return pair, so argument-setup savings and barrier-dissolution wins
land on top, while interpreter frame teardown is not a counted dispatch at all
(wall-clock gain may exceed the dispatch estimate); instructions per call is a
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

**Consider typed memory and fuller Glk modeling only after** corpus validation
shows the additional optimization scope is worthwhile.

## 12. Infrastructure and smaller items

- **Linux CI that requires the real LLVM pipeline** and `glulxe`, instead of permitting local dependency skips.
- **An LLVM version matrix.** The pass pipeline is a version-sensitive textual
  string, memory effects use private numeric masks with version conditionals,
  and attribute-kind lookup is unchecked. A pass-name or optimized-shape change
  causes a compile failure. Retain exact LLVM
  error messages instead of consuming them as generic failures.
- **Measure global-pointer legalization independently.** `unmerge_pointer_selects`
  is a large, optimizer-shape-sensitive surface: its store rewrite
  reads every candidate and writes every candidate with either the new or old
  value, relying on extra reads and same-value writes of Inform globals being
  unobservable. Give it adversarial phi/select tests, measure its cost as a
  potential target regression source, and ideally prevent the shapes with a
  better target-global representation or lower them as a direct target
  selection instead of expanding into many loads and stores.
- **API typing.** The public direct API aliases values and blocks as `void *`
  over a very broad frontend-to-backend surface. Typed opaque wrappers make
  module work safer.

---

## Where the work lives

| Concern | Location |
|---|---|
| LLVM/encoder seam overview | `src/asm.c`, "LLVM seam" block comment |
| Deferred lowering, routine end | `src/asm.c` |
| Lowered-product commit and validation | `src/asm.c` |
| Direct builder, effect model, legalization | `src/llvm_codegen.c` |
| Symbolic stack and real-stack escalation | `src/llvm_codegen.c` |
| Inline-assembly translation | `src/llvm_codegen.c` |
| Pass pipeline, retain/defer | `src/llvm_codegen.c` |
| Lowerer classify/validate (the shape contract) | `src/llvm_lower.c` |
| Value placement, conditions, block layout, emission | `src/llvm_lower.c` |
| Expression-tree rejects and expression diagnostics | `src/expressc.c` |

Line numbers are deliberately omitted; they go stale faster than they help.
