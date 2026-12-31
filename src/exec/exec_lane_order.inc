// exec_lane_order.inc: asks the GPU what exec_lane_order.h judges, on a thread of its own from the moment the device is there. Who needs the answer (gfx_pso.c, before a proven form) waits for it, 2 s at most.
#include "exec_lane_order.h"
static _Atomic int g_lane_order = -1;   // -1 not asked, 0 no, 1 yes, 2 the question is under way
static dispatch_semaphore_t g_lane_order_done;
static NSString *lane_order_text(int plant) {
  return [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
    "#define ARGS device atomic_uint &right [[buffer(0)]], uint i [[thread_index_in_threadgroup]], uint g [[simdgroup_index_in_threadgroup]], uint l [[thread_index_in_simdgroup]], uint w [[threads_per_simdgroup]], uint p [[thread_position_in_threadgroup]]\n"
    "#define GOOD (w == 32 && g * 32 + (l%s) == i && i == p)\n"
    "kernel void order0(ARGS) { if (GOOD) atomic_fetch_add_explicit(&right, 1, memory_order_relaxed); }\n"
    "kernel void order1(ARGS, uint n [[threads_per_threadgroup]], threadgroup uint *a [[threadgroup(0)]]) {\n"   // with group memory and a wait: each looks at its neighbour's number
    "  a[i] = g * 32 + (l%s); threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "  const uint o = (i ^ 1) < n ? i ^ 1 : i;\n"
    "  if (GOOD && a[o] == o) atomic_fetch_add_explicit(&right, 1, memory_order_relaxed);\n}\n", plant ? " ^ 4" : "", plant ? " ^ 4" : ""];
}
// 1 yes, 0 no, -1 the question itself failed (then nobody knows, and the proven forms stay off as well)
static int lane_order_ask(id<MTLDevice> dev, int plant, char *say, size_t room) {
  uint32_t right[XN_LANE_KERNELS][XN_LANE_ROWS] = {{0}};
  @autoreleasepool {
    NSError *err = nil;
    id<MTLLibrary> const lib = [dev newLibraryWithSource:lane_order_text(plant) options:nil error:&err];
    id<MTLBuffer> const b = [dev newBufferWithLength:sizeof right options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> const c = [[dev newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> const e = lib && b ? [c computeCommandEncoder] : nil;
    int made = e != nil;
    if (e) {
      memset(b.contents, 0, sizeof right);
      for (uint32_t k = 0; k < XN_LANE_KERNELS && made; k++) {
        id<MTLFunction> const f = [lib newFunctionWithName:k ? @"order1" : @"order0"];
        id<MTLComputePipelineState> const p = f ? [dev newComputePipelineStateWithFunction:f error:&err] : nil;
        if (!(made = p != nil)) break;
        [e setComputePipelineState:p];
        if (k) [e setThreadgroupMemoryLength:512u * 4u atIndex:0];
        for (uint32_t i = 0; i < XN_LANE_ROWS; i++) {
          if (p.maxTotalThreadsPerThreadgroup < kXnLaneRows[i]) continue;   // counts as none of them right
          [e setBuffer:b offset:(k * XN_LANE_ROWS + i) * 4u atIndex:0];
          [e dispatchThreadgroups:MTLSizeMake(XN_LANE_GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(kXnLaneRows[i], 1, 1)];
        }
      }
      [e endEncoding]; [c commit]; [c waitUntilCompleted];
      if (c.status == MTLCommandBufferStatusCompleted) memcpy(right, b.contents, sizeof right); else { made = 0; err = c.error; }
    }
    if (!made) { snprintf(say, room, "%s", err ? err.localizedDescription.UTF8String : "no encoder"); return -1; }
  }
  return xnLaneOrderJudge(right, say, room);
}
static void lane_order_start(id<MTLDevice> dev) {   // from execCreate
  static dispatch_once_t once;   // once in a process
  __block BOOL first = NO;
  dispatch_once(&once, ^{ first = YES; g_lane_order_done = dispatch_semaphore_create(0); atomic_store(&g_lane_order, 2); });
  if (!first) return;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    char say[256];
    const int got = lane_order_ask(dev, 0, say, sizeof say), ok = got == 1;
    const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-6;
    if (ok) fprintf(stderr, "[LANE_ORDER] threads stand in their SIMD groups as the shaders need it, %u group sizes (%.0f ms, beside the start)\n", (unsigned)XN_LANE_ROWS, ms);
    else if (got < 0) fprintf(stderr, "[LANE_ORDER] !!! THE GPU COULD NOT BE ASKED HOW IT NUMBERS THREADS: %s. THE PROVEN FORMS STAY OFF (%.0f ms)\n", say, ms);
    else fprintf(stderr, "[LANE_ORDER] !!! THIS GPU NUMBERS THREADS ANOTHER WAY: %s. THE PROVEN FORMS STAY OFF, AND OTHER COMPUTE SHADERS MAY DRAW WRONG (%.0f ms)\n", say, ms);
    int asked = 2;
    atomic_compare_exchange_strong(&g_lane_order, &asked, ok);   // not after somebody has given up waiting
    dispatch_semaphore_signal(g_lane_order_done);
  });
}
// May a proven form run? 1 as well where no GPU was asked (tools that only translate).
int execLaneOrder(void) {
  int v = atomic_load(&g_lane_order);
  if (v != 2) return v != 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!dispatch_semaphore_wait(g_lane_order_done, dispatch_time(DISPATCH_TIME_NOW, 2ll * NSEC_PER_SEC))) dispatch_semaphore_signal(g_lane_order_done);   // for the next one who waits
  else { int asked = 2; if (atomic_compare_exchange_strong(&g_lane_order, &asked, 0)) fprintf(stderr, "[LANE_ORDER] !!! NO ANSWER FROM THE GPU IN 2 S: THE PROVEN FORMS STAY OFF\n"); }
  fprintf(stderr, "[LANE_ORDER] the first shaders waited %.1f ms for the answer\n", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) * 1e-6);
  return atomic_load(&g_lane_order) == 1;
}
