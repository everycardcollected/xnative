// Runs the same safe-math MSL as --frame-gen. Use a GPU lease.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <assert.h>
#include <math.h>
#include "exec_fg.inc"

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
// fg_guard constants (exec_fg.inc FgGuardArgs). flags 0: only NaN repair; bit 1: 3x3 clamp; bit 3: motion-compensated keep. Bits 0 and 2 do nothing.
static struct { float mv_to_out[2]; uint32_t flags, pad; } guard_args = {{1, 1}, 0, 0};

static id<MTLTexture> texture(MTLPixelFormat format, unsigned w, unsigned h, void *data, unsigned stride) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [device newTextureWithDescriptor:td];
  assert(tex);
  if (data) [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:data bytesPerRow:w * stride];
  return tex;
}

// Exercise the same private depth/stencil input as the Series X scene.
static id<MTLTexture> scene_depth(unsigned w, unsigned h) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                               width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  td.storageMode = MTLStorageModePrivate;
  id<MTLTexture> tex = [device newTextureWithDescriptor:td];
  assert(tex);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.depthAttachment.texture = tex;
  rp.depthAttachment.loadAction = MTLLoadActionClear;
  rp.depthAttachment.storeAction = MTLStoreActionStore;
  rp.depthAttachment.clearDepth = 0.375;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  assert(cb.status == MTLCommandBufferStatusCompleted);
  return tex;
}

static double run(NSString *name, NSArray<id<MTLTexture>> *images, uint32_t reversed, unsigned repeats) {
  NSError *error = nil;
  id<MTLComputePipelineState> pipe = [device newComputePipelineStateWithFunction:[library newFunctionWithName:name]
                                                                         error:&error];
  if (!pipe) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
  assert(pipe);
  NSUInteger w = images[3].width, h = images[3].height;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
  [enc setComputePipelineState:pipe];
  for (unsigned i = 0; i < 4; ++i) [enc setTexture:images[i] atIndex:i];
  BOOL guides = [name hasPrefix:@"fg_guides"];
  if (guides) [enc setBytes:&reversed length:4 atIndex:0];
  if ([name isEqualToString:@"fg_guard"]) {  // texture(4) = motion (any float texture when nothing reads it)
    [enc setTexture:images.count > 4 ? images[4] : images[0] atIndex:4];
    [enc setBytes:&guard_args length:sizeof guard_args atIndex:0];
  }
  for (unsigned i = 0; i < repeats; ++i) {
    if (guides)
      [enc dispatchThreadgroups:MTLSizeMake((w + 15) / 16, (h + 15) / 16, 1)
          threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    else
      [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    if (i + 1 < repeats) [enc memoryBarrierWithScope:MTLBarrierScopeTextures];
  }
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.error) fprintf(stderr, "%s\n", cb.error.description.UTF8String);
  assert(cb.status == MTLCommandBufferStatusCompleted);
  return 1000 * (cb.GPUEndTime - cb.GPUStartTime) / repeats;
}

static void guides(uint32_t reversed) {
  // Invalid texels on both sides of the group borders, a partial last group, and the nearest depth of all in an *invalid* texel.
  enum { W = 19, H = 18, N = W * H, A = 15 * W + 15, B = 16 * W + 16 };
  float z[N], depth[N];
  _Float16 v[N][2] = {0}, out[N][2];
  for (int i = 0; i < N; i++) z[i] = 0.5f;
  z[A] = reversed ? 1 : 0;
  z[B] = reversed ? .95f : .05f;
  v[B][0] = 23; v[B][1] = -8;
  v[A][0] = -10000; v[A + 1][1] = NAN; v[A + W][0] = 1088; v[A - 1][1] = -INFINITY;
  v[B + 1][0] = 512; v[B + 1][1] = -512;
  z[0] = NAN; z[1] = -1; z[2] = 2;
  for (int y = 0; y < 3; ++y)
    for (int x = 0; x < 3; ++x) v[y * W + x][0] = NAN;
  NSArray<id<MTLTexture>> *args = @[
    texture(MTLPixelFormatR32Float, W, H, z, 4), texture(MTLPixelFormatRG16Float, W, H, v, 4),
    texture(MTLPixelFormatR32Float, W, H, NULL, 4), texture(MTLPixelFormatRG16Float, W, H, NULL, 4)];
  run(@"fg_guides_float", args, reversed, 1);
  [args[2] getBytes:depth bytesPerRow:4*W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  [args[3] getBytes:out bytesPerRow:4*W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  for (int i = 0; i < N; i++) {
    assert(isfinite(depth[i]) && depth[i] >= 0 && depth[i] <= 1);
    assert(isfinite(out[i][0]) && isfinite(out[i][1]));
    if (i == A || i == A + 1 || i == A + W || i == A - 1)
      assert(out[i][0] == 23 && out[i][1] == -8);
    else if (isfinite(v[i][0])) assert(!memcmp(v[i], out[i], 4));
  }
  assert(depth[0] == (reversed ? 0 : 1) && depth[1] == 0 && depth[2] == 1);
  assert(out[0][0] == 0 && out[0][1] == 0);

  run(@"fg_guides_depth", @[scene_depth(W, H), args[1], args[2], args[3]], reversed, 1);
  [args[2] getBytes:depth bytesPerRow:4*W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  for (int i = 0; i < N; i++) assert(depth[i] == .375f);
}

static void guard(void) {
  float prev[5][4] = {0}, curr[5][4] = {0}, gen[5][4] = {0}, out[5][4];
  curr[0][0] = 0.01f; gen[0][0] = 1;
  prev[1][1] = curr[1][1] = 1;
  curr[2][0] = 1; gen[2][0] = .37f; gen[2][2] = .82f;
  curr[3][0] = .7f; gen[3][1] = NAN;
  gen[4][2] = INFINITY;
  NSArray<id<MTLTexture>> *args = @[
    texture(MTLPixelFormatRGBA32Float, 5, 1, prev, 16), texture(MTLPixelFormatRGBA32Float, 5, 1, curr, 16),
    texture(MTLPixelFormatRGBA32Float, 5, 1, gen, 16), texture(MTLPixelFormatRGBA32Float, 5, 1, NULL, 16)];
  run(@"fg_guard", args, 0, 1);
  [args[3] getBytes:out bytesPerRow:sizeof out fromRegion:MTLRegionMake2D(0, 0, 5, 1) mipmapLevel:0];
  // Flags 0 is the interpolator's output unchanged, except for non-finite values.
  assert(out[0][0] == 1 && out[1][1] == 0);
  assert(!memcmp(out[2], gen[2], 3 * sizeof(float)));
  assert(out[3][0] == .7f && out[3][1] == 0 && out[4][2] == 0);
}

// The 3x3 clamp: over a moving background (agree = 0) a colour that neither real frame has nearby is clamped to the neighbourhood (+0.04); with flags
// 0 it passes unchanged.
static void guard_neighbourhood(void) {
  float prev[3][4] = {{.2f}, {.2f}, {.2f}}, curr[3][4] = {{.6f}, {.6f}, {.6f}}, gen[3][4] = {{1}, {0}, {.4f}}, out[3][4];
  NSArray<id<MTLTexture>> *args = @[
    texture(MTLPixelFormatRGBA32Float, 3, 1, prev, 16), texture(MTLPixelFormatRGBA32Float, 3, 1, curr, 16),
    texture(MTLPixelFormatRGBA32Float, 3, 1, gen, 16), texture(MTLPixelFormatRGBA32Float, 3, 1, NULL, 16)];
  guard_args.flags = 0;
  run(@"fg_guard", args, 0, 1);
  [args[3] getBytes:out bytesPerRow:sizeof out fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
  assert(out[0][0] == 1 && out[1][0] == 0 && out[2][0] == .4f);
  guard_args.flags = 2;
  run(@"fg_guard", args, 0, 1);
  [args[3] getBytes:out bytesPerRow:sizeof out fromRegion:MTLRegionMake2D(0, 0, 3, 1) mipmapLevel:0];
  assert(fabsf(out[0][0] - .64f) < 1e-6f && fabsf(out[1][0] - .16f) < 1e-6f && out[2][0] == .4f);
  guard_args.flags = 0;
}

// Content moving down 4 px per real frame (mv = prev - cur = (0, -4)) toward the bottom edge of an 8-row frame: with every combination of the unused
// bits the generated value stays, so nothing of a real frame is spliced in.
static void guard_exit_retired(void) {
  enum { W = 2, H = 8 };
  float prev[H][W][4] = {{{0}}}, curr[H][W][4] = {{{0}}}, gen[H][W][4] = {{{0}}}, out[H][W][4];
  _Float16 mv[H][W][2] = {{{0}}};
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) {
      prev[y][x][0] = .5f + y / 100.0f;
      curr[y][x][0] = .6f;
      gen[y][x][0] = .55f;
      mv[y][x][1] = -4;
    }
  NSArray<id<MTLTexture>> *args = @[
    texture(MTLPixelFormatRGBA32Float, W, H, prev, 16), texture(MTLPixelFormatRGBA32Float, W, H, curr, 16),
    texture(MTLPixelFormatRGBA32Float, W, H, gen, 16), texture(MTLPixelFormatRGBA32Float, W, H, NULL, 16),
    texture(MTLPixelFormatRG16Float, W, H, mv, 4)];
  const uint32_t flags[] = {1, 5, 7, 15};
  for (int i = 0; i < 4; ++i) {
    guard_args.flags = flags[i];
    run(@"fg_guard", args, 0, 1);
    [args[3] getBytes:out bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    for (int y = 0; y < H; ++y) assert(out[y][0][0] == .55f && out[y][1][0] == .55f);
  }
  guard_args.flags = 0;
}

static void bench(void) {
  const unsigned w = 1120, h = 624;
  _Float16 *mv = calloc(w * h * 2, sizeof *mv);
  for (unsigned i = 0; i < w * h; i += 16) mv[2*i] = -10000;
  NSArray *guides = @[scene_depth(w, h), texture(MTLPixelFormatRG16Float, w, h, mv, 4),
                      texture(MTLPixelFormatR32Float, w, h, NULL, 4), texture(MTLPixelFormatRG16Float, w, h, NULL, 4)];
  free(mv);
  NSMutableArray *guard = [NSMutableArray new];
  for (int i = 0; i < 4; i++) [guard addObject:texture(MTLPixelFormatBGRA8Unorm, 1920, 1080, NULL, 4)];
  for (int i = 0; i < 8; i++)
    printf("batch=%d depth_guides_ms=%.5f guard_ms=%.5f\n", i, run(@"fg_guides_depth", guides, 1, 32),
           run(@"fg_guard", guard, 0, 32));
}

int main(int argc, char **argv) {
  @autoreleasepool {
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.mathMode = MTLMathModeSafe;
    NSError *err = nil;
    library = [device newLibraryWithSource:@(exec_fg_kernels) options:options error:&err];
    if (!library) fprintf(stderr, "%s\n", err.localizedDescription.UTF8String);
    assert(library);
    guides(0); guides(1); guard(); guard_neighbourhood(); guard_exit_retired();
    printf("%s: guide repair and color guard passed\n", device.name.UTF8String);
    if (argc == 2 && !strcmp(argv[1], "--bench")) bench();
  }
  return 0;
}
