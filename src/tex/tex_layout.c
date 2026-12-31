// Block sizes, level places, tails and metadata sizes follow AMD addrlib (Mesa src/amd/addrlib), Copyright (C) 2007-2024 Advanced Micro
// Devices, Inc., SPDX: MIT.
#include "tex_internal.h"
#include <stdio.h>
#include <string.h>
static const TexEq equations[] = {
#define EQ(mode, d3, samples, e, ...) {mode, d3, samples, e, {__VA_ARGS__}},
#include "tex_equations.inc"
#undef EQ
};
enum { EQS = sizeof equations / sizeof *equations, TARGET = 1, DEPTH = 2, STORAGE = 4, DENY_COLOR = 0x100000, ALLOW_DCC = 0x400000 };
#define DENY_HTILE 0x80000000u
#define UP(v, l) (((v) + (1u << (l)) - 1) >> (l))
static uint32_t most(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static TexErr no(char why[96], const char *what, uint32_t number) {
  if (why) snprintf(why, 96, "%s %u (0x%x)", what, number, number);
  return TEX_REFUSED;
}
static TexErr plane(const TexDesc *d, uint32_t mode, uint32_t bytes, uint32_t block, TexPlane *p, char why[96]) {
  static const uint8_t blocks[32] = {8, 8, 8, 0, 0, 12, 12, 0, 0, 16, 16, 0, 0, 0, 0, 0, 0, 16, 16, 0, 0, 12, 12, 0, 16, 16, 16, 16, 19, 0, 0, 19};
  const uint32_t d3 = d->dimension == 3, thin = mode == 0 || mode == 24 || mode >= 27, thick = d3 && !thin, s = (uint32_t)__builtin_ctz(d->samples);
  const uint32_t e = (uint32_t)__builtin_ctz(bytes), L = blocks[mode], rest = L - e - s, b2 = block / 2;
  memset(p, 0, sizeof *p);
  if (d->dimension == 1 && !thin) return no(why, "1D texture in tile mode", mode);
  if (s && (mode == 0 || !thin)) return no(why, "samples in tile mode", mode);
  if ((mode == 24 || mode == 28) && (block != 1 || e > 3 || (s && e > 2))) return no(why, "element bytes in a depth tile mode", bytes);
  p->eq = TEX_LINEAR;
  for (uint32_t i = 0; mode && i < EQS; i += 5)
    if (equations[i].mode == mode && equations[i].d3 == thick && equations[i].samples == s) { p->eq = i + e; break; }
  if (mode == 26 && d3 && e > 2) return no(why, "3D tile mode 26 with element bytes", bytes); // addrlib has no address for them
  if (mode && p->eq == TEX_LINEAR) return no(why, d3 ? "3D tile mode" : "tile mode", mode);
  p->e = e, p->log2 = L, p->block = block, p->levels = d->levels;
  if (!mode) p->bw = L - e; // a row of 256 bytes, one element high
  else if (thick) {         // 1 KB first, then x, y, z in turn
    static const uint8_t kb[5][3] = {{4, 3, 3}, {3, 3, 3}, {3, 3, 2}, {3, 2, 2}, {2, 2, 2}};
    const uint32_t amp = (L - 10) / 3, r = (L - 10) % 3;
    p->bw = kb[e][0] + amp, p->bh = kb[e][1] + amp + r / 2, p->bd = kb[e][2] + amp + (r != 0);
  } else
    p->bw = (rest + (!(s & 1) || L & 1)) / 2, p->bh = rest - p->bw;
  // the greatest level of a tail, and how many levels one holds
  const uint32_t mw = p->bw - (thick ? L % 3 == 1 : 1), mh = p->bh - (thick && L % 3 == 0), small = (mode == 24 || mode == 28) && e < 2;
  const uint32_t fw = mw - small, fh = mh - (small && !e); // 8- and 16-bit depth enter the tail as 32-bit does
  const uint32_t effective = thick ? L - (L - 8) / 3 : L, held = L == 8 || d->levels == 1 ? 0 : effective < 12 ? 1 + (1u << (effective - 9)) : effective - 4;
  const uint32_t W = UP(d->width, b2), H = UP(d->height, b2), depth = d3 ? d->depth : d->slices;
  p->tail = d->levels;
  uint64_t at = 0;
  for (uint32_t k = 0; k < d->levels; k++) {
    TexLevel *l = &p->level[k];
    const uint32_t pw = UP(W, k), ph = UP(H, k); // places round up; the level's own size rounds down, then up to whole elements
    if (p->tail == d->levels && held && pw <= 1u << fw && ph <= 1u << fh && d->levels - k <= held) p->tail = k, at = 1ull << L;
    l->pitch = UP(pw, p->bw), l->w = UP(most(d->width >> k, 1), b2), l->h = UP(most(d->height >> k, 1), b2);
    l->d = d3 ? most(d->depth >> k, 1) : d->slices;
    l->bytes = (uint64_t)l->pitch * UP(ph, p->bh) << L;
    if (k >= p->tail) { // its place in the tail's block: bits 8 and up of its offset go to y and x in turn
      static const uint8_t flat[5][2] = {{4, 4}, {4, 3}, {3, 3}, {3, 2}, {2, 2}}, deep[5][2] = {{3, 2}, {2, 2}, {2, 2}, {2, 1}, {1, 1}};
      const uint32_t i = held - 1 - (k - p->tail), o = i > 6 ? 16u << i : i << 8;
      uint32_t x = 0, y = 0;
      for (uint32_t b = 0; b < 6; b++) x |= (o >> (9 + 2 * b) & 1) << b, y |= (o >> (8 + 2 * b) & 1) << b;
      if (L & 1) { const uint32_t t = x; x = y, y = t; if (e & 1) y = y << 1 | (x & 1), x >>= 1; }
      l->tx = x << (thick ? deep : flat)[e][0], l->ty = y << (thick ? deep : flat)[e][1];
      const uint32_t tw = most((1u << mw) >> (k - p->tail), 1u << (thick ? deep : flat)[e][0]), th = most((1u << mh) >> (k - p->tail), 1u << (thick ? deep : flat)[e][1]);
      l->pitch = 1, l->bytes = 1ull << L, l->row = tw << e, l->in_tail = o, l->tail_bytes = ((uint64_t)tw * th) << e;
    }
  }
  for (uint32_t k = p->tail; k--;) p->level[k].base = at, at += p->level[k].bytes;
  p->slab = at, p->slabs = UP(depth, p->bd), p->bytes = at * p->slabs;
  return TEX_OK;
}
// A metadata plane: blocks of 1 << size bytes, each for 1 << w by 1 << h texels.
static uint64_t meta(const TexDesc *d, const TexPlane *p, uint32_t w, uint32_t h, uint32_t size) {
  uint64_t n = p->tail < d->levels;
  for (uint32_t k = 0; k < p->tail; k++) n += (uint64_t)UP(UP(d->width, k), w) * UP(UP(d->height, k), h);
  return n * d->slices << size;
}
TexErr texAll(const TexDesc *d, TexAll *a, char why[96]) {
  memset(a, 0, sizeof *a);
  if (why) why[0] = 0;
  const TexBits f = texBits(d->format);
  if (!f.bytes) return no(why, "format", d->format);
  const uint32_t big = most(d->width, most(d->height, d->dimension == 3 ? d->depth : 1)), d3 = d->dimension == 3;
  if (d->dimension < 1 || d->dimension > 3 || !d->width || !d->height || !d->depth || !d->levels || !d->slices || big > 16384 || d->slices > 16384 ||
      d->levels > 15 || big >> (d->levels - 1) == 0 || (d->dimension == 1 && d->height != 1) || (d3 ? d->slices != 1 : d->depth != 1) ||
      (d->samples != 1 && d->samples != 2 && d->samples != 4 && d->samples != 8) || (d->samples > 1 && (d->dimension != 2 || d->levels > 1 || f.block > 1)) ||
      (uint64_t)d->levels * d->slices > TEX_MAX_SUB || (f.block > 1 && d->dimension == 1)) {
    if (why) snprintf(why, 96, "not a texture: %uD %ux%ux%u, %u levels, %u slices, %u samples", d->dimension, d->width, d->height, d->depth, d->levels, d->slices, d->samples);
    return TEX_E_DESC;
  }
  uint32_t mode = d->mode;
  if (mode == TEX_MODE_NONE) {
    if (!(d->flags & (TARGET | DEPTH | STORAGE))) return no(why, "no tile mode given for a sampled texture of format", d->format);
    mode = d->flags & DEPTH ? 24 : 27;
  }
  if (mode > 31) return no(why, "tile mode", mode);
  if (d->flags & DEPTH && mode != 24) return no(why, "depth target in tile mode", mode);
  TexErr err = plane(d, mode, f.bytes, f.block, &a->plane[0], why);
  if (err) return err;
  a->planes = 1, a->mode = mode, a->d3 = d3, a->align = 1ull << a->plane[0].log2;
  uint64_t end = a->plane[0].bytes;
  if (f.stencil) {
    if ((err = plane(d, mode, 1, 1, &a->plane[1], why))) return err;
    a->planes = 2, a->plane[1].at = align_up(end, a->align), end = a->plane[1].at + a->plane[1].bytes;
  }
  const uint32_t e = a->plane[0].e, color = !d3 && mode == 27 && d->flags & TARGET && f.block == 1 && !f.stencil;
  if (mode == 24 && d->flags & DEPTH && !(d->flags & DENY_HTILE)) { // a word per 8 x 8 texels, before the data
    if (d3) return no(why, "HTILE of a 3D texture, flags", d->flags);
    const uint64_t b = meta(d, &a->plane[0], 10, 10, 16);
    a->nmeta = 1, a->meta_at[0] = 0, a->meta_bytes[0] = b;
    for (uint32_t i = 0; i < a->planes; i++) a->plane[i].at += b;
    end += b;
  } else if (color && d->flags & ALLOW_DCC) { // a key per 256 bytes
    const uint32_t l = 21 - e;
    uint64_t db = meta(d, &a->plane[0], (l + 1) / 2, l / 2, 13);
    if (d->samples > 1) db = align_up(db * d->samples, 65536);
    a->nmeta = 1, a->meta_at[0] = align_up(end, 65536), a->meta_bytes[0] = db;
    end = a->meta_at[0] + a->meta_bytes[0], a->align = 65536;
  } else if (color && !(d->flags & DENY_COLOR)) { // CMASK: 4 bits per 8 x 8 texels (+ FMASK for MSAA)
    if (e <= 3) {
      a->meta_at[a->nmeta] = align_up(end, 8192);
      a->meta_bytes[a->nmeta] = meta(d, &a->plane[0], 10, 10, 13);
      end = a->meta_at[a->nmeta] + a->meta_bytes[a->nmeta];
      a->nmeta++;
    }
    if (d->samples > 1) {
      uint32_t fbpp = d->samples == 2 ? 1u : d->samples == 4 ? 2u : 4u;
      a->meta_at[a->nmeta] = align_up(end, 65536);
      a->meta_bytes[a->nmeta] = align_up((uint64_t)d->width * d->height * d->slices * fbpp, 65536);
      end = a->meta_at[a->nmeta] + a->meta_bytes[a->nmeta];
      a->nmeta++;
      if (a->align < 65536) a->align = 65536;
    }
  }
  a->bytes = end;
  return TEX_OK;
}
TexErr texLayout(const TexDesc *d, TexLayout *out, char why[96]) {
  TexAll a;
  memset(out, 0, sizeof *out);
  const TexErr err = texAll(d, &a, why);
  if (err) return err;
  *out = (TexLayout){.bytes = a.bytes, .align = a.align, .nsub = d->levels * d->slices, .plane_count = a.planes,
      .plane_offset = {a.plane[0].at, a.plane[1].at}, .block_bytes = 1u << a.plane[0].log2, .tail_level = a.plane[0].tail, .mode = a.mode};
  return TEX_OK;
}
static const TexLevel *level(const TexDesc *d, const TexAll *a, uint32_t plane, uint32_t sub, uint32_t *slice) {
  if (plane >= a->planes || sub >= d->levels * d->slices) return NULL;
  *slice = sub / d->levels;
  return &a->plane[plane].level[sub % d->levels];
}
TexErr texSub(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, TexSub *out) {
  TexAll a; uint32_t slice, k = sub % most(d->levels, 1);
  (void)l;
  TexErr err = texAll(d, &a, NULL);
  if (err) return err;
  const TexLevel *v = level(d, &a, plane, sub, &slice);
  if (!v) return TEX_E_DESC;
  const TexPlane *p = &a.plane[plane];
  const uint32_t tail = k >= p->tail, e = p->e;
  const uint64_t base = p->at + slice * p->slab;
  uint64_t bytes = v->bytes, span = v->bytes;
  if (p->bd) { // a thick volume's level lies in several slabs, whole chains apart; the library counts its own padded box
    const uint32_t d3 = UP(d->depth, k), unit = e < 2 ? 3 : 2; // a tail: the share of the block that its depth takes, 256-byte boxes of 1 << unit depths
    span += (uint64_t)(UP(v->d, p->bd) - 1) * p->slab;
    bytes = tail ? (1ull << p->log2 >> (p->bd - unit)) * UP(d3, unit) : v->bytes * UP(d3, p->bd);
  } else if (a.d3) span += (uint64_t)(v->d - 1) * p->slab, bytes = (tail ? v->tail_bytes : v->bytes) * v->d;
  else if (tail) bytes = v->tail_bytes;
  *out = (TexSub){.offset = base + (tail && !p->bd ? v->in_tail : v->base), .bytes = bytes, .span_offset = base + v->base, .span_bytes = span, .width = most(d->width >> k, 1),
      .height = most(d->height >> k, 1), .depth = a.d3 ? v->d : 1, .row_pitch = tail ? v->row : v->pitch << p->bw << e, .in_tail = tail};
  return TEX_OK;
}
// Exact linear eligibility (tex.h texLinearElig)
const char *texLinReasonName(uint32_t r) {
  static const char *const n[TEX_LIN_REJ_COUNT] = {"ok", "desc", "dim", "mips", "slices", "samples", "mode", "format",
                                                   "layout", "pitch", "align", "pitch_align", "va_align"};
  return r < TEX_LIN_REJ_COUNT ? n[r] : "?";
}
int texLinFormatOk(uint32_t title_format, uint32_t *metal_out) {
  TexFormat f;
  if (metal_out) *metal_out = 0;
  if (texFormat(title_format, &f, NULL) != TEX_OK) return 0;
  const TexBits b = texBits(title_format);
  // Metal 42 (B4G4R4A4) is widened to RGBA8 when renderable (texMetalBacking): its bytes would differ from the guest's.
  // Metal 93 (RGB9E5) is not an ordinary writable colour format.
  if (f.compressed || f.depth || f.stencil || f.planes != 1 || b.block != 1 || b.depth || b.stencil || !f.metal ||
      texMetalBacking(f.metal, 1) != f.metal || f.metal == 93u) return 0;
  if (metal_out) *metal_out = f.metal;
  return 1;
}
static int lin_no(uint32_t *reason_out, uint32_t r) { if (reason_out) *reason_out = r; return r == TEX_LIN_OK; }
int texLinearElig(const TexDesc *d, const TexLayout *l, uint64_t va, uint32_t min_align, uint64_t *out_pitch,
                  uint64_t *out_bytes, uint32_t *reason_out) {
  if (out_pitch) *out_pitch = 0;
  if (out_bytes) *out_bytes = 0;
  if (!d || !l || !d->width || !d->height) return lin_no(reason_out, TEX_LIN_REJ_DESC);
  if (d->dimension != 2) return lin_no(reason_out, TEX_LIN_REJ_DIM);
  if (d->levels != 1) return lin_no(reason_out, TEX_LIN_REJ_MIPS);
  if (d->slices != 1 || d->depth != 1) return lin_no(reason_out, TEX_LIN_REJ_SLICES);
  if (d->samples != 1) return lin_no(reason_out, TEX_LIN_REJ_SAMPLES);
  if (d->mode != 0 || l->mode != 0) return lin_no(reason_out, TEX_LIN_REJ_MODE);   // tiled, or a mode left to resolve
  if (!texLinFormatOk(d->format, NULL)) return lin_no(reason_out, TEX_LIN_REJ_FORMAT);
  TexAll a;
  if (texAll(d, &a, NULL) != TEX_OK) return lin_no(reason_out, TEX_LIN_REJ_DESC);
  const TexPlane *p = &a.plane[0];
  if (a.mode != 0 || p->eq != TEX_LINEAR || a.planes != 1 || a.nmeta || l->plane_count != 1 || l->nsub != 1 ||
      l->plane_offset[0] != 0) return lin_no(reason_out, TEX_LIN_REJ_LAYOUT);
  TexSub s;
  if (texSub(d, l, 0, 0, &s) != TEX_OK || s.offset != 0 || s.in_tail) return lin_no(reason_out, TEX_LIN_REJ_LAYOUT);
  const uint64_t pitch = s.row_pitch, bytes = pitch * d->height;
  if (out_pitch) *out_pitch = pitch;
  if (out_bytes) *out_bytes = bytes;
  // The guest's own footprint must be exactly height rows of pitch bytes, nothing before or after.
  if (bytes != l->bytes || bytes != a.bytes || s.bytes != bytes) return lin_no(reason_out, TEX_LIN_REJ_LAYOUT);
  if (pitch < ((uint64_t)d->width << p->e)) return lin_no(reason_out, TEX_LIN_REJ_PITCH);   // block 1: 1 << e bytes a texel
  if (!min_align || (min_align & (min_align - 1u))) return lin_no(reason_out, TEX_LIN_REJ_ALIGN);
  if (pitch % min_align) return lin_no(reason_out, TEX_LIN_REJ_PITCH_ALIGN);
  if (va % min_align) return lin_no(reason_out, TEX_LIN_REJ_VA_ALIGN);
  return lin_no(reason_out, TEX_LIN_OK);
}
// What the bits of x, y and z add inside a block.
static uint32_t in_block(const TexPlane *p, uint32_t x, uint32_t y, uint32_t z) {
  if (p->eq == TEX_LINEAR) return (x & ((1u << p->bw) - 1)) << p->e;
  const TexEq *q = &equations[p->eq];
  uint32_t v = 0;
  const int nxy = p->log2 <= 8 ? 4 : p->log2 <= 12 ? 8 : p->log2 <= 16 ? 9 : 12;
  for (int i = 0; i < nxy; i++) {
    const uint32_t m = 1u << i;
    if (x & m) v ^= q->axis[0][i];
    if (y & m) v ^= q->axis[1][i];
  }
  if (z) {
    for (int i = 0; i < 8; i++) {
      if (z & (1u << i)) v ^= q->axis[2][i];
    }
  }
  return v;
}
static uint64_t place(const TexPlane *p, const TexLevel *v, uint32_t x, uint32_t y, uint32_t z) {
  x += v->tx, y += v->ty;
  return p->at + (z >> p->bd) * p->slab + v->base + (((uint64_t)(y >> p->bh) * v->pitch + (x >> p->bw)) << p->log2) + in_block(p, x, y, z);
}
uint64_t texTexel(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, uint32_t x, uint32_t y, uint32_t z) {
  TexAll a; uint32_t slice;
  (void)l;
  if (texAll(d, &a, NULL)) return UINT64_MAX;
  const TexLevel *v = level(d, &a, plane, sub, &slice);
  return v && x < v->w && y < v->h && z < (a.d3 ? v->d : 1) ? place(&a.plane[plane], v, x, y, z + slice) : UINT64_MAX;
}
// Rows follow each other, and so do the depths of a volume, each of as many rows.
static TexErr move(const TexDesc *d, uint32_t plane, uint32_t sub, char *rows, size_t row, char *title, int to_title) {
  TexAll a; uint32_t slice;
  const TexErr err = texAll(d, &a, NULL);
  if (err) return err;
  const TexLevel *v = level(d, &a, plane, sub, &slice);
  if (!v || row < (size_t)v->w << a.plane[plane].e) return TEX_E_DESC;
  const TexPlane *p = &a.plane[plane];
  const size_t n = (size_t)1 << p->e;
  uint32_t xs[16384];
  for (uint32_t x = 0; x < v->w; x++) xs[x] = in_block(p, x + v->tx, 0, 0);
  for (uint32_t z = 0; z < (a.d3 ? v->d : 1); z++)
    for (uint32_t y = 0; y < v->h; y++, rows += row) {
      const uint32_t ty = y + v->ty, yz = in_block(p, 0, ty, z + slice);
      char *blocks = title + p->at + ((z + slice) >> p->bd) * p->slab + v->base + ((uint64_t)(ty >> p->bh) * v->pitch << p->log2);
      for (uint32_t x = 0; x < v->w; x++) {
        char *t = blocks + ((uint64_t)((x + v->tx) >> p->bw) << p->log2) + (xs[x] ^ yz), *r = rows + x * n;
        memcpy(to_title ? t : r, to_title ? r : t, n);
      }
    }
  return TEX_OK;
}
TexErr texTile(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, const void *linear, size_t row_bytes, void *title_bytes) {
  (void)l;
  return move(d, plane, sub, (char *)(uintptr_t)linear, row_bytes, title_bytes, 1);
}
TexErr texUntile(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, const void *title_bytes, void *linear, size_t row_bytes) {
  (void)l;
  return move(d, plane, sub, linear, row_bytes, (char *)(uintptr_t)title_bytes, 0);
}
// jobs: rectangles of blocks that a range of bytes touches.
// Production upload jobs come from tex_jobs.rs emit_jobs_ex, which splits a partial
// job of a proven BC family into exact pieces (whole | XN_CONV_P5_LBLOCK). texJobs gives the uncropped bounding rectangles
// that tests/unit/test_bc_exact_rect.c checks those pieces against (and the Rust jobs with exact off, job for job).
void texJobs(const TexAll *a, uint64_t va, uint64_t lo, uint64_t hi, int to_title, TexPut put, void *ctx) {
  for (uint32_t n = 0; n < a->planes; n++) {
    const TexPlane *p = &a->plane[n];
    if (hi <= p->at || lo >= p->at + p->bytes) continue;
    const uint64_t first = lo > p->at ? (lo - p->at) / p->slab : 0;
    for (uint64_t s = first; s < p->slabs && p->at + s * p->slab < hi; s++)
      for (uint32_t k = 0; k < p->levels; k++) {
        const TexLevel *v = &p->level[k];
        const uint64_t from = p->at + s * p->slab + v->base, l = lo > from ? lo : from, h = hi < from + v->bytes ? hi : from + v->bytes;
        if (l >= h) continue;
        uint32_t x0 = 0, y0 = 0, x1 = v->w, y1 = v->h, whole = l == from && h == from + v->bytes;
        if (k < p->tail) {
          const uint64_t b0 = (l - from) >> p->log2, b1 = (h - 1 - from) >> p->log2;
          const uint32_t r0 = (uint32_t)(b0 / v->pitch), r1 = (uint32_t)(b1 / v->pitch);
          y0 = r0 << p->bh, y1 = y1 < (r1 + 1) << p->bh ? y1 : (r1 + 1) << p->bh;
          if (r0 == r1) x0 = (uint32_t)(b0 % v->pitch) << p->bw, x1 = x1 < ((uint32_t)(b1 % v->pitch) + 1) << p->bw ? x1 : ((uint32_t)(b1 % v->pitch) + 1) << p->bw;
          if (x0 >= x1 || y0 >= y1) continue; // padding
          const uint64_t block = (1ull << p->log2) - 1; // whole: full blocks, of one row or of full rows
          whole |= !((l - from) & block) && !((h - from) & block) && (r0 == r1 || (b0 % v->pitch == 0 && b1 % v->pitch == v->pitch - 1));
        }
        for (uint32_t z = (uint32_t)s << p->bd; z < ((uint32_t)s + 1) << p->bd && z < v->d; z++) {
          const int64_t base = (int64_t)(from - l);
          TexJob j = {.kernel = p->e, .level = (uint16_t)k, .slice = (uint16_t)z, .to_title = (uint16_t)to_title, .va = va + l, .bytes = h - l,
              .param = {p->eq | p->log2 << 8 | p->bw << 13 | p->bh << 18 | p->bd << 22, v->pitch, v->tx | v->ty << 16, (uint32_t)base, (uint32_t)((uint64_t)base >> 32),
                        whole | (a->planes > 1 ? n + 1 : 0) << 1 | a->d3 << 3 | (uint32_t)(p->block > 1) << 4, x0 | y0 << 16, (x1 - x0) | (y1 - y0) << 16}};
          put(ctx, &j);
        }
      }
  }
}
// A thick tiled volume stores several Z slices in one byte range. Prove
// disjointness with bits of the in-block address controlled exclusively by
// Z. Equal bases cancel, and the block index adds only above these bits.
// Keep the proof within a 64 KiB page offset even for aliased mappings.
int texSeparateVolumeSlices(const TexJob *a, const TexJob *b) {
  if (!a->to_title || !b->to_title || a->src_kind || b->src_kind ||
      a->va != b->va || a->bytes != b->bytes || a->kernel != b->kernel ||
      a->slice == b->slice || !(a->param[5] & b->param[5] & 8u) ||
      a->param[0] != b->param[0] || a->param[3] != b->param[3] || a->param[4] != b->param[4]) return 0;
  uint32_t eq = a->param[0] & 255u, log2 = (a->param[0] >> 8) & 31u;
  if (eq >= EQS || !equations[eq].d3 || a->kernel != equations[eq].e || log2 < a->kernel || log2 > 16) return 0;
  const TexEq *q = &equations[eq];
  uint32_t mask = (1u << log2) - 1u, delta = 0;
  for (int i = 0; i < 12; ++i) mask &= ~(q->axis[0][i] | q->axis[1][i]);
  for (int i = 0; i < 8; ++i)
    if ((a->slice ^ b->slice) & (1u << i)) delta ^= q->axis[2][i];
  // Equations encode element-aligned offsets, so unequal offsets cannot
  // partially overlap. Cropping by j.bytes only removes writes.
  return (delta & mask) != 0;
}
// the kernels: both directions, bits only. They read the same equations.
static const char source[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct Eq { uint ax[12]; uint ay[12]; uint az[8]; };\n"
"static_assert(sizeof(Eq) == 128, \"Eq size\");\n"
"constant Eq equations[] = {\n"
#define EQ(mode, d3, samples, e, ...) "{" #__VA_ARGS__ "},\n"
#include "tex_equations.inc"
#undef EQ
"};\n"
"static inline uint swiz_xy_lo3(constant Eq &e, uint x, uint y) {\n"
"  uint in = 0u;\n"
"  in ^= (x & 1u) ? e.ax[0] : 0u;\n"
"  in ^= (x & 2u) ? e.ax[1] : 0u;\n"
"  in ^= (x & 4u) ? e.ax[2] : 0u;\n"
"  in ^= (y & 1u) ? e.ay[0] : 0u;\n"
"  in ^= (y & 2u) ? e.ay[1] : 0u;\n"
"  in ^= (y & 4u) ? e.ay[2] : 0u;\n"
"  return in;\n"
"}\n"
"static inline uint swiz_xy_hi(constant Eq &e, uint x, uint y, uint log2) {\n"
"  uint in = 0u;\n"
"  in ^= (x & 8u) ? e.ax[3] : 0u;\n"
"  in ^= (y & 8u) ? e.ay[3] : 0u;\n"
"  if (log2 > 8u) {\n"
"    in ^= (x & 16u) ? e.ax[4] : 0u;\n"
"    in ^= (x & 32u) ? e.ax[5] : 0u;\n"
"    in ^= (x & 64u) ? e.ax[6] : 0u;\n"
"    in ^= (x & 128u) ? e.ax[7] : 0u;\n"
"    in ^= (y & 16u) ? e.ay[4] : 0u;\n"
"    in ^= (y & 32u) ? e.ay[5] : 0u;\n"
"    in ^= (y & 64u) ? e.ay[6] : 0u;\n"
"    in ^= (y & 128u) ? e.ay[7] : 0u;\n"
"    if (log2 > 12u) {\n"
"      in ^= (x & 256u) ? e.ax[8] : 0u;\n"
"      in ^= (y & 256u) ? e.ay[8] : 0u;\n"
"      if (log2 > 16u) {\n"
"        in ^= (x & 512u) ? e.ax[9] : 0u;\n"
"        in ^= (x & 1024u) ? e.ax[10] : 0u;\n"
"        in ^= (x & 2048u) ? e.ax[11] : 0u;\n"
"        in ^= (y & 512u) ? e.ay[9] : 0u;\n"
"        in ^= (y & 1024u) ? e.ay[10] : 0u;\n"
"      }\n"
"    }\n"
"  }\n"
"  return in;\n"
"}\n"
"static inline uint swiz_xy(constant Eq &e, uint x, uint y, uint log2) {\n"
"  return swiz_xy_lo3(e, x, y) ^ swiz_xy_hi(e, x, y, log2);\n"
"}\n"
"static inline uint swiz_z(constant Eq &e, uint z) {\n"
"  uint in = 0u;\n"
"  if (z) {\n"
"    in ^= (z & 1u) ? e.az[0] : 0u;\n"
"    in ^= (z & 2u) ? e.az[1] : 0u;\n"
"    in ^= (z & 4u) ? e.az[2] : 0u;\n"
"    in ^= (z & 8u) ? e.az[3] : 0u;\n"
"    in ^= (z & 16u) ? e.az[4] : 0u;\n"
"    in ^= (z & 32u) ? e.az[5] : 0u;\n"
"    in ^= (z & 64u) ? e.az[6] : 0u;\n"
"    in ^= (z & 128u) ? e.az[7] : 0u;\n"
"  }\n"
"  return in;\n"
"}\n"
"struct Job { uint kernel_, texture; ushort level, slice, to_title, src_kind; ulong va, bytes; uint p[8]; };\n"
"template <typename T>\n"
"kernel void convert(constant Job &j [[buffer(0)]], device T *rows [[buffer(1)]], device uchar *title [[buffer(2)]], uint2 g [[thread_position_in_grid]]) {\n"
"  const uint p0 = j.p[0];\n"
"  const uint eq = p0 & 255u, log2 = (p0 >> 8) & 31u, bw = (p0 >> 13) & 31u, bh = (p0 >> 18) & 15u;\n"
"  const uint x_off = (j.p[6] & 65535u) + (j.p[2] & 65535u);\n"
"  const uint y_off = (j.p[6] >> 16) + (j.p[2] >> 16);\n"
"  const ulong base_at = (ulong(j.p[4]) << 32) | j.p[3];\n"
"  const uint pitch = j.p[1], w = j.p[7] & 65535u;\n"
"  const uint x = g.x + x_off, y = g.y + y_off;\n"
"  uint in;\n"
"  if (eq == 255u) {\n"
"    in = (x & ((1u << bw) - 1u)) * uint(sizeof(T));\n"
"  } else {\n"
"    constant Eq &e = equations[eq];\n"
"    const uint z_in = swiz_z(e, uint(j.slice));\n"
"    in = z_in ^ swiz_xy(e, x, y, log2);\n"
"  }\n"
"  const ulong at = base_at + (((ulong(y >> bh) * pitch) + (x >> bw)) << log2) + in;\n"
"  if (at >= j.bytes) return; // also what lies before the range: it wraps\n"
"  device T *t = (device T *)(title + at), *r = rows + ulong(g.y) * w + g.x;\n"
"  if (j.to_title) *t = *r; else *r = *t;\n"
"}\n"
"#define K(n, T) template [[host_name(\"tex_convert_\" #n)]] kernel void convert<T>(constant Job &, device T *, device uchar *, uint2);\n"
"K(1, uchar) K(2, ushort) K(4, uint) K(8, uint2) K(16, uint4)\n"
"static inline uint4 pack_u4(uchar v)  { return uint4(uint(v), 0u, 0u, 0u); }\n"
"static inline uint4 pack_u4(ushort v) { return uint4(uint(v), 0u, 0u, 0u); }\n"
"static inline uint4 pack_u4(uint v)   { return uint4(v, 0u, 0u, 0u); }\n"
"static inline uint4 pack_u4(uint2 v)  { return uint4(v.x, v.y, 0u, 0u); }\n"
"static inline uint4 pack_u4(uint4 v)  { return v; }\n"
"template <typename T>\n"
"kernel void convert_write(constant Job &j [[buffer(0)]], device uchar *title [[buffer(1)]], texture2d<uint, access::write> dst [[texture(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  const uint w = j.p[7] & 65535u, h = j.p[7] >> 16;\n"
"  if (g.x >= w || g.y >= h) return;\n"
"  const uint x0 = j.p[6] & 65535u, y0 = j.p[6] >> 16;\n"
"  const uint dx = x0 + g.x, dy = y0 + g.y;\n"
"  if (dx >= dst.get_width() || dy >= dst.get_height()) return;\n"
"  const uint p0 = j.p[0];\n"
"  const uint eq = p0 & 255u, log2 = (p0 >> 8) & 31u, bw = (p0 >> 13) & 31u, bh = (p0 >> 18) & 15u;\n"
"  const uint x_off = x0 + (j.p[2] & 65535u);\n"
"  const uint y_off = y0 + (j.p[2] >> 16);\n"
"  const ulong base_at = (ulong(j.p[4]) << 32) | j.p[3];\n"
"  const uint pitch = j.p[1];\n"
"  const uint x = g.x + x_off, y = g.y + y_off;\n"
"  uint in;\n"
"  if (eq == 255u) {\n"
"    in = (x & ((1u << bw) - 1u)) * uint(sizeof(T));\n"
"  } else {\n"
"    constant Eq &e = equations[eq];\n"
"    const uint z_in = swiz_z(e, uint(j.slice));\n"
"    in = z_in ^ swiz_xy(e, x, y, log2);\n"
"  }\n"
"  const ulong at = base_at + (((ulong(y >> bh) * pitch) + (x >> bw)) << log2) + in;\n"
"  if (at >= j.bytes) return;\n"
"  dst.write(pack_u4(*(device T *)(title + at)), uint2(dx, dy));\n"
"}\n"
"#define KW(n, T) template [[host_name(\"tex_convert_write_\" #n)]] kernel void convert_write<T>(constant Job &, device uchar *, texture2d<uint, access::write>, uint2);\n"
"KW(1, uchar) KW(2, ushort) KW(4, uint) KW(8, uint2) KW(16, uint4)\n"
"struct BatchItem { Job j; device uchar *rows; device uchar *title; uint tg_end, tg_w, quad, pad; };\n"
"static_assert(sizeof(BatchItem) == 96, \"BatchItem size\");\n"
"kernel void tex_convert_batch(constant uint4 &hdr [[buffer(0)]], constant BatchItem *items [[buffer(1)]], uint2 tgid2 [[threadgroup_position_in_grid]], uint2 tid [[thread_position_in_threadgroup]]) {\n"
"  const uint tgid = tgid2.y * hdr.y + tgid2.x;\n"
"  if (tgid >= hdr.z) return;\n"
"  uint lo = 0u, hi = hdr.x;\n"
"  while (lo < hi) { uint mid = (lo + hi) >> 1; if (items[mid].tg_end <= tgid) lo = mid + 1u; else hi = mid; }\n"
"  if (lo >= hdr.x) return;\n"
"  constant BatchItem &it = items[lo];\n"
"  const uint local_tg = tgid - (lo ? items[lo - 1u].tg_end : 0u);\n"
"  const uint tgy = local_tg / it.tg_w;\n"
"  const uint tgx = local_tg - tgy * it.tg_w;\n"
"  const uint w = it.j.p[7] & 65535u, h = it.j.p[7] >> 16;\n"
"  // R85-5 (XNATIVE_CONV_MERGE): pad = the row pitch (blocks) of a merged group's scratch image; 0 = this item's own w.\n"
"  const uint rp = it.pad ? it.pad : w;\n"
"  const uint p0 = it.j.p[0];\n"
"  const uint eq = p0 & 255u, log2 = (p0 >> 8) & 31u, bw = (p0 >> 13) & 31u, bh = (p0 >> 18) & 15u;\n"
"  const uint x_off = (it.j.p[6] & 65535u) + (it.j.p[2] & 65535u);\n"
"  const uint y_off = (it.j.p[6] >> 16) + (it.j.p[2] >> 16);\n"
"  const ulong base_at = (ulong(it.j.p[4]) << 32) | it.j.p[3];\n"
"  const uint pitch = it.j.p[1], ksh = it.j.kernel_;\n"
"  // Aligned 16x16 BC import. The four addresses differ only in bit\n"
"  // three of X and Y. XOR distributes over the tiled address equation.\n"
"  if (it.quad) {\n"
"    constant Eq &e = equations[eq];\n"
"    uint gx = (tgx << 4) + tid.x, gy = (tgy << 4) + tid.y;\n"
"    uint x = gx + x_off, y = gy + y_off;\n"
"    ulong tile = base_at + (((ulong(y >> bh) * pitch) + (x >> bw)) << log2);\n"
"    uint first = swiz_z(e, uint(it.j.slice)) ^ swiz_xy(e, x, y, log2);\n"
"    #pragma unroll\n"
"    for (uint q = 0; q < 4; ++q) {\n"
"      uint dx = (q & 1u) << 3, dy = (q & 2u) << 2;\n"
"      ulong at = tile + (first ^ (dx ? e.ax[3] : 0u) ^ (dy ? e.ay[3] : 0u));\n"
"      if (at < it.j.bytes) {\n"
"        device uchar *src = it.title + at;\n"
"        device uchar *dst = it.rows + ((ulong(gy + dy) * rp + gx + dx) << ksh);\n"
"        if (ksh == 3u) *(device uint2 *)dst = *(device uint2 *)src;\n"
"        else *(device uint4 *)dst = *(device uint4 *)src;\n"
"      }\n"
"    }\n"
"    return;\n"
"  }\n"
"  // Uniform across the entire 8x8 threadgroup (scalar ALU on Apple Silicon): precompute swiz_z + upper bits of swiz_xy.\n"
"  const uint x_base = (tgx << 3) + x_off, y_base = (tgy << 3) + y_off;\n"
"  const bool aligned8 = ((x_off | y_off) & 7u) == 0u;\n"
"  uint tile_in = 0u;\n"
"  if (eq != 255u) {\n"
"    constant Eq &e = equations[eq];\n"
"    tile_in = swiz_z(e, uint(it.j.slice));\n"
"    if (aligned8) tile_in ^= swiz_xy_hi(e, x_base, y_base, log2);\n"
"  }\n"
"  const uint gx = (tgx << 3) + tid.x, gy = (tgy << 3) + tid.y;\n"
"  if (gx >= w || gy >= h) return;\n"
"  const uint x = x_base + tid.x, y = y_base + tid.y;\n"
"  uint in;\n"
"  if (eq == 255u) {\n"
"    in = (x & ((1u << bw) - 1u)) << ksh;\n"
"  } else {\n"
"    constant Eq &e = equations[eq];\n"
"    in = aligned8 ? (tile_in ^ swiz_xy_lo3(e, tid.x, tid.y)) : (tile_in ^ swiz_xy(e, x, y, log2));\n"
"  }\n"
"  const ulong at = base_at + (((ulong(y >> bh) * pitch) + (x >> bw)) << log2) + in;\n"
"  if (at >= it.j.bytes) return;\n"
"  device uchar *t = it.title + at, *r = it.rows + ((ulong(gy) * rp + gx) << ksh);\n"
"  const bool to_title = it.j.to_title != 0u;\n"
"  switch (ksh) {\n"
"    case 0: if (to_title) *t = *r; else *r = *t; break;\n"
"    case 1: if (to_title) *(device ushort *)t = *(device ushort *)r; else *(device ushort *)r = *(device ushort *)t; break;\n"
"    case 2: if (to_title) *(device uint *)t = *(device uint *)r; else *(device uint *)r = *(device uint *)t; break;\n"
"    case 3: if (to_title) *(device uint2 *)t = *(device uint2 *)r; else *(device uint2 *)r = *(device uint2 *)t; break;\n"
"    case 4: if (to_title) *(device uint4 *)t = *(device uint4 *)r; else *(device uint4 *)r = *(device uint4 *)t; break;\n"
"  }\n"
"}\n";
const char *texKernelSource(void) { return source; }
// For include/tex_rt.h: the plane's layout and equation row, read from texAll.
#include "tex_rt.h"
TexErr texRtPlane(const TexDesc *d, uint32_t plane, XnRtPlane *out, char why[96]) {
  TexAll a;
  memset(out, 0, sizeof *out);
  const TexErr err = texAll(d, &a, why);
  if (err) return err;
  if (plane >= a.planes) return no(why, "plane", plane);
  const TexPlane *p = &a.plane[plane];
  *out = (XnRtPlane){.at = p->at, .slab = p->slab, .bytes = p->bytes, .eq = p->eq, .e = p->e, .log2 = p->log2, .bw = p->bw, .bh = p->bh,
                     .bd = p->bd, .levels = p->levels, .tail = p->tail, .slabs = p->slabs, .block = p->block, .planes = a.planes, .d3 = a.d3};
  for (uint32_t k = 0; k < p->levels && k < 15; k++) {
    const TexLevel *v = &p->level[k];
    out->lbase[k] = v->base, out->lbytes[k] = v->bytes, out->pitch[k] = v->pitch, out->w[k] = v->w, out->h[k] = v->h, out->d[k] = v->d;
  }
  if (p->eq != TEX_LINEAR) {  // the bits in_block reads: x and y below nxy, z below 8
    const TexEq *q = &equations[p->eq];
    const uint32_t nxy = p->log2 <= 8 ? 4 : p->log2 <= 12 ? 8 : p->log2 <= 16 ? 9 : 12;
    for (uint32_t i = 0; i < 12; i++) out->ax[i] = i < nxy ? q->axis[0][i] : 0, out->ay[i] = i < nxy ? q->axis[1][i] : 0;
    for (uint32_t i = 0; i < 8; i++) out->az[i] = q->axis[2][i];
  }
  return TEX_OK;
}
