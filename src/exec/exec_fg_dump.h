// exec_fg_dump.h: pixel formats of the pictures present2 hands the interpolator, read on the CPU (exec_dark_watch.inc, film_file in
// exec_metal.m). Header-only C, tested by tests/unit/test_fg_dump.c.
#pragma once
#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_FGD_NONE = 0, XN_FGD_BGRA8, XN_FGD_RGBA8, XN_FGD_RGBA16F, XN_FGD_RGB10A2, XN_FGD_R32F, XN_FGD_RG16F };
static inline uint32_t xn_fgd_bpp(int fmt) {
  switch (fmt) {
    case XN_FGD_BGRA8: case XN_FGD_RGBA8: case XN_FGD_RGB10A2: case XN_FGD_R32F: case XN_FGD_RG16F: return 4u;
    case XN_FGD_RGBA16F: return 8u;
    default: return 0u;
  }
}
static inline float xn_half_to_float(uint16_t h) {
  const uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
  uint32_t bits;
  if (e == 0u) {
    if (m == 0u) bits = s;
    else { float f = (float)m * (1.0f / 16777216.0f); return s ? -f : f; }   // subnormal: m * 2^-24
  } else if (e == 31u) {
    bits = s | 0x7f800000u | (m << 13);
  } else {
    bits = s | ((e + 112u) << 23) | (m << 13);
  }
  float f; memcpy(&f, &bits, 4); return f;
}
// Stored values (no transfer function applied: 8-bit scene planes are display-encoded, half planes linear / HDR).
static inline void xn_fgd_rgb_at(const uint8_t *px, int fmt, float rgb[3]) {
  switch (fmt) {
    case XN_FGD_BGRA8: rgb[0] = px[2] / 255.0f; rgb[1] = px[1] / 255.0f; rgb[2] = px[0] / 255.0f; break;
    case XN_FGD_RGBA8: rgb[0] = px[0] / 255.0f; rgb[1] = px[1] / 255.0f; rgb[2] = px[2] / 255.0f; break;
    case XN_FGD_RGBA16F: {
      uint16_t c[3]; memcpy(c, px, 6);
      for (int i = 0; i < 3; i++) rgb[i] = xn_half_to_float(c[i]);
    } break;
    case XN_FGD_RGB10A2: {
      uint32_t v; memcpy(&v, px, 4);
      rgb[0] = (v & 0x3ffu) / 1023.0f; rgb[1] = ((v >> 10) & 0x3ffu) / 1023.0f; rgb[2] = ((v >> 20) & 0x3ffu) / 1023.0f;
    } break;
    default: rgb[0] = rgb[1] = rgb[2] = 0.0f; break;
  }
}
static inline int xn_fgd_mkdir(const char *dir) { return mkdir(dir, 0755) == 0 || errno == EEXIST; }

#ifdef __cplusplus
}
#endif
