// Which lamp shadow maps LAMP_TURNS leaves out (src/exec/exec_lamp_turns.inc reads them out of the command stream). Encoding thread only; no GPU.
// Frames are counted by the presents the encoding thread itself works off, in the order of the game's queue: a lamp's copy and its draws then always
// have the same number, and two frames never share one. The game's own count (xnProf3dFrame) runs ahead of this thread and may change between a copy
// and its draws.
#pragma once
#include <stdint.h>
#include <string.h>
#ifndef XN_LT_MAPS
#define XN_LT_MAPS 4096u   // a power of two
#endif
enum { XN_LT_FACES = 16, XN_LT_KEEP = 8 };
typedef struct {
  uint32_t tex, slice;
  uint64_t frame, seen;                 // of its last copy; of its last use, as a map or as a stored map
  uint32_t src, src_slice, src_writes;  // the stored map of its last copy
  uint32_t writes;                      // changes to this map, for those that are copied from it
  uint32_t draws, last;                 // in this turn; in the last turn that was drawn
  uint8_t out, foul;                    // left out in this turn; cleared or drawn over since its copy
} XnLtMap;
typedef struct {
  XnLtMap m[XN_LT_MAPS], old[XN_LT_MAPS]; uint32_t used, mode; uint64_t now;
  uint64_t copies, big, out, draws_out, moved, turn, none, none_draws, cleaned, no_room;
} XnLt;

static inline XnLtMap *xnLtMap(XnLt *t, uint32_t tex, uint32_t slice, int make) {   // NULL: not known, or no room (then nothing of it is ever left out). Entries never move within a frame
  uint32_t i = (((tex * 0x9e3779b1u) ^ (slice * 0x85ebca6bu)) >> 20) & (XN_LT_MAPS - 1u);
  for (uint32_t n = 0; n < 64u; n++, i = (i + 1u) & (XN_LT_MAPS - 1u)) {
    XnLtMap *m = &t->m[i];
    if (m->tex == tex && m->slice == slice) { if (make) m->seen = t->now; return m; }
    if (!m->tex) {
      if (!make) return NULL;
      m->tex = tex; m->slice = slice; m->seen = t->now; t->used++;
      return m;
    }
  }
  if (make) t->no_room++;
  return NULL;
}
// A present: everything after it belongs to the next frame. Only here entries go away: those not used for some frames. A map whose stored map went away was itself not
// copied since, so it is not "still" (its last copy isn't one frame old) and gets drawn before anything is left out again.
static inline void xnLtFrame(XnLt *t, uint64_t frame) {
  if (frame == t->now) return;
  t->now = frame;
  if (t->used < XN_LT_MAPS / 2u) return;
  memcpy(t->old, t->m, sizeof t->m); memset(t->m, 0, sizeof t->m); t->used = 0u; t->cleaned++;
  for (uint32_t i = 0; i < XN_LT_MAPS; i++) {
    const XnLtMap *q = &t->old[i];
    if (!q->tex || q->seen + XN_LT_KEEP < frame || q->seen > frame) continue;
    XnLtMap *m = xnLtMap(t, q->tex, q->slice, 1);
    if (m) *m = *q;
  }
}
// A present that was thrown away shows nothing, but what follows belongs to the next frame all the same.
static inline void xnLtDropped(XnLt *t) { xnLtFrame(t, t->now + 1u); }
// The copy of n faces from a stored map. whole: one job copies whole square maps. 1: leave it out.
static inline int xnLtCopy(XnLt *t, uint32_t to, uint32_t ts, uint32_t from, uint32_t fs, uint32_t n, int whole, uint32_t min) {
  XnLtMap *m[XN_LT_FACES], *o[XN_LT_FACES]; uint32_t sum = 0u; int turn = 0, still = 1;
  if (!n || n > XN_LT_FACES) return 0;
  for (uint32_t i = 0; i < n; i++) {
    m[i] = xnLtMap(t, to, ts + i, 1); o[i] = xnLtMap(t, from, fs + i, 1);
  }
  for (uint32_t i = 0; i < n; i++) if (!m[i] || !o[i]) {   // no room: the copy runs, over whatever these maps held, so none of their draws may be left out
    for (uint32_t k = 0; k < n; k++) if (m[k]) { m[k]->writes++; m[k]->foul = 1u; }
    return 0;
  }
  for (uint32_t i = 0; i < n; i++) {
    XnLtMap *q = m[i];
    if (!q->out) q->last = q->draws;
    sum += q->last;
    if (q->out) turn = 1;
    if (q->frame + 1u != t->now || q->foul || q->src != from || q->src_slice != fs + i || q->src_writes != o[i]->writes) still = 0;
  }
  const int big = whole && sum >= min;
  int out = big && still && !turn;
  // Every second frame by the map's number, so that the big maps don't all fall into the same frame.
  if (out && ((t->now ^ (uint64_t)(to + ts / 6u)) & 1u)) out = 0;
  t->copies += n;
  if (big) { t->big++; if (!still) t->moved++; else if (!out) t->turn++; else { t->out++; t->draws_out += sum; } }
  for (uint32_t i = 0; i < n; i++) {
    XnLtMap *q = m[i];
    q->src = from; q->src_slice = fs + i; q->src_writes = o[i]->writes; q->frame = t->now; q->foul = 0u; q->draws = 0u; q->out = (uint8_t)out;
    if (!(out && t->mode == 1u)) q->writes++;
  }
  return out && t->mode == 1u;
}
// Cleared, or written by a copy. A map nobody was copied to or from isn't in the table and needs no note: it starts there with its first copy.
static inline void xnLtChanged(XnLt *t, uint32_t tex, uint32_t slice) {
  XnLtMap *m = t->used ? xnLtMap(t, tex, slice, 0) : NULL;
  if (m) { m->writes++; m->foul = 1u; }
}
// A pass into n layers of a depth image, without colour. 1: its draws are left out, because the copy of every layer was, in this frame.
static inline int xnLtPass(XnLt *t, uint32_t tex, uint32_t slice, uint32_t n, int load, uint32_t draws, int square, uint32_t min) {
  uint32_t copied = 0u, out = 0u; if (!n) n = 1u;
  for (uint32_t i = 0; i < n; i++) {
    const XnLtMap *q = xnLtMap(t, tex, slice + i, 0);
    if (q && load && q->frame == t->now && !q->foul) { copied++; out += q->out; }
  }
  if (out == n && t->mode == 1u) return 1;
  if (!copied && square && draws >= min) { t->none++; t->none_draws += draws; }
  for (uint32_t i = 0; i < n; i++) {
    XnLtMap *q = xnLtMap(t, tex, slice + i, 0);
    if (!q) continue;
    q->writes++; q->draws += draws;
    if (!load || n > 1u) q->foul = 1u;
  }
  return 0;
}
