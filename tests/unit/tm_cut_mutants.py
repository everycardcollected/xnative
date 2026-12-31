#!/usr/bin/env python3
"""Plants faults in how execute() and the command list cut a list for the texture owner, and looks whether test_gfx_console finds each.

  tm_cut_mutants.py <work folder> <compiler command> <link command, with {obj} and {out}>
"""
import subprocess, sys
from pathlib import Path

GFX = Path(__file__).resolve().parents[2] / "src/gfx"
M = [  # name, file, text, what it becomes, what the failing check says
    ("not_marked", "gfx_queue.c", "    if (o->surface.tex == UINT32_MAX) continue;", "    if (o) continue;", "drawn, then copied over: "),
    ("not_brought_home", "gfx_queue.c", "else tm->home(tm->g, b->tm_over[m].id, XN_TM_COPY_OVER);", "(void)m;", "drawn, then copied over: "),
    ("nothing_behind_the_last_command", "gfx_queue.c", "if (tm && !refused && over < b->ntm_over) {", "if (0) {", "one level each: 0rb: "),
    ("marked_again_behind", "gfx_queue.c", "          if (DONE(k)) continue;\n", "", "drawn, then copied over: "),
    ("lists_in_one_run", "gfx_queue.c", "if (tm_copies_over(d->tm, blobs, i, run_end)) break;", "(void)tm_copies_over;", "drawn in the list before: "),
    ("write_back_late", "gfx_queue.c", "to = tm->copied_next(tm->g, b->tm_into, b->ntm_into, &b->s, from, to);", "(void)tm;", "list cut 1: "),
    ("wait_before_its_piece", "gfx_queue.c", "if (!more && k < b->nwaits && !refused) {", "if (k < b->nwaits && !refused) {", "the wait moved"),
    ("never_over", "gfx_cmdlist.c", "if (!tm || !r || !r->tm_id) return;\n  uint32_t seen", "if (tm || !r || !r->tm_id) return;\n  uint32_t seen", "drawn, then copied over: "),
    ("second_draw_forgotten", "gfx_cmdlist.c", "    l->written_seq.v[i] = l->seq;\n    l->written_uav.v[i] = uav;\n    return;", "    l->written_uav.v[i] = uav;\n    return;", "drawn again behind the copy: "),
    ("handed_over_level_again", "gfx_cmdlist.c", "l->written_told.v[i] == l->written_seq.v[i] ? memcmp(&w->area, &area, sizeof area) != 0 : !gfx_area_join(&w->area, area)", "!gfx_area_join(&w->area, area)", "one level each: "),
    ("all_levels_at_the_cut", "gfx_cmdlist.c", "? l->written.v[i] : (GfxWrote){.tex = UINT32_MAX}", "? (GfxWrote){.tex = l->written.v[i].tex} : (GfxWrote){.tex = UINT32_MAX}", "one level each: "),
    ("only_the_named_level", "gfx_queue.c", "for (uint32_t i = 0; maybe && i < n; i++) if (may[i].w.tex", "for (uint32_t i = 0; 0 && i < n; i++) if (may[i].w.tex", "behind a store: udb: "),
    ("always_the_whole_texture", "gfx_queue.c", "  if (!found) gfxMarkGpuWroteStamped(d, w, 1, stamp);", "  if (!found || maybe) gfxMarkGpuWroteStamped(d, &(GfxWrote){.tex = w->tex}, 1, stamp);", "behind a store: O|udb: "),
    ("no_shader_asked_for", "gfx_cmdlist.c", "  if (!atomic_load_explicit(&p->stores_image, memory_order_acquire)) return;\n  l->stored = l->ops.n + 1;", "  l->stored = l->ops.n + 1;", "behind a store: ucb: "),
    ("handed_over_marked_by_a_store", "gfx_cmdlist.c", "  l->stored = l->ops.n + 1;\n", "  l->stored = l->ops.n + 1;\n  for (uint32_t i = 0; i < l->written.n; i++) if (l->written_uav.v[i]) l->written_seq.v[i] = ++l->seq;\n", "behind a store: ubd: "),
    ("left_surface_counted", "gfx_cmdlist.c", "l->written_uav.v[i] = 2;", "l->written_uav.v[i] = 1;", "behind a store: O|udobd: counted "),
    ("named_again_counted", "gfx_cmdlist.c", "l->written_uav.v[i] == 1 && l->written_told.v[i] == l->written_seq.v[i]", "l->written_uav.v[i] == 1", "behind a store: O|ubud: counted "),
    ("other_levels_at_the_end", "gfx_queue.c", " && !handed_over(b, b->ntm_over, b->written[k].tex))", ")", "behind a store: O|udtUd: "),
    ("other_levels_at_the_next", "gfx_queue.c", " && !handed_over(b, first, o->surface.tex)", "", "behind a store: O|udtUdb: "),
    ("named_again_forgotten", "gfx_queue.c", "          if (DONE(k)) continue;\n", "          if (DONE(k) || handed_over(b, b->ntm_over, b->written[k].tex)) continue;\n", "behind a store: O|udtUdud: "),
    ("leaving_not_told", "gfx_cmdlist.c", "leftUav(r, y));", "((void)leftUav(r, y), GFX_UAV_UNKNOWN));", "behind a store: O|udb: "),
    ("barrier_not_in_the_list", "gfx_cmdlist.c", "        tmOver(l, r, 1);\n", "", "one level each: "),
    ("raw_not_cut", "gfx_queue.c", "return b->raw_ops[i] + 1;", "(void)i;", "written, then drawn: "),
    ("raw_not_taken", "gfx_queue.c", "    execConvertAsyncOnQueue(d->exec, q->index, up.at, up.n, NULL, NULL);\n    atomic_fetch_add_explicit(&g_raw_up_jobs", "    atomic_fetch_add_explicit(&g_raw_up_jobs", "written, then drawn: "),
    ("raw_next_list_forgotten", "gfx_queue.c", "while (++j < end) if (blobs[j] && blobs[j]->ndrawn) return 1;", "(void)j; (void)end;", "written, drawn by the next list: "),
    ("raw_store_behind_forgotten", "gfx_cmdlist.c", "if (l->drawn.v[i].uav == 1) l->drawn.v[i].op = l->ops.n;", "(void)0;", "written beside a store: O|uwd, "),
    ("raw_left_level_wins", "gfx_cmdlist.c", "inArea(l->drawn.v[i].what.area, area))) l->drawn.v[i].uav = 0;", "(inArea(l->drawn.v[i].what.area, area) && 0))) l->drawn.v[i].uav = 0;", "written beside a store: O|udwod, "),
    ("raw_unnamed_level_forgotten", "gfx_queue.c", "      if (levels) later[w.nlater++]", "      if (0 && levels) later[w.nlater++]", "written beside a store: uwd, "),
    ("raw_named_level_always_wins", "gfx_queue.c", "gfx_uav_behind(&may[i], b->uav_moves, b->nuav_moves, b->stored, k)", "may[i].said.levels", "written beside a store: U|uowd, "),
    ("raw_no_upload_for_a_store", "gfx_queue.c", "if (blobs[j]->nuav_moves && blobs[j]->stored > k + 1) return 1;", "", "written beside a store: U|uowd: "),
    ("raw_store_in_front_wins", "gfx_queue.c", "b->nuav_moves, b->stored, k)", "b->nuav_moves, UINT32_MAX, k)", "written beside a store: U|udw, "),
    ("taken_not_ended", "gfx_cmdlist.c", "      memoryGoes(l, gfxAs(q->Aliasing.pResourceBefore, K_RESOURCE), r);\n", "", "written beside a store: O|udawd, "),
    ("taken_unnamed_forgotten", "gfx_cmdlist.c", "  if (l->uav_moves.n) GFX_PUSH(l->uav_moves, m);\n", "", "written beside a store: udawd, "),
    ("taken_from_all", "gfx_cmdlist.c", ".hi = to ? to->va + to->bytes : 0,", ".hi = 0,", "written beside a store: O|udvwd, "),
    ("taken_for_good", "gfx_cmdlist.c", "if (w->uav == 2 && w->what.tex == m.to) w->uav = 1;", "if (0) w->uav = 1;", "written beside a store: 1udaswd, "),
    ("one_level_never_leaves", "gfx_cmdlist.c", "(one || inArea(", "(!one && inArea(", "written beside a store: 1udowd, "),
    ("old_levels_joined", "gfx_resource.c", "      gfx_uav_forget(&d->uav_levels, r->id);\n      if (d->tm && !wr) {", "      if (d->tm && !wr) {", "written beside a store: O|nuwd, way 1: "),
    ("old_levels_shared_linear", "gfx_resource.c", "          gfx_uav_forget(&d->uav_levels, r->id);\n          r->on_guest = 1;", "          r->on_guest = 1;", "written beside a store: O|nuwd, way 2: "),
    ("old_levels_added", "gfx_resource.c", "  r->has_id = 1;\n  gfx_uav_forget(&d->uav_levels, r->id);\n", "  r->has_id = 1;\n", "written beside a store: O|nuwd, way 0: "),
    ("refused_list_noted", "gfx_queue.c", "!ok[j] && blobs[j] && k < blobs[j]->nuav_moves; k++)", "0 && blobs[j] && k < blobs[j]->nuav_moves; k++)", "written beside a store: O!uwd, "),
    ("raw_always_taken", "gfx_queue.c", "|| (!held && !drawn_behind(blobs, j, end, b->raw_ops[i]))) continue;", ") continue;", "drawn, then written: "),
]

def main():
    work, cc, link = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
    work.mkdir(parents=True, exist_ok=True)
    bad = 0
    for name, file, old, new, says in M:
        text = (GFX / file).read_text()
        if text.count(old) != 1:
            print(f"{name}: its text is there {text.count(old)} times"); bad += 1; continue
        src, obj, out = work / f"{name}.c", work / f"{name}.o", work / name
        src.write_text(text.replace(old, new))
        # In front of the library, so the linker does not take the library's own copy of the file.
        c = subprocess.run(f"{cc} -c {src} -o {obj} && " + link.replace("{obj}", str(obj)).replace("{out}", str(out)), shell=True, capture_output=True, text=True)
        if c.returncode:
            print(f"{name}: does not compile\n{c.stderr[-1500:]}"); bad += 1; continue
        r = subprocess.run([str(out)], capture_output=True, text=True, timeout=300)
        found = r.returncode == 1 and any("FAIL" in l and says in l for l in (r.stdout + r.stderr).splitlines())
        print(f"{name}: {'found' if found else 'NOT FOUND, exit %d' % r.returncode}")
        bad += not found
    print(f"tm_cut_mutants: {len(M)} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
