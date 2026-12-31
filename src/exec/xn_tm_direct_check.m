// xn_tm_direct_check.m: is the layout of direct.rs that of this Mac's driver? See include/xn_tm_direct.h.
//
// Small textures of every block size lie in one heap. Copy commands write a known pattern into all their levels and slices; then the heap is
// read through a buffer that covers it, and every block has to be where xnTmDirectAt says. About 3 MiB, one command buffer.
// The pattern goes in by copies, not by the direct shader: the order is a property of the texture, whoever writes it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "xn_tm_direct.h"

typedef struct { MTLPixelFormat f; uint32_t b, px, w, h, mips, slices; } Shape;
// One full tile and many, small levels, sides that are no power of two, slices on 128 bytes and on 16 KiB, uneven levels.
static const Shape shapes[] = {
  {MTLPixelFormatBC1_RGBA, 8, 4, 300, 200, 9, 1},       {MTLPixelFormatBC1_RGBA, 8, 4, 64, 64, 7, 3},    {MTLPixelFormatBC1_RGBA, 8, 4, 512, 256, 10, 2}, {MTLPixelFormatBC1_RGBA, 8, 4, 768, 1024, 11, 1},
  {MTLPixelFormatBC7_RGBAUnorm, 16, 4, 300, 200, 9, 1}, {MTLPixelFormatBC7_RGBAUnorm, 16, 4, 64, 64, 7, 3}, {MTLPixelFormatBC7_RGBAUnorm, 16, 4, 128, 128, 8, 2}, {MTLPixelFormatBC7_RGBAUnorm, 16, 4, 768, 1024, 11, 1},
  // Fewer levels than there could be.
  {MTLPixelFormatBC1_RGBA, 8, 4, 256, 256, 7, 1},       {MTLPixelFormatBC7_RGBAUnorm, 16, 4, 256, 128, 6, 2}, {MTLPixelFormatRGBA8Unorm, 4, 1, 128, 128, 3, 1},
  {MTLPixelFormatRGBA8Unorm, 4, 1, 256, 128, 9, 1},     {MTLPixelFormatRG32Uint, 8, 1, 128, 64, 8, 1},  {MTLPixelFormatRGBA32Uint, 16, 1, 64, 128, 8, 1},
};
enum { SHAPES = sizeof shapes / sizeof *shapes, HEAP = 8 << 20, HOLE = 0xEE };

static uint32_t side(uint32_t v, uint32_t mip, uint32_t px) { v >>= mip; return ((v ? v : 1) + px - 1) / px; }
static void tag(uint32_t n, uint32_t b, uint32_t t[4]) { t[0] = n * 2654435761u; t[1] = n ^ 0x5bd1e995u; t[2] = ~t[0]; t[3] = n; (void)b; }   // t[0] alone is unique
static double ms_now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
typedef struct { __strong id q, al, cb, set, heap, alias, pat, back, done; __strong NSMutableArray *tex; } Kept;

// NULL = as expected, else what is not.
static const char *look(id<MTLDevice> dev, int fault, char why[160]) {
  Kept k = {0};
  NSError *err = nil;
  k.tex = [NSMutableArray new];
  id<MTL4CommandQueue> q = k.q = [dev newMTL4CommandQueue];
  id<MTL4CommandAllocator> al = k.al = [dev newCommandAllocator];
  id<MTL4CommandBuffer> cb = k.cb = [dev newCommandBuffer];
  id<MTLSharedEvent> done = k.done = [dev newSharedEvent];
  id<MTLResidencySet> set = k.set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
  const MTLResourceOptions priv = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked, shared = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement; hd.storageMode = MTLStorageModePrivate; hd.hazardTrackingMode = MTLHazardTrackingModeUntracked; hd.size = HEAP;
  id<MTLHeap> heap = k.heap = [dev newHeapWithDescriptor:hd];
  id<MTLBuffer> alias = k.alias = [heap newBufferWithLength:HEAP options:priv offset:0];
  id<MTLBuffer> pat = k.pat = [dev newBufferWithLength:HEAP options:shared], back = k.back = [dev newBufferWithLength:HEAP options:shared];
  if (!q || !al || !cb || !done || !set || !heap || !alias || !pat || !back) return "Metal gave no queue or memory";

  XnTmDirectMap map[SHAPES];
  uint64_t at[SHAPES], from[SHAPES], end = 0, used = 0;
  uint32_t n = 0;
  for (int i = 0; i < SHAPES; i++) {
    const Shape *s = &shapes[i];
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = s->slices > 1 ? MTLTextureType2DArray : MTLTextureType2D; d.pixelFormat = s->f; d.width = s->w; d.height = s->h;
    d.mipmapLevelCount = s->mips; d.arrayLength = s->slices; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    d.usage = MTLTextureUsageShaderRead | (s->px == 1 ? MTLTextureUsagePixelFormatView : 0);
    const MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:d];
    const MTLTextureType type = d.textureType;
    d.arrayLength = 1; d.textureType = MTLTextureType2D;      // an array of one slice would be rounded up as well
    const XnTmDirectShape sh = {s->b, s->px, s->w, s->h, s->mips, s->slices, 1, 0, [dev heapTextureSizeAndAlignWithDescriptor:d].size};
    d.arrayLength = s->slices; d.textureType = type;
    const uint32_t no = xnTmDirectMap(&sh, sa.size, &map[i]);
    if (no) { snprintf(why, 160, "%u bytes, %ux%u: no layout for Metal's size %llu (%u)", s->b, s->w, s->h, (unsigned long long)sa.size, no); return why; }
    at[i] = (end + sa.align - 1) / sa.align * sa.align;
    end = at[i] + sa.size;
    from[i] = used = (used + 255) & ~255ull;
    for (uint32_t sl = 0; sl < s->slices; sl++) for (uint32_t m = 0; m < s->mips; m++) used += (uint64_t)side(s->w, m, s->px) * side(s->h, m, s->px) * s->b;
    if (end > HEAP || used > HEAP) return "the textures do not fit";
    id<MTLTexture> t = [heap newTextureWithDescriptor:d offset:at[i]];
    if (!t) return "Metal placed no texture";
    [k.tex addObject:t];
    for (uint64_t o = from[i]; o < used; o += s->b) { uint32_t t4[4]; tag(++n, s->b, t4); memcpy((uint8_t *)pat.contents + o, t4, s->b); }
  }
  [set addAllocation:heap]; [set addAllocation:pat]; [set addAllocation:back];
  [set commit]; [set requestResidency];
  [q addResidencySet:set];
  [cb beginCommandBufferWithAllocator:al];
  id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e fillBuffer:alias range:NSMakeRange(0, HEAP) value:HOLE];
  [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:XN_TMD_VISIBLE];
  for (int i = 0; i < SHAPES; i++) {
    const Shape *s = &shapes[i];
    uint64_t o = from[i];
    for (uint32_t sl = 0; sl < s->slices; sl++) for (uint32_t m = 0; m < s->mips; m++) {
      const uint32_t w = side(s->w, m, s->px), h = side(s->h, m, s->px);
      [e copyFromBuffer:pat sourceOffset:o sourceBytesPerRow:w * s->b sourceBytesPerImage:(uint64_t)w * h * s->b sourceSize:MTLSizeMake(side(s->w, m, 1), side(s->h, m, 1), 1)
              toTexture:k.tex[(NSUInteger)i] destinationSlice:sl destinationLevel:m destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
      o += (uint64_t)w * h * s->b;
    }
  }
  [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit visibilityOptions:XN_TMD_VISIBLE];
  [e copyFromBuffer:alias sourceOffset:0 toBuffer:back destinationOffset:0 size:HEAP];
  [e endEncoding];
  [cb endCommandBuffer];
  const id<MTL4CommandBuffer> one[1] = {cb};
  [q commit:one count:1];
  [q signalEvent:done value:1];
  if (![done waitUntilSignaledValue:1 timeoutMS:2000]) {
    (void)(__bridge_retained void *)[NSMutableArray arrayWithObjects:q, al, cb, set, heap, alias, pat, back, done, k.tex, nil];   // kept for good: the GPU may still use them
    return "the GPU did not answer in 2 s";
  }
  for (int i = 0; i < SHAPES; i++) {
    const Shape *s = &shapes[i];
    if (fault == 1 && i == 1) map[i].level[1].at += 128;
    if (fault == 2 && i == SHAPES - 1) map[i].level[0].pitch++;
    const uint8_t *want = (const uint8_t *)pat.contents + from[i], *got = (const uint8_t *)back.contents + at[i];
    for (uint32_t sl = 0; sl < s->slices; sl++) for (uint32_t m = 0; m < s->mips; m++)
      for (uint32_t y = 0; y < side(s->h, m, s->px); y++) for (uint32_t x = 0; x < side(s->w, m, s->px); x++, want += s->b) {
        const uint64_t o = xnTmDirectAt(&map[i], m, sl, x, y);
        if (o + s->b <= map[i].size && !memcmp(got + o, want, s->b)) continue;
        snprintf(why, 160, "%u bytes, %ux%u slice %u level %u: block %u, %u is not at %llx", s->b, s->w, s->h, sl, m, x, y, (unsigned long long)o);
        return why;
      }
  }
  return NULL;
}

int xnTmDirectCheck(void *device, int fault) { @autoreleasepool {
  char why[160];
  const double t0 = ms_now();
  const char *no = look((__bridge id<MTLDevice>)device, fault, why);
  const double ms = ms_now() - t0;
  if (!fault) {
    xnTmDirectSetState(no ? XN_TMD_STATE_OFF : XN_TMD_STATE_ON, ms);
    if (no) fprintf(stderr, "[TM_DIRECT] OFF for this run, textures are filled by copies: %s (check %.2f ms)\n", no, ms);
    else fprintf(stderr, "[TM_DIRECT] layout as expected in %d textures (check %.2f ms)\n", (int)SHAPES, ms);
  }
  return !no;
} }
