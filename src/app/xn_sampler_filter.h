// CreateSamplerX's filter words as a D3D12_FILTER. mag, min: 0 point, 1 linear, 2 and 3 anisotropic; mip: 0 none, 1 point, 2 linear.
#ifndef XN_SAMPLER_FILTER_H
#define XN_SAMPLER_FILTER_H
#include <stdint.h>
static inline uint32_t xnSamplerFilter(uint32_t mag, uint32_t min, uint32_t mip, uint32_t mode, uint32_t cmp, uint32_t *red) {
  *red = mode == 1u ? 2u : mode == 2u ? 3u : cmp >= 2u && cmp <= 7u ? 1u : 0u;   // minimum, maximum, comparison
  // Open: 2 may mean anisotropic without blending texels (the hardware has both); both are made linear here.
  const uint32_t f = mag >= 2u || min >= 2u ? 0x54u : (min == 1u) << 4 | (mag == 1u) << 2;
  return *red << 7 | f | (mip == 2u);
}
#endif
