// exec_fg_math.h: frame-generation constants and rules shared by exec_metal.m and tests/unit/test_fg_guard.cpp.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// MTL4FXFrameInterpolator.motionVectorScaleX/Y for FFX guide motion (render pixels after fgMvScale, prev - cur). The interpolator wants
// motion in motion-texture (input / render) pixels: MetalFX FrameGenImpl<MFXDevice4>::encodeTo (macOS 27.2 dyld cache) sets the shader
// constant m_motionVectorScale = motionVectorScale * outputSize / contentSize and m_contentScale = contentSize / outputSize, and
// splatAppMotionVectors / upsampleAppMotionVectors (MetalFX default.metallib) only ever use their product on the motion grid. So the FFX
// scale passes through unchanged; output-pixel scaling would over-warp by out / in. The sign already matches (prev - cur in both APIs).
static inline void xn_fg_fi_mv_scale(const float ffx_scale[2], float out[2]) {
  out[0] = ffx_scale[0];
  out[1] = ffx_scale[1];
}

// fg_guard FgGuardArgs.mv_to_out: guide motion (render pixels * fgMvScale) to scene-output pixels.
static inline void xn_fg_mv_to_out(const float ffx_scale[2], uint32_t out_w, uint32_t out_h,
                                   uint32_t motion_w, uint32_t motion_h, float out[2]) {
  out[0] = motion_w ? ffx_scale[0] * (float)out_w / (float)motion_w : 0.0f;
  out[1] = motion_h ? ffx_scale[1] * (float)out_h / (float)motion_h : 0.0f;
}

// Guides are taken once for each upscale, however many upscalers are tried for it (FSR 4 or Arm's may refuse after they were taken). no: a new
// number for each upscale the game asks for, from 1. 1: take them now.
static inline int xn_fg_guides_first(uint64_t *taken_for, uint64_t no) {
  if (*taken_for == no) return 0;
  *taken_for = no;
  return 1;
}
// Does the history of the frame generation begin anew with guides taken in front of FSR 4? title: the game says so. no_history: FSR 4 begins anew.
// stood_in: Apple's upscaler made the last picture in FSR 4's place. Then FSR 4 begins anew each time it is tried, and that is no cut: the change
// itself resets, once each way (xn_fg_change_resets).
static inline int xn_fg_guides_reset(int title, int no_history, int stood_in) { return title || (no_history && !stood_in); }
static inline int xn_fg_change_resets(int stood_in_before, int stands_in_now) { return !stood_in_before != !stands_in_now; }

// A network of the frame generation is made for one picture size and one size of depth and motion (0: any). 0: it can not make this pair.
static inline int xn_fg_net_fits(const uint32_t made[4], uint32_t w, uint32_t h, uint32_t in_w, uint32_t in_h) {
  return made[0] == w && made[1] == h && (!made[2] || made[2] == in_w) && (!made[3] || made[3] == in_h);
}

// An interpolator that was replaced may go once the ticket and the present that may still run it have both ended.
static inline int xn_fg_old_done(uint64_t ticket, uint64_t ended, uint64_t present, uint64_t present_ended) {
  return ticket <= ended && present <= present_ended;
}

#ifdef __cplusplus
}
#endif
