{ lib, writeShellApplication, python3, glulxe, inform6-llvm, inform6-upstream
, inform6-testing }:

# The programs of upstream's own regression suite get the same messages, and do
# the same, as with upstream. Takes optional names of programs to try only those.
writeShellApplication {
  name = "inform6-llvm-test-upstream-suite";
  runtimeInputs = [ python3 glulxe ];
  text = ''
    python3 ${./upstreamSuite.py} ${inform6-testing} ${lib.getExe inform6-upstream} \
        ${lib.getExe inform6-llvm} "$(command -v glulxe)" "$@"
  '';
}
