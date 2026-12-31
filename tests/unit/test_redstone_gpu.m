// AMD's frame generation network (exec_redstone.h). A picture that moves 16 pixels a frame: the made one must lie in the middle. Prints the GPU time.
// test_redstone_gpu WxH a.raw b.raw depth.raw motion.raw IWxIH out.raw : the picture between two given ones (BGRA8, R32Float, RG16Float in pixels previous minus current)
// XNATIVE_REDSTONE_LIVE names another folder than data/redstone/live, to check the fast form of the steps against the plain one.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include "exec_redstone.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_redstone_gpu: %d: %s\n", __LINE__, #x); return 1; } } while (0)
static uint32_t UW = 1920, UH = 1080, RW = 1120, RH = 624; enum { STEP = 16 };
static id<MTLTexture> tex(id<MTLDevice> d, MTLPixelFormat f, uint32_t w, uint32_t h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared;
  return [d newTextureWithDescriptor:t];
}
static float at(float x, float y) { return 128.f + 55.f * sinf(x * .061f + 1.3f * sinf(y * .02f)) + 45.f * sinf(x * .023f + y * .037f); }
static double off(id<MTLTexture> t, float x0) {
  uint8_t *p = malloc(UW * UH * 4); double e = 0; int n = 0;
  [t getBytes:p bytesPerRow:UW * 4 fromRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0];
  for (uint32_t y = 40; y < UH - 40; y++) for (uint32_t x = 80; x < UW - 80; x++, n++) e += fabsf(p[(y * UW + x) * 4 + 1] - at((float)x - x0, (float)y));
  free(p); return e / n;
}
static int fill(id<MTLTexture> t, const char *file, size_t texel) {
  NSData *d = [NSData dataWithContentsOfFile:@(file)]; if (d.length != t.width * t.height * texel) return 0;
  [t replaceRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0 withBytes:d.bytes bytesPerRow:t.width * texel]; return 1;
}
// The fast form counts on the order in which the matrix hardware spreads a matrix over the 32 lanes: ask it.
static int layout_right(id<MTLDevice> d) {
  const char *dir = getenv("XNATIVE_REDSTONE_LIVE");
  id<MTLLibrary> l = [d newLibraryWithURL:[NSURL fileURLWithPath:[@(dir && *dir ? dir : "data/redstone/live") stringByAppendingPathComponent:@"redstone.metallib"]] error:nil];
  id<MTLFunction> f = [l newFunctionWithName:@"redstone_layout"]; if (!f) return 1;   // the plain form
  NSError *err = nil; id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:f error:&err];
  if (!p) { fprintf(stderr, "layout: %s\n", err.localizedDescription.UTF8String); return 0; }
  id<MTLBuffer> b = [d newBufferWithLength:576 * 16 options:0], w = [d newBufferWithLength:4096 options:0]; id<MTLCommandBuffer> c = [[d newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
  [e setComputePipelineState:p]; [e setBuffer:b offset:0 atIndex:0]; [e setBuffer:w offset:0 atIndex:1]; [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [e endEncoding]; [c commit]; [c waitUntilCompleted];
  int bad = c.error != nil;
  for (int k = 0; k < 2; k++) {
    const uint32_t (*o)[4] = (const uint32_t (*)[4])b.contents + k * 288;
    for (uint32_t lane = 0; lane < 32; lane++) {
      bad += o[256 + lane][0] != 8 || o[256 + lane][1] != 8;
      for (uint32_t i = 0; i < 8; i++) { const uint32_t *q = o[lane * 8 + i], col = 4 * (lane & 1) + 8 * (lane >> 3 & 1) + (i & 3), row = ((lane & 7) >> 1) + 4 * (lane >> 4) + 8 * (i >> 2); bad += q[0] != col || q[1] != row || q[2] != col || q[3] != row; }
    }
    if (bad) for (int i = 0; i < 256; i += 4) printf("lane %d number %d: left column %u row %u, result column %u row %u\n", i / 8, i % 8, o[i][0], o[i][1], o[i][2], o[i][3]);
    if (bad) { printf("numbers a lane holds: %u and %u\n", o[256][0], o[256][1]); return 0; }
  }
  return 1;
}
int main(int argc, char **argv) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getenv("SIZE")) CHECK(sscanf(getenv("SIZE"), "%ux%u", &UW, &UH) == 2);
    if (argc > 1) { CHECK(argc == 8); CHECK(sscanf(argv[1], "%ux%u", &UW, &UH) == 2 && sscanf(argv[6], "%ux%u", &RW, &RH) == 2); }
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); CHECK(d);
    if (!xnRedstoneHere(UW, UH)) { printf("test_redstone_gpu: no data for %ux%u, left out\n", UW, UH); return argc > 1; }
    id<MTLTexture> c[2] = {tex(d, MTLPixelFormatBGRA8Unorm, UW, UH), tex(d, MTLPixelFormatBGRA8Unorm, UW, UH)}, o = tex(d, MTLPixelFormatBGRA8Unorm, UW, UH), z = tex(d, MTLPixelFormatR32Float, RW, RH), m = tex(d, MTLPixelFormatRG16Float, RW, RH);
    if (argc > 1) CHECK(fill(c[0], argv[2], 4) && fill(c[1], argv[3], 4) && fill(z, argv[4], 4) && fill(m, argv[5], 4));
    else { float *p = malloc(RW * RH * 4); for (uint32_t i = 0; i < RW * RH; i++) p[i] = .01f; [z replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4];
      __fp16 *q = (__fp16 *)p; for (uint32_t i = 0; i < RW * RH; i++) { q[2 * i] = -(float)STEP * RW / UW; q[2 * i + 1] = 0; } [m replaceRegion:MTLRegionMake2D(0, 0, RW, RH) mipmapLevel:0 withBytes:p bytesPerRow:RW * 4]; free(p); }
    CHECK(layout_right(d));
    const uint32_t net = getenv("NET") ? (uint32_t)atoi(getenv("NET")) : 0;   // the network's height
    void *r = xnRedstoneCreateNet((__bridge void *)d, UW, UH, net); CHECK(r);
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; id<MTL4CommandBuffer> cb = [d newCommandBuffer]; id<MTL4CommandAllocator> al = [d newCommandAllocator]; id<MTLSharedEvent> ev = [d newSharedEvent];
    id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
    for (id<MTLTexture> t in @[c[0], c[1], o, z, m]) [rs addAllocation:t];
    [rs commit]; [q addResidencySet:rs];
    // as in the game: most presents on one queue, some on another, each with its own fence. The processor's wait orders the two
    id<MTL4CommandQueue> q2 = [d newMTL4CommandQueue]; [q2 addResidencySet:rs]; id<MTLFence> of[2] = {[d newFence], [d newFence]};
    __block double gpu = 0, least = 1; __block int n = 0; int wrong = 0; double worst = 0; uint8_t *p = malloc(UW * UH * 4);
    const int frames = argc > 1 ? 20 : 24, times = getenv("TIMES") ? atoi(getenv("TIMES")) : 1;   // TIMES: the same picture so often in one job, for the price at full clock
    for (int k = 0; k < frames; k++) {
      if (argc == 1) {
        for (uint32_t y = 0; y < UH; y++) for (uint32_t x = 0; x < UW; x++) { uint8_t *b = p + (y * UW + x) * 4; b[0] = b[1] = b[2] = (uint8_t)lrintf(at((float)x - (float)k * STEP, (float)y)); b[3] = 255; }
        [c[k & 1] replaceRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0 withBytes:p bytesPerRow:UW * 4];
      }
      XnRedstoneFrame f = {.command_buffer = (__bridge void *)cb, .color = (__bridge void *)c[argc > 1 ? 1 : k & 1], .prev_color = (__bridge void *)c[argc > 1 ? 0 : !(k & 1)], .depth = (__bridge void *)z, .motion = (__bridge void *)m,
        .output = (__bridge void *)o, .mv_x = 1, .mv_y = 1, .depth_reversed = 1, .wait = (__bridge void *)of[k % 5 == 3], .update = (__bridge void *)of[k % 5 == 3], .reset = k == 0 || (argc == 1 && k == 12)};
      [al reset]; [cb beginCommandBufferWithAllocator:al];
      const int got = xnRedstoneEncode(r, &f); CHECK(got == (f.reset ? 2 : 1));
      for (int i = 1; i < times && got == 1; i++) CHECK(xnRedstoneEncode(r, &f) == 1);
      [cb endCommandBuffer];
      MTL4CommitOptions *co = [MTL4CommitOptions new]; dispatch_semaphore_t done = dispatch_semaphore_create(0); __block NSError *fault = nil;
      [co addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { fault = fb.error; if (got == 1 && k % 12 > 3) { const double t = (fb.GPUEndTime - fb.GPUStartTime) / times; gpu += t; least = fmin(least, t); n++; } dispatch_semaphore_signal(done); }];
      id<MTL4CommandQueue> now = k % 5 == 3 ? q2 : q; [now commit:&cb count:1 options:co]; [now signalEvent:ev value:(uint64_t)k + 1];
      CHECK([ev waitUntilSignaledValue:(uint64_t)k + 1 timeoutMS:20000]); dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20000000000ll));
      if (fault) { fprintf(stderr, "test_redstone_gpu: picture %d: %s\n", k, fault.localizedDescription.UTF8String); return 1; }
      if (argc == 1 && got == 1 && k % 12 > 3) {
        const double mid = off(o, ((float)k - .5f) * STEP), old = off(o, ((float)k - 1.f) * STEP), new = off(o, (float)k * STEP);
        if (mid > worst) worst = mid;
        if (k == 11) printf("test_redstone_gpu: mean difference to the middle %.2f, to the last picture %.2f, to the new one %.2f of 255\n", mid, old, new);
        if (!(mid < old * .5 && mid < new * .5)) { printf("test_redstone_gpu: picture %d WRONG: to the middle %.2f, to the last %.2f, to the new one %.2f\n", k, mid, old, new); wrong = 1; }
      }
    }
    if (argc > 1) { [o getBytes:p bytesPerRow:UW * 4 fromRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0]; CHECK([[NSData dataWithBytesNoCopy:p length:UW * UH * 4 freeWhenDone:NO] writeToFile:@(argv[7]) atomically:NO]); }
    printf("test_redstone_gpu: %.2f ms a made picture (alone on the GPU; least %.2f), worst mean difference %.2f\n", gpu / n * 1e3, least * 1e3, worst);
    free(p); xnRedstoneFree(r); if (wrong) return 1;
    printf("test_redstone_gpu OK\n");
  }
  return 0;
}
