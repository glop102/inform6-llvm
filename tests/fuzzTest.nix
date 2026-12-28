{ lib, writeShellApplication, python3, glulxe, inform6-llvm, inform6-upstream }:

# Random programs behave as they do when compiled by upstream. Takes an optional
# first seed and number of programs.
writeShellApplication {
  name = "inform6-llvm-test-fuzz";
  runtimeInputs = [ python3 glulxe ];
  text = ''
    python3 ${./fuzz.py} ${lib.getExe inform6-upstream} ${lib.getExe inform6-llvm} \
        glulxe "$@"
  '';
}
