#!/usr/bin/env python3
"""test_left_bound.py <folder> <compiler...>: each planted fault in src/exec/xn_left_bound.h must make tests/unit/test_left_bound.c fail."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "left_bound"
text = pathlib.Path("src/exec/xn_left_bound.h").read_text()
FAULTS = [
    ("set too late", "  l->part[l->n++] = (XnLeftPart){va, bytes, level, slice};\n  xnLeftLevels(l);", "  xnLeftLevels(l);\n  l->part[l->n++] = (XnLeftPart){va, bytes, level, slice};"),
    ("never cleared", "    else i++;\n  }\n  xnLeftLevels(l);", "    else i++;\n  }"),
    ("the wrong level", "(uint16_t)(1u << (l->part[i].level & 15))", "(uint16_t)(1u << (l->part[i].level + 1 & 15))"),
    ("filled by another level", "p->level == level && (!bytes", "(!bytes"),
    ("filled by another slice", "p->slice == slice && va <", "va <"),
    ("filled by its neighbour", "va < p->va + p->bytes", "va <= p->va + p->bytes"),
    ("a copy fills nothing", "(!bytes || (p->slice", "(bytes && (p->slice"),
    ("the rows' levels do not count", "if (a >= b) { a", "a = base; b = base + n; if (a >= b) { a"),
    ("no nearest level", "if (a >= b) { a = base >= to ? to - 1 : from; b = a + 1; }", "if (a >= b) return 0;"),
    ("every ticket is a frame", "if (!l->frames[k] || l->last[k] != f3d) ", ""),
]
missed = 0
for i, (what, old, new) in enumerate(FAULTS):
    if text.count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    (d / "xn_left_bound.h").write_text(text.replace(old, new))
    subprocess.run(sys.argv[2].split() + ["-Wno-parentheses", "-Wno-unused", "-Wno-unused-parameter", f"-I{d}", "tests/unit/test_left_bound.c", "-o", str(d / "t")], check=True)
    found = subprocess.run([d / "t"], capture_output=True).returncode == 1
    missed += not found
    print(("found   " if found else "MISSED  ") + what)
sys.exit(missed != 0)
