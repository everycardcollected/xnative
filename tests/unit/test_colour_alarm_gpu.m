// The colour repair kernels count the pixels they change: planted bad pixels must be counted, a clean image must count 0.
// "bench" also times them against the same kernels without the counters.
#import <Foundation/Foundation.h>
#include <math.h>
#import <Metal/Metal.h>
#include "exec_kernels.inc"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static id<MTLLibrary> lib(id<MTLDevice> dev, NSString *src) {
  MTLCompileOptions *o = [MTLCompileOptions new];
  o.mathMode = MTLMathModeSafe;
  o.preprocessorMacros = @{@"XN_RT_SANITIZE": @1};
  NSError *e = nil;
  id<MTLLibrary> l = [dev newLibraryWithSource:src options:o error:&e];
  if (!l) { NSLog(@"%@", e); exit(1); }
  return l;
}
// One run of kernel `name` over a w x h image with `nan`, `inf` and `neg` planted pixels. Returns GPU ms for one pass.
static double run(id<MTLDevice> dev, id<MTLLibrary> l, NSString *name, unsigned w, unsigned h, unsigned nan, unsigned inf, unsigned neg, int reps, uint32_t out[2], int plant) {
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:name] error:NULL];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
  td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> a = [dev newTextureWithDescriptor:td], b = [dev newTextureWithDescriptor:td];
  uint16_t *px = malloc((size_t)w * h * 8);
  for (size_t i = 0; i < (size_t)w * h * 4; i++) px[i] = 0x3800;   // 0.5
  const unsigned bad = nan + inf + neg;
  for (unsigned i = 0; i < bad; i++) {
    const size_t at = (size_t)i * ((size_t)w * h / bad);
    px[at * 4 + i % 4] = i < nan ? 0x7e00 : i < nan + inf ? (i & 1 ? 0xfc00 : 0x7c00) : 0xb800;
  }
  [a replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 8];
  id<MTLBuffer> n = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
  memset(n.contents, 0, 48);
  ((uint32_t *)n.contents)[2] = (uint32_t)plant;
  id<MTLCommandQueue> q = [dev newCommandQueue];
  double best = 1e9;
  for (int r = 0; r < reps; r++) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p]; [e setTexture:a atIndex:0]; [e setTexture:b atIndex:1]; [e setBuffer:n offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    const double ms = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
    if (ms < best) best = ms;
  }
  memcpy(out, n.contents, 8);
  uint16_t *got = malloc((size_t)w * h * 8);
  [b getBytes:got bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  for (size_t i = 0; i < (size_t)w * h * 4; i++) if ((got[i] & 0x7c00) == 0x7c00) { CHECK(0, "%s left a value that is not finite", name.UTF8String); break; }
  free(px); free(got);
  return best;
}
// finite_hdr's limit for lamps: a street of `street` with one orange lamp of `lamp`, `was` the mean from the picture before; both as they come out
static double lamps(id<MTLDevice> dev, id<MTLLibrary> l, float times, float was, float street, float lamp, float out[4], float *mean) {
  enum { W = 1120, H = 624 };
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"finite_hdr"] error:NULL];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
  td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> a = [dev newTextureWithDescriptor:td], b = [dev newTextureWithDescriptor:td]; __fp16 *px = malloc(W * H * 8);
  for (int i = 0; i < W * H; i++) { const int x = i % W, y = i / W, in = x >= 300 && x < 320 && y >= 200 && y < 220; px[i * 4] = in ? lamp : street; px[i * 4 + 1] = in ? lamp * .5f : street; px[i * 4 + 2] = in ? lamp * .125f : street; px[i * 4 + 3] = 1; }
  [a replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 8]; free(px);
  id<MTLBuffer> n = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared]; memset(n.contents, 0, 48); ((float *)n.contents)[4] = times; ((float *)n.contents)[5] = was;
  id<MTLCommandQueue> q = [dev newCommandQueue]; double best = 1e9;
  for (int r = 0; r < (was > 0 ? 1 : 30); r++) {   // 0: from the mean the kernel itself keeps, and the time
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p]; [e setTexture:a atIndex:0]; [e setTexture:b atIndex:1]; [e setBuffer:n offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    best = fmin(best, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
  }
  __fp16 g[8]; [b getBytes:g bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(310, 210, 1, 1) mipmapLevel:0]; [b getBytes:g + 4 bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(700, 400, 1, 1) mipmapLevel:0];
  out[0] = g[0]; out[1] = g[1]; out[2] = g[2]; out[3] = g[4]; *mean = ((float *)n.contents)[5]; return best;
}
// One broken pixel of kind `bad` inside a bright field with a dark one beside it. What the kernel makes of it, and what it notes for the log.
static void note(id<MTLDevice> dev, id<MTLLibrary> l, NSString *name, uint16_t bad, float out[4], uint32_t *place, float seen[4]) {
  enum { W = 64, H = 64 };
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:name] error:NULL];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
  td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  id<MTLTexture> a = [dev newTextureWithDescriptor:td], b = [dev newTextureWithDescriptor:td]; static __fp16 px[W * H * 4];
  for (int i = 0; i < W * H * 4; i++) px[i] = 50;
  for (int k = 0; k < 4; k++) px[(20 * W + 19) * 4 + k] = 10;
  ((uint16_t *)px)[(20 * W + 20) * 4 + 1] = bad;
  [a replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 8];
  id<MTLBuffer> n = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared]; memset(n.contents, 0, 48);
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:p]; [e setTexture:a atIndex:0]; [e setTexture:b atIndex:1]; [e setBuffer:n offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  __fp16 g[4]; [b getBytes:g bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(20, 20, 1, 1) mipmapLevel:0]; for (int k = 0; k < 4; k++) out[k] = g[k];
  *place = ((uint32_t *)n.contents)[6]; memcpy(seen, (float *)n.contents + 8, 16);
}
int main(int c, char **v) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("no GPU: NOT RUN\n"); return 2; }
    id<MTLLibrary> l = lib(dev, @(exec_kernels));
    uint32_t n[2];
    run(dev, l, @"finite_hdr", 320, 180, 0, 0, 0, 1, n, 0);        CHECK(n[0] == 0 && n[1] == 0, "clean: %u %u", n[0], n[1]);
    run(dev, l, @"finite_hdr_fsr4", 320, 180, 0, 0, 0, 1, n, 0);   CHECK(n[0] == 0 && n[1] == 0, "clean fsr4: %u %u", n[0], n[1]);
    run(dev, l, @"finite_hdr", 320, 180, 7, 5, 9, 1, n, 0);        CHECK(n[0] == 12 && n[1] == 0, "finite_hdr leaves negatives alone: %u %u, not 12 0", n[0], n[1]);
    run(dev, l, @"finite_hdr_fsr4", 320, 180, 7, 5, 9, 1, n, 0);   CHECK(n[0] == 12 && n[1] == 9, "fsr4: %u %u, not 12 9", n[0], n[1]);
    float o[4], mean;
    const double t0 = lamps(dev, l, 0, 0, .0039f, 100, o, &mean); CHECK(o[0] == 100 && o[1] == 50 && mean == 0, "no limit: %f %f", o[0], o[1]);
    const double t1 = lamps(dev, l, 3000, 0, .0039f, 100, o, &mean);   // night: the limit is 11.7
    CHECK(fabsf(mean / .0039f - 1) < .05f && fabsf(o[0] / 11.7f - 1) < .06f && fabsf(o[1] / o[0] - .5f) < .01f && fabsf(o[2] / o[0] - .125f) < .01f, "night lamp: %f %f %f, mean %f", o[0], o[1], o[2], mean);
    CHECK(fabsf(o[3] / .0039f - 1) < .01f, "the street changed: %f", o[3]);
    lamps(dev, l, 3000, .0039f, 13, 20000, o, &mean); CHECK(o[3] == 13 && fabsf(o[0] / 20000 - 1) < .03f, "a cut from night to day: street %f lamp %f", o[3], o[0]);
    lamps(dev, l, 3000, 13, 13, 30000, o, &mean); CHECK(o[0] == 30000 && o[3] == 13, "day: %f %f", o[0], o[3]);
    for (int k = 0; k < 2; k++) for (int j = 0; j < 3; j++) {   // NaN, +Inf, -Inf at (20,20)
      NSString *name = k ? @"finite_hdr_fsr4" : @"finite_hdr"; float seen[4]; uint32_t at; const uint16_t kinds[] = {0x7e00, 0x7c00, 0xfc00}; const float was[] = {0, k ? 65504 : 1, 0};
      note(dev, l, name, kinds[j], o, &at, seen);
      CHECK(o[0] == 50 && o[1] == was[j] && at == (21u | 20u << 16) && seen[0] == 50 && !isfinite(seen[1]) && seen[2] == 50, "%s kind %d: %f %f, place %x, seen %f %f", name.UTF8String, j, o[0], o[1], at, seen[0], seen[1]);
    }
    printf("lamps at 1120x624: %.3f ms without a limit, %.3f ms with it\n", t0, t1);
    // xnAlarmPlantForTest: colour: one bad pixel in a clean image, once although the kernel runs three times.
    for (int k = 0; k < 2; k++) {
      run(dev, l, k ? @"finite_hdr_fsr4" : @"finite_hdr", 320, 180, 0, 0, 0, 3, n, 1);
      CHECK(n[0] == 1 && n[1] == 0, "planted pixel: %u %u, not 1 0", n[0], n[1]);
    }
    if (c > 1 && !strcmp(v[1], "bench")) {
      NSMutableString *s = [@(exec_kernels) mutableCopy];
      const NSUInteger cut = [s replaceOccurrencesOfString:@"atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed);" withString:@"" options:0 range:NSMakeRange(0, s.length)]
        + [s replaceOccurrencesOfString:@"else if (any(v < 0.0f)) atomic_fetch_add_explicit(bad + 1, 1u, memory_order_relaxed);" withString:@"" options:0 range:NSMakeRange(0, s.length)]
        + [s replaceOccurrencesOfString:@"if (p.x + p.y == 0u && atomic_load_explicit(bad + 2, memory_order_relaxed))" withString:@"if (false)" options:0 range:NSMakeRange(0, s.length)];
      CHECK(cut == 5, "the kernels changed: %lu places found, not 5", (unsigned long)cut);
      id<MTLLibrary> old = lib(dev, s);
      const unsigned W = 1920, H = 1080, bads[] = {0, 2000, 200000, W * H};
      for (int k = 0; k < 2; k++) for (int i = 0; i < 4; i++) {
        NSString *name = k ? @"finite_hdr_fsr4" : @"finite_hdr";
        const double t0 = run(dev, old, name, W, H, bads[i], 0, 0, 40, n, 0), t1 = run(dev, l, name, W, H, bads[i], 0, 0, 40, n, 0);
        printf("%-16s 1920x1080, %7u bad pixels: %.3f ms without, %.3f ms with the counter\n", name.UTF8String, bads[i], t0, t1);
      }
    }
    printf("%s\n", fails ? "test_colour_alarm_gpu FAILED" : "test_colour_alarm_gpu OK");
  }
  return fails != 0;
}
