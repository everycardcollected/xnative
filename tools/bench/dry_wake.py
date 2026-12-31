#!/usr/bin/env python3
"""How long command lists lay waiting for a sleeping exec thread, in the timed part of a run: dry_wake.py <run directory>...

Reads the game's [BATCH_DRY_WAKE] and [BATCH_DRY_WAKE_F] lines (exec.c) and frames.tsv. Per frame and queue:
lists that waited, their waits added up, the longest wait, and "held": the time at least one of them waited. "main+compute" is
the held time of both queues, where time that both waited counts once. A frame the game did not list had no such wait.
The rule, fixed before the first log: main+compute, averaged over the slowest 5% of the timed frames by wall time, must be at
least 0.5 ms per frame for the switch to be worth a timed pair.
"""
import re, statistics as st, sys
sys.dont_write_bytecode = True
from start_split import timed

LIMIT_US = 500
QUEUES = ("main", "compute", "copy")
FRAME = re.compile(r"(\d+):(\d+)" + r":(\d+)/(\d+)/(\d+)/(\d+)" * 3)
NONE = (0,) * 13


class Bad(Exception):
    pass


def load(run):
    """(switch on?, [(wall_ms, (main+compute, then lists, sum, longest, held per queue))] of the timed frames), times in us."""
    log, wall = timed(run)
    total = re.findall(r"^\[BATCH_DRY_WAKE\] .*?: on=(\d) frames=(\d+) listed=(\d+) ", log, re.M)
    if len(total) != 1:
        raise Bad(f"{len(total)} [BATCH_DRY_WAKE] lines, want 1")
    on, frames, listed = map(int, total[0])
    got = {}
    for word in " ".join(re.findall(r"^\[BATCH_DRY_WAKE_F\] (.*)$", log, re.M)).split():
        m = FRAME.fullmatch(word)
        if not m:
            raise Bad(f"damaged frame {word!r}")
        f, *v = map(int, m.groups())
        got[f] = tuple(v)
    if len(got) != listed:
        raise Bad(f"{len(got)} frames in the log, the game counted {listed}")
    if not wall:
        raise Bad("no timed frames")
    if frames > listed and min(got) > min(wall):
        raise Bad("the game no longer had the first timed frames")
    return on, [(ms, got.get(f, NONE)) for f, ms in wall.items()]


def slowest(rows):
    return sorted(rows, key=lambda r: r[0])[-max(1, len(rows) // 20):]


def worth_it(rows):
    s = slowest(rows)
    return sum(v[0] for _, v in s) >= LIMIT_US * len(s)


def main():
    for run in sys.argv[1:]:
        try:
            on, rows = load(run)
        except Bad as e:
            sys.exit(f"{run}: {e}")
        slow = slowest(rows)
        pick = lambda k, q: sorted(v[k] for _, v in rows)[min(len(rows) - 1, len(rows) * q // 100)]
        ways = (("mean", lambda k: st.fmean(v[k] for _, v in rows)), ("slowest 5%", lambda k: st.fmean(v[k] for _, v in slow)),
                ("p50", lambda k: pick(k, 50)), ("p95", lambda k: pick(k, 95)))      # p50, p95: each figure on its own
        print(f"{run}: switch {'on' if on else 'off'}, {len(rows)} timed frames, {sum(any(v) for _, v in rows)} of them with a waiting list, "
              f"{sum(any(v) for _, v in slow)} of the slowest {len(slow)}; per frame, times in ms")
        print(f"  {'':12} {'':11} {'lists':>8} {'sum':>8} {'longest':>8} {'held':>8}")
        for q, name in enumerate(QUEUES):
            for way, f in ways:
                print(f"  {name:12} {way:11} {f(1 + 4 * q):8.2f} " + " ".join(f"{f(k + 4 * q) / 1000:8.3f}" for k in (2, 3, 4)))
        for way, f in ways:
            print(f"  {'main+compute':12} {way:11} {'':26} {f(0) / 1000:8.3f}")
        held = st.fmean(v[0] for _, v in slow) / 1000
        print("  The held time is an upper limit of what the switch can save, not the saving.")
        if on:
            print(f"  No verdict: the switch was on, so {held:.3f} ms is what was left.")
        else:
            print(f"  VERDICT: {held:.3f} ms per frame in the slowest 5%, limit {LIMIT_US / 1000} ms: "
                  + ("worth a timed pair" if worth_it(rows) else "not worth it, the switch stays off"))


if __name__ == "__main__":
    main()
