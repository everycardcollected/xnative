#!/usr/bin/env python3
"""xn_frame.py on a made-up run whose answer is known to the microsecond."""
import argparse, sys, tempfile
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_frame as x

CS, CS2, VS, PS = (f"{v:016x}" for v in (0xaaaaaaaa00000001, 0xbbbbbbbb00000002, 0xcccccccc00000003, 0xdddddddd00000004))
Z, near = "0" * 16, lambda a, b: abs(a - b) < 2e-3
SHADE, SCENE = "compute aaaaaaaa", "render 1120x624 main scene"


def fake(root, frames=400, slow_every=10, extra=8.0):
    """A frame of 30 ms (every 10th 38), in ms from its first pass: shade 0 to 6 (8 longer in a slow frame), scene 4 to 16 beside its end, a hole of 1 ms inside
    the buffer (stamp of the last pass came late), copy 17 to 18; the second buffer: its first item at 20, handed over at 22, started at 25, a present until the
    end less 0.5. So: 18 to 20 nothing to encode, 20 to 22 encoding, 22 to 25 not started. A present carries the number of its frame plus one."""
    R = root / "bench/made"; R.mkdir(parents=True)
    out, rows, log, t = [], ["f\td\twall_ms\ttex_conv_jobs"], [], 5000.0
    for n in range(1, frames + 1):
        m = extra if n % slow_every == 0 else 0.0
        at = lambda ms: f"{t + ms / 1000:.9f}"
        a, b, end = 2 * n, 2 * n + 1, 30 + m
        P = lambda i, k, kind, s, e, w, h, f, calls, pipes, g, p, c, c2=Z: out.append("\t".join(map(str, ("P", i, k, kind, at(s), at(e), w, h, f, calls, 0, 64, 8, 8, 1, pipes, 0, g, p, c, c2, "00000007"))))
        P(a, 0, "compute", 0, 6 + m, 0, 0, "/0", 4, "2", Z, Z, CS, CS2)
        out.append(f"K\t{a}\t0\t{CS}:3 {CS2}:1 ")
        P(a, 1, "render", 4 + m, 16 + m, 1120, 624, "70,70,70,70,/252", 900, "9+", VS, PS, Z)
        P(a, 2, "blit", 17 + m, 18 + m, 0, 0, "/0", 1, "0", Z, Z, Z)
        out += [f"E\t{a}\t0\t1000.0", f"E\t{a}\t1\t3000.0", f"T\t{a}\t{n}\t0\t{at(-3)}\t{at(0)}\t{at(18 + m)}\t3\t0", f"S\tticket\t{a}\t{at(0)}\t{at(18 + m)}"]
        P(b, 0, "present", 25 + m, end - 0.5, 0, 0, "/0", 1, "0", Z, Z, Z)
        out += [f"E\t{b}\t0\t2000.0", f"T\t{b}\t{n}\t0\t{at(22 + m)}\t{at(25 + m)}\t{at(end)}\t1\t0", f"S\tticket\t{b}\t{at(25 + m)}\t{at(end)}"]
        t += end / 1000
        out.append(f"F\t{n + 7}\t{n + 1}\t4000\t{t:.9f}")
        rows.append(f"{n + 7}\t4000\t{end}\t{5000 if m else 10}")
        if n % 40 == 1: log.append(f"[xnative] [PLACE] f3d={n} player={n * 0.3 if n <= 200 else 60},0,3 camera=0,0,0")
    (R / "passes.tsv").write_text("\n".join(out) + "\nP\t99999\t0\tcomp")        # the game ended in the middle of a line
    (R / "frames.tsv").write_text("\n".join(rows) + "\n")
    (R / "log.txt").write_text("\n".join([*log, "[CONTROL] f3d=100 line=1 label a.drive", "[CONTROL] f3d=200 line=2 label a.drive-end"]) + "\n")


def options(**k):
    return argparse.Namespace(**{**dict(at=None, speed=None, label=None, near=None, slow=10, over=None, settle=0, rows=20), **k})


def main():
    with tempfile.TemporaryDirectory() as d:
        x.RUNS = Path(d); fake(Path(d))
        r = x.Run("made"); o = options()
        keep = x.choose(r, o); r.read_trace(keep); x.learn_names(r)
        fs = x.account(r, keep)
        assert len(fs) == 398, len(fs)                                              # the first and the last lack a neighbour
        for f in fs:
            m = 8.0 if f.n % 10 == 0 else 0.0
            assert near(sum(f.share.values()), f.ms) and near(f.ms, 30 + m) and near(r.wall_ms(f.n), f.ms), (f.n, f.ms, r.wall_ms(f.n))
            want = {SHADE: 5 + m, SCENE: 11, "blit": 1, "present": 4.5, x.BETWEEN: .5, x.UNSTAMPED + "blit": 1, x.NO_WORK: 2, x.ENCODING: 2, x.NOT_STARTED: 3}
            got = dict(f.share)
            # the last half millisecond of the second buffer holds no pass: too long for "between passes", and no pass of its own follows
            assert near(got.pop(x.BETWEEN, 0), want.pop(x.BETWEEN)) and set(got) == set(want) and all(near(got[k], v) for k, v in want.items()), (f.n, f.share)
            assert f.calls[SHADE] == 4 and near(f.enc[SCENE], 3) and f.uses[SHADE, CS2] == 1
        slow, mid = x.split(fs, o)
        assert len(slow) == 40 and sum(near(f.ms, 38) for f in slow) == 39 and all(near(f.ms, 30) for f in mid)
        assert len(x.split(fs, options(over=33))[0]) == 39
        # choosing
        assert x.choose(r, options(label="drive")) == set(range(100, 200))
        assert x.choose(r, options(label="drive", settle=31)) == set(range(131, 200))
        fast = x.choose(r, options(speed="5-"))
        assert fast and max(fast) < 202 and x.choose(r, options(speed="0-1")).isdisjoint(fast)
        some = x.choose(r, options(at="0:01-0:02"))
        assert 30 <= len(some) <= 34 and all(1 <= r.time[n] - r.t0 <= 2 for n in some)
        # only a part of the file read gives the same answer
        q = x.Run("made"); q.read_trace({150, 160})
        part = {f.n: f for f in x.account(q, set(range(150, 161)))}
        whole = {f.n: f for f in fs}
        assert set(part) == set(range(150, 161)) and all(near(part[n].share[k], v) for n in part for k, v in whole[n].share.items())
        h = x.Run("made"); assert {f.n: f.share for f in x.gather(h, keep)} == {f.n: f.share for f in fs} and h.held_all and len(h.gpu) > 390
        # a command buffer nobody timed: its frame gets no account
        g = x.Run("made"); g.read_trace(keep); g.blind = [(fs[50].a + 0.001, fs[50].a + 0.002)]
        assert len(x.account(g, keep)) == 397
        assert "texture burst" in x.causes(r, 20, 38, 38) and "burst" not in x.causes(r, 25, 30, 30)
        # WinMac's encoder goes to the one of ours that holds its shader
        w = x.GpuFrame(1, 0, 1); w.share["compute bbbbbbbb"] = 2.0; w.share["compute 12345678"] = 1.0
        assert x.line_up_compute(r, [w]) == {"compute 12345678"} and w.share[SHADE] == 2.0
        assert x.name_pass("render", "1120", "630", 6, True, 191, VS, PS, "0") == SCENE
    print("PASS")


if __name__ == "__main__": main()
