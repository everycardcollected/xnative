// Check the FSR 4 output for nonfinite HDR inputs with a Metal 4 upload and readback.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec_fsr4.h"
#include <math.h>

enum { W = 1120, H = 624, OW = 1920, OH = 1080 };

static id<MTLTexture> texture(id<MTLDevice> d, MTLPixelFormat fmt, unsigned w, unsigned h) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
      width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  return [d newTextureWithDescriptor:td];
}

static int test_mode(id<MTLDevice> d, XnFsr4 *s, const char *mode) {
  id<MTL4CommandQueue> q = [d newMTL4CommandQueue];
  id<MTLCommandQueue> neural = [d newCommandQueue];
  id<MTLSharedEvent> event = [d newSharedEvent];
  id<MTLTexture> color = texture(d, MTLPixelFormatRGBA16Float, W, H);
  id<MTLTexture> depth = texture(d, MTLPixelFormatR32Float, W, H);
  id<MTLTexture> motion = texture(d, MTLPixelFormatRG16Float, W, H);
  id<MTLTexture> out = texture(d, MTLPixelFormatRGBA16Float, OW, OH);
  id<MTLBuffer> src = [d newBufferWithLength:W*H*16 options:MTLResourceStorageModeShared];
  id<MTLBuffer> dst = [d newBufferWithLength:OW*OH*8 options:MTLResourceStorageModeShared];
  id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  if (!q || !neural || !event || !color || !depth || !motion || !out || !src || !dst || !rs) return 0;
  for (id<MTLAllocation> a in @[color, depth, motion, out, src, dst]) [rs addAllocation:a];
  [rs commit]; [q addResidencySet:rs];
  __fp16 *rgba = src.contents;
  float *z = (float *)(rgba + W*H*4);
  for (unsigned i = 0; i < W*H; ++i) {
    rgba[i*4] = (i % W < W/2) ? 0.2f : 0.8f;
    rgba[i*4+1] = 0.4f; rgba[i*4+2] = 0.3f; rgba[i*4+3] = 1;
    z[i] = 0.5f;
  }
  rgba[200] = NAN; rgba[10001] = INFINITY;
  memset(z + W*H, 0, W*H*4);
  for (unsigned k = 0; k < 3; k++) @autoreleasepool {
    id<MTL4CommandAllocator> allocator = [d newCommandAllocator];
    id<MTL4CommandBuffer> first = [d newCommandBuffer], last = [d newCommandBuffer];
    [first beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> enc = [first computeCommandEncoder];
    for (id<MTLTexture> t in @[color, depth, motion]) {
      NSUInteger pitch = W * (t == color ? 8 : 4);
      [enc copyFromBuffer:src sourceOffset:W*H*(t == color ? 0 : t == depth ? 8 : 12)
           sourceBytesPerRow:pitch sourceBytesPerImage:pitch*H sourceSize:MTLSizeMake(W,H,1)
           toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    }
    [enc endEncoding]; [first endCommandBuffer];
    XnFsr4Frame f = {(__bridge void *)color, (__bridge void *)depth, (__bridge void *)motion,
                     (__bridge void *)out, W, H, OW, OH, 0.125f*k, -0.125f*k, 1, 1, 1, k == 0, 1};
    uint64_t ready = 3u * k + 1u;
    id<MTLCommandBuffer> cb = [neural commandBuffer];
    if (!cb) return 0;
    [cb encodeWaitForEvent:event value:ready];
    if (!xnFsr4Encode(s, (__bridge void *)cb, &f)) return 0;
    [cb encodeSignalEvent:event value:ready + 2u];
    [last beginCommandBufferWithAllocator:allocator];
    enc = [last computeCommandEncoder];
    [enc copyFromTexture:out sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
             sourceSize:MTLSizeMake(OW,OH,1) toBuffer:dst destinationOffset:0
             destinationBytesPerRow:OW*8 destinationBytesPerImage:OW*OH*8];
    [enc endEncoding]; [last endCommandBuffer];
    MTL4CommitOptions *opts = [MTL4CommitOptions new];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block _Atomic int failed = 0;
    MTL4CommitOptions *tail = [MTL4CommitOptions new];
    MTL4CommitFeedbackHandler on_complete = ^(id<MTL4CommitFeedback> result) {
      (void)allocator;
      if (result.error) { NSLog(@"GPU ERROR %@", result.error); failed = 1; }
      dispatch_semaphore_signal(done);
    };
    [opts addFeedbackHandler:on_complete];
    [tail addFeedbackHandler:on_complete];
    // Register the Metal 3 wait before Metal 4 signals the event or the wake can be missed.
    [cb enqueue];
    [cb commit];
    [q commit:(id<MTL4CommandBuffer>[]){first} count:1 options:opts];
    [q signalEvent:event value:ready];
    [q waitForEvent:event value:ready + 2u];
    [q commit:(id<MTL4CommandBuffer>[]){last} count:1 options:tail];
    for (int i = 0; i < 2; i++)
      if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10*NSEC_PER_SEC))) {
        NSLog(@"Timed out after %d completions, event=%llu status=%lu error=%@", i,
              event.signaledValue, (unsigned long)cb.status, cb.error);
        return 0;
      }
    [cb waitUntilCompleted];
    if (failed || cb.error || event.signaledValue != ready + 2u) {
      NSLog(@"Unexpected completion, event=%llu error=%@", event.signaledValue, cb.error);
      return 0;
    }
    const __fp16 *pixels = dst.contents;
    double red[2] = {0};
    for (unsigned i = 0; i < OW*OH; ++i) {
      for (unsigned ch = 0; ch < 4; ++ch) if (!isfinite((float)pixels[4*i+ch])) {
        fprintf(stderr, "Nonfinite pixel %u channel %u\n", i, ch);
        return 0;
      }
      red[i % OW >= OW/2] += pixels[4*i];
    }
    double l = red[0]*2/(OW*OH), r = red[1]*2/(OW*OH);
    fprintf(stderr, "[test_fsr4_gpu] %s frame=%u finite=%u left=%.4f right=%.4f\n",
            mode, k, OW*OH, l, r);
    if (fabs(l-0.2) > 0.1 || fabs(r-0.8) > 0.2) return 0;
  }
  return 1;
}

int main(void) { @autoreleasepool {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  for (int rg = 1; rg >= 0; --rg) {
    XnFsr4 *s = xnFsr4Create((__bridge void *)device, NULL, rg);
    int ok = s && !xnFsr4Prewarm(s, 0, H, OW, OH) &&
             xnFsr4Prewarm(s, W, H, OW, OH) && xnFsr4Prewarm(s, W, H, OW, OH) &&
             test_mode(device, s, rg ? "lite-rg" : "lite");
    xnFsr4Destroy(s);
    if (!ok) return 1;
  }
  fprintf(stderr, "test_fsr4_gpu: PASS\n");
  return 0;
} }
