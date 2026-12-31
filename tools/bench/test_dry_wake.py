#!/usr/bin/env python3
"""dry_wake.py on made-up runs with a known answer, and planted faults in the log and in the reader."""
import subprocess, sys, tempfile
from pathlib import Path
sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import dry_wake as w


def frame(f, both, main=(0, 0, 0, 0), compute=(0, 0, 0, 0), copy=(0, 0, 0, 0)):
    return f"{f}:{both}:" + ":".join("/".join(map(str, q)) for q in (main, compute, copy))


def run(d, frames, on=0, count=None, listed=None):
    """5 menu rows, then 3D frames 0..199, slower the nearer to 102. Timed: 50..149, so the slowest 5% are 100..104."""
    d = Path(d)
    (d / "frames.tsv").write_text("f\td\twall_ms\n" + "3\t3\t999\n" * 5 + "".join(f"{i}\t500\t{100 - abs(i - 102) / 10}\n" for i in range(200)))
    n = len(frames)
    (d / "log.txt").write_text("[xnative] [CONTROL] f3d=50 line=3 label timed\n[xnative] [CONTROL] f3d=150 line=5 label done\n"
        f"[BATCH_DRY_WAKE] exit: on={on} frames={n if count is None else count} listed={n if listed is None else listed} (lists/sleeps/held_ms/max_ms) direct=0/0/0/0\n"
        + "".join("[BATCH_DRY_WAKE_F] " + " ".join(frames[i:i + 16]) + "\n" for i in range(0, n, 16)))
    return d


def says(d):
    r = subprocess.run([sys.executable, str(HERE / "dry_wake.py"), str(d)], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def refused(d):
    try:
        w.load(d)
    except w.Bad:
        return True
    return False


with tempfile.TemporaryDirectory(dir=HERE) as d:
    # Outside the timed part and in quick frames: long waits, which must not count for the slowest 5%
    noise = [frame(f, 90000, (9, 90000, 90000, 90000)) for f in (10, 49, 150, 199)] + [frame(60, 50000, (1, 50000, 50000, 50000))]
    exact = noise + [frame(f, 625, (2, 700, 500, 500), (1, 600, 600, 600), (1, 9000, 9000, 9000)) for f in range(100, 104)]   # 104: none
    on, rows = w.load(run(d, exact))
    assert (on, len(rows)) == (0, 100), "wrong frames"
    assert sorted(ms for ms, _ in w.slowest(rows)) == sorted(100 - abs(f - 102) / 10 for f in range(100, 105)), "wrong slowest frames"
    assert w.worth_it(rows), "4 x 625 us over 5 frames is 0.5 ms: enough"
    rc, text = says(d)
    assert rc == 0 and "0.500 ms per frame in the slowest 5%" in text and "worth a timed pair" in text and "upper limit" in text, text
    assert "100 timed frames, 5 of them with a waiting list, 4 of the slowest 5" in text, text
    mean = next(l.split() for l in text.split("\n") if l.split()[:2] == ["main", "mean"])
    assert mean[2:] == ["0.09", "0.528", "0.520", "0.520"], mean
    below = [x.replace("103:625:", "103:624:") for x in exact]
    assert not w.worth_it(w.load(run(d, below))[1]), "just under the limit"
    assert "not worth it" in says(d)[1]
    assert "No verdict" in says(run(d, exact, on=1))[1], "with the switch on there is nothing to decide"
    assert not w.worth_it(w.load(run(d, []))[1]) and "0 of them" in says(d)[1], "a run without a wait"
    # planted faults in the log
    assert refused(run(d, exact, listed=len(exact) + 1)), "a lost line"
    assert refused(run(d, exact[:-1] + ["103:625:2/700/5"])), "a torn line"
    assert refused(run(d, exact[5:], count=99999)), "the ring had forgotten the first timed frames"
    assert not refused(run(d, exact[1:], count=99999)), "it had forgotten only frames before the timed part"
    (Path(d) / "log.txt").write_text((Path(d) / "log.txt").read_text().replace("[BATCH_DRY_WAKE]", "[X]"))
    assert refused(d), "a build without the log is not a run without waits"
print("dry_wake: ok")
