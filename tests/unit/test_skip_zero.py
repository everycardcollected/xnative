#!/usr/bin/env python3
"""test_skip_zero.py <folder> <compiler...>: each planted fault in src/exec/xn_fill_whole.h must make tests/unit/test_skip_zero.c fail.

Then the order of the steps in t_jobs_live (exec_metal.m), which the test only copies: by its text, with planted faults too."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "skip_zero"
text = pathlib.Path("src/exec/xn_fill_whole.h").read_text()
W = "const uint32_t w = (xnFillAt_(t->width, level) + t->block - 1u) / t->block, h"
FAULTS = [   # name, text, what it becomes, more for the compiler
    ("partial tiles: a missing piece at the right edge", "if (to == x) return 0;", "if (to == x) { if (!x) return 0; break; }", []),
    ("partial tiles: a missing piece at the lower edge", "if (end < next) next = end;", "(void)end;", []),
    ("padding: the block a level ends in is not looked at", W, "const uint32_t w = xnFillAt_(t->width, level) / t->block, h", []),
    ("shared small levels: another level's job counts", "if (q->level != level || q->slice != slice || ", "if (q->slice != slice || ", []),
    ("shared small levels: a level without a job counts", "if (!jobs) return XN_FILL_NO_JOB;", "if (!jobs) return XN_FILL_ONE;", []),
    ("a missing slice", "if (!here) return XN_FILL_SLICES;", "if (!here) continue;", []),
    ("a job is filtered out after the decision", "", "", ["-DJUDGE_BEFORE_THE_FILTER"]),
    ("early exit: nothing is zeroed", "if (c->tex[i].owed) (void)c->zero(c, &c->tex[i], c->tex[i].owed);", "", []),
    ("early exit before the decision: nothing is owed yet", ".owed = c->skip ? (1u << shape.levels) - 1u : 0u", ".owed = 0", []),
    ("early exit: only the first texture", "    if (c->tex[i].owed) (void)c->zero(", "    if (!i && c->tex[i].owed) (void)c->zero(", []),
    ("the decision takes all levels off", "? t->owed & ~now : 0u;", "? 0u : 0u;", []),
    ("what somebody else put in is zeroed away", "? t->owed & ~now : 0u;", "? t->owed & ~now : t->owed;", []),
    ("a job that keeps what is there counts", "if (keeps) return XN_FILL_KEEPS;", "(void)keeps;", []),
    ("what stays is not zeroed", "if (t->why[m] >= XN_FILL_STAYS) now", "if (t->why[m] > XN_FILL_N) now", []),
    ("everything is zeroed all the same", "if (t->why[m] >= XN_FILL_STAYS) now", "now", []),
    ("zeroed once more at the end", "c->finished = 1;\n  for (uint32_t i = 0; i < c->n; i++) c->tex[i].owed = 0;", "c->finished = 1;", []),
]
missed = 0
for i, (what, old, new, more) in enumerate(FAULTS):
    if old and text.count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    (d / "xn_fill_whole.h").write_text(text.replace(old, new) if old else text)
    subprocess.run(sys.argv[2].split() + ["-w", *more, f"-I{d}", "tests/unit/test_skip_zero.c", "-o", str(d / "t")], check=True)
    try: found = subprocess.run([d / "t"], capture_output=True, timeout=60).returncode == 1
    except subprocess.TimeoutExpired: found = True   # it never ends
    missed += not found
    print(("found   " if found else "MISSED  ") + what, flush=True)

metal = pathlib.Path("src/exec/exec_metal.m").read_text()
START = "static int t_jobs_live(ExecMetal *d, const ExecConvert *j, uint32_t n) { @autoreleasepool {\n"
STEPS = ["__attribute__((cleanup(xnFillEnd))) XnFillCall fill = {.skip = skip_zero,", "places_fresh_barrier(d, j, n, passes, &lap);", "if (!(skip_zero && noted)) any |= levels_zero_due(d, o);",
         "    j = there_buf;\n", "            j = dedup_buf;\n", "if (__builtin_expect(skipping, 0)) { fill_judge(&fill, j, n); fill_before(d); xnFillDecide(&fill); fill_after(d);", "const BOOL can_chain = (!skipping && ",
         "for (uint32_t i = 0, k; i < n; i = k) {", "if (__builtin_expect(fill.n, 0) && !(d->f && d->f->encodeFailed)) {\n    if (!skipping) fill_judge(&fill, j, n);", "xnFillDone(&fill);", "\ntj_fail:\n"]
def right(t):   # every step once, in this order, and the list of jobs stays as it was judged
    b = t[t.index(START) + len(START):]
    if t.count("  if (c->skip && pending_clear_has_base((__bridge ExecMetal *)c->ctx, h)) return NO;") != 1: return False
    b = b[:b.index("\n} }\n")]
    at = [b.find(s) for s in STEPS]
    if any(b.count(s) != 1 for s in STEPS) or at != sorted(at): return False
    judged = b[at[5]:]
    return b.count("xnFillDone(") == 1 and b.count("xnFillDecide(") == 1 and not any(s in judged for s in (" j = ", " n = "))
def moved(t, piece, before):
    assert t.count(piece) == 1 and t.count(before) == 1
    return t.replace(piece, "").replace(before, piece + before)
line = next(l for l in metal.splitlines(True) if STEPS[5] in l)
TEXT_FAULTS = [
    ("it decides before the filter", moved(metal, line, "  // Behind everything that makes storage or changes levels, and before anything is encoded.\n")),
    ("a failed call counts as done", metal.replace(STEPS[8], STEPS[8].replace(" && !(d->f && d->f->encodeFailed)", ""))),
    ("a clear that waits is zeroed away", metal.replace("  if (c->skip && pending_clear_has_base(", "  if (0 && pending_clear_has_base(")),
    ("no barrier before the first job", metal.replace("xnFillDecide(&fill); fill_after(d);", "xnFillDecide(&fill);")),
    ("no cleanup", metal.replace(STEPS[0], STEPS[0].replace("__attribute__((cleanup(xnFillEnd))) ", ""))),
    ("the barrier for a new place can be left out", metal.replace(STEPS[6], STEPS[6].replace("!skipping && ", ""))),
]
if not right(metal): missed += 1; print("WRONG   the order in t_jobs_live")
for what, t in TEXT_FAULTS:
    found = t != metal and not right(t)
    missed += not found
    print(("found   " if found else "MISSED  ") + "text: " + what)
print(f"test_skip_zero.py: {len(FAULTS) + len(TEXT_FAULTS)} faults, {missed} wrong or missed")
sys.exit(missed != 0)
