// Check memGpuRangeBarFacts against the three range queries and an independent model on a CPU-only memory device.
#include "../../src/mem/mem.m"

static void testSetGpu(Mem *m, uint64_t va, uint32_t entry) {
  if (!m || !inside(va, 1)) return;
  lock(m);
  const uint32_t g = grain(va);
  if (m->decouple) gpuLink_(m, g, m->gpu[g], entry);
  __atomic_store_n(&m->gpu[g], entry, __ATOMIC_RELEASE);
  testTableEdited(m);
  unlock(m);
}
static void testSetRefs(Mem *m, uint32_t page, uint32_t refs) {
  if (!m || page >= HOST) return;
  lock(m);
  m->refs[page] = refs;
  testTableEdited(m);
  unlock(m);
}
static void testPin(Mem *m, uint32_t first, uint32_t n, int pin) {
  if (!m || !m->lin.pin || !n || first >= m->lin.phys_pages || n > m->lin.phys_pages - first) return;
  lock(m);
  if (pin) {
    (void)memLinPin(&m->lin, first, n);
  } else {
    const MemLinRel r = {0u, 0u, NULL, first, n, 0u, 0u};
    memLinUnpin(&m->lin, &r, NULL, NULL, NULL);
  }
  atomic_fetch_add_explicit(&m->linGen, 1u, memory_order_release);
  unlock(m);
}

static _Atomic int g_fail = 0;      // CHECK runs on the exec, foreign and pinner threads
static _Atomic long g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 40) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)

#define P MEM_PAGE
#define TEST_HOST (1u << 22)          // mem.m HOST (pinned by test_host_constant below)
#define STEP_B (2ull << 30)           // mem.m STEP
#define OWN 4u                        // window geometry for the harness: windows every 4 STEPs, overlapping by one
#define U MEM_BAR_UNBACKED
#define M MEM_BAR_MULTI_VA
#define S MEM_BAR_SL
#define W MEM_BAR_WINDOW

// Regions (slot 64 starts at MEM_LO with OWN 4): MAIN is mid-window; OVL straddles the end of slot 64's STEP overlap;
// CROSS straddles slot 64 -> 65 (which is also slot 65's overlap).
#define R_MAIN  (MEM_LO + 4ull * STEP_B / 2)              // MEM_LO + 4 GiB
#define R_OVL   (MEM_LO + STEP_B - 4ull * P)
#define R_CROSS (MEM_LO + (uint64_t)OWN * STEP_B - 4ull * P)

// ---- model
enum { ST_U0, ST_UH, ST_B1, ST_B2, ST_B0, ST_S1, ST_S2, ST_COUNT };
static const char *const st_name[ST_COUNT] = {"U0", "UH", "B1", "B2", "B0", "S1", "S2"};
static int st_unbacked(uint8_t s) { return s == ST_U0 || s == ST_UH; }
static uint32_t st_refs(uint8_t s) { return s == ST_B2 || s == ST_S2 ? 2u : s == ST_B0 ? 0u : 1u; }
static int st_pinned(uint8_t s) { return s == ST_S1 || s == ST_S2; }

static uint32_t model_window(uint64_t va, uint64_t bytes) {
  const uint64_t s = va / STEP_B / OWN, base = s * OWN * STEP_B;
  return ((s && va - base < STEP_B) || (va + bytes - 1) / STEP_B / OWN != s) ? W : 0u;
}
// The page facts of granules [a, b] (mem.h): UNBACKED anywhere; MULTI_VA before the first unbacked; SL on backed pages.
static uint32_t model_pages(const uint8_t *st, uint32_t a, uint32_t b) {
  uint32_t f = 0;
  for (uint32_t i = a; i <= b; i++) {
    if (st_unbacked(st[i])) { f |= U; continue; }
    if (!(f & U) && st_refs(st[i]) != 1u) f |= M;
    if (st_pinned(st[i])) f |= S;
  }
  return f;
}

// ---- a configured region: grain i of `va` backs physical page page0 + i (or is unbacked / host-only)
typedef struct { uint64_t va; uint32_t page0, n; uint8_t st[64]; uint8_t pinned[64]; } Region;

static void region_set(Mem *m, Region *r, uint32_t i, uint8_t s) {
  const uint32_t pg = r->page0 + i;
  const uint64_t va = r->va + (uint64_t)i * P;
  uint32_t entry = 0u;
  if (s == ST_UH) entry = TEST_HOST + 1u + i;   // a GPU entry naming host-only memory
  else if (!st_unbacked(s)) entry = pg + 1u;
  testSetGpu(m, va, entry);
  testSetRefs(m, pg, st_unbacked(s) ? 0u : st_refs(s));
  const int want_pin = st_pinned(s);
  if (want_pin && !r->pinned[i]) testPin(m, pg, 1u, 1);
  if (!want_pin && r->pinned[i]) testPin(m, pg, 1u, 0);
  r->pinned[i] = (uint8_t)want_pin;
  r->st[i] = s;
}
static void region_apply(Mem *m, Region *r, const uint8_t *st) {
  for (uint32_t i = 0; i < r->n; i++) region_set(m, r, i, st[i]);
}

// ---- one range: exact facts == model, the three legacy predicates, and every stop_mask against the contract
static void check_range(Mem *m, const Region *r, uint64_t va, uint64_t bytes, const char *ctx) {
  const uint32_t a = (uint32_t)((va - r->va) / P), b = (uint32_t)((va + bytes - 1 - r->va) / P);
  const uint32_t want = model_pages(r->st, a, b) | model_window(va, bytes);
  const uint32_t f = memGpuRangeBarFacts(m, va, bytes, 0u);
  CHECK(f == want, "%s: va=+%#llx bytes=%#llx grains [%u,%u]: facts %#x want %#x", ctx,
        (unsigned long long)(va - MEM_LO), (unsigned long long)bytes, a, b, f, want);
  const int al = memGpuRangeAliased(m, va, bytes);
  const int sl = memGpuRangeHasSharedLinear(m, va, bytes);
  const uint32_t rb = memGpuRangeRbAlias(m, va, bytes);
  CHECK(al == (f != 0u), "%s: Aliased %d vs facts %#x (grains [%u,%u])", ctx, al, f, a, b);
  CHECK(sl == ((f & S) != 0u), "%s: HasSharedLinear %d vs facts %#x (grains [%u,%u])", ctx, sl, f, a, b);
  CHECK(rb == (f & (U | M)), "%s: RbAlias %#x vs facts %#x (grains [%u,%u])", ctx, rb, f, a, b);
  for (uint32_t sm = 1u; sm <= 15u; sm++) {
    const uint32_t fs = memGpuRangeBarFacts(m, va, bytes, sm);
    if ((fs & sm) == sm) {
      // Stopped (maybe early): stop bits set and true; every other bit a lower bound; WINDOW always exact.
      CHECK((fs & ~f) == 0u && (fs & W) == (f & W), "%s: stop %#x gave %#x, exact %#x (not a lower bound)", ctx, sm, fs, f);
    } else {
      CHECK(fs == f, "%s: stop %#x unsatisfied gave %#x, exact %#x (must be exact)", ctx, sm, fs, f);
    }
  }
  // Repeat: a cache hit must give the same exact answer.
  CHECK(memGpuRangeBarFacts(m, va, bytes, 0u) == f, "%s: repeat differs", ctx);
}
// Every granule range of the region, each with aligned / unaligned heads and tails.
static void check_region(Mem *m, const Region *r, const char *ctx) {
  for (uint32_t a = 0; a < r->n; a++) {
    for (uint32_t len = 1; a + len <= r->n; len++) {
      const uint64_t heads[3] = {0, 1, P - 1}, tails[3] = {0, 1, P - 1};
      for (int h = 0; h < 3; h++) {
        for (int t = 0; t < 3; t++) {
          if (len * P <= heads[h] + tails[t]) continue;
          check_range(m, r, r->va + (uint64_t)a * P + heads[h], len * P - heads[h] - tails[t], ctx);
        }
      }
    }
  }
}

typedef struct { Mem *m; const Region *r; const char *ctx; } RegionJob;
static void *check_region_thread(void *arg) {
  const RegionJob *j = arg;
  check_region(j->m, j->r, j->ctx);
  return NULL;
}
static void check_region_foreign(Mem *m, const Region *r, const char *ctx) {
  MemBarFactsStats s0, s1;
  memGpuBarFactsStats(m, &s0);
  pthread_t t;
  RegionJob j = {m, r, ctx};
  pthread_create(&t, NULL, check_region_thread, &j);
  pthread_join(t, NULL);
  memGpuBarFactsStats(m, &s1);
  CHECK(s1.hits == s0.hits && s1.misses == s0.misses && s1.foreign > s0.foreign,
        "%s: foreign thread touched the exec cache (hits %llu->%llu misses %llu->%llu foreign %llu->%llu)", ctx,
        (unsigned long long)s0.hits, (unsigned long long)s1.hits, (unsigned long long)s0.misses,
        (unsigned long long)s1.misses, (unsigned long long)s0.foreign, (unsigned long long)s1.foreign);
}

static uint64_t g_ticket = 0;
static Mem *make_mem(void) {
  Mem *m = memDecoupleTestCreate(16u, 256u);
  if (!m) { fprintf(stderr, "memDecoupleTestCreate failed\n"); exit(2); }
  m->own = OWN;
  g_ticket = 0;
  return m;
}
static void bind_exec(Mem *m) {   // this thread runs memGpuSubmitEx: the GPU table's single writer
  CHECK(memDecoupleTestSubmit(m, ++g_ticket, 1, NULL) == MEM_OK, "bind submit %llu", (unsigned long long)g_ticket);
}

// ---- tests
static void test_host_constant(Mem *m) {
  Region r = {.va = R_MAIN, .page0 = TEST_HOST - 2u, .n = 2};
  const uint8_t st[2] = {ST_B1, ST_UH};   // page HOST-2 is GPU memory; entry HOST+2 is host-only
  region_apply(m, &r, st);
  CHECK(memGpuRangeUpAlias(m, R_MAIN, P) == 0u, "HOST-2 must be a GPU page");
  CHECK(memGpuRangeUpAlias(m, R_MAIN + P, P) == (MEM_RB_UNBACKED | MEM_RB_HOSTPG), "entry HOST+2 must be host-only");
  const uint8_t clr[2] = {ST_U0, ST_U0};
  region_apply(m, &r, clr);
}

static void test_edges(Mem *m) {
  Region r = {.va = R_MAIN, .page0 = 7000u, .n = 4};
  const uint8_t st[4] = {ST_B1, ST_B1, ST_B1, ST_B1};
  region_apply(m, &r, st);
  struct { uint64_t va, bytes; } out[] = {
    {R_MAIN, 0}, {R_MAIN + 123, 0}, {MEM_LO - 1, 2}, {MEM_LO - P, P}, {0, 1}, {MEM_HI, 1}, {MEM_HI - P, P + 1},
    {MEM_HI - 1, 2}, {R_MAIN, UINT64_MAX}, {R_MAIN, MEM_HI - R_MAIN + 1}, {UINT64_MAX, 1}, {UINT64_MAX - 5, 10},
  };
  for (size_t i = 0; i < sizeof out / sizeof out[0]; i++) {
    const uint64_t va = out[i].va, bytes = out[i].bytes;
    for (uint32_t sm = 0; sm <= 15u; sm++)
      CHECK(memGpuRangeBarFacts(m, va, bytes, sm) == (U | W), "outside %zu stop %#x: %#x", i, sm,
            memGpuRangeBarFacts(m, va, bytes, sm));
    CHECK(memGpuRangeAliased(m, va, bytes) == 1, "outside %zu: Aliased", i);
    CHECK(memGpuRangeHasSharedLinear(m, va, bytes) == 0, "outside %zu: HasSL", i);
    CHECK(memGpuRangeRbAlias(m, va, bytes) == U, "outside %zu: RbAlias", i);
  }
  // The last granules of mem: inside, unbacked; the window rule decides W exactly as memGpuRangeAliased.
  for (uint64_t bytes = 1; bytes <= 2 * P; bytes += P - 1) {
    const uint64_t va = MEM_HI - bytes;
    const uint32_t f = memGpuRangeBarFacts(m, va, bytes, 0u);
    CHECK(f == (U | model_window(va, bytes)), "top of mem bytes=%#llx: %#x", (unsigned long long)bytes, f);
    CHECK(memGpuRangeAliased(m, va, bytes) == 1 && memGpuRangeHasSharedLinear(m, va, bytes) == 0 &&
              memGpuRangeRbAlias(m, va, bytes) == U, "top of mem legacy");
  }
  // Mem NULL.
  CHECK(memGpuRangeBarFacts(NULL, R_MAIN, P, 0u) == (U | W), "NULL mem");
  CHECK(memGpuRangeAliased(NULL, R_MAIN, P) == 1 && memGpuRangeHasSharedLinear(NULL, R_MAIN, P) == 0 &&
            memGpuRangeRbAlias(NULL, R_MAIN, P) == U, "NULL mem legacy");
  MemBarFactsStats s;
  memset(&s, 0xab, sizeof s);
  memGpuBarFactsStats(NULL, &s);
  CHECK(s.hits == 0 && s.misses == 0 && s.foreign == 0, "NULL stats");
  check_region(m, &r, "edges/all-B1");
  const uint8_t clr[4] = {ST_U0, ST_U0, ST_U0, ST_U0};
  region_apply(m, &r, clr);
}

// Exhaustive: every 3-granule sequence of states, every subrange, every head / tail, every stop_mask.
static void test_exhaustive3(Mem *m) {
  Region r = {.va = R_MAIN, .page0 = 8000u, .n = 3};
  uint8_t st[3];
  for (int x = 0; x < ST_COUNT; x++)
    for (int y = 0; y < ST_COUNT; y++)
      for (int z = 0; z < ST_COUNT; z++) {
        st[0] = (uint8_t)x; st[1] = (uint8_t)y; st[2] = (uint8_t)z;
        region_apply(m, &r, st);
        char ctx[64];
        snprintf(ctx, sizeof ctx, "exh3 %s,%s,%s", st_name[x], st_name[y], st_name[z]);
        check_region(m, &r, ctx);
      }
  // Window regions: same states straddling the overlap end and the window crossing.
  const uint64_t wvas[2] = {R_OVL, R_CROSS};
  for (int w = 0; w < 2; w++) {
    Region rw = {.va = wvas[w], .page0 = 9000u + 100u * (uint32_t)w, .n = 8};
    uint8_t s8[8];
    for (int rep = 0; rep < 60; rep++) {
      for (int i = 0; i < 8; i++) s8[i] = (uint8_t)((rep * 7 + i * (rep % 5 + 1)) % ST_COUNT);
      if (rep < 2) memset(s8, ST_B1, sizeof s8);   // all clean: only WINDOW can set a bit
      region_apply(m, &rw, s8);
      check_region(m, &rw, w ? "cross-window" : "overlap-edge");
    }
    const uint8_t clr[8] = {0};
    region_apply(m, &rw, clr);
  }
  const uint8_t clr[3] = {0};
  region_apply(m, &r, clr);
}

static uint32_t rng_state = 0x12345678u;
static uint32_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }

static void test_random(Mem *m, int configs, int foreign_every) {
  Region r = {.va = R_MAIN + 64ull * P, .page0 = 10000u, .n = 12};
  uint8_t st[12];
  for (int c = 0; c < configs; c++) {
    const int bias = (int)(rnd() % 4u);   // 0: uniform; else mostly clean B1 with a few faults
    for (uint32_t i = 0; i < r.n; i++)
      st[i] = bias == 0 ? (uint8_t)(rnd() % ST_COUNT) : (rnd() % 6u == 0u ? (uint8_t)(rnd() % ST_COUNT) : ST_B1);
    region_apply(m, &r, st);
    check_region(m, &r, "random");
    if (foreign_every && c % foreign_every == 0) check_region_foreign(m, &r, "random/foreign");
  }
  const uint8_t clr[12] = {0};
  region_apply(m, &r, clr);
}

static void stats(Mem *m, MemBarFactsStats *s) { memGpuBarFactsStats(m, s); }
#define EXPECT_DELTA(s0, s1, dh, dm, what) \
  CHECK((s1).hits - (s0).hits == (dh) && (s1).misses - (s0).misses == (dm), "%s: hits +%llu misses +%llu (want +%d +%d)", \
        what, (unsigned long long)((s1).hits - (s0).hits), (unsigned long long)((s1).misses - (s0).misses), dh, dm)

static void test_cache(Mem *m) {
  MemBarFactsStats s0, s1;
  // Hit, and a hit for another va / bytes over the same granules.
  Region r = {.va = R_MAIN + 200ull * P, .page0 = 11000u, .n = 4};
  const uint8_t st[4] = {ST_B2, ST_B1, ST_B1, ST_S1};
  region_apply(m, &r, st);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, r.va, 4 * P, 0u) == (M | S), "cold");
  CHECK(memGpuRangeBarFacts(m, r.va, 4 * P, 0u) == (M | S), "warm");
  CHECK(memGpuRangeBarFacts(m, r.va + 100, 4 * P - 200, 0u) == (M | S), "same granules, unaligned");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 2, 1, "hit");

  // A stop_mask walk caches a PARTIAL entry; it must never answer a query that needs more.
  Region r2 = {.va = R_MAIN + 300ull * P, .page0 = 11100u, .n = 4};
  region_apply(m, &r2, st);
  stats(m, &s0);
  uint32_t f = memGpuRangeBarFacts(m, r2.va, 4 * P, M);
  CHECK(f == M, "partial: stopped at the first granule, SL not yet seen (got %#x)", f);
  f = memGpuRangeBarFacts(m, r2.va, 4 * P, M);
  CHECK(f == M, "partial entry answers the same stop_mask (got %#x)", f);
  f = memGpuRangeBarFacts(m, r2.va, 4 * P, 0u);
  CHECK(f == (M | S), "full query after a partial entry must re-walk (got %#x)", f);
  f = memGpuRangeBarFacts(m, r2.va, 4 * P, M);
  CHECK(f == (M | S), "complete entry answers a stop query exactly (got %#x)", f);
  f = memGpuRangeBarFacts(m, r2.va, 4 * P, 0u);
  CHECK(f == (M | S), "complete entry (got %#x)", f);
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 3, 2, "partial then full");

  Region r3 = {.va = R_MAIN + 400ull * P, .page0 = 11200u, .n = 4};
  region_apply(m, &r3, st);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, r3.va, 4 * P, M) == M, "partial M");
  CHECK(memGpuRangeBarFacts(m, r3.va, 4 * P, S) == (M | S), "SL query: partial entry lacks SL -> walk to granule 3");
  CHECK(memGpuRangeBarFacts(m, r3.va, 4 * P, 0u) == (M | S), "the SL walk reached the end: complete");
  CHECK(memGpuRangeBarFacts(m, r3.va, 4 * P, U) == (M | S), "unsatisfiable stop on a complete entry: exact");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 2, 2, "partial M then S");

  // UNBACKED + SL: every bit final before the end, so the walk stops early yet the entry is complete.
  Region r4 = {.va = R_MAIN + 500ull * P, .page0 = 11300u, .n = 5};
  const uint8_t st4[5] = {ST_S1, ST_U0, ST_B2, ST_UH, ST_B0};
  region_apply(m, &r4, st4);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, r4.va, 5 * P, 0u) == (U | S), "MULTI_VA after the first unbacked page is moot");
  CHECK(memGpuRangeRbAlias(m, r4.va, 5 * P) == U, "RbAlias agrees");
  CHECK(memGpuRangeBarFacts(m, r4.va, 5 * P, M) == (U | S), "unsatisfiable M on a complete entry");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 1, 1, "exact early end");

  // WINDOW-only stop: answered before any walk (no cache traffic).
  Region rw = {.va = R_CROSS, .page0 = 11400u, .n = 8};
  const uint8_t st8[8] = {ST_B1, ST_B1, ST_B1, ST_B1, ST_B1, ST_B1, ST_B1, ST_B1};
  region_apply(m, &rw, st8);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, rw.va, 8 * P, W) == W, "crossing range, WINDOW stop");
  CHECK(memGpuRangeBarFacts(m, rw.va, 2 * P, W) == 0u, "inside the window: WINDOW stop unsatisfied -> exact 0");
  CHECK(memGpuRangeBarFacts(m, rw.va, 8 * P, 0u) == W, "crossing range exact");
  CHECK(memGpuRangeAliased(m, rw.va, 8 * P) == 1 && memGpuRangeRbAlias(m, rw.va, 8 * P) == 0u &&
            memGpuRangeHasSharedLinear(m, rw.va, 8 * P) == 0, "WINDOW is Aliased only");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 0, 2, "window stop");

  // Invalidation by memGpuTableGen alone (refs, then a GPU entry).
  Region r5 = {.va = R_MAIN + 600ull * P, .page0 = 11500u, .n = 2};
  const uint8_t st5[2] = {ST_B1, ST_B1};
  region_apply(m, &r5, st5);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == 0u, "clean");
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == 0u, "clean hit");
  uint64_t tg = memGpuTableGen(m), lg = memLinLeaseGen(m);
  testSetRefs(m, r5.page0 + 1u, 2u);
  CHECK(memGpuTableGen(m) != tg && memLinLeaseGen(m) == lg, "refs edit bumps the table gen only");
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == M, "refs 2 seen after a table-gen bump");
  testSetGpu(m, r5.va, 0u);
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == U, "unbacked first granule freezes MULTI_VA");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 1, 3, "table gen invalidation");
  testSetGpu(m, r5.va, r5.page0 + 1u);
  testSetRefs(m, r5.page0 + 1u, 1u);

  // Invalidation by memLinLeaseGen alone.
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == 0u, "clean again");
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == 0u, "clean again hit");
  tg = memGpuTableGen(m); lg = memLinLeaseGen(m);
  testPin(m, r5.page0 + 1u, 1u, 1);
  CHECK(memGpuTableGen(m) == tg && memLinLeaseGen(m) != lg, "pin bumps the lease gen only");
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == S, "pin seen after a lease-gen bump");
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == S, "pin hit");
  testPin(m, r5.page0 + 1u, 1u, 0);
  CHECK(memGpuRangeBarFacts(m, r5.va, 2 * P, 0u) == 0u, "unpin seen after a lease-gen bump");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 2, 3, "lease gen invalidation");

  // Invalidation by the production writer: memGpuMap + memGpuSubmitEx.
  const uint32_t q = 12000u;
  const uint64_t va1 = R_MAIN + 700ull * P, va2 = R_MAIN + 710ull * P;
  CHECK(memDecoupleTestCommitFresh(m, q, 1u) == 1, "commit page");
  testSetRefs(m, q, 0u);   // the harness commit counts one GPU map; start from none
  memDecoupleTestSetupMap(m, va1, q, -1, -1, 0xffu);
  memDecoupleTestSetupMap(m, va2, q, -1, -1, 0xffu);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, va1, P, 0u) == U, "unmapped");
  CHECK(memGpuMap(m, va1, &q, 1u, g_ticket + 1u) == MEM_OK, "memGpuMap va1");
  CHECK(memGpuRangeBarFacts(m, va1, P, 0u) == U, "a queued edit changes nothing yet (hit)");
  tg = memGpuTableGen(m);
  CHECK(memDecoupleTestSubmit(m, ++g_ticket, 1, NULL) == MEM_OK, "submit va1");
  CHECK(memGpuTableGen(m) == tg + 1u, "submit bumps the table gen");
  CHECK(memGpuRangeBarFacts(m, va1, P, 0u) == 0u, "mapped once after submit");
  CHECK(memGpuMap(m, va2, &q, 1u, g_ticket + 1u) == MEM_OK, "memGpuMap va2");
  CHECK(memDecoupleTestSubmit(m, ++g_ticket, 1, NULL) == MEM_OK, "submit va2");
  CHECK(memGpuRangeBarFacts(m, va1, P, 0u) == M && memGpuRangeRbAlias(m, va1, P) == M, "two VAs after submit");
  CHECK(memGpuMap(m, va2, NULL, 1u, g_ticket + 1u) == MEM_OK, "memGpuMap unmap va2");
  CHECK(memDecoupleTestSubmit(m, ++g_ticket, 1, NULL) == MEM_OK, "submit unmap va2");
  CHECK(memGpuRangeBarFacts(m, va1, P, 0u) == 0u && memGpuRangeBarFacts(m, va2, P, 0u) == U, "unmap after submit");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 1, 5, "submit invalidation");

  // Eviction: many keys through 32 x 2 ways stay exact; the most recent ones hit.
  Region re = {.va = R_MAIN + 1000ull * P, .page0 = 13000u, .n = 40};
  uint8_t ste[40];
  for (int i = 0; i < 40; i++) ste[i] = (uint8_t)(i % 7 == 3 ? ST_B2 : i % 11 == 5 ? ST_S1 : ST_B1);
  region_apply(m, &re, ste);
  for (int pass = 0; pass < 3; pass++)
    for (uint32_t a = 0; a < re.n; a++)
      for (uint32_t len = 1; a + len <= re.n; len++)
        CHECK(memGpuRangeBarFacts(m, re.va + a * P, len * P, 0u) == model_pages(re.st, a, a + len - 1u), "evict a=%u len=%u", a, len);
  stats(m, &s0);
  CHECK(memGpuRangeBarFacts(m, re.va + 39u * P, P, 0u) == model_pages(re.st, 39, 39), "last key");
  stats(m, &s1);
  EXPECT_DELTA(s0, s1, 1, 0, "most recent key hits");
}

static void test_foreign_before_submit(void) {
  Mem *m = make_mem();   // no memGpuSubmitEx yet: nobody is the exec thread, every caller takes the locked walk
  Region r = {.va = R_MAIN, .page0 = 14000u, .n = 3};
  const uint8_t st[3] = {ST_B1, ST_S2, ST_U0};
  region_apply(m, &r, st);
  MemBarFactsStats s0, s1;
  stats(m, &s0);
  check_region(m, &r, "pre-submit");
  stats(m, &s1);
  CHECK(s1.hits == 0 && s1.misses == 0 && s1.foreign > s0.foreign, "pre-submit: locked walk only");
  bind_exec(m);
  stats(m, &s0);
  check_region(m, &r, "post-submit");
  stats(m, &s1);
  CHECK(s1.foreign == s0.foreign && s1.misses > s0.misses && s1.hits > s0.hits, "post-submit: exec fast path");
  check_region_foreign(m, &r, "post-submit/foreign");
  memDecoupleTestDestroy(m);
}

// ---- concurrency (TSan): exec thread reads lock-free + caches while other threads pin / unpin and read foreign
enum { CONC_N = 16, CONC_PIN = 7, CONC_REFS = 3, CONC_MULTI = 10 };
typedef struct {
  Mem *m;
  Region *r;
  _Atomic int stop;
  _Atomic int phase;     // lockstep: 1 = pinned (pinner -> exec), 2 = exec saw it, 3 = unpinned, 0 = exec saw that
  _Atomic long foreign_iters, pin_iters;
} Conc;

static void *conc_pinner(void *arg) {
  Conc *c = arg;
  const uint32_t pg = c->r->page0 + CONC_PIN;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    testPin(c->m, pg, 1u, 1);
    testPin(c->m, pg, 1u, 0);
    atomic_fetch_add_explicit(&c->pin_iters, 1, memory_order_relaxed);
  }
  return NULL;
}
static void *conc_foreign(void *arg) {
  Conc *c = arg;
  const uint64_t va = c->r->va;
  while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
    const uint32_t f = memGpuRangeBarFacts(c->m, va, CONC_N * P, 0u);
    CHECK((f & (U | W)) == 0u && (f & M), "foreign: %#x", f);   // MULTI granule always there; SL either way
    const uint32_t fp = memGpuRangeBarFacts(c->m, va + CONC_PIN * P, P, S);
    CHECK((fp & ~S) == 0u, "foreign pin granule: %#x", fp);
    CHECK(memGpuRangeRbAlias(c->m, va, CONC_N * P) == M && memGpuRangeAliased(c->m, va, CONC_N * P) == 1, "foreign legacy");
    atomic_fetch_add_explicit(&c->foreign_iters, 1, memory_order_relaxed);
  }
  return NULL;
}
static void *conc_lockstep_pinner(void *arg) {
  Conc *c = arg;
  const uint32_t pg = c->r->page0 + CONC_PIN;
  for (int i = 0; i < 2000; i++) {
    testPin(c->m, pg, 1u, 1);
    atomic_store_explicit(&c->phase, 1, memory_order_release);
    while (atomic_load_explicit(&c->phase, memory_order_acquire) != 2) { }
    testPin(c->m, pg, 1u, 0);
    atomic_store_explicit(&c->phase, 3, memory_order_release);
    while (atomic_load_explicit(&c->phase, memory_order_acquire) != 0) { }
  }
  return NULL;
}

static void test_concurrency(void) {
  Mem *m = make_mem();
  bind_exec(m);   // the main thread is the exec thread
  Region r = {.va = R_MAIN + 2000ull * P, .page0 = 15000u, .n = CONC_N};
  uint8_t st[CONC_N];
  memset(st, ST_B1, sizeof st);
  st[CONC_MULTI] = ST_B2;
  region_apply(m, &r, st);
  Conc c = {.m = m, .r = &r};
  atomic_init(&c.stop, 0); atomic_init(&c.phase, 0); atomic_init(&c.foreign_iters, 0); atomic_init(&c.pin_iters, 0);

  // Phase A: free-running pinner + foreign reader; the exec thread reads (cached) and edits refs (as memGpuSubmitEx).
  pthread_t tp, tf;
  pthread_create(&tp, NULL, conc_pinner, &c);
  pthread_create(&tf, NULL, conc_foreign, &c);
  uint32_t refs3 = 1u;
  long exec_iters = 0;
  for (int it = 0; it < 20000 || atomic_load_explicit(&c.foreign_iters, memory_order_relaxed) < 200 ||
                   atomic_load_explicit(&c.pin_iters, memory_order_relaxed) < 200; it++) {
    if (it % 64 == 0) {
      refs3 = refs3 == 1u ? 2u : 1u;
      testSetRefs(m, r.page0 + CONC_REFS, refs3);   // exec-thread writer, under the lock
    }
    const uint32_t want_m = refs3 == 2u ? M : 0u;
    const uint32_t f_lo = memGpuRangeBarFacts(m, r.va, CONC_PIN * P, 0u);   // granules 0..6: no pin there
    CHECK(f_lo == want_m, "exec [0,6]: %#x want %#x", f_lo, want_m);
    const uint32_t f = memGpuRangeBarFacts(m, r.va, CONC_N * P, (uint32_t)(it & 15));
    CHECK((f & (U | W)) == 0u, "exec full: %#x", f);
    if (!(it & 15) || ((f & (it & 15)) != (uint32_t)(it & 15))) CHECK(f & M, "exec full exact: %#x", f);
    const uint32_t fp = memGpuRangeBarFacts(m, r.va + CONC_PIN * P, P, 0u);
    CHECK((fp & ~S) == 0u, "exec pin granule: %#x", fp);
    exec_iters++;
  }
  atomic_store_explicit(&c.stop, 1, memory_order_release);
  pthread_join(tp, NULL);
  pthread_join(tf, NULL);

  // Phase B: lockstep. A pin / unpin that happens-before the query must be seen (no stale cached fact survives it).
  pthread_t tl;
  pthread_create(&tl, NULL, conc_lockstep_pinner, &c);
  for (int i = 0; i < 2000; i++) {
    while (atomic_load_explicit(&c.phase, memory_order_acquire) != 1) { }
    CHECK(memGpuRangeBarFacts(m, r.va + CONC_PIN * P, P, 0u) == S, "lockstep %d: pin not seen", i);
    CHECK(memGpuRangeBarFacts(m, r.va, CONC_N * P, 0u) & S, "lockstep %d: pin not seen (full)", i);
    atomic_store_explicit(&c.phase, 2, memory_order_release);
    while (atomic_load_explicit(&c.phase, memory_order_acquire) != 3) { }
    CHECK(memGpuRangeBarFacts(m, r.va + CONC_PIN * P, P, 0u) == 0u, "lockstep %d: unpin not seen", i);
    CHECK(!(memGpuRangeBarFacts(m, r.va, CONC_N * P, 0u) & S), "lockstep %d: unpin not seen (full)", i);
    atomic_store_explicit(&c.phase, 0, memory_order_release);
  }
  pthread_join(tl, NULL);

  // Quiescent: exact again everywhere, exec and foreign.
  r.st[CONC_REFS] = refs3 == 2u ? ST_B2 : ST_B1;
  check_region(m, &r, "conc/quiescent");
  check_region_foreign(m, &r, "conc/quiescent/foreign");
  MemBarFactsStats s;
  stats(m, &s);
  printf("  concurrency: exec iters %ld, foreign iters %ld, pin/unpin pairs %ld; hits %llu misses %llu foreign %llu\n",
         exec_iters, atomic_load(&c.foreign_iters), atomic_load(&c.pin_iters), (unsigned long long)s.hits,
         (unsigned long long)s.misses, (unsigned long long)s.foreign);
  memDecoupleTestDestroy(m);
}

int main(void) {
  Mem *m = make_mem();
  bind_exec(m);
  test_host_constant(m);
  test_edges(m);
  test_exhaustive3(m);
  test_random(m, 150, 15);
  test_cache(m);
  MemBarFactsStats s;
  stats(m, &s);
  printf("  equivalence + cache: hits %llu misses %llu foreign %llu\n", (unsigned long long)s.hits,
         (unsigned long long)s.misses, (unsigned long long)s.foreign);
  memDecoupleTestDestroy(m);
  test_foreign_before_submit();
  test_concurrency();
  if (g_fail) {
    printf("test_mem_bar_facts: FAIL (%d of %ld checks)\n", g_fail, g_checks);
    return 1;
  }
  printf("test_mem_bar_facts: PASS (%ld checks)\n", g_checks);
  return 0;
}
