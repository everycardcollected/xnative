// xn_stand_in.m: makes and fills the 1x1 stand-in textures (xn_stand_in.h).
#include "xn_stand_in.h"
#ifndef XN_STAND_IN_BYTE   // the planted fault of tests/unit/test_stand_in_gpu.m
#define XN_STAND_IN_BYTE 0
#endif
static const MTLPixelFormat kFormats[XN_STAND_IN_KINDS] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Uint, MTLPixelFormatRGBA8Sint, MTLPixelFormatDepth32Float};
static BOOL there(uint32_t type, uint32_t kind) {
  if (type == MTLTextureType2DMultisample) return NO;
  return kind != 3 || (type != MTLTextureType1D && type != MTLTextureType1DArray && type != MTLTextureType3D);
}
uint32_t xnStandInsWanted(void) {
  uint32_t n = 0;
  for (uint32_t t = 0; t < XN_STAND_IN_TYPES; t++) for (uint32_t k = 0; k < XN_STAND_IN_KINDS; k++) n += there(t, k);
  return n;
}
BOOL xnStandInsMake(id<MTLDevice> dev, id<MTLTexture> __strong out[XN_STAND_IN_TYPES][XN_STAND_IN_KINDS]) { @autoreleasepool {
  id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
  id<MTLBuffer> from = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  id<MTLBlitCommandEncoder> enc = from ? [cb blitCommandEncoder] : nil;
  BOOL ok = enc != nil;
  if (from) memset(from.contents, XN_STAND_IN_BYTE, 256);
  for (uint32_t t = 0; t < XN_STAND_IN_TYPES; t++) for (uint32_t k = 0; k < XN_STAND_IN_KINDS; k++) {
    if (!there(t, k)) continue;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = (MTLTextureType)t;
    td.pixelFormat = kFormats[k];
    td.width = 1; td.height = 1; td.depth = 1;
    td.mipmapLevelCount = 1; td.arrayLength = 1; td.sampleCount = 1;
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    id<MTLTexture> x = out[t][k] = [dev newTextureWithDescriptor:td];
    if (!x) { ok = NO; continue; }
    const uint32_t slices = t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray ? 6 : 1;
    for (uint32_t s = 0; s < slices; s++)
      [enc copyFromBuffer:from sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:256 sourceSize:MTLSizeMake(1, 1, 1)
                toTexture:x destinationSlice:s destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
  }
  if (!enc) return NO;
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  return ok && cb.status == MTLCommandBufferStatusCompleted;
} }
