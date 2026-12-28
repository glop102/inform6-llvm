{ lib, runCommand, writeShellApplication, writeText, coreutils, diffutils, gnugrep
, glulxe, inform6-llvm, inform6-upstream, inform6lib }:

# Checks that whole programs compile entirely through the LLVM backend, that
# debug-file builds bypass it, and that asterisk-traced routines work. The
# programs' behavior is checked in complianceTest.nix.

let
  cloakArgs = "+include_path=${inform6lib} +language_name=english";
  cloakDirect = runCommand "corpus-cloak-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G '$LLVM=1' \
      ${cloakArgs} ${../stories/cloak.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  glulxerciseDirect = runCommand "corpus-glulxercise-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G '$LLVM=1' \
      ${../stories/glulxercise.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  debugDirect = runCommand "corpus-debug-direct" { } ''
    mkdir "$out"
    cd "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G -k '$LLVM=1' \
      ${../stories/direct-ir-phase1.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  debugClassic = runCommand "corpus-debug-classic" { } ''
    mkdir "$out"
    cd "$out"
    ${lib.getExe inform6-llvm} -G -k '$LLVM=0' \
      ${../stories/direct-ir-phase1.inf} "$out/story.ulx" \
      >"$out/compile.log" 2>&1
  '';
  tracedSource = writeText "corpus-traced.inf" ''
    [ Plain x; return x + 1; ];
    [ Traced * x; return x + 2; ];
    [ Main; @setiosys 2 0; print Plain(1), " ", Traced(2), "^"; ];
  '';
  tracedDirect = runCommand "corpus-traced-direct" { } ''
    mkdir "$out"
    I6_LLVM_DIAGNOSTICS=1 ${lib.getExe inform6-llvm} -G '$LLVM=1' \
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
        if ! grep -aqE '^LLVM: backends direct=[0-9]+ fallback=0$' "$2/compile.log"; then
            echo "FAIL  corpus ($1 did not compile entirely through LLVM)"
            grep -a '^LLVM: ' "$2/compile.log" || true
            fail=1
        fi
        if grep -aq $'backend=classic\t' "$2/compile.log"; then
            echo "FAIL  corpus ($1 has a routine that opted out of LLVM)"
            fail=1
        fi
    }
    check_coverage cloak ${cloakDirect}
    check_coverage glulxercise ${glulxerciseDirect}

    # Debug-file builds bypass LLVM entirely (sequence points don't
    # survive reordering): no pipeline output, byte-identical to classic.
    if grep -aq 'LLVM' ${debugDirect}/compile.log; then
        echo "FAIL  corpus (debug build engaged the LLVM pipeline)"
        fail=1
    fi
    if ! cmp -s ${debugDirect}/story.ulx ${debugClassic}/story.ulx; then
        echo "FAIL  corpus (debug build is not byte-identical to classic)"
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
