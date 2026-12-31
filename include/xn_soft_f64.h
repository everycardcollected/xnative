// Apple GPUs lack double precision addition, so the converter emulates v_add_f64 with integers for these shaders.
// XNATIVE_SOFT_F64=0 selects our Metal code instead, and SHADER_OPT_SOFT_F64 distinguishes the cached versions.
#pragma once
#include <stdint.h>
#include <stdlib.h>
static inline int xnSoftF64(uint64_t guest) {
  switch (guest) {
    case 0x6b144e717520e055ull:   // light beams, by tiles
    case 0x6b4555189ad044a1ull: { // light beams under water
      const char *t = getenv("XNATIVE_SOFT_F64");
      return !t || !t[0] || atoi(t) != 0;   // Rounding can differ from the Metal code by one step.
    }
    default: return 0;
  }
}
