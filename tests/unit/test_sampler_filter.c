// xnSamplerFilter against what it replaced: only an anisotropic sampler that asks for no blending between levels changes.
#include "../../src/app/xn_sampler_filter.h"
#include <stdio.h>
static uint32_t before(uint32_t mag, uint32_t min, uint32_t mip, uint32_t mode, uint32_t cmp) {
  uint32_t aniso = (mag >= 2u || min >= 2u) ? 1u : 0u;
  uint32_t compares = (cmp >= 2u && cmp <= 7u) ? 1u : 0u;
  uint32_t red = (mode == 1u) ? 2u : (mode == 2u) ? 3u : compares;
  uint32_t lin_min = (min == 1u || min == 3u) ? 1u : 0u;
  uint32_t lin_mag = (mag == 1u || mag == 3u) ? 1u : 0u;
  uint32_t filt = aniso ? 0x55u : ((lin_min << 4) | (lin_mag << 2) | (mip == 2u ? 1u : 0u));
  return red << 7 | filt;
}
int main(void) {
  uint32_t n = 0, changed = 0, bad = 0;
  for (uint32_t mag = 0; mag < 4; mag++) for (uint32_t min = 0; min < 4; min++) for (uint32_t mip = 0; mip < 3; mip++)
  for (uint32_t mode = 0; mode < 4; mode++) for (uint32_t cmp = 0; cmp < 10; cmp++, n++) {
    uint32_t red, a = before(mag, min, mip, mode, cmp), b = xnSamplerFilter(mag, min, mip, mode, cmp, &red);
    const int differs = (mag >= 2 || min >= 2) && mip != 2;
    changed += a != b;
    if (b != (differs ? a & ~1u : a) || (b & 1u) != (mip == 2) || red != (b >> 7)) {
      if (bad++ < 8) printf("FAIL mag %u min %u mip %u mode %u cmp %u: %x, was %x\n", mag, min, mip, mode, cmp, b, a);
    }
  }
  printf("sampler filter: %u combinations, %u changed (anisotropic without blending between levels), %u wrong\n", n, changed, bad);
  return bad != 0 || changed != 960u;
}
