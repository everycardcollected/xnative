// Check sparse textures and heap residency directly in Metal 4.
//   a  sampling through a resource ID when only the HEAP is in a residency set: a placement-sparse texture (map, fill,
//      sample, unmap, tiles reused by another texture, remap elsewhere, refill), its sRGB / swizzle / array views, and small
//      textures placed in the heap.
//   b  what bringing in one new 256 MB heap costs: added to the big set, to a set of heaps, or in a set of its own.
//   c  what creating a 256 MB placement heap costs, and its first use.
//   f  one listed array standing in for many textures: a slice each. g: every kind of view of such slices, used, idle, used again;
//      pages and tails that go back alone; the list unchanged. h: one more array on a list as long as the game's.
//   s  the stencil plane of a sparse D32F_S8 needs a mapping of its own.
//   d  bytes of small textures: placed in a heap against 16 KB sparse tiles.
// Correctness and one-off costs, not frame times. --neg: a skipped refill must be reported (exit 1).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { TILE = 16384, HEAP_MB = 256, PTS = 64, MAXROWS = 8192 };
static double ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static uint64_t footprint(void) {
  task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) == KERN_SUCCESS ? i.phys_footprint : 0;
}

typedef struct { uint64_t rid; uint32_t mip, slice; } Row;
static NSString *const kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct R { texture2d<float> t; uint mip, slice; }; struct A { texture2d_array<float> t; uint mip, slice; };\n"
"struct D { depth2d<float> t; uint mip, slice; };\n"
"static float2 at(uint i) { return (float2(float(i & 7u), float(i >> 3)) + 0.5f) / 8.0f; }\n"
"constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest, mip_filter::nearest);\n"
"kernel void s2(device const R *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = r[g.y].t.sample(s, at(g.x), level(float(r[g.y].mip))); }\n"
"kernel void sa(device const A *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = r[g.y].t.sample(s, at(g.x), r[g.y].slice, level(float(r[g.y].mip))); }\n"
"kernel void sd(device const D *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = float4(r[g.y].t.sample(s, at(g.x), level(float(r[g.y].mip)))); }\n"
"struct C { texturecube<float> t; uint mip, slice; }; struct CA { texturecube_array<float> t; uint mip, slice; };\n"
"struct U { texture2d<uint> t; uint mip, slice; }; struct T3 { texture3d<float> t; uint mip, slice; };\n"
"static float3 dir(uint i, uint f) { float2 p = at(i) * 2.0f - 1.0f; return f == 0u ? float3(1, -p.y, -p.x) : f == 1u ? float3(-1, -p.y, p.x) : f == 2u ? float3(p.x, 1, p.y) :\n"
"  f == 3u ? float3(p.x, -1, -p.y) : f == 4u ? float3(p.x, -p.y, 1) : float3(-p.x, -p.y, -1); }\n"
"kernel void sc(device const C *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = r[g.y].t.sample(s, dir(g.x, r[g.y].slice % 6u), level(float(r[g.y].mip))); }\n"
"kernel void sca(device const CA *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = r[g.y].t.sample(s, dir(g.x, r[g.y].slice % 6u), r[g.y].slice / 6u, level(float(r[g.y].mip))); }\n"
"kernel void su(device const U *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  uint m = r[g.y].mip; o[g.y * 64u + g.x] = float4(r[g.y].t.read(uint2(at(g.x) * float2(r[g.y].t.get_width(m), r[g.y].t.get_height(m))), m)); }\n"
"kernel void s3(device const T3 *r [[buffer(0)]], device float4 *o [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
"  o[g.y * 64u + g.x] = r[g.y].t.sample(s, float3(at(g.x), (float(r[g.y].slice) + 0.5f) / 64.0f), level(float(r[g.y].mip))); }\n"
"kernel void wr(texture2d<float, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) {\n"
"  t.write(float4(float((g.x * 7u + g.y * 13u) & 255u), float(g.x & 255u), float(g.y & 255u), 255.0f) / 255.0f, g); }\n";

static id<MTLDevice> dev;
static id<MTL4CommandQueue> q;
static id<MTL4CommandAllocator> al;
static id<MTL4CommandBuffer> cb;
static id<MTL4ArgumentTable> at;
static id<MTLComputePipelineState> ps2, psa, psd, pwr, psc, psca, psu, ps3;
static id<MTLBuffer> rows, out, up;
static id<MTLResidencySet> base;
static int errors;

static BOOL commit(void) {
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  __block NSString *e = nil;
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { if (f.error) e = f.error.description; dispatch_semaphore_signal(sem); }];
  const id<MTL4CommandBuffer> c[1] = {cb};
  [q commit:c count:1 options:o];
  if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
    printf("  no answer from the GPU in 10 s: giving up\n");
    exit(3);
  }
  if (e && errors++ < 1) { NSRange r = [e rangeOfString:@"Caused"]; printf("  first GPU error: %.90s\n", r.length ? [e substringFromIndex:r.location].UTF8String : e.UTF8String); }
  return e == nil;
}
static id<MTL4ComputeCommandEncoder> open_(void) {
  [al reset];
  [cb beginCommandBufferWithAllocator:al];
  id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e barrierAfterQueueStages:MTLStageResourceState | MTLStageBlit | MTLStageDispatch beforeStages:MTLStageBlit | MTLStageDispatch
           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  return e;
}
static BOOL close_(id<MTL4ComputeCommandEncoder> e) { [e endEncoding]; [cb endCommandBuffer]; return commit(); }
static id<MTLResidencySet> new_set(void) {
  MTLResidencySetDescriptor *d = [MTLResidencySetDescriptor new];
  return [dev newResidencySetWithDescriptor:d error:nil];
}
static id<MTLHeap> new_heap(uint64_t bytes) {
  MTLHeapDescriptor *d = [MTLHeapDescriptor new];
  d.type = MTLHeapTypePlacement; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.size = bytes; d.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize16;
  return [dev newHeapWithDescriptor:d];
}

typedef struct { const char *name; MTLPixelFormat f, view; uint32_t bytes, block, w, h, mips, slices; int depth; } Kind;
static MTLTextureDescriptor *desc(const Kind *k, BOOL sparse) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = k->slices > 1 ? MTLTextureType2DArray : MTLTextureType2D;
  d.pixelFormat = k->f; d.width = k->w; d.height = k->h; d.mipmapLevelCount = k->mips; d.arrayLength = k->slices;
  d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  if (sparse) d.placementSparsePageSize = MTLSparsePageSize16;
  return d;
}
static uint32_t dim(uint32_t v, uint32_t m) { return v >> m ? v >> m : 1; }
static uint32_t tail_tiles(id<MTLTexture> t) { return (uint32_t)((t.tailSizeInBytes + TILE - 1) / TILE); }
static uint32_t tiles_of(id<MTLTexture> t) {
  MTLSize s = [dev sparseTileSizeWithTextureType:t.textureType pixelFormat:t.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
  uint32_t n = t.firstMipmapInTail < t.mipmapLevelCount ? tail_tiles(t) : 0;
  for (uint32_t m = 0; m < t.mipmapLevelCount && m < t.firstMipmapInTail; m++)
    n += (uint32_t)((dim((uint32_t)t.width, m) + s.width - 1) / s.width * ((dim((uint32_t)t.height, m) + s.height - 1) / s.height));
  return n * (uint32_t)t.arrayLength;
}
// Map (heap) or unmap (nil) everything from tile `off` on.
static void map_all(id<MTLTexture> t, id<MTLHeap> h, uint32_t off) {
  MTLSize s = [dev sparseTileSizeWithTextureType:t.textureType pixelFormat:t.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
  for (uint32_t sl = 0; sl < t.arrayLength; sl++)
    for (uint32_t m = 0; m < t.mipmapLevelCount && m <= t.firstMipmapInTail; m++) {
      MTL4UpdateSparseTextureMappingOperation op;
      memset(&op, 0, sizeof op);
      op.mode = h ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap;
      op.textureSlice = sl; op.textureLevel = m; op.heapOffset = h ? off : 0;
      uint32_t w = m == t.firstMipmapInTail ? tail_tiles(t) : (uint32_t)((dim((uint32_t)t.width, m) + s.width - 1) / s.width);
      uint32_t hh = m == t.firstMipmapInTail ? 1 : (uint32_t)((dim((uint32_t)t.height, m) + s.height - 1) / s.height);
      op.textureRegion = MTLRegionMake2D(0, 0, w, hh);
      [q updateTextureMappings:t heap:h operations:&op count:1];
      off += w * hh;
    }
}
// Bytes that depend on seed only; every texture filled with one seed has the same content.
static BOOL fill(id<MTLTexture> t, const Kind *k, uint32_t seed) {
  id<MTL4ComputeCommandEncoder> e = open_();
  uint32_t *p = up.contents, n = (uint32_t)(up.length / 4), x = seed * 2654435761u | 1u;
  for (uint32_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; p[i] = k->depth ? (0x3f000000u | (x & 0x7fffffu)) : x; }
  uint64_t o = 0;
  for (uint32_t sl = 0; sl < k->slices; sl++)
    for (uint32_t m = 0; m < k->mips; m++) {
      uint32_t w = dim(k->w, m), h = dim(k->h, m), rb = (w + k->block - 1) / k->block * k->bytes, ib = rb * ((h + k->block - 1) / k->block);
      if (o + ib > up.length) { printf("  upload buffer too small\n"); errors++; break; }
      [e copyFromBuffer:up sourceOffset:o sourceBytesPerRow:rb sourceBytesPerImage:ib sourceSize:MTLSizeMake(w, h, 1) toTexture:t
       destinationSlice:sl destinationLevel:m destinationOrigin:MTLOriginMake(0, 0, 0)
                options:k->depth == 2 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
      o = (o + ib + 255) & ~255ull;
    }
  return close_(e);
}
static float *sample(id<MTLComputePipelineState> ps, const Row *r, uint32_t n) {
  memcpy(rows.contents, r, n * sizeof *r);
  memset(out.contents, 0xcc, n * PTS * 16);
  id<MTL4ComputeCommandEncoder> e = open_();
  [at setAddress:rows.gpuAddress atIndex:0]; [at setAddress:out.gpuAddress atIndex:1];
  [e setComputePipelineState:ps]; [e setArgumentTable:at];
  [e dispatchThreads:MTLSizeMake(PTS, n, 1) threadsPerThreadgroup:MTLSizeMake(PTS, 1, 1)];
  close_(e);
  float *f = malloc(n * PTS * 16);
  memcpy(f, out.contents, n * PTS * 16);
  return f;
}
// All mips and slices of t against ref's, through resource IDs. Returns the number of different points.
static uint32_t differ(id<MTLTexture> t, id<MTLTexture> ref, int depth) {
  Row r[256], z[256]; uint32_t n = 0;
  for (uint32_t s = 0; s < t.arrayLength; s++) for (uint32_t m = 0; m < t.mipmapLevelCount && n < 256; m++, n++) {
    r[n] = (Row){t.gpuResourceID._impl, m, s}; z[n] = (Row){ref.gpuResourceID._impl, m, s};
  }
  id<MTLComputePipelineState> ps = depth ? psd : t.textureType == MTLTextureType2DArray ? psa : ps2;
  float *a = sample(ps, r, n), *b = sample(ps, z, n); uint32_t d = 0;
  for (uint32_t i = 0; i < n * PTS; i++) d += memcmp(a + i * 4, b + i * 4, 16) != 0;
  free(a); free(b);
  return d;
}
static uint32_t nonzero(id<MTLTexture> t, int depth) {
  Row r[256]; uint32_t n = 0, d = 0;
  for (uint32_t s = 0; s < t.arrayLength; s++) for (uint32_t m = 0; m < t.mipmapLevelCount && n < 256; m++, n++) r[n] = (Row){t.gpuResourceID._impl, m, s};
  float *a = sample(depth ? psd : t.textureType == MTLTextureType2DArray ? psa : ps2, r, n);
  for (uint32_t i = 0; i < n * PTS; i++) d += depth ? a[i * 4] != 0 : (a[i * 4] != 0 || a[i * 4 + 1] != 0 || a[i * 4 + 2] != 0);
  free(a);
  return d;
}
static id<MTLTexture> swizzled(id<MTLTexture> t) {
  return [t newTextureViewWithPixelFormat:t.pixelFormat textureType:t.textureType levels:NSMakeRange(0, t.mipmapLevelCount)
          slices:NSMakeRange(0, t.arrayLength) swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleGreen)];
}
// Views of slice sl made from the array itself, not from the slice's own view.
static id<MTLTexture> slice_view(id<MTLTexture> p, MTLPixelFormat f, uint32_t sl, BOOL swz) {
  NSRange l = NSMakeRange(0, p.mipmapLevelCount), s = NSMakeRange(sl, 1);
  if (!swz) return [p newTextureViewWithPixelFormat:f textureType:MTLTextureType2D levels:l slices:s];
  return [p newTextureViewWithPixelFormat:f textureType:MTLTextureType2D levels:l slices:s swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleGreen)];
}
static id<MTLTexture> as_array(id<MTLTexture> t) {
  return [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2DArray levels:NSMakeRange(0, t.mipmapLevelCount) slices:NSMakeRange(0, 1)];
}
#define CHECK(ok, ...) do { if (!(ok)) { bad++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const Kind kinds[] = {
  {"BC7 1024 mips", MTLPixelFormatBC7_RGBAUnorm, MTLPixelFormatBC7_RGBAUnorm_sRGB, 16, 4, 1024, 1024, 11, 1, 0},
  {"BC1 64 mips", MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB, 8, 4, 64, 64, 7, 1, 0},
  {"BC5 4x4", MTLPixelFormatBC5_RGUnorm, 0, 16, 4, 4, 4, 1, 1, 0},
  {"BC1 256 x3", MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB, 8, 4, 256, 256, 9, 3, 0},
  {"RGBA8 256 mips", MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB, 4, 1, 256, 256, 9, 1, 0},
  {"R8 100x60", MTLPixelFormatR8Unorm, 0, 1, 1, 100, 60, 1, 1, 0},
  {"RGBA16F 128", MTLPixelFormatRGBA16Float, 0, 8, 1, 128, 128, 8, 1, 0},
  {"D32F 256", MTLPixelFormatDepth32Float, 0, 4, 1, 256, 256, 1, 1, 1},
  {"D32F_S8 256", MTLPixelFormatDepth32Float_Stencil8, 0, 4, 1, 256, 256, 1, 1, 2},
  {"D16 256", MTLPixelFormatDepth16Unorm, 0, 2, 1, 256, 256, 1, 1, 1},
};
enum { NK = sizeof kinds / sizeof *kinds };

static int probe_a(int neg) {
  int bad = 0;
  id<MTLHeap> h = new_heap(64 << 20);
  id<MTLResidencySet> hs = new_set();
  [hs addAllocation:h]; [hs commit]; [hs requestResidency]; [q addResidencySet:hs];
  for (uint32_t i = 0; i < NK; i++) @autoreleasepool {
    const Kind *k = kinds + i;
    id<MTLTexture> ref = [dev newTextureWithDescriptor:desc(k, NO)];
    [base addAllocation:ref]; [base commit];
    MTLSize ts = [dev sparseTileSizeWithTextureType:k->slices > 1 ? MTLTextureType2DArray : MTLTextureType2D pixelFormat:k->f sampleCount:1 sparsePageSize:MTLSparsePageSize16];
    id<MTLTexture> t = ts.width ? [dev newTextureWithDescriptor:desc(k, YES)] : nil;
    fill(ref, k, 7 + i);
    if (!t || !t.isSparse) printf("a %-15s sparse: NOT SUPPORTED (tile %lux%lu)\n", k->name, (unsigned long)ts.width, (unsigned long)ts.height);
    else {
      uint32_t n = tiles_of(t); uint64_t id0 = t.gpuResourceID._impl; int b0 = bad;
      id<MTLTexture> v[3] = {nil, nil, nil}, rv[3] = {nil, nil, nil};
      if (k->view) { v[0] = [t newTextureViewWithPixelFormat:k->view]; rv[0] = [ref newTextureViewWithPixelFormat:k->view]; }
      if (!k->depth) { v[1] = swizzled(t); rv[1] = swizzled(ref); }
      if (!k->depth && k->slices == 1) { v[2] = as_array(t); rv[2] = as_array(ref); }
      for (int j = 0; j < 3; j++) if (rv[j]) [base addAllocation:rv[j]];
      [base commit];
      map_all(t, h, 0); fill(t, k, 7 + i);
      CHECK(!differ(t, ref, k->depth), "%s first fill", k->name);
      for (int j = 0; j < 3; j++) if (v[j]) CHECK(!differ(v[j], rv[j], 0), "%s view %d", k->name, j);
      map_all(t, nil, 0);
      CHECK(!nonzero(t, k->depth), "%s unmapped not zero", k->name);
      id<MTLTexture> o = [dev newTextureWithDescriptor:desc(k, YES)];           // takes the tiles just freed
      map_all(o, h, 0); fill(o, k, 99);
      CHECK(!nonzero(t, k->depth), "%s sees the new owner of its old tiles", k->name);
      CHECK(k->w == 4 || differ(o, ref, k->depth), "%s contents of two seeds are equal", k->name);
      map_all(t, h, 2048);
      if (!(neg && i == 0)) fill(t, k, 7 + i);
      CHECK(!differ(t, ref, k->depth), "%s refill", k->name);
      for (int j = 0; j < 3; j++) if (v[j]) CHECK(!differ(v[j], rv[j], 0), "%s view %d after refill", k->name, j);
      CHECK(t.gpuResourceID._impl == id0, "%s ID changed", k->name);
      CHECK(![hs containsAllocation:t] && ![base containsAllocation:t], "%s is in a set", k->name);
      map_all(t, nil, 0); map_all(o, nil, 0);
      printf("a %-15s sparse: %-4s %u tiles, tile %lux%lu, first tail mip %lu, tail %lu B, allocatedSize %lu\n", k->name, bad == b0 ? "ok" : "BAD", n,
             (unsigned long)ts.width, (unsigned long)ts.height, (unsigned long)t.firstMipmapInTail, (unsigned long)t.tailSizeInBytes, (unsigned long)t.allocatedSize);
    }
    MTLTextureDescriptor *pd = desc(k, NO);
    id<MTLTexture> p = [h newTextureWithDescriptor:pd offset:32 << 20];
    int b1 = bad;
    CHECK(p, "%s cannot be placed", k->name);
    if (p) {
      fill(p, k, 7 + i);
      CHECK(!differ(p, ref, k->depth), "%s placed", k->name);
      if (!k->depth) { id<MTLTexture> sv = swizzled(p), sr = swizzled(ref); [base addAllocation:sr]; [base commit]; CHECK(!differ(sv, sr, 0), "%s placed, swizzle view", k->name); }
      id<MTLTexture> p2 = [h newTextureWithDescriptor:pd offset:48 << 20];
      fill(p2, k, 7 + i);
      CHECK(!differ(p2, ref, k->depth), "%s placed again elsewhere", k->name);
      printf("a %-15s placed: %-4s ID of the re-created texture %s\n", k->name, bad == b1 ? "ok" : "BAD", p2.gpuResourceID._impl == p.gpuResourceID._impl ? "same" : "different");
    }
  }
  [q removeResidencySet:hs];
  // The control: a heap in no set.
  if (!neg) @autoreleasepool {
    id<MTLHeap> lone = new_heap(64 << 20);
    Kind k = kinds[0];
    id<MTLTexture> t = [dev newTextureWithDescriptor:desc(&k, YES)], ref = [dev newTextureWithDescriptor:desc(&k, NO)];
    [base addAllocation:ref]; [base commit]; fill(ref, &k, 3);
    int e0 = errors;
    map_all(t, lone, 0); fill(t, &k, 3);
    uint32_t df = differ(t, ref, 0);
    printf("a control, heap in no set: %u points differ, %d GPU errors (%s)\n", df, errors - e0, df || errors > e0 ? "the test can tell" : "works by luck: this control proves nothing");
    errors = e0;
    map_all(t, nil, 0);
  }
  if (errors) { bad++; printf("a GPU errors: %d\n", errors); }
  return bad;
}

// Whether a sparse texture itself has to be in a set. One arm per process: a GPU fault spoils the rest of the queue.
//   n textures of kind k; who: 0 = none in a set, 1 = every one, 2 = every one, removed again before use,
//   3 = placed in the heap and in no set, 4 / 5 = every one, but sampled through a swizzle / sRGB view that is in none,
//   6 = every one, but not the heap, 7 = neither (6 and 7 are the controls: they must fail); idle seconds; write: by compute.
static int probe_e(uint32_t n, uint32_t k_, int who, int idle, int write) {
  Kind k = kinds[k_ % NK];
  uint64_t psz = 0;
  id<MTLHeap> h = new_heap(256 << 20);
  id<MTLResidencySet> hs = new_set();
  if (who < 6) [hs addAllocation:h];
  [hs commit]; [hs requestResidency]; [q addResidencySet:hs];
  const BOOL listed = who && who != 3 && who != 7;
  MTLTextureDescriptor *rd = desc(&k, NO), *sd = desc(&k, YES);
  if (write) { rd.usage |= MTLTextureUsageShaderWrite; sd.usage |= MTLTextureUsageShaderWrite; }
  id<MTLTexture> ref = [dev newTextureWithDescriptor:rd];
  [base addAllocation:ref]; [base commit];
  NSMutableArray<id<MTLTexture>> *ts = [NSMutableArray new];
  for (uint32_t i = 0; i < n; i++) { 
    if (who == 3 && !psz) { MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:rd]; psz = (sa.size + sa.align - 1) / sa.align * sa.align; }
    if (who == 3 && (i + 1) * psz > h.size) { n = i; break; }
    id<MTLTexture> t = who == 3 ? [h newTextureWithDescriptor:rd offset:i * psz] : [dev newTextureWithDescriptor:sd];
    [ts addObject:t];
    if (listed) [hs addAllocation:t];
  }
  if (listed) { [hs commit]; [hs requestResidency]; }
  if (who == 2) { for (id<MTLTexture> t in ts) [hs removeAllocation:t]; [hs commit]; }
  uint32_t per = who == 3 ? 1 : tiles_of(ts[0]), room = (256u << 20) / TILE / per, step = n > 64 ? n / 64 : 1, d = 0, looked = 0;
  if (step < 1) step = 1;
  for (uint32_t i = 0; who != 3 && i < n && i < room; i++) map_all(ts[i], h, i * per);
  NSMutableArray<id<MTLTexture>> *seen = ts;
  id<MTLTexture> rs = ref;
  if (who == 4 || who == 5) {
    id<MTLTexture> (^view)(id<MTLTexture>) = ^(id<MTLTexture> t) { return who == 4 ? swizzled(t) : [t newTextureViewWithPixelFormat:k.view]; };
    seen = [NSMutableArray new]; for (id<MTLTexture> t in ts) [seen addObject:view(t)]; rs = view(ref); [base addAllocation:rs]; [base commit]; }
  for (uint32_t i = 0; i <= n && i <= room; i += i == n ? 1 : step) {
    id<MTLTexture> t = i == 0 ? ref : ts[i - 1];
    if (!write) fill(t, &k, 5);
    else {
      id<MTL4ComputeCommandEncoder> c = open_();
      [at setTexture:t.gpuResourceID atIndex:0]; [c setComputePipelineState:pwr]; [c setArgumentTable:at];
      [c dispatchThreads:MTLSizeMake(k.w, k.h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
      close_(c);
    }
  }
  const int e_fill = errors;
  if (idle && !errors) sleep((unsigned)idle);
  uint32_t filled = nonzero(ref, k.depth);
  for (uint32_t i = step; i <= n && i <= room && !errors; i += step, looked++) d += differ(seen[i - 1], rs, k.depth) != 0;
  printf("e n=%u %s who=%d idle=%d write=%d: %s; %u of %u looked at wrong, GPU error %s, reference %s\n", n, k.name, who, idle, write, d || errors ? "FAILS" : "works", d, looked, e_fill ? "in the fill" : errors ? "when sampled after the idle" : "none", filled ? "filled" : "EMPTY");
  for (uint32_t i = 0; who != 3 && i < n && i < room; i++) map_all(ts[i], nil, 0);
  return d || errors;
}

// One sparse 2D array in the set stands in for n textures: each is a view of its own slices, with an ID of its own, made after
// the set was committed and in no set itself. Neighbours must not notice a map, an unmap or a fill.
static int probe_f(uint32_t n, int idle, int inset, int nested) {
  int bad = 0;
  id<MTLHeap> h = new_heap(256 << 20);
  id<MTLResidencySet> hs = new_set(); [hs addAllocation:h];
  NSMutableArray *parents = [NSMutableArray new];
  for (uint32_t i = 0; i < NK; i++) {
    Kind k = kinds[i]; k.slices = n;
    MTLTextureDescriptor *d = desc(&k, YES); d.textureType = MTLTextureType2DArray;
    double t0 = ms();
    id<MTLTexture> p = [dev newTextureWithDescriptor:d];
    printf("f %-15s array of %u: created in %.3f ms, allocatedSize %lu, first tail mip %lu, tail %lu B\n", k.name, n, ms() - t0, (unsigned long)p.allocatedSize, (unsigned long)p.firstMipmapInTail, (unsigned long)p.tailSizeInBytes);
    [parents addObject:p];
    if (inset) [hs addAllocation:p];
  }
  [hs commit]; [hs requestResidency]; [q addResidencySet:hs];
  if (idle) sleep((unsigned)idle);
  uint32_t next = 0;
  for (uint32_t i = 0; i < NK; i++) @autoreleasepool {
    const Kind *k = kinds + i; Kind one = *k; one.slices = 1;
    id<MTLTexture> p = parents[i], ref[3] = {nil}, v[3] = {nil}, sz[3] = {nil}, sr[3] = {nil}, fv[3] = {nil}, fr[3] = {nil};
    uint32_t sa[3] = {n / 2 - 1, n / 2, n - 1}, oa[3], *sl = sa, *off = oa, b0 = (uint32_t)bad;
    MTLSize s = [dev sparseTileSizeWithTextureType:p.textureType pixelFormat:p.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
    #define EACH(j) for (int j = 0; j < 3; j++)
    EACH(j) {
      ref[j] = [dev newTextureWithDescriptor:desc(&one, NO)]; [base addAllocation:ref[j]];
      v[j] = [p newTextureViewWithPixelFormat:p.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange(0, k->mips) slices:NSMakeRange(sl[j], 1)];
      if (!k->depth) { sz[j] = nested ? swizzled(v[j]) : slice_view(p, p.pixelFormat, sl[j], YES); sr[j] = swizzled(ref[j]); [base addAllocation:sr[j]]; }
      if (k->view) { fv[j] = nested ? [v[j] newTextureViewWithPixelFormat:k->view] : slice_view(p, k->view, sl[j], NO); fr[j] = [ref[j] newTextureViewWithPixelFormat:k->view]; [base addAllocation:fr[j]]; }
      off[j] = next + (uint32_t)j * 128;
    }
    next += 384;
    [base commit];
    void (^mapping)(int, BOOL) = ^(int j, BOOL on) {
      uint32_t o = off[j];
      for (uint32_t m = 0; m < p.mipmapLevelCount && m <= p.firstMipmapInTail; m++) {
        MTL4UpdateSparseTextureMappingOperation op; memset(&op, 0, sizeof op);
        op.mode = on ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap;
        op.textureSlice = sl[j]; op.textureLevel = m; op.heapOffset = on ? o : 0;
        BOOL tail = m == p.firstMipmapInTail;
        uint32_t w = tail ? tail_tiles(p) : (uint32_t)((dim(k->w, m) + s.width - 1) / s.width), hh = tail ? 1 : (uint32_t)((dim(k->h, m) + s.height - 1) / s.height);
        op.textureRegion = MTLRegionMake2D(0, 0, w, hh);
        [q updateTextureMappings:p heap:on ? h : nil operations:&op count:1];
        o += w * hh;
      }
    };
    EACH(j) { mapping(j, YES); fill(v[j], &one, 10 + (uint32_t)j); fill(ref[j], &one, 10 + (uint32_t)j); }
    EACH(j) CHECK(!differ(v[j], ref[j], k->depth), "%s slice %u", k->name, sl[j]);
    EACH(j) if (sz[j]) CHECK(!differ(sz[j], sr[j], 0), "%s slice %u swizzled", k->name, sl[j]);
    EACH(j) if (fv[j]) CHECK(!differ(fv[j], fr[j], 0), "%s slice %u sRGB", k->name, sl[j]);
    mapping(1, NO);
    CHECK(!nonzero(v[1], k->depth), "%s unmapped slice not zero", k->name);
    CHECK(!differ(v[0], ref[0], k->depth) && !differ(v[2], ref[2], k->depth), "%s neighbours after an unmap", k->name);
    off[1] += 16384 / 2; mapping(1, YES); fill(v[1], &one, 11);
    EACH(j) CHECK(!differ(v[j], ref[j], k->depth), "%s slice %u after a refill", k->name, sl[j]);
    EACH(j) if (sz[j]) CHECK(!differ(sz[j], sr[j], 0), "%s slice %u swizzled after a refill", k->name, sl[j]);
    EACH(j) mapping(j, NO);
    printf("f %-15s slices as textures: %s\n", k->name, (uint32_t)bad == b0 ? "ok" : "BAD");
  }
  if (errors) { bad++; printf("f GPU errors: %d\n", errors); }
  return bad;
}

// Mips and slices [0, nsl) of two textures through one shader. all_zero: against nothing instead (points that are not 0).
static uint32_t differ_by(id<MTLComputePipelineState> ps, id<MTLTexture> t, id<MTLTexture> ref, uint32_t mips, uint32_t nsl) {
  Row r[256], z[256]; uint32_t n = 0, d = 0;
  for (uint32_t s = 0; s < nsl; s++) for (uint32_t m = 0; m < mips && n < 256; m++, n++) {
    r[n] = (Row){t.gpuResourceID._impl, m, s}; if (ref) z[n] = (Row){ref.gpuResourceID._impl, m, s};
  }
  float *a = sample(ps, r, n), *b = ref ? sample(ps, z, n) : calloc(n * PTS, 16);
  for (uint32_t i = 0; i < n * PTS; i++) d += memcmp(a + i * 4, b + i * 4, ref ? 16 : 12) != 0;
  free(a); free(b);
  return d;
}
// Map (heap) or unmap (nil) slice sl of p, tail and all, from tile off on. what: 1 the big mips, 2 the tail, 3 both.
static uint32_t map_slice(id<MTLTexture> p, uint32_t sl, id<MTLHeap> h, uint32_t off, int what) {
  MTLSize s = [dev sparseTileSizeWithTextureType:p.textureType pixelFormat:p.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16];
  uint32_t used = 0;
  for (uint32_t m = 0; m < p.mipmapLevelCount && m <= p.firstMipmapInTail; m++) {
    BOOL tail = m == p.firstMipmapInTail;
    uint32_t w = tail ? tail_tiles(p) : (uint32_t)((dim((uint32_t)p.width, m) + s.width - 1) / s.width), hh = tail ? 1 : (uint32_t)((dim((uint32_t)p.height, m) + s.height - 1) / s.height);
    if (!(what & (tail ? 2 : 1))) continue;
    MTL4UpdateSparseTextureMappingOperation op; memset(&op, 0, sizeof op);
    op.mode = h ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap;
    op.textureSlice = sl; op.textureLevel = m; op.heapOffset = h ? off + used : 0; op.textureRegion = MTLRegionMake2D(0, 0, w, hh);
    [q updateTextureMappings:p heap:h operations:&op count:1];
    used += w * hh;
  }
  // The stencil plane has tiles of its own, mapped through a stencil view; without them it reads 0 and nothing complains.
  if (p.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 && (what & 1))
    used += map_slice([p newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8 textureType:MTLTextureType2DArray levels:NSMakeRange(0, p.mipmapLevelCount) slices:NSMakeRange(0, p.arrayLength)], sl, h, off + used, what);
  return used;
}
static BOOL fill_stencil(id<MTLTexture> t, uint32_t w, uint32_t seed) {
  id<MTL4ComputeCommandEncoder> e = open_();
  uint8_t *p = up.contents; for (uint32_t i = 0; i < w * w; i++) p[i] = (uint8_t)(i * 31u + seed + i / w);
  [e copyFromBuffer:up sourceOffset:0 sourceBytesPerRow:w sourceBytesPerImage:w * w sourceSize:MTLSizeMake(w, w, 1) toTexture:t destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionStencilFromDepthStencil];
  return close_(e);
}

// Every kind of view the game needs, each made straight from a listed array: used, then left alone for `idle` seconds, then used
// again (the case that faulted). Then: a slice's pages and its tail alone go to another slice, and the list has not changed.
static int probe_g(int idle, int skip) {
  enum { N = 64, BASE = 20, CUBES = 12, MAXV = 9 };
  int bad = 0;
  id<MTLHeap> h = new_heap(512 << 20);
  id<MTLResidencySet> set = new_set(); [set addAllocation:h];
  static const int which[] = {0, 1, 4, 6, 7, 8, 9};
  enum { NW = sizeof which / sizeof *which };
  NSMutableArray *ps = [NSMutableArray new], *as = [NSMutableArray new], *bs = [NSMutableArray new], *refs = [NSMutableArray new], *pls = [NSMutableArray new];
  NSMutableArray<NSString *> *names = [NSMutableArray new]; uint32_t vm[NW * MAXV], vs[NW * MAXV];
  for (uint32_t i = 0; i < NW; i++) {
    Kind k = kinds[which[i]]; k.slices = N;
    id<MTLTexture> p = [dev newTextureWithDescriptor:desc(&k, YES)]; k.slices = CUBES;
    id<MTLTexture> r = [dev newTextureWithDescriptor:desc(&k, NO)];
    [ps addObject:p]; [refs addObject:r]; [set addAllocation:p]; [base addAllocation:r];
  }
  MTLTextureDescriptor *d3 = [MTLTextureDescriptor new]; d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = d3.height = d3.depth = 64;
  d3.storageMode = MTLStorageModePrivate; d3.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> r3 = [dev newTextureWithDescriptor:d3]; d3.placementSparsePageSize = MTLSparsePageSize16;
  id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3]; [set addAllocation:t3]; [base addAllocation:r3];
  [set commit]; [set requestResidency]; [base commit]; [q addResidencySet:set];
  const NSUInteger count0 = set.allocationCount; const uint64_t size0 = set.allocatedSize;
  uint32_t off = 0;
  for (uint32_t i = 0; i < NW; i++) @autoreleasepool {
    const Kind *k = kinds + which[i]; id<MTLTexture> p = ps[i], r = refs[i];
    Kind one = *k; one.slices = 1;
    for (uint32_t s = 0; s < CUBES; s++) {
      off += map_slice(p, BASE + s, h, off, 3);
      for (int side = 0; side < 2; side++) {
        id<MTLTexture> v = slice_view(side ? r : p, k->f, side ? s : BASE + s, NO);
        fill(v, &one, 50 + s); if (k->depth == 2) fill_stencil(v, k->w, 3 + s);
      }
    }
    #define ADDV(nm, pso, fmt, ty, m0, mn, s0, sn, rows_) do { for (int side = 0; side < 2; side++) { id<MTLTexture> x = side ? r : p; \
        id<MTLTexture> v = [x newTextureViewWithPixelFormat:fmt textureType:ty levels:NSMakeRange(m0, mn) slices:NSMakeRange((side ? 0 : BASE) + (s0), sn)]; \
        [side ? bs : as addObject:v]; if (side) [base addAllocation:v]; } \
        vm[names.count] = mn; vs[names.count] = rows_; [pls addObject:pso]; [names addObject:[NSString stringWithFormat:@"%s, %s", k->name, nm]]; } while (0)
    id<MTLComputePipelineState> p2 = k->depth ? psd : ps2;
    ADDV("plain 2D shader", p2, k->f, MTLTextureType2D, 0, k->mips, 3, 1, 1);
    if (k->mips > 4) ADDV("mips 2 to 4", p2, k->f, MTLTextureType2D, 2, 3, 3, 1, 1);
    if (!k->depth) {
      ADDV("2D array of 4", psa, k->f, MTLTextureType2DArray, 0, k->mips, 1, 4, 4);
      ADDV("cube", psc, k->f, MTLTextureTypeCube, 0, k->mips, 6, 6, 6);
      ADDV("cube array of 2", psca, k->f, MTLTextureTypeCubeArray, 0, k->mips, 0, 12, 12);
      if (k->view) { ADDV("sRGB", ps2, k->view, MTLTextureType2D, 0, k->mips, 5, 1, 1); ADDV("sRGB cube", psc, k->view, MTLTextureTypeCube, 0, k->mips, 0, 6, 6); }
      [as addObject:slice_view(p, k->f, BASE + 7, YES)]; id<MTLTexture> sr = slice_view(r, k->f, 7, YES); [bs addObject:sr]; [base addAllocation:sr];
      vm[names.count] = k->mips; vs[names.count] = 1; [pls addObject:ps2]; [names addObject:[NSString stringWithFormat:@"%s, swizzle", k->name]];
    }
    if (k->depth == 2) ADDV("stencil", psu, MTLPixelFormatX32_Stencil8, MTLTextureType2D, 0, 1, 3, 1, 1);
  }
  [base commit];
  { MTL4UpdateSparseTextureMappingOperation op; memset(&op, 0, sizeof op); MTLSize s = [dev sparseTileSizeWithTextureType:MTLTextureType3D pixelFormat:MTLPixelFormatRGBA8Unorm sampleCount:1 sparsePageSize:MTLSparsePageSize16];
    op.mode = MTLSparseTextureMappingModeMap; op.heapOffset = off; op.textureRegion = MTLRegionMake3D(0, 0, 0, (64 + s.width - 1) / s.width, (64 + s.height - 1) / s.height, (64 + s.depth - 1) / s.depth);
    off += (uint32_t)(op.textureRegion.size.width * op.textureRegion.size.height * op.textureRegion.size.depth);
    [q updateTextureMappings:t3 heap:h operations:&op count:1];
    id<MTL4ComputeCommandEncoder> e = open_(); uint32_t *u = up.contents; for (uint32_t i = 0; i < 64 * 64 * 64; i++) u[i] = i * 2654435761u;
    for (int j = 0; j < 2; j++) [e copyFromBuffer:up sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 64) toTexture:j ? r3 : t3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    close_(e); }
  for (int round = 0; round < 2; round++) {
    int b = bad;
    for (uint32_t i = 0; i < names.count; i++) CHECK(!differ_by(pls[i], as[i], bs[i], vm[i], vs[i]), "%s%s", names[i].UTF8String, round ? " after the idle" : "");
    CHECK(!differ_by(ps3, t3, r3, 1, 64), "3D RGBA8 listed by itself%s", round ? " after the idle" : "");
    for (uint32_t i = 0; i < names.count; i++) CHECK(differ_by(pls[i], as[i], nil, vm[i], vs[i]), "%s reads all zero", names[i].UTF8String);
    printf("g %s: %lu views and one 3D texture %s\n", round ? "used again after the idle" : "first use", (unsigned long)names.count, b == bad ? "ok" : "BAD");
    if (!round && idle) sleep((unsigned)idle);
  }
  // Pages come back: slice 3's tail alone goes to unused slice 1, then its big mips do. Slices 2 and 4 must not notice.
  for (uint32_t i = 0; i < NW; i++) @autoreleasepool {
    const Kind *k = kinds + which[i]; id<MTLTexture> p = ps[i], r = refs[i]; Kind one = *k; one.slices = 1; int b = bad;
    id<MTLComputePipelineState> ps_ = k->depth ? psd : ps2;
    id<MTLTexture> v[3], rv[3], nv = slice_view(p, k->f, 1, NO); for (int j = 0; j < 3; j++) { v[j] = slice_view(p, k->f, BASE + 2 + (uint32_t)j, NO); rv[j] = slice_view(r, k->f, 2 + (uint32_t)j, NO); [base addAllocation:rv[j]]; }
    [base commit];
    const uint32_t big = p.firstMipmapInTail < k->mips ? (uint32_t)p.firstMipmapInTail : k->mips;
    const uint64_t id0 = v[1].gpuResourceID._impl;
    // Move slice 3 to tiles of its own at the end of the heap, so they are known.
    uint32_t at0 = 20000; map_slice(p, BASE + 3, nil, 0, 3);
    CHECK(!differ_by(ps_, v[1], nil, k->mips, 1), "%s: an unmapped slice is not zero", k->name);
    uint32_t nbig = map_slice(p, BASE + 3, h, at0, 1), ntail = map_slice(p, BASE + 3, h, at0 + nbig, 2);
    if (!skip) fill(v[1], &one, 53);
    CHECK(!differ_by(ps_, v[1], rv[1], k->mips, 1), "%s: refill of a slice", k->name);
    if (ntail) {
      map_slice(p, BASE + 3, nil, 0, 2); map_slice(p, 1, h, at0 + nbig, 2); map_slice(p, 1, h, at0 + 500, 1); fill(nv, &one, 99);
      Row a[16], c[16]; uint32_t same = 0, zero = 0;
      for (uint32_t m = 0; m < k->mips; m++) { a[m] = (Row){v[1].gpuResourceID._impl, m, 0}; c[m] = (Row){rv[1].gpuResourceID._impl, m, 0}; }
      float *x = sample(ps_, a, k->mips), *y = sample(ps_, c, k->mips);
      for (uint32_t m = 0; m < k->mips; m++) { BOOL eq = !memcmp(x + m * PTS * 4, y + m * PTS * 4, PTS * 16), z = YES; for (uint32_t q_ = 0; q_ < PTS * 4; q_++) if (q_ % 4 != 3 && x[m * PTS * 4 + q_] != 0) z = NO; if (m < big) same += eq; else zero += z; }
      free(x); free(y);
      CHECK(same == big && zero == k->mips - big, "%s: tail given away alone: %u of %u big mips kept, %u of %u tail mips empty", k->name, same, big, zero, k->mips - big);
    }
    map_slice(p, BASE + 3, nil, 0, 3); map_slice(p, 1, h, at0, 3); fill(nv, &one, 99);
    CHECK(!differ_by(ps_, v[1], nil, k->mips, 1), "%s: a freed slice shows the new owner of its pages", k->name);
    CHECK(differ_by(ps_, nv, nil, k->mips, 1), "%s: the new owner is empty", k->name);
    CHECK(!differ_by(ps_, v[0], rv[0], k->mips, 1) && !differ_by(ps_, v[2], rv[2], k->mips, 1), "%s: a neighbour changed", k->name);
    CHECK(v[1].gpuResourceID._impl == id0, "%s: ID changed", k->name);
    printf("g %-15s %u big and %u tail tiles per slice go back alone: %s\n", k->name, nbig, ntail, b == bad ? "ok" : "BAD");
  }
  CHECK(set.allocationCount == count0 && set.allocatedSize == size0, "the list changed: %lu to %lu entries", (unsigned long)count0, (unsigned long)set.allocationCount);
  printf("g list: %lu entries before the first slice was mapped, %lu at the end; bytes %llu and %llu\n", (unsigned long)count0, (unsigned long)set.allocationCount, size0, (uint64_t)set.allocatedSize);
  // Views of views. 0: only the array listed; 1: the slice's view listed as well.
  for (int listed = 0; listed < 2; listed++) {
    id<MTLTexture> p = ps[0], r = refs[0], v = slice_view(p, p.pixelFormat, BASE + 5, NO), sr = slice_view(r, p.pixelFormat, 5, YES), n2 = swizzled(v);
    [base addAllocation:sr]; [base commit]; if (listed) { [set addAllocation:v]; [set commit]; }
    printf("g view of a view, array listed%s: %s (parent of the second view is the %s)\n", listed ? " and the first view listed" : "", differ_by(ps2, n2, sr, 1, 1) ? "WRONG" : "ok", n2.parentTexture == p ? "array" : n2.parentTexture == v ? "first view" : "?");
    if (listed) { [set removeAllocation:v]; [set commit]; }
  }
  if (errors) { bad++; printf("g GPU errors: %d\n", errors); }
  [q removeResidencySet:set];
  return bad;
}

// The stencil plane of a sparse D32F_S8: does mapping its tiles give the stencil storage? Against a texture that is not sparse,
// and against Stencil8 in a sparse texture of its own.
static int probe_s(void) {
  int bad = 0;
  id<MTLHeap> h = new_heap(64 << 20); id<MTLResidencySet> set = new_set(); [set addAllocation:h];
  static const char *nm[] = {"D32F_S8 not sparse", "D32F_S8 sparse 2D", "D32F_S8 sparse, each view mapped too", "D32F_S8 sparse, view made before mapping", "Stencil8 not sparse", "Stencil8 sparse 2D", "Stencil8 sparse array, slice 5"};
  uint32_t got[7] = {0}, off = 0; float *first = NULL;
  for (int i = 0; i < 7; i++) @autoreleasepool {
    Kind k = {nm[i], i < 4 ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatStencil8, 0, 4, 1, 256, 256, 1, i == 6 ? 8 : 1, 2};
    BOOL sp = i != 0 && i != 4;
    MTLTextureDescriptor *d = desc(&k, sp); if (i >= 4) d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d]; [set addAllocation:t]; [set commit]; [set requestResidency]; if (!i) [q addResidencySet:set];
    MTLSize ts = sp ? [dev sparseTileSizeWithTextureType:t.textureType pixelFormat:t.pixelFormat sampleCount:1 sparsePageSize:MTLSparsePageSize16] : MTLSizeMake(0, 0, 0);
    id<MTLTexture> v = i < 4 ? [t newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8] : i == 6 ? [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(5, 1)] : t;
    if (sp) { map_all(t, h, off); off += 256; }
    if (i == 2) @try { MTLSize vs = [dev sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:MTLPixelFormatX32_Stencil8 sampleCount:1 sparsePageSize:MTLSparsePageSize16]; printf("s X32_Stencil8 tile %lux%lu\n", (unsigned long)vs.width, (unsigned long)vs.height); if (vs.width) { map_all(v, h, off); off += 256; } } @catch (NSException *x) { printf("s mapping the view: %s\n", x.reason.UTF8String); }
    if (i < 4) { Kind o = k; fill(t, &o, 5); fill_stencil(t, 256, 9); }
    else { id<MTL4ComputeCommandEncoder> e = open_(); uint8_t *p = up.contents; for (uint32_t j = 0; j < 65536; j++) p[j] = (uint8_t)(j * 31u + 9 + j / 256);
      [e copyFromBuffer:up sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:65536 sourceSize:MTLSizeMake(256, 256, 1) toTexture:v destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; close_(e); }
    Row r = {v.gpuResourceID._impl, 0, 0}; float *a = sample(psu, &r, 1); if (!first) first = a;
    for (int j = 0; j < PTS; j++) got[i] += a[j * 4] == first[j * 4];
    printf("s %-38s stencil points right %u of %d; tile %lux%lu, allocatedSize %lu, GPU errors %d\n", nm[i], got[i], PTS, (unsigned long)ts.width, (unsigned long)ts.height, (unsigned long)t.allocatedSize, errors);
    if (a != first) free(a);
  }
  free(first); CHECK(got[5] == PTS && got[6] == PTS, "Stencil8 of its own cannot be sparse");
  [q removeResidencySet:set];
  return bad;
}

// One more array on a list as long as the game's: n small sparse textures and heaps are on it already.
static void probe_h(uint32_t n, uint32_t slices) {
  id<MTLResidencySet> big = new_set(); NSMutableArray *keep = [NSMutableArray new];
  Kind k = kinds[1]; MTLTextureDescriptor *d = desc(&k, YES); double t0 = ms();
  for (uint32_t i = 0; i < n; i++) { id<MTLTexture> t = [dev newTextureWithDescriptor:d]; if (!t) { printf("h creation %u failed\n", i); return; } [keep addObject:t]; [big addAllocation:t]; if (ms() - t0 > 25000) { printf("h too slow\n"); return; } }
  for (int i = 0; i < 24; i++) { id<MTLHeap> h = new_heap((uint64_t)HEAP_MB << 20); [keep addObject:h]; [big addAllocation:h]; }
  double a = ms(); [big commit]; double b = ms(); [big requestResidency]; printf("h list of %lu: first commit %.1f, request %.1f ms\n", (unsigned long)big.allocationCount, b - a, ms() - b);
  [q addResidencySet:big]; { id<MTL4ComputeCommandEncoder> e = open_(); close_(e); }
  id<MTLResidencySet> own = new_set(); [own commit]; [own requestResidency]; [q addResidencySet:own];
  for (int where = 0; where < 2; where++) {
    double mx = 0, cm = 0, cr = 0, us = 0;
    for (int i = 0; i < 16; i++) @autoreleasepool {
      Kind x = kinds[i % 4 == 0 ? 0 : i % 4 == 1 ? 1 : i % 4 == 2 ? 4 : 6]; x.slices = slices; x.mips -= (uint32_t)(i / 4 % 2);
      double t = ms(); id<MTLTexture> p = [dev newTextureWithDescriptor:desc(&x, YES)]; double c = ms(); [keep addObject:p];
      id<MTLResidencySet> s = where ? own : big; [s addAllocation:p]; [s commit]; double r = ms(); [s requestResidency]; double e = ms();
      if (c - t > cr) cr = c - t;
      if (r - c > cm) cm = r - c;
      if (e - r > mx) mx = e - r;
      t = ms(); id<MTL4ComputeCommandEncoder> en = open_(); close_(en); if (ms() - t > us) us = ms() - t;
    }
    double t = ms(); { id<MTL4ComputeCommandEncoder> en = open_(); close_(en); } printf("h   the next empty submit, start to end: worst %.3f ms (%.3f with nothing new)\n", us, ms() - t);
    printf("h 16 new arrays of %u, one at a time, %s: worst create %.3f, add+commit %.3f, request %.3f ms\n", slices, where ? "in a set of their own" : "on the long list", cr, cm, mx);
  }
  [q removeResidencySet:big]; [q removeResidencySet:own];
}

static void probe_b(uint32_t nheaps) {
  NSMutableArray<id<MTLHeap>> *hs = [NSMutableArray new];
  id<MTLResidencySet> big = new_set(), heaps = new_set();
  double t0 = ms();
  for (uint32_t i = 0; i < nheaps; i++) { id<MTLHeap> h = new_heap((uint64_t)HEAP_MB << 20); if (!h) break; [hs addObject:h]; [heaps addAllocation:h]; }
  NSMutableArray *small = [NSMutableArray new];
  for (uint32_t i = 0; i < 10000; i++) { id<MTLBuffer> b = [dev newBufferWithLength:TILE options:MTLResourceStorageModePrivate]; [small addObject:b]; [big addAllocation:b]; }
  printf("b %lu heaps of 256 MB and 10,000 buffers created in %.1f ms\n", (unsigned long)hs.count, ms() - t0);
  t0 = ms(); [big commit]; double c = ms(); [big requestResidency]; printf("b first request, 10,000 small: commit %.2f, request %.2f ms\n", c - t0, ms() - c);
  t0 = ms(); [heaps commit]; c = ms(); [heaps requestResidency]; printf("b first request, all heaps: commit %.2f, request %.2f ms\n", c - t0, ms() - c);
  [q addResidencySet:big]; [q addResidencySet:heaps];
  for (int i = 0; i < 3; i++) {
    t0 = ms(); [big requestResidency]; c = ms(); [heaps requestResidency];
    printf("b nothing changed: request small set %.3f, heap set %.3f ms\n", c - t0, ms() - c);
  }
  for (int where = 0; where < 3; where++) for (int i = 0; i < 3; i++) {
    double a = ms();
    id<MTLHeap> h = new_heap((uint64_t)HEAP_MB << 20);
    [hs addObject:h];
    id<MTLResidencySet> s = where == 0 ? big : where == 1 ? heaps : new_set();
    double b = ms();
    [s addAllocation:h]; [s commit];
    c = ms();
    [s requestResidency];
    double d = ms();
    if (where == 2) [q addResidencySet:s];
    double e = ms();
    printf("b one new heap in %-14s create %.3f, add+commit %.3f, request %.3f, attach %.3f ms\n",
           where == 0 ? "the small set" : where == 1 ? "the heap set" : "its own set", b - a, c - b, d - c, e - d);
    if (where == 2) { [q removeResidencySet:s]; }
  }
  [q removeResidencySet:big]; [q removeResidencySet:heaps];
  [big endResidency]; [heaps endResidency];
}

static void probe_c(void) {
  NSMutableArray *keep = [NSMutableArray new];
  id<MTLResidencySet> s = new_set(); [q addResidencySet:s];
  for (int i = 0; i < 6; i++) {
    double a = ms(); uint64_t al0 = dev.currentAllocatedSize, f0 = footprint();
    id<MTLHeap> h = new_heap((uint64_t)HEAP_MB << 20);
    double b = ms();
    [keep addObject:h]; [s addAllocation:h]; [s commit]; [s requestResidency];
    double c = ms(); uint64_t f1 = footprint();
    id<MTLBuffer> buf = [h newBufferWithLength:(uint64_t)HEAP_MB << 20 options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
    double t[2];
    for (int j = 0; j < 2; j++) { double x = ms(); id<MTL4ComputeCommandEncoder> e = open_(); [e fillBuffer:buf range:NSMakeRange(0, buf.length) value:1]; close_(e); t[j] = ms() - x; }
    printf("c heap %d: create %.3f ms, add+commit+request %.3f ms, first full write %.2f ms, second %.2f ms; allocated +%llu MB, footprint +%llu MB after request, +%llu MB after write\n",
           i, b - a, c - b, t[0], t[1], (dev.currentAllocatedSize - al0) >> 20, (f1 - f0) >> 20, (footprint() - f0) >> 20);
  }
  [q removeResidencySet:s];
}

static void probe_d(void) {
  struct { const char *n; MTLPixelFormat f; uint32_t bytes, block; } fs[] = {
    {"BC1", MTLPixelFormatBC1_RGBA, 8, 4}, {"BC7", MTLPixelFormatBC7_RGBAUnorm, 16, 4}, {"RGBA8", MTLPixelFormatRGBA8Unorm, 4, 1}, {"R8", MTLPixelFormatR8Unorm, 1, 1}};
  for (uint32_t i = 0; i < 4; i++) for (uint32_t mips = 0; mips < 2; mips++) for (uint32_t w = 4; w <= 1024; w *= 2) @autoreleasepool {
    Kind k = {fs[i].n, fs[i].f, 0, fs[i].bytes, fs[i].block, w, w, 1, 1, 0};
    if (mips) while (w >> k.mips) k.mips++;
    MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:desc(&k, NO)];
    id<MTLTexture> t = [dev newTextureWithDescriptor:desc(&k, YES)];
    uint64_t raw = 0;
    for (uint32_t m = 0; m < k.mips; m++) { uint32_t b = (dim(w, m) + k.block - 1) / k.block; raw += (uint64_t)b * b * k.bytes; }
    uint32_t n = tiles_of(t);
    printf("d %-5s %4u %-7s texels %8llu, placed %8lu align %6lu, sparse %3u tiles %8u, sparse - placed %+lld\n", k.name, w, mips ? "mips" : "1 mip", raw,
           (unsigned long)sa.size, (unsigned long)sa.align, n, n * TILE, (long long)n * TILE - (long long)sa.size);
  }
  // Every sparse format census, and what tens of thousands of small sparse textures cost by themselves.
  static const uint16_t all[] = {1,10,12,13,14,20,22,23,24,25,30,32,33,34,40,42,43,53,54,55,60,62,63,64,65,70,71,72,73,74,80,81,90,91,92,93,94,103,104,105,110,112,113,114,115,123,124,125,130,131,132,133,134,135,140,141,142,143,150,151,152,153,250,252,253,260};
  static const MTLTextureType ty[] = {MTLTextureType1D, MTLTextureType1DArray, MTLTextureType2D, MTLTextureType2DArray, MTLTextureTypeCube, MTLTextureTypeCubeArray, MTLTextureType3D};
  static const char *tn[] = {"1D", "1DArray", "2D", "2DArray", "Cube", "CubeArray", "3D"};
  for (uint32_t j = 0; j < 7; j++) {
    printf("d no placement-sparse %s for formats:", tn[j]); uint32_t no = 0;
    for (uint32_t i = 0; i < sizeof all / 2; i++) @autoreleasepool {
      if (all[i] >= 130 && (j < 2 || j == 6)) continue;      // Metal has no such texture at all (BC 3D aside)
      MTLTextureDescriptor *d = [MTLTextureDescriptor new];
      d.textureType = ty[j]; d.pixelFormat = all[i]; d.width = 64; d.height = j < 2 ? 1 : 64; d.depth = j == 6 ? 16 : 1; d.arrayLength = j == 1 || j == 3 || j == 5 ? 2 : 1;
      d.storageMode = MTLStorageModePrivate; d.usage = MTLTextureUsageShaderRead; d.placementSparsePageSize = MTLSparsePageSize16;
      id<MTLTexture> t = nil;
      @try { MTLSize s = [dev sparseTileSizeWithTextureType:ty[j] pixelFormat:all[i] sampleCount:1 sparsePageSize:MTLSparsePageSize16]; if (s.width) t = [dev newTextureWithDescriptor:d]; }
      @catch (NSException *x) { t = nil; }
      if (!t || !t.isSparse) { printf(" %u", all[i]); no++; }
    }
    printf(" (%u of %lu)\n", no, sizeof all / 2);
  }
  Kind k = kinds[1];
  NSMutableArray *ts = [NSMutableArray arrayWithCapacity:80000];
  uint64_t f0 = footprint(), a0 = dev.currentAllocatedSize; double t0 = ms();
  MTLTextureDescriptor *d = desc(&k, YES);
  for (uint32_t i = 0; i < 80000; i++) {
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    if (!t) { printf("d creation %u FAILED\n", i); break; }
    [ts addObject:t];
    if (ts.count % 20000 == 0) printf("d %lu sparse 64x64 textures: %.1f ms, footprint +%.1f MB, currentAllocatedSize +%.1f MB\n", (unsigned long)ts.count, ms() - t0, (footprint() - f0) / 1048576.0, (dev.currentAllocatedSize - a0) / 1048576.0);
    if (ms() - t0 > 20000) { printf("d stopped: too slow\n"); break; }
  }
  t0 = ms(); [ts removeAllObjects]; printf("d released in %.1f ms\n", ms() - t0);
}

int main(int argc, char **argv) {
  int neg = 0; const char *what = "abcd"; uint32_t nheaps = 24; int ea[5] = {0};
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--neg")) { neg = 1; what = "a"; }
    else if (!strcmp(argv[i], "--heaps") && i + 1 < argc) nheaps = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "g") && i + 2 < argc) { what = "g"; for (int j = 0; j < 2; j++) ea[j] = atoi(argv[++i]); }
    else if (!strcmp(argv[i], "h") && i + 2 < argc) { what = "h"; for (int j = 0; j < 2; j++) ea[j] = atoi(argv[++i]); }
    else if (!strcmp(argv[i], "f") && i + 4 < argc) { what = "f"; for (int j = 0; j < 4; j++) ea[j] = atoi(argv[++i]); }
    else if (!strcmp(argv[i], "e") && i + 5 < argc) { what = "e"; for (int j = 0; j < 5; j++) ea[j] = atoi(argv[++i]); }
    else what = argv[i];
  }
  const char *l = getenv("XN_GPU_LEASE_HELD");
  if (!l || strcmp(l, "1")) { fprintf(stderr, "REFUSED: XN_GPU_LEASE_HELD=1 required (run through xn_lock.py gpu)\n"); return neg ? 128 : 2; }
  setvbuf(stdout, NULL, _IOLBF, 0);
  int bad = 0;
  @autoreleasepool {
    dev = MTLCreateSystemDefaultDevice();
    if (!dev.supportsPlacementSparse || ![dev supportsFamily:MTLGPUFamilyMetal4]) { printf("no placement sparse\n"); return neg ? 128 : 77; }
    q = [dev newMTL4CommandQueue]; al = [dev newCommandAllocator]; cb = [dev newCommandBuffer];
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new]; ad.maxBufferBindCount = 2; ad.maxTextureBindCount = 1;
    at = [dev newArgumentTableWithDescriptor:ad error:nil];
    NSError *e = nil; id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&e];
    if (!lib) { printf("%s\n", e.description.UTF8String); return neg ? 128 : 1; }
    ps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"s2"] error:&e];
    psa = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sa"] error:&e];
    psd = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sd"] error:&e];
    psc = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sc"] error:&e];
    psca = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sca"] error:&e];
    psu = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"su"] error:&e];
    ps3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"s3"] error:&e];
    pwr = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"wr"] error:&e];
    rows = [dev newBufferWithLength:256 * sizeof(Row) options:0]; out = [dev newBufferWithLength:256 * PTS * 16 options:0]; up = [dev newBufferWithLength:4 << 20 options:0];
    base = new_set();
    for (id<MTLAllocation> a in @[rows, out, up, ps2, psa, psd, pwr, psc, psca, psu, ps3]) [base addAllocation:a];
    [base commit]; [base requestResidency]; [q addResidencySet:base];
    printf("device %s, API validation %s, shader validation %s\n", dev.name.UTF8String, getenv("MTL_DEBUG_LAYER") ?: "0", getenv("MTL_SHADER_VALIDATION") ?: "0");
    for (const char *p = what; *p; p++) @autoreleasepool {
      if (*p == 'a') bad += probe_a(neg);
      if (*p == 'e') bad += probe_e((uint32_t)ea[0], (uint32_t)ea[1], ea[2], ea[3], ea[4]);
      if (*p == 'f') bad += probe_f((uint32_t)ea[0], ea[1], ea[2], ea[3]);
      if (*p == 'g') bad += probe_g(ea[0], ea[1]);
      if (*p == 's') bad += probe_s();
      if (*p == 'h') probe_h((uint32_t)ea[0], (uint32_t)ea[1]);
      if (*p == 'b') probe_b(nheaps);
      if (*p == 'c') probe_c();
      if (*p == 'd') probe_d();
    }
  }
  printf("%s: %d problems\n", neg ? "--neg" : "probe", bad);
  return bad ? 1 : 0;
}
