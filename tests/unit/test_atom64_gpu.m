// 64-bit (RG32Uint) texture atomics on a real GPU, Apple9 and later. Refuses to open Metal without XN_GPU_LEASE_HELD=1. Compute: threads `atomic_max`
// one texel of a cleared RG32Uint texture with values whose low and high dwords are ordered the other way round ({lo=0xFFFFFFFF, hi=1} and {lo=0,
// hi=2}); .y = 2 and .x = 0 prove that the high dword decides and that R is the low one. atomic_min the same on a second texel. The kernel has the
// form the translator writes. For information, in a child process because the debug layer may abort: an RG32Float texture with ShaderAtomic usage,
// and an RG32Uint view of an RG32Float base without it. Fragment: three triangles over the whole target with shuffled values; every texel must end at
// {lo=7, hi=2}. Exit: 0 pass, 1 fail, 2 no lease, 3 setup, 77 no MTLGPUFamilyApple9.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

extern char **environ;

static const char *kSrc =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Op { uint x, y, lo, hi, is_min; };\n"
    "kernel void clear64(texture2d<ulong, access::read_write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  if (g.x < t.get_width() && g.y < t.get_height()) t.write(ulong4(0), g);\n"
    "}\n"
    "kernel void atom64(texture2d<ulong, access::read_write> t [[texture(0)]], constant Op *ops [[buffer(0)]],\n"
    "                   uint i [[thread_position_in_grid]]) {\n"
    "  const Op o = ops[i];\n"
    "  if (o.x < t.get_width() && o.y < t.get_height()) {\n"
    "    if (o.is_min) t.atomic_min(uint2(o.x, o.y), ulong4((ulong(o.hi) << 32) | ulong(o.lo)));\n"
    "    else t.atomic_max(uint2(o.x, o.y), ulong4((ulong(o.hi) << 32) | ulong(o.lo)));\n"
    "  }\n"
    "}\n"
    "struct VOut { float4 pos [[position]]; uint lo [[flat]] [[user(lo)]]; uint hi [[flat]] [[user(hi)]]; };\n"
    "vertex VOut tri_vs(uint vid [[vertex_id]], uint iid [[instance_id]], constant uint2 *v [[buffer(0)]]) {\n"
    "  const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};\n"
    "  VOut o; o.pos = float4(p[vid], 0, 1); o.lo = v[iid].x; o.hi = v[iid].y; return o;\n"
    "}\n"
    "fragment void tri_fs(VOut in [[stage_in]], texture2d<ulong, access::read_write> t [[texture(0)]]) {\n"
    "  const uint2 c = uint2(in.pos.xy);\n"
    "  if (c.x < t.get_width() && c.y < t.get_height())\n"
    "    t.atomic_max(c, ulong4((ulong(in.hi) << 32) | ulong(in.lo)));\n"
    "}\n";

typedef struct { uint32_t x, y, lo, hi, is_min; } Op;

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static id<MTLTexture> rg32(id<MTLDevice> dev, MTLPixelFormat f, MTLTextureUsage u) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:4 height:4 mipmapped:NO];
  d.storageMode = MTLStorageModePrivate;
  d.usage = u;
  return [dev newTextureWithDescriptor:d];
}
static id<MTLComputePipelineState> cps(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
  NSError *err = nil;
  id<MTLFunction> f = [lib newFunctionWithName:name];
  id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
  if (!p) fprintf(stderr, "pipeline %s: %s\n", name.UTF8String, err.localizedDescription.UTF8String ?: "no function");
  return p;
}
// Copy the 4x4 RG32 texture into a shared buffer (16 x uint2) and return it.
static id<MTLBuffer> readback(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> t) {
  id<MTLBuffer> b = [dev newBufferWithLength:4 * 4 * 8 options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
  [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 1)
             toBuffer:b destinationOffset:0 destinationBytesPerRow:4 * 8 destinationBytesPerImage:4 * 4 * 8];
  [bl endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  return cb.status == MTLCommandBufferStatusCompleted ? b : nil;
}
static int run_cb(id<MTLCommandBuffer> cb, const char *what) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) {
    fprintf(stderr, "%s: command buffer status %ld: %s\n", what, (long)cb.status, cb.error.localizedDescription.UTF8String ?: "");
    return 0;
  }
  return 1;
}

static void ugpu1(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
  id<MTLTexture> t = rg32(dev, MTLPixelFormatRG32Uint, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                                                           MTLTextureUsageShaderAtomic);
  id<MTLComputePipelineState> clr = cps(dev, lib, @"clear64"), at = cps(dev, lib, @"atom64");
  if (!t || !clr || !at) { CHECK(0, "U-GPU-1 setup"); return; }
  // Texel (1,1): max over {0xFFFFFFFF,1}, {0,2}, {5,1} from 0 -> {lo=0, hi=2}.
  // Texel (2,1): seeded to all-ones (max from 0), then min over {0xFFFFFFFF,1}, {0,2} -> {lo=0xFFFFFFFF, hi=1}.
  // Texel (3,3): max over {1,7} twice and {2,7} -> {lo=2, hi=7} (equal hi: lo breaks the tie).
  const Op seed = {2, 1, 0xFFFFFFFFu, 0xFFFFFFFFu, 0};
  const Op ops[] = {{1, 1, 0xFFFFFFFFu, 1u, 0}, {1, 1, 0u, 2u, 0}, {1, 1, 5u, 1u, 0},
                    {2, 1, 0xFFFFFFFFu, 1u, 1}, {2, 1, 0u, 2u, 1},
                    {3, 3, 1u, 7u, 0}, {3, 3, 2u, 7u, 0}, {3, 3, 1u, 7u, 0},
                    {9, 9, 1u, 1u, 0}};   // out of bounds: dropped by the guard
  const NSUInteger nops = sizeof ops / sizeof ops[0];
  id<MTLBuffer> ob = [dev newBufferWithBytes:ops length:sizeof ops options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:clr];
  [ce setTexture:t atIndex:0];
  [ce dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
  [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
  [ce setComputePipelineState:at];
  [ce setBytes:&seed length:sizeof seed atIndex:0];
  [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [ce memoryBarrierWithScope:MTLBarrierScopeTextures];
  [ce setBuffer:ob offset:0 atIndex:0];
  [ce dispatchThreads:MTLSizeMake(nops, 1, 1) threadsPerThreadgroup:MTLSizeMake(nops, 1, 1)];
  [ce endEncoding];
  if (!run_cb(cb, "U-GPU-1")) { CHECK(0, "U-GPU-1 dispatch"); return; }
  id<MTLBuffer> rb = readback(dev, q, t);
  if (!rb) { CHECK(0, "U-GPU-1 readback"); return; }
  const uint32_t *v = rb.contents;   // texel (x,y) at [(y*4+x)*2 + {0:.x=lo, 1:.y=hi}]
#define TX(x, y, c) v[((y) * 4 + (x)) * 2 + (c)]
  printf("U-GPU-1 (1,1)=.x %08x .y %08x  (2,1)=.x %08x .y %08x  (3,3)=.x %08x .y %08x\n",
         TX(1, 1, 0), TX(1, 1, 1), TX(2, 1, 0), TX(2, 1, 1), TX(3, 3, 0), TX(3, 3, 1));
  CHECK(TX(1, 1, 1) == 2u && TX(1, 1, 0) == 0u, "U-GPU-1 max: hi-major compare and R = lo (got .x=%08x .y=%08x, want 0 / 2)",
        TX(1, 1, 0), TX(1, 1, 1));
  CHECK(TX(2, 1, 1) == 1u && TX(2, 1, 0) == 0xFFFFFFFFu, "U-GPU-1 min (got .x=%08x .y=%08x, want ffffffff / 1)",
        TX(2, 1, 0), TX(2, 1, 1));
  CHECK(TX(3, 3, 1) == 7u && TX(3, 3, 0) == 2u, "U-GPU-1 tie on hi broken by lo (got .x=%08x .y=%08x, want 2 / 7)",
        TX(3, 3, 0), TX(3, 3, 1));
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 4; x++) {
      if ((x == 1 && y == 1) || (x == 2 && y == 1) || (x == 3 && y == 3)) continue;
      CHECK(TX(x, y, 0) == 0u && TX(x, y, 1) == 0u, "U-GPU-1 untouched texel (%u,%u)", x, y);
    }
#undef TX
}

// Child process: prints its observations; exit 0 = ran to the end.
static int ugpu2_child(void) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return 3;
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(kSrc) options:nil error:&err];
    if (!lib) return 3;
    id<MTLTexture> fa = rg32(dev, MTLPixelFormatRG32Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                                                              MTLTextureUsageShaderAtomic);
    printf("U-GPU-2a RG32Float + ShaderAtomic: %s\n", fa ? "created" : "refused (nil)");
    fflush(stdout);
    id<MTLTexture> base = rg32(dev, MTLPixelFormatRG32Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                                                                MTLTextureUsagePixelFormatView);
    id<MTLTexture> view = base ? [base newTextureViewWithPixelFormat:MTLPixelFormatRG32Uint] : nil;
    printf("U-GPU-2b RG32Uint view of non-atomic RG32Float: %s\n", view ? "created" : "refused (nil)");
    fflush(stdout);
    if (!view) return 0;
    id<MTLComputePipelineState> at = cps(dev, lib, @"atom64");
    id<MTLCommandQueue> q = [dev newCommandQueue];
    const Op o = {1, 1, 0u, 2u, 0};
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:at];
    [ce setTexture:view atIndex:0];
    [ce setBytes:&o length:sizeof o atIndex:0];
    [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    printf("U-GPU-2b atomic_max on it: command buffer status %ld %s\n", (long)cb.status,
           cb.error ? cb.error.localizedDescription.UTF8String : "");
    id<MTLBuffer> rb = cb.status == MTLCommandBufferStatusCompleted ? readback(dev, q, base) : nil;
    if (rb) {
      const uint32_t *v = rb.contents;
      printf("U-GPU-2b texel (1,1) bits .x %08x .y %08x (an applied max would read 0 / 2)\n", v[10], v[11]);
    }
    return 0;
  }
}
static void ugpu2(const char *self) {
  pid_t pid = 0;
  char *argv[] = {(char *)self, "--ugpu2-child", NULL};
  if (posix_spawn(&pid, self, NULL, NULL, argv, environ) != 0) { printf("U-GPU-2: spawn failed\n"); return; }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) {}
  if (WIFEXITED(st)) printf("U-GPU-2 child exited %d (recorded, not judged)\n", WEXITSTATUS(st));
  else printf("U-GPU-2 child killed by signal %d (validation abort; recorded, not judged)\n", WIFSIGNALED(st) ? WTERMSIG(st) : -1);
}

static void ugpu3(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib) {
  id<MTLTexture> t = rg32(dev, MTLPixelFormatRG32Uint, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                                                           MTLTextureUsageShaderAtomic);
  id<MTLComputePipelineState> clr = cps(dev, lib, @"clear64");
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = [lib newFunctionWithName:@"tri_vs"];
  rd.fragmentFunction = [lib newFunctionWithName:@"tri_fs"];
  rd.rasterSampleCount = 1;
  NSError *err = nil;
  id<MTLRenderPipelineState> rp = [dev newRenderPipelineStateWithDescriptor:rd error:&err];
  if (!t || !clr || !rp) { CHECK(0, "U-GPU-3 setup: %s", err.localizedDescription.UTF8String ?: ""); return; }
  // Drawn in this order: {lo=7,hi=2} first, then {0xFFFFFFFF,1}, then {0,2}: the result must not depend on it.
  const uint32_t vals[3][2] = {{7u, 2u}, {0xFFFFFFFFu, 1u}, {0u, 2u}};
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:clr];
  [ce setTexture:t atIndex:0];
  [ce dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
  [ce endEncoding];
  MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
  pd.renderTargetWidth = 4;
  pd.renderTargetHeight = 4;
  pd.defaultRasterSampleCount = 1;
  id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pd];
  [re setRenderPipelineState:rp];
  [re setVertexBytes:vals length:sizeof vals atIndex:0];
  [re setFragmentTexture:t atIndex:0];
  [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3];
  [re endEncoding];
  if (!run_cb(cb, "U-GPU-3")) { CHECK(0, "U-GPU-3 draw"); return; }
  id<MTLBuffer> rb = readback(dev, q, t);
  if (!rb) { CHECK(0, "U-GPU-3 readback"); return; }
  const uint32_t *v = rb.contents;
  unsigned bad = 0;
  for (unsigned i = 0; i < 16; i++) if (v[2 * i] != 7u || v[2 * i + 1] != 2u) bad++;
  printf("U-GPU-3 texel (0,0) .x %08x .y %08x, %u/16 texels wrong\n", v[0], v[1], bad);
  CHECK(bad == 0, "U-GPU-3 fragment atomic_max: %u/16 texels not {lo=7, hi=2}", bad);
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc > 1 && !strcmp(argv[1], "--ugpu2-child")) return ugpu2_child();
    const char *lease = getenv("XN_GPU_LEASE_HELD");
    if (!lease || strcmp(lease, "1")) {
      fprintf(stderr, "test_atom64_gpu: refusing to open Metal without the GPU lease (XN_GPU_LEASE_HELD=1)\n");
      return 2;
    }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return 3;
    if (![dev supportsFamily:MTLGPUFamilyApple9]) { fprintf(stderr, "test_atom64_gpu: needs MTLGPUFamilyApple9\n"); return 77; }
    NSError *err = nil;
    MTLCompileOptions *co = [MTLCompileOptions new];
    co.languageVersion = MTLLanguageVersion4_0;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(kSrc) options:co error:&err];
    if (!lib) { fprintf(stderr, "test_atom64_gpu: MSL: %s\n", err.localizedDescription.UTF8String ?: ""); return 3; }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    ugpu1(dev, q, lib);
    ugpu2(argv[0]);
    ugpu3(dev, q, lib);
    printf("test_atom64_gpu: %s (%d failures)\n", g_fail ? "FAIL" : "ok", g_fail);
    return g_fail ? 1 : 0;
  }
}
