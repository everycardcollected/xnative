// xn_bc.c: shapes and sizes of block-compressed textures (xn_bc.h).
#include "xn_bc.h"

static inline uint32_t mip_dim(uint32_t v, uint32_t lv) {
  uint32_t d = (lv < 32u) ? (v >> lv) : 0u;
  return d ? d : 1u;
}

// Bytes of one 4 x 4 block, 0: not a BC1-BC7 format.
static uint32_t block_bytes(uint32_t mtl_format) {
  switch (mtl_format) {
  case XN_MTL_FMT_BC1_RGBA:
  case XN_MTL_FMT_BC1_RGBA_SRGB:
  case XN_MTL_FMT_BC4_RUNORM:
  case XN_MTL_FMT_BC4_RSNORM:
    return 8u;
  case XN_MTL_FMT_BC2_RGBA:
  case XN_MTL_FMT_BC2_RGBA_SRGB:
  case XN_MTL_FMT_BC3_RGBA:
  case XN_MTL_FMT_BC3_RGBA_SRGB:
  case XN_MTL_FMT_BC5_RGUNORM:
  case XN_MTL_FMT_BC5_RGSNORM:
  case XN_MTL_FMT_BC6H_RGBFLOAT:
  case XN_MTL_FMT_BC6H_RGBUFLOAT:
  case XN_MTL_FMT_BC7_RGBAUNORM:
  case XN_MTL_FMT_BC7_RGBAUNORM_SRGB:
    return 16u;
  default:
    return 0u;
  }
}

uint64_t xnBcBytes(uint32_t mtl_format, uint32_t width, uint32_t height, uint32_t levels, uint32_t slices) {
  const uint32_t blk = block_bytes(mtl_format);
  if (!blk) return 0ull;
  if (!width || !height || !levels || levels > XN_BC_MAX_MIPS || !slices || slices > XN_BC_MAX_SLICES) {
    return 0ull;
  }
  uint64_t per_slice = 0ull;
  for (uint32_t m = 0; m < levels; m++) {
    uint64_t mw = mip_dim(width, m);
    uint64_t mh = mip_dim(height, m);
    uint64_t bw = (mw + 3ull) / 4ull;
    uint64_t bh = (mh + 3ull) / 4ull;
    uint64_t blks = 0ull, lv_bytes = 0ull;
    if (__builtin_mul_overflow(bw, bh, &blks)) return 0ull;
    if (__builtin_mul_overflow(blks, (uint64_t)blk, &lv_bytes)) return 0ull;
    if (__builtin_add_overflow(per_slice, lv_bytes, &per_slice)) return 0ull;
  }
  uint64_t total = 0ull;
  if (__builtin_mul_overflow(per_slice, (uint64_t)slices, &total)) return 0ull;
  return total;
}

int xnBcByLevel(uint32_t mtl_format, uint32_t mtl_type, uint32_t width, uint32_t height, uint32_t levels, uint32_t slices,
                uint32_t samples, uint32_t usage, uint64_t *out_bytes) {
  if (out_bytes) *out_bytes = 0ull;
  if (!block_bytes(mtl_format)) return 0;
  if (mtl_type != XN_MTL_TYPE_2D && mtl_type != XN_MTL_TYPE_2D_ARRAY) return 0;
  if (samples > 1u) return 0;
  if (usage & (XN_MTL_USAGE_WRITE | XN_MTL_USAGE_RT | XN_MTL_USAGE_ATOMIC)) return 0;
  if (!width || !height || width > 16384u || height > 16384u) return 0;
  if (!levels || levels > XN_BC_MAX_MIPS) return 0;
  uint32_t eff_slices = slices ? slices : 1u;
  if (mtl_type == XN_MTL_TYPE_2D && eff_slices != 1u) return 0;
  if (eff_slices > XN_BC_MAX_SLICES) return 0;
  uint64_t bytes = xnBcBytes(mtl_format, width, height, levels, eff_slices);
  if (bytes < XN_BC_BY_LEVEL_MIN) return 0;
  if (out_bytes) *out_bytes = bytes;
  return 1;
}
