"""Compile the programs of upstream's regression suite with upstream and with this
compiler, and check that both say the same and that the stories do the same.

The list of programs and options comes from the suite's own runtest.py. Its
tests for the Z-machine are compiled for Glulx like the others: what matters is
only that both compilers agree, even if that is on an error.

usage: upstreamSuite.py SUITE UPSTREAM LLVM GLULXE [name of a program...]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

SUITE, UPSTREAM, LLVM, GLULXE = sys.argv[1:5]
ONLY = sys.argv[5:]

# What may differ, with the reason. Everything else has to be the same.

# These traces print addresses or the workings of the compiler.
SKIPPED_TRACES = {"ASM", "BPATCH", "EXPR", "MAP", "MEM", "STATS", "SYMBOLS", "SYMDEF",
                  "TOKENS", "VERBS"}
SKIPPED = [
    # It tests the layout of the code too, which is known to differ (README.md).
    # tests/complianceTest.nix runs it, and checks just what fails.
    ("glulxercise.inf", ""),
    # Both refuse it for the misplaced "default", but upstream then also reports
    # the label it made for the case after that.
    ("switchcasetest.inf", "$#DEFAULT_BEFORE_CASE"),
]
LEFT_OUT = [
    # The Z-machine's Infix is not available, which each says in its own words.
    r".*Infix \(-X\).*\n|The switch \"-X\" applies only.*\n",
    # Statistics (-s), which come last.
    r"(?s)\nIn: .* syntactic lines\n.*",
]
# These print addresses of objects and arrays.
PRINT_ADDRESSES = {"actionextension.inf", "assembytes_test.inf", "compact_array_bug.inf",
                   "dictlargeentrytest.inf", "globalredef2.inf", "omit-symbol-table-test.inf",
                   "staticarraytest.inf", "sysfunc.inf"}


def suite_tests():
    """(source, arguments of the suite's compile()) for every test."""
    with open(f"{SUITE}/runtest.py") as f:
        source = f.read()
    # The declarations end where the script starts to run them.
    declarations, end, _ = source.partition("\ntest_catalog = ")
    if not end:
        sys.exit("FAIL  upstream-suite (runtest.py is not laid out as expected)")
    sys.argv = ["runtest.py"]
    scope = {"__name__": "runtest"}
    exec(compile(declarations, "runtest.py", "exec"), scope)
    return [(test.filename, test.args) for group in scope["TestGroup"].groups
            for test in group.tests]


def options(args):
    """The compiler options for the arguments of the suite's compile()."""
    known = {"includedir", "memsettings", "define", "trace", "debug", "strict", "infix",
             "economy", "makeabbrevs", "debugfile", "transcriptfile",
             "destfile",
             # These say something about the Z-machine or its linker.
             "glulx", "zversion", "versiondirective", "bigmem", "makemodule",
             "usemodules", "moduledir"}
    if args.keys() - known:
        sys.exit(f"FAIL  upstream-suite (unknown arguments {args.keys() - known})")
    result = ["-G", "-E0"]
    if args.get("includedir"):
        result.append(f"+include_path={SUITE}/{args['includedir']}")
    result += [f"${key}={value}" for key, value in args.get("memsettings", {}).items()]
    result += [f"$#{key}" if value is None else f"$#{key}={value}"
               for key, value in args.get("define", {}).items()]
    result += [f"$!{key}={value}" for key, value in args.get("trace", {}).items()
               if key not in SKIPPED_TRACES]
    for name, option in (("debug", "-D"), ("infix", "-X"), ("economy", "-e"),
                         ("makeabbrevs", "-u")):
        if args.get(name):
            result.append(option)
    if not args.get("strict", True):
        result.append("-~S")
    if args.get("transcriptfile"):
        result += ["-r", "+transcript_name=gametext.txt"]
    if args.get("debugfile"):
        result += ["-k", "+debugging_name=gameinfo.dbg"]
    return result


def comparable(text, source):
    for pattern in LEFT_OUT:
        text = re.sub(pattern, "", text)
    if source in PRINT_ADDRESSES:
        text = re.sub(r"\d{3,}", "(address)", text)
    # The date is that of the compilation.
    return re.sub(r"(Serial number|serial) \d{6}", r"\1 ...", text)


def build_and_run(compiler, source, opts, folder):
    os.mkdir(folder)
    os.symlink(f"{SUITE}/src", f"{folder}/src")
    try:
        build = subprocess.run([compiler, *opts, f"src/{source}", "story.ulx"], cwd=folder,
                               capture_output=True, timeout=60)
    except subprocess.TimeoutExpired:
        return {"status": "compiler does not end"}
    result = {"status": build.returncode, "messages":
              comparable(build.stdout.decode("latin-1") + build.stderr.decode("latin-1"), source)}
    if os.path.exists(f"{folder}/gametext.txt"):
        with open(f"{folder}/gametext.txt", encoding="latin-1") as f:
            result["text file"] = comparable(f.read(), source)
    story = os.path.exists(f"{folder}/story.ulx")
    result["story file"] = story
    if story:
        with open(f"{folder}/input", "w") as f:
            f.write(COMMANDS)
        with open(f"{folder}/input") as stdin:
            try:
                run = subprocess.run([GLULXE, "--rngseed", "1", "story.ulx"], cwd=folder,
                                     stdin=stdin, capture_output=True, timeout=20)
                output = run.stdout + run.stderr
            except subprocess.TimeoutExpired as e:
                output = (e.stdout or b"")[:20000] + b"(does not end)"
            if source == "internaldirecttest.inf":
                # testobj.color prints the dictionary address of 'red'.
                # Compare its offset in RAM, which moves with code size.
                with open(f"{folder}/story.ulx", "rb") as f:
                    ramstart = int.from_bytes(f.read(12)[8:12], "big")
                output = re.sub(rb"(?m)^testobj\.color: (\d+)\.",
                                lambda m: b"testobj.color: RAM+%d." % (int(m[1]) - ramstart),
                                output)
            result["transcript"] = comparable(output.decode("latin-1"), source)
    shutil.rmtree(folder)
    return result


# Given to every story. Most of them read nothing.
COMMANDS = """look
inventory
all
x me
take all
north
south
east
west
in
out
wait
jump
version
script off
undo
quit
yes
"""


def first_difference(a, b):
    for x, y in zip(a.split("\n") + [""], b.split("\n") + [""]):
        if x != y:
            return f"\n    upstream: {x[:150]}\n    ours:     {y[:150]}"
    return ""


def main():
    cases = sorted({(source, tuple(options(args))) for source, args in suite_tests()
                    if not ONLY or source in ONLY})
    cases = [case for case in cases if not any(
        case[0] == source and (not option or option in case[1]) for source, option in SKIPPED)]

    def check(case):
        number, (source, opts) = case
        folder = f"{work}/{number}"
        os.mkdir(folder)
        return [build_and_run(compiler, source, opts, f"{folder}/{name}")
                for name, compiler in (("upstream", UPSTREAM), ("llvm", LLVM))]

    failed = ran = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(8) as pool:
        for (source, opts), (upstream, ours) in zip(cases, pool.map(check, enumerate(cases))):
            ran += "transcript" in upstream
            for part in upstream.keys() | ours.keys():
                a, b = upstream.get(part), ours.get(part)
                if a == b:
                    continue
                failed += 1
                detail = (first_difference(a, b) if isinstance(a, str) and isinstance(b, str)
                          else f" {a} / {b}")
                shown = " ".join(o for o in opts if "include_path" not in o)
                print(f"FAIL  upstream-suite ({source} {shown}: {part} differs){detail}")
    if failed:
        sys.exit(1)
    print(f"ok    upstream-suite ({len(cases)} compilations, {ran} stories run)")


main()
