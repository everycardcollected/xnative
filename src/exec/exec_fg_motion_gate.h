// exec_fg_motion_gate.h: drops the generated frame while the whole picture moves too fast for it. Header-only C, no framework dependency:
// shared by exec_metal.m (the P2 hook, the fg_motion_stats kernel) and tests/unit/test_fg_motion_gate.c.
// Per real pair, over the guide motion texture the interpolator consumes (RG16Float, FFX prev - cur in render pixels): every valid texel
// (finite, |component| <= 4096 render px) becomes output-pixel motion o = mv * mv_to_out (exec_fg_math.h xn_fg_mv_to_out) and s = |o|^2.
// The GPU counts N = valid texels, H = count(s > hi_px^2), L = count(s > lo_px^2), and the exact nearest-rank 95th percentile p95
// satisfies
// p95 > hi_px   <=>  20 H > N        p95 <= lo_px  <=>  20 L <= N
// because p95 > T <=> more than N - ceil(0.95 N) = floor(N / 20) values exceed T. No histogram, no sort.
// Hysteresis, one step per real pair, applied to that same pair when its P2 completes:
// showing: 20 H > N suppresses this pair's synthetic frame and enters 'suppressed'; otherwise it is shown.
// suppressed: 20 L <= N counts streak up, and XN_FG_GATE_STREAK resumes; anything faster sets streak = 0.
// any state: N == 0, stale or inconsistent stats, or a history reset (camera cut, dropped present, FI recreated) shows the real frame
// only and sets streak = 0.
// While suppressed with streak == 0, encoding MTL4FXFrameInterpolator is skipped (1.6 to 2 ms of GPU time), but fg_motion_stats still
// runs every pair. As soon as streak >= 1, MetalFX resumes with shouldResetHistory=1, so its history is warm when frames are shown again.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// In a street at 25 m/s (85 to 128 px) palms, cars ahead and the road come out clean; near things leaving the picture at its edge tear.
enum { XN_FG_GATE_HI_PX = 128, XN_FG_GATE_LO_PX = 96, XN_FG_GATE_STREAK = 3 };
typedef struct { uint32_t hi_px, lo_px, streak; float hi2, lo2; } XnFgGateCfg;

static inline XnFgGateCfg xn_fg_gate_cfg(uint32_t hi_px, uint32_t lo_px, uint32_t streak) {
  XnFgGateCfg c;
  c.hi_px = hi_px;
  c.lo_px = lo_px;
  c.streak = streak;
  if (c.lo_px > c.hi_px) c.lo_px = c.hi_px;
  c.hi2 = (float)c.hi_px * (float)c.hi_px;   // exact: <= 8192^2 = 2^26
  c.lo2 = (float)c.lo_px * (float)c.lo_px;
  return c;
}

// GPU interface (== fg_motion_stats below). Both live in the present2 slot's shared, resident 4 KiB args buffer (exec_metal.m p2ArgsBuf):
// the CPU writes the args and zeroes the result before the P2 is committed, the GPU adds into the result, the CPU reads it in the P2's
// completion path (t_show2). The slot is not re-encoded before that read (p2State), so no wait is needed.
enum { XN_FG_GATE_ARGS_OFF = 1536u, XN_FG_GATE_OUT_OFF = 1568u };
typedef struct { float mv_to_out[2]; float hi2, lo2; uint32_t seq, pad[3]; } XnFgGateArgs;
typedef struct { uint32_t valid_n, hi_n, lo_n, seq; } XnFgGateStats;
_Static_assert(sizeof(XnFgGateArgs) == 32, "XnFgGateArgs == FgMotionStatsArgs");
_Static_assert(sizeof(XnFgGateStats) == 16, "XnFgGateStats == fg_motion_stats out[4]");
_Static_assert(XN_FG_GATE_ARGS_OFF + sizeof(XnFgGateArgs) <= XN_FG_GATE_OUT_OFF &&
               XN_FG_GATE_OUT_OFF + sizeof(XnFgGateStats) <= 4092u, "gate records inside the 4 KiB P2 args buffer");

// One texel, bit for bit what the kernel does: bit 0 valid, bit 1 s > lo2, bit 2 s > hi2. s uses an explicit fused
// multiply-add on both sides (fmaf here, fma in MSL) so neither compiler's contraction choice can move a texel.
static inline uint32_t xn_fg_gate_texel(float mx, float my, const float mv_to_out[2], float hi2, float lo2) {
  if (!isfinite(mx) || !isfinite(my) || fabsf(mx) > 4096.0f || fabsf(my) > 4096.0f) return 0u;
  const float ox = mx * mv_to_out[0], oy = my * mv_to_out[1];
  const float s = fmaf(ox, ox, oy * oy);
  return 1u | (s > lo2 ? 2u : 0u) | (s > hi2 ? 4u : 0u);
}
static inline void xn_fg_gate_accum(XnFgGateStats *st, uint32_t bits) {
  st->valid_n += bits & 1u;
  st->lo_n += (bits >> 1) & 1u;
  st->hi_n += (bits >> 2) & 1u;
}

// Exact nearest-rank p95 predicates (see the top of the file). 64-bit products: no overflow for any N.
static inline int xn_fg_gate_p95_above(uint32_t over, uint32_t n) { return 20ull * over > (uint64_t)n; }
static inline int xn_fg_gate_p95_at_most(uint32_t over, uint32_t n) { return 20ull * over <= (uint64_t)n; }

typedef struct {
  int suppressed;            // 1: synthetic frames suppressed until the recovery streak completes
  uint32_t streak;           // consecutive p95 <= lo_px pairs while suppressed
  uint32_t last_seq;         // newest stats sequence applied (stale = older or equal: decided, never applied)
  uint64_t frames;           // pairs evaluated
  uint64_t shown;            // pairs whose synthetic frame the gate let through
  uint64_t suppressed_n;     // pairs shown as the real frame only (high motion, recovering, invalid, reset)
  uint64_t suppress_events;  // showing -> suppressed transitions
  uint64_t resumed;          // suppressed -> showing transitions
  uint64_t invalid;          // N == 0 / stale or inconsistent statistics
  uint64_t resets;           // history-reset pairs
  uint64_t stale;            // statistics older than an already applied pair
  double max_hi_pct;         // max 100 * H / N over valid pairs
  double last_hi_pct, last_lo_pct;
} XnFgGate;
enum { XN_FG_GATE_EV_NONE = 0, XN_FG_GATE_EV_SUPPRESS = 1, XN_FG_GATE_EV_RESUME = 2 };

// The statistics this P2 carried are usable: the kernel ran for this sequence and the counts are consistent
// (H <= L <= N <= texels, since hi2 >= lo2).
static inline int xn_fg_gate_stats_ok(const XnFgGateStats *st, uint32_t want_seq, uint64_t texels) {
  return st && want_seq && st->seq == want_seq && st->valid_n > 0u && st->hi_n <= st->lo_n &&
         st->lo_n <= st->valid_n && (uint64_t)st->valid_n <= texels;
}

// One real pair. reset: this pair reset the interpolator's history. stats: NULL or unusable -> invalid. seq: the
// pair's sequence (> 0, increasing in submission order). Returns 1 = show the synthetic frame, 0 = real frame only;
// *ev (optional) reports a transition.
static inline int xn_fg_gate_step(XnFgGate *g, const XnFgGateCfg *c, const XnFgGateStats *st, int stats_ok,
                                  int reset, uint32_t seq, int *ev) {
  if (ev) *ev = XN_FG_GATE_EV_NONE;
  g->frames++;
  if (seq && seq <= g->last_seq) {   // out of order: decide from the current state, change nothing
    g->stale++;
    const int show = !g->suppressed && stats_ok && !reset && !xn_fg_gate_p95_above(st->hi_n, st->valid_n);
    if (show) g->shown++; else g->suppressed_n++;
    return show;
  }
  if (seq) g->last_seq = seq;
  if (reset || !stats_ok) {
    if (reset) g->resets++; else g->invalid++;
    g->streak = 0u;
    g->suppressed_n++;
    return 0;
  }
  const double n = (double)st->valid_n;
  g->last_hi_pct = 100.0 * (double)st->hi_n / n;
  g->last_lo_pct = 100.0 * (double)st->lo_n / n;
  if (g->last_hi_pct > g->max_hi_pct) g->max_hi_pct = g->last_hi_pct;
  if (!g->suppressed) {
    if (xn_fg_gate_p95_above(st->hi_n, st->valid_n)) {
      g->suppressed = 1;
      g->streak = 0u;
      g->suppress_events++;
      g->suppressed_n++;
      if (ev) *ev = XN_FG_GATE_EV_SUPPRESS;
      return 0;
    }
    g->shown++;
    return 1;
  }
  if (xn_fg_gate_p95_at_most(st->lo_n, st->valid_n)) {
    if (++g->streak >= c->streak) {
      g->suppressed = 0;
      g->streak = 0u;
      g->resumed++;
      g->shown++;
      if (ev) *ev = XN_FG_GATE_EV_RESUME;
      return 1;
    }
  } else {
    g->streak = 0u;
  }
  g->suppressed_n++;
  return 0;
}

// Packed atomic snapshot of (suppressed, streak) shared from finishQ (t_show2) to exec thread (P2 encode).
// Bit 0: suppressed (0/1). Bits 1..31: recovery streak count. Single 32-bit word prevents tearing across transitions.
static inline uint32_t xn_fg_gate_pack_state(const XnFgGate *g) {
  return (g->suppressed ? 1u : 0u) | ((g->streak & 0x7fffffffu) << 1);
}
static inline int xn_fg_gate_state_suppressed(uint32_t packed) { return (int)(packed & 1u); }
static inline uint32_t xn_fg_gate_state_streak(uint32_t packed) { return packed >> 1; }

// Should the exec thread skip encoding MTL4FXFrameInterpolator (and its guard/idst composite) for this P2: fg_motion_stats encoded on ce0
// (so t_show2 can detect recovery), currently suppressed, and not yet recovering (streak == 0)?
static inline int xn_fg_gate_should_skip_encode(uint32_t packed_state, int has_stats) {
  return has_stats &&
         xn_fg_gate_state_suppressed(packed_state) && xn_fg_gate_state_streak(packed_state) == 0u;
}

// Exec-thread skip-encode / warm-up resume planner for one FG P2 pair.
//   *skipped_fi_encode : persistent exec-thread flag (1 if a prior pair skipped FI encode without a subsequent FI run)
//   *out_skip_fi       : 1 = skip [fi encodeToCommandBuffer:] and guard/idst composite (real frame only)
//   *out_fi_reset      : 1 = encode fi with shouldResetHistory=YES (warm-up frame; do not composite idst)
//   *out_gate_reset    : value for p2Gate[slot].reset (scene_reset ONLY; never 1 for warm-up resume so streak advances)
static inline void xn_fg_gate_encode_plan(int *skipped_fi_encode, uint32_t packed_state,
                                          int has_stats, int scene_reset, int *out_skip_fi, int *out_fi_reset,
                                          int *out_gate_reset) {
  const int skip_fi = xn_fg_gate_should_skip_encode(packed_state, has_stats);
  *out_skip_fi = skip_fi;
  *out_gate_reset = scene_reset ? 1 : 0;
  if (skip_fi) {
    *skipped_fi_encode = 1;
    *out_fi_reset = 1;
  } else {
    *out_fi_reset = (scene_reset || *skipped_fi_encode) ? 1 : 0;
    *skipped_fi_encode = 0;
  }
}

// The exit / window-close line.
static inline int xn_fg_gate_fmt(const XnFgGate *g, const XnFgGateCfg *c, char *buf, size_t n) {
  return snprintf(buf, n,
                  "[FG_MOTION_GATE] on=1 frames=%llu shown=%llu suppressed=%llu suppress_events=%llu resumed=%llu "
                  "invalid=%llu resets=%llu stale=%llu max_hi_pct=%.2f state=%s hi_px=%u lo_px=%u streak=%u",
                  (unsigned long long)g->frames, (unsigned long long)g->shown,
                  (unsigned long long)g->suppressed_n, (unsigned long long)g->suppress_events,
                  (unsigned long long)g->resumed, (unsigned long long)g->invalid, (unsigned long long)g->resets,
                  (unsigned long long)g->stale, g->max_hi_pct, g->suppressed ? "suppressed" : "showing", c->hi_px,
                  c->lo_px, c->streak);
}

// fg_motion_stats (Metal 4; compiled at FG init). Dispatch: 16x16 threadgroups covering the motion texture (dispatchThreadgroups, partial
// edge groups masked). buffer(0) = XnFgGateArgs, buffer(1) = XnFgGateStats (zeroed by the CPU), texture(0) = the guide motion. Per group:
// simd_sum per SIMD group, one threadgroup combine, at most three device atomics; group (0,0) stamps seq.
static const char xn_fg_motion_stats_msl[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "\n"
    "struct FgMotionStatsArgs { float2 mv_to_out; float hi2, lo2; uint seq, pad0, pad1, pad2; };\n"
    "\n"
    "kernel void fg_motion_stats(texture2d<float, access::read> motion [[texture(0)]],\n"
    "                            constant FgMotionStatsArgs &a [[buffer(0)]],\n"
    "                            device atomic_uint *out [[buffer(1)]],\n"
    "                            uint2 gid [[thread_position_in_grid]],\n"
    "                            uint2 group [[threadgroup_position_in_grid]],\n"
    "                            uint lid [[thread_index_in_threadgroup]],\n"
    "                            uint sg [[simdgroup_index_in_threadgroup]],\n"
    "                            uint lane [[thread_index_in_simdgroup]],\n"
    "                            uint nsg [[simdgroups_per_threadgroup]]) {\n"
    "  threadgroup uint part[3][32];\n"
    "  uint v = 0, l = 0, h = 0;\n"
    "  if (gid.x < motion.get_width() && gid.y < motion.get_height()) {\n"
    "    float2 mv = motion.read(gid).xy;\n"
    "    if (all(isfinite(mv)) && all(abs(mv) <= 4096.0f)) {\n"
    "      float2 o = mv * a.mv_to_out;\n"
    "      float s = fma(o.x, o.x, o.y * o.y);\n"
    "      v = 1;\n"
    "      l = s > a.lo2 ? 1u : 0u;\n"
    "      h = s > a.hi2 ? 1u : 0u;\n"
    "    }\n"
    "  }\n"
    "  uint sv = simd_sum(v), sl = simd_sum(l), sh = simd_sum(h);\n"
    "  if (lane == 0) { part[0][sg] = sv; part[1][sg] = sh; part[2][sg] = sl; }\n"
    "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "  if (lid == 0) {\n"
    "    uint tv = 0, th = 0, tl = 0;\n"
    "    for (uint i = 0; i < nsg; i++) { tv += part[0][i]; th += part[1][i]; tl += part[2][i]; }\n"
    "    if (tv) atomic_fetch_add_explicit(&out[0], tv, memory_order_relaxed);\n"
    "    if (th) atomic_fetch_add_explicit(&out[1], th, memory_order_relaxed);\n"
    "    if (tl) atomic_fetch_add_explicit(&out[2], tl, memory_order_relaxed);\n"
    "    if (group.x == 0 && group.y == 0) atomic_store_explicit(&out[3], a.seq, memory_order_relaxed);\n"
    "  }\n"
    "}\n";
enum { XN_FG_GATE_TG = 16 };

#ifdef __cplusplus
}
#endif
