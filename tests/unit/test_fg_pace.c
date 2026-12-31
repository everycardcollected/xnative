// When the two pictures of a generated pair are shown (src/app/xn_fg_pace.h).
#include "xn_fg_pace.h"
#include "gfx_show_even.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
  if (cond) g_pass++; \
  else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

// SHOW_EVEN 7 and 8: a display of `hz`, one frame at a time, `work` ms each (a long one every `each` frames). -> late pictures, the mean wait of a ready picture and the lead at the end.
static uint32_t even_auto(double hz, double work, double slow, int each, double *wait_ms, double *lead_ms) {
  GfxShowAuto s; memset(&s, 0, sizeof s);
  const double tick = 1000. / hz, per = 4. * tick * hz / 120., lag = 10.; double r[3] = {0}, sh[600], ready[600], sum = 0; int fed = 0, n = 0; uint32_t late = 0;
  for (int i = 0; i < 600; i++) {
    double at = 1000.; if (i > 1 && ready[i - 2] > at) at = ready[i - 2];
    while (fed < i && sh[fed] <= at) { gfxShowAutoSeen(&s, (uint64_t)fed + 1u, (uint64_t)(ready[fed] * 1e6), (uint64_t)(sh[fed] * 1e6)); fed++; }
    const uint64_t t = gfxShowAutoStart(&s, (uint64_t)i + 1u, (uint64_t)(at * 1e6));
    CHECK(t == 0 || t <= (uint64_t)(at * 1e6) + GFX_SHOW_HOLD_NS, "show auto: a hold has an end");
    if ((double)t * 1e-6 > at) at = (double)t * 1e-6;
    const double g = each && i % each == each - 1 ? slow : work, from = at + 10. > r[0] ? at + 10. : r[0];
    ready[i] = r[0] = from + g;
    sh[i] = ceil((ready[i] + lag) / tick - 1e-6) * tick;
    if (i && sh[i] < sh[i - 1] + per) sh[i] = sh[i - 1] + per;
    if (i >= 300) { late += sh[i] - sh[i - 1] > per + 1.; sum += sh[i] - ready[i]; n++; }
  }
  *wait_ms = sum / n; *lead_ms = (double)s.lead_ns * 1e-6;
  return late;
}
static void test_show_auto(void) {
  const uint64_t T = GFX_SHOW_EVEN_NS, t0 = 1000ull * T, ms = 1000000ull; GfxShowAuto s;
  memset(&s, 0, sizeof s);
  CHECK(gfxShowAutoStart(&s, 5, t0) == 0, "show auto: nothing seen yet, no hold");
  gfxShowAutoSeen(&s, 5, t0 - 20 * ms, t0);
  CHECK(gfxShowAutoStart(&s, 5, t0) == 0 && gfxShowAutoStart(&s, 14, t0) == 0 && gfxShowAutoStart(&s, 7, t0 + 201 * ms) == 0, "show auto: an old number, one far ahead, or a display that stopped: no hold");
  CHECK(gfxShowAutoStart(&s, 7, t0) == 0 && s.lead_ns == 2 * T, "show auto: the first start is not held and sets the lead");
  s.lead_ns = T;
  CHECK(gfxShowAutoStart(&s, 7, t0) == t0 + T, "show auto: a lead before its turn");
  CHECK(gfxShowAutoStart(&s, 7, t0 + T + ms) == 0, "show auto: too late to hold");
  CHECK(gfxShowAutoStart(&s, 13, t0) == t0 + GFX_SHOW_HOLD_NS, "show auto: never longer than the limit");
  s.most_ns = 3 * T;
  gfxShowAutoSeen(&s, 6, t0, t0 + T);
  CHECK(s.lead_ns == T && s.late == 0, "show auto: a picture in time changes nothing at once");
  gfxShowAutoSeen(&s, 7, t0 + 2 * T, t0 + 2 * T + 9 * ms);
  CHECK(s.lead_ns == T + GFX_SHOW_GROW_NS && s.late == 1, "show auto: a late one gives more reserve");
  gfxShowAutoSeen(&s, 7, t0, t0 + 9 * T); gfxShowAutoSeen(&s, 8, t0, 0); gfxShowAutoSeen(&s, 8, t0 + 9 * T, t0 + 8 * T);
  CHECK(s.seen_frame == 7 && s.late == 1, "show auto: the same picture again, one never shown and a wrong time are left out");
  gfxShowAutoSeen(&s, 9, t0 + 20 * T, t0 + 20 * T);
  CHECK(s.late == 1, "show auto: a stop of over 200 ms is not a late picture");
  double w, l, w0, l0;
  for (int hz = 60; hz <= 120; hz += 60) {
    CHECK(even_auto(hz, 25., 0., 0, &w, &l) == 0, "show auto %d Hz: steady frames are never late", hz);
    CHECK(w < 10. + 1000. / hz + 6., "show auto %d Hz: steady frames wait little, %.1f ms", hz, w);
    const uint32_t n = even_auto(hz, 25., 45., 20, &w0, &l0);
    CHECK(n <= 5 && l0 > l, "show auto %d Hz: 15 frames of 45 ms, %u late, lead %.1f against %.1f ms", hz, n, l0, l);
    CHECK(even_auto(hz, 40., 0., 0, &w, &l) > 100 && w <= 10. + 1000. / hz + 1., "show auto %d Hz: 40 ms a frame, no wait is added, %.1f ms", hz, w);
  }
}

static void test_env_defaults(void) {
  {   // SHOW_EVEN: when a picture is due, and when the next frame may start
    const uint64_t T = GFX_SHOW_EVEN_NS, t0 = 1000ull * T;
    CHECK(gfxShowEvenNext(0, t0) == t0, "show even: the first picture is due at once");
    CHECK(gfxShowEvenNext(t0, t0 + T / 2) == t0 + T, "show even: a picture that is early waits for its turn");
    CHECK(gfxShowEvenNext(t0, t0 + 2 * T) == t0 + 2 * T, "show even: a late one is due at once");
    CHECK(gfxShowEvenStart(t0, 1, 0) == 0 && gfxShowEvenStart(0, 1, 3) == 0, "show even: off, or no picture yet: no hold");
    CHECK(gfxShowEvenStart(t0, 1, 2) == t0 && gfxShowEvenStart(t0, 1, 3) == t0 - T && gfxShowEvenStart(t0, 0, 3) == t0 - 2 * T, "show even: K intervals before its turn");
    // 25 ms of work a frame, one at a time, K 3: the reserve fills, and after a frame of 90 ms every later picture is still in time.
    uint64_t due = 0, now = t0; int late = 0;
    for (int i = 0; i < 200; i++) {
      const uint64_t at = gfxShowEvenStart(due, 0, 3); if (at > now) now = at;
      now += i == 100 ? 90000000ull : 25000000ull;
      if (due && now > due + T) late++;
      due = gfxShowEvenNext(due, now);
    }
    CHECK(late == 0, "show even: one frame of 90 ms is not seen");
  }
}

static void test_alternating_27_46_pair_pacing(void) {
  // Alternating 27 ms / 46 ms real frames at 120 Hz (mean 36.5 ms -> half_ema ~18.25 ms).
  uint64_t ema = 0;
  int had_prev = 0;
  for (int i = 0; i < 40; i++) {
    uint64_t dt = (i & 1) ? 46000000ull : 27000000ull;
    double idur = 0.0, rdur = 0.0;
    xnFgPairDurations(&ema, dt, 120, had_prev, &idur, &rdur);
    const double half_ema = (double)ema * 0.5e-9;
    if (!had_prev) {
      CHECK(idur == 0.0, "first pair has no prior real -> interp_dur=0");
    } else if (i >= 6) {
      // After warmup, both halves pace to 2 ticks (16.67 ms) so real(K)->interp(K+1) never collapses to 9 ms.
      CHECK(ceil(idur * 120.0) == 2.0, "pair %d interp ticks=%.0f want 2 (idur=%.4f)", i, ceil(idur * 120.0), idur);
      CHECK(ceil(rdur * 120.0) == 2.0, "pair %d real ticks=%.0f want 2 (rdur=%.4f)", i, ceil(rdur * 120.0), rdur);
    }
    // Critical 3-drawable pool invariant: interp_dur never exceeds half_ema, and total ticks never exceed ema*hz.
    CHECK(idur <= half_ema + 1e-9, "pair %d idur=%.6f > half_ema=%.6f", i, idur, half_ema);
    CHECK(idur <= rdur + 1e-9, "pair %d idur=%.6f > rdur=%.6f", i, idur, rdur);
    had_prev = 1;
  }

  // 15 to 90 ms at 120 Hz and 60 Hz: the generated picture never waits longer than half_ema, and the ticks of a pair never exceed ema * hz, which
  // would stall the pool of 3 drawables.
  for (int hz = 60; hz <= 120; hz += 60) {
    for (uint64_t ms = 15; ms <= 90; ms++) {
      uint64_t e2 = ms * 1000000ull;
      double idur = 0.0, rdur = 0.0;
      xnFgPairDurations(&e2, ms * 1000000ull, hz, 1, &idur, &rdur);
      double half_s = (double)e2 * 0.5e-9;
      CHECK(idur <= half_s + 1e-9, "hz=%d ms=%llu: idur=%.6f > half=%.6f", hz, (unsigned long long)ms, idur, half_s);
      double iticks = idur > 0.0 ? ceil(idur * hz) : 0.0;
      double rticks = ceil(rdur * hz);
      if (ms * (uint64_t)hz >= 1000ull) {
        CHECK(iticks + rticks <= floor((double)e2 * 1e-9 * hz + 1e-3) + 1e-9,
              "hz=%d ms=%llu: iticks(%.0f)+rticks(%.0f) exceeds ema*hz(%.2f)",
              hz, (unsigned long long)ms, iticks, rticks, (double)e2 * 1e-9 * hz);
      }
    }
  }
}

static void test_windowed_phase_deadband_steplimit_clamp(void) {
  XnFgPhaseState st = {0};
  uint64_t t = 1000000000ull;

  // Guard presentedTime against 0, negative, NaN, Inf.
  CHECK(xnFgPresentedTimeNs(0.0) == 0ull, "zero presentedTime -> 0");
  CHECK(xnFgPresentedTimeNs(-1.5) == 0ull, "neg presentedTime -> 0");
  CHECK(xnFgPresentedTimeNs(NAN) == 0ull, "NaN presentedTime -> 0");
  CHECK(xnFgPresentedTimeNs(INFINITY) == 0ull, "Inf presentedTime -> 0");
  CHECK(xnFgPresentedTimeNs(1.25) == 1250000000ull, "valid presentedTime");

  // 1. Windowed mode is active.
  //    Deadband: error = (18.4 - 17.6)/2 = +0.4 ms (< 0.5 ms) -> stays 0.
  xnFgPhaseUpdate(&st, 120, 1, t + 18400000ull, t);
  xnFgPhaseUpdate(&st, 120, 0, t + 36000000ull, t + 18400000ull);
  CHECK(st.correction_ns == 0, "0.4 ms error inside 0.5 ms deadband must not move (got %lld)", (long long)st.correction_ns);

  // 2. Outside deadband: r_to_i=22ms, i_to_r=14ms -> error=+4ms -> delta=+1ms (step limit), target=18ms (hi=9ms).
  t += 36000000ull;
  int64_t prev_c = 0;
  for (int i = 0; i < 20; i++) {
    xnFgPhaseUpdate(&st, 120, 1, t + 22000000ull, t);
    xnFgPhaseUpdate(&st, 120, 0, t + 36000000ull, t + 22000000ull);
    t += 36000000ull;
    int64_t step = st.correction_ns - prev_c;
    CHECK(step >= 0 && step <= XN_FG_PHASE_STEP_NS, "pair %d step=%lld exceeds +1ms limit", i, (long long)step);
    prev_c = st.correction_ns;
  }
  // Upper clamp for target=18ms is min(10ms, 0.5*18ms) = 9.0 ms.
  CHECK(st.correction_ns == 9000000ll, "target=18ms upper clamp must be 9.0ms (got %lld)", (long long)st.correction_ns);

  // 3. Large target (r_to_i=40ms, i_to_r=16ms -> target=28ms, 0.5*target=14ms > 10ms) clamps at +10.0 ms.
  for (int i = 0; i < 10; i++) {
    xnFgPhaseUpdate(&st, 120, 1, t + 40000000ull, t);
    xnFgPhaseUpdate(&st, 120, 0, t + 56000000ull, t + 40000000ull);
    t += 56000000ull;
  }
  CHECK(st.correction_ns == 10000000ll, "upper clamp ceiling must be +10.0ms (got %lld)", (long long)st.correction_ns);

  // 4. Negative error (r_to_i=10ms, i_to_r=26ms -> error=-8ms) steps down by -1ms/pair and clamps at -4.0 ms.
  prev_c = st.correction_ns;
  for (int i = 0; i < 25; i++) {
    xnFgPhaseUpdate(&st, 120, 1, t + 10000000ull, t);
    xnFgPhaseUpdate(&st, 120, 0, t + 36000000ull, t + 10000000ull);
    t += 36000000ull;
    int64_t step = st.correction_ns - prev_c;
    CHECK(step <= 0 && step >= -XN_FG_PHASE_STEP_NS, "neg step=%lld exceeds -1ms limit", (long long)step);
    prev_c = st.correction_ns;
  }
  CHECK(st.correction_ns == -4000000ll, "lower clamp must be -4.0ms (got %lld)", (long long)st.correction_ns);

  // 5. Apply correction only to real half (never to interp half!).
  CHECK(fabs(xnFgApplyCorrection(0.016, 120, 0, 2000000ll) - 0.018) < 1e-9, "windowed real gets +2ms");
  CHECK(fabs(xnFgApplyCorrection(0.016, 120, 1, 2000000ll) - 0.016) < 1e-9, "interp never altered by phase corr");

  // 6. Stale/non-monotonic timestamp or stall (>60ms) resets correction cleanly to 0.
  xnFgPhaseUpdate(&st, 120, 1, t, t); // ns == prev (stale)
  CHECK(st.correction_ns == 0 && st.last_interp_ns == 0, "stale timestamp resets phase state");
}

// A display of `hz`: a picture is shown at the first tick after it is ready and after the one before has had its minimum. Without the
// phase correction, which has its own test above. Pairs arrive 0.3 of a tick behind the display's tick, dt[k] after the one before.
enum { FG_PAIRS = 80 };
typedef struct {
  double shown[2 * FG_PAIRS];   // in ticks
  double worst, last;           // from arrival to the real picture, in ticks: the longest from pair `from` on, and that of the last pair
  double uneven;                // sum over the pictures from there on: how far a step is from half a frame, in ticks
  double lone;                  // from arrival to the real picture, for the pair without an in-between one
  int n, drained;
} FgRun;

static double fg_tick(double prev, double at, double dur, double hz) {
  const double t = fmax(at, prev + dur * hz);
  return fmax(prev + 1., ceil(t - 1e-6));
}

// Pair `lone` has no in-between picture (-1: none), as after a history restart.
static FgRun fg_run_lone(int hz, int catch_up, const uint64_t *dt, int from, int lone) {
  FgRun o; memset(&o, 0, sizeof o);
  XnFgQueue q; memset(&q, 0, sizeof q);
  const double tick = 1e9 / hz;
  uint64_t ema = 0; double at = 1e9 + 0.3 * tick, prev = 0; int had = 0;
  for (int k = 0; k < FG_PAIRS; k++) {
    if (k) at += (double)dt[k];
    const double t = (at - 1e9) / tick + 1000.;
    double dur[2] = {0, 0};
    q.now_ns = (uint64_t)at;
    if (k == lone) dur[1] = xnFgLoneDuration(&q, ema, hz, had, catch_up, 0);
    else o.drained += xnFgPlanPair(&q, &ema, dt[k], hz, had, catch_up, 0, &dur[0], &dur[1]);
    had = dur[1] > 0.;
    for (int h = k == lone; h < 2; h++) {
      const double s = fg_tick(prev, t, dur[h], hz);
      xnFgQueueShow(&q, hz, dur[h]);
      if (k > from) o.uneven += fabs(s - prev - (k == lone ? 1. : 0.5) * (double)dt[k] / tick);
      prev = o.shown[o.n++] = s;
    }
    o.last = prev - t;
    if (k == lone) o.lone = o.last;
    if (k >= from && o.last > o.worst) o.worst = o.last;
  }
  return o;
}

static FgRun fg_run(int hz, int catch_up, const uint64_t *dt, int from) { return fg_run_lone(hz, catch_up, dt, from, -1); }

static void test_lone_picture(void) {
  XnFgQueue q; memset(&q, 0, sizeof q);
  q.now_ns = q.end_ns = 1000000000ull;
  CHECK(ceil(xnFgLoneDuration(&q, 33333333ull, 120, 1, 1, 0) * 120.) == 4. && ceil(xnFgLoneDuration(&q, 33333333ull, 60, 1, 1, 0) * 60.) == 2., "alone: the ticks of a whole pair");
  CHECK(ceil(xnFgLoneDuration(&q, 30000000ull, 120, 1, 1, 0) * 120.) == 3., "alone at 30 ms: 1 + 2 ticks");
  CHECK(xnFgLoneDuration(&q, 33333333ull, 120, 1, 0, 0) == 0. && xnFgLoneDuration(&q, 33333333ull, 120, 0, 1, 0) == 0. && xnFgLoneDuration(&q, 0, 120, 1, 1, 0) == 0. &&
        xnFgLoneDuration(&q, 33333333ull, 120, 1, 1, 3) == 0., "alone: at once with the switch at 0, behind no pair, without an average, with all drawables waiting");
  q.end_ns++;
  CHECK(xnFgLoneDuration(&q, 33333333ull, 120, 1, 1, 0) == 0., "alone: at once when the picture before still waits");

  uint64_t dt[FG_PAIRS];
  for (int k = 0; k < FG_PAIRS; k++) dt[k] = 33333333ull;
  for (int hz = 60; hz <= 120; hz += 60) {
    const double half = hz / 60.;   // ticks
    const FgRun was = fg_run_lone(hz, 0, dt, 10, 20), is = fg_run_lone(hz, 1, dt, 10, 20);
    CHECK(is.uneven < 1e-3 && fabs(is.lone - is.last) < 1e-3 && is.drained == 0, "%d Hz, alone: every step as before, %.2f ticks off", hz, is.uneven);
    CHECK(was.lone < is.lone - half + 1e-3 && was.uneven > 2. * half - 1e-3, "%d Hz, alone: the old rule fails, half a frame early and two steps off by %.2f ticks", hz, was.uneven);
  }
}

// The pacer follows frame generation from either sink: each change is told once, the plain sink's as well.
static void test_turned(void) {
  _Atomic int was = -1;
  CHECK(xnFgTurned(&was, 1) && !xnFgTurned(&was, 1), "turned: the first picture tells, the next does not");
  CHECK(xnFgTurned(&was, 0) && !xnFgTurned(&was, 0) && xnFgTurned(&was, 1), "turned: off and on again are each told once");
}

static void test_catch_up(void) {
  CHECK(xnFgFrameCounts(0, 120000000ull) == 120000000ull && xnFgFrameCounts(30000000ull, 45000000ull) == 45000000ull &&
        xnFgFrameCounts(30000000ull, 120000000ull) == 45000000ull && xnFgFrameCounts(30000000ull, 10000000ull) == 10000000ull, "one frame counts for 1.5 times the average at most");
  XnFgQueue full; memset(&full, 0, sizeof full); full.now_ns = 1000000000ull;
  CHECK(!xnFgQueueDrain(&full, 120, 0., 2) && xnFgQueueDrain(&full, 120, 0., 3) && !xnFgQueueDrain(&full, 120, 0., 0), "all drawables waiting is a queue too");

  static const uint64_t base[3] = {30000000ull, 33333333ull, 36000000ull};
  static const int64_t scatter[8] = {4000000, -4000000, 2000000, -3000000, 3000000, -2000000, 1000000, -1000000};
  uint64_t dt[FG_PAIRS];
  for (int hz = 60; hz <= 120; hz += 60) {
    const double most = hz == 60 ? 2. : 3.;   // an even stream: half a pair of ticks and the way to the next tick
    for (int b = 0; b < 3; b++) {
      const int over = hz == 60 && b == 0;   // two pictures in 30 ms do not fit a 60 Hz display: it is behind by either rule
      const double ms = (double)base[b] * 1e-6;
      // Even frames, and frames that scatter: not one picture moves.
      for (int s = 0; s < 2; s++) {
        for (int k = 0; k < FG_PAIRS; k++) dt[k] = (uint64_t)((int64_t)base[b] + (s ? scatter[k % 8] : 0));
        const FgRun was = fg_run(hz, 0, dt, 0), is = fg_run(hz, 1, dt, 0);
        CHECK(!memcmp(was.shown, is.shown, sizeof is.shown), "%d Hz, %.1f ms, scatter %d: the same times", hz, ms, s);
        CHECK(over || is.drained == 0, "%d Hz, %.1f ms, scatter %d: %d pairs shortened", hz, ms, s, is.drained);
      }
      if (over) continue;
      for (int k = 0; k < FG_PAIRS; k++) dt[k] = base[b];
      const FgRun even = fg_run(hz, 1, dt, 20);
      // One frame of 120 ms: nothing is left behind, and the steps after it are those of an even stream.
      for (int k = 0; k < FG_PAIRS; k++) dt[k] = k == 20 ? 120000000ull : base[b];
      FgRun was = fg_run(hz, 0, dt, 20), is = fg_run(hz, 1, dt, 20);
      CHECK(is.worst <= most + 1e-3, "%d Hz, %.1f ms, one long frame: %.2f ticks", hz, ms, is.worst);
      CHECK(was.worst >= is.worst + (hz == 60 ? 0.5 : 2.5), "%d Hz, %.1f ms, one long frame: the old rule fails, %.2f against %.2f ticks", hz, ms, was.worst, is.worst);
      CHECK(is.uneven <= even.uneven + 1.5, "%d Hz, %.1f ms, one long frame: steps as even as without it, %.2f against %.2f", hz, ms, is.uneven, even.uneven);
      // Ten of 60 ms: at most two ticks over an even stream. At 120 Hz gone eight pairs later; at 60 Hz a pair has no tick to give, so one tick can stay.
      for (int k = 0; k < FG_PAIRS; k++) dt[k] = k >= 20 && k < 30 ? 60000000ull : base[b];
      is = fg_run(hz, 1, dt, 30);
      CHECK(is.worst <= most + 2. + 1e-3, "%d Hz, %.1f ms, ten slow frames: %.2f ticks", hz, ms, is.worst);
      if (hz == 120) CHECK(fg_run(hz, 1, dt, 38).worst <= most + 1e-3, "%.1f ms, ten slow frames: gone after eight pairs", ms);
      if (b != 1) continue;
      was = fg_run(hz, 0, dt, 30);
      CHECK(was.last >= is.last + (hz == 60 ? 0.5 : 5.), "%d Hz, ten slow frames: the old rule keeps the delay, %.2f against %.2f ticks", hz, was.last, is.last);
      CHECK(is.uneven <= was.uneven + 3., "%d Hz, ten slow frames: the price in even steps, %.2f against %.2f", hz, is.uneven, was.uneven);
    }
  }
  for (int k = 0; k < FG_PAIRS; k++) dt[k] = k & 1 ? 46000000ull : 27000000ull;
  CHECK(fg_run(120, 1, dt, 0).drained == 0, "27 and 46 ms in turns are not a queue");
}

int main(void) {
  test_env_defaults();
  test_show_auto();
  test_alternating_27_46_pair_pacing();
  test_catch_up();
  test_lone_picture();
  test_turned();
  test_windowed_phase_deadband_steplimit_clamp();
  if (g_fail) {
    fprintf(stderr, "FAIL test_fg_pace: %d passed, %d failed\n", g_pass, g_fail);
    return 1;
  }
  printf("PASS test_fg_pace (%d checks, 0 failures)\n", g_pass);
  return 0;
}
