// Src/exec/exec_p2_sched.h (XNATIVE_P2_TIMELINE math, the completion watermark) against brute-force oracles.
// Pure CPU.
//   test_p2_sched          all checks; prints PASS and exits 0
//   test_p2_sched --neg    runs each check against a deliberately broken variant (the mutant must be caught);
//                          prints "NEG CONTROL DETECTED n/n" and exits 1 when every mutant is caught
#include "exec_p2_sched.h"
#include <math.h>
#include <stdio.h>

static int g_fail, g_quiet, g_mut;
#define CHECK(c, ...) do { if (!(c)) { if (!g_quiet) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } g_fail++; } } while (0)
static uint64_t g_rng;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)g_rng; }

// mutants (--neg) 1 overlap sums lengths; 2 median returns the mean; 3 timeline drops the newest pending record on overflow; 4 done watermark
// advances non-contiguously (CAS-max on out-of-order completion); 5 deferred abandon raises GPU event while earlier P2 is still in flight; 6 failed
// P2 raises to dval instead of contiguous (could take the GPU event back when a higher P2 has completed).
enum { NMUT = 6 };
static double overlap_m(const XnTlRing *r, double ps, double pe, uint64_t *t0, uint64_t *t1) {
  if (g_mut != 1) return xn_tl_overlap(r, ps, pe, t0, t1);
  double sum = 0.0;
  for (uint32_t i = 0; i < r->n; i++) {
    double a = r->iv[i].s > ps ? r->iv[i].s : ps, b = r->iv[i].e < pe ? r->iv[i].e : pe;
    if (b > a) sum += b - a;
  }
  *t0 = *t1 = 0;
  return sum;
}
static double median_m(const XnTlStat *st) { return g_mut == 2 ? xn_tl_stat_mean(st) : xn_tl_stat_median(st); }
static uint64_t done_complete_m(XnP2DoneTracker *tr, uint64_t dval, int need_gpu_raise, uint64_t *raise_to) {
  if (g_mut == 4) {
    if (raise_to) *raise_to = need_gpu_raise ? dval : 0u;
    if (dval > tr->contiguous) tr->contiguous = dval;   // mutant: non-contiguous CAS-max
    return tr->contiguous;
  }
  if (g_mut == 5 && need_gpu_raise && dval > tr->contiguous + 1u) {
    uint64_t r = xn_p2_done_complete(tr, dval, need_gpu_raise, raise_to);
    if (raise_to) *raise_to = dval;   // mutant: raises immediately before earlier P2 finishes
    return r;
  }
  uint64_t r = xn_p2_done_complete(tr, dval, need_gpu_raise, raise_to);
  if (g_mut == 6 && need_gpu_raise && raise_to && *raise_to > dval) *raise_to = dval;   // mutant: regresses below contiguous
  return r;
}

// timeline math
static void test_overlap(void) {
  for (int round = 0; round < 3000; round++) {
    XnTlRing r;
    memset(&r, 0, sizeof r);
    const uint32_t n = rnd() % 40u;
    static uint8_t cov[4000];
    memset(cov, 0, sizeof cov);
    int ps = (int)(rnd() % 3000u), pe = ps + (int)(rnd() % 1000u);
    uint64_t want_t0 = 0, want_t1 = 0;
    for (uint32_t i = 0; i < n; i++) {
      const int a = 1 + (int)(rnd() % 3800u), len = (int)(rnd() % 300u);
      const uint64_t t = 100u + rnd() % 1000u;
      xn_tl_ring_push(&r, t, a * 1e-4, (a + len) * 1e-4);
      for (int x = a; x < a + len && x < 4000; x++) if (x >= ps && x < pe) cov[x] = 1;
      if (len > 0 && pe > ps && a < pe && a + len > ps) { if (!want_t0 || t < want_t0) want_t0 = t; if (t > want_t1) want_t1 = t; }
    }
    int c = 0;
    for (int x = 0; x < 4000; x++) c += cov[x];
    uint64_t t0, t1;
    const double o = overlap_m(&r, ps * 1e-4, pe * 1e-4, &t0, &t1);
    CHECK(fabs(o - c * 1e-4) < 1e-9, "overlap %.6f oracle %.6f", o, c * 1e-4);
    if (g_mut != 1) CHECK(t0 == want_t0 && t1 == want_t1, "overlap tickets %llu..%llu want %llu..%llu",
                          (unsigned long long)t0, (unsigned long long)t1, (unsigned long long)want_t0,
                          (unsigned long long)want_t1);
  }
  // ring wrap: only the newest XN_P2TL_RING spans remain
  XnTlRing r;
  memset(&r, 0, sizeof r);
  for (uint32_t i = 0; i < XN_P2TL_RING + 10u; i++) xn_tl_ring_push(&r, i + 1u, i + 1.0, i + 1.5);
  uint64_t t0, t1;
  CHECK(r.n == XN_P2TL_RING && fabs(overlap_m(&r, 0.0, 11.0, &t0, &t1)) < 1e-12 && fabs(overlap_m(&r, 0.0, 11.25, &t0, &t1) - 0.25) < 1e-12, "oldest spans evicted");
  CHECK(fabs(overlap_m(&r, 0.0, 1e9, &t0, &t1) - 0.5 * XN_P2TL_RING) < 1e-6, "all newest spans");
}
static int dcmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static void test_stats(void) {
  for (int round = 0; round < 200; round++) {
    XnTlStat st;
    memset(&st, 0, sizeof st);
    const uint32_t n = 1u + rnd() % 900u;
    double v[900], sum = 0.0;
    for (uint32_t i = 0; i < n; i++) {
      v[i] = (rnd() % 100000u) * 1e-3 * (i % 7u == 0u ? 5.0 : 1.0);
      xn_tl_stat_add(&st, v[i]);
      sum += v[i];
    }
    xn_tl_stat_add(&st, -1.0);   // absent: ignored
    qsort(v, n, sizeof v[0], dcmp);
    const double med = (n & 1u) ? v[n / 2u] : 0.5 * (v[n / 2u - 1u] + v[n / 2u]);
    CHECK(fabs(median_m(&st) - med) < 1e-9, "median %.6f want %.6f", median_m(&st), med);
    CHECK(fabs(xn_tl_stat_mean(&st) - sum / n) < 1e-9 && st.count == n, "mean");
    xn_tl_stat_free(&st);
  }
  XnTlStat e;
  memset(&e, 0, sizeof e);
  CHECK(xn_tl_stat_median(&e) < 0.0 && xn_tl_stat_mean(&e) < 0.0, "empty stats are absent (-1)");
}
// Timeline: every P2 record is emitted exactly once, in completion order, with the overlap of every hw0 span that
// arrived before it was final; summary counts match.
typedef struct { uint32_t n; uint64_t frames[256]; double ovl[256]; } Sink;
static void sink_emit(void *ctx, const char *line) {
  Sink *k = (Sink *)ctx;
  unsigned long long fr = 0;
  double ov = -1.0;
  const char *p = strstr(line, " frame="), *q = strstr(line, " hw0_ovl_ms=");
  if (p) sscanf(p, " frame=%llu", &fr);
  if (q) sscanf(q, " hw0_ovl_ms=%lf", &ov);
  if (k->n < 256u) { k->frames[k->n] = fr; k->ovl[k->n] = ov; }
  k->n++;
}
static void test_timeline(void) {
  for (int round = 0; round < 60; round++) {
    static XnP2Tl tl;
    memset(&tl, 0, sizeof tl);
    Sink k;
    memset(&k, 0, sizeof k);
    // hw0 tickets 1 ms long back to back from t=1.0; one P2 per 30 tickets, 3.5 ms long, starting at a random ticket.
    double t = 1.0;
    uint64_t ticket = 0;
    uint32_t np2 = 0;
    double p2s[64], p2e[64];
    for (int frame = 0; frame < 40; frame++) {
      const uint32_t at = rnd() % 25u;
      for (uint32_t i = 0; i < 30u; i++, t += 0.001) {
        xn_p2tl_on_hw0(&tl, ++ticket, t, t + 0.001, sink_emit, &k);
        if (i == at) {
          // the P2 completes later than this hw0 completion (its feedback): delivered after 4 more tickets
          p2s[np2] = t + 0.0005; p2e[np2] = p2s[np2] + 0.0035; np2++;
        }
        if (np2 && i == (at + 4u) % 30u && np2 <= 64u) {
          XnP2TlRec r = {0};
          r.frame = np2; r.fg = 1; r.p2_s = p2s[np2 - 1u]; r.p2_e = p2e[np2 - 1u];
          r.fi_ms = 2.6; r.gc_ms = 0.8;
          xn_p2tl_on_p2(&tl, r, sink_emit, &k);
        }
      }
    }
    xn_p2tl_pop(&tl, tl.npend, sink_emit, &k);   // exit: the rest
    CHECK(k.n == np2 && tl.n == np2, "emitted %u / accounted %llu of %u", k.n, (unsigned long long)tl.n, np2);
    for (uint32_t i = 0; i < k.n && i < 256u; i++) {
      CHECK(k.frames[i] == i + 1u, "order: line %u frame %llu", i, (unsigned long long)k.frames[i]);
      CHECK(fabs(k.ovl[i] - 3.5) < 2e-3, "P2 %u overlap %.3f want 3.500 (back-to-back hw0)", i, k.ovl[i]);
    }
    CHECK(fabs(median_m(&tl.fi_ms) - 2.6) < 1e-9 && fabs(xn_tl_stat_median(&tl.cycle_ms) - 30.0) < 25.0, "medians");
    xn_p2tl_free(&tl);
  }
  // overflow: hw0 completions stall; the queue never drops a record
  static XnP2Tl tl;
  memset(&tl, 0, sizeof tl);
  Sink k;
  memset(&k, 0, sizeof k);
  for (uint32_t i = 0; i < 3u * XN_P2TL_PEND; i++) {
    XnP2TlRec r = {0};
    r.frame = i + 1u; r.p2_s = 10.0 + i; r.p2_e = r.p2_s + 0.003; r.fg = 1;
    if (g_mut == 3 && tl.npend == XN_P2TL_PEND) continue;   // mutant: drops the newest instead of finalizing
    xn_p2tl_on_p2(&tl, r, sink_emit, &k);
  }
  xn_p2tl_pop(&tl, tl.npend, sink_emit, &k);
  CHECK(k.n == 3u * XN_P2TL_PEND, "overflow emitted %u of %u", k.n, 3u * XN_P2TL_PEND);
  for (uint32_t i = 0; i < k.n && i < 256u; i++) CHECK(k.frames[i] == i + 1u, "overflow order %u", i);
  char sum[1024];
  CHECK(xn_p2tl_sum_fmt(&tl, sum, sizeof sum) > 0 && strstr(sum, "[P2_TL_SUM] n=24 sched_mode=0 delay_t=6"),
        "summary line: %s", sum);
  xn_p2tl_free(&tl);
}

// GPU-private P2 event watermark & deferred raise tracker
static void test_p2_done_tracker(void) {

  // Conservative skip helper.
  CHECK(xn_p2_done_reached_val(0, 0, 0, 0) && xn_p2_done_reached_val(0, 1, 0, 0), "want=0 always reached");
  CHECK(!xn_p2_done_reached_val(5, 0, 4, 99) && xn_p2_done_reached_val(5, 0, 5, 0), "private uses completed");
  CHECK(!xn_p2_done_reached_val(5, 1, 99, 4) && xn_p2_done_reached_val(5, 1, 0, 5), "shared uses shared_signaled");

  // 1. Out-of-order normal completions never advance past uncompleted earlier P2.
  XnP2DoneTracker tr;
  memset(&tr, 0, sizeof tr);
  uint64_t rt = 99;
  CHECK(done_complete_m(&tr, 2, 0, &rt) == 0u && rt == 0u, "2 before 1 holds contiguous at 0");
  CHECK(done_complete_m(&tr, 3, 0, &rt) == 0u && rt == 0u, "3 before 1 holds contiguous at 0");
  CHECK(done_complete_m(&tr, 1, 0, &rt) == 3u && rt == 0u, "1 completes 1..3 with no GPU raise");

  // 2. Immediate abandon (all earlier P2s complete) raises right away.
  CHECK(done_complete_m(&tr, 4, 1, &rt) == 4u && rt == 4u, "immediate abandon raises to 4");

  // 3. Deferred abandon: 6 abandoned while 5 is still running -> no raise yet; 5 completes -> raises to 6.
  CHECK(done_complete_m(&tr, 6, 1, &rt) == 4u && rt == 0u, "deferred abandon waits for 5 (no premature raise)");
  CHECK(done_complete_m(&tr, 5, 0, &rt) == 6u && rt == 6u, "5 finishing drains 6 and raises to 6");

  // 4. Failed P2 7 after 8 already completed out-of-order -> raises to 8 (never regresses GPU event to 7).
  CHECK(done_complete_m(&tr, 8, 0, &rt) == 6u && rt == 0u, "8 before 7 holds contiguous at 6");
  CHECK(done_complete_m(&tr, 7, 1, &rt) == 8u && rt == 8u, "failed 7 raises to contiguous 8 (no regression)");

  // 5. Duplicate / zero inputs are safe.
  CHECK(done_complete_m(&tr, 0, 0, &rt) == 8u && rt == 0u, "dval=0 no-op");
  CHECK(done_complete_m(&tr, 5, 0, &rt) == 8u && rt == 0u, "duplicate normal <= contiguous no-op");
  CHECK(done_complete_m(&tr, 5, 1, &rt) == 8u && rt == 8u, "duplicate error raises to contiguous 8");

  // 6. Randomized stress (200 rounds x 64 completions in shuffled order with random abandons/failures) vs oracle.
  for (int round = 0; round < 200; round++) {
    memset(&tr, 0, sizeof tr);
    uint8_t done[65] = {0}, need_r[65] = {0};
    uint64_t order[64];
    for (int i = 0; i < 64; i++) order[i] = (uint64_t)(i + 1);
    // Shuffle within a sliding window of width 8 (mirrors in-flight P2s).
    for (int i = 0; i < 64; i++) {
      int w = 64 - i < 8 ? 64 - i : 8;
      int j = i + (int)(rnd() % (uint32_t)w);
      uint64_t tmp = order[i]; order[i] = order[j]; order[j] = tmp;
    }
    uint64_t oracle_c = 0;
    for (int i = 0; i < 64; i++) {
      const uint64_t v = order[i];
      const int nr = (rnd() % 6u == 0u) ? 1 : 0;
      done[v] = 1;
      need_r[v] = (uint8_t)nr;
      int oracle_raise = 0;
      while (oracle_c < 64 && done[oracle_c + 1]) {
        oracle_c++;
        if (need_r[oracle_c]) oracle_raise = 1;
      }
      const uint64_t want_rt = oracle_raise ? oracle_c : 0u;
      const uint64_t got_c = done_complete_m(&tr, v, nr, &rt);
      CHECK(got_c == oracle_c && rt == want_rt, "rnd round=%d v=%llu nr=%d got=(%llu,%llu) want=(%llu,%llu)",
            round, (unsigned long long)v, nr, (unsigned long long)got_c, (unsigned long long)rt,
            (unsigned long long)oracle_c, (unsigned long long)want_rt);
    }
    CHECK(tr.contiguous == 64u && tr.done_mask == 0u && tr.raise_mask == 0u, "rnd final state clean");
  }
}

static int run_all(void) {
  g_fail = 0; g_rng = 0x60d60d60dull;
  test_overlap();
  test_stats();
  test_timeline();
  test_p2_done_tracker();
  return g_fail;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    static const char *const what[NMUT + 1] = {"", "overlap sums lengths", "median is the mean",
        "timeline drops on overflow", "done watermark advances non-contiguously",
        "deferred abandon raises before earlier P2 finishes", "failed P2 raises below contiguous"};
    int det = 0;
    g_quiet = 1;
    for (g_mut = 1; g_mut <= NMUT; g_mut++) {
      const int f = run_all();
      printf("NEG %d (%s): %s\n", g_mut, what[g_mut], f ? "DETECTED" : "MISSED");
      det += f ? 1 : 0;
    }
    printf("NEG CONTROL DETECTED %d/%d\n", det, NMUT);
    return det == NMUT ? 1 : 0;
  }
  const int f = run_all();
  if (f) { printf("FAIL (%d)\n", f); return 1; }
  printf("PASS test_p2_sched (overlap 3000, stats 200, timeline 60 + overflow, p2_done_tracker 200)\n");
  return 0;
}
