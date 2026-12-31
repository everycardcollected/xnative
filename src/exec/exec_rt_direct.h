// exec_rt_direct.h: direct triangle inputs for Metal 4. No BVH4 state or guest pointers in the GPU ABI. The owner resolves the mappings
// and retains jobs, tiles and scratch memory until retirement. Outputs must be disjoint from each other and from all inputs. Jobs for one
// BLAS can share a dedicated atomic error word.
// This describes the guest BVH builder's input only. Format numbers 16 and 53 have console-specific encodings here, not DXGI's.
// Rehydration must be known from the builder import; flags, format numbers or the source VA do not prove it.
#ifndef XNATIVE_EXEC_RT_DIRECT_H
#define XNATIVE_EXEC_RT_DIRECT_H

#include "exec.h"
#include <stdint.h>

// Coalesce small BLAS scratch allocations within a ticket. Larger batches
// fall back to individual aligned allocations, never to overlapping ranges.
// A zero-size refit needs neither a reservation nor a nonzero GPU address.
enum { EXEC_RT_SCRATCH_BATCH_CAP = 1u << 20 };
static inline int execRtScratchAppend(uint64_t *used, uint64_t bytes, uint64_t *offset) {
  if (!bytes) { *offset = 0; return 1; }
  if (*used > EXEC_RT_SCRATCH_BATCH_CAP) return 0;
  uint64_t start = (*used + 255u) & ~255ull;
  if (bytes > EXEC_RT_SCRATCH_BATCH_CAP - start) return 0;
  *offset = start;
  *used = start + bytes;
  return 1;
}

// Consecutive postbuild writes may share barriers if their aligned words
// are disjoint on one guest page. Different guest pages can alias, so end
// the run there. The caller bounds the input at the next non-query op.
static inline uint32_t execRtCompactPrefix(const ExecCopyAS *q, uint32_t count, uint64_t page_size) {
  uint32_t n = 0;
  for (; n < count; ++n) {
    if (q[n].mode != EXEC_RT_WRITE_COMPACT_SIZE || (q[n].dst_va & 7u)) break;
    if (n && (q[n].dst_va <= q[n - 1].dst_va || (q[n].dst_va ^ q[0].dst_va) >= page_size)) break;
  }
  return n;
}

// Only reorder adjacent full build + own size pairs. The native AS lives
// outside guest memory in only mode. Its key is the aligned 40-bit VA.
// All size words must be distinct on one resident page. The caller also
// checks the physical backing of the later decode inputs against that page.
enum { EXEC_RT_PAIR_LIMIT = 128 };
static inline uint32_t execRtPairPrefix(const ExecStream *s, uint32_t i, uint32_t end,
                                        uint64_t page_size) {
  if ((s->flags & EXEC_ORDER_TOTAL) || end > s->nops || i >= end) return 0;
  uint32_t n = 0;
  uint64_t first = 0, last = 0;
  while (end - i >= 2 && n < EXEC_RT_PAIR_LIMIT) {
    ExecOp a = s->ops[i], z = s->ops[i + 1];
    if (a.op != EXEC_OP_BUILD_AS || z.op != EXEC_OP_COPY_AS ||
        a.at >= s->nbuild_as || z.at >= s->ncopy_as) break;
    const ExecBuildAS *b = &s->build_as[a.at];
    const ExecCopyAS *q = &s->copy_as[z.at];
    if (b->type != EXEC_RT_TYPE_BLAS || b->blas_builder != EXEC_RT_BUILDER_BUILD ||
        b->src_va || (b->flags & EXEC_RT_BUILD_PERFORM_UPDATE) ||
        !b->dst_va || (b->dst_va & ~0xffffffff00ull) ||
        !b->geom_count || b->first_geom >= s->nrt_geoms ||
        b->geom_count > s->nrt_geoms - b->first_geom ||
        q->mode != EXEC_RT_WRITE_COMPACT_SIZE || q->src_va != b->dst_va ||
        (q->dst_va & 7u) || q->dst_va <= last || (n && (q->dst_va ^ first) >= page_size)) break;
    for (uint32_t j = 1; j <= n; ++j)
      if (s->build_as[s->ops[i - 2*j].at].dst_va == b->dst_va) return n;
    if (!n) first = q->dst_va;
    last = q->dst_va;
    ++n;
    i += 2;
  }
  return n;
}

// Shared argument layout for the guest extractor and direct finish kernel.
typedef struct {
  uint64_t window_gpu;
  uint64_t blas_guest_va;
  uint64_t out_verts_gpu;
  uint64_t out_ptrs_gpu;
  uint64_t out_cnt_gpu;
  uint64_t out_aux_gpu;
  uint32_t max_tris;
  union { uint32_t hint_root, reuse_map; }; // extraction root or direct finish hint
  uint32_t opq_cap;
  uint32_t nonopq_cap;
  uint64_t direct_jobs, stats;
  uint32_t direct_count, rehydrate;
} RtExtractBlasArgs;
_Static_assert(sizeof(RtExtractBlasArgs) == 88, "RtExtractBlasArgs ABI");

// For tests/unit/test_rt_tlas_refit.c --neg; compiles to 0 in production.
#ifndef EXEC_RT_TRIM_NEG
#define EXEC_RT_TRIM_NEG(bit) 0
#endif
enum {
  EXEC_RT_TNEG_COMPACT = 1u << 0, EXEC_RT_TNEG_PERFORM = 1u << 1, EXEC_RT_TNEG_COUNT = 1u << 2,
  EXEC_RT_TNEG_SMALL = 1u << 3, EXEC_RT_TNEG_FLAGS_CHANGED = 1u << 4, EXEC_RT_TNEG_AGE = 1u << 5,
  EXEC_RT_TNEG_WIDE_OFF = 1u << 6, EXEC_RT_TNEG_BOTH_HINTS = 1u << 7, EXEC_RT_TNEG_MINMEM = 1u << 8,
  EXEC_RT_TNEG_NARROW = 1u << 9, EXEC_RT_TNEG_FIN_JOBS = 1u << 11,
  EXEC_RT_TNEG_FIN_EXTRACT = 1u << 12, EXEC_RT_TNEG_UNKNOWN = 1u << 14,
  EXEC_RT_TNEG_TOPO = 1u << 15, EXEC_RT_TNEG_WIDE_ACTIVE_COUNT = 1u << 16,
  EXEC_RT_TNEG_REFIT_ADVANCES_SEQ = 1u << 17
};

// rt_finish_direct may run beside the AS stage (no Dispatch -> AS barrier between it and the builds) only when it cannot write anything
// the AS stage reads. It writes decoded vertices only for a job without a decode job array (a.jobs == 0: the zero fill), and a non-direct
// job is filled by the guest extractor, which the AS stage does read. So: every job direct, every job array uploaded.
static inline int execRtFinishOverlap(const RtExtractBlasArgs *a, uint32_t n) {
  if (!n) return 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (!a[i].direct_count && !EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_FIN_EXTRACT)) return 0;
    if (!a[i].direct_jobs && !EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_FIN_JOBS)) return 0;
  }
  return 1;
}

typedef struct {
  uint64_t address, bytes;
} ExecRtSpan;

// The vertex span starts at the quantization header for VF16. Each geometry
// owns 36 * triangles bytes of packed float3 output in primitive order.
// The last buffer is a zeroed, aligned uint. A nonzero value invalidates
// the entire AS, even if only one triangle failed to decode.
typedef struct {
  uint64_t vertices, indices, transform, output, errors;
  uint32_t index_bytes, vertex_count, triangles, stride, vertex_format, index_format;
} ExecRtDirectJob;

typedef struct {
  uint32_t job, first;
} ExecRtDirectTile;

_Static_assert(sizeof(ExecRtDirectJob) == 64 && sizeof(ExecRtDirectTile) == 8, "rt_decode_direct ABI");

// Exactly 64 threads per tile. Reject an undersized array before writing
// any entries. The caller must also bound the entire dispatch grid.
static inline uint32_t execRtDirectTiles(const ExecRtDirectJob *job, uint32_t index,
                                         ExecRtDirectTile *tiles, uint32_t capacity) {
  if (!job || !tiles || !job->triangles) return 0;
  uint32_t count = 1 + (job->triangles - 1) / 64;
  if (count > capacity) return 0;
  for (uint32_t i = 0; i < count; ++i) tiles[i] = (ExecRtDirectTile){index, i * 64};
  return count;
}

static inline int execRtSpanFits(ExecRtSpan s, uint64_t bytes, uint32_t alignment) {
  return s.address && !(s.address & (alignment - 1u)) && s.bytes >= bytes &&
         s.bytes <= UINT64_MAX - s.address;
}

// Span addresses are resolved Metal GPU addresses. The caller supplies
// allocation bounds, including the 32-byte prefix before vertex_va for VF16.
// Only the packed format has data-dependent index length. The device checks
// every dependent access against the caller's actual bound.
static inline int execRtPlanDirect(const ExecRtGeom *g, ExecRtSpan vb, ExecRtSpan ib,
                                   ExecRtSpan matrix, ExecRtSpan output, ExecRtSpan errors,
                                   ExecRtDirectJob *out) {
  if (!g || !out || !g->vertex_count || !g->vertex_va || !g->index_va ||
      !g->index_count || g->index_count % 3 || (g->geom_flags & ~3u) ||
      g->vertex_stride > 0xffffu || (g->vertex_format == 16 && g->vertex_va < 32)) return 0;
  uint32_t vf = g->vertex_format, fmt = g->index_format;
  if ((vf != 6 && vf != 16) || (fmt != 53 && fmt != 57 && fmt != 42)) return 0;
  uint32_t stride = (uint32_t)g->vertex_stride & 0x7fffu, width = vf == 6 ? 12 : 8;
  if ((stride & 3u) || stride < width || (g->vertex_stride != stride && fmt != 53)) return 0;
  uint64_t vsz = (uint64_t)(g->vertex_count - 1u) * stride + width + (vf == 16 ? 32u : 0u);
  // At minimum, packed indices need a header, one block, all triangle
  // words and one ushort (repeated corners are legal).
  uint64_t isz = fmt == 53 ? 30ull + 4ull * (g->index_count / 3u)
                           : (uint64_t)g->index_count * (fmt == 57 ? 2u : 4u);
  if (!execRtSpanFits(vb, vsz, 4) || !execRtSpanFits(ib, isz, fmt == 57 ? 2 : 4) ||
      ib.bytes > UINT32_MAX || !execRtSpanFits(output, (uint64_t)g->index_count * 12, 4) ||
      !execRtSpanFits(errors, 4, 4) ||
      (g->transform_va ? !execRtSpanFits(matrix, 48, 4) : matrix.address != 0)) return 0;
  *out = (ExecRtDirectJob){vb.address, ib.address, matrix.address, output.address, errors.address,
                           (uint32_t)ib.bytes, g->vertex_count, g->index_count / 3,
                           (uint32_t)g->vertex_stride, vf, fmt};
  return 1;
}

// The expanded buffer has no Metal index buffer and no Metal transform.
// Compare every geometry in order, even when total sizes are identical.
// Lifetime, successful initial build, residency and queue ordering remain
// the registry owner's responsibility. This predicate alone cannot prove them.
typedef struct {
  uint32_t triangles, flags;
} ExecRtDirectShape;

static inline int execRtDirectFlags(uint32_t flags) {
  const uint32_t prefer = EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_PREFER_FAST_BUILD;
  const uint32_t supported = prefer | EXEC_RT_BUILD_ALLOW_UPDATE | EXEC_RT_BUILD_ALLOW_COMPACTION |
                             EXEC_RT_BUILD_MINIMIZE_MEMORY | EXEC_RT_BUILD_PERFORM_UPDATE;
  return !(flags & ~supported) && (flags & prefer) != prefer &&
         (!(flags & EXEC_RT_BUILD_PERFORM_UPDATE) || (flags & EXEC_RT_BUILD_ALLOW_UPDATE));
}

// Accept fresh builds and in-place updates only. In particular a source
// on a non-update build can denote a dehydrated input. Reject it before
// constructing any Metal descriptor, even with otherwise valid geometry.
static inline int execRtDirectBuildSupported(const ExecBuildAS *b) {
  if (!b || b->type != EXEC_RT_TYPE_BLAS || !b->geom_count || !b->dst_va ||
      (b->dst_va & 255u) || !execRtDirectFlags(b->flags)) return 0;
  return (b->flags & EXEC_RT_BUILD_PERFORM_UPDATE) ? b->src_va == b->dst_va : !b->src_va;
}

// Only for an explicitly identified rehydrate operation. This is the
// self-source, compact VF16 layout. The GPU also rejects nonzero translation.
// The original guest BVH uses per-axis exponent scaling and sometimes
// recenters the vertices. Direct Metal triangles stay in object space.
static inline int execRtRehydrateSupported(const ExecBuildAS *b, const ExecRtDirectJob *jobs,
                                          uint32_t count) {
  if (!b || !jobs || !count || count != b->geom_count || b->type != EXEC_RT_TYPE_BLAS ||
      !b->dst_va || (b->dst_va & 255u) || b->src_va != b->dst_va ||
      b->flags != (EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_MINIMIZE_MEMORY)) return 0;
  for (uint32_t i = 0; i < count; ++i)
    if (jobs[i].vertex_format != 16 || jobs[i].index_format != 53 ||
        (jobs[i].stride & ~0x8000u) != 8 || !jobs[i].triangles) return 0;
  return 1;
}

static inline int execRtDirectRefit(const ExecBuildAS *b, uint32_t old_flags,
                                    const ExecRtDirectShape *old, uint32_t old_count,
                                    const ExecRtDirectShape *next) {
  const uint32_t update = EXEC_RT_BUILD_PERFORM_UPDATE;
  if (!execRtDirectBuildSupported(b) || !old || !next || !(b->flags & update) ||
      !(old_flags & EXEC_RT_BUILD_ALLOW_UPDATE) || (b->flags & ~update) != (old_flags & ~update) ||
      !old_count || b->geom_count != old_count) return 0;
  for (uint32_t i = 0; i < old_count; ++i) {
    if (!next[i].triangles || (next[i].flags & ~3u) || old[i].triangles != next[i].triangles ||
        old[i].flags != next[i].flags) return 0;
  }
  return 1;
}

// After execRtDirectRefit has checked every ordered bin, compare the
// binding too. The CPU shadow cannot tell whether the previous GPU decode
// succeeded. Leave indexed_tris to the finish kernel for that decision.
static inline int execRtSameDirectBinding(const GpuRtBlasEntry *a, const GpuRtBlasEntry *b) {
  const uint32_t required = 1u | 2u | 16u; // valid, indexed, direct map
  return (a->flags & required) == required && a->flags == b->flags &&
         a->guest_va && a->guest_va == b->guest_va &&
         a->mtl_res_id && a->mtl_res_id == b->mtl_res_id &&
         a->prim_ptrs_gpu && a->prim_ptrs_gpu == b->prim_ptrs_gpu &&
         a->geom_bases_gpu == b->geom_bases_gpu && a->geom_count == b->geom_count &&
         a->total_tris && a->total_tris == b->total_tris;
}

#endif
