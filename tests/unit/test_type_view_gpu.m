// A shader that declares another texture type than its row gets a view with exactly the levels, slices, format and
// channels of the row (msc_typeview_id), also after the row's levels have changed. Real Mem + Exec; the GPU only fills the levels. What
// is compared are the two Metal views, not pixels. Written images: a shader writes through the view, and the image itself must hold it. Planted faults: tests/places/type_view_mutants.py. Needs the GPU lock.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "exec_dev.h"

enum { PAGES = 8, SIDE = 1024, LEVELS = 11, FIRST = 1, ROWS = 5 };   // the storage starts at level first, which nothing fills at first
static Mem *M;
static Exec *E;
static uint64_t io;
static _Atomic uint32_t faults;
static int bad;
static void on_fault(void *c, const char *name, const char *detail) {
  (void)c;
  fprintf(stderr, "[exec-fault] %s: %s\n", name ? name : "?", detail ? detail : "");
  atomic_fetch_add(&faults, 1u);
}
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(E, ns) || execIsDead(E); }
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
#define SAY(...) do { fprintf(stderr, "FAIL " __VA_ARGS__); fputc('\n', stderr); bad++; } while (0)

static void submit(ExecStream *s) {
  memLimitCheck();
  if (!execSubmit(E, 0, s)) DIE("a stream was refused");
  execDrain(E);
  if (atomic_load(&faults)) DIE("the executor reported a fault");
}
static void fill(ExecHandle h, uint32_t level, uint32_t slices) {
  const uint32_t w = MAX((uint32_t)SIDE >> level, 1u), blocks = (w + 3) / 4, row = MAX(blocks * 16u, 256u);
  if ((uint64_t)row * blocks > (uint64_t)PAGES * MEM_PAGE) DIE("level %u is too large", level);
  for (uint32_t s = 0; s < slices; s++) {
    const ExecCopy c = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = h, .to_level = (uint16_t)level, .to_slice = (uint16_t)s, .from_va = io,
                        .bytes = (uint64_t)row * blocks, .row_bytes = row, .size = {w, w, 1}};
    const ExecOp op = {EXEC_OP_COPY, 0};
    submit(&(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .ncopies = 1, .copies = &c});
  }
}
typedef struct { const char *what; uint32_t want, base, levels, slice; } Row;   // want: the type the shader declares. base, levels: what the row's texture or view has
static const Row rows[ROWS] = {
  {"2D as 2D array", MTLTextureType2DArray, 0, LEVELS, 0},
  {"2D as 2D array, own channels", MTLTextureType2DArray, 0, LEVELS, 0},
  {"view of levels 2 to 6", MTLTextureType2DArray, 2, 5, 0},
  {"slice 1 of an array, 2D", MTLTextureType2DArray, 0, LEVELS, 1},
  {"slice 1 of an array, 2D array", MTLTextureType2D, 0, LEVELS, 1},
};
// The rows show the texture's levels from `from` on.
static void look(uint32_t from, const char *when) {
  for (uint32_t i = 0; i < ROWS; i++) {
    const Row *r = &rows[i];
    void *b = NULL, *v = NULL;
    if (!execTestTypeView(E, i + 1, r->want, &b, &v)) { SAY("%s, %s: no view", when, r->what); continue; }
    id<MTLTexture> row = (__bridge id<MTLTexture>)b, got = (__bridge id<MTLTexture>)v;
    const uint32_t first = MAX(from, r->base), n = r->base + r->levels - first;
    if (row.width != (NSUInteger)(SIDE >> first) || row.mipmapLevelCount != n) {
      SAY("%s, %s: the row itself has %lu levels from width %lu, wanted %u from %u: the case was not set up", when, r->what, (unsigned long)row.mipmapLevelCount, (unsigned long)row.width, n, (uint32_t)SIDE >> first);
      continue;
    }
    if (got.textureType != (MTLTextureType)r->want || got.arrayLength != 1) SAY("%s, %s: type %lu with %lu slices", when, r->what, (unsigned long)got.textureType, (unsigned long)got.arrayLength);
    if (got.width != row.width || got.height != row.height || got.mipmapLevelCount != row.mipmapLevelCount)
      SAY("%s, %s: the view has %lu levels from width %lu, the row %lu from %lu", when, r->what, (unsigned long)got.mipmapLevelCount, (unsigned long)got.width,
          (unsigned long)row.mipmapLevelCount, (unsigned long)row.width);
    if (got.pixelFormat != row.pixelFormat) SAY("%s, %s: format %lu, the row has %lu", when, r->what, (unsigned long)got.pixelFormat, (unsigned long)row.pixelFormat);
    const MTLTextureSwizzleChannels x = got.swizzle, y = row.swizzle;
    if (x.red != y.red || x.green != y.green || x.blue != y.blue || x.alpha != y.alpha) SAY("%s, %s: other channels than the row", when, r->what);
    // A row with some of the levels is made from the texture itself, and so is the view. Otherwise it is a view of a view.
    if (first > MAX(r->base, (uint32_t)FIRST) && (row.parentRelativeSlice != r->slice || got.parentRelativeSlice != r->slice))
      SAY("%s, %s: slice %lu, the row %lu, wanted %u", when, r->what, (unsigned long)got.parentRelativeSlice, (unsigned long)row.parentRelativeSlice, r->slice);
  }
}
// A written image of another type than the shader declares: write through the view, read the image itself back.
static NSString *const kWrite = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "kernel void arr(texture2d_array<float, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) { t.write(float4((g.x * 7 + g.y * 131) % 65536 / 65535.0), g, 0); }\n"
  "kernel void one(texture2d<float, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) { t.write(float4((g.x * 7 + g.y * 131) % 65536 / 65535.0), g); }\n";
static void written(id<MTLDevice> dev) {
  enum { W = 256, ROW0 = 20 };
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:kWrite options:nil error:&err];
  id<MTLComputePipelineState> arr = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"arr"] error:&err],
                              one = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"one"] error:&err];
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLBuffer> out = [dev newBufferWithLength:W * W * 2 options:MTLResourceStorageModeShared];
  if (!arr || !one || !q || !out) DIE("the writing shaders");
  // Case 1 is read through other channels: its images for reading and writing differ, as do the views.
  // layers: of the storage. at: the layer the row shows, as `type`. want: what the shader declares.
  static const struct { const char *what; uint32_t fmt, layers, at, type, want; } c[] = {
    {"depth 16, one layer, array declared", MTLPixelFormatDepth16Unorm, 1, 0, MTLTextureType2D, MTLTextureType2DArray},
    {"R16, one layer, array declared", MTLPixelFormatR16Unorm, 1, 0, MTLTextureType2D, MTLTextureType2DArray},
    {"R16, array of one, 2D declared", MTLPixelFormatR16Unorm, 1, 0, MTLTextureType2DArray, MTLTextureType2D},
    {"R16, layer 1 of 3, array declared", MTLPixelFormatR16Unorm, 3, 1, MTLTextureType2D, MTLTextureType2DArray},
  };
  for (uint32_t i = 0; i < sizeof c / sizeof *c; i++) {
    const ExecTextureDesc x = {.format = c[i].fmt, .type = c[i].layers > 1 ? MTLTextureType2DArray : c[i].type, .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView,
                               .width = W, .height = W, .depth = 1, .levels = 1, .slices = c[i].layers, .samples = 1};
    const ExecHandle all = execTexture(E, &x), h = c[i].layers > 1 ? execTextureViewTyped(E, all, x.format, c[i].type, 0, 1, c[i].at, 1) : all;
    if (!all || !h || !execViewRow(E, ROW0 + i, 1, h, h, 0, i == 1 ? 4u | 5u << 3 | 4u << 6 | 1u << 9 : 0u)) DIE("written image %u", i);
    void *b = NULL, *v = NULL, *rb = NULL, *r1 = NULL, *r2 = NULL;
    const int read1 = execTestTypeView(E, ROW0 + i, c[i].want, &rb, &r1), ok = execTestTypeView(E, ROW0 + i, c[i].want | XN_TEST_WRITTEN, &b, &v),
              read2 = execTestTypeView(E, ROW0 + i, c[i].want, &rb, &r2);
    if (!ok) { SAY("%s: no view", c[i].what); continue; }
    if (!read1 || !read2 || r1 != r2) SAY("%s: the view for reading was replaced by the one for writing", c[i].what);
    id<MTLTexture> root = (__bridge id<MTLTexture>)b, view = (__bridge id<MTLTexture>)v;
    while (root.parentTexture) root = root.parentTexture;
    if (view.textureType != (MTLTextureType)c[i].want || !(view.usage & MTLTextureUsageShaderWrite)) { SAY("%s: type %lu, usage %lx", c[i].what, (unsigned long)view.textureType, (unsigned long)view.usage); continue; }
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:c[i].want == MTLTextureType2DArray ? arr : one];
    [ce setTexture:view atIndex:0];
    [ce dispatchThreads:MTLSizeMake(W, W, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    [cb commit]; [cb waitUntilCompleted];   // the executor's images are untracked: Metal orders nothing by itself
    if (cb.error) { SAY("%s: %s", c[i].what, cb.error.localizedDescription.UTF8String); continue; }
    cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:root sourceSlice:c[i].at sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, W, 1) toBuffer:out destinationOffset:0
        destinationBytesPerRow:W * 2 destinationBytesPerImage:W * W * 2];
    [bl endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    if (cb.error) { SAY("%s: %s", c[i].what, cb.error.localizedDescription.UTF8String); continue; }
    uint32_t wrong = 0, most = 0;
    for (uint32_t k = 0; k < W * W; k++) { const int off = abs((int)((const uint16_t *)out.contents)[k] - (int)((k % W * 7 + k / W * 131) % 65536)); wrong += off != 0; most = MAX(most, (uint32_t)off); }
    if (wrong) SAY("%s: %u of %u texels are not what the shader wrote, by up to %u", c[i].what, wrong, (unsigned)(W * W), most);
  }
}
static int test_main(void) {
  alarm(60);
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) DIE("Metal 4 is needed");
    memLimitStart(dev, 3072);
    MemErr me; ExecErr ee;
    if (!(M = memCreate((__bridge void *)dev, &me))) DIE("memCreate: %s", memText(me));
    memSetGpuFallback(M, 1);
    const ExecConfig c = {.queues = 2, .view_rows = 256, .sampler_rows = 8, .fault = on_fault};
    if (!(E = execCreate((__bridge void *)dev, M, &c, &ee))) DIE("execCreate: %d", ee);
    mem_limit_idle = limit_idle;
    if (!execPlacesStart(E)) DIE("no shared heaps");
    uint32_t page[PAGES];
    if (memReserve(M, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(M, PAGES, 1, &page[0]) != MEM_OK) DIE("memory");
    for (uint32_t i = 1; i < PAGES; i++) page[i] = page[0] + i;
    if (memMap(M, io, page, PAGES, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
    const ExecMap map = {.va = io, .pages = PAGES};
    const ExecOp op = {EXEC_OP_MAP, 0};
    submit(&(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &map, .npage_list = PAGES, .page_list = page});

    ExecTextureDesc x = {.format = MTLPixelFormatBC7_RGBAUnorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView,
                         .width = SIDE, .height = SIDE, .depth = 1, .levels = LEVELS, .slices = 1, .samples = 1};
    const ExecHandle one = execTextureLazyByLevel(E, &x);
    x.type = MTLTextureType2DArray; x.slices = 2;
    const ExecHandle two = execTextureLazyByLevel(E, &x);
    if (!one || !two) DIE("not made by level");
    execTextureFirst(E, one, FIRST, 1); execTextureFirst(E, two, FIRST, 1);
    const ExecHandle view[ROWS] = {one, one, execTextureViewTyped(E, one, x.format, MTLTextureType2D, 2, 5, 0, 1),
                                   execTextureViewTyped(E, two, x.format, MTLTextureType2D, 0, LEVELS, 1, 1), execTextureViewTyped(E, two, x.format, MTLTextureType2DArray, 0, LEVELS, 1, 1)};
    for (uint32_t i = 0; i < ROWS; i++)
      if (!view[i] || !execViewRow(E, i + 1, 1, view[i], 0, 0, i == 1 ? 4u | 5u << 3 | 4u << 6 | 1u << 9 : 0u)) DIE("row %u", i + 1);
    for (uint32_t m = 3; m < LEVELS; m++) { fill(one, m, 1); fill(two, m, 2); }
    if (execTextureHeld(one) != FIRST || execTextureHeld(two) != FIRST) DIE("the storage starts at level %u and %u", execTextureHeld(one), execTextureHeld(two));
    look(3, "3 to 10 filled");
    look(3, "3 to 10 filled, asked again");
    fill(one, 2, 1); fill(two, 2, 2);
    look(2, "2 to 10 filled");
    fill(one, 1, 1); fill(two, 1, 2);
    look(1, "all filled");
    for (uint32_t i = 0; i < ROWS; i++) execRowReleaseAfterQueued(E, i + 1);
    for (uint32_t i = 2; i < ROWS; i++) execReleaseAfterQueued(E, view[i]);
    execReleaseAfterQueued(E, one); execReleaseAfterQueued(E, two);
    execDrain(E);
    written(dev);
    mem_limit_idle = NULL;
    execDestroy(E);
    memLimitReport();
    const uint32_t f = atomic_load(&faults);
    printf("type_view_gpu: %d wrong, %u faults\n", bad, f);
    return bad || f;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(void) { return memLimitRc(test_main()); }
