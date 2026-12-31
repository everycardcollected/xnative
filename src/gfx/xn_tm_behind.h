// Textures that are older than a surface in the same memory at the moment a shader's fixed slot names them.
// Only with XNATIVE_TM_BEHIND=1. It counts and names, and changes nothing.
//
// Each 16 KiB part of physical memory keeps the last surface written there, the bytes of the part it covers, and the place of that
// write among all work. When a draw or dispatch binds a texture, its parts are looked at: a part counts if the write was handed over
// before the work that binds, and the surface's bytes have not been brought back to guest memory since.
//   same bytes      the surface lies over bytes of a level that the view has: the shader can read old texels
//   other level     over bytes of the texture, but of no level that the view has
//   neighbour       in the same 16 KiB only; no byte in common. The owner's own count (behind=) cannot tell this one from the others
// What it misses: a second surface in the same part (the last one counts); a write in the same command list as the draw; a texture that
// a shader picks with an index of its own; work on fewer than three queues of Metal. What it may count too often: bytes that the CPU has
// written over the surface since. So each case is looked at again at the next present: `newer` = the surface still has newer bytes there.
#ifndef XN_TM_BEHIND_H
#define XN_TM_BEHIND_H
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "xn_tm.h"
enum { XN_BH_SAME, XN_BH_LEVEL, XN_BH_NEIGHBOUR, XN_BH_KINDS, XN_BH_NONE = XN_BH_KINDS };
enum { XN_BH_MAX = 512, XN_BH_ASK = 64 };
typedef struct { _Atomic uint64_t when, what; } XnBhStamp;   // what: surface << 32 | first byte / 256 << 8 | last byte / 256
typedef struct {
  uint32_t id, handle, width, height, format, by_level, shader, stage, surface, levels;   // shader, stage: the first; levels: of the texture that lie under the surface
  uint64_t va, bytes, binds[XN_BH_KINDS], frames, first, last, newer, not_newer;
} XnBhTex;
typedef struct { uint32_t tex; uint64_t va, bytes; } XnBhAsk;
typedef struct {
  XnBhStamp *at;               // by physical page * 4 + part
  uint64_t *seen;              // by view row: the last work that bound it. The executor's thread.
  uint32_t rows;
  pthread_mutex_t mu;          // what follows
  XnBhTex tex[XN_BH_MAX];
  uint32_t n, nask;
  XnBhAsk ask[XN_BH_ASK];
  uint64_t more, busy, looked;   // busy: the owner's lock was taken, not looked at
} XnBehind;
static inline XnBehind *xnBehindMake(uint32_t pages, uint32_t rows) {
  XnBehind *b = calloc(1, sizeof *b);
  if (!b || !(b->at = calloc((size_t)pages * 4, sizeof *b->at)) || !(b->seen = calloc(rows, sizeof *b->seen))) { if (b) { free(b->at); free(b); } return NULL; }
  b->rows = rows;
  pthread_mutex_init(&b->mu, NULL);
  return b;
}
static inline void xnBehindFree(XnBehind *b) { if (b) { pthread_mutex_destroy(&b->mu); free(b->at); free(b->seen); free(b); } }
// Bytes [lo, hi) of part `part` were written by a surface; hi <= 16384.
static inline void xnBehindWrote(XnBehind *b, uint64_t part, uint32_t lo, uint32_t hi, uint32_t surface, uint64_t when) {
  if (hi <= lo) return;
  atomic_store_explicit(&b->at[part].when, 0, memory_order_relaxed);
  atomic_store_explicit(&b->at[part].what, (uint64_t)surface << 32 | (uint64_t)(lo / 256) << 8 | (hi - 1) / 256, memory_order_release);
  atomic_store_explicit(&b->at[part].when, when ? when : 1, memory_order_release);
}
static inline void xnBehindOver(XnBehind *b, uint64_t part) { atomic_store_explicit(&b->at[part].when, 0, memory_order_release); }
// Bytes [lo, hi) of the part belong to a texture. off: where the part starts in the texture's bytes, may be negative. view: a bit for each
// level the view has. work: the place of the binding work. *under: the texture's levels under the surface. *from, *to: common bytes of the part.
static inline int xnBehindPart(XnBehind *b, uint64_t part, uint32_t lo, uint32_t hi, int64_t off, const XnTmMip *mip, uint32_t nmip, uint32_t view, uint64_t work,
                               uint32_t *surface, uint32_t *under, uint32_t *from, uint32_t *to) {
  const uint64_t when = atomic_load_explicit(&b->at[part].when, memory_order_acquire);
  if (!when || when >= work) return XN_BH_NONE;
  const uint64_t what = atomic_load_explicit(&b->at[part].what, memory_order_acquire);
  const uint32_t slo = (uint32_t)(what >> 8 & 255) * 256, shi = ((uint32_t)(what & 255) + 1) * 256;
  *surface = (uint32_t)(what >> 32); *under = 0;
  *from = lo > slo ? lo : slo; *to = hi < shi ? hi : shi;
  if (*from >= *to) { *from = lo; *to = hi; return XN_BH_NEIGHBOUR; }
  const int64_t a = off + *from, z = off + *to;
  for (uint32_t i = 0; i < nmip; i++) if ((int64_t)mip[i].at < z && (int64_t)(mip[i].at + mip[i].bytes) > a) *under |= 1u << (mip[i].mip & 31);
  return *under & view ? XN_BH_SAME : XN_BH_LEVEL;
}
static inline int xnBehindFirst(XnBehind *b, uint32_t row, uint64_t work) {   // 1: this work has not bound the row yet
  if (row >= b->rows || b->seen[row] == work) return 0;
  b->seen[row] = work;
  return 1;
}
// what: id and what describes the texture. ask: bytes to look at again.
static inline void xnBehindBound(XnBehind *b, const XnBhTex *what, int kind, uint64_t f3d, uint64_t ask_va, uint64_t ask_bytes) {
  pthread_mutex_lock(&b->mu);
  uint32_t i = 0;
  while (i < b->n && b->tex[i].id != what->id) i++;
  if (i == XN_BH_MAX) { b->more++; pthread_mutex_unlock(&b->mu); return; }
  XnBhTex *x = &b->tex[i];
  if (i == b->n) { *x = *what; x->first = f3d; x->last = f3d; x->frames = 1; b->n++; }
  else if (x->last != f3d) { x->frames++; x->last = f3d; }
  x->levels |= what->levels;
  x->binds[kind]++;
  if (kind == XN_BH_SAME && b->nask < XN_BH_ASK) b->ask[b->nask++] = (XnBhAsk){i, ask_va, ask_bytes};
  pthread_mutex_unlock(&b->mu);
}
// Each present: newer(ctx, va, bytes) may take the old engine's locks, so it is asked here and never on the executor's thread.
static inline void xnBehindPresent(XnBehind *b, int (*newer)(void *ctx, uint64_t va, uint64_t bytes), void *ctx) {
  XnBhAsk ask[XN_BH_ASK];
  pthread_mutex_lock(&b->mu);
  const uint32_t n = b->nask;
  for (uint32_t i = 0; i < n; i++) ask[i] = b->ask[i];
  b->nask = 0;
  pthread_mutex_unlock(&b->mu);
  for (uint32_t i = 0; i < n; i++) {
    const int yes = newer(ctx, ask[i].va, ask[i].bytes);
    pthread_mutex_lock(&b->mu);
    if (yes) b->tex[ask[i].tex].newer++; else b->tex[ask[i].tex].not_newer++;
    pthread_mutex_unlock(&b->mu);
  }
}
static inline void xnBehindSay(XnBehind *b, FILE *f, uint64_t f3d, uint32_t most) {
  static const char *const stage[] = {"vertex", "pixel", "compute"};
#define U(x) (unsigned long long)(x)
  pthread_mutex_lock(&b->mu);
  uint64_t sum[XN_BH_KINDS] = {0}, tex[XN_BH_KINDS] = {0}, newer = 0, not_newer = 0;
  for (uint32_t i = 0; i < b->n; i++) {
    for (uint32_t k = 0; k < XN_BH_KINDS; k++) { sum[k] += b->tex[i].binds[k]; tex[k] += b->tex[i].binds[k] != 0; }
    newer += b->tex[i].newer; not_newer += b->tex[i].not_newer;
  }
  fprintf(f, "[TM_BEHIND] f3d=%llu looked=%llu same_bytes=%llu textures=%llu other_level=%llu textures=%llu neighbour=%llu textures=%llu newer=%llu not_newer=%llu not_named=%llu busy=%llu\n", U(f3d), U(b->looked), U(sum[0]), U(tex[0]),
          U(sum[1]), U(tex[1]), U(sum[2]), U(tex[2]), U(newer), U(not_newer), U(b->more), U(b->busy));
  for (uint32_t k = 0, said = 0; k < XN_BH_KINDS; k++) for (uint32_t i = 0; i < b->n && said < most; i++) {   // the worst kind first
    const XnBhTex *x = &b->tex[i];
    if (!x->binds[k] || (k && x->binds[0]) || (k == 2 && x->binds[1])) continue;
    said++;
    fprintf(f, "[TM_BEHIND] texture %u id=%u %llx+%llx %ux%u dxgi=%u%s: bound older than surface %u: same bytes %llu, other level %llu, neighbour %llu; levels under it 0x%x; %llu 3D frames, f3d=%llu to %llu; first by the %s shader %08x; "
            "looked at again: newer %llu, not newer %llu\n", x->handle, x->id, U(x->va), U(x->bytes), x->width, x->height, x->format, x->by_level ? ", by level" : "", x->surface, U(x->binds[0]), U(x->binds[1]), U(x->binds[2]), x->levels,
            U(x->frames), U(x->first), U(x->last), stage[x->stage % 3], x->shader, U(x->newer), U(x->not_newer));
  }
  pthread_mutex_unlock(&b->mu);
#undef U
}
#endif
