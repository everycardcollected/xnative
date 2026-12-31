// Can one compute pass write compressed blocks straight into a texture's memory, through a buffer placed over the
// same MTLHeap memory? Metal does not document the order of the blocks in there, so it is learned with a known pattern. Raw Metal 4; of
// the engine only the converting shader (src/tex/tex_layout.c).
// placed a normal texture placed in a heap; sparse a placement-sparse texture with its tiles in a heap. A plain buffer covers the heap.
// Parts, the main answers first: learn (order of the blocks, and all bytes checked after a direct fill), cost, variants (usage, storage,
// lossless, uncompressed twins), barriers, queues (a second queue samples the neighbours), sampling. The verdict is printed at the end.
// usage: test_direct_fill_gpu [--neg]. --neg: one entry of the learned order is wrong; both checks must find exactly that block and
// nothing else (exit 1; anything else is exit 3). Otherwise: 0 it ran and says a verdict, 1 a check of the test itself failed, 2 stopped.
//
// Safety: every commit and mapping edit is waited for before anything is written by the CPU, remapped or freed; the only two command
// buffers ever open together are those of part "queues", and both are waited for. Everything the GPU touches is in the one residency set
// that both queues have, itself or by its heap. Addresses are checked on the CPU before a dispatch and clamped in the shader. Loops in
// shaders have constant counts. A command buffer that takes over CB_MAX_US ends the run. The program never ends while GPU work is open.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpu_abi.h"
#include "mem_limit.h"
#include "tex.h"

enum { TILE = 16384, GUARD = TILE, BUF = 26 << 20, MAXB = 2200000, MAXLV = 1100, SLOTS = 80, ROUNDS = 15 };
#define CB_MAX_US 250e3
#define PASS_US 0.3
#define DROP_US 1.2
enum { PLACED, SPARSE, WAYS };
static const char *const way_name[WAYS] = {"placed", "sparse"};
typedef struct { const char *name; MTLPixelFormat f; uint32_t b, px; } Fmt;   // bytes and width of a block
enum { BC1, BC4, BC3, BC5, BC7, RGBA8, RG32UI, RGBA32UI };
static const Fmt fmts[] = {{"BC1", MTLPixelFormatBC1_RGBA, 8, 4}, {"BC4", MTLPixelFormatBC4_RUnorm, 8, 4}, {"BC3", MTLPixelFormatBC3_RGBA, 16, 4},
  {"BC5", MTLPixelFormatBC5_RGUnorm, 16, 4}, {"BC7", MTLPixelFormatBC7_RGBAUnorm, 16, 4}, {"RGBA8", MTLPixelFormatRGBA8Unorm, 4, 1},
  {"RG32Uint", MTLPixelFormatRG32Uint, 8, 1}, {"RGBA32Uint", MTLPixelFormatRGBA32Uint, 16, 1}};
enum { R = MTLTextureUsageShaderRead, V = MTLTextureUsagePixelFormatView, W = MTLTextureUsageShaderWrite };
typedef struct { int fmt, way; uint32_t w, h, mips, slices, use; int no_opt, shared; } Spec;   // mips 0: all of them
typedef struct { uint32_t first, wb, hb, w, h, slice, mip; } Lv;           // first block, size in blocks and in pixels
typedef struct { __strong id<MTLHeap> heap; __strong id<MTLBuffer> alias; __strong id<MTLTexture> tex[4]; uint64_t at[4], size; uint32_t tiles, step, tail; int n; } Place;
typedef struct { uint32_t n, limit, b, tw, th, wb, parity, first, w, h, mip, slice; } P;       // as in the shaders
typedef struct { __strong id<MTL4CommandQueue> q; __strong id<MTL4CommandAllocator> al; __strong id<MTL4CommandBuffer> cb; __strong id<MTL4ArgumentTable> table;
                 __strong id<MTLSharedEvent> done; __strong dispatch_semaphore_t told; __strong NSError *err; uint64_t sent; double t0, t1, cpu; } Queue;

static id<MTLDevice> dev;
static Queue q0, q1;
static id<MTLResidencySet> set;
static id<MTLComputePipelineState> sh_scatter, sh_cmp, sh_cmp_arr, sh_look, sh_convert, sh_direct;
static id<MTLBuffer> pat, rnd, back, where_buf, par, res;   // known pattern, random contents, read back, addresses of blocks, parameters, results
static Lv lv[MAXLV];
static uint32_t nlv;
static uint32_t again[3];                    // the first block that learn() found a second time: block, first place, second place
static int bad, neg, caught, tested, incomplete, main_done;   // incomplete: learn or cost ran out of time, or the run was stopped
static struct { int shapes, unlearned, differ, wrong; double us; } sum[WAYS];
#define CHECK(ok, ...) do { if (!(ok)) { bad++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now_us(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }
static int by_value(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double sorted(double *v, int n, int percent) { qsort(v, (size_t)n, sizeof *v, by_value); return v[(n - 1) * percent / 100]; }
static uint32_t dim(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
static uint32_t lg(uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; }   // rounded up
static uint32_t gcd(uint32_t a, uint32_t b) { while (b) { const uint32_t t = a % b; a = b; b = t; } return a; }
static double part_end;
static const char *part_name;
static void part(const char *name, double seconds) { part_name = name; part_end = now_us() + seconds * 1e6; printf("\n== %s\n", name); }
static int late(void) {                    // looked at between command buffers only
  if (now_us() < part_end) return 0;
  incomplete += !main_done; bad++; printf("  FAIL %s: time is up, the rest of this part is left out\n", part_name);
  return 1;
}
static void verdict(void) {
  printf("\n== verdict (pass: every byte right and at most %.1f us per 16 KiB with 4,096 pieces in one dispatch; drop: order differs, or over %.1f us)\n", PASS_US, DROP_US);
  for (int w = 0; w < WAYS; w++) {
    const int bytes = sum[w].shapes && !sum[w].unlearned && !sum[w].wrong && !incomplete;
    const char *v = sum[w].differ || sum[w].us > DROP_US ? "DROP" : bytes && sum[w].us > 0 && sum[w].us <= PASS_US ? "PASS" : "NO VERDICT, see the figures";
    printf("VERDICT %s: %s. %d shapes, %d not learned, %d with another order at the other place, %d with wrong bytes; ", way_name[w], v, sum[w].shapes, sum[w].unlearned, sum[w].differ, sum[w].wrong);
    if (sum[w].us > 0) printf("%.3f us per piece%s\n", sum[w].us, incomplete ? "; INCOMPLETE" : ""); else printf("no cost measured%s\n", incomplete ? "; INCOMPLETE" : "");
  }
  printf("the order after a new start: compare the fp= values of two runs\n");
}
static void __attribute__((noreturn)) give_up(const char *why) {   // no GPU work is open: everything sent was waited for
  printf("STOPPED: %s\n", why);
  incomplete++;
  if (!neg) verdict();
  fflush(stdout);
  exit(memLimitRc(neg ? 3 : 2));
}

// sending and waiting
static void drain(Queue *q) {              // returns when the GPU has done everything sent to this queue, mapping edits too
  [q->q signalEvent:q->done value:++q->sent];
  for (int s = 10; ![q->done waitUntilSignaledValue:q->sent timeoutMS:10000]; s += 10) { printf("  the GPU has not answered for %d s, still waiting\n", s); fflush(stdout); }
}
static void send(Queue *q, void (^encode)(id<MTL4ComputeCommandEncoder>)) {
  memLimitCheck();
  [q->al reset];
  [q->cb beginCommandBufferWithAllocator:q->al];
  id<MTL4ComputeCommandEncoder> e = [q->cb computeCommandEncoder];
  [e barrierAfterQueueStages:MTLStageResourceState | MTLStageBlit | MTLStageDispatch beforeStages:MTLStageBlit | MTLStageDispatch
           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  const uint64_t c = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  encode(e);
  q->cpu = (double)(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c) / 1e3;
  [e endEncoding];
  [q->cb endCommandBuffer];
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { q->t0 = f.GPUStartTime * 1e6; q->t1 = f.GPUEndTime * 1e6; q->err = f.error; dispatch_semaphore_signal(q->told); }];
  const id<MTL4CommandBuffer> one[1] = {q->cb};
  [q->q commit:one count:1 options:o];
}
static void wait_for(Queue *q) { drain(q); dispatch_semaphore_wait(q->told, DISPATCH_TIME_FOREVER); }
static void look_at(Queue *q) {            // only when no queue has work open
  if (q->err) { printf("GPU error: %s\n", q->err.description.UTF8String); give_up("nothing more is sent after a GPU error"); }
  if (q->t1 - q->t0 > CB_MAX_US) give_up("a command buffer took much longer than any here should");
}
static double run(void (^encode)(id<MTL4ComputeCommandEncoder>)) { send(&q0, encode); wait_for(&q0); look_at(&q0); return q0.t1 - q0.t0; }   // GPU us
static void barrier(id<MTL4ComputeCommandEncoder> e, MTLStages a, MTLStages b, MTL4VisibilityOptions v) { [e barrierAfterEncoderStages:a beforeEncoderStages:b visibilityOptions:v]; }
#define FULL (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias)

// things
static void list(id<MTLAllocation> a) { if (!a) give_up("an allocation failed"); [set addAllocation:a]; }
static void list_now(void) { [set commit]; [set requestResidency]; }
static id<MTLBuffer> new_buffer(uint64_t n, MTLResourceOptions o) { id<MTLBuffer> b = [dev newBufferWithLength:n options:o | MTLResourceHazardTrackingModeUntracked]; list(b); return b; }
static void unlist(id<MTLAllocation> a) { [set removeAllocation:a]; }        // the caller commits the set; the GPU is idle
static Spec whole(Spec s) { if (!s.mips) s.mips = lg((s.w > s.h ? s.w : s.h) + 1); return s; }   // 1 + floor(log2)
static uint32_t cut(const Spec *s) {       // fills lv[]; returns the number of blocks. In our buffers block i is at i * bytes
  uint32_t n = 0;
  nlv = 0;
  for (uint32_t sl = 0; sl < s->slices; sl++) for (uint32_t m = 0; m < s->mips; m++) {
    const uint32_t px = fmts[s->fmt].px, w = dim(s->w, m), h = dim(s->h, m);
    if (nlv == MAXLV) give_up("too many levels");
    lv[nlv++] = (Lv){n, up(w, px), up(h, px), w, h, sl, m};
    n += up(w, px) * up(h, px);
  }
  if (n > MAXB || (uint64_t)n * fmts[s->fmt].b > BUF) give_up("a shape does not fit in the buffers");
  return n;
}
static MTLTextureDescriptor *describe(const Spec *s, int sparse) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = s->slices > 1 ? MTLTextureType2DArray : MTLTextureType2D;
  d.pixelFormat = fmts[s->fmt].f; d.width = s->w; d.height = s->h; d.mipmapLevelCount = s->mips; d.arrayLength = s->slices;
  d.storageMode = s->shared ? MTLStorageModeShared : MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.usage = s->use;
  if (s->no_opt) d.allowGPUOptimizedContents = NO;
  if (sparse) d.placementSparsePageSize = MTLSparsePageSize16;
  return d;
}
// The k-th tile of texture i, counted as the levels go, is this tile of its part of the heap: in order for even i, scattered for odd i.
static uint32_t heap_tile(const Place *p, int i, uint32_t k) { return i & 1 ? (uint32_t)((uint64_t)k * p->step % p->tiles) : k; }
static uint64_t phys(const Place *p, int i, uint32_t off) { return p->at[i] + (p->tiles ? (uint64_t)heap_tile(p, i, off / TILE) * TILE + off % TILE : off); }
static uint32_t map_tiles(Place *p, int i, int map, int send_it) {           // returns the tiles
  id<MTLTexture> t = p->tex[i];
  const MTLSize s = [dev sparseTileSizeWithTextureType:t.textureType pixelFormat:t.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
  MTL4UpdateSparseTextureMappingOperation op[256];
  uint32_t k = 0, tiles = 0;
  for (uint32_t sl = 0; sl < t.arrayLength; sl++) for (uint32_t m = 0; m < t.mipmapLevelCount && m <= t.firstMipmapInTail; m++) {
    const int tail = m == t.firstMipmapInTail;
    const uint32_t w = tail ? up((uint32_t)t.tailSizeInBytes, TILE) : up(dim((uint32_t)t.width, m), (uint32_t)s.width);
    const uint32_t h = tail ? 1 : up(dim((uint32_t)t.height, m), (uint32_t)s.height);
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++, tiles++) {
      if (!send_it) continue;
      memset(&op[k], 0, sizeof *op);
      op[k].mode = map ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap;
      op[k].textureSlice = sl; op[k].textureLevel = m; op[k].textureRegion = MTLRegionMake2D(x, y, 1, 1);
      op[k].heapOffset = map ? p->at[i] / TILE + heap_tile(p, i, tiles) : 0;
      if (++k == 256) { [q0.q updateTextureMappings:t heap:map ? p->heap : nil operations:op count:k]; k = 0; }
    }
  }
  if (k) [q0.q updateTextureMappings:t heap:map ? p->heap : nil operations:op count:k];
  return tiles;
}
// n equal textures in one heap, a buffer over all of it, and a guard tile at the end that belongs to no texture. 0: Metal refused.
static int make(const Spec *s, int n, Place *p) {
  MTLTextureDescriptor *d = describe(s, s->way == SPARSE);
  const MTLResourceOptions o = (s->shared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate) | MTLResourceHazardTrackingModeUntracked;
  p->n = n; p->tiles = 0; p->step = 1; p->tail = s->mips;
  if (s->way == SPARSE) {
    for (int i = 0; i < n; i++) if (!(p->tex[i] = [dev newTextureWithDescriptor:d])) return 0;
    p->tiles = map_tiles(p, 0, 1, 0);
    p->tail = (uint32_t)p->tex[0].firstMipmapInTail;
    p->size = (uint64_t)p->tiles * TILE;
    for (p->step = 7; gcd(p->step, p->tiles) != 1;) p->step++;
  } else {
    const MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:d];
    p->size = (sa.size + sa.align - 1) / sa.align * sa.align;
    if (n > 2) p->size = (p->size + TILE - 1) / TILE * TILE;   // the pieces of part "cost" are whole tiles of the heap
  }
  if (!p->size || p->size > BUF) give_up("a texture has no size, or is larger than the buffers");
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement; hd.storageMode = d.storageMode; hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  hd.size = (p->size * (uint64_t)n + TILE - 1) / TILE * TILE + GUARD;
  if (s->way == SPARSE) hd.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize16;
  p->heap = [dev newHeapWithDescriptor:hd];
  if (!p->heap || [dev heapBufferSizeAndAlignWithLength:hd.size options:o].size > p->heap.size) return 0;
  p->alias = [p->heap newBufferWithLength:hd.size options:o offset:0];
  if (!p->alias) return 0;
  for (int i = 0; i < n; i++) {
    p->at[i] = p->size * (uint64_t)i;
    if (s->way == PLACED && !(p->tex[i] = [p->heap newTextureWithDescriptor:d offset:p->at[i]])) return 0;
  }
  list(p->heap);
  if (s->way == SPARSE) for (int i = 0; i < n; i++) list(p->tex[i]);
  list_now();
  if (s->way == SPARSE) { for (int i = 0; i < n; i++) map_tiles(p, i, 1, 1); drain(&q0); }
  return 1;
}
static void drop(Place *p) {               // the GPU is idle: every run() and mapping edit was waited for
  if (p->tiles && p->alias) { for (int i = 0; i < p->n; i++) map_tiles(p, i, 0, 1); drain(&q0); for (int i = 0; i < p->n; i++) unlist(p->tex[i]); }
  if (p->alias) unlist(p->heap);
  [set commit];
  for (int i = 0; i < 4; i++) p->tex[i] = nil;
  p->alias = nil; p->heap = nil;
}
static void copies(id<MTL4ComputeCommandEncoder> e, const Spec *s, id<MTLTexture> t, id<MTLBuffer> b, int out) {   // all levels of lv[]
  const uint32_t by = fmts[s->fmt].b;
  const MTLOrigin o = MTLOriginMake(0, 0, 0);
  for (uint32_t i = 0; i < nlv; i++) {
    const Lv *l = &lv[i];
    const MTLSize size = MTLSizeMake(l->w, l->h, 1);
    const uint64_t at = (uint64_t)l->first * by, row = l->wb * by;
    if (out) [e copyFromTexture:t sourceSlice:l->slice sourceLevel:l->mip sourceOrigin:o sourceSize:size toBuffer:b destinationOffset:at destinationBytesPerRow:row destinationBytesPerImage:row * l->hb];
    else [e copyFromBuffer:b sourceOffset:at sourceBytesPerRow:row sourceBytesPerImage:row * l->hb sourceSize:size toTexture:t destinationSlice:l->slice destinationLevel:l->mip destinationOrigin:o options:MTLBlitOptionNone];
  }
}

// learning
static uint32_t mix(uint32_t i) { i = (i ^ 0x5bd1e995u) * 2654435761u; return i ^ i >> 15; }
static void tag(uint32_t i, uint32_t b, uint32_t t[4]) {   // unique for every block. Byte 0 of a block is 0x40, a valid BC7 mode
  t[0] = b == 4 ? i << 12 | mix(i) >> 20 : i << 8 | 0x40; t[1] = mix(i); t[2] = ~t[1]; t[3] = ~t[0];
}
static void pattern(uint32_t n, uint32_t b) {   // nothing of an earlier, longer pattern stays behind it: a copy may read a few bytes past its level, see learn()
  uint8_t *to = pat.contents;
  for (uint32_t i = 0; i < n; i++) { uint32_t t[4]; tag(i, b, t); memcpy(to + (uint64_t)i * b, t, b); }
  memset(to + (uint64_t)n * b, 0, BUF - (uint64_t)n * b);
}
// Where every block of texture i is, as an offset in the texture (sparse: tiles counted as the levels go). Returns the blocks found.
static uint32_t learn(const Spec *s, Place *p, int i, uint32_t n, uint32_t *map, uint32_t *twice) {
  const uint32_t b = fmts[s->fmt].b;
  pattern(n, b);
  memset(map, 0xff, (size_t)n * 4);
  const NSRange all = NSMakeRange(p->at[i], p->size);
  run(^(id<MTL4ComputeCommandEncoder> e) { [e fillBuffer:p->alias range:all value:0xEE]; });
  run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, s, p->tex[i], pat, 0); });
  run(^(id<MTL4ComputeCommandEncoder> e) { [e copyFromBuffer:p->alias sourceOffset:all.location toBuffer:back destinationOffset:0 size:all.length]; });
  uint32_t found = 0;
  *twice = 0;
  for (uint32_t o = 0; o + b <= p->size; o += b) {
    uint32_t t[4] = {0}, want[4];
    memcpy(t, (uint8_t *)back.contents + (phys(p, i, o) - p->at[i]), b);
    const uint32_t k = b == 4 ? t[0] >> 12 : t[0] >> 8;
    if (k >= n) continue;
    tag(k, b, want);
    if (memcmp(t, want, b)) continue;
    if (map[k] == UINT32_MAX) { map[k] = o; found++; } else {   // a copy into a level under 4x4 pixels of a sparse 8-byte format writes 16 bytes: the block, and the next 8 bytes of the source into the unused rest of the level's 128 bytes. So a block is seen behind the level before; the later place is its own
      if (!(*twice)++) { again[0] = k; again[1] = map[k]; again[2] = o; }
      map[k] = o;
    }
  }
  return found;
}
static uint32_t print_of(const uint32_t *map, uint32_t n) { uint32_t h = 2166136261u; for (uint32_t i = 0; i < n; i++) h = (h ^ map[i]) * 16777619u; return h; }

// a small rule for the order. Inside a tile of 2^tw x 2^th blocks the bits of x and y take turns, what is left over goes on top;
// tiles lie row by row. fits(): is a level like that?
static uint32_t turns(uint32_t x, uint32_t y, uint32_t tw, uint32_t th, int y_first) {
  uint32_t r = 0, at = 0;
  for (uint32_t i = 0; i < 12; i++) for (int k = 0; k < 2; k++) {
    if (k ^ y_first) { if (i < th) r |= (y >> i & 1) << at++; } else if (i < tw) r |= (x >> i & 1) << at++;
  }
  return r;
}
static int fits(const Lv *l, const uint32_t *map, uint32_t base, uint32_t lb, uint32_t tw, uint32_t th, int y_first, uint32_t pitch) {
  static uint32_t xs[4096], ys[4096];
  const uint32_t mx = (1u << tw) - 1, my = (1u << th) - 1;
  if (l->wb > 4096 || l->hb > 4096) return 0;
  for (uint32_t x = 0; x < l->wb; x++) xs[x] = ((x >> tw << (tw + th)) + turns(x & mx, 0, tw, th, y_first)) << lb;
  for (uint32_t y = 0; y < l->hb; y++) ys[y] = (((y >> th) * pitch << (tw + th)) + turns(0, y & my, tw, th, y_first)) << lb;
  for (uint32_t y = 0; y < l->hb; y++) for (uint32_t x = 0; x < l->wb; x++) if (map[l->first + y * l->wb + x] != base + xs[x] + ys[y]) return 0;
  return 1;
}
static void print_fit(const Spec *s, const Place *p, const uint32_t *map) {  // the largest tile that explains each level of slice 0
  const uint32_t lb = lg(fmts[s->fmt].b);
  printf("     order:");
  for (uint32_t m = 0; m < s->mips; m++) {
    const Lv *l = &lv[m];
    const uint32_t base = map[l->first], lw = lg(l->wb), lh = lg(l->hb);
    int done = 0;
    for (int bits = 14 - (int)lb; bits >= 0 && !done; bits--) for (int tw = bits; tw >= 0 && !done; tw--) for (int yf = 0; yf < 2 && !done; yf++) {
      const uint32_t th = (uint32_t)(bits - tw), by = 1u << (bits + (int)lb);
      if ((uint32_t)tw > lw || th > lh) continue;
      uint32_t pitch = up(l->wb, 1u << tw);
      if (l->hb > 1u << th) { const uint32_t step = map[l->first + (l->wb << th)] - base; if (step % by) continue; pitch = step / by; }
      if (!fits(l, map, base, lb, (uint32_t)tw, th, yf, pitch)) continue;
      printf(" L%u %ux%u%s*%u@%x", m, 1u << tw, 1u << th, yf ? "y" : "x", pitch, base);
      done = 1;
    }
    if (!done) printf(" L%u NO RULE@%x", m, base);
  }
  if (s->slices > 1) printf("; next slice +%x", map[lv[s->mips].first] - map[0]);
  printf("; size %llx\n", p->size);
}
// Whole-texture rules: levels one behind the other, each start rounded up; full tiles are 16 KiB (BC7 32x32, BC1 64x32). They differ in the
// tile of small levels, the rounding of starts, x or y first, and the rounding of a slice. Returns a bit for every rule that is right everywhere.
enum { RULES = 36 };
static void rule_text(int v) {
  static const char *const t[3] = {"each side cut to the level", "square of the level's short side", "short side, x may be twice as long"};
  printf("small levels: %s; level starts on %s bytes; %s first; slices on %s", t[v % 3], (const char *const[]){"block", "128", "256"}[v / 3 % 3], v / 9 % 2 ? "y" : "x", v / 18 ? "16 KiB" : "the same");
}
static uint64_t rules(const Spec *s, const Place *p, const uint32_t *map) {
  const uint32_t lb = lg(fmts[s->fmt].b), fw = (15 - lb) / 2, fh = (14 - lb) / 2;
  uint64_t right = 0;
  for (int v = 0; v < RULES; v++) {
    const uint32_t al = (const uint32_t[]){1u << lb, 128, 256}[v / 3 % 3];
    uint32_t at = 0, i = 0;
    int ok = 1;
    for (uint32_t sl = 0; sl < s->slices && ok; sl++) {
      for (uint32_t m = 0; m < s->mips && ok; m++, i++) {
        const Lv *l = &lv[i];
        const uint32_t pw = lg(l->wb), ph = lg(l->hb), q = MIN(pw, ph);
        uint32_t tw = fw, th = fh;
        if (!(p->tiles && m < p->tail) && (pw < fw || ph < fh)) { tw = MIN(fw, v % 3 == 0 ? pw : v % 3 == 1 ? q : MIN(pw, q + 1)); th = MIN(fh, v % 3 == 0 ? ph : q); }
        const uint32_t pitch = up(l->wb, 1u << tw);
        ok = fits(l, map, at, lb, tw, th, v / 9 % 2, pitch);
        at += pitch * up(l->hb, 1u << th) << (tw + th + lb);
        at = up(at, al) * al;
      }
      if (v / 18) at = up(at, TILE) * TILE;
    }
    if (ok) right |= 1ull << v;
  }
  return right;
}

// filling through the buffer, and the two checks
static P *slot(int i) { return (P *)((uint8_t *)par.contents + i * 256); }
static uint32_t *result(int i) { return (uint32_t *)((uint8_t *)res.contents + i * 256); }
static void clear(int i) { uint32_t *r = result(i); r[0] = 0; r[1] = UINT32_MAX; }
static void addresses(const Place *p, int i, const uint32_t *map, uint32_t n, uint32_t b) {   // the only writer of where_buf
  uint32_t *w = where_buf.contents;
  const uint64_t end = p->at[i] + p->size;
  for (uint32_t k = 0; k < n; k++) {
    const uint64_t a = phys(p, i, map[k]);
    if (map[k] >= p->size || a < p->at[i] || a + b > end || end > p->alias.length || a % b) give_up("an address outside of the texture's place");
    w[k] = (uint32_t)a;
  }
}
enum { S_ALL = 64, S_ODD = 65 };   // slots for scatter; 0 .. 63 are the levels of a comparison
static void scatter_slot(const Place *p, const Spec *s, uint32_t n, int k, uint32_t parity) {
  const uint32_t b = fmts[s->fmt].b;
  *slot(k) = (P){.n = n, .limit = (uint32_t)p->alias.length - b, .b = b, .tw = b == 8 ? 64 : 32, .th = 32, .wb = lv[0].wb, .parity = parity};
}
static void scatter(Queue *q, id<MTL4ComputeCommandEncoder> e, id<MTLBuffer> from, const Place *p, int k) {
  [e setComputePipelineState:sh_scatter]; [e setArgumentTable:q->table];
  [q->table setAddress:where_buf.gpuAddress atIndex:0]; [q->table setAddress:from.gpuAddress atIndex:1];
  [q->table setAddress:p->alias.gpuAddress atIndex:2]; [q->table setAddress:par.gpuAddress + (uint64_t)k * 256 atIndex:3];
  [e dispatchThreads:MTLSizeMake(slot(k)->n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
}
static void compare_slots(const Spec *s, uint32_t parity) {
  if (nlv > 64) give_up("too many levels to compare");
  const uint32_t b = fmts[s->fmt].b;
  for (uint32_t i = 0; i < nlv; i++) { const Lv *l = &lv[i]; *slot((int)i) = (P){l->wb * l->hb, 0, fmts[s->fmt].px, b == 8 ? 64 : 32, 32, l->wb, parity, l->first, l->w, l->h, l->mip, l->slice}; }
}
static void compare(Queue *q, id<MTL4ComputeCommandEncoder> e, const Spec *s, id<MTLTexture> a, id<MTLTexture> b, int r) {   // all texels, sampled
  [e setComputePipelineState:s->slices > 1 ? sh_cmp_arr : sh_cmp]; [e setArgumentTable:q->table];
  [q->table setTexture:a.gpuResourceID atIndex:0]; [q->table setTexture:b.gpuResourceID atIndex:1];
  [q->table setAddress:res.gpuAddress + (uint64_t)r * 256 atIndex:1];
  for (uint32_t i = 0; i < nlv; i++) {
    [q->table setAddress:par.gpuAddress + (uint64_t)i * 256 atIndex:0];
    [e dispatchThreads:MTLSizeMake(slot((int)i)->n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
}
typedef struct { uint32_t n, first; } Wrong;
static Wrong copied_wrong(const Spec *s, id<MTLTexture> t, uint32_t n) {     // blocks that are not those of rnd
  const uint32_t b = fmts[s->fmt].b;
  memset(back.contents, 0xEE, (size_t)n * b);
  run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, s, t, back, 1); });
  Wrong w = {0, UINT32_MAX};
  const uint8_t *x = back.contents, *y = rnd.contents;
  for (uint32_t i = 0; i < n; i++) if (memcmp(x + (uint64_t)i * b, y + (uint64_t)i * b, b)) { if (!w.n++) w.first = i; }
  return w;
}
static Wrong sampled_wrong(const Spec *s, id<MTLTexture> t, id<MTLTexture> ref) {
  compare_slots(s, 0); clear(0);
  run(^(id<MTL4ComputeCommandEncoder> e) { compare(&q0, e, s, t, ref, 0); });
  return (Wrong){result(0)[0], result(0)[1]};
}
static id<MTLTexture> own(const Spec *s, uint32_t n) {                       // a texture of its own, filled with rnd by copies: the control
  id<MTLTexture> t = [dev newTextureWithDescriptor:describe(s, 0)];
  list(t); list_now();                     // the caller takes it off the list again
  run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, s, t, rnd, 0); });
  const Wrong w = copied_wrong(s, t, n);
  CHECK(!w.n, "a texture filled by copies has %u other blocks", w.n);
  return t;
}
static void fill_direct(const Spec *s, const Place *p, int i, const uint32_t *map, uint32_t n, uint32_t fault) {
  addresses(p, i, map, n, fmts[s->fmt].b);
  if (fault != UINT32_MAX) ((uint32_t *)where_buf.contents)[fault] = (uint32_t)(p->alias.length - GUARD);   // --neg: into the guard tile
  scatter_slot(p, s, n, S_ALL, 0);
  run(^(id<MTL4ComputeCommandEncoder> e) { scatter(&q0, e, rnd, p, S_ALL); });
}

static uint32_t *map_a, *map_b;            // MAXB entries each
typedef struct { int made, learned, same_place; uint32_t n, found, twice, fp, dup[3]; uint64_t rules; Wrong copied, sampled; } Study;
// Two equal textures at two places of one heap: learn both, then fill both by the order learned at the first place, and check all.
static Study study(Spec s, int show) {
  Study r = {0};
  @autoreleasepool {
    Place p = {0};
    r.n = cut(&s);
    if (make(&s, 2, &p)) {
      r.made = 1;
      uint32_t tw = 0;
      r.found = learn(&s, &p, 0, r.n, map_a, &r.twice);
      memcpy(r.dup, again, sizeof again);
      const uint32_t fb = learn(&s, &p, 1, r.n, map_b, &tw);
      r.learned = r.found == r.n && fb == r.n;   // a block found twice: the later place is taken, and the byte checks below decide whether it is the right one
      r.same_place = !memcmp(map_a, map_b, (size_t)r.n * 4);
      r.fp = print_of(map_a, r.n);
      if (r.learned) {
        r.rules = rules(&s, &p, map_a);
        if (show) print_fit(&s, &p, map_a);
        const uint32_t fault = neg ? r.n / 2 : UINT32_MAX;
        if (neg) ((uint8_t *)rnd.contents)[(uint64_t)fault * fmts[s.fmt].b] = 0x40;   // both contents of a BC7 block are then of a valid mode
        id<MTLTexture> ref = own(&s, r.n);
        const int can_sample = s.fmt <= RGBA8;
        for (int i = 0; i < 2; i++) {
          if (!neg && i == 0) CHECK(copied_wrong(&s, p.tex[0], r.n).n == r.n, "%s: the check cannot tell the pattern from the random contents", fmts[s.fmt].name);
          fill_direct(&s, &p, i, map_a, r.n, i == 0 ? fault : UINT32_MAX);
          const Wrong c = copied_wrong(&s, p.tex[i], r.n), m = can_sample ? sampled_wrong(&s, p.tex[i], ref) : (Wrong){0, UINT32_MAX};
          if (neg && i == 0) { r.copied = c; r.sampled = m; }
          else if (neg) CHECK(!c.n && !m.n, "neg: the texture without a fault has wrong blocks (%u copied, %u sampled)", c.n, m.n);
          else { if (c.n && !r.copied.n) r.copied.first = c.first; r.copied.n += c.n; if (m.n && !r.sampled.n) r.sampled.first = m.first; r.sampled.n += m.n; }
        }
        unlist(ref);
      }
    }
    drop(&p);
  }
  return r;
}
static void print_study(const Spec *s, const Study *r) {
  printf("%-10s %-6s %4ux%-4u x%u m%-2u ", fmts[s->fmt].name, way_name[s->way], s->w, s->h, s->slices, s->mips);
  if (!r->made) { printf("REFUSED by Metal (no heap, buffer or texture)\n"); return; }
  if (!r->learned) { printf("NOT LEARNED: %u of %u blocks found, %u twice\n", r->found, r->n, r->twice); return; }
  printf("%7u blocks, fp=%08x, other place %s, wrong %u copied %u sampled%s", r->n, r->fp, r->same_place ? "same" : "DIFFERS", r->copied.n, r->sampled.n, r->rules ? "" : ", no whole rule");
  if (r->twice) printf(", %u found twice (block %u of %u at %x and %x)", r->twice, r->dup[0], r->n, r->dup[1], r->dup[2]);
  if (r->copied.n || r->sampled.n) printf(" (first block %u, %u)", r->copied.first, r->sampled.first);
}

static const struct { uint32_t w, h, slices; } sizes[] = {{32, 32, 1}, {64, 64, 1}, {128, 128, 1}, {256, 256, 1}, {512, 512, 1}, {1024, 1024, 1}, {2048, 2048, 1},
  {64, 32, 1}, {32, 128, 1}, {256, 64, 1}, {2048, 512, 1}, {96, 160, 1}, {300, 200, 1}, {768, 1024, 1}, {1000, 1000, 1}, {1500, 700, 1},
  {64, 64, 5}, {128, 128, 5}, {512, 512, 4}, {300, 200, 3}};
enum { NSIZES = sizeof sizes / sizeof *sizes };
static uint32_t base_fp[WAYS][NSIZES][8];

static void part_learn(void) {
  part("learn: order of the blocks, then all bytes after a direct fill with other contents", 16);
  printf("order: L<level> <tile>x|y = which bit comes first, *tiles in a row, @start (hex). wrong: both places together, filled by the order of the first\n");
  static uint64_t right[WAYS][NSIZES * 5];
  static char what[WAYS][NSIZES * 5][40];
  int n[WAYS] = {0};
  for (int i = 0; i < NSIZES && !late(); i++) for (int w = 0; w < WAYS; w++) for (int f = BC1; f <= BC7; f++) {
    const Spec s = whole((Spec){.fmt = f, .way = w, .w = sizes[i].w, .h = sizes[i].h, .slices = sizes[i].slices, .use = R | V});
    const Study r = study(s, f == BC1 || f == BC7);
    print_study(&s, &r);
    if (r.learned) {
      base_fp[w][i][f] = r.fp;
      if (f == BC4) printf(", %s BC1", r.fp == base_fp[w][i][BC1] ? "same as" : "NOT as");
      if (f == BC5 || f == BC7) printf(", %s BC3", r.fp == base_fp[w][i][BC3] ? "same as" : "NOT as");
      printf("\n");
      right[w][n[w]] = r.rules;
      snprintf(what[w][n[w]++], sizeof what[0][0], "%s %ux%ux%u", fmts[f].name, s.w, s.h, s.slices);
    }
    sum[w].shapes++; sum[w].unlearned += !r.learned; sum[w].differ += r.learned && !r.same_place; sum[w].wrong += r.copied.n || r.sampled.n;
  }
  for (int w = 0; w < WAYS; w++) {
    int best = 0, most = -1;
    for (int v = 0; v < RULES; v++) { int k = 0; for (int i = 0; i < n[w]; i++) k += right[w][i] >> v & 1; if (k > most) most = k, best = v; }
    printf("RULE %s: right for %d of %d shapes: ", way_name[w], most, n[w]);
    rule_text(best);
    printf("; not for:");
    for (int i = 0; i < n[w]; i++) if (!(right[w][i] >> best & 1)) printf(" [%s]", what[w][i]);
    printf("\n");
  }
}

// cost: pieces of 16 KiB (one tile), converted from mode 27 with 64 KiB blocks. Four pieces share a 64 KiB block, so that 4,096 fit; the textures are
// arrays of 1,024 slices.
enum { SL = 1024, PIECES = 4 * SL, F_COPY1 = 0, F_CONVERT, F_SPARSE, F_PLACED, F_DIR_PLACED, F_DIR_SPARSE, F_DIR_TABLE, F_SPARSE_EACH, F_PLACED_EACH, F_DIR_EACH, F_DIR_SP_EACH, FORMS };
static const char *const form_name[FORMS] = {"copy alone, placed", "convert alone", "convert + copy, sparse", "convert + copy, placed", "DIRECT placed", "DIRECT sparse",
  "direct placed, table", "conv + copy sparse, each", "conv + copy placed, each", "direct placed, each", "direct sparse, each"};
typedef struct { GpuConvertJob job; uint64_t rows, title; uint32_t tg_end, tg_w, quad, pad; } Item;   // BatchItem of the engine's shader
_Static_assert(sizeof(Item) == 96, "Item");
typedef struct { uint32_t ox[8], oy[8], b, pad[3]; } Order;
static const struct { int mode, d3, samples, e; uint32_t axis[3][12]; } equation[] = {
#define EQ(mode, d3, samples, e, ...) {mode, d3, samples, e, {__VA_ARGS__}},
#include "../../src/tex/tex_equations.inc"
#undef EQ
};
static Place cost_p[WAYS];
static id<MTLBuffer> title, scratch, items, header, order_buf;
static Spec cost_s;
static uint32_t pw, groups, in_block[64][128];   // a piece is pw x 32 blocks

static void cost_copies(id<MTL4ComputeCommandEncoder> e, const Place *p, uint32_t n) {
  const uint32_t b = fmts[cost_s.fmt].b;
  for (uint32_t i = 0; i < n; i++)
    [e copyFromBuffer:scratch sourceOffset:(uint64_t)i * TILE sourceBytesPerRow:pw * b sourceBytesPerImage:TILE sourceSize:MTLSizeMake(pw * 4, 128, 1)
            toTexture:p->tex[i / SL] destinationSlice:i % SL destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
}
static void cost_dispatch(id<MTL4ComputeCommandEncoder> e, int kind, uint32_t n, int each) {   // kind 0: convert, 1 and 2: direct, placed and sparse
  const uint64_t it = items.gpuAddress + (uint64_t)(kind + (each ? 3 : 0)) * PIECES * sizeof(Item);
  [e setComputePipelineState:kind ? sh_direct : sh_convert]; [e setArgumentTable:q0.table];
  [q0.table setAddress:header.gpuAddress + (each ? 256 : 0) atIndex:0]; [q0.table setAddress:order_buf.gpuAddress atIndex:2];
  for (uint32_t i = 0; i < (each ? n : 1); i++) {
    [q0.table setAddress:it + i * sizeof(Item) atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake(each ? groups : n * groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  }
}
static double cost_run(int f, uint32_t n, double *cpu) {
  uint32_t *h = header.contents;           // the GPU is idle
  h[0] = n; h[1] = h[2] = n * groups; h[3] = f == F_DIR_TABLE;
  h[64] = 1; h[65] = h[66] = groups; h[67] = 0;
  const int each = f >= F_SPARSE_EACH, sparse = f == F_SPARSE || f == F_DIR_SPARSE || f == F_SPARSE_EACH || f == F_DIR_SP_EACH;
  const int direct = f == F_DIR_PLACED || f == F_DIR_SPARSE || f == F_DIR_TABLE || f == F_DIR_EACH || f == F_DIR_SP_EACH;
  const double t = run(^(id<MTL4ComputeCommandEncoder> e) {
    if (f != F_COPY1) cost_dispatch(e, direct ? 1 + sparse : 0, n, each);
    if (!direct && f != F_CONVERT) { if (f != F_COPY1) barrier(e, MTLStageDispatch, MTLStageBlit, MTL4VisibilityOptionDevice); cost_copies(e, &cost_p[sparse], n); }
    [e barrierAfterStages:MTLStageDispatch | MTLStageBlit beforeQueueStages:MTLStageDispatch | MTLStageFragment visibilityOptions:FULL];   // the one barrier before the draws
  });
  if (cpu) *cpu = q0.cpu;
  return t;
}
static uint32_t cost_wrong(int sparse) {   // pieces in the textures that are not what the CPU converts
  const uint32_t b = fmts[cost_s.fmt].b;
  uint32_t wrong = 0;
  for (int a = 0; a < 4; a++) {
    run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, &cost_s, cost_p[sparse].tex[a], back, 1); });
    for (uint32_t s = 0; s < SL; s++) {
      const uint32_t i = (uint32_t)a * SL + s, x0 = (i & 1) * pw, y0 = (i >> 1 & 1) * 32;
      const uint8_t *got = (uint8_t *)back.contents + (uint64_t)s * TILE, *from = (uint8_t *)title.contents + (uint64_t)(i / 4) * 65536;
      int same = 1;
      for (uint32_t y = 0; y < 32 && same; y++) for (uint32_t x = 0; x < pw && same; x++) same = !memcmp(got + (y * pw + x) * b, from + in_block[y + y0][x + x0], b);
      wrong += !same;
    }
  }
  return wrong;
}
static void cost_format(int fmt) {
  const uint32_t b = fmts[fmt].b, lb = lg(b);
  uint32_t n, tw;
  int can[WAYS] = {0}, masks = 1;
  pw = b == 8 ? 64 : 32; groups = pw / 16 * 2;
  int eq = -1;
  for (int i = 0; i < (int)(sizeof equation / sizeof *equation); i++) if (equation[i].mode == 27 && !equation[i].d3 && !equation[i].samples && equation[i].e == (int)lb) eq = i;
  if (eq < 0) give_up("no equation for the game's layout");
  for (uint32_t y = 0; y < 64; y++) for (uint32_t x = 0; x < 2 * pw; x++) {
    uint32_t v = 0;
    for (int i = 0; i < 12; i++) v ^= (x >> i & 1 ? equation[eq].axis[0][i] : 0) ^ (y >> i & 1 ? equation[eq].axis[1][i] : 0);
    if (v + b > 65536) give_up("the game's layout leaves its block");
    in_block[y][x] = v;
  }
  Item *it = items.contents;
  Order *o = order_buf.contents;
  uint16_t *table = (uint16_t *)((uint8_t *)order_buf.contents + 256);
  memset(it, 0, items.length); memset(o, 0, sizeof *o);
  o->b = b;
  for (int w = 0; w < WAYS; w++) {
    cost_s = (Spec){.fmt = fmt, .way = w, .w = pw * 4, .h = 128, .mips = 1, .slices = SL, .use = R | V};
    n = cut(&cost_s);
    if (!make(&cost_s, 4, &cost_p[w])) { printf("%s %s: refused by Metal\n", fmts[fmt].name, way_name[w]); give_up("the cost cannot be measured"); }
    can[w] = learn(&cost_s, &cost_p[w], 0, n, map_a, &tw) == n && !tw;
    for (uint32_t s = 0; s < SL && can[w]; s++) for (uint32_t k = 0; k < TILE / b && can[w]; k++) {   // every slice: one whole tile, all in the same order
      const uint32_t in = map_a[s * (TILE / b) + k] - map_a[s * (TILE / b)];
      if (!w && !s) table[k] = (uint16_t)in;
      can[w] = map_a[s * (TILE / b)] % TILE == 0 && in < TILE && in == table[k];
    }
    if (!can[w]) printf("%s %s: a piece is not one tile, or not in the order of the placed ones; its direct forms are left out\n", fmts[fmt].name, way_name[w]);
    for (uint32_t i = 0; i < PIECES; i++) for (int each = 0; each < 2; each++) {
      const uint64_t to = can[w] ? phys(&cost_p[w], (int)(i / SL), map_a[i % SL * (TILE / b)]) : 0;
      if (to % TILE || to + TILE > cost_p[w].alias.length - GUARD) give_up("a piece outside of the heap");
      Item x = {.job = {.kernel = lb, .bytes = 65536, .param = {(uint32_t)eq | 16u << 8 | (b == 8 ? 7u : 6u) << 13 | 6u << 18, 1, 0, 0, 0, 1 | 1 << 4,
                (i & 1) * pw | (i >> 1 & 1) * 32 << 16, pw | 32u << 16}},
                .rows = cost_p[w].alias.gpuAddress + to, .title = title.gpuAddress + (uint64_t)(i / 4) * 65536, .tg_end = each ? groups : (i + 1) * groups, .tg_w = pw / 16, .quad = 1};
      it[(1 + w + each * 3) * PIECES + (int)i] = x;
      if (w) continue;
      x.rows = scratch.gpuAddress + (uint64_t)i * TILE;
      it[each * 3 * PIECES + (int)i] = x;
    }
  }
  for (uint32_t i = 0; 1u << i < pw; i++) o->ox[i] = table[1u << i];
  for (uint32_t i = 0; 1u << i < 32; i++) o->oy[i] = table[pw << i];
  for (uint32_t k = 0; k < TILE / b; k++) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < 6; i++) v ^= (k % pw >> i & 1 ? o->ox[i] : 0) ^ (k / pw >> i & 1 ? o->oy[i] : 0);
    masks &= v == table[k];
  }
  if (!masks) { printf("%s: the order in a tile is not a sum of one value for each bit of x and y; only the table form is run\n", fmts[fmt].name); can[SPARSE] = 0; }

  int on[FORMS];
  for (int f = 0; f < FORMS; f++) on[f] = f == F_DIR_TABLE ? can[PLACED] : f == F_DIR_PLACED || f == F_DIR_EACH ? can[PLACED] && masks : f == F_DIR_SPARSE || f == F_DIR_SP_EACH ? can[SPARSE] : 1;
  for (int f = 0; f < FORMS; f++) {        // small first; then all bytes, over other contents
    if (!on[f]) continue;
    for (uint32_t m = 1; m < PIECES; m *= 16) cost_run(f, m, NULL);
    const int sparse = f == F_SPARSE || f == F_DIR_SPARSE || f == F_SPARSE_EACH || f == F_DIR_SP_EACH;
    if (f == F_COPY1 || f == F_CONVERT) continue;
    pattern(n, b);
    for (int a = 0; a < 4; a++) run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, &cost_s, cost_p[sparse].tex[a], pat, 0); });
    if (f == F_SPARSE) CHECK(cost_wrong(1) == PIECES, "cost: the check cannot tell the contents apart");
    cost_run(f, PIECES, NULL);
    const uint32_t wrong = cost_wrong(sparse);
    const int direct = f == F_DIR_PLACED || f == F_DIR_SPARSE || f == F_DIR_TABLE || f == F_DIR_EACH || f == F_DIR_SP_EACH;
    if (direct) { if (wrong) { sum[sparse].wrong++; printf("%s %s: %u of %d pieces have other bytes\n", fmts[fmt].name, form_name[f], wrong, PIECES); } }
    else CHECK(!wrong, "%s %s: %u pieces have other bytes", fmts[fmt].name, form_name[f], wrong);
  }
  static double t[FORMS][2][ROUNDS], c[FORMS][2][ROUNDS], one[ROUNDS];
  int rounds = 0;
  for (; rounds < ROUNDS && !(rounds > 4 && now_us() >= part_end); rounds++) {
    one[rounds] = cost_run(F_COPY1, 1, NULL);
    for (int i = 0; i < FORMS; i++) for (int k = 0; k < 2; k++) { const int f = (i * 7 + rounds * 3) % FORMS; if (on[f]) t[f][k][rounds] = cost_run(f, k ? PIECES : 256, &c[f][k][rounds]); }
  }
  const double base = sorted(one, rounds, 50);
  printf("%s, %d rounds; GPU us per piece without the %.1f us of a command buffer with one copied piece; CPU us per piece to encode\n", fmts[fmt].name, rounds, base);
  printf("%-26s | %8s %8s %8s %8s | %8s %8s %8s %8s\n", "form", "256", "10%", "90%", "CPU", "4,096", "10%", "90%", "CPU");
  for (int f = 0; f < FORMS; f++) {
    if (!on[f]) continue;
    printf("%-26s", form_name[f]);
    for (int k = 0; k < 2; k++) {
      const double m = k ? PIECES : 256, mid = (sorted(t[f][k], rounds, 50) - base) / m;
      printf(" | %8.3f %8.3f %8.3f %8.3f", mid, (sorted(t[f][k], rounds, 10) - base) / m, (sorted(t[f][k], rounds, 90) - base) / m, sorted(c[f][k], rounds, 50) / m);
      if (k && f == F_DIR_PLACED) sum[PLACED].us = MAX(sum[PLACED].us, mid);
      if (k && f == F_DIR_SPARSE) sum[SPARSE].us = MAX(sum[SPARSE].us, mid);
    }
    printf("\n");
  }
  for (int w = 0; w < WAYS; w++) drop(&cost_p[w]);
}
static void part_cost(void) {
  part("cost of 16 KiB pieces (copy_cost2.out: convert + copy, sparse 2.47; convert alone 0.11)", 14);
  title = new_buffer(PIECES / 4 * 65536, MTLResourceStorageModeShared); scratch = new_buffer(PIECES * TILE, MTLResourceStorageModePrivate);
  items = new_buffer(6 * PIECES * sizeof(Item), MTLResourceStorageModeShared); header = new_buffer(512, MTLResourceStorageModeShared); order_buf = new_buffer(256 + 4096, MTLResourceStorageModeShared);
  list_now();
  uint64_t x = 0xD1B54A32D192ED03ull, *p = title.contents;
  for (uint64_t i = 0; i < title.length / 8; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; p[i] = x; }
  for (int f = 0; f < 2 && !late(); f++) @autoreleasepool { cost_format(f ? BC1 : BC7); }
  unlist(title); unlist(scratch); unlist(items); unlist(header); unlist(order_buf);
  [set commit];
  title = scratch = items = header = order_buf = nil;
}

// what the order depends on
static void part_variants(void) {
  part("variants: does the order change with usage, storage, optimisation, number of mips? Lossless, and uncompressed twins", 6);
  printf("left out: ShaderWrite on BC formats (not writable; Metal may abort), shared storage and allowGPUOptimizedContents = NO for sparse (may abort)\n");
  static const struct { const char *name; uint32_t use; int no_opt, shared, one_mip; } var[] = {
    {"R + view (base)", R | V, 0, 0, 0}, {"R alone", R, 0, 0, 0}, {"no GPU optimisation", R | V, 1, 0, 0}, {"shared storage", R | V, 0, 1, 0}, {"one mip", R | V, 0, 0, 1}};
  static uint32_t *first;
  first = malloc(MAXB * sizeof *first);
  if (!first) give_up("no memory");
  for (int w = 0; w < WAYS; w++) for (int k = 0; k < 6 && !late(); k++) {
    const uint32_t sz[3][2] = {{64, 64}, {300, 200}, {1024, 1024}};
    uint32_t n = 0;
    for (int i = 0; i < 5; i++) {
      if (w == SPARSE && (var[i].no_opt || var[i].shared)) continue;
      const Spec s = whole((Spec){.fmt = k & 1 ? BC7 : BC1, .way = w, .w = sz[k / 2][0], .h = sz[k / 2][1], .slices = 1, .mips = var[i].one_mip, .use = var[i].use, .no_opt = var[i].no_opt, .shared = var[i].shared});
      const Study r = study(s, 0);
      print_study(&s, &r);
      if (!r.made || !r.learned) continue;
      if (!i) { n = r.n; memcpy(first, map_a, (size_t)n * 4); }
      printf(" | %s: %s\n", var[i].name, !n ? "no base" : memcmp(first, map_a, (size_t)MIN(n, r.n) * 4) ? "ANOTHER ORDER" : "as the base");
      if (r.copied.n || r.sampled.n) sum[w].wrong++;
      if (!r.same_place) sum[w].differ++;
    }
  }
  printf("lossless: Apple's page says never for BC, and for others only without view and write usage. RGBA8, only reported:\n");
  static const struct { const char *name; uint32_t use; int no_opt; } rgba[] = {{"R alone", R, 0}, {"R + view", R | V, 0}, {"R + write", R | W, 0}, {"R, no GPU optimisation", R, 1}};
  for (int i = 0; i < 4 && !late(); i++) {
    const Spec s = whole((Spec){.fmt = RGBA8, .way = PLACED, .w = 256, .h = 256, .slices = 1, .use = rgba[i].use, .no_opt = rgba[i].no_opt});
    const Study r = study(s, 0);
    print_study(&s, &r);
    printf(" | %s\n", rgba[i].name);
  }
  printf("twins: does an uncompressed texture with a texel for every block have the order of the BC texture? (then a shader could write it with texture writes)\n");
  for (int w = 0; w < WAYS; w++) for (int k = 0; k < 4 && !late(); k++) {
    const uint32_t width = k & 1 ? 2048 : 256, height = k & 1 ? 512 : 256;
    const Spec s = whole((Spec){.fmt = k & 2 ? BC7 : BC1, .way = w, .w = width, .h = height, .slices = 1, .use = R | V});
    const Study r = study(s, 0);
    if (!r.learned) continue;
    memcpy(first, map_a, (size_t)r.n * 4);
    for (int u = 0; u < 3; u++) {
      const Spec t = whole((Spec){.fmt = k & 2 ? RGBA32UI : RG32UI, .way = w, .w = width / 4, .h = height / 4, .slices = 1, .use = u == 0 ? R | V : u == 1 ? R | W : R});
      const Study x = study(t, 0);
      print_study(&t, &x);
      if (x.learned) printf(" | twin of %s, %s: %s\n", fmts[s.fmt].name, u == 0 ? "R + view" : u == 1 ? "R + write" : "R", memcmp(first, map_a, (size_t)MIN(r.n, x.n) * 4) ? "ANOTHER ORDER" : "the same order");
    }
  }
  free(first);
}

// which barrier is needed between the write through the buffer and the read through the texture
static void part_barriers(void) {
  part("barriers: blocks sampled with old contents after a direct fill in the same encoder, sum of 20 tries", 5);
  static const struct { const char *name; int on; MTL4VisibilityOptions v; } kind[] = {
    {"none", 0, 0}, {"order only (None)", 1, MTL4VisibilityOptionNone}, {"Device", 1, MTL4VisibilityOptionDevice}, {"ResourceAlias", 1, MTL4VisibilityOptionResourceAlias}, {"Device + ResourceAlias", 1, FULL}};
  for (int w = 0; w < WAYS; w++) for (int big = 0; big < 2 && !late(); big++) @autoreleasepool {
    const Spec s = {.fmt = BC7, .way = w, .w = big ? 2048 : 128, .h = big ? 2048 : 128, .mips = 1, .slices = 1, .use = R | V};
    const uint32_t n = cut(&s);
    uint32_t tw;
    Place p = {0};
    if (!make(&s, 1, &p) || learn(&s, &p, 0, n, map_a, &tw) != n) { printf("%s: not learned\n", way_name[w]); drop(&p); continue; }
    id<MTLTexture> ref = own(&s, n);
    addresses(&p, 0, map_a, n, 16);
    scatter_slot(&p, &s, n, S_ALL, 0); compare_slots(&s, 0);
    printf("%-6s %4u:", way_name[w], s.w);
    for (int k = 0; k < 5; k++) {
      uint64_t wrong = 0, before = 0;
      int tries = 0;
      for (int r = 0; r < 20; r++) {
        clear(0); clear(1);
        run(^(id<MTL4ComputeCommandEncoder> e) {   // old contents, sampled once so that they are in the texture cache; new contents; sampled again
          scatter(&q0, e, pat, &p, S_ALL);
          barrier(e, MTLStageDispatch, MTLStageDispatch, FULL);
          compare(&q0, e, &s, p.tex[0], ref, 1);
          barrier(e, MTLStageDispatch, MTLStageDispatch, MTL4VisibilityOptionNone);
          scatter(&q0, e, rnd, &p, S_ALL);
          if (kind[k].on) barrier(e, MTLStageDispatch, MTLStageDispatch, kind[k].v);
          compare(&q0, e, &s, p.tex[0], ref, 0);
        });
        wrong += result(0)[0]; tries += result(0)[0] != 0; before += result(1)[0];
      }
      printf("  %s %llu (%d tries)", kind[k].name, wrong, tries);
      CHECK(before > 20ull * n * 9 / 10, "barriers: the old contents were not seen before the fill (%llu of %llu)", before, 20ull * n);
      if (k == 4 && wrong) sum[w].wrong++;
    }
    const Wrong c = copied_wrong(&s, p.tex[0], n);
    printf("; at the end %u wrong\n", c.n);
    unlist(ref);
    drop(&p);
  }
  printf("a zero without a barrier does not prove that none is needed; compute sampling only, no fragment stage\n");
}

// a second queue samples the even tiles while the first writes the odd ones, checkerboard
static void part_queues(void) {
  part("queues: queue 1 writes the odd tiles of a BC7 2048x2048, queue 2 samples the even ones at the same time", 6);
  for (int w = 0; w < WAYS && !late(); w++) @autoreleasepool {
    const Spec s = {.fmt = BC7, .way = w, .w = 2048, .h = 2048, .mips = 1, .slices = 1, .use = R | V};
    const uint32_t n = cut(&s);
    uint32_t tw;
    Place p = {0};
    if (!make(&s, 1, &p) || learn(&s, &p, 0, n, map_a, &tw) != n) { printf("%s: not learned\n", way_name[w]); drop(&p); continue; }
    id<MTLTexture> ref = own(&s, n);
    fill_direct(&s, &p, 0, map_a, n, UINT32_MAX);
    scatter_slot(&p, &s, n, S_ODD, 2);
    compare_slots(&s, 1);                                                      // parity 1: even tiles
    uint64_t even = 0;
    double both = 0, writing = 0;
    int r = 0;
    for (; r < 20 && now_us() < part_end; r++) {
      clear(2);
      send(&q1, ^(id<MTL4ComputeCommandEncoder> e) { for (int i = 0; i < 16; i++) compare(&q1, e, &s, p.tex[0], ref, 2); });
      send(&q0, ^(id<MTL4ComputeCommandEncoder> e) {
        for (int i = 0; i < 16; i++) { scatter(&q0, e, i & 1 ? rnd : pat, &p, S_ODD); barrier(e, MTLStageDispatch, MTLStageDispatch, FULL); }
      });
      wait_for(&q0); wait_for(&q1);                                            // both, before anything is looked at, written or freed
      look_at(&q0); look_at(&q1);
      even += result(2)[0];
      writing += q0.t1 - q0.t0;
      both += MAX(0, MIN(q0.t1, q1.t1) - MAX(q0.t0, q1.t0));
    }
    const Wrong c = copied_wrong(&s, p.tex[0], n), m = sampled_wrong(&s, p.tex[0], ref);
    printf("%s: %d rounds of 16 writes and 16 comparisons, %.1f of %.1f ms of writing at the same time as sampling; wrong blocks in even tiles %llu; all blocks at the end %u copied %u sampled\n",
           way_name[w], r, both / 1e3, writing / 1e3, even, c.n, m.n);
    CHECK(both > 0, "queues: the two never ran at the same time, so this shows nothing");
    if (even || c.n || m.n) sum[w].wrong++;
    unlist(ref);
    drop(&p);
  }
}

// sampling speed, same contents
static void part_sampling(void) {
  part("sampling: BC7 2048x2048x4 with mips, same contents; time against the placed one filled by copies (line: sparse at most 2% slower)", 9);
  enum { CASES = 6, TRIES = 21 };
  static const char *const name[CASES] = {"placed, copied", "placed, copied, again", "own, copied", "placed, direct", "sparse, copied", "sparse, direct"};
  Spec s = whole((Spec){.fmt = BC7, .w = 2048, .h = 2048, .slices = 4, .use = R | V});
  const uint32_t n = cut(&s);
  @autoreleasepool {
    Place p[WAYS] = {{0}, {0}};
    id<MTLTexture> ref = own(&s, n), t[CASES] = {nil, nil, ref, nil, nil, nil};
    for (int w = 0; w < WAYS; w++) {       // place 0 filled by copies, place 1 directly; the tiles of the sparse place 1 are scattered
      uint32_t tw;
      s.way = w;
      if (!make(&s, 2, &p[w])) { printf("%s: refused by Metal\n", way_name[w]); continue; }
      const int ok = learn(&s, &p[w], 0, n, map_a, &tw) == n;
      id<MTLTexture> by_copy = p[w].tex[0];
      run(^(id<MTL4ComputeCommandEncoder> e) { copies(e, &s, by_copy, rnd, 0); });
      t[w ? 4 : 0] = by_copy;
      if (ok) { fill_direct(&s, &p[w], 1, map_a, n, UINT32_MAX); t[w ? 5 : 3] = p[w].tex[1]; }
      for (int i = 0; i < 1 + ok; i++) { const Wrong c = sampled_wrong(&s, p[w].tex[i], ref); if (i && c.n) sum[w].wrong++; else CHECK(!c.n, "sampling: %s has %u other blocks", way_name[w], c.n); }
    }
    t[1] = t[0];
    for (int far = 0; far < 2 && t[0]; far++) {
      static double v[CASES][TRIES], ratio[TRIES];
      int tries = 0;
      for (int r = -1; r < TRIES && !(r > 6 && now_us() >= part_end); r++) {   // -1: small, not counted
        for (int i = 0; i < CASES; i++) {
          const int c = (i + r + 1) % CASES;
          if (!t[c]) continue;
          id<MTLTexture> x = t[c];
          *slot(0) = (P){.n = 1, .parity = (uint32_t)far};
          const double us = run(^(id<MTL4ComputeCommandEncoder> e) {
            [e setComputePipelineState:sh_look]; [e setArgumentTable:q0.table];
            [q0.table setTexture:x.gpuResourceID atIndex:0];
            [q0.table setAddress:par.gpuAddress atIndex:0]; [q0.table setAddress:res.gpuAddress + 4 * 256 atIndex:1];
            [e dispatchThreads:r < 0 ? MTLSizeMake(64, 64, 1) : MTLSizeMake(2048, 1024, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          });
          if (r >= 0) v[c][r] = us;
        }
        tries = r + 1;
      }
      printf("%s\n", far ? "scattered, all levels:" : "side by side, level 0:");
      for (int c = 0; c < CASES; c++) {
        if (!t[c]) continue;
        for (int r = 0; r < tries; r++) ratio[r] = v[c][r] / v[0][r];
        const double mid = sorted(ratio, tries, 50);
        printf("  %-22s %6.3f of placed (10%% %.3f, 90%% %.3f)\n", name[c], mid, ratio[(tries - 1) / 10], ratio[(tries - 1) * 9 / 10]);
        if (c == 4) printf("  SPARSE LINE: %s\n", mid <= 1.02 ? "held" : "NOT held");
      }
      for (int c = 0; c < CASES; c++) if (t[c]) { double *x = v[c]; const double mid = sorted(x, tries, 50); printf("  %s %.0f us;", name[c], mid); }
      printf("\n");
    }
    for (int c = 0; c < CASES; c++) t[c] = nil;
    unlist(ref);
    for (int w = 0; w < WAYS; w++) drop(&p[w]);
  }
}

// shaders. The engine's source comes first: Eq, equations[], swiz_*, BatchItem and tex_convert_batch are its own.
static NSString *const kSrc = @"\n"
"struct P { uint n, limit, b, tw, th, wb, parity, first, w, h, mip, slice; };\n"
"struct Order { uint ox[8], oy[8]; uint b, p0, p1, p2; };\n"
"constexpr sampler near(coord::normalized, address::clamp_to_edge, filter::nearest, mip_filter::nearest);\n"
"constexpr sampler smooth(coord::normalized, address::repeat, filter::linear, mip_filter::nearest);\n"
"static bool left_out(constant P &p, uint i) { return i >= p.n || (p.parity && ((((i % p.wb) / p.tw + (i / p.wb) / p.th) & 1u) + 1u) != p.parity); }\n"
"kernel void scatter(device const uint *to [[buffer(0)]], device const uchar *from [[buffer(1)]], device uchar *heap [[buffer(2)]], constant P &p [[buffer(3)]], uint i [[thread_position_in_grid]]) {\n"
"  if (left_out(p, i)) return;\n"
"  const uint o = min(to[i], p.limit) & ~(p.b - 1u);\n"
"  device const uchar *s = from + ulong(i) * p.b;\n"
"  if (p.b == 16u) *(device uint4 *)(heap + o) = *(device const uint4 *)s;\n"
"  else if (p.b == 8u) *(device uint2 *)(heap + o) = *(device const uint2 *)s;\n"
"  else *(device uint *)(heap + o) = *(device const uint *)s;\n"
"}\n"
"#define CMP(NAME, TEX, SLICE) \\\n"
"kernel void NAME(TEX a [[texture(0)]], TEX b [[texture(1)]], constant P &p [[buffer(0)]], device atomic_uint *r [[buffer(1)]], uint i [[thread_position_in_grid]]) { \\\n"
"  if (left_out(p, i)) return; \\\n"
"  bool same = true; \\\n"
"  for (uint k = 0u; k < 16u; ++k) { \\\n"
"    const uint2 t = uint2(i % p.wb, i / p.wb) * p.b + min(uint2(k & 3u, k >> 2), uint2(p.b - 1u)); \\\n"
"    if (t.x >= p.w || t.y >= p.h) continue; \\\n"
"    const float2 at = (float2(t) + 0.5f) / float2(p.w, p.h); \\\n"
"    same = same && all(as_type<uint4>(a.sample(near, at SLICE, level(float(p.mip)))) == as_type<uint4>(b.sample(near, at SLICE, level(float(p.mip))))); \\\n"
"  } \\\n"
"  if (!same) { atomic_fetch_add_explicit(&r[0], 1u, memory_order_relaxed); atomic_fetch_min_explicit(&r[1], p.first + i, memory_order_relaxed); } \\\n"
"}\n"
"#define COMMA ,\n"
"CMP(cmp, texture2d<float>, )\n"
"CMP(cmp_arr, texture2d_array<float>, COMMA p.slice)\n"
"kernel void look(texture2d_array<float> t [[texture(0)]], constant P &p [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  float4 s = 0.0f;\n"
"  for (uint k = 0u; k < 8u; ++k) {\n"
"    uint h = (g.y * 2048u + g.x) * 8u + k;\n"
"    h = (h ^ (h >> 15)) * 0x2c1b3c6du; h = (h ^ (h >> 12)) * 0x297a2d39u; h ^= h >> 15;\n"
"    const float2 at = p.parity ? float2(h & 0xffffu, h >> 16) / 65536.0f : (float2(g) + 0.3f + float(k >> 2) * float2(0.0f, 1024.0f)) / 2048.0f;\n"
"    s += t.sample(smooth, at, k & 3u, level(p.parity ? float((h >> 7) & 3u) : 0.0f));\n"
"  }\n"
"  if (s.x < 0.0f) o[0] = s;\n"      // never; without it the compiler could leave the sampling out
"}\n"
// The aligned 16x16 path of tex_convert_batch, with the texture's own order for the target. rows is the start of a 16 KiB tile.
"kernel void direct(constant uint4 &hdr [[buffer(0)]], constant BatchItem *items [[buffer(1)]], constant Order &o [[buffer(2)]], uint2 tg [[threadgroup_position_in_grid]], uint2 tid [[thread_position_in_threadgroup]]) {\n"
"  if (tg.x >= hdr.z) return;\n"
"  uint lo = 0u, hi = hdr.x;\n"
"  for (uint turn = 0u; turn < 14u && lo < hi; ++turn) { const uint mid = (lo + hi) >> 1; if (items[mid].tg_end <= tg.x) lo = mid + 1u; else hi = mid; }\n"
"  if (lo < hi || lo >= hdr.x) return;\n"
"  constant BatchItem &it = items[lo];\n"
"  const uint mine = tg.x - (lo ? items[lo - 1u].tg_end : 0u), w = it.j.p[7] & 65535u, row = mine / it.tg_w;\n"
"  const uint2 g = (uint2(mine - row * it.tg_w, row) << 4) + tid, s = g + uint2(it.j.p[6] & 65535u, it.j.p[6] >> 16);\n"
"  const uint p0 = it.j.p[0], log2 = (p0 >> 8) & 31u, bw = (p0 >> 13) & 31u, bh = (p0 >> 18) & 15u;\n"
"  constant Eq &e = equations[p0 & 255u];\n"
"  const ulong tile = ((ulong(s.y >> bh) * it.j.p[1]) + (s.x >> bw)) << log2;\n"
"  const uint first = swiz_xy(e, s.x, s.y, log2);\n"
"  constant ushort *table = (constant ushort *)((constant uchar *)&o + 256);\n"
"  uint to = 0u;\n"
"  #pragma unroll\n"
"  for (uint i = 0u; i < 6u; ++i) to ^= ((g.x >> i) & 1u ? o.ox[i] : 0u) ^ ((g.y >> i) & 1u ? o.oy[i] : 0u);\n"
"  #pragma unroll\n"
"  for (uint q = 0u; q < 4u; ++q) {\n"
"    const uint dx = (q & 1u) << 3, dy = (q & 2u) << 2;\n"
"    const ulong at = tile + (first ^ (dx ? e.ax[3] : 0u) ^ (dy ? e.ay[3] : 0u));\n"
"    uint d = hdr.w ? uint(table[min((g.y + dy) * w + g.x + dx, 2047u)]) : to ^ (dx ? o.ox[3] : 0u) ^ (dy ? o.oy[3] : 0u);\n"
"    d = d & 16383u & ~(o.b - 1u);\n"
"    if (at >= it.j.bytes) continue;\n"
"    if (o.b == 8u) *(device uint2 *)(it.rows + d) = *(device uint2 *)(it.title + at);\n"
"    else *(device uint4 *)(it.rows + d) = *(device uint4 *)(it.title + at);\n"
"  }\n"
"}\n";
static NSString *shader_source(void) {     // the engine's one loop without a constant count (its search for the item) gets one: 14 turns are enough for 8,192 items
  NSMutableString *s = [NSMutableString stringWithUTF8String:texKernelSource()];
  NSString *const swap[2][2] = {{@"  while (lo < hi) {", @"  for (uint turn = 0u; turn < 14u && lo < hi; ++turn) {"}, {@"  if (lo >= hdr.x) return;", @"  if (lo < hi || lo >= hdr.x) return;"}};
  for (int i = 0; i < 2; i++) if ([s replaceOccurrencesOfString:swap[i][0] withString:swap[i][1] options:NSLiteralSearch range:NSMakeRange(0, s.length)] != 1) return nil;
  if ([s rangeOfString:@"while"].location != NSNotFound) return nil;
  [s appendString:kSrc];
  return s;
}
static id<MTLComputePipelineState> pipeline(id<MTLLibrary> lib, NSString *name) {
  NSError *err = nil;
  id<MTLFunction> f = [lib newFunctionWithName:name];
  id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
  if (!p || p.maxTotalThreadsPerThreadgroup < 64) { printf("%s: %s\n", name.UTF8String, err.description.UTF8String); give_up("no shader"); }
  list(p);
  return p;
}
static int open_queue(Queue *q) {
  MTL4ArgumentTableDescriptor *t = [MTL4ArgumentTableDescriptor new];
  t.maxBufferBindCount = 4; t.maxTextureBindCount = 2;
  q->q = [dev newMTL4CommandQueue]; q->al = [dev newCommandAllocator]; q->cb = [dev newCommandBuffer]; q->done = [dev newSharedEvent];
  q->table = [dev newArgumentTableWithDescriptor:t error:nil]; q->told = dispatch_semaphore_create(0);
  if (!q->q || !q->al || !q->cb || !q->done || !q->table) return 0;
  [q->q addResidencySet:set];
  return 1;
}
static int run_neg(void) {
  part("neg: one wrong entry in the order", 20);
  for (int w = 0; w < WAYS; w++) for (int k = 0; k < 6 && !late(); k++) {
    const uint32_t sz[3][2] = {{64, 64}, {300, 200}, {1024, 1024}};
    const Spec s = whole((Spec){.fmt = k & 1 ? BC7 : BC1, .way = w, .w = sz[k / 2][0], .h = sz[k / 2][1], .slices = 1, .use = R | V});
    const Study r = study(s, 0);
    print_study(&s, &r);
    if (!r.learned) { if (w == PLACED) CHECK(0, "neg: a placed texture was not learned"); continue; }
    printf(" | the fault is block %u\n", r.n / 2);
    tested++;
    caught += r.copied.n == 1 && r.copied.first == r.n / 2 && r.sampled.n == 1 && r.sampled.first == r.n / 2;
  }
  printf("NEG: %d of %d faults found, each as exactly one block by both checks%s\n", caught, tested, bad ? "; something else FAILED" : "");
  return !bad && tested >= 6 && caught == tested ? 1 : 3;
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (argc > 2 || (argc == 2 && !neg)) { printf("usage: test_direct_fill_gpu [--neg]\n"); return 2; }
  setvbuf(stdout, NULL, _IOLBF, 0);
  const int stop = neg ? 3 : 2;
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { printf("no Metal 4\n"); return stop; }
  memLimitStart(dev, 1536);
  const double t0 = now_us();
  set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
  if (!set || !open_queue(&q0) || !open_queue(&q1)) { printf("no queue\n"); return stop; }
  NSError *err = nil;
  MTLCompileOptions *o = [MTLCompileOptions new];
  o.mathMode = MTLMathModeSafe;            // as the engine
  NSString *src = shader_source();
  id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:o error:&err] : nil;
  if (!lib) { printf("shaders: %s\n", src ? err.description.UTF8String : "the engine's source has changed"); return stop; }
  sh_scatter = pipeline(lib, @"scatter"); sh_cmp = pipeline(lib, @"cmp"); sh_cmp_arr = pipeline(lib, @"cmp_arr"); sh_look = pipeline(lib, @"look");
  sh_convert = pipeline(lib, @"tex_convert_batch"); sh_direct = pipeline(lib, @"direct");
  pat = new_buffer(BUF, MTLResourceStorageModeShared); rnd = new_buffer(BUF, MTLResourceStorageModeShared); back = new_buffer(BUF, MTLResourceStorageModeShared);
  where_buf = new_buffer(MAXB * 4, MTLResourceStorageModeShared); par = new_buffer(SLOTS * 256, MTLResourceStorageModeShared); res = new_buffer(8 * 256, MTLResourceStorageModeShared);
  list_now();
  map_a = malloc(MAXB * sizeof *map_a); map_b = malloc(MAXB * sizeof *map_b);
  if (!map_a || !map_b) give_up("no memory");
  uint64_t x = 0x9E3779B97F4A7C15ull, *r = rnd.contents;
  for (uint64_t i = 0; i < BUF / 8; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; r[i] = x; }
  printf("%s, %s\n", dev.name.UTF8String, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
  if (neg) return run_neg();
  part_learn();
  part_cost();
  main_done = 1;
  part_variants();
  part_barriers();
  part_queues();
  part_sampling();
  drain(&q0); drain(&q1);
  verdict();
  memLimitReport();
  printf("%s, %.1f s\n", bad ? "FAILED (a check of the test itself, or time)" : "RAN THROUGH", (now_us() - t0) / 1e6);
  return bad ? 1 : 0;
} }
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
