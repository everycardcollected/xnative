// dxil_fmt.h: GFX10 buffer formats (the 7-bit V# w[3] bits 18:12 / MTBUF FORMAT field) for the DXIL typed-buffer
// lowering (R86-24a T1-1). Layout and number follow src/gpuc/compile/formats.metal g_format / g_formatBits / g_split
// exactly; tests/unit/test_typed_fmt_dxil.c checks every format 0..127 against a transliteration of formats.metal.
#ifndef XNATIVE_GPUC_DXIL_FMT_H
#define XNATIVE_GPUC_DXIL_FMT_H

#include <stdint.h>
#include <string.h>

// The number (formats.metal: 0 unorm 1 snorm 2 uscaled 3 sscaled 4 uint 5 sint 6 float).
enum { DXF_UNORM, DXF_SNORM, DXF_USCALED, DXF_SSCALED, DXF_UINT, DXF_SINT, DXF_FLOAT };
// The layout (formats.metal numbering). Component bits list X first: 10_10_10_2 is X:2 Y:10 Z:10 W:10 from bit 0,
// 2_10_10_10 is X:10 Y:10 Z:10 W:2 (AMD names the fields from the most significant end).
enum {
  DXF_L_NONE, DXF_L_8, DXF_L_16, DXF_L_8_8, DXF_L_32, DXF_L_16_16, DXF_L_10_11_11, DXF_L_11_11_10, DXF_L_10_10_10_2,
  DXF_L_2_10_10_10, DXF_L_8888, DXF_L_32_32, DXF_L_16161616, DXF_L_96, DXF_L_128
};

typedef struct {
  uint8_t layout, num;   // DXF_L_*, DXF_*; DXF_L_NONE: no element (formats.metal: loads read 0, stores write nothing)
  uint8_t nch, bytes;    // components, element bytes
  uint8_t off[4], bits[4];  // packed layouts (10_11_11 .. 2_10_10_10): each component's bit field in the dword
  int8_t legacy_mode;    // the typed raw mode 0..30 (exec_metal.m msc_map_typed_raw_mode) that decodes the element;
                         // USCALED / SSCALED: the mode of the UINT / SINT twin (the lowering converts it); -1: packed
  uint32_t w_one;        // a missing w component: 1 (UINT / SINT) or 1.0f
} DxFmtDesc;

// GFX10 format -> typed raw mode, the runtime contract of exec_metal.m msc_map_typed_raw_mode (user_word[256 + ridx],
// DxilResEntry.atomic_u32 - 1). -1: no mode (the static-slot binder refuses such a V#).
static inline int dxFmtLegacyMode(uint32_t fmt) {
  switch (fmt) {
    case 20u: case 21u: case 22u: return 0;   // R32 U/I/F (raw)
    case 11u: return 1;  case 18u: return 2;  case 5u:  return 3;
    case 62u: case 63u: case 64u: return 4;   // RG32 U/I/F (raw)
    case 75u: case 76u: case 77u: return 5;   // RGBA32 U/I/F (raw)
    case 27u: return 6;  case 60u: return 7;  case 69u: return 8;  case 71u: return 9;  case 29u: return 10;
    case 13u: return 11; case 23u: return 12; case 24u: return 13; case 56u: return 14; case 57u: return 15;
    case 65u: return 16; case 66u: return 17; case 70u: return 18;
    case 72u: case 73u: case 74u: return 19;  // RGB32 U/I/F (raw)
    case 12u: return 20; case 28u: return 21; case 1u:  return 22; case 2u:  return 23; case 6u:  return 24;
    case 7u:  return 25; case 8u:  return 26; case 14u: return 27; case 15u: return 28; case 19u: return 29;
    case 61u: return 30;
    default:  return -1;
  }
}

// 0: not a GFX10 buffer format (fmt > 77: the field's unused codes). Otherwise *d describes it (DXF_L_NONE for the
// invalid codes formats.metal maps to no element: 0, 30..35, 37..42, 46, 47).
static inline int dxFmtDescribe(uint32_t f, DxFmtDesc *d) {
  memset(d, 0, sizeof *d);
  d->legacy_mode = -1;
  if (f > 77u) return 0;
  if (f == 0u || (f >= 30u && f < 36u) || (f >= 37u && f < 43u) || f == 46u || f == 47u) return 1;
  unsigned l, n;
  if (f < 7u) l = 1, n = f - 1u;
  else if (f < 14u) l = 2, n = f - 7u;
  else if (f < 20u) l = 3, n = f - 14u;
  else if (f < 23u) l = 4, n = f - 16u;
  else if (f < 30u) l = 5, n = f - 23u;
  else if (f < 37u) l = 6, n = f - 30u;
  else if (f < 44u) l = 7, n = f - 37u;
  else if (f < 50u) l = 8, n = f - 44u;
  else if (f < 56u) l = 9, n = f - 50u;
  else if (f < 62u) l = 10, n = f - 56u;
  else if (f < 65u) l = 11, n = f - 58u;
  else if (f < 72u) l = 12, n = f - 65u;
  else if (f < 75u) l = 13, n = f - 68u;
  else l = 14, n = f - 71u;
  static const uint8_t kNch[15] = {0, 1, 1, 2, 1, 2, 3, 3, 4, 4, 4, 2, 4, 3, 4};
  static const uint8_t kBytes[15] = {0, 1, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 12, 16};
  static const uint8_t kOff[4][4] = {{0, 11, 22, 0}, {0, 10, 21, 0}, {0, 2, 12, 22}, {0, 10, 20, 30}};
  static const uint8_t kBits[4][4] = {{11, 11, 10, 0}, {10, 11, 11, 0}, {2, 10, 10, 10}, {10, 10, 10, 2}};
  d->layout = (uint8_t)l;
  d->num = (uint8_t)n;
  d->nch = kNch[l];
  d->bytes = kBytes[l];
  if (l >= DXF_L_10_11_11 && l <= DXF_L_2_10_10_10) {
    memcpy(d->off, kOff[l - DXF_L_10_11_11], 4);
    memcpy(d->bits, kBits[l - DXF_L_10_11_11], 4);
  } else {
    // USCALED / SSCALED (8, 16, 8_8, 16_16, 8888, 16161616): the UINT / SINT twin is two codes up in every layout.
    d->legacy_mode = (int8_t)dxFmtLegacyMode((n == DXF_USCALED || n == DXF_SSCALED) ? f + 2u : f);
  }
  d->w_one = (n == DXF_UINT || n == DXF_SINT) ? 1u : 0x3f800000u;
  return 1;
}

#endif
