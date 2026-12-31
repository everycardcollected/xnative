// Arm's upscaler through exec_nss.h on a Metal 4 queue, at the game's sizes: a still picture stays itself, nothing is NaN, other sizes are refused,
// a reset forgets the old picture. Prints the GPU time of one picture. usage: test_nss_gpu FOLDER (data/nss)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include "exec_nss.h"
enum { RW = 1120, RH = 624, UW = 1920, UH = 1080 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_nss_gpu: %d: %s\n", __LINE__, #x); return 1; } } while (0)
static float half_f(uint16_t h) { const int e = (h >> 10) & 31, m = h & 1023; const float v = e == 31 ? (m ? NAN : INFINITY) : e ? ldexpf(1024.f + m, e - 25) : ldexpf((float)m, -24); return h >> 15 ? -v : v; }
static id<MTLTexture> tex(id<MTLDevice> d, MTLPixelFormat f, int w, int h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:(NSUInteger)w height:(NSUInteger)h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared;
  return [d newTextureWithDescriptor:t];
}
// A soft pattern, sampled where the jitter puts the pixel. gain: how bright.
static float want(float u, float v, float gain) { return gain * (0.5f + 0.25f * sinf(u * 40.f) + 0.2f * cosf(v * 30.f)); }
static void paint(id<MTLTexture> t, float jx, float jy, float gain) {
  __fp16 *p = malloc(RW * RH * 8);
  for (int y = 0; y < RH; y++) for (int x = 0; x < RW; x++) {
    const float c = want((x + .5f - jx) / RW, (y + .5f - jy) / RH, gain);
    __fp16 *q = p + (y * RW + x) * 4; q[0] = c; q[1] = c * .8f; q[2] = c * .6f; q[3] = 1;
  }
  [t replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 8]; free(p);
}
static double off(id<MTLTexture> t, float gain, int *bad) {   // mean error of the red channel against the pattern
  uint16_t *p = malloc(UW * UH * 8); double e = 0; *bad = 0;
  [t getBytes:p bytesPerRow:UW * 8 fromRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0];
  for (int y = 0; y < UH; y++) for (int x = 0; x < UW; x++) {
    const float v = half_f(p[(y * UW + x) * 4]);
    if (!isfinite(v)) (*bad)++; else e += fabsf(v - want((x + .5f) / UW, (y + .5f) / UH, gain));
  }
  free(p); return e / (UW * UH);
}
int main(int argc, char **argv) {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); CHECK(d && argc > 1);
    CHECK(!xnNssCreate((__bridge void *)d, "/nonexistent", RW, RH, UW, UH));
    XnNss *s = xnNssCreate((__bridge void *)d, argv[1], RW, RH, UW, UH); CHECK(s);
    id<MTLTexture> c = tex(d, MTLPixelFormatRGBA16Float, RW, RH), m = tex(d, MTLPixelFormatRG16Float, RW, RH), z = tex(d, MTLPixelFormatR32Float, RW, RH), o = tex(d, MTLPixelFormatRGBA16Float, UW, UH);
    { float *p = malloc(RW * RH * 4); for (int i = 0; i < RW * RH; i++) p[i] = .01f; [z replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4]; free(p);
      p = calloc(RW * RH, 4); [m replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4]; free(p); }
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; id<MTL4CommandBuffer> cb = [d newCommandBuffer]; id<MTL4CommandAllocator> al = [d newCommandAllocator]; id<MTLSharedEvent> ev = [d newSharedEvent];
    MTLResidencySetDescriptor *rd = [MTLResidencySetDescriptor new]; id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:rd error:nil];
    for (id<MTLTexture> t in @[c, m, z, o]) [rs addAllocation:t];
    [rs commit]; [q addResidencySet:rs];
    __block double gpu = 0; __block int n = 0; double err[2] = {0}; int bad = 0;
    for (int k = 0; k < 48; k++) {
      const float gain = k < 24 ? 1.f : 4.f, jx = (float)((k * 5) % 16) / 16.f - .47f, jy = (float)((k * 7) % 16) / 16.f - .47f;   // brighter after a reset
      paint(c, jx, jy, gain);
      [al reset]; [cb beginCommandBufferWithAllocator:al];
      XnFsr4Frame f = {(__bridge void *)c, (__bridge void *)z, (__bridge void *)m, (__bridge void *)o, RW, RH, UW, UH, jx, jy, 1, 1, 1, k == 0 || k == 24, 1};
      XnFsr4Frame g = f; g.in_w--; CHECK(!xnNssEncode(s, (__bridge void *)cb, &g));
      CHECK(xnNssEncode(s, (__bridge void *)cb, &f));
      [cb endCommandBuffer];
      MTL4CommitOptions *co = [MTL4CommitOptions new]; dispatch_semaphore_t done = dispatch_semaphore_create(0); __block NSError *fault = nil;
      [co addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { fault = fb.error; if (k % 24 > 7) { gpu += fb.GPUEndTime - fb.GPUStartTime; n++; } dispatch_semaphore_signal(done); }];
      [q commit:&cb count:1 options:co]; [q signalEvent:ev value:(uint64_t)k + 1];
      CHECK([ev waitUntilSignaledValue:(uint64_t)k + 1 timeoutMS:5000]); dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5000000000ll));
      if (fault) { fprintf(stderr, "test_nss_gpu: picture %d: %s\n", k, fault.localizedDescription.UTF8String); return 1; }
      if (k % 24 == 23) { err[k / 24] = off(o, gain, &bad); CHECK(!bad); }
    }
    printf("test_nss_gpu: %.2f ms a picture (alone on the GPU), mean error %.4f and %.4f of 1\n", gpu / n * 1e3, err[0], err[1] / 4);
    CHECK(err[0] < .02 && err[1] / 4 < .02);
    xnNssDestroy(s);
    printf("test_nss_gpu OK\n");
  }
  return 0;
}
