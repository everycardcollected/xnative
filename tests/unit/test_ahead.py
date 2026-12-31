#!/usr/bin/env python3
"""test_ahead.py <folder> <compiler...>: each planted fault in src/exec/xn_ahead.h or xn_fill_whole.h must make tests/unit/test_ahead.c fail."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "ahead"
A, F = "xn_ahead.h", "xn_fill_whole.h"
FAULTS = [
    ("a missing piece at the right is not seen", F, "if (to == x) return 0;", "if (to == x) { if (!x) return 0; break; }"),
    ("only the first band is looked at", F, "if (end < next) next = end;", "(void)end;"),
    ("a level that ends inside a block loses that block", F, "const uint32_t w = (xnFillAt_(t->width, level) + t->block - 1u) / t->block, h", "const uint32_t w = xnFillAt_(t->width, level) / t->block, h"),
    ("another level's jobs count", F, "if (q->level != level || q->slice != slice || ", "if (q->slice != slice || "),
    ("another slice's jobs count", F, "q->slice != slice || ", ""),
    ("a missing slice is not seen", F, "if (!here) return XN_FILL_SLICES;", "if (!here) continue;"),
    ("a job that keeps what is there counts as filling", F, "if (keeps) return XN_FILL_KEEPS;", "(void)keeps;"),
    ("an export in the same call is forgotten", F, "if (kind || exports)", "if (kind || (exports && 0))"),
    ("other kinds count as filling", F, "if (kind || exports)", "if ((kind && 0) || exports)"),
    ("depth does not get smaller", F, "t->slices * xnFillAt_(t->depth, level)", "t->slices * t->depth"),
    ("pieces count without block compression", F, "t->block > 1 ? XN_FILL_PIECES : XN_FILL_PLAIN", "XN_FILL_PIECES"),
    ("no end to the jobs", F, "if (jobs > XN_FILL_RECTS) return XN_FILL_MANY;", ""),
    ("the helper makes all at once", A, "(h->free_at > now ? h->free_at : now)", "now"),
    ("the helper is busy from the start of time", A, "(h->free_at > now ? h->free_at : now)", "h->free_at"),
    ("a later call changes what the helper took", A, "p->call == call && ", ""),
    ("other levels count as the same shape", A, "planned_held != held || ", ""),
    ("another usage counts as the same shape", A, " || p->usage != usage", ""),
    ("size does not matter", A, " || bytes > XN_AHEAD_MOST", ""),
    ("taken twice", A, "atomic_exchange_explicit(&p->state, 2, memory_order_acq_rel) == 1", "atomic_load(&p->state) == 1"),
]
missed = 0
for i, (what, name, old, new) in enumerate(FAULTS):
    text = {f: pathlib.Path("src/exec", f).read_text() for f in (A, F)}
    if text[name].count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    text[name] = text[name].replace(old, new)
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    for f, t in text.items(): (d / f).write_text(t)
    subprocess.run(sys.argv[2].split() + ["-w", f"-I{d}", "tests/unit/test_ahead.c", "-o", str(d / "t")], check=True)
    try: found = subprocess.run([d / "t"], capture_output=True, timeout=60).returncode == 1
    except subprocess.TimeoutExpired: found = True   # it never ends
    missed += not found
    print(("found   " if found else "MISSED  ") + what, flush=True)
sys.exit(missed != 0)
