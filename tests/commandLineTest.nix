{ lib, runCommand, writeShellApplication, coreutils, diffutils, gnugrep
, libxml2
, inform6-llvm, inform6-upstream }:

let
  mkDebug = name: compiler: runCommand name { } ''
    cp ${../stories/debug-file.inf} fixture.inf
    ${lib.getExe compiler} -G -k fixture.inf story >compile.log
    cp gameinfo.dbg "$out"
  '';
  debugUpstream = mkDebug "debug-file-upstream.dbg" inform6-upstream;
  debugFork = mkDebug "debug-file-fork.dbg" inform6-llvm;
in
writeShellApplication {
  name = "inform6-llvm-test-command-line";
  runtimeInputs = [ coreutils diffutils gnugrep libxml2 inform6-llvm ];
  text = ''
    work=$(mktemp -d "''${TMPDIR:-/tmp}/inform6-command-line.XXXXXX")
    trap 'rm -rf "$work"' EXIT HUP INT TERM
    fail=0

    extract_sequence_points() {
        local debug_file=$1 output=$2 count i xpath value
        count=$(xmllint --xpath 'count(//sequence-point)' "$debug_file")
        : >"$output"
        for ((i=1; i<=count; i++)); do
            xpath="concat(normalize-space(string((//sequence-point)[$i]/ancestor::routine[1]/identifier)), '|', normalize-space(string((//sequence-point)[$i]/address)), '|', string((//sequence-point)[$i]/source-code-location/file-index), '|', string((//sequence-point)[$i]/source-code-location/file-position), '|', string((//sequence-point)[$i]/source-code-location/line), '|', string((//sequence-point)[$i]/source-code-location/character))"
            value=$(xmllint --xpath "$xpath" "$debug_file")
            printf '%s\n' "$value" >>"$output"
        done
    }

    # Compare against a pinned-upstream compile of the same fixture instead of
    # checked-in golden values, so an upstream bump or fixture edit re-derives
    # both sides. The extraction must be non-empty, or a debug-format change
    # could blank both sides and pass.
    extract_sequence_points ${debugUpstream} "$work/upstream.tsv"
    extract_sequence_points ${debugFork} "$work/fork.tsv"
    if ! [ -s "$work/upstream.tsv" ]; then
        echo "FAIL  debug-file (no sequence points in upstream's debug file)"
        fail=1
    elif ! diff "$work/upstream.tsv" "$work/fork.tsv"; then
        echo "FAIL  debug-file (sequence-point locations differ from upstream)"
        fail=1
    else
        echo "ok    debug-file"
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
