// A background translation gives way to an urgent one between two of its steps (gfxPrioLockGiveWay in src/gfx/gfx_prio_lock.c, and in gfx_pso.c
// gfxPsoConvAcquire / convBetween through xnBetween of include/xn_between.h), CPU only. Only one shader is translated at a time; without this an
// urgent build waits until the background one is over. A "translation" here is a number of steps of known length with the real point between two of
// them. It keeps a sum that only it touches, which must come out as if nobody had run in between, and a counter shows that two never run a step at
// once. 1. a background one of 40 steps, an urgent one arrives: it starts within about one step (limit 60 ms; about 180 ms without) and finishes
// first. `--neg` runs the same without the points and must see the long wait (prints NEG CONTROL DETECTED, exits 1). 2. normal gives way to urgent,
// speculative to normal, nobody to its own class, and a promoted one to nobody. 3. after giving way the holder goes on before a waiter of its own
// class. 4. in arrival order nobody gives way. 5. many threads of all classes. 7. the stretch outside the lock: a translation gives the lock up while
// Apple's `metal` compiler runs (up to 15 s), and an urgent one starts at once; with the switch at 0 it waits. At most so many in the stretch as the
// limit says, background ones leave one place free, and the steps under the lock never overlap.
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
#include "xn_between.h"
#endif

static int g_fail, g_pass;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                                                  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void sleepMs(unsigned ms) { usleep(ms * 1000u); }
static double msBetween(uint64_t a, uint64_t b) { return b > a ? (double)(b - a) / 1e6 : 0.0; }

// the lock under test: the raw module (own instance) or the gfx converter lock
static GfxPrioLock g_lk = GFX_PRIO_LOCK_INIT;
static int g_use_gfx __attribute__((unused));
static int boostFlag(const void *ctx) { return atomic_load_explicit((_Atomic int *)ctx, memory_order_acquire) != 0; }

typedef struct {
  int prio, steps, give;
  unsigned step_ms;
  _Atomic int *flag;        // raw mode: this translation's boost flag (a strict wait promoted its pipeline)
  _Atomic int *started;     // set once the lock is held and the first step is done
  uint64_t seed;
  // results
  uint64_t t_req, t_acq, t_done, sum;
  int gave, order;
} Tr;
static _Atomic int g_inside, g_overlap, g_order;

static uint64_t mix(uint64_t s, uint64_t v) { s ^= v + 0x9e3779b97f4a7c15ull + (s << 6) + (s >> 2); return s * 0xbf58476d1ce4e5b9ull; }
static uint64_t wantSum(const Tr *t) {
  uint64_t s = t->seed;
  for (int i = 0; i < t->steps; i++) s = mix(s, (uint64_t)i);
  return s;
}
static int lkAcquire(Tr *t) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) {
    gfxPsoCompileScope(t->prio, NULL);   // stays set for the whole translation: the point reads this thread's class
    return gfxPsoConvAcquire();
  }
#endif
  return gfxPrioLockAcquire(&g_lk, t->prio, t->flag ? boostFlag : NULL, t->flag);
}
static void lkRelease(void) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) { gfxPsoConvRelease(); gfxPsoCompileScope(GFX_PRIO_URGENT, NULL); return; }
#endif
  gfxPrioLockRelease(&g_lk);
}
// The point between two steps, exactly what the translator calls. Returns 1 if this translation stood aside (raw mode).
static int lkBetween(Tr *t) {
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) { xnBetween(XN_BETWEEN_STEP); return 0; }
#endif
  return gfxPrioLockGiveWay(&g_lk, t->prio, t->flag ? boostFlag : NULL, t->flag) >= 0;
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
static uint64_t lkGaveWay(void) {
  GfxPrioLockStats st;
  memset(&st, 0, sizeof st);
#ifndef CONV_PRIO_LOCK_ONLY
  if (g_use_gfx) { gfxPsoConvStatsForTest(&st); return st.gave_way; }
#endif
  gfxPrioLockStats(&g_lk, &st);
  return st.gave_way;
}
static void waitWaiters(uint32_t n) {
  for (int i = 0; i < 20000 && lkWaiters() < n; i++) usleep(100);
}

static void *trThread(void *arg) {
  Tr *t = arg;
  t->t_req = nowNs();
  (void)lkAcquire(t);
  t->t_acq = nowNs();
  uint64_t s = t->seed;
  for (int i = 0; i < t->steps; i++) {
    if (atomic_fetch_add(&g_inside, 1) != 0) atomic_store(&g_overlap, 1);   // two translations in a step at once
    s = mix(s, (uint64_t)i);
    if (t->step_ms) sleepMs(t->step_ms);
    atomic_fetch_sub(&g_inside, 1);
    if (t->started && i == 0) atomic_store(t->started, 1);
    if (t->give && i + 1 < t->steps) t->gave += lkBetween(t);
  }
  t->sum = s;
  t->order = atomic_fetch_add(&g_order, 1);
  t->t_done = nowNs();
  lkRelease();
  return NULL;
}
static void start(pthread_t *th, Tr *t) { pthread_create(th, NULL, trThread, t); }
static void reset(void) { atomic_store(&g_inside, 0); atomic_store(&g_overlap, 0); atomic_store(&g_order, 0); }

// 1. an urgent build arrives while a background translation is in progress
enum { BG_STEPS = 40, BG_STEP_MS = 5, URGENT_LIMIT_MS = 60 };
static double urgentScenario(const char *mode, int give, int check) {
  reset();
  _Atomic int started = 0;
  Tr bg = {.prio = GFX_PRIO_SPEC, .steps = BG_STEPS, .step_ms = BG_STEP_MS, .give = give, .started = &started, .seed = 11};
  Tr urg = {.prio = GFX_PRIO_URGENT, .steps = 2, .step_ms = 1, .give = 1, .seed = 23};
  const uint64_t gave0 = lkGaveWay();
  pthread_t tb, tu;
  start(&tb, &bg);
  while (!atomic_load(&started)) usleep(100);
  sleepMs(3 * BG_STEP_MS);   // the background translation is well inside its work
  start(&tu, &urg);
  pthread_join(tu, NULL);
  pthread_join(tb, NULL);
  const double wait = msBetween(urg.t_req, urg.t_acq);
  if (check) {
    CHECK(wait < URGENT_LIMIT_MS, "[%s] the urgent build waited %.1f ms behind a background translation (limit %d)", mode, wait, URGENT_LIMIT_MS);
    CHECK(urg.order == 0 && bg.order == 1, "[%s] the urgent build finishes first (urgent %d, background %d)", mode, urg.order, bg.order);
    CHECK(urg.sum == wantSum(&urg), "[%s] the urgent result is right", mode);
    CHECK(bg.sum == wantSum(&bg), "[%s] the interrupted background result is right", mode);
    CHECK(!atomic_load(&g_overlap), "[%s] never two translations at once", mode);
    CHECK(lkGaveWay() - gave0 == 1, "[%s] the background translation stood aside once (%llu)", mode, (unsigned long long)(lkGaveWay() - gave0));
    CHECK(msBetween(urg.t_done, bg.t_done) > 10.0, "[%s] the background translation went on afterwards", mode);
  }
  return wait;
}

// 2. who gives way to whom
static void pairCase(const char *mode, int holder_prio, int waiter_prio, _Atomic int *holder_flag, int want_give, const char *what) {
  reset();
  _Atomic int started = 0;
  Tr h = {.prio = holder_prio, .steps = 12, .step_ms = 5, .give = 1, .flag = holder_flag, .started = &started, .seed = 5};
  Tr w = {.prio = waiter_prio, .steps = 1, .step_ms = 1, .give = 1, .seed = 7};
  pthread_t th, tw;
  start(&th, &h);
  while (!atomic_load(&started)) usleep(100);
  start(&tw, &w);
  pthread_join(tw, NULL);
  pthread_join(th, NULL);
  if (want_give) CHECK(w.order == 0, "[%s] %s: the waiter is let in (done %d-th)", mode, what, w.order + 1);
  else CHECK(w.order == 1, "[%s] %s: the waiter is NOT let in (done %d-th)", mode, what, w.order + 1);
  CHECK(h.sum == wantSum(&h) && w.sum == wantSum(&w) && !atomic_load(&g_overlap), "[%s] %s: results right, never two at once", mode, what);
}
static void testClasses(const char *mode) {
  pairCase(mode, GFX_PRIO_NORMAL, GFX_PRIO_URGENT, NULL, 1, "normal holder, urgent waiter");
  pairCase(mode, GFX_PRIO_SPEC, GFX_PRIO_NORMAL, NULL, 1, "speculative holder, normal waiter");
  pairCase(mode, GFX_PRIO_SPEC, GFX_PRIO_SPEC, NULL, 0, "speculative holder, speculative waiter");
  pairCase(mode, GFX_PRIO_NORMAL, GFX_PRIO_SPEC, NULL, 0, "normal holder, speculative waiter");
  pairCase(mode, GFX_PRIO_URGENT, GFX_PRIO_URGENT, NULL, 0, "urgent holder, urgent waiter");
  if (!g_use_gfx) {   // the boost of the gfx lock needs a real pipeline object; test_pso_conv_prio covers that wiring
    _Atomic int promoted = 1;
    pairCase(mode, GFX_PRIO_SPEC, GFX_PRIO_URGENT, &promoted, 0, "promoted speculative holder, urgent waiter");
  }
}

// 3. after giving way the holder goes on before a waiter of its own class that queued earlier
static void testBackFirst(const char *mode) {
  reset();
  _Atomic int started = 0;
  Tr h = {.prio = GFX_PRIO_SPEC, .steps = 20, .step_ms = 5, .give = 1, .started = &started, .seed = 31};
  Tr same = {.prio = GFX_PRIO_SPEC, .steps = 2, .step_ms = 2, .give = 1, .seed = 37};
  Tr urg = {.prio = GFX_PRIO_URGENT, .steps = 1, .step_ms = 1, .give = 1, .seed = 41};
  pthread_t th, ts, tu;
  start(&th, &h);
  while (!atomic_load(&started)) usleep(100);
  start(&ts, &same);
  waitWaiters(1);        // the same-class job is queued first
  start(&tu, &urg);
  pthread_join(tu, NULL);
  pthread_join(th, NULL);
  pthread_join(ts, NULL);
  CHECK(urg.order == 0 && h.order == 1 && same.order == 2, "[%s] order: urgent, then the interrupted holder, then the same-class waiter (%d %d %d)",
        mode, urg.order, h.order, same.order);
  CHECK(h.sum == wantSum(&h) && same.sum == wantSum(&same) && urg.sum == wantSum(&urg) && !atomic_load(&g_overlap), "[%s] back first: results right", mode);
}

// 4. arrival-order mode never gives way
static void testFifo(const char *mode) {
  lkFifo(1);
  const double wait = urgentScenario(mode, 1, 0);
  lkFifo(0);
  CHECK(wait > (BG_STEPS - 12) * BG_STEP_MS * 0.6, "[%s] arrival order: the urgent build waits for the whole translation (%.1f ms)", mode, wait);
}

// 5. many threads, points after every step
enum { ST_THREADS = 8, ST_ROUNDS = 40 };
static void *stressThread(void *arg) {
  Tr *t = arg;
  for (int r = 0; r < ST_ROUNDS; r++) {
    Tr one = *t;
    one.prio = (int)((t->seed + (uint64_t)r) % GFX_PRIO_N);
    one.seed = t->seed * 131u + (uint64_t)r;
    (void)lkAcquire(&one);
    uint64_t s = one.seed;
    for (int i = 0; i < one.steps; i++) {
      if (atomic_fetch_add(&g_inside, 1) != 0) atomic_store(&g_overlap, 1);
      s = mix(s, (uint64_t)i);
      atomic_fetch_sub(&g_inside, 1);
      if (i + 1 < one.steps) (void)lkBetween(&one);
    }
    if (s != wantSum(&one)) t->gave = -1;   // marks a wrong result
    lkRelease();
  }
  return NULL;
}
static void testStress(const char *mode) {
  reset();
  pthread_t th[ST_THREADS];
  Tr t[ST_THREADS];
  for (int i = 0; i < ST_THREADS; i++) {
    t[i] = (Tr){.steps = 12, .give = 1, .seed = (uint64_t)i + 1};
    pthread_create(&th[i], NULL, stressThread, &t[i]);
  }
  int wrong = 0;
  for (int i = 0; i < ST_THREADS; i++) { pthread_join(th[i], NULL); wrong += t[i].gave < 0; }
  CHECK(!atomic_load(&g_overlap), "[%s] stress: never two translations at once", mode);
  CHECK(wrong == 0, "[%s] stress: every result right (%d threads saw a wrong one)", mode, wrong);
  CHECK(lkWaiters() == 0, "[%s] stress: nobody left waiting", mode);
}

#ifndef CONV_PRIO_LOCK_ONLY
// 7. the stretch outside the lock (XN_BETWEEN_OUTSIDE_BEGIN / _END, gfx_pso.c)
// A translation here: one step under the lock, a stretch of known length that needs no lock, a last step under the
// lock again. The sum is touched in all three, by this thread only.
typedef struct {
  int prio;
  unsigned out_ms;
  uint64_t seed;
  _Atomic int *in_out;      // set once this translation is in the stretch
  uint64_t t_req, t_acq, t_out0, t_out1, sum;
} OutTr;
static _Atomic int g_out_now, g_out_most;
static void lockedStep(uint64_t *s, uint64_t v) {
  if (atomic_fetch_add(&g_inside, 1) != 0) atomic_store(&g_overlap, 1);   // two translations under the lock at once
  *s = mix(*s, v);
  sleepMs(2);
  atomic_fetch_sub(&g_inside, 1);
}
static void *outThread(void *arg) {
  OutTr *t = arg;
  gfxPsoCompileScope(t->prio, NULL);
  t->t_req = nowNs();
  (void)gfxPsoConvAcquire();
  t->t_acq = nowNs();
  uint64_t s = t->seed;
  lockedStep(&s, 0);
  xnBetween(XN_BETWEEN_OUTSIDE_BEGIN);
  const int n = atomic_fetch_add(&g_out_now, 1) + 1;
  int most = atomic_load(&g_out_most);
  while (n > most && !atomic_compare_exchange_weak(&g_out_most, &most, n)) {}
  t->t_out0 = nowNs();
  if (t->in_out) atomic_store(t->in_out, 1);
  sleepMs(t->out_ms);
  s = mix(s, 1);
  atomic_fetch_sub(&g_out_now, 1);
  t->t_out1 = nowNs();
  xnBetween(XN_BETWEEN_OUTSIDE_END);
  lockedStep(&s, 2);
  t->sum = s;
  gfxPsoConvRelease();
  gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
  return NULL;
}
static uint64_t outWant(const OutTr *t) { return mix(mix(mix(t->seed, 0), 1), 2); }
static void outReset(int max) {
  reset();
  atomic_store(&g_out_now, 0);
  atomic_store(&g_out_most, 0);
  gfxPsoConvOutsideMaxForTest(max);
}
// An urgent build arrives while a background translation is in its stretch of 150 ms. Returns the urgent build's wait.
static double outsideUrgent(int max) {
  outReset(max);
  _Atomic int in_out = 0;
  OutTr bg = {.prio = GFX_PRIO_SPEC, .out_ms = 150, .seed = 61, .in_out = &in_out};
  Tr urg = {.prio = GFX_PRIO_URGENT, .steps = 2, .step_ms = 1, .give = 1, .seed = 67};
  pthread_t tb, tu;
  pthread_create(&tb, NULL, outThread, &bg);
  while (!atomic_load(&in_out)) usleep(100);
  sleepMs(10);
  start(&tu, &urg);
  pthread_join(tu, NULL);
  pthread_join(tb, NULL);
  CHECK(urg.sum == wantSum(&urg) && bg.sum == outWant(&bg), "[outside, limit %d] both results right", max);
  CHECK(!atomic_load(&g_overlap), "[outside, limit %d] never two translations under the lock at once", max);
  CHECK(lkWaiters() == 0, "[outside, limit %d] nobody left waiting", max);
  return msBetween(urg.t_req, urg.t_acq);
}
// `count` translations of one class at once: how many are in the stretch at the same time.
static void outsideMany(int max, int prio, int count, int want_most, const char *what) {
  outReset(max);
  OutTr t[6];
  pthread_t th[6];
  for (int i = 0; i < count; i++) {
    t[i] = (OutTr){.prio = prio, .out_ms = 80, .seed = 71 + (uint64_t)i};
    pthread_create(&th[i], NULL, outThread, &t[i]);
  }
  int wrong = 0;
  for (int i = 0; i < count; i++) { pthread_join(th[i], NULL); wrong += t[i].sum != outWant(&t[i]); }
  uint64_t st[3];
  gfxPsoConvOutsideStatsForTest(st);
  const int most = atomic_load(&g_out_most);
  CHECK(most == want_most, "[outside] %s: %d in the stretch at once (want %d)", what, most, want_most);
  CHECK(max == 0 ? st[1] == 0 : (int)st[1] == most, "[outside] %s: the gate counted %llu at once, the test saw %d", what, (unsigned long long)st[1], most);
  CHECK(wrong == 0 && !atomic_load(&g_overlap), "[outside] %s: results right, never two under the lock at once", what);
}
// One background translation is in the stretch, a second background one and an urgent one arrive: the urgent one
// enters beside the first, the second background one waits until the first is out.
static void outsideUrgentPlace(void) {
  outReset(2);
  _Atomic int in_out = 0;
  OutTr bg = {.prio = GFX_PRIO_SPEC, .out_ms = 200, .seed = 81, .in_out = &in_out};
  OutTr bg2 = {.prio = GFX_PRIO_SPEC, .out_ms = 20, .seed = 82};
  OutTr urg = {.prio = GFX_PRIO_URGENT, .out_ms = 20, .seed = 83};
  pthread_t tb, tb2, tu;
  pthread_create(&tb, NULL, outThread, &bg);
  while (!atomic_load(&in_out)) usleep(100);
  pthread_create(&tb2, NULL, outThread, &bg2);
  sleepMs(15);   // the second background one has done its first step and stands at the gate
  pthread_create(&tu, NULL, outThread, &urg);
  pthread_join(tu, NULL);
  pthread_join(tb2, NULL);
  pthread_join(tb, NULL);
  CHECK(msBetween(urg.t_req, urg.t_out0) < 60.0, "[outside] the urgent one enters the stretch beside a background one (after %.1f ms)", msBetween(urg.t_req, urg.t_out0));
  CHECK(urg.t_out1 < bg.t_out1, "[outside] ... while the background one was still in it");
  CHECK(bg2.t_out0 > bg.t_out1, "[outside] the second background one waited until the first was out (one place stays free for urgent builds)");
  CHECK(atomic_load(&g_out_most) == 2, "[outside] two in the stretch at once, not three (%d)", atomic_load(&g_out_most));
  CHECK(bg.sum == outWant(&bg) && bg2.sum == outWant(&bg2) && urg.sum == outWant(&urg) && !atomic_load(&g_overlap), "[outside] three results right, never two under the lock at once");
}
static void testOutside(void) {
  const double w_free = outsideUrgent(2), w_kept = outsideUrgent(0);
  printf("[outside] urgent build while a background translation is in a stretch of 150 ms: waited %.1f ms with the lock given up, %.1f ms with it kept (switch 0)\n", w_free, w_kept);
  CHECK(w_free < 60.0, "[outside] with the lock given up the urgent build starts at once (%.1f ms)", w_free);
  CHECK(w_kept > 80.0, "[outside] with the switch at 0 it waits for the stretch as before (%.1f ms)", w_kept);
  outsideMany(2, GFX_PRIO_URGENT, 4, 2, "four urgent, limit 2");
  outsideMany(1, GFX_PRIO_URGENT, 3, 1, "three urgent, limit 1");
  outsideMany(2, GFX_PRIO_SPEC, 3, 1, "three background, limit 2 (one place is kept free)");
  outsideMany(3, GFX_PRIO_SPEC, 4, 2, "four background, limit 3");
  outsideMany(0, GFX_PRIO_URGENT, 3, 1, "three urgent, switch 0 (under the lock)");
  outsideUrgentPlace();
  gfxPsoConvOutsideMaxForTest(2);
}
#endif

static void runAll(const char *mode) {
  const double w = urgentScenario(mode, 1, 1);
  printf("[%s] urgent build behind a background translation of %d ms: waited %.1f ms\n", mode, BG_STEPS * BG_STEP_MS, w);
  testClasses(mode);
  testBackFirst(mode);
  testFifo(mode);
  testStress(mode);
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    // Negative control: the same scenario with a translation that never reaches a point (the behaviour before).
    const double w = urgentScenario("neg", 0, 0);
    const double least = (BG_STEPS - 12) * BG_STEP_MS * 0.6;
    if (w > least) { printf("NEG CONTROL DETECTED URGENT WAITED BEHIND BACKGROUND: %.1f ms\n", w); return 1; }
    printf("neg control did NOT see the wait (%.1f ms, expected over %.1f)\n", w, least);
    return 2;
  }
  runAll("lock");
#ifndef CONV_PRIO_LOCK_ONLY
  g_use_gfx = 1;
  runAll("gfx");
  testOutside();
#endif
  if (g_fail) { printf("test_pso_conv_giveway: %d FAILED, %d passed\n", g_fail, g_pass); return 1; }
  printf("PASS test_pso_conv_giveway (%d checks)\n", g_pass);
  return 0;
}
