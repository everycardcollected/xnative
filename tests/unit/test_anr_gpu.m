// ANR through exec_anr.h at the game's sizes: a picture that moves 16 pixels a frame, and the one made between two of them must lie in the middle.
// The motion has the same sign and scale that the executor gives Apple's (previous minus current, in pixels of the motion image). Prints the GPU time.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include "exec_anr.h"
enum { RW = 1120, RH = 624, UW = 1920, UH = 1080, STEP = 16 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_anr_gpu: %d: %s\n", __LINE__, #x); return 1; } } while (0)
static id<MTLTexture> tex(id<MTLDevice> d, MTLPixelFormat f, int w, int h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:(NSUInteger)w height:(NSUInteger)h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared;
  return [d newTextureWithDescriptor:t];
}
static float at(float x, float y) { return 128.f + 55.f * sinf(x * .061f + 1.3f * sinf(y * .02f)) + 45.f * sinf(x * .023f + y * .037f); }
static double off(id<MTLTexture> t, float x0) {
  uint8_t *p = malloc(UW * UH * 4); double e = 0; int n = 0;
  [t getBytes:p bytesPerRow:UW * 4 fromRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0];
  for (int y = 40; y < UH - 40; y++) for (int x = 80; x < UW - 80; x++, n++) e += fabsf(p[(y * UW + x) * 4 + 1] - at(x - x0, y));
  free(p); return e / n;
}
int main(void) {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); CHECK(d);
    int own = 0; CHECK(xnAnrSetup());
    id<MTLTexture> c[2] = {tex(d, MTLPixelFormatBGRA8Unorm, UW, UH), tex(d, MTLPixelFormatBGRA8Unorm, UW, UH)}, o = tex(d, MTLPixelFormatBGRA8Unorm, UW, UH), z = tex(d, MTLPixelFormatR32Float, RW, RH), m = tex(d, MTLPixelFormatRG16Float, RW, RH);
    { float *p = malloc(RW * RH * 4); for (int i = 0; i < RW * RH; i++) p[i] = .01f; [z replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4];
      __fp16 *q = (__fp16 *)p; for (int i = 0; i < RW * RH; i++) { q[2 * i] = -(float)STEP * RW / UW; q[2 * i + 1] = 0; } [m replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4]; free(p); }
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; id<MTL4CommandBuffer> cb = [d newCommandBuffer]; id<MTL4CommandAllocator> al = [d newCommandAllocator]; id<MTLSharedEvent> ev = [d newSharedEvent];
    id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
    for (id<MTLTexture> t in @[c[0], c[1], o, z, m]) [rs addAllocation:t];
    [rs commit]; [q addResidencySet:rs];
    XnAnrFrame f = {(__bridge void *)d, (__bridge void *)cb, NULL, &own, NULL, (__bridge void *)z, (__bridge void *)m, (__bridge void *)o, RW, RH, UW, UH, 1, 1, .1f, 10000, 1.f / 30, 60, 1, 0};
    CHECK(xnAnrEncode(&f) == 0);   // not prepared
    CHECK(xnAnrPrepare((__bridge void *)d, &own, RW, RH, UW, UH));
    __block double gpu = 0; __block int n = 0; double worst = 0; uint8_t *p = malloc(UW * UH * 4);
    for (int k = 0; k < 24; k++) {
      for (int y = 0; y < UH; y++) for (int x = 0; x < UW; x++) { uint8_t *b = p + (y * UW + x) * 4; b[0] = b[1] = b[2] = (uint8_t)lrintf(at(x - (float)k * STEP, y)); b[3] = 255; }
      [c[k & 1] replaceRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0 withBytes:p bytesPerRow:UW * 4];
      [al reset]; [cb beginCommandBufferWithAllocator:al];
      f.color = (__bridge void *)c[k & 1]; f.reset = k == 0 || k == 12;
      const int r = xnAnrEncode(&f); CHECK(r == (f.reset ? 2 : 1));
      [cb endCommandBuffer];
      MTL4CommitOptions *co = [MTL4CommitOptions new]; dispatch_semaphore_t done = dispatch_semaphore_create(0); __block NSError *fault = nil;
      [co addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { fault = fb.error; if (r == 1 && k % 12 > 3) { gpu += fb.GPUEndTime - fb.GPUStartTime; n++; } dispatch_semaphore_signal(done); }];
      [q commit:&cb count:1 options:co]; [q signalEvent:ev value:(uint64_t)k + 1];
      CHECK([ev waitUntilSignaledValue:(uint64_t)k + 1 timeoutMS:5000]); dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5000000000ll));
      if (fault) { fprintf(stderr, "test_anr_gpu: picture %d: %s\n", k, fault.localizedDescription.UTF8String); return 1; }
      if (r == 1 && k % 12 > 3) { const double mid = off(o, (k - .5f) * STEP), old = off(o, (k - 1.f) * STEP), new = off(o, (float)k * STEP); if (mid > worst) worst = mid; if (k == 11) printf("test_anr_gpu: mean difference to the middle %.2f, to the last picture %.2f, to the new one %.2f of 255\n", mid, old, new); CHECK(mid < old * .5 && mid < new * .5); }
    }
    printf("test_anr_gpu: %.2f ms a made picture (alone on the GPU), worst mean difference %.2f\n", gpu / n * 1e3, worst);
    free(p); xnAnrForget((__bridge void *)d, &own);
    printf("test_anr_gpu OK\n");
  }
  return 0;
}
