// xn_ahead.h: would a helper that makes textures ahead have had one ready? Counted for [AHEAD_F], XNATIVE_MEMGATE=1. A model only:
// nothing is made. The helper takes a texture when its first upload is queued, one after another, XN_AHEAD_NS each. It makes the shape
// that this first upload asks for: the levels from the finest one it brings, and the usage of that moment.
#ifndef XN_AHEAD_H
#define XN_AHEAD_H
#include <stdatomic.h>
#include <stdint.h>
enum { XN_AHEAD_NS = 25000, XN_AHEAD_MOST = 8 << 20 };   // XN_AHEAD_MOST: larger ones are left out
// Of one texture. Whoever queues writes it under Exec.lock, whoever makes the texture reads it without. state: 0, 1 asked for, 2 made.
typedef struct XnAheadPlan { uint64_t ready, call; uint32_t usage; _Atomic uint8_t state, level; } XnAheadPlan;
typedef struct XnAheadHelper { uint64_t free_at, calls; } XnAheadHelper;   // Exec.lock
enum { XN_AHEAD_READY, XN_AHEAD_LATE, XN_AHEAD_OTHER_SHAPE, XN_AHEAD_LEFT_OUT, XN_AHEAD_N };

static inline uint64_t xnAheadBytes(uint32_t w, uint32_t h, uint32_t depth, uint32_t slices, uint32_t from, uint32_t levels, uint32_t block, uint32_t bytes) {
  uint64_t all = 0;
  for (uint32_t m = from; m < levels && m < 32u; m++) {
    const uint32_t lw = w >> m ? w >> m : 1u, lh = h >> m ? h >> m : 1u, ld = depth >> m ? depth >> m : 1u;
    all += (uint64_t)((lw + block - 1u) / block) * ((lh + block - 1u) / block) * bytes * ld * slices;
  }
  return all;
}
// A job of queueing call `call` brings `level` into a texture without storage. More jobs of the same call are one request. Later calls come
// after the helper took it. Exec.lock.
static inline void xnAheadQueued(XnAheadHelper *h, XnAheadPlan *p, uint64_t call, uint64_t now, uint32_t level, uint32_t usage) {
  const uint8_t state = atomic_load_explicit(&p->state, memory_order_acquire);
  if (state) {
    if (state == 1 && p->call == call && level < atomic_load_explicit(&p->level, memory_order_relaxed)) atomic_store_explicit(&p->level, (uint8_t)level, memory_order_relaxed);
    return;
  }
  h->free_at = (h->free_at > now ? h->free_at : now) + XN_AHEAD_NS;
  p->ready = h->free_at; p->call = call; p->usage = usage;
  atomic_store_explicit(&p->level, (uint8_t)level, memory_order_relaxed);
  atomic_store_explicit(&p->state, 1, memory_order_release);
}
// Is it made now? 1 once for each texture that was asked for; then p->level can be read.
static inline int xnAheadTake(XnAheadPlan *p) { return atomic_exchange_explicit(&p->state, 2, memory_order_acq_rel) == 1; }
// asked: xnAheadTake's answer. planned_held: the first level of what the helper would have made; held, usage, bytes: of what is made at `now`.
static inline uint32_t xnAheadMade(const XnAheadPlan *p, int asked, uint64_t now, uint32_t planned_held, uint32_t held, uint32_t usage, uint64_t bytes) {
  if (!asked || bytes > XN_AHEAD_MOST) return XN_AHEAD_LEFT_OUT;
  if (planned_held != held || p->usage != usage) return XN_AHEAD_OTHER_SHAPE;
  return p->ready <= now ? XN_AHEAD_READY : XN_AHEAD_LATE;
}
#endif
