// Made by tools/rt/ray_scene_slots.py from the console code of the ray shaders. Do not edit.
// load[0], load[1]: the tables of root words 4 and 5; bit i = the shader loads 16 bytes at byte 32 * i, somewhere in its code. Whether it gets there is another question.
// index: root words whose table it reads at a computed place. whole 0: not everything could be followed.
#ifndef XN_RT_SCENE_SLOTS_H
#define XN_RT_SCENE_SLOTS_H
#include <stdint.h>
// 62 of 64 whole. Same order as kXnRtShaders.
static const struct { uint64_t hash; uint32_t whole, load[2], index; } kXnRtSceneSlots[] = {
  {0x04ef513fb40d6182ull, 1, {0x003c872au, 0x0002c017u}, 0x40u},   // CS_RTShadowTrace32HQ_TiledFarOnly_878e50eb
  {0x0a996e183a0695e6ull, 1, {0x89002081u, 0x000040fcu}, 0x0u},   // CS_TraceShadowRays_Checkerboard_c568be8a
  {0x137dbe31b61b8002ull, 1, {0x003c872au, 0x0002c01fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver4RPP_Tiled_bfd3b062
  {0x19305c23ea1aba1dull, 1, {0x2010a062u, 0x00037ff1u}, 0x400u},   // CS_Primary_GatherVBuffer_cc76bb5a
  {0x19f3eb4a7eeb102aull, 1, {0x003c872au, 0x0002c01fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver2RPP_Tiled_bfd3b062
  {0x222a6b9253866a8cull, 1, {0x003c872au, 0x0000a00fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver8RPP_0c84ea88
  {0x229ffded53bd9037ull, 1, {0x89106480u, 0x0000707cu}, 0x40u},   // CS_TraceShadowRays_FullAdaptive_ae7b9cf0
  {0x24a4987a314ab969ull, 1, {0x003c872au, 0x0000a00bu}, 0x40u},   // CS_RTShadowTrace32HQFarOnly_e7bb4f6b
  {0x256ffe2013d2208full, 0, {0x89106480u, 0x0000707cu}, 0x40u},   // CS_TraceShadowRays_Eighth_db2f6be8
  {0x276da6ef3ac9ac81ull, 1, {0x2010a046u, 0x00037ff1u}, 0x400u},   // CS_IrradianceCache_GatherVBuffer_cc76bb5a
  {0x2839b412d8a10385ull, 1, {0x00000000u, 0x0000033fu}, 0x0u},   // CS_RaytraceShadows_Shared_9fc54f22
  {0x2e451fb9cd570561ull, 1, {0x12140002u, 0x0021f8ffu}, 0x400u},   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Shared_WithFar_507353b4
  {0x33360cd206ea9c2cull, 1, {0x003c872au, 0x0000a00bu}, 0x40u},   // CS_RTShadowTrace32TemporalHQFarOnly_e7bb4f6b
  {0x355c0bdb0946d538ull, 1, {0x12140002u, 0x0021f8fcu}, 0x400u},   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Shared_507353b4
  {0x38cd1868c3ecac87ull, 1, {0x08000000u, 0x00000003u}, 0x0u},   // CS_ComputeClosestDepth_b7f77d55
  {0x3948da535bbb60e3ull, 1, {0x00200502u, 0x0000581fu}, 0x40u},   // CS_RTDistantShadowTraceTemporalUpsample4X32_Tiled_d6296256
  {0x3d84fb0353eb61faull, 1, {0x003c872au, 0x0002c01fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver8RPP_Tiled_bfd3b062
  {0x44296406395575e3ull, 1, {0x89002081u, 0x000040fcu}, 0x0u},   // CS_TraceShadowRays_Fullres_f554d195
  {0x462ec7020ab5b00aull, 1, {0x00100000u, 0x000000ffu}, 0x0u},   // CS_IrradianceCache_ShadowTrace_WithFar_ad5ad774
  {0x468112bca16dde74ull, 1, {0x2010a000u, 0x000027f9u}, 0x400u},   // CS_GatherAlphaVBuffer_e491b82f
  {0x491a830291ac648dull, 1, {0x00200502u, 0x0000583fu}, 0x40u},   // CS_RTDistantShadowTraceLeakPlugTemporalUpsample4X32_Tiled_d6296256
  {0x4e0ef3bd6864cda7ull, 1, {0x2010a046u, 0x00037ff5u}, 0x400u},   // CS_IrradianceCache_GatherVBuffer_WithFar_cc76bb5a
  {0x5048f05d086d4498ull, 1, {0x003c872au, 0x0000a00bu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver4RPPFarOnly_e7bb4f6b
  {0x61b8195a0e2fad8dull, 1, {0x00000000u, 0x0000033fu}, 0x0u},   // CS_RaytraceShadows_Mixed_22f3acbc
  {0x6319bd65dcbf0ae5ull, 1, {0x10880000u, 0x00000c07u}, 0x0u},   // CS_PPR_Raytrace_20903719
  {0x66dd7f1425d86348ull, 1, {0x003c872au, 0x0002c01fu}, 0x40u},   // CS_RTShadowTrace32HQ_Tiled_bfd3b062
  {0x6fe22a37ef3c5b18ull, 1, {0x00200502u, 0x0000583fu}, 0x40u},   // CS_RTDistantShadowTraceLeakPlug32_Tiled_d6296256
  {0x7925c59c4aa95d54ull, 1, {0x10080080u, 0x00005fffu}, 0x0u},   // CS_ScreenProbes_TraceRays_RayBinning_BVH_Shared_ShaderBinning_WithFar_ff46f98f
  {0x7ac530928c445e70ull, 1, {0x00000500u, 0x0000001fu}, 0x0u},   // CS_RTDistantLODLightShadow_1f264f64
  {0x7f55cb118f2c2ecbull, 1, {0x10000000u, 0x00000166u}, 0x0u},   // CS_DeferredGather_Shared_Wave32_93b27ba0
  {0x83a693ff23fa3f0eull, 1, {0x10080080u, 0x000017ffu}, 0x0u},   // CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning_WithFar_1b4df702
  {0x84c45516fdd4b121ull, 1, {0x003c872au, 0x0000a00fu}, 0x40u},   // CS_RTShadowTrace32HQ_0c84ea88
  {0x8600a0ae80618f32ull, 1, {0x89106480u, 0x0000707cu}, 0x40u},   // CS_TraceShadowRays_Half_8988d8a5
  {0x87b532457f6f0181ull, 1, {0x89106480u, 0x0000707cu}, 0x40u},   // CS_TraceShadowRays_Full_457a0336
  {0x952e06a1209ef3b5ull, 1, {0x12140002u, 0x0021f8fcu}, 0x400u},   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_ca043b62
  {0x97b678cd3d3b5d48ull, 1, {0x003c872au, 0x0000a00bu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver2RPPFarOnly_e7bb4f6b
  {0x98dd40598b8d4e4eull, 1, {0x003c872au, 0x0002c017u}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver4RPP_TiledFarOnly_878e50eb
  {0x9b3b4265e8122ce7ull, 1, {0x2010a000u, 0x000027fbu}, 0x400u},   // CS_GatherAlphaVBuffer_WithFar_e491b82f
  {0x9e30613e0193c101ull, 1, {0x003c872au, 0x0000a00fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver2RPP_0c84ea88
  {0xa0ca56593b37d593ull, 1, {0x2010a062u, 0x00037ff5u}, 0x400u},   // CS_Primary_GatherVBuffer_WithFar_cc76bb5a
  {0xa15cbd782029d970ull, 1, {0x10080080u, 0x000017feu}, 0x0u},   // CS_ScreenProbes_TraceRays_BVH_Shared_ShaderBinning_1b4df702
  {0xa403e76ec4754f54ull, 1, {0x10080080u, 0x00005fffu}, 0x0u},   // CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_WithFar_43a82a92
  {0xa893c749f18fa47aull, 1, {0x00200502u, 0x0000581fu}, 0x40u},   // CS_RTDistantShadowTrace32_Tiled_d6296256
  {0xaa61d4c0f6cbbb91ull, 1, {0x003c872au, 0x0002c017u}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver8RPP_TiledFarOnly_878e50eb
  {0xab71656851684a4dull, 1, {0x00000000u, 0x00003c7eu}, 0x100u},   // CS_CollisionRaytraced_2776e795
  {0xb8485844b4188a4full, 1, {0x10000000u, 0x00000166u}, 0x0u},   // CS_DeferredGather_Mixed_Wave32_668928d8
  {0xbbcbacaebe2e06c0ull, 1, {0x12140002u, 0x0021f8ffu}, 0x400u},   // CS_RaytraceVBuffer_RayBinning_ShaderBinning_Mixed_WithFar_ca043b62
  {0xbd041cb3ec740ff0ull, 1, {0x10080080u, 0x00005ffdu}, 0x0u},   // CS_ScreenProbes_TraceRays_RayBinning_BVH_Shared_ShaderBinning_ff46f98f
  {0xc44cdf54df105123ull, 1, {0x00100000u, 0x000000f7u}, 0x0u},   // CS_IrradianceCache_ShadowTrace_ad5ad774
  {0xd31b2a126eab1bd7ull, 1, {0x00000020u, 0x00000007u}, 0x0u},   // CS_LaserLightShadowRaytracing_c3ab3042
  {0xd42ca248093e118aull, 1, {0x10000000u, 0x00000166u}, 0x0u},   // CS_DeferredGather_Shared_21653e30
  {0xe0071270c47d812cull, 1, {0x10080080u, 0x000017ffu}, 0x0u},   // CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning_WithFar_1b4df702
  {0xe3f037bf1d01e7eaull, 1, {0x003c872au, 0x0000a00fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver4RPP_0c84ea88
  {0xe9727ec265b5bb7dull, 1, {0x10080080u, 0x00005ffdu}, 0x0u},   // CS_ScreenProbes_TraceRays_RayBinning_BVH_Mixed_ShaderBinning_43a82a92
  {0xed6fc2160e65d367ull, 1, {0x10080080u, 0x000017feu}, 0x0u},   // CS_ScreenProbes_TraceRays_BVH_Mixed_ShaderBinning_1b4df702
  {0xee45af50f39d52c5ull, 1, {0x003c872au, 0x0002c017u}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver2RPP_TiledFarOnly_878e50eb
  {0xf009e4f25170c43cull, 1, {0x10000000u, 0x00000166u}, 0x0u},   // CS_DeferredGather_Mixed_21653e30
  {0xf1f1f677d52716fbull, 1, {0x003c872au, 0x0000a00fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_0c84ea88
  {0xf33fb251472f3834ull, 1, {0x12140002u, 0x0010fc7fu}, 0x400u},   // CS_RaytraceVBuffer_ShaderBinning_WithFar_cc9d9f89
  {0xf7ee4be077689a09ull, 1, {0x003c872au, 0x0002c017u}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_TiledFarOnly_878e50eb
  {0xfcaf32ef9bfb5c93ull, 0, {0x89106480u, 0x0000707cu}, 0x40u},   // CS_TraceShadowRays_Quarter_2d98e5c6
  {0xfd04d9c3fd796402ull, 1, {0x12140002u, 0x0010fc7au}, 0x400u},   // CS_RaytraceVBuffer_ShaderBinning_cc9d9f89
  {0xfdf329a48b59de0full, 1, {0x003c872au, 0x0002c01fu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_Tiled_bfd3b062
  {0xfe842be1f1436405ull, 1, {0x003c872au, 0x0000a00bu}, 0x40u},   // CS_RTShadowTrace32TemporalHQ_OneOver8RPPFarOnly_e7bb4f6b
};
#endif
