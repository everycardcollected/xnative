#!/usr/bin/env python3
"""Plants faults in src/gfx/xn_tm_game.c, one at a time, and looks whether tests/unit/test_tm_safe.c finds each by the named case.

  tm_safe_mutants.py <work folder> <compiler command, with {src} for xn_tm_game.c and {out} for the program>
"""
import subprocess, sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src/gfx/xn_tm_game.c"
M = [  # name, text, what it becomes, the case that must fail
    ("write_back_on_maint", "(void)span; ADD(exports, n); }",
     "ADD(exports, n); for (uint32_t i = 0; i < n; i++) { GpuConvertJob j[4]; const uint32_t k = texExportGpuRawRange(g->tex, span[i].va, span[i].bytes, j, 4); if (k) execConvertAsyncMaintBackground(g->exec, j, k, NULL, NULL); } }", "only_named"),
    ("not_before_a_command", "{ home(g, XN_TM_USE_ID(ids[i]), xnTmUseMips(ids[i]), \"a command\"); (void)xnTmHold", "{ (void)xnTmHold", "copy_reads_drawn"),
    ("not_when_made", "  else home(g, *id, UINT32_MAX, \"a new texture\");\n", "", "made_on_drawn"),
    ("levels_all", "if (!shows(&m, mips, a - va, b - va)) {", "if (0) {", "levels_view"),
    ("levels_in_between", "had[i] = drawn_at(g, p) != 0 && (!some || shows(", "had[i] = drawn_at(g, p) != 0 && (1 || shows(", "levels_between"),
    ("levels_forgotten", "ADD(home_unseen, 1); if (!spared)", "ADD(home_unseen, 1); atomic_store(&g->drawn[xnTmGuardPageAt(g->mem, p)], 0); if (!spared)", "levels_view"),
    ("levels_none", "  for (uint32_t i = 0; i < m->n; i++) if (mips >>", "  for (uint32_t i = 1; i < m->n; i++) if (mips >>", "levels_view"),
    ("levels_when_made", "  if (levels_on()) ADD(home_made, 1);", "  if (0) ADD(home_made, 1);", "levels_made"),
    ("levels_named", "home(g, id, word_mips(w[3]), ", "home(g, id, UINT32_MAX, ", "levels_named"),
    ("claim_kept", "      if (!ok) take_claim(g, a, b - a);\n", "      (void)take_claim;\n", "refused_then_copied"),
    ("claim_kept_unreadable", "    texCommitGpuRawRange(g->tex, at, n);", "    ", "refused_not_readable"),
    ("other_thread_not_awaited", "if (h->lo < end && va < h->hi) {", "if (0) {", "two_threads"),
    ("bits_go_last", "if (again) note_drawn(g, a, b - a);", "(void)again; if (!ok) note_drawn(g, a, b - a); else for (uint64_t q = a; q < b; q += 0x4000) atomic_store(&g->drawn[xnTmGuardPageAt(g->mem, q)], 0);", "drawn_meanwhile"),
    ("never_cut", "    if (hi) { ADD(splits, 1); return behind; }", "    if (0) { ADD(splits, 1); return behind; }", "copy_then_label"),
    ("cut_in_front", "behind = i + 1; }", "behind = i > from ? i : i + 1; }", "copy_copy_label"),
    ("cut_for_nothing", "if ((wn && w < hi && w + wn > lo) || (rn && r < hi && r + rn > lo)) break;", "if (hi && (wn || rn || r)) break;", "copy_then_elsewhere"),
    ("old_engine_not_told", "  texRawWrote(g->tex, &(TexRawWrite){.va = va, .bytes = bytes, .at = at, .loose = 1}, q < EXEC_MAPS_QUEUE && execQueueWaits(g->exec, q));\n", "", "copy_over_drawn"),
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
    print(f"tm_safe_mutants: {len(M)} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
