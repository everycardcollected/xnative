// A scene of wake recordings without the game: the real script reader (xn_control.h), the runtime's own tick and writer
// (xnative_waketrace.inc) and the real recorder. Threads make events at a set rate per frame; a frame takes about 2 ms.
//   test_wake_scene <scene> <out dir> <events per frame of the busiest thread>     the log goes to stdout
#define _DARWIN_C_SOURCE
#include "xn_control.h"
#include "xn_waketrace.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// what xnative_run.m has at that point
typedef struct { int unused; } HostRt;
typedef struct Mem Mem;
enum { MEM_PAGE = 65536 };
#define MEM_NONE 0xffffffffu
static uint32_t memPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return MEM_NONE; }
static const void *memPagePin(Mem *m, uint32_t p) { (void)m; (void)p; return NULL; }
static void memPageUnpin(Mem *m, uint32_t p) { (void)m; (void)p; }
static int memCpuOnlyAt(Mem *m, uint64_t va) { (void)m; (void)va; return 0; }
typedef struct { uint64_t title_base; void *glue; Mem *mem; struct { uint64_t entry_va, start_arg; } live_thrs[1]; } XnRuntime;
static _Thread_local void *tls_cpu_ctx;            // no title threads here
static _Thread_local int tls_thr_slot = -1;
static HostRt *m30GlueHostRt(void *g) { return g; }
static int hostRead(HostRt *h, uint64_t va, void *to, uint64_t n) { (void)h; (void)va; (void)to; (void)n; return 1; }
static uint32_t osGetCurrentThreadId(void) { return 0; }
static const char *g_dir;
static bool xnRepoPath(char *out, size_t n, const char *rel) { return snprintf(out, n, "%s/%s", g_dir, strrchr(rel, '/') + 1) < (int)n; }
static _Atomic int g_wrote;
static void rt_log(const char *f, ...) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  va_list ap;
  va_start(ap, f);
  pthread_mutex_lock(&mu);
  vprintf(f, ap);
  putchar('\n');
  fflush(stdout);
  pthread_mutex_unlock(&mu);
  va_end(ap);
  if (strstr(f, "%s %s: ")) atomic_fetch_add(&g_wrote, 1);
}
#include "../../src/app/xnative_waketrace.inc"

static bool cmd(void *user, const XnCtlCmd *c, uint32_t line, uint64_t f3d) {
  (void)f3d;
  if (c->kind == XN_CTL_BAD) { printf("BAD line %u\n", line); *(int *)user = 2; }
  if (c->kind == XN_CTL_HOLD) return false;
  if (c->kind == XN_CTL_QUIT) *(int *)user = 1;
  if (c->kind != XN_CTL_SET) return true;
  if (strcmp(c->name, "WAKE_TRACE") || c->value < 0 || c->value > 100000) { printf("BAD set line %u\n", line); *(int *)user = 2; return false; }
  __atomic_store_n(&g_wt_ask, (uint32_t)c->value, __ATOMIC_RELAXED);   // as g_ctl_switches does
  return true;
}

enum { THREADS = 12 };
static _Atomic uint64_t g_frame;
static _Atomic int g_done, g_stop;
static uint32_t g_rate;
static void *work(void *p) {
  const int k = (int)(intptr_t)p;
  char name[16];
  snprintf(name, sizeof name, "maker %d", k);
  pthread_setname_np(name);
  const uint32_t n = k ? 100 : g_rate;
  XnWtWaker w = {0};
  for (uint64_t f = 1; !atomic_load(&g_stop); f++) {
    while (atomic_load(&g_frame) < f) { if (atomic_load(&g_stop)) return NULL; usleep(50); }
    for (uint32_t i = 0; i < n; i++) if (i & 1) xnWtSignal(XN_WT_EVENT, 1, &w); else xnWtEnd(xnWtBegin(XN_WT_EVENT, 1), XN_WT_EVENT, 1, NULL, true);
    atomic_fetch_add(&g_done, 1);
  }
  return NULL;
}

int main(int argc, char **argv) {
  if (argc != 4) return 2;
  static XnControl ctl;
  static XnRuntime rt;
  g_dir = argv[2];
  g_rate = (uint32_t)atoi(argv[3]);
  pthread_setname_np("present");
  if (!xnCtlOpen(&ctl, argv[1])) return 2;
  pthread_t th[THREADS];
  for (int i = 0; i < THREADS; i++) pthread_create(&th[i], NULL, work, (void *)(intptr_t)i);
  int end = 0, began = 0;
  uint64_t f = 0;
  for (; !end && f < 20000; f++) {                 // rt_tick_input's order: the tools' ticks, then the script
    const bool was = xnWtOn();
    rt_waketrace_tick(&rt, f, f);
    began += !was && xnWtOn();
    xnCtlTick(&ctl, f, cmd, &end);
    atomic_store(&g_done, 0);
    atomic_store(&g_frame, f + 1);
    while (atomic_load(&g_done) < THREADS) usleep(20);
    usleep(1500);
  }
  atomic_store(&g_stop, 1);
  for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
  printf("%s after %llu frames, %d recordings\n", end == 1 ? "quit" : "NO QUIT", (unsigned long long)f, began);
  for (int i = 0; i < 500 && atomic_load(&g_wrote) < began; i++) usleep(10000);
  return end == 1 ? 0 : 1;
}
