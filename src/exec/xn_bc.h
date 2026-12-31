// xn_bc.h: which block-compressed textures start at the first needed level (execTextureLazyByLevel), and their size.
// Pure C, no Metal.
#ifndef XN_BC_H
#define XN_BC_H

#include <stdint.h>

#define XN_BC_BY_LEVEL_MIN (128u * 1024u)   // bytes of all levels and slices
#define XN_BC_MAX_MIPS     16u
#define XN_BC_MAX_SLICES   2048u

enum {
  XN_MTL_TYPE_2D        = 2u,
  XN_MTL_TYPE_2D_ARRAY  = 3u,

  XN_MTL_USAGE_READ     = 1u,
  XN_MTL_USAGE_WRITE    = 2u,
  XN_MTL_USAGE_RT       = 4u,
  XN_MTL_USAGE_PFV      = 16u,
  XN_MTL_USAGE_ATOMIC   = 32u,

  XN_MTL_FMT_BC1_RGBA         = 130u,
  XN_MTL_FMT_BC1_RGBA_SRGB    = 131u,
  XN_MTL_FMT_BC2_RGBA         = 132u,
  XN_MTL_FMT_BC2_RGBA_SRGB    = 133u,
  XN_MTL_FMT_BC3_RGBA         = 134u,
  XN_MTL_FMT_BC3_RGBA_SRGB    = 135u,
  XN_MTL_FMT_BC4_RUNORM       = 140u,
  XN_MTL_FMT_BC4_RSNORM       = 141u,
  XN_MTL_FMT_BC5_RGUNORM      = 142u,
  XN_MTL_FMT_BC5_RGSNORM      = 143u,
  XN_MTL_FMT_BC6H_RGBFLOAT    = 150u,
  XN_MTL_FMT_BC6H_RGBUFLOAT   = 151u,
  XN_MTL_FMT_BC7_RGBAUNORM    = 152u,
  XN_MTL_FMT_BC7_RGBAUNORM_SRGB = 153u,
};

// Bytes of all levels and slices of a BC1-BC7 texture; 0: another format, or impossible sizes.
uint64_t xnBcBytes(uint32_t mtl_format, uint32_t width, uint32_t height, uint32_t levels, uint32_t slices);

// 1: a texture of this shape starts at the first needed level: BC1-BC7, 2D or 2D array, one sample, read-only and at
// least XN_BC_BY_LEVEL_MIN. *out_bytes (optional): xnBcBytes, else 0.
int xnBcByLevel(uint32_t mtl_format, uint32_t mtl_type, uint32_t width, uint32_t height, uint32_t levels, uint32_t slices,
                uint32_t samples, uint32_t usage, uint64_t *out_bytes);

#endif
