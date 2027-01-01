// Only the encoding thread writes these counters. Each handle remembers
// its shader's row, including when two handles use different fixed formats.
#ifndef EXEC_WIDE_GROUPS_H
#define EXEC_WIDE_GROUPS_H
#include "xn_wide_groups.h"
#include <stdatomic.h>
#include <stdlib.h>

typedef struct {
  void *pipe;
  uint32_t picture;
  _Atomic int result;  // Zero while building, otherwise the refusal code plus one.
} WideSlot;

// Read the result once. A worker can still be filling in the two other
// fields while the result is zero, so leave both alone until publication.
static inline XnWideDispatch xnWideTry(const WideSlot *slot, uint32_t picture, int at_frame,
                                      uint32_t nx, uint32_t g, uint32_t *threads, void **wide) {
  *wide = NULL;
  const int result = atomic_load_explicit(&slot->result, memory_order_acquire);
  if (result > 1) return xnWideRefused((XnWideReason)(result - 1));
  const int ready = result && xnWideReady(slot->picture, picture, at_frame);
  const XnWideDispatch which = xnWideDispatch(0, nx, g, ready, threads);
  if (which == XN_WIDE_RUN) *wide = slot->pipe;
  return which;
}

static inline XnWideDispatch xnWideJob(int indirect, int list, int particle, int in_threads,
                                      const uint32_t count[3], const uint32_t guest[3],
                                      const uint32_t metal[3], int split, int alternate, int flat) {
  if (indirect) return XN_WIDE_INDIRECT;
  if (list) return XN_WIDE_LIST;
  if (particle) return xnWideRefused(XN_WIDE_PARTICLE);
  if (in_threads && !xnWideWhole(count, guest, metal)) return XN_WIDE_PARTIAL;
  if (split) return xnWideRefused(XN_WIDE_SPLIT);
  if (alternate) return XN_WIDE_ALTERNATE;
  if (!flat) return xnWideRefused(XN_WIDE_SHAPE);
  return XN_WIDE_RUN;
}

typedef struct { uint64_t groups, jobs; } XnWideCount;
typedef struct XnWideRow {
  uint64_t shader, groups;
  XnWideCount by[XN_WIDE_DISPATCHES];
  struct XnWideRow *next;
} XnWideRow;

enum { XN_WIDE_BUCKETS = 4096, XN_WIDE_TOP = 40 };
typedef struct {
  uint64_t pictures, ns, jobs[XN_WIDE_DISPATCHES], missed;
  int active;
  XnWideRow *bucket[XN_WIDE_BUCKETS];
} XnWideStats;

static inline XnWideRow *xnWideRow(XnWideStats *s, uint64_t shader) {
  XnWideRow **bucket = &s->bucket[(shader ^ (shader >> 32)) % XN_WIDE_BUCKETS];
  for (XnWideRow *p = *bucket; p; p = p->next) if (p->shader == shader) return p;
  XnWideRow *p = calloc(1, sizeof *p);
  if (p) {
    p->shader = shader;
    p->next = *bucket;
    *bucket = p;
  }
  return p;
}

static inline void xnWideCount(XnWideStats *s, XnWideRow **cached, uint64_t shader,
                               XnWideDispatch which, uint32_t x, uint32_t y, uint32_t z, uint64_t ns) {
  s->ns += ns;
  s->active = 1;
  s->jobs[which]++;
  XnWideRow *r = cached ? *cached : NULL;
  if (!r) {
    r = xnWideRow(s, shader);
    if (!r) { s->missed++; return; }
    if (cached) *cached = r;
  }
  r->by[which].jobs++;
  if (which != XN_WIDE_INDIRECT) {
    const uint64_t groups = (uint64_t)x * y * z;
    r->by[which].groups += groups;
    r->groups += groups;
  }
}

// Count a picture once even if the switch changes between two of its jobs.
// An enabled picture with no jobs contributes a zero to the averages.
static inline void xnWidePresent(XnWideStats *s, int enabled) {
  if (enabled || s->active) s->pictures++;
  s->active = 0;
}

static inline uint64_t xnWidePictures(const XnWideStats *s) {
  return s->pictures + s->active;
}

static inline XnWideCount xnWideNormal(const XnWideRow *r) {
  XnWideCount normal = {0};
  for (int k = 0; k < XN_WIDE_DISPATCHES; k++) {
    if (k == XN_WIDE_RUN || k == XN_WIDE_INDIRECT) continue;
    normal.jobs += r->by[k].jobs;
    normal.groups += r->by[k].groups;
  }
  return normal;
}

// Run once at exit. Equal group counts sort by the full console shader ID.
static inline unsigned xnWideTop(const XnWideStats *s, const XnWideRow *top[XN_WIDE_TOP]) {
  unsigned n = 0;
  for (unsigned i = 0; i < XN_WIDE_BUCKETS; i++) {
    for (const XnWideRow *r = s->bucket[i]; r; r = r->next) {
      unsigned pos = 0;
      while (pos < n && (top[pos]->groups > r->groups ||
             (top[pos]->groups == r->groups && top[pos]->shader < r->shader))) pos++;
      if (pos == XN_WIDE_TOP) continue;
      if (n < XN_WIDE_TOP) n++;
      for (unsigned j = n - 1; j > pos; j--) top[j] = top[j - 1];
      top[pos] = r;
    }
  }
  return n;
}
#endif
