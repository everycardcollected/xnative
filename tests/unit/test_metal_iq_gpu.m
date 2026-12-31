// The runtime's picture kernels on known data: every packed guest value, a single flash, a highlight that crosses, and HDR that is not finite.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "tex.h"
#include "exec_kernels.inc"
#include "exec_fg.inc"

static int submit(id<MTL4CommandQueue> q, id<MTL4CommandBuffer> cb, id<MTL4CommandAllocator> alloc) {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  MTL4CommitOptions *options = [MTL4CommitOptions new];
  __block int ok = 0;
  [options addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    (void)alloc;
    ok = !f.error;
    dispatch_semaphore_signal(done);
  }];
  [q commit:(id<MTL4CommandBuffer>[]){cb} count:1 options:options];
  return !dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10*NSEC_PER_SEC)) && ok;
}

static int run(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name, unsigned size,
               NSArray<id<MTLBuffer>> *buffers, NSArray<id<MTLTexture>> *textures) {
  NSError *error = nil;
  id<MTLFunction> fn = [lib newFunctionWithName:name];
  id<MTLComputePipelineState> p = fn ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;
  if (!p) { NSLog(@"%@ %@", name, error); return 0; }
  id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
  id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 3; ad.maxTextureBindCount = 5;
  id<MTL4ArgumentTable> table = [dev newArgumentTableWithDescriptor:ad error:NULL];
  for (unsigned i = 0; i < buffers.count; ++i) {
    [rs addAllocation:buffers[i]];
    [table setAddress:buffers[i].gpuAddress atIndex:i];
  }
  for (unsigned i = 0; i < textures.count; ++i) {
    [rs addAllocation:textures[i]];
    [table setTexture:textures[i].gpuResourceID atIndex:i];
  }
  [rs commit]; [q addResidencySet:rs];
  id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
  id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:p]; [enc setArgumentTable:table];
  [enc dispatchThreads:MTLSizeMake(size,size,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
  [enc endEncoding]; [cb endCommandBuffer];
  return submit(q, cb, alloc);
}

static int packedRT(id<MTLDevice> d, id<MTLLibrary> lib) {
  enum { pitch = 264, side = 256 };
  id<MTLBuffer> packed = [d newBufferWithLength:2*pitch*side options:MTLResourceStorageModeShared];
  id<MTLBuffer> rgba = [d newBufferWithLength:4*side*side options:MTLResourceStorageModeShared];
  uint64_t params[] = {2*pitch, 2*pitch*side, side, side, 0};
  id<MTLBuffer> args = [d newBufferWithBytes:params length:sizeof params options:MTLResourceStorageModeShared];
  if (!packed || !rgba || !args) return 0;
  uint16_t *src = packed.contents;
  for (unsigned i = 0; i < side*side; ++i) src[i/side*pitch+i%side] = (uint16_t)i;
  if (!run(d,lib,@"transfer4444",side,@[packed,rgba,args],@[])) return 0;
  for (unsigned i = 0; i < side*side; ++i) {
    uint8_t *c = (uint8_t *)rgba.contents + 4*i;
    if (c[0] != 17*((i>>8)&15) || c[1] != 17*((i>>4)&15) ||
        c[2] != 17*(i&15) || c[3] != 17*(i>>12)) return 0;
  }
  memset(src, 0xcd, packed.length);
  ((uint64_t *)args.contents)[4] = 1;
  if (!run(d,lib,@"transfer4444",side,@[packed,rgba,args],@[])) return 0;
  for (unsigned i = 0; i < pitch*side; ++i)
    if (src[i] != (i%pitch >= side ? 0xcdcd : i/pitch*side+i%pitch)) return 0;
  return 1;
}

// The render encoder writes different RGBA values. The bytes are read back the guest's way, without a swizzle.
static int renderRT(id<MTLDevice> d, id<MTLLibrary> lib) {
  const unsigned side = 8;
  MTLPixelFormat format = (MTLPixelFormat)texMetalBacking(MTLPixelFormatABGR4Unorm, 1);
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
      width:side height:side mipmapped:NO];
  td.storageMode = MTLStorageModeShared;
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> rt = [d newTextureWithDescriptor:td];
  if (!rt || rt.pixelFormat != MTLPixelFormatRGBA8Unorm) return 0;
  id<MTL4CommandQueue> q = [d newMTL4CommandQueue];
  id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  [rs addAllocation:rt]; [rs commit]; [q addResidencySet:rs];
  id<MTL4CommandAllocator> alloc = [d newCommandAllocator];
  id<MTL4CommandBuffer> cb = [d newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
  pass.renderTargetWidth = side;
  pass.renderTargetHeight = side;
  pass.colorAttachments[0].texture = rt;
  pass.colorAttachments[0].loadAction = MTLLoadActionClear;
  pass.colorAttachments[0].clearColor = MTLClearColorMake(2./15, 7./15, 12./15, 9./15);
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
  [enc endEncoding]; [cb endCommandBuffer];
  if (!enc || !submit(q, cb, alloc)) return 0;
  id<MTLBuffer> rgba = [d newBufferWithLength:4*side*side options:MTLResourceStorageModeShared];
  id<MTLBuffer> packed = [d newBufferWithLength:2*side*side options:MTLResourceStorageModeShared];
  uint64_t params[] = {2*side, 2*side*side, side, side, 1};
  id<MTLBuffer> args = [d newBufferWithBytes:params length:sizeof params options:MTLResourceStorageModeShared];
  if (!rgba || !packed || !args) return 0;
  [rt getBytes:rgba.contents bytesPerRow:4*side fromRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0];
  if (!run(d,lib,@"transfer4444",side,@[packed,rgba,args],@[])) return 0;
  for (unsigned i = 0; i < side*side; ++i)
    if (((uint16_t *)packed.contents)[i] != 0x927c) return 0;
  return 1;
}

static int temporal(id<MTLDevice> d, id<MTLLibrary> lib) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
      width:8 height:8 mipmapped:NO];
  td.storageMode = MTLStorageModeShared;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> dark = [d newTextureWithDescriptor:td], mid = [d newTextureWithDescriptor:td];
  id<MTLTexture> dst = [d newTextureWithDescriptor:td];
  if (!dark || !mid || !dst) return 0;
  _Float16 pixels[64][4] = {0};
  MTLRegion region = MTLRegionMake2D(0,0,8,8);
  [dark replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:64];
  for (int k = 0; k < 3; ++k) {
    pixels[9][k] = pixels[40][k] = pixels[41][k] = 1;
    pixels[20][k] = pixels[21][k] = pixels[28][k] = pixels[29][k] = 1;
  }
  pixels[60][0] = INFINITY; pixels[60][1] = -INFINITY; pixels[60][2] = NAN; pixels[60][3] = 12;
  [mid replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:64];
  id<MTLBuffer> bad = [d newBufferWithLength:48 options:MTLResourceStorageModeShared];   // its counters: zero
  if (!bad || !run(d,lib,@"finite_hdr",8,@[bad],@[mid,dst])) return 0;
  [dst getBytes:pixels bytesPerRow:64 fromRegion:region mipmapLevel:0];
  if (pixels[60][0] != 1 || pixels[60][1] || pixels[60][2] || pixels[60][3] != 12) return 0;
  // exec_fg_guard_core.h: flags 0 repairs only what is not finite; flags 2 also holds a colour within 0.04 of
  // what a real frame has near the pixel. Both real frames are black here, the generated one has white pixels and one that is not finite.
  const int white[] = {9, 20, 21, 28, 29, 40, 41};
  for (uint32_t flags = 0; flags <= 2u; flags += 2u) {
    const struct { float mv_to_out[2]; uint32_t flags, pad; } gargs = {{1, 1}, flags, 0};
    id<MTLBuffer> gbuf = [d newBufferWithBytes:&gargs length:sizeof gargs options:MTLResourceStorageModeShared];
    if (!gbuf || !run(d,lib,@"fg_guard",8,@[gbuf],@[dark,dark,mid,dst,dark])) return 0;
    [dst getBytes:pixels bytesPerRow:64 fromRegion:region mipmapLevel:0];
    for (unsigned k = 0; k < sizeof white / sizeof *white; ++k) {
      const float v = pixels[white[k]][0];
      if (flags ? v < 0.039f || v > 0.041f : v != 1) { fprintf(stderr, "[METAL_IQ_TEST] fg_guard flags %u pixel %d: %f\n", flags, white[k], v); return 0; }
    }
    if (pixels[60][0] != 0) return 0;
  }
  return 1;
}

int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  if (!d) return 77;
  MTLCompileOptions *opts = [MTLCompileOptions new];
  opts.mathMode = MTLMathModeSafe;
  NSError *error = nil;
  NSString *source = [@(exec_kernels) stringByAppendingString:@(exec_fg_kernels)];
  id<MTLLibrary> lib = [d newLibraryWithSource:source options:opts error:&error];
  if (!lib) { NSLog(@"%@",error); return 1; }
  int a = packedRT(d,lib), b = temporal(d,lib), c = renderRT(d,lib);
  fprintf(stderr, "[METAL_IQ_TEST] packed=%d temporal=%d render=%d\n", a, b, c);
  return !(a && b && c);
} }
