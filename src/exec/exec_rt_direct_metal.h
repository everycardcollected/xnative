// exec_rt_direct_metal.h: Metal 4 triangle descriptors for the output of rt_decode_direct and rt_decode_rehydrate.
#ifndef XNATIVE_EXEC_RT_DIRECT_METAL_H
#define XNATIVE_EXEC_RT_DIRECT_METAL_H

#import <Metal/Metal.h>
#include "exec_rt_direct.h"

static inline MTL4PrimitiveAccelerationStructureDescriptor *
execRtTriangleDescriptor(const ExecRtDirectJob *jobs, const ExecRtDirectShape *shape,
                         uint32_t count, const ExecBuildAS *build, bool rehydrate) {
  if (!jobs || !shape || !build || count != build->geom_count) return nil;
  if (rehydrate ? !execRtRehydrateSupported(build, jobs, count) : !execRtDirectBuildSupported(build))
    return nil;
  uint32_t flags = build->flags;
  NSMutableArray *geometries = [NSMutableArray arrayWithCapacity:count];
  for (uint32_t i = 0; i < count; ++i) {
    if (!jobs[i].output || !jobs[i].triangles || jobs[i].triangles != shape[i].triangles ||
        (shape[i].flags & ~3u)) return nil;
    MTL4AccelerationStructureTriangleGeometryDescriptor *t =
        [MTL4AccelerationStructureTriangleGeometryDescriptor new];
    t.vertexBuffer = MTL4BufferRangeMake(jobs[i].output, 36ull * jobs[i].triangles);
    t.vertexFormat = MTLAttributeFormatFloat3;
    t.vertexStride = 12;
    t.triangleCount = jobs[i].triangles;
    t.opaque = (shape[i].flags & EXEC_RT_GEOM_OPAQUE) != 0;
    t.allowDuplicateIntersectionFunctionInvocation =
        (shape[i].flags & EXEC_RT_GEOM_NO_DUP_ANYHIT) == 0;
    [geometries addObject:t];
  }
  MTL4PrimitiveAccelerationStructureDescriptor *desc = [MTL4PrimitiveAccelerationStructureDescriptor new];
  desc.geometryDescriptors = geometries;
  if (flags & EXEC_RT_BUILD_ALLOW_UPDATE) desc.usage |= MTLAccelerationStructureUsageRefit;
  if (flags & EXEC_RT_BUILD_PREFER_FAST_BUILD) desc.usage |= MTLAccelerationStructureUsagePreferFastBuild;
  if (flags & EXEC_RT_BUILD_PREFER_FAST_TRACE) desc.usage |= MTLAccelerationStructureUsagePreferFastIntersection;
  return desc;
}

static inline MTL4PrimitiveAccelerationStructureDescriptor *
execRtDirectDescriptor(const ExecRtDirectJob *jobs, const ExecRtDirectShape *shape,
                       uint32_t count, const ExecBuildAS *build) {
  return execRtTriangleDescriptor(jobs, shape, count, build, false);
}

// Use only with rt_decode_rehydrate, when the builder import says it is a rehydration.
static inline MTL4PrimitiveAccelerationStructureDescriptor *
execRtRehydrateDescriptor(const ExecRtDirectJob *jobs, const ExecRtDirectShape *shape,
                          uint32_t count, const ExecBuildAS *build) {
  return execRtTriangleDescriptor(jobs, shape, count, build, true);
}

#endif
