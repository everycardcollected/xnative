// Test the actual safe-math presentation kernel through a Metal 4 argument table.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec_kernels.inc"

static int check(id<MTLDevice> dev, unsigned w, unsigned h, int bench) {
  MTLCompileOptions *opts = [MTLCompileOptions new];
  opts.mathMode = MTLMathModeSafe;
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:@(exec_kernels) options:opts error:&err];
  id<MTLFunction> fn = [lib newFunctionWithName:@"comp2d"];
  id<MTLComputePipelineState> p = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
  if (!p) { NSLog(@"%@",err); return 1; }
  id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
  id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
  ad.maxBufferBindCount = 1; ad.maxTextureBindCount = 3;
  id<MTL4ArgumentTable> table = [dev newArgumentTableWithDescriptor:ad error:NULL];
  id<MTLBuffer> args = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  [rs addAllocation:args];
  [table setAddress:args.gpuAddress atIndex:0];
  uint32_t *pixels = malloc(w*h*4);
  if (!pixels) return 1;
  id<MTLTexture> tex[3];
  for (unsigned i = 0; i < 3; i++) {
    unsigned tw = i==1 && bench ? 3840 : w, th = i==1 && bench ? 2160 : h;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
      i==2 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm width:tw height:th mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = i==2 ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
    tex[i] = [dev newTextureWithDescriptor:td];
    [rs addAllocation:tex[i]];
    [table setTexture:tex[i].gpuResourceID atIndex:i];
    if (i == 2) continue;
    uint32_t *src = calloc(tw*th,4);
    if (!src) { free(pixels); return 1; }
    for (unsigned x = 0; x < tw*th; x++) {
      unsigned v = (unsigned[]){0,0,64,96,100,150,255,255}[x%8];
      src[x] = i ? (x/tw<2 ? 0xff123456 : 0) : (0xff000000 | v*0x010101);
    }
    [tex[i] replaceRegion:MTLRegionMake2D(0,0,tw,th) mipmapLevel:0 withBytes:src bytesPerRow:4*tw];
    free(src);
  }
  [rs commit]; [q addResidencySet:rs];
  int failed = 0;
  for (int pass = 0; pass < (bench ? 32 : 2); pass++) {
    int on = (pass ^ (pass>>1)) & 1;
    uint32_t values[] = {1,1,0,0,w,h,on};
    memcpy(args.contents, values, sizeof values);
    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:p]; [enc setArgumentTable:table];
    int reps = bench ? 8 : 1;
    for (int j=0; j<reps; j++) {
      if (j) [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                           visibilityOptions:MTL4VisibilityOptionDevice];
      [enc dispatchThreads:MTLSizeMake(w,h,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    }
    [enc endEncoding]; [cb endCommandBuffer];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *opt = [MTL4CommitOptions new];
    __block double ms = 0;
    [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
      (void)alloc;
      ms = f.error ? -1 : (f.GPUEndTime-f.GPUStartTime)*1000/reps;
      dispatch_semaphore_signal(done);
    }];
    [q commit:(id<MTL4CommandBuffer>[]){cb} count:1 options:opt];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC)) || ms < 0) {
      failed = 1; break;
    }
    if (bench) { fprintf(stderr,"[RCAS] %ux%u pass=%d on=%d ms=%.6f\n",w,h,pass,on,ms); continue; }
    [tex[2] getBytes:pixels bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
    for (unsigned x=0; x<w*h; x++) {
      if (x/w<2) { failed |= pixels[x] != 0xff563412; continue; }
      unsigned v = (unsigned[]){0,0,64,96,100,150,255,255}[x%8], got = pixels[x]&255;
      failed |= pixels[x] != (0xff000000 | got*0x010101);
      if (!on || v==0 || v==255) failed |= v!=got;
      if (on && x%8==3) failed |= got<=96 || got>100;
      if (on && x%8==4) failed |= got<96 || got>=100;
    }
  }
  free(pixels);
  return failed;
}

int main(int argc, char **argv) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev) return 77;
  int result = check(dev, 16, 9, 0);
  if (argc==2 && !strcmp(argv[1],"--bench")) result |= check(dev,3456,1976,1);
  fprintf(stderr,"[RCAS_TEST] rc=%d\n",result);
  return result;
} }
