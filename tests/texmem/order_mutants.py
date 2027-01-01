#!/usr/bin/env python3
"""Takes each fix that tests/texmem/order.rs guards out of a copy of the sources, one at a time, and requires that the
test for it fails. The test "queues" is all of queues.rs. Usage: order_mutants.py [work dir] [k/n: only every nth, from the kth]   (one rustc at a time)"""
import pathlib, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
CORE, SHARED = "src/core_rs/texmem/core.rs", "src/core_rs/texmem/shared.rs"
# (the test that must fail, file, text, replacement)
MUTANTS = [
    ("surface_next_door", CORE, "pg.own(parts & 15, lo, hi)", "pg.own(parts & 15, 0, GRANULE)"),
    ("surface_next_door", CORE, "by != Writer::Surface || at + a < hi && lo < at + b", "true"),
    ("surface_next_door", CORE, "if r.made[i].page == page && r.made[i].ver & !GONE >= guest[p] { r.made[i].ver += 1; }", ""),
    ("surface_next_door", CORE, "if r.made[i].page == page && r.made[i].ver & !GONE >= guest[p] { r.made[i].ver += 1; }", "r.made[i] = Made { page, ver: pg.ver[p] };"),
    ("surface_next_door", CORE, "bits(p) | if was >> p & 1 != 0 { own[p] } else { 0 }", "bits(p) | own[p]"),
    ("surface_next_door", CORE, "(lo / 256..hi.div_ceil(256))", "(lo / 256..hi / 256)"),
    ("left_out_and_made_up", CORE, "        r.row_begins(mips, self.frame3d);\n", ""),
    ("left_out_and_made_up", CORE, "r.row_ends(self.frame3d, RowEnd::Unnamed", "r.row_ends(0, RowEnd::Unnamed"),
    ("left_out_and_made_up", CORE, "again.is_none_or(|x| x == va) && ", ""),
    ("left_out_and_made_up", CORE, "if r.made[i] != AHEAD || !more { r.made[i] = if gone { NEVER } else { OLD }; }", ""),
    ("mip_without_pages_goes_too", CORE, "if ready & !later != 0 && out.len() == first {", "if false {"),
    ("mip_without_pages_goes_too", CORE, "if ready & !later != 0 && out.len() == first {", "if out.len() == first {"),
    ("removed_while_planned", SHARED, "let last = q.next;", "let last = 0;"),
    ("edit_against_release", SHARED, "self.host.convert(&p.ranges, why, user); self.core().handed(&p.ranges);",
     "self.core().handed(&p.ranges); self.host.convert(&p.ranges, why, user);"),
    ("command_before_submit", CORE, "r.busy += 1; r.holds += 1;", "r.busy += 1; r.holds += 1; r.busy -= 1;"),
    ("scan_during_hold", CORE, "| r.named_mips | r.hold_mips;", "| r.named_mips;"),
    ("scan_during_hold", CORE, " || r.holds != 0);", ");"),
    ("command_before_submit", CORE, "    pub fn let_go(&mut self, id: u32, mips: u16) {\n        self.name(id, mips);",
     "    pub fn let_go(&mut self, id: u32, _: u16) {"),
    ("mip_of_queued_work", CORE, "if unnamed_too { r.in_queue(*done) } else { 0 }", "0"),
    ("mip_of_queued_work", CORE, "if self.old_at > executed { self.old_want }", "if true { self.old_want }"),
    ("mips_go_back", CORE, "r.idle.iter().filter(|x| x.1 <= executed)", "r.idle.iter()"),
    ("mips_go_back", CORE, "|| mips & keep != 0 ||", "||"),
    ("used_between_two_scans", CORE, "if r.missed < MISSES_TO_RELEASE { r.gone_at = queued; }", "if r.missed == 0 { r.gone_at = queued; }"),
    ("used_between_two_scans", CORE, "r.add_idle(r.old_want, queued);", "r.add_idle(r.old_want, r.old_at);"),
    ("mips_go_back", CORE, "r.not_idle(want);\n                r.old_want = r.want & !want;\n                r.old_at = queued;\n                r.want = want;\n                if !r.idle.is_empty() && !r.whole &&", "r.not_idle(want);\n                r.old_want = r.want & !want;\n                r.old_at = queued;\n                r.want = want;\n                if !r.idle.is_empty() &&"),
    ("mips_go_back", CORE, " || r.lost & want != 0 {", " {"),
    ("mips_go_back", CORE, " || last == (Made { page, ver: now.ver | GONE })", ""),
    ("mips_go_back", CORE, "r.made[i] = if r.made[i].page == NO_PAGE { NEVER } else { Made { ver: r.made[i].ver | GONE, ..r.made[i] } };", ""),
    ("export_before_other_conversion", CORE, "                plan.exports.push(", "                pg.owned &= !(1 << p);\n                plan.exports.push("),
    ("export_before_other_conversion", CORE, "is_some_and(|r| r.owned_left) { Self::touch_rec(recs", "is_some_and(|_| false) { Self::touch_rec(recs"),
    ("surface_before_texture", CORE, "        let pg = &mut pages[page as usize];\n        pg.gpu_at",
     "        let pg = &mut pages[page as usize];\n        if pg.users.is_empty() { return; }\n        pg.gpu_at"),
    ("write_behind_edit", SHARED, ".chain(c.pages_to_come(g * GRANULE))", ""),
    ("write_behind_edit", CORE, "r.made[i] = if passing { OLD } else if leave", "r.made[i] = if leave"),
    ("write_behind_edit", CORE, "let number = self.edit_applied(va / GRANULE + i as u64, to);", "let number = 0;"),
    ("write_to_page_to_come", CORE, "                    Self::touch_rec(&mut self.recs, &mut self.dirty, slot);\n                    continue;", "                    continue;"),
    ("write_to_page_to_come", CORE, "if *m == AHEAD { *m = OLD; }", ""),
    ("write_to_page_to_come", CORE, "if !had && last != AHEAD { r.made", "if !had { r.made"),
    ("write_before_unmap", CORE, "if unmap.is_some_and(|x| x.2) { continue; }", ""),
    ("work_overtakes_unmap", CORE, "if unmap.is_some_and(|x| x.2) { continue; }", "if unmap.is_some() { continue; }"),
    ("queues", CORE, "if unmap.is_some_and(|x| x.2) { continue; }", "if unmap.is_some() { continue; }"),
    ("work_overtakes_unmap", CORE, "Some(x) if x.hi == lo && !cut =>", "Some(x) if x.hi == lo =>"),
    ("work_overtakes_unmap", CORE, " && !(p == 0 && cut_at(&self.edits, r.shape.va / GRANULE + u64::from(g)))", ""),
    ("work_overtakes_unmap", CORE, "unmap_queued(edits, g) || unmap_queued(edits, g.wrapping_sub(1))", "unmap_queued(edits, g)"),
    ("write_to_page_to_come", CORE, "p.gpu_at > self.done)) { *m = AHEAD; }", "p.gpu_at > self.done)) { *m = NEVER; }"),
    ("write_to_page_to_come", CORE, "if at == 0 || self.edits_to.is_empty() { return; }", "return;"),
    ("write_behind_two_edits", CORE, "if r.made[i] != AHEAD || !more {", "{"),
    ("write_behind_two_edits", CORE, "plan.edit.is_none() || page != NO_PAGE", "plan.edit.is_none()"),
    ("edit_ahead_of_write", CORE, "pg.gpu_at > executed)", "false && pg.gpu_at > executed)"),
    ("half_a_part_exported", CORE, "Export { va, bytes: PART,", "Export { va: r.shape.va + lo, bytes: hi - lo,"),
    ("submit_has_no_budget", SHARED, "if why == SUBMIT { u64::MAX } else { max_bytes }", "max_bytes"),
    ("release_waits_for_nobody", SHARED, "        let _turn = self.turn.take();\n        let mut free",
     "        self.settle();\n        let _turn = self.turn.take();\n        let mut free"),
    ("edit_against_release", CORE, "&& r.busy == 0 && r.gone_at", "&& r.gone_at"),
    ("refused_one_does_not_block", SHARED, "return free.len() as u32;", "return u32::from(!self.core().holds(free[0].id));"),
    ("queue_stays_short", CORE, "if self.dirty.len() > 2 *", "if false && self.dirty.len() > 2 *"),
    ("large_texture_with_holes", CORE, "            if !had && last != AHEAD { r.made[i] = NEVER; }",
     "            if !had && !plan.ranges[first_range..].iter().any(|x| x.lo > x.hi + i as u64) { r.made[i] = NEVER; }"),
    ("older_mip_goes_first", CORE, "if mips != 0 { self.idle.push((mips, at)); }", "if mips != 0 { self.idle.push((mips, at)); for x in &mut self.idle { x.1 = at; } }"),
    ("unmapped_twice", CORE, "|l| l.iter().any(|x| x.0 != NO_PAGE)", "|_| true"),
    ("unmapped_twice", CORE, "if from == to && to != NO_PAGE {", "if from == to {"),
    ("store_known_at_the_end", CORE, "for o in &self.open { self.uncovered(o, false, out); } }", "}"),
    ("store_known_at_the_end", CORE, "|| o.covered.contains(&key) ||", "||"),
    ("store_known_at_the_end", CORE, "(o.covered.contains(&(*tag, r.id, i as u32)) || o.moved", "(true || o.moved"),
    ("store_known_at_the_end", CORE, "r.made[i].ver = ver;", "let _ = (&r, ver);"),
    ("store_known_at_the_end", CORE, "if done && by.is_none() { continue; }", ""),
    ("store_known_at_the_end", CORE, "filter(|p| done && parts", "filter(|p| parts"),
    ("store_known_at_the_end", CORE, "        if out.len() > cap { return None; }\n", ""),
    ("write_before_the_report", CORE, "if r.made[i] == (Made { page, ver: self.pages[page as usize].ver[p] }) && !o.unsure", "if !o.unsure"),
    ("stores_around_an_edit", CORE, "|| o.moved.contains(&(r.id, g))", ""),
    ("stores_around_an_edit", CORE, "for page in self.pages_behind(g, o.edits, page_at(g * GRANULE)) {", "for page in [page_at(g * GRANULE)] {"),
    ("stores_around_an_edit", CORE, "if !self.pages_behind(r.shape.va / GRANULE + u64::from(g), o.edits, r.maps[g as usize]).contains(&page) { continue; }", ""),
    ("edit_overtaken", CORE, "x.0 != page && x.2 && x.1", "x.0 != page && x.1"),
    ("edit_overtaken", CORE, "if in_order { out.clear(); }", "out.clear();"),
    ("edit_overtaken", CORE, "if in_order && number > edits { break; }", "if number > edits { break; }"),
    ("edit_overtaken", CORE, "if l[n].2 { l[n].1 } else { 0 }", "l[n].1"),
    ("edit_overtaken", CORE, "&& !o.unsure.contains(&(r.id, g)) &&", "&&"),
    ("store_known_at_the_end", CORE, "caught_up(&mut self, list: &[Behind]) { self.cover(list); }", "caught_up(&mut self, _: &[Behind]) {}"),
    ("converted_at_the_last_edit", CORE, "if plan.edit.is_none() { u64::MAX } else {", "if plan.edit.is_none() { 0 } else {"),
    ("converted_at_the_last_edit", CORE, "r.edits_before(r.shape.part_mips[i] & want)", "0"),
    ("converted_at_the_last_edit", CORE, "r.edits_before(r.shape.part_mips[i] & want)", "u64::MAX"),
    ("converted_at_the_last_edit", CORE, "if mips & !known != 0 { return 0; }", ""),
    ("edit_overtaken", CORE, "if !pages.contains(&hit) { pages.push(hit); }", ""),
    ("edit_overtaken", CORE, "let hit = (p, parts_in(g, va, bytes));", "let hit = (p, 15);"),
    ("store_known_at_the_end", CORE, "|| unnamed_too && r.gone_at > self.done)", ")"),
    ("store_known_at_the_end", CORE, "|| unnamed_too && r.gone_at > self.done)", "|| unnamed_too)"),
    ("queues", CORE, "let want = r.want | if unnamed_too { r.in_queue(self.done) } else { 0 };", "let want = r.want;"),
    ("queues", CORE, "|| unnamed_too && r.gone_at > self.done)", ")"),
    ("queues", CORE, "if !pages.contains(&hit) { pages.push(hit); }", ""),
    ("queues", CORE, "x.0 != page && x.2 && x.1", "x.0 != page && x.1"),
    ("queues", CORE, "for o in &self.open { self.uncovered(o, false, out); } }", "}"),
    ("page_number_too_high", CORE, "        check_page(p);\n", ""),
    ("page_number_too_high", CORE, "assert!(p < PAGES_MAX,", "assert!(p < PAGES_MAX - 1,"),
    ("page_number_too_high", CORE, "filter(|p| *p < PAGES_MAX)", "filter(|p| *p != NO_PAGE)"),
    ("page_number_too_high", CORE, "                    check_page(to);\n", ""),
    ("new_bytes_over_an_ended_surface", CORE, "_ => pg.disown(parts),", "_ => {}"),
    ("reported_again_after_a_newer_write", CORE, "Writer::Again => {}", "Writer::Again => pg.owned |= parts & 15,"),
    ("reported_again_after_a_newer_write", CORE, "Writer::Again => {}", "Writer::Again => pg.disown(parts),"),
    ("cpu_over_a_part_left_out", CORE, "pg.armed >> p & 1 == 0 && !passing", "pg.armed >> p & 1 == 0 && !passing && !leave"),
    ("behind_for_frames", CORE, "self.lefts_ended.drain(..n).collect()", "{ let l = self.lefts_ended.drain(..n).collect(); self.lefts_ended.clear(); l }"),
    ("behind_for_frames", CORE, "r.live() && r.left_at != 0 && self.frame - r.left_at > 1)\n            .map(", "r.live())\n            .map("),
    ("edit_brings_a_page_of_a_surface", CORE, "if leave && had && last.page == page && !last.gone() && last.ver >= pg.guest[p] { continue; }", "if leave { continue; }"),
    ("reported_again_after_a_newer_write", CORE, "if leave && had && last.page == page && !last.gone() && last.ver >= pg.guest[p] { continue; }", ""),
    ("behind_for_frames", CORE, "if n > 1 && n < frame {", "if n < frame {"),
    ("behind_for_frames", CORE, "} else if r.left_at == 0 { r.left_at = *frame; }", "} else { r.left_at = *frame; }"),
    ("behind_for_frames", CORE, "                r.left_ends(self.frame, RowEnd::Unnamed, &mut self.stats, &mut self.lefts_ended);\n", ""),
    ("behind_for_frames", CORE, "RowEnd::Unnamed, &mut self.stats, &mut self.lefts_ended", "RowEnd::Filled, &mut self.stats, &mut self.lefts_ended"),
    ("late_report_after_home", CORE, " && last.ver >= pg.guest[p] { continue; }", " { continue; }"),
    ("late_report_after_home", CORE, "if !matches!(by, Writer::Surface | Writer::Again) { pg.guest[p] = *v; }", "pg.guest[p] = *v;"),
    ("reported_again_after_a_newer_write", CORE, "if !matches!(by, Writer::Surface | Writer::Again)", "if by != Writer::Surface"),
    ("late_report_after_home", CORE, " && r.made[i].ver & !GONE >= guest[p] {", " {"),
    ("surfaces_for_standing_descriptors", CORE, "else if leave { Made { page, ver: now.ver - 1 } }", "else if leave { now }"),
    ("late_report_after_home", CORE, "                r.owned_left = true;\n", ""),
    ("claim_after_page_change", CORE, "u64::from(r.edits[i / PARTS]) << 40", "u64::from(page) << 40"),
]

def main():
    work = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else tempfile.mkdtemp(prefix="texmem_mutants_", dir=ROOT / "tests"))
    for d in ("src/core_rs/texmem", "tests/texmem"):
        shutil.copytree(ROOT / d, work / d, dirs_exist_ok=True)
    missed = 0
    k, n = map(int, (sys.argv[2] if len(sys.argv) > 2 else "0/1").split("/"))
    for test, file, a, b in MUTANTS[k::n]:
        text = (ROOT / file).read_text()
        assert text.count(a) == 1, f"{test}: the text to change is there {text.count(a)} times: {a}"
        (work / file).write_text(text.replace(a, b))
        name = "queues" if test == "queues" else "order"
        exe = work / name
        subprocess.run(["rustc", "+1.100.0", "--edition", "2024", "-A", "warnings", "-O", f"tests/texmem/{name}.rs", "-o", exe], cwd=work, check=True)
        out = subprocess.run([exe], capture_output=True, text=True, timeout=120).stdout
        hit = [l for l in out.splitlines() if l.startswith("FAIL")]
        ok = bool(hit) if test == "queues" else any(l.split()[1].rstrip(":") == test for l in hit)
        missed += not ok
        print(("caught " if ok else "MISSED ") + test + ("  " + hit[0][7:] if hit else ""), flush=True)
        (work / file).write_text(text)
    sys.exit(missed != 0)

main()
