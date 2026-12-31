// Check both triangle decoders, BLAS builds and refits, TLAS conversion and hardware intersection on Metal 4.
#import <Foundation/Foundation.h>
#include <assert.h>
#include "exec_rt_direct_metal.h"
#include "exec_rt_prebuild.h"
#include "exec_rt_direct.inc"
#include "exec_rt_instances_metal.h"
#include "exec_rt_instances.inc"

static const char probe[] = R"(
#include <metal_raytracing>
kernel void probe(const device ulong *id [[buffer(0)]], device uint4 *hits [[buffer(1)]],
                  uint i [[thread_position_in_grid]]) {
  using namespace metal::raytracing;
  primitive_acceleration_structure blas = *(const device primitive_acceleration_structure *)id;
  intersector<triangle_data> query;
  query.assume_geometry_type(geometry_type::triangle);
  query.force_opacity(forced_opacity::opaque);
  float x = float(i) * 4.0f + 0.25f;
  auto hit = query.intersect(ray(float3(x, 0.25f, 0), float3(0, 0, 1), 0.0f, 64.0f), blas);
  if (hit.type != intersection_type::triangle) {
    hits[i] = uint4(0);
    return;
  }
  const device packed_float3 *corners = (const device packed_float3 *)hit.primitive_data;
  hits[i] = corners && corners[0].z == hit.distance ?
    uint4(1u, hit.geometry_id, hit.primitive_id, as_type<uint>(hit.distance)) : uint4(0);
}
kernel void probe_instances(const device ulong *id [[buffer(0)]], device uint4 *hits [[buffer(1)]],
                            uint i [[thread_position_in_grid]]) {
  using namespace metal::raytracing;
  instance_acceleration_structure tlas = *(const device instance_acceleration_structure *)id;
  intersector<triangle_data, instancing> query;
  query.assume_geometry_type(geometry_type::triangle);
  query.force_opacity(forced_opacity::opaque);
  uint index = i / 2;
  ray r(float3(float(index) * 32.0f + 0.25f, 0.25f, 0), float3(0, 0, 1), 0.0f, 64.0f);
  auto h = query.intersect(r, tlas, (i & 1) ? 1u : 2u);
  hits[i] = h.type == intersection_type::triangle ?
    uint4(1u, h.instance_id, h.user_instance_id, as_type<uint>(h.distance)) : uint4(0);
}
)";

typedef id<MTLBuffer> Buf;
typedef id<MTL4ComputeCommandEncoder> Encoder;
static id<MTLDevice> device;
static id<MTLResidencySet> residency;
static id<MTL4CommandQueue> queue;
static const MTLStages stages = MTLStageDispatch | MTLStageAccelerationStructure;
static const MTL4VisibilityOptions visibility = MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias;

static Buf buffer(NSUInteger n) {
  Buf b = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
  assert(b);
  [residency addAllocation:b];
  return b;
}

static void submit(void (^encode)(Encoder)) {
  id<MTL4CommandAllocator> alloc = [device newCommandAllocator];
  id<MTL4CommandBuffer> cb = [device newCommandBuffer];
  [cb beginCommandBufferWithAllocator:alloc];
  Encoder e = [cb computeCommandEncoder];
  [e barrierAfterQueueStages:stages beforeStages:stages visibilityOptions:visibility];
  encode(e);
  [e barrierAfterStages:stages beforeQueueStages:stages visibilityOptions:visibility];
  [e endEncoding];
  [cb endCommandBuffer];
  [residency commit];
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  MTL4CommitOptions *opt = [MTL4CommitOptions new];
  [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    (void)alloc;
    if (f.error) NSLog(@"%@", f.error);
    assert(!f.error);
    dispatch_semaphore_signal(done);
  }];
  const id<MTL4CommandBuffer> list[] = {cb};
  [queue commit:list count:1 options:opt];
  assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15*NSEC_PER_SEC)));
}

static void runKernel(Encoder e, id<MTLComputePipelineState> p, Buf a, Buf b, unsigned n) {
  MTL4ArgumentTableDescriptor *desc = [MTL4ArgumentTableDescriptor new];
  desc.maxBufferBindCount = 2;
  id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:desc error:NULL];
  assert(table);
  [table setAddress:a.gpuAddress atIndex:0];
  if (b) [table setAddress:b.gpuAddress atIndex:1];
  [e setComputePipelineState:p];
  [e setArgumentTable:table];
  [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN(n, 64u), 1, 1)];
  [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:visibility];
}

#ifdef XN_TEST_RAY_QUERY
#include "rt_query_msc.h"
#endif

static void testInstances(id<MTLLibrary> lib, id<MTLAccelerationStructure> blas) {
  enum { count = 6 };
  typedef struct {
    float row[12];
    uint32_t id_mask, contribution_flags;
    uint64_t va;
  } Guest;
  _Static_assert(sizeof(Guest) == 64, "guest stride");
  id<MTLComputePipelineState> convert = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"rt_direct_instances"] error:NULL];
  id<MTLComputePipelineState> trace = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"probe_instances"] error:NULL];
  assert(convert && trace);
  Buf src = buffer(count * 64), bindings = buffer(3 * sizeof(ExecRtBinding));
  Buf args = buffer(sizeof(ExecRtInstanceJob)), inst = buffer(count * EXEC_RT_INSTANCE_BYTES + 16);
  Buf contributions = buffer(count * 4 + 16), errors = buffer(4);
  uint64_t resource = blas.gpuResourceID._impl;
  ExecRtBinding entries[] = {{0x10000, resource}, {0x100000000ull, resource}, {0xffffffff00ull, resource}};
  assert(execRtBindingsValid(entries, 3));
  memcpy(bindings.contents, entries, sizeof entries);
  Guest *g = src.contents;
  for (uint32_t i = 0; i < count; ++i) {
    g[i] = (Guest){{1,0,0,32*i, 0,1,0,0, 0,0,1,i},
                    ((i == 1 ? 0u : 1u) << 24) | (0x800001 + i),
                    ((0xc0u | i) << 24) | (0xf00000 + i), i == 1 ? 0 : entries[i % 3].guest_va};
  }
  memset(g[5].row, 0, sizeof g[5].row);
  // A singular instance with no extent still occupies its original slot.
  Buf zero = buffer(64);
  MTL4AccelerationStructureTriangleGeometryDescriptor *tri =
      [MTL4AccelerationStructureTriangleGeometryDescriptor new];
  tri.vertexBuffer = MTL4BufferRangeMake(zero.gpuAddress, zero.length);
  tri.vertexFormat = MTLAttributeFormatFloat3;
  tri.vertexStride = 12;
  tri.triangleCount = 0;
  MTL4PrimitiveAccelerationStructureDescriptor *emptyDesc = [MTL4PrimitiveAccelerationStructureDescriptor new];
  emptyDesc.geometryDescriptors = @[tri];
  MTLAccelerationStructureSizes emptySize = [device accelerationStructureSizesWithDescriptor:emptyDesc];
  id<MTLAccelerationStructure> empty = [device newAccelerationStructureWithSize:emptySize.accelerationStructureSize];
  assert(empty);
  [residency addAllocation:empty];
  Buf temp = buffer(MAX(emptySize.buildScratchBufferSize, 256u));
  uint64_t emptyID = empty.gpuResourceID._impl;
  ExecBuildAS b = {.dst_va = 0x10000, .instances_va = 0x20000, .instance_count = count,
                   .type = EXEC_RT_TYPE_TLAS, .flags = EXEC_RT_BUILD_PREFER_FAST_TRACE};
#define SPAN(buf) (ExecRtSpan){buf.gpuAddress, buf.length}
  assert(execRtPlanInstances(&b, SPAN(src), SPAN(bindings), 3, SPAN(inst), SPAN(contributions),
                             SPAN(errors), emptyID, args.contents));
#undef SPAN
  MTL4InstanceAccelerationStructureDescriptor *desc = execRtInstanceDescriptor(args.contents);
  assert(desc && desc.instanceCount == count && desc.instanceDescriptorStride == 72);
  desc.usage |= MTLAccelerationStructureUsageRefit;
  MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:desc];
  XnRtShape shape = {.type = EXEC_RT_TYPE_TLAS, .flags = EXEC_RT_BUILD_ALLOW_UPDATE, .count = {count, 0}};
  uint64_t prebuild[3];
  execRtPrebuild(device, &shape, prebuild);
  assert(prebuild[0] == sizes.accelerationStructureSize && prebuild[1] >= sizes.buildScratchBufferSize);
  id<MTLAccelerationStructure> tlas = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
  assert(tlas);
  [residency addAllocation:tlas];
  assert(prebuild[2] == sizes.refitScratchBufferSize);
  Buf scratch = buffer(MAX(MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize), 256u));
  Buf idBuffer = buffer(8), hits = buffer(count*32);
  *(MTLResourceID *)idBuffer.contents = tlas.gpuResourceID;
  memset(inst.contents, 0xa5, inst.length);
  memset(contributions.contents, 0xa5, contributions.length);
  *(uint32_t *)errors.contents = 0;
  submit(^(Encoder e) {
    [e buildAccelerationStructure:empty descriptor:emptyDesc scratchBuffer:MTL4BufferRangeMake(temp.gpuAddress, temp.length)];
    [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:visibility];
    runKernel(e, convert, args, nil, 64);
    [e buildAccelerationStructure:tlas descriptor:desc
                    scratchBuffer:MTL4BufferRangeMake(scratch.gpuAddress, scratch.length)];
    [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:visibility];
    runKernel(e, trace, idBuffer, hits, count*2);
  });
  assert(!*(uint32_t *)errors.contents);
  const MTLIndirectAccelerationStructureInstanceDescriptor *out = inst.contents;
  for (uint32_t i = 0; i < count; ++i) {
    assert(((uint32_t *)contributions.contents)[i] == 0xf00000 + i);
    assert(out[i].mask == (i != 1) && out[i].options == (i == 1 ? 0 : i));
    assert(out[i].userID == 0x800001 + i &&
           out[i].accelerationStructureID._impl == (i == 1 || i == 5 ? emptyID : resource));
    assert(!out[i].intersectionFunctionTableOffset);
    uint32_t *p = (uint32_t *)hits.contents + i*8;
    assert(!p[0] && p[4] == (i != 1 && i != 5));
    if (i != 1 && i != 5) {
      float distance;
      memcpy(&distance, p+7, 4);
      assert(p[5] == i && p[6] == 0x800001 + i && distance == 25 + i);
    }
  }
  for (uint32_t i = 0; i < 16; ++i) {
    assert(((uint8_t *)inst.contents)[count*72+i] == 0xa5);
    assert(((uint8_t *)contributions.contents)[count*4+i] == 0xa5);
  }
#ifdef XN_TEST_RAY_QUERY
  testRayQueries(tlas, contributions);
#endif
  // Remap a single key, keeping its neighbours live. The same guest
  // instance index must now refer to the empty BLAS.
  ExecRtBinding *table = bindings.contents;
  table[1].resource_id = emptyID;
  submit(^(Encoder e) { runKernel(e, convert, args, nil, count); });
  assert(!*(uint32_t *)errors.contents && out[4].mask == 1);
  assert(out[4].accelerationStructureID._impl == emptyID);
  assert(out[2].accelerationStructureID._impl == resource && out[3].accelerationStructureID._impl == resource);
  // Exercise actual in-place TLAS refits with a changing BLAS reference,
  // mask, application ID and transform. Check both removal and restoration.
  Guest initial = g[0];
  for (unsigned step = 0; step < 2; ++step) {
    if (step) {
      table[1].resource_id = resource;
      g[0] = initial;
    } else {
      g[0].row[11] += 3;
      g[0].id_mask = (2u << 24) | 123u;
    }
    submit(^(Encoder e) {
      runKernel(e, convert, args, nil, count);
      [e refitAccelerationStructure:tlas descriptor:desc destination:nil
                      scratchBuffer:MTL4BufferRangeMake(scratch.gpuAddress, scratch.length)];
      [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:visibility];
      runKernel(e, trace, idBuffer, hits, count*2);
    });
    assert(!*(uint32_t *)errors.contents);
    const uint32_t *p = hits.contents;
    assert(p[0] == !step && p[4] == step && p[4*8+4] == step);
    assert(p[2*8+4] && p[3*8+4]);
    float distance;
    memcpy(&distance, p + step*4 + 3, sizeof distance);
    assert(distance == (step ? 25 : 28) && p[step*4+2] == (step ? 0x800001u : 123u));
  }
  puts("PASS two in-place TLAS refits with BLAS remap, mask, ID and transform changes");
  Guest saved = g[0];
  for (unsigned trial = 0; trial < 7; ++trial) {
    g[0] = saved;
    uint32_t expected = EXEC_RT_INSTANCE_MISSING;
    switch (trial) {
      case 0: g[0].va++; break;
      case 1: g[0].va += 256; break;
      case 2: g[0].va |= 1ull << 40; break;
      case 3: g[0].contribution_flags |= 0x10000000; expected = EXEC_RT_INSTANCE_FLAGS; break;
      case 4: g[0].contribution_flags |= 0x0c000000; expected = EXEC_RT_INSTANCE_FLAGS; break;
      case 5: g[0].row[0] = NAN; expected = EXEC_RT_INSTANCE_TRANSFORM; break;
      case 6: g[0].row[5] = 0; expected = EXEC_RT_INSTANCE_TRANSFORM; break;
    }
    *(uint32_t *)errors.contents = 0;
    submit(^(Encoder e) { runKernel(e, convert, args, nil, count); });
    assert(*(uint32_t *)errors.contents == expected && !out[0].mask && !out[0].options);
    assert(out[0].accelerationStructureID._impl == emptyID && out[2].mask == 1);
  }
  puts("PASS direct TLAS, masks, IDs, contributions, flags, guards and invalid instances");
}

static void testMapPublication(id<MTLLibrary> lib) {
  id<MTLComputePipelineState> finish = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"rt_finish_direct"] error:NULL];
  assert(finish);
  Buf args = buffer(sizeof(RtExtractBlasArgs)), jobs = buffer(2 * sizeof(ExecRtDirectJob));
  Buf map = buffer(132 * 4), verts = buffer(130 * 36), aux = buffer(16), count = buffer(4);
  ExecRtDirectJob *j = jobs.contents;
  j[0] = (ExecRtDirectJob){.output = verts.gpuAddress + 65 * 36, .triangles = 65};
  j[1] = (ExecRtDirectJob){.output = verts.gpuAddress, .triangles = 65};
  RtExtractBlasArgs *a = args.contents;
  *a = (RtExtractBlasArgs){.out_verts_gpu = verts.gpuAddress, .out_ptrs_gpu = map.gpuAddress + 4,
      .out_cnt_gpu = count.gpuAddress, .out_aux_gpu = aux.gpuAddress, .max_tris = 130,
      .direct_jobs = jobs.gpuAddress, .direct_count = 2};
  uint32_t *m = map.contents, *published = count.contents;
  memset(aux.contents, 0, aux.length);
  for (unsigned i = 0; i < 5; ++i) {
    // Mark both guards and every entry to distinguish skip from rewrite.
    memset(m, 0x55, map.length);
    a->reuse_map = i != 0;
    if (i == 2) ((uint32_t *)aux.contents)[2] = 1;
    if (i == 4) a->direct_jobs = 0;
    submit(^(Encoder e) { runKernel(e, finish, args, nil, 64); });
    // rt_finish_direct clears aux[2] so a reused BLAS slot needs no separate clear.
    assert(((uint32_t *)aux.contents)[2] == 0u);
    assert(*published == ((i == 2 || i == 4) ? 0 : 130));
    assert(m[0] == 0x55555555 && m[131] == 0x55555555);
    for (unsigned k = 0; k < 130; ++k) {
      uint32_t id = 0x80000000u | ((k < 65) << 17) | (k % 65);
      assert(m[k+1] == ((i == 0 || i == 3) ? id : 0x55555555u));
    }
  }
  puts("PASS direct primitive map publication, reuse, decode rejection, recovery, err self-clear and missing jobs");
}

static void testPaddedRegistryTlas(id<MTLLibrary> lib, uint64_t blasResId) {
  id<MTLComputePipelineState> reg = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"rt_registry_instances"] error:NULL];
  id<MTLComputePipelineState> traceInst = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"probe_instances"] error:NULL];
  assert(reg && traceInst);
  typedef struct {
    uint64_t window, instances, hash, aux, output, meta, guest, flags, fallback, stats;
    uint32_t count, ptr_array, mask, sequence, cap_count, pad;
    uint64_t places, empty, lost;
    uint32_t empty_count, pad2;
    uint64_t none;
  } RegJob;
  typedef struct { uint64_t va, id, map, bases; uint32_t split, count, flags, indexed; } RegBlas;
  typedef struct { float row[12]; uint32_t id_mask, contribution_flags; uint64_t va; } GuestInst;
  _Static_assert(sizeof(RegJob) == 144 && sizeof(RegBlas) == 48 && sizeof(GuestInst) == 64, "registry ABI");

  // Build 0-triangle fallback BLAS.
  Buf zero = buffer(64);
  MTL4AccelerationStructureTriangleGeometryDescriptor *eg = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
  eg.vertexBuffer = MTL4BufferRangeMake(zero.gpuAddress, zero.length);
  eg.vertexFormat = MTLAttributeFormatFloat3; eg.vertexStride = 12; eg.triangleCount = 0;
  MTL4PrimitiveAccelerationStructureDescriptor *ed = [MTL4PrimitiveAccelerationStructureDescriptor new];
  ed.geometryDescriptors = @[eg];
  MTLAccelerationStructureSizes esz = [device accelerationStructureSizesWithDescriptor:ed];
  id<MTLAccelerationStructure> emptyBlas = [device newAccelerationStructureWithSize:esz.accelerationStructureSize];
  assert(emptyBlas);
  [residency addAllocation:emptyBlas];
  Buf emptyScratch = buffer(MAX(esz.buildScratchBufferSize, 256u));

  const uint32_t cap = 256u;
  const uint32_t maxActive = 4u;
  const uint64_t blasVa = 0x100000000ull; // band 4
  const uint64_t instVa = 0x100010000ull; // band 4
  Buf winBuf = buffer(1024 * 8), instSrc = buffer(maxActive * 64);
  Buf hashBuf = buffer(16 * sizeof(RegBlas)), auxBuf = buffer(16 * 16);
  Buf outInst = buffer(cap * 72), outMeta = buffer((maxActive + 2) * 48);
  Buf flagsBuf = buffer(4), statsBuf = buffer(RT_ST_WORDS * 4), jobBuf = buffer(sizeof(RegJob));
  memset(winBuf.contents, 0, winBuf.length);
  ((uint64_t *)winBuf.contents)[4] = instSrc.gpuAddress - instVa;
  memset(hashBuf.contents, 0, hashBuf.length);
  memset(auxBuf.contents, 0, auxBuf.length);
  // Insert blasVa into 16-slot open-addressed hash table using same hash as rt_registry_instances.
  uint64_t h = blasVa >> 8;
  h ^= h >> 33; h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull;
  h ^= h >> 33;
  uint32_t slot = (uint32_t)h & 15u;
  ((RegBlas *)hashBuf.contents)[slot] = (RegBlas){.va = blasVa, .id = blasResId, .split = 1u, .count = 4u, .flags = 1u, .indexed = 4u};

  GuestInst *gi = instSrc.contents;
  for (uint32_t k = 0; k < maxActive; ++k) {
    gi[k] = (GuestInst){.row = {1,0,0,(float)(32u * k), 0,1,0,0, 0,0,1,(float)k},
                        .id_mask = (1u << 24) | (0x100u + k), .contribution_flags = 0u, .va = blasVa};
  }

  MTL4InstanceAccelerationStructureDescriptor *td = [MTL4InstanceAccelerationStructureDescriptor new];
  td.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
  td.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor;
  td.instanceDescriptorBuffer = MTL4BufferRangeMake(outInst.gpuAddress, cap * 72ull);
  td.instanceDescriptorStride = 72u;
  td.instanceCount = cap;
  td.usage = MTLAccelerationStructureUsageRefit | MTLAccelerationStructureUsagePreferFastBuild;
  MTLAccelerationStructureSizes tsz = [device accelerationStructureSizesWithDescriptor:td];
  id<MTLAccelerationStructure> tlas = [device newAccelerationStructureWithSize:tsz.accelerationStructureSize];
  assert(tlas);
  [residency addAllocation:tlas];
  Buf tScratch = buffer(MAX(MAX(tsz.buildScratchBufferSize, tsz.refitScratchBufferSize), 256u));
  Buf idBuf = buffer(8), hits = buffer(maxActive * 2 * 16);
  *(MTLResourceID *)idBuf.contents = tlas.gpuResourceID;

  MTL4VisibilityOptions devVis = MTL4VisibilityOptionDevice;
  submit(^(Encoder e) {
    [e buildAccelerationStructure:emptyBlas descriptor:ed scratchBuffer:MTL4BufferRangeMake(emptyScratch.gpuAddress, emptyScratch.length)];
    [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:devVis];
  });

  // Build with active=3 inside cap=256, then refit with active=1 (deactivate 1,2), then refit with active=4 (activate 1,2,3)!
  const uint32_t counts[3] = {3u, 1u, 4u};
  for (unsigned step = 0; step < 3; ++step) {
    uint32_t cnt = counts[step];
    memset(outInst.contents, 0xa5, outInst.length);
    memset(outMeta.contents, 0x5a, outMeta.length);
    memset(statsBuf.contents, 0, statsBuf.length);
    *(uint32_t *)flagsBuf.contents = 1u;
    *(RegJob *)jobBuf.contents = (RegJob){
      .window = winBuf.gpuAddress, .instances = instVa, .hash = hashBuf.gpuAddress, .aux = auxBuf.gpuAddress,
      .output = outInst.gpuAddress, .meta = outMeta.gpuAddress + 48ull, .guest = 0ull,
      .flags = flagsBuf.gpuAddress, .fallback = emptyBlas.gpuResourceID._impl, .stats = statsBuf.gpuAddress,
      .count = cnt, .ptr_array = 0u, .mask = 15u, .sequence = step + 1u, .cap_count = cap, .pad = 0u
    };
    submit(^(Encoder e) {
      runKernel(e, reg, jobBuf, nil, cap);
      [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageAccelerationStructure visibilityOptions:devVis];
      if (step == 0) {
        [e buildAccelerationStructure:tlas descriptor:td scratchBuffer:MTL4BufferRangeMake(tScratch.gpuAddress, tScratch.length)];
      } else {
        [e refitAccelerationStructure:tlas descriptor:td destination:nil scratchBuffer:MTL4BufferRangeMake(tScratch.gpuAddress, tScratch.length)];
      }
      [e barrierAfterEncoderStages:MTLStageAccelerationStructure beforeEncoderStages:MTLStageDispatch visibilityOptions:devVis];
      runKernel(e, traceInst, idBuf, hits, maxActive * 2u);
    });
    // Verify active slots [0..cnt) resolved, inactive padded slots [cnt..cap) have mask=0 & identity & fallback BLAS.
    const uint32_t *st = statsBuf.contents;
    assert(st[RT_ST_TOTAL] == cnt && st[RT_ST_RESOLVED] == cnt && st[RT_ST_MISSING] == 0u);
    const MTLIndirectAccelerationStructureInstanceDescriptor *out = outInst.contents;
    for (uint32_t k = 0; k < cap; ++k) {
      if (k < cnt) {
        assert(out[k].mask == 1u && out[k].accelerationStructureID._impl == blasResId);
      } else {
        assert(out[k].mask == 0u && out[k].options == 0u && out[k].userID == 0u);
        assert(out[k].accelerationStructureID._impl == emptyBlas.gpuResourceID._impl);
      }
    }
    // Verify meta guard slots (slot -1 and slots >= cnt) were NOT overwritten!
    const uint8_t *mb = outMeta.contents;
    for (uint32_t b = 0; b < 48; ++b) assert(mb[b] == 0x5au);
    for (uint32_t b = (cnt + 1u) * 48u; b < (maxActive + 2u) * 48u; ++b) assert(mb[b] == 0x5au);
    // Verify ray hits: instances k < cnt hit with user_id = k, the number in the list; k >= cnt miss!
    const uint32_t *hp = hits.contents;
    for (uint32_t k = 0; k < maxActive; ++k) {
      const uint32_t *h1 = hp + (2u * k + 1u) * 4u; // mask=1 ray at x=32*k+0.25
      if (k < cnt) assert(h1[0] == 1u && h1[1] == k && h1[2] == k);
      else assert(h1[0] == 0u);
    }
  }
  puts("PASS padded-capacity TLAS (cap=256, active 3->1->4) build + 2 in-place refits + guards + ray hits");
}

static void test(void) {
  NSError *error = nil;
  MTLCompileOptions *opts = [MTLCompileOptions new];
  opts.mathMode = MTLMathModeSafe;
  id<MTLLibrary> lib = [device newLibraryWithSource:[@(exec_rt_direct) stringByAppendingFormat:@"%@%@", @(exec_rt_instances), @(probe)]
                                            options:opts error:&error];
  if (!lib) NSLog(@"%@", error);
  assert(lib);
  id<MTLComputePipelineState> decode = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"rt_decode_direct"] error:&error];
  id<MTLComputePipelineState> trace = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"probe"] error:&error];
  assert(decode && trace);
  testMapPublication(lib);
  Buf vb = buffer(512), ib = buffer(133000), mat = buffer(48), out = buffer(512), errors = buffer(4);
  Buf jobs = buffer(128), tiles = buffer(16), resource = buffer(8), hits = buffer(5 * 16);
  ExecRtDirectShape shapes[] = {{2, EXEC_RT_GEOM_OPAQUE}, {2, EXEC_RT_GEOM_NO_DUP_ANYHIT}};
  const float tx[] = {0, 1, 0, -1, 1, 0, 0, -2, 0, 0, 2, 1};
  memcpy(mat.contents, tx, 48);
  memset(ib.contents, 0, ib.length);
  memset(errors.contents, 0, errors.length);
  uint32_t *idx = ib.contents;
  for (int i = 0; i < 6; i++) idx[i] = i;
  // Two packed triangles with a block base above 65535.
  uint32_t *packed = idx + 64;
  packed[0] = 1;
  packed[1] = 2;
  packed[3] = 1 << 14;
  packed[7] = 1 << 7 | 2 << 14;
  packed[8] = 3 | 4 << 7 | 5 << 14;
  uint16_t *stream = (uint16_t *)(packed + 9) + 65536;
  for (int i = 0; i < 6; i++) stream[i] = i;
  for (unsigned g = 0; g < 2; g++) {
    uint32_t off = 256*g;
    ExecRtGeom geom = {.vertex_va = 65536, .vertex_stride = g ? 0x8008 : 12, .vertex_count = 6,
                       .vertex_format = g ? 16 : 6, .index_va = 131072, .index_count = 6,
                       .index_format = g ? 53 : 42, .transform_va = 196608};
    assert(execRtPlanDirect(&geom, (ExecRtSpan){vb.gpuAddress + off, 256},
                            (ExecRtSpan){ib.gpuAddress + off, ib.length - off},
                            (ExecRtSpan){mat.gpuAddress, 48}, (ExecRtSpan){out.gpuAddress + off, 72},
                            (ExecRtSpan){errors.gpuAddress, 4}, (ExecRtDirectJob *)jobs.contents + g));
    assert(execRtDirectTiles((ExecRtDirectJob *)jobs.contents + g, g,
                             (ExecRtDirectTile *)tiles.contents + g, 1) == 1);
  }
  unsigned flags = EXEC_RT_BUILD_PREFER_FAST_BUILD | EXEC_RT_BUILD_ALLOW_UPDATE;
  ExecBuildAS build = {.dst_va = 262144, .flags = flags, .type = EXEC_RT_TYPE_BLAS, .geom_count = 2};
  MTL4PrimitiveAccelerationStructureDescriptor *desc = execRtDirectDescriptor(jobs.contents, shapes, 2, &build);
  build.src_va = build.dst_va;
  assert(!execRtDirectDescriptor(jobs.contents, shapes, 2, &build));
  build.flags |= EXEC_RT_BUILD_PERFORM_UPDATE;
  assert(execRtDirectRefit(&build, flags, shapes, 2, shapes));
  assert(desc);
  for (MTL4AccelerationStructureTriangleGeometryDescriptor *geometry in desc.geometryDescriptors)
    execRtAttachVertices(geometry);
  MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:desc];
  XnRtShape shape = {.type = EXEC_RT_TYPE_BLAS, .flags = flags, .count = {2, 2}, .include_vertices = 1};
  uint64_t prebuild[3];
  execRtPrebuild(device, &shape, prebuild);
  assert(prebuild[0] == sizes.accelerationStructureSize && prebuild[1] >= sizes.buildScratchBufferSize &&
         prebuild[2] == sizes.refitScratchBufferSize);
  Buf compact = buffer(8);
  id<MTLAccelerationStructure> as = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
  assert(as);
  [residency addAllocation:as];
  *(MTLResourceID *)resource.contents = as.gpuResourceID;
  Buf scratch = buffer(MAX(sizes.buildScratchBufferSize, sizes.refitScratchBufferSize));
  MTL4BufferRange range = MTL4BufferRangeMake(scratch.gpuAddress, scratch.length);
  for (unsigned step = 0; step < 12; step++) {
    unsigned mode = step % 3;
    uint32_t *h = (uint32_t *)vb.contents + 64;
    float header[] = {0, 0, 0, 0, 1, 1, 1, 0};
    memcpy(h, header, 32);
    h[3] = mode;
    for (unsigned i = 0; i < 6; i++) {
      unsigned x = 2 + (i%3 == 2), y = 1 + 4*(i/3) + (i%3 == 1), z = 1 + step;
      float pos[] = {x, y, z};
      memcpy((float *)vb.contents + 3*i, pos, sizeof pos);
      y += 8;
      unsigned a = mode == 2 ? x : z, b = mode == 1 ? x : y, c = mode == 0 ? x : mode == 1 ? y : z;
      h[8 + 2*i] = (a << 8) | (b & 255);
      h[9 + 2*i] = (c << 16) | (b >> 8);
    }
    memset(out.contents, 0xa5, 512);
    submit(^(Encoder e) {
      runKernel(e, decode, jobs, tiles, 128);
      if (step) [e refitAccelerationStructure:as descriptor:desc destination:nil scratchBuffer:range
                                      options:MTLAccelerationStructureRefitOptionVertexData |
                                              MTLAccelerationStructureRefitOptionPerPrimitiveData];
      else [e buildAccelerationStructure:as descriptor:desc scratchBuffer:range];
      [e barrierAfterEncoderStages:stages beforeEncoderStages:stages visibilityOptions:visibility];
      [e writeCompactedAccelerationStructureSize:as toBuffer:MTL4BufferRangeMake(compact.gpuAddress, 8)];
      runKernel(e, trace, resource, hits, 5);
    });
    assert(!*(uint32_t *)errors.contents);
    assert(*(uint64_t *)compact.contents && *(uint64_t *)compact.contents <= prebuild[0]);
    for (unsigned i = 0; i < 4; i++) {
      uint32_t *p = (uint32_t *)hits.contents + 4*i;
      float distance;
      memcpy(&distance, p+3, 4);
      assert(p[0] && p[1] == i/2 && p[2] == i%2 && distance == 3 + 2*step);
      float *tri = (float *)out.contents + (i/2)*64 + (i%2)*9;
      for (unsigned k = 0; k < 3; k++) {
        unsigned j = i < 2 ? k : 2-k;
        assert(tri[3*k] == 4*i + (j == 1) && tri[3*k+1] == (j == 2) && tri[3*k+2] == distance);
      }
    }
    assert(((uint32_t *)hits.contents)[16] == 0);
    for (unsigned i = 72; i < 256; i++) {
      const uint8_t *p = out.contents;
      assert(p[i] == 0xa5 && p[256+i] == 0xa5);
    }
  }
  testInstances(lib, as);
  testPaddedRegistryTlas(lib, as.gpuResourceID._impl);
  // One rounding point changes the decoded position. For q=3 and scale
  // 1+2^-23 the separate multiply rounds to 3+2^-21. An FMA with bias
  // -3 would instead give 3*2^-23 and fail this word comparison.
  float quant[] = {-3, 0, 0, 0, 0x1.000002p0f, 1, 1, 0};
  uint32_t *h = (uint32_t *)vb.contents + 64;
  memcpy(h, quant, 32);
  h[3] = 2;
  h[12] = 3 << 8;
  const float identity[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  memcpy(mat.contents, identity, 48);
  submit(^(Encoder e) { runKernel(e, decode, jobs, tiles, 128); });
  assert(!*(uint32_t *)errors.contents && ((float *)out.contents)[64] == 0x1p-21f);
  // The same packed input in a rehydrate operation uses fused
  // dequantization. Dispatch only the second (packed) geometry.
  id<MTLComputePipelineState> rehydrate = [device newComputePipelineStateWithFunction:
      [lib newFunctionWithName:@"rt_decode_rehydrate"] error:&error];
  assert(rehydrate);
  ExecRtDirectTile *t = tiles.contents;
  ExecBuildAS rh = {.dst_va = 262144, .src_va = 262144, .type = EXEC_RT_TYPE_BLAS,
                    .flags = EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_MINIMIZE_MEMORY, .geom_count = 1};
  const ExecRtDirectJob *packedJob = (const ExecRtDirectJob *)jobs.contents + 1;
  assert(!execRtDirectDescriptor(packedJob, shapes+1, 1, &rh));
  assert(execRtRehydrateDescriptor(packedJob, shapes+1, 1, &rh));
  assert(!execRtRehydrateDescriptor(jobs.contents, shapes, 1, &rh));
  t[0] = t[1];
  submit(^(Encoder e) { runKernel(e, rehydrate, jobs, tiles, 64); });
  assert(!*(uint32_t *)errors.contents && ((float *)out.contents)[64] == 0x1.8p-22f);
  // Both the second and third linear terms accumulate with FMA.
  const float linear[] = {-1, 0x1.000002p0f, 0, 0, -1, 0, 0x1.000002p0f, 0, 0, 0, 1, 0};
  memcpy(mat.contents, linear, 48);
  h[0] = 0;
  h[4] = h[5];
  h[12] = (3 << 8) | 3;
  h[13] = 3 << 16;
  submit(^(Encoder e) { runKernel(e, rehydrate, jobs, tiles, 64); });
  assert(!*(uint32_t *)errors.contents && ((float *)out.contents)[64] == 0x1.8p-22f);
  assert(((float *)out.contents)[65] == 0x1.8p-22f && ((float *)out.contents)[66] == 3);
  // Negative zero from all three products must still be added to +0.
  const float signedZero[] = {-1, -1, -1, 0, 0, 1, 0, 0, 0, 0, 1, 0};
  h[12] = h[13] = 0;
  memcpy(mat.contents, signedZero, 48);
  submit(^(Encoder e) { runKernel(e, rehydrate, jobs, tiles, 64); });
  assert(!*(uint32_t *)errors.contents && ((uint32_t *)out.contents)[64] == 0);
  memcpy(mat.contents, tx, 48);
  submit(^(Encoder e) { runKernel(e, rehydrate, jobs, tiles, 64); });
  assert(*(uint32_t *)errors.contents == 4 && ((float *)out.contents)[64] == 0);
  *(uint32_t *)errors.contents = 0;
  t[0] = (ExecRtDirectTile){0, 0};
  submit(^(Encoder e) { runKernel(e, rehydrate, jobs, tiles, 64); });
  assert(*(uint32_t *)errors.contents == 4);
  *(uint32_t *)errors.contents = 0;
  memcpy(mat.contents, identity, 48);
  packed[1] = UINT32_MAX;
  ((float *)vb.contents)[0] = INFINITY;
  submit(^(Encoder e) { runKernel(e, decode, jobs, tiles, 128); });
  assert(*(uint32_t *)errors.contents == 3);
  for (unsigned i = 0; i < 9; i++) {
    const float *v = out.contents;
    assert(v[i] == 0 && v[i+64] == 0);
  }
  puts("PASS Metal BLAS/TLAS prebuild sizes and GPU compacted-size queries");
  puts("PASS direct BLAS build, 11 refits, 60 rays, decoded corners, guards and invalid data");
}

int main(void) { @autoreleasepool {
  if (!getenv("XN_GPU_LEASE_HELD")) return 2;
  device = MTLCreateSystemDefaultDevice();
  assert(device.supportsRaytracing);
  queue = [device newMTL4CommandQueue];
  residency = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  assert(queue && residency);
  [queue addResidencySet:residency];
  test();
  [queue removeResidencySet:residency];
  [residency removeAllAllocations];
  [residency commit];
  return 0;
}}
