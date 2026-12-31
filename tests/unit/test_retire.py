#!/usr/bin/env python3
"""test_retire.py <folder> <compiler...>: each planted fault in src/exec/xn_retire.h, or in the test's own idea of what has ended, must make tests/unit/test_retire.c fail."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "retire"
H, T = "src/exec/xn_retire.h", "tests/unit/test_retire.c"
RAISE = "if (rt > g->ticket) g->ticket = rt;"
FAULTS = [
    ("too early: work queued just before the release is forgotten", H, "g->after_arrival >= oldest", "g->after_arrival > oldest"),
    ("too early: the newest ticket is not waited for", H, RAISE, "(void)rt;"),
    ("too early: a later ticket goes round the ring and counts as this one", H, "if (g->ticket > t) { at = &g->next; continue; }", ""),
    ("several waits: the later ticket that the release names is forgotten", H, RAISE, "g->ticket = rt;"),
    ("wrong queue: the end of one queue's ticket counts for the others", T, "if (!done[t]) break;", "if (!done[t]) { uint64_t u = t; while (u <= committed && !done[u]) u++; if (u > committed) break; }"),
    ("never: a ticket that has just ended", H, "g->ticket <= ended;", "g->ticket < ended;"),
    ("never: in another ticket's place", H, "&r->at[g->ticket % XN_RETIRE_RING]", "&r->at[(g->ticket + 1u) % XN_RETIRE_RING]"),
    ("never: what was already due is lost", H, "*last[k] = r->due[k]; r->due[k] = first[k];", "r->due[k] = first[k];"),
    ("never: what is left at the cap is lost", H, "r->due[k] = *at; *at = NULL;", "r->due[k] = NULL; *at = NULL;"),
    ("never: only the first one waits", H, "  r->wait_last = g;\n", "  if (r->wait == g) r->wait_last = g;\n"),
    ("the cap does not hold", H, "*at && got < most", "*at && (got < most || 1)"),
    ("rows count as objects", H, ": !g->defer_fn && !g->handle ? XN_RETIRE_ROW", ": 0 ? XN_RETIRE_ROW"),
    ("the count of objects at the cap is wrong", H, "    if (k == XN_RETIRE_OBJECT) r->objects++;\n  }", "  }"),
    ("the teardown forgets those that wait for work", H, "XN_RETIRE_RING + XN_RETIRE_KINDS + 1u; i++", "XN_RETIRE_RING + XN_RETIRE_KINDS; i++"),
]
missed = 0
for i, (what, name, old, new) in enumerate(FAULTS):
    text = {f: pathlib.Path(f).read_text() for f in (H, T)}
    if text[name].count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    text[name] = text[name].replace(old, new)
    d = out / str(i); d.mkdir(parents=True, exist_ok=True)
    for f, t in text.items(): (d / pathlib.Path(f).name).write_text(t)
    subprocess.run(sys.argv[2].split() + ["-w", f"-I{d}", str(d / "test_retire.c"), "-o", str(d / "t")], check=True)
    try: r = subprocess.run([d / "t"], capture_output=True, text=True, errors="replace", timeout=60); found, says = r.returncode == 1, r.stdout.splitlines()[:1]
    except subprocess.TimeoutExpired: found, says = False, ["it never ends"]
    missed += not found
    print(("found   " if found else "MISSED  ") + what + (": " + says[0] if says else ""), flush=True)
print(f"test_retire.py: {len(FAULTS)} faults, {missed} missed")
sys.exit(missed != 0)
