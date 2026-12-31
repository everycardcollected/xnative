#!/usr/bin/env python3
"""test_ticket_count.py <folder> <compiler...> <other sources...>: builds and runs tests/unit/test_ticket_count.c, then once for each planted fault in a copy of exec.c."""
import pathlib, subprocess, sys
out = pathlib.Path(sys.argv[1]) / "ticket_count"; out.mkdir(parents=True, exist_ok=True)
cc, others = sys.argv[2].split(), sys.argv[3].split()
SRC = pathlib.Path("src/exec/exec.c").read_text()
FAULTS = [
    ("tickets outside a batch have no reason", "if (bf && submitted) xnTicketWhy(&bf->tk, hw, XN_TK_ALONE, flying);", "(void)flying;"),
    ("a batch has no reason", "if (bf && submitted) xnTicketWhy(&bf->tk, hw, why, flying);", "(void)flying; (void)why;"),
    ("a batch counts twice", "if (bf && submitted) xnTicketWhy(&bf->tk, hw, why, flying);", "if (bf && submitted) for (int k = 0; k < 2; k++) xnTicketWhy(&bf->tk, hw, why, flying);"),
    ("a waiter on the same queue counts as another's", "if (h != b->hw && f->waits_on[h])", "if (f->waits_on[h])"),
    ("a waiter that is gone still counts", "if (*n) --*n;", "(void)n;"),
    ("the CPU as a waiter is not seen", "if (f->notes || __atomic_load_n(&f->poll_flush, __ATOMIC_ACQUIRE)) return XN_TK_CPU;", ""),
    ("the waiting queue is not looked at", "if (w < XN_TK_HEAD && h && ", "if (0 && h && "),
    ("the reason of the last fence stays", "  b->fence_why = 0;\n", ""),
    ("the list's length is what was looked at", "xnTicketWalk(&f->tk, kind, looked, e->retire.n)", "xnTicketWalk(&f->tk, kind, looked, looked)"),
    ("the end of a ticket gives nothing back", "looked += xnRetireEnded(&e->retire, t);", ""),
    ("a handover's walk counts as another item's", "finish_item(e, pending, XN_TK_WALK_TICKET);", "finish_item(e, pending, XN_TK_WALK_ITEM);"),
]
def run(*a, **k): return subprocess.run([str(x) for x in a], **k)
test = out / "test.o"
run(*cc, "-c", "tests/unit/test_ticket_count.c", "-o", test, check=True)
run(*cc, test, "src/exec/exec.c", *others, "-o", out / "right", check=True)
if run(out / "right").returncode: sys.exit("test_ticket_count.py: the unchanged code fails")
missed = 0
for i, (what, old, new) in enumerate(FAULTS):
    if SRC.count(old) != 1: sys.exit(f"not as wanted: '{what}'")
    c = out / f"exec{i}.c"; c.write_text(SRC.replace(old, new))
    run(*cc, "-w", test, c, *others, "-o", out / f"t{i}", check=True)
    r = run(out / f"t{i}", capture_output=True, text=True, errors="replace")
    says = [l for l in r.stdout.splitlines() if l.startswith("FAIL ")]
    found = r.returncode == 1 and bool(says)
    missed += not found
    print(("found   " if found else "MISSED  ") + what + (": " + says[0][5:] if says else ""), flush=True)
print(f"test_ticket_count.py: {len(FAULTS)} faults, {missed} missed")
sys.exit(missed != 0)
