// Bounds and format contracts before dispatching the direct triangle decoder.
#include "exec_rt_instances.h"
#include "exec_rt_prebuild.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int readInput(void *ctx, uint64_t va, void *dst, size_t n) {
  if (va > 256 || n > 256 - va) return -1;
  memcpy(dst, (const char *)ctx + va, n);
  return 0;
}

static void testEmptyTlas(void) {
  const uint32_t *h = execRtEmptyTlasHeader;
  assert(sizeof execRtEmptyTlasHeader == 64 && h[3] == 0 && (int32_t)h[12] <= 0);
  // Mirror the guest's empty-stack parent lookup, including unsigned wrap.
  uint32_t bias = (h[13] >> 6) - (h[14] >> 2);
  uint32_t parent = (h[12] >> 3) - bias;
  assert(parent < 16 && (int32_t)h[parent] <= 0);
}

static void testPrebuild(void) {
  assert(xnParseHwRt(NULL) == XN_HW_RT_OFF && xnParseHwRt("0") == XN_HW_RT_OFF);
  assert(xnParseHwRt("1") == XN_HW_RT_BESIDE && xnParseHwRt("beside") == XN_HW_RT_BESIDE);
  assert(xnParseHwRt("only") == XN_HW_RT_ONLY && xnParseHwRt("onlyx") == XN_HW_RT_OFF);
  unsigned char mem[256] = {0};
  XnRtInputs h = {.type = EXEC_RT_TYPE_TLAS, .count = 731, .flags = 1};
  XnRtShape shape;
#define READ_SHAPE() (memcpy(mem + 8, &h, sizeof h), xnRtReadShape(readInput, mem, 8, &shape))
  assert(READ_SHAPE() && shape.count[0] == 731 && shape.flags == 1);
  h.count = UINT32_MAX;
  assert(!READ_SHAPE());
  h = (XnRtInputs){.type = EXEC_RT_TYPE_BLAS, .count = 2, .descs = 64};
  XnRtGeometry g[] = {{.flags = EXEC_RT_GEOM_OPAQUE, .index_format = 53, .indices = 9},
                      {.vertices = 21}};
  memcpy(mem + 64, g, sizeof g);
  assert(READ_SHAPE() && shape.count[0] == 7 && shape.count[1] == 3);
  h.layout = 1;
  h.descs = 32;
  uint64_t ptr[] = {64 + sizeof(*g), 64};
  memcpy(mem + 32, ptr, sizeof ptr);
  assert(READ_SHAPE() && shape.count[0] == 7 && shape.count[1] == 3);
  g[0].indices = UINT32_MAX;
  memcpy(mem + 64, g, sizeof g);
  assert(!READ_SHAPE());
  g[0].type = 1;
  g[0].indices = 3;
  memcpy(mem + 64, g, sizeof g);
  assert(!READ_SHAPE());
  h.descs = UINT64_MAX;
  assert(!READ_SHAPE());
  h.layout = 2;
  assert(!READ_SHAPE());
#undef READ_SHAPE
  puts("test_rt_direct: HW RT modes and prebuild descriptor reads passed");
}

static void testInstances(void) {
  ExecRtBinding entries[] = {{0x10000, 101}, {0x100000000ull, 102}, {0xffffffff00ull, 103}};
  assert(execRtBindingsValid(entries, 3));
  assert(!execRtBindingsValid(NULL, 3) && !execRtBindingsValid(entries, 0));
  entries[1].guest_va = 0x10000;
  assert(!execRtBindingsValid(entries, 3));
  entries[1].guest_va = 0xff00;
  assert(!execRtBindingsValid(entries, 3));
  entries[1].guest_va = 0x10001;
  assert(!execRtBindingsValid(entries, 3));
  entries[1].guest_va = 0x100000000ull;
  entries[2].guest_va++;
  assert(!execRtBindingsValid(entries, 3));
  entries[2].guest_va = 1ull << 40;
  assert(!execRtBindingsValid(entries, 3));
  entries[2].guest_va = 0xffffffff00ull;
  entries[0].resource_id = 0;
  assert(!execRtBindingsValid(entries, 3));

  ExecBuildAS b = {.dst_va = 0x10000, .instances_va = 0x20000, .instance_count = 3,
                   .type = EXEC_RT_TYPE_TLAS, .flags = EXEC_RT_BUILD_PREFER_FAST_TRACE};
  ExecRtSpan instances = {0x20000, 192}, table = {0x30000, 48}, out = {0x40000, 216};
  ExecRtSpan contributions = {0x50000, 12}, errors = {0x60000, 4};
  ExecRtInstanceJob job;
  uint64_t fallback = 42;
  uint32_t count = 3;
#define INSTANCES() execRtPlanInstances(&b, instances, table, count, out, contributions, errors, fallback, &job)
#define INVALID(x, value) do { uint64_t old = (x); (x) = (value); assert(!INSTANCES()); (x) = old; } while (0)
  assert(INSTANCES() && job.count == 3 && job.binding_count == 3 && job.fallback_id == 42);
  assert(job.instances == instances.address && job.bindings == table.address && job.output == out.address);
  assert(job.contributions == contributions.address && job.errors == errors.address);
  INVALID(b.type, EXEC_RT_TYPE_BLAS);
  INVALID(b.is_ptr_array, 1);
  INVALID(b.instance_count, 0);
  INVALID(b.instance_count, UINT32_MAX);
  INVALID(b.dst_va, 0);
  INVALID(b.src_va, b.dst_va);
  INVALID(b.instances_va, 0);
  INVALID(b.flags, EXEC_RT_BUILD_ALLOW_UPDATE);
  INVALID(b.flags, EXEC_RT_BUILD_PREFER_FAST_BUILD | EXEC_RT_BUILD_PREFER_FAST_TRACE);
  INVALID(count, UINT32_MAX);
  INVALID(count, 0);
  INVALID(fallback, 0);
  INVALID(instances.bytes, 191);
  INVALID(instances.address, UINT64_MAX - 15);
  INVALID(table.bytes, 47);
  INVALID(table.address, 4);
  INVALID(out.address, 8);
  INVALID(out.bytes, 215);
  INVALID(contributions.bytes, 11);
  INVALID(errors.bytes, 3);
  INVALID(errors.address, 0);
#undef INVALID
#undef INSTANCES
}

static void testCompactPrefix(void) {
  ExecCopyAS q[4] = {0};
  for (unsigned i = 0; i < 4; ++i) {
    q[i].mode = EXEC_RT_WRITE_COMPACT_SIZE;
    q[i].dst_va = 0x1ffe8 + i * 8;
  }
  assert(execRtCompactPrefix(q, 4, 65536) == 3); // stop at a possible page alias
  assert(execRtCompactPrefix(q, 2, 65536) == 2);
  q[2].dst_va = q[1].dst_va;
  assert(execRtCompactPrefix(q, 4, 65536) == 2);
  q[1].mode = EXEC_RT_COPY_CLONE;
  assert(execRtCompactPrefix(q, 4, 65536) == 1);
  q[0].dst_va++;
  assert(!execRtCompactPrefix(q, 4, 65536));
}

static void testBuildSizePairs(void) {
  enum { N = EXEC_RT_PAIR_LIMIT + 1 };
  ExecOp ops[2*N];
  ExecBuildAS b[N];
  ExecCopyAS q[N];
  ExecStream s = {.ops = ops, .nops = 2*N, .build_as = b, .nbuild_as = N,
                  .copy_as = q, .ncopy_as = N, .nrt_geoms = 1};
  for (unsigned j = 0; j < N; ++j) {
    ops[2*j] = (ExecOp){EXEC_OP_BUILD_AS, j};
    ops[2*j+1] = (ExecOp){EXEC_OP_COPY_AS, j};
    b[j] = (ExecBuildAS){.type = EXEC_RT_TYPE_BLAS, .blas_builder = EXEC_RT_BUILDER_BUILD,
                         .dst_va = 0x20000 + 256*j, .geom_count = 1};
    q[j] = (ExecCopyAS){.mode = EXEC_RT_WRITE_COMPACT_SIZE, .src_va = b[j].dst_va,
                        .dst_va = 0x10000 + 8*j};
  }
#define PAIRS() execRtPairPrefix(&s, 0, s.nops, 65536)
  assert(PAIRS() == EXEC_RT_PAIR_LIMIT);
  assert(execRtPairPrefix(&s, 2, 7, 65536) == 2);
  assert(execRtPairPrefix(&s, 0, s.nops + 1, 65536) == 0);
  s.flags = EXEC_ORDER_TOTAL;
  assert(!PAIRS());
  s.flags = 0;
  ops[4].op = EXEC_OP_BARRIER;
  assert(PAIRS() == 2);
  ops[4].op = EXEC_OP_LABEL;
  assert(PAIRS() == 2);
  ops[4].op = EXEC_OP_BUILD_AS;
  ops[5].at = N;
  assert(PAIRS() == 2);
  ops[5].at = 2;
  b[2].flags = EXEC_RT_BUILD_PERFORM_UPDATE;
  assert(PAIRS() == 2);
  b[2].flags = 0;
  b[2].first_geom = 1;
  assert(PAIRS() == 2);
  b[2].first_geom = 0;
  q[2].dst_va = q[1].dst_va;
  assert(PAIRS() == 2);
  q[2].dst_va = 0x20000;
  assert(PAIRS() == 2);
  q[2].dst_va = 0x10010;
  q[2].src_va = b[0].dst_va;
  assert(PAIRS() == 2);
  b[2].dst_va = b[0].dst_va;
  assert(PAIRS() == 2);
#undef PAIRS
}

int main(void) {
  testBuildSizePairs();
  uint64_t used = 0, off;
  assert(execRtScratchAppend(&used, 513, &off) && !off && used == 513);
  assert(execRtScratchAppend(&used, 0, &off) && !off && used == 513);
  assert(execRtScratchAppend(&used, 1, &off) && off == 768 && used == 769);
  assert(execRtScratchAppend(&used, EXEC_RT_SCRATCH_BATCH_CAP - 1024, &off) && off == 1024);
  assert(!execRtScratchAppend(&used, 1, &off) && used == EXEC_RT_SCRATCH_BATCH_CAP);
  assert(!execRtScratchAppend(&used, UINT64_MAX, &off));
  testCompactPrefix();
  assert(!execRtTlasRefittableW(EXEC_RT_BUILD_ALLOW_UPDATE, 64, 0));
  assert(execRtTlasRefittableW(EXEC_RT_BUILD_ALLOW_UPDATE, 64, 1));
  assert(!execRtTlasRefittableW(EXEC_RT_BUILD_PREFER_FAST_BUILD, 64, 0));
  assert(execRtTlasRefittableW(EXEC_RT_BUILD_PREFER_FAST_BUILD, 64, 1));
  testEmptyTlas();
  testPrebuild();
  testInstances();
  ExecRtDirectJob j = {0};
  ExecRtGeom g = {.vertex_va = 0x10020, .vertex_format = 16, .vertex_count = 3,
                  .vertex_stride = 0x8008, .index_va = 0x20000, .index_count = 3,
                  .index_format = 53, .transform_va = 0x30000};
  ExecRtSpan v = {0x10000, 56}, i = {0x20000, 38}, m = {0x30000, 48};
  ExecRtSpan o = {0x40000, 36}, e = {0x50000, 4};
#define PLAN() execRtPlanDirect(&g, v, i, m, o, e, &j)
#define REJECT(x, value) do { uint64_t old = (x); (x) = (value); assert(!PLAN()); (x) = old; } while (0)
  assert(PLAN() && j.triangles == 1 && j.vertex_count == 3 && j.stride == 0x8008);
  assert(j.vertices == v.address && j.indices == i.address && j.index_bytes == 38);
  assert(j.transform == m.address && j.output == o.address && j.errors == e.address);
  REJECT(g.geom_flags, 4);
  REJECT(g.vertex_format, 17);
  REJECT(g.vertex_va, 31);
  REJECT(i.bytes, 33);
  REJECT(g.vertex_count, 0);
  REJECT(g.vertex_count, UINT32_MAX);
  REJECT(g.vertex_va, 0);
  REJECT(g.vertex_stride, 0x10008);
  REJECT(g.vertex_stride, 9);
  REJECT(g.vertex_stride, 4);
  REJECT(g.index_format, 0);
  REJECT(g.index_format, 57);
  REJECT(g.index_va, 0);
  REJECT(g.index_count, 0);
  REJECT(g.index_count, 4);
  REJECT(g.index_count, UINT32_MAX);
  REJECT(g.transform_va, 0);
  REJECT(v.bytes, 55);
  REJECT(v.address, UINT64_MAX - 3);
  REJECT(i.bytes, 11);
  REJECT(i.bytes, UINT64_C(1) << 32);
  REJECT(i.address, i.address + 2);
  REJECT(m.bytes, 47);
  REJECT(m.address, 0);
  REJECT(o.bytes, 35);
  REJECT(o.address, 1);
  REJECT(e.bytes, 3);
  REJECT(e.address, 0);
  g.transform_va = 0;
  m = (ExecRtSpan){0};
  g.vertex_format = 6;
  g.vertex_stride = 12;
  v.bytes = 36;
  g.index_format = 42;
  i.bytes = 12;
  assert(PLAN() && j.transform == 0 && j.index_format == 42);
  REJECT(i.bytes, 11);
  REJECT(v.bytes, 35);
  g.index_format = 57;
  i.bytes = 6;
  i.address += 2;
  assert(PLAN());
  REJECT(i.bytes, 5);
  REJECT(i.address, i.address + 1);
  ExecRtDirectTile tiles[3] = {{0}};
  j.triangles = 129;
  assert(!execRtDirectTiles(&j, 7, tiles, 2) && !tiles[0].job);
  assert(execRtDirectTiles(&j, 7, tiles, 3) == 3);
  for (unsigned t = 0; t < 3; t++) assert(tiles[t].job == 7 && tiles[t].first == 64 * t);
  j.triangles = 128;
  assert(execRtDirectTiles(&j, 9, tiles, 2) == 2 && tiles[2].job == 7);
  assert(!execRtDirectFlags(12) && !execRtDirectFlags(64) && !execRtDirectFlags(32));
  ExecBuildAS b = {.dst_va = 0x40000, .src_va = 0x40000, .flags = 43,
                   .type = EXEC_RT_TYPE_BLAS, .geom_count = 2};
  ExecRtDirectShape before[] = {{41, 1}, {8, 0}};
  ExecRtDirectShape after[] = {{41, 1}, {8, 0}};
  assert(execRtDirectRefit(&b, 11, before, 2, after));
  GpuRtBlasEntry prior = {.guest_va = b.dst_va, .mtl_res_id = 77, .prim_ptrs_gpu = 0x2000,
                          .geom_bases_gpu = 0x4000, .geom_count = 41, .total_tris = 49, .flags = 27, .indexed_tris = 49};
  GpuRtBlasEntry next = prior;
  next.indexed_tris = 0;
  assert(execRtSameDirectBinding(&prior, &next));
#define MOVED(field) do { next = prior; next.field++; assert(!execRtSameDirectBinding(&prior, &next)); } while (0)
  MOVED(guest_va); MOVED(mtl_res_id); MOVED(prim_ptrs_gpu); MOVED(geom_bases_gpu);
  MOVED(geom_count); MOVED(total_tris); MOVED(flags);
#undef MOVED
  prior.flags &= ~16u;
  assert(!execRtSameDirectBinding(&prior, &prior));
  // A pack requesting rtVertices gets a separate vertex buffer for each BLAS.
  assert(execRtBlasVertsMode(0, 0) == EXEC_RT_VERTS_OFF);
  assert(execRtBlasVertsMode(0, 1) == EXEC_RT_VERTS_OFF);
  assert(execRtBlasVertsMode(1, 0) == EXEC_RT_VERTS_OUT_OF_LINE);
  assert(execRtBlasVertsMode(1, 1) == EXEC_RT_VERTS_INLINE);
  assert(execRtDirectRefit(&b, 43, before, 2, after));
  assert(!execRtDirectRefit(&b, 10, before, 2, after));
  assert(!execRtDirectRefit(&b, 9, before, 2, after));
  assert(!execRtDirectRefit(&b, 11, before, 1, after));
  after[0].flags = 0;
  assert(!execRtDirectRefit(&b, 11, before, 2, after));
  after[0].flags = 1;
  after[0].triangles--;
  after[1].triangles++;
  assert(!execRtDirectRefit(&b, 11, before, 2, after));
  b.src_va = 0;
  assert(!execRtDirectRefit(&b, 11, before, 2, before));
  b.src_va = b.dst_va;
  b.flags = 11;
  assert(!execRtDirectRefit(&b, 11, before, 2, before));
  assert(!execRtDirectBuildSupported(&b));
  b.flags = EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_MINIMIZE_MEMORY;
  assert(!execRtDirectBuildSupported(&b));
  ExecRtDirectJob packed[2] = {
    {.triangles = 1, .vertex_format = 16, .index_format = 53, .stride = 8},
    {.triangles = 7, .vertex_format = 16, .index_format = 53, .stride = 0x8008}
  };
  assert(execRtRehydrateSupported(&b, packed, 2));
  assert(!execRtRehydrateSupported(&b, packed, 1));
  assert(!execRtRehydrateSupported(&b, NULL, 2));
  packed[1].stride = 12;
  assert(!execRtRehydrateSupported(&b, packed, 2));
  packed[1].stride = 8;
  packed[1].vertex_format = 6;
  assert(!execRtRehydrateSupported(&b, packed, 2));
  packed[1].vertex_format = 16;
  packed[1].index_format = 42;
  assert(!execRtRehydrateSupported(&b, packed, 2));
  packed[1].index_format = 53;
  b.flags |= EXEC_RT_BUILD_ALLOW_UPDATE;
  assert(!execRtRehydrateSupported(&b, packed, 2));
  b.flags &= ~EXEC_RT_BUILD_ALLOW_UPDATE;
  b.src_va = 0;
  assert(!execRtRehydrateSupported(&b, packed, 2));
  assert(execRtDirectBuildSupported(&b));
  b.flags = 43;
  assert(!execRtDirectBuildSupported(&b));
  b.src_va = 0x60000;
  assert(!execRtDirectBuildSupported(&b));
  b.src_va = b.dst_va;
  b.type = EXEC_RT_TYPE_TLAS;
  assert(!execRtDirectBuildSupported(&b));
  puts("PASS direct RT span and format checks");
}
