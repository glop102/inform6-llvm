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

The devshell also provides `glulxe` for behavioral tests and
`glulxe-counted`, a separately patched reference interpreter which reports
`GLULXE_INSTRUCTION_COUNT=<n>` on stderr. Pass `--opcode-histogram` to also
emit `GLULXE_OPCODE_COUNT_0x<opcode>=<n>` records for every executed opcode.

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

## Tests and benchmarks

```
nix run .#tests              # build the stories, then run all test gates
nix run .#benchmarks         # run the Life, Cloak, and Advent benchmarks

make test                    # alias for nix run .#tests
make bench                   # alias for nix run .#benchmarks
```

The Nix apps are the reproducible path: each source under `stories/` is
compiled in its own derivation, and the runners receive the resulting `.ulx`
files together with the pinned interpreters. Those derivations are grouped by
compiler mode under `compiledStories.classic`, `compiledStories.forkClassic`,
and `compiledStories.direct` — for example,
`nix build .#compiledStories.direct.glulxercise`, whose output is the `.ulx`
file directly. Test and benchmark runners live in the flake apps rather than
the story packages, and each test selects its own stories from
`compiledStories` during evaluation.

The gates run by `nix run .#tests`:

- `tests/optimizationTest.nix` — direct lowering of a focused fixture, with
  aggregate, per-routine static, and dynamic instruction ceilings.
- `tests/complianceTest.nix` — mapped classic and direct stories run under
  `glulxe`, requiring identical behavior.
- `tests/zMachineTest.nix` — the Z-machine target is untouched by any of this.
- `tests/directIrTest.nix` — direct-IR backend coverage, rejects, and limits.
- `tests/corpusTest.nix` — the broader story corpus.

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

The benchmarks:

- `life.inf` is a Game of Life benchmark: 500 generations on a 64x48 torus,
  self-timed via `glk_current_time`. On an interpreter with Glk graphics
  (Gargoyle, WinGlulxe, ...) it draws each cell as a filled square in a
  graphics window; under the headless CheapGlk glulxe it falls back to text
  rendering. `tests/lifeBenchmark.nix` requires identical simulation output,
  alternates execution order, and reports timing median, minimum, maximum,
  and dynamic instruction totals. Set `BENCH_RUNS` to change the default of
  five runs per version.
- `cloak.inf` is a full library game walked end to end.
- `tests/adventBenchmark.nix` compiles Colossal Cave from the pinned
  [erkyrath/Inform6-Testing](https://github.com/erkyrath/Inform6-Testing)
  flake input (with its bundled 6/11 library) and plays a start-to-victory
  walkthrough under `glulxe --rngseed 1` for a deterministic dynamic-
  instruction comparison; nothing is vendored.

`make bench` reports deterministic classic-versus-LLVM dynamic instruction
totals, per-routine attribution, and opcode-mix differences.
`tests/attrib.py` joins a profiled run against a `$!asm` trace for the
per-routine attribution.

`cloak.inf` needs the Inform 6 standard library. Inside the devshell it is
provided automatically (the `inform6lib` flake input, exported as
`INFORM6_LIB`); outside, the scripts fall back to a clone at `tests/lib`:

```
git clone --depth 1 https://gitlab.com/DavidGriffith/inform6lib.git tests/lib
```

(The test scripts pass `+language_name=english` because the compiler's
default language include is capitalized "English", while the library ships
`english.h` — which matters on a case-sensitive filesystem.)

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
  different costs. Deterministic dispatch totals are the main regression
  signal and are reported alongside repeated wall-clock timings.
