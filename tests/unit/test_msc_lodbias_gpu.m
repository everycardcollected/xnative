// A sampler's mip bias from a cs_6_6 shader through Apple's converter to Metal 4, with both descriptor heaps. At 2 texels a pixel green is chosen
// without bias. SampleLevel is checked by itself, because the hardware shifts both.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "backend/msc_host.h"

#define I(x) dxilConstI32(m, (x))
#define OP(fn,...) dxilCall(m, DX_FN_##fn, (DxVal[]){__VA_ARGS__}, sizeof((DxVal[]){__VA_ARGS__})/sizeof(DxVal))
static DxVal descriptor(DxilMod *m, unsigned index, unsigned kind) {
  DxVal h = OP(CREATE_HANDLE_HEAP, I(218), I(index), dxilConstI1(m, kind == 14), dxilConstI1(m, 0));
  return OP(ANNOTATE_HANDLE, I(216), h, dxilConstResProps(m, kind, kind == 2 ? 9 : 0));
}

static id<MTLComputePipelineState> pipeline(id<MTLDevice> dev) {
  DxilMod *m = dxilModCreate(1, 1, 1, 0);
  dxilAddSfi0(m, DX_SFI_RES_HEAP_INDEXING | DX_SFI_SAMP_HEAP_INDEXING);
  dxilSetBlock(m, dxilAddBlock(m));
  DxVal t = descriptor(m, 0, 2), s = descriptor(m, 0, 14), out = descriptor(m, 1, 4107);
  DxVal f = dxilConstUndef(m, DX_TY_FLOAT), u = dxilConstUndef(m, DX_TY_I32);
  DxVal z = dxilConstF32(m, 0), g = dxilConstF32(m, 0.5f);
  DxVal samples[] = {
    OP(SAMPLE_GRAD_F32, I(63), t,s, g,g,f,f, u,u,u, g,z,f, z,g,f, f),
    OP(SAMPLE_LEVEL_F32, I(62), t,s, g,g,f,f, u,u,u, dxilConstF32(m, 1))
  };
  for (unsigned i = 0; i < 2; ++i) {
    DxVal rgb[3];
    for (unsigned j = 0; j < 3; ++j)
      rgb[j] = dxilCast(m, DX_TY_I32, DX_CAST_BITCAST, dxilExtract(m, DX_TY_FLOAT, samples[i], j));
    OP(RAW_BUF_STORE_I32, I(140), out, I(16*i), u, rgb[0],rgb[1],rgb[2],I(0),dxilConstI8(m,15),I(4));
  }
  dxilRetVoid(m);
  uint8_t *dx, *lib;
  size_t ndx, nlib;
  int rc = dxilSerialize(m, &dx, &ndx);
  dxilModFree(m);
  if (rc) return nil;
  MscCompileOpts opts = {.compat_flags = 512, .validate_dxil = 1, .has_sampler_heap = 1};
  char why[160] = {0};
  rc = mscCompileDxil(dx, ndx, &opts, &lib, &nlib, why);
  free(dx);
  if (rc) { fprintf(stderr, "MSC failed %s\n", why); return nil; }
  dispatch_data_t data = dispatch_data_create(lib, nlib, NULL, DISPATCH_DATA_DESTRUCTOR_FREE);
  NSError *err = nil;
  id<MTLLibrary> l = [dev newLibraryWithData:data error:&err];
  id<MTLFunction> fn = [l newFunctionWithName:@"main"];
  id<MTLComputePipelineState> p = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
  if (!p) NSLog(@"%@", err);
  return p;
}

int main(void) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (![dev supportsFamily:MTLGPUFamilyApple10]) return 77;
  id<MTLComputePipelineState> p = pipeline(dev);
  if (!p) return 1;
  id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                             width:4 height:4 mipmapped:YES];
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  for (unsigned l = 0; l < 3; l++) {
    uint32_t pixels[16], size = 4 >> l;
    for (unsigned i = 0; i < 16; ++i) pixels[i] = 255u << (8*l);
    [tex replaceRegion:MTLRegionMake2D(0,0,size,size) mipmapLevel:l withBytes:pixels bytesPerRow:4*size];
  }
  id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  [rs addAllocation:tex]; [rs addAllocation:buf]; [rs commit]; [q addResidencySet:rs];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 3;
  id<MTL4ArgumentTable> table = [dev newArgumentTableWithDescriptor:ad error:NULL];
  for (unsigned i = 0; i < 3; i++) [table setAddress:buf.gpuAddress + 64*i atIndex:i];
  uint64_t *heap = buf.contents;
  heap[1] = tex.gpuResourceID._impl;
  heap[3] = buf.gpuAddress + 192; heap[5] = 32;
  int failed = 0;
  for (int i = -2; i <= 2; i++) {
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.supportArgumentBuffers = YES;
    sd.mipFilter = MTLSamplerMipFilterNearest;
    sd.lodBias = abs(i) == 1 ? 1.5f*i : 0;
    float word = abs(i) == 2 ? 0.75f*i : 0;
    id<MTLSamplerState> __attribute__((objc_precise_lifetime)) sampler = [dev newSamplerStateWithDescriptor:sd];
    heap[8] = sampler.gpuResourceID._impl;
    heap[10] = 0; memcpy(&heap[10], &word, sizeof word);
    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:p]; [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cb endCommandBuffer];
    id<MTLSharedEvent> done = [dev newSharedEvent];
    [q commit:(id<MTL4CommandBuffer>[]){cb} count:1];
    [q signalEvent:done value:1];
    if (![done waitUntilSignaledValue:1 timeoutMS:10000]) return 1;
    float rgb[8]; memcpy(rgb, &heap[24], sizeof rgb);
    fprintf(stderr, "[LOD] hw=%g word=%g grad=%g,%g,%g level=%g,%g,%g\n",
            sd.lodBias, word, rgb[0],rgb[1],rgb[2],rgb[4],rgb[5],rgb[6]);
    for (int j = 0; j < 3; j++) {
      float expected = j == (abs(i) == 1 ? i + 1 : 1);
      failed |= rgb[j] != expected || rgb[j + 4] != expected;
    }
  }
  return failed;
} }
