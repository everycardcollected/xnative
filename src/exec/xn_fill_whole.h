// xn_fill_whole.h: which levels of a new texture does its own conversion call fill completely, so that zeroing them first is not needed?
// xnFillLevel answers it, for the counter in [AHEAD_F] (XNATIVE_MEMGATE=1) and for XN_TEXMEM_SKIP_ZERO, which leaves the zero fill out. A level counts as filled only if that is certain from the jobs that were encoded.
// Everything in doubt is "the zero fill stays", with the first reason found.
//
// Sizes are the Metal texture's own, the ones levels_zero writes: a level that ends inside a block counts that block, and one smaller than
// a block is one block. Each level is looked at by itself, also those that share a tile or a tail in guest memory.
// A job without `whole` (param[5] & 1) first reads what is there, and keeps the parts of its rectangle that its bytes do not reach.
#ifndef XN_FILL_WHOLE_H
#define XN_FILL_WHOLE_H
#include <stdint.h>
#include <stdlib.h>
enum { XN_FILL_RECTS = 512 };   // of one level; with more it is not looked at
enum {
  XN_FILL_ONE,       // one job for each slice
  XN_FILL_PIECES,    // several jobs side by side; block-compressed only
  // the zero fill stays:
  XN_FILL_NO_JOB,    // nothing comes into the level
  XN_FILL_SLICES,    // a slice or depth gets nothing
  XN_FILL_BLOCKS,    // blocks are missing
  XN_FILL_KEEPS,     // a job keeps what is there
  XN_FILL_KIND,      // an export in the same call, a copied source, a plane, a view of another format, a 1D twin
  XN_FILL_PLAIN,     // several jobs, not block-compressed: Metal may hold it compressed, and then a part is no plain write
  XN_FILL_MANY,      // more than XN_FILL_RECTS jobs
  XN_FILL_FAILED,    // the call broke off
  XN_FILL_N
};
#define XN_FILL_STAYS XN_FILL_NO_JOB   // from here on
typedef struct XnFillRect { uint32_t of; uint16_t level, slice, x, y, w, h; uint8_t keeps, kind; } XnFillRect;   // level: Metal's. x..h: blocks
typedef struct XnFillTex { uint32_t width, height, depth, slices, levels, block, bytes; } XnFillTex;             // depth 1 or slices 1

static inline uint32_t xnFillAt_(uint32_t n, uint32_t level) { return n >> level ? n >> level : 1u; }
static inline uint32_t xnFillLayers(const XnFillTex *t, uint32_t level) { return t->slices * xnFillAt_(t->depth, level); }
static inline uint64_t xnFillBytes(const XnFillTex *t, uint32_t level) {   // as much as levels_zero writes
  const uint64_t w = (xnFillAt_(t->width, level) + t->block - 1u) / t->block, h = (xnFillAt_(t->height, level) + t->block - 1u) / t->block;
  return w * h * t->bytes * xnFillLayers(t, level);
}
// Do the jobs r[0..n) of this level and slice reach every block of w x h? Goes down in bands, each as high as the lowest of its rectangles.
static inline int xnFillCovers_(const XnFillRect *r, uint32_t n, uint32_t level, uint32_t slice, uint32_t w, uint32_t h) {
  for (uint32_t y = 0, next; y < h; y = next) {
    next = h;
    for (uint32_t x = 0; x < w;) {
      uint32_t to = x, end = 0;
      for (uint32_t i = 0; i < n; i++) {
        const XnFillRect *q = &r[i];
        if (q->level != level || q->slice != slice || q->x > x || q->y > y || (uint32_t)q->y + q->h <= y || (uint32_t)q->x + q->w <= to) continue;
        to = (uint32_t)q->x + q->w; end = (uint32_t)q->y + q->h;
      }
      if (to == x) return 0;
      if (end < next) next = end;
      x = to;
    }
  }
  return 1;
}
// r: all jobs of the call that touch the texture, in any order. exports: one of them reads it.
static inline uint32_t xnFillLevel(const XnFillTex *t, uint32_t level, const XnFillRect *r, uint32_t n, int exports) {
  const uint32_t w = (xnFillAt_(t->width, level) + t->block - 1u) / t->block, h = (xnFillAt_(t->height, level) + t->block - 1u) / t->block;
  uint32_t jobs = 0, keeps = 0, kind = 0;
  for (uint32_t i = 0; i < n; i++) if (r[i].level == level) { jobs++; keeps += r[i].keeps; kind += r[i].kind; }
  if (!jobs) return XN_FILL_NO_JOB;
  if (kind || exports) return XN_FILL_KIND;
  if (keeps) return XN_FILL_KEEPS;
  if (jobs > XN_FILL_RECTS) return XN_FILL_MANY;
  const uint32_t layers = xnFillLayers(t, level);
  int one = 1, blocks = 0;
  for (uint32_t s = 0; s < layers; s++) {
    uint32_t here = 0;
    for (uint32_t i = 0; i < n; i++) here += r[i].level == level && r[i].slice == s;
    if (!here) return XN_FILL_SLICES;
    if (!xnFillCovers_(r, n, level, s, w, h)) blocks = 1;
    if (here > 1) one = 0;
  }
  if (blocks) return XN_FILL_BLOCKS;
  return one ? XN_FILL_ONE : t->block > 1 ? XN_FILL_PIECES : XN_FILL_PLAIN;
}

// One conversion call. Its new textures are added first. When the list of jobs is final, judge says why each level is filled or not. With
// `skip`, decide then zeroes the levels that are not certain and owes the others: only done, behind the last job, takes the debt off. The
// end of the call zeroes what is still owed. So a call that leaves early, before or after decide, leaves nothing unfilled.
enum { XN_FILL_LEVELS = 16 };
enum { XN_FILL_NOTING, XN_FILL_DECIDING, XN_FILL_DECIDED };
typedef struct XnFillOne {
  XnFillTex shape;
  uint32_t id, held;                // the caller's
  uint32_t jobs, first;             // its jobs are r[first..first + jobs) for judge
  uint32_t owed;                    // a bit for each level that is neither zeroed nor known to be filled
  uint8_t twin, exports, why[XN_FILL_LEVELS];
} XnFillOne;
typedef struct XnFillCall XnFillCall;
struct XnFillCall {
  int skip, step, finished;
  XnFillOne *tex;
  uint32_t n, cap;
  void *ctx;
  // These levels, now. From decide also with none: then it is only no longer due. Up to there it can be that somebody else has zeroed it
  // meanwhile, and it may hold something by now: 0, and nothing is done to it.
  int (*zero)(XnFillCall *c, const XnFillOne *t, uint32_t levels);
  void (*gone)(XnFillCall *c, const XnFillOne *t);                    // the call is over
};
// NULL: it cannot be followed, and has to be zeroed at once.
static inline XnFillOne *xnFillAdd(XnFillCall *c, uint32_t id, uint32_t held, XnFillTex shape) {
  if (!shape.levels || shape.levels > XN_FILL_LEVELS) return NULL;
  if (c->n == c->cap) {
    const uint32_t cap = c->cap ? c->cap * 2u : 16u;
    XnFillOne *const more = (XnFillOne *)realloc(c->tex, cap * sizeof *more);
    if (!more) return NULL;
    c->tex = more; c->cap = cap;
  }
  XnFillOne *const t = &c->tex[c->n++];
  *t = (XnFillOne){.shape = shape, .id = id, .held = held, .owed = c->skip ? (1u << shape.levels) - 1u : 0u};
  for (uint32_t m = 0; m < XN_FILL_LEVELS; m++) t->why[m] = XN_FILL_FAILED;   // until judge knows better
  return t;
}
static inline void xnFillJudge(XnFillCall *c, const XnFillRect *r) {
  for (uint32_t i = 0; i < c->n; i++) {
    XnFillOne *const t = &c->tex[i];
    for (uint32_t m = 0; m < t->shape.levels; m++) t->why[m] = (uint8_t)xnFillLevel(&t->shape, m, r + t->first, t->jobs, t->exports);
  }
}
static inline void xnFillDecide(XnFillCall *c) {   // only with skip
  c->step = XN_FILL_DECIDING;
  for (uint32_t i = 0; i < c->n; i++) {
    XnFillOne *const t = &c->tex[i];
    uint32_t now = 0;
    for (uint32_t m = 0; m < t->shape.levels; m++) if (t->why[m] >= XN_FILL_STAYS) now |= 1u << m;
    t->owed = c->zero(c, t, now) ? t->owed & ~now : 0u;
  }
  c->step = XN_FILL_DECIDED;
}
static inline void xnFillDone(XnFillCall *c) {   // all jobs are encoded, and nothing failed
  c->finished = 1;
  for (uint32_t i = 0; i < c->n; i++) c->tex[i].owed = 0;
}
static inline void xnFillEnd(XnFillCall *c) {   // on every way out
  for (uint32_t i = 0; i < c->n; i++) {
    if (c->tex[i].owed) (void)c->zero(c, &c->tex[i], c->tex[i].owed);
    c->gone(c, &c->tex[i]);
  }
  free(c->tex);
  c->tex = NULL; c->n = c->cap = 0;
}
#endif
