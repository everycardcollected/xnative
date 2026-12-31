// On the converter route a lane can read an old pixel even after writing that pixel itself.
// These shaders need a fence before the read, so shader_pack.m rejects copies without it.
// dxTexFences can track at most 32 images per shader.
#pragma once
#include <stdint.h>
static const uint64_t kXnTexFence[] = {
  // CS_GatherRaymarchedLocalLights: light of lamps in fog, added up cell by cell
  0x024970c469dd6e17ull, 0x0f42c9021f2e539aull, 0x1303c94f9319319full, 0x17469a45de51d92dull, 0x1a6a429cea0e18cdull, 0x1e285b4c9b12f327ull,
  0x1f2808b3dde10630ull, 0x2d558feda2487937ull, 0x38c4f7cde0010fe3ull, 0x447d3e9bc9a0b854ull, 0x467f0ae6ba32eef1ull, 0x4c3159ca06f88328ull,
  0x63223a212861dadeull, 0x6520b3a1eeee5ac7ull, 0x6944bdc244671620ull, 0x6f3fc94483ac1c54ull, 0x6f80042d55d84560ull, 0x767ba70f1e6f1886ull,
  0x7d69617f6e2ed5faull, 0x8a59f98bef89b8b2ull, 0x8bbf4355e25d4a34ull, 0x8bc10166d79461cbull, 0x8bc27452c78767ceull, 0x95efc1c99dd63ec7ull,
  0x96f3f76b5f513176ull, 0x9773a766eb85477eull, 0x9af1dc8ec7d23012ull, 0xaf0613e23a3188beull, 0xbb109bf3e870084dull, 0xbb974081ec28643aull,
  0xdba3426e548175b0ull, 0xf33af71156c00757ull, 0xfe865e7ac9329ae8ull,
  0x2381ac92ecd717bdull,   // CS_ShadowMaskPrunePrescalarizedLightMask
  0x438bd6c69c670587ull,   // CS_CompositeSimDataIntoOutputTexture0111
  0x52029a83c4eac910ull,   // CS_UpdateHitDetectionMeshIndices
  0x6c289071a9a3bef5ull,   // CS_CompositeSimDataIntoOutputTexture0110
  0x79367f16a2930d2aull,   // CS_ApplyDisturb
  0xae8028d6569d2469ull,   // CS_TrailMapProcessRenderedShallow_Indirect
  0xafdcd14642f13cffull,   // CS_EntityFireResolve_Vectorized
  0xb193006ad10426efull,   // CS_CompositeSimDataIntoOutputTexture0101
  0xb3556f82211a99a8ull,   // CS_SparseTexture_Decompress_Float_Red
  0xb92c6bb55b061ca5ull,   // CS_CompositeSimDataIntoOutputTexture0100
  0xc65b66fbb4d65b46ull,   // CS_DecodePatches_Accumulate_SingleThreadPerPatch
  0xcbbc37ac30c0933bull,   // CS_TrailMapProcessRendered_Indirect
  0xcf985d1461e2a4abull,   // CS_SparseTexture_Decompress_Float4_Green
  0xd693ded8ab546623ull,   // CS_SparseTexture_Decompress_Float4_Red
  0xe19c71e7fcfcd343ull,   // CS_AccumulateLocalLightInscatteringVolume
  0xe2613ec23cd20697ull,   // CS_EntityFireResolve_Scalarized
  0xe6504024a40acbc2ull,   // CS_CollapseHistogramSlices64
};
static inline int xnTexFence(uint64_t guest) {
  for (unsigned i = 0; i < sizeof kXnTexFence / sizeof *kXnTexFence; i++)
    if (kXnTexFence[i] == guest) return 1;
  return 0;
}
