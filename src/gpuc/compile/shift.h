// shift.h: the level shift of a sampler that the shader carries itself, for our Metal text. The game's textures are read finer than the small picture asks for (execSamplerBias, exec_sampler.h): samplers
// from the title's tables and the converter route's constant ones have that in the Metal sampler. A `constexpr sampler` cannot, so the read adds it, from buffer 0: it follows the picture size.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include "shader.h"
#include "../../exec/exec_sampler.h"
enum { GPU_SHIFT_TEXT = 112 };
// Reads that the chip or a gradient gives a level, and the question for that level, get the shift; a read that names its level stays as the title means it. (A Metal sampler with a bias shifts that one too: a
// shader that asks for the level and then reads at it has the shift once here.) Gradients through an anisotropic sampler stay as they are: made shorter, they give another level than the sampler's bias does.
static inline int gpuSampAniso(const uint32_t w[4]) { return ((w[2] >> 21) & 5u) && ((w[0] >> 9) & 7u); }
// out: what a read adds to its level, as Metal text; empty: nothing. Without SHADER_PIXEL_FORM_SHIFT it is the title's own bias alone.
static inline void gpuReadShift(char out[GPU_SHIFT_TEXT], const uint32_t w[4], int cmp, int shift) {
  const float own = execSamplerBias(w, 1, 0.0f);
  out[0] = 0;
  if (shift && execSamplerBias(w, cmp, -4.0f) != execSamplerBias(w, cmp, 0.0f))   // dispatch[1]: the picture's shift or zero, pixel stage only (exec_metal.m, pixelEnv)
    snprintf(out, GPU_SHIFT_TEXT, own > 0.0f ? "max(-4.0f, %.6ff + as_type<float>(env.dispatch[1]))" : "max(-4.0f, min(%.6ff, as_type<float>(env.dispatch[1])))", own);
  else if (own != 0.0f) snprintf(out, GPU_SHIFT_TEXT, "%.6ff", own);
}
// The answer to a level question (image_get_lod) through such a sampler, as Metal gives it with the bias in the sampler: the level the read would take, clamped to the sampler's and the texture's levels.
static inline void gpuLodShift(char clamped[2 * GPU_SHIFT_TEXT + 96], const uint32_t w[4], const char *level, const char *texture) {
  const float top = (float)((w[1] >> 12) & 4095u) / 256.0f;   // gpuReadShift takes only samplers whose lowest level is 0
  snprintf(clamped, 2 * GPU_SHIFT_TEXT + 96, "clamp(%s, 0.0f, min(%.6ff, float(%s.get_num_mip_levels() - 1u)))", level, top, texture);
}
