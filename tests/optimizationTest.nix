{ lib, runCommand, writeShellApplication, coreutils, diffutils, gnugrep
, glulxe, inform6-llvm, compiledStories }:

let
  compileLog = runCommand "optimization-llvm.compile.log" { } ''
    work=$(mktemp -d)
    cd "$work"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G \
      ${../stories/optimization-regressions.inf} opt.ulx >"$out" 2>&1
  '';
  jumpabsLlvmLog = runCommand "jumpabs-warning-llvm.compile.log" { } ''
    work=$(mktemp -d)
    cd "$work"
    ${lib.getExe inform6-llvm} -G \
      ${../stories/jumpabs-warning.inf} jumpabs.ulx >"$out" 2>&1
  '';
  classic = compiledStories.classic.optimization-regressions;
  direct = compiledStories.direct.optimization-regressions;
in
writeShellApplication {
  name = "inform6-llvm-test-optimization";
  runtimeInputs = [ coreutils diffutils gnugrep glulxe ];
  text = ''
    work=$(mktemp -d "''${TMPDIR:-/tmp}/inform6-opt.XXXXXX")
    trap 'rm -rf "$work"' EXIT HUP INT TERM
    fail=0

    jumpabs_warning='LLVM optimization does not preserve generated code addresses used by @jumpabs'
    if [ "$(grep -acF "$jumpabs_warning" ${jumpabsLlvmLog})" -ne 1 ]; then
        echo "FAIL  optimization (missing or duplicate jumpabs warning)"
        fail=1
    fi
    if ! grep -aqE '^LLVM: backends direct=[0-9]+ rejected=0$' ${compileLog}; then
        echo "FAIL  optimization (a routine did not use the LLVM backend)"
        fail=1
    fi

    run_story() {
        local story=$1 log=$2 status
        if timeout 30 glulxe "$story" </dev/null >"$log" 2>&1; then
            return 0
        else
            status=$?
        fi
        echo "FAIL  optimization ($(basename "$story") interpreter exited $status)"
        return 1
    }

    run_story ${classic} "$work/classic.log" || fail=1
    run_story ${direct} "$work/direct.log" || fail=1
    if [ "$fail" -eq 0 ] && ! cmp -s "$work/classic.log" "$work/direct.log"; then
        echo "FAIL  optimization (classic and direct transcripts differ)"
        fail=1
    fi
    if [ "$fail" -eq 0 ] && ! grep -aq '^done\.$' "$work/direct.log"; then
        echo "FAIL  optimization (completion marker missing)"
        fail=1
    fi

    if [ "$fail" -eq 0 ]; then
        echo "ok    optimization"
    fi
    exit "$fail"
  '';
}
