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
  encoded opcodes. See item 3.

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
7. Symbolic VM-stack values do not cross control-flow boundaries. Neither do
   values which the lowerer passes on the VM stack: they are pushed once and
   popped once in one block. An operation which does anything to the stack but
   take the arguments listed for it has to be marked in `src/llvm_lower.c`
   (`llvm_call_uses_stack`, which inlining goes by as well), with a shape for
   it in `tests/lowerer.py`.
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

---

## 1. A verified LLVM dialect

The optimizer consumes a private dialect (`i6.g<n>` globals, `i6.sym`, opaque
`i6.<opcode>` calls with `.s`/`.br`/`.ss2` protocol suffixes, `i6.custom.*` and
`i6.raw.*` verbatims, `i6.deref`, `i6.stkpush`/`i6.stkpop`, `i6.catchtok`/
`i6.catchflag`, `i6.codebytes.<n>`). Its ABI is currently spread across producer
names, lowerer string parsers, opcode metadata accessors, flag constants,
effect lists, and emission switches in three modules. LLVM's type checker can
verify argument types but not the meaning of a form character or a store role.

Known unvalidated consumer assumptions to close:

- `i6.sym` is skipped during classification, but resolution unconditionally
  reads three constant integer operands.
- Variable names are accepted by `i6.g` or `i6.l` prefix and decoded with unchecked `atoi`.
- Verbatim form characters are counted selectively in Phase A while Phase B's
  switch has no invalid-character case.
- `src/llvm_calls.c` reads the operands of `i6.sym` and `i6.accelfunc` as
  constants without checking, and tells calls apart by name prefix.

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

## 2. A definedness policy for poison and undef

The builder correctly avoids native LLVM operations where Glulx-defined
behavior would be LLVM UB (division, oversized shifts). That policy is sound
but incomplete as a contract: the lowerer accepts `undef` and `poison` as zero and
picks a fixed edge for poison conditions, and legalization drops `freeze`. That
is safe only if no optimized poison can represent behavior Glulx defines.
Inlining makes the assumption harder to audit, as a value can now come from
another routine.

- Direct IR construction must avoid introducing UB for all defined Glulx
  executions.
- Post-pass verification/legalization rejects poison-dependent control or
  observable values unless the chosen value is proven semantically free.
- `freeze` is legalized according to that policy rather than assumed free in
  all contexts.

## 3. Pre/post target-cost measurement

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

## 4. Better target shapes

Rank by measuring executed instructions of each kind, not by reading listings.

- **Unsigned division.** InstCombine turns `sdiv` into `udiv` for provably
  nonnegative dividends. Glulx has no unsigned divide, so the expansion costs
  several instructions per site. Legalization would have to recognize and
  reverse the shape, or the pipeline must change where it happens.
- **Arguments pushed as they are computed.** A call with more arguments than fit
  in `callfiii` takes them from the VM stack. The lowerer leaves computed ones
  there only up to the first which is a constant, a local or a global, because it
  pushes those at the call. Pushing them earlier, just before the next argument
  is computed, would save a copy for each argument after that. It is only right
  if the value cannot change in between, and nothing else uses the stack.
- **The last of `@catch`.** A routine with `@catch` still keeps the token in a
  slot of its own besides the local it is stored to, and turns whether the catch
  branched into a value which it then tests. Store straight to the local, and
  branch straight from the `@catch`. `tests/recursion.py` lists the routine which
  recurses less deep than with upstream because of it.
- **Encoding-aware slot assignment.** Slots below 64 take a one-byte offset.
  The most used values should get them.

Policy: generic algebraic and CFG optimization belongs in LLVM or in
legalization. Where values live, copies, and block layout depend on the target
and belong in the lowerer. Branch frequency is unknown, so weigh
paths by nothing but loop nesting, or use the cost model from item 3.

## 5. What still makes a call a barrier

A call is marked with the effects of everything below it (`src/llvm_calls.c`),
so one operation without a rule makes every routine above it opaque. GVN and
LICM stop at each such call, and IF code is call-dense. Three kinds of
operation do this. Each needs its own proof: never mark an operation more
freely because of likely program behavior. Before choosing among them, measure
which the executed calls actually run into; removing one kind gains nothing for
a routine which also has another below it.

- **Output.** Stream ops are full barriers only because of `@setiosys 1`
  (filter mode routes every character through an arbitrary routine). A compile
  that can assume glk-only I/O could grade `streamchar`/`streamstr`/`streamnum`
  as "writes I/O state, never calls back into VM code", letting global and RAM
  accesses cross print statements. This needs a declared contract: a setting,
  or detection that the program never invokes iosys 1. Not guesswork. `@glk` is
  a separate case: it never calls back, but writes to arrays it is given, some
  of them only at a later `glk_select`.
- **Calls through a value.** A property call or a call of a routine variable
  can go anywhere. At best it narrows to the routines whose address is taken
  somewhere, by the references which are backpatched.
- **Array stores.** `astore*` never calls back. Adding generic
  `memory(readwrite)` to an otherwise unannotated call does not narrow its
  behavior enough to buy the optimization. A useful refinement needs a memory
  class for RAM apart from the globals, and a contract besides, as a program
  can reach a global through an array address.

The same grading within a routine: pure covers float math; readonly covers
`aload*`, searches, `gestalt`, `i6.deref`; inaccessible-RW covers the RNG;
everything else is a full barrier, stack ops and verbatims included.

## 6. More from calls

`src/llvm_calls.c` puts small routines in place of calls to them, and marks other
calls with their effects.

What it does not do yet:

- **Decide for each call, not each routine.** A larger routine can be worth
  putting in where constant arguments make most of it vanish, as with property
  access by the veneer when the property is known to be common. A routine with
  only one call to it costs nothing to put in, once it can be left out itself.
- **Leave out routines which nothing refers to any more** after inlining. The
  address of a routine can also be in data, so this has to go by the references
  that are backpatched, not by the calls. Dead-routine tracking in `src/symbols.c`
  is based on the source, and does not know.
- **Drop calls whose result is unused** if the routine has no effect. LLVM needs to
  know that it returns; one with a loop, or which may fault, does not qualify.
- **Pass on constant arguments** when all calls to a routine give the same.
- **Routines which call themselves** get nothing put into them. That could be
  allowed where the frame does not get larger, which only the lowerer can tell.
- **Use a cost model** (item 3) rather than a limit on the number of instructions:
  call and frame savings against code growth and slot pressure. The present
  count takes a loop for as small as its body.
- **Which globals a routine touches**, not just that it touches memory. Do not
  start here, for three reasons. It changes nothing for a routine which is
  opaque for one of the reasons in item 5, so it comes after them. No attribute
  of a call can name globals: LLVM works this out only for real calls to
  routines it can see (its `globals-aa` analysis, over the module), so resolved
  calls would have to stay real ones through optimization and be lowered as
  such. And a global is an operand in Glulx, so reading it again after a call
  costs nothing; the gain is only in what is computed from globals. Measure how
  many executed calls go to routines which would be graded differently before
  building any of it.

A routine which the interpreter may be told to do itself (`@accelfunc`) must stay
a call. So must one with arguments on the VM stack, or which uses its own frame.

## 7. A frontend semantic boundary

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

## 8. Corpus and benchmark expansion

New benchmarks belong in the `if6-bench` repository.

**Sourcing policy.** Third-party games come in as pinned flake inputs
(`flake = false` fetches of upstream archives), never vendored into
`stories/`. Provenance and license stay attached to the pin, updates are
explicit lock-file events, and there is no "new story files must be `git
add`ed before nix sees them" footgun.

**Call-overhead rulers.** Recursive Fibonacci, Towers of Hanoi, Takeuchi (tak),
Ackermann. These calibrate the per-call dispatch constant precisely. Deep
recursion cannot be flattened, so treat them as rulers, not win predictions.

**Helper-pattern kernels** — the realistic inlining shape:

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

## 9. Infrastructure and smaller items

- **Linux CI** which builds the compiler and runs all the tests.
- **An LLVM version matrix.** The pass pipeline is a version-sensitive textual
  string, memory effects use private numeric masks which hold for LLVM 20 and later
  only (`src/llvm_codegen.h` refuses anything older), and attribute-kind
  lookup is unchecked. A pass-name or optimized-shape change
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
