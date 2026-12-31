// The pieces of direct writing (include/xn_tm_direct.h) on the GPU, with the shader and the layout the engine uses.
// sizes no GPU work: Metal's size of many shapes; how many have exactly one layout
// start the check at start: its time, and that it says no to two planted faults
// jobs whole textures in the guest's tilings, written by their real jobs; copied out and compared with texUntile, byte for byte
// stage a texture whose old contents were just sampled is written directly, then sampled in a vertex or fragment shader of a later render
// encoder, in the same command buffer or the next. How many old blocks are seen: without a barrier; with one that names compute
// only; with one that orders the stages but makes nothing visible; with the full one (XN_TMD_READERS, XN_TMD_VISIBLE).
// PROVEN only if the full one shows none anywhere, and no barrier or compute only shows some for both shaders. A place where
// they show none is named: nothing is proven there.
// An old block without a barrier can come from the caches or from the drawing being faster than the writing; the third one tells them apart.
// usage: test_direct_stage_gpu [--neg | --compile]. --compile: only compiles the shaders. --neg: "full" is no barrier at all; it has to be found (exit 1; anything else is exit 3).
// Otherwise 0: all right and PROVEN; 4: nothing wrong, but it proves nothing; 1: something is wrong; 2: stopped.
//
// Safety: everything sent is waited for before the CPU writes or frees anything and before the end; everything the GPU touches is in the
// one residency set; the shader's addresses are clamped to the place; shaders have no open loops; a GPU error or a command buffer over
// 250 ms ends the run.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem_limit.h"
#include "tex.h"
#include "xn_tm_direct.h"
#include "xn_tm_tex.h"

enum { BUF = 24 << 20, VA = 0x40000000, TRIES = 20, SIDES = 2 };
static id<MTLDevice> dev;
static id<MTL4CommandQueue> queue;
static id<MTL4CommandAllocator> alloc[2];
static id<MTL4CommandBuffer> cmd[2];
static id<MTL4ArgumentTable> table[3];
static id<MTLResidencySet> set;
static id<MTLSharedEvent> done;
static uint64_t sent;
static int neg, bad;
static id<MTLComputePipelineState> direct;
static id<MTLRenderPipelineState> draw[2];
#define CHECK(ok, ...) do { if (!(ok)) { bad++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static void drain(void) {
  [queue signalEvent:done value:++sent];
  for (int s = 10; ![done waitUntilSignaledValue:sent timeoutMS:10000]; s += 10) { printf("  the GPU has not answered for %d s, still waiting\n", s); fflush(stdout); }
}
static void __attribute__((noreturn)) stop(const char *why) { drain(); printf("STOPPED: %s\n", why); fflush(stdout); exit(memLimitRc(neg ? 3 : 2)); }
// Commits the first n command buffers, one after the other, and waits.
static void go(int n) {
  __block NSError *err = nil;
  __block double most = 0;
  dispatch_group_t g = dispatch_group_create();
  for (int i = 0; i < n; i++) {
    [cmd[i] endCommandBuffer];
    MTL4CommitOptions *o = [MTL4CommitOptions new];
    dispatch_group_enter(g);
    [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { @synchronized(dev) { if (f.error) err = f.error; most = MAX(most, (f.GPUEndTime - f.GPUStartTime) * 1e3); } dispatch_group_leave(g); }];
    const id<MTL4CommandBuffer> one[1] = {cmd[i]};
    [queue commit:one count:1 options:o];
  }
  drain();
  dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
  if (err) { printf("GPU error: %s\n", err.description.UTF8String); stop("nothing more is sent after a GPU error"); }
  if (most > 250) stop("a command buffer took much longer than any here should");
}
static void begin(int i) { memLimitCheck(); [alloc[i] reset]; [cmd[i] beginCommandBufferWithAllocator:alloc[i]]; }
static void list(id<MTLAllocation> a) { if (!a) stop("an allocation failed"); [set addAllocation:a]; }
static void list_now(void) { [set commit]; [set requestResidency]; }
static id<MTLBuffer> buffer(uint64_t n) { id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked]; list(b); return b; }

static MTLTextureDescriptor *describe(MTLPixelFormat f, uint32_t px, uint32_t w, uint32_t h, uint32_t mips, uint32_t slices) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = slices > 1 ? MTLTextureType2DArray : MTLTextureType2D; d.pixelFormat = f; d.width = w; d.height = h; d.mipmapLevelCount = mips; d.arrayLength = slices;
  d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.usage = MTLTextureUsageShaderRead | (px == 1 ? MTLTextureUsagePixelFormatView : 0);
  return d;
}
// A heap with one texture in it, not at its start, and the buffer over all of it.
typedef struct { __strong id<MTLHeap> heap; __strong id<MTLBuffer> alias; __strong id<MTLTexture> tex; uint64_t at; } Placed;
// one: the same heap again and again (a freed heap gives its memory back late, and a thousand of them are too many).
static Placed one;
static Placed place(MTLTextureDescriptor *d) {
  Placed p = {0};
  const MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:d];
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement; hd.storageMode = MTLStorageModePrivate; hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  p.at = sa.align * 3;
  if (one.heap) {
    if (p.at + sa.size > one.alias.length) stop("the texture does not fit into the heap");
    p.heap = one.heap; p.alias = one.alias; p.tex = [one.heap newTextureWithDescriptor:d offset:p.at];
    if (!p.tex) stop("Metal placed no texture");
    return p;
  }
  hd.size = (p.at + sa.size + 32767) / 16384 * 16384;
  p.heap = [dev newHeapWithDescriptor:hd];
  p.alias = [p.heap newBufferWithLength:hd.size options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
  p.tex = [p.heap newTextureWithDescriptor:d offset:p.at];
  if (!p.alias || !p.tex) stop("Metal placed no texture");
  list(p.heap); list_now();
  return p;
}
static void drop(Placed *p) { if (p->heap == one.heap) { p->tex = nil; return; } [set removeAllocation:p->heap]; [set commit]; p->tex = nil; p->alias = nil; p->heap = nil; }   // the GPU is idle
static void write_directly(id<MTL4ComputeCommandEncoder> e, id<MTL4ArgumentTable> t, id<MTLBuffer> par, uint64_t head_at, uint32_t n) {
  const XnTmDirectItem *it = (const XnTmDirectItem *)((uint8_t *)par.contents + head_at + 256);
  const uint32_t groups = it[n - 1].tg_end, row = MIN(groups, 4096u), head[4] = {n, row, groups, 0};
  memcpy((uint8_t *)par.contents + head_at, head, sizeof head);
  [t setAddress:par.gpuAddress + head_at atIndex:0]; [t setAddress:par.gpuAddress + head_at + 256 atIndex:1];
  [e setArgumentTable:t];
  [e setComputePipelineState:direct];
  [e dispatchThreadgroups:MTLSizeMake(row, (groups + row - 1) / row, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

// sizes
static void part_sizes(void) {
  printf("\n== sizes: Metal's size against the layouts of direct.rs, no GPU work\n");
  static const uint32_t side[] = {4, 8, 12, 16, 32, 48, 64, 100, 128, 192, 200, 256, 300, 320, 384, 400, 512, 600, 640, 700, 768, 800, 1000, 1024, 1080, 1152, 1280, 1500, 1536, 1920, 2048, 2560, 3072, 3840, 4096};
  static const struct { MTLPixelFormat f; uint32_t b, px; const char *name; } fm[] = {{MTLPixelFormatBC1_RGBA, 8, 4, "BC1"}, {MTLPixelFormatBC7_RGBAUnorm, 16, 4, "BC7"}, {MTLPixelFormatRGBA8Unorm, 4, 1, "RGBA8"}};
  enum { N = sizeof side / sizeof *side };
  char line[1536];
  CHECK(!xnTmDirectShapeLine(line, sizeof line), "shapes before any");
  for (int i = 0; i < 700; i++) xnTmDirectShapeCount(xnTmDirectShapeId(6, 131, 17, 16383, 300, 9, 3 + (uint32_t)i));
  for (int i = 0; i < 5; i++) xnTmDirectShapeCount(xnTmDirectShapeId(6, 131, 17, 16383, 300, 9, 3));
  CHECK(xnTmDirectShapeLine(line, sizeof line) && strstr(line, "shapes=512 no_seat=188 ") && strstr(line, ": 6/131/17/16383x300/9/3=6 "), "%s", line);
  for (int f = 0; f < 3; f++) for (int pow2 = 1; pow2 >= 0; pow2--) {
    uint32_t n = 0, ok = 0, two = 0, none = 0, large = 0, shown = 0;
    for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) for (int v = 0; v < 15; v++) {
      const uint32_t w = side[i], h = side[j], slices = (const uint32_t[]){1, 2, 6}[v / 5], all = (uint32_t)(32 - __builtin_clz(MAX(w, h))),
                     mips = (const uint32_t[]){all, 1, MAX(all, 3u) - 2, MIN(all, 2u), (all + 1) / 2}[v % 5];   // the game's chains often end at 4x4
      if (pow2 != (!(w & (w - 1)) && !(h & (h - 1)))) continue;
      const uint64_t size = [dev heapTextureSizeAndAlignWithDescriptor:describe(fm[f].f, fm[f].px, w, h, mips, slices)].size;
      XnTmDirectMap m;
      const uint32_t no = xnTmDirectMap(&(XnTmDirectShape){fm[f].b, fm[f].px, w, h, mips, slices, 1, 0, [dev heapTextureSizeAndAlignWithDescriptor:describe(fm[f].f, fm[f].px, w, h, mips, 1)].size}, size, &m);
      n++, ok += !no, two += no == XN_TMD_UNEVEN, none += no == XN_TMD_METAL_SIZE, large += no == XN_TMD_SIZE;
      if (no == XN_TMD_METAL_SIZE && shown++ < 6) printf("  no layout: %s %ux%u mips %u slices %u, Metal says %llx\n", fm[f].name, w, h, mips, slices, size);
    }
    printf("%-6s %s: %u shapes, %u taken, %u with two possible layouts, %u with none, %u over 2 GiB\n", fm[f].name, pow2 ? "powers of two" : "other sizes  ", n, ok, two, none, large);
  }
}

// jobs
static void part_jobs(id<MTLBuffer> guest, id<MTLBuffer> back, id<MTLBuffer> par) {
  printf("\n== jobs: textures in the guest's tilings, written by the engine's jobs, against texUntile\n");
  static const uint32_t formats[] = {71, 98, 77, 28, 10, 2}, size[][3] = {{512, 512, 1}, {768, 1024, 1}, {300, 200, 3}, {1024, 300, 1}, {64, 64, 5}, {1500, 700, 1}, {4, 300, 1}, {300, 12, 2}, {100, 700, 4}, {1920, 1080, 1}, {640, 400, 6}, {2048, 1024, 1}}, modes[] = {0, 5, 9, 25, 27};
  uint32_t ran = 0, refused = 0, wrong = 0, jobs_all = 0;
  uint64_t x = 0x9E3779B97F4A7C15ull, *r = guest.contents;
  for (uint64_t i = 0; i < BUF / 8; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; r[i] = x; }
  uint8_t *want = malloc(BUF);
  if (!want) stop("no memory");
  Placed big = place(describe(MTLPixelFormatRGBA32Uint, 1, 2048, 2048, 1, 1));
  big.tex = nil;
  one = big;
  for (int f = 0; f < 6; f++) for (int s = 0; s < 12; s++) for (int k = 0; k < 5; k++) for (int few = 0; few < 4; few++) { @autoreleasepool {
    char why[96] = "";
    TexFormat tf;
    TexLayout l;
    TexDesc d = {.format = formats[f], .dimension = 2, .width = size[s][0], .height = size[s][1], .depth = 1, .slices = size[s][2], .samples = 1, .mode = modes[k]};
    const uint32_t full = (uint32_t)(32 - __builtin_clz(MAX(d.width, d.height)));
    d.levels = (const uint32_t[]){full, MAX(full, 3u) - 2, 2, (full + 1) / 2}[few];
    if (texFormat(d.format, &tf, why) != TEX_OK || texLayout(&d, &l, why) != TEX_OK || l.bytes > BUF) continue;
    XnTmTex *t = xnTmTexMake(&d, why);
    if (!t) continue;
    MTLTextureDescriptor *md = describe((MTLPixelFormat)tf.metal, tf.block_w, d.width, d.height, d.levels, d.slices);
    XnTmDirectMap map;
    const uint32_t no = xnTmDirectMap(&(XnTmDirectShape){tf.bytes, tf.block_w, d.width, d.height, d.levels, d.slices, 1, 0, [dev heapTextureSizeAndAlignWithDescriptor:describe((MTLPixelFormat)tf.metal, tf.block_w, d.width, d.height, d.levels, 1)].size}, [dev heapTextureSizeAndAlignWithDescriptor:md].size, &map);
    if (no) { refused++; xnTmTexFree(t); continue; }
    Placed p = place(md);
    const XnTmRange all = {.id = 1, .handle = 7, .va = VA, .hi = l.bytes};
    const uint32_t n = xnTmTexJobs(t, &all, 0, NULL, 0);
    GpuConvertJob *jobs = malloc(n * sizeof *jobs);
    if (!jobs || n * sizeof(XnTmDirectItem) + 256 > par.length) stop("too many jobs");
    xnTmTexJobs(t, &all, 0, jobs, n);
    XnTmDirectItem *it = (XnTmDirectItem *)((uint8_t *)par.contents + 256);
    uint32_t end = 0;
    for (uint32_t i = 0; i < n; i++) {
      XnTmDirectItem one;
      const uint32_t w = xnTmDirectItem(&map, &jobs[i], p.at, p.alias.length, end, &one);
      if (w) stop("a job is refused");
      one.title = guest.gpuAddress + (jobs[i].va - VA); one.heap = p.alias.gpuAddress;
      it[i] = one; end = one.tg_end;
    }
    begin(0);
    id<MTL4ComputeCommandEncoder> e = [cmd[0] computeCommandEncoder];
    [e fillBuffer:p.alias range:NSMakeRange(0, p.alias.length) value:0xEE];
    [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageDispatch visibilityOptions:XN_TMD_VISIBLE];
    write_directly(e, table[0], par, 0, n);
    [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:XN_TMD_VISIBLE];
    uint64_t at = 0;
    for (uint32_t sl = 0; sl < d.slices; sl++) for (uint32_t m = 0; m < d.levels; m++) {
      const XnTmDirectLevel *v = &map.level[m];
      const uint64_t row = (uint64_t)v->w * tf.bytes;
      if (at + row * v->h > BUF) stop("the texture does not fit");
      [e copyFromTexture:p.tex sourceSlice:sl sourceLevel:m sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(MAX(d.width >> m, 1u), MAX(d.height >> m, 1u), 1)
                toBuffer:back destinationOffset:at destinationBytesPerRow:row destinationBytesPerImage:row * v->h];
      if (texUntile(&d, &l, 0, sl * d.levels + m, guest.contents, want + at, row) != TEX_OK) stop("texUntile");
      at = (at + row * v->h + 255) & ~255ull;
    }
    [e endEncoding];
    go(1);
    at = 0;
    int same = 1;
    for (uint32_t sl = 0; sl < d.slices; sl++) for (uint32_t m = 0; m < d.levels; m++) {
      const uint64_t bytes = (uint64_t)map.level[m].w * map.level[m].h * tf.bytes;
      if (same && memcmp(want + at, (uint8_t *)back.contents + at, bytes)) { same = 0; CHECK(0, "format %u mode %u %ux%u: slice %u level %u differs", d.format, d.mode, d.width, d.height, sl, m); }
      at = (at + bytes + 255) & ~255ull;
    }
    ran++, wrong += !same, jobs_all += n;
    drop(&p); free(jobs); xnTmTexFree(t);
  } }
  free(want);
  one = (Placed){0};
  drop(&big);
  printf("%u textures, %u jobs, %u wrong; %u shapes refused\n", ran, jobs_all, wrong, refused);
  CHECK(ran >= 60, "only %u textures", ran);
}

// stage
static NSString *const kDraw = @
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct Look { uint w, h, pad0, pad1; const device ushort4 *now; const device ushort4 *old; device uint *out; };\n"
"static void look(constant Look &k, texture2d<float> t, uint x, uint y) {\n"
"  if (x >= k.w || y >= k.h) return;\n"
"  constexpr sampler s(filter::nearest, coord::normalized);\n"
"  const float3 c = t.sample(s, (float2(x, y) + 0.4f) / float2(k.w, k.h), level(0)).rgb;\n"
"  const uint got = (uint(round(c.r * 31.0f)) << 11) | (uint(round(c.g * 63.0f)) << 5) | uint(round(c.b * 31.0f)), i = y * k.w + x;\n"
"  k.out[i] = got == uint(k.now[i].x) ? 1u : got == uint(k.old[i].x) ? 2u : 3u;\n"
"}\n"
"vertex void look_v(constant Look &k [[buffer(0)]], texture2d<float> t [[texture(0)]], uint i [[vertex_id]]) { look(k, t, i % k.w, i / k.w); }\n"
"struct Out { float4 at [[position]]; };\n"
"vertex Out cover(uint i [[vertex_id]]) { return {float4(i == 1u ? 3.0f : -1.0f, i == 2u ? 3.0f : -1.0f, 0.0f, 1.0f)}; }\n"
"fragment float4 look_f(Out in [[stage_in]], constant Look &k [[buffer(0)]], texture2d<float> t [[texture(0)]]) { look(k, t, uint(in.at.x), uint(in.at.y)); return float4(0.0f); }\n";
typedef struct { uint32_t w, h, pad[2]; uint64_t now, old, out; } Look;
enum { NONE, COMPUTE, ORDER, WHOLE, KINDS };
static const char *const kind_name[KINDS] = {"none", "compute only", "order only", "full"};
static const char *const stage_name[2] = {"vertex", "fragment"}, *const where_name[2] = {"same command buffer", "next command buffer"};

static void drawing(int cb, id<MTL4ArgumentTable> t, int frag, id<MTLTexture> tex, id<MTLTexture> target, uint64_t look_at, uint32_t n, int wait_first) {
  MTL4RenderPassDescriptor *rp = [MTL4RenderPassDescriptor new];
  rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> e = [cmd[cb] renderCommandEncoderWithDescriptor:rp];
  if (wait_first) [e barrierAfterQueueStages:MTLStageDispatch | MTLStageBlit | MTLStageVertex | MTLStageFragment beforeStages:MTLStageVertex | MTLStageFragment visibilityOptions:XN_TMD_VISIBLE];
  [t setAddress:look_at atIndex:0]; [t setTexture:tex.gpuResourceID atIndex:0];
  [e setArgumentTable:t atStages:MTLRenderStageVertex | MTLRenderStageFragment];
  [e setRenderPipelineState:draw[frag]];
  if (frag) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  else [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:n];
  [e endEncoding];
}
static int part_stage(id<MTLBuffer> src, id<MTLBuffer> out, id<MTLBuffer> par) {
  printf("\n== stage: BC1, old blocks seen by a draw after a direct write, sum of %d tries%s\n", TRIES, neg ? "; NEG: full is none" : "");
  static const uint32_t sides[SIDES] = {2048, 4096};
  uint64_t old_all[2][2][KINDS] = {0};
  int wrong = 0;
  for (int z = 0; z < SIDES; z++) { @autoreleasepool {
    const uint32_t side = sides[z], w = side / 4, n = w * w;
    MTLTextureDescriptor *d = describe(MTLPixelFormatBC1_RGBA, 4, side, side, 1, 1);
    XnTmDirectMap map;
    if (xnTmDirectMap(&(XnTmDirectShape){8, 4, side, side, 1, 1, 1, 0, 0}, [dev heapTextureSizeAndAlignWithDescriptor:d].size, &map)) stop("no layout for the texture");
    Placed p = place(d);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:w mipmapped:NO];
    td.storageMode = MTLStorageModePrivate; td.usage = MTLTextureUsageRenderTarget; td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    id<MTLTexture> target[2] = {[dev newTextureWithDescriptor:td], [dev newTextureWithDescriptor:td]};
    list(target[0]); list(target[1]); list_now();
    // Two contents that differ in every block. Each block has one colour.
    const uint64_t bytes = (uint64_t)n * 8, seen_at[2] = {0, (uint64_t)n * 4};
    if (2 * bytes > src.length || (uint64_t)n * 8 > out.length) stop("buffers too small");
    uint16_t *c = src.contents;
    for (uint32_t i = 0; i < n; i++) {
      const uint16_t v = (uint16_t)((i * 2654435761u) >> 16);
      uint16_t *a = c + (uint64_t)i * 4, *b = a + (uint64_t)n * 4;
      a[0] = a[1] = v; b[0] = b[1] = (uint16_t)~v; a[2] = a[3] = b[2] = b[3] = 0;
    }
    // One job for each contents: a linear guest texture. Blocks of 256 bytes are 32 BC1 blocks in a row.
    for (uint32_t g = 0; g < 2; g++) {
      const GpuConvertJob j = {.kernel = 3, .va = VA, .bytes = bytes, .param = {255u | 8u << 8 | 5u << 13, w / 32, 0, 0, 0, 1 | 16, 0, w | w << 16}};
      XnTmDirectItem it;
      if (xnTmDirectItem(&map, &j, p.at, p.alias.length, 0, &it)) stop("the job is refused");
      it.title = src.gpuAddress + g * bytes; it.heap = p.alias.gpuAddress;
      memcpy((uint8_t *)par.contents + g * 1024 + 256, &it, sizeof it);
    }
    Look *k = (Look *)((uint8_t *)par.contents + 4096);     // [which contents is the present one][before, after]
    for (uint32_t g = 0; g < 2; g++) for (int a = 0; a < 2; a++)
      k[g * 2 + (uint32_t)a] = (Look){w, w, {0, 0}, src.gpuAddress + (a ? 1 - g : g) * bytes, src.gpuAddress + (a ? g : 1 - g) * bytes, out.gpuAddress + seen_at[a]};
    uint32_t is = 0;
    begin(0);
    id<MTL4ComputeCommandEncoder> e = [cmd[0] computeCommandEncoder];
    write_directly(e, table[1], par, 0, 1);
    [e barrierAfterStages:MTLStageDispatch beforeQueueStages:XN_TMD_READERS visibilityOptions:XN_TMD_VISIBLE];
    [e endEncoding];
    go(1);
    for (int frag = 0; frag < 2; frag++) for (int next = 0; next < 2; next++) {
      printf("%u %-8s %s:", side, stage_name[frag], where_name[next]);
      for (int kind = 0; kind < KINDS; kind++) {
        uint64_t old = 0, other = 0, before = 0;
        int tries = 0;
        for (int t = 0; t < TRIES; t++) { @autoreleasepool {
          memset(out.contents, 0, (size_t)n * 8);
          const uint64_t looks = par.gpuAddress + 4096 + is * 2 * sizeof(Look);
          const int real = neg && kind == WHOLE ? NONE : kind;
          begin(0);
          drawing(0, table[0], frag, p.tex, target[0], looks, n, 1);                          // the old contents are sampled
          e = [cmd[0] computeCommandEncoder];
          [e barrierAfterQueueStages:MTLStageVertex | MTLStageFragment beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];   // the write waits for that
          write_directly(e, table[1], par, (1 - is) * 1024, 1);
          if (real == COMPUTE) [e barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageDispatch visibilityOptions:XN_TMD_VISIBLE];
          if (real == ORDER) [e barrierAfterStages:MTLStageDispatch beforeQueueStages:XN_TMD_READERS visibilityOptions:MTL4VisibilityOptionNone];
          if (real == WHOLE) [e barrierAfterStages:MTLStageDispatch beforeQueueStages:XN_TMD_READERS visibilityOptions:XN_TMD_VISIBLE];
          [e endEncoding];
          if (next) begin(1);
          drawing(next, table[2], frag, p.tex, target[1], looks + sizeof(Look), n, 0);
          go(1 + next);
          is = 1 - is;
          const uint32_t *a = out.contents, *b = a + n;
          uint64_t o = 0;
          for (uint32_t i = 0; i < n; i++) before += a[i] != 1, o += b[i] == 2, other += b[i] != 1 && b[i] != 2;
          old += o, tries += o > 0;
        } }
        printf("  %s %llu (%d tries)%s", kind_name[kind], old, tries, other ? " AND NEITHER OLD NOR NEW" : "");
        old_all[frag][next][kind] += old;
        CHECK(!before, "%llu blocks were not the old contents before the write", before);
        if (kind == WHOLE && (old || other)) wrong++;
      }
      printf("\n");
    }
    [set removeAllocation:target[0]]; [set removeAllocation:target[1]];
    drop(&p);
  } }
  int shown = 0, stages = 0;
  for (int f = 0; f < 2; f++) for (int x = 0; x < 2; x++) {
    const int s = old_all[f][x][NONE] || old_all[f][x][COMPUTE];
    shown += s;
    if (s) stages |= 1 << f;
    if (!s) printf("%s, %s: nothing old was seen without the full barrier either, so this PROVES NOTHING\n", stage_name[f], where_name[x]);
  }
  const int both = stages == 3;
  printf("VERDICT barrier: %s\n", wrong ? "FAIL, old or foreign blocks behind the full barrier" : shown == 4 ? "PROVEN" : both ? "PROVEN for both shaders, but not for the lines above" : "PROVES NOTHING");
  return wrong ? 1 : both ? 0 : 4;
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  neg = argc > 1 && !strcmp(argv[1], "--neg");
  const int compile = argc > 1 && !strcmp(argv[1], "--compile");
  if (argc > 2 || (argc == 2 && !neg && !compile)) { printf("usage: test_direct_stage_gpu [--neg | --compile]\n"); return 2; }
  setvbuf(stdout, NULL, _IOLBF, 0);
  const int broken = neg ? 3 : 2;
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { printf("no Metal 4\n"); return broken; }
  NSError *err = nil;
  MTLCompileOptions *o = [MTLCompileOptions new];
  o.mathMode = MTLMathModeSafe;            // as the engine
  const double c0 = now_ms();
  id<MTLLibrary> a = [dev newLibraryWithSource:[NSString stringWithFormat:@"%s%s", texKernelSource(), xnTmDirectSource()] options:o error:&err];
  direct = a ? [dev newComputePipelineStateWithFunction:[a newFunctionWithName:@"tm_direct"] error:&err] : nil;
  const double c1 = now_ms();
  id<MTLLibrary> b = direct ? [dev newLibraryWithSource:kDraw options:o error:&err] : nil;
  for (int f = 0; f < 2 && b; f++) {
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [b newFunctionWithName:f ? @"cover" : @"look_v"];
    rd.fragmentFunction = f ? [b newFunctionWithName:@"look_f"] : nil;
    rd.rasterizationEnabled = f;
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    draw[f] = [dev newRenderPipelineStateWithDescriptor:rd error:&err];
  }
  if (!direct || !draw[0] || !draw[1]) { printf("shaders: %s\n", err.description.UTF8String); return broken; }
  printf("%s, %s; tm_direct compiled in %.1f ms\n", dev.name.UTF8String, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String, c1 - c0);
  if (compile) { printf("compiled; no queue was made\n"); return 0; }
  memLimitStart(dev, 768);
  const double t0 = now_ms();
  queue = [dev newMTL4CommandQueue]; done = [dev newSharedEvent];
  set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 2; ad.maxTextureBindCount = 1;
  for (int i = 0; i < 3; i++) table[i] = [dev newArgumentTableWithDescriptor:ad error:&err];
  for (int i = 0; i < 2; i++) alloc[i] = [dev newCommandAllocator], cmd[i] = [dev newCommandBuffer];
  if (!queue || !done || !set || !table[2] || !alloc[1] || !cmd[1]) { printf("no queue\n"); return broken; }
  [queue addResidencySet:set];
  id<MTLBuffer> src = buffer(BUF), back = buffer(BUF), par = buffer(4 << 20);
  list_now();
  if (!neg) {
    part_sizes();
    printf("\n== start: the check at start\n");
    for (int i = 0; i < 3; i++) { const double s = now_ms(); const int ok = xnTmDirectCheck((__bridge void *)dev, 0); printf("%s, %.2f ms\n", ok ? "as expected" : "DIFFERS", now_ms() - s); CHECK(ok, "the check says no"); }
    for (int f = 1; f < 3; f++) { const int ok = xnTmDirectCheck((__bridge void *)dev, f); printf("planted fault %d: %s\n", f, ok ? "MISSED" : "found"); CHECK(!ok, "a planted fault was missed"); }
    char line[512];
    xnTmDirectLine(line, sizeof line);
    printf("%s\n", line);
    part_jobs(src, back, par);
  }
  const int rc = part_stage(src, back, par);
  drain();
  memLimitReport();
  if (neg) { printf("NEG: %s\n", rc == 1 && !bad ? "found" : "NOT found"); return rc == 1 && !bad ? 1 : 3; }
  printf("%s, %.1f s\n", bad || rc == 1 ? "FAILED" : rc ? "NOTHING WRONG, BUT NOT PROVEN" : "ALL RIGHT", (now_ms() - t0) / 1e3);
  return bad ? 1 : rc;
} }
int main(int argc, char **argv) { return argc > 1 && !strcmp(argv[1], "--compile") ? test_main(argc, argv) : memLimitRc(test_main(argc, argv)); }
