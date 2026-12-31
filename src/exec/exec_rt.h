// exec_rt.h: Metal 4 Hardware Raytracing (MTLAccelerationStructure BLAS/TLAS registry & builder).
// For Apple Silicon Metal 4 (macOS 26.4+).
#ifndef XNATIVE_EXEC_RT_H
#define XNATIVE_EXEC_RT_H

#include <stdint.h>
#include "exec.h"
#include "gpu_abi.h"
#include "xn_ledger.h"

#ifdef __OBJC__
#import <Metal/Metal.h>

typedef struct ExecRt ExecRt;

typedef struct {
  void *ctx;
  id<MTL4ComputeCommandEncoder> (*need_stage)(void *ctx, MTLStages stage);
  void (*barrier)(void *ctx, MTLStages after, MTLStages before, BOOL alias);
  void (*dispatch_kernel)(void *ctx, id<MTLComputePipelineState> pso, const uint64_t *addrs, uint32_t naddrs, MTLSize grid);
  uint64_t (*alloc_scratch)(void *ctx, uint64_t bytes);
  uint64_t (*upload_bytes)(void *ctx, const void *src, uint64_t bytes);
  void (*write_buf)(void *ctx, id<MTLBuffer> dst, uint64_t dst_off, const void *src, uint64_t bytes);
  void (*fill_buf)(void *ctx, id<MTLBuffer> dst, uint64_t dst_off, uint64_t bytes, uint8_t value);
  void (*copy_buf)(void *ctx, id<MTLBuffer> src, uint64_t src_off, id<MTLBuffer> dst, uint64_t dst_off, uint64_t bytes);
  void (*add_resident)(void *ctx, id<MTLAllocation> alloc);
  void (*cut)(void *ctx);   // measuring only (RT_SPLIT 3), may be NULL: what follows gets an encoder of its own, behind everything before it
  void (*retire_alloc)(void *ctx, id<MTLAllocation> alloc);
  uint64_t (*cur_ticket)(void *ctx);
  uint64_t (*ended_ticket)(void *ctx);
  uint32_t (*cur_queue)(void *ctx);   // may be NULL: queue 0
} ExecRtOps;
void execRtStepBuild(uint64_t ticket, uint64_t va, uint64_t tris, int refit, int scene, int in_place);   // exec_rt_steps.inc: nothing without XNATIVE_STALL_LOOK

ExecRt *execRtCreate(id<MTLDevice> device, Mem *mem, XnLedger *ledger, uintptr_t owner,
                     id<MTLComputePipelineState> psoConvertInst,
                     id<MTLComputePipelineState> psoExtractBlas, BOOL includeVertices);
void execRtSummary(ExecRt *rt); // after queue drain
void execRtDestroy(ExecRt *rt);
void execRtLogSteps(ExecRt *rt, const ExecStream *s, uint32_t from, uint32_t to, uint64_t ticket);   // XNATIVE_RT_PLACES_LOG

// Returns GPU address of GpuRtTable when HW RT is enabled and a TLAS is registered or tracing is active; else 0.
uint64_t execRtTableGpuAddr(const ExecRt *rt);
// A ray shader starts. Faults go to the alarm ray_blind, everything else to [RAY_GIVEN], [RAY_LOST], [RAY_STATE] and [RAY_SCENE].
struct ExecRtSceneStart {
  uint32_t index;         // place in kXnRtShaders + 1
  int by_switch, indirect;   // the table was taken away by a switch of ours; indirect dispatch
  uint64_t table, frame;  // the address the shader is given
  uint64_t reached[8];    // by queue: the dispatch comes after its builds up to this ticket
  const uint32_t *root;   // the root words, NULL: not readable
  uint32_t nroot, nviews;
  uint64_t views;         // the bound view heap
};
void execRtSceneStart(ExecRt *rt, const struct ExecRtSceneStart *a);
void execRtSceneSummary(ExecRt *rt, int drained);   // once, at the end; drained: the GPU has nothing left to do
// XNATIVE_RT_SCENE_HOLD=1: objects kept for scenes that may use them. Sizes in bytes; ns_change per part let go, ns_drain per look at the kept ones.
typedef struct {
  uint64_t kept, now, now_bytes, max_bytes, longest_frames, limit_hits, scenes_off, lists, not_in, poisoned, ns_change, changes, ns_drain, drains;
  uint64_t smaller_gone;   // old copies of objects made smaller, let go
  uint64_t frame, drops_now, drops_most, drops_most_frame;   // objects dropped in one frame
} ExecRtHoldStats;
extern ExecRtHoldStats g_execRtHold;
int execRtSceneHold(const ExecRt *rt);
void execRtPlacesPack(ExecRt *rt, int fits);   // RT_PLACES: 0 when a ray shader of the pack takes an object's place for its number
int execRtEnabled(const ExecRt *rt);
// 1 when enabled in --hw-rt only mode (set once by execRtCreate, never changed).
int execRtOnly(const ExecRt *rt);

// Encode Metal 4 BLAS/TLAS build or copy directly onto the active MTL4ComputeCommandEncoder.
void execRtBuildAS(ExecRt *rt, const ExecRtOps *ops,
                   const ExecBuildAS *b, const ExecRtGeom *geoms, uint32_t ngeoms);
void execRtBuildBlasBatch(ExecRt *rt, const ExecRtOps *ops,
                          const ExecBuildAS *const *builds, uint32_t nbuilds,
                          const ExecRtGeom *geoms, uint32_t ngeoms);
// Returns the number of adjacent build/size pairs encoded, or zero
// to keep sequential handling (including beside mode and aliasing).
uint32_t execRtBuildPairs(ExecRt *rt, const ExecRtOps *ops,
                          const ExecStream *s, uint32_t first, uint32_t end);
// Consume a prefix of consecutive compact-size queries, keeping any
// missing-AS fill isolated from the AS writes. Zero means no work encoded.
uint32_t execRtCompactSizes(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *queries, uint32_t count);
void execRtCopyAS(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *c);
// Batch consecutive disjoint EXEC_RT_COPY_COMPACT / EXEC_RT_COPY_CLONE ops behind ONE pre-copy barrier and
// ONE post-copy barrier. Returns the prefix count encoded (0 means no work encoded; caller falls back to execRtCopyAS).
uint32_t execRtCopyASBatch(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *const *copies, uint32_t count);
// one BLAS batch for a run planned by execRtBlasRunCollect (exec_rt_batch.h), with
// queries[c] (WRITE_COMPACT_SIZE of builds[query_build[c]]) deferred to the batch's post-build query pass.
void execRtBuildBlasRun(ExecRt *rt, const ExecRtOps *ops,
                        const ExecBuildAS *const *builds, uint32_t nbuilds,
                        const ExecCopyAS *const *queries, const uint32_t *query_build, uint32_t nqueries,
                        const ExecRtGeom *geoms, uint32_t ngeoms);
// Physical-page check callbacks for execRtBlasRunCollect / execRtTlasRunCollect (1 = accept).
int execRtBatchBuildOk(ExecRt *rt, const ExecStream *s, const ExecBuildAS *b, const ExecCopyAS *const *pend, uint32_t npend);
int execRtJoinTailOk(ExecRt *rt, const ExecStream *s, const ExecBuildAS *b, const ExecCopyAS *const *q, uint32_t nq,
                     const ExecCopy *const *c, uint32_t nc);
int execRtBatchCompactOk(ExecRt *rt, const ExecCopyAS *q, const ExecBuildAS *const *builds, uint32_t nb,
                         const ExecCopyAS *const *pend, uint32_t npend);
int execRtBatchTlasOk(ExecRt *rt, const ExecBuildAS *t, const ExecBuildAS *const *prior, uint32_t n);
// N hazard-free TLAS builds: N converts -> 1 barrier -> N concurrent builds/refits -> 1 barrier. Returns count.
uint32_t execRtBuildTlasBatch(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *const *batch, uint32_t count,
                              const ExecRtGeom *geoms, uint32_t ngeoms);
void execRtFreed(ExecRt *rt, uint64_t va, uint64_t bytes);   // any thread; exec_rt_freed.h
void execRtInvalidateRange(ExecRt *rt, const ExecRtOps *ops, uint64_t va, uint64_t bytes);
// cumulative build counters (read-only snapshot; exec_metal diffs them around each
// RT op of a pass_prof ticket). tlas_builds / blas_builds include refits; refits counts BLAS and TLAS refits.
typedef struct { uint64_t tlas_builds, tlas_refits, blas_builds, refits, copies, compacted, post_queries; } ExecRtSubopStats;
void execRtSubopStats(ExecRt *rt, ExecRtSubopStats *out);

#endif // __OBJC__
#endif // XNATIVE_EXEC_RT_H
