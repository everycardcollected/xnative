// Do heaps in a residency set stay wired while the GPU is idle, and what do the ways of attaching sets cost? A measurement on plain Metal 4.
// Allocates placement heaps of several GB (2,560 MiB by default, half shared and half private, and 512 small private textures: about 2.51 GiB in 555
// allocations, less if the Mac has little room). Arm 1: sets on the queue (addResidencySet:), nothing done over idle_sec (10 s by default). Arm 2:
// one requestResidency before the idle time. Arm 3: requestResidency once a second during it. Arm 4: sets on each command buffer (useResidencySet:,
// at most 32): idle time, and 200 command buffers in a tight loop against sets on the queue (one by one and 8 deep, in ABBA order). Arm 5: one set
// against two: first commit, 20 commits of small changes, once a second over the idle time, and the tight loops for both ways of attaching. Recorded
// once a second: phys_footprint, device.currentAllocatedSize, ledger_tag_graphics_footprint, their differences, and the host's wired / free /
// available memory. After teardown (@autoreleasepool and an empty command buffer) nothing may be left allocated. --neg: flips one bit in a placed
// buffer on the GPU; the comparison must catch it (exit 1; errors of setup or lease exit 128). Opens Metal only with XN_GPU_LEASE_HELD=1 (else rc 2,
// with --neg 128).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/vm_page_size.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  kPageBytes = 16384u,
  kHeapBytes = 64u << 20,           // 64 MiB per placement heap
  kPagesPerHeap = kHeapBytes / kPageBytes, // 4,096 x 16 KiB pages
  kSmallTexCount = 512u,            // 512 x 64x64 RGBA8 private textures (~8 MiB) for realistic residency-set size
  kSmallTexDim = 64u,
  kParamsStride = 256u,             // 256-byte stride per slot for strict Metal constant-buffer alignment
  kMaxSetsPerCb = 32u,
  kBurstDepth = 8u,
  kMaxIdleSamples = 64u,
  kDefaultSizeMB = 2560u,           // 2.5 GiB = 40 x 64 MiB placement heaps
  kDefaultIdleSec = 10u,
  kDefaultTightCbs = 200u,
  kMutateIters = 20u,
  kMinHostHeadroomMB = 4096u,       // always leave >= 4 GiB available host headroom
};

typedef struct {
  uint64_t gpu_addr;
  uint32_t page_count;
  uint32_t heap_index;
} HeapDesc;

typedef struct {
  uint32_t num_heaps;
  uint32_t page_step;
  uint32_t epoch;
  uint32_t out_offset;
} ProbeParams;

typedef struct {
  double t_ms;
  uint64_t mtl_alloc_bytes;
  uint64_t phys_footprint_bytes;
  BOOL ledger_gfx_available;
  int64_t ledger_gfx_bytes;
  int64_t ledger_gfx_comp_bytes;
  int64_t ledger_gfx_nofoot_bytes;
  int64_t phys_minus_mtl_bytes;
  int64_t ledger_minus_mtl_bytes;
  uint64_t host_wired_bytes;
  uint64_t host_free_bytes;
  uint64_t host_avail_bytes;
  uint64_t host_compressed_bytes;
  uint64_t set_alloc_bytes;
} MemSnap;

typedef struct {
  double wall_ms;
  double gpu_ms;
  double overhead_ms;
} CbTiming;

typedef struct {
  uint32_t count;
  double total_wall_ms;
  double cbs_per_sec;
  double min_ms;
  double p50_ms;
  double p90_ms;
  double p99_ms;
  double max_ms;
  double mean_ms;
  double gpu_p50_ms;
  double gpu_mean_ms;
  double overhead_p50_ms;
  double overhead_mean_ms;
} SyncLoopStats;

typedef struct {
  uint32_t count;
  uint32_t depth;
  double total_wall_ms;
  double cpu_submit_ms;
  double cbs_per_sec;
  double wall_per_cb_ms;
  double cpu_per_cb_ms;
  double gpu_mean_ms;
} BurstLoopStats;

typedef struct {
  const char *name;
  const char *mode;
  uint32_t residency_set_count;
  uint32_t idle_sec;
  double set_commit_ms;
  double oneshot_req_ms;
  uint32_t hb_count;
  double hb_p50_ms;
  double hb_max_ms;
  double hb_total_ms;
  CbTiming warm_probe;
  CbTiming post_idle_probe;
  MemSnap snap_pre_idle;
  MemSnap snap_post_idle;
  uint32_t idle_sample_count;
  MemSnap idle_samples[kMaxIdleSamples];
  uint64_t idle_min_host_wired_bytes;
  int64_t idle_wired_drop_bytes;
  int64_t post_idle_wired_jump_bytes;
} IdleArmResult;

typedef struct {
  id<MTLDevice> dev;
  id<MTL4CommandQueue> queue;
  id<MTL4CommandAllocator> alloc[kBurstDepth];
  id<MTL4CommandBuffer> cb[kBurstDepth];
  id<MTL4ArgumentTable> argTable[kBurstDepth];
  dispatch_semaphore_t slotSem[kBurstDepth];
  id<MTLComputePipelineState> psoFill;
  id<MTLComputePipelineState> psoProbe;
  id<MTLComputePipelineState> psoCorrupt;
  id<MTLBuffer> descBuf;
  id<MTLBuffer> paramsBuf;
  id<MTLBuffer> outBuf;
  id<MTLBuffer> corruptIdxBuf;
  double t0_ms;
} GpuCtx;

static NSString *const kKernelSrc =
@"#include <metal_stdlib>\n"
 "using namespace metal;\n"
 "struct HeapDesc { uint64_t gpu_addr; uint32_t page_count; uint32_t heap_index; };\n"
 "struct ProbeParams { uint32_t num_heaps; uint32_t page_step; uint32_t epoch; uint32_t out_offset; };\n"
 "static inline uint64_t expected_word(uint32_t hi, uint32_t pg, uint32_t ep) {\n"
 "  return ((uint64_t)(hi + 1u) << 40) | ((uint64_t)(pg + 1u) << 12) | ((uint64_t)(ep & 0xFFEu) | 1uLL);\n"
 "}\n"
 "kernel void fill_heaps(device const HeapDesc *descs [[buffer(0)]],\n"
 "                       constant ProbeParams &p [[buffer(1)]],\n"
 "                       uint2 gid [[thread_position_in_grid]]) {\n"
 "  uint pg = gid.x;\n"
 "  uint hi = gid.y;\n"
 "  if (hi >= p.num_heaps) return;\n"
 "  HeapDesc d = descs[hi];\n"
 "  if (pg >= d.page_count) return;\n"
 "  device uint64_t *base = (device uint64_t *)(d.gpu_addr);\n"
 "  base[(uint64_t)pg * 2048uLL] = expected_word(d.heap_index, pg, p.epoch);\n"
 "}\n"
 "kernel void corrupt_word(device const HeapDesc *descs [[buffer(0)]],\n"
 "                         constant uint32_t &target_heap [[buffer(1)]],\n"
 "                         uint gid [[thread_position_in_grid]]) {\n"
 "  if (gid != 0u) return;\n"
 "  device uint64_t *base = (device uint64_t *)(descs[target_heap].gpu_addr);\n"
 "  base[0] ^= 2uLL;\n"
 "}\n"
 "kernel void probe_heaps(device const HeapDesc *descs [[buffer(0)]],\n"
 "                        constant ProbeParams &p [[buffer(1)]],\n"
 "                        device uint64_t *out [[buffer(2)]],\n"
 "                        uint gid [[thread_position_in_grid]]) {\n"
 "  if (gid >= p.num_heaps) return;\n"
 "  HeapDesc d = descs[gid];\n"
 "  device const uint64_t *base = (device const uint64_t *)(d.gpu_addr);\n"
 "  uint32_t step = p.page_step ? p.page_step : 1u;\n"
 "  uint64_t acc = 0uLL;\n"
 "  for (uint32_t pg = 0u; pg < d.page_count; pg += step) {\n"
 "    uint64_t v = base[(uint64_t)pg * 2048uLL];\n"
 "    acc = ((acc << 7) | (acc >> 57)) ^ v;\n"
 "  }\n"
 "  out[p.out_offset + gid] = acc;\n"
 "}\n";

static double now_ms(void) {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static uint64_t expected_word_cpu(uint32_t hi, uint32_t pg, uint32_t ep) {
  return ((uint64_t)(hi + 1u) << 40) | ((uint64_t)(pg + 1u) << 12) | ((uint64_t)(ep & 0xFFEu) | 1uLL);
}

static uint64_t expected_heap_checksum(uint32_t hi, uint32_t page_count, uint32_t page_step, uint32_t ep) {
  uint32_t step = page_step ? page_step : 1u;
  uint64_t acc = 0uLL;
  for (uint32_t pg = 0u; pg < page_count; pg += step) {
    uint64_t v = expected_word_cpu(hi, pg, ep);
    acc = ((acc << 7) | (acc >> 57)) ^ v;
  }
  return acc;
}

static BOOL verify_heap_checksums(const uint64_t *got, uint32_t num_heaps, uint32_t page_count,
                                  uint32_t page_step, uint32_t epoch, char why[256]) {
  for (uint32_t hi = 0u; hi < num_heaps; hi++) {
    uint64_t exp = expected_heap_checksum(hi, page_count, page_step, epoch);
    if (got[hi] != exp) {
      snprintf(why, 256, "residency heap checksum mismatch at heap %u: expected 0x%016llx got 0x%016llx",
               hi, (unsigned long long)exp, (unsigned long long)got[hi]);
      return NO;
    }
  }
  return YES;
}

static MemSnap capture_mem_snap(id<MTLDevice> dev, double t0_ms, uint64_t set_alloc_bytes) {
  MemSnap s;
  memset(&s, 0, sizeof s);
  s.t_ms = now_ms() - t0_ms;
  s.mtl_alloc_bytes = (uint64_t)[dev currentAllocatedSize];
  s.set_alloc_bytes = set_alloc_bytes;

  task_vm_info_data_t tv;
  memset(&tv, 0, sizeof tv);
  mach_msg_type_number_t tcnt = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&tv, &tcnt) == KERN_SUCCESS) {
    s.phys_footprint_bytes = (uint64_t)tv.phys_footprint;
    if (tcnt >= TASK_VM_INFO_REV3_COUNT) {
      s.ledger_gfx_available = YES;
      s.ledger_gfx_bytes = tv.ledger_tag_graphics_footprint;
      s.ledger_gfx_comp_bytes = tv.ledger_tag_graphics_footprint_compressed;
      s.ledger_gfx_nofoot_bytes = tv.ledger_tag_graphics_nofootprint;
    }
  }
  s.phys_minus_mtl_bytes = (int64_t)s.phys_footprint_bytes - (int64_t)s.mtl_alloc_bytes;
  s.ledger_minus_mtl_bytes = s.ledger_gfx_available
      ? (s.ledger_gfx_bytes - (int64_t)s.mtl_alloc_bytes)
      : 0;

  vm_statistics64_data_t hv;
  memset(&hv, 0, sizeof hv);
  mach_msg_type_number_t hcnt = HOST_VM_INFO64_COUNT;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&hv, &hcnt) == KERN_SUCCESS) {
    uint64_t ps = (uint64_t)vm_page_size;
    s.host_wired_bytes = (uint64_t)hv.wire_count * ps;
    s.host_free_bytes = (uint64_t)hv.free_count * ps;
    s.host_avail_bytes = ((uint64_t)hv.free_count + (uint64_t)hv.inactive_count + (uint64_t)hv.speculative_count) * ps;
    s.host_compressed_bytes = (uint64_t)hv.compressor_page_count * ps;
  }
  return s;
}

static int cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static double percentile_sorted(const double *sorted, uint32_t n, double p) {
  if (n == 0u) return 0.0;
  if (n == 1u) return sorted[0];
  double idx = p * (double)(n - 1u);
  uint32_t lo = (uint32_t)idx;
  uint32_t hi = (lo + 1u < n) ? (lo + 1u) : lo;
  double frac = idx - (double)lo;
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static void sleep_until_ms(double target_ms) {
  for (;;) {
    double rem = target_ms - now_ms();
    if (rem <= 0.0) break;
    struct timespec ts;
    uint64_t ns = (uint64_t)(rem * 1e6);
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    nanosleep(&ts, NULL);
  }
}

static BOOL commit_slot_and_wait(GpuCtx *g, uint32_t slot, CbTiming *timing, char why[256]) {
  __block NSString *errStr = nil;
  __block double gpuMs = 0.0;
  dispatch_semaphore_t sem = g->slotSem[slot];
  double t0 = now_ms();
  @autoreleasepool {
    MTL4CommitOptions *opt = [MTL4CommitOptions new];
    [opt addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
      if (fb.error) errStr = fb.error.description;
      if (fb.GPUEndTime > fb.GPUStartTime) {
        gpuMs = (fb.GPUEndTime - fb.GPUStartTime) * 1000.0;
      }
      dispatch_semaphore_signal(sem);
    }];
    const id<MTL4CommandBuffer> cbs[1] = {g->cb[slot]};
    [g->queue commit:cbs count:1 options:opt];
  }
  dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
  double wallMs = now_ms() - t0;
  if (timing) {
    timing->wall_ms = wallMs;
    timing->gpu_ms = gpuMs;
    timing->overhead_ms = (wallMs >= gpuMs) ? (wallMs - gpuMs) : 0.0;
  }
  if (errStr) {
    snprintf(why, 256, "GPU commit error: %s", errStr.UTF8String);
    return NO;
  }
  return YES;
}

static BOOL drain_empty_cb(GpuCtx *g, char why[256]) {
  [g->alloc[0] reset];
  [g->cb[0] beginCommandBufferWithAllocator:g->alloc[0]];
  [g->cb[0] endCommandBuffer];
  return commit_slot_and_wait(g, 0u, NULL, why);
}

static id<MTLHeap> make_placement_heap(id<MTLDevice> dev, NSUInteger bytes, MTLStorageMode mode,
                                       MTLSparsePageSize sparsePageSize) {
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement;
  hd.storageMode = mode;
  hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  hd.size = bytes;
  hd.maxCompatiblePlacementSparsePageSize = sparsePageSize;
  return [dev newHeapWithDescriptor:hd];
}

static id<MTLTexture> make_small_private_tex(id<MTLDevice> dev) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType2D;
  td.pixelFormat = MTLPixelFormatRGBA8Unorm;
  td.width = kSmallTexDim;
  td.height = kSmallTexDim;
  td.mipmapLevelCount = 1u;
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageShaderRead;
  td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  return [dev newTextureWithDescriptor:td];
}

static id<MTLResidencySet> make_residency_set(id<MTLDevice> dev, NSUInteger cap, NSString *label, char why[256]) {
  MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
  rsd.initialCapacity = cap;
  rsd.label = label;
  NSError *err = nil;
  id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rsd error:&err];
  if (!rs) {
    snprintf(why, 256, "newResidencySetWithDescriptor(%s) failed: %s",
             label.UTF8String, err ? err.description.UTF8String : "nil");
  }
  return rs;
}

static id<MTLResidencySet> make_unified_set(GpuCtx *g,
                                            NSArray<id<MTLHeap>> *heapsA,
                                            NSArray<id<MTLHeap>> *heapsB,
                                            NSArray<id<MTLTexture>> *smallTex,
                                            NSString *label,
                                            double *out_commit_ms,
                                            char why[256]) {
  NSUInteger cap = heapsA.count + heapsB.count + smallTex.count + 8u;
  id<MTLResidencySet> rs = make_residency_set(g->dev, cap, label, why);
  if (!rs) return nil;
  double tc0 = now_ms();
  for (id<MTLAllocation> a in @[g->descBuf, g->paramsBuf, g->outBuf, g->corruptIdxBuf]) [rs addAllocation:a];
  for (id<MTLHeap> h in heapsA) [rs addAllocation:h];
  for (id<MTLHeap> h in heapsB) [rs addAllocation:h];
  for (id<MTLTexture> t in smallTex) [rs addAllocation:t];
  [rs commit];
  if (out_commit_ms) *out_commit_ms = now_ms() - tc0;
  return rs;
}

static BOOL make_split_sets(GpuCtx *g,
                            NSArray<id<MTLHeap>> *heapsA,
                            NSArray<id<MTLHeap>> *heapsB,
                            NSArray<id<MTLTexture>> *smallTex,
                            NSString *prefix,
                            id<MTLResidencySet> __strong *outA,
                            id<MTLResidencySet> __strong *outB,
                            double *out_commit_ms,
                            char why[256]) {
  id<MTLResidencySet> rsA = make_residency_set(g->dev, heapsA.count + 4u,
                                               [prefix stringByAppendingString:@"-mem"], why);
  id<MTLResidencySet> rsB = make_residency_set(g->dev, heapsB.count + smallTex.count + 8u,
                                               [prefix stringByAppendingString:@"-exec"], why);
  if (!rsA || !rsB) return NO;
  double tc0 = now_ms();
  for (id<MTLHeap> h in heapsA) [rsA addAllocation:h];
  [rsA commit];
  for (id<MTLAllocation> a in @[g->descBuf, g->paramsBuf, g->outBuf, g->corruptIdxBuf]) [rsB addAllocation:a];
  for (id<MTLHeap> h in heapsB) [rsB addAllocation:h];
  for (id<MTLTexture> t in smallTex) [rsB addAllocation:t];
  [rsB commit];
  if (out_commit_ms) *out_commit_ms = now_ms() - tc0;
  *outA = rsA;
  *outB = rsB;
  return YES;
}

static BOOL teardown_residency_sets(GpuCtx *g, id<MTLResidencySet> const *sets, uint32_t count,
                                    BOOL queue_attached, BOOL requested_residency, char why[256]) {
  if (!drain_empty_cb(g, why)) return NO;
  if (requested_residency) {
    for (uint32_t i = 0u; i < count; i++) {
      if (sets[i]) [sets[i] endResidency];
    }
  }
  if (queue_attached) {
    for (uint32_t i = 0u; i < count; i++) {
      if (sets[i]) [g->queue removeResidencySet:sets[i]];
    }
  }
  for (uint32_t i = 0u; i < count; i++) {
    if (sets[i]) {
      [sets[i] removeAllAllocations];
      [sets[i] commit];
    }
  }
  // Empty CB drain so AGX processes endResidency / unbind deterministically before next arm or release.
  return drain_empty_cb(g, why);
}

static BOOL run_fill_private_heaps(GpuCtx *g, uint32_t priv_start, uint32_t priv_count,
                                   uint32_t page_count, uint32_t epoch,
                                   id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count,
                                   char why[256]) {
  if (cb_set_count > kMaxSetsPerCb) {
    snprintf(why, 256, "cb_set_count %u exceeds Metal cap %u", cb_set_count, kMaxSetsPerCb);
    return NO;
  }
  ProbeParams *p = (ProbeParams *)g->paramsBuf.contents;
  p[0] = (ProbeParams){priv_count, 1u, epoch, 0u};

  [g->alloc[0] reset];
  [g->cb[0] beginCommandBufferWithAllocator:g->alloc[0]];
  if (cb_set_count == 1u) {
    [g->cb[0] useResidencySet:cb_sets[0]];
  } else if (cb_set_count > 1u) {
    [g->cb[0] useResidencySets:cb_sets count:cb_set_count];
  }
  id<MTL4ComputeCommandEncoder> enc = [g->cb[0] computeCommandEncoder];
  [g->argTable[0] setAddress:(g->descBuf.gpuAddress + (uint64_t)priv_start * sizeof(HeapDesc)) atIndex:0];
  [g->argTable[0] setAddress:g->paramsBuf.gpuAddress atIndex:1];
  [enc setComputePipelineState:g->psoFill];
  [enc setArgumentTable:g->argTable[0]];
  [enc dispatchThreads:MTLSizeMake(page_count, priv_count, 1)
       threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  [enc barrierAfterStages:MTLStageDispatch
        beforeQueueStages:MTLStageDispatch
        visibilityOptions:MTL4VisibilityOptionDevice];
  [enc endEncoding];
  [g->cb[0] endCommandBuffer];
  return commit_slot_and_wait(g, 0u, NULL, why);
}

static BOOL run_corrupt_word(GpuCtx *g, uint32_t target_heap,
                             id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count,
                             char why[256]) {
  *(uint32_t *)g->corruptIdxBuf.contents = target_heap;
  [g->alloc[0] reset];
  [g->cb[0] beginCommandBufferWithAllocator:g->alloc[0]];
  if (cb_set_count == 1u) {
    [g->cb[0] useResidencySet:cb_sets[0]];
  } else if (cb_set_count > 1u) {
    [g->cb[0] useResidencySets:cb_sets count:cb_set_count];
  }
  id<MTL4ComputeCommandEncoder> enc = [g->cb[0] computeCommandEncoder];
  [g->argTable[0] setAddress:g->descBuf.gpuAddress atIndex:0];
  [g->argTable[0] setAddress:g->corruptIdxBuf.gpuAddress atIndex:1];
  [enc setComputePipelineState:g->psoCorrupt];
  [enc setArgumentTable:g->argTable[0]];
  [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [enc barrierAfterStages:MTLStageDispatch
        beforeQueueStages:MTLStageDispatch
        visibilityOptions:MTL4VisibilityOptionDevice];
  [enc endEncoding];
  [g->cb[0] endCommandBuffer];
  return commit_slot_and_wait(g, 0u, NULL, why);
}

static BOOL encode_probe_cb(GpuCtx *g, uint32_t slot, uint32_t num_heaps, uint32_t page_step, uint32_t epoch,
                            id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count, BOOL barrier,
                            char why[256]) {
  if (cb_set_count > kMaxSetsPerCb) {
    snprintf(why, 256, "cb_set_count %u exceeds Metal cap %u", cb_set_count, kMaxSetsPerCb);
    return NO;
  }
  ProbeParams *p = (ProbeParams *)((uint8_t *)g->paramsBuf.contents + (size_t)slot * kParamsStride);
  uint32_t out_off = slot * num_heaps;
  *p = (ProbeParams){num_heaps, page_step, epoch, out_off};
  uint64_t *outPtr = (uint64_t *)g->outBuf.contents + out_off;
  memset(outPtr, 0, (size_t)num_heaps * sizeof(uint64_t));

  [g->alloc[slot] reset];
  [g->cb[slot] beginCommandBufferWithAllocator:g->alloc[slot]];
  if (cb_set_count == 1u) {
    [g->cb[slot] useResidencySet:cb_sets[0]];
  } else if (cb_set_count > 1u) {
    [g->cb[slot] useResidencySets:cb_sets count:cb_set_count];
  }
  id<MTL4ComputeCommandEncoder> enc = [g->cb[slot] computeCommandEncoder];
  if (barrier) {
    [enc barrierAfterQueueStages:MTLStageDispatch
                    beforeStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
  }
  [g->argTable[slot] setAddress:g->descBuf.gpuAddress atIndex:0];
  [g->argTable[slot] setAddress:(g->paramsBuf.gpuAddress + (uint64_t)slot * kParamsStride) atIndex:1];
  [g->argTable[slot] setAddress:g->outBuf.gpuAddress atIndex:2];
  [enc setComputePipelineState:g->psoProbe];
  [enc setArgumentTable:g->argTable[slot]];
  uint32_t tg = num_heaps < 64u ? num_heaps : 64u;
  [enc dispatchThreads:MTLSizeMake(num_heaps, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
  [enc endEncoding];
  [g->cb[slot] endCommandBuffer];
  return YES;
}

static BOOL run_probe_sync(GpuCtx *g, uint32_t num_heaps, uint32_t page_count, uint32_t page_step,
                           uint32_t epoch, id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count,
                           BOOL barrier, BOOL verify, CbTiming *timing, char why[256]) {
  if (!encode_probe_cb(g, 0u, num_heaps, page_step, epoch, cb_sets, cb_set_count, barrier, why)) return NO;
  if (!commit_slot_and_wait(g, 0u, timing, why)) return NO;
  if (verify) {
    const uint64_t *got = (const uint64_t *)g->outBuf.contents;
    if (!verify_heap_checksums(got, num_heaps, page_count, page_step, epoch, why)) return NO;
  }
  return YES;
}

static BOOL run_tight_loop_sync(GpuCtx *g, uint32_t num_heaps, uint32_t page_count, uint32_t page_step,
                                uint32_t epoch, uint32_t n_cbs,
                                id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count,
                                SyncLoopStats *stats, char why[256]) {
  double *walls = calloc(n_cbs, sizeof(double));
  double *gpus = calloc(n_cbs, sizeof(double));
  double *ovhs = calloc(n_cbs, sizeof(double));
  if (!walls || !gpus || !ovhs) {
    free(walls); free(gpus); free(ovhs);
    snprintf(why, 256, "oom allocating tight-loop sample arrays");
    return NO;
  }
  uint64_t *exp = calloc(num_heaps, sizeof(uint64_t));
  if (!exp) {
    free(walls); free(gpus); free(ovhs);
    snprintf(why, 256, "oom allocating expected checksums");
    return NO;
  }
  for (uint32_t hi = 0u; hi < num_heaps; hi++) {
    exp[hi] = expected_heap_checksum(hi, page_count, page_step, epoch);
  }

  // 2 warmup CBs before timed loop.
  for (uint32_t w = 0u; w < 2u; w++) {
    if (!run_probe_sync(g, num_heaps, page_count, page_step, epoch, cb_sets, cb_set_count, NO, YES, NULL, why)) {
      free(walls); free(gpus); free(ovhs); free(exp);
      return NO;
    }
  }

  double sum_wall = 0.0, sum_gpu = 0.0, sum_ovh = 0.0;
  double t_all0 = now_ms();
  for (uint32_t i = 0u; i < n_cbs; i++) {
    CbTiming tm = {0};
    if (!encode_probe_cb(g, 0u, num_heaps, page_step, epoch, cb_sets, cb_set_count, NO, why) ||
        !commit_slot_and_wait(g, 0u, &tm, why)) {
      free(walls); free(gpus); free(ovhs); free(exp);
      return NO;
    }
    const uint64_t *got = (const uint64_t *)g->outBuf.contents;
    if (memcmp(got, exp, (size_t)num_heaps * sizeof(uint64_t)) != 0) {
      verify_heap_checksums(got, num_heaps, page_count, page_step, epoch, why);
      free(walls); free(gpus); free(ovhs); free(exp);
      return NO;
    }
    walls[i] = tm.wall_ms;
    gpus[i] = tm.gpu_ms;
    ovhs[i] = tm.overhead_ms;
    sum_wall += tm.wall_ms;
    sum_gpu += tm.gpu_ms;
    sum_ovh += tm.overhead_ms;
  }
  double total_wall = now_ms() - t_all0;

  qsort(walls, n_cbs, sizeof(double), cmp_double);
  qsort(gpus, n_cbs, sizeof(double), cmp_double);
  qsort(ovhs, n_cbs, sizeof(double), cmp_double);

  memset(stats, 0, sizeof *stats);
  stats->count = n_cbs;
  stats->total_wall_ms = total_wall;
  stats->cbs_per_sec = total_wall > 0.0 ? ((double)n_cbs * 1000.0 / total_wall) : 0.0;
  stats->min_ms = walls[0];
  stats->p50_ms = percentile_sorted(walls, n_cbs, 0.50);
  stats->p90_ms = percentile_sorted(walls, n_cbs, 0.90);
  stats->p99_ms = percentile_sorted(walls, n_cbs, 0.99);
  stats->max_ms = walls[n_cbs - 1u];
  stats->mean_ms = sum_wall / (double)n_cbs;
  stats->gpu_p50_ms = percentile_sorted(gpus, n_cbs, 0.50);
  stats->gpu_mean_ms = sum_gpu / (double)n_cbs;
  stats->overhead_p50_ms = percentile_sorted(ovhs, n_cbs, 0.50);
  stats->overhead_mean_ms = sum_ovh / (double)n_cbs;

  free(walls); free(gpus); free(ovhs); free(exp);
  return YES;
}

static BOOL run_tight_loop_burst(GpuCtx *g, uint32_t num_heaps, uint32_t page_count, uint32_t page_step,
                                 uint32_t epoch, uint32_t n_cbs,
                                 id<MTLResidencySet> const *cb_sets, uint32_t cb_set_count,
                                 BurstLoopStats *stats, char why[256]) {
  typedef struct {
    double gpu_ms[kBurstDepth];
    char err[kBurstDepth][256];
  } BurstState;

  uint64_t *exp = calloc(num_heaps, sizeof(uint64_t));
  BurstState *st = calloc(1, sizeof *st);
  if (!exp || !st) {
    free(exp); free(st);
    snprintf(why, 256, "oom allocating burst tracking state");
    return NO;
  }
  for (uint32_t hi = 0u; hi < num_heaps; hi++) {
    exp[hi] = expected_heap_checksum(hi, page_count, page_step, epoch);
  }

  BOOL in_flight[kBurstDepth] = {0};
  double sum_gpu = 0.0;
  double cpu_submit = 0.0;
  BOOL ok = YES;

  double t_all0 = now_ms();
  for (uint32_t i = 0u; i < n_cbs; i++) {
    uint32_t slot = i % kBurstDepth;
    if (in_flight[slot]) {
      dispatch_semaphore_wait(g->slotSem[slot], DISPATCH_TIME_FOREVER);
      in_flight[slot] = NO;
      if (st->err[slot][0] != '\0') {
        snprintf(why, 256, "burst GPU commit error at cb %u: %s", i - kBurstDepth, st->err[slot]);
        ok = NO;
        break;
      }
      sum_gpu += st->gpu_ms[slot];
      const uint64_t *got = (const uint64_t *)g->outBuf.contents + (size_t)slot * num_heaps;
      if (memcmp(got, exp, (size_t)num_heaps * sizeof(uint64_t)) != 0) {
        verify_heap_checksums(got, num_heaps, page_count, page_step, epoch, why);
        ok = NO;
        break;
      }
    }

    double t_sub0 = now_ms();
    if (!encode_probe_cb(g, slot, num_heaps, page_step, epoch, cb_sets, cb_set_count, NO, why)) {
      ok = NO;
      break;
    }
    st->err[slot][0] = '\0';
    st->gpu_ms[slot] = 0.0;
    dispatch_semaphore_t sem = g->slotSem[slot];
    @autoreleasepool {
      MTL4CommitOptions *opt = [MTL4CommitOptions new];
      [opt addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
        if (fb.error) {
          snprintf(st->err[slot], sizeof st->err[slot], "%s", fb.error.description.UTF8String);
        }
        if (fb.GPUEndTime > fb.GPUStartTime) {
          st->gpu_ms[slot] = (fb.GPUEndTime - fb.GPUStartTime) * 1000.0;
        }
        dispatch_semaphore_signal(sem);
      }];
      const id<MTL4CommandBuffer> cbs[1] = {g->cb[slot]};
      [g->queue commit:cbs count:1 options:opt];
    }
    cpu_submit += (now_ms() - t_sub0);
    in_flight[slot] = YES;
  }

  // Drain all slots in flight, also after an error, before st is freed.
  for (uint32_t s = 0u; s < kBurstDepth; s++) {
    if (in_flight[s]) {
      dispatch_semaphore_wait(g->slotSem[s], DISPATCH_TIME_FOREVER);
      in_flight[s] = NO;
      if (ok && st->err[s][0] != '\0') {
        snprintf(why, 256, "burst drain GPU commit error slot %u: %s", s, st->err[s]);
        ok = NO;
      } else if (ok) {
        sum_gpu += st->gpu_ms[s];
        const uint64_t *got = (const uint64_t *)g->outBuf.contents + (size_t)s * num_heaps;
        if (memcmp(got, exp, (size_t)num_heaps * sizeof(uint64_t)) != 0) {
          verify_heap_checksums(got, num_heaps, page_count, page_step, epoch, why);
          ok = NO;
        }
      }
    }
  }
  double total_wall = now_ms() - t_all0;
  free(st);
  free(exp);
  if (!ok) return NO;

  memset(stats, 0, sizeof *stats);
  stats->count = n_cbs;
  stats->depth = kBurstDepth;
  stats->total_wall_ms = total_wall;
  stats->cpu_submit_ms = cpu_submit;
  stats->cbs_per_sec = total_wall > 0.0 ? ((double)n_cbs * 1000.0 / total_wall) : 0.0;
  stats->wall_per_cb_ms = total_wall / (double)n_cbs;
  stats->cpu_per_cb_ms = cpu_submit / (double)n_cbs;
  stats->gpu_mean_ms = sum_gpu / (double)n_cbs;
  return YES;
}

static SyncLoopStats combine_sync_pair(const SyncLoopStats *a, const SyncLoopStats *b) {
  SyncLoopStats c;
  memset(&c, 0, sizeof c);
  c.count = a->count + b->count;
  c.total_wall_ms = a->total_wall_ms + b->total_wall_ms;
  c.cbs_per_sec = c.total_wall_ms > 0.0 ? ((double)c.count * 1000.0 / c.total_wall_ms) : 0.0;
  c.min_ms = a->min_ms < b->min_ms ? a->min_ms : b->min_ms;
  c.p50_ms = 0.5 * (a->p50_ms + b->p50_ms);
  c.p90_ms = 0.5 * (a->p90_ms + b->p90_ms);
  c.p99_ms = 0.5 * (a->p99_ms + b->p99_ms);
  c.max_ms = a->max_ms > b->max_ms ? a->max_ms : b->max_ms;
  c.mean_ms = (a->mean_ms * (double)a->count + b->mean_ms * (double)b->count) / (double)c.count;
  c.gpu_p50_ms = 0.5 * (a->gpu_p50_ms + b->gpu_p50_ms);
  c.gpu_mean_ms = (a->gpu_mean_ms * (double)a->count + b->gpu_mean_ms * (double)b->count) / (double)c.count;
  c.overhead_p50_ms = 0.5 * (a->overhead_p50_ms + b->overhead_p50_ms);
  c.overhead_mean_ms = (a->overhead_mean_ms * (double)a->count + b->overhead_mean_ms * (double)b->count) / (double)c.count;
  return c;
}

static BurstLoopStats combine_burst_pair(const BurstLoopStats *a, const BurstLoopStats *b) {
  BurstLoopStats c;
  memset(&c, 0, sizeof c);
  c.count = a->count + b->count;
  c.depth = a->depth;
  c.total_wall_ms = a->total_wall_ms + b->total_wall_ms;
  c.cpu_submit_ms = a->cpu_submit_ms + b->cpu_submit_ms;
  c.cbs_per_sec = c.total_wall_ms > 0.0 ? ((double)c.count * 1000.0 / c.total_wall_ms) : 0.0;
  c.wall_per_cb_ms = c.total_wall_ms / (double)c.count;
  c.cpu_per_cb_ms = c.cpu_submit_ms / (double)c.count;
  c.gpu_mean_ms = (a->gpu_mean_ms * (double)a->count + b->gpu_mean_ms * (double)b->count) / (double)c.count;
  return c;
}

static uint64_t sum_set_alloc_bytes(id<MTLResidencySet> const *sets, uint32_t count) {
  uint64_t total = 0uLL;
  for (uint32_t i = 0u; i < count; i++) {
    if (sets[i]) total += sets[i].allocatedSize;
  }
  return total;
}

static BOOL run_idle_arm(GpuCtx *g,
                         const char *name,
                         const char *mode,
                         id<MTLResidencySet> const *sets,
                         uint32_t set_count,
                         BOOL queue_attached,
                         BOOL do_oneshot_req,
                         BOOL do_1hz_hb,
                         double set_commit_ms,
                         uint32_t num_heaps,
                         uint32_t page_count,
                         uint32_t epoch,
                         uint32_t idle_sec,
                         BOOL *did_request_out,
                         IdleArmResult *res,
                         char why[256]) {
  memset(res, 0, sizeof *res);
  if (did_request_out) *did_request_out = NO;
  res->name = name;
  res->mode = mode;
  res->residency_set_count = set_count;
  res->idle_sec = idle_sec;
  res->set_commit_ms = set_commit_ms;

  id<MTLResidencySet> const *cb_sets = queue_attached ? NULL : sets;
  uint32_t cb_set_count = queue_attached ? 0u : set_count;
  uint64_t set_bytes = sum_set_alloc_bytes(sets, set_count);

  // 3 warm-up probes, so that all heaps are wired and in use before the idle time begins.
  for (uint32_t w = 0u; w < 3u; w++) {
    if (!run_probe_sync(g, num_heaps, page_count, 64u, epoch, cb_sets, cb_set_count, NO, YES,
                        (w == 2u) ? &res->warm_probe : NULL, why)) {
      return NO;
    }
  }

  res->snap_pre_idle = capture_mem_snap(g->dev, g->t0_ms, set_bytes);

  if (do_oneshot_req) {
    double t_req0 = now_ms();
    for (uint32_t i = 0u; i < set_count; i++) [sets[i] requestResidency];
    res->oneshot_req_ms = now_ms() - t_req0;
    if (did_request_out) *did_request_out = YES;
  }

  double hb_lat[kMaxIdleSamples] = {0};
  uint32_t hb_n = 0u;
  uint32_t max_samp = (idle_sec + 1u < kMaxIdleSamples) ? (idle_sec + 1u) : kMaxIdleSamples;
  double t_idle0 = now_ms();

  res->idle_samples[0] = capture_mem_snap(g->dev, g->t0_ms, set_bytes);
  res->idle_sample_count = 1u;
  uint64_t min_wired = res->idle_samples[0].host_wired_bytes;

  for (uint32_t sec = 1u; sec <= idle_sec; sec++) {
    sleep_until_ms(t_idle0 + (double)sec * 1000.0);
    if (do_1hz_hb) {
      double t_hb0 = now_ms();
      for (uint32_t i = 0u; i < set_count; i++) [sets[i] requestResidency];
      double dt = now_ms() - t_hb0;
      if (did_request_out) *did_request_out = YES;
      if (hb_n < kMaxIdleSamples) hb_lat[hb_n++] = dt;
      res->hb_total_ms += dt;
      if (dt > res->hb_max_ms) res->hb_max_ms = dt;
    }
    MemSnap s = capture_mem_snap(g->dev, g->t0_ms, set_bytes);
    if (s.host_wired_bytes < min_wired) min_wired = s.host_wired_bytes;
    if (sec < max_samp) {
      res->idle_samples[sec] = s;
      res->idle_sample_count = sec + 1u;
    }
  }

  if (hb_n > 0u) {
    qsort(hb_lat, hb_n, sizeof(double), cmp_double);
    res->hb_count = hb_n;
    res->hb_p50_ms = percentile_sorted(hb_lat, hb_n, 0.50);
  }

  // Right after the idle time: a probe that touches all heaps, committed and completed.
  if (!run_probe_sync(g, num_heaps, page_count, 64u, epoch, cb_sets, cb_set_count, NO, YES,
                      &res->post_idle_probe, why)) {
    return NO;
  }
  res->snap_post_idle = capture_mem_snap(g->dev, g->t0_ms, set_bytes);
  res->idle_min_host_wired_bytes = min_wired;
  res->idle_wired_drop_bytes = (int64_t)min_wired - (int64_t)res->snap_pre_idle.host_wired_bytes;
  uint64_t idle_end_wired = res->idle_samples[res->idle_sample_count - 1u].host_wired_bytes;
  res->post_idle_wired_jump_bytes = (int64_t)res->snap_post_idle.host_wired_bytes - (int64_t)idle_end_wired;
  return YES;
}

static void fprint_json_str(FILE *f, const char *s) {
  fputc('"', f);
  for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
    if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
    else if (*p == '\n') fputs("\\n", f);
    else if (*p == '\r') fputs("\\r", f);
    else if (*p == '\t') fputs("\\t", f);
    else if (*p < 0x20u) fprintf(f, "\\u%04x", (unsigned)*p);
    else fputc(*p, f);
  }
  fputc('"', f);
}

static double mb(uint64_t b) { return (double)b / 1048576.0; }
static double smb(int64_t b) { return (double)b / 1048576.0; }

static void fprint_mem_snap(FILE *f, const MemSnap *s) {
  fprintf(f,
          "{\"t_ms\": %.2f, \"mtl_alloc_mb\": %.2f, \"phys_footprint_mb\": %.2f, "
          "\"ledger_gfx_available\": %s, \"ledger_gfx_mb\": %.2f, "
          "\"ledger_gfx_compressed_mb\": %.2f, \"ledger_gfx_nofootprint_mb\": %.2f, "
          "\"phys_minus_mtl_mb\": %.2f, \"ledger_minus_mtl_mb\": %.2f, "
          "\"host_wired_mb\": %.2f, \"host_free_mb\": %.2f, \"host_avail_mb\": %.2f, "
          "\"host_compressed_mb\": %.2f, \"set_alloc_mb\": %.2f}",
          s->t_ms, mb(s->mtl_alloc_bytes), mb(s->phys_footprint_bytes),
          s->ledger_gfx_available ? "true" : "false", smb(s->ledger_gfx_bytes),
          smb(s->ledger_gfx_comp_bytes), smb(s->ledger_gfx_nofoot_bytes),
          smb(s->phys_minus_mtl_bytes), smb(s->ledger_minus_mtl_bytes),
          mb(s->host_wired_bytes), mb(s->host_free_bytes), mb(s->host_avail_bytes),
          mb(s->host_compressed_bytes), mb(s->set_alloc_bytes));
}

static void fprint_sync_stats(FILE *f, const SyncLoopStats *s) {
  fprintf(f,
          "{\"count\": %u, \"total_wall_ms\": %.3f, \"cbs_per_sec\": %.2f, "
          "\"min_ms\": %.4f, \"p50_ms\": %.4f, \"p90_ms\": %.4f, \"p99_ms\": %.4f, "
          "\"max_ms\": %.4f, \"mean_ms\": %.4f, \"gpu_p50_ms\": %.4f, \"gpu_mean_ms\": %.4f, "
          "\"overhead_p50_ms\": %.4f, \"overhead_mean_ms\": %.4f}",
          s->count, s->total_wall_ms, s->cbs_per_sec,
          s->min_ms, s->p50_ms, s->p90_ms, s->p99_ms,
          s->max_ms, s->mean_ms, s->gpu_p50_ms, s->gpu_mean_ms,
          s->overhead_p50_ms, s->overhead_mean_ms);
}

static void fprint_burst_stats(FILE *f, const BurstLoopStats *s) {
  fprintf(f,
          "{\"count\": %u, \"depth\": %u, \"total_wall_ms\": %.3f, \"cpu_submit_ms\": %.3f, "
          "\"cbs_per_sec\": %.2f, \"wall_per_cb_ms\": %.4f, \"cpu_per_cb_ms\": %.4f, \"gpu_mean_ms\": %.4f}",
          s->count, s->depth, s->total_wall_ms, s->cpu_submit_ms,
          s->cbs_per_sec, s->wall_per_cb_ms, s->cpu_per_cb_ms, s->gpu_mean_ms);
}

static void fprint_idle_arm(FILE *f, const IdleArmResult *r) {
  fputs("{\n      \"name\": ", f);
  fprint_json_str(f, r->name);
  fputs(",\n      \"mode\": ", f);
  fprint_json_str(f, r->mode);
  fprintf(f,
          ",\n"
          "      \"residency_set_count\": %u, \"idle_sec\": %u, \"set_commit_ms\": %.3f,\n"
          "      \"oneshot_request_residency_ms\": %.3f,\n"
          "      \"heartbeat\": {\"count\": %u, \"p50_ms\": %.4f, \"max_ms\": %.4f, \"total_ms\": %.3f},\n"
          "      \"warm_probe\": {\"wall_ms\": %.4f, \"gpu_ms\": %.4f, \"overhead_ms\": %.4f},\n"
          "      \"post_idle_probe\": {\"wall_ms\": %.4f, \"gpu_ms\": %.4f, \"overhead_ms\": %.4f},\n"
          "      \"idle_min_host_wired_mb\": %.2f, \"idle_wired_drop_mb\": %.2f, \"post_idle_wired_jump_mb\": %.2f,\n"
          "      \"snap_pre_idle\": ",
          r->residency_set_count, r->idle_sec, r->set_commit_ms,
          r->oneshot_req_ms,
          r->hb_count, r->hb_p50_ms, r->hb_max_ms, r->hb_total_ms,
          r->warm_probe.wall_ms, r->warm_probe.gpu_ms, r->warm_probe.overhead_ms,
          r->post_idle_probe.wall_ms, r->post_idle_probe.gpu_ms, r->post_idle_probe.overhead_ms,
          mb(r->idle_min_host_wired_bytes), smb(r->idle_wired_drop_bytes), smb(r->post_idle_wired_jump_bytes));
  fprint_mem_snap(f, &r->snap_pre_idle);
  fputs(",\n      \"snap_post_idle\": ", f);
  fprint_mem_snap(f, &r->snap_post_idle);
  fputs(",\n      \"idle_series\": [\n", f);
  for (uint32_t i = 0u; i < r->idle_sample_count; i++) {
    fputs("        ", f);
    fprint_mem_snap(f, &r->idle_samples[i]);
    fputs((i + 1u < r->idle_sample_count) ? ",\n" : "\n", f);
  }
  fputs("      ]\n    }", f);
}

static void print_idle_summary(const IdleArmResult *r) {
  printf("[X10 %s] mode=%s sets=%u commit=%.2fms | warm=%.3fms(gpu=%.3f) post_idle=%.3fms(gpu=%.3f,ovh=%.3f) | "
         "mtl=%.1fMB phys=%.1fMB(d=%+.1f) lgfx=%.1fMB(d=%+.1f) | wired: pre=%.1f min=%.1f(drop=%+.1f) post=%.1f(jump=%+.1f)",
         r->name, r->mode, r->residency_set_count, r->set_commit_ms,
         r->warm_probe.wall_ms, r->warm_probe.gpu_ms,
         r->post_idle_probe.wall_ms, r->post_idle_probe.gpu_ms, r->post_idle_probe.overhead_ms,
         mb(r->snap_post_idle.mtl_alloc_bytes),
         mb(r->snap_post_idle.phys_footprint_bytes), smb(r->snap_post_idle.phys_minus_mtl_bytes),
         smb(r->snap_post_idle.ledger_gfx_bytes), smb(r->snap_post_idle.ledger_minus_mtl_bytes),
         mb(r->snap_pre_idle.host_wired_bytes), mb(r->idle_min_host_wired_bytes),
         smb(r->idle_wired_drop_bytes), mb(r->snap_post_idle.host_wired_bytes),
         smb(r->post_idle_wired_jump_bytes));
  if (r->hb_count > 0u) {
    printf(" | hb_1hz(n=%u p50=%.3fms max=%.3fms)", r->hb_count, r->hb_p50_ms, r->hb_max_ms);
  } else if (r->oneshot_req_ms > 0.0) {
    printf(" | oneshot_req=%.3fms", r->oneshot_req_ms);
  }
  putchar('\n');
  fflush(stdout);
}

static BOOL parse_u32_arg(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
  if (!s || !*s) return NO;
  char *end = NULL;
  unsigned long v = strtoul(s, &end, 10);
  if (!end || *end != '\0' || v < lo || v > hi) return NO;
  *out = (uint32_t)v;
  return YES;
}

int main(int argc, char **argv) {
  int neg = 0;
  const char *json_out = NULL;
  uint32_t requested_mb = kDefaultSizeMB;
  uint32_t idle_sec = kDefaultIdleSec;
  uint32_t tight_cbs = kDefaultTightCbs;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) neg = 1;
    else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_out = argv[++i];
    else if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc) {
      if (!parse_u32_arg(argv[++i], 256u, 8192u, &requested_mb)) {
        fprintf(stderr, "invalid --size-mb (expected 256..8192)\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--idle-sec") == 0 && i + 1 < argc) {
      if (!parse_u32_arg(argv[++i], 1u, 60u, &idle_sec)) {
        fprintf(stderr, "invalid --idle-sec (expected 1..60)\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--tight-cbs") == 0 && i + 1 < argc) {
      if (!parse_u32_arg(argv[++i], 10u, 2000u, &tight_cbs)) {
        fprintf(stderr, "invalid --tight-cbs (expected 10..2000)\n");
        return 2;
      }
    } else {
      fprintf(stderr, "usage: test_x10_residency [--neg] [--json <path>] [--size-mb <N>] [--idle-sec <N>] [--tight-cbs <N>]\n");
      return 2;
    }
  }
  const int setup_err_rc = neg ? 128 : 1;

  // Opens no Metal without the GPU lock (XN_GPU_LEASE_HELD=1).
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1") != 0) {
    fprintf(stderr, "test_x10_residency REFUSED: XN_GPU_LEASE_HELD=1 required (run via ./xn gpu)\n");
    return neg ? 128 : 2;
  }

  @autoreleasepool {
    double t0_ms = now_ms();
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
      fprintf(stderr, "test_x10_residency: Metal 4 device required\n");
      return neg ? 128 : 77;
    }

    MemSnap snap_init_before_pso = capture_mem_snap(dev, t0_ms, 0uLL);

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kKernelSrc options:nil error:&err];
    if (!lib) {
      fprintf(stderr, "error: compile MSL: %s\n", err ? err.description.UTF8String : "nil");
      return setup_err_rc;
    }
    id<MTLComputePipelineState> psoFill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_heaps"] error:&err];
    id<MTLComputePipelineState> psoProbe = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"probe_heaps"] error:&err];
    id<MTLComputePipelineState> psoCorrupt = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"corrupt_word"] error:&err];
    if (!psoFill || !psoProbe || !psoCorrupt) {
      fprintf(stderr, "error: create compute PSOs: %s\n", err ? err.description.UTF8String : "nil");
      return setup_err_rc;
    }

    MemSnap snap_init_after_pso = capture_mem_snap(dev, t0_ms, 0uLL);

    // Safe sizing against both device.recommendedMaxWorkingSetSize and live host available headroom.
    uint64_t rec_max_mb = (uint64_t)[dev recommendedMaxWorkingSetSize] / 1048576uLL;
    uint64_t host_avail_mb = snap_init_after_pso.host_avail_bytes / 1048576uLL;
    uint32_t safe_mb = requested_mb;
    if (neg) {
      // Fast non-circular --neg control: 2 x 8 MiB placement heaps (1 Shared + 1 Private) -> zero sleep.
      safe_mb = 16u;
    } else {
      uint64_t rec_cap_mb = rec_max_mb / 6uLL;
      if (rec_cap_mb < 256uLL) rec_cap_mb = 256uLL;
      if (rec_cap_mb > 4096uLL) rec_cap_mb = 4096uLL;
      if (safe_mb > rec_cap_mb) safe_mb = (uint32_t)rec_cap_mb;
      if (host_avail_mb <= kMinHostHeadroomMB + 256uLL) {
        fprintf(stderr, "error: insufficient host memory headroom (avail=%llu MB, need >%u MB)\n",
                (unsigned long long)host_avail_mb, (unsigned)(kMinHostHeadroomMB + 256u));
        return setup_err_rc;
      }
      uint64_t headroom_cap_mb = host_avail_mb - kMinHostHeadroomMB;
      if (safe_mb > headroom_cap_mb) safe_mb = (uint32_t)headroom_cap_mb;
      // Round down to multiple of 128 MiB so Group A (Shared) and Group B (Private) have equal 64 MiB heap counts.
      safe_mb = (safe_mb / 128u) * 128u;
      if (safe_mb < 256u) {
        fprintf(stderr, "error: clamped workload size %u MB below minimum 256 MB\n", safe_mb);
        return setup_err_rc;
      }
    }

    const uint32_t heap_bytes = neg ? (8u << 20) : kHeapBytes;
    const uint32_t pages_per_heap = heap_bytes / kPageBytes;
    const uint32_t num_heaps = neg ? 2u : (safe_mb / 64u);
    const uint32_t half_heaps = num_heaps / 2u;
    const uint32_t small_tex_n = neg ? 4u : kSmallTexCount;
    const uint32_t epoch = 1u;

    GpuCtx g = {0};
    g.dev = dev;
    g.t0_ms = t0_ms;
    g.queue = [dev newMTL4CommandQueue];
    g.psoFill = psoFill;
    g.psoProbe = psoProbe;
    g.psoCorrupt = psoCorrupt;
    if (!g.queue) { fprintf(stderr, "error: newMTL4CommandQueue\n"); return setup_err_rc; }

    MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
    atd.maxBufferBindCount = 4;
    atd.maxTextureBindCount = 0;
    for (uint32_t s = 0u; s < kBurstDepth; s++) {
      g.alloc[s] = [dev newCommandAllocator];
      g.cb[s] = [dev newCommandBuffer];
      g.argTable[s] = [dev newArgumentTableWithDescriptor:atd error:&err];
      g.slotSem[s] = dispatch_semaphore_create(0);
      if (!g.alloc[s] || !g.cb[s] || !g.argTable[s] || !g.slotSem[s]) {
        fprintf(stderr, "error: init Metal 4 slot %u: %s\n", s, err ? err.description.UTF8String : "nil");
        return setup_err_rc;
      }
    }

    MTLResourceOptions sharedOpt = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    g.descBuf = [dev newBufferWithLength:((size_t)num_heaps * sizeof(HeapDesc) + 256u) options:sharedOpt];
    g.paramsBuf = [dev newBufferWithLength:((size_t)kBurstDepth * kParamsStride) options:sharedOpt];
    g.outBuf = [dev newBufferWithLength:((size_t)kBurstDepth * num_heaps * sizeof(uint64_t) + 256u) options:sharedOpt];
    g.corruptIdxBuf = [dev newBufferWithLength:256u options:sharedOpt];
    if (!g.descBuf || !g.paramsBuf || !g.outBuf || !g.corruptIdxBuf) {
      fprintf(stderr, "error: allocate control buffers\n");
      return setup_err_rc;
    }

    char why[256] = {0};
    int rc = 0;
    MemSnap snap_before_heaps = capture_mem_snap(dev, t0_ms, 0uLL);
    MemSnap snap_after_alloc = {0};
    MemSnap snap_after_first_dispatch = {0};
    MemSnap snap_after_teardown = {0};
    double alloc_touch_ms = 0.0;
    double teardown_ms = 0.0;

    IdleArmResult arm1 = {0}, arm2 = {0}, arm3 = {0}, arm4_idle = {0}, arm5_2set_idle = {0};
    SyncLoopStats a4_q1_s = {0}, a4_p1_s = {0}, a4_p2_s = {0}, a4_q2_s = {0};
    SyncLoopStats a4_queue_sync = {0}, a4_percb_sync = {0};
    BurstLoopStats a4_q1_b = {0}, a4_p1_b = {0}, a4_p2_b = {0}, a4_q2_b = {0};
    BurstLoopStats a4_queue_burst = {0}, a4_percb_burst = {0};

    double a5_1set_commit_ms = 0.0, a5_2set_commit_ms = 0.0;
    uint64_t a5_1set_alloc_bytes = 0uLL, a5_2set_alloc_bytes = 0uLL;
    double a5_1set_mut_add_p50_ms = 0.0, a5_1set_mut_rem_p50_ms = 0.0;
    double a5_2set_mut_add_p50_ms = 0.0, a5_2set_mut_rem_p50_ms = 0.0;
    SyncLoopStats a5_q_1set_sync = {0}, a5_q_2set_sync = {0};
    BurstLoopStats a5_q_1set_burst = {0}, a5_q_2set_burst = {0};
    SyncLoopStats a5_cb_1set_sync = {0}, a5_cb_2set_sync = {0};
    BurstLoopStats a5_cb_1set_burst = {0}, a5_cb_2set_burst = {0};

    if (!neg) {
      printf("[X10 Init] Device=%s recMaxWS=%.0fMB hostAvail=%.0fMB | workload=%uMB (%u x %uMB heaps: %u Shared + %u Private, %u small tex) idle=%us tight_cbs=%u\n",
             dev.name.UTF8String, (double)rec_max_mb, (double)host_avail_mb,
             safe_mb, num_heaps, heap_bytes >> 20, half_heaps, half_heaps, small_tex_n, idle_sec, tight_cbs);
      printf("[X10 ScratchCheck] prePSO: mtl=%.2fMB phys=%.2fMB lgfx=%.2fMB(avail=%d) | postPSO: mtl=%.2fMB phys=%.2fMB lgfx=%.2fMB (lgfx-mtl=%+.2fMB phys-mtl=%+.2fMB)\n",
             mb(snap_init_before_pso.mtl_alloc_bytes), mb(snap_init_before_pso.phys_footprint_bytes),
             smb(snap_init_before_pso.ledger_gfx_bytes), snap_init_before_pso.ledger_gfx_available,
             mb(snap_init_after_pso.mtl_alloc_bytes), mb(snap_init_after_pso.phys_footprint_bytes),
             smb(snap_init_after_pso.ledger_gfx_bytes),
             smb(snap_init_after_pso.ledger_minus_mtl_bytes), smb(snap_init_after_pso.phys_minus_mtl_bytes));
      fflush(stdout);
    }

    // All large heaps, placed buffers, small textures and the arm's residency sets live in an @autoreleasepool of their own, so that teardown has
    // freed every Metal object before leaks are measured.
    @autoreleasepool {
      NSMutableArray<id<MTLHeap>> *heapsA = [NSMutableArray arrayWithCapacity:half_heaps];
      NSMutableArray<id<MTLHeap>> *heapsB = [NSMutableArray arrayWithCapacity:half_heaps];
      NSMutableArray<id<MTLBuffer>> *bufs = [NSMutableArray arrayWithCapacity:num_heaps];
      NSMutableArray<id<MTLTexture>> *smallTex = [NSMutableArray arrayWithCapacity:small_tex_n];
      HeapDesc *descs = (HeapDesc *)g.descBuf.contents;

      // Track active residency sets for unified error cleanup inside this pool.
      id<MTLResidencySet> activeSets[2] = {nil, nil};
      uint32_t activeSetCount = 0u;
      BOOL activeQueueAttached = NO;
      BOOL activeReqRes = NO;

      double t_alloc0 = now_ms();
      MTLSizeAndAlign sharedSA = [dev heapBufferSizeAndAlignWithLength:heap_bytes options:sharedOpt];
      NSUInteger sharedHeapSize = sharedSA.size > heap_bytes ? sharedSA.size : heap_bytes;
      for (uint32_t i = 0u; i < half_heaps; i++) {
        id<MTLHeap> h = make_placement_heap(dev, sharedHeapSize, MTLStorageModeShared, MTLSparsePageSize64);
        if (!h) { snprintf(why, sizeof why, "allocate shared heap %u failed", i); rc = setup_err_rc; goto pool_cleanup; }
        id<MTLBuffer> b = [h newBufferWithLength:heap_bytes options:sharedOpt offset:0];
        if (!b || !b.contents) { snprintf(why, sizeof why, "place shared buffer %u failed", i); rc = setup_err_rc; goto pool_cleanup; }
        // Touch every 16 KiB page so all Shared pages are physically materialized in RAM.
        uint64_t *ptr = (uint64_t *)b.contents;
        for (uint32_t pg = 0u; pg < pages_per_heap; pg++) {
          ptr[(size_t)pg * 2048u] = expected_word_cpu(i, pg, epoch);
        }
        [heapsA addObject:h];
        [bufs addObject:b];
        descs[i] = (HeapDesc){b.gpuAddress, pages_per_heap, i};
      }

      MTLResourceOptions privOpt = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked;
      MTLSizeAndAlign privSA = [dev heapBufferSizeAndAlignWithLength:heap_bytes options:privOpt];
      NSUInteger privHeapSize = privSA.size > heap_bytes ? privSA.size : heap_bytes;
      for (uint32_t i = 0u; i < half_heaps; i++) {
        uint32_t hi = half_heaps + i;
        id<MTLHeap> h = make_placement_heap(dev, privHeapSize, MTLStorageModePrivate, MTLSparsePageSize16);
        if (!h) { snprintf(why, sizeof why, "allocate private heap %u failed", i); rc = setup_err_rc; goto pool_cleanup; }
        id<MTLBuffer> b = [h newBufferWithLength:heap_bytes options:privOpt offset:0];
        if (!b) { snprintf(why, sizeof why, "place private buffer %u failed", i); rc = setup_err_rc; goto pool_cleanup; }
        [heapsB addObject:h];
        [bufs addObject:b];
        descs[hi] = (HeapDesc){b.gpuAddress, pages_per_heap, hi};
      }

      for (uint32_t i = 0u; i < small_tex_n; i++) {
        id<MTLTexture> t = make_small_private_tex(dev);
        if (!t) { snprintf(why, sizeof why, "allocate small texture %u failed", i); rc = setup_err_rc; goto pool_cleanup; }
        [smallTex addObject:t];
      }
      alloc_touch_ms = now_ms() - t_alloc0;

      // Initial GPU fill of all Private placement heaps + full page-by-page (step=1) bindless verification.
      {
        double init_c_ms = 0.0;
        id<MTLResidencySet> initSet = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-init", &init_c_ms, why);
        if (!initSet) { rc = setup_err_rc; goto pool_cleanup; }
        activeSets[0] = initSet; activeSetCount = 1u; activeQueueAttached = NO; activeReqRes = NO;
        snap_after_alloc = capture_mem_snap(dev, t0_ms, initSet.allocatedSize);

        if (!run_fill_private_heaps(&g, half_heaps, half_heaps, pages_per_heap, epoch, &initSet, 1u, why)) {
          rc = setup_err_rc;
          goto pool_cleanup;
        }
        if (!run_probe_sync(&g, num_heaps, pages_per_heap, 1u, epoch, &initSet, 1u, YES, YES, NULL, why)) {
          rc = setup_err_rc;
          goto pool_cleanup;
        }
        snap_after_first_dispatch = capture_mem_snap(dev, t0_ms, initSet.allocatedSize);

        if (neg) {
          // Real non-circular GPU negative control: mutate 1 bit in Private heap 1 on GPU, re-probe & verify catch.
          if (!run_corrupt_word(&g, half_heaps, &initSet, 1u, why)) {
            rc = setup_err_rc;
            goto pool_cleanup;
          }
          if (!run_probe_sync(&g, num_heaps, pages_per_heap, 64u, epoch, &initSet, 1u, YES, YES, NULL, why)) {
            if (strstr(why, "residency heap checksum mismatch") != NULL) {
              fprintf(stderr, "test_x10_residency --neg: %s\n", why);
              rc = 1;
              goto pool_cleanup;
            }
            fprintf(stderr, "error [neg unexpected]: %s\n", why);
            rc = setup_err_rc;
            goto pool_cleanup;
          }
          fprintf(stderr, "UNEXPECTED PASS: --neg missed 1-bit GPU heap mutation\n");
          rc = 0;
          goto pool_cleanup;
        }

        if (!teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, why)) {
          rc = 1;
          goto pool_cleanup;
        }
        activeSets[0] = nil; activeSetCount = 0u;
      }

      printf("[X10 Setup] alloc+touch=%.1fms | postAlloc: mtl=%.1fMB phys=%.1fMB lgfx=%.1fMB(d=%+.1f) | "
             "post1stDispatch: mtl=%.1fMB phys=%.1fMB(d=%+.1f) lgfx=%.1fMB(d=%+.1f) hostWired=%.1fMB\n",
             alloc_touch_ms,
             mb(snap_after_alloc.mtl_alloc_bytes), mb(snap_after_alloc.phys_footprint_bytes),
             smb(snap_after_alloc.ledger_gfx_bytes), smb(snap_after_alloc.ledger_minus_mtl_bytes),
             mb(snap_after_first_dispatch.mtl_alloc_bytes), mb(snap_after_first_dispatch.phys_footprint_bytes),
             smb(snap_after_first_dispatch.phys_minus_mtl_bytes),
             smb(snap_after_first_dispatch.ledger_gfx_bytes), smb(snap_after_first_dispatch.ledger_minus_mtl_bytes),
             mb(snap_after_first_dispatch.host_wired_bytes));
      fflush(stdout);

      // Arm 1: Queue-attached addResidencySet: — no idle action across idle_sec
      @autoreleasepool {
        double c_ms = 0.0;
        id<MTLResidencySet> rs = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm1-queue-idle", &c_ms, why);
        if (!rs) { rc = 1; goto pool_cleanup; }
        [g.queue addResidencySet:rs];
        activeSets[0] = rs; activeSetCount = 1u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_idle_arm(&g, "Arm1", "queue_no_action", activeSets, 1u, YES, NO, NO, c_ms,
                          num_heaps, pages_per_heap, epoch, idle_sec, &activeReqRes, &arm1, why)) {
          rc = 1; goto pool_cleanup;
        }
        print_idle_summary(&arm1);
        if (!teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, why)) {
          rc = 1; goto pool_cleanup;
        }
        activeSets[0] = nil; activeSetCount = 0u; activeQueueAttached = NO; activeReqRes = NO;
      }

      // Arm 2: Queue-attached addResidencySet: — one-shot requestResidency before idle_sec
      @autoreleasepool {
        double c_ms = 0.0;
        id<MTLResidencySet> rs = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm2-queue-oneshot", &c_ms, why);
        if (!rs) { rc = 1; goto pool_cleanup; }
        [g.queue addResidencySet:rs];
        activeSets[0] = rs; activeSetCount = 1u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_idle_arm(&g, "Arm2", "queue_oneshot_request", activeSets, 1u, YES, YES, NO, c_ms,
                          num_heaps, pages_per_heap, epoch, idle_sec, &activeReqRes, &arm2, why)) {
          rc = 1; goto pool_cleanup;
        }
        print_idle_summary(&arm2);
        if (!teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, why)) {
          rc = 1; goto pool_cleanup;
        }
        activeSets[0] = nil; activeSetCount = 0u; activeQueueAttached = NO; activeReqRes = NO;
      }

      // Arm 3: Queue-attached addResidencySet: — 1 Hz requestResidency heartbeat across idle_sec
      @autoreleasepool {
        double c_ms = 0.0;
        id<MTLResidencySet> rs = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm3-queue-1hz", &c_ms, why);
        if (!rs) { rc = 1; goto pool_cleanup; }
        [g.queue addResidencySet:rs];
        activeSets[0] = rs; activeSetCount = 1u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_idle_arm(&g, "Arm3", "queue_1hz_heartbeat", activeSets, 1u, YES, NO, YES, c_ms,
                          num_heaps, pages_per_heap, epoch, idle_sec, &activeReqRes, &arm3, why)) {
          rc = 1; goto pool_cleanup;
        }
        print_idle_summary(&arm3);
        if (!teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, why)) {
          rc = 1; goto pool_cleanup;
        }
        activeSets[0] = nil; activeSetCount = 0u; activeQueueAttached = NO; activeReqRes = NO;
      }

      // Arm 4: Per-CB [cb useResidencySet:] (0 queue sets, <= 32 sets/CB) — idle + ABBA 200-CB tight loops
      @autoreleasepool {
        // 4a: Idle with pure per-CB [cb useResidencySet:] (zero queue residency sets attached).
        double c_ms = 0.0;
        id<MTLResidencySet> rsCb = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm4-percb", &c_ms, why);
        if (!rsCb) { rc = 1; goto pool_cleanup; }
        activeSets[0] = rsCb; activeSetCount = 1u; activeQueueAttached = NO; activeReqRes = NO;
        if (!run_idle_arm(&g, "Arm4a", "per_cb_use_residency_idle", activeSets, 1u, NO, NO, NO, c_ms,
                          num_heaps, pages_per_heap, epoch, idle_sec, &activeReqRes, &arm4_idle, why)) {
          rc = 1; goto pool_cleanup;
        }
        print_idle_summary(&arm4_idle);
        if (!teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, why)) {
          rc = 1; goto pool_cleanup;
        }
        activeSets[0] = nil; activeSetCount = 0u;

        // 4b: Balanced ABBA (Q1 -> P1 -> P2 -> Q2) tight-loop latency & throughput (tight_cbs CBs per block).
        id<MTLResidencySet> rsQ = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm4b-queue", NULL, why);
        id<MTLResidencySet> rsP = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm4b-percb", NULL, why);
        if (!rsQ || !rsP) { rc = 1; goto pool_cleanup; }

        // Block Q1 (queue-attached)
        [g.queue addResidencySet:rsQ];
        activeSets[0] = rsQ; activeSetCount = 1u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &a4_q1_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &a4_q1_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        [g.queue removeResidencySet:rsQ];
        activeQueueAttached = NO;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        // Block P1 (per-CB useResidencySet:, 0 queue sets)
        activeSets[0] = rsP; activeSetCount = 1u;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &rsP, 1u, &a4_p1_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &rsP, 1u, &a4_p1_b, why)) {
          rc = 1; goto pool_cleanup;
        }

        // Block P2 (per-CB useResidencySet:, 0 queue sets)
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &rsP, 1u, &a4_p2_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &rsP, 1u, &a4_p2_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        // Block Q2 (queue-attached)
        [g.queue addResidencySet:rsQ];
        activeSets[0] = rsQ; activeSetCount = 1u; activeQueueAttached = YES;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &a4_q2_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &a4_q2_b, why)) {
          rc = 1; goto pool_cleanup;
        }

        a4_queue_sync = combine_sync_pair(&a4_q1_s, &a4_q2_s);
        a4_percb_sync = combine_sync_pair(&a4_p1_s, &a4_p2_s);
        a4_queue_burst = combine_burst_pair(&a4_q1_b, &a4_q2_b);
        a4_percb_burst = combine_burst_pair(&a4_p1_b, &a4_p2_b);

        printf("[X10 Arm4b ABBA %u-CBx2] sync p50: queue=%.3fms(ovh=%.3f) vs per_cb=%.3fms(ovh=%.3f) ratio=%.3fx | "
               "burst(d=%u): queue=%.1f CB/s(%.3fms/cb) vs per_cb=%.1f CB/s(%.3fms/cb) ratio=%.3fx\n",
               tight_cbs,
               a4_queue_sync.p50_ms, a4_queue_sync.overhead_p50_ms,
               a4_percb_sync.p50_ms, a4_percb_sync.overhead_p50_ms,
               a4_queue_sync.p50_ms > 0.0 ? (a4_percb_sync.p50_ms / a4_queue_sync.p50_ms) : 0.0,
               kBurstDepth,
               a4_queue_burst.cbs_per_sec, a4_queue_burst.wall_per_cb_ms,
               a4_percb_burst.cbs_per_sec, a4_percb_burst.wall_per_cb_ms,
               a4_queue_burst.wall_per_cb_ms > 0.0 ? (a4_percb_burst.wall_per_cb_ms / a4_queue_burst.wall_per_cb_ms) : 0.0);
        fflush(stdout);

        [g.queue removeResidencySet:rsQ];
        activeQueueAttached = NO;
        id<MTLResidencySet> both[2] = {rsQ, rsP};
        if (!teardown_residency_sets(&g, both, 2u, NO, NO, why)) { rc = 1; goto pool_cleanup; }
        activeSets[0] = activeSets[1] = nil; activeSetCount = 0u;
      }

      // Arm 5: one MTLResidencySet against two
      @autoreleasepool {
        id<MTLResidencySet> uSet = make_unified_set(&g, heapsA, heapsB, smallTex, @"x10-arm5-unified", &a5_1set_commit_ms, why);
        id<MTLResidencySet> sSetA = nil, sSetB = nil;
        if (!uSet || !make_split_sets(&g, heapsA, heapsB, smallTex, @"x10-arm5-split", &sSetA, &sSetB, &a5_2set_commit_ms, why)) {
          rc = 1; goto pool_cleanup;
        }
        a5_1set_alloc_bytes = uSet.allocatedSize;
        a5_2set_alloc_bytes = sSetA.allocatedSize + sSetB.allocatedSize;

        // 5a: the commit of small additions and removals while the sets are resident on the queue, as the ledger commits before a texture is
        // published or memory mapped.
        id<MTLHeap> scratchHeap = make_placement_heap(dev, 16u << 20, MTLStorageModePrivate, MTLSparsePageSize16);
        if (!scratchHeap) { snprintf(why, sizeof why, "allocate Arm5 scratch heap failed"); rc = 1; goto pool_cleanup; }
        double uAdd[kMutateIters], uRem[kMutateIters], sAdd[kMutateIters], sRem[kMutateIters];

        [g.queue addResidencySet:uSet];
        activeSets[0] = uSet; activeSets[1] = nil; activeSetCount = 1u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_probe_sync(&g, num_heaps, pages_per_heap, 256u, epoch, NULL, 0u, NO, YES, NULL, why)) {
          rc = 1; goto pool_cleanup;
        }
        for (uint32_t k = 0u; k < kMutateIters; k++) {
          double t1 = now_ms();
          [uSet addAllocation:scratchHeap];
          [uSet commit];
          uAdd[k] = now_ms() - t1;

          double t2 = now_ms();
          [uSet removeAllocation:scratchHeap];
          [uSet commit];
          uRem[k] = now_ms() - t2;
        }
        [g.queue removeResidencySet:uSet];
        activeQueueAttached = NO; activeSetCount = 0u;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        id<MTLResidencySet> twoSets[2] = {sSetA, sSetB};
        [g.queue addResidencySets:twoSets count:2];
        activeSets[0] = sSetA; activeSets[1] = sSetB; activeSetCount = 2u; activeQueueAttached = YES; activeReqRes = NO;
        if (!run_probe_sync(&g, num_heaps, pages_per_heap, 256u, epoch, NULL, 0u, NO, YES, NULL, why)) {
          rc = 1; goto pool_cleanup;
        }
        for (uint32_t k = 0u; k < kMutateIters; k++) {
          double t3 = now_ms();
          [sSetB addAllocation:scratchHeap];
          [sSetB commit];
          sAdd[k] = now_ms() - t3;

          double t4 = now_ms();
          [sSetB removeAllocation:scratchHeap];
          [sSetB commit];
          sRem[k] = now_ms() - t4;
        }
        scratchHeap = nil;
        qsort(uAdd, kMutateIters, sizeof(double), cmp_double);
        qsort(uRem, kMutateIters, sizeof(double), cmp_double);
        qsort(sAdd, kMutateIters, sizeof(double), cmp_double);
        qsort(sRem, kMutateIters, sizeof(double), cmp_double);
        a5_1set_mut_add_p50_ms = percentile_sorted(uAdd, kMutateIters, 0.50);
        a5_1set_mut_rem_p50_ms = percentile_sorted(uRem, kMutateIters, 0.50);
        a5_2set_mut_add_p50_ms = percentile_sorted(sAdd, kMutateIters, 0.50);
        a5_2set_mut_rem_p50_ms = percentile_sorted(sRem, kMutateIters, 0.50);

        // 5b: two sets on the queue, requested once a second over the idle time (compare with arm 3's one set). twoSets is already attached to
        // g.queue above.
        activeReqRes = NO;
        if (!run_idle_arm(&g, "Arm5b", "queue_2sets_1hz_heartbeat", activeSets, 2u, YES, NO, YES, a5_2set_commit_ms,
                          num_heaps, pages_per_heap, epoch, idle_sec, &activeReqRes, &arm5_2set_idle, why)) {
          rc = 1; goto pool_cleanup;
        }
        print_idle_summary(&arm5_2set_idle);

        // End residency on 2-set before tight-loop ABBA so both 1-set and 2-set start clean.
        if (activeReqRes) {
          [sSetA endResidency];
          [sSetB endResidency];
        }
        [g.queue removeResidencySets:twoSets count:2];
        activeQueueAttached = NO; activeReqRes = NO;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        // 5c-queue: ABBA (1set -> 2set -> 2set -> 1set) queue-attached 200-CB tight loops.
        SyncLoopStats q1a_s = {0}, q2a_s = {0}, q2b_s = {0}, q1b_s = {0};
        BurstLoopStats q1a_b = {0}, q2a_b = {0}, q2b_b = {0}, q1b_b = {0};

        [g.queue addResidencySet:uSet];
        activeSets[0] = uSet; activeSets[1] = nil; activeSetCount = 1u; activeQueueAttached = YES;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q1a_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q1a_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        [g.queue removeResidencySet:uSet];
        activeQueueAttached = NO;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        [g.queue addResidencySets:twoSets count:2];
        activeSets[0] = sSetA; activeSets[1] = sSetB; activeSetCount = 2u; activeQueueAttached = YES;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q2a_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q2a_b, why) ||
            !run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q2b_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q2b_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        [g.queue removeResidencySets:twoSets count:2];
        activeQueueAttached = NO;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        [g.queue addResidencySet:uSet];
        activeSets[0] = uSet; activeSets[1] = nil; activeSetCount = 1u; activeQueueAttached = YES;
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q1b_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, NULL, 0u, &q1b_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        [g.queue removeResidencySet:uSet];
        activeQueueAttached = NO;
        if (!drain_empty_cb(&g, why)) { rc = 1; goto pool_cleanup; }

        a5_q_1set_sync = combine_sync_pair(&q1a_s, &q1b_s);
        a5_q_2set_sync = combine_sync_pair(&q2a_s, &q2b_s);
        a5_q_1set_burst = combine_burst_pair(&q1a_b, &q1b_b);
        a5_q_2set_burst = combine_burst_pair(&q2a_b, &q2b_b);

        // 5c-percb: ABBA (1set -> 2set -> 2set -> 1set) per-CB useResidencySet(s) 200-CB tight loops (0 queue sets).
        SyncLoopStats c1a_s = {0}, c2a_s = {0}, c2b_s = {0}, c1b_s = {0};
        BurstLoopStats c1a_b = {0}, c2a_b = {0}, c2b_b = {0}, c1b_b = {0};
        if (!run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &uSet, 1u, &c1a_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &uSet, 1u, &c1a_b, why) ||
            !run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, twoSets, 2u, &c2a_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, twoSets, 2u, &c2a_b, why) ||
            !run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, twoSets, 2u, &c2b_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, twoSets, 2u, &c2b_b, why) ||
            !run_tight_loop_sync(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &uSet, 1u, &c1b_s, why) ||
            !run_tight_loop_burst(&g, num_heaps, pages_per_heap, 256u, epoch, tight_cbs, &uSet, 1u, &c1b_b, why)) {
          rc = 1; goto pool_cleanup;
        }
        a5_cb_1set_sync = combine_sync_pair(&c1a_s, &c1b_s);
        a5_cb_2set_sync = combine_sync_pair(&c2a_s, &c2b_s);
        a5_cb_1set_burst = combine_burst_pair(&c1a_b, &c1b_b);
        a5_cb_2set_burst = combine_burst_pair(&c2a_b, &c2b_b);

        printf("[X10 Arm5 1set vs 2sets] commit: 1set=%.3fms(%.1fMB) vs 2set=%.3fms(%.1fMB) | "
               "mut_p50 add/rem: 1set=%.3f/%.3fms vs 2set=%.3f/%.3fms | "
               "Q-sync p50: 1set=%.3f vs 2set=%.3fms | CB-sync p50: 1set=%.3f vs 2set=%.3fms\n",
               a5_1set_commit_ms, mb(a5_1set_alloc_bytes), a5_2set_commit_ms, mb(a5_2set_alloc_bytes),
               a5_1set_mut_add_p50_ms, a5_1set_mut_rem_p50_ms, a5_2set_mut_add_p50_ms, a5_2set_mut_rem_p50_ms,
               a5_q_1set_sync.p50_ms, a5_q_2set_sync.p50_ms,
               a5_cb_1set_sync.p50_ms, a5_cb_2set_sync.p50_ms);
        fflush(stdout);

        id<MTLResidencySet> all3[3] = {uSet, sSetA, sSetB};
        if (!teardown_residency_sets(&g, all3, 3u, NO, NO, why)) { rc = 1; goto pool_cleanup; }
        activeSets[0] = activeSets[1] = nil; activeSetCount = 0u;
      }

    pool_cleanup: {
        double t_tear0 = now_ms();
        if (activeSetCount > 0u) {
          char cwhy[256] = {0};
          (void)teardown_residency_sets(&g, activeSets, activeSetCount, activeQueueAttached, activeReqRes, cwhy);
          activeSets[0] = activeSets[1] = nil;
          activeSetCount = 0u;
        }
        [smallTex removeAllObjects];
        [bufs removeAllObjects];
        [heapsB removeAllObjects];
        [heapsA removeAllObjects];
        teardown_ms = now_ms() - t_tear0;
      }
    }

    // Drain one final empty CB outside the @autoreleasepool so AGX finalizes deferred releases.
    {
      char dwhy[256] = {0};
      if (!drain_empty_cb(&g, dwhy) && rc == 0) {
        snprintf(why, sizeof why, "final teardown drain: %s", dwhy);
        rc = 1;
      }
    }

    if (rc != 0) {
      if (!neg && why[0]) fprintf(stderr, "error: %s\n", why);
      return rc;
    }

    snap_after_teardown = capture_mem_snap(dev, t0_ms, 0uLL);
    uint64_t reclaim_limit = snap_before_heaps.mtl_alloc_bytes + (32uLL << 20);
    if (snap_after_teardown.mtl_alloc_bytes > reclaim_limit) {
      fprintf(stderr, "error: GPU allocation leak after teardown (before=%.1fMB peak=%.1fMB after=%.1fMB limit=%.1fMB)\n",
              mb(snap_before_heaps.mtl_alloc_bytes), mb(snap_after_first_dispatch.mtl_alloc_bytes),
              mb(snap_after_teardown.mtl_alloc_bytes), mb(reclaim_limit));
      return 1;
    }

    printf("[X10 Teardown] teardown=%.1fms | mtl: before=%.1fMB peak=%.1fMB after=%.1fMB | "
           "phys: before=%.1fMB peak=%.1fMB after=%.1fMB | lgfx: peak=%.1fMB after=%.1fMB | hostWired=%.1fMB\n",
           teardown_ms,
           mb(snap_before_heaps.mtl_alloc_bytes), mb(snap_after_first_dispatch.mtl_alloc_bytes),
           mb(snap_after_teardown.mtl_alloc_bytes),
           mb(snap_before_heaps.phys_footprint_bytes), mb(snap_after_first_dispatch.phys_footprint_bytes),
           mb(snap_after_teardown.phys_footprint_bytes),
           smb(snap_after_first_dispatch.ledger_gfx_bytes), smb(snap_after_teardown.ledger_gfx_bytes),
           mb(snap_after_teardown.host_wired_bytes));

    if (json_out) {
      FILE *jf = fopen(json_out, "w");
      if (!jf) {
        fprintf(stderr, "error: cannot open --json %s\n", json_out);
        return 1;
      }
      fputs("{\n  \"device\": ", jf);
      fprint_json_str(jf, dev.name.UTF8String);
      fprintf(jf,
              ",\n"
              "  \"recommended_max_working_set_mb\": %llu,\n"
              "  \"config\": {\"requested_mb\": %u, \"actual_mb\": %u, \"num_heaps\": %u, "
              "\"shared_heaps\": %u, \"private_heaps\": %u, \"heap_mb\": %u, \"small_textures\": %u, "
              "\"idle_sec\": %u, \"tight_cbs_per_block\": %u, \"burst_depth\": %u, \"max_sets_per_cb\": %u},\n"
              "  \"setup\": {\n"
              "    \"alloc_touch_ms\": %.2f, \"teardown_ms\": %.2f,\n"
              "    \"snap_before_pso\": ",
              (unsigned long long)rec_max_mb, requested_mb, safe_mb, num_heaps,
              half_heaps, half_heaps, heap_bytes >> 20, small_tex_n,
              idle_sec, tight_cbs, kBurstDepth, kMaxSetsPerCb,
              alloc_touch_ms, teardown_ms);
      fprint_mem_snap(jf, &snap_init_before_pso);
      fputs(",\n    \"snap_after_pso\": ", jf);
      fprint_mem_snap(jf, &snap_init_after_pso);
      fputs(",\n    \"snap_before_heaps\": ", jf);
      fprint_mem_snap(jf, &snap_before_heaps);
      fputs(",\n    \"snap_after_alloc\": ", jf);
      fprint_mem_snap(jf, &snap_after_alloc);
      fputs(",\n    \"snap_after_first_dispatch\": ", jf);
      fprint_mem_snap(jf, &snap_after_first_dispatch);
      fputs(",\n    \"snap_after_teardown\": ", jf);
      fprint_mem_snap(jf, &snap_after_teardown);
      fputs("\n  },\n  \"arms\": {\n    \"arm1_queue_no_action\": ", jf);
      fprint_idle_arm(jf, &arm1);
      fputs(",\n    \"arm2_queue_oneshot_request\": ", jf);
      fprint_idle_arm(jf, &arm2);
      fputs(",\n    \"arm3_queue_1hz_heartbeat\": ", jf);
      fprint_idle_arm(jf, &arm3);
      fputs(",\n    \"arm4_per_cb\": {\n      \"idle\": ", jf);
      fprint_idle_arm(jf, &arm4_idle);
      fputs(",\n      \"tight_loop_abba\": {\n        \"queue_sync\": ", jf);
      fprint_sync_stats(jf, &a4_queue_sync);
      fputs(",\n        \"per_cb_sync\": ", jf);
      fprint_sync_stats(jf, &a4_percb_sync);
      fputs(",\n        \"queue_burst\": ", jf);
      fprint_burst_stats(jf, &a4_queue_burst);
      fputs(",\n        \"per_cb_burst\": ", jf);
      fprint_burst_stats(jf, &a4_percb_burst);
      fprintf(jf,
              ",\n        \"per_cb_vs_queue_sync_p50_ratio\": %.4f,\n"
              "        \"per_cb_vs_queue_burst_wall_ratio\": %.4f,\n"
              "        \"blocks\": {\"q1_sync\": ",
              a4_queue_sync.p50_ms > 0.0 ? (a4_percb_sync.p50_ms / a4_queue_sync.p50_ms) : 0.0,
              a4_queue_burst.wall_per_cb_ms > 0.0 ? (a4_percb_burst.wall_per_cb_ms / a4_queue_burst.wall_per_cb_ms) : 0.0);
      fprint_sync_stats(jf, &a4_q1_s);
      fputs(", \"p1_sync\": ", jf);
      fprint_sync_stats(jf, &a4_p1_s);
      fputs(", \"p2_sync\": ", jf);
      fprint_sync_stats(jf, &a4_p2_s);
      fputs(", \"q2_sync\": ", jf);
      fprint_sync_stats(jf, &a4_q2_s);
      fputs(", \"q1_burst\": ", jf);
      fprint_burst_stats(jf, &a4_q1_b);
      fputs(", \"p1_burst\": ", jf);
      fprint_burst_stats(jf, &a4_p1_b);
      fputs(", \"p2_burst\": ", jf);
      fprint_burst_stats(jf, &a4_p2_b);
      fputs(", \"q2_burst\": ", jf);
      fprint_burst_stats(jf, &a4_q2_b);
      fputs("}\n      }\n    },\n    \"arm5_unified_vs_2sets\": {\n", jf);
      fprintf(jf,
              "      \"commit_1set_ms\": %.3f, \"commit_2sets_ms\": %.3f,\n"
              "      \"alloc_1set_mb\": %.2f, \"alloc_2sets_mb\": %.2f,\n"
              "      \"mutate_p50_ms\": {\"1set_add\": %.4f, \"1set_rem\": %.4f, \"2sets_add\": %.4f, \"2sets_rem\": %.4f},\n"
              "      \"idle_2sets_1hz\": ",
              a5_1set_commit_ms, a5_2set_commit_ms,
              mb(a5_1set_alloc_bytes), mb(a5_2set_alloc_bytes),
              a5_1set_mut_add_p50_ms, a5_1set_mut_rem_p50_ms,
              a5_2set_mut_add_p50_ms, a5_2set_mut_rem_p50_ms);
      fprint_idle_arm(jf, &arm5_2set_idle);
      fputs(",\n      \"queue_1set_sync\": ", jf);
      fprint_sync_stats(jf, &a5_q_1set_sync);
      fputs(",\n      \"queue_2sets_sync\": ", jf);
      fprint_sync_stats(jf, &a5_q_2set_sync);
      fputs(",\n      \"queue_1set_burst\": ", jf);
      fprint_burst_stats(jf, &a5_q_1set_burst);
      fputs(",\n      \"queue_2sets_burst\": ", jf);
      fprint_burst_stats(jf, &a5_q_2set_burst);
      fputs(",\n      \"per_cb_1set_sync\": ", jf);
      fprint_sync_stats(jf, &a5_cb_1set_sync);
      fputs(",\n      \"per_cb_2sets_sync\": ", jf);
      fprint_sync_stats(jf, &a5_cb_2set_sync);
      fputs(",\n      \"per_cb_1set_burst\": ", jf);
      fprint_burst_stats(jf, &a5_cb_1set_burst);
      fputs(",\n      \"per_cb_2sets_burst\": ", jf);
      fprint_burst_stats(jf, &a5_cb_2set_burst);
      fputs("\n    }\n  },\n  \"reclaim_pass\": true,\n  \"verdict\": \"pass\"\n}\n", jf);
      fclose(jf);
    }

    printf("test_x10_residency: ALL 5 ARMS PASSED!\n");
    return 0;
  }
}
