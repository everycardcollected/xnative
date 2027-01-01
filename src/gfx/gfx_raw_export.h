// The submit-time raw-read export collector.
//
// A list that reads raw guest memory (CopyBufferRegion / CopyTextureRegion from a buffer, BuildAS / CopyAS inputs)
// overlapping a twin whose newest bytes are only on the GPU must export those parts in-lane first. A dropped job would let
// the raw reader see stale guest bytes, so every array grows: a source that reports more jobs
// than the room it was given is called again with enough room (sources return their full count and write the first
// min(count, max) jobs: texExportGpuRawRange, texJobsRange). Pure (no tex / exec state), so the unit test drives it with
// fake sources (tests/unit/test_gfx_raw_export.c).
#ifndef XN_GFX_RAW_EXPORT_H
#define XN_GFX_RAW_EXPORT_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_abi.h"
#include "exec.h"
#include "mem.h"
#include "xn_ra.h"

// Visit the pieces of one read that still use the current pages. The edit itself exports the other
// pages before replacing them. Count a partial page once, even when several edits cover it.
typedef void (*GfxRawPieceFn)(void *ctx, uint64_t va, uint64_t bytes);
static inline uint64_t gfx_raw_unedited(const ExecEditRange *edits, uint32_t n, uint64_t va, uint64_t bytes,
                                        GfxRawPieceFn piece, void *ctx) {
  if (!va || !bytes) return 0;
  const uint64_t end = bytes > UINT64_MAX - va ? UINT64_MAX : va + bytes;
  uint64_t left = 0;
  for (uint32_t i = 0; i < n && edits[i].lo < end; i++) {
    if (edits[i].hi <= va) continue;
    if (va < edits[i].lo) { piece(ctx, va, edits[i].lo - va); va = edits[i].lo; }
    const uint64_t to = edits[i].hi < end ? edits[i].hi : end;
    left += (to - 1) / MEM_PAGE - va / MEM_PAGE + 1;
    va = to;
  }
  if (va < end) piece(ctx, va, end - va);
  return left;
}

// A texture, and which levels and slices of it a command wrote.
typedef XnCohWrote GfxWrote;
static inline uint64_t gfx_slice_end(XnCohArea a) { return a.slices ? (uint64_t)a.slice + a.slices : UINT64_MAX; }
// *a becomes both, if one area can say exactly that. Else 0, and *a stays.
static inline int gfx_area_join(XnCohArea *a, XnCohArea b) {
  if (!a->slices) a->slice = 0;
  if (!b.slices) b.slice = 0;
  const uint64_t ae = gfx_slice_end(*a), be = gfx_slice_end(b);
  const uint32_t both = a->levels && b.levels ? a->levels | b.levels : 0;
  if (both == a->levels && a->slice <= b.slice && be <= ae) return 1;
  if (both == b.levels && b.slice <= a->slice && ae <= be) { *a = b; return 1; }
  if (a->slice == b.slice && ae == be) { a->levels = both; return 1; }
  if (a->levels != b.levels || b.slice > ae || a->slice > be) return 0;
  const uint32_t from = a->slice < b.slice ? a->slice : b.slice;
  const uint64_t end = ae > be ? ae : be;
  a->slice = from; a->slices = end == UINT64_MAX ? 0 : (uint32_t)(end - from);
  return 1;
}

typedef struct {
  GpuConvertJob *at;      // stack (the caller's) or heap
  uint32_t n, cap;
  uint8_t heap;
  uint32_t grew;          // times a source overflowed the room it was given
} GfxRawWb;
// Every twin -> guest export job of live Gpu twins overlapping [va, va + bytes): the full count, first min(count, max).
typedef uint32_t (*GfxRawRangeFn)(void *ctx, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max);
// The twin -> guest jobs of what `w` says over [lo, hi): the full count, first min(count, max).
typedef uint32_t (*GfxRawTexFn)(void *ctx, const GfxWrote *w, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max);

static inline void gfx_raw_wb_init(GfxRawWb *w, GpuConvertJob *stack, uint32_t cap) {
  w->at = stack; w->n = 0; w->cap = cap; w->heap = 0; w->grew = 0;
}
static inline void gfx_raw_wb_free(GfxRawWb *w) {
  if (w->heap) free(w->at);
  w->at = NULL; w->n = w->cap = 0; w->heap = 0;
}
static inline void gfx_raw_wb_reserve(GfxRawWb *w, uint32_t want) {
  if (want <= w->cap) return;
  uint32_t ncap = w->cap ? w->cap : 64u;
  while (ncap < want) ncap = ncap > UINT32_MAX / 2u ? want : ncap * 2u;
  GpuConvertJob *nb = (GpuConvertJob *)malloc((size_t)ncap * sizeof *nb);
  if (!nb) abort();   // never drop an export: out of memory is fatal, as everywhere in gfx
  if (w->n) memcpy(nb, w->at, (size_t)w->n * sizeof *nb);
  if (w->heap) free(w->at);
  w->at = nb; w->cap = ncap; w->heap = 1;
}
static inline int gfx_raw_job_same(const GpuConvertJob *a, const GpuConvertJob *b) {
  return a->texture == b->texture && a->va == b->va && a->bytes == b->bytes && a->level == b->level && a->slice == b->slice;
}
// One raw range: the overlapping Gpu twins' exports, then (deduplicated) the jobs of every texture written earlier in
// the same ExecuteCommandLists batch (their marks may not be visible as Gpu yet).
static inline void gfx_raw_collect_range(GfxRawWb *w, uint64_t va, uint64_t bytes, const GfxWrote *written,
                                         uint32_t nwritten, GfxRawRangeFn range_fn, GfxRawTexFn tex_fn, void *ctx) {
  if (!va || !bytes) return;
  uint32_t room = w->cap - w->n;
  uint32_t got = range_fn(ctx, va, bytes, w->at + w->n, room);
  while (got > room) {   // grow and ask again (again if the source grew between the calls): never take a prefix
    w->grew++;
    gfx_raw_wb_reserve(w, w->n + got);
    room = w->cap - w->n;
    got = range_fn(ctx, va, bytes, w->at + w->n, room);
  }
  w->n += got;
  if (!nwritten || !tex_fn) return;
  uint64_t end = va + bytes;
  if (end < va) end = ~0ull;
  for (uint32_t k = 0; k < nwritten; k++) {
    room = w->cap - w->n;
    uint32_t bgot = tex_fn(ctx, &written[k], va, end, w->at + w->n, room);
    while (bgot > room) {
      w->grew++;
      gfx_raw_wb_reserve(w, w->n + bgot);
      room = w->cap - w->n;
      bgot = tex_fn(ctx, &written[k], va, end, w->at + w->n, room);
    }
    uint32_t out_n = w->n;
    for (uint32_t m = 0; m < bgot; m++) {
      const GpuConvertJob c = w->at[w->n + m];
      int dup = 0;
      for (uint32_t p = 0; p < out_n && !dup; p++) dup = gfx_raw_job_same(&w->at[p], &c);
      if (!dup) w->at[out_n++] = c;
    }
    w->n = out_n;
  }
}
// A list's exports, and the parts that count as home once these have run. Every question takes the core's lock for itself, and a write that
// ended may be reported in between: a part that turns up only then would be listed without a job, and count as home with the old bytes there.
// So once parts are listed the jobs are asked again. One that turns up later still has a job and no entry, and stays the surface's.
typedef void (*GfxRawJobsFn)(void *ctx, GfxRawWb *w);   // adds the jobs of the whole list
typedef int (*GfxRawPartsFn)(void *ctx);                // lists the parts; 0: none
static inline void gfx_raw_home(GfxRawWb *w, GfxRawJobsFn jobs, GfxRawPartsFn parts, void *ctx) {
  jobs(ctx, w);
  if (!w->n || !parts(ctx)) return;
  w->n = 0;
  jobs(ctx, w);
}
// A growable list of what the batch has written.
typedef struct { GfxWrote *at; uint32_t n, cap; uint8_t heap; uint32_t grew; } GfxWroteSet;
static inline void gfx_wrote_init(GfxWroteSet *s, GfxWrote *stack, uint32_t cap) {
  s->at = stack; s->n = 0; s->cap = cap; s->heap = 0; s->grew = 0;
}
static inline void gfx_wrote_free(GfxWroteSet *s) { if (s->heap) free(s->at); s->at = NULL; s->n = s->cap = 0; s->heap = 0; }
static inline void gfx_wrote_add(GfxWroteSet *s, GfxWrote w) {
  for (uint32_t m = 0; m < s->n; m++) if (s->at[m].tex == w.tex && gfx_area_join(&s->at[m].area, w.area)) return;
  if (s->n == s->cap) {
    const uint32_t ncap = s->cap ? s->cap * 2u : 64u;
    GfxWrote *nb = (GfxWrote *)malloc((size_t)ncap * sizeof *nb);
    if (!nb) abort();
    if (s->n) memcpy(nb, s->at, (size_t)s->n * sizeof *nb);
    if (s->heap) free(s->at);
    s->at = nb; s->cap = ncap; s->heap = 1; s->grew++;
  }
  s->at[s->n++] = w;
}
#endif
