{ lib, runCommand, inform6-llvm, inform6-upstream, inform6lib }:

let
  storyNames = [
    "cloak"
    "computation-roundtrip"
    "faulting-read"
    "glulxercise"
    "metaclass-region-regression"
    "optimization-regressions"
    "veneer-compliance"
  ];
  compilers = {
    classic = inform6-upstream;
    direct = inform6-llvm;
  };
  mkStory = mode: compiler: name:
    runCommand "${name}-${mode}.ulx" { } ''
      ${lib.getExe compiler} -G \
        ${lib.optionalString (name == "cloak") "+include_path=${inform6lib} +language_name=english"} \
        ${./.}/${name}.inf "$out"
    '';
in
lib.mapAttrs (mode: compiler: lib.genAttrs storyNames (mkStory mode compiler)) compilers
