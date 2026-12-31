// Which way of keeping a read-only texture costs what. Raw Metal 4, no engine code.
// own a texture of its own, listed: as the runtime keeps small textures without shared heaps (the control)
// placed a normal texture placed in one shared heap; only the heap is in the residency list
// apart the same, but every texture in a heap of its own: do copies into ONE heap wait for each other?
// sparse a slice of a shared placement-sparse array; array and heap are listed
// Parts: copy (GPU time of the copies, contents checked), refill (1,000 textures given back and filled again), list (time of a
// residency request), memory (program memory of the Metal objects, by block size; no GPU work), again (a place used again by another format), views (views and stencil of placed textures, also after 3 s
// without work).
// usage: test_placed_tex_gpu [--neg]. --neg: texture 1 is placed on top of texture 0; the check of the contents must find it for every shape, and
// nothing else may be wrong (exit 1; anything else is exit 3).
//
// Safety: every commit and every mapping edit is waited for before anything else is sent or freed, so nothing in use can be freed.
// Everything the GPU touches is in the queue's residency set, itself or by its heap. A command buffer has at most MAX_CB copies. The
// shaders have no loop. The program never ends while GPU work is open: it waits.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <malloc/malloc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "mem_limit.h"

enum { TILE = 16384, MOST = 1000, UNITS = 64, ROUNDS = 15, MAX_PIECES = 8192, MAX_CB = 2048, PTS = 64 };
enum { OWN, PLACED, APART, SPARSE, WAYS };
static const char *const way_name[WAYS] = {"own", "placed", "apart", "sparse"};
#define BUF (40ull << 20)       // data, other and back; the largest case needs 23 MiB

// n textures of w x w; every mip is one piece, or with grid the one mip is grid x grid pieces.
typedef struct { const char *name; MTLPixelFormat f; uint32_t bytes, block, w, mips, n, grid; } Shape;
static const Shape shapes[] = {
  {"BC1 32 mips", MTLPixelFormatBC1_RGBA, 8, 4, 32, 6, 128, 1},
  {"BC7 64 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 64, 7, 128, 1},
  {"BC7 128 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 128, 8, 128, 1},
  {"BC1 256 mips", MTLPixelFormatBC1_RGBA, 8, 4, 256, 9, 128, 1},
  {"BC7 256 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 256, 9, 128, 1},
  {"BC7 512 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 512, 10, 32, 1},
  {"R8 32", MTLPixelFormatR8Unorm, 1, 1, 32, 1, 256, 1},
  {"RGBA8 64 mips", MTLPixelFormatRGBA8Unorm, 4, 1, 64, 7, 128, 1},
  {"RGBA8 128 mips", MTLPixelFormatRGBA8Unorm, 4, 1, 128, 8, 128, 1},
  {"RGBA16F 128", MTLPixelFormatRGBA16Float, 8, 1, 128, 1, 256, 1},
  {"BC7 128, 256 tex", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 128, 1, 256, 1},     // the same 256 pieces into 256 textures ..
  {"BC7 2048, 1 tex", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 2048, 1, 1, 16},      // .. and into one
  {"BC7 256, 16 of 4x4", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 256, 1, 16, 4},
};
enum { NSHAPES = sizeof shapes / sizeof *shapes };

static id<MTLDevice> dev;
static id<MTL4CommandQueue> q;
static id<MTL4CommandAllocator> al;
static id<MTL4CommandBuffer> cb;
static id<MTL4ArgumentTable> table;
static id<MTLComputePipelineState> sh_one, sh_arr, sh_rows;
static id<MTLSharedEvent> done;
static id<MTLResidencySet> set;
static uint64_t sent;
static double cpu_encode;   // of the last run(): the calls alone
static int bad, neg, caught;
#define CHECK(ok, ...) do { if (!(ok)) { bad++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now_us(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }
static int by_value(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double median(double *v, int n) { qsort(v, (size_t)n, sizeof *v, by_value); return v[n / 2]; }   // sorts v
static uint32_t dim(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
// Every part has a time limit. It is looked at between two command buffers, never inside one: a command buffer that was sent is waited
// for. A part that runs out of time leaves the rest of its cases out, says so, and the run fails.
static double part_end;
static const char *part_name;
static void part(const char *name, double seconds) { part_name = name; part_end = now_us() + seconds * 1e6; }
static int late(void) {
  if (now_us() < part_end) return 0;
  bad++; printf("  FAIL %s: time is up, the rest of this part is left out\n", part_name);
  return 1;
}
static void __attribute__((noreturn)) give_up(const char *why) { printf("STOPPED: %s\n", why); exit(memLimitRc(2)); }   // nothing is open: run() drains

// Returns when the GPU has done everything sent so far, mapping edits too.
static void drain(void) {
  [q signalEvent:done value:++sent];
  for (int s = 10; ![done waitUntilSignaledValue:sent timeoutMS:10000]; s += 10) { printf("  the GPU has not answered for %d s, still waiting\n", s); fflush(stdout); }
}
static double run(void (^encode)(id<MTL4ComputeCommandEncoder>)) {   // GPU time in us
  memLimitCheck();
  [al reset];
  [cb beginCommandBufferWithAllocator:al];
  id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e barrierAfterQueueStages:MTLStageResourceState | MTLStageBlit | MTLStageDispatch beforeStages:MTLStageBlit | MTLStageDispatch
           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  const double c0 = now_us();
  encode(e);
  cpu_encode = now_us() - c0;
  [e endEncoding];
  [cb endCommandBuffer];
  dispatch_semaphore_t told = dispatch_semaphore_create(0);
  __block double t = 0;
  __block NSError *err = nil;
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { t = (f.GPUEndTime - f.GPUStartTime) * 1e6; err = f.error; dispatch_semaphore_signal(told); }];
  const id<MTL4CommandBuffer> one[1] = {cb};
  [q commit:one count:1 options:o];
  drain();
  dispatch_semaphore_wait(told, DISPATCH_TIME_FOREVER);
  if (err) { printf("GPU error: %s\n", err.description.UTF8String); give_up("nothing more is sent after a GPU error"); }
  return t;
}
static void list(id<MTLAllocation> a) { if (!a) give_up("an allocation failed"); [set addAllocation:a]; }
static void list_now(void) { [set commit]; [set requestResidency]; }

static id<MTLBuffer> new_buffer(uint64_t n) {
  id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  list(b);
  return b;
}
static id<MTLHeap> new_heap(uint64_t bytes) {
  MTLHeapDescriptor *d = [MTLHeapDescriptor new];
  d.type = MTLHeapTypePlacement; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.size = (bytes + TILE - 1) / TILE * TILE; d.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize16;
  id<MTLHeap> h = [dev newHeapWithDescriptor:d];
  if (!h) give_up("no heap");
  return h;
}
static MTLTextureDescriptor *describe(const Shape *s, uint32_t slices) {   // slices != 0: a sparse array
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = slices ? MTLTextureType2DArray : MTLTextureType2D;
  d.pixelFormat = s->f; d.width = d.height = s->w; d.mipmapLevelCount = s->mips; d.arrayLength = slices ? slices : 1;
  d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  if (slices) d.placementSparsePageSize = MTLSparsePageSize16;
  return d;
}
static uint64_t place_size(MTLTextureDescriptor *d) {
  const MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:d];
  return (sa.size + sa.align - 1) / sa.align * sa.align;
}
// Maps every tile of slices first .. first+n-1 to heap tiles from `at` on, or unmaps them (no heap). Returns the tiles.
static uint32_t map_slices(id<MTLTexture> t, id<MTLHeap> h, uint32_t first, uint32_t n, uint32_t at, int send) {
  const MTLSize s = [dev sparseTileSizeWithTextureType:t.textureType pixelFormat:t.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
  MTL4UpdateSparseTextureMappingOperation op[256];
  uint32_t k = 0, tiles = 0;
  for (uint32_t sl = first; sl < first + n; sl++) for (uint32_t m = 0; m < t.mipmapLevelCount && m <= t.firstMipmapInTail; m++) {
    const int tail = m == t.firstMipmapInTail;
    const uint32_t w = tail ? up((uint32_t)t.tailSizeInBytes, TILE) : up(dim((uint32_t)t.width, m), (uint32_t)s.width);
    const uint32_t hh = tail ? 1 : up(dim((uint32_t)t.height, m), (uint32_t)s.height);
    memset(&op[k], 0, sizeof *op);
    op[k].mode = h ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap;
    op[k].textureSlice = sl; op[k].textureLevel = m; op[k].textureRegion = MTLRegionMake2D(0, 0, w, hh); op[k].heapOffset = h ? at + tiles : 0;
    tiles += w * hh;
    if (++k == 256) { if (send) [q updateTextureMappings:t heap:h operations:op count:k]; k = 0; }
  }
  if (k && send) [q updateTextureMappings:t heap:h operations:op count:k];
  return tiles;
}

// n textures kept in one of the ways
typedef struct { __strong id<MTLTexture> tex[MOST]; __strong NSMutableArray<id<MTLHeap>> *heaps; uint32_t slice[MOST], entries, each_tiles; uint64_t bytes, each; } Kept;
typedef struct { uint64_t at; uint32_t tex, mip, x, y, w, row, image; } Piece;
static Piece piece[MAX_PIECES];

static uint32_t cut(const Shape *s, uint64_t *bytes) {
  uint32_t n = 0;
  uint64_t at = 0;
  for (uint32_t t = 0; t < s->n; t++) for (uint32_t m = 0; m < s->mips; m++) for (uint32_t g = 0; g < s->grid * s->grid; g++) {
    const uint32_t w = s->grid > 1 ? s->w / s->grid : dim(s->w, m), b = up(w, s->block);
    if (n == MAX_PIECES) give_up("too many pieces");
    piece[n++] = (Piece){at, t, m, g % s->grid * w, g / s->grid * w, w, b * s->bytes, b * b * s->bytes};
    at = (at + piece[n - 1].image + 255) & ~255ull;
    if (at > BUF) give_up("a case does not fit in the buffers");
  }
  *bytes = at;
  return n;
}
static void make_placed(const Shape *s, int way, Kept *k) {
  MTLTextureDescriptor *d = describe(s, 0);
  for (uint32_t i = 0; i < s->n; i++) {
    const uint64_t at = way == APART ? 0 : neg && i == 1 ? 0 : i * k->each;
    k->tex[i] = [k->heaps[way == APART ? i : 0] newTextureWithDescriptor:d offset:at];
    if (!k->tex[i]) give_up("a placed texture could not be made");
  }
}
static void keep(const Shape *s, int way, Kept *k) {
  MTLTextureDescriptor *d = describe(s, 0);
  k->heaps = [NSMutableArray new];
  if (way == OWN) {
    for (uint32_t i = 0; i < s->n; i++) { k->tex[i] = [dev newTextureWithDescriptor:d]; list(k->tex[i]); k->bytes += k->tex[i].allocatedSize; }
    k->entries = s->n;
  } else if (way != SPARSE) {
    k->each = place_size(d);
    if (way == PLACED) [k->heaps addObject:new_heap(k->each * s->n)];
    else for (uint32_t i = 0; i < s->n; i++) [k->heaps addObject:new_heap(k->each)];
    for (id<MTLHeap> h in k->heaps) { list(h); k->bytes += h.size; }
    make_placed(s, way, k);
    k->entries = (uint32_t)k->heaps.count;
  } else {
    for (uint32_t i = 0; i < s->n; i += UNITS, k->entries++) {
      const uint32_t units = s->n - i < UNITS ? s->n - i : UNITS;
      id<MTLTexture> a = [dev newTextureWithDescriptor:describe(s, units)];
      list(a);
      for (uint32_t u = 0; u < units; u++) { k->tex[i + u] = a; k->slice[i + u] = u; }
    }
    k->each_tiles = map_slices(k->tex[0], nil, 0, 1, 0, 0);
    k->bytes = (uint64_t)k->each_tiles * s->n * TILE;
    [k->heaps addObject:new_heap(k->bytes)];
    list(k->heaps[0]); list_now();
    for (uint32_t i = 0; i < s->n; i++) map_slices(k->tex[i], k->heaps[0], k->slice[i], 1, i * k->each_tiles, 1);
    drain();
    k->entries++;
  }
  list_now();
  for (uint32_t i = 0; i < s->n; i++) if (!k->tex[i]) give_up("a texture could not be made");
}
static void end(const Shape *s, int way, Kept *k) {   // the GPU is idle: every run() drains
  if (way == SPARSE) { for (uint32_t i = 0; i < s->n; i++) map_slices(k->tex[i], nil, k->slice[i], 1, 0, 1); drain(); }
  for (uint32_t i = 0; i < s->n; i++) if (way == OWN || (way == SPARSE && !k->slice[i])) [set removeAllocation:k->tex[i]];
  for (id<MTLHeap> h in k->heaps) [set removeAllocation:h];
  [set commit];
  for (uint32_t i = 0; i < s->n; i++) k->tex[i] = nil;
  k->heaps = nil;
}
static double copy_part(const Kept *k, id<MTLBuffer> from, uint32_t first, uint32_t n) {
  return run(^(id<MTL4ComputeCommandEncoder> e) {
    for (uint32_t i = first; i < first + n; i++) {
      const Piece *p = &piece[i];
      [e copyFromBuffer:from sourceOffset:p->at sourceBytesPerRow:p->row sourceBytesPerImage:p->image sourceSize:MTLSizeMake(p->w, p->w, 1)
              toTexture:k->tex[p->tex] destinationSlice:k->slice[p->tex] destinationLevel:p->mip destinationOrigin:MTLOriginMake(p->x, p->y, 0) options:MTLBlitOptionNone];
    }
  });
}
static double copy_in(const Kept *k, id<MTLBuffer> from, uint32_t n, double *cpu) {
  double t = 0, c = 0;
  for (uint32_t i = 0; i < n; i += MAX_CB) { t += copy_part(k, from, i, n - i < MAX_CB ? n - i : MAX_CB); c += cpu_encode; }
  if (cpu) *cpu = c;
  return t;
}
static uint32_t wrong(const Kept *k, id<MTLBuffer> want, id<MTLBuffer> back, uint32_t n) {   // pieces with other bytes
  memset(back.contents, 0xEE, back.length);
  for (uint32_t first = 0; first < n; first += MAX_CB) run(^(id<MTL4ComputeCommandEncoder> e) {
    for (uint32_t i = first; i < n && i < first + MAX_CB; i++) {
      const Piece *p = &piece[i];
      [e copyFromTexture:k->tex[p->tex] sourceSlice:k->slice[p->tex] sourceLevel:p->mip sourceOrigin:MTLOriginMake(p->x, p->y, 0) sourceSize:MTLSizeMake(p->w, p->w, 1)
                toBuffer:back destinationOffset:p->at destinationBytesPerRow:p->row destinationBytesPerImage:p->image];
    }
  });
  uint32_t d = 0;
  for (uint32_t i = 0; i < n; i++) d += memcmp((uint8_t *)back.contents + piece[i].at, (uint8_t *)want.contents + piece[i].at, piece[i].image) != 0;
  return d;
}
static void random_bytes(id<MTLBuffer> b, uint32_t x) {
  uint32_t *p = b.contents;
  for (uint64_t i = 0; i < b.length / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; p[i] = x & 0x3bff3bff; }   // no NaN as half floats
}

static id<MTLBuffer> data, other, back;
static void part_copy(void) {
  part("copy", 20);
  printf("copy: us of GPU time for one piece, median of %d rounds; the time of one copy alone is taken off\n", ROUNDS);
  printf("%-19s %6s %9s | %7s %7s %7s %7s | %8s %8s %8s | KiB held: own, placed, sparse\n", "shape", "pieces", "bytes", "own", "placed", "apart", "sparse", "plc/own", "plc/apt", "spr/plc");
  for (int i = 0; i < NSHAPES; i++) @autoreleasepool {
    if (late()) break;
    const Shape *s = &shapes[i];
    uint64_t bytes;
    const uint32_t n = cut(s, &bytes);
    static Kept k[WAYS];
    memset(&k[0].slice, 0, sizeof k[0].slice);
    double v[WAYS][ROUNDS], one[WAYS][ROUNDS], m[WAYS];
    for (int w = 0; w < WAYS; w++) {
      k[w].entries = 0; k[w].bytes = 0;
      memset(k[w].slice, 0, sizeof k[w].slice);
      keep(s, w, &k[w]);
      copy_in(&k[w], other, n, NULL);                                 // other bytes first, so a copy that does nothing is found
      CHECK(wrong(&k[w], data, back, n) > n / 2, "%s, %s: the check cannot tell the two contents apart", s->name, way_name[w]);
      copy_in(&k[w], data, n, NULL);
      const uint32_t d = wrong(&k[w], data, back, n);
      if (neg && w == PLACED && s->n > 1) { CHECK(d, "%s: the planted fault was not seen", s->name); caught += d != 0; }
      else CHECK(!d, "%s, %s: %u of %u pieces have other bytes", s->name, way_name[w], d, n);
    }
    if (!neg) {
      int rounds = 0;
      for (; rounds < ROUNDS && !(rounds && now_us() >= part_end); rounds++) for (int w = 0; w < WAYS; w++) {   // in turn, so no way is always first
        const int x = (w + rounds) % WAYS;
        one[x][rounds] = copy_in(&k[x], data, 1, NULL);
        v[x][rounds] = copy_in(&k[x], data, n, NULL);
      }
      if (rounds < ROUNDS) printf("  only %d rounds:\n", rounds);
      for (int w = 0; w < WAYS; w++) m[w] = (median(v[w], rounds) - median(one[w], rounds)) / (n - 1);
      printf("%-19s %6u %9llu | %7.3f %7.3f %7.3f %7.3f | %8.2f %8.2f %8.2f | %llu, %llu, %llu\n", s->name, n, bytes, m[OWN], m[PLACED], m[APART], m[SPARSE],
             m[PLACED] / m[OWN], m[PLACED] / m[APART], m[SPARSE] / m[PLACED], k[OWN].bytes >> 10, k[PLACED].bytes >> 10, k[SPARSE].bytes >> 10);
      for (int w = 0; w < WAYS; w++) { const uint32_t d = wrong(&k[w], data, back, n); CHECK(!d, "%s, %s: %u pieces have other bytes at the end", s->name, way_name[w], d); }
    }
    for (int w = 0; w < WAYS; w++) end(s, w, &k[w]);
  }
}

// The camera turns: 1,000 textures that had given their storage back are filled again. CPU: end the old ones, make the new ones
// (own: listed too, with one request; sparse: map calls), write a row for each. The rows are then read by a shader.
static void part_refill(void) {
  static const Shape kinds[] = {
    {"BC7 64 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 64, 7, MOST, 1},
    {"BC7 128 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 128, 8, MOST, 1},
    {"RGBA8 32", MTLPixelFormatRGBA8Unorm, 4, 1, 32, 1, MOST, 1}};
  printf("refill: %d textures at once, ms; CPU is one thread, median of 5\n%-13s %-7s | %8s %8s %8s %8s | %8s\n", MOST, "shape", "way", "end", "make", "rows", "encode", "GPU");
  part("refill", 10);
  id<MTLBuffer> rows = new_buffer(MOST * 16), out = new_buffer(MOST * 16);
  list_now();
  static float want[MOST * 4];
  int stop = 0;
  for (int i = 0; i < 3 && !stop; i++) for (int w = 0; w < WAYS && !stop; w++) @autoreleasepool {
    if (w == APART) continue;
    if (late()) { stop = 1; continue; }
    const Shape *s = &kinds[i];
    uint64_t bytes;
    const uint32_t n = cut(s, &bytes);
    static Kept k;
    k.entries = 0; k.bytes = 0;
    memset(k.slice, 0, sizeof k.slice);
    keep(s, w, &k);
    static __strong id<MTLTexture> view[MOST];
    if (w == SPARSE) for (uint32_t t = 0; t < s->n; t++) view[t] = [k.tex[t] newTextureViewWithPixelFormat:s->f textureType:MTLTextureType2D levels:NSMakeRange(0, s->mips) slices:NSMakeRange(k.slice[t], 1)];
    MTLTextureDescriptor *d = describe(s, 0);
    double v[5][5];
    copy_in(&k, other, n, NULL);
    for (int r = 0; r < 5; r++) {
      const double a = now_us();
      if (w == SPARSE) for (uint32_t t = 0; t < s->n; t++) map_slices(k.tex[t], nil, k.slice[t], 1, 0, 1);
      else for (uint32_t t = 0; t < s->n; t++) { if (w == OWN) [set removeAllocation:k.tex[t]]; k.tex[t] = nil; }
      if (w == OWN) [set commit];
      const double b = now_us();
      drain();                                                         // not timed
      const double c = now_us();
      if (w == OWN) { for (uint32_t t = 0; t < s->n; t++) { k.tex[t] = [dev newTextureWithDescriptor:d]; list(k.tex[t]); } list_now(); }
      else if (w == PLACED) make_placed(s, w, &k);
      else for (uint32_t t = 0; t < s->n; t++) map_slices(k.tex[t], k.heaps[0], k.slice[t], 1, t * k.each_tiles, 1);
      const double e = now_us();
      uint64_t *row = rows.contents;
      if (w != SPARSE) for (uint32_t t = 0; t < s->n; t++) row[t * 2] = k.tex[t].gpuResourceID._impl;   // sparse: the handle stays
      const double f = now_us();
      if (w == SPARSE) for (uint32_t t = 0; t < s->n; t++) row[t * 2] = view[t].gpuResourceID._impl;
      drain();
      v[0][r] = b - a; v[1][r] = e - c; v[2][r] = f - e;
      v[4][r] = copy_in(&k, data, n, &v[3][r]);
    }
    const uint32_t bad_pieces = wrong(&k, data, back, n);
    CHECK(!bad_pieces, "refill %s, %s: %u pieces have other bytes", s->name, way_name[w], bad_pieces);
    [table setAddress:rows.gpuAddress atIndex:0]; [table setAddress:out.gpuAddress atIndex:1];
    memset(out.contents, 0xcc, out.length);
    run(^(id<MTL4ComputeCommandEncoder> e) {
      [e setComputePipelineState:sh_rows]; [e setArgumentTable:table];
      [e dispatchThreads:MTLSizeMake(MOST, 1, 1) threadsPerThreadgroup:MTLSizeMake(PTS, 1, 1)];
    });
    if (w == OWN) memcpy(want, out.contents, sizeof want);
    else CHECK(!memcmp(want, out.contents, sizeof want), "refill %s, %s: the rows show something else", s->name, way_name[w]);
    printf("%-13s %-7s | %8.3f %8.3f %8.3f %8.3f | %8.3f\n", s->name, way_name[w], median(v[0], 5) / 1e3, median(v[1], 5) / 1e3, median(v[2], 5) / 1e3, median(v[3], 5) / 1e3, median(v[4], 5) / 1e3);
    for (uint32_t t = 0; t < s->n; t++) view[t] = nil;
    end(s, w, &k);
  }
  [set removeAllocation:rows]; [set removeAllocation:out]; [set commit];
}

// Use small allocations to test residency lists as long as the game uses without exceeding the memory limit.
// Keep the lists off the queue so no GPU work uses them.
typedef struct { const char *name; uint32_t buffers, textures, views, heaps, arrays; } Mix;
static void part_list(void) {
  part("list", 8);
  static const Mix mixes[] = {
    {"expected", 8100, 1200, 500, 644, 1500},
    {"expected, double", 16200, 2400, 1000, 1288, 3000},
    {"a fifth of today", 1500, 20000, 8000, 120, 0}};   // 153,000 entries do not fit in the memory limit
  const Shape s = {"BC1 64 mips", MTLPixelFormatBC1_RGBA, 8, 4, 64, 7, 0, 1};
  printf("list: ms\n%-18s %8s %14s | %-14s %8s %8s %8s\n", "list", "entries", "first request", "then add", "add", "commit", "request");
  for (int i = 0; i < 3; i++) @autoreleasepool {
    memLimitCheck();
    if (late()) break;
    const Mix *m = &mixes[i];
    NSError *err = nil;
    id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
    NSMutableArray<id<MTLAllocation>> *all = [NSMutableArray new];
    MTLTextureDescriptor *d = describe(&s, 0);
    for (uint32_t k = 0; k < m->buffers; k++) [all addObject:[dev newBufferWithLength:4096 options:MTLResourceStorageModePrivate]];
    for (uint32_t k = 0; k < m->textures; k++) [all addObject:[dev newTextureWithDescriptor:d]];
    for (uint32_t k = 0; k < m->views; k++) [all addObject:[(id<MTLTexture>)all[m->buffers + k] newTextureViewWithPixelFormat:MTLPixelFormatBC1_RGBA_sRGB]];
    for (uint32_t k = 0; k < m->heaps; k++) [all addObject:new_heap(256 << 10)];
    for (uint32_t k = 0; k < m->arrays; k++) [all addObject:[dev newTextureWithDescriptor:describe(&s, UNITS)]];
    for (id<MTLAllocation> a in all) [rs addAllocation:a];
    const double t0 = now_us();
    [rs commit]; [rs requestResidency];
    const double first = now_us() - t0;
    const int heap = m->arrays != 0;
    double v[3][11];
    NSMutableArray<id<MTLAllocation>> *more = [NSMutableArray new];
    for (int r = 0; r < 11; r++) @autoreleasepool {
      id<MTLAllocation> a = heap ? (id<MTLAllocation>)new_heap(64ull << 20) : (id<MTLAllocation>)[dev newTextureWithDescriptor:d];
      const double c0 = now_us();
      [rs addAllocation:a];
      const double c1 = now_us();
      [rs commit];
      const double c2 = now_us();
      [rs requestResidency];
      const double c3 = now_us();
      v[0][r] = c1 - c0; v[1][r] = c2 - c1; v[2][r] = c3 - c2;
      if (heap) { [rs removeAllocation:a]; [rs commit]; } else [more addObject:a];   // one such heap at a time, for the memory limit
    }
    printf("%-18s %8lu %14.2f | %-14s %8.3f %8.3f %8.3f", m->name, (unsigned long)all.count, first / 1e3, heap ? "a 64 MiB heap" : "a texture", median(v[0], 11) / 1e3, median(v[1], 11) / 1e3, median(v[2], 11) / 1e3);
    printf("   (most: commit %.3f, request %.3f)\n", v[1][10] / 1e3, v[2][10] / 1e3);   // median() has sorted them
    [rs endResidency];
    [rs removeAllAllocations]; [rs commit];
  }
}

// program memory: what the malloc zones of this process hold for each texture, and in which block sizes. No GPU work.
enum { BLOCK_SIZES = 1025 };   // by 16 bytes; the last one is everything of 16 KiB and more
typedef struct { int64_t bytes, blocks, by[BLOCK_SIZES]; } Heap;
static kern_return_t own_memory(task_t t, vm_address_t at, vm_size_t n, void **p) { (void)t; (void)n; *p = (void *)at; return KERN_SUCCESS; }
static void count_blocks(task_t t, void *ctx, unsigned type, vm_range_t *v, unsigned n) {   // the zone is locked: no malloc here
  (void)t; (void)type;
  Heap *h = ctx;
  for (unsigned i = 0; i < n; i++) { const uint64_t k = v[i].size / 16; h->bytes += (int64_t)v[i].size; h->blocks++; h->by[k < BLOCK_SIZES ? k : BLOCK_SIZES - 1]++; }
}
static void look(Heap *h) {
  memset(h, 0, sizeof *h);
  vm_address_t *zone = NULL;
  unsigned n = 0;
  if (malloc_get_all_zones(mach_task_self(), own_memory, &zone, &n) != KERN_SUCCESS) return;
  for (unsigned i = 0; i < n; i++) {
    malloc_zone_t *z = (malloc_zone_t *)zone[i];
    if (!z || !z->introspect || !z->introspect->enumerator || !z->introspect->force_lock || !z->introspect->force_unlock) continue;
    z->introspect->force_lock(z);
    z->introspect->enumerator(mach_task_self(), h, MALLOC_PTR_IN_USE_RANGE_TYPE, (vm_address_t)z, own_memory, count_blocks);
    z->introspect->force_unlock(z);
  }
}
static int64_t zone_bytes(void) { malloc_statistics_t st = {0}; malloc_zone_statistics(NULL, &st); return (int64_t)st.size_in_use; }   // NULL: all zones
static void more_than(const char *way, const char *what, const Heap *a, int64_t za, int n) {
  static Heap b;
  const int64_t zb = zone_bytes();
  look(&b);
  printf("%-7s %-22s %8.0f %8.0f %7.2f |", way, what, (double)(zb - za) / n, (double)(b.bytes - a->bytes) / n, (double)(b.blocks - a->blocks) / n);
  for (int k = 0; k < BLOCK_SIZES; k++) { const int64_t d = b.by[k] - a->by[k]; if (d * 5 >= n || d * 5 <= -n) printf(" %s%d x%.2f", k == BLOCK_SIZES - 1 ? ">=" : "", k * 16, (double)d / n); }
  printf("\n");
}
static void part_memory(void) {
  part("memory", 6);
  enum { COUNT = 4096 };   // a multiple of UNITS
  const Shape s = {"BC7 64 mips", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 64, 7, 0, 1};
  MTLTextureDescriptor *d = describe(&s, 0);
  const uint64_t each = place_size(d);
  static __strong id<MTLTexture> t[COUNT], v[COUNT];
  static Heap base;
  printf("memory: malloc bytes for each of %d textures (%s), all counted from before the first one was made\n", COUNT, s.name);
  printf("%-7s %-22s %8s %8s %7s | block size x blocks for each texture\n", "way", "after", "by zone", "by block", "blocks");
  for (int way = 0; way < WAYS; way++) @autoreleasepool {
    if (way == APART) continue;
    memLimitCheck();
    if (late()) break;
    id<MTLHeap> h = way == PLACED ? new_heap(each * COUNT) : nil;
    id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];   // on no queue
    if (!rs) give_up("no residency set");
    look(&base);
    const int64_t z0 = zone_bytes();
    @autoreleasepool {
      for (int i = 0; i < COUNT; i++) {
        if (way == OWN) t[i] = [dev newTextureWithDescriptor:d];
        else if (way == PLACED) t[i] = [h newTextureWithDescriptor:d offset:(uint64_t)i * each];
        else t[i] = i % UNITS ? t[i - i % UNITS] : [dev newTextureWithDescriptor:describe(&s, UNITS)];
        if (!t[i]) give_up("no texture");
        (void)t[i].gpuResourceID;
      }
    }
    more_than(way_name[way], way == SPARSE ? "arrays made" : "textures made", &base, z0, COUNT);
    @autoreleasepool {
      if (way == OWN) for (int i = 0; i < COUNT; i++) [rs addAllocation:t[i]];
      if (way == PLACED) [rs addAllocation:h];
      if (way == SPARSE) for (int i = 0; i < COUNT; i += UNITS) [rs addAllocation:t[i]];
      [rs commit]; [rs requestResidency];
    }
    more_than(way_name[way], "listed, requested", &base, z0, COUNT);
    for (int two = 0; two < 2; two++) {   // sparse: the first view of a slice is the texture itself
      @autoreleasepool {
        for (int i = 0; i < COUNT; i++) {
          id<MTLTexture> x = [t[i] newTextureViewWithPixelFormat:two ? MTLPixelFormatBC7_RGBAUnorm_sRGB : s.f textureType:MTLTextureType2D
                                                          levels:NSMakeRange(0, s.mips) slices:NSMakeRange(way == SPARSE ? (NSUInteger)(i % UNITS) : 0, 1)];
          if (!x) give_up("no view");
          (void)x.gpuResourceID;
          v[i] = x;
        }
      }
      more_than(way_name[way], two ? "views, other format" : "views, same format", &base, z0, COUNT);   // the second replaces the first
    }
    @autoreleasepool { for (int i = 0; i < COUNT; i++) t[i] = nil; }
    more_than(way_name[way], "textures let go", &base, z0, COUNT);   // the views and the list still hold them
    @autoreleasepool { [rs endResidency]; [rs removeAllAllocations]; [rs commit]; }
    more_than(way_name[way], "off the list", &base, z0, COUNT);
    @autoreleasepool { for (int i = 0; i < COUNT; i++) v[i] = nil; }
    more_than(way_name[way], "views let go", &base, z0, COUNT);
  }
}

// A place given back after the GPU is done, and taken by a texture of another format: the new contents are right, the neighbours' stay.
static void part_again(void) {
  part("again", 2);
  if (late()) return;
  const Shape a = {"a", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 128, 8, 3, 1}, b = {"b", MTLPixelFormatRGBA8Unorm, 4, 1, 64, 7, 1, 1};
  static Kept k, nb;
  memset(k.slice, 0, sizeof k.slice);
  keep(&a, PLACED, &k);
  MTLTextureDescriptor *db = describe(&b, 0);
  if (place_size(db) > k.each || k.each % [dev heapTextureSizeAndAlignWithDescriptor:db].align) give_up("the second texture does not fit in the place");
  uint64_t bytes;
  uint32_t n = cut(&a, &bytes);
  copy_in(&k, data, n, NULL);
  CHECK(!wrong(&k, data, back, n), "again: first contents");
  k.tex[1] = nil;                                                      // copy_in and wrong have waited: the GPU is done with it
  nb.tex[0] = [k.heaps[0] newTextureWithDescriptor:db offset:k.each];
  if (!nb.tex[0]) give_up("no texture in the old place");
  n = cut(&b, &bytes);
  copy_in(&nb, other, n, NULL);
  CHECK(!wrong(&nb, other, back, n), "again: the new texture in the old place");
  n = cut(&a, &bytes);
  uint32_t rest = 0;
  for (uint32_t i = 0; i < n; i++) if (piece[i].tex != 1) piece[rest++] = piece[i];
  CHECK(!wrong(&k, data, back, rest), "again: the neighbours of the place");
  nb.tex[0] = nil;
  end(&a, PLACED, &k);
  printf("again: the place of a BC7 128 taken by an RGBA8 64, contents of all three looked at\n");
}

static NSString *const kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct R { texture2d<float> t; }; struct W { texture2d<float> t; uint2 pad; }; struct A { texture2d_array<float> t; };\n"
"constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest, mip_filter::nearest);\n"
"static float2 at(uint i) { return (float2(float(i & 7u), float(i >> 3)) + 0.5f) / 8.0f; }\n"
"kernel void one(device const R &r [[buffer(0)]], device float4 *o [[buffer(1)]], uint g [[thread_position_in_grid]]) { o[g] = r.t.sample(s, at(g % 64u), level(float(g / 64u))); }\n"
"kernel void arr(device const A &r [[buffer(0)]], device float4 *o [[buffer(1)]], uint g [[thread_position_in_grid]]) { o[g] = r.t.sample(s, at(g % 64u), 0u, level(float(g / 64u))); }\n"
"kernel void rows(device const W *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint g [[thread_position_in_grid]]) { o[g] = r[g].t.sample(s, at(g % 64u), level(0.0f)); }\n";
static void shaders(void) {
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
  if (lib) sh_one = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"one"] error:&err];
  if (lib) sh_arr = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"arr"] error:&err];
  if (lib) sh_rows = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rows"] error:&err];
  MTL4ArgumentTableDescriptor *t = [MTL4ArgumentTableDescriptor new];
  t.maxBufferBindCount = 2;
  table = [dev newArgumentTableWithDescriptor:t error:&err];
  if (!sh_one || !sh_arr || !sh_rows || !table) { printf("%s\n", err.description.UTF8String); give_up("no shader"); }
  list(sh_one); list(sh_arr); list(sh_rows);
}
static id<MTLTexture> view_of(id<MTLTexture> t, int v) {
  const NSRange l = NSMakeRange(0, t.mipmapLevelCount), sl = NSMakeRange(0, 1);
  if (v == 0) return t;
  if (v == 1) return [t newTextureViewWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm_sRGB];
  if (v == 2) return [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2DArray levels:l slices:sl];
  return [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D levels:l slices:sl
                                  swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleGreen)];
}
// Views of a placed texture, sampled by resource ID, neither they nor the texture listed, against a listed texture and its listed views.
static void part_views(void) {
  part("views", 10);   // 3 s of it asleep
  id<MTLBuffer> id_buf = new_buffer(256), out = new_buffer(65536);
  const Shape s = {"v", MTLPixelFormatBC7_RGBAUnorm, 16, 4, 256, 4, 1, 1};
  static Kept own, pl;
  memset(own.slice, 0, sizeof own.slice); memset(pl.slice, 0, sizeof pl.slice);
  keep(&s, OWN, &own); keep(&s, PLACED, &pl);
  uint64_t bytes;
  const uint32_t n = cut(&s, &bytes);
  copy_in(&own, data, n, NULL); copy_in(&pl, data, n, NULL);
  __strong id<MTLTexture> v[2][4];
  for (int i = 0; i < 4; i++) { v[0][i] = view_of(own.tex[0], i); v[1][i] = view_of(pl.tex[0], i); if (!v[0][i] || !v[1][i]) give_up("no view"); if (i) list(v[0][i]); }
  list_now();
  static float got[2][4][4 * PTS * 4];
  for (int later = 0; later < 2 && !late(); later++) {
    if (later) sleep(3);
    for (int w = 0; w < 2; w++) for (int i = 0; i < 4; i++) {
      *(MTLResourceID *)id_buf.contents = v[w][i].gpuResourceID;
      memset(out.contents, 0xcc, out.length);
      [table setAddress:id_buf.gpuAddress atIndex:0]; [table setAddress:out.gpuAddress atIndex:1];
      run(^(id<MTL4ComputeCommandEncoder> e) {
        [e setComputePipelineState:i == 2 ? sh_arr : sh_one]; [e setArgumentTable:table];
        [e dispatchThreads:MTLSizeMake(4 * PTS, 1, 1) threadsPerThreadgroup:MTLSizeMake(PTS, 1, 1)];
      });
      memcpy(got[w][i], out.contents, sizeof got[w][i]);
    }
    for (int i = 0; i < 4; i++) CHECK(!memcmp(got[0][i], got[1][i], sizeof got[0][i]), "views: view %d of the placed texture%s", i, later ? " after 3 s" : "");
    CHECK(memcmp(got[0][0], got[0][3], sizeof got[0][0]), "views: the check cannot tell two views apart");
  }
  for (int i = 1; i < 4; i++) [set removeAllocation:v[0][i]];
  for (int i = 0; i < 4; i++) v[0][i] = v[1][i] = nil;
  end(&s, OWN, &own); end(&s, PLACED, &pl);

  // Depth with stencil: both planes of two neighbours, in and out.
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:256 height:256 mipmapped:NO];
  d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked; d.usage = MTLTextureUsageShaderRead;
  const uint64_t each = place_size(d);
  id<MTLHeap> h = new_heap(2 * each);
  list(h); list_now();
  id<MTLTexture> t0 = [h newTextureWithDescriptor:d offset:0], t1 = [h newTextureWithDescriptor:d offset:each];
  if (!t0 || !t1) give_up("no depth texture");
  float *z = data.contents;                                            // the last use of `data`
  for (uint32_t i = 0; i < 65536 * 2; i++) z[i] = (float)(i * 7 % 65521) / 65536.0f;
  const MTLSize size = MTLSizeMake(256, 256, 1);
  const MTLOrigin o0 = MTLOriginMake(0, 0, 0);
  run(^(id<MTL4ComputeCommandEncoder> e) {
    for (uint32_t i = 0; i < 2; i++) {
      id<MTLTexture> x = i ? t1 : t0;
      [e copyFromBuffer:data sourceOffset:i * 262144 sourceBytesPerRow:1024 sourceBytesPerImage:262144 sourceSize:size toTexture:x destinationSlice:0 destinationLevel:0 destinationOrigin:o0 options:MTLBlitOptionDepthFromDepthStencil];
      [e copyFromBuffer:other sourceOffset:i * 65536 sourceBytesPerRow:256 sourceBytesPerImage:65536 sourceSize:size toTexture:x destinationSlice:0 destinationLevel:0 destinationOrigin:o0 options:MTLBlitOptionStencilFromDepthStencil];
    }
  });
  memset(back.contents, 0xEE, back.length);
  run(^(id<MTL4ComputeCommandEncoder> e) {
    for (uint32_t i = 0; i < 2; i++) {
      id<MTLTexture> x = i ? t1 : t0;
      [e copyFromTexture:x sourceSlice:0 sourceLevel:0 sourceOrigin:o0 sourceSize:size toBuffer:back destinationOffset:i * 262144 destinationBytesPerRow:1024 destinationBytesPerImage:262144 options:MTLBlitOptionDepthFromDepthStencil];
      [e copyFromTexture:x sourceSlice:0 sourceLevel:0 sourceOrigin:o0 sourceSize:size toBuffer:back destinationOffset:524288 + i * 65536 destinationBytesPerRow:256 destinationBytesPerImage:65536 options:MTLBlitOptionStencilFromDepthStencil];
    }
  });
  CHECK(!memcmp(back.contents, data.contents, 524288), "views: depth of two placed textures");
  CHECK(!memcmp((uint8_t *)back.contents + 524288, other.contents, 131072), "views: stencil of two placed textures");
  t0 = t1 = nil;
  [set removeAllocation:h]; [set removeAllocation:id_buf]; [set removeAllocation:out]; [set commit];
  printf("views: the texture, sRGB, array and swizzle view, at once and after 3 s; depth and stencil\n");
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (argc > 2 || (argc == 2 && !neg)) { printf("usage: test_placed_tex_gpu [--neg]\n"); return 2; }
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { printf("no Metal 4\n"); return 2; }
  memLimitStart(dev, 1536);
  const double t0 = now_us();
  q = [dev newMTL4CommandQueue];
  al = [dev newCommandAllocator];
  cb = [dev newCommandBuffer];
  done = [dev newSharedEvent];
  set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
  if (!q || !al || !cb || !done || !set) { printf("no queue\n"); return 2; }
  [q addResidencySet:set];
  shaders();
  data = new_buffer(BUF); other = new_buffer(BUF); back = new_buffer(BUF);
  random_bytes(data, 1); random_bytes(other, 77);
  list_now();
  printf("%s, %s\n", dev.name.UTF8String, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
  part_copy();
  if (neg) {
    printf("NEG: %d of %d shapes with more than one texture caught%s\n", caught, NSHAPES - 1, bad ? ", and something else FAILED" : "");
    return !bad && caught == NSHAPES - 1 ? 1 : 3;
  }
  part_refill();
  part_list();
  part_memory();
  part_again();
  part_views();
  drain();
  memLimitReport();
  printf("%s, %.1f s\n", bad ? "FAILED" : "PASS", (now_us() - t0) / 1e6);
  return bad ? 1 : 0;
} }
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
