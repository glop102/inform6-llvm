{ lib, runCommand, writeShellApplication, writeText, coreutils, diffutils, gnugrep
, glulxe, inform6-llvm, inform6-upstream, inform6lib }:

# Checks that whole programs compile entirely through the LLVM backend, that
# debug-file builds generate the same code, and that asterisk-traced routines work. The
# programs' behavior is checked in complianceTest.nix.

let
  cloakArgs = "+include_path=${inform6lib} +language_name=english";
  cloakDirect = runCommand "corpus-cloak-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G \
      ${cloakArgs} ${../stories/cloak.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  glulxerciseDirect = runCommand "corpus-glulxercise-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G \
      ${../stories/glulxercise.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  debugDirect = runCommand "corpus-debug-direct" { } ''
    mkdir "$out"
    cd "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G -k \
      ${../stories/direct-ir-phase1.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  # The same without diagnostics.
  cloakPlain = runCommand "corpus-cloak-plain.ulx" { } ''
    ${lib.getExe inform6-llvm} -G ${cloakArgs} ${../stories/cloak.inf} "$out"
  '';
  glulxercisePlain = runCommand "corpus-glulxercise-plain.ulx" { } ''
    ${lib.getExe inform6-llvm} -G ${../stories/glulxercise.inf} "$out"
  '';
  debugPlain = runCommand "corpus-debug-plain.ulx" { } ''
    ${lib.getExe inform6-llvm} -G ${../stories/direct-ir-phase1.inf} "$out"
  '';
  tracedSource = writeText "corpus-traced.inf" ''
    [ Plain x; return x + 1; ];
    [ Traced * x; return x + 2; ];
    [ Main; @setiosys 2 0; print Plain(1), " ", Traced(2), "^"; ];
  '';
  tracedDirect = runCommand "corpus-traced-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G \
      ${tracedSource} "$out/story.ulx" >"$out/compile.log" 2>&1
  '';
  tracedUpstream = runCommand "corpus-traced-upstream.ulx" { } ''
    ${lib.getExe inform6-upstream} -G ${tracedSource} "$out"
  '';
in
writeShellApplication {
  name = "inform6-llvm-test-corpus";
  runtimeInputs = [ coreutils diffutils gnugrep glulxe ];
  text = ''
    work=$(mktemp -d "''${TMPDIR:-/tmp}/inform6-corpus.XXXXXX")
    trap 'rm -rf "$work"' EXIT HUP INT TERM
    fail=0

    check_coverage() {
        if ! grep -aqE '^LLVM: backends direct=[0-9]+ rejected=0$' "$2/compile.log"; then
            echo "FAIL  corpus ($1 did not compile entirely through LLVM)"
            grep -a '^LLVM: ' "$2/compile.log" || true
            fail=1
        fi
    }
    check_coverage cloak ${cloakDirect}
    check_coverage glulxercise ${glulxerciseDirect}

    check_coverage debug-file ${debugDirect}

    # Measuring routines, optimized or not, leaves no trace in the story file.
    # The compiler itself checks that each comes out as it was measured.
    check_costs() {
        if ! cmp "$2/story.ulx" "$3"; then
            echo "FAIL  corpus ($1: diagnostics change the story file)"
            fail=1
        fi
        routines=$(grep -ac $'^LLVM-BACKEND\t.*\tbackend=direct\t' "$2/compile.log" || true)
        for stage in pre post; do
            costs=$(grep -acP "^LLVM-COST\t.*\tstage=$stage\t" "$2/compile.log" || true)
            if [ "$costs" -ne "$routines" ]; then
                echo "FAIL  corpus ($1: $costs costs for stage $stage of $routines routines)"
                fail=1
            fi
        done
        if grep -aP '^LLVM-COST\t.*\tstage=pre\tfailed=' "$2/compile.log" \
            | grep -avP '\tfailed=undefined address$'; then
            echo "FAIL  corpus ($1: unoptimized routines cannot be measured)"
            fail=1
        fi
    }
    check_costs cloak ${cloakDirect} ${cloakPlain}
    check_costs glulxercise ${glulxerciseDirect} ${glulxercisePlain}

    # Asking for a debugging file must not change the generated code.
    if ! cmp ${debugDirect}/story.ulx ${debugPlain}; then
        echo "FAIL  corpus (-k changes the story file)"
        fail=1
    fi

    # Asterisk-traced routines build direct IR like their neighbors (the
    # trace preamble feeds the builder); the trace output matches upstream.
    if ! grep -aq $'name=Traced\tbackend=direct\tstage=lower' \
        ${tracedDirect}/compile.log; then
        echo "FAIL  corpus (asterisked routine did not build direct IR)"
        fail=1
    fi
    if ! grep -aq $'name=Plain\tbackend=direct\tstage=lower' \
        ${tracedDirect}/compile.log; then
        echo "FAIL  corpus (routine beside an asterisked one lost direct IR)"
        fail=1
    fi
    timeout 30 glulxe ${tracedUpstream} </dev/null >"$work/tr-up.log" 2>&1 || fail=1
    timeout 30 glulxe ${tracedDirect}/story.ulx </dev/null >"$work/tr-d.log" 2>&1 || fail=1
    if ! cmp -s "$work/tr-up.log" "$work/tr-d.log"; then
        echo "FAIL  corpus (asterisk trace transcripts differ)"
        fail=1
    fi

    if [ "$fail" -eq 0 ]; then
        echo "ok    corpus"
    fi
    exit "$fail"
  '';
}
