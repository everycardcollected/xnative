#!/usr/bin/env python3
"""Writes src/exec/exec.c and exec_metal.m with a wait of the GPU taken out, for test_tm_frames' own-row orders.
uploads: no ticket waits for uploads, neither the work nor the change of a row (own-row-early-upload).
edits: an upload on queue 2 does not wait for queue 0, where pages are edited (own-row-pages-before).
moves: a page edit does not wait for the uploads before it (own-row-pages-behind).
staged: a texture that gets storage or is made anew changes its staged rows too (staged-part-missing, staged-new-usage).
revive: a staged row changes as soon as no upload is queued, whatever older work is (staged-revive).
leaving: a released row is dropped without waiting for the ticket that changes it (released-row-taken).
change: work does not wait for the change of a row on queue 0 (released-behind-look).
released: a row takes no change from the moment it is released (released-behind-look).
conversions: as uploads, and the ticket that changes a row does not wait for the conversions on queue 2 either (released-behind-look).
rule: an early upload's ticket is left out although a row shows its texture. early-upload-running is right
  with it as long as the test calls execPromoteDsEarlyForTex as the game does, and must fail without the call (test_tm_frames_no_promote).
now, levels, whole: for slot-written-twice-same, a row that goes along with the slot's old one (xn_same_staged.h). It becomes ready for work put after
  this moment, not after the old row was staged; may begin behind the old one; may have other levels though the texture is not kept by level.
kept: a staged row does not hold the replaced view that it shows; coming: the staged row shows at once what the slot's row will show when its
  change has run (both old-levels-change).
dropped: a staged row whose texture still has no storage is let go of without a change; empty: a texture without storage and uploads is not late
  releasing: a row whose release still has to run is not late (all three empty-over-read).
usage: frames_mutant.py uploads|edits|moves|staged|revive|leaving|change|released|conversions|rule|now|levels|whole|kept|coming|dropped|empty|releasing OUT.c OUT.m"""
import sys

UP = [("exec.c", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"),
      ("exec.c", "  HwSync req = e->hw_committed;\n  hwsync_merge(&req, &e->pub_sync);\n  hwsync_merge(&req, &e->queue[MAINT].sync);\n  hwsync_set(&req, 0, e->edit_sync_ticket);",
       "  HwSync req = e->hw_committed;\n  hwsync_merge(&req, &e->pub_sync);\n  hwsync_set(&req, 0, e->edit_sync_ticket);\n  if (site == EXEC_ALL_SITE_STAGED) req.ev[2] = 0;"),
      ("exec_metal.m", "        if (k != d->curHw && d->hw[k] && d->hw[k]->signaled_ev > hq->need_ev[k])\n          hq->need_ev[k] = d->hw[k]->signaled_ev;\n      }\n      tj_note_gsync(d, 1u);",
       "        if (k != 2u && k != d->curHw && d->hw[k] && d->hw[k]->signaled_ev > hq->need_ev[k])\n          hq->need_ev[k] = d->hw[k]->signaled_ev;\n      }\n      tj_note_gsync(d, 1u);")]
ED = [("exec.c", "  *out = req;\n  ev->why = UP_FB_NONE;",
       "  if (tgt == 2u) req.ev[0] = 0;\n  *out = req;\n  ev->why = UP_FB_NONE;")]
MO = [("exec.c", "  hwsync_set(&req, 0, e->edit_sync_ticket);\n  e->req_edit = e->req_edit_sole = 0;   // an all-HW join",
       "  hwsync_set(&req, 0, e->edit_sync_ticket);\n  if (site == EXEC_ALL_SITE_MAP) req.ev[2] = 0;\n  e->req_edit = e->req_edit_sole = 0;   // an all-HW join"),
      ("exec.c", "  if (sp != stk) free(sp);\n  if (fb) return 0;\n  *out = req;", "  if (sp != stk) free(sp);\n  if (fb) return 0;\n  req.ev[2] = 0;\n  *out = req;")]
ST = [("exec_metal.m", "  if (m->parent == base_h && (!m->staged || p->mode == VIEW_PATCH_DEMAT)) return YES;", "  if (m->parent == base_h) return YES;")]
RE = [("exec_metal.m", "  if (draw) return draw > sp->staged_at && !queued_before(uo, u) && !queued_before(bo, b);\n  return !u && !b && sp->staged_at <= taken;",
       "  (void)taken;\n  return (!u && !b) || (draw > sp->staged_at && !queued_before(uo, u) && !queued_before(bo, b));")]
LE = [("exec_metal.m", "  const uint64_t used = row_changed_locked(rm);\n  const BOOL runs = used > execEnded(d->e);", "  const uint64_t used = 0;\n  const BOOL runs = NO;")]
CH = [("exec.c", "already-awaited values at zero cost.\n  hwsync_merge(&req, &e->pub_sync);", "already-awaited values at zero cost.")]
RD = [("exec_metal.m", "m.retiring == ROW_LEAVING", "m.retiring"), ("exec_metal.m", "rm->retiring == ROW_LEAVING", "rm->retiring")]
CO = UP + [("exec_metal.m", "        peer_sig[k] = (k != d->curHw && d->hw[k]) ? d->hw[k]->signaled_ev : 0ull;\n      xn_tex_upg_peer_need_batch(",
            "        peer_sig[k] = (k != d->curHw && k != 2u && d->hw[k]) ? d->hw[k]->signaled_ev : 0ull;\n      xn_tex_upg_peer_need_batch(")]
RU = [("exec.c", "else if (shown_by_row(ci)) {", "else if (0 && shown_by_row(ci)) {")]
NOW = [("exec_metal.m", "along ? thr->staged_at : t_exec_stage.at;", "t_exec_stage.at;")]
SAID = "  const uint32_t said = xnSameStaged(&a, &b, o->staged_read != ogr->read, o->staged_at, n ? n->staged_at : UINT64_MAX);\n"
def let(why): return [("exec_metal.m", SAID, SAID.replace("const uint32_t", "uint32_t") + f"  if (said == {why}) said = XN_SAME_GO;\n")]
KE = [("exec_metal.m", "    .retain0 = retain0 ? (void *)CFBridgingRetain(retain0) : NULL,\n    .retain1 = retain1 ?", "    .retain0 = retain0 && !follows ? (void *)CFBridgingRetain(retain0) : NULL,\n    .retain1 = retain1 && !follows ?")]
COM = [("exec_metal.m", "      retain0 = kept; retain1 = kept.parentTexture;\n", "      old_read = retain0.gpuResourceID._impl;\n")]
DR = [("exec_metal.m", "    if (!rvo) continue;\n", "    if (!rvo || !rvo->object || rvo->lazy || bo->lazy) continue;\n")]
EM = [("exec_metal.m", "  return o && __atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE);\n}\nint execRowLate(", "  return NO;\n}\nint execRowLate(")]
RG = [("exec_metal.m", "  if (__atomic_load_n(&m->stage_patch_ticket, __ATOMIC_RELAXED) > ended) return YES;", "  if (0) return YES;")]
text = {f: open("src/exec/" + f).read() for f in ("exec.c", "exec_metal.m")}
for f, old, new in {"uploads": UP, "edits": ED, "moves": MO, "staged": ST, "revive": RE, "leaving": LE, "change": CH, "released": RD, "conversions": CO, "rule": RU, "kept": KE, "coming": COM, "dropped": DR, "empty": EM, "releasing": RG, "now": NOW, "levels": let("XN_SAME_LEVELS"), "whole": let("XN_SAME_WHOLE")}[sys.argv[1]]:
    if text[f].count(old) != 1:
        sys.exit(f"frames_mutant: {old!r} is in {f} {text[f].count(old)} times")
    text[f] = text[f].replace(old, new)
open(sys.argv[2], "w").write(text["exec.c"])
open(sys.argv[3], "w").write(text["exec_metal.m"])
