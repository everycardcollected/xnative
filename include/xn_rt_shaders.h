// The title's 64 shaders that hold image_bvh*_intersect_ray (tools/rt/rt_census.c) and, for each, what its shader-pack
// row does. With --hw-rt only the guest's own structure is empty: a shader that walks it hits nothing.
#pragma once
#include "xn_heavy_on.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_RTS_NONE = 0,        // no pack row: the translated shader walks the guest structure
       XN_RTS_PACK_GUEST = 1,  // a pack row that walks the guest structure too
       XN_RTS_PACK_METAL = 2   // a pack row that traces the Metal scene
};
typedef struct { uint64_t hash; uint8_t pack; const char *name; } XnRtShader;
static const XnRtShader kXnRtShaders[] = {
  {0x04ef513fb40d6182ull, XN_RTS_NONE, "CS_RTShadowTrace32HQ_TiledFarOnly_878e50eb"},
  {0x0a996e183a0695e6ull, XN_RTS_NONE, "CS_TraceShadowRays_Checkerboard_c568be8a"},
  {0x137dbe31b61b8002ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver4RPP_Tiled_bfd3b062"},
  {0x19305c23ea1aba1dull, XN_RTS_NONE, "CS_Primary_GatherVBuffer_cc76bb5a"},
  {0x19f3eb4a7eeb102aull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver2RPP_Tiled_bfd3b062"},
  {0x222a6b9253866a8cull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver8RPP_0c84ea88"},
  {0x229ffded53bd9037ull, XN_RTS_NONE, "CS_TraceShadowRays_FullAdaptive_ae7b9cf0"},
  {0x24a4987a314ab969ull, XN_RTS_NONE, "CS_RTShadowTrace32HQFarOnly_e7bb4f6b"},
  {0x256ffe2013d2208full, XN_RTS_NONE, "CS_TraceShadowRays_Eighth_db2f6be8"},
  {0x276da6ef3ac9ac81ull, XN_RTS_NONE, "CS_IrradianceCache_GatherVBuffer_cc76bb5a"},
  {0x2839b412d8a10385ull, XN_RTS_NONE, "CS_RaytraceShadows_Shared_9fc54f22"},
  {0x2e451fb9cd570561ull, XN_RTS_NONE, "CS_RaytraceVBuffer_RayBinning_ShaderBinning_Shared_WithFar_507353b4"},
  {0x33360cd206ea9c2cull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQFarOnly_e7bb4f6b"},
  {0x355c0bdb0946d538ull, XN_RTS_NONE, "CS_RaytraceVBuffer_RayBinning_ShaderBinning_Shared_507353b4"},
  {0x38cd1868c3ecac87ull, XN_RTS_NONE, "CS_ComputeClosestDepth_b7f77d55"},
  {0x3948da535bbb60e3ull, XN_RTS_PACK_METAL, "CS_RTDistantShadowTraceTemporalUpsample4X32_Tiled_d6296256"},
  {0x3d84fb0353eb61faull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver8RPP_Tiled_bfd3b062"},
  {0x44296406395575e3ull, XN_RTS_PACK_GUEST, "CS_TraceShadowRays_Fullres_f554d195"},
  {0x462ec7020ab5b00aull, XN_RTS_PACK_METAL, "CS_IrradianceCache_ShadowTrace_WithFar_ad5ad774"},
  {0x468112bca16dde74ull, XN_RTS_NONE, "CS_GatherAlphaVBuffer_e491b82f"},
  {0x491a830291ac648dull, XN_RTS_NONE, "CS_RTDistantShadowTraceLeakPlugTemporalUpsample4X32_Tiled_d6296256"},
  {0x4e0ef3bd6864cda7ull, XN_RTS_PACK_METAL, "CS_IrradianceCache_GatherVBuffer_WithFar_cc76bb5a"},
  {0x5048f05d086d4498ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver4RPPFarOnly_e7bb4f6b"},
  {0x61b8195a0e2fad8dull, XN_RTS_PACK_METAL, "CS_RaytraceShadows_Mixed_22f3acbc"},
  {0x6319bd65dcbf0ae5ull, XN_RTS_NONE, "CS_PPR_Raytrace_20903719"},
  {0x66dd7f1425d86348ull, XN_RTS_NONE, "CS_RTShadowTrace32HQ_Tiled_bfd3b062"},
  {0x6fe22a37ef3c5b18ull, XN_RTS_NONE, "CS_RTDistantShadowTraceLeakPlug32_Tiled_d6296256"},
  {0x7925c59c4aa95d54ull, XN_RTS_NONE, "CS_ScreenProbes_TraceRays_RayBinning_BVH_Shared_ShaderBinning_WithFar_ff46f98f"},
  {0x7ac530928c445e70ull, XN_RTS_NONE, "CS_RTDistantLODLightShadow_1f264f64"},
  {0x7f55cb118f2c2ecbull, XN_RTS_NONE, "CS_DeferredGather_Shared_Wave32_93b27ba0"},
  {0x83a693ff23fa3f0eull, XN_RTS_PACK_GUEST, "CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning_WithFar_1b4df702"},
  {0x84c45516fdd4b121ull, XN_RTS_NONE, "CS_RTShadowTrace32HQ_0c84ea88"},
  {0x8600a0ae80618f32ull, XN_RTS_NONE, "CS_TraceShadowRays_Half_8988d8a5"},
  {0x87b532457f6f0181ull, XN_RTS_PACK_GUEST, "CS_TraceShadowRays_Full_457a0336"},
  {0x952e06a1209ef3b5ull, XN_RTS_NONE, "CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_ca043b62"},
  {0x97b678cd3d3b5d48ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver2RPPFarOnly_e7bb4f6b"},
  {0x98dd40598b8d4e4eull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver4RPP_TiledFarOnly_878e50eb"},
  {0x9b3b4265e8122ce7ull, XN_RTS_PACK_METAL, "CS_GatherAlphaVBuffer_WithFar_e491b82f"},
  {0x9e30613e0193c101ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver2RPP_0c84ea88"},
  {0xa0ca56593b37d593ull, XN_RTS_PACK_METAL, "CS_Primary_GatherVBuffer_WithFar_cc76bb5a"},
  {0xa15cbd782029d970ull, XN_RTS_PACK_GUEST, "CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning_1b4df702"},
  {0xa403e76ec4754f54ull, XN_RTS_PACK_METAL, "CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_WithFar_43a82a92"},
  {0xa893c749f18fa47aull, XN_RTS_PACK_METAL, "CS_RTDistantShadowTrace32_Tiled_d6296256"},
  {0xaa61d4c0f6cbbb91ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver8RPP_TiledFarOnly_878e50eb"},
  {0xab71656851684a4dull, XN_RTS_PACK_GUEST, "CS_CollisionRaytraced_2776e795"},
  {0xb8485844b4188a4full, XN_RTS_NONE, "CS_DeferredGather_Mixed_Wave32_668928d8"},
  {0xbbcbacaebe2e06c0ull, XN_RTS_PACK_METAL, "CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_WithFar_ca043b62"},
  {0xbd041cb3ec740ff0ull, XN_RTS_NONE, "CS_ScreenProbes_TraceRays_RayBinning_BVH_Shared_ShaderBinning_ff46f98f"},
  {0xc44cdf54df105123ull, XN_RTS_NONE, "CS_IrradianceCache_ShadowTrace_ad5ad774"},
  {0xd31b2a126eab1bd7ull, XN_RTS_PACK_METAL, "CS_LaserLightShadowRaytracing_c3ab3042"},
  {0xd42ca248093e118aull, XN_RTS_PACK_GUEST, "CS_DeferredGather_Shared_21653e30"},
  {0xe0071270c47d812cull, XN_RTS_PACK_GUEST, "CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning_WithFar_1b4df702"},
  {0xe3f037bf1d01e7eaull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver4RPP_0c84ea88"},
  {0xe9727ec265b5bb7dull, XN_RTS_NONE, "CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_43a82a92"},
  {0xed6fc2160e65d367ull, XN_RTS_PACK_GUEST, "CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning_1b4df702"},
  {0xee45af50f39d52c5ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver2RPP_TiledFarOnly_878e50eb"},
  {0xf009e4f25170c43cull, XN_RTS_PACK_GUEST, "CS_DeferredGather_Mixed_21653e30"},
  {0xf1f1f677d52716fbull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_0c84ea88"},
  {0xf33fb251472f3834ull, XN_RTS_NONE, "CS_RaytraceVBuffer_ShaderBinning_WithFar_cc9d9f89"},
  {0xf7ee4be077689a09ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_TiledFarOnly_878e50eb"},
  {0xfcaf32ef9bfb5c93ull, XN_RTS_NONE, "CS_TraceShadowRays_Quarter_2d98e5c6"},
  {0xfd04d9c3fd796402ull, XN_RTS_NONE, "CS_RaytraceVBuffer_ShaderBinning_cc9d9f89"},
  {0xfdf329a48b59de0full, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_Tiled_bfd3b062"},
  {0xfe842be1f1436405ull, XN_RTS_NONE, "CS_RTShadowTrace32TemporalHQ_OneOver8RPPFarOnly_e7bb4f6b"},
};
enum { XN_RT_SHADERS = sizeof kXnRtShaders / sizeof kXnRtShaders[0] };

// 1-based index into kXnRtShaders, 0: not a ray shader.
static inline uint32_t xnRtShaderIndex(uint64_t guest_hash) {
  for (uint32_t i = 0; i < XN_RT_SHADERS; i++) if (kXnRtShaders[i].hash == guest_hash) return i + 1u;
  return 0;
}

// XNATIVE_RT_SHADOW_FIX: ray shaders that our own translation compiles against the Metal scene (SHADER_OPT_RT_NATIVE)
// instead of the guest's, which is empty under --hw-rt only. Only meaningful in that mode.
//   off | trace | upsample | both: the leak-plug sun shadow trace and its upsample, which have no pack row
//   distant: the plain trace and its upsample, which then no longer use their pack rows | shadows: the four
//   sun: the leak-plug pair and the checkerboard sun shadow rays
//   all (default): every ray shader the translation covers whose pack row is missing or does not fit (kXnRtNative): lighting and reflections too,
//   without it their rays hit nothing. Three lighting shaders run their pack rows instead (kXnRtOwn).
//   The pack's own file of a0ca5659 sees every texture black and is refused (xn_pack_marks.h): with it, ours runs. The pack here holds a corrected copy
//   or a list of guest hashes, first 8 digits each
#define XN_RT_LEAKPLUG_TRACE    0x6fe22a37ef3c5b18ull
#define XN_RT_LEAKPLUG_UPSAMPLE 0x491a830291ac648dull
#define XN_RT_DISTANT_TRACE     0xa893c749f18fa47aull
#define XN_RT_DISTANT_UPSAMPLE  0x3948da535bbb60e3ull
// Its pack version sets the shadow mark 0x8000 when the ray misses, the original when it hits. Ours runs by default; XNATIVE_PACK_ALL=1 gives
// the pack's version back. Not in kLeftOut (shader_pack.m): with XNATIVE_RT_SHADOW_FIX=off no version would see the Metal scene.
#define XN_RT_SHADOWS_MIXED     0x61b8195a0e2fad8dull
// Its pack version loses hits where a solid and a see-through or cut-out surface lie in the same place, a decal on a wall. Ours runs while RAY_OWN has bit 64 (the default).
#define XN_RT_SCREEN_PROBES     0xa403e76ec4754f54ull
// XNATIVE_RT_BRANCHES overrides the default that uses shorter ray walks for these shaders with XNATIVE_HEAVY.
static const uint64_t kXnRtBranch[] = {
  XN_RT_SCREEN_PROBES,
  0x9b3b4265e8122ce7ull,
  0x4e0ef3bd6864cda7ull,   // Keep the loop unrolled because the shorter form can write incorrect fields.
  0xa0ca56593b37d593ull,
  0xbbcbacaebe2e06c0ull,
};
static const uint64_t kXnRtNative[] = {
  XN_RT_LEAKPLUG_TRACE, XN_RT_LEAKPLUG_UPSAMPLE,
  // XN_RT_SCREEN_PROBES (CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_WithFar, downtown, every frame) is ours through RAY_OWN 64; without that bit its pack row runs.
  0x0a996e183a0695e6ull,   // CS_TraceShadowRays_Checkerboard
  0xe9727ec265b5bb7dull,   // CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning
  0x6319bd65dcbf0ae5ull,   // CS_PPR_Raytrace
  0x19305c23ea1aba1dull,   // CS_Primary_GatherVBuffer
  0x276da6ef3ac9ac81ull,   // CS_IrradianceCache_GatherVBuffer
  0xc44cdf54df105123ull,   // CS_IrradianceCache_ShadowTrace
  0x468112bca16dde74ull,   // CS_GatherAlphaVBuffer
  0x952e06a1209ef3b5ull,   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed
  0xab71656851684a4dull,   // CS_CollisionRaytraced
  0xa15cbd782029d970ull,   // CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning
  0x83a693ff23fa3f0eull,   // CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning_WithFar
  0xed6fc2160e65d367ull,   // CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning
  0xe0071270c47d812cull,   // CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning_WithFar
  XN_RT_SHADOWS_MIXED,     // CS_RaytraceShadows_Mixed
  // Keep these entries last to preserve the RT_FIX bits and use them only with XNATIVE_HEAVY.
  0x87b532457f6f0181ull,   // CS_TraceShadowRays_Full
  0x44296406395575e3ull,   // CS_TraceShadowRays_Fullres
  0xd42ca248093e118aull,   // CS_DeferredGather_Shared
  0xf009e4f25170c43cull,   // CS_DeferredGather_Mixed
};
enum { XN_RT_NATIVE_ALWAYS = 16 };   // those before them
static inline int xnRtShadowFix(uint64_t guest_hash) {
  if (!xnRtShaderIndex(guest_hash)) return 0;
  const char *v = getenv("XNATIVE_RT_SHADOW_FIX");
  if (!v || !*v) v = "all";
  if (!strcmp(v, "off")) return 0;
  const int plug = guest_hash == XN_RT_LEAKPLUG_TRACE ? 1 : guest_hash == XN_RT_LEAKPLUG_UPSAMPLE ? 2 : 0;
  const int plain = guest_hash == XN_RT_DISTANT_TRACE || guest_hash == XN_RT_DISTANT_UPSAMPLE;
  if (!strcmp(v, "all")) {
    const char *pack = getenv("XNATIVE_PACK_ALL");
    if (guest_hash == XN_RT_SHADOWS_MIXED && pack && !strcmp(pack, "1")) return 0;
    for (size_t i = 0; i < (xnHeavyOn() ? sizeof kXnRtNative / sizeof kXnRtNative[0] : XN_RT_NATIVE_ALWAYS); i++) if (kXnRtNative[i] == guest_hash) return 1;
    return 0;
  }
  if (!strcmp(v, "sun")) return plug || guest_hash == 0x0a996e183a0695e6ull;
  if (!strcmp(v, "shadows")) return plug || plain;
  if (!strcmp(v, "distant")) return plain;
  if (!strcmp(v, "both")) return plug != 0;
  if (!strcmp(v, "trace") || !strcmp(v, "upsample")) return plug == (v[0] == 't' ? 1 : 2);
  char h[9]; snprintf(h, sizeof h, "%08x", (unsigned)(guest_hash >> 32));
  return strstr(v, h) != NULL;
}

// Ray shaders that run their pack row, which traces the Metal scene, and which our own translation covers too. Under --hw-rt only their
// fallback pipeline is that translation (SHADER_OPT_RT_NATIVE); it runs when the pack version does not fit a dispatch,
// because the plain translation walks the empty guest structure and every ray misses. XN_RT_SHADOWS_MIXED is ours from the
// start (kXnRtNative) and stands here for XNATIVE_PACK_ALL=1; XN_RT_SCREEN_PROBES is ours by the default of RAY_OWN (64).
static const uint64_t kXnRtOwn[] = {
  XN_RT_DISTANT_TRACE, XN_RT_DISTANT_UPSAMPLE, 0x462ec7020ab5b00aull, XN_RT_SHADOWS_MIXED, 0x9b3b4265e8122ce7ull, 0xd31b2a126eab1bd7ull,
  XN_RT_SCREEN_PROBES,
  // RAY_OWN 896 selects our versions of these lighting and reflection shaders.
  0x4e0ef3bd6864cda7ull,   // CS_IrradianceCache_GatherVBuffer_WithFar
  0xbbcbacaebe2e06c0ull,   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_WithFar
  0xa0ca56593b37d593ull,   // CS_Primary_GatherVBuffer_WithFar
};
// Our own version of one shader, as asked for while the game runs. A request that failed is made again after 60 frames,
// then after twice as many each time, up to an hour of game at 30 a second: until then every ray misses.
typedef struct { uint32_t fails; uint64_t again; } XnRtOwnAsk;
static inline int xnRtOwnMayAsk(const XnRtOwnAsk *a, uint64_t frame) { return !a->fails || frame >= a->again; }
static inline void xnRtOwnFailed(XnRtOwnAsk *a, uint64_t frame) {
  const uint32_t twice = a->fails < 11u ? a->fails : 11u;
  a->again = frame + (60ull << twice < 108000ull ? 60ull << twice : 108000ull);
  a->fails++;
}
static inline int xnRtOwnText(uint64_t guest_hash) {
  for (size_t i = 0; i < sizeof kXnRtOwn / sizeof kXnRtOwn[0]; i++) if (kXnRtOwn[i] == guest_hash) return 1;
  return 0;
}
