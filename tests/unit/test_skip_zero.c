// XN_TEXMEM_SKIP_ZERO, a new texture's levels are not zeroed when the conversion call that comes next fills them (the call part
// of src/exec/xn_fill_whole.h, with the proof the counter uses). test_skip_zero.py plants faults. No GPU.
//
// Each texture has a map with one entry for each block of each level and slice. At first all are OLD: what the texture before left in that
// memory. A call goes through the steps of t_jobs_live in their order: note the new textures, drop jobs, judge, decide, encode job by job. It
// can leave at every step. Afterwards not one entry may be OLD, in no case. And where a call fills a level, it must not have been zeroed.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_fill_whole.h"
static int bad;
#define CHECK(x, ...) do { if (!(x) && bad++ < 8) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, ": %s\n", #x); } } while (0)
static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 11) % n); }
static uint32_t at(uint32_t n, uint32_t m) { return n >> m ? n >> m : 1; }
static uint32_t in_blocks(const XnFillTex *t, uint32_t n, uint32_t m) { return (at(n, m) + t->block - 1) / t->block; }

enum { TEX = 3, JOBS = 8192, NEVER = 1 << 30 };
enum { ZERO, NEW, OLD, THEIRS };
typedef struct { XnFillTex shape; uint8_t *map[XN_FILL_LEVELS]; uint32_t zeroed, gone; int due, other; } Tex;   // other: somebody else zeroes it, and puts something in, before the decision
typedef struct { Tex t[TEX]; XnFillRect job[JOBS]; uint8_t drop[JOBS]; uint32_t n; } Case;   // job.of: the texture
static Case k;
static uint32_t size(const XnFillTex *t, uint32_t m) { return in_blocks(t, t->width, m) * in_blocks(t, t->height, m) * t->slices * at(t->depth, m); }
static void tex_new(uint32_t i, XnFillTex shape) {
  Tex *t = &k.t[i];
  for (uint32_t m = 0; m < XN_FILL_LEVELS; m++) { free(t->map[m]); t->map[m] = NULL; }
  *t = (Tex){.shape = shape, .due = 1};
  for (uint32_t m = 0; m < shape.levels; m++) {
    if (!(t->map[m] = malloc(size(&shape, m)))) abort();
    memset(t->map[m], OLD, size(&shape, m));
  }
}
static int zero(XnFillCall *c, const XnFillOne *x, uint32_t levels) {   // as fill_zero in exec_metal.m
  Tex *t = &k.t[x->id];
  if (!t->due && c->step != XN_FILL_DECIDED) return 0;
  t->due = 0;
  for (uint32_t m = 0; m < t->shape.levels; m++) if (levels >> m & 1) { memset(t->map[m], ZERO, size(&t->shape, m)); t->zeroed |= 1u << m; }
  return 1;
}
static void gone(XnFillCall *c, const XnFillOne *x) { (void)c; k.t[x->id].gone++; }
static void encode(const XnFillRect *r) {
  Tex *t = &k.t[r->of];
  if (r->level >= t->shape.levels || r->slice >= t->shape.slices * at(t->shape.depth, r->level)) return;
  const uint32_t w = in_blocks(&t->shape, t->shape.width, r->level), h = in_blocks(&t->shape, t->shape.height, r->level);
  const uint32_t rows = r->keeps || r->kind ? r->h / 2u : r->h;   // the rest of the rectangle keeps what is there
  for (uint32_t y = r->y; y < (uint32_t)r->y + rows && y < h; y++)
    for (uint32_t x = r->x; x < (uint32_t)r->x + r->w && x < w; x++) t->map[r->level][((size_t)r->slice * h + y) * w + x] = NEW;
}
// leave: 0 before the jobs are dropped, 1 right behind that, 2 + i before job i is encoded.
static int call(int skip, uint32_t leave) {
  static XnFillRect final[JOBS], sorted[JOBS];
  __attribute__((cleanup(xnFillEnd))) XnFillCall c = {.skip = skip, .zero = zero, .gone = gone};
  for (uint32_t i = 0; i < TEX; i++) {
    const int noted = xnFillAdd(&c, i, 0, k.t[i].shape) != NULL;
    CHECK(noted, "texture %u is not followed", i);
    if (!skip || !noted) (void)zero(&c, &(XnFillOne){.id = i}, UINT32_MAX);   // with every level zeroed
  }
  for (uint32_t i = 0; i < TEX; i++) if (k.t[i].other) {
    for (uint32_t m = 0; m < k.t[i].shape.levels; m++) memset(k.t[i].map[m], THEIRS, size(&k.t[i].shape, m));
    k.t[i].due = 0;
  }
  if (leave == 0) return 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < k.n; i++) if (!k.drop[i]) final[n++] = k.job[i];
  if (leave == 1 || !n) return 0;
  const XnFillRect *list = final;
  uint32_t listed = n;
#ifdef JUDGE_BEFORE_THE_FILTER
  list = k.job; listed = k.n;
#endif
  for (uint32_t i = 0, a = 0; i < TEX; i++) {
    c.tex[i].first = a;
    for (uint32_t q = 0; q < listed; q++) if (list[q].of == i) sorted[a++] = list[q];
    c.tex[i].jobs = a - c.tex[i].first;
  }
  xnFillJudge(&c, sorted);
  if (skip) xnFillDecide(&c);
  for (uint32_t i = 0; i < n; i++) {
    if (leave == 2 + i) return 0;
    encode(&final[i]);
  }
  xnFillDone(&c);
  return 1;
}
static uint32_t old_left(uint32_t *where) {
  uint32_t left = 0;
  for (uint32_t i = 0; i < TEX; i++)
    for (uint32_t m = 0; m < k.t[i].shape.levels; m++)
      for (uint32_t b = 0, all = size(&k.t[i].shape, m); b < all; b++) if (k.t[i].map[m][b] == OLD) { left++; *where = i << 8 | m; }
  return left;
}
static void run(const char *what, int skip, uint32_t leave) {
  for (uint32_t i = 0; i < TEX; i++) { const int other = k.t[i].other; tex_new(i, k.t[i].shape); k.t[i].other = other; }
  (void)call(skip, leave);
  uint32_t where = 0;
  const uint32_t left = old_left(&where);
  CHECK(!left, "%s, switch %d, leaves at %u: %u blocks of texture %u level %u show old memory", what, skip, leave, left, where >> 8, where & 255);
  for (uint32_t i = 0; i < TEX; i++) if (k.t[i].other) CHECK(!skip || !k.t[i].zeroed, "%s: what somebody else put into texture %u is zeroed away", what, i);
  for (uint32_t i = 0; i < TEX; i++) CHECK(k.t[i].gone == 1 && !k.t[i].due, "%s: texture %u is not settled", what, i);
}
static uint32_t cut(uint32_t of, uint32_t m, uint32_t tw, uint32_t th) {   // one level as tiles; returns the first job
  const XnFillTex *t = &k.t[of].shape;
  const uint32_t w = in_blocks(t, t->width, m), h = in_blocks(t, t->height, m), first = k.n;
  for (uint32_t s = 0; s < t->slices * at(t->depth, m); s++)
    for (uint32_t y = 0; y < h; y += th)
      for (uint32_t x = 0; x < w; x += tw) {
        if (k.n == JOBS) abort();
        k.drop[k.n] = 0;
        k.job[k.n++] = (XnFillRect){.of = of, .level = (uint16_t)m, .slice = (uint16_t)s, .x = (uint16_t)x, .y = (uint16_t)y, .w = (uint16_t)(w - x < tw ? w - x : tw), .h = (uint16_t)(h - y < th ? h - y : th)};
      }
  return first;
}
static const XnFillTex kSmall = {8, 8, 1, 1, 1, 4, 8};
// The texture filled as given: nothing of it is zeroed. Then each piece alone: too small by a column or a row, away, dropped late, and the
// call left before it.
static void named(const char *what, XnFillTex shape, uint32_t tw, uint32_t th) {
  for (uint32_t i = 0; i < TEX; i++) k.t[i].other = 0;
  k.t[0].shape = shape; k.t[1].shape = k.t[2].shape = kSmall;
  k.n = 0;
  for (uint32_t m = 0; m < shape.levels; m++) (void)cut(0, m, tw, th);
  const uint32_t mine = k.n;
  (void)cut(1, 0, 2, 2);   // texture 2 gets nothing at all
  run(what, 1, NEVER);
  CHECK(k.t[0].zeroed == 0 && k.t[1].zeroed == 0 && k.t[2].zeroed == 1, "%s: zeroed 0x%x 0x%x 0x%x", what, k.t[0].zeroed, k.t[1].zeroed, k.t[2].zeroed);
  run(what, 0, NEVER);
  run(what, 1, 0);
  run(what, 1, 1);
  for (uint32_t i = 0; i < TEX; i++) { k.t[i].other = 1; run("somebody else was first", 1, NEVER); run("somebody else was first", 1, 1); run("somebody else was first", 1, 2); k.t[i].other = 0; }
  for (uint32_t i = 0; i < mine; i++) {
    const XnFillRect was = k.job[i];
    if (was.w > 1) { k.job[i].w--; run("a column is missing", 1, NEVER); k.job[i] = was; }
    if (was.h > 1) { k.job[i].h--; run("a row is missing", 1, NEVER); k.job[i] = was; }
    if (was.level) { k.job[i].level--; run("it goes to the level before", 1, NEVER); k.job[i] = was; }
    if (was.slice) { k.job[i].slice--; run("it goes to the slice before", 1, NEVER); k.job[i] = was; }
    k.job[i].keeps = 1; run("it keeps what is there", 1, NEVER); k.job[i] = was;
    k.drop[i] = 1; run("it is dropped late", 1, NEVER); k.drop[i] = 0;
    run("the call is left before it", 1, 2 + i);
  }
}
static void random_calls(void) {
  uint32_t left_out = 0, zeroed = 0;
  for (uint32_t round = 0; round < 20000; round++) {
    k.n = 0;
    for (uint32_t i = 0; i < TEX; i++) {
      const int bc = rnd(4) != 0, d3 = rnd(6) == 0;
      XnFillTex t = {.width = 1 + rnd(100), .height = 1 + rnd(100), .depth = d3 ? 1 + rnd(5) : 1, .slices = d3 ? 1 : 1 + rnd(3), .levels = 1, .block = bc ? 4 : 1, .bytes = 8};
      if (!bc) { t.width = 1 + t.width % 20; t.height = 1 + t.height % 20; }
      while (at(t.width, t.levels - 1) > 1 || at(t.height, t.levels - 1) > 1) t.levels++;
      k.t[i].shape = t;
      for (uint32_t m = 0; m < t.levels; m++) {
        const uint32_t w = in_blocks(&t, t.width, m), h = in_blocks(&t, t.height, m);
        if (rnd(8) == 0) continue;
        (void)cut(i, m, rnd(2) ? w : (w + 3) / 4, rnd(2) ? h : (h + 3) / 4);
      }
    }
    for (uint32_t i = k.n; i > 1; i--) { const uint32_t q = rnd(i); const XnFillRect a = k.job[i - 1]; k.job[i - 1] = k.job[q]; k.job[q] = a; }
    for (uint32_t i = 0; i < k.n; i++) {
      XnFillRect *r = &k.job[i];
      switch (rnd(60)) {
        case 0: k.drop[i] = 1; break;
        case 1: if (r->w > 1) r->w--; break;
        case 2: if (r->h > 1) r->h--; break;
        case 3: r->keeps = 1; break;
        case 4: r->kind = 1; break;
        case 5: if (r->level) r->level--; break;
        case 6: if (r->slice) r->slice--; break;
        case 7: if (r->x) r->x--; break;
        default: break;
      }
    }
    run("random", 1, rnd(3) ? (uint32_t)NEVER : rnd(k.n + 3));
    for (uint32_t i = 0; i < TEX; i++)
      for (uint32_t m = 0; m < k.t[i].shape.levels; m++) if (k.t[i].zeroed >> m & 1) zeroed++; else left_out++;
    if (round % 16 == 0) run("random", 0, NEVER);
  }
  CHECK(left_out > 20000 && zeroed > 20000, "the random calls are one-sided: %u left out, %u zeroed", left_out, zeroed);
  printf("test_skip_zero: %u levels left out, %u zeroed\n", left_out, zeroed);
}
int main(void) {
  named("whole tiles", (XnFillTex){256, 256, 1, 1, 1, 4, 16}, 16, 16);
  named("partial tiles", (XnFillTex){260, 132, 1, 1, 1, 4, 16}, 16, 16);
  named("ends inside a block, down to 1 x 1", (XnFillTex){130, 67, 1, 1, 8, 4, 8}, 16, 8);
  named("small levels that share a tail", (XnFillTex){16, 16, 1, 1, 5, 4, 16}, 64, 64);
  named("slices", (XnFillTex){32, 32, 1, 6, 6, 4, 8}, 4, 4);
  named("depth", (XnFillTex){16, 16, 8, 1, 5, 4, 8}, 4, 4);
  named("not block-compressed", (XnFillTex){33, 17, 1, 2, 6, 1, 4}, 64, 64);
  random_calls();
  if (bad) { fprintf(stderr, "test_skip_zero: %d wrong\n", bad); return 1; }
  puts("test_skip_zero: right");
  return 0;
}
