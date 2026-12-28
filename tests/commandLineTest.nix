{ lib, runCommand, writeShellApplication, coreutils, diffutils, gnugrep
, glulxe, python3
, inform6-llvm, inform6-upstream }:

let
  mkDebug = name: compiler: runCommand name { } ''
    cp ${../stories/debug-file.inf} fixture.inf
    ${lib.getExe compiler} -G -k fixture.inf story >compile.log
    cp gameinfo.dbg "$out"
  '';
  debugUpstream = mkDebug "debug-file-upstream.dbg" inform6-upstream;
  debugFork = mkDebug "debug-file-fork.dbg" inform6-llvm;

  mkStripped = name: compiler: runCommand name { } ''
    mkdir "$out"
    ${lib.getExe compiler} -G '$OMIT_UNUSED_ROUTINES=1' \
      '$WARN_UNUSED_ROUTINES=1' ${../stories/unused-routines.inf} \
      "$out/story.ulx" >"$out/compile.log"
  '';
  strippedUpstream = mkStripped "unused-routines-upstream" inform6-upstream;
  strippedFork = mkStripped "unused-routines-fork" inform6-llvm;
in
writeShellApplication {
  name = "inform6-llvm-test-command-line";
  runtimeInputs = [ coreutils diffutils gnugrep glulxe python3 inform6-llvm ];
  text = ''
    work=$(mktemp -d "''${TMPDIR:-/tmp}/inform6-command-line.XXXXXX")
    trap 'rm -rf "$work"' EXIT HUP INT TERM
    fail=0

    if python3 ${./compareDebugFiles.py} ${debugUpstream} ${debugFork}; then
        echo "ok    debug-file"
    else
        echo "FAIL  debug-file (differs from upstream's)"
        fail=1
    fi

    # Dead-routine stripping: the same routines go as in upstream, and the
    # rest still find each other.
    if ! diff <(grep unused ${strippedUpstream}/compile.log) \
              <(grep unused ${strippedFork}/compile.log); then
        echo "FAIL  unused-routines (warnings differ from upstream's)"
        fail=1
    elif ! grep -q 'Routine "Dead" unused and omitted' \
            ${strippedFork}/compile.log; then
        echo "FAIL  unused-routines (nothing was omitted)"
        fail=1
    elif ! timeout 30 glulxe ${strippedUpstream}/story.ulx </dev/null \
                >"$work/upstream.log" 2>&1 \
         || ! timeout 30 glulxe ${strippedFork}/story.ulx </dev/null \
                >"$work/fork.log" 2>&1 \
         || ! cmp "$work/upstream.log" "$work/fork.log"; then
        echo "FAIL  unused-routines (stripped story behaves differently)"
        fail=1
    else
        echo "ok    unused-routines"
    fi

    # An assembly trace of routines with more frame slots than Inform allows
    # source variables.
    if inform6-llvm -a ${../stories/direct-ir-limits.inf} "$work/trace.ulx" \
            >"$work/trace.log" 2>&1; then
        echo "ok    assembly-trace"
    else
        echo "FAIL  assembly-trace (compiler failed)"
        fail=1
    fi

    # Glulx is the only target: -G changes nothing, a Z-machine version is an
    # error, and settings which only affect the Z-machine are ignored.
    source=${../stories/debug-file.inf}
    compile() {
        inform6-llvm "$@" >"$work/compile.log" 2>&1
    }
    if ! compile -G "$source" "$work/with.ulx" \
       || ! compile "$source" "$work/without.ulx" \
       || ! cmp "$work/with.ulx" "$work/without.ulx"; then
        echo "FAIL  target (-G changes the story file)"
        fail=1
    elif compile -v5 "$source" "$work/z5.ulx" \
         || ! grep -q 'only Glulx story files' "$work/compile.log"; then
        echo "FAIL  target (-v5 is not reported as unsupported)"
        fail=1
    elif ! compile "\$ZCODE_LESS_DICT_DATA=1" "$source" "$work/ignored.ulx" \
         || ! cmp "$work/with.ulx" "$work/ignored.ulx"; then
        echo "FAIL  target (a Z-machine setting is not ignored)"
        fail=1
    else
        echo "ok    target"
    fi

    exit "$fail"
  '';
}
