// xnTmMappedRun, a run of page edits told at once, on the real owner (tests/texmem/owner_lib.rs) with a guest memory of
// numbers. Two owners see the same: one is told edit by edit (xnTmMapped), the other run by run. After every run they must agree.
//
//   test_tm_map_run [seeds]    exit 1 = a case failed. tests/unit/tm_map_run_mutants.py plants the faults.
#include "xn_tm.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { G = 48, P = 96, T = 14, PARTS = 4, LONGEST = 6, RUN = 12, MAXN = 5 };
#define VA 0x1080000000ull
#define PAGE 65536ull
#define PART 16384ull
#define NONE XN_TM_NO_PAGE
#define JUNK 0xdeadull

static uint32_t map[G];              // what the GPU's page table has
static uint64_t guest[P][PARTS];     // the version of the bytes
typedef struct { uint32_t at, n, id, named, gone; } One;
static One tex[T];
typedef struct { XnTm *tm; int run; uint8_t armed[P]; uint64_t copy[T][MAXN * PARTS]; uint8_t unread[T][MAXN * PARTS]; uint32_t converted, protects; } World;   // unread: its last conversion found no page
static World w[2];
static const char *now = "";
static int fails;
#define CHECK(x, ...) do { if (!(x)) { if (!fails++) { printf("FAIL %s: ", now); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint32_t at_page(void *c, uint64_t va) { (void)c; const uint64_t g = (va - VA) / PAGE; return va >= VA && g < G ? map[g] : NONE; }
static uint32_t ends = UINT32_MAX;   // this texture ends while the owner is telling
static void end_now(World *x) {
  if (ends == UINT32_MAX || !x->run) return;
  const uint32_t t = ends;
  ends = UINT32_MAX;
  CHECK(xnTmRemove(x->tm, tex[t].id) == t + 1, "the texture that ends was not there");
}
static void protect(void *c, const XnTmArm *a, uint32_t n) {
  World *x = c;
  x->protects++;
  for (uint32_t i = 0; i < n; i++) x->armed[a[i].page] |= (uint8_t)a[i].parts;
  end_now(x);
}
static void export_(void *c, const XnTmSpan *s, uint32_t n) { (void)c; (void)s; (void)n; }
static void convert(void *c, const XnTmRange *r, uint32_t n, uint32_t why, void *user) {
  World *x = c; (void)why; (void)user;
  for (uint32_t i = 0; i < n; i++) for (uint64_t at = r[i].lo; at < r[i].hi; at += PART) {
    const uint32_t pg = at_page(c, r[i].va + at);
    x->unread[r[i].handle - 1][at / PART] = pg == NONE;
    x->copy[r[i].handle - 1][at / PART] = pg == NONE ? JUNK : guest[pg][at / PART % PARTS];
    x->converted++;
  }
}
static int release(void *c, uint32_t id, uint32_t h) { World *x = c; (void)id; for (uint32_t i = 0; i < MAXN * PARTS; i++) x->copy[h - 1][i] = JUNK; return 1; }
static void drop(void *c, const XnTmRange *r, uint32_t n) {
  World *x = c;
  for (uint32_t i = 0; i < n; i++) for (uint64_t at = r[i].lo; at < r[i].hi; at += PART) if (xnTmGivenBack(x->tm, r[i].id, at)) x->copy[r[i].handle - 1][at / PART] = JUNK;
}
static uint64_t bumps;
static uint32_t exceptions;
static void add(uint32_t t, uint32_t at, uint32_t n) {
  tex[t] = (One){at, n, 0, 0, 0};
  const uint64_t key[4] = {t, bumps++, n, 1};
  for (int k = 0; k < 2; k++) {
    int made; uint32_t old; const XnTmMip m = {0, n * PAGE, 0, 0};
    for (uint32_t i = 0; i < MAXN * PARTS; i++) w[k].copy[t][i] = JUNK, w[k].unread[t][i] = 0;
    const uint32_t id = xnTmAdd(w[k].tm, VA + at * PAGE, n * PAGE, key, &m, 1, t + 1, &made, &old);
    if (k) CHECK(id == tex[t].id, "ids differ"); else tex[t].id = id;
  }
}
static void name(uint32_t t) { tex[t].named = 1; for (int k = 0; k < 2; k++) xnTmName(w[k].tm, tex[t].id, 1); }
static void sync_all(void) { for (int k = 0; k < 2; k++) xnTmSync(w[k].tm, XN_TM_SUBMIT, UINT64_MAX, NULL); }
static void cpu_write(uint32_t pg, uint32_t part) {
  guest[pg][part] = ++bumps;
  for (int k = 0; k < 2; k++) if (w[k].armed[pg] >> part & 1) w[k].armed[pg] &= (uint8_t)~xnTmTouch(w[k].tm, pg, part);
}
static void gpu_write(uint32_t pg, uint32_t part) { guest[pg][part] = ++bumps; for (int k = 0; k < 2; k++) xnTmWrote(w[k].tm, pg, 1u << part, XN_TM_W_RAW, 1); }

// edits: announced, later applied in runs
typedef struct { uint32_t at, n, page[LONGEST]; } Ed;
static Ed q[256]; static uint32_t q0, q1;
static uint8_t passed[G];   // one run took the page that lay here before it or came within it, and none has come since
static void announce(uint32_t at, uint32_t n, const uint32_t *page) {
  Ed *e = &q[q1++ % 256];
  *e = (Ed){.at = at, .n = n};
  memcpy(e->page, page, n * 4);
  for (int k = 0; k < 2; k++) xnTmEditQueued(w[k].tm, VA + at * PAGE, page, n);
}
static void one(uint32_t at, uint32_t page) { announce(at, 1, &page); }
static void apply(uint32_t n) {
  XnTmEdit e[RUN];
  uint32_t was[G]; memcpy(was, map, sizeof was);
  for (uint32_t i = 0; i < n; i++) {
    const Ed *d = &q[(q0 + i) % 256];
    e[i] = (XnTmEdit){.va = VA + d->at * PAGE, .pages = d->page, .n = d->n};
    memcpy(map + d->at, d->page, d->n * 4);
  }
  for (uint32_t g = 0; g < G; g++) {
    int came = was[g] != NONE;
    for (uint32_t i = 0; i < n; i++) { const Ed *d = &q[(q0 + i) % 256]; came |= g >= d->at && g < d->at + d->n && d->page[g - d->at] != NONE; }
    if (map[g] != NONE) passed[g] = 0; else if (came) passed[g] = 1;
  }
  for (uint32_t i = 0; i < n; i++) xnTmMapped(w[0].tm, e[i].va, e[i].pages, e[i].n, 1, NULL);
  xnTmMappedRun(w[1].tm, e, n, 1, NULL);
  q0 += n;
}
static int more(uint32_t g) {   // does an edit that is still on its way bring a page?
  for (uint32_t z = q0; z != q1; z++) { const Ed *d = &q[z % 256]; if (g >= d->at && g < d->at + d->n && d->page[g - d->at] != NONE) return 1; }
  return 0;
}
// Both hold the same where a page lies, and count the same parts as empty, with one exception that follows from include/xn_tm.h. A run takes a
// page away, and an edit still on its way brings another. Edit by edit, an earlier edit of the run (of this place, or of another one under the
// same texture) still plans a conversion from the page that goes. But all edits of the run have taken effect by then, so there is no page to read
// ("a conversion that the edit overtakes has no page left to read. The host may leave it out"), and the part counts as holding something that
// nobody filled. As a run it is not converted and stays empty. unread: that conversion was seen here.
static void agree(void) {
  for (uint32_t t = 0; t < T; t++) {
    if (!tex[t].id || tex[t].gone) continue;
    for (uint32_t i = 0; i < tex[t].n * PARTS; i++) {
      const uint32_t pg = map[tex[t].at + i / PARTS];
      const int a = xnTmGivenBack(w[0].tm, tex[t].id, i * PART), b = xnTmGivenBack(w[1].tm, tex[t].id, i * PART);
      const uint32_t at = tex[t].at + i / PARTS;
      if (!a && b && pg == NONE && passed[at] && more(at) && w[0].unread[t][i] && w[0].copy[t][i] == JUNK) { exceptions++; continue; }
      CHECK(a == b, "texture %u part %u: nothing in it %d edit by edit, %d as a run", t, i, a, b);
      if (pg != NONE) CHECK(w[0].copy[t][i] == w[1].copy[t][i], "texture %u part %u has %llu edit by edit, %llu as a run", t, i, (unsigned long long)w[0].copy[t][i], (unsigned long long)w[1].copy[t][i]);
    }
    CHECK(xnTmDue(w[0].tm, tex[t].id) == xnTmDue(w[1].tm, tex[t].id), "texture %u: what is due differs", t);
    CHECK(xnTmFirstMip(w[0].tm, tex[t].id, 0) == xnTmFirstMip(w[1].tm, tex[t].id, 0), "texture %u: the first mip differs", t);
  }
  for (uint32_t p = 0; p < P; p++) for (uint32_t k = 0; k < PARTS; k++)
    CHECK(xnTmCovers(w[0].tm, p, k) == xnTmCovers(w[1].tm, p, k), "page %u: textures on it differ", p);
}
// With no edit on its way, every named texture has the bytes of the pages under it.
static void right(void) {
  sync_all();
  for (uint32_t t = 0; q0 == q1 && t < T; t++) for (uint32_t i = 0; tex[t].named && !tex[t].gone && i < tex[t].n * PARTS; i++) {
    const uint32_t pg = map[tex[t].at + i / PARTS];
    for (int k = 0; pg != NONE && k < 2; k++)
      CHECK(w[k].copy[t][i] == guest[pg][i % PARTS], "%s: texture %u part %u has %llu, memory %llu", k ? "run" : "edit by edit", t, i, (unsigned long long)w[k].copy[t][i], (unsigned long long)guest[pg][i % PARTS]);
  }
  agree();
}
static void start(const char *what) {
  now = what; q0 = q1 = 0; ends = UINT32_MAX;
  memset(tex, 0, sizeof tex); memset(passed, 0, sizeof passed);
  for (uint32_t i = 0; i < G; i++) map[i] = i;
  for (uint32_t i = 0; i < P; i++) for (uint32_t k = 0; k < PARTS; k++) guest[i][k] = ++bumps;
  for (int k = 0; k < 2; k++) {
    memset(&w[k], 0, sizeof w[k]);
    const XnTmHost h = {&w[k], at_page, protect, export_, convert, release, drop};
    w[k].run = k;
    w[k].tm = xnTmCreate(&h);
  }
}
static void stop(void) { for (int k = 0; k < 2; k++) xnTmDestroy(w[k].tm); }

// cases
static void bare(void) {   // no texture under the run: nothing is converted, and the announcements are gone
  start("bare");
  add(0, 0, 2); name(0); sync_all();
  for (uint32_t i = 0; i < 6; i++) one(10 + i, i % 2 ? NONE : 60 + i);
  one(10, 80);   // page 60 is behind it now
  const uint32_t p0 = w[1].protects, c0 = w[1].converted;
  apply(7);
  CHECK(w[1].protects == p0 && w[1].converted == c0, "a run without a texture protected or converted something");
  add(1, 10, 5); name(1);
  agree();   // an announcement that stayed would still count for the texture: it would lie on page 60 too
  one(10, 70); apply(1); agree();
  right();
  gpu_write(1, 2); cpu_write(70, 0); cpu_write(62, 3);
  right();
  stop();
}
static void twice(void) {   // out and back in, in and out, two pages after each other, in one run
  start("twice");
  add(0, 4, 4); name(0); add(1, 6, 3); name(1); sync_all();
  one(4, NONE); one(4, 4);                      // the same page comes back
  one(5, NONE); one(5, 70);                     // another one
  one(6, 71); one(6, NONE);                     // in, and out again
  one(7, 72); one(7, 73);
  apply(8); agree(); right();
  for (uint32_t k = 0; k < PARTS; k++) { cpu_write(4, k); cpu_write(70, k); cpu_write(73, k); gpu_write(72, k); }
  right();
  one(6, 74); one(4, NONE); one(4, 4); one(6, NONE); one(6, 75);
  apply(5); agree();
  // Behind the run and ahead of any submit the copies are right already: work queued behind the edits samples them.
  for (uint32_t i = 0; i < 4 * PARTS; i++) CHECK(w[1].copy[0][i] == guest[map[4 + i / PARTS]][i % PARTS], "part %u is not converted behind the run", i);
  right();
  stop();
}
static void came_and_went(void) {   // seeds 1, 2, 3, 5 and 6, cut down: in and out again in one run, and one more page on its way
  start("came_and_went");
  add(0, 6, 1); name(0); sync_all();
  one(6, NONE); apply(1); agree();
  one(6, 70); one(6, NONE); one(6, 71);
  const uint32_t before = exceptions, c0 = w[1].converted;
  apply(2); agree();
  CHECK(exceptions == before + PARTS && w[1].converted == c0, "%u parts were converted from no page, %u as a run", exceptions - before, w[1].converted - c0);
  // Work queued behind the last edit, submitted ahead of it, after a write to its page: nothing may be taken for up to date.
  gpu_write(71, 1); cpu_write(71, 2);
  sync_all(); agree();
  apply(1);
  for (uint32_t i = 0; i < PARTS; i++) CHECK(w[1].copy[0][i] == guest[71][i], "part %u is not converted behind the last edit", i);
  agree(); right();
  stop();
}
static void beside(void) {   // seeds 68, 70, 99, 124 and 125, cut down: the conversion from the page that goes is planned by an edit beside it
  start("beside");
  add(0, 6, 2); name(0);   // named, not converted yet
  one(7, 70); one(6, NONE); one(6, 71);
  const uint32_t before = exceptions;
  apply(2); agree();
  CHECK(exceptions == before + PARTS, "%u parts were converted from no page", exceptions - before);
  gpu_write(71, 0);
  sync_all(); agree();
  apply(1);
  for (uint32_t i = 0; i < 2 * PARTS; i++) CHECK(w[1].copy[0][i] == guest[i < PARTS ? 71 : 70][i % PARTS], "part %u is not converted behind the last edit", i);
  agree(); right();
  stop();
}
static void last(void) {   // the only texture lies under the last edit; then under the first one
  start("last");
  add(0, 20, 1); name(0); sync_all();
  for (uint32_t i = 0; i < 7; i++) one(30 + i, 60 + i);
  one(20, 80);
  apply(8); agree(); right();
  one(20, 81);
  for (uint32_t i = 0; i < 7; i++) one(30 + i, NONE);
  apply(8); agree(); right();
  stop();
}
static void half(void) {   // the run ends early: what was announced and not made is still on its way
  start("half");
  add(0, 2, 4); name(0); sync_all();
  one(2, 50); one(3, 51); one(4, 52); one(5, 53);
  apply(2); agree();
  gpu_write(52, 1); gpu_write(4, 1); gpu_write(51, 0);
  sync_all(); agree();
  apply(2); right();
  stop();
}
static void ending(void) {   // a texture ends on another thread between two steps of the run
  start("ending");
  add(0, 8, 3); name(0); add(1, 9, 3); name(1); sync_all();
  for (uint32_t i = 0; i < 4; i++) one(8 + i, 60 + i);
  ends = 1;
  apply(4);
  CHECK(ends == UINT32_MAX, "it did not end within the run");
  CHECK(xnTmRemove(w[0].tm, tex[1].id) == 2, "gone from the other one too");
  tex[1].gone = 1;
  agree(); right();
  one(9, NONE); one(10, 70); one(11, 71); one(9, 72);
  apply(4); agree(); right();
  XnTmStats s[2];
  for (int k = 0; k < 2; k++) xnTmStatsGet(w[k].tm, &s[k]);
  CHECK(s[0].records == s[1].records && s[0].holding == s[1].holding, "textures: %llu and %llu", (unsigned long long)s[0].records, (unsigned long long)s[1].records);
  stop();
}
static uint32_t dice(uint32_t *s, uint32_t n) { *s = *s * 1664525u + 1013904223u; return (uint32_t)((uint64_t)*s * n >> 32); }
static uint32_t in_runs, again;
static void by_chance(uint32_t seed) {
  static char what[32]; snprintf(what, sizeof what, "seed %u", seed);
  start(what);
  uint32_t s = seed * 7919 + 1;
  for (int step = 0; step < 400 && !fails; step++) {
    const uint32_t t = dice(&s, T);
    switch (dice(&s, 9)) {
      case 0: if (!tex[t].id || tex[t].gone) { const uint32_t n = 1 + dice(&s, MAXN); add(t, dice(&s, 30 - n), n); } break;   // from granule 30 on: never a texture
      case 1: case 2: if (tex[t].id && !tex[t].gone) name(t); break;
      case 3: cpu_write(dice(&s, P), dice(&s, PARTS)); break;
      case 4: gpu_write(dice(&s, P), dice(&s, PARTS)); break;
      case 5: right(); break;
      case 6: if (tex[t].id && !tex[t].gone && !dice(&s, 4)) { for (int k = 0; k < 2; k++) CHECK(xnTmRemove(w[k].tm, tex[t].id) == t + 1, "remove"); tex[t].gone = 1; } break;
      default: {
        for (uint32_t k = 1 + dice(&s, RUN); k-- && q1 - q0 < 200;) {
          const uint32_t n = 1 + dice(&s, LONGEST), near = dice(&s, 3), at = near && q1 != q0 ? q[(q1 - 1) % 256].at % (G - n) : dice(&s, G - n);
          uint32_t page[LONGEST]; const uint32_t kind = dice(&s, 4);
          for (uint32_t i = 0; i < n; i++) page[i] = kind == 0 ? NONE : kind == 1 ? map[at + i] : dice(&s, P);
          again += near != 0;
          announce(at, n, page);
        }
        while (q0 != q1 && dice(&s, 5)) { uint32_t n = 1 + dice(&s, RUN); if (n > q1 - q0) n = q1 - q0; in_runs += n; apply(n); agree(); }
      }
    }
  }
  while (q0 != q1) { const uint32_t n = q1 - q0 < RUN ? q1 - q0 : RUN; apply(n); }
  right();
  stop();
}
// Textures come, are named, synced and end on other threads while runs are told. For the thread checker, and for what is left at the end.
static _Atomic int quit;
static void *others(void *arg) {
  XnTm *tm = w[1].tm; uint32_t s = (uint32_t)(uintptr_t)arg * 77 + 5, n = 0;
  while (!atomic_load(&quit)) {
    const uint32_t at = dice(&s, 20), h = 100 + (uint32_t)(uintptr_t)arg;
    const uint64_t key[4] = {h, n++, 7, 7}; int made; uint32_t old; const XnTmMip m = {0, 2 * PAGE, 0, 0};
    const uint32_t id = xnTmAdd(tm, VA + at * PAGE, 2 * PAGE, key, &m, 1, h, &made, &old);
    xnTmName(tm, id, 1);
    xnTmSync(tm, n % 2 ? XN_TM_SUBMIT : XN_TM_EARLY, UINT64_MAX, NULL);
    xnTmRemove(tm, id);
    xnTmSettle(tm);
  }
  return NULL;
}
static _Atomic uint32_t amap[G];
static uint32_t at_page2(void *c, uint64_t va) { (void)c; const uint64_t g = (va - VA) / PAGE; return g < G ? atomic_load(&amap[g]) : NONE; }
static void protect2(void *c, const XnTmArm *a, uint32_t n) { (void)c; (void)a; (void)n; }
static void convert2(void *c, const XnTmRange *r, uint32_t n, uint32_t why, void *u) { (void)c; (void)r; (void)n; (void)why; (void)u; }
static void threads(void) {
  start("threads");
  xnTmDestroy(w[1].tm);
  const XnTmHost h = {&w[1], at_page2, protect2, export_, convert2, release, NULL};
  w[1].tm = xnTmCreate(&h);
  for (uint32_t i = 0; i < G; i++) atomic_store(&amap[i], i);
  pthread_t th[3];
  for (uintptr_t i = 0; i < 3; i++) pthread_create(&th[i], NULL, others, (void *)i);
  uint32_t s = 9;
  for (int round = 0; round < 3000; round++) {
    uint32_t page[RUN]; XnTmEdit e[RUN];
    for (uint32_t i = 0; i < RUN; i++) {
      page[i] = dice(&s, 3) ? dice(&s, P) : NONE;
      e[i] = (XnTmEdit){.va = VA + dice(&s, G) * PAGE, .pages = &page[i], .n = 1};
      xnTmEditQueued(w[1].tm, e[i].va, e[i].pages, 1);
    }
    for (uint32_t i = 0; i < RUN; i++) atomic_store(&amap[(e[i].va - VA) / PAGE], page[i]);
    xnTmMappedRun(w[1].tm, e, RUN, 1, NULL);
  }
  atomic_store(&quit, 1);
  for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
  for (uint32_t p = 0; p < P; p++) for (uint32_t k = 0; k < PARTS; k++) CHECK(!xnTmCovers(w[1].tm, p, k), "page %u still has a texture", p);
  stop();
}

int main(int argc, char **argv) {
  const uint32_t seeds = argc > 1 ? (uint32_t)atoi(argv[1]) : 300;
  static void (*const cases[])(void) = {bare, twice, came_and_went, beside, last, half, ending};
  int bad = 0;
  for (uint32_t i = 0; i < sizeof cases / sizeof *cases; i++) { cases[i](); bad += fails != 0; fails = 0; }
  for (uint32_t i = 1; i <= seeds && bad < 5; i++) { by_chance(i); bad += fails != 0; fails = 0; }
  threads(); bad += fails != 0;
  if (!bad) printf("test_tm_map_run: ok, %u seeds, %u edits in runs, %u near the one before, %u parts converted from no page edit by edit\n", seeds, in_runs, again, exceptions);
  return bad != 0;
}
