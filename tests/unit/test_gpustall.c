// [GPU_STALL] (src/app/xnative_gpustall.c) and what it reads from the ledger. CPU only.
// Built again with -DGPUSTALL_PLANT=1 (reports only while memory is short) and =2 (the ledger never starts its sums anew): both must fail.
#include "xnative_gpustall.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef GPUSTALL_COST
#include "xnative_memguard.h"
#endif

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define HAS(s) do { g_checks++; if (!strstr(b, s)) { g_fail++; fprintf(stderr, "FAIL line %d: no \"%s\" in: %s\n", __LINE__, s, b); } } while (0)
#define GIB (1ull << 30)
#define MS 1000000ull
static XnGpuStallSample at_ms(uint64_t t, uint64_t committed, uint64_t ended, double wired) {
  return (XnGpuStallSample){.t_ns = t * MS, .committed = committed, .ended = ended, .wired = (uint64_t)(wired * (double)GIB), .free = 5 * GIB, .inactive = GIB, .compressed = 2 * GIB};
}
static const XnLedgerResidWatch none;

static void stuck_and_moved(void) {
  XnGpuStall g = {0};
  XnGpuStallSample s;
  char b[1600];
  int stuck = 0, moved = 0;
  // Busy, each sample a ticket further; then nothing to do; then new work: never stuck, and the idle time does not count.
  for (uint64_t t = 1000; t < 2000; t += 50) { s = at_ms(t, t / 50 + 3, t / 50, 20); CHECK(xnGpuStallStep(&g, &s) == XN_GS_NONE); }
  for (uint64_t t = 2000; t < 4000; t += 50) { s = at_ms(t, 60, 60, 20); CHECK(xnGpuStallStep(&g, &s) == XN_GS_NONE); }
  // Committed right after the sample at 3950: ticket 61 stays, with 5 GiB free (the memory guard says nothing then). Wired drops.
  for (uint64_t t = 4000; t < 4900; t += 50) {
    s = at_ms(t, 61 + (t - 4000) / 100, 60, t < 4100 ? 20 : t < 4600 ? 12 : 19);
    s.swapouts = t >= 4500 ? 7 : 0;
    const XnGpuStallEvent e = xnGpuStallStep(&g, &s);
    if (e == XN_GS_STUCK) {
      stuck++;
      CHECK(t == 4200);   // 250 ms after 3950
      CHECK(g.stuck == 61);
      XnLedgerResidWatch w = {.running_since = {[XN_LEDGER_BUCKET_STATIC] = 4150 * MS}};
      w.last[XN_LEDGER_BUCKET_STATIC] = (XnLedgerResidRec){.start_ns = 3900 * MS, .end_ns = 3901 * MS, .n_live = 5200};
      xnGpuStallStuckText(&g, &w, 1, b, sizeof b);
      HAS("ticket=61 no ticket finished for 250 ms: behind it=2, committed meanwhile=3");
      HAS("then(wired=20.00 "); HAS("now(wired=12.00 "); HAS("wired_min=12.00GB"); HAS("static_request=running for 50ms last(ended=-299ms took=1.0ms entries=5200)");
      xnGpuStallStuckText(&g, &none, 0, b, sizeof b);
      HAS("static_request=none running last=unknown");
    } else CHECK(e == XN_GS_NONE);   // one line for one ticket
  }
  s = at_ms(5000, 75, 70, 19.5);   // a sample came 50 ms late
  s.swapouts = 9;
  if (xnGpuStallStep(&g, &s) == XN_GS_MOVED) moved++;
  XnLedgerResidWatch w = {0};
  w.last[XN_LEDGER_BUCKET_STATIC] = (XnLedgerResidRec){.start_ns = 4150 * MS, .end_ns = 4960 * MS};
  xnGpuStallMovedText(&g, &w, 1, b, sizeof b);
  HAS("ticket=61 finished after 1050 ms: finished=10 committed meanwhile=15"); HAS("wired_min=12.00GB"); HAS("swapped=9 out, 0 in");
  HAS("sample_gap_max=150ms"); HAS("last(ended=-40ms took=810.0ms");
  CHECK(stuck == 1 && moved == 1);
  // The next one is reported on its own, and a stall that ends in front of the limit is not.
  for (uint64_t t = 5050; t < 5250; t += 50) { s = at_ms(t, 75, 70, 19); CHECK(xnGpuStallStep(&g, &s) == XN_GS_NONE); }
  s = at_ms(5249, 75, 71, 19); CHECK(xnGpuStallStep(&g, &s) == XN_GS_NONE);
  for (uint64_t t = 5300; t < 5600; t += 50) { s = at_ms(t, 75, 71, 19); stuck += xnGpuStallStep(&g, &s) == XN_GS_STUCK; }
  CHECK(stuck == 2 && g.stuck == 72);
  s = at_ms(5600, 75, 75, 0);   // memory could not be read
  CHECK(xnGpuStallStep(&g, &s) == XN_GS_MOVED);
  xnGpuStallMovedText(&g, &none, 1, b, sizeof b);
  HAS("now=unread"); HAS("last=never");
  char tiny[16];
  CHECK(xnGpuStallMovedText(&g, &none, 1, tiny, sizeof tiny) == sizeof tiny - 1 && strlen(tiny) == sizeof tiny - 1);
}

static uint32_t g_nap_us;
static void *m_retain(void *ctx, uint32_t bk) { (void)ctx; return (void *)(uintptr_t)(bk + 1); }
static void m_request(void *set) { if (set == (void *)(uintptr_t)(XN_LEDGER_BUCKET_STATIC + 1) && g_nap_us) usleep(g_nap_us); }
static XnLedgerClass of_bucket(uint32_t bk) {
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) if ((uint32_t)xnLedgerClassBucket((XnLedgerClass)c) == bk) return (XnLedgerClass)c;
  return XN_LEDGER_EXEC_MISC;
}
static void *timer_request(void *l) { (void)xnLedgerTryRequestResidency(l); return NULL; }
static void *many_requests(void *l) { for (int i = 0; i < 2000; i++) (void)xnLedgerTryRequestResidency(l); return NULL; }
static void m_slow_commit(void *ctx, uint32_t bk) { (void)bk; usleep(*(uint32_t *)ctx); }
static void *slow_commit(void *l) { xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP); return NULL; }

static void requests(void) {
  static char a[8];
  pthread_t many[4];
  uint32_t commit_us = 0;
  char b[1600];
  XnLedgerBackend be = {.ctx = &commit_us, .commit = m_slow_commit};
  XnLedgerResidencyOps ops = {.retain = m_retain, .request_release = m_request, .on_commit = 0};
  XnLedger *l = xnLedgerCreate(&be, 0);
  xnLedgerSetResidencyOps(l, &ops);
  const XnLedgerClass st = of_bucket(XN_LEDGER_BUCKET_STATIC);
  XnLedgerResidWatch w = {0};
  CHECK(xnLedgerResidWatch(l, &w) == 1 && w.slow_total == 0 && !w.last[XN_LEDGER_BUCKET_STATIC].end_ns);
  for (int i = 0; i < 3; i++) xnLedgerAdd(l, &a[i], st, 1u << 20, 1);
  xnLedgerRemove(l, &a[2]);                       // left before its commit
  xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP);
  CHECK(xnLedgerTryRequestResidency(l) == 1);     // the quick one
  CHECK(xnLedgerResidWatch(l, &w) == 1);
  const XnLedgerResidRec q = w.last[XN_LEDGER_BUCKET_STATIC];
  CHECK(q.added_n == 2 && q.added_bytes == 2u << 20 && q.removed_n == 1 && q.commits == 1 && q.rm_only_commits == 0 && q.n_live == 2 && !q.prev_end_ns);
  xnLedgerRemove(l, &a[0]);
  xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP);
  XnGpuStall g = {0};
  XnGpuStallSample s = {.t_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), .committed = 12, .ended = 10, .wired = 20 * GIB, .free = GIB};
  (void)xnGpuStallStep(&g, &s);
  g_nap_us = 60000;
  pthread_t t;
  pthread_create(&t, NULL, timer_request, l);
  usleep(30000);
  CHECK(xnLedgerResidWatch(l, &w) == 1 && w.running_since[XN_LEDGER_BUCKET_STATIC] != 0 && !w.running_since[XN_LEDGER_BUCKET_DYNAMIC]);   // seen while it runs, without waiting
  pthread_join(t, NULL);
  CHECK(xnLedgerResidWatch(l, &w) == 1 && w.running_since[XN_LEDGER_BUCKET_STATIC] == 0 && w.slow_total == 1);
  const XnLedgerResidRec *r = &w.slow[0];
  CHECK(r->end_ns - r->start_ns >= 60 * MS && r->prev_end_ns == q.end_ns && w.quiet[0].end_ns == q.end_ns);
  CHECK(r->added_n == 0 && r->removed_n == 1 && r->removed_bytes == 1u << 20 && r->commits == 1 && r->rm_only_commits == 1 && r->n_live == 1);
  s = (XnGpuStallSample){.t_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), .committed = 15, .ended = 10, .wired = 18 * GIB, .free = GIB};
  (void)xnGpuStallStep(&g, &s);
  xnGpuStallRequestText(&g, r, &w.quiet[0], b, sizeof b);
  HAS("set=static path=timer"); HAS("entries=1 since_last_request="); HAS("listed=+0/0.0MiB -1/1.0MiB commits=1 removal_only=1 start(finished=10 ");
  HAS("unfinished=2)"); HAS("unfinished=5)"); HAS("committed meanwhile=3"); HAS("before(wired=20.00 "); HAS("after(wired=18.00 "); HAS("last quick one: ended=-"); HAS("listed=+2/2.0MiB -1/1.0MiB commits=1 removal_only=0");
  const XnGpuStall empty = {0};
  xnGpuStallRequestText(&empty, r, &none.quiet[0], b, sizeof b);
  HAS("start=n/a end=n/a before=n/a after=n/a | last quick one: none");
  // A request that hangs: named once while it runs, in both sets.
  static XnGpuStall h;
  XnLedgerResidWatch hw = {.running_since = {[XN_LEDGER_BUCKET_STATIC] = 1010 * MS}};
  int told = 0;
  for (uint64_t ms = 1000; ms < 9000; ms += 50) {
    const XnGpuStallSample x = at_ms(ms, 24, 1, 20);
    (void)xnGpuStallStep(&h, &x);
    if (!xnGpuStallRunning(&h, &hw, XN_LEDGER_BUCKET_STATIC)) continue;
    told++;
    CHECK(ms == 1300);
    xnGpuStallRunningText(&h, &hw, 1, XN_LEDGER_BUCKET_STATIC, b, sizeof b);
    HAS("set=static not ended after 290 ms up_ms=1010.. start(finished=1 "); HAS("static_request=running for 290ms");
  }
  CHECK(told == 1 && !xnGpuStallRunning(&h, &hw, XN_LEDGER_BUCKET_DYNAMIC));
  // A slow set commit holds the ledger's lock: the watcher does not wait for it, and sees it.
  g_nap_us = 0;
  commit_us = 200000;
  xnLedgerAdd(l, &a[3], st, 1, 1);
  pthread_create(&t, NULL, slow_commit, l);
  usleep(50000);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  CHECK(xnLedgerResidWatch(l, &w) == 1 && w.set_commit_since != 0 && w.slow_total == 1);
  CHECK(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 50 * MS);
  pthread_join(t, NULL);
  CHECK(xnLedgerResidWatch(l, &w) == 1 && w.set_commit_since == 0);
  commit_us = 0;
  // Read while requests end: never a mix of two (for the thread checker as well).
  for (int i = 0; i < 4; i++) pthread_create(&many[i], NULL, many_requests, l);
  int read = 0;
  for (int i = 0; i < 20000; i++) {
    if (!xnLedgerResidWatch(l, &w)) continue;
    read++;
    const XnLedgerResidRec *x = &w.last[XN_LEDGER_BUCKET_STATIC];
    if (x->bucket != XN_LEDGER_BUCKET_STATIC || x->end_ns < x->start_ns) { CHECK(!"a torn record"); break; }
  }
  for (int i = 0; i < 4; i++) pthread_join(many[i], NULL);
  CHECK(read > 0);
  xnLedgerDestroy(l);
}

int main(void) {
#ifdef GPUSTALL_COST
  XnLedgerBackend be = {0};
  XnLedger *l = xnLedgerCreate(&be, 0);
  static XnGpuStall g;
  XnLedgerResidWatch w = {0};
  const int n = 20000;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (int i = 0; i < n; i++) {
    XnVmStats vm;
    (void)xnMemGuardVmStats(&vm);
    (void)xnLedgerResidWatch(l, &w);
    const XnGpuStallSample s = {.t_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), .committed = (uint64_t)i + 2, .ended = (uint64_t)i, .wired = vm.wired_bytes};
    (void)xnGpuStallStep(&g, &s);
  }
  printf("test_gpustall: one tick without a line: %.2f us\n", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e3 / n);
  xnLedgerDestroy(l);
#endif
  stuck_and_moved();
  requests();
  printf("test_gpustall: %d checks, %d failures\n", g_checks, g_fail);
  return g_fail != 0;
}
