// Paired composite: comp2d_pair replaces the interpolated-frame comp2d (guarded -> idst) and the real-frame comp2d (src0 -> dst) that
//    present2 encodes back to back in one encoder with no barrier between them. That holds on the unfused FG path unless MetalFX post
//    scaling runs (mfx_post: the interpolated composite goes to a scratch texture, a spatial scaler and its own encoder end). Both
//    dispatches use the same composite size, sharpen and UI plane (cw x ch, sharpen, t1 / srgb1); the gate checks the sizes anyway.
#ifndef XNATIVE_EXEC_P2_TILED_H
#define XNATIVE_EXEC_P2_TILED_H
#include <stdint.h>

typedef struct {
  int have_pipe;        // comp2d_pair compiled
  int mfx_post;         // MetalFX post scaling of the composite (the interpolated composite leaves the encoder)
  int same_encoder;     // the real-frame comp2d would join the interpolated frame's encoder (present2's fused_ce)
  uint32_t icomp_w, icomp_h;   // interpolated composite target (idst)
  uint32_t comp_w, comp_h;     // real-frame composite target (comp = dst)
  uint32_t cw, ch;             // both comp2d dispatch sizes
} XnP2PairIn;

static inline int xn_p2_pair_ok(const XnP2PairIn *in) {
  return in->have_pipe && !in->mfx_post && in->same_encoder && in->cw > 0u && in->ch > 0u &&
         in->icomp_w == in->cw && in->icomp_h == in->ch && in->comp_w == in->cw && in->comp_h == in->ch;
}

// == exec_kernels.inc CompPairArgs (comp2d_pair, comp2d_pair_fast)
typedef struct { uint32_t has0a, srgb0a, has0b, srgb0b, has1, srgb1, dw, dh, sharpen, pad0, pad1, pad2; } XnCompPairArgs;

// comp2d_pair_fast replaces comp2d_pair (same arguments and bindings) only where it computes the same
// thing: both scene planes present and linear (has0 = 1, srgb0 = 0), sharpen == 2, and the two scene textures the same size, which is not
// the composite size (so comp2d_pair runs comp_upscale_cr(.., 2) on both planes and the kernel shares the tap positions / weights).
// Anything else keeps comp2d_pair.
typedef struct {
  int have_pipe;                // comp2d_pair_fast compiled
  const XnCompPairArgs *a;      // the comp2d_pair args the dispatch would use
  uint32_t t0a_w, t0a_h;        // texture 0 (interpolated scene)
  uint32_t t0b_w, t0b_h;        // texture 3 (real-frame scene)
} XnP2PairFastIn;

static inline int xn_p2_pair_fast_ok(const XnP2PairFastIn *in) {
  const XnCompPairArgs *a = in->a;
  return in->have_pipe && a && a->has0a == 1u && a->has0b == 1u && a->srgb0a == 0u && a->srgb0b == 0u &&
         a->sharpen == 2u && in->t0a_w > 0u && in->t0a_h > 0u && in->t0a_w == in->t0b_w && in->t0a_h == in->t0b_h &&
         !(in->t0a_w == a->dw && in->t0a_h == a->dh);
}
// comp2d_pair_fast threadgroup edge: 16 (16x16) when the pipeline allows 256 threads, else 8 (8x8, as
// comp2d_pair).
static inline uint32_t xn_p2_pair_fast_tg(uint32_t max_threads) {
  return max_threads >= 256u ? 16u : 8u;
}

// Skip the fg_guard dispatch, the guarded texture and its barrier when fg_guard changes nothing:
// - the 3x3 clamp is off ((ga.flags & 2u) == 0u, the default), so fg_guard only repairs non-finite values;
// - fg_out is UNORM8 (BGRA8Unorm / RGBA8Unorm), so every texel is finite;
// - scene_fmt == fg_fmt, and no title isolation / spatial scaler / check / dump reads guarded.
// The consumers (comp2d / comp2d_pair / comp2d_pair_fast) read only .rgb of t0, so binding fg_out directly gives the same bits.
typedef struct {
  int is_unorm8;    // fg_fmt == BGRA8Unorm || fg_fmt == RGBA8Unorm
  int same_fmt;     // scene_fmt == fg_fmt
  int title;        // title-card isolation pass consumes guarded
  int spatial;      // spatial scaler consumes guarded
  int check;        // a check reads guarded: always 0 in exec_metal.m
  int dump;         // a dump reads guarded: always 0 in exec_metal.m
} XnP2SkipGuardIn;

static inline int xn_p2_skip_guard_ok(const XnP2SkipGuardIn *in) {
  return in && in->is_unorm8 && in->same_fmt &&
         !in->title && !in->spatial && !in->check && !in->dump;
}

// May the fused Catmull-Rom + RCAS upscale of plane 0 run? It does not depend on t1.width >= dw, so a 1080p UI plane (t1 < dw) or a
// single-plane present (t1 == nil) uses it too, instead of mfx_post, which rules out comp2d_pair_fast and adds two spatial scaler passes.
static inline int xn_p2_fused_plane0_ok(int mfx_present, int has_t0,
                                        uint32_t t0_w, uint32_t t0_h, uint32_t dw, uint32_t dh) {
  return mfx_present && has_t0 && t0_w >= 1600u &&
         t0_w <= dw && t0_h <= dh && (t0_w < dw || t0_h < dh);
}
#endif
