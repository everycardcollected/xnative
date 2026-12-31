// Every stand-in (src/exec/xn_stand_in.h) reads as zero. Built a second time with another fill: that must be found
// in each of them, or this test does not look at all of them (test_stand_in_neg_gpu, exit 0 when it is found).
#import <Metal/Metal.h>
#include <stdio.h>
#include "xn_stand_in.h"
#ifndef XN_STAND_IN_BYTE
#define XN_STAND_IN_BYTE 0
#endif
// Reads through samplers, at places, slopes and levels of any bits (also NaN and endless): +0 in all four channels, whatever the sampler, as long as it has no opaque colour outside. The translator leaves its test out then
// (dxStandInZero, dxil_emit.c). Samplers 0 to 59 are such; 60 and 61 have an opaque edge and must be found.
enum { SAMPLERS = 62, CLEAR = 60, ROUNDS = 1 << 20 };
static int samples(id<MTLDevice> dev, id<MTLTexture> __strong all[XN_STAND_IN_TYPES][XN_STAND_IN_KINDS]) {
  NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\nstruct A { array<sampler, 62> s [[id(0)]]; };\n"
    "static uint h(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ x >> 16; }\n"
    "kernel void k(texture2d<float> a [[texture(0)]], texture2d_array<float> b [[texture(1)]], texture3d<float> c [[texture(2)]], texturecube<float> d [[texture(3)]], constant A &S [[buffer(0)]], device atomic_uint *R [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
    " uint n = i % 62; float v[8]; for (uint j = 0; j < 8; j++) { uint q = h(i * 8 + j); v[j] = i & 64 ? float(int(q)) * 1e-8f : as_type<float>(q); } float2 u(v[0], v[1]); float3 w(v[0], v[1], v[2]); float l = v[3]; float2 x(v[4], v[5]), y(v[6], v[7]); sampler s = S.s[n];\n"
    " uint4 z = as_type<uint4>(a.sample(s, u, level(l))) | as_type<uint4>(a.sample(s, u, gradient2d(x, y))) | as_type<uint4>(b.sample(s, u, 0, level(l))) | as_type<uint4>(b.sample(s, u, 0, gradient2d(x, y))) | as_type<uint4>(c.sample(s, w, level(l))) | as_type<uint4>(d.sample(s, w, level(l)));\n"
    " atomic_fetch_add_explicit(R + 2 * n, 1, memory_order_relaxed); if (any(z != 0)) atomic_fetch_add_explicit(R + 2 * n + 1, 1, memory_order_relaxed); }\n";
  MTLCompileOptions *co = [MTLCompileOptions new]; co.mathMode = MTLMathModeSafe; NSError *e = nil; id<MTLLibrary> l = [dev newLibraryWithSource:src options:co error:&e];
  id<MTLComputePipelineState> p = l ? [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e] : nil; if (!p) { printf("FAIL %s\n", e.description.UTF8String); return 1; }
  id<MTLBuffer> sb = [dev newBufferWithLength:SAMPLERS * 8 options:MTLResourceStorageModeShared], r = [dev newBufferWithLength:SAMPLERS * 8 options:MTLResourceStorageModeShared]; memset(r.contents, 0, r.length); NSMutableArray *keep = [NSMutableArray new];
  static const MTLSamplerAddressMode M[5] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeMirrorClampToEdge, MTLSamplerAddressModeClampToBorderColor};
  for (int i = 0; i < SAMPLERS; i++) {
    MTLSamplerDescriptor *q = [MTLSamplerDescriptor new]; const int f = i / 5; q.supportArgumentBuffers = YES; q.sAddressMode = q.tAddressMode = q.rAddressMode = i < CLEAR ? M[i % 5] : MTLSamplerAddressModeClampToBorderColor;
    q.minFilter = f & 1; q.magFilter = f & 1; q.mipFilter = f / 2 % 3; q.maxAnisotropy = f >= 6 ? 16 : 1; q.borderColor = i < CLEAR ? MTLSamplerBorderColorTransparentBlack : i == CLEAR ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorOpaqueWhite;
    id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:q]; [keep addObject:s]; ((MTLResourceID *)sb.contents)[i] = s.gpuResourceID;
  }
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder]; [x setComputePipelineState:p];
  static const MTLTextureType K[4] = {MTLTextureType2D, MTLTextureType2DArray, MTLTextureType3D, MTLTextureTypeCube}; for (int i = 0; i < 4; i++) [x setTexture:all[K[i]][0] atIndex:i];
  [x setBuffer:sb offset:0 atIndex:0]; [x setBuffer:r offset:0 atIndex:1]; [x dispatchThreads:MTLSizeMake(ROUNDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [x endEncoding]; [cb commit]; [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL %s\n", cb.error.description.UTF8String); return 1; }
  const uint32_t *z = r.contents; uint32_t looked = 0, bad = 0, opaque = 0; for (int i = 0; i < SAMPLERS; i++) { if (i < CLEAR) { looked += z[2 * i]; bad += z[2 * i + 1]; } else opaque += z[2 * i + 1] != 0; }
  printf("through samplers: %u places with 6 reads each, %u not zero; %u of 2 opaque edges found\n", looked, bad, opaque);
  return opaque != 2 || (XN_STAND_IN_BYTE ? !bad : bad != 0);
}
int main(void) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  id<MTLTexture> all[XN_STAND_IN_TYPES][XN_STAND_IN_KINDS] = {{nil}};
  if (!dev || !xnStandInsMake(dev, all)) { printf("FAIL not made\n"); return 1; }
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLBuffer> to = [dev newBufferWithLength:XN_STAND_IN_TYPES * XN_STAND_IN_KINDS * 6 * 256 options:MTLResourceStorageModeShared];
  memset(to.contents, 0xEE, to.length);
  id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
  uint32_t textures = 0, texels = 0, not_zero = 0, as_planted = 0;
  for (int pass = 0; pass < 2; pass++) {
    for (uint32_t t = 0, at = 0; t < XN_STAND_IN_TYPES; t++) for (uint32_t k = 0; k < XN_STAND_IN_KINDS; k++) {
      if (!all[t][k]) continue;
      const uint32_t slices = t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray ? 6 : 1;
      if (!pass) textures++;
      for (uint32_t s = 0; s < slices; s++, at += 256) {
        if (!pass) {
          [enc copyFromTexture:all[t][k] sourceSlice:s sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                      toBuffer:to destinationOffset:at destinationBytesPerRow:256 destinationBytesPerImage:256];
          continue;
        }
        const uint32_t v = *(const uint32_t *)((const char *)to.contents + at);
        texels++;
        not_zero += v != 0;
        as_planted += v == XN_STAND_IN_BYTE * 0x01010101u;
        if (v != XN_STAND_IN_BYTE * 0x01010101u) printf("type %u kind %u slice %u reads %08x\n", t, k, s, v);
      }
    }
    if (!pass) { [enc endEncoding]; [cb commit]; [cb waitUntilCompleted]; if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL %s\n", cb.error.description.UTF8String); return 1; } }
  }
  printf("%u of %u stand-ins, %u texels: %u not zero\n", textures, xnStandInsWanted(), texels, not_zero);
  if (textures != xnStandInsWanted() || as_planted != texels) { printf("FAIL\n"); return 1; }
  if (XN_STAND_IN_BYTE && not_zero != texels) { printf("MISSED the planted fill\n"); return 1; }
  if (samples(dev, all)) { printf("FAIL\n"); return 1; }
  printf("%s\n", XN_STAND_IN_BYTE ? "found the planted fill in every one" : "PASS");
  return 0;
} }
