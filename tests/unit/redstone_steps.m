// Every step of AMD's network in the plain and in the fast form (tools/redstone/make.sh ref, fast) on the same numbers; names the steps whose results differ.
// usage: redstone_steps data/redstone/live-ref data/redstone/live A hand tool, not a unit test: preparing the plain form takes minutes.
#include "../../src/exec/exec_redstone.m"
static float at(float x, float y) { return 128.f + 55.f * sinf(x * .061f + 1.3f * sinf(y * .02f)) + 45.f * sinf(x * .023f + y * .037f); }
static id<MTLTexture> shared_tex(id<MTLDevice> d, MTLPixelFormat f, uint32_t w, uint32_t h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared; return [d newTextureWithDescriptor:t];
}
static float half_of(uint16_t v) { __fp16 h; memcpy(&h, &v, 2); return (float)h; }
// What the network gets beside the two pictures, in both forms: two thrown pictures and two motions, or both of each in one texture (picture.h). in: the thrown pictures.
typedef struct { __strong id<MTLTexture> flow[2], thrown[2]; } Side;
static Side side_of(id<MTLDevice> d, const XnRedstone *r, uint32_t w, uint32_t h, id<MTLTexture> t0, id<MTLTexture> t1) {
  const uint32_t sw = w / 3, sh = h / 3;
  if (!r->plan.change[0].pair) return (Side){{shared_tex(d, MTLPixelFormatRG16Float, w / 8, h / 8), shared_tex(d, MTLPixelFormatRG16Float, w / 8, h / 8)}, {t0, t1}};
  Side s = {{shared_tex(d, MTLPixelFormatRGBA16Float, w / 8, h / 8), nil}, {shared_tex(d, MTLPixelFormatRGBA16Float, sw, sh), shared_tex(d, MTLPixelFormatR8Uint, sw, sh)}};
  uint32_t *a = malloc(sw * sh * 8), *b = malloc(sw * sh * 8), *m = malloc(sw * sh * 8); uint8_t *k = malloc(sw * sh); const MTLRegion all = MTLRegionMake2D(0, 0, sw, sh);
  [t0 getBytes:a bytesPerRow:sw * 8 fromRegion:all mipmapLevel:0]; [t1 getBytes:b bytesPerRow:sw * 8 fromRegion:all mipmapLevel:0];
  for (uint32_t i = 0; i < sw * sh; i++) {   // as redstone_pair does
    m[2 * i] = (a[2 * i] & 0xffff) == 0x7bff ? 0 : a[2 * i]; m[2 * i + 1] = (b[2 * i] & 0xffff) == 0x7bff ? 0 : b[2 * i];
    k[i] = (uint8_t)((a[2 * i + 1] && a[2 * i] != 0x7bff7bff) | (b[2 * i + 1] && b[2 * i] != 0x7bff7bff) << 1);
  }
  [s.thrown[0] replaceRegion:all mipmapLevel:0 withBytes:m bytesPerRow:sw * 8]; [s.thrown[1] replaceRegion:all mipmapLevel:0 withBytes:k bytesPerRow:sw]; free(a); free(b); free(m); free(k); return s;
}
static void read_flow(const Side *s, uint32_t w, uint32_t h, int which, uint8_t *to) {   // 4 bytes a place
  const MTLRegion all = MTLRegionMake2D(0, 0, w / 8, h / 8);
  if (s->flow[1]) { [s->flow[which] getBytes:to bytesPerRow:w / 8 * 4 fromRegion:all mipmapLevel:0]; return; }
  uint32_t *v = malloc(w / 8 * (h / 8) * 8); [s->flow[0] getBytes:v bytesPerRow:w / 8 * 8 fromRegion:all mipmapLevel:0];
  for (uint32_t i = 0; i < w / 8 * (h / 8); i++) memcpy(to + i * 4, v + 2 * i + which, 4);
  free(v);
}
static uint32_t SW = 1920, SH = 1080;
// redstone_steps whole A B: the network from the first step to the last in both forms, three different pairs of pictures with noise, the working memory full of rubbish (no
// numbers at all) before each. The made pictures and the motion must be the same but for rounding.
static int whole(char **dirs) {   // FILL: 0 empty memory, 1 no numbers at all (as given), 2 ordinary numbers left by others
  const int fill = getenv("FILL") ? atoi(getenv("FILL")) : 1;
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); const uint32_t W = SW, H = SH; XnRedstone *r[2]; id<MTLCommandQueue> q = [d newCommandQueue]; int wrong = 0;
  for (int k = 0; k < 2; k++) { setenv("XNATIVE_REDSTONE_LIVE", dirs[k], 1); r[k] = CFBridgingRelease(xnRedstoneCreate((__bridge void *)d, W, H)); if (!r[k]) return 1; }
  id<MTLTexture> c[2] = {shared_tex(d, MTLPixelFormatBGRA8Unorm, W, H), shared_tex(d, MTLPixelFormatBGRA8Unorm, W, H)}, pk[2] = {shared_tex(d, MTLPixelFormatRG32Uint, W / 3, H / 3), shared_tex(d, MTLPixelFormatRG32Uint, W / 3, H / 3)};
  id<MTLBuffer> s = [d newBufferWithLength:SCRATCH options:MTLResourceStorageModeShared]; uint8_t *p = malloc(W * H * 4), *v[2] = {malloc(W * H * 4), malloc(W * H * 4)}; uint32_t seed = 1;
  for (int turn = 0; turn < 3; turn++) {
    const float by = (float)(turn * 14 + 3);
    for (int k = 0; k < 2; k++) {
      for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        uint8_t *b = p + (y * W + x) * 4; const float g = at((float)x - (float)k * by, (float)y + (float)(k * turn) * 5.f);
        for (int o = 0; o < 3; o++) { seed = seed * 1664525u + 1013904223u; b[o] = (uint8_t)fmaxf(0, fminf(255, g * (1.f - .2f * (float)o) + (float)(seed >> 28) - 8.f)); }
        if ((x / 97 + y / 61) % 7 == 0) b[0] = b[1] = b[2] = k ? 250 : 5;   // hard edges and places that fit nowhere
        b[3] = 255; }
      [c[k] replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:p bytesPerRow:W * 4];
      uint32_t *u = (uint32_t *)p; const __fp16 mx = (__fp16)((k ? -.5f : .5f) * by / (float)W); uint16_t bits; memcpy(&bits, &mx, 2); const float z = .01f; uint32_t near; memcpy(&near, &z, 4);
      for (uint32_t i = 0; i < (W / 3) * (H / 3); i++) { const int hole = (i / 53 + i / (W / 3) / 29) % 5; u[2 * i] = hole == 1 ? 0x7bff7bff : hole == 2 ? 0 : bits; u[2 * i + 1] = hole == 2 ? 0 : near; }   // holes: nothing known, nothing thrown there
      [pk[k] replaceRegion:MTLRegionMake2D(0, 0, W / 3, H / 3) mipmapLevel:0 withBytes:p bytesPerRow:(W / 3) * 8];
    }
    double sum = 0, flows = 0; int far = 0; size_t other = 0; __fp16 *fl[2] = {malloc(W / 8 * (H / 8) * 4), malloc(W / 8 * (H / 8) * 4)};
    for (int k = 0; k < 2; k++) {
      id<MTLTexture> o = shared_tex(d, MTLPixelFormatBGRA8Unorm, W, H); const Side side = side_of(d, r[k], W, H, pk[0], pk[1]);
      if (fill == 2) for (uint32_t j = 0; j < SCRATCH / 2; j++) { seed = seed * 1664525u + 1013904223u; ((__fp16 *)s.contents)[j] = (__fp16)((float)(seed >> 24) / 32.f - 4.f); }
      else memset(s.contents, fill ? 0x7e : 0, SCRATCH);
      FrameConst fc = {.render = {1120, 624}, .display = {W, H}, .lum = {0, 1}, .rect_max = {1, 1}}; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
      const int trace = getenv("TRACE") != NULL; size_t before = 0;
#define BIND() do { [e setBuffer:r[k]->weights offset:0 atIndex:B_WEIGHTS]; [e setBuffer:s offset:0 atIndex:B_SCRATCH]; [e setBytes:&fc length:sizeof fc atIndex:B_FRAME]; [e setBuffer:r[k]->sizes offset:0 atIndex:B_SIZES]; [e setBuffer:r[k]->numbers offset:0 atIndex:B_NUMBERS]; \
        [e setTexture:c[0] atIndex:1]; [e setTexture:c[1] atIndex:2]; [e setTexture:side.thrown[0] atIndex:5]; [e setTexture:side.thrown[1] atIndex:6]; [e setTexture:r[k]->none atIndex:7]; [e setSamplerState:r[k]->linear atIndex:0]; } while (0)
      BIND();
      for (uint32_t n = 0; n < r[k]->plan.runs; n++) {
        const Run u = r[k]->plan.run[n]; const uint32_t i = u.step; const U4 g = r[k]->table.groups[i], l = r[k]->table.local[i];
        if (!u.beside) [e memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
        if (i == 151) { [e setTexture:side.flow[0] atIndex:9]; [e setTexture:side.flow[1] atIndex:10]; }
        if (i >= 152) { [e setTexture:side.flow[0] atIndex:3]; [e setTexture:side.flow[1] atIndex:4]; [e setTexture:o atIndex:9]; }
        [e setBufferOffset:numbers_at(0, i) atIndex:B_NUMBERS]; [e setComputePipelineState:r[k]->step[i]]; [e dispatchThreadgroups:MTLSizeMake(g.x, g.y, g.z) threadsPerThreadgroup:MTLSizeMake(l.x, l.y, l.z)];
        if (trace && k == 1) {   // TRACE: which step is the first to make something that is no number
          [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; const uint16_t *h = s.contents; size_t none = 0, first = 0, last = 0;
          for (size_t j = 0; j < SCRATCH / 2; j++) if ((h[j] & 0x7c00) == 0x7c00 && h[j] != 0x7e7e) { if (!none++) first = j * 2; last = j * 2; }
          if (none != before) printf("  after step %u: %zu, 0x%zx to 0x%zx\n", i, none, first, last);
          before = none; cb = [q commandBuffer]; e = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent]; BIND();
        }
      }
      [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; if (cb.error) { fprintf(stderr, "whole: %s\n", cb.error.localizedDescription.UTF8String); return 1; }
      { const uint16_t *h = s.contents; size_t none = 0, first = 0; for (size_t j = 0; j < SCRATCH / 2; j++) if ((h[j] & 0x7c00) == 0x7c00 && h[j] != 0x7e7e) { if (!none++) first = j * 2; }
        if (none) printf("  form %d leaves %zu results that are no numbers, first at 0x%zx\n", k, none, first); }
      [o getBytes:v[k] bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0]; read_flow(&side, W, H, 0, (uint8_t *)fl[k]);
    }
    for (size_t j = 0; j < W * H * 4; j++) { const int a = abs(v[0][j] - v[1][j]); sum += a; other += a > 0; if (a > far) far = a; }
    for (size_t j = 0; j < W / 8 * (H / 8) * 2; j++) { const double a = fabs((double)fl[0][j] - (double)fl[1][j]) * W; if (!(a <= flows)) flows = a; }
    const double mean = sum / (double)(W * H * 4.); const int bad = !(mean < .02) || !(flows < 1); wrong += bad;
    printf("whole, pair %d: the made pictures differ by %.5f of 255 on average, %.3f%% of the numbers, at most %d; motion at most %.4f pixels%s\n", turn, mean, 100. * (double)other / (W * H * 4.), far, flows, bad ? "  WRONG" : ""); free(fl[0]); free(fl[1]);
  }
  free(p); free(v[0]); free(v[1]); printf("whole %s\n", wrong ? "WRONG" : "OK"); return wrong != 0;
}
int main(int argc, char **argv) {
  if (getenv("SIZE")) sscanf(getenv("SIZE"), "%ux%u", &SW, &SH);   // the size of the picture
  @autoreleasepool {
    if (argc == 2) {   // redstone_steps data/redstone/live: the price of each step, 40 times in a row with a barrier in between
      id<MTLDevice> d = MTLCreateSystemDefaultDevice(); setenv("XNATIVE_REDSTONE_LIVE", argv[1], 1);
      XnRedstone *r = CFBridgingRelease(xnRedstoneCreate((__bridge void *)d, SW, SH)); if (!r) return 1;
      id<MTLTexture> c = shared_tex(d, MTLPixelFormatBGRA8Unorm, SW, SH), o = shared_tex(d, MTLPixelFormatBGRA8Unorm, SW, SH), pk = shared_tex(d, MTLPixelFormatRG32Uint, SW / 3, SH / 3); const Side side = side_of(d, r, SW, SH, pk, pk);
      id<MTLBuffer> s = [d newBufferWithLength:SCRATCH options:MTLResourceStorageModePrivate]; id<MTLCommandQueue> q = [d newCommandQueue];
      FrameConst fc = {.render = {1120, 624}, .display = {SW, SH}, .lum = {0, 1}, .rect_max = {1, 1}}; double all[2] = {0}, best[STEPS + 1]; enum { N = 40 }; const int RUNS = (int)r->plan.runs;
      for (int i = 0; i <= STEPS; i++) best[i] = 1e9;
      for (int turn = 0; turn < 4; turn++) for (int i = 0; i <= RUNS; i++) {   // the last: the whole network, with AMD's barriers
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [e setBuffer:r->weights offset:0 atIndex:B_WEIGHTS]; [e setBuffer:s offset:0 atIndex:B_SCRATCH]; [e setBytes:&fc length:sizeof fc atIndex:B_FRAME]; [e setBuffer:r->sizes offset:0 atIndex:B_SIZES]; [e setBuffer:r->numbers offset:0 atIndex:B_NUMBERS];
        [e setTexture:c atIndex:1]; [e setTexture:c atIndex:2]; [e setTexture:side.flow[0] atIndex:3]; [e setTexture:side.flow[1] atIndex:4]; [e setTexture:side.thrown[0] atIndex:5]; [e setTexture:side.thrown[1] atIndex:6]; [e setTexture:r->none atIndex:7]; [e setSamplerState:r->linear atIndex:0];
        const int one = i < RUNS, n = one ? N : 4 * RUNS;
        for (int k = 0; k < n; k++) {
          const Run u = r->plan.run[one ? i : k % RUNS]; const uint32_t j = u.step; const U4 g = r->table.groups[j], l = r->table.local[j];
          [e setTexture:j == 151 ? side.flow[0] : o atIndex:9]; [e setTexture:j == 151 ? side.flow[1] : o atIndex:10];
          if (one || !u.beside) [e memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
          [e setBufferOffset:numbers_at(0, j) atIndex:B_NUMBERS]; [e setComputePipelineState:r->step[j]]; [e dispatchThreadgroups:MTLSizeMake(g.x, g.y, g.z) threadsPerThreadgroup:MTLSizeMake(l.x, l.y, l.z)];
        }
        [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; if (cb.error) { fprintf(stderr, "step %d: %s\n", i, cb.error.localizedDescription.UTF8String); return 1; }
        best[i] = fmin(best[i], (cb.GPUEndTime - cb.GPUStartTime) * 1e3 / (one ? N : 4));
      }
      for (int k = 0; k < RUNS; k++) { const uint32_t i = r->plan.run[k].step; const U4 g = r->table.groups[i], l = r->table.local[i]; all[0] += best[k]; printf("%3u %.4f ms  groups %u,%u,%u by %u,%u,%u%s\n", i, best[k], g.x, g.y, g.z, l.x, l.y, l.z, r->plan.run[k].beside ? "  beside the one before" : ""); }
      printf("sum of the steps %.2f ms, the whole network in one go %.2f ms\n", all[0], best[RUNS]); return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "whole")) return whole(argv + 2);
    if (argc != 3) { fprintf(stderr, "redstone_steps PLAIN FAST\n"); return 2; }
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); const uint32_t W = SW, H = SH, w = W / 3, h = H / 3;
    XnRedstone *r[2];
    for (int k = 0; k < 2; k++) { setenv("XNATIVE_REDSTONE_LIVE", argv[1 + k], 1); r[k] = CFBridgingRelease(xnRedstoneCreate((__bridge void *)d, W, H)); if (!r[k]) return 1; }
    id<MTLTexture> c[2], out[2], packed[2]; Side side[2];
    uint8_t *p = malloc(W * H * 4);
    for (int k = 0; k < 2; k++) {
      c[k] = shared_tex(d, MTLPixelFormatBGRA8Unorm, W, H); out[k] = shared_tex(d, MTLPixelFormatBGRA8Unorm, W, H); packed[k] = shared_tex(d, MTLPixelFormatRG32Uint, w, h);
      for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) { uint8_t *b = p + (y * W + x) * 4; b[0] = b[1] = b[2] = (uint8_t)lrintf(at((float)x - (float)k * 16.f, (float)y)); b[3] = 255; }
      [c[k] replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:p bytesPerRow:W * 4];
      uint32_t *q = (uint32_t *)p; const __fp16 mx = (__fp16)((k ? -.5f : .5f) * 16.f / (float)W); uint16_t bits; memcpy(&bits, &mx, 2);
      const float z = .01f; uint32_t near; memcpy(&near, &z, 4);
      for (uint32_t i = 0; i < w * h; i++) { q[2 * i] = bits; q[2 * i + 1] = near; }
      [packed[k] replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:p bytesPerRow:w * 8];
    }
    for (int k = 0; k < 2; k++) side[k] = side_of(d, r[k], W, H, packed[0], packed[1]);
    id<MTLBuffer> s[2]; for (int k = 0; k < 2; k++) s[k] = [d newBufferWithLength:SCRATCH options:MTLResourceStorageModeShared];
    FrameConst fc = {.render = {1120, 624}, .display = {W, H}, .lum = {0, 1}, .rect_max = {1, 1}};
    id<MTLCommandQueue> q = [d newCommandQueue]; int wrong = 0;
    for (int i = 0; i < STEPS; i++) {
      memcpy(s[1].contents, s[0].contents, SCRATCH);
      for (int k = 0; k < 2; k++) {
        if (!r[k]->step[i]) continue;   // left out by the plan; `whole` proves that nobody misses it
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setBuffer:r[k]->weights offset:0 atIndex:B_WEIGHTS]; [e setBuffer:s[k] offset:0 atIndex:B_SCRATCH]; [e setBytes:&fc length:sizeof fc atIndex:B_FRAME]; [e setBuffer:r[k]->sizes offset:0 atIndex:B_SIZES]; [e setBuffer:r[k]->numbers offset:numbers_at(0, (uint32_t)i) atIndex:B_NUMBERS];
        [e setTexture:c[0] atIndex:1]; [e setTexture:c[1] atIndex:2]; [e setTexture:side[k].thrown[0] atIndex:5]; [e setTexture:side[k].thrown[1] atIndex:6]; [e setTexture:r[k]->none atIndex:7]; [e setSamplerState:r[k]->linear atIndex:0];
        if (i >= 152) { [e setTexture:side[k].flow[0] atIndex:3]; [e setTexture:side[k].flow[1] atIndex:4]; }
        [e setTexture:i == 151 ? side[k].flow[0] : out[k] atIndex:9]; [e setTexture:i == 151 ? side[k].flow[1] : out[k] atIndex:10];
        const U4 g = r[k]->table.groups[i], l = r[k]->table.local[i];
        [e setComputePipelineState:r[k]->step[i]]; [e dispatchThreadgroups:MTLSizeMake(g.x, g.y, g.z) threadsPerThreadgroup:MTLSizeMake(l.x, l.y, l.z)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.error) { fprintf(stderr, "step %d: %s\n", i, cb.error.localizedDescription.UTF8String); return 1; }
      }
      if (!r[1]->step[i]) continue;
      const uint16_t *a = s[0].contents, *b = s[1].contents; size_t n = 0, first = 0; double far = 0; int nan = 0;
      for (size_t j = 0; j < SCRATCH / 2; j++) if (a[j] != b[j]) {
        const float x = half_of(a[j]), y = half_of(b[j]); if (!n) first = j * 2; n++;
        if (isfinite(x) && isfinite(y)) far = fmax(far, fabs(x - y) / (fabs(x) + .05)); else nan = 1;
      }
      if (n && getenv("SHOW")) {   // what kind of difference: how far on average, how much is nothing at all, a few numbers from the middle
        double d0 = 0, v0 = 0; size_t z0 = 0, z1 = 0, last = 0, seen = 0;
        for (size_t j = 0; j < SCRATCH / 2; j++) if (a[j] != b[j]) { const float x = half_of(a[j]), y = half_of(b[j]); d0 += fabs(x - y); v0 += fabs(x); z0 += !(a[j] & 0x7fff); z1 += !(b[j] & 0x7fff); last = j; }
        printf("  mean difference %.4f of mean %.4f, nothing there: plain %zu, new %zu, last at 0x%zx\n ", d0 / (double)n, v0 / (double)n, z0, z1, last * 2);
        for (size_t j = 0; j < SCRATCH / 2; j++) if (a[j] != b[j] && ++seen > n / 2) { for (size_t m = j & ~(size_t)15, o = m; o < m + 16; o++) printf(" %.3f/%.3f", half_of(a[o]), half_of(b[o])); break; }
        printf("\n");
      }
      if (n) printf("step %3d (%u,%u,%u by %u,%u,%u): %zu halves differ, first at 0x%zx, largest %.4f of the value%s\n", i, r[0]->table.groups[i].x, r[0]->table.groups[i].y, r[0]->table.groups[i].z, r[0]->table.local[i].x, r[0]->table.local[i].y, r[0]->table.local[i].z, n, first, far, nan ? ", some are no numbers" : "");
      wrong += n && (far > .1 || nan);
      if (i == 151 || i == 190) for (int o = 0; o < (i == 151 ? 2 : 1); o++) {
        const size_t row = i == 151 ? W / 8 * 4 : W * 4, rows = i == 151 ? H / 8 : H; uint8_t *v[2] = {malloc(row * rows), malloc(row * rows)}; double sum = 0;
        for (int k = 0; k < 2; k++) if (i == 151) read_flow(&side[k], W, H, o, v[k]); else [out[k] getBytes:v[k] bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, W, rows) mipmapLevel:0];
        for (size_t j = 0; j < row * rows; j++) sum += abs(v[0][j] - v[1][j]);
        printf("step %d: written picture %d differs by %.4f on average\n", i, o, sum / (double)(row * rows)); free(v[0]); free(v[1]);
      }
      fflush(stdout);
    }
    free(p); printf("steps with a real difference: %d\n", wrong);
  }
  return 0;
}
