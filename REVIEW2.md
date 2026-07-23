# Parsing-to-Opcode Architecture Review

This review covers the Glulx LLVM path from streaming parsing through direct
IR construction, LLVM optimization and legalization, `llvm_lower.c`, event
replay, opcode encoding, branch shortening, and backpatching. It was formed
from the source and tests first; `REVIEW.md` was consulted afterward to compare
the findings with the near-term plan.

## Executive assessment

The backend has a good macro-architecture and several unusually careful
semantic mechanisms. In particular:

- LLVM is used as an optimizer rather than as a replacement object format.
- Unsupported VM effects remain opaque and conservatively ordered.
- relocatable Inform values survive optimization as symbolic values.
- the lowerer validates a deliberately narrow LLVM dialect.
- lowering builds and validates a complete routine product before atomically
  committing its header, labels, custom metadata, and events to the assembler.
- final byte encoding, branch sizing, labels, and backpatching stay in the
  mature classic encoder.
- direct and classic output are selected at whole-routine granularity rather
  than mixed within a routine.

The strongest boundary is the last one: validated SSA is converted to Glulx
instruction events, then the existing assembler owns physical encoding. That
is the right boundary to preserve.

The weakest boundaries are earlier:

1. Parsing still depends on code-generation side effects, so the direct
   backend implements a second parser-state machine.
2. Parsed expressions are a mutable, destructive global arena shared with
   classic-emitter annotations rather than a stable frontend IR.
3. The optimized LLVM representation is a private dialect whose contract is
   spread across helper names, global names, opcode tables, comments, and
   switches in two modules.
4. Lowering still reads ambient compiler context even though output commit is
   now transactional.
5. Target-sensitive decisions such as SSA destruction, destination selection,
   frame-slot numbering, block layout, and final encoded cost do not have one
   explicit owner.

The near-term roadmap in `REVIEW.md` correctly identifies interprocedural
visibility, effect modeling, and target translation quality as major
performance limits. It should not proceed directly to inlining or removal of
the classic-writer escape hatch. Correctness hardening, final-output cost
measurement, and target-aware SSA destruction should come first.

## Development priorities

In order, the changes that most directly unblock safe future development are:

1. **Add direct lowerer tests.** Exercise constructed LLVM dialect IR,
   rejection paths, poison, phi cycles, critical edges, and malformed helpers
   without depending on source parsing or a particular optimizer version.
2. **Formalize and verify the LLVM dialect.** Centralize helper signatures,
   operand roles, effects, and stack/branch/store protocols, with verification
   before and after optimization.
3. **Measure pre/post encoded output.** Lower and encode both a normalized
   pre-optimization snapshot and the optimized function; compare final opcode
   counts, bytes, frame slots, and operand widths before building a target cost
   model.
4. **Improve target-aware SSA destruction.** Add copy/phi coalescing,
   destination forwarding, encoding-aware slot assignment, and switch-stub
   reuse before pursuing riskier interprocedural optimization.
5. **Introduce real calls, then IPO.** First solve symbol identity, `Replace`,
   C0 routines, argument adaptation, surviving-call lowering, and module
   lifetime; add effect inference before enabling controlled inlining.

Removing shadow/classic-writer machinery is cleanup, not an unblocker. Keep it
until the direct lowerer and module pipeline have equivalent diagnostic and
differential coverage. Keep classic encoding replay permanently.

## Current pipeline

The normal deferred Glulx path is:

```text
Inform source
  -> streaming directive/routine/statement/expression parsing
  -> direct LLVM construction interleaved with parsing
  -> retained LLVM function + deferred routine record
  -> per-function verify and LLVM pass pipeline
  -> global-pointer legalization and verify
  -> LLVM-to-Glulx classification, validation, liveness, and slot assignment
  -> buffered assembly_instruction / label events
  -> classic assembleg_instruction encoding
  -> branch deletion/shortening, label relocation, and backpatch recording
  -> story-file construction
```

The pass driver parses the program, compiles veneer routines, emits all
deferred routines, and then refreshes tables that observed placeholder routine
addresses (`src/inform.c:1029-1057`). Deferral is disabled for Z-code,
debug/Infix modes, and dead-routine stripping (`src/asm.c:2460-2480`). The
architecture therefore has an eager path as well as the normal deferred path.

### Parse and routine construction

There is no durable routine AST. `parse_routine` opens assembler/backend state,
then statements and expressions generate while tokens are consumed. A routine
starts direct construction through `assemble_routine_header` and
`llvm_direct_routine_begin` (`src/asm.c:2703-2869`,
`src/llvm_codegen.c:706-767`).

Each routine is an `i32` LLVM function. Every source local is initially both a
function parameter and an alloca initialized from that parameter; `mem2reg`
must remove all allocas before lowering (`src/llvm_codegen.c:731-765`,
`src/llvm_lower.c:632-634`). The shared module and context live for the compile,
but functions are currently optimized, lowered, and deleted one at a time
(`src/llvm_codegen.c:33-35`, `src/llvm_codegen.c:2288-2347`,
`src/llvm_codegen.c:2412-2425`). The module is currently shared storage, not an
interprocedural optimization unit.

Expression trees are transient nodes in the global `ET` arena. The same node
contains parse topology, an `assembly_operand`, and classic code-generation
annotations (`src/header.h:1006-1024`). Classic generation destructively marks a
node consumed (`src/expressc.c:3255`), which creates an ordering contract:
direct quantity generation must happen before `code_generate`
(`src/expressc.c:4928-4936`). That ordering is manually repeated at callers,
for example in `src/states.c:208-249` and `src/states.c:672-674`.

The direct expression walk deliberately reproduces Inform's non-obvious
evaluation order: computed subtrees execute right-to-left, but leaf variable
reads occur later in operand/decode order (`src/expressc.c:3644-3662`,
`src/expressc.c:4541-4551`). Conditions, short-circuiting, and value-form
booleans build explicit LLVM CFG and phis (`src/expressc.c:4372-4914`).

Under the default direct parser writer, the classic expression walk is skipped
for ordinary statement contexts. A separate diagnostics-only walk reproduces
the diagnostics that used to be side effects of classic emission
(`src/expressc.c:3258-3567`, `src/expressc.c:5120-5136`). The source itself
documents deliberate omissions, so this is not literally an exact mirror
(`src/expressc.c:3270-3274`).

Statement handlers construct source-level control flow through a broad
`llvm_direct_*` API while still containing classic assembler calls. During the
default direct build those classic instruction calls are discarded at the
capture seam (`src/asm.c:2060-2071`). This gives the backend excellent access
to source semantics, but distributes backend construction across
`expressc.c`, `states.c`, `syntax.c`, and `asm.c`.

### Parser-state ownership

The parser observes assembler state while parsing the rest of a routine:

- `execution_never_reaches_here` affects implicit returns and unreachable
  handling.
- `labeluse[]` affects forward-label materialization.
- `sequence_point_follows` is consumed by instruction emission.

The coupling is described in `src/asm.c:1068-1092`. The direct backend
therefore mirrors classic reachability, entered blocks, and branch-target use
(`src/llvm_codegen.c:114-276`). Exactly one implementation writes the
parser-visible globals. In the default mode the direct model writes; with
`I6_LLVM_PARSER_WRITER=classic`, classic writes and the direct model can be
cross-checked independently.

This single-writer rule is a sound migration discipline. It is not, however, a
clean parser/backend boundary. A backend change can alter later parsing by
getting a reachability transition or label-entry rule wrong. In default mode
the independent cross-check is necessarily disabled because the globals are
the model itself (`src/llvm_codegen.c:264-276`).

Default direct-writer mode also forces shadow retention off because classic-
timed snapshots would be unsound (`src/asm.c:2854-2860`). A later direct build,
verification, pass, legalization, or lowering failure is therefore a compile
error, not graceful per-routine fallback (`src/asm.c:2642-2652`,
`src/asm.c:3024-3036`). This is intentional and tested
(`tests/directIrTest.nix:190-211`, `tests/directIrTest.nix:343-349`), but it
means comments that promise routine fallback need a mode qualification.

### LLVM dialect and optimization

The optimizer does not consume unrestricted LLVM IR. It consumes a private
dialect made of:

- native integer operations, CFG, phis, selects, loads, and stores;
- globals named `i6.g<number>`;
- symbolic constants represented by `i6.sym(marker, value, symindex)`;
- opaque opcode calls named `i6.<opcode>`, with `.s`, `.br`, and `.ss2`
  protocol suffixes;
- verbatim calls named `i6.custom.<code>.<flags>.<forms>` and
  `i6.raw.<opcode>.<forms>`;
- helpers including `i6.deref`, `i6.stkpush`, `i6.stkpop`,
  `i6.catchtok`, `i6.catchflag`, and `i6.codebytes.<index>`.

The producer constructs those protocols throughout
`src/llvm_codegen.c:867-1157` and `src/llvm_codegen.c:1626-2219`. The consumer
parses and classifies them in `src/llvm_lower.c:262-304` and
`src/llvm_lower.c:465-628`, then decodes them again during emission in
`src/llvm_lower.c:1380-1452` and `src/llvm_lower.c:1529-1658`.

The pass pipeline is a fixed, textual, per-function pipeline:

```text
mem2reg, instcombine, simplifycfg, loop-mssa(licm), gvn,
jump-threading, dce, simplifycfg
```

See `src/llvm_codegen.c:48-53` and `src/llvm_codegen.c:2288-2333`.
`unmerge_pointer_selects` then converts optimizer-created pointer selections
among Inform globals into integer tags and direct global accesses
(`src/llvm_codegen.c:452-656`).

Opaque call attributes are a semantic firewall. Pure floating-point helpers,
readonly memory/query operations, and RNG operations receive progressively
narrower effects; unknown operations remain full barriers
(`src/llvm_codegen.c:355-450`). Stream operations correctly remain barriers
because filter I/O can call arbitrary VM code. This conservatism is one of the
backend's strongest correctness choices.

### Lowering

`llvm_lower_routine` is organized as validation/planning followed by emission
(`src/llvm_lower.c:20-25`, `src/llvm_lower.c:1791-1918`). Phase A:

1. classifies every instruction into slot, fused, alias, or skipped form;
2. validates that operands can become `assembly_operand` values;
3. computes liveness and cross-block use;
4. finds phi-copy hazards;
5. assigns target local slots and scratch slots.

Parameters keep source-local slots. Phis and cross-block values get dedicated
slots; block-local values share a simple linear-scan pool
(`src/llvm_lower.c:801-957`). Phi copies are emitted on predecessor edges and
staged when the parallel assignment reads another phi in the destination block
(`src/llvm_lower.c:864-905`, `src/llvm_lower.c:1191-1215`).

Despite its header comment, the lowerer is already a target instruction
selector, SSA destructor, and local allocator, not a plain shape copier. It:

- fuses compares into branches and selects (`src/llvm_lower.c:228-247`);
- materializes value-form comparisons and selects
  (`src/llvm_lower.c:1219-1251`);
- expands unsigned division, min/max, funnel shifts, and absolute value
  (`src/llvm_lower.c:1253-1378`);
- reconstructs stack, branch, two-store, custom, and raw opcode protocols
  (`src/llvm_lower.c:1380-1658`);
- chooses branch inversion and immediate fallthrough, creates phi edge stubs,
  and linearly lowers switches (`src/llvm_lower.c:1671-1785`).

LLVM basic-block list order is physical Glulx layout. There is no independent
block-layout plan or target cost model.

### Post-lowerer emission

Phase B builds a private `llvm_lowered_routine` with product-local labels. The
assembler validates the complete product, patches the header, allocates and
remaps real labels, and only then replaces the event buffer
(`src/llvm_lower.c:1872-1917`, `src/asm.c:1393-1577`). Replay restores event
snapshots and routes instructions through
`assembleg_instruction` (`src/asm.c:1321-1361`).

The classic encoder remains responsible for:

- opcode number width and operand mode bytes (`src/asm.c:2135-2163`);
- operand count, branch/store roles, and compact constants
  (`src/asm.c:2168-2269`);
- global and local addressing modes (`src/asm.c:2270-2322`);
- branch-use reconstruction and symbolic branch operands;
- branch deletion and byte/short/long selection
  (`src/asm.c:3519-3592`);
- final label offsets and backpatch records (`src/asm.c:3594-3745`).

This reuse is architecturally correct. Replacing it with an LLVM-owned byte
encoder would duplicate mature target logic and increase risk without opening
meaningful optimization scope.

## Findings

### Resolved: lowering output is transactional

The lowerer now validates catch-token pairing and encoder operand limits in
Phase A, emits Phase B into a private `llvm_lowered_routine`, and uses
product-local labels (`src/llvm_lower.c:531-548`,
`src/llvm_lower.c:1048-1114`, `src/llvm_lower.c:1872-1917`). Any Phase B failure
discards that product without touching assembler state.

`llvm_commit_lowered_routine` validates event kinds, opcode descriptors and
arity, store and branch operands, custom metadata, label definitions, and
opaque data indexes before patching the header or resetting the current event
buffer. It then allocates real assembler labels and remaps all branch operands
during the commit (`src/asm.c:1393-1577`). This closes the original partial-
output/success-reporting hole while preserving the classic replay path when a
sound shadow exists.

### High: the private LLVM dialect has no single enforceable schema

The dialect's ABI is split across producer names, lowerer string parsers,
opcode metadata accessors, flag constants, effect lists, and emission switches.
LLVM's type checker can verify argument types but not the meaning of `.br`,
`.ss2`, form characters, symbolic constants, or target operand roles.

Some consumer assumptions are not validated:

- `i6.sym` is skipped during classification and validation, but `resolve`
  unconditionally reads three constant integer operands
  (`src/llvm_lower.c:465-470`, `src/llvm_lower.c:745-751`,
  `src/llvm_lower.c:1013-1034`).
- global names are accepted by `i6.g` prefix and decoded with unchecked
  `atoi` (`src/llvm_lower.c:446-462`, `src/llvm_lower.c:988-995`).
- verbatim form characters are counted selectively in Phase A, while Phase B's
  switch has no invalid-character case (`src/llvm_lower.c:555-577`,
  `src/llvm_lower.c:1570-1595`).

Today the direct producer emits valid forms. The missing boundary becomes more
dangerous when LLVM versions change shapes or when module optimization and
real calls are introduced.

Recommended direction:

- define one opcode/dialect descriptor schema containing helper identity,
  operand roles, result shape, branch/store behavior, stack protocol, and
  conservative effects;
- share one parser/validator for any unavoidable name encoding;
- validate every helper's exact signature and semantic operands before
  optimization and again before lowering;
- keep exceptional semantic expansions explicit, but derive ordinary opaque
  construction and reconstruction from the shared descriptor.

### High: parsing and code generation are not independent stages

The streaming parser itself is not a defect; rewriting the whole frontend into
an AST compiler would be disproportionate. The architectural issue is that the
parser consumes an operational projection of the selected backend. Direct
generation has to duplicate reachability, label-entry, constant-branch, and
implicit-return behavior, and classic generation historically carried
semantic diagnostics.

The result is nonlocal change risk:

- a new statement needs parser code, direct CFG construction, reachability
  transitions, label tracking, and usually classic compatibility;
- a change to classic expression diagnostics may require a corresponding
  change in `diagnose_code_from`;
- a caller can consume an expression tree in the wrong order;
- default direct mode cannot independently cross-check its parser-state model.

The appropriate long-term boundary is a small frontend semantic sink, not
necessarily a retained whole-routine AST. Parsing should emit typed operations
such as value, condition, branch, label, return, call, and validated inline
opcode, while one frontend-owned control-flow state decides reachability and
label materialization. Diagnostics should run during parse/semantic validation,
not as an emitter side effect. Classic and LLVM generation can then consume the
same decisions without either one driving the parser.

### Medium-high: lowering input context remains ambient

`llvm_lower_routine` takes a module it does not use, while its real inputs and
operand resolution still include `no_locals` and symbol tables
(`src/llvm_lower.c:1791-1811`). Output is now isolated in a complete product
until `asm.c` validates and commits it, so labels, custom metadata, the header,
and the current event buffer are no longer mutated during Phase B.

Deferred emission compounds this with a manually restored subset of compiler
context (`src/asm.c:2497-2510`, `src/asm.c:2605-2628`). If the lowerer or encoder
starts consulting another per-routine global, the deferred path must be updated
manually.

The target boundary is now an explicit product:

```text
lowered_routine {
    required_local_count
    events[]              // instruction, label, or opaque byte region
    product-local labels
    custom opcode metadata
}
```

The remaining architectural improvement is to pass the lowerer's ambient
inputs through an explicit context and expose the product to a direct test
harness. The transactional output boundary itself is implemented and does not
require replacing `assembly_instruction` or the classic encoder.

### High: the optimization/lowering semantic boundary needs a definedness policy

The builder correctly avoids native LLVM operations where Glulx-defined
behavior would be LLVM UB, notably division and oversized shifts
(`src/llvm_codegen.c:1002-1056`, `src/llvm_codegen.c:1902-1941`). That policy is
sound but incomplete as an architectural contract.

The lowerer accepts `undef` and `poison` as zero, treats `freeze` as an alias,
and chooses a fixed edge for poison conditions (`src/llvm_lower.c:384-388`,
`src/llvm_lower.c:647-662`, `src/llvm_lower.c:998-1010`,
`src/llvm_lower.c:1230-1245`, `src/llvm_lower.c:1710-1720`). This is safe only if
no optimized poison can represent a Glulx behavior that should remain defined.
More aggressive module passes and inlining make that assumption harder to
audit.

Before broadening optimization, define one policy:

- direct IR construction must avoid introducing UB for all defined Glulx
  executions;
- post-pass verification/legalization rejects poison-dependent control or
  observable values unless their chosen value is proven semantically free;
- `freeze` is lowered according to that policy rather than assumed free in all
  contexts.

### Medium-high: target lowering is underpowered and its ownership policy is stale

`REVIEW.md` says profitability belongs outside the lowerer and describes the
lowerer as assigning slots, copying phis, and fusing one shape. The source has
already outgrown that description: compare-select fusion and several target
expansions are in the lowerer (`src/llvm_lower.c:228-247`,
`src/llvm_lower.c:1253-1378`).

SSA destruction and destination selection are inherently target-lowering
responsibilities. They cannot be solved entirely by generic IR canonicalization
because Glulx costs depend on:

- whether an operation can write its final local/global destination;
- whether phi input and output slots can coalesce;
- whether an edge needs copies or a stub;
- whether a local slot is below 64 and uses a one-byte offset
  (`src/asm.c:2304-2322`);
- whether a branch falls through or is later deleted by the encoder.

Current assignment gives every phi and cross-block value a dedicated slot and
does no general coalescing (`src/llvm_lower.c:907-954`). Stores then commonly
copy from a temporary slot to the final global (`src/llvm_lower.c:1521-1527`).
This is one underlying architectural cause of several Issue 3 regressions.

The correct policy is not "no profitability in the lowerer." It is:

- generic algebraic and CFG optimization belongs in LLVM/legalization;
- deterministic target representation, SSA destruction, copy coalescing,
  destination forwarding, slot numbering, and block layout belong in the
  lowerer;
- with unknown branch frequency, transformations should be pathwise
  non-worsening or use an explicit target cost model, never infer likelihood
  from operand shape.

### Medium-high: the interprocedural plan lacks necessary architecture

`REVIEW.md:57-87` correctly targets devirtualization and selective inlining,
but the current architecture cannot yet lower a surviving real IR call. The
lowerer accepts known intrinsics and `i6.*` helpers; any other function call is
rejected (`src/llvm_lower.c:465-467`, `src/llvm_lower.c:628-629`). Real calls
also do not automatically gain inferred effects because the current pipeline
has no module effect-inference pass (`src/llvm_codegen.c:48-53`).

Other prerequisites are:

- stable routine-symbol-to-function identity; LLVM names are uniquified source
  names, while retained units separately carry `routine_symbol`
  (`src/llvm_codegen.c:741-748`, `src/llvm_codegen.c:2405-2409`);
- explicit `Replace` semantics and deferred address mapping
  (`src/asm.c:2567-2594`);
- a policy for C0 stack-argument routines, whose dynamic arguments remain on
  the real VM stack (`src/llvm_codegen.c:62-75`,
  `src/llvm_codegen.c:716-720`);
- argument adaptation for zero-filled missing and discarded extra arguments;
- lowering or revirtualization of non-inlined direct calls;
- a module lifecycle that does not delete each callee before callers are
  processed.

Recursion and address-taken status should be separated from call-site identity.
A proven direct recursive call can remain a real call but be excluded from
inlining. A routine being address-taken elsewhere does not make an independently
resolved direct call site indirect. `Replace` and C0 semantics are the stronger
initial exclusions.

### Medium: opcode semantics are duplicated beyond the LLVM dialect

`assembly_instruction` is a cross-target legacy record and does not contain
custom opcode metadata (`src/header.h:960-1004`). The transactional
`llvm_lowered_event` now carries that metadata explicitly, and commit transfers
it into the existing replay snapshot (`src/asm.c:1095-1112`,
`src/asm.c:1183-1205`, `src/asm.c:1552-1571`). Opcode arity and flags still come
from assembler tables, while memory effects and native IR translations live in
separate lists and switches.

The conservative default is safe, but adding an opcode can succeed classically
while being misgraded for LLVM, rejected by the lowerer, or reconstructed with
the wrong protocol. The remaining need is a shared semantic descriptor for
ordinary opcode construction, effects, validation, and reconstruction.

### Medium: global-pointer legalization is expensive bespoke semantics

`unmerge_pointer_selects` is necessary because LLVM combines pointers to
different `i6.g*` globals into forms the lowerer cannot address. Its store
rewrite reads every candidate and writes every candidate with either the new or
old value (`src/llvm_codegen.c:582-635`). Correctness relies on extra reads and
same-value writes of Inform globals being unobservable. It runs after the main
pipeline with only verification afterward (`src/llvm_codegen.c:2318-2329`).

This is a large, optimizer-shape-sensitive legalization surface. It should be
measured separately, receive adversarial phi/select tests, and ideally be
prevented by a better target-global representation or lowered as a direct
target selection rather than expanded into many loads/stores.

### Medium: reported emitted counts are not final target costs

`n_emitted` counts buffered lowerer events (`src/llvm_lower.c:1048-1080`). The
classic encoder can later delete an unconditional jump and change branch widths
(`src/asm.c:3531-3592`). Non-instruction byte regions also do not correspond to
an opcode count. Local slot numbering changes encoded operand width.

Dynamic dispatch remains the primary runtime metric, as `REVIEW.md` says. A
static target cost model for inlining or lowering additionally needs
post-encoder executable opcode count, encoded bytes, opcode classes, frame
slots, and local-offset widths. The current `emitted=` number is useful as a
lowerer-plan diagnostic, not a final opcode count.

The useful comparison is not only the optimized final output against classic.
Each routine should report the same target metrics before and after the
optional LLVM optimization pipeline. The raw builder function is not a valid
"pre-opt" target baseline because it still contains allocas and depends on
`mem2reg`, which the lowerer explicitly requires. Use this staging instead:

```text
builder IR
  -> mandatory lowering normalization (at least mem2reg)
  -> clone/snapshot as normalized-pre-opt
  -> optional optimization pipeline
  -> post-opt

normalized-pre-opt -> target-shape legalization -> lowerer -> isolated encoder
post-opt           -> target-shape legalization -> lowerer -> isolated encoder
```

Record legalization deltas separately on both branches. This prevents
optimizer-induced pointer shapes from making the post-opt side incomparable
while avoiding attribution of mandatory lowering preparation to LLVM's
optional optimization gains.

For each side, collect:

- lowerer event count, retained only as a planning diagnostic;
- final executable opcode count after jump deletion;
- static opcode histogram;
- encoded routine bytes, with header and body reported separately;
- required frame slots and the number of local operands widened past slot 63;
- branch forms and branches deleted by the encoder;
- non-instruction byte regions reported separately as opaque data and excluded
  from opcode counts.

This separates where a change helped or hurt:

- normalized IR to optimized IR shows LLVM's contribution;
- optimized IR to lowerer events shows target selection and SSA-destruction
  expansion;
- lowerer events to encoded output shows branch deletion, branch width, local
  width, and constant/addressing-mode effects;
- classic versus optimized encoded output shows the remaining end-to-end
  code-generation gap.

Both snapshots must be measured with the same target assumptions and without
committing either result to story/compiler state. That requirement reinforces
the need for a transactional `lowered_routine` and an isolated encoder/counting
sink. It also avoids perturbing routine addresses, symbols, labels, feature
flags, and backpatch tables merely to collect diagnostics. Dynamic dispatch
still determines runtime value; the paired static measurements explain where
the dispatch and size changes originated.

This should become an optimization-selection boundary, not diagnostics only:

```text
normalized baseline IR
  -> dry-run lower + dry-run encode -> baseline target cost

clone baseline IR
  -> candidate optimization/legalization
  -> dry-run lower + dry-run encode -> candidate target cost

compare under the selected deterministic policy
  -> commit only the selected lowered product
```

LLVM passes mutate functions in place, so rejecting a candidate requires either
optimizing a cloned function/module or retaining a restorable baseline. The
lowered products must also outlive the comparison rather than being committed
and freed inside `llvm_lower_routine`. Split the API into build, inspect, commit,
and dispose operations; make the encoder's sizing pass use isolated label,
feature, and backpatch state so its result is exact but side-effect free.

The acceptance policy must match the optimization's intended guarantee. A
whole-routine opcode or byte total is useful for code-size gating but does not
prove runtime non-worsening: an optimization may improve one path and worsen
another. When branch frequency is unknown, CFG transformations should use
pathwise non-worsening costs where feasible. Profile-weighted acceptance is a
separate, explicit policy rather than something inferred from operand shape.

### Medium: LLVM-version compatibility is insufficiently isolated

The pass pipeline is a version-sensitive textual string, memory effects use
private numeric masks with version conditionals, and attribute-kind lookup is
not checked (`src/llvm_codegen.c:23-31`, `src/llvm_codegen.c:48-53`,
`src/llvm_codegen.c:364-376`). A pass name or optimized shape change can cause a
compile failure in default no-shadow mode. The main reproducible environment
tests one LLVM release.

At minimum, supported LLVM versions need a small build/test matrix, exact LLVM
error messages should be retained instead of consumed as generic failures
(`src/llvm_codegen.c:2298-2324`), and dialect verification should make version
drift fail before output mutation.

### Low-medium: scale and API typing

Lowerer value and block lookup are linear scans (`src/llvm_lower.c:164-202`),
which can become quadratic on large generated routines. The public direct API
also aliases values and blocks as `void *` and exposes a very broad frontend-to-
backend surface (`src/header.h:2276-2378`). These are not current correctness
failures, but typed opaque wrappers and indexed lookup tables would make future
module work safer.

## Invariants worth preserving

The following invariants are load-bearing and should be made more explicit,
not removed casually:

1. One parser-state writer owns reachability and label-use decisions.
2. A routine is wholly direct-lowered or wholly classic; there are no mixed
   instruction islands.
3. Source evaluation order is preserved even when leaf reads and subtree
   effects have different timing.
4. Native LLVM operations are used only when LLVM and Glulx semantics agree.
5. Backpatchable values remain symbolic until final layout.
6. Opaque effect attributes conservatively include faults and callbacks.
7. Symbolic VM-stack values do not cross control-flow boundaries.
8. All optimized shapes are accepted or rejected before output replacement.
9. Phi edge copies implement parallel assignment.
10. Parameters retain the source-local calling convention.
11. Branch targets remain symbolic until the classic transfer pass.
12. Deferred routine addresses resolve through symbols, not parse-time PCs.
13. The classic encoder remains the sole owner of physical Glulx encoding and
    backpatching.

The current implementation achieves these invariants, including transactional
rejection before output replacement.

## Test assessment

The repository has strong end-to-end coverage for a compiler project of this
size:

- direct-vs-classic transcript comparisons;
- strict and unchecked arithmetic/memory fault behavior;
- deferred routine address and `Replace` timing;
- large dynamic limits and multi-pair local headers;
- inline assembly, stack operations, custom opcodes, and catch/throw;
- dynamic instruction ceilings;
- glulxercise with an explicitly pinned layout-sensitive failure set.

The important missing layers are architectural tests:

1. No direct lowerer tests construct LLVM dialect IR and assert either a
   lowered event product or a Phase A rejection.
2. No test forces a Phase B precondition failure such as a malformed
   `catchtok`/`catchflag` relationship.
3. No adversarial phi suite forces swaps/cycles, critical-edge stubs, duplicate
   switch destinations, and values live across non-layout edges.
4. No focused tests prove the pure, readonly, inaccessible-memory, and full-
   barrier effect classes against callbacks, aliasing, faults, and RNG order.
5. No LLVM-version matrix exercises pass parsing, attributes, and post-pass
   dialect shapes.
6. The classic-writer cross-check is not a first-class test gate despite being
   the only independent validator of the default parser-state model.
7. Static diagnostics measure lowerer events, not final encoded opcodes, bytes,
   or local-width transitions.

The next test infrastructure investment should be a lowerer harness around an
explicit `lowered_routine` product. Until that refactor, a test-only API can
still construct a module/function, prepare routine context, invoke the lowerer,
and inspect captured events.

## Comparison with `REVIEW.md`

### Where it is right

`REVIEW.md` correctly identifies the three main performance constraints:

- opaque calls limit the optimization horizon to one routine;
- conservative effect classes serialize operations;
- current SSA-to-Glulx translation loses copies, branches, and layout quality
  relative to classic generation.

It is also right to keep dynamic dispatch as the primary runtime signal, to
retain classic encoding replay, to require an explicit contract before
weakening stream effects, and to treat deferred routine-address timing as a
standing invariant.

### Claims that need qualification or correction

- "The whole language is representable" (`REVIEW.md:3-7`) conflicts with the
  remaining custom two-store reject documented at `REVIEW.md:209-212` and
  tested at `tests/directIrTest.nix:190-200`.
- "The fallback story is unchanged" (`REVIEW.md:29-31`) is false in default
  direct-writer mode, where no sound shadow exists and rejection is fatal.
- `diagnose_code_from` does not reproduce diagnostics literally exactly; its
  documented omissions are at `src/expressc.c:3270-3274`.
- the lowerer is not a plain translator that fuses only compare-to-branch.
  Compare-to-select and substantial target expansions already exist.
- adding generic `memory(readwrite)` to `astore*` does not narrow an unannotated
  call's memory behavior enough to create the claimed optimization. A useful
  refinement needs a narrower modeled VM memory class or another sound
  no-callback distinction.
- real IR calls do not by themselves infer effects; the module pipeline must
  include an appropriate inference mechanism.
- "suppress" InstCombine's signed-to-unsigned division canonicalization during
  later legalization is misstated. Legalization can recognize and reverse the
  shape, or the pipeline must change where the canonicalization happens.
- `emitted=` counts lowerer events, not final encoded opcodes.

### Priorities the roadmap misses

- direct malformed-dialect and transaction-failure tests remain a correctness
  prerequisite for broader module optimization.
- poison/definedness is a gate before stronger IPO, not a side item.
- surviving real calls, routine identity, `Replace`, C0 routines, and module
  lifetime must be designed before devirtualization can safely land.
- copy coalescing, destination forwarding, slot numbering, and switch-stub
  deduplication are one target-aware SSA-destruction project, not isolated
  peepholes.
- an inliner cost model needs post-encoder target costs, not lowerer event
  counts.
- global-pointer legalization is a potential target regression source worth
  measuring independently.

### Shadow-removal sequencing

Removing shadow events and classic-writer mode reduces conceptual and code
surface, but it does not clear the three performance bottlenecks. Default mode
already stores no shadow, and `REVIEW.md` reports that removing the classic tree
walk did not materially improve compile time. The remaining classic-writer mode
is currently valuable for:

- independently checking parser-state semantics;
- compiling valid constructs the direct path still rejects;
- isolating LLVM-version shape drift;
- differential diagnosis of new module-pipeline bugs.

It should be removed only after a broad corpus, explicit language-subset
decision, direct lowerer tests, and a stable module pipeline make those uses
replaceable. Encoding replay and the classic encoder should remain regardless.

## Recommended target architecture

The repository does not need a wholesale rewrite. The smallest coherent target
has five boundaries.

### 1. Frontend semantic operations

Keep streaming parsing, but move parser decisions out of emitter side effects.
A routine builder should receive validated operations and own frontend CFG
state. Expression diagnostics should run before either backend. Expression tree
consumption should be explicit in the API.

### 2. Verified Inform LLVM dialect

Treat the IR as a named dialect with one descriptor registry and verifier.
Verify helper signatures, symbolic operands, globals, effects, stack protocol,
and target forms before and after optimization. Keep opaque calls where they are
the right semantic representation.

### 3. Module optimization unit

Retain routine functions and stable symbol identities in one module. Introduce
real direct calls first without inlining, including a defined surviving-call
lowering path. Add effect inference deliberately. Only then enable selective
inlining.

### 4. Transactional target lowerer

This boundary is now implemented: lowering builds a complete
`llvm_lowered_routine` containing required frame layout, product-local labels,
custom metadata, and events, and `asm.c` commits it only after validation. Keep
target-aware SSA destruction, destination forwarding, phi coalescing, slot
allocation, and deterministic block layout here.

### 5. Classic physical encoder

Accept the complete lowered product, emit the header and events, choose operand
and branch widths, relocate labels, and record backpatches. Report final opcode
count, bytes, frame slots, and width statistics back to diagnostics and cost
modeling.

## Recommended sequence

1. **Add adversarial lowerer/effect tests.** Cover malformed dialect forms,
   poison policy, phi cycles, switch edges, callbacks, faults, and RNG. Gate
   classic-writer cross-check mode.
2. **Measure pre/post target output.** After mandatory normalization, lower and
   encode an unoptimized snapshot and the optimized function into isolated
   sinks. Compare final opcode/byte/frame/operand-width metrics while keeping
   dynamic dispatch as the primary runtime metric.
3. **Improve target-aware SSA destruction.** Implement destination forwarding,
   copy/phi coalescing, encoding-aware slot assignment, and shared switch-stub
   reuse. Prefer deterministic, pathwise non-worsening transformations when
   branch frequency is unknown.
4. **Introduce real calls without inlining.** Add stable symbol mapping,
   argument adaptation, `Replace` and C0 exclusions, recursion policy, and
   surviving-call lowering/revirtualization.
5. **Run a deliberate module pipeline.** Add effect inference with inlining
   disabled first; verify and legalize every function before any output.
6. **Enable controlled inlining.** Use Glulx costs that include final opcode
   classes, call/frame savings, code growth, slot pressure, and operand-width
   changes. Do not rely on native-target LLVM heuristics.
7. **Refine effects only with proof.** Start with focused contracts and tests;
   do not mark operations more freely based on likely program behavior.
8. **Remove migration machinery last.** Delete classic-writer/shadow support
   only when it no longer supplies unique correctness coverage. Retain event
   replay and classic physical encoding.

## Bottom line

The project has crossed the hard representation threshold: it can express most
Inform and Glulx behavior in an optimizable SSA pipeline while retaining the
upstream encoder. The next architectural gain will not come from broadening
construct coverage or deleting fallback machinery. It will come from making
the existing contracts explicit and transactional, then giving target-aware
SSA destruction and interprocedural optimization the information they need.

The mature endpoint is not "LLVM replaces the Inform backend." It is:

```text
frontend semantics
  -> verified Inform/Glulx LLVM dialect
  -> module optimization
  -> transactional Glulx lowering
  -> classic physical encoding and relocation
```

That preserves the best current decision, reuse of the classic encoder, while
removing the hidden state and implicit ABIs that make the path fragile today.
