// The wake trace recorder on the runtime's real event, semaphore and lock code (os_win32_thread.c, win32_sync.c).
//   test_waketrace <out.bin>      checks the edges, then records a small pipeline whose answer test_wake_report.py knows
//   test_waketrace --cost         what one event costs, on and off
#include "host_int.h"
#include "os_win32_io.h"
#include "xn_waketrace.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void spin(double ms) { const uint64_t t = now(); while (now() - t < (uint64_t)(ms * 1e6)) {} }

// win32_sync.c without a title: guest addresses are host addresses
static HostRt g_rt;
static OsWin32Runtime *g_os;
static void *mem_begin(void *c, uint64_t va, uint64_t n, uint32_t a, uint64_t *bad) { (void)c; (void)n; (void)a; (void)bad; return (void *)(uintptr_t)va; }
static void mem_end(void *c, uint64_t va, uint64_t n) { (void)c; (void)va; (void)n; }
static _Atomic uint32_t g_tid = 1;
static uint64_t call(const char *name, uint64_t a, uint64_t b, uint64_t c2, uint64_t d) {
  static _Thread_local HostThread t;
  if (!t.tid) t = (HostThread){.rt = &g_rt, .tid = atomic_fetch_add(&g_tid, 1)};
  HostRegs r = {0};
  r.gpr[1] = a; r.gpr[2] = b; r.gpr[8] = c2; r.gpr[9] = d;
  HostCall c = {.rt = &g_rt, .t = &t, .r = &r, .st = HOST_RET};
  for (const HostDef *f = host_sync_defs; f->name; f++) if (!strcmp(f->name, name)) { f->fn(&c); return r.gpr[0]; }
  printf("FAIL: no %s\n", name);
  exit(1);
}

typedef struct { uint64_t lock; double hold; _Atomic int ready; const char *take, *drop; } Job;

// The holder takes a lock, lets the waiter run into it, and lets go.
static void *holder(void *p) {
  Job *j = p;
  pthread_setname_np("holder");
  call(j->take, j->lock, 0, 0, 0);
  atomic_store(&j->ready, 1);
  spin(j->hold);
  call(j->drop, j->lock, 0, 0, 0);
  return NULL;
}
static void lock_case(const char *take, const char *drop, uint64_t lock) {
  Job j = {.lock = lock, .hold = 20, .take = take, .drop = drop};
  pthread_t th;
  pthread_create(&th, NULL, holder, &j);
  while (!atomic_load(&j.ready)) {}
  call(take, lock, 0, 0, 0);
  call(drop, lock, 0, 0, 0);
  pthread_join(th, NULL);
}

static uint64_t g_cs[8], g_srw, g_cv, g_mtx[16];
static void *cv_waker(void *p) {
  pthread_setname_np("cv waker");
  usleep(20000);
  call("AcquireSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
  *(int *)p = 1;
  call("ReleaseSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
  call("WakeConditionVariable", (uint64_t)(uintptr_t)&g_cv, 0, 0, 0);
  return NULL;
}
static OS_HANDLE g_ev, g_sem, g_all[2];
static void *ev_setter(void *p) {
  pthread_setname_np(p);
  usleep(20000);
  if (!strcmp(p, "first")) osSetEvent(g_os, g_all[0]);
  else if (!strcmp(p, "second")) { usleep(40000); osSetEvent(g_os, g_all[1]); }
  else if (!strcmp(p, "releaser")) osReleaseSemaphore(g_os, g_sem, 2, NULL);
  else osSetEvent(g_os, g_ev);
  return NULL;
}
static void with(void *(*fn)(void *), void *arg, pthread_t *th) { pthread_create(th, NULL, fn, arg); }

// The pipeline. Each frame main hands the worker a job and waits for its answer; the worker works 2 ms and needs a
// lock. In every 8th frame another thread holds the lock for 8 ms: only a walk through two edges can name it. Every
// frame then waits for a fence behind 3 ms of pretended GPU work, committed by the worker.
static OS_HANDLE g_work, g_done, g_grab, g_grabbed, g_fence;
static _Atomic uint64_t g_commit;
static _Atomic int g_quit;
static void *grabber(void *p) {
  (void)p;
  pthread_setname_np("grabber");
  for (;;) {
    osWaitForSingleObject(g_os, g_grab, OS_INFINITE);
    if (atomic_load(&g_quit)) return NULL;
    call("AcquireSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
    osSetEvent(g_os, g_grabbed);
    spin(8);
    call("ReleaseSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
  }
}
static void *gpu(void *p) {
  (void)p;
  pthread_setname_np("completion");
  for (uint64_t k = 1;; k++) {
    while (atomic_load(&g_commit) < k) { if (atomic_load(&g_quit)) return NULL; usleep(20); }
    const uint64_t t0 = now();
    spin(3);
    xnWtMark(XN_WT_GPU, k, 0, t0, now());
    xnWtMark(XN_WT_DUE, k, 0, 0, 0);
    osSetEvent(g_os, g_fence);
  }
}
static void *worker(void *p) {
  (void)p;
  pthread_setname_np("worker");
  for (uint64_t k = 1;; k++) {
    osWaitForSingleObject(g_os, g_work, OS_INFINITE);
    if (atomic_load(&g_quit)) return NULL;
    spin(2);
    call("AcquireSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
    call("ReleaseSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
    xnWtMark(XN_WT_COMMIT, k, 0, 0, 0);
    atomic_store(&g_commit, k);
    osSetEvent(g_os, g_done);
  }
}

static bool save(const char *path, XnWtTotals *n) {
  xnWtStop();
  return xnWtWrite(path, n);
}
static void *one_event(void *p) {
  (void)p;
  XnWtWaker w;
  for (int i = 0; i < 3; i++) xnWtSignal(XN_WT_EVENT, 1, &w);
  return NULL;
}

static void cost(void) {
  const int n = 2000000;
  XnWtWaker w = {0};
  uint64_t t = now();
  for (int i = 0; i < n; i++) { xnWtSignal(XN_WT_EVENT, 1, &w); __asm__ volatile("" ::: "memory"); }
  const double off = (double)(now() - t) / n;
  uint64_t lock = 0;
  const uint64_t l = (uint64_t)(uintptr_t)&lock;
  t = now();
  for (int i = 0; i < n / 4; i++) { call("AcquireSRWLockExclusive", l, 0, 0, 0); call("ReleaseSRWLockExclusive", l, 0, 0, 0); }
  const double lock_off = (double)(now() - t) / (n / 4);
  xnWtStart(NULL);
  xnWtSignal(XN_WT_EVENT, 1, &w);
  t = now();
  for (int i = 0; i < n; i++) xnWtSignal(XN_WT_EVENT, 1, &w);
  const double sig = (double)(now() - t) / n;
  t = now();
  for (int i = 0; i < n; i++) xnWtEnd(xnWtBegin(XN_WT_EVENT, 1), XN_WT_EVENT, 1, &w, false);
  const double wait = (double)(now() - t) / n;
  t = now();
  for (int i = 0; i < n; i++) xnWtSignal(XN_WT_MEM_LOCK, 0, &w);
  const double stamp = (double)(now() - t) / n;
  t = now();
  for (int i = 0; i < n; i++) xnWtEnd(xnWtBegin(XN_WT_MEM_LOCK, 0), XN_WT_MEM_LOCK, 0, &w, false);
  const double ours = (double)(now() - t) / n;
  t = now();
  for (int i = 0; i < n / 4; i++) { call("AcquireSRWLockExclusive", l, 0, 0, 0); call("ReleaseSRWLockExclusive", l, 0, 0, 0); }
  const double lock_on = (double)(now() - t) / (n / 4);
  uint64_t g[16] = {[4] = 0x5000, [12] = 0x10a330 + 0x1000, [5] = 0x10a330 + 0x1000, [13] = 1ull << 55, [15] = 0x5028, [6] = 7, [7] = 0x9000};
  xnWtStop();
  xnWtWrite("/dev/null", NULL);
  t = now();
  for (int i = 0; i < n; i++) { if (xnWtOn() && xnWtPoll(g, 0)) xnWtPolled(); __asm__ volatile("" ::: "memory"); }
  const double poll_off = (double)(now() - t) / n;
  const XnWtHost host = {.title = 0x1000};
  xnWtStart(&host);
  t = now();
  for (int i = 0; i < n; i++) { if (xnWtOn() && xnWtPoll(g, 0)) xnWtPolled(); __asm__ volatile("" ::: "memory"); }
  const double poll_on = (double)(now() - t) / n;
  g[12] = 0;
  t = now();
  for (int i = 0; i < n; i++) { if (xnWtOn() && xnWtPoll(g, 0)) xnWtPolled(); __asm__ volatile("" ::: "memory"); }
  const double poll_other = (double)(now() - t) / n;
  t = now();
  for (int i = 0; i < n; i++) xnWtRelease(1, g, 1);
  const double release = (double)(now() - t) / n;
  xnWtStop();
  printf("cost of each Sleep(0) or Sleep(1) of the title: off %.2f ns; on, in the fence loop %.1f ns, elsewhere %.1f ns; a fence released, on, %.1f ns\n",
         poll_off, poll_on, poll_other, release);
  printf("cost per event: off %.2f ns; on, a signal %.1f ns, a wait %.1f ns (without reading title addresses), "
         "a stamp of our own locks %.1f ns, a brief wait of theirs %.1f ns; "
         "a lock nobody waits for: %.1f ns off, %.1f ns on\n", off, sig, wait, stamp, ours, lock_off, lock_on);
}

int main(int argc, char **argv) {
  g_rt.o.mem = (OsMemOps){.hostBegin = mem_begin, .hostEnd = mem_end};
  hostSyncInit(&g_rt);
  if (argc == 2 && !strcmp(argv[1], "--cost")) { cost(); return 0; }
  if (argc != 2) return 2;
  char path[1024];
  XnWtTotals n = {0};
  OsWin32Config cfg = {0};
  g_os = osWin32Create(&cfg);
  CHECK(g_os);
  pthread_setname_np("main");

  // 1. One of each, on this thread, in this order: test_wake_report.py checks kind, waker and length.
  CHECK(!xnWtOn() && xnWtStart(NULL) && xnWtOn());
  CHECK(!xnWtStart(NULL));                         // one at a time
  pthread_t th, th2;
  g_ev = osCreateEventW(g_os, NULL, 0, 0, NULL);
  g_sem = osCreateSemaphoreW(g_os, NULL, 0, 8, NULL);
  for (int i = 0; i < 2; i++) g_all[i] = osCreateEventW(g_os, NULL, 1, 0, NULL);
  osSetEvent(g_os, g_ev);                          // already set: does not block, leaves nothing behind
  CHECK(osWaitForSingleObject(g_os, g_ev, OS_INFINITE) == OS_WAIT_OBJECT_0);
  with(ev_setter, "setter", &th);
  CHECK(osWaitForSingleObject(g_os, g_ev, OS_INFINITE) == OS_WAIT_OBJECT_0);
  pthread_join(th, NULL);
  with(ev_setter, "releaser", &th);
  CHECK(osWaitForSingleObject(g_os, g_sem, OS_INFINITE) == OS_WAIT_OBJECT_0);
  pthread_join(th, NULL);
  with(ev_setter, "first", &th);
  with(ev_setter, "second", &th2);                 // wait for all: the last one is the waker
  CHECK(osWaitForMultipleObjects(g_os, 2, g_all, 1, OS_INFINITE) == OS_WAIT_OBJECT_0);
  pthread_join(th, NULL);
  pthread_join(th2, NULL);
  CHECK(osWaitForSingleObject(g_os, g_ev, 5) == OS_WAIT_TIMEOUT);
  lock_case("AcquireSRWLockExclusive", "ReleaseSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw);
  call("InitializeCriticalSection", (uint64_t)(uintptr_t)g_cs, 0, 0, 0);
  lock_case("EnterCriticalSection", "LeaveCriticalSection", (uint64_t)(uintptr_t)g_cs);
  lock_case("_Mtx_lock", "_Mtx_unlock", (uint64_t)(uintptr_t)g_mtx);
  int flag = 0;
  with(cv_waker, &flag, &th);
  call("AcquireSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
  while (!flag) call("SleepConditionVariableSRW", (uint64_t)(uintptr_t)&g_cv, (uint64_t)(uintptr_t)&g_srw, 0xffffffffu, 0);
  call("ReleaseSRWLockExclusive", (uint64_t)(uintptr_t)&g_srw, 0, 0, 0);
  pthread_join(th, NULL);
  call("Sleep", 4, 0, 0, 0);
  snprintf(path, sizeof path, "%s.kinds", argv[1]);
  CHECK(save(path, &n) && n.events && !n.lost && !n.dropped && !n.no_ring);
  CHECK(!xnWtOn() && !xnWtWrite(path, NULL));   // nothing left to write

  // 2. A ring that overflows keeps its newest and counts the rest.
  CHECK(xnWtStart(NULL));
  XnWtWaker w;
  for (int i = 0; i < XN_WT_EVENTS + 1000; i++) xnWtSignal(XN_WT_EVENT, (uint64_t)i, &w);
  snprintf(path, sizeof path, "%s.lost", argv[1]);
  CHECK(save(path, &n) && n.lost == 1000 && n.events == XN_WT_EVENTS);

  // 3. The pipeline.
  OS_HANDLE *const h[] = {&g_work, &g_done, &g_grab, &g_grabbed, &g_fence};
  for (int i = 0; i < 5; i++) *h[i] = osCreateEventW(g_os, NULL, 0, 0, NULL);
  pthread_t tw, tg, tp;
  with(worker, NULL, &tw);
  with(grabber, NULL, &tg);
  with(gpu, NULL, &tp);
  usleep(20000);                                   // they are asleep when the recording begins: EARLY waits
  CHECK(xnWtStart(NULL));
  xnWtMark(XN_WT_PRESENT, 0, 0, 0, 0);
  for (uint32_t f = 1; f <= 64; f++) {
    if (f % 8 == 0) { osSetEvent(g_os, g_grab); osWaitForSingleObject(g_os, g_grabbed, OS_INFINITE); }
    osSetEvent(g_os, g_work);
    osWaitForSingleObject(g_os, g_done, OS_INFINITE);
    osWaitForSingleObject(g_os, g_fence, OS_INFINITE);
    spin(1);
    xnWtMark(XN_WT_PRESENT, f, f, 0, 0);
  }
  CHECK(save(argv[1], &n) && !n.lost);
  atomic_store(&g_quit, 1);
  osSetEvent(g_os, g_work);
  osSetEvent(g_os, g_grab);
  pthread_join(tw, NULL);
  pthread_join(tg, NULL);
  pthread_join(tp, NULL);
  // 4. More threads than rings: the file says how many events it does not hold.
  CHECK(xnWtStart(NULL));
  const uint32_t before = n.threads + 16;          // at most this many threads have a ring by now
  for (int i = 0; i < XN_WT_THREADS + 10; i++) { pthread_create(&th, NULL, one_event, NULL); pthread_join(th, NULL); }
  snprintf(path, sizeof path, "%s.many", argv[1]);
  CHECK(save(path, &n) && n.no_ring >= 10 && n.no_ring <= 10 + before && n.dropped == 3ull * n.no_ring && n.events == 3ull * n.threads);
  printf("%s waketrace recorder\n", fails ? "FAIL" : "PASS");
  return fails != 0;
}
