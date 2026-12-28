# inform6-llvm

An Inform 6 compiler with an LLVM-based code generator for the Glulx target.
The Glulx backend builds LLVM IR while parsing routines, runs LLVM's
optimization passes, and lowers the result to Glulx bytecode. LLVM is used as
a mid-level optimizer only; the output remains a normal Glulx story file
interpreted by existing VMs.

A fork of the upstream
[Inform 6 compiler](https://github.com/DavidKinder/Inform6), with the
sources moved under `./src/` and the LLVM modules added alongside them.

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

LLVM is optional at build time: the Makefile detects it via `llvm-config`
and, when it isn't found (or with `make WITH_LLVM=0`), builds
`src/llvm_stub.c` in place of the pipeline. A stub build compiles
everything classically — output is byte-identical to `$LLVM=0` — and prints
a note when optimization is requested. The Visual Studio project
(`visual_studio/inform6.vcxproj`, built by the Windows CI workflow) always
uses the stub.

## Usage

Same as upstream Inform 6. The LLVM pipeline is controlled by the `$LLVM`
option (Glulx only) and is **on by default**:

```
./inform6-llvm -G game.inf game.ulx              # direct-IR pipeline (default)
./inform6-llvm -G '$LLVM=0' game.inf game.ulx    # classic upstream codegen
```

`$LLVM=1` builds LLVM IR directly from expression and statement parsing,
optimizes it, and lowers it to Glulx bytecode. Zero selects classic
generation; any nonzero value selects direct IR.

Environment knobs, all diagnostic:

| Variable | Effect |
|---|---|
| `I6_LLVM_DIAGNOSTICS=1` | per-routine backend records and IR dumps |
| `I6_LLVM_PARSER_WRITER=classic` | classic generation writes parser state; restores the shadow stream, per-routine fallback, and the parser-state cross-check |
| `I6_LLVM_SHADOW=0` | disables retention of the classic fallback stream in classic-writer mode |

Under the default (direct parser writer) there is no retained shadow
stream, so a routine the direct path refuses is a **compile error**, not a
silent fallback. `I6_LLVM_PARSER_WRITER=classic` is the escape hatch that
turns such a refusal back into graceful per-routine classic generation.

Debug-file (`-g`) and Infix (`-X`) builds compile classically: sequence
points do not survive instruction reordering. The Z-machine target always
uses the classic path.

## Architecture

In Glulx mode the default path builds LLVM IR directly while expressions and
statements are parsed, before Glulx instructions are selected. At routine end:

1. `src/llvm_codegen.c` finalizes the directly built LLVM `i32` function.
2. LLVM runs a fixed per-function pass pipeline (`mem2reg`, `instcombine`,
   `simplifycfg`, LICM, GVN, jump threading, DCE, a final CFG
   simplification), followed by a global-pointer legalization pass.
3. `src/llvm_lower.c` validates the optimized shape, assigns Glulx
   representations and frame slots, plans block layout and phi copies, and
   builds a complete lowered routine product.
4. `src/asm.c` validates that product and commits it, replaying its
   instructions through the classic encoder, which keeps branch shortening,
   labels, and backpatching.

The last boundary is deliberate and permanent: LLVM never writes bytes. The
mature upstream encoder stays the sole owner of physical Glulx encoding,
operand widths, branch sizing, and relocation.

Locals begin as LLVM allocas and are promoted by `mem2reg`; source control
flow forms the CFG, Inform globals become `i6.g<n>` module globals, and
backpatchable symbols remain opaque `i6.sym` calls so they cannot constant
fold before addresses exist. Calls, Glk, stream operations, and most memory
operations remain opaque calls carrying conservative memory effects, because
LLVM cannot safely model the VM effects behind them. Native LLVM operations
are used only where LLVM and Glulx semantics agree — division and shifts are
represented natively only under the conditions that make them match.

Granularity is the routine, winner-take-all: a routine is wholly direct-
lowered or wholly classic. There are no mixed instruction islands inside a
routine, and the optimization horizon is currently one routine — every call
is a full optimization barrier for globals and RAM.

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

- `tests/optimizationTest.nix` — optimized routines and memory faults behave as
  they do upstream, and `@jumpabs` gets its warning.
- `tests/complianceTest.nix` — mapped classic and direct stories run under
  `glulxe`, requiring identical behavior.
- `tests/zMachineTest.nix` — the Z-machine target is untouched by any of this.
- `tests/directIrTest.nix` — direct-IR backend coverage, rejects, and limits.
- `tests/corpusTest.nix` — whole programs compile entirely through LLVM,
  and debug-file builds bypass it.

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
routine. Uncommitted changes are included, but new files must be `git add`ed
first.

## Stable limitations

- **`jumpabs` across routines is unsupported under optimization.** Glulx
  permits `jumpabs` to branch to an arbitrary absolute code address,
  including code in another function. Inform does not guarantee the
  generated instruction layout that arithmetic on routine addresses depends
  on, and LLVM optimization does not preserve it. The compiler warns when
  optimization is requested for code using `jumpabs`; such programs are
  unsupported under optimization.
- **Frame layout is out of contract.** Catch tokens and raw code-byte blobs
  that hardcode frame slot offsets observe a layout that lowering
  legitimately changes.
- **Debug-file and Infix builds bypass the pipeline entirely** (sequence
  points versus instruction reordering).
- **Dynamic dispatch count is the primary performance signal, but it is not
  a complete cost model.** Opcode handlers, operand modes, memory behavior,
  Glk work, host branch prediction, and accelerated routines all have
  different costs.
