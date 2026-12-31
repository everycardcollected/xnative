// Title formats (DXGI numbers): their bits, the Metal format of the same values, and clear values as stored words.
#include "tex_internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
enum { NONE, FLOAT, HALF, SMALL, UINT, SINT, UNORM, SNORM, DEPTHF, DEPTHN, OTHER }; // what a clear converts to
typedef struct { uint8_t format, bytes, block, channels, kind, bits[4], first[4], family; uint16_t metal, stencil; } Row;
#define SAME(b) {b, b, b, b}, {0, b, 2 * b, 3 * b}
static const Row rows[] = {
    {1, 16, 1, 4, NONE, SAME(32), 0, 125, 0}, {2, 16, 1, 4, FLOAT, SAME(32), 0, 125, 0}, {3, 16, 1, 4, UINT, SAME(32), 0, 123, 0}, {4, 16, 1, 4, SINT, SAME(32), 0, 124, 0},
    {9, 8, 1, 4, NONE, SAME(16), 0, 115, 0}, {10, 8, 1, 4, HALF, SAME(16), 0, 115, 0}, {11, 8, 1, 4, UNORM, SAME(16), 0, 110, 0}, {12, 8, 1, 4, UINT, SAME(16), 0, 113, 0},
    {13, 8, 1, 4, SNORM, SAME(16), 0, 112, 0}, {14, 8, 1, 4, SINT, SAME(16), 0, 114, 0},
    {15, 8, 1, 2, NONE, SAME(32), 0, 105, 0}, {16, 8, 1, 2, FLOAT, SAME(32), 0, 105, 0}, {17, 8, 1, 2, UINT, SAME(32), 0, 103, 0}, {18, 8, 1, 2, SINT, SAME(32), 0, 104, 0},
    {19, 4, 1, 1, NONE, SAME(32), 9, 260, 0}, {20, 4, 1, 1, DEPTHF, SAME(32), 9, 260, 0}, {21, 4, 1, 1, NONE, SAME(32), 9, 260, 0}, {22, 4, 1, 1, NONE, SAME(32), 9, 260, 0},
    {23, 4, 1, 4, NONE, {10, 10, 10, 2}, {0, 10, 20, 30}, 0, 90, 0}, {24, 4, 1, 4, UNORM, {10, 10, 10, 2}, {0, 10, 20, 30}, 0, 90, 0}, {25, 4, 1, 4, UINT, {10, 10, 10, 2}, {0, 10, 20, 30}, 0, 91, 0},
    {26, 4, 1, 3, SMALL, {11, 11, 10}, {0, 11, 22}, 0, 92, 0},
    {27, 4, 1, 4, NONE, SAME(8), 0, 70, 0}, {28, 4, 1, 4, UNORM, SAME(8), 0, 70, 0}, {29, 4, 1, 4, UNORM, SAME(8), 0, 71, 0}, {30, 4, 1, 4, UINT, SAME(8), 0, 73, 0},
    {31, 4, 1, 4, SNORM, SAME(8), 0, 72, 0}, {32, 4, 1, 4, SINT, SAME(8), 0, 74, 0},
    {33, 4, 1, 2, NONE, SAME(16), 0, 65, 0}, {34, 4, 1, 2, HALF, SAME(16), 0, 65, 0}, {35, 4, 1, 2, UNORM, SAME(16), 0, 60, 0}, {36, 4, 1, 2, UINT, SAME(16), 0, 63, 0},
    {37, 4, 1, 2, SNORM, SAME(16), 0, 62, 0}, {38, 4, 1, 2, SINT, SAME(16), 0, 64, 0},
    {39, 4, 1, 1, NONE, SAME(32), 0, 55, 0}, {40, 4, 1, 1, DEPTHF, SAME(32), 10, 252, 0}, {41, 4, 1, 1, FLOAT, SAME(32), 0, 55, 0}, {42, 4, 1, 1, UINT, SAME(32), 0, 53, 0}, {43, 4, 1, 1, SINT, SAME(32), 0, 54, 0},
    {44, 4, 1, 1, NONE, SAME(0), 11, 0, 0}, {45, 4, 1, 1, NONE, SAME(0), 11, 0, 0}, {46, 4, 1, 1, NONE, SAME(0), 11, 0, 0}, {47, 4, 1, 1, NONE, SAME(0), 11, 0, 0}, // 24-bit depth: no such Metal format here
    {48, 2, 1, 2, NONE, SAME(8), 0, 30, 0}, {49, 2, 1, 2, UNORM, SAME(8), 0, 30, 0}, {50, 2, 1, 2, UINT, SAME(8), 0, 33, 0}, {51, 2, 1, 2, SNORM, SAME(8), 0, 32, 0}, {52, 2, 1, 2, SINT, SAME(8), 0, 34, 0},
    {53, 2, 1, 1, NONE, SAME(16), 0, 25, 0}, {54, 2, 1, 1, HALF, SAME(16), 0, 25, 0}, {55, 2, 1, 1, DEPTHN, SAME(16), 12, 250, 0}, {56, 2, 1, 1, UNORM, SAME(16), 0, 20, 0},
    {57, 2, 1, 1, UINT, SAME(16), 0, 23, 0}, {58, 2, 1, 1, SNORM, SAME(16), 0, 22, 0}, {59, 2, 1, 1, SINT, SAME(16), 0, 24, 0},
    {60, 1, 1, 1, NONE, SAME(8), 0, 10, 0}, {61, 1, 1, 1, UNORM, SAME(8), 0, 10, 0}, {62, 1, 1, 1, UINT, SAME(8), 0, 13, 0}, {63, 1, 1, 1, SNORM, SAME(8), 0, 12, 0}, {64, 1, 1, 1, SINT, SAME(8), 0, 14, 0},
    {65, 1, 1, 1, UNORM, SAME(8), 0, 1, 0}, {67, 4, 1, 3, OTHER, SAME(0), 0, 93, 0},
    {70, 8, 4, 4, NONE, SAME(0), 1, 130, 0}, {71, 8, 4, 4, NONE, SAME(0), 1, 130, 0}, {72, 8, 4, 4, NONE, SAME(0), 1, 131, 0},
    {73, 16, 4, 4, NONE, SAME(0), 2, 132, 0}, {74, 16, 4, 4, NONE, SAME(0), 2, 132, 0}, {75, 16, 4, 4, NONE, SAME(0), 2, 133, 0},
    {76, 16, 4, 4, NONE, SAME(0), 3, 134, 0}, {77, 16, 4, 4, NONE, SAME(0), 3, 134, 0}, {78, 16, 4, 4, NONE, SAME(0), 3, 135, 0},
    {79, 8, 4, 1, NONE, SAME(0), 4, 140, 0}, {80, 8, 4, 1, NONE, SAME(0), 4, 140, 0}, {81, 8, 4, 1, NONE, SAME(0), 5, 141, 0},
    {82, 16, 4, 2, NONE, SAME(0), 6, 142, 0}, {83, 16, 4, 2, NONE, SAME(0), 6, 142, 0}, {84, 16, 4, 2, NONE, SAME(0), 7, 143, 0},
    {85, 2, 1, 3, UNORM, {5, 6, 5}, {11, 5, 0}, 0, 40, 0}, {86, 2, 1, 4, UNORM, {5, 5, 5, 1}, {10, 5, 0, 15}, 0, 43, 0},
    {87, 4, 1, 4, UNORM, {8, 8, 8, 8}, {16, 8, 0, 24}, 0, 80, 0}, {88, 4, 1, 3, UNORM, {8, 8, 8, 8}, {16, 8, 0, 24}, 0, 80, 0}, {89, 4, 1, 4, UNORM, {10, 10, 10, 2}, {0, 10, 20, 30}, 0, 90, 0}, {90, 4, 1, 4, NONE, SAME(0), 0, 80, 0},
    {91, 4, 1, 4, UNORM, {8, 8, 8, 8}, {16, 8, 0, 24}, 0, 81, 0}, {92, 4, 1, 3, NONE, {8, 8, 8, 8}, {16, 8, 0, 24}, 0, 80, 0}, {93, 4, 1, 3, UNORM, {8, 8, 8, 8}, {16, 8, 0, 24}, 0, 81, 0},
    {94, 16, 4, 3, NONE, SAME(0), 8, 151, 0}, {95, 16, 4, 3, NONE, SAME(0), 8, 151, 0}, {96, 16, 4, 3, NONE, SAME(0), 13, 150, 0},
    {97, 16, 4, 4, NONE, SAME(0), 14, 152, 0}, {98, 16, 4, 4, NONE, SAME(0), 14, 152, 0}, {99, 16, 4, 4, NONE, SAME(0), 14, 153, 0},
    // B4G4R4A4. Keep this packed for clear, upload and export jobs even
    // when texMetalBacking promotes the renderable twin.
    {115, 2, 1, 4, UNORM, {4, 4, 4, 4}, {8, 4, 0, 12}, 0, 42, 0}, {116, 4, 1, 4, NONE, SAME(0), 0, 0, 0}, {117, 4, 1, 4, NONE, SAME(0), 0, 0, 0},
    {118, 2, 1, 1, DEPTHN, SAME(16), 15, 250, 253}, {119, 2, 1, 1, NONE, SAME(16), 15, 250, 253}, {120, 2, 1, 1, NONE, SAME(16), 15, 250, 253},
    {189, 4, 1, 4, NONE, SAME(0), 0, 0, 0}, {190, 1, 1, 2, NONE, SAME(0), 0, 0, 0}};
static const Row *row(uint32_t f) {
  for (uint32_t i = 0; i < sizeof rows / sizeof *rows; i++)
    if (rows[i].format == f) return &rows[i];
  return NULL;
}
static int has_stencil(uint32_t f) { return (f >= 19 && f <= 22) || (f >= 44 && f <= 47) || (f >= 118 && f <= 120); }
static int has_depth(const Row *r) { return r->metal >= 250 && r->metal <= 260; }
TexBits texBits(uint32_t f) {
  const Row *r = row(f);
  return r ? (TexBits){r->bytes, r->block, (uint8_t)has_stencil(f), (uint8_t)has_depth(r), r->family} : (TexBits){0};
}
TexErr texFormat(uint32_t f, TexFormat *out, char why[96]) {
  const Row *r = row(f);
  memset(out, 0, sizeof *out);
  if (why) why[0] = 0;
  if (!r || !r->metal) {
    if (why) snprintf(why, 96, "format %u", f);
    return TEX_REFUSED;
  }
  static const uint8_t uints[5] = {13, 23, 53, 103, 123};
  *out = (TexFormat){.metal = r->metal, .metal_uint = r->family ? 0 : uints[__builtin_ctz(r->bytes)], .metal_stencil = r->stencil, .bytes = r->bytes, .block_w = r->block,
      .block_h = r->block, .channels = r->channels, .depth = (uint8_t)has_depth(r), .stencil = (uint8_t)has_stencil(f), .planes = (uint8_t)(1 + has_stencil(f)), .compressed = r->block > 1};
  return TEX_OK;
}
// A float as one with 5 bits of exponent: rounded toward zero, so what is too great is the greatest; infinities stay.
static uint32_t small(uint32_t u, uint32_t mantissa, int sign) {
  const uint32_t m = (u & 0x7fffff) | 0x800000, minus = u >> 31;
  const int32_t x = (int32_t)(u >> 23 & 255) - 112;
  uint32_t w = (u & 0x7fffffff) == 0x7f800000 ? 31u << mantissa : x > 30 ? (31u << mantissa) - 1 : x >= 1 ? (uint32_t)x << mantissa | (m & 0x7fffff) >> (23 - mantissa) : x > -(int32_t)mantissa ? m >> (24 - mantissa + (uint32_t)-x) : 0;
  if (sign) w |= minus << (mantissa + 5);
  else if (minus) w = 0;
  return w;
}
// The low bits of each value as they are (an integer clear of a storage view).
TexErr texClearBits(uint32_t format, const uint32_t value[4], uint32_t words[4], char why[96]) {
  const Row *r = row(format);
  memset(words, 0, 16);
  if (why) why[0] = 0;
  if (!r || r->block > 1 || !r->bits[0] || !r->metal) {
    if (why) snprintf(why, 96, "clear of format %u", format);
    return TEX_REFUSED;
  }
  for (uint32_t i = 0; i < r->channels; i++) words[r->first[i] / 32] |= (value[format == 65 ? 3 : i] & (r->bits[i] == 32 ? ~0u : (1u << r->bits[i]) - 1)) << r->first[i] % 32;
  return TEX_OK;
}
// The public conversion rules of the title's API: to normalized: clamp, scale, add one half, truncate; to a smaller float: toward zero.
// Denormals are 0 first. Refused: what no rule states (integers: fractions, values out of range; NaN to a smaller float).
TexErr texClearWords(uint32_t format, const uint32_t value[4], uint32_t words[4], char why[96]) {
  const Row *r = row(format);
  memset(words, 0, 16);
  if (why) why[0] = 0;
  if (!r || r->kind == NONE || r->kind == OTHER || !r->metal) {
    if (why) snprintf(why, 96, "clear of format %u", format);
    return TEX_REFUSED;
  }
  const int srgb = format == 29 || format == 91 || format == 93;
  for (uint32_t i = 0; i < r->channels; i++) {
    uint32_t u = value[format == 65 ? 3 : i];
    float f;
    if (!(u & 0x7f800000)) u &= r->kind >= DEPTHF && u & 0x7fffff ? ~0u : 0x80000000;
    memcpy(&f, &u, 4);
    const uint32_t bits = r->bits[i];
    int ok = 0;
    uint32_t w = 0;
    switch (r->kind) {
    case FLOAT: w = u, ok = 1; break;
    case HALF: case SMALL: ok = f == f, w = small(u, r->kind == HALF ? 10 : bits - 5, r->kind == HALF); break;
    case UINT: ok = f >= 0 && f < ldexp(1, (int)bits) && f == truncf(f); w = ok ? (uint32_t)f : 0; break;
    case SINT: ok = f >= -ldexp(1, (int)bits - 1) && f < ldexp(1, (int)bits - 1) && f == truncf(f); w = ok ? (uint32_t)(int32_t)f & (bits == 32 ? ~0u : (1u << bits) - 1) : 0; break;
    case UNORM: case SNORM: {
      const double top = ldexp(1, (int)bits - (r->kind == SNORM)) - 1;
      double c = f != f ? 0 : fmin(fmax(f, r->kind == SNORM ? -1 : 0), 1);
      if (srgb && i < 3) c = c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1 / 2.4) - 0.055;
      w = (uint32_t)(int32_t)(c * top + (c < 0 ? -0.5 : 0.5)) & ((1u << bits) - 1), ok = 1;
      break;
    }
    case DEPTHF: ok = f >= 0 && f <= 1; w = u & 0x7fffffff; break;
    case DEPTHN: ok = f >= 0 && f <= 1; w = (uint32_t)((double)f * 65535 + 0.5); break;
    }
    if (!ok) {
      if (why) snprintf(why, 96, "clear of format %u with %g (0x%08x): conversion not stated", format, f, value[format == 65 ? 3 : i]);
      return memset(words, 0, 16), TEX_REFUSED;
    }
    words[r->first[i] / 32] |= w << r->first[i] % 32;
  }
  if (r->kind >= DEPTHF && has_stencil(format)) words[1] = value[1] & 255;
  return TEX_OK;
}
