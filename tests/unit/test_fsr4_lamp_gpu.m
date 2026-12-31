// GPU only. Do very bright lamps keep their colour through FSR 4? A dark street with lamps from 3 to 3000 times the mean brightness, point
// sampled with the game's kind of jitter; every size of the network, history in 10 and in 16 bits. Must hold for 16. Prints the change of the
// rest of the picture and the GPU time as well. usage: test_fsr4_lamp_gpu [frames]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <unistd.h>
#include "exec_fsr4.h"
enum { RW = 1120, RH = 624, UW = 1920, UH = 1080, LAMPS = 7 };
static const float kPower[LAMPS] = {3, 10, 30, 100, 300, 1000, 3000}, kTint[3] = {1, .5f, .12f};
static id<MTLTexture> tex(id<MTLDevice> d, MTLPixelFormat f, int w, int h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared; return [d newTextureWithDescriptor:t];
}
static int lampX(int i) { return 200 + i * 250; }
// mean brightness about 1; a lamp is a disc of 12 pixels
static void scene(float x, float y, float *c) {
  for (int i = 0; i < LAMPS; i++) { const float u = x - lampX(i), v = y - 400; if (u * u + v * v < 144) { for (int k = 0; k < 3; k++) c[k] = kPower[i] * kTint[k]; return; } }
  const float g = .4f + 1.2f * y / UH + .3f * sinf(x * .11f) * sinf(y * .07f); c[0] = g; c[1] = g * .8f; c[2] = g * .6f;
}
static int run(id<MTLDevice> d, int mode, int h16, int frames, __fp16 *po, double *ms) {
  g_xn_fsr4_history16 = (uint32_t)h16;
  XnFsr4 *s = xnFsr4Create((__bridge void *)d, NULL, mode); if (!s || !xnFsr4Prewarm(s, RW, RH, UW, UH)) return 0;
  id<MTLTexture> o = tex(d, MTLPixelFormatRGBA16Float, UW, UH), c = tex(d, MTLPixelFormatRGBA16Float, RW, RH), z = tex(d, MTLPixelFormatR32Float, RW, RH), m = tex(d, MTLPixelFormatRG16Float, RW, RH);
  __fp16 *pc = malloc(RW * RH * 8); float *pz = malloc(RW * RH * 4); void *pm = calloc(RW * RH, 4); const MTLRegion all = MTLRegionMake2D(0, 0, RW, RH);
  for (int i = 0; i < RW * RH; i++) pz[i] = .001f;
  [m replaceRegion:all mipmapLevel:0 withBytes:pm bytesPerRow:RW * 4]; [z replaceRegion:all mipmapLevel:0 withBytes:pz bytesPerRow:RW * 4];
  id<MTLCommandQueue> q = [d newCommandQueue]; double jx = 0, jy = 0; int ok = 1;
  for (int k = 0; k < frames && ok; k++) @autoreleasepool {
    jx += .24512; jy += .43016; jx -= floor(jx + .5); jy -= floor(jy + .5);
    for (int y = 0; y < RH; y++) for (int x = 0; x < RW; x++) { float v[3]; scene((x + .5f - jx) * UW / RW, (y + .5f - jy) * UH / RH, v); __fp16 *r = pc + (y * RW + x) * 4; r[0] = v[0]; r[1] = v[1]; r[2] = v[2]; r[3] = 1; }
    [c replaceRegion:all mipmapLevel:0 withBytes:pc bytesPerRow:RW * 8];
    XnFsr4Frame f = {(__bridge void *)c, (__bridge void *)z, (__bridge void *)m, (__bridge void *)o, RW, RH, UW, UH, jx, jy, 1, 1, 1, k == 0, 1};
    id<MTLCommandBuffer> cb = [q commandBuffer]; ok = xnFsr4Encode(s, (__bridge void *)cb, &f);
    [cb commit]; [cb waitUntilCompleted]; if (cb.error) { NSLog(@"GPU ERROR %@", cb.error); ok = 0; }
  }
  // the price: 120 pictures handed over at once, so that the GPU runs at full clock
  __block double sum = 0; id<MTLCommandBuffer> last = nil;
  for (int k = 0; k < 120 && ok; k++) @autoreleasepool {
    XnFsr4Frame f = {(__bridge void *)c, (__bridge void *)z, (__bridge void *)m, (__bridge void *)o, RW, RH, UW, UH, jx, jy, 1, 1, 1, 0, 1};
    last = [q commandBuffer]; ok = xnFsr4Encode(s, (__bridge void *)last, &f); const int count = k >= 60 && k % 20 > 4;
    [last addCompletedHandler:^(id<MTLCommandBuffer> b) { if (count) sum += (b.GPUEndTime - b.GPUStartTime) * 1e3; }]; [last commit];
    if (k % 20 == 19) [last waitUntilCompleted];
  }
  [last waitUntilCompleted]; usleep(20000); *ms = sum / 45;
  [o getBytes:po bytesPerRow:UW * 8 fromRegion:MTLRegionMake2D(0, 0, UW, UH) mipmapLevel:0]; free(pc); free(pz); free(pm); xnFsr4Destroy(s); return ok;
}
int main(int argc, char **argv) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); const int frames = argc > 1 ? atoi(argv[1]) : 40; int bad = 0;
  static const int kMode[3] = {XN_FSR4_CFG_LITE_RG, XN_FSR4_CFG_FULL_RG, XN_FSR4_CFG_FULL}; static const char *kName[3] = {"light", "large", "max"};
  __fp16 *p[2] = {malloc(UW * UH * 8), malloc(UW * UH * 8)};
  for (int n = 0; n < 3; n++) {
    double was = 0;
    for (int h = 0; h < 2; h++) {
      double ms; if (!run(d, kMode[n], h, frames, p[h], &ms)) { fprintf(stderr, "%s, %d bits: did not run\n", kName[n], h ? 16 : 10); return 1; }
      fprintf(stderr, "%-5s %d bits, %.2f ms, middle of each lamp (red, green of red; should be the power, .50):", kName[n], h ? 16 : 10, ms);
      for (int i = 0; i < LAMPS; i++) { const __fp16 *r = p[h] + (400 * UW + lampX(i)) * 4; const float g = r[1] / fmaxf(r[0], 1e-6f); fprintf(stderr, "  %.0f: %.0f %.2f", kPower[i], (float)r[0], g);
        if (h && (fabsf(g - .5f) > .06f || r[0] < .7f * kPower[i])) bad++; }
      fputc('\n', stderr); if (!h) was = ms; else { double again; if (!run(d, kMode[n], 0, 8, p[0], &again) || !run(d, kMode[n], 0, frames, p[0], &again)) return 1; fprintf(stderr, "%-5s price: 10 bits %.3f and %.3f ms, 16 bits %.3f ms\n", kName[n], was, again, ms); }
    }
    double e = 0, w = 0, t[2] = {0}, sg = 0; long cnt = 0;   // the street without the lamps
    for (int y = 500; y < UH; y++) for (int x = 0; x < UW; x++) for (int k = 0; k < 3; k++) { float v[3]; scene(x + .5f, y + .5f, v); const float a = p[0][(y * UW + x) * 4 + k], b = p[1][(y * UW + x) * 4 + k], r = fabsf(a - b) / v[k];
      e += r; sg += (b - a) / v[k]; w = fmax(w, r); cnt++; t[0] += fabsf(a - v[k]) / v[k]; t[1] += fabsf(b - v[k]) / v[k]; }
    fprintf(stderr, "%-5s street, 16 against 10 bits: mean %.4f %% (with sign %+.4f %%), largest %.3f %%; against the true street: 10 bits %.4f %%, 16 bits %.4f %%\n", kName[n], e / cnt * 100, sg / cnt * 100, w * 100, t[0] / cnt * 100, t[1] / cnt * 100);
  }
  fprintf(stderr, bad ? "test_fsr4_lamp_gpu: %d lamps wrong with 16 bits\n" : "test_fsr4_lamp_gpu: PASS\n", bad); return bad != 0;
} }
