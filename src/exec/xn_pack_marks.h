// Written by tools/shaders/pack_marks.py --header. Do not edit.
// Rows of the shader pack that look for another number in word 0 of an image descriptor than XN_DESC_IMAGE_W0: they read every texture as 0.
// Known by the sha256 of the .metallib, so a corrected file is not on the list. Included once, by shader_pack.m.
#pragma once
#define XN_PACK_MARKS_FOR 0x54230001u   // the mark they were compared with
static const char kPackMarksPack[] = "fe2463e8d489abb1443b824fa25d72f25b7e3c832ff65ad25570e496c6ae69e3";   // the pack.json that was read, all 1096 rows
static const XnPackMark kPackMarks[] = {
  {0xa0ca56593b37d593ull, 0x54231001u, "17b75c10015883aefd1da459f15d24c7931e364a64c3bf48c89ebdfcd6a68066"},   // cs
  {0x2f6b569e2d5bc92eull, 0x54234e51u, "3ee796f2ae8d22c73f19b27232a2fcedfdcc96edf10b4a976ddb7d73d7069a2a"},   // cs
  {0xef9010674592c1ecull, 0x5423da01u, "5c2e0500586c367d6425d4e2008247339337a07d4db263c7d92f31a1c845a0ae"},   // ps
};
