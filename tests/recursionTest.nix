{ writeShellApplication, python3, glulxe, compiledStories }:

# Routines can call themselves at least as deep as when compiled by upstream,
# with upstream's default stack size.
writeShellApplication {
  name = "inform6-llvm-test-recursion";
  runtimeInputs = [ python3 glulxe ];
  text = ''
    python3 ${./recursion.py} glulxe \
        ${compiledStories.classic.recursion} ${compiledStories.direct.recursion}
  '';
}
