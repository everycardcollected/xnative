// xn_boom_box.h: can a particle job that walks over the triangles of one mesh piece touch any of its emitter's spheres? (EmitCounts f378d3d0 and the four
// Emit shaders 103c8dd0, 95fb86e5, d7244eb2, afb969c4 test every triangle against up to 16 spheres and write nothing where none touches.)
// A piece is boxed once, in its resting place: for every run of triangles one group of boxes for each set of bones its triangles hang on. A triangle with corners
// on two bones stretches between them, so a group counts as the box around all of its boxes. Each frame the boxes are moved by the bones and held against the spheres. Pure: no guest memory, no Metal; the caller (exec_boom_skip.inc) reads and decides when a box may still be trusted.
// Every answer errs on the side of running the job: a layout not known here, a number that is not finite, a distance within the margin.
#ifndef XN_BOOM_BOX_H
#define XN_BOOM_BOX_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
enum { BB_NO_BONE = 0xffffu, BB_RUN = 64u, BB_BONES = 128u, BB_MAX_TRI = 200000u };
typedef struct { float c[3], h[3]; uint16_t bone, last; } BbBox;   // bone: place in BbPiece.raw; last: the group ends here
// What bb_dice needs of every triangle, in its resting place: twice its area and its longest edge (area INFINITY: corners on different bones), then its corners and their bones
typedef struct BbTri { uint32_t n; float *area, *edge, (*v)[9]; uint8_t (*bone)[3]; } BbTri;   // one piece of memory; places for the triangles that fill up the last thread group: area 0
typedef struct { uint32_t nc, nf, nb; uint32_t raw[BB_BONES]; BbBox *b; uint32_t nr, *run; struct BbTri *t; } BbPiece;   // run[i] to run[i + 1]: the fine boxes of triangles 64 i to 64 i + 63 (one thread group); in b's memory
// nc boxes, one a bone and all one group, then the nf boxes of the runs; raw: the bone numbers as the mesh has them, before the map
static inline uint32_t bb_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline float bb_f32(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }
typedef struct { float lo[3], hi[3]; uint32_t bone; uint64_t set; } BbGrow;
static inline int bb_grow(BbGrow *g, uint32_t *n, uint32_t cap, uint64_t set, uint32_t bone, const float p[3]) {
  uint32_t i = 0;
  while (i < *n && (g[i].bone != bone || g[i].set != set)) i++;
  if (i == *n) {
    if (i == cap) return 0;
    g[i].bone = bone; g[i].set = set; memcpy(g[i].lo, p, 12); memcpy(g[i].hi, p, 12); ++*n;
    return 1;
  }
  for (int k = 0; k < 3; k++) { if (p[k] < g[i].lo[k]) g[i].lo[k] = p[k]; if (p[k] > g[i].hi[k]) g[i].hi[k] = p[k]; }
  return 1;
}
static inline void bb_close(BbBox *o, const BbGrow *g) {
  for (int k = 0; k < 3; k++) { o->c[k] = 0.5f * (g->lo[k] + g->hi[k]); o->h[k] = 0.5f * (g->hi[k] - g->lo[k]) * 1.000001f + 1e-6f * (fabsf(g->lo[k]) + fabsf(g->hi[k])); }
  o->bone = (uint16_t)g->bone; o->last = 1u;
}
// boxes of one set side by side, so that a group ends where the set does
static inline int bb_by_set(const void *a, const void *b) { const BbGrow *x = a, *y = b; return x->set != y->set ? (x->set < y->set ? -1 : 1) : x->bone < y->bone ? -1 : x->bone > y->bone; }
static inline uint32_t bb_out(BbBox *o, BbGrow *g, uint32_t n) {
  if (n > 1u) qsort(g, n, sizeof *g, bb_by_set);
  for (uint32_t i = 0; i < n; i++) { bb_close(&o[i], &g[i]); o[i].last = i + 1u == n || g[i + 1u].set != g[i].set; }
  return n;
}
// the bone a raw number means: map is the 1,024 bytes of the record's bone map, or NULL without one
static inline uint32_t bb_bone(uint32_t raw, const uint32_t r[41], const uint8_t *map) {
  if (map) {
    const uint32_t i = raw + r[15], x = bb_u32(map + ((i >> 2) & 0x3fcu)), bit = 1u << (i & 15u);
    raw = x & bit ? (i & ~0xfffu) | ((x >> 16) + (uint32_t)__builtin_popcount(x & (bit - 1u) & 0xffffu) + 1u) : 0u;   // a bone the map leaves out: the shaders cut the number down to its high bits before they look, so bone 0 (f378d3d0 at 009ec)
  }
  return raw & 0xfffu;
}
// r: the mesh record (0xa4 bytes); skinned: its corners go through bones (record word 13 set and the emitter doesn't turn it off).
// 1: *out holds the boxes (free(out->b)); 0: a layout this doesn't know, or bytes outside the buffers.
static inline void bb_free(BbPiece *p) { free(p->b); free(p->t); p->b = NULL; p->t = NULL; }
static inline BbTri *bb_tris(uint32_t n) {
  const size_t m = ((size_t)n + 63u) & ~(size_t)63u;
  BbTri *t = calloc(1, sizeof *t + m * (4u + 4u + 36u + 3u));
  if (!t) return NULL;
  t->n = n; t->area = (float *)(t + 1); t->edge = t->area + m; t->v = (float (*)[9])(t->edge + m); t->bone = (uint8_t (*)[3])(t->v + m);
  return t;
}
static inline int bb_build(const uint8_t *ib, uint64_t ibn, const uint8_t *vb, uint64_t vbn, const uint32_t r[41], int skinned, int tris, BbPiece *out) {
  const uint32_t n = r[12], fl = r[16];
  memset(out, 0, sizeof *out);
  if (!n || n > BB_MAX_TRI || !(fl & 8u) || (fl & ~0x1au) || ibn < 16u) return 0;
  const uint32_t own = (fl & 0x18u) == 0x18u ? bb_u32(ib) : 0u;
  const uint64_t X = ((bb_u32(ib) << 4) & 0x1ffff0u) + 12u, B = X + (uint64_t)bb_u32(ib + 4) * 4u;
  float q[7] = {0}; uint32_t ax = 0;
  if (fl & 2u) { if (vbn < 0x80u) return 0; for (int k = 0; k < 7; k++) q[k] = bb_f32(vb + 0x60 + 4 * k); ax = bb_u32(vb + 0x6c); }
  if (X + (uint64_t)n * 4u > ibn) return 0;
  enum { CAP = 256 };
  BbGrow all[CAP], run[CAP];
  uint32_t na = 0, nr = 0, cap = n / BB_RUN + 64u;
  BbBox *f = malloc(cap * sizeof *f); uint32_t nf = 0, ng = 0, *starts = malloc((n / BB_RUN + 2u) * sizeof *starts);
  if (!f || !starts) { free(f); free(starts); return 0; }
  starts[0] = 0;
  BbTri *tr = tris ? bb_tris(n) : NULL;   // without them the piece still has its boxes
#define BB_NO do { free(f); free(starts); free(tr); return 0; } while (0)
  for (uint32_t t = 0; t < n; t++) {
    const uint32_t w = bb_u32(ib + X + 4ull * t);
    const uint64_t c = ((w >> 17) & 0x7ff0u) + 12u;
    if (c + 8u > ibn) BB_NO;
    const uint64_t base = ((uint64_t)(((bb_u32(ib + c) << 2) & 0x10000u) | (bb_u32(ib + c + 4u) & 0xffffu)) << 1) + B;
    const uint64_t at[3] = {base + ((w << 1) & 0xfeu), base + ((w >> 6) & 0xfeu), base + ((w >> 13) & 0xfeu)};
    float p3[3][3]; uint32_t b3[3];
    for (int k = 0; k < 3; k++) {
      float *p = p3[k];
      if (at[k] + 2u > ibn) BB_NO;
      const uint32_t ix = (uint32_t)ib[at[k]] | (uint32_t)ib[at[k] + 1u] << 8;
      const uint64_t o = (uint64_t)ix * r[2] + r[3];
      if (o + 12u > vbn) BB_NO;
      if (!(fl & 2u)) { p[0] = bb_f32(vb + o); p[1] = bb_f32(vb + o + 4u); p[2] = bb_f32(vb + o + 8u); }
      else {
        const uint32_t a = bb_u32(vb + o), b = bb_u32(vb + o + 4u);
        const float A = (float)(a >> 8) * q[4] + q[0], Bb = (float)((a & 255u) | (b & 0xffffu) << 8) * q[5] + q[1], C = (float)(b >> 16) * q[6] + q[2];
        if (ax == 0u) { p[0] = C; p[1] = Bb; p[2] = A; } else if (ax == 1u) { p[0] = Bb; p[1] = C; p[2] = A; } else { p[0] = A; p[1] = Bb; p[2] = C; }
      }
      if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) BB_NO;
      uint32_t bi = BB_NO_BONE;
      if (skinned) {
        if (r[7] >> 31) bi = 0;
        else if ((own >> 30 & 1u) && (own >> 29 & 1u)) bi = own >> 17 & 0xfffu;
        else if (own >> 30 & 1u) {
          const uint32_t e = own >> 17 & 0xfffu; const uint64_t v = ((uint64_t)ix << (e & 31u)) + r[7];
          if (v + 4u > vbn) BB_NO;
          bi = (bb_u32(vb + (v & ~3ull)) >> ((v * 8u) & 24u)) & (e ? 0xffffu : 0xffu);
        } else {
          const uint32_t s = r[6]; const uint64_t v = (uint64_t)ix * s + r[7];
          if (v + 4u > vbn) BB_NO;
          const uint32_t x = bb_u32(vb + (v & ~3ull)); bi = s == 4u ? x & 255u : s == 8u ? x & 65535u : x;
        }
        if (bi > 0xffffffu) BB_NO;   // the shaders take the number through a float, which rounds from here on
        uint32_t i = 0;
        while (i < out->nb && out->raw[i] != bi) i++;
        if (i == out->nb) { if (i == BB_BONES) BB_NO; out->raw[out->nb++] = bi; }
        bi = i;
      }
      b3[k] = bi;
    }
    if (tr) {
      double e[3][3], l2 = 0;
      for (int k = 0; k < 3; k++) {
        for (int a = 0; a < 3; a++) e[k][a] = (double)p3[(k + 1) % 3][a] - p3[k][a];
        const double l = e[k][0] * e[k][0] + e[k][1] * e[k][1] + e[k][2] * e[k][2]; if (l > l2) l2 = l;
        memcpy(tr->v[t] + 3 * k, p3[k], 12); tr->bone[t][k] = b3[k] == BB_NO_BONE ? 0xffu : (uint8_t)b3[k];
      }
      const double x = e[0][1] * e[1][2] - e[0][2] * e[1][1], y = e[0][2] * e[1][0] - e[0][0] * e[1][2], z = e[0][0] * e[1][1] - e[0][1] * e[1][0];
      const int one = b3[0] == b3[1] && b3[1] == b3[2];
      tr->area[t] = one ? (float)(sqrt(x * x + y * y + z * z) * 1.00001) : INFINITY; tr->edge[t] = one ? (float)(sqrt(l2) * 1.00001) : 0.f;
    }
    uint32_t s3[3] = {b3[0], b3[1], b3[2]};   // the set: sorted, repeats made the same
    for (int k = 0; k < 3; k++) { const int a = k == 1 ? 1 : 0; if (s3[a] > s3[a + 1]) { const uint32_t x = s3[a]; s3[a] = s3[a + 1]; s3[a + 1] = x; } }
    if (s3[1] == s3[0]) s3[1] = s3[2];
    if (s3[1] == s3[2]) s3[2] = 0xffffu;
    if (s3[0] == s3[1]) s3[1] = 0xffffu;
    const uint64_t set = (uint64_t)s3[0] << 32 | s3[1] << 16 | s3[2];
    for (int k = 0; k < 3; k++) if (!bb_grow(all, &na, CAP, 0u, b3[k], p3[k]) || !bb_grow(run, &nr, CAP, set, b3[k], p3[k])) BB_NO;
    if (t % BB_RUN == BB_RUN - 1u || t == n - 1u) {
      if (nf + nr > cap) { cap = (nf + nr) * 2u; BbBox *m = realloc(f, cap * sizeof *f); if (!m) BB_NO; f = m; }
      nf += bb_out(f + nf, run, nr);
      nr = 0; starts[++ng] = nf;
    }
  }
  BbBox *b = malloc((na + (size_t)nf) * sizeof *b + (ng + 1u) * sizeof *starts);
  if (!b) BB_NO;
#undef BB_NO
  (void)bb_out(b, all, na);
  memcpy(b + na, f, nf * sizeof *f); free(f);
  out->run = (uint32_t *)(b + na + nf); out->nr = ng; memcpy(out->run, starts, (ng + 1u) * sizeof *starts); free(starts);
  out->nc = na; out->nf = nf; out->b = b; out->t = tr;
  return 1;
}
// 1: a sphere is, or may be, within reach of these groups. bones: 3x4 rows of the bones in the order of BbPiece.raw; c: sphere centres in the piece's space and radii; size: margin
static inline int bb_near(const BbBox *b, uint32_t n, const float *bones, const float (*c)[4], uint32_t ns, float size) {
  float lo[3], hi[3]; int fresh = 1;
  for (uint32_t i = 0; i < n; i++) {
    float m[3], h[3];
    if (b[i].bone == BB_NO_BONE) { memcpy(m, b[i].c, 12); memcpy(h, b[i].h, 12); }
    else {
      const float *M = bones + 12u * b[i].bone;
      for (int k = 0; k < 3; k++, M += 4) {
        m[k] = M[0] * b[i].c[0] + M[1] * b[i].c[1] + M[2] * b[i].c[2] + M[3];
        h[k] = fabsf(M[0]) * b[i].h[0] + fabsf(M[1]) * b[i].h[1] + fabsf(M[2]) * b[i].h[2] + 1e-5f * (fabsf(M[0] * b[i].c[0]) + fabsf(M[1] * b[i].c[1]) + fabsf(M[2] * b[i].c[2]) + fabsf(M[3]));
      }
    }
    for (int k = 0; k < 3; k++) {
      const float l = m[k] - h[k], u = m[k] + h[k];
      if (!(l <= u)) return 1;   // not a number
      lo[k] = fresh || l < lo[k] ? l : lo[k]; hi[k] = fresh || u > hi[k] ? u : hi[k];
    }
    fresh = b[i].last;
    if (!fresh) continue;
    for (uint32_t s = 0; s < ns; s++) {
      float d2 = 0;
      for (int k = 0; k < 3; k++) { const float a = lo[k] - c[s][k], z = c[s][k] - hi[k], d = a > z ? a : z; d2 += d > 0 ? d * d : d <= 0 ? 0 : NAN; }
      const float reach = fabsf(c[s][3]) * 1.001f + size;
      if (!(d2 > reach * reach)) return 1;   // a number that isn't finite lands here as well
    }
  }
  return 0;
}
// rows: the spheres (40 bytes each, centre and radius first) of the emitter, ns of them; r: the mesh record with its 3x4 matrix at byte 0x74.
// 0: none of the piece's triangles can touch one of them; 1: may touch, by its whole boxes; 2: by the boxes of its runs.
// The spheres in the piece's space, and the margin; 0: not to be had, every triangle counts as touched
static inline int bb_spheres(const uint32_t r[41], const uint8_t *rows, uint32_t ns, float c[16][4], float *margin) {
  float M[12], size = 0;
  if (!ns || ns > 16u) return 0;
  memcpy(M, (const uint8_t *)r + 0x74, 48);
  for (uint32_t s = 0; s < ns; s++) {
    float w[4]; memcpy(w, rows + 40u * s, 16);
    for (int k = 0; k < 3; k++) {
      const float *R = M + 4 * k;
      c[s][k] = R[0] * w[0] + R[1] * w[1] + R[2] * w[2] + R[3];
      const float e = 1e-5f * (fabsf(R[0] * w[0]) + fabsf(R[1] * w[1]) + fabsf(R[2] * w[2]) + fabsf(R[3]));
      if (!(e <= 1e6f)) return 0;
      if (e > size) size = e;
    }
    c[s][3] = w[3];
  }
  *margin = size * 2.f + 1e-4f;
  return 1;
}
static inline int bb_touch(const BbPiece *p, const uint32_t r[41], const float *bones, const uint8_t *rows, uint32_t ns, int fine) {
  float c[16][4], size;
  if (!bb_spheres(r, rows, ns, c, &size)) return 1;
  if (!bb_near(p->b, p->nc, bones, (const float (*)[4])c, ns, size)) return 0;
  return !fine || bb_near(p->b + p->nc, p->nf, bones, (const float (*)[4])c, ns, size) ? 1 : 0;
}
// The thread groups of a piece (64 triangles each, in order) that may touch a sphere, in out (room for p->nr), and how many. all: the job's own number of groups; -1: every one of them has to run.
static inline int bb_runs(const BbPiece *p, const uint32_t r[41], const float *bones, const uint8_t *rows, uint32_t ns, uint32_t all, uint16_t *out) {
  float c[16][4], k[16][4], size; uint32_t nk = 0; int n = 0;
  if (all != p->nr || all > 65536u || !bb_spheres(r, rows, ns, c, &size)) return -1;
  for (uint32_t s = 0; s < ns; s++) if (bb_near(p->b, p->nc, bones, (const float (*)[4])&c[s], 1u, size)) memcpy(k[nk++], c[s], 16);   // the others are out of reach of the whole piece
  if (!nk) return 0;
  for (uint32_t i = 0; i < all; i++) if (bb_near(p->b + p->nc + p->run[i], p->run[i + 1u] - p->run[i], bones, (const float (*)[4])k, nk, size)) out[n++] = (uint16_t)i;
  return n;
}
// The shaders' random rounding (f378d3d0 at 01474, the same in 103c8dd0 and 95fb86e5): a triangle that touches makes floor(f) particles,
// f = its posed area times the emitter's density, and one more if a fixed hash of its number, the sphere it touches first and one word of
// the emitter lies under the rest of f. All of it is known here, so a thread group in which no triangle can win is left out as well. As
// above, every doubt counts as a win.
static inline float bb_norm(const float *M) {   // no smaller than the largest stretch of the 3x3 part of these 3x4 rows
  float most = 0;
  for (int i = 0; i < 3; i++) { float sum = 0; for (int j = 0; j < 3; j++) sum += fabsf(M[i] * M[j] + M[4 + i] * M[4 + j] + M[8 + i] * M[8 + j]); if (!(sum <= most)) most = sum; }
  return sqrtf(most) * 1.00001f;
}
typedef struct { float area, edge, err, dens; uint32_t word; } BbDice;   // the most an area and an edge grow by; the rounding of a posed place; density; the emitter's word
static inline int bb_dice_begin(const BbPiece *p, const float *bones, float dens, uint32_t word, float size, BbDice *d) {   // 0: not to be had
  float mag = 0;
  if (!p->t || !(dens >= 0.f) || !(dens <= 1e9f)) return 0;
  d->area = d->edge = 1.f; d->dens = dens; d->word = word;
  for (uint32_t i = 0; i < p->nc; i++) {
    const BbBox *b = &p->b[i];
    if (b->bone == BB_NO_BONE) { for (int k = 0; k < 3; k++) mag = fmaxf(mag, fabsf(b->c[k]) + b->h[k]); continue; }
    const float *M = bones + 12u * b->bone;
    const float C[12] = {M[5] * M[10] - M[6] * M[9], M[6] * M[8] - M[4] * M[10], M[4] * M[9] - M[5] * M[8], 0, M[2] * M[9] - M[1] * M[10], M[0] * M[10] - M[2] * M[8], M[1] * M[8] - M[0] * M[9], 0, M[1] * M[6] - M[2] * M[5], M[2] * M[4] - M[0] * M[6], M[0] * M[5] - M[1] * M[4], 0};
    const float a = bb_norm(C), e = bb_norm(M);
    if (!(a <= 1e6f) || !(e <= 1e6f)) return 0;
    if (a > d->area) d->area = a;
    if (e > d->edge) d->edge = e;
    for (int k = 0; k < 3; k++) { float s = fabsf(M[4 * k + 3]); for (int j = 0; j < 3; j++) s += fabsf(M[4 * k + j]) * (fabsf(b->c[j]) + b->h[j]); mag = fmaxf(mag, s); }
  }
  d->err = mag * 1e-6f;
  return mag <= 1e5f && size <= 1.f;
}
static inline void bb_pose(const BbTri *t, uint32_t i, const float *bones, float q[3][3]) {
  for (int k = 0; k < 3; k++) {
    const float *v = t->v[i] + 3 * k;
    if (t->bone[i][k] == 0xffu) { memcpy(q[k], v, 12); continue; }
    const float *M = bones + 12u * t->bone[i][k];
    for (int a = 0; a < 3; a++, M += 4) q[k][a] = M[0] * v[0] + M[1] * v[1] + M[2] * v[2] + M[3];
  }
}
// twice the area of the posed triangle and its normal; e: its longest edge
static inline float bb_area(const float q[3][3], float N[3], float *e) {
  float u[3], v[3], w = 0, x = 0, y = 0;
  for (int k = 0; k < 3; k++) { u[k] = q[1][k] - q[0][k]; v[k] = q[2][k] - q[0][k]; w += u[k] * u[k]; x += v[k] * v[k]; y += (u[k] - v[k]) * (u[k] - v[k]); }
  N[0] = u[1] * v[2] - u[2] * v[1]; N[1] = u[2] * v[0] - u[0] * v[2]; N[2] = u[0] * v[1] - u[1] * v[0];
  *e = sqrtf(fmaxf(w, fmaxf(x, y)));
  return sqrtf(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
}
// 1: a triangle of thread group g may win with one of the spheres in mask (bits; their numbers are the emitter's)
static inline int bb_dice(const BbPiece *p, const BbDice *d, uint32_t g, const float *bones, const float c[16][4], uint32_t mask, float size) {
  enum { M24 = 0xffffff, K = 0xc083c5, A = 0x3c6ef35f };
  const BbTri *t = p->t; const uint32_t at = g * 64u; const float *ar = t->area + at, *ed = t->edge + at;
  const float ha = 0.5f * d->dens * d->area * 1.0001f, he = 2.f * d->dens * d->edge * d->err, h0 = 2.f * d->dens * d->err * d->err + 1e-9f;
  float f[64]; uint32_t x0[64], z0[64], far = 0;
  for (uint32_t i = 0; i < 64u; i++) { f[i] = (ar[i] * ha + ed[i] * he + h0) * 16777216.f; x0[i] = ((d->word + at + i) & M24) * K + A; z0[i] = ((at + i) & M24) * K + A; far |= ar[i] > 1e30f; }
  if (far) for (uint32_t i = 0; i < 64u; i++) if (ar[i] > 1e30f) {   // corners on several bones: its area is only known posed
    float q[3][3], N[3], e; bb_pose(t, at + i, bones, q);
    const float a = bb_area((const float (*)[3])q, N, &e);
    f[i] = a <= 1e30f ? (0.5f * d->dens * a * 1.0001f + 2.f * d->dens * e * d->err + h0) * 16777216.f : INFINITY;
  }
  for (; mask; mask &= mask - 1u) {
    const uint32_t s = (uint32_t)__builtin_ctz(mask), y0 = s * K + A, ym = y0 & M24;
    uint8_t hit[64]; uint64_t w[8];
    for (uint32_t i = 0; i < 64u; i++) {
      uint32_t x = (z0[i] & M24) * ym + x0[i], z = (x & M24) * ym + z0[i], y = (x & M24) * (z & M24) + y0;
      x ^= x >> 12; z ^= z >> 12; y ^= y >> 12;
      hit[i] = !((float)(((z & M24) * (y & M24) + x) & M24) >= f[i]);
    }
    memcpy(w, hit, 64);
    for (uint32_t b = 0; b < 8u; b++) for (uint64_t v = w[b]; v; v &= v - 1u) {
      const uint32_t i = at + b * 8u + ((uint32_t)__builtin_ctzll(v) >> 3);
      if (i >= t->n) break;
      float q[3][3], N[3], e, d2 = 0; bb_pose(t, i, bones, q);
      const float reach = fabsf(c[s][3]) * 1.001f + size + 10.f * d->err;
      for (int k = 0; k < 3; k++) { const float lo = fminf(q[0][k], fminf(q[1][k], q[2][k])) - c[s][k], hi = c[s][k] - fmaxf(q[0][k], fmaxf(q[1][k], q[2][k])), m = lo > hi ? lo : hi; d2 += m > 0 ? m * m : m <= 0 ? 0 : NAN; }
      if (d2 > reach * reach) continue;
      const float a = bb_area((const float (*)[3])q, N, &e), v3[3] = {q[0][0] - c[s][0], q[0][1] - c[s][1], q[0][2] - c[s][2]};
      const float dist = fabsf(v3[0] * N[0] + v3[1] * N[1] + v3[2] * N[2]), len = fabsf(v3[0]) + fabsf(v3[1]) + fabsf(v3[2]) + e;
      if (dist > reach * a + 16.f * len * e * d->err) continue;   // the plane of the triangle is out of reach; the last term: how far rounding can turn a thin one
      return 1;
    }
  }
  return 0;
}
// bb_runs with the dice: which spheres are near a thread group, then whether one of its triangles may win. Without the triangles as bb_runs.
static inline uint32_t bb_mask(const BbBox *b, uint32_t n, const float *bones, const float c[16][4], uint32_t mask, float size) {   // bb_near for each sphere of mask, the boxes moved once
  float lo[3], hi[3]; int fresh = 1; uint32_t got = 0;
  for (uint32_t i = 0; i < n; i++) {
    float m[3], h[3];
    if (b[i].bone == BB_NO_BONE) { memcpy(m, b[i].c, 12); memcpy(h, b[i].h, 12); }
    else {
      const float *M = bones + 12u * b[i].bone;
      for (int k = 0; k < 3; k++, M += 4) {
        m[k] = M[0] * b[i].c[0] + M[1] * b[i].c[1] + M[2] * b[i].c[2] + M[3];
        h[k] = fabsf(M[0]) * b[i].h[0] + fabsf(M[1]) * b[i].h[1] + fabsf(M[2]) * b[i].h[2] + 1e-5f * (fabsf(M[0] * b[i].c[0]) + fabsf(M[1] * b[i].c[1]) + fabsf(M[2] * b[i].c[2]) + fabsf(M[3]));
      }
    }
    for (int k = 0; k < 3; k++) {
      const float l = m[k] - h[k], u = m[k] + h[k];
      if (!(l <= u)) return mask;   // not a number
      lo[k] = fresh || l < lo[k] ? l : lo[k]; hi[k] = fresh || u > hi[k] ? u : hi[k];
    }
    fresh = b[i].last;
    if (!fresh) continue;
    for (uint32_t q = mask & ~got; q; q &= q - 1u) {
      const uint32_t s = (uint32_t)__builtin_ctz(q); float d2 = 0;
      for (int k = 0; k < 3; k++) { const float x = lo[k] - c[s][k], z = c[s][k] - hi[k], d = x > z ? x : z; d2 += d > 0 ? d * d : d <= 0 ? 0 : NAN; }
      const float reach = fabsf(c[s][3]) * 1.001f + size;
      if (!(d2 > reach * reach)) got |= 1u << s;
    }
    if (got == mask) break;
  }
  return got;
}
static inline int bb_runs_dice(const BbPiece *p, const uint32_t r[41], const float *bones, const uint8_t *rows, uint32_t ns, uint32_t all, float dens, uint32_t word, uint16_t *out, uint32_t *near) {
  float c[16][4], size; BbDice d; int n = 0; *near = 0;
  if (all != p->nr || all > 65536u || !bb_spheres(r, rows, ns, c, &size)) { *near = 1; return -1; }
  const uint32_t mask = bb_mask(p->b, p->nc, bones, (const float (*)[4])c, (1u << ns) - 1u, size);
  if (!mask) return 0;
  const int dice = bb_dice_begin(p, bones, dens, word, size, &d);
  for (uint32_t i = 0; i < all; i++) {
    const uint32_t m = bb_mask(p->b + p->nc + p->run[i], p->run[i + 1u] - p->run[i], bones, (const float (*)[4])c, mask, size);
    if (!m) continue;
    ++*near;
    if (!dice || bb_dice(p, &d, i, bones, (const float (*)[4])c, m, size)) out[n++] = (uint16_t)i;
  }
  return n;
}
#endif
