#!/usr/bin/env python3
"""start_split.py against a made-up run: only the timed frames count, joined to the right rows of frames.tsv."""
import sys, tempfile
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import start_split as s

with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parents[4] / "runs/tmp") as d:
    R = Path(d)
    # 5 menu rows, then 3D frames 0..99 whose wall time is 1000 + number
    (R / "frames.tsv").write_text("f\td\twall_ms\n" + "".join(f"{i}\t3\t7\n" for i in range(5)) + "".join(f"{i}\t500\t{1000 + i}\n" for i in range(100)))
    (R / "log.txt").write_text("[xnative] [CONTROL] f3d=10 line=3 label timed\n[START_SPLIT] frames=100\n" + "".join(
        "[START_SPLIT_F] " + " ".join(f"{i}:{i}/20/300/4000/50000" for i in range(a, min(a + 32, 100))) + "\n" for a in range(0, 100, 32))
        + "[xnative] [CONTROL] f3d=90 line=5 label done\n")
    rows = s.load(R)
    assert [w for w, _ in rows] == [1000 + i for i in range(10, 90)], "wrong frames"
    assert all(p == (i / 1000, 0.02, 0.3, 4.0, 50.0) for i, (_, p) in enumerate(rows, 10)), "wrong parts"
print("start_split: ok")
