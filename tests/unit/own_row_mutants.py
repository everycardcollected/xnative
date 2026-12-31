#!/usr/bin/env python3
"""Plants faults in how gfx_desc.c handles a slot's own view row, and looks whether test_own_row finds each in the case made for it.

  own_row_mutants.py <work folder> <compiler command> <link command, with {obj} and {out}>
"""
import hashlib, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src/gfx/gfx_desc.c"
VIEWS = "if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) "
M = [  # name, text, what it becomes, a case that has to fail (the one that is there for it)
    # A copy takes the own row along: one for each way a descriptor is copied.
    ("copy_one", VIEWS + "sharedWords(d, w, 1u);\n", "", "cpu-heap"),
    ("copy_run", VIEWS + "sharedWords(d, buf, chunk);\n", "", "slot-to-slot"),
    ("copy_gather", VIEWS + "sharedWords(d, buf, count);\n", "", "slot-to-slot"),
    ("copy_ranges_cross", "      if (read_ok && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) sharedWords(d, snap, (uint32_t)a);\n", "", "ranges-cross"),
    ("copy_short_way", "        sharedWords(d, words, 1u);\n", "", "slot-to-slot"),
    ("copy_short_way_to_the_cpu", "(visible || d->tm || d->own_rows) && imageTagged(words)", "(visible || d->tm) && imageTagged(words)", "cpu-heap"),
    # The game writes the texture again into the slot that has its own row.
    ("never_back_to_the_shared_row", "  if (!execTexUploadNeedsWait(d->exec, upload) && !execRowChanging(d->exec, old[4], old[5])) return 0;\n", "", "run"),
    ("own_row_not_kept", "  if (d->own_rows && keepOwn(d, upload, va, w)) return 1;\n", "  (void)keepOwn;\n", "over-itself"),
    ("back_while_the_change_runs", " && !execRowChanging(d->exec, old[4], old[5])) return 0;", ") return 0;", "over-itself"),
    # The slot held the empty view.
    ("empty_not_seen", "  if (!old[4]) return 1;\n", "  if (!old[4]) return 0;\n", "empty"),
    ("made_there_over_empty", "    if (upload && !placeWords(d, upload, h->va + (uint64_t)idx * h->stride, w)) {",
     "    uint32_t held[8] = {0};\n    if (upload && gfxGuestRead(d, h->va + (uint64_t)idx * h->stride, held, sizeof held) && !(held[0] == XN_DESC_IMAGE_W0 && !held[4]) && !placeWords(d, upload, h->va + (uint64_t)idx * h->stride, w)) {", "empty"),
    ("made_there_at_once", "    if (upload && !placeWords(d, upload, h->va + (uint64_t)idx * h->stride, w)) {", "    if (upload && 0) {", "made-there"),
    # The row itself.
    ("staged_over_nothing", "row, gen, old_row, old_gen, 0)) break;", "row, gen, 0, 0, 0)) break;", "one"),
    ("not_staged", "    if (execStageViewRowForUpload(d->exec, upload, row, gen, old_row, old_gen, 0)) break;\n", "    (void)old_gen; break;\n", "one"),
    ("left_over_after_a_refusal", "    dropRow(d, row, gen);\n    // A new row", "    // A new row", "refused"),
    ("race_waits", "EXEC_NS_NEW_PATCH || k == 3) {", "EXEC_NS_NEW_PATCH || k == 0) {", "busy-race"),
    ("race_for_ever", "EXEC_NS_NEW_PATCH || k == 3) {", "EXEC_NS_NEW_PATCH || k == 9) {", "busy-race-lost"),
    ("race_not_late", " && why != EXEC_NS_NEW_PATCH)) return 0;", ")) return 0;", "busy-race-late"),
    # A row was taken back, and the game writes the bytes of its slot again.
    ("taken_back_shows_nothing", "    else if (takenBack(d, w, &row, &gen)) { nameRow(w, row, gen); g_own.back_by_copy++; }\n", "", "taken-back"),
    ("slot_not_put_right", "  if (ngone) putBack(d, gone, ngone);\n", "  (void)putBack;\n", "taken-back"),
    ("put_right_during_an_upload", "    if (!tex || execTexUploadNeedsWait(d->exec, tex) || execRowChanging(d->exec, row, gen)) break;\n", "    (void)tex;\n", "taken-back"),
    ("early_upload_forgotten", "    if (seen) { execPromoteDsEarlyForTex(d->exec, tex); (void)rowShown(d, row); }", "    if (seen) (void)rowShown(d, row);", "taken-back"),
    ("owner_not_told", "  if (d->tm) d->tm->row(d->tm->g, *row, *gen, r->tm_id);\n", "", "one"),
    # A view that goes in a little later (lateAdd).
    ("late_never", "      if (lateAdd(d, h->va + (uint64_t)idx * h->stride, w, shown)) { wrote = 1; goto out; }\n", "      (void)lateAdd; (void)shown;\n", "late"),
    ("late_always", "  if (!__atomic_load_n(&g_xn_late_view, __ATOMIC_RELAXED) || ", "  if (", "late-off"),
    ("late_another_texture", "  if (!m->ro_tex || o->ro_tex != m->ro_tex) { g_late.no[0]++; return 0; }\n", "", "late-not"),
    ("late_another_look", " || ((old[3] ^ w[3]) & ~levels)) {", " || (0 & ~levels)) {", "late-look"),
    ("late_one_too_many", "  if (n == GFX_LATE_MAX) { g_late.no[3]++; return 0; }\n", "  if (n == GFX_LATE_MAX) { g_late.no[3]++; return 1; }\n", "late-full"),
    ("late_resource_not_kept", "  GfxObj *keeps = d->row_res[old[4]] ? &d->row_res[old[4]]->o : NULL;\n", "  GfxObj *keeps = &d->o;\n", "late-kept"),
    ("late_row_counts_as_shown", "  d->row_meta[w[4]].shown = shown;\n  xn_ra", "  (void)shown;\n  xn_ra", "late"),
    ("late_row_counts_as_shown_again", "{ d->row_meta[w[4]].shown = shown; continue; }", "{ (void)shown; continue; }", "late-refused"),
    ("late_write_does_not_end_it", "    if (d->late_va[i] - va < bytes) { g_late.over++; lateEnd(d, i); }\n", "    (void)va, (void)bytes;\n", "late-again"),
    ("late_view_does_not_end_it", "    lateOver(d, h->va + (uint64_t)idx * h->stride, h->stride);\n    const uint64_t shown", "    const uint64_t shown", "late-again"),
    ("late_over_one", "lateWords(d, sva, w, 1u); lateOver(d, dva, stride);", "lateWords(d, sva, w, 1u);", "late-again"),
    ("late_over_run", " lateOver(d, dva + (uint64_t)off * stride, cbytes);", "", "late-again"),
    ("late_over_gather", "  lateOver(d, dva, (uint64_t)count * stride);\n", "", "late-again"),
    ("late_over_ranges", "          lateOver(d, dh->va + (uint64_t)at * stride, (uint64_t)n * stride);\n", "", "late-again"),
    ("late_over_short_way", " lateOver(d, dst.ptr, sizeof words);", "", "late-again"),
    ("late_out_of_one", "lateWords(d, sva, w, 1u); lateOver(d, dva, stride);", "lateOver(d, dva, stride);", "late-copied"),
    ("late_out_of_run", "lateWords(d, sva + (uint64_t)off * stride, buf, chunk); ", "", "late-copied"),
    ("late_out_of_gather", VIEWS + "lateWords(d, sh->va + (uint64_t)sat * stride, buf + (size_t)k * wstride, run);\n", "", "late-copied"),
    ("late_out_of_ranges", " else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) lateWords(d, sh->va + (uint64_t)at * stride, snap + pos * wstride, n);\n", "\n", "late-copied"),
    ("late_out_of_short_way", "lateWords(d, src.ptr, words, 1u); ", "", "late-copied"),
    ("late_short_way_reads_once", " || d->late_moves != moves, 0)) {", " || (0 && moves), 0)) {", "late-read-before"),
    ("late_heap_ends", "  if (atomic_load_explicit(&d->late_n, memory_order_acquire)) { gfxLock(d); gfxLateOverLocked(d, h->va, h->bytes); gfxUnlock(d); }\n", "", "late-gone"),
    ("late_upload_over_not_seen", "    if (execTexUploadNeedsWait(d->exec, upload) && !execRowSettled(", "    if (!execRowSettled(", "late-upload-over"),
    ("late_put_in_unstaged", "    if (!placeWords(d, upload, va, w)) {", "    if (0) {", "late"),
    ("late_out_of_date", " && l->stale++ < 3u) continue;", " && l->stale++ > 3u) continue;", "late-stale"),
    ("late_not_looked_at_any_more", " && l->stale++ < 3u) continue;", ") continue;", "late-stale-on"),
    ("late_swap_whatever_is_there", "    done = __atomic_compare_exchange_n((unsigned __int128 *)(void *)(p + 16 * half), &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);\n",
     "    memcpy(p + 16 * half, &new, sizeof new); (void)old;\n", "late-race"),
]

def main():
    work, cc, link = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
    only = sys.argv[4:]
    work.mkdir(parents=True, exist_ok=True)
    text = SRC.read_text()
    def build(name, body):                             # the program, or None, and the object's checksum or the compiler's words
        d = work / name; d.mkdir(exist_ok=True)
        src, obj, out = d / "fault.c", d / "fault.o", d / "test"
        out.unlink(missing_ok=True); obj.unlink(missing_ok=True)
        src.write_text(body)
        # One path for all, so that equal objects have equal checksums. In front of the library, so the linker does not take the library's own copy of the file.
        c = subprocess.run(f"{cc} -ffile-prefix-map={d}={work} -c {src} -o {obj} && " + link.replace("{obj}", str(obj)).replace("{out}", str(out)), shell=True, capture_output=True, text=True)
        return (None, c.stderr[-1500:]) if c.returncode else (out, hashlib.sha256(obj.read_bytes()).hexdigest())
    def run(out, *case):                               # exit code, the cases that went wrong
        try:
            r = subprocess.run([str(out), *case], capture_output=True, text=True, timeout=300)
        except subprocess.TimeoutExpired:
            return "timeout", []
        wrong = []
        for l in r.stdout.splitlines():
            if l.endswith(": WRONG") and l.split(",")[0] not in wrong: wrong.append(l.split(",")[0])
        return r.returncode, wrong
    def fault(m):                                      # what it says, whether it is as wanted, the checksum
        name, old, new, case = m
        if text.count(old) != 1: return f"its text is there {text.count(old)} times", False, None
        out, s = build(name, text.replace(old, new))
        if not out: return f"does not compile\n{s}", False, None
        rc, wrong = run(out, case)                      # its own case first; all of them only if that one says nothing
        if rc == 1 and case in wrong: return f"found, exit 1, wrong: {case}", True, s
        rc2, wrong2 = run(out)
        return f"NOT FOUND in {case}, exit {rc}, of all cases {rc2}, wrong: {' '.join(wrong2) or 'none'}", False, s
    # The same way without a fault: it has to be right, or what follows says nothing.
    out, s = build("no_fault", text)
    if not out: print(f"no_fault: does not compile\n{s}"); return 1
    faults = [m for m in M if not only or m[0] in only]
    singly = [c for c in dict.fromkeys(m[3] for m in faults) if run(out, c) != (0, [])]   # each case alone, as the faults run it
    rc, wrong = run(out)
    print(f"no_fault: exit {rc}{', wrong: ' + ' '.join(wrong) if wrong else ''}{', wrong alone: ' + ' '.join(singly) if singly else ''}", flush=True)
    if rc != 0 or singly: return 1
    sums, bad = {s: "no_fault"}, 0
    with ThreadPoolExecutor(4) as pool:
        for m, (says, ok, s) in zip(faults, pool.map(fault, faults)):
            if s in sums: says, ok = f"the same object as {sums[s]}", False
            elif s: sums[s] = m[0]
            print(f"{m[0]}: {says}", flush=True)
            bad += not ok
    print(f"own_row_mutants: {len(faults)} faults, {bad} not as wanted")
    return bad != 0

sys.exit(main())
