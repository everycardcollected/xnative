// test_gather_level_gpu.m: a gather at a level, as our Metal text does it (g_gather, compile/images.metal, read from the file, fast maths as in play) against the steps dxGatherAt (backend/dxil_emit.c)
// writes for Apple's converter: exact maths, the level from the size of level 0. Random places, levels, offsets and picture sizes, point and linear samplers. FAULT 1: floor without the half texel;
// 2: two of the four swapped; 3: the size of level 0 for every level. About a second of GPU. argument 1: the text of images.metal.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#ifndef FAULT
#define FAULT 0
#endif
static NSString *const kNew = @"\n[[clang::noinline]] float4 four(texture2d<float> t, sampler s, float2 p, float lod, int2 o, uint c) {\n"
  "  uint l = uint(fmin(fmax(rint(lod), 0.0f), float(t.get_num_mip_levels() - 1u)));\n"
  "  float2 n = float2(t.get_width(FAULT == 3 ? 0u : l), t.get_height(FAULT == 3 ? 0u : l)), inv = 1.0f / n, base = floor(p * n - (FAULT == 1 ? 0.0f : 0.5f)) + float2(o) + 0.5f, a = base * inv, b = (base + 1.0f) * inv; float v = float(l);\n"
  "  float4 r = float4(t.sample(s, float2(a.x, b.y), level(v))[c], t.sample(s, b, level(v))[c], t.sample(s, float2(b.x, a.y), level(v))[c], t.sample(s, a, level(v))[c]);\n"
  "  return FAULT == 2 ? r.yxzw : r; }\n";
static NSString *const kMain = @"\nkernel void NAME(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device const uint4 *in [[buffer(0)]], device uint4 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
  "  uint4 w = in[i]; float2 p = as_type<float2>(w.xy); float lod = as_type<float>(w.z); int2 o = int2(int(w.w << 26) >> 26, int(w.w << 18) >> 26); uint c = w.w >> 30; out[i] = as_type<uint4>(CALL); }\n";
static uint32_t rnd(void) { static uint32_t s = 0x2545f491u; s ^= s << 13; s ^= s >> 17; return s ^= s << 5; }
#define R rnd()
int main(int argc, char **argv) { @autoreleasepool {
  NSString *src = argc > 1 ? [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil] : nil;
  const NSRange a = src ? [src rangeOfString:@"inline float4 g_gather("] : NSMakeRange(NSNotFound, 0);
  if (a.location == NSNotFound) { printf("g_gather not found\n"); return 2; }
  NSString *old = [src substringFromIndex:a.location]; old = [old substringToIndex:NSMaxRange([old rangeOfString:@"\n}\n"])];
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue]; NSError *e = nil; id<MTLComputePipelineState> pso[2];
  for (int f = 0; f < 2; f++) {
    NSString *t = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n#define FAULT %d\n%@%@", FAULT, f ? kNew : old,
      [[kMain stringByReplacingOccurrencesOfString:@"NAME" withString:@"run"] stringByReplacingOccurrencesOfString:@"CALL" withString:f ? @"four(t, s, p, lod, o, c)" : @"g_gather(t, s, p, uint(clamp(rint(lod), 0.0f, float(t.get_num_mip_levels() - 1u))), o, c)"]];
    MTLCompileOptions *o = [MTLCompileOptions new]; o.mathMode = f ? MTLMathModeSafe : MTLMathModeFast;
    id<MTLLibrary> l = [dev newLibraryWithSource:t options:o error:&e]; if (!l) { NSLog(@"%@", e); return 2; }
    pso[f] = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"run"] error:&e]; if (!pso[f]) return 2;
  }
  enum { N = 1 << 19 };
  id<MTLBuffer> in = [dev newBufferWithLength:N * 16 options:0], out[2] = {[dev newBufferWithLength:N * 16 options:0], [dev newBufferWithLength:N * 16 options:0]};
  uint32_t *w = in.contents; unsigned long long tests = 0, bad = 0, near = 0; double gpu = 0;
  static const unsigned size[8][3] = {{1920, 1080, 1}, {960, 540, 10}, {560, 312, 9}, {512, 512, 10}, {240, 135, 5}, {61, 37, 6}, {1, 1, 1}, {2048, 1024, 12}};
  for (int k = 0; k < 8; k++) @autoreleasepool {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:size[k][0] height:size[k][1] mipmapped:NO]; d.mipmapLevelCount = size[k][2]; d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    for (unsigned l = 0; l < size[k][2]; l++) { const unsigned x = MAX(1u, size[k][0] >> l), y = MAX(1u, size[k][1] >> l); uint16_t *p = malloc((size_t)x * y * 8); for (size_t i = 0; i < (size_t)x * y * 4; i++) p[i] = (uint16_t)((R & 0x83ffu) | (10 + R % 9) << 10); [t replaceRegion:MTLRegionMake2D(0, 0, x, y) mipmapLevel:l withBytes:p bytesPerRow:x * 8]; free(p); }
    for (int m = 0; m < 4; m++) {
      MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = sd.magFilter = m & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest; sd.mipFilter = m & 1 ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest; sd.sAddressMode = sd.tAddressMode = m & 2 ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
      id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
      for (int i = 0; i < N; i++) { float p[3] = {(float)(R % 1200001u) / 1000000.0f - 0.1f, (float)(R % 1200001u) / 1000000.0f - 0.1f, (float)(R % 15000u) / 1000.0f - 1.5f}; if (i % 4 == 0) { p[0] = (float)(R % (2 * size[k][0])) * 0.5f / (float)size[k][0]; p[2] = (float)(R % 12u) * 0.5f; } memcpy(w + 4 * i, p, 12); w[4 * i + 3] = R & (i & 1 ? 0xc0000000u : 0xc0003f3fu); }
      id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder];
      for (int f = 0; f < 2; f++) { [x setComputePipelineState:pso[f]]; [x setTexture:t atIndex:0]; [x setSamplerState:ss atIndex:0]; [x setBuffer:in offset:0 atIndex:0]; [x setBuffer:out[f] offset:0 atIndex:1]; [x dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; }
      [x endEncoding]; [cb commit]; [cb waitUntilCompleted]; if (cb.error) { NSLog(@"%@", cb.error); return 2; } gpu += cb.GPUEndTime - cb.GPUStartTime;
      const float *a = out[0].contents, *b = out[1].contents; for (int i = 0; i < N * 4; i++) { tests++; if (memcmp(a + i, b + i, 4)) { if (fabsf(a[i] - b[i]) <= 0.005f * (fabsf(a[i]) + fabsf(b[i]))) near++; else bad++; } }
    }
  }
  printf("test_gather_level%s: %llu values, %llu wrong, %llu a hair apart, %.2f s of GPU\n", FAULT ? " (fault planted)" : "", tests, bad, near, gpu); return bad != 0;
} }
