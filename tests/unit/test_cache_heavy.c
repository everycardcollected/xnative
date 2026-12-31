// A big compile taken ahead of time moves up once a submission waits for it (src/exec/cache_heavy.h).
// CPU only, real threads. The planted fault is the same call without the question (promoted = NULL): it must stay stuck.
#include "cache_heavy.h"

#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

enum { SPEC_MAX = 2, MAX = 4 };
static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { g_bad++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static uint32_t g_inflight;       // under g_mu
static _Atomic int g_promoted, g_in;
static int promoted(void) { return atomic_load(&g_promoted); }
static void *ahead(void *ask) {   // the thread of the idle queue
  pthread_mutex_lock(&g_mu);
  cacheHeavyTake(&g_mu, &g_cv, &g_inflight, 1, ask ? promoted : NULL, SPEC_MAX, MAX);
  atomic_store(&g_in, 1);
  pthread_mutex_unlock(&g_mu);
  return NULL;
}
static int inWithin(int ms) { for (int i = 0; i < ms && !atomic_load(&g_in); i++) usleep(1000); return atomic_load(&g_in); }
static void setInflight(uint32_t n) { pthread_mutex_lock(&g_mu); g_inflight = n; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu); }
static uint32_t inflight(void) { pthread_mutex_lock(&g_mu); const uint32_t n = g_inflight; pthread_mutex_unlock(&g_mu); return n; }
static void begin(pthread_t *t, uint32_t running, int ask) {
  atomic_store(&g_promoted, 0); atomic_store(&g_in, 0); setInflight(running);
  if (pthread_create(t, NULL, ahead, ask ? (void *)&g_mu : NULL)) { fprintf(stderr, "no thread\n"); _exit(2); }
}

int main(void) {
  // Who may begin beside how many.
  CHECK(cacheHeavyLimit(0, 0, SPEC_MAX, MAX) == MAX && cacheHeavyLimit(0, 1, SPEC_MAX, MAX) == MAX, "a build somebody waits for");
  CHECK(cacheHeavyLimit(1, 0, SPEC_MAX, MAX) == SPEC_MAX && cacheHeavyLimit(1, 1, SPEC_MAX, MAX) == MAX, "a build ahead, then promoted");
  CHECK(cacheHeavyLimit(1, 1, 8, MAX) == 8, "a promotion never lowers the limit (XNATIVE_CACHE_SPEC_HEAVY=8)");

  pthread_t t;
  // Two others run. It waits; promoted, it begins although neither ends and nothing is signalled.
  begin(&t, 2, 1);
  CHECK(!inWithin(100), "a build ahead began beside two others");
  atomic_store(&g_promoted, 1);
  CHECK(inWithin(5000), "promoted, and still waiting behind two others");
  if (!atomic_load(&g_in)) setInflight(0);
  pthread_join(t, NULL);
  if (!g_bad) CHECK(inflight() == 3, "%u count as running, not 3", inflight());

  // The planted fault in the same place: stuck until the others end.
  begin(&t, 2, 0);
  atomic_store(&g_promoted, 1);
  CHECK(!inWithin(300), "the old rule was expected to stay behind: this test proves nothing");
  setInflight(1);
  CHECK(inWithin(5000), "one place free, and the old rule doesn't begin either");
  if (!atomic_load(&g_in)) setInflight(0);
  pthread_join(t, NULL);

  // Promoted, all four places taken: it still waits for one. Not promoted: it begins when one of two ends.
  begin(&t, MAX, 1);
  atomic_store(&g_promoted, 1);
  CHECK(!inWithin(100), "a fifth big build began");
  setInflight(MAX - 1);
  CHECK(inWithin(5000), "a place is free, and the promoted build doesn't take it");
  if (!atomic_load(&g_in)) setInflight(0);
  pthread_join(t, NULL);
  begin(&t, 2, 1);
  setInflight(1);
  CHECK(inWithin(5000), "one of two ended, and the build ahead doesn't begin");
  if (!atomic_load(&g_in)) setInflight(0);
  pthread_join(t, NULL);

  if (g_bad) return 1;
  puts("PASS test_cache_heavy");
  return 0;
}
