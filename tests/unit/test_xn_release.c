// The queue on which the last release of dropped textures waits (src/mem/xn_release.h): everything is let go once and in order, waiting for the
// queue means that it is empty, and the counts say what is there at any time. Planted faults: xn_release_mutants.py.
#include "xn_release.h"
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("test_xn_release FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { MANY = 2000, THREADS = 4 };
static XnRelease rel;
static _Atomic uint32_t gone, order_bad;
static _Atomic uint32_t seen[THREADS * MANY + 1];
static dispatch_semaphore_t gate;   // non-NULL: each release waits for it
static uint32_t last_of[THREADS];
static void let_go(void *what) {
  const uint32_t i = (uint32_t)(uintptr_t)what;
  if (gate) dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  atomic_fetch_add(&seen[i], 1);
  const uint32_t t = (i - 1) / MANY;
  if (i <= last_of[t]) atomic_fetch_add(&order_bad, 1);
  last_of[t] = i;
  atomic_fetch_add(&gone, 1);
}
static void open_gate(void *arg) { (void)arg; dispatch_semaphore_signal(gate); }
static void *puts_many(void *arg) {
  const uint32_t t = (uint32_t)(uintptr_t)arg;
  for (uint32_t i = 1; i <= MANY; i++) xnReleasePut(&rel, (void *)(uintptr_t)(t * MANY + i), 2, 100);
  return NULL;
}
int main(void) {
  CHECK(xnReleaseInit(&rel, let_go));
  XnReleaseStats s = xnReleaseStatsGet(&rel);
  CHECK(!s.waiting && !s.waiting_bytes && !s.oldest_ns && !s.most_bytes);
  // Held at a gate: the counts show what is there, one batch less each time.
  gate = dispatch_semaphore_create(0);
  xnReleasePut(&rel, (void *)1, 3, 1000);
  usleep(30000);
  xnReleasePut(&rel, (void *)2, 5, 50);
  s = xnReleaseStatsGet(&rel);
  CHECK(s.waiting == 8 && s.waiting_bytes == 1050 && s.most_bytes == 1050 && s.batches == 2 && s.objects == 8);
  CHECK(s.oldest_ns >= 30000000ull);
  open_gate(NULL);
  for (int i = 0; i < 20000 && xnReleaseStatsGet(&rel).waiting != 5; i++) usleep(500);
  s = xnReleaseStatsGet(&rel);
  CHECK(atomic_load(&gone) == 1 && s.waiting == 5 && s.waiting_bytes == 50 && s.most_bytes == 1050 && s.objects == 8 && s.oldest_ns);
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50000000), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, open_gate);
  xnReleaseWait(&rel);
  CHECK(atomic_load(&gone) == 2);
  s = xnReleaseStatsGet(&rel);
  CHECK(!s.waiting && !s.waiting_bytes && !s.oldest_ns && s.most_bytes == 1050 && s.batches == 2);
  gate = NULL;
  // From four threads at once, while this one looks at the counts.
  atomic_store(&gone, 0);
  for (int i = 0; i <= THREADS * MANY; i++) atomic_store(&seen[i], 0);
  for (int i = 0; i < THREADS; i++) last_of[i] = 0;
  pthread_t th[THREADS];
  for (uintptr_t i = 0; i < THREADS; i++) CHECK(!pthread_create(&th[i], NULL, puts_many, (void *)i));
  while (atomic_load(&gone) < MANY) { s = xnReleaseStatsGet(&rel); CHECK(s.waiting * 50 == s.waiting_bytes && s.waiting <= s.objects); }
  for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
  xnReleaseWait(&rel);
  CHECK(atomic_load(&gone) == THREADS * MANY && !atomic_load(&order_bad));
  for (int i = 1; i <= THREADS * MANY; i++) CHECK(atomic_load(&seen[i]) == 1);
  s = xnReleaseStatsGet(&rel);
  CHECK(!s.waiting && !s.waiting_bytes && !s.oldest_ns && s.objects == 8 + 2 * THREADS * MANY && s.batches == 2 + THREADS * MANY);
  printf("test_xn_release: ok\n");
  return 0;
}
