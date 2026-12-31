#!/usr/bin/env python3
"""Plants faults in src/gfx/xn_tm_late.c, one at a time, and looks whether tests/unit/test_tm_late.c finds each by the named case.

  tm_late_mutants.py <work folder> <compiler command, with {src} for xn_tm_late.c and {out} for the program>
"""
import subprocess, sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src/gfx/xn_tm_late.c"
M = [  # name, text, what it becomes, the case that must fail
    ("never_later", "return store && conv & CLOCK && not_before(", "return 0 && store && conv & CLOCK && not_before(", "late"),
    ("always_later", "return store && conv & CLOCK && not_before((uint32_t)store & CLOCK, conv & CLOCK);", "return store && conv & CLOCK;", "before"),
    ("clock_stands", "l->clock = (l->clock + 1) & CLOCK;", "", "before"),
    ("report_not_asked", "if (xnTmClaimVer(l->tm, p.t->handle, p.part) == p.ver) {", "if (p.ver) {", "reported"),
    ("up_to_date_not_asked", "if (!ver) continue;", "", "reported"),
    ("executor_not_awaited", " || executed < p.at - 1", " || executed == UINT64_MAX", "on_its_way"),
    ("told_at_once", "WAIT = 8", "WAIT = 2", "late"),
    ("conversion_not_seen", "if (conv != (p.conv | FLAG)) { l->again++; continue; }", "", "on_its_way"),
    ("counted_again", "{ tell(l, &p, w, f3d); continue; }", "{ tell(l, &p, w, f3d); atomic_store(&p.t->conv[p.part], p.conv); continue; }", "late"),
    ("whole_pages_only", "if (lo <= at && hi >= at + PAGE)", "if (1)", "late"),
    ("blocks_not_read", "atomic_load_explicit(&l->block[page / BLOCK], memory_order_acquire)", "0", "wide"),
    ("block_from_its_middle", "if (p % BLOCK == 0 && lo", "if (lo", "wide"),
    ("exports_count", "if (j[i].to_title || !j[i].bytes) continue;", "if (!j[i].bytes) continue;", "beside"),
    ("one_time_for_all", "atomic_store_explicit(&t->conv[k], l->clock, memory_order_release);", "for (uint32_t a = 0; a < l->nall; a++) for (uint32_t z = 0; z < l->all[a]->parts; z++) atomic_store(&l->all[a]->conv[z], l->clock);", "two"),
    ("ended_not_seen", "{ l->ended++; continue; }", "{ }", "ended"),
]

def main():
    work, cmd = Path(sys.argv[1]), sys.argv[2]
    work.mkdir(parents=True, exist_ok=True)
    text, bad = SRC.read_text(), 0
    for name, old, new, case in M:
        if text.count(old) != 1:
            print(f"{name}: its text is there {text.count(old)} times"); bad += 1; continue
        src, out = work / f"{name}.c", work / name
        src.write_text(text.replace(old, new))
        c = subprocess.run(cmd.replace("{src}", str(src)).replace("{out}", str(out)), shell=True, capture_output=True, text=True)
        if c.returncode:
            print(f"{name}: does not compile\n{c.stderr[-1500:]}"); bad += 1; continue
        r = subprocess.run([str(out)], capture_output=True, text=True, timeout=120)
        found = r.returncode == 1 and f"FAIL {case}:" in r.stdout
        print(f"{name}: {'found by ' + case if found else 'NOT FOUND, exit %d: %s' % (r.returncode, r.stdout[-300:] + r.stderr[-300:])}")
        bad += not found
    print(f"tm_late_mutants: {len(M)} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
