#!/usr/bin/env python3
"""Plants faults in src/gfx/xn_tm_game.c, one at a time, and looks whether tests/unit/test_tm_words.c finds each by the named case.

  tm_words_mutants.py <work folder> <compiler command, with {src} for xn_tm_game.c and {out} for the program>
"""
import subprocess, sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src/gfx/xn_tm_game.c"
M = [  # name, text, what it becomes, the case that must fail
    ("not_counted", "if (__builtin_expect(g->prev_rows != NULL, 0)) words_written(g, w);", "(void)words_written;", "words"),
    ("lost_called_stale", "return *lost ? XN_TM_WORDS_LOST : XN_TM_WORDS_STALE;", "return XN_TM_WORDS_STALE;", "words"),
    ("ended_called_lost", "if (r && r->refs) *lost = r->id;", "*lost = r ? r->id : 1;", "words"),
    ("null_counts", "  if (!w[4] && !w[5]) return -1;\n", "", "words"),
    ("buffers_count", "return w[3] >> 31 ? XN_TM_WORDS_FOREIGN : -1;", "return XN_TM_WORDS_FOREIGN;", "words"),
    ("inverted_word_not_read", "if (w[6] != ~w[4] || !row", "if (!row", "words"),
    ("scans_add_up", "if (!w) { memset(g->scanning, 0, sizeof g->scanning); return; }", "if (!w) return;", "words"),
    ("scan_does_not_see_lost", "if (g->prev_rows) scan_odd(g, d[i].va,", "if (0) scan_odd(g, d[i].va,", "words"),
    ("named_each_time", "      if (was == key) return;\n      continue;", "      continue;", "words"),
    ("always_on", "if (g->levels && !(g->prev_rows", "if (!(g->prev_rows", "off"),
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
    print(f"tm_words_mutants: {len(M)} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
