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
- Only `LLVM-COST` records are a target cost, and a static one. IR instructions and
  lowerer events are not: the encoder deletes jumps and chooses widths after them.

## Invariants any change must preserve

1. While a routine is parsed, the IR builder is the only writer of
   parser-visible reachability and label use. It therefore runs even after a
   source error, when its IR will be thrown away.
2. A routine is wholly lowered from IR or is a compile error; no mixed
   instruction islands.
3. Source evaluation order is preserved even when leaf reads and subtree
   effects have different timing.
4. Native LLVM operations are used only when LLVM and Glulx semantics agree.
   **The IR built for a routine has nothing undefined in it for any execution**,
   and no operand is undefined by the time it reaches the lowerer. Both are
   checked (`src/llvm_defined.c`). A new kind of instruction from the builder
   has to be allowed there, with a case in `tests/lowerer.py` for the form of it
   which is not. No LLVM pass may run after `llvm_settle_undefined`, which
   removes each `freeze`.
5. Backpatchable values remain symbolic until final layout, and branch targets
   remain symbolic until the encoder's transfer pass.
6. Opaque effect attributes conservatively include faults and callbacks. An
   opcode without a rule in `src/llvm_dialect.c` may do anything. An operation
   which touches memory is listed in `stories/memory-effects.py`, and giving
   one a freer rule needs a test there or in `stories/vm-state.inf` which
   fails if the rule is too free.
7. Symbolic VM-stack values do not cross control-flow boundaries. Neither do
   values which the lowerer passes on the VM stack: they are pushed once and
   popped once in one block. An operation which does anything to the stack but
   take the arguments listed for it has to be marked so by its rule in
   `src/llvm_dialect.c` (which inlining goes by as well), with a shape for it
   in `tests/lowerer.py`.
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
13. **Only `src/llvm_dialect.c` reads or writes a name of the dialect.** The
    other modules build calls from its descriptions and read the operands of
    a call only once `llvm_dialect_check` has passed it. A new form of call
    needs a case which that check refuses, in `tests/lowerer.py`.
14. **Diagnostics match upstream.** Glulx expressions report through
    `diagnose_code_from` (`src/expressc.c`), not through code generation, and
    unreachable-code warnings through `asm_parser_warn_unreachable`
    (`src/asm.c`). Verify changes by diffing compiler messages against upstream.

---

## 1. Choosing between candidates by target cost

What a routine comes to in the story file can be measured, exactly and without
side effects (`llvm_measure_lowered_routine` in `src/asm.c`; the records are
described in README.md). Use that cost to decide which
of several versions of a routine is used:

```text
normalized baseline IR
  -> dry-run lower + dry-run encode -> baseline target cost

clone baseline IR
  -> candidate optimization/legalization
  -> dry-run lower + dry-run encode -> candidate target cost

compare under the selected deterministic policy
  -> commit only the selected lowered product
```

- **The policy comes first.** Do not simply keep the version with fewer opcodes or
  bytes. The routines which optimization makes larger are mostly those which had
  others put into them, or a loop rotated, and that is meant to make them faster.
  A total gates code size but does not prove runtime non-worsening, since an
  optimization may improve one path and worsen another. Weigh blocks by loop
  nesting, as the lowerer does for block layout, and count what a call costs
  including the routine called. Profile-weighted acceptance would be a separate,
  explicit policy.
- **Start with inlining** (item 4). Extend the frame check for predicate
  specialization to account for code growth and the paths through each call.
- LLVM passes mutate in place, and its C interface can only clone a whole module.
  Candidates for one routine need a cheaper way: a module of their own, or the
  passes run twice.
- The unoptimized version of a few routines cannot be lowered, because `mem2reg`
  leaves undefined addresses in code which control cannot get to. Such blocks would
  have to be removed first, without optimizing anything else.

## 2. Better target shapes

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
- **Switch ranges.** Look for adjacent integer cases with the same destination
  and phi copies. Compare a single unsigned range test with the equality
  chain, including the subtraction, boundary cases and fall-through.
- **Tail calls.** Recognize calls whose result is returned unchanged. Charge
  `@tailcall` for pushing arguments that `callf*` takes directly. Exclude live
  catch tokens and other uses of the caller's frame.
- **Loop addresses.** Extend byte address sharing across blocks when a
  loop-invariant base and offset dominate the uses. Check aliasing, zero-trip
  loops and slot pressure before moving any work out of a loop.
- **Accumulator recursion.** Find recursive calls whose remaining work can
  be accumulated in a loop. Preserve wrapping arithmetic, the order of other
  calls and the initialization of omitted parameters on each iteration.

Policy: generic algebraic and CFG optimization belongs in LLVM or in
legalization. Where values live, copies, and block layout depend on the target
and belong in the lowerer. Branch frequency is unknown, so weigh
paths by nothing but loop nesting, or use the cost model from item 1.

## 3. What still makes a call a barrier

A call is marked with the effects of everything below it (`src/llvm_calls.c`),
so one operation without a rule makes every routine above it opaque. GVN and
LICM stop at each such call, and IF code is call-dense. Each refinement
needs its own proof: never mark an operation more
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
- **Memory size.** Investigate sharing `@getmemsize` across checks. Account
  for `@setmemsize`, heap growth and release, restore, and callbacks. Test
  invalidation through direct and indirect calls as well as inline opcodes.
- **Repeated object validation.** Track when a successful region check still
  holds at a later property access. Invalidate it on possible changes to the
  tag byte or memory extent. Preserve the order and behavior of error paths
  and any runtime acceleration.

The same grading within a routine: pure covers float math; readonly covers
`aload*`, searches, `gestalt`, `i6.deref`; inaccessible-RW covers the RNG;
everything else is a full barrier, stack ops and verbatims included.

## 4. More from calls

`src/llvm_calls.c` puts small routines in place of calls to them, and marks other
calls with their effects.

What it does not do yet:

- **Extend call-site selection beyond predicates.** A larger routine can be worth
  putting in where constant arguments make most of it vanish, as with property
  access by the veneer when the property is known to be common. A routine with
  only one call to it costs nothing to put in, once it can be left out itself.
- **Partial inlining.** Compare inlining just the successful checks of a
  validation helper with inlining its whole body. Keep shared reporting paths
  out of line, passing any values they need without repeating effects.
- **Leave out routines which nothing refers to any more** after inlining. The
  address of a routine can also be in data, so this has to go by the references
  that are backpatched, not by the calls. Dead-routine tracking in `src/symbols.c`
  is based on the source, and does not know.
- **Drop calls whose result is unused** if the routine has no effect. LLVM needs to
  know that it returns; one with a loop, or which may fault, does not qualify.
- **Pass on constant arguments** when all calls to a routine give the same.
- **Recursive callers.** Investigate extending the predicate frame check to
  ordinary inlining, including the peak VM stack needed for arguments.
- **Use a cost model** (item 1) rather than a limit on the number of instructions:
  call and frame savings against code growth and slot pressure. The present
  count takes a loop for as small as its body.
- **Which globals a routine touches**, not just that it touches memory. Do not
  start here, for three reasons. It changes nothing for a routine which is
  opaque for one of the reasons in item 3, so it comes after them. No attribute
  of a call can name globals: LLVM works this out only for real calls to
  routines it can see (its `globals-aa` analysis, over the module), so resolved
  calls would have to stay real ones through optimization and be lowered as
  such. And a global is an operand in Glulx, so reading it again after a call
  costs nothing; the gain is only in what is computed from globals. Measure how
  many executed calls go to routines which would be graded differently before
  building any of it.

A routine which the interpreter may be told to do itself (`@accelfunc`) must stay
a call. So must one with arguments on the VM stack, or which uses its own frame.

## 5. A frontend semantic boundary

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

## 6. Corpus and benchmark expansion

New benchmarks belong in the `if6-bench` repository.

**Sourcing policy.** Third-party games come in as pinned flake inputs
(`flake = false` fetches of upstream archives), never vendored into
`stories/`. Provenance and license stay attached to the pin, updates are
explicit lock-file events, and there is no "new story files must be `git
add`ed before nix sees them" footgun.

**Call-overhead rulers.** Towers of Hanoi, Takeuchi (tak),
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

## 7. Infrastructure and smaller items

- **Linux CI** which builds the compiler and runs all the tests.
- **An LLVM version matrix.** The pass pipeline is a version-sensitive textual
  string, memory effects use private numeric masks which hold for LLVM 20 and later
  only (`src/llvm_codegen.h` refuses anything older). A pass-name or
  optimized-shape change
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
