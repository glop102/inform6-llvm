# inform6-llvm

An Inform 6 compiler for Glulx with an LLVM-based code generator. It builds
LLVM IR while parsing routines, runs LLVM's optimization passes, and lowers the
result to Glulx bytecode. LLVM is used as a mid-level optimizer only; the
output remains a normal Glulx story file interpreted by existing VMs.

A fork of the upstream
[Inform 6 compiler](https://github.com/DavidKinder/Inform6), with the
sources moved under `./src/` and the LLVM modules added alongside them. It
compiles only to Glulx: for Z-machine story files, use upstream.

Forward work — the roadmap, open findings, and everything still to be
measured — lives in [PLAN.md](PLAN.md).

## Building

A Nix package builds the compiler directly:

```
nix build
```

For source development, the devshell provides LLVM 21, clang, and make:

```
nix develop
make
```

The devshell also provides `glulxe` for behavioral tests.

LLVM 21 is required: the Makefile finds it through `llvm-config`.

## Usage

Same as upstream Inform 6, except that Glulx is the only target. `-G` is
accepted but not needed. Z-machine versions (`-v3` to `-v8`) are errors, while
settings and switches that only affect the Z-machine are ignored.

```
./inform6-llvm game.inf game.ulx
```

Setting `I6_LLVM_DIAGNOSTICS=1` in the environment prints records about each
routine, as fields separated by tabs. It does not change the story file.

- `LLVM-BACKEND` says whether the routine could be compiled. `input` and `emitted`
  are instructions of IR and of the lowerer, not of the story file.
- `LLVM-COST` says what the routine comes to in the story file, twice: for `stage=pre`
  without any optimization of the IR, and for `stage=post` as it is. `ir` and
  `legalized` count IR instructions before and after legalization, `events` those
  the lowerer made, and `opcodes` those left in the story file once the encoder
  has deleted needless jumps. `header`, `code` and `raw` are bytes: of the
  function header, of those instructions, and of code given as bytes, which is not
  counted in `opcodes`. The rest are the size of the stack frame, operands which
  need a two-byte offset into it, and the forms of the branches. If the
  unoptimized routine cannot be lowered, `failed` says why.
- `LLVM-OPCODES` has the number of each opcode, for the same two stages.

`I6_LLVM_DIAGNOSTICS=ir` also dumps the IR to `inform6-llvm-dump.ll`. That takes
long for a large program.

These are static counts. A routine with others put into it is larger, and may
well be faster.

There is no per-routine fallback: a routine that cannot be represented in IR is
a compile error naming the routine. The known unsupported construct is a custom
`@"..."` opcode with two store operands.

Asking for a debugging file (`-k`) does not change the generated code, so what
the file says about it is approximate; see the limitations below.

## Architecture

LLVM IR is built directly while expressions and statements are parsed, before
Glulx instructions are selected. Then:

1. At routine end `src/llvm_codegen.c` finalizes the directly built LLVM `i32`
   function, and keeps it.
2. Once the whole program is parsed, `src/llvm_calls.c` finds out which routine
   each call goes to, and has the routines optimized in such an order that the
   called ones come first. A call to a small routine is replaced by the routine,
   except in a routine which calls itself, where a larger stack frame would be
   multiplied by the depth of the recursion. Any other call is marked with what
   the routine does to memory.
   Each routine goes through a fixed LLVM pass pipeline (`mem2reg`, `instcombine`,
   `simplifycfg`, loop rotation, LICM, GVN, jump threading, dead store
   elimination, ADCE, simplification and loop unrolling). LLVM can partially
   unroll loops within its size limits; runtime unrolling is disabled.
   In this pipeline `simplifycfg` is restricted so
   that it does not evaluate
   both sides of a condition to save a branch, which costs more in Glulx.
   A second inlining step considers calls to small classifiers whose result
   is compared only for equality or inequality with a constant. It lets LLVM
   merge the paths that give the same answer and combine adjacent range
   checks. The compiler keeps the original caller and lowers both versions,
   accepting the specialized one only if it needs no extra local slots.
   This step can therefore also run on recursive callers.
   Legalization in `src/llvm_codegen.c` removes what Glulx has no form for:
   undefined values, pointers chosen between globals, narrow integers, and
   intrinsics. It also moves comparisons to their branches, delays global
   reads until needed, and schedules arithmetic on popped values so it can
   consume the stack operand directly. This includes the argument count
   at entry to a variable-argument routine.
3. `src/llvm_lower.c` validates the optimized shape, decides where each value
   lives, and builds a complete lowered routine product. Values never needed at
   the same time share a frame slot, above all a phi and its incoming values,
   which saves the copies between them. A value used once, later in the same
   block, is passed on the VM stack instead if nothing in between is in the way.
   An Inform global is used directly as an
   operand or destination while it holds the right value. Glulx can only
   compare by branching, so a condition of any size becomes a chain of branches
   which stops once the answer is known. Blocks are ordered to need few jumps,
   judging by the shape of the control flow alone.
4. `src/asm.c` validates that product and feeds its instructions through the
   encoder inherited from upstream, which handles branch shortening,
   labels, and backpatching. It can also do so only to measure the product, up to
   the point where anything else in the story would notice. That way what is
   measured is what the encoder does.

The last boundary is deliberate and permanent: LLVM never writes bytes. The
mature upstream encoder stays the sole owner of physical Glulx encoding,
operand widths, branch sizing, and relocation.

Locals begin as LLVM allocas and are promoted by `mem2reg`; source control
flow forms the CFG, Inform globals become `i6.g<n>` module globals, and
backpatchable symbols remain opaque `i6.sym` calls so they cannot constant
fold before addresses exist. Calls, Glk, stream operations, and most memory
operations remain opaque calls carrying conservative memory effects, because
LLVM cannot safely model the VM effects behind them. What each of these `i6.`
names means is defined in `src/llvm_dialect.c` alone: the operands of the
instruction and where each comes from, what the call does to the VM stack, and
the most it does to memory. Code generation builds calls from those
descriptions and the lowerer builds instructions from them. Every routine is
checked against them before it is optimized, and each instruction again as it
is lowered, so IR which does not mean what its names say is a compile error
and never wrong code. Native LLVM operations
are used only where LLVM and Glulx semantics agree — division and shifts are
represented natively only under the conditions that make them match.

Nothing a Glulx program does is undefined, so the IR built for a routine must not
be either. `src/llvm_defined.c` checks that before optimization. Afterwards it
gives a fixed value to any undefined one which LLVM has left where it makes no
difference. If something depends on one, such as a branch or a stored value,
that is a compile error.

A routine containing `@catch` keeps its locals in memory (`i6.l<n>`), because
`@throw` returns to it with whatever values they have by then.

Code is generated a routine at a time. A call is a full optimization barrier
for globals and RAM unless the routine it goes to is known and everything below
it has a known effect on memory. A routine registered with `@accelfunc`
can be replaced by the interpreter, so calls to it retain their full effects
and cannot be inlined. If the registration target cannot be resolved, this
restriction applies to every routine in the story.

## Tests

```
nix run .#tests              # build the stories, then run every test
make test                    # the same
```

Each source under `stories/` is
compiled in its own derivation, and the runners receive the resulting `.ulx`
files together with the pinned interpreters. Those derivations are grouped by
compiler under `compiledStories.classic` (upstream) and
`compiledStories.direct` (this compiler) — for example,
`nix build .#compiledStories.direct.glulxercise`, whose output is the `.ulx`
file directly.

The tests check correctness only. How many instructions the generated code
executes is a benchmark result, not a test.

The tests:

- `tests/optimizationTest.nix` — optimized routines behave as they do upstream,
  and `@jumpabs` gets its warning.
- `tests/complianceTest.nix` — mapped classic and direct stories run under
  `glulxe`, requiring identical behavior. `memory-effects.py` generates one which
  crosses every way of reading memory with every way of changing it;
  `vm-state.inf` covers the other state of the VM, `calls.inf` calls between
  routines, and `faults.inf` what happens up to a fatal error.
- `tests/fuzzTest.nix` — random programs, whose routines call each other and
  share globals, arrays and properties, behave as they do upstream. To try
  others, give a first seed and a count: `nix run .#testApps.fuzz -- 5000 2000`.
- `tests/lowererTest.nix` — hand-written and random IR given directly to the
  lowerer, in a build made for this test, does the same as an equivalent routine
  in Inform compiled by upstream; and IR which it cannot handle, or which is
  undefined, is refused. Like the fuzzer it takes a first seed and a count for
  the random part.
- `tests/recursionTest.nix` — routines can call themselves as deep as when
  compiled by upstream before a stack of upstream's default size is full. Those
  which cannot yet are listed in `tests/recursion.py`.
- `tests/upstreamSuiteTest.nix` — the programs of upstream's own regression suite,
  with its options, get the same errors and warnings and do the same as with
  upstream. What may differ is listed in `tests/upstreamSuite.py`.
- `tests/commandLineTest.nix` — debugging files agree with upstream's as
  far as optimization allows, unused routines are stripped as in upstream, and
  target switches behave as described above.
- `tests/directIrTest.nix` — direct-IR backend coverage, rejects, and limits.
- `tests/corpusTest.nix` — whole programs compile entirely through LLVM,
  and `-k` does not change the story file.

Exact expectations live in the test scripts, not here.

Two compliance stories exercise the API surface beyond ordinary game code:

- `veneer-compliance.inf` calls every veneer routine the Glulx compiler can
  emit (property/class machinery, strict-mode checks, print rules, class
  messages, `glk()`, dynamic strings, actions) with layout-independent
  output, compared transcript-for-transcript.
- `glulxercise.inf` is Andrew Plotkin's Glulx interpreter unit test
  (public domain, from <https://eblong.com/zarf/glulx/>), driven by
  `glulxercise.walk`. It is self-checking, so instead of a transcript diff
  the classic build must pass every check and the direct build may fail only
  the layout-sensitive checks pinned in `tests/complianceTest.nix`.

The `i7-*` stories are one-room games as Inform 7 writes them out, nearly all
Inform 7 runtime code. They come from the `inform6-testing` flake input.

`cloak.inf` needs the Inform 6 standard library, which comes from the
`inform6lib` flake input. The devshell exports its path as `INFORM6_LIB`. When
compiling by hand, pass `+language_name=english`: the compiler's default is
"English", but the library ships `english.h`, which matters on a
case-sensitive filesystem.

## Benchmarks

Benchmarks live in [if6-bench](https://github.com/glop102/if6-bench), which
compares this compiler with upstream by the number of instructions the
generated code executes. It only reports; it never fails a build.

To benchmark this working tree, run from the root of this repository:

```sh
nix run git+ssh://git@github.com/glop102/if6-bench --override-input inform6-llvm .
```

With a local checkout of if6-bench, give its folder instead. This always uses
the checkout as it is now, while the URL above can run a cached older version
for a while after a push (`--refresh` avoids that):

```sh
nix run ../if6-bench --override-input inform6-llvm .
```

Add `-- alu advent` to run only those benchmarks and break them down by
routine. Use `-- --sort hot advent` to rank by executed instructions in this
compiler's output, including routines with the same count upstream.
Uncommitted changes are included, but new files must be `git add`ed
first.

## Stable limitations

- **`jumpabs` across routines is unsupported under optimization.** Glulx
  permits `jumpabs` to branch to an arbitrary absolute code address,
  including code in another function. Inform does not guarantee the
  generated instruction layout that arithmetic on routine addresses depends
  on, and LLVM optimization does not preserve it. The compiler warns about code using `jumpabs`.
- **Some routines need more VM stack than with upstream**, because temporary
  values can take slots in the stack frame. The default `MAX_STACK_SIZE` is
  therefore twice upstream's. A program which sets its own, and recurses to
  nearly the limit of it, may need to raise it.
- **Frame layout is out of contract.** Catch tokens and raw code-byte blobs
  that hardcode frame slot offsets observe a layout that lowering
  legitimately changes.
- **Debugging files describe optimized code.** A statement's sequence point is
  missing if optimization removed or merged its instructions, and appears more
  than once if they were split up. The frame offset given for a local variable
  is only sure to hold its value on entry to the routine.
- **Dynamic dispatch count is the primary performance signal, but it is not
  a complete cost model.** Opcode handlers, operand modes, memory behavior,
  Glk work, host branch prediction, and accelerated routines all have
  different costs.
