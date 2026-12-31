// The counts of XNATIVE_FLT_HIST (frame % 3 phases, unique 64K and 16K pages a frame, top buckets, outcomes) and the lines of XNATIVE_RB_DIAG. CPU
// only; links src/exec/xn_prof.c alone.
#include "xn_prof.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static XnFltHist H;   // ~90 KB: static, as the process instance

static void test_off_by_default(void) {
  // Unset XNATIVE_FLT_HIST / XNATIVE_RB_DIAG: both start off (read once by the xn_prof.c constructor).
  if (getenv("XNATIVE_FLT_HIST") || getenv("XNATIVE_RB_DIAG")) { printf("test_flt_hist: env set, default check skipped\n"); return; }
  CHECK(!g_xn_flt_hist_on);
  CHECK(!g_xn_rb_diag_on);
  g_xn_flt_tls = 0;
  xnFltNote(XN_FLT_F_RB_SYNC | XN_FLT_F_GRANT);
  CHECK(g_xn_flt_tls == 0);   // the note is a no-op while off
  xnFltHistRecord(500, 0x1000, 0x8000000000ull, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_GRANT, 100, 0);
  char line[512];
  xnRbDiagFormat("t", line, sizeof line);
  CHECK(strstr(line, " n=0 logged=0 ") != NULL);   // nothing tallied while off
  xnFltHistReport("t");   // off: prints nothing, must not crash
  xnRbDiagReport("t");
}

static void test_classify(void) {
  CHECK(xnFltClassify(0, XN_FLT_V_BY_HAND) == XN_FLT_O_BY_HAND);
  CHECK(xnFltClassify(XN_FLT_F_TOUCH | XN_FLT_F_GRANT, XN_FLT_V_RETRY) == XN_FLT_O_GRANT);
  CHECK(xnFltClassify(XN_FLT_F_TOUCH, XN_FLT_V_RETRY) == XN_FLT_O_RETRY);
  CHECK(xnFltClassify(0, XN_FLT_V_OTHER) == XN_FLT_O_OTHER);
  CHECK(xnFltClassify(XN_FLT_F_DEFER | XN_FLT_F_GRANT, XN_FLT_V_RETRY) == XN_FLT_O_DEFER);
  CHECK(xnFltClassify(XN_FLT_F_RB_SYNC | XN_FLT_F_DEFER, XN_FLT_V_BY_HAND) == XN_FLT_O_RB_SYNC);
  CHECK(xnFltClassify(XN_FLT_F_RB_EAGER | XN_FLT_F_DISARM, XN_FLT_V_RETRY) == XN_FLT_O_RB_EAGER);
  CHECK(xnFltClassify(XN_FLT_F_DISARM | XN_FLT_F_GRANT, XN_FLT_V_RETRY) == XN_FLT_O_DISARM);
  CHECK(strcmp(xnFltOutcomeName(XN_FLT_O_RB_SYNC), "rb_sync") == 0);
}

static void test_phases_pages(void) {
  xnFltHistInit(&H, 100);
  // Boot faults (< min frame) are skipped.
  xnFltHistAddEx(&H, 99, 0x1, 0x10000, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 10, 0);
  CHECK(H.skipped == 1 && !H.have_frame);
  // Frame 100 (phase 1): 3 faults on one 64K page: two 16K parts (0x0000, 0x4000), one repeat.
  const uint64_t base = 0x8eb1500000ull;
  xnFltHistAddEx(&H, 100, 0xA, base + 0x0000, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1000, 0);
  xnFltHistAddEx(&H, 100, 0xA, base + 0x0010, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 3000, 0);
  xnFltHistAddEx(&H, 100, 0xB, base + 0x4000, 8, XN_FLT_ACC_WR, 1, 1, XN_FLT_O_BY_HAND, 2000, 0);
  // Frame 101 (phase 2): same page again -> unique again in the new frame; plus a second 64K page.
  xnFltHistAddEx(&H, 101, 0xA, base + 0x0000, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_RB_SYNC, 5000000, 0);
  xnFltHistAddEx(&H, 101, 0xC, base + 0x10000, 4, XN_FLT_ACC_UNK, 1, 0, XN_FLT_O_DEFER, 7, 0);
  // A late fault of frame 100 arriving after 101 started: counted in phase 1, page set of the current frame.
  xnFltHistAddEx(&H, 100, 0xA, base + 0x10000, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  // Frame 102 (phase 0): nothing. Frame 103 (phase 1): one fault.
  xnFltHistAddEx(&H, 103, 0xD, base, 2, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_RETRY, 50, 0);

  const XnFltPhase *p0 = &H.ph[0], *p1 = &H.ph[1], *p2 = &H.ph[2];
  CHECK(p0->faults == 0);
  CHECK(p1->faults == 5 && p2->faults == 2);
  CHECK(p1->ns == 1000 + 3000 + 2000 + 1 + 50);
  CHECK(p1->max_ns == 3000 && p2->max_ns == 5000000);
  CHECK(p1->acc[XN_FLT_ACC_RD] == 3 && p1->acc[XN_FLT_ACC_WR] == 2 && p2->acc[XN_FLT_ACC_UNK] == 1);
  CHECK(p1->no_hand == 1 && p2->no_hand == 1 && p1->by_hand == 1);
  CHECK(p1->out[XN_FLT_O_GRANT] == 3 && p1->out[XN_FLT_O_BY_HAND] == 1 && p1->out[XN_FLT_O_RETRY] == 1);
  CHECK(p2->out[XN_FLT_O_RB_SYNC] == 1 && p2->out[XN_FLT_O_DEFER] == 1);
  // Unique pages: f100: 1x64K, 2x16K. f101: 2x64K, 2x16K (base, base+64K); the late f100 fault hits base+64K: already
  // in f101's set -> 0 new. f103: 1x64K 1x16K.
  CHECK(p1->u64k == 1 + 0 + 1);
  CHECK(p1->u16k == 2 + 0 + 1);
  CHECK(p2->u64k == 2 && p2->u16k == 2);
  // Frames per phase over [100, 105]: p0 {102,105}, p1 {100,103}, p2 {101,104}.
  CHECK(xnFltHistFrames(&H, 105, 0) == 2);
  CHECK(xnFltHistFrames(&H, 105, 1) == 2);
  CHECK(xnFltHistFrames(&H, 105, 2) == 2);
  CHECK(xnFltHistFrames(&H, 0, 0) == 1 && xnFltHistFrames(&H, 0, 1) == 2 && xnFltHistFrames(&H, 0, 2) == 1);

  // Buckets: (0xA, rd, va>>26, grant) = 3 (incl. the late one: same 64 MiB bucket), (0xA, rd, rb_sync) = 1, ...
  uint32_t idx[XN_FLT_TOP];
  const uint32_t n = xnFltHistTop(&H, idx, XN_FLT_TOP);
  CHECK(n == 5 && H.nb == 5);
  const XnFltBucket *b = &H.b[idx[0]];
  CHECK(b->rip == 0xA && b->outcome == XN_FLT_O_GRANT && b->count == 3 && b->ns == 4001);
  CHECK(b->ph[0] == 0 && b->ph[1] == 3 && b->ph[2] == 0 && b->sample_va == base && b->width == 4 && b->err == 0);
  for (uint32_t k = 1; k < n; k++) CHECK(H.b[idx[k]].count == 1);

  static char out[8192];
  const size_t len = xnFltHistFormat(&H, 105, "unit", out, sizeof out);
  CHECK(len > 0 && len == strlen(out));
  CHECK(strstr(out, "[FLT_HIST] unit: 3d frames 100..105") != NULL);
  CHECK(strstr(out, "phase=1 frames=2 flt/f=2.5 u64k/f=1.0 u16k/f=1.5") != NULL);
  CHECK(strstr(out, "phase=2 frames=2 flt/f=1.0 u64k/f=1.0 u16k/f=1.0 handler_ms/f=2.500") != NULL);
  CHECK(strstr(out, "top00 rip=0xa rd w=4 va=0x8eb1500000") != NULL);
  CHECK(strstr(out, "n=3 [p0/p1/p2=0/3/0] ms=0.004 avg_us=1.3 touch_us=0.0 out=grant") != NULL);
  {   // Touch hook ns per bucket (avg over the bucket's faults)
    static XnFltHist T;
    xnFltHistInit(&T, 0);
    xnFltHistAddEx(&T, 1, 0xE, 0x8e2ac1b894ull, 4, XN_FLT_ACC_WR, 0, 1, XN_FLT_O_BY_HAND, 30000, 25000);
    xnFltHistAddEx(&T, 1, 0xE, 0x8e2ac1b894ull, 4, XN_FLT_ACC_WR, 0, 1, XN_FLT_O_BY_HAND, 26000, 1000);
    static char o2[4096];
    xnFltHistFormat(&T, 1, "unit", o2, sizeof o2);
    CHECK(T.b[0].touch_ns == 26000 && strstr(o2, "avg_us=28.0 touch_us=13.0 out=by_hand") != NULL);
  }
  // Truncation is safe.
  char tiny[32];
  const size_t tl = xnFltHistFormat(&H, 105, "unit", tiny, sizeof tiny);
  CHECK(tl == sizeof tiny - 1 && tiny[tl] == 0);
}

// Exactly 3 faults a frame, with a burst in phase 2: the pattern of three that the counts must show.
static void test_mod3_burst(void) {
  xnFltHistInit(&H, 100);
  for (uint64_t f = 100; f < 400; f++) {
    const unsigned n = f % 3 == 2 ? 860 : 150;
    for (unsigned i = 0; i < n; i++)
      xnFltHistAddEx(&H, f, f % 3 == 2 ? 0xBEEF : 0x1234, 0x8000000000ull + (uint64_t)(i % 200) * 0x4000, 4,
                   XN_FLT_ACC_WR, 0, 1, XN_FLT_O_BY_HAND, 6000, 0);
  }
  CHECK(xnFltHistFrames(&H, 0, 0) == 100 && xnFltHistFrames(&H, 0, 1) == 100 && xnFltHistFrames(&H, 0, 2) == 100);
  CHECK(H.ph[2].faults == 86000 && H.ph[0].faults == 15000 && H.ph[1].faults == 15000);
  // 200 distinct 16K parts = 50 distinct 64K pages per frame (in every phase: i % 200 spans them all).
  CHECK(H.ph[2].u16k == 200 * 100 && H.ph[2].u64k == 50 * 100);
  CHECK(H.ph[0].u16k == 150 * 100 && H.ph[0].u64k == 38 * 100);   // i < 150: parts 0..149 -> 64K pages 0..37
  uint32_t idx[2];
  CHECK(xnFltHistTop(&H, idx, 2) == 2);
  CHECK(H.b[idx[0]].rip == 0xBEEF && H.b[idx[0]].count == 86000 && H.b[idx[0]].ph[2] == 86000);
  CHECK(H.b[idx[1]].rip == 0x1234 && H.b[idx[1]].ph[0] == 15000 && H.b[idx[1]].ph[1] == 15000);
  static char out[8192];
  xnFltHistFormat(&H, 0, "mod3", out, sizeof out);
  CHECK(strstr(out, "phase=2 frames=100 flt/f=860.0 u64k/f=50.0 u16k/f=200.0 handler_ms/f=5.160") != NULL);
  CHECK(strstr(out, "phase=0 frames=100 flt/f=150.0 u64k/f=38.0 u16k/f=150.0 handler_ms/f=0.900") != NULL);
}

// Page table cap: more distinct 16K parts in a frame than XN_FLT_PAGE_CAP are still counted (sat), never looping.
static void test_page_cap(void) {
  xnFltHistInit(&H, 0);
  const uint32_t N = XN_FLT_PAGE_CAP + 500;
  for (uint32_t i = 0; i < N; i++) xnFltHistAddEx(&H, 3, 1, (uint64_t)i << 16, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  CHECK(H.ph[0].u64k == N && H.ph[0].u16k == N);
  CHECK(H.ph[0].sat == 2 * 500);
  // Next frame starts empty: the same parts are unique again, table usable.
  xnFltHistAddEx(&H, 4, 1, 0, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  CHECK(H.ph[1].u64k == 1 && H.ph[1].u16k == 1 && H.n64 == 1);
}

// More than XN_FLT_BUCKETS distinct keys: Space-Saving keeps the heavy hitters exact enough and marks inherited counts.
static void test_bucket_eviction(void) {
  xnFltHistInit(&H, 0);
  for (int r = 0; r < 50; r++) xnFltHistAddEx(&H, 1, 0x7777, 0x1000, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_RB_SYNC, 10, 0);
  for (uint64_t k = 0; k < 600; k++) xnFltHistAddEx(&H, 1, 0x100000 + k, 0x1000, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  for (int r = 0; r < 20; r++) xnFltHistAddEx(&H, 2, 0x7777, 0x1000, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_RB_SYNC, 10, 0);
  CHECK(H.nb == XN_FLT_BUCKETS);
  CHECK(H.evictions == 600 - (XN_FLT_BUCKETS - 1));
  uint32_t idx[XN_FLT_TOP];
  CHECK(xnFltHistTop(&H, idx, XN_FLT_TOP) == XN_FLT_TOP);
  const XnFltBucket *b = &H.b[idx[0]];
  CHECK(b->rip == 0x7777 && b->count == 70 && b->err == 0 && b->ph[1] == 50 && b->ph[2] == 20 && b->ns == 700);
  for (uint32_t k = 1; k < XN_FLT_TOP; k++) CHECK(H.b[idx[k]].count <= 3);   // churned singletons (count - err == 1)
  uint64_t sum = 0;
  for (uint32_t i = 0; i < H.nb; i++) sum += H.b[i].count - H.b[i].err;
  CHECK(sum <= 670);
  // Distinct outcome / access / 64 MiB bucket split one RIP.
  xnFltHistInit(&H, 0);
  xnFltHistAddEx(&H, 1, 0x9, 0x0, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  xnFltHistAddEx(&H, 1, 0x9, 0x0, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_GRANT, 1, 0);
  xnFltHistAddEx(&H, 1, 0x9, 0x0, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_BY_HAND, 1, 0);
  xnFltHistAddEx(&H, 1, 0x9, 1ull << 26, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  xnFltHistAddEx(&H, 1, 0x9, (1ull << 26) + 0x123, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  CHECK(H.nb == 4);
}

static void test_process_instance(void) {
  xnDiagTestSetOn(1, 1);
  g_xn_flt_tls = 0;
  xnFltNote(XN_FLT_F_GRANT);
  CHECK(g_xn_flt_tls == XN_FLT_F_GRANT);
  g_xn_flt_tls = 0;
  xnFltHistRecord(50, 1, 2, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);   // boot: skipped (min frame 100)
  xnFltHistRecord(150, 1, 2, 4, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_GRANT, 1, 0);
  xnFltHistReport("unit");   // prints once to stderr
  // Slow-readback cap.
  XnRbSlowInfo s = {.ns = 6000000};
  for (int i = 0; i < XN_RB_SLOW_LINES + 6; i++) xnRbSlowEmit(&s);
  char line[512];
  xnRbDiagFormat("unit", line, sizeof line);
  CHECK(strstr(line, "[RB_DIAG] unit: rb_slow(>=5ms) ") != NULL);
  CHECK(strstr(line, "n=70 logged=64 sum_ms=420.0 max_ms=6.00") != NULL);
  xnDiagTestSetOn(0, 0);
}

static void test_rb_slow_format(void) {
  XnRbSlowInfo s = {.frame = 412, .ns = 41230000, .kind = 0, .va = 0x8eb15c0000ull, .bytes = 262144, .fmt = 10,
                    .dim = 2, .w = 256, .h = 256, .mips = 1, .slices = 1, .access = 1, .write_gen = 9,
                    .waited_tk = 1300, .stor_ok = 1, .nitems = 3, .njobs = 1, .rb_bytes = 65536, .scope_flags = 2,
                    .n_gpu = 4};
  char line[640];
  const size_t n = xnRbSlowFormat(&s, line, sizeof line);
  CHECK(n == strlen(line));
  static const char *const want =
      "[RB_SLOW f=412 ms=41.23 kind=sync va=0x8eb15c0000 size=262144 fmt=10 dim=256x256 mips=1 slices=1 access=1 rep=pt "
      "wr_gen=9 waited_tk=1300 items=3 jobs=1 rb_bytes=65536 scope=0x2 parts(cpu/stale/gpu/both)=0/0/4/0 rb_epoch=0]";
  CHECK(strcmp(line, want) == 0);
  CHECK(line[n - 1] == ']');
  s.kind = 1; s.rep = 1;
  xnRbSlowFormat(&s, line, sizeof line);
  CHECK(strstr(line, "kind=shared") && strstr(line, "rep=sl"));
  s.stor_ok = 0;
  xnRbSlowFormat(&s, line, sizeof line);
  CHECK(strstr(line, "rep=nostor") != NULL);
  char tiny[16];
  CHECK(xnRbSlowFormat(&s, tiny, sizeof tiny) == sizeof tiny - 1 && tiny[sizeof tiny - 1] == 0);
}

int main(void) {
  test_off_by_default();
  test_classify();
  test_phases_pages();
  test_mod3_burst();
  test_page_cap();
  test_bucket_eviction();
  test_rb_slow_format();
  test_process_instance();
  if (g_fail) { fprintf(stderr, "test_flt_hist: %d FAILED\n", g_fail); return 1; }
  printf("test_flt_hist: OK\n");
  return 0;
}
