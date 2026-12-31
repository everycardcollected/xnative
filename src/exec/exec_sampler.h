// exec_sampler.h: sampler decoding shared by native and MSC samplers. This one decodes SQ_IMG_SAMP_WORD2's signed 6.8 bias.
#ifndef XN_EXEC_SAMPLER_H
#define XN_EXEC_SAMPLER_H
#include <math.h>
#include <stdint.h>

#ifdef __OBJC__
#import <Metal/Metal.h>
// samplerNative packs D3D12 reductions 2/3 as SQ_IMG_SAMP 1/2.
// Metal ignores reduction unless all three filters are linear. Preserve
// point-only sampling, reject mixed footprints we cannot represent.
static inline BOOL execSamplerReduction(MTLSamplerDescriptor *s, uint32_t word0) {
  unsigned mode = (word0 >> 29) & 3u;
  if (!mode) return YES;
  if (mode == 3) return NO;
  if (@available(macOS 26.0, *)) {
    if (s.minFilter != MTLSamplerMinMagFilterLinear || s.magFilter != MTLSamplerMinMagFilterLinear)
      return s.minFilter == s.magFilter && s.mipFilter != MTLSamplerMipFilterLinear;
    s.reductionMode = mode == 1 ? MTLSamplerReductionModeMinimum : MTLSamplerReductionModeMaximum;
    s.lodMinClamp = fmaxf(0, s.lodMinClamp);
    s.lodMaxClamp = fmaxf(s.lodMinClamp, s.lodMaxClamp);
    if (s.mipFilter == MTLSamplerMipFilterNotMipmapped)
      s.lodMinClamp = s.lodMaxClamp = 0;
    s.mipFilter = MTLSamplerMipFilterLinear;
    return YES;
  }
  return NO;
}
#endif

static inline float execSamplerBias(const uint32_t w[4], int compare, float scene_bias) {
  float guest = (float)((int32_t)(w[2] << 18) >> 18) / 256.0f;
  // Hardware bias affects explicit SampleLevel too. Only compensate linear
  // trilinear material samplers (anisotropic or MaxAnisotropy == 1, lodMin == 0,
  // lodMax > 1), never point/nearest, comparison, reduction, or fixed-LOD
  // samplers. When guest already specifies a negative sharpening bias, use
  // min(guest, scene_bias) to avoid double-sharpening/shimmering; when guest
  // specifies a positive softening bias, shift by scene_bias; clamp floor -4.
  if (!(scene_bias < 0.0f) || compare || (w[0] & (3u << 29)) || (w[0] & (7u << 12)) ||
      ((w[2] >> 20) & 5u) != 5u || ((w[2] >> 26) & 3u) != 2u ||
      (w[1] & 4095u) || ((w[1] >> 12) & 4095u) <= 256u)
    return guest;
  float out = (guest > 0.0f) ? (guest + scene_bias) : fminf(guest, scene_bias);
  return fmaxf(-4.0f, out);
}

// Eligible raw dynamic S# sampler rows in exec_metal.m initRawSamplers():
// - Rows 193..208: anisotropic 16x trilinear (ax * ay)
// - Rows 257..272: border * lin * ml * an, only when lin==1 && ml==1 && an==1 (rows 264, 272)
// Never bias point/nearest, non-mipmapped, comparison, or non-anisotropic raw rows. Raw dynamic S# shaders already apply guest w2 bias
// via shader bias()/gradient2d(), which Metal adds on top of MTLSamplerState.lodBias. Halve and clamp to [-0.5, 0], or normal/roughness
// maps sparkle at Performance/Balanced scales.
static inline float execRawSamplerBias(uint32_t row, int compare, float scene_bias) {
  if (compare || !(scene_bias < 0.0f)) return 0.0f;
  float raw_bias = fmaxf(-0.5f, scene_bias * 0.5f);
  if (row >= 193u && row <= 208u) return raw_bias;
  if (row >= 257u && row <= 272u && (((row - 257u) & 7u) == 7u)) return raw_bias;
  return 0.0f;
}
#endif
