#!/usr/bin/env python3
"""Plants faults in the rule "a write by address ends a surface's claim for the bytes it covers", one at a time, and looks whether
tests/unit/test_tm_writes.c finds each. Works on a copy of the sources, because most of the rule is in the Rust library.

  tm_writes_mutants.py <work folder> [seeds, 400] [only this fault]
"""
import shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
C, J, S, T = "src/core_rs/coherence.rs", "src/core_rs/tex_jobs.rs", "src/tex/tex_store.c", "tests/unit/test_tm_writes.c"
G = "src/gfx/xn_tm_game.c"
M = [  # name, file, text, what it becomes
    ("not_recorded", S, "  if (w->loose || !texSurfaceNewer(t, w->va, w->bytes)) return;", "  if (1) return;"),
    ("not_uploaded_by_a_sync", J, "let raw = self.raw_ranges(sid, si, part, false);", "let raw: Vec<(u64, u64, Vec<CohArea>)> = Vec::new();"),
    ("not_before_a_readback_or_edit", J, "ranges.extend(self.raw_ranges(sid, si, it_part, edit));", "ranges.truncate(if edit { ranges.len() } else { ranges.len() });"),
    ("not_before_a_raw_read", J, "if sl.rawm & (1u8 << part) == 0 || lo_off >=", "if true || lo_off >="),
    ("not_at_the_next_sync", C, "if st_p == PartState::Gpu && when == SettleWhen::Sync && self.raw_give(sid, si, p) {", "if false && self.raw_give(sid, si, p) {"),
    ("draws_behind_it_ignored", C, "later.iter().filter(|w| st.tex_ids.contains(&w.tex))", "later.iter().filter(|w| w.tex == u32::MAX && st.tex_ids.contains(&w.tex))"),
    ("draws_of_a_later_list_ignored", C, "|| st.drawn_at > at { continue; }", "{ continue; }"),
    ("gone_before_its_upload_ran", C, "|r| r.put_at == 0 || r.put_at > passed)", "|r| r.put_at == 0 && !r.handed && passed > 0)"),
    ("uploaded_twice", C, "filter(|r| edit || !r.handed)", "filter(|r| edit || r.hi > 0)"),
    ("a_draw_keeps_it", C, "        self.raw_drop_drawn(sid, if epoch == 0 { u64::MAX } else { epoch }, &drawn);\n", "        if self.next_write_gen == 0 { self.raw_drop_drawn(sid, epoch, &drawn); }\n"),
    ("held_not_told_again", S, "    raw_wrote(t, &w);\n    free((void *)w.later);\n", "    free((void *)w.later);\n"),
    ("held_told_at_once", S, "  if (!held) { raw_wrote(t, w); return; }\n", "  (void)held; raw_wrote(t, w); return;\n"),
    ("copies_behind_a_wait_told_once", G, ".loose = 1}, q < EXEC_MAPS_QUEUE && execQueueWaits(g->exec, q));", ".loose = 1}, 0);"),
    ("not_taken_behind_the_write", J, "let take = match sl.state[p] {", "let take = sl.va == 1 && match sl.state[p] {"),
    ("not_taken_when_out_of_date", J, "PartState::Cpu => held, PartState::Stale", "PartState::Cpu => held && sl.va == 1, PartState::Stale"),
    ("not_taken_when_drawn_in_the_same_submit", J, "PartState::Stale => fresh,", "PartState::Stale => fresh && sl.va == 1,"),
    ("copies_not_taken", G, "if (t_up.n) { exec", "if (t_up.cap == 1) { exec"),
    ("loaded_not_ended", G, "    if (atomic_load(&g->raw_at[(uint64_t)pg * 4 + k]) > passed) atomic", "    if (passed == 1) atomic"),
    ("loaded_not_taken_back", G, "    else atomic_fetch_and(&g->loaded[pg], (uint8_t)~bit);", "    else (void)bit;"),
    ("asked_twice", G, "if (is_raw[i] == raw)", "if (raw_range(g, r[i].va + r[i].lo, r[i].va + r[i].hi) == raw)"),
    ("loaded_half", G, "(offset + 0x3fff) >> 14; k < 4 && (k + 1) << 14 <= offset + bytes;", "offset >> 14; k < 4 && k << 14 < offset + bytes;"),
    ("loaded_over_a_surface", G, "    if (v & LOADED_SURF || !(v", "    if (!(v"),
    # The next two are in the test's copy of gfx_queue.c's loop: they show that the loop needs the two steps.
    ("not_told_before_home", T, "          if (!execQueueWaits(e, q)) raw_report(l, from, execArrivalEpoch(e), 0);\n", ""),
    ("run_not_cut", T, "      if (behind) break;\n", "      (void)behind;\n"),
]

# A step that another one covers: without it alone nothing is lost. So the other one is taken out in both runs, and the named case has to be
# right with the step and wrong without it.
# name: (file, text, what it becomes, case)
COVERED = {
    # The upload directly behind a write that waits at a fence (raw_uploads) covers the one in front of an export for a raw read.
    "not_before_a_raw_read": (T, "(!held && !drawn_behind(b, j, end, k))", "!drawn_behind(b, j, end, k)", "raw_ran_before_export"),
}

def main():
    work, seeds = Path(sys.argv[1]).resolve(), int(sys.argv[2]) if len(sys.argv) > 2 else 400
    only = sys.argv[3] if len(sys.argv) > 3 else None
    tree = work / "tree"
    if tree.exists(): shutil.rmtree(tree)
    tree.mkdir(parents=True)
    for d in ("src", "include", "tests"): shutil.copytree(ROOT / d, tree / d, symlinks=True)
    shutil.copy2(ROOT / "Makefile", tree)
    def one(case):
        r = subprocess.run([str(tree / "build/test_tm_writes"), "--case", case], capture_output=True, text=True)
        return [l for l in r.stdout.splitlines() if l.startswith(case + ":")][-1][len(case) + 2:]
    build = lambda: subprocess.run(["make", "-C", str(tree), "-j4", "build/test_tm_writes"], capture_output=True, text=True)
    def run():
        r = subprocess.run([str(tree / "build/test_tm_writes")] + (["1", str(seeds)] if seeds != 400 else []), capture_output=True, text=True)
        return r.returncode, [l for l in (r.stdout + r.stderr).splitlines() if l.startswith("FAIL")]
    b = build()
    if b.returncode: print("the copy does not build\n" + b.stderr[-2000:]); return 1
    code, fails = run()
    if code and fails: print(f"without a fault the test fails already: {fails[:3]}"); return 1
    bad = n = 0
    for name, file, old, new in M:
        if only and name != only: continue
        n += 1
        f = tree / file
        text = f.read_text()
        if text.count(old) != 1: print(f"{name}: its text is there {text.count(old)} times"); bad += 1; continue
        if name in COVERED:
            file2, old2, new2, case = COVERED[name]
            f2 = tree / file2
            text2 = f2.read_text()
            if text2.count(old2) != 1: print(f"{name}: the text of the step that covers it is there {text2.count(old2)} times"); bad += 1; continue
            f2.write_text(text2.replace(old2, new2))
            alone = one(case) if not build().returncode else "does not compile"
            f.write_text(text.replace(old, new))
            both = one(case) if not build().returncode else "does not compile"
            good = alone == "no fault" and both.startswith(("LOST", "OLDER"))
            print(f"{name}: " + (f"found: {case}, {both}" if good else f"NOT FOUND, {case}: with the step {alone}, without it {both}"), flush=True)
            bad += not good
            f.write_text(text); f2.write_text(text2)
            continue
        f.write_text(text.replace(old, new))
        b = build()
        if b.returncode: print(f"{name}: does not compile\n{b.stderr[-1500:]}"); bad += 1
        else:
            code, fails = run()
            print(f"{name}: " + (f"found: {fails[0]}" if code == 1 and fails else f"NOT FOUND, exit {code}"), flush=True)
            bad += not (code == 1 and fails)
        f.write_text(text)
    print(f"tm_writes_mutants: {n} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
