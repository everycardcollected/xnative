// Which levels and slices of a texture a shader may write without a word in its own list: those that the last barrier before left in the
// UNORDERED_ACCESS state, and those that no barrier has named yet. execute() keeps it in the order in which the lists are submitted, so
// recording on several threads does not matter. Only levels known to be elsewhere are held here; anything unknown counts as writable.
#ifndef XN_GFX_UAV_LEVELS_H
#define XN_GFX_UAV_LEVELS_H
#include <pthread.h>
#include "gfx_raw_export.h"

enum { GFX_UAV_OUT, GFX_UAV_INTO, GFX_UAV_UNKNOWN, GFX_UAV_TAKEN };   // TAKEN: an aliasing barrier, `tex` is UINT32_MAX. The states stay as they are
typedef struct { uint32_t tex; uint16_t levels, slices; XnCohArea area; uint8_t what; uint32_t stored; uint64_t lo, hi; uint32_t from, to; } GfxUavMove;   // levels, slices: of the texture; stored: as in GfxBlob, before it
// lo, hi: the texture's memory; of TAKEN: the memory that goes to somebody else, 0, 0 if the barrier does not say. from, to: its textures there, or UINT32_MAX
typedef struct { uint16_t levels, slices; uint32_t out[]; } GfxUavOut;                                // out: a bit per level, for each slice
typedef struct { pthread_mutex_t mu; GfxUavOut **at; uint32_t cap; } GfxUavLevels;                    // by texture id
typedef struct { GfxWrote w; XnCohArea said; } GfxMay;   // w with its levels and slices written out, also when it is everything: only compared
typedef struct { GfxMay *v; uint32_t n, cap; } GfxMaybe;

// Does aliasing barrier `m` take the memory [lo, hi) of texture `tex` away? One that names nobody may mean any.
static inline int gfx_uav_taken(const GfxUavMove *m, uint32_t tex, uint64_t lo, uint64_t hi) {
  if (tex == m->to) return 0;
  return tex == m->from || (m->hi ? lo < m->hi && m->lo < hi : m->from == UINT32_MAX);
}
// The levels of `may` that no barrier of the list puts into the state, and that a shader behind op `op` may have stored: as long as they are
// in it. Those that one does put there are in the list's `drawn`, each with its last op.
static inline uint32_t gfx_uav_behind(const GfxMay *may, const GfxUavMove *m, uint32_t n, uint32_t stored, uint32_t op) {
  uint32_t left = may->said.levels, out = 0, taken = 0;   // taken: in the state, but the memory is somebody else's
  uint64_t lo = 0, hi = 0;
  for (uint32_t i = 0; i < n && !hi; i++) if (m[i].tex == may->w.tex) lo = m[i].lo, hi = m[i].hi;
  for (uint32_t i = 0; i < n && (left | taken); i++) {
    const XnCohArea a = m[i].area;
    if (m[i].what == GFX_UAV_TAKEN) {
      if (m[i].to == may->w.tex) left |= taken, taken = 0;
      else if (gfx_uav_taken(&m[i], may->w.tex, lo, hi)) {
        if (m[i].stored > op + 1) out |= left;
        taken |= left; left = 0;
      }
      continue;
    }
    if (m[i].tex != may->w.tex || m[i].what == GFX_UAV_UNKNOWN || (a.slices && (a.slice > may->said.slice || gfx_slice_end(a) < gfx_slice_end(may->said)))) continue;
    const uint32_t hit = a.levels ? left & a.levels : left;
    if (m[i].what == GFX_UAV_OUT && m[i].stored > op + 1) out |= hit;
    left &= ~hit;
    taken &= a.levels ? ~a.levels : 0;
  }
  return stored > op + 1 ? out | left : out;
}

static inline void gfx_uav_init(GfxUavLevels *u) { pthread_mutex_init(&u->mu, NULL); u->at = NULL; u->cap = 0; }
static inline void gfx_uav_free(GfxUavLevels *u) {
  for (uint32_t i = 0; i < u->cap; i++) free(u->at[i]);
  free(u->at); u->at = NULL; u->cap = 0;
  pthread_mutex_destroy(&u->mu);
}
// The id has a new texture.
static inline void gfx_uav_forget(GfxUavLevels *u, uint32_t tex) {
  pthread_mutex_lock(&u->mu);
  if (tex < u->cap) { free(u->at[tex]); u->at[tex] = NULL; }
  pthread_mutex_unlock(&u->mu);
}
static inline void gfx_uav_apply(uint32_t *out, const GfxUavMove *m) {
  const uint32_t mask = m->area.levels ? m->area.levels : UINT32_MAX;
  const uint64_t end = gfx_slice_end(m->area);
  for (uint32_t s = m->area.slices ? m->area.slice : 0; s < m->slices && s < end; s++) out[s] = m->what == GFX_UAV_OUT ? out[s] | mask : out[s] & ~mask;
}
// What a list with these barriers moves. If a shader that stores runs in it, `may` gets, for each texture with a level that it puts into the
// state, all that the shader may have written; several entries, if one area cannot say it.
static inline void gfx_uav_list(GfxUavLevels *u, const GfxUavMove *m, uint32_t n, int stored, GfxMaybe *may) {
  pthread_mutex_lock(&u->mu);
  for (uint32_t i = 0; stored && i < n; i++) {
    int first = m[i].what == GFX_UAV_INTO;
    for (uint32_t k = 0; k < i && first; k++) first = m[k].tex != m[i].tex || m[k].what != GFX_UAV_INTO;
    if (!first) continue;
    const uint32_t slices = m[i].slices, all = m[i].levels >= 32 ? UINT32_MAX : (1u << m[i].levels) - 1;
    uint32_t *out = calloc(slices, sizeof *out);
    if (!out) abort();
    const GfxUavOut *o = m[i].tex < u->cap ? u->at[m[i].tex] : NULL;
    if (o && o->levels == m[i].levels && o->slices == slices) memcpy(out, o->out, slices * sizeof *out);
    for (uint32_t k = 0; k < n; k++) if (m[k].tex == m[i].tex && m[k].what != GFX_UAV_OUT) gfx_uav_apply(out, &m[k]);
    for (uint32_t s = 0, e; s < slices; s = e) {
      const uint32_t in = all & ~out[s];
      for (e = s + 1; e < slices && (all & ~out[e]) == in; e++) {}
      if (!in) continue;
      if (may->n == may->cap && !(may->v = realloc(may->v, (may->cap = may->cap ? may->cap * 2 : 16) * sizeof *may->v))) abort();
      const int every = !s && e == slices;
      may->v[may->n++] = (GfxMay){{m[i].tex, {in == all && every ? 0 : in, every ? 0 : s, every ? 0 : e - s}}, {in, s, e - s}};
    }
    free(out);
  }
  for (uint32_t i = 0; i < n; i++) {
    if (m[i].tex >= u->cap) {
      if (m[i].what != GFX_UAV_OUT) continue;   // nothing known, nothing to forget
      uint32_t cap = u->cap ? u->cap : 1024;
      while (cap <= m[i].tex) cap *= 2;
      if (!(u->at = realloc(u->at, cap * sizeof *u->at))) abort();
      memset(u->at + u->cap, 0, (cap - u->cap) * sizeof *u->at);
      u->cap = cap;
    }
    GfxUavOut *o = u->at[m[i].tex];
    if (o && (o->levels != m[i].levels || o->slices != m[i].slices)) { free(o); o = u->at[m[i].tex] = NULL; }
    if (!o && m[i].what != GFX_UAV_OUT) continue;
    if (!o) {
      if (!(o = calloc(1, sizeof *o + m[i].slices * sizeof *o->out))) abort();
      o->levels = m[i].levels; o->slices = m[i].slices;
      u->at[m[i].tex] = o;
    }
    gfx_uav_apply(o->out, &m[i]);
  }
  pthread_mutex_unlock(&u->mu);
}
#endif
