"""compareDebugFiles.py UPSTREAM FORK: compare two debugging files (-k).

Everything the source determines must agree. Code addresses and sizes do not,
and optimization may drop or repeat sequence points, but each one must have a
position which upstream also gives for that routine, at an address inside it.
"""
import collections
import sys
import xml.etree.ElementTree as ElementTree

ADDRESS_DEPENDENT = {"address", "byte-count", "end-address", "value",
                     "sequence-point"}
SKIPPED = {"story-file-prefix", "story-file-section"}


def shape(element):
    return (element.tag, (element.text or "").strip(),
            tuple(sorted(element.attrib.items())),
            tuple(shape(child) for child in element
                  if child.tag not in ADDRESS_DEPENDENT))


def entries(root):
    return collections.Counter(
        shape(child) for child in root if child.tag not in SKIPPED)


def position(point):
    return tuple(shape(x) for x in point.findall("source-code-location"))


def main():
    upstream, fork = (ElementTree.parse(path).getroot()
                      for path in sys.argv[1:3])
    problems = []
    for name, only in (("upstream", entries(upstream) - entries(fork)),
                       ("fork", entries(fork) - entries(upstream))):
        problems += [f"only in {name}: {entry}" for entry in only]

    kept = 0
    routines = zip(upstream.iter("routine"), fork.iter("routine"))
    for expected, actual in routines:
        name = actual.findtext("identifier")
        known = {position(p) for p in expected.findall("sequence-point")}
        start = int(actual.findtext("address"))
        end = start + int(actual.findtext("byte-count"))
        for point in actual.findall("sequence-point"):
            if position(point) not in known:
                problems.append(f"{name}: unknown position {position(point)}")
            if not start <= int(point.findtext("address")) <= end:
                problems.append(f"{name}: sequence point outside the routine")
            kept += 1
    if not kept:
        problems.append("no sequence points")
    for problem in problems:
        print(problem)
    sys.exit(bool(problems))


main()
