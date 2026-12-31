// xn_no_storage.h: textures that a shader names in a fixed slot while they show a stand-in (1x1, zeros), because they have no storage
// yet or none of their levels may be shown yet. In every run; one record for each such texture, by handle (never used twice).
// Bound: a shader names the texture in a fixed slot. Whether it samples it there nobody here knows. Not seen: a texture that a shader
// picks with an index of its own, and a run with fewer than three queues of Metal.
// One thread binds. `shown` may be told by any thread.
#ifndef XN_NO_STORAGE_H
#define XN_NO_STORAGE_H
#include <stdatomic.h>
#include <stdint.h>
enum { XN_NOST_MAX = 1024 };                    // more textures than this are counted in `more` and not named
enum { XN_NOST_NONE, XN_NOST_HELD, XN_NOST_KINDS };   // no storage at all; storage, but no level that is complete
typedef struct {
  _Atomic uint32_t handle;                      // of the texture itself, not of a view; 0 = free
  uint32_t width, height, format, levels, by_level, shader, stage;   // shader, stage: the first that bound it
  uint32_t queued;                              // conversions into it that were queued and not encoded at that moment
  uint64_t binds[XN_NOST_KINDS], first, last;   // 3D frames
  _Atomic uint64_t shown;                       // 1 + the 3D frame in which it first showed something after `first`; 0: not yet
} XnNoStorage;
typedef struct {
  XnNoStorage at[XN_NOST_MAX];
  _Atomic uint32_t n;
  uint64_t lo, hi, ids[32]; uint32_t nids;      // the stand-ins' IDs
  _Atomic uint64_t looked, binds, more;
} XnNoStorages;
static inline void xnNoStorageId(XnNoStorages *s, uint64_t id) {
  if (!id || s->nids == 32) return;
  if (!s->nids || id < s->lo) s->lo = id;
  if (id > s->hi) s->hi = id;
  s->ids[s->nids++] = id;
}
static inline int xnNoStorageIs(const XnNoStorages *s, uint64_t id) {
  if (id < s->lo || id > s->hi || !id) return 0;
  for (uint32_t i = 0; i < s->nids; i++) if (s->ids[i] == id) return 1;
  return 0;
}
static inline XnNoStorage *xnNoStorageOf(XnNoStorages *s, uint32_t handle, int make) {
  for (uint32_t k = 0, i = handle * 2654435761u >> 22; k < XN_NOST_MAX; k++, i = (i + 1) % XN_NOST_MAX) {
    const uint32_t h = atomic_load_explicit(&s->at[i].handle, memory_order_acquire);
    if (h == handle) return &s->at[i];
    if (h) continue;
    return make ? &s->at[i] : (XnNoStorage *)0;   // the caller fills it in, then stores `handle`
  }
  return (XnNoStorage *)0;
}
static inline void xnNoStorageShown(XnNoStorages *s, uint32_t handle, uint64_t f3d) {
  if (!atomic_load_explicit(&s->n, memory_order_relaxed)) return;
  XnNoStorage *x = xnNoStorageOf(s, handle, 0);
  uint64_t none = 0;
  if (x) atomic_compare_exchange_strong_explicit(&x->shown, &none, f3d + 1, memory_order_relaxed, memory_order_relaxed);
}
// 1: a new record. what: the texture; its handle is not looked at.
static inline int xnNoStorageBound(XnNoStorages *s, uint32_t handle, const XnNoStorage *what, int kind, uint64_t f3d) {
  atomic_fetch_add_explicit(&s->binds, 1, memory_order_relaxed);
  XnNoStorage *x = xnNoStorageOf(s, handle, 1);
  if (!x) { atomic_fetch_add_explicit(&s->more, 1, memory_order_relaxed); return 0; }
  const int fresh = !atomic_load_explicit(&x->handle, memory_order_relaxed);
  if (fresh) {
    x->width = what->width; x->height = what->height; x->format = what->format; x->levels = what->levels; x->by_level = what->by_level;
    x->shader = what->shader; x->stage = what->stage; x->queued = what->queued; x->first = f3d;
    atomic_store_explicit(&x->handle, handle, memory_order_release);
    atomic_fetch_add_explicit(&s->n, 1, memory_order_relaxed);
  }
  x->binds[kind]++; x->last = f3d;
  atomic_store_explicit(&x->shown, 0, memory_order_relaxed);   // it lost its storage again, or has not had any
  return fresh;
}

// Draws of vertex shaders that somebody asks about, by the game's own hash (ExecPipelineDesc.guest_hash). 1 + the place; 0: none of them.
static const struct { uint64_t hash; const char *name; } kXnWatched[] = {{0xeb0cf300563e8bd7ull, "ropes"}, {0x2b41c17a5eb7d958ull, "skinned objects"}};
enum { XN_WATCHED = sizeof kXnWatched / sizeof *kXnWatched };
typedef struct { uint64_t asked, encoded, instances, indirect, frames, first, last; } XnWatched;   // instances: of those that are not indirect
static inline uint8_t xnWatchedOf(uint64_t hash) {
  for (uint32_t i = 0; i < XN_WATCHED; i++) if (kXnWatched[i].hash == hash) return (uint8_t)(i + 1);
  return 0;
}
static inline void xnWatchedDraw(XnWatched *w, uint64_t f3d, int indirect, uint64_t instances) {
  if (!w->encoded++) { w->first = f3d; w->frames = 1; } else if (w->last != f3d) w->frames++;
  w->last = f3d;
  if (indirect) w->indirect++; else w->instances += instances;
}
#endif
