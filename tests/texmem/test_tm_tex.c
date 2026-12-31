// CPU test of src/tex/xn_tm_tex.c: the byte ranges, jobs and keys the texture memory owner works with.
//
// The truth is texUntile, the CPU copy of the tiling: `want` holds the guest place of every texel. The jobs are carried
// out by a copy of the upload kernel's address formula, which notes the place each texel is read from in `got`.
// whole the jobs of the whole texture read every texel from its place;
// parts so do the jobs of any set of ranges that cover it, and each range's jobs read inside that range only;
// mips what the jobs of mip m read lies in the ranges marked m, and every 16 KiB (or larger block) of such a range is read;
// keys descs that differ in a field have different keys; the flags left out of the key change nothing;
// back over random 16 KiB parts, the jobs copy -> guest are those of xn_coh_h_jobs, and after guest -> copy -> guest exactly
// the bytes that were read are written, with what they held.
// For every texture faults are planted in a copy: a mip range cut short, a job left out; on the way back a
// job left out, a job too many, one wrong bit in the copy. Each has to be found.
// test_tm_tex [K N] all textures, or the K-th of N equal shares (minutes in all; make texmem_tex runs eight shares, four at a time)
#include <sanitizer/allocator_interface.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_dev.h"
#include "tex_internal.h"
#include "xn_tm_tex.h"
#include "xn_ra.h"

typedef struct { uint32_t ax[12], ay[12], az[8]; } Eq;
static const Eq eqs[] = {
#define EQ(mode, d3, samples, e, ...) {__VA_ARGS__},
#include "tex_equations.inc"
#undef EQ
};
enum { NEQ = sizeof eqs / sizeof *eqs, PART = 16384, PAGE = 65536, UNIT = 256, HANDLE = 7, STENCIL = 9, MAXJOBS = 1 << 17 };
#define NONE 0xffffffffu

static uint64_t fails, textures, ranges_run, jobs_run, texels_read;
static int quiet; // a planted fault is being looked for
static uint64_t found; // failures while quiet
#define FAIL(...) do { if (quiet) found++; else if (fails++ < 10) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static uint64_t seed = 0x243f6a8885a308d3ull;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 20) % n); }

typedef struct {
  TexDesc d;
  TexAll a;
  XnTmTex *t;
  uint64_t va, texels;
  uint32_t metal, two;     // the copy's Metal format; the stencil plane is another texture (STENCIL)
  uint64_t first[2][15];   // index of a level's first texel in want / got; texels go x, y, z (a slice or a depth)
  uint32_t *want, *got;    // guest place / element bytes
  uint16_t *read, *marked; // per 256 bytes: mips read there by the jobs; mips the ranges put there
  char name[128];
} Sample;
static GpuConvertJob jobs[MAXJOBS];
// There and back. `other` differs from `guest` in every byte; `expect` and `after` start as it, so that a byte nobody wrote shows.
static struct { uint8_t *guest, *other, *expect, *after, *copy[2]; } trip;
static uint64_t mallocs, holes; // allocations so far; textures with a padding column of blocks
static void on_malloc(const volatile void *p, size_t n) { (void)p, (void)n, mallocs++; }
static void on_free(const volatile void *p) { (void)p; }

static int make(Sample *T, const TexDesc *d) {
  char why[96] = "";
  memset(T, 0, sizeof *T);
  T->d = *d;
  TexFormat f;
  const int ok = texAll(d, &T->a, why) == TEX_OK && texFormat(d->format, &f, why) == TEX_OK;
  if (ok && T->a.bytes > 24u << 20) return 0;
  T->t = xnTmTexMake(d, why);
  if (!!T->t != ok) FAIL("make %d, layout %d: %s", !!T->t, ok, why);
  if (!T->t || !ok) return 0;
  T->metal = f.metal, T->two = f.planes > 1 && f.metal_stencil;
  snprintf(T->name, sizeof T->name, "format %u mode %u %uD %ux%ux%u levels %u slices %u", d->format, d->mode, d->dimension, d->width,
           d->height, d->depth, d->levels, d->slices);
  if (xnTmTexBytes(T->t) != T->a.bytes || xnTmTexFormat(T->t) != d->format) FAIL("%s: bytes or format", T->name);
  T->va = 0x1000000000ull + T->a.align * rnd(16);
  for (uint32_t p = 0; p < T->a.planes; p++)
    for (uint32_t k = 0; k < d->levels; k++) {
      const TexLevel *v = &T->a.plane[p].level[k];
      T->first[p][k] = T->texels, T->texels += (uint64_t)v->w * v->h * v->d;
    }
  T->want = malloc(T->texels * 4), T->got = malloc(T->texels * 4);
  T->read = malloc((T->a.bytes / UNIT + 1) * 2), T->marked = malloc((T->a.bytes / UNIT + 1) * 2);
  memset(T->want, 0, T->texels * 4);
  // Fill the guest memory with each element's own index and untile it; small elements hold it in several goes.
  uint8_t *title = malloc(T->a.bytes);
  TexLayout tl;
  texLayout(d, &tl, why);
  for (uint32_t p = 0; p < T->a.planes; p++) {
    const uint32_t eb = 1u << T->a.plane[p].e, n = eb < 4 ? eb : 4;
    for (uint32_t go = 0; go < 4 / n; go++) {
      for (uint64_t i = 0; i < T->a.bytes / eb; i++) {
        const uint32_t v = (uint32_t)(i >> (go * n * 8));
        memcpy(title + i * eb, &v, n);
      }
      for (uint32_t k = 0; k < d->levels; k++) {
        const TexLevel *v = &T->a.plane[p].level[k];
        const uint64_t each = (uint64_t)v->w * v->h * (T->a.d3 ? v->d : 1);
        uint8_t *lin = malloc(each * eb);
        for (uint32_t s = 0; s < d->slices; s++) {
          if (texUntile(d, &tl, p, k + s * d->levels, title, lin, (size_t)v->w * eb) != TEX_OK) FAIL("%s: untile", T->name);
          for (uint64_t i = 0; i < each; i++) {
            uint32_t x = 0;
            memcpy(&x, lin + i * eb, n);
            T->want[T->first[p][k] + s * each + i] |= x << (go * n * 8);
          }
        }
        free(lin);
      }
    }
  }
  free(title);
  return 1;
}
static void drop(Sample *T) { xnTmTexFree(T->t); free(T->want); free(T->got); free(T->read); free(T->marked); }
static void clear(Sample *T) {
  memset(T->got, 0xff, T->texels * 4);
  memset(T->read, 0, (T->a.bytes / UNIT + 1) * 2);
}

static uint32_t up(uint32_t v, uint32_t log2) { return (v + (1u << log2) - 1) >> log2; }
static uint32_t bits(const uint32_t *axis, uint32_t v, uint32_t n) {
  uint32_t x = 0;
  for (uint32_t i = 0; i < n; i++) if (v >> i & 1) x ^= axis[i];
  return x;
}
static void move(uint8_t *to, const uint8_t *from, uint32_t e) {
  switch (e) {
    case 0: *to = *from; break;
    case 1: memcpy(to, from, 2); break;
    case 2: memcpy(to, from, 4); break;
    case 3: memcpy(to, from, 8); break;
    default: memcpy(to, from, 16);
  }
}
// One job of the range [lo, hi), as the upload kernel does it: the elements of the rectangle that lie in the job's bytes.
// The others keep what the copy holds, which a `whole` job does not save, so it may have none.
// READ notes the place of each; THERE copies guest -> copy, and what a way back has to bring; BACK copies copy -> after.
enum { READ, THERE, BACK };
static void run(Sample *T, const GpuConvertJob *j, uint64_t lo, uint64_t hi, int how) {
  const uint32_t *q = j->param, pn = (q[5] >> 1 & 3) == 2, whole = q[5] & 1;
  const TexPlane *p = &T->a.plane[pn];
  jobs_run += how == READ;
  if (j->texture != (pn && how != BACK ? STENCIL : HANDLE) || j->to_title != (how == BACK) || j->src_kind || j->kernel != p->e ||
      j->level >= p->levels || j->slice >= p->level[j->level].d) { FAIL("%s: a job names something else", T->name); return; }
  if (j->va < T->va + lo || j->va + j->bytes > T->va + hi) { FAIL("%s: a job of [%llx, %llx) reads outside", T->name, lo, hi); return; }
  const TexLevel *v = &p->level[j->level];
  const uint32_t x0 = q[6] & 65535, y0 = q[6] >> 16, w = q[7] & 65535, h = q[7] >> 16, tx = q[2] & 65535, ty = q[2] >> 16;
  const uint32_t eq = q[0] & 255, log2 = q[0] >> 8 & 31, bw = q[0] >> 13 & 31, bh = q[0] >> 18 & 15, e = j->kernel;
  const uint32_t nb = log2 <= 8 ? 4 : log2 <= 12 ? 8 : log2 <= 16 ? 9 : 12;
  const uint64_t base = (uint64_t)q[4] << 32 | q[3];
  if (x0 + w > v->w || y0 + h > v->h || (eq != 255 && eq >= NEQ)) { FAIL("%s: rectangle", T->name); return; }
  static uint64_t fx[16384];
  static uint32_t ix[16384];
  for (uint32_t x = 0; x < w; x++) {
    const uint32_t X = x + x0 + tx;
    fx[x] = (uint64_t)(X >> bw) << log2;
    ix[x] = eq == 255 ? (X & ((1u << bw) - 1)) << e : bits(eqs[eq].ax, X, nb);
  }
  const uint64_t first = T->first[pn][j->level] + ((uint64_t)j->slice * v->h + y0) * v->w + x0;
  uint32_t *got = T->got + first;
  uint8_t *cell = how == READ ? NULL : trip.copy[pn] + ((first - T->first[pn][0]) << e);
  for (uint32_t y = 0; y < h; y++, got += v->w, cell += how == READ ? 0 : (uint64_t)v->w << e) {
    const uint32_t Y = y + y0 + ty, yz = eq == 255 ? 0 : bits(eqs[eq].ay, Y, nb < 11 ? nb : 11) ^ bits(eqs[eq].az, j->slice, 8);
    const uint64_t row = base + ((uint64_t)(Y >> bh) * q[1] << log2);
    for (uint32_t x = 0; x < w; x++) {
      const uint64_t at = row + fx[x] + (ix[x] ^ yz);
      if (at >= j->bytes) {
        if (whole) { FAIL("%s: a whole job leaves out a texel", T->name); return; }
        continue;
      }
      const uint64_t o = j->va - T->va + at;
      if (how == BACK) { move(trip.after + o, cell + ((uint64_t)x << e), e); continue; }
      if (how == THERE) {
        move(cell + ((uint64_t)x << e), trip.guest + o, e);
        if (!pn || !T->two) move(trip.expect + o, trip.guest + o, e); // the jobs back cannot name a second texture
        continue;
      }
      got[x] = (uint32_t)(o >> e);
      T->read[o / UNIT] |= (uint16_t)(1u << j->level);
      texels_read++;
    }
  }
}
static uint32_t emit(Sample *T, uint64_t lo, uint64_t hi) {
  const XnTmRange r = {.id = 1, .handle = HANDLE, .va = T->va, .lo = lo, .hi = hi};
  const uint32_t n = xnTmTexJobs(T->t, &r, STENCIL, jobs, MAXJOBS);
  if (n > MAXJOBS) { printf("test buffer too small\n"); exit(2); }
  const uint64_t before = mallocs; // the thread's list has room for these jobs now
  if (xnTmTexJobs(T->t, &r, STENCIL, jobs, MAXJOBS) != n || mallocs != before) FAIL("%s: allocates for each call", T->name);
  if (rnd(16) == 0) { // too small a buffer: the same count, the same first jobs, nothing past the end
    const uint32_t cap = rnd(n + 1);
    GpuConvertJob *b = malloc(cap * sizeof *b + 1);
    if (xnTmTexJobs(T->t, &r, STENCIL, b, cap) != n || memcmp(b, jobs, cap * sizeof *b)) FAIL("%s: short buffer", T->name);
    free(b);
  }
  ranges_run++;
  return n;
}
static void range(Sample *T, uint64_t lo, uint64_t hi) {
  const uint32_t n = emit(T, lo, hi);
  for (uint32_t i = 0; i < n; i++) run(T, &jobs[i], lo, hi, READ);
}
static void same(Sample *T, const char *what) {
  for (uint64_t i = 0; i < T->texels; i++)
    if (T->got[i] != T->want[i]) {
      FAIL("%s: %s: texel %llu is read from element %x, not %x", T->name, what, i, T->got[i], T->want[i]);
      return;
    }
}
// Cut points lie on 16 KiB of guest address, `every` such parts at most at random (1: each part alone).
static void in_parts(Sample *T, uint32_t every, int random, const char *what) {
  clear(T);
  for (uint64_t lo = 0; lo < T->a.bytes;) {
    const uint64_t parts = random ? 1 + rnd(every) : every;
    uint64_t hi = ((T->va + lo) / PART + parts) * PART - T->va;
    if (hi > T->a.bytes) hi = T->a.bytes;
    range(T, lo, hi);
    lo = hi;
  }
  same(T, what);
}

static uint64_t chunk_of(const Sample *T, uint64_t at) {
  const uint64_t b = 1ull << T->a.plane[T->a.planes > 1 && at >= T->a.plane[1].at].log2;
  return b > PART ? b : PART;
}
// T->read is what the jobs of the whole texture read.
static void check_mips(Sample *T, const XnTmMip *m, uint32_t n) {
  memset(T->marked, 0, (T->a.bytes / UNIT + 1) * 2);
  for (uint32_t i = 0; i < n; i++) {
    if (!m[i].bytes) continue;
    if (m[i].at % UNIT || m[i].bytes % UNIT || m[i].at + m[i].bytes > T->a.bytes || m[i].mip >= T->d.levels ||
        m[i].slice >= T->a.plane[0].slabs || m[i].at / T->a.plane[0].slab < m[i].slice) { FAIL("%s: range", T->name); return; }
    const uint64_t c = chunk_of(T, m[i].at), end = m[i].at + m[i].bytes;
    for (uint64_t at = m[i].at; at < end; at += c) {
      int hit = 0;
      for (uint64_t u = at; u < at + c && u < end; u += UNIT) {
        T->marked[u / UNIT] |= (uint16_t)(1u << m[i].mip);
        hit |= T->read[u / UNIT] >> m[i].mip & 1;
      }
      if (!hit) FAIL("%s: no job of mip %u reads %llx of its range [%llx, %llx)", T->name, m[i].mip, at, m[i].at, end);
    }
  }
  for (uint64_t u = 0; u < T->a.bytes / UNIT; u++)
    if (T->read[u] & ~T->marked[u]) {
      FAIL("%s: mips %x are read at %llx, marked are %x", T->name, T->read[u], u * UNIT, T->marked[u]);
      return;
    }
}

enum { FAULTS = 7 };
static uint32_t planted[FAULTS], caught[FAULTS];
static void fault_begin(void) { quiet = 1, found = 0; }
static void fault_end(int which) { quiet = 0, planted[which]++, caught[which] += found != 0; }

// copy -> guest
static GpuConvertJob back[MAXJOBS], old[MAXJOBS];
static uint64_t back_ranges, back_jobs, back_bytes, two_textures;
static struct { uint32_t jobs; uint64_t ring; char jobs_of[128], ring_of[128]; } most; // for one 64 KiB page
static void noise(uint8_t *p, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) {
    if (!(i & 7)) rnd(1);
    p[i] = (uint8_t)(seed >> (i & 7) * 8);
  }
}
// The jobs of guest [lo_va, hi_va). They have to be what xn_coh_h_jobs gives for the same texture: the range cut to the
// texture, then the emitter of the old engine without exact pieces; less what is in a second texture.
static uint32_t emit_back(Sample *T, uint64_t lo_va, uint64_t hi_va) {
  const uint32_t n = xnTmTexBackJobs(T->t, T->va, HANDLE, lo_va, hi_va, back, MAXJOBS);
  if (n > MAXJOBS) { printf("test buffer too small\n"); exit(2); }
  const uint64_t before = mallocs;
  if (xnTmTexBackJobs(T->t, T->va, HANDLE, lo_va, hi_va, back, MAXJOBS) != n || mallocs != before) FAIL("%s: back: allocates for each call", T->name);
  if (xnTmTexBackJobs(T->t, T->va, HANDLE, lo_va, hi_va, NULL, 0) != n) FAIL("%s: back: count", T->name);
  const uint32_t cap = rnd(n + 1);
  GpuConvertJob *b = malloc(cap * sizeof *b + 1);
  if (xnTmTexBackJobs(T->t, T->va, HANDLE, lo_va, hi_va, b, cap) != n || memcmp(b, back, cap * sizeof *b)) FAIL("%s: back: short buffer", T->name);
  free(b);

  const uint64_t lo = (lo_va > T->va ? lo_va : T->va) - T->va, end = T->va + T->a.bytes;
  const uint64_t hi = hi_va <= T->va ? 0 : (hi_va < end ? hi_va : end) - T->va;
  XnCohJobList l = {0};
  if (lo < hi) xn_tex_emit_jobs((const XnCohTexAll *)&T->a, T->va, HANDLE, T->two ? STENCIL : 0, lo, hi, 1, 0, (XnCohConvertJob *)old, MAXJOBS, &l, NULL, 0);
  uint32_t m = 0;
  for (uint32_t i = 0; i < l.count; i++) if (old[i].texture != STENCIL) old[m++] = old[i];
  if (m != n || memcmp(old, back, n * sizeof *old)) FAIL("%s: back: %u jobs, the old engine has %u, or they differ", T->name, n, m);
  return n;
}
// Guest -> copy -> guest over [lo_va, hi_va). fault: 0 none; 3 a job back is missing, 4 one is too many, 5 the copy is wrong.
static void there_and_back(Sample *T, uint64_t lo_va, uint64_t hi_va, int fault) {
  const uint64_t end = T->va + T->a.bytes, lo = lo_va > T->va ? lo_va - T->va : 0, hi = (hi_va < end ? hi_va : end) - T->va;
  memcpy(trip.expect, trip.other, T->a.bytes);
  memcpy(trip.after, trip.other, T->a.bytes);
  const uint32_t nb = emit_back(T, lo_va, hi_va), n = emit(T, lo, hi);
  // The whole texture has the same jobs both ways, plane 0 first: one that is left out on the way there is too many back.
  const uint32_t skip = fault == 2 || fault == 3 ? rnd(nb) : NONE;
  for (uint32_t i = 0; i < n; i++) if (fault != 3 || i != skip) run(T, &jobs[i], lo, hi, THERE);
  if (fault == 4) trip.copy[0][rnd((uint32_t)T->a.plane[0].level[0].w << T->a.plane[0].e)] ^= (uint8_t)(1u << rnd(8));
  for (uint32_t i = 0; i < nb; i++) {
    uint32_t block;
    if (1u << back[i].kernel != execFormatBytes(T->metal, T->metal == 260 ? back[i].param[5] >> 1 & 3 : 0, &block))
      FAIL("%s: back: the executor refuses kernel %u for Metal format %u", T->name, back[i].kernel, T->metal);
    if (fault != 2 || i != skip) run(T, &back[i], lo, hi, BACK);
  }
  if (memcmp(trip.expect, trip.after, T->a.bytes)) {
    uint64_t at = 0;
    while (trip.expect[at] == trip.after[at]) at++;
    FAIL("%s: back: guest [%llx, %llx): byte %llx is %s", T->name, lo, hi, at, trip.after[at] == trip.other[at] ? "not written" :
         trip.expect[at] == trip.other[at] ? "written and was not read" : "wrong");
  }
  if (fault) return;
  back_ranges++, back_jobs += nb;
  for (uint64_t i = lo; i < hi; i++) back_bytes += trip.after[i] == trip.guest[i];
}
// The jobs of a box of one level write the box, all of it, and not one byte of anything else.
// fault: 0 none; 6 a job is missing; 7 the whole texture goes back.
static uint64_t boxes, box_jobs;
static void box_back(Sample *T, const XnTmBox *b, int fault) {
  const TexPlane *p = &T->a.plane[b->plane];
  const TexLevel *v = &p->level[b->level];
  const uint32_t x1 = b->x + b->w < v->w ? b->x + b->w : v->w, y1 = b->y + b->h < v->h ? b->y + b->h : v->h, z1 = b->z + b->d < v->d ? b->z + b->d : v->d;
  uint32_t n = 0;
  const uint32_t need = xnTmTexBoxJobs(T->t, T->va, HANDLE, b, back, MAXJOBS, &n);
  if (need > MAXJOBS) { printf("test buffer too small\n"); exit(2); }
  if (n != z1 - b->z) FAIL("%s: box: %u jobs for %u depths", T->name, n, z1 - b->z);
  if (!fault) {
    uint32_t cap = 0, m = 0, k;
    GpuConvertJob *a = NULL;
    while ((k = xnTmTexBoxJobs(T->t, T->va, HANDLE, b, a, cap, &m)) > cap) a = realloc(a, (cap = k) * sizeof *a);
    if (m != n || memcmp(a, back, n * sizeof *a)) FAIL("%s: box: a buffer that grows gives other jobs", T->name);
    free(a);
    boxes++, box_jobs += n;
  }
  if (fault == 6) n = xnTmTexBackJobs(T->t, T->va, HANDLE, 0, ~0ull, back, MAXJOBS);
  memcpy(trip.expect, trip.other, T->a.bytes);
  memcpy(trip.after, trip.other, T->a.bytes);
  for (uint32_t z = b->z; z < z1; z++)
    for (uint32_t y = b->y; y < y1; y++)
      for (uint32_t x = b->x; x < x1; x++) {
        const uint64_t o = (uint64_t)T->want[T->first[b->plane][b->level] + ((uint64_t)z * v->h + y) * v->w + x] << p->e;
        for (uint32_t i = 0; i < 1u << p->e; i++) trip.expect[o + i] = (uint8_t)~trip.other[o + i];
        uint64_t lo, hi;
        if (b->level < p->tail ? !xnTmTexBoxRow(T->t, b, z, (y >> p->bh) - (b->y >> p->bh), &lo, &hi) : !xnTmTexBoxRow(T->t, b, z, 0, &lo, &hi)) FAIL("%s: box: a row is missing", T->name);
        else if (o < lo || o + (1u << p->e) > hi) FAIL("%s: box: %llx is not in its row [%llx, %llx)", T->name, o, lo, hi);
      }
  const uint32_t skip = fault == 5 ? rnd(n) : NONE;
  for (uint32_t i = 0; i < n; i++) if (i != skip) run(T, &back[i], 0, T->a.bytes, BACK);
  if (memcmp(trip.expect, trip.after, T->a.bytes)) FAIL("%s: box %u,%u,%u %ux%ux%u of level %u: wrong bytes", T->name, b->x, b->y, b->z, b->w, b->h, b->d, b->level);
}
static void check_boxes(Sample *T) {
  const uint32_t planes = T->two ? 1 : T->a.planes;
  for (uint32_t p = 0; p < planes; p++) { // the copy: no byte of it is the one that lies in its place
    const uint32_t e = T->a.plane[p].e;
    const uint64_t first = T->first[p][0], end = p + 1 < T->a.planes ? T->first[p + 1][0] : T->texels;
    for (uint64_t i = first; i < end; i++)
      for (uint32_t k = 0; k < 1u << e; k++) trip.copy[p][((i - first) << e) + k] = (uint8_t)~trip.other[((uint64_t)T->want[i] << e) + k];
  }
  uint64_t texels = 0;
  for (uint32_t p = 0; p < planes; p++) for (uint32_t k = 0; k < T->d.levels; k++) texels += (uint64_t)T->a.plane[p].level[k].w * T->a.plane[p].level[k].h * T->a.plane[p].level[k].d;
  for (uint32_t go = 0; go < 6; go++) {
    XnTmBox b = {.plane = rnd(planes), .level = rnd(T->d.levels), .w = 1u << 20, .h = 1u << 20, .d = 1};
    const TexLevel *v = &T->a.plane[b.plane].level[b.level];
    b.z = rnd(v->d);
    if (T->a.d3) b.d = go & 1 ? v->d : 1 + rnd(v->d - b.z);
    if (go >= 2) b.x = rnd(v->w), b.y = rnd(v->h), b.w = 1 + rnd(v->w - b.x), b.h = 1 + rnd(v->h - b.y);
    box_back(T, &b, 0);
    fault_begin(), box_back(T, &b, 5), fault_end(5);
    const uint64_t w = b.w < v->w - b.x ? b.w : v->w - b.x, h = b.h < v->h - b.y ? b.h : v->h - b.y, d = b.d < v->d - b.z ? b.d : v->d - b.z;
    if (w * h * d < texels) fault_begin(), box_back(T, &b, 6), fault_end(6);
  }
}
static void check_back(Sample *T) {
  const uint64_t keep = seed; // the textures of the other checks stay the ones they were
  const uint64_t n = T->a.bytes, plane0 = T->a.planes > 1 ? T->first[1][0] : T->texels;
  trip.guest = malloc(n), trip.other = malloc(n), trip.expect = malloc(n), trip.after = malloc(n);
  noise(trip.guest, n);
  for (uint64_t i = 0; i < n; i++) trip.other[i] = (uint8_t)~trip.guest[i];
  for (uint32_t p = 0; p < 2; p++) {
    const uint64_t bytes = p < T->a.planes ? (p ? T->texels - plane0 : plane0) << T->a.plane[p].e : 0;
    noise(trip.copy[p] = malloc(bytes + 1), bytes);
  }
  two_textures += T->two;
  // Single parts, a few, up to all; from a part before the texture to one behind it.
  const uint64_t part0 = T->va / PART - 1, parts = (T->va + n + PART - 1) / PART + 1 - part0;
  for (uint32_t go = 0; go < 8; go++) {
    const uint64_t lo = part0 + rnd((uint32_t)parts), count = 1 + rnd((uint32_t[]){1, 1, 2, 4, 4, 12, 40, (uint32_t)parts}[go]);
    if ((lo + count) * PART <= T->va || lo * PART >= T->va + n) {
      if (emit_back(T, lo * PART, (lo + count) * PART)) FAIL("%s: back: jobs outside the texture", T->name);
    } else there_and_back(T, lo * PART, (lo + count) * PART, 0);
  }
  there_and_back(T, 0, ~0ull, 0);
  if (xnTmTexBackJobs(T->t, T->va, HANDLE, T->va + n, T->va, back, MAXJOBS)) FAIL("%s: back: jobs of an empty range", T->name);
  for (int fault = 2; fault < 5; fault++) {
    fault_begin();
    there_and_back(T, 0, ~0ull, fault);
    fault_end(fault);
  }
  check_boxes(T);
  // What the H check has to hold for one page: at most 256 jobs, and two images of each job's bytes in its ring.
  for (uint64_t at = T->va / PAGE * PAGE; at < T->va + n; at += PAGE) {
    const uint32_t k = xnTmTexBackJobs(T->t, T->va, HANDLE, at, at + PAGE, back, MAXJOBS);
    uint64_t ring = 0;
    for (uint32_t i = 0; i < k; i++) ring += 2 * back[i].bytes;
    if (k > most.jobs) most.jobs = k, memcpy(most.jobs_of, T->name, sizeof T->name);
    if (ring > most.ring) most.ring = ring, memcpy(most.ring_of, T->name, sizeof T->name);
  }
  free(trip.guest), free(trip.other), free(trip.expect), free(trip.after), free(trip.copy[0]), free(trip.copy[1]);
  seed = keep;
}

static void check_texture(Sample *T) {
  textures++;
  clear(T);
  range(T, 0, T->a.bytes);
  same(T, "whole");

  const uint32_t n = xnTmTexMips(T->t, NULL, 0);
  XnTmMip *m = malloc(n * sizeof *m);
  if (xnTmTexMips(T->t, m, n / 2) != n || xnTmTexMips(T->t, m, n) != n || !n) FAIL("%s: mip count", T->name);
  check_mips(T, m, n);
  uint32_t plain = 0; // ranges without the cut: one per level and slab
  for (uint32_t p = 0; p < T->a.planes; p++)
    for (uint32_t k = 0; k < T->d.levels; k++) plain += up(T->a.plane[p].level[k].d, T->a.plane[p].bd);
  if (n < plain) FAIL("%s: %u ranges, not %u", T->name, n, plain);
  holes += n > plain;
  fault_begin(); // the last 16 KiB or block of one range is missing
  XnTmMip *cut = &m[rnd(n)];
  const uint64_t c = chunk_of(T, cut->at), last = (cut->bytes - 1) / c * c;
  cut->bytes = last;
  check_mips(T, m, n);
  fault_end(0);
  free(m);

  fault_begin(); // one job is missing
  clear(T);
  const uint32_t nj = emit(T, 0, T->a.bytes), skip = rnd(nj);
  for (uint32_t i = 0; i < nj; i++) if (i != skip) run(T, &jobs[i], 0, T->a.bytes, READ);
  same(T, "one job left out");
  fault_end(1);

  if (T->a.bytes <= 4u << 20) in_parts(T, 1, 0, "16 KiB parts");
  in_parts(T, 4, 0, "64 KiB");
  in_parts(T, 12, 1, "random parts");
  if (texBits(T->d.format).block > 1) in_parts(T, 5, 1, "random parts"), in_parts(T, 40, 1, "random parts");
}

// keys
typedef struct { uint64_t key[4]; TexDesc d; } Keyed;
static Keyed *keyed;
static uint32_t nkeyed, ckeyed;
static int by_key(const void *a, const void *b) { return memcmp(a, b, sizeof(uint64_t[4])); }
static void check_keys(const TexDesc *d) {
  uint64_t key[4], other[4];
  TexAll a, b;
  if (!xnTmTexKey(d, key) || texAll(d, &a, NULL)) return;
  if (nkeyed == ckeyed) keyed = realloc(keyed, (ckeyed = ckeyed ? ckeyed * 2 : 1024) * sizeof *keyed);
  memcpy(keyed[nkeyed].key, key, sizeof key), keyed[nkeyed++].d = *d;
  for (uint32_t i = 0; i < 9; i++)
    for (int by = -1; by <= 1; by += 2) {
      TexDesc x = *d;
      uint32_t *f[9] = {&x.format, &x.dimension, &x.width, &x.height, &x.depth, &x.levels, &x.slices, &x.samples, &x.mode};
      *f[i] += (uint32_t)by;
      if (xnTmTexKey(&x, other) && !memcmp(key, other, sizeof key)) FAIL("key: field %u does not count", i);
    }
  static const uint32_t flag[] = {8, 0x10, 0x20, 0x40, 0x80, 0x100000, 0x400000, 0x80000000u, 0xfffffff8u};
  for (uint32_t i = 0; i < sizeof flag / sizeof *flag; i++) {
    TexDesc x = *d;
    x.flags = flag[i];
    if (texAll(&x, &b, NULL) || memcmp(&a, &b, sizeof a) || b.nmeta || !xnTmTexKey(&x, other) || memcmp(key, other, sizeof key))
      FAIL("flags %x change the layout or the key", flag[i]);
  }
  for (uint32_t i = 0; i < 4; i++) {
    TexDesc x = *d;
    if (i < 3) x.flags = 1u << i; else x.samples = 2;
    if (xnTmTexKey(&x, other) || xnTmTexMake(&x, NULL)) FAIL("a writable or multisample texture is taken");
  }
}
static void check_all_keys(void) {
  qsort(keyed, nkeyed, sizeof *keyed, by_key);
  uint32_t different = nkeyed != 0;
  for (uint32_t i = 1; i < nkeyed; i++) {
    if (by_key(&keyed[i - 1], &keyed[i])) different++;
    else if (memcmp(&keyed[i - 1].d, &keyed[i].d, sizeof(TexDesc))) FAIL("two descs with one key");
  }
  printf("keys: %u descs, %u of them different\n", nkeyed, different);
}

static uint32_t full(uint32_t w, uint32_t h, uint32_t d) {
  uint32_t n = 1;
  while ((w | h | d) >> n) n++;
  return n;
}
ExecObject *execObject(ExecHandle h) { (void)h; return NULL; } // for exec_check.c, which is here for execFormatBytes
static uint32_t shard, shards = 1, nth; // this run checks every shards-th texture, from the shard-th on; the keys of all
static int one(const TexDesc *d) {
  Sample T;
  if (!make(&T, d)) return 0;
  check_keys(d);
  if (nth++ % shards != shard) { drop(&T); return 0; }
  check_texture(&T);
  check_back(&T);
  drop(&T);
  return 1;
}

int main(int argc, char **argv) {
  if (argc == 3) shard = (uint32_t)atoi(argv[1]), shards = (uint32_t)atoi(argv[2]);
  if (!shards || shard >= shards) return 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  __sanitizer_install_malloc_and_free_hooks(on_malloc, on_free);
  // 1, 2, 4, 8, 16 bytes; BC of 8 and 16; two planes.
  static const uint32_t formats[] = {61, 56, 28, 10, 2, 71, 98, 20};
  static const uint32_t size[][2] = {{1, 1}, {4, 4}, {17, 9}, {64, 64}, {100, 60}, {128, 128}, {257, 129}, {300, 1000}, {513, 40}, {512, 512}, {1024, 300}};
  static const uint32_t volume[][3] = {{1, 1, 1}, {17, 9, 5}, {64, 64, 64}, {100, 60, 33}, {33, 130, 20}, {128, 128, 9}};
  enum { NF = sizeof formats / sizeof *formats, NS = sizeof size / sizeof *size, NV = sizeof volume / sizeof *volume };
  static uint32_t modes[4][32]; // textures per kind and mode
  for (uint32_t f = 0; f < NF; f++)
    for (uint32_t mode = 0; mode < 32; mode++)
      for (uint32_t kind = 0; kind < 4; kind++) // 1D, 2D (and arrays), cube, volume
        for (uint32_t go = 0; go < (kind == 1 ? 8u : 5u); go++) {
          const uint32_t *s = size[rnd(NS)], *v = volume[rnd(NV)];
          TexDesc d = {.format = formats[f], .dimension = kind == 0 ? 1 : kind == 3 ? 3 : 2, .width = s[0], .height = s[1], .depth = 1,
                       .slices = 1, .samples = 1, .mode = mode};
          if (kind == 0) d.width = (uint32_t[]){1, 100, 1000, 16384}[rnd(4)], d.height = 1, d.slices = 1 + rnd(3);
          if (kind == 1) d.slices = go & 1 ? 1 : 1 + rnd(5);
          if (kind == 2) d.height = d.width = s[0] < 600 ? s[0] : 256, d.slices = 6;
          if (kind == 3) d.width = v[0], d.height = v[1], d.depth = v[2];
          const uint32_t most = full(d.width, d.height, d.depth);
          d.levels = go % 3 == 0 ? 1 : go % 3 == 1 ? most : 1 + rnd(most);
          modes[kind][mode] += (uint32_t)one(&d);
        }
  // Every format there is, at one size with mips.
  uint32_t nformats = 0;
  for (uint32_t f = 0; f < 256; f++) {
    uint32_t any = 0;
    for (uint32_t mode = 0; mode < 32; mode += 9) // linear, 64 KiB standard, 64 KiB, 64 KiB_R_X
      any |= (uint32_t)one(&(TexDesc){.format = f, .dimension = 2, .width = 300, .height = 200, .depth = 1, .levels = 9, .slices = 2, .samples = 1, .mode = mode});
    nformats += any;
  }
  // Large block-compressed ones.
  static const uint32_t large[][4] = {{2048, 2048, 12, 1}, {1024, 1024, 11, 2}, {3000, 1100, 5, 1}, {4096, 512, 13, 1}, {512, 512, 1, 3}, {520, 1030, 11, 1}, {1024, 2048, 3, 1}};
  uint32_t nlarge = 0;
  for (uint32_t mode = 0; mode < 32; mode++)
    for (uint32_t f = 0; f < 2; f++)
      for (uint32_t i = 0; i < sizeof large / sizeof *large; i++)
        nlarge += (uint32_t)one(&(TexDesc){.format = f ? 98 : 71, .dimension = 2, .width = large[i][0], .height = large[i][1], .depth = 1,
                                 .levels = large[i][2], .slices = large[i][3], .samples = 1, .mode = mode});
  check_all_keys();
  static const char *const kinds[4] = {"1D", "2D", "cube", "volume"};
  for (uint32_t k = 0; k < 4; k++) {
    printf("%-6s textures per mode:", kinds[k]);
    for (uint32_t m = 0; m < 32; m++) if (modes[k][m]) printf(" %u:%u", m, modes[k][m]);
    printf("\n");
  }
  printf("%llu textures, %u formats, %llu ranges, %llu jobs, %llu texels read\n", textures, nformats, ranges_run, jobs_run, texels_read);
  printf("%llu textures with a padding column of blocks, cut out of their ranges\n", holes);
  printf("%u large block-compressed textures\n", nlarge);
  printf("back: %llu ranges, %llu jobs, %llu bytes the same again, none outside; %llu textures without their stencil, which is a second one\n",
         back_ranges, back_jobs, back_bytes, two_textures);
  printf("box: %llu boxes of one level, %llu jobs\n", boxes, box_jobs);
  printf("back: most jobs for one 64 KiB page %u (%s)\n", most.jobs, most.jobs_of);
  printf("back: most ring for one 64 KiB page %llu KiB (%s)\n", most.ring >> 10, most.ring_of);
  static const char *const what[FAULTS] = {"mip range cut", "job left out", "back: job left out", "back: job too many", "back: copy wrong", "box: job left out", "box: whole texture"};
  for (uint32_t i = 0; i < FAULTS; i++) {
    printf("planted: %-18s %u, found %u\n", what[i], planted[i], caught[i]);
    if (!planted[i] || caught[i] != planted[i]) fails++;
  }
  free(keyed);
  if (fails) printf("FAILED: %llu\n", fails); else printf("PASS\n");
  return fails != 0;
}
