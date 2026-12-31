// Pacing of picture pairs on the display with frame generation, and the correction from the times they were really shown. Pure C, shared by
// src/app/xnative_window.m and the unit tests.
#ifndef XN_FG_PACE_H
#define XN_FG_PACE_H

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

enum {
  XN_FG_PHASE_DEADBAND_NS = 500000ll,     // 0.5 ms deadband (ignore compositor sub-ms jitter)
  XN_FG_PHASE_STEP_NS     = 1000000ll,    // ±1.0 ms max correction step per displayed pair
  XN_FG_PHASE_MIN_NS      = -4000000ll,   // -4.0 ms lower limit of the correction
  XN_FG_PHASE_MAX_NS      = 10000000ll,   // +10.0 ms upper limit of the correction
  XN_FG_PHASE_STALL_NS    = 60000000ll,   // > 60 ms interval resets phase tracker (loading/stall)
};

// Compute the real-half minimum presentation duration from the rolling real-frame EMA.
// Core Animation rounds afterMinimumDuration up to the next vsync tick.
static inline double xnFgBaseDuration(uint64_t *ema_ns, uint64_t dt_ns, int hz) {
  uint64_t clamped = dt_ns > 120000000ull ? 120000000ull : dt_ns;
  *ema_ns = *ema_ns ? (3ull * *ema_ns + clamped) / 4ull : clamped;
  double half = (double)(*ema_ns) * 0.5e-9;
  if (hz > 0) {
    double ticks = fmax(1.0, round(half * (double)hz));
    double margin = 0.25 / (double)hz;
    if (margin > 0.002) margin = 0.002;
    half = ticks / (double)hz - margin;
  }
  if (half < 0.004) half = 0.004;
  if (half > 0.045) half = 0.045;
  return half;
}

// Compute safe minimum presentation durations for BOTH halves of an FG pair (interp + real).
// - `real_dur` uses xnFgBaseDuration (nearest whole tick to half_ema).
// - `interp_dur` (when had_prev_paired): uses floor(half_ema * hz) ticks minus
//   margin so real(K-1) -> interp(K) never collapses to a single 8.3ms tick on early frames,
//   while strictly guaranteeing interp_dur <= half_ema AND interp_ticks + real_ticks <= ema * hz
//   (never backs up while the average fits the pairs that arrive; after long frames it does not: xnFgPlanPair).
static inline void xnFgPairDurations(uint64_t *ema_ns, uint64_t dt_ns, int hz,
                                     int had_prev_paired,
                                     double *out_interp_dur, double *out_real_dur) {
  const double real_dur = xnFgBaseDuration(ema_ns, dt_ns, hz);
  double interp_dur = 0.0;
  if (had_prev_paired) {
    const double half_ema = (double)(*ema_ns) * 0.5e-9;
    if (hz > 0) {
      // floor(half_ema * hz + 1e-3): exact 2.0 ticks stays 2, 2.64 ticks stays 2 (never 3).
      const double iticks = floor(half_ema * (double)hz + 1e-3);
      if (iticks >= 1.0) {
        double margin = 0.25 / (double)hz;
        if (margin > 0.002) margin = 0.002;
        interp_dur = iticks / (double)hz - margin;
      }
    } else {
      interp_dur = half_ema > 0.002 ? (half_ema - 0.002) : 0.0;
    }
    if (interp_dur > half_ema) interp_dur = half_ema;
    if (interp_dur > real_dur) interp_dur = real_dur;
    if (interp_dur > 0.045) interp_dur = 0.045;
    if (interp_dur < 0.004) interp_dur = 0.0;
  }
  if (out_interp_dur) *out_interp_dur = interp_dur;
  if (out_real_dur) *out_real_dur = real_dur;
}

// Is frame generation (0 or 1) other than at the last call? Answers 1 once for each change, whichever thread asks. *was starts at -1.
static inline int xnFgTurned(_Atomic int *was, int on) {
  return atomic_load_explicit(was, memory_order_relaxed) != on && atomic_exchange(was, on) != on;
}

// What one frame counts for in the average: at most 1.5 times the average, so a single long frame does not spread the pairs behind it.
static inline uint64_t xnFgFrameCounts(uint64_t ema_ns, uint64_t dt_ns) {
  const uint64_t most = ema_ns + ema_ns / 2ull;
  return (ema_ns && dt_ns > most) ? most : dt_ns;
}

// The pictures handed over, on a screen that adds no delay of its own. Judged by this and not by the display's callbacks alone:
// those come a tick or more after the hand-over even when nothing is late, and would call an even stream late.
typedef struct {
  uint64_t now_ns;   // when the pair in hand arrived
  uint64_t end_ns;   // when the last picture handed over is shown
  int draining;
} XnFgQueue;

enum { XN_FG_UNSEEN_FULL = 3 };   // so many pictures without a callback: all drawables of the layer wait, whatever the times above say

// How long the picture before stays at least: whole ticks, never less than one.
static inline uint64_t xnFgStayNs(int hz, double dur) {
  if (hz <= 0) return dur > 0.0 ? (uint64_t)(dur * 1e9) : 0ull;
  const double ticks = fmax(1.0, ceil(dur * (double)hz - 1e-6));
  return (uint64_t)(ticks * 1e9 / (double)hz);
}

static inline void xnFgQueueShow(XnFgQueue *q, int hz, double dur) {
  const uint64_t due = q->end_ns + xnFgStayNs(hz, dur);
  q->end_ns = due > q->now_ns ? due : q->now_ns;
}

// Would the in-between picture come late by a tick (less 1 ms: 27/46 ms in turns leave 6.3 ms, a rest of one whole tick is 8.3)?
// Once begun it goes on until a quarter of a tick is left.
static inline int xnFgQueueDrain(XnFgQueue *q, int hz, double interp_dur, uint64_t unseen) {
  const int64_t tick = 1000000000ll / (hz > 0 ? hz : 120);
  const int64_t wait = (int64_t)(q->end_ns + xnFgStayNs(hz, interp_dur)) - (int64_t)q->now_ns;
  q->draining = unseen >= XN_FG_UNSEEN_FULL || wait > (q->draining ? tick / 4 : tick - 1000000ll);
  return q->draining;
}

// The durations of a pair as it arrives (q->now_ns is set). -> 1: pictures wait, so this pair is given fewer ticks: the in-between
// picture follows the one before after a single tick and stays for half the average, rounded down. At 33 ms and 120 Hz that is 1 + 2
// ticks in place of 2 + 2, so it still stands between the two real ones.
static inline int xnFgPlanPair(XnFgQueue *q, uint64_t *ema_ns, uint64_t dt_ns, int hz, int had_prev_paired,
                               int catch_up, uint64_t unseen, double *interp_dur, double *real_dur) {
  xnFgPairDurations(ema_ns, catch_up ? xnFgFrameCounts(*ema_ns, dt_ns) : dt_ns, hz, had_prev_paired, interp_dur, real_dur);
  if (!catch_up) q->draining = 0;
  if (!catch_up || !xnFgQueueDrain(q, hz, *interp_dur, unseen)) return 0;
  *interp_dur = 0.0;
  if (hz > 0) {
    const double ticks = fmax(1.0, floor((double)(*ema_ns) * 0.5e-9 * (double)hz + 1e-3));
    const double least = fmax(0.004, ticks / (double)hz - fmin(0.002, 0.25 / (double)hz));
    if (least < *real_dur) *real_dur = least;
  }
  return 1;
}

// A real picture without an in-between one (history restart, a drawable that did not come): it stays as far from the real picture
// before it as in a whole pair, or it would come half a frame early. 0 = at once: nothing before it to keep the distance from
// (`had_prev_paired`), or the picture before is itself still waiting (q->now_ns is set).
static inline double xnFgLoneDuration(const XnFgQueue *q, uint64_t ema_ns, int hz, int had_prev_paired, int catch_up, uint64_t unseen) {
  if (!catch_up || !had_prev_paired || !ema_ns || unseen >= XN_FG_UNSEEN_FULL || q->end_ns > q->now_ns) return 0.0;
  const double whole = (double)ema_ns * 1e-9;
  if (hz <= 0) return fmax(0.0, whole - 0.002);
  const double half = 0.5 * whole * (double)hz;
  const double ticks = fmax(1.0, floor(half + 1e-3)) + fmax(1.0, round(half));
  return ticks / (double)hz - fmin(0.002, 0.25 / (double)hz);
}

typedef struct {
  uint64_t last_interp_ns;
  uint64_t last_real_ns;
  int64_t  correction_ns;
} XnFgPhaseState;

// Convert MTLDrawable.presentedTime (seconds) safely to monotonic nanoseconds (0 on invalid/non-finite).
static inline uint64_t xnFgPresentedTimeNs(double presented_sec) {
  if (!(presented_sec > 0.0) || !isfinite(presented_sec)) return 0ull;
  double ns_d = presented_sec * 1e9;
  if (!(ns_d > 0.0) || ns_d >= (double)UINT64_MAX) return 0ull;
  return (uint64_t)ns_d;
}

// Update the phase correction from the times pictures were really shown (under the display clock lock).
// - Active at hz > 60, in a window and full screen.
// - Resets on stalls (> 60 ms), unpaired callbacks, or zero / non-monotonic / stale timestamps.
// - 0.5 ms deadband, at most ±1.0 ms per pair, limited to [-4.0 ms, +min(10.0 ms, 0.5 * target_half)].
static inline int64_t xnFgPhaseUpdate(XnFgPhaseState *st, int hz,
                                      int interp, uint64_t ns, uint64_t prev) {
  if (!st) return 0;
  if (hz <= 60 ||
      !ns || !prev || ns <= prev || (ns - prev) > (uint64_t)XN_FG_PHASE_STALL_NS) {
    st->last_interp_ns = 0;
    st->last_real_ns = 0;
    st->correction_ns = 0;
    return 0;
  }
  if (interp) {
    st->last_interp_ns = ns;
    st->last_real_ns = prev;
    return st->correction_ns;
  }
  if (st->last_interp_ns == prev && st->last_real_ns && prev > st->last_real_ns) {
    const int64_t r_to_i = (int64_t)(prev - st->last_real_ns);
    const int64_t i_to_r = (int64_t)(ns - prev);
    const int64_t error = (r_to_i - i_to_r) / 2;
    const int64_t target = (r_to_i + i_to_r) / 2;
    int64_t hi = target / 2;
    if (hi > XN_FG_PHASE_MAX_NS) hi = XN_FG_PHASE_MAX_NS;
    if (hi < 0) hi = 0;
    const int64_t lo = XN_FG_PHASE_MIN_NS;
    int64_t cur = st->correction_ns;
    if (error <= -XN_FG_PHASE_DEADBAND_NS || error >= XN_FG_PHASE_DEADBAND_NS) {
      int64_t delta = error / 4;
      if (delta == 0) delta = (error > 0) ? 1 : -1;
      if (delta > XN_FG_PHASE_STEP_NS) delta = XN_FG_PHASE_STEP_NS;
      if (delta < -XN_FG_PHASE_STEP_NS) delta = -XN_FG_PHASE_STEP_NS;
      cur += delta;
    }
    if (cur > hi) cur = hi;
    if (cur < lo) cur = lo;
    st->correction_ns = cur;
    st->last_interp_ns = 0;
  }
  return st->correction_ns;
}

// Apply phase correction to the real drawable's minimum presentation duration.
static inline double xnFgApplyCorrection(double duration, int hz,
                                         int interpolated, int64_t correction_ns) {
  if (interpolated || !(duration > 0.0) || hz <= 60) return duration;
  double d = duration + 1e-9 * (double)correction_ns;
  if (d < 0.004) d = 0.004;
  if (d > 0.045) d = 0.045;
  return d;
}

#endif
