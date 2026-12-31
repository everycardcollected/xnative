// Exact pieces of BC uploads against the real layouts, on the CPU. BC1 (8 bytes) and BC3 (16 bytes) textures of modes 9, 10, 17, 18, 25, 26 (64 KiB
// blocks), 31 (SW_VAR_R_X, 512 KiB blocks), 27 and others, with mips, tails, array slices, sizes that are no power of two and clipped levels; every
// 16 KiB-aligned range of up to 8 quarters (mode 31: 64 KiB, up to 10 eighths) from many starts, and random ranges. Checks: with exact pieces off,
// xn_tex_emit_jobs gives the jobs of texJobs; with texUntile as the address map, every live element inside a piece's rectangle has its guest address
// inside the piece's bytes, and every one outside has not; tex_convert_batch (by element, and by 16x16 quads where execUploadQuad allows) with exec's
// preserve and final blit gives the same bytes from the original jobs, from the exact ones and from the plain rule (an element takes the guest's
// bytes if its address is in the range); pieces of neighbouring ranges do not overlap. A range over several block rows becomes a partial first row,
// whole middle rows and a partial last row; pieces smaller than a block only in the modes proven here, whole blocks in any. Pieces carry whole |
// XN_CONV_P5_LBLOCK, partial rows also XN_CONV_P5_LROW. --neg: a piece with mode 27's equation, and a mode 31 piece of a block other than (0, 0)
// without that block's XOR, must change bytes.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tex_internal.h"
#include "xn_ra.h"
#include "exec_upload.h"
#include "exec_conv_merge.h"

typedef struct { uint32_t ax[12], ay[12], az[8]; } KEq;
static const KEq keqs[] = {
#define EQ(mode, d3, samples, e, ...) {__VA_ARGS__},
#include "tex_equations.inc"
#undef EQ
};
static const uint32_t NKEQ = (uint32_t)(sizeof keqs / sizeof keqs[0]);

static uint64_t g_fail, g_checked_elems, g_ranges, g_cropped, g_quad_jobs, g_layouts, g_layouts31, g_cropped31;
static uint64_t g_lrow_pieces, g_mrow_l12, g_mrow_l8, g_pairs;
_Static_assert(EXEC_CONV_P5_LBLOCK == XN_CONV_P5_LBLOCK && EXEC_CONV_P5_LROW == XN_CONV_P5_LROW, "exec / RA param[5] bits");
static int g_neg;
#define FAIL(...) do { if (g_fail++ < 8) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static uint64_t rng_state = 0x243f6a8885a308d3ull;
static uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

// the tex_convert_batch MSL, mirrored (tex_layout.c source[])
static uint32_t swiz_xy(const KEq *e, uint32_t x, uint32_t y, uint32_t log2) {
  uint32_t in = 0;
  for (int i = 0; i < 4; i++) { if (x & (1u << i)) in ^= e->ax[i]; if (y & (1u << i)) in ^= e->ay[i]; }
  if (log2 > 8u) {
    for (int i = 4; i < 8; i++) { if (x & (1u << i)) in ^= e->ax[i]; if (y & (1u << i)) in ^= e->ay[i]; }
    if (log2 > 12u) {
      if (x & 256u) in ^= e->ax[8];
      if (y & 256u) in ^= e->ay[8];
      if (log2 > 16u) {
        for (int i = 9; i < 12; i++) if (x & (1u << i)) in ^= e->ax[i];
        for (int i = 9; i < 11; i++) if (y & (1u << i)) in ^= e->ay[i];
      }
    }
  }
  return in;
}
static uint32_t swiz_z(const KEq *e, uint32_t z) {
  uint32_t in = 0;
  for (int i = 0; i < 8; i++) if (z & (1u << i)) in ^= e->az[i];
  return in;
}
typedef struct { uint8_t *img; uint32_t w, h; } Img;   // a (level, slice) image of w x h elements
// One job: preserve (whole 0), convert into scratch (poison 0xA5 first), blit the live part of the rect.
static void sim_job(const GpuConvertJob *j, uint64_t va0, const uint8_t *guest, Img *im, int quad_ok) {
  const uint32_t *p = j->param;
  const uint32_t eb = 1u << j->kernel, x0 = p[6] & 65535u, y0 = p[6] >> 16, w = p[7] & 65535u, h = p[7] >> 16;
  const uint32_t eq = p[0] & 255u, log2 = (p[0] >> 8) & 31u, bw = (p[0] >> 13) & 31u, bh = (p[0] >> 18) & 15u;
  const uint32_t xo = x0 + (p[2] & 65535u), yo = y0 + (p[2] >> 16), pitch = p[1];
  const uint64_t base = ((uint64_t)p[4] << 32) | p[3];
  uint8_t *s = malloc((size_t)w * h * eb + 16);
  memset(s, 0xa5, (size_t)w * h * eb);
  if (!(p[5] & 1u))
    for (uint32_t gy = 0; gy < h; gy++)
      for (uint32_t gx = 0; gx < w; gx++)
        if (x0 + gx < im->w && y0 + gy < im->h) memcpy(s + ((size_t)gy * w + gx) * eb, im->img + ((size_t)(y0 + gy) * im->w + x0 + gx) * eb, eb);
  const KEq *e = eq < NKEQ ? &keqs[eq] : NULL;
  if (quad_ok && execUploadQuad(j) && e) {   // the 16x16 quad walk (it never bounds-checks gx < w: w % 16 == 0)
    g_quad_jobs++;
    for (uint32_t tgy = 0; tgy < (h + 7u) >> 4; tgy++)
      for (uint32_t tgx = 0; tgx < (w + 7u) >> 4; tgx++)
        for (uint32_t ty = 0; ty < 8; ty++)
          for (uint32_t tx = 0; tx < 8; tx++) {
            const uint32_t gx = (tgx << 4) + tx, gy = (tgy << 4) + ty, x = gx + xo, y = gy + yo;
            const uint64_t tile = base + ((((uint64_t)(y >> bh) * pitch) + (x >> bw)) << log2);
            const uint32_t first = swiz_z(e, j->slice) ^ swiz_xy(e, x, y, log2);
            for (uint32_t q = 0; q < 4; q++) {
              const uint32_t dx = (q & 1u) << 3, dy = (q & 2u) << 2;
              const uint64_t at = tile + (first ^ (dx ? e->ax[3] : 0u) ^ (dy ? e->ay[3] : 0u));
              if (at < j->bytes) {
                if (gy + dy >= h || gx + dx >= w) { FAIL("quad wrote past the rect"); continue; }
                memcpy(s + ((size_t)(gy + dy) * w + gx + dx) * eb, guest + (j->va - va0) + at, eb);
              }
            }
          }
  } else {
    for (uint32_t gy = 0; gy < h; gy++)
      for (uint32_t gx = 0; gx < w; gx++) {
        const uint32_t x = gx + xo, y = gy + yo;
        const uint32_t in = eq == 255u ? (x & ((1u << bw) - 1u)) << j->kernel : swiz_z(e, j->slice) ^ swiz_xy(e, x, y, log2);
        const uint64_t at = base + ((((uint64_t)(y >> bh) * pitch) + (x >> bw)) << log2) + in;
        if (at < j->bytes) memcpy(s + ((size_t)gy * w + gx) * eb, guest + (j->va - va0) + at, eb);
      }
  }
  for (uint32_t gy = 0; gy < h; gy++)
    for (uint32_t gx = 0; gx < w; gx++)
      if (x0 + gx < im->w && y0 + gy < im->h) memcpy(im->img + ((size_t)(y0 + gy) * im->w + x0 + gx) * eb, s + ((size_t)gy * w + gx) * eb, eb);
  free(s);
}

// a layout under test
typedef struct {
  TexDesc d;
  TexAll a;
  uint32_t eb, nsub;
  uint64_t **addr;   // [sub] -> per live element: its stor-relative address (texUntile of an offset-filled image)
  uint32_t *lw, *lh; // [sub] element dims
  uint8_t *guest;
} Lay;
static void lay_free(Lay *L) {
  for (uint32_t s = 0; s < L->nsub; s++) free(L->addr[s]);
  free(L->addr); free(L->lw); free(L->lh); free(L->guest);
}
static int lay_make(Lay *L, uint32_t fmt, uint32_t mode, uint32_t w, uint32_t h, uint32_t levels, uint32_t slices) {
  memset(L, 0, sizeof *L);
  L->d = (TexDesc){.format = fmt, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = levels, .slices = slices, .samples = 1, .mode = mode};
  char why[96];
  if (texAll(&L->d, &L->a, why) != TEX_OK || L->a.planes != 1 || L->a.bytes > (64u << 20)) return 0;
  L->eb = 1u << L->a.plane[0].e;
  L->nsub = levels * slices;
  L->addr = calloc(L->nsub, sizeof *L->addr);
  L->lw = calloc(L->nsub, sizeof *L->lw);
  L->lh = calloc(L->nsub, sizeof *L->lh);
  uint64_t *title = malloc(L->a.bytes);
  for (uint64_t o = 0; o < L->a.bytes; o += 8) title[o / 8] = o;
  TexLayout tl;
  texLayout(&L->d, &tl, why);
  for (uint32_t sub = 0; sub < L->nsub; sub++) {
    const TexLevel *v = &L->a.plane[0].level[sub % levels];
    L->lw[sub] = v->w, L->lh[sub] = v->h;
    uint8_t *lin = malloc((size_t)v->w * v->h * L->eb);
    if (texUntile(&L->d, &tl, 0, sub, title, lin, (size_t)v->w * L->eb) != TEX_OK) { free(lin); free(title); return 0; }
    L->addr[sub] = malloc((size_t)v->w * v->h * sizeof(uint64_t));
    for (size_t i = 0; i < (size_t)v->w * v->h; i++) memcpy(&L->addr[sub][i], lin + i * L->eb, 8);
    free(lin);
  }
  free(title);
  L->guest = malloc(L->a.bytes + 16);
  for (uint64_t i = 0; i < L->a.bytes + 16; i++) L->guest[i] = (uint8_t)rnd();
  return 1;
}

typedef struct { GpuConvertJob j[512]; uint32_t n; } JobBuf;
static void put_c(void *ctx, TexJob *j) { JobBuf *b = ctx; if (b->n < 512) b->j[b->n++] = *j; }
static uint32_t rust_jobs(const Lay *L, uint64_t va0, uint64_t lo, uint64_t hi, int exact, GpuConvertJob *out, uint32_t cap, uint64_t *st) {
  XnCohJobList jl = {0};
  xn_tex_emit_jobs((const XnCohTexAll *)&L->a, va0, 77, 0, lo, hi, 0, (uint8_t)exact, (XnCohConvertJob *)out, cap, &jl, st, XN_BCX_NSTATS);
  const uint32_t n = jl.count < cap ? jl.count : cap;
  if (jl.heap_owned) memcpy(out, jl.items, (size_t)n * sizeof *out);
  xn_coh_jobs_free(&jl);
  return n;
}


// one range
static uint8_t sentinel(uint32_t sub, size_t i) { return (uint8_t)(((i * 2654435761u) >> 5) ^ (sub * 151u)) | 0x81u; }
// NEG 3: the rect a mode 31 piece of block (c, r) != (0, 0) would get without that block's XOR -- the exact piece of the
// same block offset in block (0, 0) of the same level and slice (its XOR is 0), moved to block (c, r). 0: no such piece.
static int no_xor_rect(const Lay *L, const GpuConvertJob *j, uint64_t va0, GpuConvertJob *bad) {
  const TexPlane *p = &L->a.plane[0];
  const uint64_t base = ((uint64_t)j->param[4] << 32) | j->param[3], plo = j->va - va0, from = plo + base;
  const uint64_t blk = 1ull << p->log2, b = (plo - from) >> p->log2, off = (plo - from) & (blk - 1);
  const uint32_t pitch = j->param[1], c = (uint32_t)(b % pitch), r = (uint32_t)(b / pitch);
  if (L->d.mode != 31 || !(j->param[5] & XN_CONV_P5_LBLOCK) || (!c && !r) || j->bytes >= blk) return 0;   // sub-block pieces
  static GpuConvertJob z[512];
  const uint32_t n = rust_jobs(L, va0, from + off, from + off + j->bytes, 1, z, 512, NULL);
  for (uint32_t i = 0; i < n; i++) {
    if (z[i].level != j->level || z[i].slice != j->slice || !(z[i].param[5] & XN_CONV_P5_LBLOCK)) continue;
    const uint32_t lx = z[i].param[6] & 65535u, ly = z[i].param[6] >> 16, w = z[i].param[7] & 65535u, h = z[i].param[7] >> 16;
    *bad = *j;
    bad->param[6] = ((c << p->bw) + lx) | (((r << p->bh) + ly) << 16);
    bad->param[7] = w | h << 16;
    return 1;
  }
  return 0;
}
static void run_range(const Lay *L, uint64_t lo, uint64_t hi, uint64_t *st, int *neg_bytes, int *neg_xor) {
  const uint64_t va0 = 0x5000000000ull;
  JobBuf ref = {.n = 0};
  texJobs(&L->a, va0, lo, hi, 0, put_c, &ref);
  for (uint32_t i = 0; i < ref.n; i++) ref.j[i].texture = 77;   // texJobs leaves the handle to twin_handle
  static GpuConvertJob rj[512], ex[512];
  const uint32_t nr = rust_jobs(L, va0, lo, hi, 0, rj, 512, NULL);
  const uint32_t ne = rust_jobs(L, va0, lo, hi, 1, ex, 512, st);
  g_ranges++;
  // (P) parity with the C oracle.
  if (nr != ref.n || memcmp(rj, ref.j, (size_t)nr * sizeof *rj)) { FAIL("parity: rust %u jobs vs texJobs %u (mode %u)", nr, ref.n, L->d.mode); return; }
  if (ne != nr || memcmp(ex, rj, (size_t)nr * sizeof *rj)) g_cropped++, g_cropped31 += L->d.mode == 31;
  // (A) address sets of the exact pieces.
  for (uint32_t i = 0; i < ne; i++) {
    const GpuConvertJob *j = &ex[i];
    if (!(j->param[5] & XN_CONV_P5_LBLOCK)) continue;
    if (!(j->param[5] & 1u) || j->to_title) FAIL("piece without whole");
    const uint32_t sub = j->slice * L->d.levels + j->level, x0 = j->param[6] & 65535u, y0 = j->param[6] >> 16;
    const uint32_t x1 = x0 + (j->param[7] & 65535u), y1 = y0 + (j->param[7] >> 16);
    const uint64_t plo = j->va - va0, phi = plo + j->bytes;
    // A sub-block piece only in the proven families; whole-block runs in any.
    const TexPlane *pl = &L->a.plane[0];
    const uint64_t from = plo + (((uint64_t)j->param[4] << 32) | j->param[3]), blk = 1ull << pl->log2;
    const int proven = L->d.mode == 9 || L->d.mode == 10 || L->d.mode == 17 || L->d.mode == 18 || L->d.mode == 25 ||
                       L->d.mode == 26 || L->d.mode == 31;
    if (((plo - from) % blk || j->bytes % blk) && !proven) FAIL("sub-block crop of mode %u", L->d.mode);
    if (j->param[5] & XN_CONV_P5_LROW) {   // A partial-row piece lies in one block row
      g_lrow_pieces++;
      if ((y0 >> pl->bh) != ((y1 - 1) >> pl->bh)) FAIL("LROW piece spans block rows (mode %u)", L->d.mode);
      g_mrow_l12 += pl->log2 == 12; g_mrow_l8 += pl->log2 == 8;
    }
    if (x1 > L->lw[sub] || y1 > L->lh[sub] || x0 >= x1 || y0 >= y1) FAIL("piece rect out of level");
    for (uint32_t y = 0; y < L->lh[sub]; y++)
      for (uint32_t x = 0; x < L->lw[sub]; x++) {
        const uint64_t a = L->addr[sub][(size_t)y * L->lw[sub] + x];
        const int inside = x >= x0 && x < x1 && y >= y0 && y < y1, in_range = a >= plo && a < phi;
        if (inside != in_range) { FAIL("address set: mode %u sub %u (%u,%u) addr 0x%llx piece [0x%llx,0x%llx) inside %d",
                                       L->d.mode, sub, x, y, (unsigned long long)a, (unsigned long long)plo, (unsigned long long)phi, inside); return; }
        g_checked_elems++;
      }
  }
  // (B) bytes: ground truth vs original jobs vs exact jobs (element and quad walks), every touched (level, slice).
  for (uint32_t sub = 0; sub < L->nsub; sub++) {
    const uint32_t lvl = sub % L->d.levels, sl = sub / L->d.levels;
    int touched = 0;
    for (uint32_t i = 0; i < nr && !touched; i++) touched = rj[i].level == lvl && rj[i].slice == sl;
    for (uint32_t i = 0; i < ne && !touched; i++) touched = ex[i].level == lvl && ex[i].slice == sl;
    if (!touched) continue;
    const size_t n = (size_t)L->lw[sub] * L->lh[sub], bytes = n * L->eb;
    uint8_t *T = malloc(bytes), *A = malloc(bytes), *B = malloc(bytes), *Q = malloc(bytes);
    for (size_t i = 0; i < bytes; i++) T[i] = sentinel(sub, i);
    memcpy(A, T, bytes); memcpy(B, T, bytes); memcpy(Q, T, bytes);
    for (size_t i = 0; i < n; i++) {
      const uint64_t a = L->addr[sub][i];
      if (a >= lo && a < hi) memcpy(T + i * L->eb, L->guest + a, L->eb);
    }
    Img ia = {A, L->lw[sub], L->lh[sub]}, ib = {B, L->lw[sub], L->lh[sub]}, iq = {Q, L->lw[sub], L->lh[sub]};
    for (uint32_t i = 0; i < nr; i++) if (rj[i].level == lvl && rj[i].slice == sl) sim_job(&rj[i], va0, L->guest, &ia, 0);
    for (uint32_t i = 0; i < ne; i++) if (ex[i].level == lvl && ex[i].slice == sl) sim_job(&ex[i], va0, L->guest, &ib, 0);
    for (uint32_t i = 0; i < ne; i++) if (ex[i].level == lvl && ex[i].slice == sl) sim_job(&ex[i], va0, L->guest, &iq, 1);
    if (memcmp(A, T, bytes)) FAIL("original jobs != ground truth (mode %u sub %u [0x%llx,0x%llx))", L->d.mode, sub, (unsigned long long)lo, (unsigned long long)hi);
    if (memcmp(B, T, bytes)) FAIL("exact jobs != ground truth (mode %u sub %u [0x%llx,0x%llx))", L->d.mode, sub, (unsigned long long)lo, (unsigned long long)hi);
    if (memcmp(Q, T, bytes)) FAIL("exact jobs (quad walk) != ground truth (mode %u sub %u)", L->d.mode, sub);
    if (neg_xor && !*neg_xor) {   // NEG 2: a mode 31 piece of a block (c, r) != (0, 0) without its block XOR
      for (uint32_t i = 0; i < ne && !*neg_xor; i++) {
        GpuConvertJob bad;
        if (ex[i].level != lvl || ex[i].slice != sl || !no_xor_rect(L, &ex[i], va0, &bad)) continue;
        if (bad.param[6] == ex[i].param[6] && bad.param[7] == ex[i].param[7]) continue;   // the XOR moved nothing here
        for (size_t k = 0; k < bytes; k++) B[k] = sentinel(sub, k);
        Img ibad = {B, L->lw[sub], L->lh[sub]};
        for (uint32_t k = 0; k < ne; k++)
          if (ex[k].level == lvl && ex[k].slice == sl) sim_job(k == i ? &bad : &ex[k], va0, L->guest, &ibad, 0);
        if (memcmp(B, T, bytes)) *neg_xor = 1;
      }
    }
    if (neg_bytes && !*neg_bytes) {   // NEG 1: the first crop given mode 27's equation row
      for (uint32_t i = 0; i < ne; i++) {
        if (!(ex[i].param[5] & XN_CONV_P5_LBLOCK) || ex[i].level != lvl || ex[i].slice != sl) continue;
        GpuConvertJob bad = ex[i];
        TexDesc d27 = L->d; d27.mode = 27; TexAll a27; char why[96];
        if (texAll(&d27, &a27, why) != TEX_OK) continue;
        bad.param[0] = (bad.param[0] & ~255u) | a27.plane[0].eq;   // mode 27's equation, the proven mode's crop
        for (size_t k = 0; k < bytes; k++) B[k] = sentinel(sub, k);
        Img ibad = {B, L->lw[sub], L->lh[sub]};
        for (uint32_t k = 0; k < ne; k++)
          if (ex[k].level == lvl && ex[k].slice == sl) sim_job(k == i ? &bad : &ex[k], va0, L->guest, &ibad, 0);
        if (memcmp(B, T, bytes)) *neg_bytes = 1;
        break;
      }
    }
    free(T); free(A); free(B); free(Q);
  }
}

// (S) Two adjacent ranges [lo, mid) and [mid, hi) as one run: their bytes are disjoint, so the exact pieces' rects must be too.
static void run_pair(const Lay *L, uint64_t lo, uint64_t mid, uint64_t hi) {
  const uint64_t va0 = 0x5000000000ull;
  static GpuConvertJob rj[1024], ex[1024];
  uint32_t nr = rust_jobs(L, va0, lo, mid, 0, rj, 512, NULL);
  nr += rust_jobs(L, va0, mid, hi, 0, rj + nr, 512, NULL);
  uint32_t ne = rust_jobs(L, va0, lo, mid, 1, ex, 512, NULL);
  ne += rust_jobs(L, va0, mid, hi, 1, ex + ne, 512, NULL);
  if (ne == nr && !memcmp(ex, rj, (size_t)nr * sizeof *rj)) return;
  // A partial (refused) job keeps its bounding rect, which can overlap the other range's pieces: execConvRunEnd ends
  // the run there, so only all-whole pairs are one run (the per-range (S) check covers the rest).
  for (uint32_t a = 0; a < ne; a++) if (!(ex[a].param[5] & 1u)) return;
  for (uint32_t a = 0; a < ne; a++)   // the run's rects are disjoint (execConvRunEnd would not split it)
    for (uint32_t b = a + 1; b < ne; b++)
      if (execConvOverlap(&ex[a], &ex[b])) { FAIL("pair pieces overlap (mode %u)", L->d.mode); return; }
  g_pairs++;
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--neg")) g_neg = 1;
  static const uint32_t fmts[] = {71 /* BC1 */, 77 /* BC3 */};
  static const uint32_t modes[] = {9, 10, 17, 18, 25, 26, 27, 5, 6, 1, 2, 21, 22, 31};
  static const struct { uint32_t w, h, levels, slices; } shapes[] = {
    {2048, 256, 2, 1}, {1024, 512, 3, 2}, {1000, 600, 4, 2}, {512, 2048, 2, 1}, {640, 360, 6, 3},
    {256, 256, 9, 8}, {1300, 200, 2, 1}, {4096, 128, 1, 1}, {1024, 1024, 11, 1}, {3000, 90, 3, 2},
    // Mode 31 only (512 KiB blocks of 256 x 256 BC1 / 256 x 128 BC3 elements): several blocks per row and rows,
    // NPOT and clipped edges, a 128 x 128-element single level in one block (dead quadrants), mips, arrays.
    {2048, 2048, 3, 1}, {1500, 1100, 2, 2}, {512, 512, 1, 3}, {1024, 600, 2, 1}, {3000, 700, 1, 1}, {800, 2100, 2, 1},
    {2048, 512, 1, 2},
  };
  enum { NSHAPES64 = 10 };   // shapes[NSHAPES64..] run for mode 31 only
  uint64_t st[XN_BCX_NSTATS] = {0};
  int neg_bytes = 0, neg_xor = 0;
  for (size_t f = 0; f < sizeof fmts / sizeof *fmts; f++)
    for (size_t m = 0; m < sizeof modes / sizeof *modes; m++)
      for (size_t s = 0; s < sizeof shapes / sizeof *shapes; s++) {
        if (s >= NSHAPES64 && modes[m] != 31) continue;
        Lay L;
        if (!lay_make(&L, fmts[f], modes[m], shapes[s].w, shapes[s].h, shapes[s].levels, shapes[s].slices)) { lay_free(&L); continue; }
        g_layouts++;
        g_layouts31 += modes[m] == 31;
        const TexPlane *p = &L.a.plane[0];
        // Starts: the first 16 quarters of slabs 0 and last, and every non-tail level's first 4 quarters of slab 0
        // (mode 31: 64 KiB eighths -- 24 of slab 0, 8 of the last, 6 of every non-tail level -- and up to 10 of them).
        const int big = p->log2 >= 19;
        const uint64_t unit = big ? 65536 : 16384, nmax = big ? 10 : 8;
        const uint32_t n0 = big ? 24 : 16, nk = big ? 6 : 4;
        uint64_t starts[64]; uint32_t ns = 0;
        for (uint64_t q = 0; q < n0; q++) starts[ns++] = p->at + q * unit;
        if (p->slabs > 1) for (uint64_t q = 0; q < 8; q++) starts[ns++] = p->at + (p->slabs - 1) * p->slab + q * unit;
        for (uint32_t k = 1; k < p->levels && k < p->tail && ns + nk <= 64; k++)
          for (uint64_t q = 0; q < nk; q++) starts[ns++] = p->at + p->level[k].base + q * unit;
        int *nb = g_neg ? &neg_bytes : NULL, *nx = g_neg ? &neg_xor : NULL;
        for (uint32_t i = 0; i < ns; i++)
          for (uint64_t n = 1; n <= nmax; n++) {
            const uint64_t lo = starts[i], hi = lo + n * unit;
            if (hi <= L.a.bytes) run_range(&L, lo, hi, st, nb, nx);
          }
        // Adjacent range pairs (16 KiB / mode 31 64 KiB granular), many sharing a block row.
        for (uint32_t i = 0; i < ns; i++)
          for (uint64_t a = 1; a <= 4; a++) {
            const uint64_t lo = starts[i], mid = lo + a * unit, hi = mid + (1 + (rnd() % nmax)) * unit;
            if (hi <= L.a.bytes) run_pair(&L, lo, mid, hi);
          }
        for (uint32_t r = 0; r < 24; r++) {
          uint64_t lo = rnd() % L.a.bytes, len = 1 + rnd() % (big ? (1536u << 10) : (192u << 10));
          if (r & 1) lo &= ~(unit - 1), len = (len + unit - 1) & ~(unit - 1);
          const uint64_t hi = lo + len < L.a.bytes ? lo + len : L.a.bytes;
          if (lo < hi) run_range(&L, lo, hi, st, nb, nx);
        }
        lay_free(&L);
      }
  printf("bc_exact_rect: %llu layouts, %llu ranges, %llu cropped, %llu piece elements address-checked, %llu quad-walk jobs, "
         "16k=%llu 32k=%llu 64k=%llu 128k=%llu 256k=%llu mode31_layouts=%llu mode31_cropped=%llu "
         "pieces=%llu saved_jobs=%llu refused=%llu partial_still=%llu mode27=%llu; mrow_jobs=%llu mrow_pieces=%llu "
         "mrow_refused=%llu lrow_pieces=%llu (l12 %llu, l8 %llu) pairs=%llu; %llu failures\n",
         (unsigned long long)g_layouts, (unsigned long long)g_ranges, (unsigned long long)g_cropped, (unsigned long long)g_checked_elems,
         (unsigned long long)g_quad_jobs, (unsigned long long)st[XN_BCX_EXACT_16K],
         (unsigned long long)st[XN_BCX_EXACT_32K], (unsigned long long)st[XN_BCX_EXACT_64K], (unsigned long long)st[XN_BCX_EXACT_128K],
         (unsigned long long)st[XN_BCX_EXACT_256K], (unsigned long long)g_layouts31, (unsigned long long)g_cropped31,
         (unsigned long long)st[XN_BCX_EXACT_PIECES], (unsigned long long)st[XN_BCX_PRESERVE_SAVED_JOBS],
         (unsigned long long)st[XN_BCX_REFUSED], (unsigned long long)st[XN_BCX_PARTIAL_STILL], (unsigned long long)st[XN_BCX_MODE27_PARTIAL],
         (unsigned long long)st[XN_BCX_MROW_JOBS], (unsigned long long)st[XN_BCX_MROW_PIECES], (unsigned long long)st[XN_BCX_MROW_REFUSED],
         (unsigned long long)g_lrow_pieces, (unsigned long long)g_mrow_l12, (unsigned long long)g_mrow_l8, (unsigned long long)g_pairs,
         (unsigned long long)g_fail);
  if (g_neg) {
    printf("NEG 1 (unproven crop changes bytes): %s\nNEG 2 (mode 31 piece without its block XOR changes bytes): %s\n",
           neg_bytes ? "DETECTED" : "MISSED", neg_xor ? "DETECTED" : "MISSED");
    if (neg_bytes && neg_xor) printf("NEG CONTROL DETECTED 2/2\n");
    return 1;
  }
  const int ok = !g_fail && g_layouts >= 100 && g_cropped > 1000 && st[XN_BCX_EXACT_16K] && st[XN_BCX_EXACT_32K] &&
                 g_quad_jobs > 0 && g_checked_elems > 1000000ull && g_layouts31 >= 20 && g_cropped31 > 500 &&
                 st[XN_BCX_EXACT_64K] && st[XN_BCX_EXACT_128K] && st[XN_BCX_EXACT_256K] &&
                 st[XN_BCX_MROW_JOBS] > 1000 && g_mrow_l12 > 100 && g_mrow_l8 > 10 && g_pairs > 1000;
  printf("%s\n", ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}
