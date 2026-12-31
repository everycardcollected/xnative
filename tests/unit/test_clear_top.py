#!/usr/bin/env python3
"""test_clear_top.py <folder> <compiler...>: each planted fault in src/exec/xn_clear_top.h must make tests/unit/test_clear_top.c fail."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "clear_top"
text = pathlib.Path("src/exec/xn_clear_top.h").read_text()
FAULTS = [
    ("frames run together", "if (t->now.f3d != f3d) t->now = (XnClearFrame){f3d, 0, 0};", "t->now.f3d = f3d;"),
    ("only the longest single clear", "t->now.ns += ns;", "t->now.ns = ns;"),
    ("clears not counted", " t->now.n++;", ""),
    ("the last frame instead of the most", "if (t->now.ns >= t->top.ns) ", ""),
    ("an answer does not start anew", "t->top = (XnClearFrame){0, 0, 0};", ""),
]
missed = 0
for i, (what, old, new) in enumerate(FAULTS):
    if text.count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    (d / "xn_clear_top.h").write_text(text.replace(old, new))
    subprocess.run(sys.argv[2].split() + [f"-I{d}", "tests/unit/test_clear_top.c", "-o", str(d / "t")], check=True)
    found = subprocess.run([d / "t"], capture_output=True).returncode == 1
    missed += not found
    print(("found   " if found else "MISSED  ") + what)
sys.exit(missed != 0)
