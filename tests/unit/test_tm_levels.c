// Which textures src/gfx/xn_tm_game.c gives to the [TM_LEVELS] counts, with which sizes, and only with
// XNATIVE_MEMGATE=1. The stand-ins are those of test_tm_safe.c. The counts themselves: tests/texmem/levels.rs.
#define main safe_main
#include "test_tm_safe.c"
#undef main
#include "xn_bc.h"

static uint32_t take(uint64_t va, uint32_t dxgi, uint32_t metal, uint32_t size, uint32_t levels, uint32_t slices) {
  const TexDesc d = {.format = dxgi, .dimension = 2, .width = size, .height = size, .depth = 1, .levels = levels, .slices = slices, .samples = 1, .mode = 9};
  const ExecTextureDesc t = {metal, slices > 1 ? 3 : 2, size, size, 1, levels, slices, 1, 1};
  uint32_t id = 0, h = 0, st = 0;
  if (!o->take(g, &d, va, &t, 0, &id, &h, &st)) { printf("%s: the owner did not take the texture\n", now); exit(2); }
  return id;
}
// loading and streaming, by chance: is what the executor holds what something names?
enum { MANY = 24 };
typedef struct { uint32_t id, h, at, levels, row, first; uint64_t want[16][CELLS]; int named; XnTmTex *l; } One;
static uint32_t dice(uint32_t *s, uint32_t n) { *s = *s * 1664525u + 1013904223u; return (uint32_t)((uint64_t)*s * n >> 32); }
static void name_from(One *x, uint32_t first) {
  const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, first << 12 | (x->levels - 1) << 16, x->row, 1, ~x->row, 0};
  o->name(g, w, 1);
  x->first = first; x->named = 1;
}
static void pages(uint32_t at, uint32_t n, int there, uint32_t *next) {
  uint32_t p[PAGES];
  GpuConvertJob j[512];
  for (uint32_t i = 0; i < n; i++) { gone[at + i] = !there; moved[at + i] = there ? (*next)++ : 0; p[i] = there ? moved[at + i] : XN_TM_NO_PAGE; }
  // Every other time as the run the executor tells at once (XN_TEXMEM_MAPS): one edit per page, and the jobs with the first.
  static int as_run;
  XnTmEdit e[PAGES];
  if ((as_run = !as_run)) {
    for (uint32_t i = 0; i < n; i++) e[i] = (XnTmEdit){.va = VA + (at + i) * (uint64_t)PAGE, .pages = p + i, .n = 1};
    xnTmGameMappedRun(g, e, n);
  }
  for (uint32_t i = 0; i < (as_run ? n : 1); i++) {
    const uint32_t k = as_run ? xnTmGameMapped(g, e[i].va, e[i].pages, 1, j, 512) : xnTmGameMapped(g, VA + at * (uint64_t)PAGE, p, n, j, 512);
    if (k > 512 || (i && k)) { printf("too many jobs for the test\n"); exit(2); }
    jobs_in(j, k);
    xnTmGameMappedDone(g);
  }
}
static void scans(One *x, uint32_t n, int times) {
  XnTm *tm = xnTmGameOwner(g);
  while (times--) {
    xnTmScanBegin(tm);
    for (uint32_t i = 0; i < n; i++) {
      const uint32_t mips = ((1u << x[i].levels) - 1) & ~((1u << x[i].first) - 1);
      if (x[i].named) xnTmScanSaw(tm, &x[i].id, &mips, 1);
    }
    xnTmScanEnd(tm, 1, arrivals);
    while (xnTmCollect(tm, 64, arrivals)) {}
  }
}
static uint64_t bytes(const uint64_t *c) { uint64_t n = 0; for (int i = 0; i < CELLS; i++) n += (uint64_t)__builtin_popcountll(c[i]) * 4096; return n; }
// What was found: textures that hold more than is named, levels named and not held, levels held and not filled.
typedef struct { uint32_t looked, more, less, holes; uint64_t held, named; } Found;
static void look(One *x, uint32_t n, Found *f) {
  for (uint32_t i = 0; i < n; i++) {
    if (!x[i].named) continue;
    uint64_t any = 0;
    for (uint32_t k = 0; k < 16; k++) any += bytes(filled[x[i].h % TEXTURES][k]);
    f->less += told[x[i].h % TEXTURES] > x[i].first;
    if (!any) continue;   // it has no storage yet
    f->looked++;
    for (uint32_t k = 0; k < x[i].levels; k++) { if (k >= told[x[i].h % TEXTURES]) f->held += bytes(x[i].want[k]); if (k >= x[i].first) f->named += bytes(x[i].want[k]); }
    f->more += told[x[i].h % TEXTURES] < x[i].first;
    for (uint32_t k = x[i].first; k < x[i].levels; k++) {
      XnTmMip m[512];
      const uint32_t c = xnTmTexMips(x[i].l, m, 512);
      int all = 1;
      for (uint32_t q = 0; q < c; q++) if (m[q].mip == k) for (uint64_t b = x[i].at + m[q].at / PAGE; b <= x[i].at + (m[q].at + m[q].bytes - 1) / PAGE && b < PAGES; b++) all &= !gone[b];
      for (int b = 0; all && b < CELLS; b++) if (x[i].want[k][b] & ~filled[x[i].h % TEXTURES][k][b]) { f->holes++; break; }
    }
  }
}
static void by_chance(uint32_t seed) {
  static const uint32_t mode[] = {9, 5, 25, 27}, side[] = {128, 192, 256, 512, 768, 1024};
  uint32_t s = seed * 7919 + 1, n = 0, next = 1000;
  One x[MANY] = {0};
  memset(gone, 0, sizeof gone); memset(moved, 0, sizeof moved);
  begin("by_chance");
  if (xnTmGameShare(g) != 2) exit(2);
  for (uint32_t tries = 0; tries < 200 && n < MANY; tries++) {
    const uint32_t w = side[dice(&s, 6)], h = side[dice(&s, 6)], slices = 1 + (dice(&s, 4) == 0), dxgi = dice(&s, 2) ? 98 : 71;
    uint32_t levels = 1; while ((w | h) >> levels) levels++;
    const TexDesc d = {.format = dxgi, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = levels, .slices = slices, .samples = 1, .mode = mode[dice(&s, 4)]};
    const ExecTextureDesc t = {dxgi == 98 ? 152 : 130, slices > 1 ? 3 : 2, w, h, 1, levels, slices, 1, 1};
    char why[96];
    One *o1 = &x[n];
    *o1 = (One){0};   // one that did not count may have been here
    if (!(o1->l = xnTmTexMake(&d, why))) continue;
    const uint32_t k = (uint32_t)((xnTmTexBytes(o1->l) + PAGE - 1) / PAGE);
    if (k > PAGES) { xnTmTexFree(o1->l); continue; }
    o1->at = dice(&s, PAGES - k + 1);
    uint32_t st = 0;
    if (!o->take(g, &d, VA + o1->at * (uint64_t)PAGE, &t, 0, &o1->id, &o1->h, &st)) { xnTmTexFree(o1->l); continue; }
    o1->levels = levels; o1->row = n + 1;
    o->row(g, o1->row, 1, o1->id);
    static GpuConvertJob j[8192];
    const uint32_t c = xnTmTexJobs(o1->l, &(XnTmRange){.id = o1->id, .handle = o1->h, .va = VA + o1->at * (uint64_t)PAGE, .hi = xnTmTexBytes(o1->l)}, 0, j, 8192);
    if (c > 8192) exit(2);
    for (uint32_t i = 0; i < c; i++) cover(o1->want[j[i].level], &j[i]);
    int same = 0;
    for (uint32_t i = 0; i < n; i++) same |= x[i].id == o1->id;
    if (same) xnTmTexFree(o1->l); else n++;
  }
  Found f = {0};
  for (int round = 0; round < 40; round++) {
    for (uint32_t step = dice(&s, 12); step--;) {
      One *y = &x[dice(&s, n)];
      switch (dice(&s, 8)) {
        case 0: case 1: name_from(y, dice(&s, y->levels)); break;
        case 2: y->named = 0; break;                                                  // its descriptor is overwritten
        case 3: { const uint32_t at = dice(&s, PAGES), k = 1 + dice(&s, PAGES - at); pages(at, k < 9 ? k : 9, 0, &next); break; }
        case 4: { const uint32_t at = dice(&s, PAGES), k = 1 + dice(&s, PAGES - at); pages(at, k < 17 ? k : 17, 1, &next); break; }
        case 5: o->sync(g); break;
        case 6: { const uint32_t use = XN_TM_USE(y->id, dice(&s, y->levels)); if (!y->named) break; o->hold(g, &use, 1); o->sync(g); o->let_go(g, &use, 1); break; }
        case 7: {   // what streaming does: only coarser levels are named, and the pages of the others go at once
          const uint32_t first = dice(&s, y->levels);
          name_from(y, 0); o->sync(g); name_from(y, first);
          const uint32_t k = 1 + dice(&s, 4);
          if (first && y->at + k <= PAGES) pages(y->at, k, 0, &next);
          break;
        }
      }
    }
    for (uint32_t i = 0; i < n; i++) if (x[i].named && told[x[i].h % TEXTURES] > x[i].first) f.less++;   // at any time
    if (dice(&s, 3)) { scans(x, n, 1); continue; }
    o->sync(g); scans(x, n, 4); o->sync(g);
    look(x, n, &f);
  }
  for (uint32_t i = 0; i < n; i++) { o->give(g, x[i].id); xnTmTexFree(x[i].l); }
  static uint32_t bad;
  if ((f.more || f.less || f.holes) && bad++ < 4)
    printf("seed %u, %u textures looked at: %u hold more than is named (%llu KiB for %llu), %u less, %u levels with holes\n", seed, f.looked, f.more, (unsigned long long)f.held >> 10, (unsigned long long)f.named >> 10, f.less, f.holes);
  fails += f.more || f.less || f.holes;
  end();
  memset(gone, 0, sizeof gone); memset(moved, 0, sizeof moved);
}
// Four pages of level 0 are named, converted, named no more and taken away.
static void taken_away(void) {
  uint32_t next = 1000;
  memset(gone, 0, sizeof gone); memset(moved, 0, sizeof moved);
  begin("taken_away");
  if (xnTmGameShare(g) != 2) exit(2);
  One x = {.id = take(VA, 98, 152, 1024, 11, 1), .levels = 11, .row = 7};
  o->row(g, 7, 1, x.id);
  name_from(&x, 0); o->sync(g);
  CHECK(first_told == 0, "level 0 named, told %u", first_told);
  name_from(&x, 3);
  pages(0, 22, 0, &next);   // all of it: whatever order the levels lie in
  scans(&x, 1, 4); o->sync(g);
  CHECK(first_told == 3, "only level 3 is named and the pages are gone, but the executor holds from level %u on", first_told);
  end();
  memset(gone, 0, sizeof gone); memset(moved, 0, sizeof moved);
}
int main(int argc, char **argv) {
  alarm(100);
  XnTmLevels l;
  for (int on = 0; on < 2; on++) {
    if (on) setenv("XNATIVE_MEMGATE", "1", 1); else unsetenv("XNATIVE_MEMGATE");
    begin(on ? "on" : "off");
    const uint32_t id[4] = {take(VA, 98, 152, 1024, 11, 1), take(VA + 32 * PAGE, 98, 152, 512, 10, 2),   // BC7: large, and a large array
                            take(VA + 50 * PAGE, 98, 152, 128, 8, 1), take(VA + 52 * PAGE, 28, 70, 256, 1, 1)};   // small, not compressed
    for (int i = 0; i < 4; i++) xnTmName(xnTmGameOwner(g), id[i], i ? ~0u : 0x7fc);   // the first: from level 2 on
    xnTmLevelsFrame(xnTmGameOwner(g), &l);
    const uint64_t one = xnBcBytes(152, 1024, 1024, 11, 1), two = xnBcBytes(152, 512, 512, 10, 2);
    const uint64_t from2 = xnBcBytes(152, 256, 256, 9, 1);
    if (!on) { CHECK(!l.textures && !l.whole && !l.looked, "counted while off"); end(); continue; }
    CHECK(l.textures == 2 && l.whole == one + two, "%llu textures, %llu bytes", l.textures, l.whole);
    CHECK(l.named == from2 + two && l.paged == l.named, "named %llu, with pages %llu", l.named, l.paged);
    CHECK(!l.above && !l.partly && !l.mixed && !l.empty && l.begun == 2, "above %llu partly %llu mixed %llu begun %llu", l.above, l.partly, l.mixed, l.begun);
    xnTmName(xnTmGameOwner(g), id[0], 0x7ff);
    // The second slice of the array loses its pages: its first level is another one now.
    const uint64_t slab = 512 * 512 * 4 / 3;
    uint32_t none[6]; memset(none, 0xff, sizeof none);
    xnTmMapped(xnTmGameOwner(g), VA + 32 * PAGE + (slab + PAGE - 1) / PAGE * PAGE, none, 6, arrivals, NULL);
    xnTmLevelsFrame(xnTmGameOwner(g), &l);
    CHECK(l.finer == 1 && l.kept_bytes == from2 && l.kept_pieces == 4 + 1 + 7, "finer %llu kept %llu pieces %llu", l.finer, l.kept_bytes, l.kept_pieces);
    CHECK(l.mixed == 1 && l.mixed_bytes == two / 2, "mixed %llu, %llu bytes", l.mixed, l.mixed_bytes);
    end();
  }
  // XNATIVE_TEXMEM=shared-all: the executor hears of the first needed level, a finer one at once, a coarser one when its work ended.
  places_on = 1;
  begin("shared-all");
  CHECK(xnTmGameShare(g) == 2, "the large textures have all their levels");
  const uint32_t id = take(VA, 98, 152, 1024, 11, 1);
  o->row(g, 7, 1, id);
  uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, 5u << 12 | 10u << 16, 7, 1, ~7u, 0};
  o->name(g, w, 1); o->sync(g);
  CHECK(first_told == 5, "level 5 named, told %u", first_told);
  w[3] = 2u << 12 | 10u << 16;
  o->name(g, w, 1);
  CHECK(first_told == 2, "level 2 named, told %u: whoever draws with it next sees a level that is not there", first_told);
  o->sync(g);
  XnTm *tm = xnTmGameOwner(g);
  const uint32_t coarse = 0x7e0;   // from level 5 on
  for (int i = 0; i < 4; i++) {
    CHECK(first_told == 2, "scan %d: level 2 given up while work may use it", i);
    xnTmScanBegin(tm); xnTmScanSaw(tm, &id, &coarse, 1); xnTmScanEnd(tm, 1, 1000);
  }
  while (xnTmCollect(tm, 64, 999)) {}
  CHECK(first_told == 2, "level 2 given up before its work has ended");
  xnTmScanBegin(tm); xnTmScanSaw(tm, &id, &coarse, 1); xnTmScanEnd(tm, 1, 1000);
  while (xnTmCollect(tm, 64, 1000)) {}
  CHECK(first_told > 2 && first_told <= 5, "nothing names levels 2 to 4, told %u", first_told);
  o->name(g, w, 1);
  CHECK(first_told == 2, "level 2 named again, told %u", first_told);
  uint32_t use = XN_TM_USE(id, 1);
  o->hold(g, &use, 1);
  CHECK(xnTmFirstMip(tm, id, 0) == 1, "a copy into level 1 needs level %u", xnTmFirstMip(tm, id, 0));
  o->let_go(g, &use, 1);
  use = XN_TM_USE(id, UINT32_MAX);
  CHECK(use == id && xnTmUseMips(use) == 0xffff && xnTmUseMips(XN_TM_USE(id, 13)) == 1u << 13 && XN_TM_USE_ID(XN_TM_USE(id, 13)) == id, "XN_TM_USE");
  end();
  taken_away();
  const uint32_t seeds = argc > 1 ? (uint32_t)atoi(argv[1]) : 300;
  for (uint32_t i = 0; i < seeds; i++) by_chance(i);
  printf("test_tm_levels: %d failed\n", fails);
  return fails != 0;
}
