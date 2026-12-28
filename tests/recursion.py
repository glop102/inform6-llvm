"""Check that every routine of stories/recursion.inf can call itself at least as
deep as when it is compiled by upstream, with upstream's default stack size.

This explicitly just matches upstream on the recursion depth, so that a program
which fits in upstream's stack also fits in ours. It is not part of some larger
plan for stack frames, and does not limit how large one may be.

usage: recursion.py GLULXE UPSTREAM_STORY LLVM_STORY
"""
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROUTINES = {
    "a": "Plain", "b": "Locals", "c": "Unused", "d": "Property",
    "e": "Conditions", "f": "Expression", "g": "Loop", "h": "Objects",
    "i": "Kept", "j": "Catching",
}

# These do not get as deep as upstream yet. PLAN.md ("Better target shapes") has
# the work which would change that; remove them from here as it is done.
NOT_YET = {
    "f": "temporary values have slots, instead of being passed on the VM stack",
    "g": "the same",
    "h": "the same",
    "i": "a value is kept across the call, where upstream computes it again",
    "j": "routines with @catch do not share slots",
}


def fits(glulxe, story, routine, depth):
    run = subprocess.run([glulxe, story], input=f"{routine}{depth}\n", timeout=20,
                         capture_output=True, text=True, errors="replace")
    if "fine" in run.stdout:
        return True
    if "Stack" not in run.stdout:
        sys.exit(f"FAIL  recursion ({ROUTINES[routine]}: {run.stdout[-200:]})")
    return False


def deepest(glulxe, story, routine):
    low, high = 1, 1000
    if not fits(glulxe, story, routine, low) or fits(glulxe, story, routine, high):
        sys.exit(f"FAIL  recursion ({ROUTINES[routine]} does not fill the stack)")
    while high - low > 1:
        middle = (low + high) // 2
        if fits(glulxe, story, routine, middle):
            low = middle
        else:
            high = middle
    return low


def main():
    glulxe, *stories = sys.argv[1:4]
    jobs = [(glulxe, story, routine) for routine in ROUTINES for story in stories]
    with ThreadPoolExecutor(8) as pool:
        depths = dict(zip(jobs, pool.map(lambda job: deepest(*job), jobs)))
    failed = False
    for routine, name in ROUTINES.items():
        upstream, ours = (depths[glulxe, story, routine] for story in stories)
        if routine in NOT_YET:
            if ours >= upstream:
                print(f"FAIL  recursion ({name} now gets as deep as upstream: "
                      "remove it from NOT_YET)")
                failed = True
        elif ours < upstream:
            print(f"FAIL  recursion ({name} gets {ours} deep, upstream {upstream})")
            failed = True
    if failed:
        sys.exit(1)
    print("ok    recursion")


main()
