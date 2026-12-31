#!/usr/bin/env python3
"""Plants faults in the life of a slot's own row (xn_ra_sibling_row), and looks whether src/core_rs/own_row_tests.rs finds each.
The look through the heaps: tests/unit/test_own_row_heaps.c.

  own_row_life_mutants.py <work folder> [name ...]        --check: only whether each text is still there
"""
import shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEAPS = "test_own_row_heaps"
M = [  # name, file, text, how often it is there, what it becomes, the test that has to fail
    ("own_number_forgotten", "ra.rs", "            key.own = self.own_seq;\n", 1, "", "own_row_is_nobody_elses"),
    ("own_number_repeats", "ra.rs", "self.own_seq = self.own_seq.checked_add(1).ok_or(RaError::RowTableExhausted)?;", 1, "self.own_seq = 1;", "own_row_is_nobody_elses"),
    ("own_given_out_as_shared", "ra.rs", "        key.own = 0;\n        if own {", 1, "        if own {", "own_row_is_nobody_elses"),
    ("old_generation_taken", "ra.rs", "            Some(e) if e.generation == expected_gen => match e.state {\n                RowState::Bound { is_uav: false, key, .. } => key,", 1,
     "            Some(e) if e.generation >= expected_gen => match e.state {\n                RowState::Bound { is_uav: false, key, .. } => key,", "own_row_number_waits_for_the_gpu"),
    ("used_again_too_early", "rows.rs", "            if matches!(self.entries[idx].state, RowState::Free) {", 1,
     "            if matches!(self.entries[idx].state, RowState::Free | RowState::Releasing { .. }) {", "own_row_random_orders"),
    ("unnamed_one_kept", "ra.rs", "if !has_live_census_sibling && key.own == 0 {", 1, "if !has_live_census_sibling && key.own != u32::MAX {", "own_row_alone_is_taken_back"),
    ("taken_too_early", "ra.rs", "cur_census.saturating_sub(eff_census) < p1_min_missed", 2, "cur_census.saturating_sub(eff_census) < p1_min_missed / 4", "own_row_that_no_heap_names_is_taken_back"),
    ("no_upper_limit", "rows.rs", "(self.own_count as usize) < usable.div_ceil(8) && ", 1, "", "own_rows_leave_room_for_shared_ones"),
    ("no_reserve", "rows.rs", "used + usable / 64 < usable", 1, "used < usable", "own_rows_leave_room_for_shared_ones"),
    ("ending_one_not_counted_off", "rows.rs", "self.own_count -= u32::from(own);", 1, "let _ = own;", "own_row_is_nobody_elses"),
    ("reclaim_a_look_early", "ra.rs", "census.saturating_sub(self.rows.row_effective_census_seq(row)) < min_missed", 1, "census.saturating_sub(self.rows.row_effective_census_seq(row)) + 1 < min_missed", "own_rows_go_only_when_nobody_names_them"),
    ("reclaim_too_few_frames", "ra.rs", "now.saturating_sub(self.rows.row_last_real_touch_frame(row)) < min_stale_frames", 1, "now.saturating_sub(self.rows.row_last_real_touch_frame(row)) < min_stale_frames / 8", "own_rows_named_again_start_anew"),
    ("frame_not_noted", "ffi.rs", "        (*ra).lf_current_frame.fetch_max(frame, Ordering::Release);\n", 1, "        let _ = frame;\n", "own_row_touched_lately_stays"),
    ("reclaim_shared_too", "ra.rs", "            if key.own == 0\n", 1, "            if key.own == u32::MAX\n", "own_rows_go_only_when_nobody_names_them"),
    ("reclaim_during_a_look", "ra.rs", "self.rows.active_desc_censuses() > 0", 5, "false", "own_rows_named_again_start_anew"),
    ("reclaim_down_to_nothing", "gfx_desc.c", "have - keep < GFX_OWN_ROWS_AT_ONCE ? have - keep : GFX_OWN_ROWS_AT_ONCE", 1, "GFX_OWN_ROWS_AT_ONCE", HEAPS),
    ("reclaim_all_at_once", "gfx_desc.c", "have - keep < GFX_OWN_ROWS_AT_ONCE ? have - keep : GFX_OWN_ROWS_AT_ONCE", 1, "have - keep", HEAPS),
    ("cpu_heaps_not_looked_at", "gfx_desc.c", "if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || h->bytes < 32u) continue;", 1,
     "if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || h->bytes < 32u || !(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;", HEAPS),
    ("last_slot_of_a_page_missed", "gfx_desc.c", "off + 32u <= off1", 2, "off + 32u < off1", HEAPS),
    ("last_slot_of_a_copied_page_missed", "gfx_desc.c", "off + 32u <= seg_len", 1, "off + 32u < seg_len", HEAPS),
]

def where(file):
    return ("src/core_rs/" if file.endswith(".rs") else "src/gfx/") + file

def main():
    args = sys.argv[1:]
    bad = 0
    for name, file, old, times, *_ in M:
        n = (ROOT / where(file)).read_text().count(old)
        if n != times:
            print(f"{name}: its text is there {n} times, not {times}"); bad += 1
    if bad or args == ["--check"]:
        print(f"own_row_life_mutants: {len(M)} faults, {bad} without their text")
        return bad != 0
    work, only = Path(args[0]), args[1:]
    for name, file, old, _, new, test in [("no_fault", "ra.rs", "", 1, "", None)] + M:
        if only and test and name not in only:
            continue
        w = work / name
        shutil.rmtree(w, ignore_errors=True)
        for d in ("src", "include", "tests"):
            shutil.copytree(ROOT / d, w / d)
        shutil.copy(ROOT / "Makefile", w)
        f = w / where(file)
        if test:
            f.write_text(f.read_text().replace(old, new))
        c = subprocess.run(["make", "-j4"] + [f"build/{t}" for t in (("test_xn_ra", HEAPS) if not test else (HEAPS,) if test == HEAPS else ("test_xn_ra",))], cwd=w, capture_output=True, text=True)
        if c.returncode:
            print(f"{name}: does not build\n{c.stderr[-1500:]}"); bad += 1; continue
        failed, bad_run = set(), False
        if test != HEAPS:
            r = subprocess.run([str(w / "build/test_xn_ra"), "own_row"], capture_output=True, text=True, timeout=600)
            failed |= {l.split()[1].split("::")[-1] for l in r.stdout.splitlines() if l.startswith("test ") and l.endswith("FAILED")}
            bad_run |= r.returncode != 0
        if test in (None, HEAPS):
            r = subprocess.run([str(w / "build" / HEAPS)], capture_output=True, text=True, timeout=600)
            if r.returncode == 1 and "WRONG" in r.stdout:
                failed.add(HEAPS)
            bad_run |= r.returncode != 0
        if not test:
            print(f"without a fault: {'all pass' if not bad_run else 'FAILS, nothing below would count: ' + ', '.join(sorted(failed))}", flush=True)
            if bad_run:
                return True
            continue
        ok = test in failed
        print(f"{name}: {'found' if ok else 'NOT FOUND'} by {test}; failed: {', '.join(sorted(failed)) or 'none'}", flush=True)
        bad += not ok
        shutil.rmtree(w, ignore_errors=True)
    print(f"own_row_life_mutants: {bad} not as wanted")
    return bad != 0

sys.exit(main())
