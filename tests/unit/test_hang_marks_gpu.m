// test_hang_marks_gpu.m: on the GPU, the marks of exec_hang_marks.inc: are they readable while a marked job still runs, is it the right one, and what do they cost the processor?
// Small: the long job is bounded (it ends by itself) and lasts well under a second. Run it through the queue as kind gpu.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <time.h>
#include <unistd.h>
#include "xn_hang_marks.h"
static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void work(device uint *o [[buffer(0)]], constant uint &n [[buffer(1)]], uint i [[thread_position_in_grid]]) { uint x = i + 1; for (uint k = 0; k < n; k++) x = x * 1664525u + (x >> 7) + k; o[i & 1023] = x; }\n";
static double ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static HmRow rows[HM_ROWS];
static const MTLStages st = MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure;
static id<MTLBuffer> marks;
static void mark(id<MTL4ComputeCommandEncoder> e, uint64_t t, uint32_t j, uint32_t end) {
  [e barrierAfterEncoderStages:st beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
  [e fillBuffer:marks range:NSMakeRange(hmAt(t, j, end), HM_STEP) value:hmValue(t)];
  [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *err = nil;
  id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&err]; if (!l) { NSLog(@"%@", err); return 1; }
  id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"work"] error:&err];
  const MTLResourceOptions sh = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
  id<MTLBuffer> out = [d newBufferWithLength:4096 options:sh], num = [d newBufferWithLength:512 options:sh]; marks = [d newBufferWithLength:HM_BYTES options:sh];
  *(uint32_t *)num.contents = 100u; *(uint32_t *)((char *)num.contents + 256) = 6000000u;
  id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err]; for (id<MTLAllocation> a in @[out, num, marks]) [rs addAllocation:a]; [rs commit]; [rs requestResidency];
  id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; [q addResidencySet:rs];
  MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new]; ad.maxBufferBindCount = 2; id<MTL4ArgumentTable> at = [d newArgumentTableWithDescriptor:ad error:&err];
  [at setAddress:out.gpuAddress atIndex:0];
  id<MTLSharedEvent> done = [d newSharedEvent]; id<MTL4CommandAllocator> al = [d newCommandAllocator];
  const uint64_t t = 143369; const uint32_t slow = 2;
  id<MTL4CommandBuffer> cb = [d newCommandBuffer]; [cb beginCommandBufferWithAllocator:al]; id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder]; [e setArgumentTable:at]; [e setComputePipelineState:p];
  uint32_t *const counts = (uint32_t *)((char *)num.contents + 384); counts[0] = 512; counts[1] = 1; counts[2] = 1;
  for (uint32_t i = 0; i < 4; i++) {
    const HmJob j = {.op = i, .shader = (uint8_t)(i + 1), .size = {1, 1, 1}, .nth = i, .ind = i == slow}; const uint32_t k = hmNote(rows, t, &j);
    [at setAddress:num.gpuAddress + (i == slow ? 256 : 0) atIndex:1];
    if (j.ind) {   // as hm_begin copies the group counts
      [e barrierAfterEncoderStages:st beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
      [e copyFromBuffer:num sourceOffset:384 toBuffer:marks destinationOffset:hmSizeAt(t, k) size:HM_SIZE];
      [e barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:st visibilityOptions:MTL4VisibilityOptionDevice];
    }
    mark(e, t, k, 0); [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; mark(e, t, k, 1);
    if (j.ind) [e fillBuffer:num range:NSMakeRange(384, 12) value:7];   // written again behind the job: the line must still say 512
  }
  [e endEncoding]; [cb endCommandBuffer];
  const double a = ms(); [q commit:&cb count:1]; [q signalEvent:done value:1];
  char text[1024], seen[1024] = ""; double when = 0, first = 0;   // The count can reach the CPU after the start marker.
  while (done.signaledValue < 1 && ms() - a < 5000) {
    hmSay(text, sizeof text, rows, marks.contents, t, 1);
    if (strstr(text, "BEGAN AND NOT ENDED: 022d37ad")) { if (!first) first = ms() - a; memcpy(seen, text, sizeof seen); when = ms() - a; if (done.signaledValue >= 1) seen[0] = 0; else if (strstr(seen, "from memory: 512,1,1 groups")) break; }
    usleep(200);
  }
  const bool ended = [done waitUntilSignaledValue:1 timeoutMS:10000]; const double all = ms() - a;
  hmSay(text, sizeof text, rows, marks.contents, t, 1);
  printf("while it ran, %.2f ms after the commit (began seen at %.2f):%s\nafter %.1f ms:%s\n", when, first, seen, all, text);
  if (!ended || !seen[0] || !strstr(seen, "from memory: 512,1,1 groups") || counts[0] != 0x07070707u || !strstr(text, "all ended")) { puts("test_hang_marks_gpu: FAILED"); return 1; }
  // the processor's price: 14 marked jobs a picture against the same 14 bare, encoding only, never committed
  double best[2] = {1e9, 1e9}; enum { ROUNDS = 40, PICS = 50, JOBS = 14 };
  for (uint32_t r = 0; r < ROUNDS; r++) for (uint32_t m = 0; m < 2; m++) { @autoreleasepool {
    [al reset]; id<MTL4CommandBuffer> c = [d newCommandBuffer]; [c beginCommandBufferWithAllocator:al]; id<MTL4ComputeCommandEncoder> x = [c computeCommandEncoder]; [x setArgumentTable:at]; [x setComputePipelineState:p];
    const double b = ms();
    for (uint32_t f = 0; f < PICS; f++) for (uint32_t i = 0; i < JOBS; i++) {
      uint32_t k = 0; if (m) { const HmJob j = {.op = i, .shader = (uint8_t)(1 + i % 12)}; k = hmNote(rows, 1000 + f, &j); if (k == UINT32_MAX) k = 0; mark(x, 1000 + f, k, 0); }
      [x dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
      if (m) mark(x, 1000 + f, k, 1);
    }
    const double u = (ms() - b) / PICS; if (u < best[m]) best[m] = u;
    [x endEncoding]; [c endCommandBuffer];
  } }
  printf("processor, a picture of %d marked jobs: %.4f ms with marks, %.4f without, so %.4f ms more\ntest_hang_marks_gpu: ok\n", JOBS, best[1], best[0], best[1] - best[0]);
  return 0;
} }
