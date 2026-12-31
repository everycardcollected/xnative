// xn_pub_tex.h: [PUB_TEX], XNATIVE_MEMGATE=1: one line for each wait for a texture upload before a descriptor may name it (wait_tex_upload in
// exec.c), printed at the end. new: the texture that goes into the slot; old: the one that the slot's row belongs to. All times in ms since the
// wait began. row_first, row_ended: when the ticket that changes the old row was known and when it had ended; -1: not before the wait was over.
// Waiting only until row_ended and then asking again could save at most ms - row_ended.
// old_row_shows: what older work finds in the slot when the wait begins: this (the new texture), another, nothing. old_first, old_to, new_first: the
// first level there now, after the old row's change, and in the new row; -1: none. work_since: work was handed over since the old row was staged, so it
// wants old_to; -1: not staged. new_row_changed: its last change against the old row's. views: levels from-to:first slice+slices. met: xnPubMet.
// work_meanwhile: work of other threads during the wait; without the wait it would find the new row as it starts.
#ifndef XN_PUB_TEX_H
#define XN_PUB_TEX_H
#include "exec_dev.h"
#include <stdio.h>

typedef struct { ExecHandle h; uint32_t w, h_, format, usage, pending; uint16_t filled; uint8_t levels, slices, by_level, lazy, held, from, to, was_from, was_to; uint64_t version, sh_ticket; } XnPubShape;
// What a row shows at this moment. staged, stage_ticket: it stands for the texture shows (from level shows_first on), until that ticket has ended. Else
// it shows its own texture: from first_was on until the ticket first_at has ended, then from first on. newest: the newest work that may read rows.
typedef struct { ExecHandle own, shows; uint8_t staged, shows_first, first, first_was; uint64_t stage_ticket, first_at, staged_at; } XnRowKnown;
static inline XnRowNow xnRowNow(const XnRowKnown *r, uint64_t ended, uint64_t newest) {
  if (r->staged || r->stage_ticket > ended)
    return (XnRowNow){.tex = r->shows, .first = r->shows ? r->shows_first : XN_LEVEL_NONE, .since = newest > r->staged_at};
  return (XnRowNow){.tex = r->own, .first = r->first_at > ended ? r->first_was : r->first, .since = -1};
}
typedef struct {
  uint64_t frame, ended_from, ended_to, ticket;        // ticket: of the upload at the start, UINT64_MAX: still queued
  float ms, given, row_first, row_ended;               // given: the upload was with the GPU
  uint8_t why, first_why, old, end, who;               // first_why: why the shared row was refused before a row of its own was tried; 0: none was tried
  XnRowNow now; ExecHandle new_tex; uint8_t to_first, new_first;   // ExecStageSaid
  XnRowPair pair, shared; uint8_t met;
  uint32_t meanwhile;                                  // work that may read rows, handed over by other threads during the wait: arrivals from the first to the last
  XnPubShape tex, was;
} XnPubTex;
enum { XN_PUB_TEX = 1024 };
typedef struct { uint32_t n, told; struct { uint32_t n, met; double ms, met_ms; } sum[3]; XnPubTex of[XN_PUB_TEX]; } XnPubList;   // sum: xnPubReason - 1
// Which of the three reasons that are about the old row: 1 it is staged and work was handed over since, 2 its change is with the GPU, 3 its change still waits.
static inline int xnPubReason(uint8_t why) { return why == EXEC_NS_OLD_STAGED ? 1 : why == EXEC_NS_OLD_PATCH ? 2 : why == EXEC_NS_OLD_CHANGES ? 3 : 0; }
// Could the new row go in without a wait? Both rows are views of the same texture, of the same slices and channels, and the new one begins at the same
// level or a finer one and ends no earlier. Reason 1: it could then change together with the old one; a texture that is not kept by level needs the same levels. Reason 3: it is in step, its last change is the old one's, so it shows
// the same picture now and will change with it; that is so only for textures kept by level, and the old row must not stand for another texture.
static inline int xnPubMet(const ExecStageSaid *s) {
  const int r = xnPubReason(s->why);
  // A row that is in step is not staged, so it may be in use: then the shared row will do, where otherwise one of the slot's own is
  // tried.
  const XnRowPair *p = r == 3 && s->shared.known ? &s->shared : &s->pair;
  if (!p->known || !s->new_tex || s->new_tex != s->old_tex || !p->channels || p->new_level > p->old_level || p->new_end < p->old_end || p->old_slice != p->new_slice || p->old_slices != p->new_slices) return 0;
  return r == 1 ? p->old_staged && (p->by_level || (p->new_level == p->old_level && p->new_end == p->old_end)) : r == 3 && p->by_level && !p->old_staged && p->step == XN_STEP_EQUAL;
}

// Only for a log line: other threads may change what is read.
static inline XnPubShape xnPubShape(ExecHandle h) {
  const ExecObject *o = h ? execObjectRaw(h) : NULL;
  if (o && o->view && o->parent) { h = o->parent; o = execObjectRaw(h); }
  if (!o || o->kind != EXEC_TEXTURE) return (XnPubShape){0};
  return (XnPubShape){.h = h, .w = o->width, .h_ = o->height, .format = o->format, .usage = __atomic_load_n(&o->usage, __ATOMIC_RELAXED), .pending = atomic_load_explicit(&o->pending_uploads, memory_order_relaxed),
                      .filled = o->filled, .levels = (uint8_t)o->levels, .slices = (uint8_t)(o->slices > 255 ? 255 : o->slices), .by_level = o->by_level, .lazy = o->lazy, .held = o->held,
                      .from = o->sh_from, .to = o->sh_to, .was_from = o->sh_was_from, .was_to = o->sh_was_to, .version = o->upload_version, .sh_ticket = o->sh_ticket};
}
static inline void xnPubShapePrint(const char *name, const XnPubShape *s, uint64_t ended) {
  if (!s->h) { fprintf(stderr, " | %s: none", name); return; }
  fprintf(stderr, " | %s: tex=%u %ux%u format=%u levels=%u slices=%u %s usage=%x uploads=%llu pending=%u", name, s->h, s->w, s->h_, s->format, s->levels, s->slices, s->by_level ? "by_level" : "whole", s->usage,
          (unsigned long long)s->version, s->pending);
  if (s->lazy) fprintf(stderr, " no_storage");
  if (s->by_level) fprintf(stderr, " held=%u filled=%x shows=%u-%u%s", s->held, s->filled, s->from, s->to, s->sh_ticket > ended ? s->was_from < s->was_to ? " changing" : " changing_with_storage" : "");
}
static inline void xnPubTexPrint(XnPubList *l, const char *why) {
  for (; l->told < l->n && l->told < XN_PUB_TEX; l->told++) {
    const XnPubTex *p = &l->of[l->told];
    fprintf(stderr, "[PUB_TEX] f3d=%llu ms=%.2f from=%u why=%u first_why=%u slot=%u end=%s upload=%s ahead=%llu given=%.2f ended_meanwhile=%llu row_first=%.2f row_ended=%.2f", (unsigned long long)p->frame, (double)p->ms, p->who, p->why,
            p->first_why, p->old, p->end == 0 ? "upload" : p->end == 1 ? "readers" : "stopped", p->ticket == UINT64_MAX ? "queued" : "gpu", p->ticket == UINT64_MAX ? 0ull : (unsigned long long)(p->ticket - p->ended_from), (double)p->given,
            (unsigned long long)(p->ended_to - p->ended_from), (double)p->row_first, (double)p->row_ended);
    fprintf(stderr, " old_row_shows=%s old_first=%d old_to=%d new_first=%d work_since=%d work_meanwhile=%u", !p->now.tex ? "nothing" : p->now.tex == p->new_tex ? "this" : "another",
            p->now.first == XN_LEVEL_NONE ? -1 : p->now.first, p->to_first == XN_LEVEL_NONE ? -1 : p->to_first, p->new_first == XN_LEVEL_NONE ? -1 : p->new_first, p->now.since, p->meanwhile);
    static const char *const step[] = {"never", "older", "equal", "newer"};
    const XnRowPair *q = &p->pair;
    if (q->known) fprintf(stderr, " new_row_changed=%s old_view=%u-%u:%u+%u new_view=%u-%u:%u+%u channels=%s shared_row_changed=%s met=%u", step[q->step & 3], q->old_level, q->old_end, q->old_slice, q->old_slices, q->new_level, q->new_end, q->new_slice, q->new_slices, q->channels ? "same" : "other", p->shared.known ? step[p->shared.step & 3] : "-", p->met);
    xnPubShapePrint("new", &p->tex, p->ended_from);
    xnPubShapePrint("old", &p->was, p->ended_from);
    fputc('\n', stderr);
  }
  static const char *const what[3] = {"old row staged, work since", "its change is with the GPU", "its change still waits"};
  for (int k = 0; l->n && k < 3; k++) fprintf(stderr, "[PUB_TEX] %s: reason %d, %s: waits=%u ms=%.1f, all conditions met: waits=%u ms=%.1f\n", why, k + 1, what[k], l->sum[k].n, l->sum[k].ms, l->sum[k].met, l->sum[k].met_ms);
  if (l->n) fprintf(stderr, "[PUB_TEX] %s: waits=%u, left out=%u\n", why, l->n, l->n > XN_PUB_TEX ? l->n - XN_PUB_TEX : 0u);
}
#endif
