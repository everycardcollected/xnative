// The title's threadpool (src/os/os_win32_thread.c): a callback may close its own object, may wait for it once it has let go of it, and callbacks that all wait for one that is still in the
// list get it: the pool grows.
//   test_os_pool              every check
//   test_os_pool_plant N      the same with fault N in the code (8 to 11): it has to fail, or the checks are worth nothing
#define _DARWIN_C_SOURCE 1
#include "../../src/os/os_win32_internal.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef OS_WAIT_PLANT
int os_wait_plant;
#endif
static OsWin32Runtime *rt;
static uint32_t n_ok, n_bad;
#define CHECK(c, ...) do { if (c) n_ok++; else { n_bad++; printf("  FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

typedef struct { OS_HANDLE done, go; OsTpWork *work; OsTpTimer *timer; pthread_mutex_t mu; _Atomic uint32_t ran, freed, once; } Ctx;
static void ctx_init(Ctx *c) {
  memset(c, 0, sizeof *c); pthread_mutex_init(&c->mu, NULL);
  c->done = osCreateEventW(rt, NULL, 0, 0, NULL); c->go = osCreateEventW(rt, NULL, 1, 0, NULL);
}
static void ctx_end(Ctx *c) { osCloseHandle(rt, c->done); osCloseHandle(rt, c->go); pthread_mutex_destroy(&c->mu); }
static void note_free(void *p) { atomic_fetch_add(&((Ctx *)p)->freed, 1u); }
static bool comes(_Atomic uint32_t *v, uint32_t want) { for (int i = 0; i < 2000 && atomic_load(v) < want; i++) usleep(1000); return atomic_load(v) == want; }

// 1. Closes itself
static void close_own_work(OsTpCallbackInstance *inst, void *p, OsTpWork *w) {
  (void)inst; Ctx *c = p;
  osCloseThreadpoolWorkCtx(w, note_free);
  atomic_store(&c->ran, 1u + atomic_load(&c->freed));   // its context is still there: it goes after this callback
  osSetEvent(rt, c->done);
}
static void close_own_timer(OsTpCallbackInstance *inst, void *p, OsTpTimer *t) {
  (void)inst; Ctx *c = p;
  if (atomic_exchange(&c->once, 1u)) return;   // periodic: more may be in the list already, and they still run
  osCloseThreadpoolTimerCtx(t, note_free);
  atomic_store(&c->ran, 1u + atomic_load(&c->freed));
  osSetEvent(rt, c->done);
}
static void self_close(void) {
  static Ctx c, d;
  const OsTpCounts was = osThreadpoolCounts();
  ctx_init(&c);
  OsTpWork *w = osCreateThreadpoolWork(rt, close_own_work, &c);
  osSubmitThreadpoolWork(w);
  CHECK(osWaitForSingleObject(rt, c.done, 2000) == OS_WAIT_OBJECT_0, "work that closes itself never came back");
  CHECK(comes(&c.freed, 1) && atomic_load(&c.ran) == 1, "work: freed %u times, %u", atomic_load(&c.freed), atomic_load(&c.ran));
  ctx_init(&d);
  OsTpTimer *t = osCreateThreadpoolTimer(rt, close_own_timer, &d);
  const OsFileTime now = {0, 0};
  osSetThreadpoolTimer(t, &now, 1, 0);
  CHECK(osWaitForSingleObject(rt, d.done, 2000) == OS_WAIT_OBJECT_0, "a timer that closes itself never came back");
  CHECK(comes(&d.freed, 1) && atomic_load(&d.ran) == 1, "timer: freed %u times, %u", atomic_load(&d.freed), atomic_load(&d.ran));
  const OsTpCounts n = osThreadpoolCounts();
  CHECK(n.made - was.made == 2 && n.run - was.run >= 2 && n.self_close - was.self_close == 2, "counted: %llu made, %llu run, %llu closed themselves", n.made - was.made, n.run - was.run,
        n.self_close - was.self_close);
}

// 2. Lets go of its object, then waits for it and closes it
static void let_go(OsTpCallbackInstance *inst, void *p, OsTpWork *w) {
  Ctx *c = p;
  osDisassociateCurrentThreadFromCallback(inst);
  osDisassociateCurrentThreadFromCallback(inst);   // a second call changes nothing
  osWaitForThreadpoolWorkCallbacks(w, 0);
  osCloseThreadpoolWorkCtx(w, note_free);
  osSetEvent(rt, c->done);
}
static void disassociated(void) {
  static Ctx c; ctx_init(&c);
  osSubmitThreadpoolWork(osCreateThreadpoolWork(rt, let_go, &c));
  CHECK(osWaitForSingleObject(rt, c.done, 2000) == OS_WAIT_OBJECT_0, "a callback that let go of its work waits for itself");
  CHECK(comes(&c.freed, 1), "let go: freed %u times", atomic_load(&c.freed));
}

// 3. Closed from outside while callbacks run and wait in the list: close comes back at once, all of them still run, the context goes last and once
static void needs_lock(OsTpCallbackInstance *inst, void *p, OsTpWork *w) {
  (void)inst; (void)w; Ctx *c = p;
  pthread_mutex_lock(&c->mu); pthread_mutex_unlock(&c->mu);
  if (atomic_load(&c->freed)) atomic_store(&c->once, 1u);
  atomic_fetch_add(&c->ran, 1u);
}
static void close_outside(void) {
  static Ctx c; ctx_init(&c);
  OsTpWork *w = osCreateThreadpoolWork(rt, needs_lock, &c);
  pthread_mutex_lock(&c.mu);
  for (int i = 0; i < 7; i++) osSubmitThreadpoolWork(w);
  usleep(5000);
  osCloseThreadpoolWorkCtx(w, note_free);   // holds what the callbacks need
  CHECK(!atomic_load(&c.freed), "freed under callbacks to come");
  pthread_mutex_unlock(&c.mu);
  CHECK(comes(&c.freed, 1) && atomic_load(&c.ran) == 7 && !atomic_load(&c.once), "closed from outside: %u of 7 ran, freed %u times", atomic_load(&c.ran), atomic_load(&c.freed));
  ctx_end(&c);
}

// 4. Four callbacks on four workers wait for what a fifth does
static void waits(OsTpCallbackInstance *inst, void *p, OsTpWork *w) { (void)inst; (void)w; Ctx *c = p; if (osWaitForSingleObject(rt, c->go, 3000) == OS_WAIT_OBJECT_0) atomic_fetch_add(&c->ran, 1u); }
static void sets(OsTpCallbackInstance *inst, void *p, OsTpWork *w) { (void)inst; (void)w; Ctx *c = p; osSetEvent(rt, c->go); }
static void grows(void) {
  static Ctx c;
  const OsTpCounts was = osThreadpoolCounts();
  ctx_init(&c);
  OsTpWork *w = osCreateThreadpoolWork(rt, waits, &c);
  for (int i = 0; i < 4; i++) osSubmitThreadpoolWork(w);
  OsTpWork *last = osCreateThreadpoolWork(rt, sets, &c);
  osSubmitThreadpoolWork(last);
  osWaitForThreadpoolWorkCallbacks(w, 0);
  CHECK(atomic_load(&c.ran) == 4, "%u of 4 got what the fifth callback sets", atomic_load(&c.ran));
  osWaitForThreadpoolWorkCallbacks(last, 0);
  osCloseThreadpoolWorkCtx(last, NULL);
  osCloseThreadpoolWorkCtx(w, NULL); ctx_end(&c);
  const OsTpCounts n = osThreadpoolCounts();
  CHECK(n.grown > was.grown && n.all_busy_ms > was.all_busy_ms, "counted: %llu workers added", n.grown - was.grown);
}

int main(int argc, char **argv) {
#ifdef OS_WAIT_PLANT
  os_wait_plant = argc > 1 ? atoi(argv[1]) : 8; printf("with fault %d in the code\n", os_wait_plant);
#else
  (void)argc; (void)argv;
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  alarm(60);   // a close that waits for ever ends here
  rt = osWin32Create(NULL);
  self_close(); if (n_bad) goto out;
  disassociated(); if (n_bad) goto out;
  grows(); if (n_bad) goto out;
  close_outside();
out:
  printf("os_pool: %u ok, %u fail\n", n_ok, n_bad);
  if (n_bad) _exit(1);   // workers may hang in the fault that was found
  osWin32Destroy(rt);
  return 0;
}
