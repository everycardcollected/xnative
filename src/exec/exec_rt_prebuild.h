// exec_rt_prebuild.h: guest BVH builder input layouts, and the rules for sizes, refits, eviction and heaps of ray structures. Prebuild
// reads descriptors, never geometry buffers.
#ifndef XNATIVE_EXEC_RT_PREBUILD_H
#define XNATIVE_EXEC_RT_PREBUILD_H
#include "exec.h"
#include "exec_rt_direct.h" // EXEC_RT_TRIM_NEG
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { XN_HW_RT_OFF, XN_HW_RT_BESIDE, XN_HW_RT_ONLY } XnHwRtMode;
static inline XnHwRtMode xnParseHwRt(const char *s) {
  if (s && !strcmp(s, "only")) return XN_HW_RT_ONLY;
  if (s && (!strcmp(s, "1") || !strcmp(s, "beside"))) return XN_HW_RT_BESIDE;
  return XN_HW_RT_OFF;
}
XnHwRtMode xnHwRtMode(void);
void xnSetHwRtMode(XnHwRtMode mode);

typedef struct {
  uint32_t type, flags, count, layout;
  uint64_t descs;
} XnRtInputs;
typedef struct {
  uint32_t type, flags;
  uint64_t transform;
  uint32_t index_format, vertex_format, indices, vertices;
  uint64_t index_va, vertex_va, stride;
} XnRtGeometry;
_Static_assert(sizeof(XnRtInputs) == 24 && sizeof(XnRtGeometry) == 56, "DXR input layout");
typedef int (*XnRtRead)(void *, uint64_t, void *, size_t);
typedef struct {
  uint32_t type, flags, count[2]; // TLAS instances or BLAS triangles by opacity
  int include_vertices;
} XnRtShape;

static inline int xnRtReadShape(XnRtRead read, void *ctx, uint64_t va, XnRtShape *out) {
  XnRtInputs h;
  if (!va || read(ctx, va, &h, sizeof h) || h.type > 1 || h.layout > 1) return 0;
  *out = (XnRtShape){.type = h.type, .flags = h.flags};
  if (h.type == EXEC_RT_TYPE_TLAS) {
    out->count[0] = h.count;
    return h.count <= (1u << 20);
  }
  if (h.count > 65536 || (h.count && !h.descs)) return 0;
  for (uint32_t i = 0; i < h.count; ++i) {
    XnRtGeometry g;
    uint64_t addr = h.descs + i * (h.layout ? 8u : sizeof g);
    if (addr < h.descs || (h.layout && read(ctx, addr, &addr, 8)) ||
        !addr || read(ctx, addr, &g, sizeof g) || g.type) return 0;
    uint32_t n = (g.index_format ? g.indices : g.vertices) / 3u;
    if (n > (1u << 24) - out->count[0] - out->count[1]) return 0;
    out->count[g.flags & EXEC_RT_GEOM_OPAQUE] += n;
  }
  return 1;
}
// Wide refit eligibility; exec_rt.m prints the value.
static inline int execRtTlasRefitWide(void) { return 1; }
// Padded instance capacity, for a genuine isUpdate only: a wide refit (!isUpdate) requires the exact instCount.
static inline int execRtTlasCapBucket(void) { return 1; }

// Per-corner vertices in a buffer of their own (default; rec->vertsBuf, published in GpuRtBlasEntry.geom_bases_gpu) or inline as BLAS
// primitiveData. The buffer keeps the BVH small and refits free of MTLAccelerationStructureRefitOptionPerPrimitiveData.
enum { EXEC_RT_VERTS_OFF = 0, EXEC_RT_VERTS_OUT_OF_LINE = 1, EXEC_RT_VERTS_INLINE = 2 };
static inline int execRtBlasVertsMode(int include_vertices, int inline_env) {
  if (!include_vertices) return EXEC_RT_VERTS_OFF;
  return inline_env ? EXEC_RT_VERTS_INLINE : EXEC_RT_VERTS_OUT_OF_LINE;
}

// A full guest TLAS build still provides every instance descriptor. Keep the native tree refittable for later same-size builds; leave
// compactable structures alone.
// Wide: D3D12's PREFER_FAST_BUILD and ALLOW_UPDATE are hints; neither forbids an update (ALLOW_UPDATE is required only on the source of a
// PERFORM_UPDATE). Metal allows Refit | PreferFastBuild, and a refit returns the same intersections as a build, only its traversal
// quality differs. So {FAST_BUILD} and ALLOW_UPDATE | {none, FAST_TRACE, FAST_BUILD} are eligible too. Excluded: PERFORM_UPDATE (the
// guest's own update path), ALLOW_COMPACTION, MINIMIZE_MEMORY (Refit usage grows the AS), FAST_TRACE|FAST_BUILD (invalid in D3D12) and
// any unknown bit. The instance count stays exact: Metal refit requires the descriptor the source was built with.
static inline int execRtTlasFlagsRefittable(uint32_t flags, int wide) {
  if (flags == 0 || flags == EXEC_RT_BUILD_PREFER_FAST_TRACE) return 1;
  if (!wide && !EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_WIDE_OFF)) return 0;
  uint32_t hint = flags & ~(uint32_t)EXEC_RT_BUILD_ALLOW_UPDATE;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_COMPACT)) hint &= ~(uint32_t)EXEC_RT_BUILD_ALLOW_COMPACTION;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_PERFORM)) hint &= ~(uint32_t)EXEC_RT_BUILD_PERFORM_UPDATE;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_MINMEM)) hint &= ~(uint32_t)EXEC_RT_BUILD_MINIMIZE_MEMORY;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_UNKNOWN)) hint &= 63u;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_BOTH_HINTS) &&
      hint == (EXEC_RT_BUILD_PREFER_FAST_TRACE | EXEC_RT_BUILD_PREFER_FAST_BUILD)) return 1;
  if (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_NARROW) && hint == EXEC_RT_BUILD_PREFER_FAST_BUILD) return 0;
  return hint == 0 || hint == EXEC_RT_BUILD_PREFER_FAST_TRACE || hint == EXEC_RT_BUILD_PREFER_FAST_BUILD;
}
static inline int execRtTlasRefittableW(uint32_t flags, uint32_t count, int wide) {
  return (count >= 64 || EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_SMALL)) && execRtTlasFlagsRefittable(flags, wide);
}

// Padded TLAS capacity with hysteresis. Refittable TLAS builds (instCount >= 64, bucketOn != 0) get a capacity aligned to 256 with
// headroom, so a change of up to about 50 instances a frame still refits in place (capCount == priorCap). Inactive slots [instCount,
// capCount) have mask=0, identity transform, dummyBlas.
static inline uint32_t execRtTlasCapCount(uint32_t instCount, uint32_t priorCap,
                                          uint32_t flags, int wide, int bucketOn) {
  const uint32_t kMax = 1u << 20;
  if (instCount > kMax) instCount = kMax;
  if (!bucketOn || instCount == 0u || !execRtTlasRefittableW(flags, instCount, wide))
    return instCount;
  if (priorCap >= instCount && priorCap <= kMax &&
      (priorCap <= 512u || (uint64_t)instCount * 2ull >= (uint64_t)priorCap)) {
    return priorCap;
  }
  uint32_t margin = instCount >> 4;
  if (margin < 64u) margin = 64u;
  uint64_t target = (uint64_t)instCount + (uint64_t)margin;
  target = (target + 255ull) & ~255ull;
  if (target > (uint64_t)kMax) target = (uint64_t)kMax;
  return (uint32_t)target;
}

// Never pad on !isUpdate wide refits; a genuine isUpdate may keep its padded cap. The Metal SDK allows refit only for geometry that
// changed: it "may not be possible ... after adding or removing geometry" (MTL4ComputeCommandEncoder.h, refitAccelerationStructure:). A
// padded slot is an empty instance: mask 0, identity transform, rt->dummyBlas with triangleCount 0 (exec_rt.m ensureDummyBlasBuilt).
// Growing instCount inside the cap would turn such slots into live instances (adding geometry and changing a BLAS reference), and
// shrinking would empty live ones.
static inline uint32_t execRtTlasCapCountForOp(uint32_t instCount, uint32_t priorCap, uint32_t flags,
                                               int isUpdate, int wide, int bucketOn) {
  const uint32_t kMax = 1u << 20;
  if (instCount > kMax) instCount = kMax;
  if (!isUpdate) return instCount;
  return execRtTlasCapCount(instCount, priorCap, flags, wide, bucketOn);
}

// A copied TLAS has priorFlags = UINT32_MAX, so it cannot match an eligible build.
static inline int execRtTlasReuseW(uint32_t flags, uint32_t count, uint32_t priorFlags,
                                   uint32_t priorCount, uint32_t sinceBuild, int wide) {
  // Bound traversal degradation from reordered instances and moving objects.
  return execRtTlasRefittableW(flags, count, wide) &&
         (flags == priorFlags || EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_FLAGS_CHANGED)) &&
         (count == priorCount || EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_COUNT)) &&
         (sinceBuild < 31 || (EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_AGE) && sinceBuild == 31));
}

// May Metal refit this TLAS? For a genuine guest PERFORM_UPDATE (isUpdate=1) and for our own refit of a full guest build (isUpdate=0):
// - never across a BLAS compaction swap or a change of the BLAS registry (builtTopoGen != curTopoGen);
// - isUpdate: within the matching capCount when srcAllowUpdate && instCount <= capCount && instCount == priorInstCount;
// - !isUpdate: only with hostUnguarded, and then with exact instCount == priorInstCount, capCount == priorCapCount and reuse. The guest
//   asked for a full build, and nothing here compares BLAS identity per slot: at a constant count, a slot moving from car A's BLAS to car
//   B's would be refit into stale geometry.
static inline int execRtTlasCanRefitEx(int isUpdate, int hasPrior, int sameSrcDst, int srcAllowUpdate,
                                       uint32_t flags, uint32_t instCount, uint32_t capCount,
                                       uint32_t priorFlags, uint32_t priorInstCount, uint32_t priorCapCount,
                                       uint32_t sinceBuild, uint64_t builtTopoGen, uint64_t curTopoGen, int wide,
                                       int hostUnguarded) {
  if (!hasPrior) return 0;
  if (builtTopoGen != curTopoGen && !EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_TOPO)) return 0;
  if (isUpdate) {
    return srcAllowUpdate && instCount <= capCount &&
           instCount == priorInstCount && capCount == priorCapCount;
  }
  if (!hostUnguarded) return 0;
  if (!sameSrcDst) return 0;
  if (instCount != priorInstCount && !EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_WIDE_ACTIVE_COUNT)) return 0;
  return execRtTlasReuseW(flags, capCount, priorFlags, priorCapCount, sinceBuild, wide);
}
// XNATIVE_HW_RT_WIDE_REFIT_UNGUARDED (default 0): nonzero allows host refits of full guest builds.
static inline int execRtTlasHostRefitVal(const char *v) { return v && *v && atoi(v) != 0; }
static inline int execRtTlasHostRefitUnguarded(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v < 0) {
    v = execRtTlasHostRefitVal(getenv("XNATIVE_HW_RT_WIDE_REFIT_UNGUARDED"));
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
  }
  return v;
}
static inline int execRtTlasCanRefit(int isUpdate, int hasPrior, int sameSrcDst, int srcAllowUpdate,
                                     uint32_t flags, uint32_t instCount, uint32_t capCount,
                                     uint32_t priorFlags, uint32_t priorInstCount, uint32_t priorCapCount,
                                     uint32_t sinceBuild, uint64_t builtTopoGen, uint64_t curTopoGen, int wide) {
  return execRtTlasCanRefitEx(isUpdate, hasPrior, sameSrcDst, srcAllowUpdate, flags, instCount, capCount,
                              priorFlags, priorInstCount, priorCapCount, sinceBuild, builtTopoGen, curTopoGen, wide,
                              execRtTlasHostRefitUnguarded());
}

// tlasLastBuildSeq is the latest full buildAccelerationStructure: on a TLAS slot. Never advance it on refitAccelerationStructure:, which
// is not guaranteed to re-bind swapped BLAS MTLResourceIDs: drainDeferredRetireLocked would then free a compacted oldAs still in use.
static inline uint32_t execRtTlasLastBuildSeqNext(uint32_t priorBuildSeq, uint32_t curTlasSeq, int canRefit) {
  if (!canRefit || EXEC_RT_TRIM_NEG(EXEC_RT_TNEG_REFIT_ADVANCES_SEQ)) return curTlasSeq;
  return priorBuildSeq;
}

// Could TLAS T reference a BLAS AS? T: last full build at tlasLastBuildSeq, latest build/refit at tlasLastSeq, GPU completion
// tlasCompleted. The BLAS: born at blasBirthSeq, latest observed GPU/floor use blasLu. 0 iff T provably cannot:
// 1. Birth order: a BLAS AS installed when rt->tlasSeq == blasBirthSeq is only visible to TLAS builds/refits with seq > blasBirthSeq
//    (prepTlas increments ++rt->tlasSeq). If tlasLastSeq <= blasBirthSeq, T ran before that AS existed.
// 2. Use order: rt_registry_instances / rt_convert_instances max-stamp slotAuxBuf.last_use with tlasSeq for every resolved BLAS instance,
//    and in-place AS reuse raises lu_floor before zeroing aux. Once tlasCompleted holds, every build/refit of T up through tlasLastSeq
//    has finished, and T's last full build dropped all older references; hence tlasLastBuildSeq > blasLu proves T references this AS
//    nowhere.
// 3. Unknown sequences (0) or in-flight TLASes (!tlasCompleted) past blasBirthSeq return 1.
static inline int execRtTlasAffectedByBlas(uint32_t tlasLastBuildSeq, uint32_t tlasLastSeq,
                                           int tlasCompleted, uint32_t blasBirthSeq, uint32_t blasLu) {
  if (tlasLastBuildSeq == 0u || tlasLastSeq == 0u) return 1;
  if (tlasLastSeq <= blasBirthSeq) return 0;
  if (tlasCompleted && tlasLastBuildSeq > blasLu) return 0;
  return 1;
}

// The two numbers above when an object is written again. Tree, triangle map and corners share them, so they speak for the oldest part: only when
// no part goes on may the object count as born now. If one does, scenes from before still read it, and the floor covers all of them, also those
// in flight whose stamp the new table row wipes out.
static inline void execRtPartsBorn(uint32_t tlasSeq, int keepsAPart, uint32_t *birth, uint32_t *luFloor) {
  if (!keepsAPart) { *birth = tlasSeq; *luFloor = 0u; }
  else if (tlasSeq > *luFloor) *luFloor = tlasSeq;
}

// Whether everything a scene was built with up to lastSeq has ended on the GPU, for the question above. The GPU goes on while we ask: a scene that
// ends after an object's last use was read has stamped it too late for us, and would pass for one that never named the object. So the reader first
// notes which scenes have ended, then reads the stamp, and scene builds from usesAt on (0 = no such limit) count as unfinished for that object.
static inline int execRtTlasEnded(uint32_t lastSeq, uint64_t lastTicket, uint64_t endedTicket, uint32_t completedSeq, uint32_t usesAt) {
  if (usesAt && lastSeq >= usesAt) return 0;
  if (lastTicket != 0ull && endedTicket >= lastTicket) return 1;
  return lastSeq != 0u && lastSeq <= completedSeq;
}

// Can a brand-new (or recovered-from-bad) BLAS registration without a retired oldAs affect an existing TLAS T? Only if T has unresolved
// instances (partial coverage, tableBuf flags bit 2 or had_missing), whose masked-out slots this BLAS would now resolve. In beside mode
// (!onlyMode) static .rpf BLASes are discovered after TLAS execution, so an in-flight TLAS (!tlasCompleted) whose miss state is not
// visible yet counts as affected.
static inline int execRtTlasAffectedByNewBlas(int onlyMode, int tlasCompleted,
                                              int tlasHadMissing, uint32_t tlasGpuFlags) {
  if (tlasHadMissing) return 1;
  if ((tlasGpuFlags & 4u) != 0u) return 1;
  if (!onlyMode && !tlasCompleted) return 1;
  return 0;
}

// Whether a native TLAS built with these flags / count carries MTLAccelerationStructureUsageRefit
// (execRtTlasUsage below: guest ALLOW_UPDATE, or our own refittable full builds).
static inline int execRtTlasRefitUsageW(uint32_t flags, uint32_t count, int wide) {
  return (flags & EXEC_RT_BUILD_ALLOW_UPDATE) != 0 || execRtTlasRefittableW(flags, count, wide);
}

// Why a full guest TLAS build was not turned into a native refit ([HW_RT_DIAG] exit line).
typedef enum { kRtTlasMissNoPrior, kRtTlasMissFlags, kRtTlasMissFlagsChanged, kRtTlasMissCount, kRtTlasMissAge,
               kRtTlasMissTopo, kRtTlasMissN } RtTlasMissWhy;
static inline RtTlasMissWhy execRtTlasMissWhyEx(int hasPrior, uint32_t flags, uint32_t instCount, uint32_t capCount,
                                                uint32_t priorFlags, uint32_t priorInstCount, uint32_t priorCapCount,
                                                uint32_t sinceBuild, uint64_t builtTopoGen, uint64_t curTopoGen,
                                                int wide) {
  if (!hasPrior) return kRtTlasMissNoPrior;
  if (!execRtTlasRefittableW(flags, capCount, wide)) return kRtTlasMissFlags;
  if (flags != priorFlags) return kRtTlasMissFlagsChanged;
  if (instCount != priorInstCount || capCount != priorCapCount) return kRtTlasMissCount;
  if (builtTopoGen != curTopoGen) return kRtTlasMissTopo;
  return sinceBuild >= 31 ? kRtTlasMissAge : kRtTlasMissN;
}

// BLAS compaction. XNATIVE_HW_RT_COMPACT_PCT (default 0 = always; 1..100 = only when liveRtBytes >= pct% of budget).
// XNATIVE_HW_RT_COMPACT_INTERVAL (default 16 TLAS builds; 0 = at once whenever the budget gate allows).
static inline uint32_t execRtCompactPctVal(const char *v) {
  if (!v || !*v) return 0u;
  char *end = NULL;
  long parsed = strtol(v, &end, 10);
  if (end == v) return 0u;
  if (parsed <= 0) return 0u;
  if (parsed > 100) return 100u;
  return (uint32_t)parsed;
}

static inline uint32_t execRtCompactIntervalVal(const char *v) {
  if (!v || !*v) return 16u;
  char *end = NULL;
  long parsed = strtol(v, &end, 10);
  if (end == v) return 16u;
  if (parsed <= 0) return 0u;
  if (parsed > 1024) return 1024u;
  return (uint32_t)parsed;
}

static inline int execRtShouldCompact(uint64_t totalBlasBytes, uint64_t maxBlasBytes, uint32_t compactPct) {
  if (compactPct == 0u) return 1;
  if (compactPct > 100u) compactPct = 100u;
  uint64_t threshold = (maxBlasBytes / 100ull) * (uint64_t)compactPct +
                       ((maxBlasBytes % 100ull) * (uint64_t)compactPct) / 100ull;
  return totalBlasBytes >= threshold ? 1 : 0;
}

// Decide whether to flush a pending compaction batch once execRtShouldCompact() holds.
// Flushes immediately if interval is 0, a full batch is queued, the ring is >=50% full, memory is >=85% budget
// (urgent reclamation before eviction), or at least intervalTlas TLAS builds elapsed since the last compaction batch.
static inline int execRtCompactBatchReady(uint64_t totalBlasBytes, uint64_t maxBlasBytes, uint32_t compactPct,
                                          uint32_t pendingCompactions, uint32_t maxSlots, uint32_t batchMax,
                                          uint32_t tlasSeq, uint32_t lastCompactTlasSeq, uint32_t intervalTlas) {
  if (pendingCompactions == 0u) return 0;
  if (!execRtShouldCompact(totalBlasBytes, maxBlasBytes, compactPct)) return 0;
  if (intervalTlas == 0u) return 1;
  if (batchMax > 0u && pendingCompactions >= batchMax) return 1;
  if (maxSlots > 0u && pendingCompactions >= (maxSlots >> 1)) return 1;
  if (execRtShouldCompact(totalBlasBytes, maxBlasBytes, 85u)) return 1;
  return (tlasSeq >= lastCompactTlasSeq && (tlasSeq - lastCompactTlasSeq) >= intervalTlas) ? 1 : 0;
}

// Effective TLAS-sequence recency for BLAS LRU ordering: max(GPU last_use, in-place reuse floor, build/copy seq). Without it a freshly
// built, copied or reused BLAS, whose slotAux.last_use is zero, would sort as the oldest.
static inline uint32_t execRtBlasEffectiveSeq(uint32_t rawLu, uint32_t luFloor, uint32_t builtTlasSeq) {
  uint32_t seq = rawLu > luFloor ? rawLu : luFloor;
  return seq > builtTlasSeq ? seq : builtTlasSeq;
}

static inline int execRtBlasIsLivePinned(uint32_t tlasSeq, uint32_t rawLu, uint32_t luFloor,
                                         uint32_t builtTlasSeq, uint32_t livePinWindow,
                                         uint32_t recentBuildWindow) {
  uint32_t lu = rawLu > luFloor ? rawLu : luFloor;
  if (lu != 0u && tlasSeq >= lu && (tlasSeq - lu) <= livePinWindow) return 1;
  if (tlasSeq >= builtTlasSeq && (tlasSeq - builtTlasSeq) <= recentBuildWindow) return 1;
  return 0;
}

// Default limit for all XN_LEDGER_RAY_TRACING memory (physical allocatedSize of BLASes, TLASes, static RT tables, and deferred-retire
// oldAs), by Metal's recommendedMaxWorkingSetSize: 1536 MiB on >= 12 GiB Macs, 1024 MiB below. XNATIVE_HW_RT_BUDGET_MB overrides it.
static inline uint64_t execRtDefaultBudgetMb(uint64_t recommendedWorkingSetBytes) {
  if (recommendedWorkingSetBytes >= (12ull << 30)) return 1536ull;
  if (recommendedWorkingSetBytes > 0ull) return 1024ull;
  return 1536ull;
}

// Metal's allocatedSize is rounded to Apple Silicon's 16 KiB pages: an estimate before the allocation.
static inline uint64_t execRtAlignAllocBytes(uint64_t reqBytes) {
  if (reqBytes == 0ull) return 0ull;
  const uint64_t kPage = 16384ull;
  if (reqBytes > UINT64_MAX - (kPage - 1ull)) return reqBytes;
  return (reqBytes + (kPage - 1ull)) & ~(kPage - 1ull);
}

// The live RT budget less a reserve (at most 10%) for allocations the GPU still has to retire (d->rtRetireQ). Pass 0 reclaims down to
// 85%, below the lowest possible effective budget (90%), so BLASes retiring during eviction never trigger another round.
static inline uint64_t execRtEffectiveBudgetBytes(uint64_t maxBudgetBytes, uint64_t pendingRetireBytes) {
  uint64_t maxReserve = maxBudgetBytes / 10ull;
  uint64_t reserve = pendingRetireBytes < maxReserve ? pendingRetireBytes : maxReserve;
  return maxBudgetBytes > reserve ? (maxBudgetBytes - reserve) : 0ull;
}

// Eviction plan in 3 tiers, longest unused first. Passes 0 and 1 never evict a BLAS that a visible or in-flight TLAS uses.
typedef struct {
  uint64_t effectiveBudget; // Pass 0 trigger: budget - min(pendingRetire, 10% budget) (>= 90% budget)
  uint64_t pass0Target;     // Pass 0 reclaim target: 85% budget
  uint64_t softCapBytes;    // Pass 1 trigger (warm-unreferenced): 105% budget
  uint64_t pass1Target;     // Pass 1 reclaim target: 92% budget
  uint64_t hardCapBytes;    // Pass 2 emergency trigger: 112.5% budget
  uint64_t pass2Target;     // Pass 2 reclaim target: 100% budget
  uint32_t pass0LivePin;    // 128 TLAS builds (~25 frames)
  uint32_t pass0BuildPin;   // 32 TLAS builds (~6 frames)
  uint32_t pass1LivePin;    // 24 TLAS builds (~4-5 frames; protects all current & in-flight TLAS BLASes)
  uint32_t pass1BuildPin;   // 12 TLAS builds (~2-3 frames)
} ExecRtEvictPlan;

static inline ExecRtEvictPlan execRtPlanEviction(uint64_t maxBudgetBytes, uint64_t pendingRetireBytes) {
  ExecRtEvictPlan p;
  p.effectiveBudget = execRtEffectiveBudgetBytes(maxBudgetBytes, pendingRetireBytes);
  p.pass0Target     = (maxBudgetBytes / 100ull) * 85ull + ((maxBudgetBytes % 100ull) * 85ull) / 100ull;
  uint64_t softAdd  = maxBudgetBytes / 20ull; // +5%
  p.softCapBytes    = (maxBudgetBytes <= UINT64_MAX - softAdd) ? (maxBudgetBytes + softAdd) : UINT64_MAX;
  p.pass1Target     = (maxBudgetBytes / 100ull) * 92ull + ((maxBudgetBytes % 100ull) * 92ull) / 100ull;
  uint64_t hardAdd  = maxBudgetBytes >> 3;    // +12.5%
  p.hardCapBytes    = (maxBudgetBytes <= UINT64_MAX - hardAdd) ? (maxBudgetBytes + hardAdd) : UINT64_MAX;
  p.pass2Target     = maxBudgetBytes;
  p.pass0LivePin    = 128u;
  p.pass0BuildPin   = 32u;
  p.pass1LivePin    = 24u;
  p.pass1BuildPin   = 12u;
  return p;
}

// XNATIVE_HW_RT=only cannot rebuild what was thrown out: the title did its part once and only names the object again. So less at a time
// (down to 95% of the limit, not 85%: about 150 MiB of 3072 instead of 460), and nothing that a scene had in the last 1500 scene builds,
// about 300 frames, instead of 128, as long as the 105% hold. The reserve for memory that the GPU still has to let go is 2%, not 10%, or
// the memory just thrown out would lower the limit and start the next round: the target has to stay below the lowest trigger.
enum { EXEC_RT_EVICT_LESS_PIN = 1500u, EXEC_RT_EVICT_LESS_RETRY = 64u };
static inline ExecRtEvictPlan execRtPlanEvictionLess(uint64_t maxBudgetBytes, uint64_t pendingRetireBytes) {
  ExecRtEvictPlan p = execRtPlanEviction(maxBudgetBytes, 0ull);
  const uint64_t most = maxBudgetBytes / 50ull;
  p.effectiveBudget = maxBudgetBytes - (pendingRetireBytes < most ? pendingRetireBytes : most);
  p.pass0Target = maxBudgetBytes - maxBudgetBytes / 20ull;
  p.pass0LivePin = p.pass0BuildPin = EXEC_RT_EVICT_LESS_PIN;
  return p;
}
// The limit itself (XNATIVE_RT_EVICT_LESS=2). What the title still names stays until it overwrites or frees it, up to half more than the
// usual limit, as long as the Mac has room. Only when its memory runs full (usedPct), 3% of what is there goes at a time, longest unused
// first, never below the usual limit and never above the half more. Unknown memory (0) counts as full: the usual limit.
enum { EXEC_RT_KEEP_FULL_PCT = 89u };
static inline uint64_t execRtKeepLimit(uint64_t usual, uint64_t live, uint32_t usedPct, uint32_t fullPct) {
  if (!usedPct) return usual;
  const uint64_t most = usual + usual / 2ull;
  if (usedPct < fullPct) return most;
  const uint64_t less = live - live / 32ull;
  return less > most ? most : less > usual ? less : usual;   // never above most: with everything in use the limit would grow along with it
}
// After a round in which all that was left is protected: may this one be left out? 1 = nothing to find yet. The list is sorted for every round.
static inline int execRtEvictWait(uint32_t tier, uint32_t emptySeq, uint32_t tlasSeq, int less, uint64_t rawLive, uint64_t live, uint64_t extra, const ExecRtEvictPlan *p) {
  if (less ? tlasSeq - emptySeq >= EXEC_RT_EVICT_LESS_RETRY : emptySeq != tlasSeq) return 0;
  return rawLive + extra <= p->hardCapBytes && (tier >= 2u || (tier >= 1u && live + extra <= p->softCapBytes));
}

// A round over the bytes that finds nothing it may drop ends after its first pass, and then the order never mattered: the list needs no sorting.
// 1 = that is this round, once a look at every object found none that pass 0 may drop. The full round then would have dropped nothing and noted tier 1, too.
static inline int execRtEvictNothing(int byCount, int candidates, uint64_t live, uint64_t extra, const ExecRtEvictPlan *p) {
  return !byCount && !candidates && live + extra > p->pass0Target && live + extra <= p->softCapBytes;
}

static inline int execRtEvictSkipCandidate(int pass, int isBad, int overCount, int compactPending,
                                           uint32_t tlasSeq, uint32_t rawLu, uint32_t luFloor,
                                           uint32_t builtTlasSeq, const ExecRtEvictPlan *plan) {
  if (isBad && !overCount) return 1;
  if (pass == 0) {
    if (compactPending) return 1;
    if (execRtBlasIsLivePinned(tlasSeq, rawLu, luFloor, builtTlasSeq,
                               plan->pass0LivePin, plan->pass0BuildPin)) return 1;
  } else if (pass == 1) {
    if (execRtBlasIsLivePinned(tlasSeq, rawLu, luFloor, builtTlasSeq,
                               plan->pass1LivePin, plan->pass1BuildPin)) return 1;
  }
  return 0;
}

// Room is made before a copy, and the copy's source may be the longest unused object of all. It stays: its table row is still read by that copy,
// and a copy that finds the row emptied stays out of every ray scene. wanted: the clean-up would let it go.
static inline int execRtLetGo(int wanted, int copying) { return wanted && !copying; }

// Cap on uncompacted oldAs bytes waiting for the GPU at once (~6.25% of the budget, floor 32 MiB, ceiling 25%), so a large compaction
// wave does not need hundreds of MiB more for a moment.
static inline uint64_t execRtMaxDeferredCompactBytes(uint64_t maxBudgetBytes) {
  uint64_t cap = maxBudgetBytes >> 4;
  uint64_t floorBytes = 32ull << 20;
  if (cap < floorBytes) cap = floorBytes;
  if (maxBudgetBytes > 0ull && cap > (maxBudgetBytes >> 2)) cap = maxBudgetBytes >> 2;
  return cap;
}

// Does compacting a BLAS save >=15% logical bytes and at least one physical 16 KiB page? Returns 256B-aligned compacted size if
// worthwhile, else 0.
static inline uint64_t execRtCompactWorthwhile(uint64_t oldLogicalSize, uint64_t oldAllocBytes,
                                               uint64_t compactSize) {
  if (compactSize < 256ull) return 0ull;
  uint64_t alignedC = (compactSize > UINT64_MAX - 255ull) ? compactSize : ((compactSize + 255ull) & ~255ull);
  if (alignedC + 4096ull >= oldLogicalSize) return 0ull;
  if ((oldLogicalSize - alignedC) * 100ull < oldLogicalSize * 15ull) return 0ull;
  uint64_t estAlloc = execRtAlignAllocBytes(alignedC);
  if (oldAllocBytes > 0ull && estAlloc >= oldAllocBytes) return 0ull;
  return alignedC;
}

// For EXEC_RT_COPY_COMPACT: allocate the destination at the source's compacted size when known; else it stays 1.8 to 2.2 times too large
// for good.
static inline uint64_t execRtCopyCompactAllocSize(uint64_t srcLogicalSize, uint64_t knownCompactSize,
                                                  int isCompactCopy) {
  if (!isCompactCopy || knownCompactSize < 256ull) return srcLogicalSize;
  uint64_t alignedC = (knownCompactSize > UINT64_MAX - 255ull) ? knownCompactSize
                                                               : ((knownCompactSize + 255ull) & ~255ull);
  if (alignedC >= 256ull && alignedC <= srcLogicalSize) return alignedC;
  return srcLogicalSize;
}

// Two separate pools of 4 MiB MTLHeapTypePlacement slabs (private, untracked):
// - EXEC_RT_HEAP_STAGING: bump-only slabs for uncompacted BLAS builds awaiting compaction (!updatable && !compacted && willCompact && 16
//   KiB <= sz <= 2 MiB). Once the GPU retires the originals, the whole slab drops to live_count==0 and is freed.
// - EXEC_RT_HEAP_COMPACTED: coalescing free-list slabs for compacted BLASes, small (<16 KiB) or non-compacting BLASes <= 2 MiB, and BLAS
//   primPtrs/vertsBuf <= 2 MiB. Packs at hardware alignment (256B..4KiB) instead of 16 KiB pages, which saves 200 to 400 MiB of rounding.
// - Larger than 2 MiB, or a failed heap allocation: a standalone allocation.
// - Only the MTLHeap itself is registered to XN_LEDGER_RAY_TRACING (create_heap / retire_heap), never the objects inside it, or they
//   would be counted twice.
enum {
  EXEC_RT_HEAP_NONE      = 0u,
  EXEC_RT_HEAP_STAGING   = 1u,
  EXEC_RT_HEAP_COMPACTED = 2u,
};

#define EXEC_RT_HEAP_SLAB_BYTES   (4ull << 20)  // 4 MiB MTLHeapTypePlacement slab
#define EXEC_RT_HEAP_MAX_ALLOC    (2ull << 20)  // > 2 MiB -> standalone fallback
#define EXEC_RT_HEAP_SMALL_CUTOFF (16ull << 10) // < 16 KiB -> compactedPool directly (reclaims 16 KiB rounding)
#define EXEC_RT_HEAP_MIN_ALIGN    256ull        // Minimum placement alignment (power of 2)

// XNATIVE_HW_RT_HEAP_POOL: "1" turns the heap pools on; off by default, experimental.
static inline int execRtHeapPoolEnabledVal(const char *v) {
  if (!v || !*v) return 0;
  return atoi(v) != 0 ? 1 : 0;
}

// Is the cap on deferred compaction memory reached? Counts standalone and heap-backed oldAs.
static inline int execRtDeferredCompactCapped(uint64_t deferredStandaloneBytes, uint64_t deferredHeapBytes,
                                              uint64_t maxDeferredBytes) {
  uint64_t total = (deferredStandaloneBytes <= UINT64_MAX - deferredHeapBytes)
                       ? (deferredStandaloneBytes + deferredHeapBytes)
                       : UINT64_MAX;
  return total >= maxDeferredBytes ? 1 : 0;
}

static inline uint32_t execRtHeapPoolClass(uint64_t allocSize, int isUpdatable, int willCompact,
                                           int isCompacted, int poolEnabled) {
  if (!poolEnabled || allocSize == 0ull || allocSize > EXEC_RT_HEAP_MAX_ALLOC) return EXEC_RT_HEAP_NONE;
  if (!isUpdatable && !isCompacted && willCompact && allocSize >= EXEC_RT_HEAP_SMALL_CUTOFF) {
    return EXEC_RT_HEAP_STAGING;
  }
  return EXEC_RT_HEAP_COMPACTED;
}

static inline uint64_t execRtAlignUpPow2(uint64_t v, uint64_t align) {
  if (align <= 1ull) return v;
  uint64_t mask = align - 1ull;
  if (v > UINT64_MAX - mask) return UINT64_MAX;
  return (v + mask) & ~mask;
}

typedef struct {
  uint32_t slab_id; // 0 = standalone; >0 = XnRtHeapSlab.id
  uint8_t  kind;    // EXEC_RT_HEAP_NONE / STAGING / COMPACTED
  uint8_t  pad[3];
  uint64_t offset;  // byte offset inside MTLHeap
  uint64_t size;    // reserved aligned size inside MTLHeap
} XnRtHeapLease;

typedef struct {
  uint64_t off;
  uint64_t len;
} XnRtHeapFreeSeg;

typedef struct {
  uint32_t id;
  uint8_t  kind;
  uint8_t  pad[3];
  void    *heap;         // retained id<MTLHeap> (or mock handle in unit tests)
  uint64_t size;         // placement capacity (4 MiB)
  uint64_t alloc_bytes;  // physical [heap allocatedSize] registered to XN_LEDGER_RAY_TRACING
  uint64_t bump_off;     // used by EXEC_RT_HEAP_STAGING (strictly bump-only so draining slabs empty fast)
  uint64_t used_bytes;   // sum of live + in-flight-retiring sub-alloc sizes
  uint64_t max_free_len; // cached max free segment length for O(1) skip of full slabs
  uint32_t live_count;   // refcount: incremented on sub-alloc, decremented ONLY after GPU completion
  uint32_t free_count;
  uint32_t free_cap;
  XnRtHeapFreeSeg *free_segs;
} XnRtHeapSlab;

typedef struct {
  void         *obj;           // retained sub-allocated MTLAccelerationStructure / MTLBuffer
  XnRtHeapLease lease;
  uint64_t      retire_ticket; // UINT64_MAX = stamp on next observed cur_ticket
} XnRtHeapRetireEnt;

typedef struct {
  void    *heap;
  uint64_t alloc_bytes;
} XnRtHeapPendingFree;

typedef struct {
  void *(*create_heap)(void *ctx, uint32_t kind, uint64_t size, uint64_t *out_alloc_bytes);
  void  (*retire_heap)(void *ctx, void *heap, uint64_t alloc_bytes);
  void  (*release_obj)(void *ctx, void *obj);
} XnRtHeapBackend;

typedef struct {
  XnRtHeapSlab        *slabs;
  uint32_t             slab_count;
  uint32_t             slab_cap;
  uint32_t             next_slab_id;
  uint32_t             staging_active_id;

  XnRtHeapRetireEnt   *retire_q;
  uint32_t             retire_count;
  uint32_t             retire_cap;

  XnRtHeapPendingFree *pending_heaps;
  uint32_t             pending_heap_count;
  uint32_t             pending_heap_cap;

  uint32_t stg_slabs;
  uint32_t cmp_slabs;
  uint32_t stg_live_allocs;
  uint32_t cmp_live_allocs;
  uint64_t stg_bytes;
  uint64_t cmp_bytes;
  uint64_t total_heap_bytes;   // exact sum of alloc_bytes across all live slabs (stg_bytes + cmp_bytes)
  uint64_t pending_free_bytes; // sum of lease.size across retire_q awaiting GPU completion
  uint64_t stat_created_slabs;
  uint64_t stat_freed_slabs;
  uint64_t stat_fallbacks;
} XnRtHeapPool;

static inline void xnRtHeapPoolInit(XnRtHeapPool *p) {
  if (!p) return;
  memset(p, 0, sizeof *p);
  p->next_slab_id = 1u;
}

static inline uint32_t xnRtHeapPoolFindSlab(const XnRtHeapPool *p, uint32_t slabId) {
  if (!p || slabId == 0u) return UINT32_MAX;
  for (uint32_t i = 0u; i < p->slab_count; ++i) {
    if (p->slabs[i].id == slabId) return i;
  }
  return UINT32_MAX;
}

static inline void xnRtHeapSlabRecomputeMaxFree(XnRtHeapSlab *s) {
  uint64_t mx = 0ull;
  for (uint32_t i = 0u; i < s->free_count; ++i) {
    if (s->free_segs[i].len > mx) mx = s->free_segs[i].len;
  }
  s->max_free_len = mx;
}

static inline void xnRtHeapSlabFreeInsert(XnRtHeapSlab *s, uint64_t off, uint64_t len) {
  if (!s || len == 0ull) return;
  uint32_t idx = 0u;
  while (idx < s->free_count && s->free_segs[idx].off < off) idx++;
  int mergeL = (idx > 0u && s->free_segs[idx - 1u].off + s->free_segs[idx - 1u].len == off);
  int mergeR = (idx < s->free_count && off + len == s->free_segs[idx].off);
  uint64_t newLen = len;
  if (mergeL && mergeR) {
    s->free_segs[idx - 1u].len += len + s->free_segs[idx].len;
    newLen = s->free_segs[idx - 1u].len;
    if (idx + 1u < s->free_count) {
      memmove(&s->free_segs[idx], &s->free_segs[idx + 1u],
              (size_t)(s->free_count - idx - 1u) * sizeof(XnRtHeapFreeSeg));
    }
    s->free_count--;
  } else if (mergeL) {
    s->free_segs[idx - 1u].len += len;
    newLen = s->free_segs[idx - 1u].len;
  } else if (mergeR) {
    s->free_segs[idx].off = off;
    s->free_segs[idx].len += len;
    newLen = s->free_segs[idx].len;
  } else {
    if (s->free_count == s->free_cap) {
      uint32_t nc = s->free_cap ? (s->free_cap * 2u) : 16u;
      XnRtHeapFreeSeg *ns = (XnRtHeapFreeSeg *)realloc(s->free_segs, (size_t)nc * sizeof(XnRtHeapFreeSeg));
      if (!ns) return;
      s->free_segs = ns;
      s->free_cap = nc;
    }
    if (idx < s->free_count) {
      memmove(&s->free_segs[idx + 1u], &s->free_segs[idx],
              (size_t)(s->free_count - idx) * sizeof(XnRtHeapFreeSeg));
    }
    s->free_segs[idx] = (XnRtHeapFreeSeg){ .off = off, .len = len };
    s->free_count++;
  }
  if (newLen > s->max_free_len) s->max_free_len = newLen;
}

static inline int xnRtHeapSlabTryAlloc(XnRtHeapSlab *s, uint64_t reqSize, uint64_t reqAlign, uint64_t *outOff) {
  if (!s || reqSize == 0ull || reqAlign == 0ull || (reqAlign & (reqAlign - 1ull)) != 0ull) return 0;
  if (s->kind == EXEC_RT_HEAP_STAGING) {
    uint64_t aligned = execRtAlignUpPow2(s->bump_off, reqAlign);
    if (aligned == UINT64_MAX || reqSize > s->size || aligned > s->size - reqSize) return 0;
    s->bump_off = aligned + reqSize;
    s->used_bytes += reqSize;
    s->live_count++;
    *outOff = aligned;
    return 1;
  }
  if (s->max_free_len < reqSize) return 0;
  uint32_t bestIdx = UINT32_MAX;
  uint64_t bestLen = UINT64_MAX;
  uint64_t bestOff = 0ull;
  for (uint32_t i = 0u; i < s->free_count; ++i) {
    XnRtHeapFreeSeg seg = s->free_segs[i];
    if (seg.len < reqSize) continue;
    uint64_t aligned = execRtAlignUpPow2(seg.off, reqAlign);
    if (aligned == UINT64_MAX || aligned < seg.off) continue;
    uint64_t segEnd = seg.off + seg.len;
    if (aligned > segEnd || reqSize > segEnd - aligned) continue;
    if (seg.len < bestLen) {
      bestIdx = i;
      bestLen = seg.len;
      bestOff = aligned;
      if (seg.len == reqSize && aligned == seg.off) break;
    }
  }
  if (bestIdx == UINT32_MAX) return 0;
  XnRtHeapFreeSeg seg = s->free_segs[bestIdx];
  uint64_t prefix = bestOff - seg.off;
  uint64_t suffixStart = bestOff + reqSize;
  uint64_t suffix = (seg.off + seg.len) - suffixStart;
  if (prefix > 0ull && suffix > 0ull && s->free_count == s->free_cap) {
    uint32_t nc = s->free_cap ? (s->free_cap * 2u) : 16u;
    XnRtHeapFreeSeg *ns = (XnRtHeapFreeSeg *)realloc(s->free_segs, (size_t)nc * sizeof(XnRtHeapFreeSeg));
    if (!ns) return 0;
    s->free_segs = ns;
    s->free_cap = nc;
  }
  if (prefix == 0ull && suffix == 0ull) {
    if (bestIdx + 1u < s->free_count) {
      memmove(&s->free_segs[bestIdx], &s->free_segs[bestIdx + 1u],
              (size_t)(s->free_count - bestIdx - 1u) * sizeof(XnRtHeapFreeSeg));
    }
    s->free_count--;
  } else if (prefix > 0ull && suffix == 0ull) {
    s->free_segs[bestIdx].len = prefix;
  } else if (prefix == 0ull && suffix > 0ull) {
    s->free_segs[bestIdx].off = suffixStart;
    s->free_segs[bestIdx].len = suffix;
  } else {
    s->free_segs[bestIdx].len = prefix;
    if (bestIdx + 1u < s->free_count) {
      memmove(&s->free_segs[bestIdx + 2u], &s->free_segs[bestIdx + 1u],
              (size_t)(s->free_count - bestIdx - 1u) * sizeof(XnRtHeapFreeSeg));
    }
    s->free_segs[bestIdx + 1u] = (XnRtHeapFreeSeg){ .off = suffixStart, .len = suffix };
    s->free_count++;
  }
  if (bestLen == s->max_free_len) xnRtHeapSlabRecomputeMaxFree(s);
  s->used_bytes += reqSize;
  s->live_count++;
  *outOff = bestOff;
  return 1;
}

static inline void xnRtHeapPoolFlushPendingHeaps(XnRtHeapPool *p, const XnRtHeapBackend *be, void *beCtx) {
  if (!p || !be || !be->retire_heap || p->pending_heap_count == 0u) return;
  for (uint32_t i = 0u; i < p->pending_heap_count; ++i) {
    be->retire_heap(beCtx, p->pending_heaps[i].heap, p->pending_heaps[i].alloc_bytes);
  }
  p->pending_heap_count = 0u;
}

static inline void xnRtHeapPoolReleaseSlabIfEmpty(XnRtHeapPool *p, uint32_t slabIdx,
                                                  const XnRtHeapBackend *be, void *beCtx) {
  if (!p || slabIdx >= p->slab_count) return;
  XnRtHeapSlab *s = &p->slabs[slabIdx];
  if (s->live_count != 0u) return;
  void *heap = s->heap;
  uint64_t allocBytes = s->alloc_bytes;
  if (s->kind == EXEC_RT_HEAP_STAGING) {
    if (p->staging_active_id == s->id) p->staging_active_id = 0u;
    if (p->stg_slabs > 0u) p->stg_slabs--;
    p->stg_bytes = (p->stg_bytes >= allocBytes) ? (p->stg_bytes - allocBytes) : 0ull;
  } else {
    if (p->cmp_slabs > 0u) p->cmp_slabs--;
    p->cmp_bytes = (p->cmp_bytes >= allocBytes) ? (p->cmp_bytes - allocBytes) : 0ull;
  }
  p->total_heap_bytes = (p->total_heap_bytes >= allocBytes) ? (p->total_heap_bytes - allocBytes) : 0ull;
  p->stat_freed_slabs++;
  free(s->free_segs);
  if (slabIdx + 1u < p->slab_count) {
    p->slabs[slabIdx] = p->slabs[p->slab_count - 1u];
  }
  p->slab_count--;
  if (be && be->retire_heap) {
    be->retire_heap(beCtx, heap, allocBytes);
  } else if (heap) {
    if (p->pending_heap_count == p->pending_heap_cap) {
      uint32_t nc = p->pending_heap_cap ? (p->pending_heap_cap * 2u) : 8u;
      XnRtHeapPendingFree *np = (XnRtHeapPendingFree *)realloc(p->pending_heaps, (size_t)nc * sizeof(XnRtHeapPendingFree));
      if (np) { p->pending_heaps = np; p->pending_heap_cap = nc; }
    }
    if (p->pending_heap_count < p->pending_heap_cap) {
      p->pending_heaps[p->pending_heap_count++] = (XnRtHeapPendingFree){ .heap = heap, .alloc_bytes = allocBytes };
    }
  }
}

// Allocate a sub-range from `kind` (EXEC_RT_HEAP_STAGING or EXEC_RT_HEAP_COMPACTED).
// Returns 1 on success (populating *outLease and *outHeap), 0 on failure (caller falls back to standalone).
static inline int xnRtHeapPoolAlloc(XnRtHeapPool *p, uint32_t kind, uint64_t reqSize, uint64_t reqAlign,
                                    const XnRtHeapBackend *be, void *beCtx,
                                    XnRtHeapLease *outLease, void **outHeap) {
  if (outLease) memset(outLease, 0, sizeof *outLease);
  if (outHeap) *outHeap = NULL;
  if (!p || !be || !be->create_heap || (kind != EXEC_RT_HEAP_STAGING && kind != EXEC_RT_HEAP_COMPACTED)) return 0;
  if (reqSize == 0ull || reqSize > EXEC_RT_HEAP_MAX_ALLOC || reqAlign == 0ull || (reqAlign & (reqAlign - 1ull)) != 0ull) {
    return 0;
  }
  if (reqAlign < EXEC_RT_HEAP_MIN_ALIGN) reqAlign = EXEC_RT_HEAP_MIN_ALIGN;
  reqSize = execRtAlignUpPow2(reqSize, EXEC_RT_HEAP_MIN_ALIGN);
  if (reqSize > EXEC_RT_HEAP_SLAB_BYTES) return 0;

  uint64_t off = 0ull;
  if (kind == EXEC_RT_HEAP_STAGING) {
    // Only the one active staging slab gets new allocations, so older ones drain to live_count==0 and are freed.
    uint32_t idx = xnRtHeapPoolFindSlab(p, p->staging_active_id);
    if (idx != UINT32_MAX && xnRtHeapSlabTryAlloc(&p->slabs[idx], reqSize, reqAlign, &off)) {
      p->stg_live_allocs++;
      if (outLease) *outLease = (XnRtHeapLease){ .slab_id = p->slabs[idx].id, .kind = (uint8_t)kind, .offset = off, .size = reqSize };
      if (outHeap) *outHeap = p->slabs[idx].heap;
      return 1;
    }
  } else {
    for (uint32_t i = 0u; i < p->slab_count; ++i) {
      if (p->slabs[i].kind != EXEC_RT_HEAP_COMPACTED) continue;
      if (xnRtHeapSlabTryAlloc(&p->slabs[i], reqSize, reqAlign, &off)) {
        p->cmp_live_allocs++;
        if (outLease) *outLease = (XnRtHeapLease){ .slab_id = p->slabs[i].id, .kind = (uint8_t)kind, .offset = off, .size = reqSize };
        if (outHeap) *outHeap = p->slabs[i].heap;
        return 1;
      }
    }
  }

  // Create a fresh 4 MiB MTLHeapTypePlacement slab (registered once to XN_LEDGER_RAY_TRACING inside create_heap).
  if (p->slab_count == p->slab_cap) {
    uint32_t nc = p->slab_cap ? (p->slab_cap * 2u) : 16u;
    XnRtHeapSlab *ns = (XnRtHeapSlab *)realloc(p->slabs, (size_t)nc * sizeof(XnRtHeapSlab));
    if (!ns) return 0;
    p->slabs = ns;
    p->slab_cap = nc;
  }
  uint64_t allocBytes = 0ull;
  void *heap = be->create_heap(beCtx, kind, EXEC_RT_HEAP_SLAB_BYTES, &allocBytes);
  if (!heap) return 0;
  if (allocBytes == 0ull) allocBytes = EXEC_RT_HEAP_SLAB_BYTES;

  XnRtHeapSlab s;
  memset(&s, 0, sizeof s);
  s.id = p->next_slab_id++;
  if (p->next_slab_id == 0u) p->next_slab_id = 1u;
  s.kind = (uint8_t)kind;
  s.heap = heap;
  s.size = EXEC_RT_HEAP_SLAB_BYTES;
  s.alloc_bytes = allocBytes;
  if (kind == EXEC_RT_HEAP_COMPACTED) {
    s.free_segs = (XnRtHeapFreeSeg *)malloc(16u * sizeof(XnRtHeapFreeSeg));
    if (!s.free_segs) {
      if (be->retire_heap) be->retire_heap(beCtx, heap, allocBytes);
      return 0;
    }
    s.free_cap = 16u;
    s.free_count = 1u;
    s.free_segs[0] = (XnRtHeapFreeSeg){ .off = 0ull, .len = EXEC_RT_HEAP_SLAB_BYTES };
    s.max_free_len = EXEC_RT_HEAP_SLAB_BYTES;
  }
  uint32_t newIdx = p->slab_count++;
  p->slabs[newIdx] = s;
  p->total_heap_bytes += allocBytes;
  p->stat_created_slabs++;
  if (kind == EXEC_RT_HEAP_STAGING) {
    p->stg_slabs++;
    p->stg_bytes += allocBytes;
    p->staging_active_id = s.id;
  } else {
    p->cmp_slabs++;
    p->cmp_bytes += allocBytes;
  }

  if (!xnRtHeapSlabTryAlloc(&p->slabs[newIdx], reqSize, reqAlign, &off)) {
    xnRtHeapPoolReleaseSlabIfEmpty(p, newIdx, be, beCtx);
    return 0;
  }
  if (kind == EXEC_RT_HEAP_STAGING) p->stg_live_allocs++;
  else p->cmp_live_allocs++;
  if (outLease) *outLease = (XnRtHeapLease){ .slab_id = p->slabs[newIdx].id, .kind = (uint8_t)kind, .offset = off, .size = reqSize };
  if (outHeap) *outHeap = p->slabs[newIdx].heap;
  return 1;
}

// Immediately undo a freshly reserved lease that was never submitted to the GPU (e.g. Metal sub-alloc returned nil).
static inline void xnRtHeapPoolAbortUnused(XnRtHeapPool *p, XnRtHeapLease lease,
                                           const XnRtHeapBackend *be, void *beCtx) {
  if (!p || lease.slab_id == 0u) return;
  uint32_t idx = xnRtHeapPoolFindSlab(p, lease.slab_id);
  if (idx == UINT32_MAX) return;
  XnRtHeapSlab *s = &p->slabs[idx];
  if (s->live_count > 0u) s->live_count--;
  s->used_bytes = (s->used_bytes >= lease.size) ? (s->used_bytes - lease.size) : 0ull;
  if (s->kind == EXEC_RT_HEAP_STAGING) {
    if (p->stg_live_allocs > 0u) p->stg_live_allocs--;
    if (s->bump_off == lease.offset + lease.size) s->bump_off = lease.offset;
  } else {
    if (p->cmp_live_allocs > 0u) p->cmp_live_allocs--;
    xnRtHeapSlabFreeInsert(s, lease.offset, lease.size);
  }
  if (s->live_count == 0u) xnRtHeapPoolReleaseSlabIfEmpty(p, idx, be, beCtx);
}

// Enqueue a retired heap-backed resource onto the GPU-completion retire queue.
// Keeps `obj` retained and `slab->live_count` elevated until `endedTicket >= retireTicket`.
static inline void xnRtHeapPoolRetire(XnRtHeapPool *p, void *obj, XnRtHeapLease lease, uint64_t retireTicket) {
  if (!p || lease.slab_id == 0u) return;
  if (p->retire_count == p->retire_cap) {
    uint32_t nc = p->retire_cap ? (p->retire_cap * 2u) : 128u;
    XnRtHeapRetireEnt *nq = (XnRtHeapRetireEnt *)realloc(p->retire_q, (size_t)nc * sizeof(XnRtHeapRetireEnt));
    if (!nq) return;
    p->retire_q = nq;
    p->retire_cap = nc;
  }
  p->retire_q[p->retire_count++] = (XnRtHeapRetireEnt){
    .obj = obj,
    .lease = lease,
    .retire_ticket = retireTicket,
  };
  p->pending_free_bytes += lease.size;
}

// Stamp any retire_q entries recorded without a ticket clock (e.g. t_inv_rt) with the next observed curTicket.
static inline void xnRtHeapPoolStampTickets(XnRtHeapPool *p, uint64_t curTicket) {
  if (!p || curTicket == 0ull || p->retire_count == 0u) return;
  for (uint32_t i = 0u; i < p->retire_count; ++i) {
    if (p->retire_q[i].retire_ticket == UINT64_MAX) {
      p->retire_q[i].retire_ticket = curTicket;
    }
  }
}

// Drain GPU-completed sub-allocations: release `obj`, return free ranges (compactedPool), decrement `live_count`, and retire any heap
// whose `live_count` dropped to 0.
static inline uint32_t xnRtHeapPoolDrain(XnRtHeapPool *p, uint64_t endedTicket,
                                         const XnRtHeapBackend *be, void *beCtx) {
  if (!p) return 0u;
  xnRtHeapPoolFlushPendingHeaps(p, be, beCtx);
  if (endedTicket == 0ull || p->retire_count == 0u) return 0u;
  uint32_t keep = 0u;
  uint32_t drained = 0u;
  for (uint32_t i = 0u; i < p->retire_count; ++i) {
    XnRtHeapRetireEnt ent = p->retire_q[i];
    if (ent.retire_ticket > endedTicket) {
      p->retire_q[keep++] = ent;
      continue;
    }
    if (ent.obj && be && be->release_obj) be->release_obj(beCtx, ent.obj);
    p->pending_free_bytes = (p->pending_free_bytes >= ent.lease.size)
                                ? (p->pending_free_bytes - ent.lease.size)
                                : 0ull;
    uint32_t idx = xnRtHeapPoolFindSlab(p, ent.lease.slab_id);
    if (idx != UINT32_MAX) {
      XnRtHeapSlab *s = &p->slabs[idx];
      if (s->live_count > 0u) s->live_count--;
      s->used_bytes = (s->used_bytes >= ent.lease.size) ? (s->used_bytes - ent.lease.size) : 0ull;
      if (s->kind == EXEC_RT_HEAP_STAGING) {
        if (p->stg_live_allocs > 0u) p->stg_live_allocs--;
      } else {
        if (p->cmp_live_allocs > 0u) p->cmp_live_allocs--;
        xnRtHeapSlabFreeInsert(s, ent.lease.offset, ent.lease.size);
      }
      if (s->live_count == 0u) {
        xnRtHeapPoolReleaseSlabIfEmpty(p, idx, be, beCtx);
      }
    }
    drained++;
  }
  p->retire_count = keep;
  return drained;
}

static inline void xnRtHeapPoolDestroy(XnRtHeapPool *p, const XnRtHeapBackend *be, void *beCtx) {
  if (!p) return;
  for (uint32_t i = 0u; i < p->retire_count; ++i) {
    if (p->retire_q[i].obj && be && be->release_obj) be->release_obj(beCtx, p->retire_q[i].obj);
  }
  free(p->retire_q);
  for (uint32_t i = 0u; i < p->slab_count; ++i) {
    if (p->slabs[i].heap && be) {
      if (be->retire_heap) be->retire_heap(beCtx, p->slabs[i].heap, p->slabs[i].alloc_bytes);
      else if (be->release_obj) be->release_obj(beCtx, p->slabs[i].heap);
    }
    free(p->slabs[i].free_segs);
  }
  free(p->slabs);
  for (uint32_t i = 0u; i < p->pending_heap_count; ++i) {
    if (p->pending_heaps[i].heap && be) {
      if (be->retire_heap) be->retire_heap(beCtx, p->pending_heaps[i].heap, p->pending_heaps[i].alloc_bytes);
      else if (be->release_obj) be->release_obj(beCtx, p->pending_heaps[i].heap);
    }
  }
  free(p->pending_heaps);
  memset(p, 0, sizeof *p);
}

// If a burst grows a persistent RT buffer/AS (e.g. TLAS AS or instMeta) well above its floor and the next 120 uses in a row stay below
// 25% of its capacity, shrink it behind the GPU fence to max(2 * window_peak, floorBytes).
#define EXEC_RT_TRIM_WINDOW_FRAMES 120u
#define EXEC_RT_TRIM_TLAS_FLOOR    (8ull << 20) // 8 MiB floor so normal TLAS builds never reallocate
#define EXEC_RT_TRIM_META_FLOOR    (2ull << 20) // 2 MiB floor for TLAS instMeta

typedef struct {
  uint32_t low_frames;
  uint64_t window_peak;
} XnRtTrimTracker;

static inline uint64_t execRtTrimStep(XnRtTrimTracker *t, uint64_t needBytes, uint64_t curCap,
                                      uint64_t floorBytes, uint32_t windowFrames) {
  if (!t || curCap <= floorBytes || windowFrames == 0u) {
    if (t) { t->low_frames = 0u; t->window_peak = 0ull; }
    return 0ull;
  }
  if (needBytes >= (curCap >> 2)) {
    t->low_frames = 0u;
    t->window_peak = 0ull;
    return 0ull;
  }
  if (needBytes > t->window_peak) t->window_peak = needBytes;
  t->low_frames++;
  if (t->low_frames < windowFrames) return 0ull;
  uint64_t target = (t->window_peak <= UINT64_MAX / 2ull) ? (t->window_peak * 2ull) : curCap;
  if (target < floorBytes) target = floorBytes;
  target = execRtAlignUpPow2(target, 256ull);
  t->low_frames = 0u;
  t->window_peak = 0ull;
  if (target >= curCap || (curCap - target) < (curCap >> 2)) return 0ull;
  return target;
}

// XNATIVE_RT_FAST_TRACE (default 1), MTLAccelerationStructureUsagePreferFastIntersection, never with PREFER_FAST_BUILD:
// 0 = never set.
// 1 = BLAS: is_static, explicit EXEC_RT_BUILD_PREFER_FAST_TRACE, and those never updated; TLAS: explicit EXEC_RT_BUILD_PREFER_FAST_TRACE.
// 2 = mode 1 and all TLASes.
// The bit values mirror MTLAccelerationStructureUsage (checked by _Static_assert under __OBJC__).
enum {
  EXEC_RT_USAGE_NONE                     = 0u,
  EXEC_RT_USAGE_REFIT                    = 1u << 0,
  EXEC_RT_USAGE_PREFER_FAST_BUILD        = 1u << 1,
  EXEC_RT_USAGE_PREFER_FAST_INTERSECTION = 1u << 4,
};

static inline int execRtFastTraceParse(const char *v) {
  if (!v || !*v) return 1;
  char *end = NULL;
  long parsed = strtol(v, &end, 10);
  if (end == v) return 1;
  if (parsed <= 0) return 0;
  if (parsed >= 2) return 2;
  return (int)parsed;
}

static inline int execRtFastTraceMode(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (v >= 0) return v;
  v = execRtFastTraceParse(getenv("XNATIVE_RT_FAST_TRACE"));
  int expected = -1;
  if (__atomic_compare_exchange_n(&cached, &expected, v, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
    if (v != 1) {
      fprintf(stderr, "[HW_RT] XNATIVE_RT_FAST_TRACE=%d (%s)\n", v,
              v == 0 ? "off/legacy" : "blas+tlas");
    }
    return v;
  }
  return expected;
}

static inline uint32_t execRtBlasUsageBits(uint32_t f, int is_static, int fast_trace_mode) {
  if (is_static) {
    return fast_trace_mode >= 1 ? EXEC_RT_USAGE_PREFER_FAST_INTERSECTION : EXEC_RT_USAGE_NONE;
  }
  uint32_t u = EXEC_RT_USAGE_NONE;
  if (f & EXEC_RT_BUILD_ALLOW_UPDATE)      u |= EXEC_RT_USAGE_REFIT;
  if (f & EXEC_RT_BUILD_PREFER_FAST_BUILD) u |= EXEC_RT_USAGE_PREFER_FAST_BUILD;
  if (fast_trace_mode >= 1 && !(f & EXEC_RT_BUILD_PREFER_FAST_BUILD)) {
    if ((f & EXEC_RT_BUILD_PREFER_FAST_TRACE) ||
        !(f & (EXEC_RT_BUILD_ALLOW_UPDATE | EXEC_RT_BUILD_PERFORM_UPDATE))) {
      u |= EXEC_RT_USAGE_PREFER_FAST_INTERSECTION;
    }
  }
  return u;
}

// RT_QUICK: what an object is really built with. told: what its size was asked with when the title wanted to know (execRtPrebuild). An object that is
// never updated and would get PreferFastIntersection takes PreferFastBuild (3: no wish) instead. When the two differ the sizes may, too, and what the
// title set aside is the size for `told`.
static inline uint32_t execRtQuickUsage(uint32_t told, uint32_t f, uint32_t quick, int rehydrate) {
  if (!quick || told != EXEC_RT_USAGE_PREFER_FAST_INTERSECTION || (f & (EXEC_RT_BUILD_ALLOW_UPDATE | EXEC_RT_BUILD_PERFORM_UPDATE))) return told;
  if (quick == 1u && !rehydrate) return told;
  return quick == 3u ? EXEC_RT_USAGE_NONE : EXEC_RT_USAGE_PREFER_FAST_BUILD;
}

// Metal 4 permits PreferFastIntersection | Refit on a TLAS (MTLAccelerationStructure.h), whereas PreferFastBuild opposes
// PreferFastIntersection.
static inline uint32_t execRtTlasUsageBits(uint32_t flags, uint32_t count, int wide, int fast_trace_mode) {
  uint32_t u = EXEC_RT_USAGE_NONE;
  if (execRtTlasRefitUsageW(flags, count, wide)) u |= EXEC_RT_USAGE_REFIT;
  if (flags & EXEC_RT_BUILD_PREFER_FAST_BUILD)   u |= EXEC_RT_USAGE_PREFER_FAST_BUILD;
  if (!(u & EXEC_RT_USAGE_PREFER_FAST_BUILD)) {
    if (fast_trace_mode >= 2 ||
        (fast_trace_mode >= 1 && (flags & EXEC_RT_BUILD_PREFER_FAST_TRACE))) {
      u |= EXEC_RT_USAGE_PREFER_FAST_INTERSECTION;
    }
  }
  return u;
}

#ifdef __OBJC__
#import <Metal/Metal.h>
#include "exec_rt_instances.h"
#include "xn_match.h"

_Static_assert(EXEC_RT_USAGE_NONE == MTLAccelerationStructureUsageNone, "usage none ABI");
_Static_assert(EXEC_RT_USAGE_REFIT == MTLAccelerationStructureUsageRefit, "usage refit ABI");
_Static_assert(EXEC_RT_USAGE_PREFER_FAST_BUILD == MTLAccelerationStructureUsagePreferFastBuild, "usage fast build ABI");
_Static_assert(EXEC_RT_USAGE_PREFER_FAST_INTERSECTION == MTLAccelerationStructureUsagePreferFastIntersection, "usage fast intersection ABI");

static inline MTLAccelerationStructureUsage execRtBlasUsage(uint32_t f, int is_static) {
  return (MTLAccelerationStructureUsage)execRtBlasUsageBits(f, is_static, execRtFastTraceMode());
}

static inline MTLAccelerationStructureUsage execRtTlasUsage(uint32_t flags, uint32_t count) {
  return (MTLAccelerationStructureUsage)execRtTlasUsageBits(flags, count, execRtTlasRefitWide(), execRtFastTraceMode());
}

// One packed float3 per corner. Metal copies this data into the BLAS so
// the hit shader never dereferences the retired decode scratch allocation.
static inline void execRtAttachVertices(MTL4AccelerationStructureTriangleGeometryDescriptor *g) {
  g.primitiveDataBuffer = g.vertexBuffer;
  g.primitiveDataStride = g.primitiveDataElementSize = 36;
}

static inline void execRtPrebuild(id<MTLDevice> device, const XnRtShape *shape, uint64_t sizes[3]) {
  @autoreleasepool {
    // Match the actual indirect TLAS and the expanded, opacity-binned float3 BLAS.
    MTLAccelerationStructureSizes sz;
    if (shape->type == EXEC_RT_TYPE_TLAS) {
      MTL4InstanceAccelerationStructureDescriptor *d = [MTL4InstanceAccelerationStructureDescriptor new];
      d.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
      d.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor;
      d.instanceDescriptorStride = EXEC_RT_INSTANCE_BYTES;
      d.instanceCount = MAX(1u, shape->count[0]);
      d.usage = execRtTlasUsage(shape->flags, shape->count[0]);
      sz = [device accelerationStructureSizesWithDescriptor:d];
    } else {
      MTL4PrimitiveAccelerationStructureDescriptor *d = [MTL4PrimitiveAccelerationStructureDescriptor new];
      NSMutableArray *geoms = [NSMutableArray arrayWithCapacity:2];
      for (int i = 1; i >= 0; --i) {
        if (!shape->count[i]) continue;
        MTL4AccelerationStructureTriangleGeometryDescriptor *g = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
        g.triangleCount = shape->count[i];
        g.vertexFormat = MTLAttributeFormatFloat3;
        g.vertexStride = 12;
        if (shape->include_vertices) execRtAttachVertices(g);
        g.opaque = i != 0;
        g.allowDuplicateIntersectionFunctionInvocation = NO;   // Metal's default is YES
        [geoms addObject:g];
      }
      if (!geoms.count) {
        sizes[0] = sizes[1] = sizes[2] = 256;
        return;
      }
      d.geometryDescriptors = geoms;
      d.usage = execRtBlasUsage(shape->flags, 0);
      sz = [device accelerationStructureSizesWithDescriptor:d];
    }
    sizes[0] = sz.accelerationStructureSize;
    sizes[1] = sizes[0] ? MAX(256ull, sz.buildScratchBufferSize) : 0;
    sizes[2] = sz.refitScratchBufferSize;
  }
}
#endif
#endif
