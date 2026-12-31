// The lock around the shader converter serves the most urgent first (src/gfx/gfx_prio_lock.c, and gfxPsoCompileScope / gfxPsoConvAcquire / the boost
// on bg_urgent in gfx_pso.c), CPU only. One slow speculative translation holds the converter, 6 speculative and 2 normal ones (60 ms each) are
// queued, then an urgent one arrives: it must be next (< 50 ms after the release). `--neg` runs the same in arrival order (gfxPrioLockSetFifo) and
// must see it wait (prints NEG CONTROL DETECTED, exits 1). Also: the order of the classes, the boost of a queued one that somebody now waits for, and
// that only one ever holds the lock.
#define _DARWIN_C_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gfx_prio_lock.h"
#ifndef CONV_PRIO_LOCK_ONLY
#include "gfx_internal.h"
#endif

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                                                  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void sleepMs(unsigned ms) { usleep(ms * 1000u); }

// the lock under test: either the raw module (own instance) or the gfx converter (gfxPsoConv*)
static GfxPrioLock g_lk = GFX_PRIO_LOCK_INIT;
static int g_use_gfx __attribute__((unused));   // 1: drive gfxPsoConvAcquire/Release under gfxPsoCompileScope
static int lkAcquire(int prio, GfxPrioBoostFn boost, const void *ctx, const void *pso) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) {
    gfxPsoCompileScope(prio, (const GfxPso *)pso);
    int r = gfxPsoConvAcquire();
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    return r;
  }
#endif
  (void)pso;
  return gfxPrioLockAcquire(&g_lk, prio, boost, ctx);
}
static void lkRelease(void) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) { gfxPsoConvRelease(); return; }
#endif
  gfxPrioLockRelease(&g_lk);
}
static uint32_t lkWaiters(void) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) return gfxPsoConvWaiters();
#endif
  return gfxPrioLockWaiters(&g_lk);
}
static void lkFifo(int on) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) { gfxPsoConvSetFifoForTest(on); return; }
#endif
  gfxPrioLockSetFifo(&g_lk, on);
}
static void waitWaiters(uint32_t n) {
  for (int i = 0; i < 20000 && lkWaiters() < n; i++) usleep(100);
}

// jobs
typedef struct {
  int prio;
  unsigned hold_ms;
  const void *pso;        // gfx mode: the PSO this job "builds" (boost source)
  _Atomic int *flag;      // raw mode: boost flag
  _Atomic int *release;   // holder only: spin until set
  uint64_t t_req, t_acq;
  int got_prio, order;
} Job;
static _Atomic int g_order;
static int boostFlag(const void *ctx) { return atomic_load_explicit((_Atomic int *)ctx, memory_order_acquire) != 0; }

static void *jobThread(void *arg) {
  Job *j = arg;
  j->t_req = nowNs();
  j->got_prio = lkAcquire(j->prio, j->flag ? boostFlag : NULL, j->flag, j->pso);
  j->t_acq = nowNs();
  j->order = atomic_fetch_add(&g_order, 1);
  if (j->release) while (!atomic_load(j->release)) usleep(200);
  if (j->hold_ms) sleepMs(j->hold_ms);
  lkRelease();
  return NULL;
}
static void start(pthread_t *t, Job *j) { pthread_create(t, NULL, jobThread, j); }

// 1. returns how long the urgent job waited after the holder's release, in ms
enum { SAT_SPEC = 6, SAT_NORMAL = 2, SAT_HOLD_MS = 60 };
static double saturationScenario(int fifo, int *out_order) {
  lkFifo(fifo);
  atomic_store(&g_order, 0);
  _Atomic int rel = 0;
  Job holder = {.prio = GFX_PRIO_SPEC, .release = &rel};
  pthread_t th, ts[SAT_SPEC + SAT_NORMAL], tu;
  start(&th, &holder);
  while (atomic_load(&g_order) < 1) usleep(100);   // the in-flight slow compile holds the converter
  Job q[SAT_SPEC + SAT_NORMAL];
  for (int i = 0; i < SAT_SPEC + SAT_NORMAL; i++) {
    q[i] = (Job){.prio = i < SAT_SPEC ? GFX_PRIO_SPEC : GFX_PRIO_NORMAL, .hold_ms = SAT_HOLD_MS};
    start(&ts[i], &q[i]);
    waitWaiters((uint32_t)i + 1);
  }
  Job urg = {.prio = GFX_PRIO_URGENT, .hold_ms = 1};   // a cached PSO: its translation is quick
  start(&tu, &urg);
  waitWaiters(SAT_SPEC + SAT_NORMAL + 1);
  const uint64_t t_rel = nowNs();
  atomic_store(&rel, 1);
  pthread_join(tu, NULL);
  pthread_join(th, NULL);
  for (int i = 0; i < SAT_SPEC + SAT_NORMAL; i++) pthread_join(ts[i], NULL);
  lkFifo(0);
  *out_order = urg.order;
  return (double)(urg.t_acq - (t_rel < urg.t_acq ? t_rel : urg.t_acq)) / 1e6;
}

// 2. grant order: S1 S2 N1 U1 S3 queued behind a holder -> U1 N1 S1 S2 S3
static void testOrder(const char *mode) {
  atomic_store(&g_order, 0);
  _Atomic int rel = 0;
  Job holder = {.prio = GFX_PRIO_URGENT, .release = &rel};
  pthread_t th, t[5];
  start(&th, &holder);
  while (atomic_load(&g_order) < 1) usleep(100);
  Job j[5] = {{.prio = GFX_PRIO_SPEC}, {.prio = GFX_PRIO_SPEC}, {.prio = GFX_PRIO_NORMAL}, {.prio = GFX_PRIO_URGENT},
              {.prio = GFX_PRIO_SPEC}};
  for (int i = 0; i < 5; i++) { start(&t[i], &j[i]); waitWaiters((uint32_t)i + 1); }
  atomic_store(&rel, 1);
  pthread_join(th, NULL);
  for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);
  const int want[5] = {3, 4, 2, 1, 5};   // grant positions (holder = 0)
  for (int i = 0; i < 5; i++)
    CHECK(j[i].order == want[i], "[%s] order: job %d granted %d-th (want %d)", mode, i, j[i].order, want[i]);
  CHECK(j[3].got_prio == GFX_PRIO_URGENT && j[2].got_prio == GFX_PRIO_NORMAL && j[0].got_prio == GFX_PRIO_SPEC,
        "[%s] granted classes", mode);
}

// 3. boost: a queued speculative prewarm whose PSO a strict wait promotes overtakes normal waiters
static void testBoost(const char *mode, _Atomic int *flag, const void *pso, void (*promote)(void)) {
  atomic_store(&g_order, 0);
  _Atomic int rel = 0;
  Job holder = {.prio = GFX_PRIO_URGENT, .release = &rel};
  pthread_t th, t[3];
  start(&th, &holder);
  while (atomic_load(&g_order) < 1) usleep(100);
  Job j[3] = {{.prio = GFX_PRIO_NORMAL}, {.prio = GFX_PRIO_NORMAL}, {.prio = GFX_PRIO_SPEC, .flag = flag, .pso = pso}};
  for (int i = 0; i < 3; i++) { start(&t[i], &j[i]); waitWaiters((uint32_t)i + 1); }
  promote();   // while it waits
  atomic_store(&rel, 1);
  pthread_join(th, NULL);
  for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
  CHECK(j[2].order == 1 && j[2].got_prio == GFX_PRIO_URGENT, "[%s] boosted prewarm granted first as urgent (order %d prio %d)",
        mode, j[2].order, j[2].got_prio);
  CHECK(j[0].order == 2 && j[1].order == 3, "[%s] normal waiters keep FIFO after it", mode);
}
static _Atomic int g_raw_flag;
static void promoteRaw(void) { atomic_store(&g_raw_flag, 1); }
#ifndef CONV_PRIO_LOCK_ONLY
static GfxPso *g_fake_pso;
static GfxDevice *g_fake_dev;
static void promoteGfx(void) { atomic_store_explicit(&g_fake_pso->bg_rect_urgent, 1, memory_order_release); }
static void promoteGfxCompilingCs(void) { (void)gfxBgPsoPromote(g_fake_dev, g_fake_pso, 0, 1, 1); }
static void promoteGfxCompilingBase(void) { (void)gfxBgPsoPromote(g_fake_dev, g_fake_pso, 0, 1, 1); }
static void promoteGfxCompilingRect(void) { (void)gfxBgPsoPromote(g_fake_dev, g_fake_pso, 1, 1, 1); }
static void promoteGfxMarkUrgentPw(void) { gfxBgPsoMarkUrgent(g_fake_pso, 0); }

// gfxBgPsoPromote must set bg_urgent/bg_rect_urgent also when bg_compiling==1 (and gfxBgPsoMarkUrgent when pw_compiling==1), which boosts the waiting
// worker in g_conv and counts in `boosted`.
static void testR8668bPromoteWhileCompiling(void) {
  g_fake_dev = calloc(1, sizeof *g_fake_dev);
  g_fake_pso = calloc(1, sizeof *g_fake_pso);
  GfxPrioLockStats s0, s1;

  // (a) Compute PSO already compiling (bg_compiling==1).
  memset(g_fake_pso, 0, sizeof *g_fake_pso);
  g_fake_pso->compute = 1;
  atomic_store(&g_fake_pso->lazy_pending, 1);
  atomic_store(&g_fake_pso->bg_compiling, 1);
  gfxPsoConvStatsForTest(&s0);
  testBoost("gfx-r86-68b-cs-compiling", NULL, g_fake_pso, promoteGfxCompilingCs);
  gfxPsoConvStatsForTest(&s1);
  CHECK(atomic_load(&g_fake_pso->bg_urgent) == 1, "[r86-68b] CS promote while bg_compiling==1 sets bg_urgent=1");
  CHECK(s1.boosted == s0.boosted + 1, "[r86-68b] CS promote increments boosted (%llu -> %llu)",
        (unsigned long long)s0.boosted, (unsigned long long)s1.boosted);

  // (b) Graphics base PSO already compiling (bg_compiling==1).
  memset(g_fake_pso, 0, sizeof *g_fake_pso);
  atomic_store(&g_fake_pso->lazy_pending, 1);
  atomic_store(&g_fake_pso->bg_compiling, 1);
  gfxPsoConvStatsForTest(&s0);
  testBoost("gfx-r86-68b-gfx-compiling", NULL, g_fake_pso, promoteGfxCompilingBase);
  gfxPsoConvStatsForTest(&s1);
  CHECK(atomic_load(&g_fake_pso->bg_urgent) == 1, "[r86-68b] GFX promote while bg_compiling==1 sets bg_urgent=1");
  CHECK(s1.boosted == s0.boosted + 1, "[r86-68b] GFX promote increments boosted");

  // (c) Graphics rect variant already compiling (bg_rect_compiling==1).
  memset(g_fake_pso, 0, sizeof *g_fake_pso);
  atomic_store(&g_fake_pso->rect_done, 0);
  atomic_store(&g_fake_pso->bg_rect_compiling, 1);
  gfxPsoConvStatsForTest(&s0);
  testBoost("gfx-r86-68b-rect-compiling", NULL, g_fake_pso, promoteGfxCompilingRect);
  gfxPsoConvStatsForTest(&s1);
  CHECK(atomic_load(&g_fake_pso->bg_rect_urgent) == 1, "[r86-68b] RECT promote while bg_rect_compiling==1 sets bg_rect_urgent=1");
  CHECK(s1.boosted == s0.boosted + 1, "[r86-68b] RECT promote increments boosted");

  // (d) Utility/prewarm worker compiling (pw_compiling==1) -> gfxBgPsoMarkUrgent boosts it too.
  memset(g_fake_pso, 0, sizeof *g_fake_pso);
  atomic_store(&g_fake_pso->lazy_pending, 1);
  atomic_store(&g_fake_pso->pw_compiling, 1);
  gfxPsoConvStatsForTest(&s0);
  testBoost("gfx-r86-68b-pw-compiling", NULL, g_fake_pso, promoteGfxMarkUrgentPw);
  gfxPsoConvStatsForTest(&s1);
  CHECK(atomic_load(&g_fake_pso->bg_urgent) == 1, "[r86-68b] pw_compiling MarkUrgent sets bg_urgent=1");
  CHECK(s1.boosted == s0.boosted + 1, "[r86-68b] pw_compiling MarkUrgent increments boosted");

  free(g_fake_pso); g_fake_pso = NULL;
  free(g_fake_dev); g_fake_dev = NULL;
}

static int runNegR8668bPromote(void) {
  g_use_gfx = 1;
  gfxR8668bLegacyForTest(GFX_R8668B_LEGACY_PROMOTE);
  g_fake_dev = calloc(1, sizeof *g_fake_dev);
  g_fake_pso = calloc(1, sizeof *g_fake_pso);
  g_fake_pso->compute = 1;
  atomic_store(&g_fake_pso->lazy_pending, 1);
  atomic_store(&g_fake_pso->bg_compiling, 1);

  GfxPrioLockStats s0, s1;
  gfxPsoConvStatsForTest(&s0);
  atomic_store(&g_order, 0);
  _Atomic int rel = 0;
  Job holder = {.prio = GFX_PRIO_URGENT, .release = &rel};
  pthread_t th, t[3];
  start(&th, &holder);
  while (atomic_load(&g_order) < 1) usleep(100);
  Job j[3] = {{.prio = GFX_PRIO_NORMAL}, {.prio = GFX_PRIO_NORMAL}, {.prio = GFX_PRIO_SPEC, .pso = g_fake_pso}};
  for (int i = 0; i < 3; i++) { start(&t[i], &j[i]); waitWaiters((uint32_t)i + 1); }
  promoteGfxCompilingCs();
  atomic_store(&rel, 1);
  pthread_join(th, NULL);
  for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
  gfxPsoConvStatsForTest(&s1);

  const int urgent_left_zero = atomic_load(&g_fake_pso->bg_urgent) == 0;
  const int unboosted = (s1.boosted == s0.boosted) && (j[2].order == 3) && (j[2].got_prio == GFX_PRIO_SPEC);
  gfxR8668bLegacyForTest(0);
  free(g_fake_pso); g_fake_pso = NULL;
  free(g_fake_dev); g_fake_dev = NULL;
  g_use_gfx = 0;

  printf("neg-r86-68b: bg_urgent=%d boosted_delta=%llu order=%d prio=%d\n",
         !urgent_left_zero, (unsigned long long)(s1.boosted - s0.boosted), j[2].order, j[2].got_prio);
  if (urgent_left_zero && unboosted) {
    printf("NEG CONTROL DETECTED R86-68B PROMOTE STARVATION (urgent=0 boosted=0 order=3)\n");
    return 1;
  }
  printf("NEG CONTROL FAILED\n");
  return 0;
}
#endif

// 4. mutual exclusion + no lost hand-off under random classes
enum { MX_THREADS = 12, MX_ITERS = 1500 };
static _Atomic int g_inside, g_max_inside;
static _Atomic uint64_t g_mx_done;
static void *mxThread(void *arg) {
  uint32_t seed = (uint32_t)(uintptr_t)arg * 2654435761u + 1u;
  for (int i = 0; i < MX_ITERS; i++) {
    seed = seed * 1103515245u + 12345u;
    lkAcquire((int)((seed >> 16) % 3u), NULL, NULL, NULL);
    int in = atomic_fetch_add(&g_inside, 1) + 1;
    int m = atomic_load(&g_max_inside);
    while (in > m && !atomic_compare_exchange_weak(&g_max_inside, &m, in)) {}
    if (((seed >> 8) & 15u) == 0) usleep(20);
    atomic_fetch_sub(&g_inside, 1);
    lkRelease();
    atomic_fetch_add(&g_mx_done, 1);
  }
  return NULL;
}
static void testMutex(const char *mode) {
  atomic_store(&g_inside, 0); atomic_store(&g_max_inside, 0); atomic_store(&g_mx_done, 0);
  pthread_t t[MX_THREADS];
  for (int i = 0; i < MX_THREADS; i++) pthread_create(&t[i], NULL, mxThread, (void *)(uintptr_t)(i + 1));
  for (int i = 0; i < MX_THREADS; i++) pthread_join(t[i], NULL);
  CHECK(atomic_load(&g_max_inside) == 1, "[%s] mutual exclusion (max inside %d)", mode, atomic_load(&g_max_inside));
  CHECK(atomic_load(&g_mx_done) == (uint64_t)MX_THREADS * MX_ITERS, "[%s] every acquire completed", mode);
  CHECK(lkWaiters() == 0, "[%s] no waiter left", mode);
}

static void runAll(const char *mode) {
  int order = -1;
  double ms = saturationScenario(0, &order);
  printf("[%s] urgent behind %d slow compiles: granted %d-th, %.2f ms after the holder released\n", mode,
         SAT_SPEC + SAT_NORMAL, order, ms);
  CHECK(order == 1, "[%s] urgent granted right after the holder (got %d-th)", mode, order);
  CHECK(ms < 50.0, "[%s] urgent wait %.2f ms < 50 ms", mode, ms);
  testOrder(mode);
  testMutex(mode);
}

int main(int argc, char **argv) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (argc > 1 && !strcmp(argv[1], "--neg-r86-68b")) return runNegR8668bPromote();
#endif
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (neg) {
    // In arrival order the urgent job must wait for all.
    int order_raw = -1, order_gfx = -1;
    double raw = saturationScenario(1, &order_raw);
    double gfx = -1.0;
#ifndef CONV_PRIO_LOCK_ONLY
    g_use_gfx = 1;
    gfx = saturationScenario(1, &order_gfx);
    g_use_gfx = 0;
#endif
    const double floor_ms = (SAT_SPEC + SAT_NORMAL - 1) * SAT_HOLD_MS;
    const int raw_starved = order_raw == SAT_SPEC + SAT_NORMAL + 1 && raw >= floor_ms;
#ifndef CONV_PRIO_LOCK_ONLY
    const int gfx_starved = order_gfx == SAT_SPEC + SAT_NORMAL + 1 && gfx >= floor_ms;
#else
    const int gfx_starved = 1;
#endif
    printf("neg: FIFO lock: urgent granted %d-th after %.1f ms; gfx converter FIFO: %d-th after %.1f ms (floor %.0f ms)\n",
           order_raw, raw, order_gfx, gfx, floor_ms);
    if (raw_starved && gfx_starved) {
      printf("NEG CONTROL DETECTED URGENT STARVATION UNDER ARRIVAL ORDER (raw=1 gfx=1)\n");
      return 1;
    }
    printf("NEG CONTROL FAILED: arrival order did not starve the urgent job (raw=%d gfx=%d)\n", raw_starved, gfx_starved);
    return 0;
  }
  runAll("lock");
  atomic_store(&g_raw_flag, 0);
  testBoost("lock", &g_raw_flag, NULL, promoteRaw);
#ifndef CONV_PRIO_LOCK_ONLY
  g_use_gfx = 1;
  runAll("gfx");
  g_fake_pso = calloc(1, sizeof *g_fake_pso);   // only bg_urgent / bg_rect_urgent are read (convBoost)
  testBoost("gfx", NULL, g_fake_pso, promoteGfx);
  free(g_fake_pso);
  g_fake_pso = NULL;
  testR8668bPromoteWhileCompiling();
  g_use_gfx = 0;
#endif
  printf("test_pso_conv_prio: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
