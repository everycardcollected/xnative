// Exec_rt_instances.h: direct Metal 4 TLAS input. The owner supplies an immutable, strictly sorted snapshot of live triangle BLAS
// bindings and retains the BLASes (including the empty BLAS), mappings and buffers until every dependent operation retires. A lookup does
// not establish ownership, version or queue visibility.
#ifndef XNATIVE_EXEC_RT_INSTANCES_H
#define XNATIVE_EXEC_RT_INSTANCES_H

#include "exec_rt_direct.h"

// In only mode, guest readers still see a 64-byte TLAS header. Wave64
// walkers can ask for the previous node's parent on the first empty pop.
// With zero offsets, UINT32_MAX sends that read to +0x7ffffffc. Node zero
// is invalid too, and its parent resolves to word zero of this header.
static const uint32_t execRtEmptyTlasHeader[16] = {0};

typedef struct {
  uint64_t guest_va, resource_id;
} ExecRtBinding;

// Each output slot is a row-major MTLIndirectAccelerationStructureInstanceDescriptor.
// Contributions are a separate uint per instance for MSC RayQuery. Never
// publish the TLAS if its initially zero error word or any referenced BLAS
// error word is nonzero. The fallback ID must name a built zero-triangle BLAS.
typedef struct {
  uint64_t instances, bindings, output, contributions, errors, fallback_id;
  uint32_t count, binding_count;
} ExecRtInstanceJob;

enum {
  EXEC_RT_INSTANCE_BYTES = 72,
  EXEC_RT_INSTANCE_MISSING = 1,
  EXEC_RT_INSTANCE_FLAGS = 2,
  EXEC_RT_INSTANCE_TRANSFORM = 4
};

_Static_assert(sizeof(ExecRtInstanceJob) == 56 && sizeof(ExecRtBinding) == 16, "rt_direct_instances ABI");

// Check once when sealing a snapshot. No truncation or rounding of keys.
static inline int execRtBindingsValid(const ExecRtBinding *entries, uint32_t count) {
  if (!entries || !count) return 0;
  uint64_t prev = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t va = entries[i].guest_va;
    if (va <= prev || (va & ~0xffffffff00ull) || !entries[i].resource_id) return 0;
    prev = va;
  }
  return 1;
}

// Only fresh builds over flat instance arrays. All spans are disjoint,
// resolved Metal addresses. The binding span must be a validated snapshot.
static inline int execRtPlanInstances(const ExecBuildAS *b, ExecRtSpan instances, ExecRtSpan bindings,
                                      uint32_t count, ExecRtSpan output, ExecRtSpan contributions,
                                      ExecRtSpan errors, uint64_t fallback, ExecRtInstanceJob *job) {
  if (!b || !job || b->type != EXEC_RT_TYPE_TLAS || b->is_ptr_array || b->src_va ||
      !b->dst_va || (b->dst_va & 255) || !b->instances_va || (b->instances_va & 15) ||
      !b->instance_count || b->instance_count > (1u << 20) || !count || !fallback ||
      (b->flags & ~(EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_PREFER_FAST_BUILD)) ||
      !execRtDirectFlags(b->flags)) return 0;
  uint64_t n = b->instance_count;
  if (!execRtSpanFits(instances, n * 64, 16) ||
      !execRtSpanFits(bindings, (uint64_t)count * sizeof(ExecRtBinding), 8) ||
      !execRtSpanFits(output, n * EXEC_RT_INSTANCE_BYTES, 16) ||
      !execRtSpanFits(contributions, n * 4, 4) || !execRtSpanFits(errors, 4, 4)) return 0;
  *job = (ExecRtInstanceJob){instances.address, bindings.address, output.address,
                             contributions.address, errors.address, fallback, b->instance_count, count};
  return 1;
}

#endif
