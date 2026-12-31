#!/usr/bin/env python3
"""test_bound_counts.py <folder> <compiler...>: each planted fault in the two headers must make tests/unit/test_bound_counts.c fail."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "bound_counts"
SRC = {"xn_no_storage.h": pathlib.Path("src/exec/xn_no_storage.h").read_text(), "xn_tm_behind.h": pathlib.Path("src/gfx/xn_tm_behind.h").read_text()}
FAULTS = [
    ("anything between two stand-ins is one", "xn_no_storage.h", "if (s->ids[i] == id) return 1;\n  return 0;", "if (s->ids[i] == id) return 1;\n  return 1;"),
    ("only the first binding counts", "xn_no_storage.h", "x->binds[kind]++; x->last = f3d;", "if (fresh) x->binds[kind]++; x->last = f3d;"),
    ("shown stays after it lost its storage", "xn_no_storage.h", "atomic_store_explicit(&x->shown, 0, memory_order_relaxed);", ""),
    ("shown is the last time", "xn_no_storage.h", "uint64_t none = 0;", "uint64_t none = x ? atomic_load(&x->shown) : 0;"),
    ("a full table says nothing", "xn_no_storage.h", "atomic_fetch_add_explicit(&s->more, 1, memory_order_relaxed);", ""),
    ("every draw is a frame", "xn_no_storage.h", "else if (w->last != f3d) w->frames++;", "else w->frames++;"),
    ("a write in later work counts", "xn_tm_behind.h", "if (!when || when >= work)", "if (!when)"),
    ("a write in the same work counts", "xn_tm_behind.h", "when >= work", "when > work"),
    ("a neighbour counts as the same bytes", "xn_tm_behind.h", "*to = hi; return XN_BH_NEIGHBOUR;", "*to = hi; return XN_BH_SAME;"),
    ("the view's levels do not count", "xn_tm_behind.h", "*under & view ?", "*under ?"),
    ("brought home and still counted", "xn_tm_behind.h", "xnBehindOver(XnBehind *b, uint64_t part) { atomic_store_explicit(&b->at[part].when, 0, memory_order_release); }", "xnBehindOver(XnBehind *b, uint64_t part) { (void)b; (void)part; }"),
    ("asked again at each present", "xn_tm_behind.h", "  b->nask = 0;\n", ""),
]
missed = 0
for i, (what, name, old, new) in enumerate(FAULTS):
    if SRC[name].count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    for n, text in SRC.items(): (d / n).write_text(text.replace(old, new) if n == name else text)
    subprocess.run(sys.argv[2].split() + ["-Wno-unused", "-Wno-unused-parameter", f"-I{d}", "tests/unit/test_bound_counts.c", "-lpthread", "-o", str(d / "t")], check=True)
    found = subprocess.run([d / "t"], capture_output=True).returncode == 1
    missed += not found
    print(("found   " if found else "MISSED  ") + what)
sys.exit(missed != 0)
