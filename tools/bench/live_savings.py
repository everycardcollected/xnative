#!/usr/bin/env python3
"""live_savings.py LOG [LOG ...]: did our savings do their work in this game?

A switch that is on can still do nothing: the lamp grid in 8 layers was on from version 74 to 83 while every draw went the old way.
This reads what each saving counted in a game's log.txt, not whether it is on.
  works     it did its work
  DEAD      the game gave it work and it did none of it, or too little
  no work   the game had nothing for it (no lamps, no explosion); another game must show it
  no count  its line is missing from the log
Ends with 1 if anything is DEAD, or a line is missing that every game writes. Use a game WITHOUT XNATIVE_CLASSES_BUILD=1: that one builds what play only loads, and so hides a loss."""
import re
import sys


def nums(line, pattern):
    m = re.search(pattern, line)
    return [float(x) for x in m.groups()] if m else None


def share(done, rest, least):
    """done against what went the old way; least: the smallest share that counts as working."""
    if done + rest == 0:
        return "no work"
    return "works" if done / (done + rest) >= least else "DEAD"


# name, tag, pattern, judge(numbers), must every game write the line
LAST = [
    ("lamp grid in 8 layers", "GRID_LAYERS", r"draws: in layers (\d+) .*in layer 0 (\d+)", lambda a, b: share(a, b, .99), False),
    ("quick bind", "QUICK_BIND", r"made=(\d+).*left=([\d.]+)%", lambda a, b: "DEAD" if a == 0 or b > 5 else "works", True),
    ("textures converted in place", "TM_DIRECT", r"direct=\d+/([\d.]+)MiB copied=\d+/([\d.]+)MiB", lambda a, b: share(a, b, .5), True),
    ("own ray shaders", "RAY_OWN_CACHE", r"(\d+) from the prepared cache, (\d+) MISSING", lambda a, b: "DEAD" if b or not a else "works", True),
    ("ray structures beside the sun map", "RT_LATE", r"streams=(\d+) cuts=(\d+) .*orphans=(-?\d+) .*early=(\d+)", lambda a, b, lost, early: "no work" if not a else "works" if b > .8 * a and not lost and not early else "DEAD", True),
    ("ray scenes updated in place", "RT_PLACES_ON", r"updates=(\d+) full=(\d+)", lambda a, b: share(a, b, .5), True),
    ("empty triangles out of ray tracing", "RT_OFF", r"(\d+) triangles, (\d+) left out", lambda a, b: "works" if b else "DEAD" if a else "no work", False),
    ("a row of their own for textures", "OWN_ROW", r"made=(\d+) .*refused=(\d+)", lambda a, b: share(a, b, .8), True),
    ("explosion list", "BOOM_LIST", r"(\d+) rows of (\d+) jobs joined.*second shader form (\d+)", lambda r, j, f: "no work" if not j else "works" if r and not f else "DEAD", True),
    ("power lines after the upscaler", "WIRES", r"(\d+) laid over the output, (\d+) NOT", lambda a, b: share(a, b, .99), False),
    ("sampler shift of exact reads", "EXACT_SAMP", r"unsure=(\d+) shader not read=(\d+)", lambda a, b: "DEAD" if a or b else "works", True),
    ("uncompressed targets for small tiles", "PLAIN_TARGETS", r"compression, (\d+) are plain", lambda a: "works" if a else "DEAD", True),
    ("memory pages over their own queue", "MAP_LISTS", r"lists=(\d+) .*beside=(\d+)", lambda a, b: "no work" if not a else "works" if b else "DEAD", True),
]


def read(path):
    tags, forms, left = {}, [], set()
    with open(path, errors="replace") as f:
        for line in f:
            m = re.match(r"(?:\[xnative\] )?\[([A-Z0-9_]+)\]", line)
            if not m:
                continue
            tags.setdefault(m[1], []).append(line.rstrip())
            if m[1] == "CLASSES":
                left.update(re.findall(r"draw ([0-9a-f]{16} [0-9a-f]{16})", line))
    rows = []
    for name, tag, pattern, judge, always in LAST:
        got = next(((n, l) for l in reversed(tags.get(tag, [])) if (n := nums(l, pattern))), None)
        rows.append((name, judge(*got[0]) if got else "no count", " / ".join("%g" % x for x in got[0]) if got else "", always and not got))
    # every second form of a compute shader that is made must run nearly each time it is asked for
    for l in tags.get("FORM_FACTS", []):
        n = nums(l, r"second form made 1, ready \d+, ran (\d+) of (\d+)")
        if n:
            forms.append((re.search(r"\] ([0-9a-f]{16})", l)[1], n))
    bad = [h for h, (a, b) in forms if b and a < .9 * b]
    rows.append(("second forms of compute shaders", "no count" if not forms else "DEAD" if bad else "works", "%d of them%s" % (len(forms), " not: " + " ".join(bad) if bad else ""), not forms))
    large = len(tags.get("LARGE_MESH", []))
    rows.append(("shorter shaders for people", "works" if large else "no count", "%d shaders" % large, False))
    rows.append(("pipelines with fixed formats", "works" if len(left) < 8 else "DEAD", "%d kinds of draws without one" % len(left), False))
    return rows


def main(paths):
    worst = 0
    for p in paths:
        print("# " + p)
        for name, verdict, numbers, missing in read(p):
            worst |= verdict == "DEAD" or missing
            print("  %-9s %-38s %s%s" % (verdict, name, numbers, "   (every game writes this line)" if missing else ""))
    return int(worst)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1:]))
