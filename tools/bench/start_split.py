#!/usr/bin/env python3
"""Why the GPU started main-queue work late, for the timed part of a run: start_split.py <run directory>...

Reads the game's [START_SPLIT_F] lines (exec_metal.m) and frames.tsv. The parts of a frame add up to its metal_sched_pure:
tex / buf / both: sparse texture tile edits, buffer page edits, or both kinds were queued before the start; empty: the queue
had run dry; rest: neither. "slowest 5%" are the slowest frames by wall time, so those figures come from the same frames.
"""
import re, statistics as st, sys
from pathlib import Path

NAMES = ("tex", "buf", "both", "empty", "rest")
D3 = 50   # a 3D frame has at least this many draws (xn_prof.c)


def timed(run):
    """(log, {f3d: wall_ms} of the frames between the labels "timed" and "done")"""
    log = (Path(run) / "log.txt").read_text(errors="replace")
    at = {m[2]: int(m[1]) for m in re.finditer(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", log)}
    head, *lines = (Path(run) / "frames.tsv").read_text().split("\n")
    col = head.split("\t").index
    wall = [float(c[col("wall_ms")]) for c in (l.split("\t") for l in lines if l) if float(c[col("d")]) >= D3]
    return log, {f: wall[f] for f in range(at["timed"], min(at.get("done", len(wall)), len(wall)))}


def load(run):
    """[(wall_ms, (tex, buf, both, empty, rest) in ms)] of the timed frames."""
    log, wall = timed(run)
    parts = {int(f): tuple(int(x) / 1000 for x in v.split("/")) for line in re.findall(r"^\[START_SPLIT_F\] (.*)$", log, re.M)
             for f, v in (w.split(":") for w in line.split())}
    return [(ms, parts[f]) for f, ms in wall.items() if f in parts]


def main():
    for run in sys.argv[1:]:
        rows = sorted(load(run))
        if not rows:
            sys.exit(f"{run}: no [START_SPLIT_F] frames in the timed part")
        print(f"{run}: {len(rows)} timed frames, ms per frame")
        for name, s in (("mean", rows), ("slowest 5%", rows[-max(1, len(rows) // 20):])):
            m = [st.fmean(p[k] for _, p in s) for k in range(len(NAMES))]
            print(f"  {name:11}", *(f"{n} {x:.3f}" for n, x in zip(NAMES, m)), f"| all edits {sum(m[:3]):.3f}, sum {sum(m):.3f}")
        for q in (50, 95):   # each part on its own: these do not add up
            print(f"  {f'p{q}':11}", *(f"{n} {sorted(p[k] for _, p in rows)[min(len(rows) - 1, len(rows) * q // 100)]:.3f}" for k, n in enumerate(NAMES)),
                  f"| all edits {sorted(sum(p[:3]) for _, p in rows)[min(len(rows) - 1, len(rows) * q // 100)]:.3f}")


if __name__ == "__main__":
    main()
