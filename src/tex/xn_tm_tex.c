// See xn_tm_tex.h. The layout is tex_layout.c's (texAll), the jobs are tex_jobs.rs's.
#include "xn_tm_tex.h"
#include "tex_internal.h"
#include "xn_ra.h"
#include <stdio.h>
#include <stdlib.h>

// src/core_rs/texmem/jobs.rs
uint32_t xn_tm_tex_jobs(const XnCohTexAll *, uint64_t va, uint32_t handle, uint32_t stencil, uint64_t lo, uint64_t hi,
                        uint32_t to_title, XnCohConvertJob *out, uint32_t cap);
_Static_assert(sizeof(XnCohTexAll) == sizeof(TexAll) && sizeof(XnCohConvertJob) == sizeof(GpuConvertJob), "one ABI");

enum { WRITABLE = 1 | 2 | 4, PART = 16384, GRANULE = 65536 }; // render target, depth, storage; the core's units
struct XnTmTex { TexAll all; uint32_t format, width, height, two; }; // two: the stencil has a Metal texture of its own

static uint32_t up(uint32_t v, uint32_t log2) { return (v + (1u << log2) - 1) >> log2; }
static uint32_t least(uint32_t a, uint32_t b) { return a < b ? a : b; }

int xnTmTexKey(const TexDesc *d, uint64_t key[4]) {
  // Without a mode there is no layout for a sampled texture, so the mode in the desc is always the one used.
  if (d->flags & WRITABLE || d->samples != 1 || d->mode > 31 || d->dimension > 3 || d->levels > 15) return 0;
  key[0] = d->format | (uint64_t)d->width << 32;
  key[1] = d->height | (uint64_t)d->depth << 32;
  key[2] = d->slices | (uint64_t)d->mode << 32;
  key[3] = d->dimension | d->levels << 8;
  return 1;
}

XnTmTex *xnTmTexMake(const TexDesc *d, char why[96]) {
  uint64_t key[4];
  TexFormat f;
  if (!xnTmTexKey(d, key)) {
    if (why) snprintf(why, 96, "not a read-only texture: flags %x, %u samples, tile mode %u", d->flags, d->samples, d->mode);
    return NULL;
  }
  if (texFormat(d->format, &f, why) != TEX_OK) return NULL;
  XnTmTex *t = malloc(sizeof *t);
  if (!t) {
    if (why) snprintf(why, 96, "no memory");
    return NULL;
  }
  // Metadata (HTILE, CMASK, DCC) belongs to targets only. If a read-only layout ever gets some, its bytes need a rule here.
  if (texAll(d, &t->all, why) != TEX_OK || t->all.nmeta) {
    if (why && !why[0]) snprintf(why, 96, "a read-only texture with metadata");
    free(t);
    return NULL;
  }
  t->format = d->format, t->width = d->width, t->height = d->height;
  t->two = t->all.planes > 1 && f.metal_stencil;
  return t;
}
void xnTmTexFree(XnTmTex *t) { free(t); }
uint64_t xnTmTexBytes(const XnTmTex *t) { return t->all.bytes; }
uint32_t xnTmTexFormat(const XnTmTex *t) { return t->format; }

// The i-th range of bytes with texels of level k in slab s (an array slice, or some depths of a volume). 0 = no such range.
static int level_range(const TexPlane *p, uint32_t s, uint32_t k, uint32_t i, uint64_t *lo, uint64_t *hi) {
  const TexLevel *v = &p->level[k];
  const uint64_t from = p->at + s * p->slab + v->base;
  if (s << p->bd >= v->d) return 0;      // a volume's smaller level ends before this slab
  if (k >= p->tail) return *lo = from, *hi = from + v->bytes, i == 0; // the tail's block, with every level of the tail in it
  // The pitch and the rows come from sizes rounded up, the texels from sizes rounded down: the last column of blocks and
  // the last row can be padding. A padding column is worth cutting out only when a block has whole 16 KiB parts of its own.
  const uint32_t cols = up(v->w, p->bw), rows = up(v->h, p->bh);
  const int cut = cols < v->pitch && 1u << p->log2 >= PART;
  const uint32_t first = cut ? i : 0, last = cut ? i : rows - 1;
  *lo = from + ((uint64_t)first * v->pitch << p->log2);
  *hi = from + (((uint64_t)last * v->pitch + cols) << p->log2);
  return i < (cut ? rows : 1);
}

uint32_t xnTmTexMips(const XnTmTex *t, XnTmMip *out, uint32_t cap) {
  uint32_t n = 0;
  uint64_t lo, hi;
  for (uint32_t j = 0; j < t->all.planes; j++) {
    const TexPlane *p = &t->all.plane[j];
    for (uint32_t s = 0; s < p->slabs; s++)
      for (uint32_t k = 0; k < p->levels; k++)
        for (uint32_t i = 0; level_range(p, s, k, i, &lo, &hi); i++, n++)
          if (n < cap) out[n] = (XnTmMip){lo, hi - lo, k, s};
  }
  return n;
}

uint32_t xnTmTexJobs(const XnTmTex *t, const XnTmRange *r, uint32_t stencil, GpuConvertJob *out, uint32_t cap) {
  return xn_tm_tex_jobs((const XnCohTexAll *)&t->all, r->va, r->handle, stencil, r->lo, r->hi, 0, (XnCohConvertJob *)out, cap);
}

uint32_t xnTmTexBackJobs(const XnTmTex *t, uint64_t va, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out,
                         uint32_t max) {
  // The executor refuses a job for a plane that `handle` does not have, and the whole probe with it.
  const uint64_t end = va + (t->two ? t->all.plane[1].at : t->all.bytes);
  const uint64_t lo = lo_va > va ? lo_va : va, hi = hi_va < end ? hi_va : end;
  if (lo >= hi) return 0;
  return xn_tm_tex_jobs((const XnCohTexAll *)&t->all, va, handle, 0, lo - va, hi - va, 1, (XnCohConvertJob *)out, max);
}

// Cuts the box to its level. NULL = nothing is left, or this texture has no such level.
static const TexLevel *box_level(const XnTmTex *t, const XnTmBox *b, uint32_t *x1, uint32_t *y1, uint32_t *z1) {
  if (b->plane >= t->all.planes || (b->plane && t->two) || b->level >= t->all.plane[b->plane].levels) return NULL;
  const TexPlane *p = &t->all.plane[b->plane];
  const TexLevel *v = &p->level[b->level];
  if (b->x >= v->w || b->y >= v->h || b->z >= v->d || !b->w || !b->h || !b->d) return NULL;
  *x1 = b->x + least(b->w, v->w - b->x), *y1 = b->y + least(b->h, v->h - b->y), *z1 = b->z + least(b->d, v->d - b->z);
  return v;
}
int xnTmTexBoxRow(const XnTmTex *t, const XnTmBox *b, uint32_t z, uint32_t i, uint64_t *lo, uint64_t *hi) {
  uint32_t x1, y1, z1;
  const TexLevel *v = box_level(t, b, &x1, &y1, &z1);
  if (!v || z < b->z || z >= z1) return 0;
  const TexPlane *p = &t->all.plane[b->plane];
  const uint64_t from = p->at + (uint64_t)(z >> p->bd) * p->slab + v->base;
  if (b->level >= p->tail) return *lo = from, *hi = from + v->bytes, i == 0;
  const uint32_t row = (b->y >> p->bh) + i;
  *lo = from + (((uint64_t)row * v->pitch + (b->x >> p->bw)) << p->log2);
  *hi = from + (((uint64_t)row * v->pitch + ((x1 - 1) >> p->bw) + 1) << p->log2);
  return row <= (y1 - 1) >> p->bh;
}
uint32_t xnTmTexBoxJobs(const XnTmTex *t, uint64_t va, uint32_t handle, const XnTmBox *b, GpuConvertJob *out, uint32_t max, uint32_t *n) {
  uint32_t x1, y1, z1;
  const TexLevel *v = box_level(t, b, &x1, &y1, &z1);
  *n = 0;
  if (!v) return 0;
  const TexPlane *p = &t->all.plane[b->plane];
  const int all = !b->x && !b->y && x1 == v->w && y1 == v->h;
  for (uint32_t s = b->z >> p->bd; s <= (z1 - 1) >> p->bd; s++) {
    uint64_t lo, hi, end;
    const uint32_t z = b->z > s << p->bd ? b->z : s << p->bd;
    if (all) lo = p->at + s * p->slab + v->base, hi = lo + v->bytes;   // the very jobs of xnTmTexBackJobs
    else {
      (void)xnTmTexBoxRow(t, b, z, 0, &lo, &hi);
      for (uint32_t i = 1; xnTmTexBoxRow(t, b, z, i, &end, &end); i++) hi = end;
    }
    GpuConvertJob *const add = out ? out + *n : NULL;
    const uint32_t k = xn_tm_tex_jobs((const XnCohTexAll *)&t->all, va, handle, 0, lo, hi, 1, (XnCohConvertJob *)add, max - *n);
    if (k > max - *n) return *n + k;
    for (uint32_t i = 0; i < k; i++) {   // the range holds other levels of a tail, other depths and more columns too
      GpuConvertJob j = add[i];
      if (j.level != b->level || j.slice < b->z || j.slice >= z1) continue;
      const uint32_t jx = j.param[6] & 65535, jy = j.param[6] >> 16, jx1 = jx + (j.param[7] & 65535), jy1 = jy + (j.param[7] >> 16);
      const uint32_t cx = jx > b->x ? jx : b->x, cy = jy > b->y ? jy : b->y, cx1 = least(jx1, x1), cy1 = least(jy1, y1);
      if (cx >= cx1 || cy >= cy1) continue;
      if (cx != jx || cy != jy || cx1 != jx1 || cy1 != jy1) {
        j.param[5] &= ~1u;   // `whole` lets the executor copy past the rectangle's place in the range
        j.param[6] = cx | cy << 16, j.param[7] = (cx1 - cx) | (cy1 - cy) << 16;
      }
      out[(*n)++] = j;
    }
  }
  return *n;
}
