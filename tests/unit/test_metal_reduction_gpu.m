#import "exec_sampler.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) { @autoreleasepool {
  if (!getenv("XN_GPU_LEASE_HELD")) return 2;
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  NSError *error = nil;
  NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void reduce2d(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],"
    "device float *out [[buffer(0)]]) { *out=t.sample(s,float2(0.5),level(0)).x; }";
  id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&error];
  if (!lib) { NSLog(@"%@", error); return 1; }
  id<MTLComputePipelineState> pso = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"reduce2d"] error:&error];
  id<MTLCommandQueue> queue = [d newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float
      width:2 height:2 mipmapped:YES];
  td.storageMode = MTLStorageModeShared;
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [d newTextureWithDescriptor:td];
  _Float16 values[] = {0.125, 0.375, 0.625, 0.875}, center = 0.5;
  [tex replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:values bytesPerRow:4];
  [tex replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:1 withBytes:&center bytesPerRow:2];
  id<MTLBuffer> out = [d newBufferWithLength:3 * 256 options:MTLResourceStorageModeShared];
  assert(out && pso && queue && tex);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pso];
  [enc setTexture:tex atIndex:0];
  for (uint32_t mode = 0; mode < 3; ++mode) {
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    s.mipFilter = MTLSamplerMipFilterNearest;
    s.lodMinClamp = 0;
    s.lodMaxClamp = 1;
    s.supportArgumentBuffers = YES;
    assert(execSamplerReduction(s, mode << 29));
    assert(s.reductionMode == mode && s.mipFilter == (mode ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest));
    [enc setSamplerState:[d newSamplerStateWithDescriptor:s] atIndex:0];
    [enc setBuffer:out offset:mode * 256 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
  }
  [enc endEncoding];
  [cb commit]; [cb waitUntilCompleted];
  const float *v = out.contents;
  printf("weighted=%g min=%g max=%g\n", v[0], v[64], v[128]);
  if (cb.error || v[0] != 0.5f || v[64] != 0.125f || v[128] != 0.875f) return 1;
  puts("PASS GPU sampler reduction at explicit level zero");
  return 0;
} }
