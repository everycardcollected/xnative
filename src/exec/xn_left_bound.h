// xn_left_bound.h: textures that lack a part because its conversion was left out, and what draws and dispatches bind of them.
// Counted with XNATIVE_MEMGATE=1 only. Bound: a shader names the texture in a fixed slot. Whether it samples it there nobody here knows.
#ifndef XN_LEFT_BOUND_H
#define XN_LEFT_BOUND_H
#include <stdint.h>
#include <stdlib.h>
typedef struct XnLeftPart { uint64_t va, bytes; uint32_t level, slice; } XnLeftPart;
enum { XN_LEFT_NONE, XN_LEFT_SHOWN, XN_LEFT_HIDDEN };   // the binding shows a level that lacks something; it shows other levels only
typedef struct XnLeft {
  struct XnLeft *next;         // every texture that ever lacked a part; stays when the texture ends
  XnLeftPart *part;            // what it lacks now
  uint32_t n, cap;
  uint16_t levels;             // of `part`
  uint32_t handle, width, height, format, by_level;
  uint64_t va, bytes;          // of the texture, in guest memory
  uint64_t tickets[3], frames[3], first[3], last[3];   // [XN_LEFT_*]: tickets that bound it, 3D frames, the first and the last of them
  uint32_t shader[3], stage[3];                        // that bound it first
  uint16_t seen[3];            // the levels it lacked then
} XnLeft;
static inline void xnLeftLevels(XnLeft *l) {
  l->levels = 0;
  for (uint32_t i = 0; i < l->n; i++) l->levels |= (uint16_t)(1u << (l->part[i].level & 15));
}
static inline void xnLeftAdd(XnLeft *l, uint32_t level, uint32_t slice, uint64_t va, uint64_t bytes) {
  for (uint32_t i = 0; i < l->n; i++) if (l->part[i].va == va && l->part[i].bytes == bytes && l->part[i].level == level && l->part[i].slice == slice) return;
  if (l->n == l->cap && !(l->part = realloc(l->part, (l->cap = l->cap ? l->cap * 2 : 4) * sizeof *l->part))) abort();
  l->part[l->n++] = (XnLeftPart){va, bytes, level, slice};
  xnLeftLevels(l);
}
// Guest bytes [va, va + bytes) are converted into the level now. bytes == 0: something fills the whole level.
static inline void xnLeftFilled(XnLeft *l, uint32_t level, uint32_t slice, uint64_t va, uint64_t bytes) {
  for (uint32_t i = 0; i < l->n;) {
    const XnLeftPart *p = &l->part[i];
    if (p->level == level && (!bytes || (p->slice == slice && va < p->va + p->bytes && p->va < va + bytes))) l->part[i] = l->part[--l->n];
    else i++;
  }
  xnLeftLevels(l);
}
// The levels a binding of [base, base + n) reads when the rows show [from, to): a row with none of them shows the nearest one.
static inline uint16_t xnLeftShows(uint32_t base, uint32_t n, uint32_t from, uint32_t to) {
  if (from >= to || !n) return 0;   // the stand-in
  uint32_t a = base > from ? base : from, b = base + n < to ? base + n : to;
  if (a >= b) { a = base >= to ? to - 1 : from; b = a + 1; }
  return (uint16_t)((b >= 16 ? 0xffffu : (1u << b) - 1) & ~((1u << a) - 1));
}
static inline int xnLeftBound(XnLeft *l, uint16_t shows, uint64_t f3d, uint32_t shader, uint32_t stage) {
  if (!l->levels) return XN_LEFT_NONE;
  const int k = l->levels & shows ? XN_LEFT_SHOWN : XN_LEFT_HIDDEN;
  if (!l->tickets[k]++) { l->first[k] = f3d; l->shader[k] = shader; l->stage[k] = stage; }
  if (!l->frames[k] || l->last[k] != f3d) l->frames[k]++;
  l->last[k] = f3d;
  l->seen[k] |= k == XN_LEFT_SHOWN ? l->levels & shows : l->levels;
  return k;
}
#endif
