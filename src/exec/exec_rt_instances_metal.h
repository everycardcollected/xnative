// exec_rt_instances_metal.h: descriptors for the output of rt_direct_instances.
#ifndef XNATIVE_EXEC_RT_INSTANCES_METAL_H
#define XNATIVE_EXEC_RT_INSTANCES_METAL_H

#import <Metal/Metal.h>
#include "exec_rt_instances.h"

_Static_assert(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) == EXEC_RT_INSTANCE_BYTES,
               "indirect instance ABI");

static inline MTL4InstanceAccelerationStructureDescriptor *
execRtInstanceDescriptor(const ExecRtInstanceJob *job) {
  if (!job || !job->count || !job->output || (job->output & 15)) return nil;
  MTL4InstanceAccelerationStructureDescriptor *desc = [MTL4InstanceAccelerationStructureDescriptor new];
  desc.instanceCount = job->count;
  desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
  desc.instanceDescriptorBuffer = MTL4BufferRangeMake(job->output, (uint64_t)job->count * EXEC_RT_INSTANCE_BYTES);
  desc.instanceDescriptorStride = EXEC_RT_INSTANCE_BYTES;
  desc.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor;
  desc.usage = MTLAccelerationStructureUsagePreferFastIntersection;
  return desc;
}

#endif
