#!/usr/bin/env python3
"""Where the time of the one GPU slot went: gpu_use.py [hours back, default 4] [--log runs/lock/gpu.tsv]

Reads what xn_lock.py wrote about every command that held the GPU. "start wait": the command had the GPU and waited for builds
to stop. "idle, queued": nobody held the GPU although a command that ran later was already in the queue (a hold, or a short
hand-over). "idle, empty": nothing was queued. The quiet check of a timed game (5 s or more) counts as the game's time.
"""
import argparse, sys, time
from pathlib import Path


def kind(cmd):
    if "--precompile" in cmd: return "shader preparation"
    if "winmac" in cmd: return "WinMac flights"
    if "xnative_launcher" in cmd: return "our game"
    return "GPU tests and other"


def read(path):
    rows = []
    for l in Path(path).read_text().splitlines():
        c = l.split("\t")
        if len(c) == 8: rows.append([time.mktime(time.strptime(x, "%Y-%m-%d %H:%M:%S")) for x in c[:4]] + [kind(c[7]), c[5], c[7]])
    return sorted(rows, key=lambda r: r[1])


def add_up(rows, begin, end):
    """({name: seconds}, {name: commands}) of the time from begin to end; the seconds add up to end - begin."""
    use, n, at = {}, {}, begin
    def give(name, a, b):
        a, b = max(a, begin), min(b, end)
        if b > a: use[name] = use.get(name, 0) + b - a
    for i, (queued, got, began, ended, name, _, _) in enumerate(rows):
        if ended <= begin or got >= end: continue
        first = min(r[0] for r in rows[i:])                 # the earliest that any later command joined the queue
        give("idle, empty", at, min(got, max(at, first))); give("idle, queued", max(at, first), got)
        give("start wait", max(at, got), began); give(name, max(at, began), ended)
        n[name] = n.get(name, 0) + 1; at = max(at, ended)
    give("idle, not known if queued", at, end)
    return use, n


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("hours", nargs="?", type=float, default=4)
    p.add_argument("--log", default=str(Path(__file__).resolve()).split("/.worktrees/")[0].split("/tools/")[0] + "/runs/lock/gpu.tsv")
    a = p.parse_args()
    rows = read(a.log) if Path(a.log).exists() else []
    if not rows: sys.exit(f"nothing in {a.log} yet")
    end = time.time(); begin = max(end - a.hours * 3600, rows[0][1])
    use, n = add_up(rows, begin, end)
    print(f"{(end - begin) / 60:.0f} minutes since {time.strftime('%H:%M', time.localtime(begin))}")
    for k, s in sorted(use.items(), key=lambda x: -x[1]): print(f"  {k:27}{s / 60:6.1f} min {100 * s / (end - begin):4.0f}%  {n.get(k, '')}")


if __name__ == "__main__":
    main()
