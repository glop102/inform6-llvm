{ lib, writeShellApplication, python3, glulxe, inform6-llvm, inform6-upstream }:

# The lowerer does the right thing with IR which is written by hand, not made by
# the parser and the optimizer. Takes an optional first seed and number of random
# routines.
let
  testBuild = inform6-llvm.overrideAttrs {
    pname = "inform6-llvm-lowerer-test";
    env.NIX_CFLAGS_COMPILE = "-DLOWERER_TEST";
  };
in
writeShellApplication {
  name = "inform6-llvm-test-lowerer";
  runtimeInputs = [ python3 glulxe ];
  text = ''
    python3 ${./lowerer.py} ${lib.getExe inform6-upstream} ${lib.getExe testBuild} \
        glulxe "$@"
  '';
}
