"""Compile random programs with upstream Inform 6 and inform6-llvm, run both,
and compare what they print.

usage: fuzz.py UPSTREAM INFORM6-LLVM GLULXE [FIRST_SEED [COUNT]]

A program depends only on its seed. Failing ones are printed.
"""
import os
import random
import subprocess
import sys
import tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

LOCALS = list("abcdef")
GLOBALS = ["g1", "g2", "g3", "g4"]
CONSTANTS = ["0", "1", "2", "3", "5", "7", "-1", "-2", "31", "127", "128", "255",
             "256", "65535", "$7fffffff", "$80000000", "1000003"]
ARGUMENTS = ["1,2,3", "-7,100,$7fffffff", "$80000000,0,-1", "255,256,65536,9,-9,4"]

# {0} to {3} are variables, {k} is a small constant and {n} a unique number.
ASSEMBLY = [
    "@push {0}; @push {1}; @pull {2}; @pull {3};",
    "@copy {0} sp; @copy {1} sp; @stkswap; @sub sp sp {2};",
    "@add {0} {1} sp; @mul sp {k} {2};",
    "@shiftl {0} {k} {2};",
    "@ushiftr {0} {k} {2};",
    "@sshiftr {0} {1} {2};",
    "@jgtu {0} {1} ?u{n}; {2}={3}; .u{n};",
    "@sexb {0} {2};",
    "@sexs {0} {2};",
    "@sexb {0} {2}; {2} = {2} + {1}; @sexb {2} {3};",
    "@sexs {0} {2}; if ({2} < {k}) {3} = {2} * 3; @sexs {3} {3};",
    "{0} = {0} & 255; {2} = ({0} * {1}) & 255; if ({2} > {k}) {1} = {2};",
    "{2} = ({0} & ({0} - 1)) == 0;",
    "{3} = ({0} & $ffff) / {k}; @sexb {3} {3};",
]

PRELUDE = """\
Global g1 = 3;
Global g2;
Global g3 = -5;
Global g4 = 100;
Array arr --> 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16;
[ h0 x y; g1 = g1+x; return x-y; ];
[ h1 x y; if (x>y) return g2; g2++; return y; ];
[ h2 x y; arr-->(x&15) = y; return g3&x; ];
"""

OPEN_WINDOW = """\
[ Main win;
    @setiosys 2 0;
    @push 0; @push 3; @push 0; @push 0; @push 0;
    @glk $23 5 win;
    @push win;
    @glk $2F 1 0;
"""


class Generator:
    """Writes one routine. Expressions have no side effects but calls, since
    Inform does not define the order of those on the same variable."""

    def __init__(self, rng):
        self.rng = rng
        self.loops = 0      # how many loops surround this statement
        self.labels = 0
        self.calls = 0      # limited, to keep the running time down

    def variable(self):
        return self.rng.choice(LOCALS + GLOBALS)

    def leaf(self):
        x = self.rng.random()
        if x < .50:
            return self.rng.choice(LOCALS)
        return self.rng.choice(GLOBALS if x < .78 else CONSTANTS)

    def expression(self, depth=3):
        rng = self.rng
        x = rng.random()
        if depth == 0 or x < .22:
            return self.leaf()
        sub = lambda: self.expression(depth - 1)
        if x < .62:
            return f"({sub()} {rng.choice('+-*&|+-')} {sub()})"
        if x < .67:
            # Upstream reports division by zero, so divide by constants only.
            return f"({sub()} {rng.choice('/%')} {rng.choice(['2', '3', '7', '10', '16', '-3', '255'])})"
        if x < .72:
            return f"(arr-->({sub()} & 15))"
        if x < .75:
            return f"(arr->({sub()} & 63))"
        if x < .79:
            return f"({self.condition(depth - 1)})"
        if x < .83:
            return f"(-({sub()}))"
        if x < .88 and self.calls < 6:
            self.calls += 1
            return f"h{rng.randrange(3)}({sub()},{sub()})"
        return self.leaf()

    def condition(self, depth):
        rng = self.rng
        x = rng.random()
        if depth <= 0 or x < .60:
            comparison = rng.choice(["==", "~=", "<", ">", "<=", ">="])
            return (f"{self.expression(max(depth, 0))} {comparison} "
                    f"{self.expression(max(depth - 1, 0))}")
        if x < .72:
            count = rng.choice([2, 2, 3, 3, 4, 6])
            leaf = rng.choice([self.leaf, lambda: str(rng.randrange(8))])
            return (f"{self.expression(depth - 1)} {rng.choice(['==', '==', '~='])} "
                    + " or ".join(leaf() for _ in range(count)))
        if x < .80:
            return f"~~({self.condition(depth - 1)})"
        return (f"({self.condition(depth - 1)}) {rng.choice(['&&', '||'])} "
                f"({self.condition(depth - 1)})")

    def block(self, depth):
        return "".join(self.statement(depth) for _ in range(self.rng.randrange(1, 4)))

    def statement(self, depth):
        rng = self.rng
        x = rng.random()
        if depth == 0 or x < .34:
            return f"{self.variable()} = {self.expression()};\n"
        if x < .40:
            return f"{self.variable()}{rng.choice(['++', '--'])};\n"
        if x < .45:
            return f"arr-->({self.expression(1)} & 15) = {self.expression(2)};\n"
        if x < .49:
            return f'print {self.expression(2)}, " ";\n'
        if x < .53:
            self.labels += 1
            return rng.choice(ASSEMBLY).format(
                *(self.variable() for _ in range(4)),
                k=rng.randrange(1, 34), n=self.labels) + "\n"
        if x < .72:
            text = f"if ({self.condition(2)}) {{\n{self.block(depth - 1)}}}\n"
            if rng.random() < .5:
                text += f"else {{\n{self.block(depth - 1)}}}\n"
            return text
        if x < .84 and self.loops < 2:
            self.loops += 1
            i = f"i{self.loops}"
            body = self.block(depth - 1)
            self.loops -= 1
            n = rng.randrange(2, 7)
            return rng.choice([
                f"for ({i}=0 : {i}<{n} : {i}++) {{\n{body}}}\n",
                f"{i} = {n}; while ({i}-- > 0) {{\n{body}}}\n",
                f"{i} = 0; do {{\n{body}{i}++; }} until ({i}>={n});\n"])
        if x < .91:
            text = f"switch ({self.expression(1)} & 7) {{\n"
            text += f"{rng.choice(['0', '0,1', '0 to 2'])}: {self.block(depth - 1)}"
            text += f"3: {self.block(depth - 1)}"
            text += f"{rng.choice(['5,6', '4 to 6'])}: {self.block(depth - 1)}"
            if rng.random() < .6:
                text += f"default: {self.block(depth - 1)}"
            return text + "}\n"
        if x < .95 and self.loops:
            return f"if ({self.condition(1)}) break;\n"
        return f"if ({self.condition(1)}) return {self.expression(2)};\n"


def program(seed):
    rng = random.Random(seed)
    text = PRELUDE
    for k in range(4):
        g = Generator(rng)
        body = "".join(g.statement(3) for _ in range(rng.randrange(3, 9)))
        text += (f"[ f{k} a b c d e f i1 i2; i1=0; i2=0;\n{body}"
                 f"return {g.expression()}; ];\n")
    text += OPEN_WINDOW
    for k in range(4):
        for arguments in ARGUMENTS:
            text += (f'print f{k}({arguments}), " ", g1, " ", g2, " ", g3, '
                     f'" ", g4, " ", arr-->3, "^";\n')
    return text + "];\n"


def behaviour(compiler, glulxe, source):
    """What the program prints, or None if the source is not valid."""
    story = source + ".ulx"
    if os.path.exists(story):
        os.remove(story)
    build = subprocess.run([compiler, "-G", "-w", "-~S", source, story],
                           capture_output=True, text=True, errors="replace")
    if build.returncode or not os.path.exists(story):
        return None, build.stdout + build.stderr
    try:
        run = subprocess.run([glulxe, story], stdin=subprocess.DEVNULL, timeout=20,
                             capture_output=True, text=True, errors="replace")
        return True, run.stdout
    except subprocess.TimeoutExpired:
        return True, "(does not end)"


def check(seed, upstream, llvm, glulxe, directory):
    source = os.path.join(directory, f"{seed}.inf")
    with open(source, "w") as f:
        f.write(program(seed))
    valid, expected = behaviour(upstream, glulxe, source)
    if not valid:
        return "invalid", None
    _, got = behaviour(llvm, glulxe, source)
    if got == expected:
        return "same", None
    lines = [f"  upstream: {a}\n  llvm:     {b}" for a, b in
             zip(expected.splitlines(), got.splitlines()) if a != b]
    return "different", lines[0] if lines else got[-500:]


def main():
    upstream, llvm, glulxe = sys.argv[1:4]
    first = int(sys.argv[4]) if len(sys.argv) > 4 else 0
    count = int(sys.argv[5]) if len(sys.argv) > 5 else 2000
    with tempfile.TemporaryDirectory() as directory, ThreadPoolExecutor(8) as pool:
        seeds = range(first, first + count)
        results = list(pool.map(
            lambda seed: check(seed, upstream, llvm, glulxe, directory), seeds))
    failed = [(seed, detail) for seed, (outcome, detail) in zip(seeds, results)
              if outcome == "different"]
    for seed, detail in failed[:3]:
        print(f"FAIL  fuzz (seed {seed})\n{detail}\n{program(seed)}")
    outcomes = Counter(outcome for outcome, _ in results)
    if failed or outcomes["same"] < count // 2:
        sys.exit(f"FAIL  fuzz ({dict(outcomes)})")
    print("ok    fuzz")


main()
