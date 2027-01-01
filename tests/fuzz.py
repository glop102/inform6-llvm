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
ROUTINES = ["f0", "f1", "f2", "f3"]
ARGUMENTS = ["1,2,3", "-7,100,$7fffffff", "$80000000,0,-1", "255,256,65536,9,-9,4"]

# {0} to {3} are variables, {k} is a small constant and {n} a unique number.
ASSEMBLY = [
    "@push {0}; @push {1}; @pull {2}; @pull {3};",
    "@copy {0} sp; @copy {1} sp; @stkswap; @sub sp sp {2};",
    "@add {0} {1} sp; @mul sp {k} {2};",
    "@shiftl {0} {k} {2};",
    "@ushiftr {0} {k} {2};",
    "@sshiftr {0} {1} {2};",
    # A label must have a statement before the next switch case.
    "@jgtu {0} {1} ?u{n}; {2}={3}; .u{n}; @nop;",
    "@sexb {0} {2};",
    "@sexs {0} {2};",
    "@sexb {0} {2}; {2} = {2} + {1}; @sexb {2} {3};",
    "@sexs {0} {2}; if ({2} < {k}) {3} = {2} * 3; @sexs {3} {3};",
    "{0} = {0} & 255; {2} = ({0} * {1}) & 255; if ({2} > {k}) {1} = {2};",
    "{2} = ({0} & ({0} - 1)) == 0;",
    "{3} = ({0} & $ffff) / {k}; @sexb {3} {3};",
]

PRELUDE = """\
!% $MAX_STACK_SIZE=65536
Global g1 = 3;
Global g2;
Global g3 = -5;
Global g4 = 100;
Array arr --> 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16;
[ h0 x y; g1 = g1+x; return x-y; ];
[ h1 x y; if (x>y) return g2; g2++; return y; ];
[ h2 x y; arr-->(x&15) = y; return g3&x; ];
Global fuel;            ! how many more calls to make, so that recursion ends
Global token;           ! for @throw, or 0
Attribute lit;
Object o1 with p 5, q 1 2 3, m [ x y; self.p = self.p + x; return y - self.p; ];
Object o2 with p -9, q 7 8 9, m [ x; g2 = g2 + o1.p; if (x > 0) give self lit; return x; ];
Array objects --> o1 o2;
Array routines --> f0 f1 f2 f3;
[ sum _vararg_count x s;
    while (_vararg_count-- > 0) { @copy sp x; s = s*3 + x; }
    return s;
];
[ given _vararg_count; return _vararg_count; ];
! Once this is put in place of a call to it, it is known what f is.
[ via f x; return f(x, 2); ];
! Call f, and come back here at once if anything within throws.
[ attempt f x   t outer;
    outer = token;
    @catch t ?caught;
    token = outer; return t;
    .caught;
    token = t; t = f(x, g1); token = outer; return t + 1;
];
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

    def __init__(self, rng, routines, helpers):
        self.rng = rng
        self.routines = routines    # those it may call by name
        self.helpers = helpers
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
            # Arguments may be missing, and there may be too many.
            arguments = ",".join(sub() for _ in range(rng.choice([2, 2, 2, 0, 1, 3, 4])))
            return f"{rng.choice(self.helpers)}({arguments})"
        if x < .95 and self.calls < 6:
            self.calls += 1
            arguments = ",".join(self.expression(1) for _ in range(
                rng.choice([0, 1, 2, 3, 3, 4, 6, 8])))
            routine = rng.choice(self.routines)
            return rng.choice([
                f"{routine}({arguments})", f"{routine}({arguments})",
                f"(routines-->({self.leaf()} & 3))({arguments})",
                f"sum({arguments})", f"attempt({routine}, {sub()})",
                f"given({arguments})", f"via({routine}, {sub()})",
                f"via({rng.choice(self.helpers)}, {sub()})",
                f"{self.object()}.m({arguments})"])
        if x < .98:
            return rng.choice([f"({self.object()}.p)",
                               f"({self.object()}.&q-->({self.leaf()} & 1))",
                               f"({self.object()} has lit)"])
        return self.leaf()

    def object(self):
        return self.rng.choice(
            ["o1", "o2", f"(objects-->({self.leaf()} & 1))"])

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
            return rng.choice([
                f"arr-->({self.expression(1)} & 15) = {self.expression(2)};\n",
                f"arr-->({self.expression(1)} & 15) = {self.expression(2)};\n",
                f"{self.object()}.p = {self.expression(2)};\n",
                f"{self.object()}.&q-->({self.leaf()} & 1) = {self.expression(2)};\n",
                f"give {self.object()} {rng.choice(['', '~'])}lit;\n"])
        if x < .49:
            return f'print {self.expression(2)}, " ";\n'
        if x < .52:
            # The same call again, with something done in between.
            call = f"{rng.choice(self.helpers)}({self.leaf()}, {self.leaf()})"
            between = rng.choice([
                "", f"{rng.choice(GLOBALS)}++;", f"arr-->({self.leaf()} & 15) = {self.leaf()};",
                f"print {rng.choice(self.helpers)}({self.leaf()}, 4);",
                f"{rng.choice(self.routines)}({self.leaf()});"])
            return (f"{self.variable()} = {call}; {between} "
                    f"{self.variable()} = {self.leaf()} - {call};\n")
        if x < .53:
            # A call which finds its arguments on the VM stack.
            helper = rng.choice(self.helpers)
            n, x = rng.sample(LOCALS, 2)
            push = lambda: f"@push {self.leaf()}; @push {self.leaf()}; "
            return (f"{n} = 2; {push()}@call {helper} {n} {x};\n"
                    f"{push()}@call {helper} {n} {self.variable()};\n")
        if x < .57:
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
        if x < .92:
            v = self.variable()
            return (f"if (token && ({self.condition(1)})) "
                    f"{{ {v} = {self.expression(1)}; @throw {v} token; }}\n")
        if x < .95 and self.loops:
            return f"if ({self.condition(1)}) break;\n"
        return f"if ({self.condition(1)}) return {self.expression(2)};\n"


def helper(rng, k, helpers):
    """A small routine, which may well be put in place of the calls to it."""
    e = Generator(rng, ["sum"], helpers)
    e.leaf = lambda: rng.choice(["a", "a", "b", "b", "g1", "g3", rng.choice(CONSTANTS)])
    e.calls = rng.choice([4, 5, 6])     # so two calls at most
    return f"[ e{k} a b; " + rng.choice([
        lambda: f"return {e.expression(1)};",
        lambda: f"return {e.expression(2)};",
        lambda: f"if ({e.condition(1)}) return {e.expression(1)}; return {e.expression(1)};",
        lambda: f"g2 = {e.expression(1)}; return {e.expression(1)};",
        lambda: f"b = b & 7; while (a > 0 && b-- > 0) a = a - 3; return {e.expression(1)};",
        lambda: f"arr-->(a & 15) = {e.expression(1)}; return b;",
        lambda: f'print {e.expression(1)}, ";"; return a;',
        lambda: f"@random 1 b; return a + {e.expression(1)};",
        lambda: f"if (token && a == 77) @throw b token; return {e.expression(1)};",
        lambda: f"a = {e.expression(1)}; b = {e.expression(1)};",
    ])() + " ];\n"


def classifier_loop(rng):
    """Exercise constant-result comparisons and a caller needing the full value.
    A separate loop keeps larger trip counts out of recursive random bodies."""
    bounds = sorted(rng.sample(range(-8, 17), 4))
    results = rng.sample(range(-2, 6), 5)
    cases = "".join(f"if (x < {b}) return {v};\n" for b, v in zip(bounds, results))
    n = rng.choice([0, 1, 7, 8, 9, 16, 17, 31, 37, 64, 101])
    return f"""Global visits;
[ classify x;
    visits++;
    {cases}return {results[-1]};
];
[ probe x;
    if (classify(x) {rng.choice(['==', '~='])} {rng.choice(results)}) return 11;
    return 7;
];
[ sweep i x s;
    for (i=0 : i<{n} : i++) {{
        x = ((arr-->(i & 15) + i) & 31) - 12;
        s = s*3 + probe(x) + classify(x);
        arr-->((i+1) & 15) = s;
    }}
    return s;
];
"""


def program(seed):
    rng = random.Random(seed)
    text = PRELUDE
    helpers = ["h0", "h1", "h2"]
    for k in range(rng.randrange(6)):
        text += helper(rng, k, helpers)
        helpers.append(f"e{k}")
    # Routines which only call later ones are compiled otherwise than those
    # which call each other in a circle.
    in_order = rng.random() < .6
    for k in range(4):
        g = Generator(rng, ROUTINES[k + 1:] or ["sum"] if in_order else ROUTINES, helpers)
        body = "".join(g.statement(3) for _ in range(rng.randrange(3, 9)))
        text += (f"[ f{k} a b c d e f i1 i2; i1=0; i2=0;\n"
                 f"if (fuel <= 0) return a; fuel--;\n{body}"
                 f"return {g.expression()}; ];\n")
    text += classifier_loop(rng) + OPEN_WINDOW
    for k in range(4):
        for arguments in ARGUMENTS:
            text += (f'fuel = 30; print f{k}({arguments}), " ", g1, " ", g2, " ", g3, '
                     f'" ", g4, " ", arr-->3, " ", '
                     f'o1.p, " ", o2.p, "^";\n')
    # Include state that might otherwise never be read after a bad store.
    return text + """
    for (win=0 : win<16 : win++) print arr-->win, " ";
    print o1.&q-->0, " ", o1.&q-->1, " ", o2.&q-->0, " ", o2.&q-->1, " ",
        (o1 has lit), " ", (o2 has lit), "^";
    print sweep(), " ", visits, "^fuzz done^";
];
"""


def behaviour(compiler, glulxe, source):
    """Distinguish rejected sources from crashes and incomplete executions."""
    story = source + ".ulx"
    if os.path.exists(story):
        os.remove(story)
    build = subprocess.run([compiler, "-G", "-w", "-~S", source, story],
                           capture_output=True, text=True, errors="replace")
    if build.returncode or not os.path.exists(story):
        return (None if build.returncode == 1 else False), build.stdout + build.stderr
    try:
        run = subprocess.run([glulxe, story], stdin=subprocess.DEVNULL, timeout=20,
                             capture_output=True, text=True, errors="replace")
        if run.returncode or "fuzz done" not in run.stdout:
            return False, f"glulxe exit {run.returncode}: {run.stdout[-300:]}{run.stderr}"
        return True, run.stdout
    except subprocess.TimeoutExpired:
        return False, "interpreter timed out"


def check(seed, upstream, llvm, glulxe, directory):
    source = os.path.join(directory, f"{seed}.inf")
    with open(source, "w") as f:
        f.write(program(seed))
    valid, expected = behaviour(upstream, glulxe, source)
    if valid is None:
        return "invalid", None
    if not valid:
        return "different", f"upstream failed: {expected}"
    ok, got = behaviour(llvm, glulxe, source)
    if not ok:
        return "different", f"llvm failed: {got}"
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
    if failed:
        print("Failing seeds:", *(seed for seed, _ in failed))
    if failed or outcomes["same"] * 2 < count:
        sys.exit(f"FAIL  fuzz ({dict(outcomes)})")
    print(f"ok    fuzz ({dict(outcomes)})")


main()
