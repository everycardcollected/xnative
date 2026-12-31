// exec_rt.m: Metal 4 Hardware Raytracing (MTL4PrimitiveAccelerationStructureDescriptor /
// MTL4InstanceAccelerationStructureDescriptor) registry, residency, GPU BVH4 triangle extraction,
// and ticket-synchronized zero-stall lazy static .rpf BLAS caching.
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_rt.h"
#include "xn_alarm.h"
#include "xn_prof.h"
#include <time.h>
#include "exec_rt_bvh.h"
#include "exec_rt_direct.h"
#include "exec_rt_direct.inc"
#include "exec_rt_instances.h"
#include "exec_rt_instances.inc"
#include "exec_rt_prebuild.h"
#include "exec_rt_freed.h"
#include "exec_rt_over.h"
#include "exec_rt_health.h"
#include <mach/mach.h>
#include <sys/sysctl.h>
#include "xn_hunt.h"
#include "xn_match.h"
#include "xn_looks.h"
uint32_t g_xn_rt_places = 1u;   // 1: the big ray scenes are updated in place, every object keeps its place (exec_rt_places.h). XNATIVE_RT_PLACES=0 or RT_PLACES 0 in a control script turns it off
uint64_t g_xn_rt_places_did[2];  // builds with places: updates, full ones
uint64_t g_xn_rt_counted[4];   // ray objects updated, their triangles, objects built in full, their triangles (exec thread writes, the control script's labels read)
const uint32_t *_Atomic g_xn_rt_off_words;   // RT_OFF: the GPU's counts, [0] places lent, [1] without a place; NULL without it (the labels read)
static uint64_t g_rt_off_did[2]; uint64_t g_xn_rt_off_slim;   // objects built anew without their empty triangles, once they were steady
uint32_t g_xn_rt_off;               // RT_OFF skips empty triangles once the mesh settles and reserves slots for triangles that return.
                                    // If the reserve runs out, some triangles stay missing until the next build, which includes them all.
typedef struct { uint64_t map; uint32_t first, bin; uint64_t marks, pad; } RtOffJob;   // exec_rt_direct.inc
typedef struct { uint32_t empty, again, room, cap; uint64_t lists, slot, sums; uint32_t places, whole; } RtOffBin;
uint32_t g_xn_rt_off_min = 2000u; static uint64_t g_rt_off_plain;   // RT_OFF_MIN: from how many triangles on an object is looked at
static struct { uint64_t n, tris, out; } g_rt_off_size[6];   // built without: objects, triangles, left out; by size: under 4,096, 8,192, 16,384, 32,768, 65,536, more
static uint32_t g_xn_rt_off_heal = 1u;   // XNATIVE_RT_OFF_HEAL, rtOffHeal
__attribute__((constructor)) static void rt_off_heal_env(void) { const char *v = getenv("XNATIVE_RT_OFF_HEAL"); if (v && *v == '0') g_xn_rt_off_heal = 0u; }
enum { RT_OFF_CAP = 2048 };   // rt_off_lend's lanes for a bin
_Static_assert(sizeof(RtOffJob) == 32 && sizeof(RtOffBin) == 48, "RT_OFF ABI");
static uint64_t rtOffMarks(uint32_t tris) { return (tris + 3ull) & ~3ull; }   // behind the corners, one byte for each triangle: from the last build: 0 = in the tree, 1 = a point there, so its place may be lent, 2 = left out
static uint32_t rtOffRoom(uint32_t tris, BOOL update) { return !update ? 0u : __atomic_load_n(&g_xn_rt_off, __ATOMIC_RELAXED) == 2u ? 8u : MIN(MAX(tris / 16u, 1024u), 2048u); }
static uint64_t g_rt_whole_did;   // copies kept whole (exec thread)
uint32_t g_xn_rt_health;            // RT_HEALTH / XNATIVE_RT_HEALTH: 1 = count ray objects that are built while their points lie on one spot and are updated in place afterwards (exec_rt_health.h). A count only: one small job reads the corners beside the build, nothing is built differently. [RT_HEALTH] every 300 frames and at the end
uint32_t g_xn_rt_evict_less = 2u;   // Mode 1 uses execRtPlanEvictionLess and mode 2 also applies execRtKeepLimit.
uint32_t g_xn_rt_full_pct = EXEC_RT_KEEP_FULL_PCT;   // control scripts (RT_FULL_PCT)
uint32_t g_xn_rt_limit_mb;          // control scripts (RT_LIMIT_MB): the limit for ray geometry; 0 = twice XNATIVE_HW_RT_BUDGET_MB
#include "exec_rt_batch.h"
#include "exec_rt_copy_batch.h"
#include "exec_rt_scene_log.h"
#include "exec_rt_places.h"
#include "xn_rt_scene_slots.h"
#include "xn_prod_defaults.h"
#include "mem.h"
#include "xn_prof.h"

#if !__has_feature(objc_arc)
#error "exec_rt.m must be built with ARC"
#endif

static const uint64_t kRtVaMask           = 0xffffffff00ull; // 40-bit guest VA, 256B aligned (matches g_rt_lookup)
static const uint64_t kRtTombstoneVa      = 1ull;            // Open-addressed hash tombstone (never breaks probe chains)
static const NSUInteger kRtMaxCachedBlas  = 12288u;          // LRU count cap (75% of 16384 hash slots; avg probe ~8.5 << 128)
static const uint64_t kRtStaticScratchCap = 32ull << 20;     // 32 MiB/frame transient vertex scratch cap for static batches
static const uint64_t kRtDynBatchScratchCap = 64ull << 20;   // 64 MiB transient vertex scratch cap per dynamic BLAS batch
enum {
  kRtMissCap          = 4096u, // Must match RtMissBuf.items[] in exec_kernels.inc
  kRtMissRings        = 4u,    // 4-deep ticket-synchronized GPU->CPU ring
  kRtStaticBatchLimit = 128u,  // Max lazy static .rpf BLASes built per TLAS frame
  kRtMaxTransientRetry = 3u,   // transient err=4 retries before permanent bad sentinel
  kRtCompactSlots     = 1024u, // Async ticket-gated static BLAS compaction size query ring
  kRtCompactBatchMax  = 128u,  // Max static BLAS compactions per frame (matches kRtStaticBatchLimit)
  kRtDeferredRetireMaxTkt = 32u, // Max tickets to hold compacted oldAs before selective TLAS invalidation fallback
  kRtRetireRingCap    = 256u   // Ticket-coalesced ring tracking in-flight retired RT Metal allocations
};

// why a PERFORM_UPDATE BLAS was rebuilt instead of refit (a rebuild is still correct, only slower).
typedef enum { kRtUpdNoSrc, kRtUpdSrcNotUpdatable, kRtUpdShape, kRtUpdRealloc, kRtUpdDirect } RtUpdWhy;
// why a BLAS VA left the registry. Its instances then classify as RT_INST_MISSING.
typedef enum { kRtDropNone, kRtDropNoGeom, kRtDropTooMany, kRtDropAlloc, kRtDropPlan, kRtDropEvict,
               kRtDropFreed, kRtDropCopySrc, kRtDropDeserialize } RtDropWhy;
static const char *const kRtDropName[] = {"never-registered", "no-geometry", "too-many-tris", "alloc-failed",
                                          "plan-rejected", "evicted", "guest-freed", "copy-src-missing", "deserialize"};

typedef struct {
  uint64_t guest_va;
  uint64_t build_ticket;
  uint64_t build_gen;
  uint64_t old_size;
  uint64_t inval_gen;
  uint32_t hash_slot;
  uint8_t  in_use;
} RtCompactSlot;

// Mirror of structs in exec_kernels.inc for rt_convert_instances & rt_extract_blas.
_Static_assert(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) == 72,
               "MTLIndirectAccelerationStructureInstanceDescriptor must be 72 bytes");

typedef struct {
  uint64_t hdr_sig;
  uint32_t err_code;
  uint32_t last_use;
} RtBlasSlotAux;
_Static_assert(sizeof(RtBlasSlotAux) == 16, "RtBlasSlotAux must be 16 bytes");

typedef struct {
  uint64_t blas_va;
  uint32_t hdr0;
  uint32_t num_prims;
  uint32_t end_off;
  uint32_t root_ptr;
  uint32_t leaf_off;
  uint32_t reason;
} RtMissDesc;
_Static_assert(sizeof(RtMissDesc) == 32, "RtMissDesc must be 32 bytes");

typedef struct {
  uint32_t count;
  uint32_t total_active;
  uint32_t resolved;
  uint32_t miss_not_in_ht;
  uint32_t miss_unindexed;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
  RtMissDesc items[4096];
} RtMissBuf;
_Static_assert(offsetof(RtMissBuf, items) == 32, "RtMissBuf.items offset must be 32");
// only mode reuses the ring slot as rt_registry_instances statistics (words 1..4 keep their names).
_Static_assert(RT_ST_TOTAL * 4 == offsetof(RtMissBuf, total_active) && RT_ST_RESOLVED * 4 == offsetof(RtMissBuf, resolved) &&
               RT_ST_MISSING * 4 == offsetof(RtMissBuf, miss_not_in_ht) &&
               RT_ST_UNINDEXED * 4 == offsetof(RtMissBuf, miss_unindexed), "RtMissBuf / RT_ST_* header");
_Static_assert(RT_ST_SAMPLES + RT_ST_MAX_SAMPLES * RT_ST_SAMPLE_WORDS == RT_ST_WORDS &&
               RT_ST_WORDS * 4 <= sizeof(RtMissBuf) && RT_ST_NSAMPLES < RT_ST_SAMPLES, "RT_ST_* layout");
// per TLAS build, clear only the words a writer accumulates into.
// Every writer and reader of a ring slot (audited):
//  * rt_convert_instances (exec_kernels.inc, beside mode): atomic adds on words 0..4 (count, total_active,
//    resolved, miss_not_in_ht, miss_unindexed); item mslot = atomic_fetch_add(count) is written in full (all 32
//    bytes: blas_va + 6 words, no padding) only when mslot < 4096. Nothing reads an item or relies on a zero item.
//  * rt_registry_instances (exec_rt_instances.inc, only mode, the slot is its `stats`): atomic adds on words
//    RT_ST_TOTAL..RT_ST_NSAMPLES (1..12; words 8..12 overlap items[0], unused in only mode); sample n =
//    atomic_fetch_add(word 12) writes all RT_ST_SAMPLE_WORDS words only when n < RT_ST_MAX_SAMPLES.
//  * drainAndBuildStaticBlases (CPU, after the slot's ticket completed): header words 0..4, then items[i] for
//    i < min(count, kRtMissCap) only (beside mode only).
//  * diagAccumulateLocked (CPU, only mode): words 1..11, and samples k < min(word 12, RT_ST_MAX_SAMPLES) only.
// So every word read is either an accumulator in words 0..12 or an entry below its count that the same dispatch wrote
// in full. Clearing words 0..15 (64 bytes) is exact; stale items / samples beyond the counts are never read.
enum { kRtMissHdrClearBytes = RT_ST_SAMPLES * 4u };
_Static_assert(kRtMissHdrClearBytes >= offsetof(RtMissBuf, items) && kRtMissHdrClearBytes >= (RT_ST_NSAMPLES + 1u) * 4u &&
               kRtMissHdrClearBytes <= RT_ST_SAMPLES * 4u && kRtMissHdrClearBytes % 4u == 0 &&
               kRtMissHdrClearBytes < sizeof(RtMissBuf), "RtMissBuf header clear covers every accumulator word");

typedef struct {
  uint64_t window_gpu;
  uint64_t instances_va;
  uint64_t blas_hash_gpu;
  uint64_t slot_aux_gpu;
  uint64_t out_mtl_gpu;
  uint64_t out_meta_gpu;
  uint64_t tlas_guest_va;
  uint64_t tlas_flags_gpu;
  uint64_t dummy_blas_res_id;
  uint64_t miss_buf_gpu;
  uint32_t inst_count;
  uint32_t is_ptr_array;
  uint32_t hash_mask;
  uint32_t tlas_seq;
  uint32_t cap_count;
  uint32_t pad;
  uint64_t places_gpu, empty_gpu, lost_gpu;   // from here on rt_registry_instances only
  uint32_t empty_count, pad2;
  uint64_t none_res_id;
} RtConvInstArgs;
_Static_assert(sizeof(RtConvInstArgs) == 144, "RtConvInstArgs ABI");

typedef struct {
  uint64_t blas_va;
  uint64_t hdr_sig;
  uint32_t est_tris;
  uint32_t root_ptr;
  uint32_t build_flags;
  uint8_t  is_static;
  uint8_t  is_empty;
  uint8_t  force_rebuild;
  uint8_t  pad;
} RtStaticJob;

typedef struct {
  uint64_t dst_va;
  uint64_t src_va;
  uint64_t hdr_sig;
  uint32_t max_tris;
  uint32_t opq_tris;
  uint32_t nonopq_tris;
  uint32_t hint_root;
  uint32_t build_flags;
  BOOL     is_static;
  BOOL     is_empty;
  const ExecBuildAS *build;
  const ExecRtGeom *geoms;
  uint64_t *post_gpu; // optional guest size output, cleared once encoded
} RtBuildJob;

typedef struct {
  uint64_t retire_ticket;
  uint64_t bytes;
} RtPendingRetire;

// RT_HEALTH: one tree of an object the title may update, from its full build on. The title's copy of it and a record it is updated into hold the same one.
@interface ExecRtHealth : NSObject {
@public
  uint64_t va, ticket;         // where it was built; the ticket of the look that is under way
  uint32_t f3d, flags, slot;   // slot: its words in healthBuf while a look is under way, else UINT32_MAX
  BOOL later, lost;            // the look under way is a later one, not the build's; its job was never handed over
  RthTree t;                   // what is counted about it: exec_rt_health.h
}
@end
@implementation ExecRtHealth @end

@interface ExecRtBlasRec : NSObject {
@public
  ExecRtHealth *health;    // RT_HEALTH: the tree it holds; nil: not counted
  uint64_t guest_va;
  uint64_t as_size;        // Logical capacity passed to newAccelerationStructureWithSize: (for in-place reuse checks)
  uint64_t as_alloc_bytes; // Physical Metal [as allocatedSize] billed to XN_LEDGER_RAY_TRACING
  uint64_t prim_bytes;     // Physical Metal [primPtrs allocatedSize] billed to XN_LEDGER_RAY_TRACING
  uint64_t verts_bytes;    // Physical Metal [vertsBuf allocatedSize] billed to XN_LEDGER_RAY_TRACING
  uint64_t last_gen;
  uint32_t freed_at;       // rt->tlasSeq when that note was read
  BOOL freed_listed;       // in rt->freedRecs
  uint64_t born, freed;    // exec_rt_freed.h: notes so far when it was last written; the note that freed it (0 = none, or older than born)
  uint64_t guest_span;     // guest bytes the title gave this structure at last_gen (the size we reported); 0 = not known
  uint32_t built_tlas_seq;
  uint32_t as_birth_seq;   // rt->tlasSeq when the oldest of as, primPtrs and vertsBuf (or the empty entry) was installed: execRtPartsBorn
  uint32_t lu_floor;       // monotonic lower bound on last_use when one of them is reused in place
  uint32_t evict_sort_seq; // snapshot of execRtBlasEffectiveSeq under rt->mu for stable LRU sort
  uint32_t compact_slot_p1; // 1-based index into rt->compactSlots[] (0 = none) for O(1) COPY_COMPACT sizing
  uint32_t total_tris;
  uint32_t opq_tris;
  uint32_t nonopq_tris;
  uint32_t hash_slot;
  BOOL directMap;
  NSData *directShape;
  uint32_t directFlags;
  uint32_t made_seq; char made_by;   // XNATIVE_RT_PLACES_LOG: scene builds so far when it was last written, and how: B build, U update, C clone, K compacting copy
  uint64_t offLast; uint32_t offLastSeq;   // RT_OFF: ticket and scene build of its last update
  uint64_t offTicket, offVerts; uint32_t offSeq; BOOL offSeen, offNever, offRestless;   // RT_OFF: when this tree was built, where its corners are; more triangles lived again than there were places: as before from now on
  BOOL offNan;             // RT_OFF was on when this tree was built
  uint32_t offWatch; uint8_t offTurn;   // RT_OFF: the scene build since which a tree with all its triangles has been seen a quarter empty (0: not); updates since it was last looked at
  BOOL offSlim;            // RT_OFF: built without the empty triangles. An object that the title updates is built with all of them first, see below
  BOOL allow_update;
  BOOL is_static;
  BOOL is_bad;
  BOOL compact_pending;
  BOOL compacted;
  BOOL copying;            // only while room is made for a copy of it (mu held): not thrown out, see execRtLetGo
  id<MTLAccelerationStructure> as; // nil when using shared dummyBlas (0-triangle BLAS) or bad sentinel
  id<MTLBuffer> primPtrs;
  id<MTLBuffer> vertsBuf;          // out-of-line packed float3[3] per tri (geom_bases_gpu)
  XnRtHeapLease as_lease;          // slab_id > 0 when sub-allocated from XnRtHeapPool
  XnRtHeapLease prim_lease;        // slab_id > 0 when primPtrs sub-allocated from compactedPool
  XnRtHeapLease verts_lease;       // slab_id > 0 when vertsBuf sub-allocated from compactedPool
}
@end
@implementation ExecRtBlasRec @end

@interface ExecRtDeferredAs : NSObject {
@public
  id<MTLAllocation> as;            // an old object; with XNATIVE_RT_SCENE_HOLD=1 also its index map or vertices
  uint64_t guest_va, kept, frame;        // kept: its bytes when it is here for a scene (XNATIVE_RT_SCENE_HOLD), 0 after a compaction
  BOOL told;                       // a compaction, once its scene would have gone dark: [RAY_KEPT]
  XnRtHeapLease as_lease;          // preserves heap lease until deferred retirement completes
  uint64_t bytes;                  // Standalone physical bytes counted in rt->totalDeferredBytes (0 if heap-backed)
  uint64_t heap_bytes;             // Heap-backed suballocation footprint tracked in rt->totalDeferredHeapBytes
  uint64_t enqueue_ticket;
  uint64_t tlas_mask; // bitmask of TLAS slots (0..63) that could reference `as`
  uint32_t retire_after_seq;
}
@end
@implementation ExecRtDeferredAs @end
_Static_assert(XN_RT_MAX_TLAS <= 64u, "ExecRtDeferredAs.tlas_mask fits in uint64_t");

@interface ExecRtTlasRec : NSObject {
@public
  NSData *list;                 // the objects its last build names, sorted; read only when one of them is lost (sceneNamesLocked)
  uint64_t list_va, list_marks[3];
  uint32_t list_seq;
  BOOL list_ptrs, list_marked;
  uint64_t guest_va;
  uint64_t as_size;          // Logical capacity passed to newAccelerationStructureWithSize:
  uint64_t as_alloc_bytes;   // Physical Metal [as allocatedSize] billed to XN_LEDGER_RAY_TRACING
  uint64_t meta_alloc_bytes; // Physical Metal [instMeta allocatedSize] billed to XN_LEDGER_RAY_TRACING
  uint32_t inst_count;
  uint32_t cap_count;
  uint32_t slot;
  uint64_t generation;
  uint64_t topo_gen;         // per-TLAS monotonic topology counter (bumped only when a BLAS event can affect this TLAS)
  uint64_t built_topo_gen;   // topo_gen when this TLAS last ran a FULL buildAccelerationStructure
  uint32_t last_build_seq;   // tlasSeq of the last FULL buildAccelerationStructure (never advanced on refit)
  uint32_t last_tlas_seq;    // tlasSeq of the latest build OR refit on this TLAS
  uint64_t last_tlas_ticket; // GPU submission ticket of the latest build OR refit on this TLAS
  uint32_t buildFlags;
  uint32_t nativeRefits;
  BOOL allow_update;
  BOOL had_missing;          // latest completed missBuf saw missing/unindexed instances on this TLAS
  id<MTLAccelerationStructure> as;
  id<MTLBuffer> instMeta;
  XnRtTrimTracker asTrim;    // 120-frame <25% high-water shrink tracker (8 MiB floor)
  XnRtTrimTracker metaTrim;  // 120-frame <25% high-water shrink tracker (2 MiB floor)
  uint32_t spots_seq;        // RT_PLACES: tlasSeq of the last build whose objects stood in places of ours; only then may the next one be an update
}
@end
@implementation ExecRtTlasRec @end

uint32_t g_xn_rt_places_bare = 0u;   // Tests can omit the stand-in.
// RT_PLACES. Used while a build is encoded, under mu.
enum { kRtSpotScenes = 4 };
typedef struct {
  struct { uint64_t va; RppScene s; } scene[kRtSpotScenes];
  RplDesc *list;                   // the game's list, read by the processor
  uint32_t room, off;              // off: 1 the pack's ray shaders read the place as the object's number, 2 an object was lost once
  BOOL lost_in;
  id<MTLBuffer> lost;              // the GPU counts objects that a ray can meet and that got no place
  uint64_t updates, full[5], news, ns, most_ns, unread;   // full: first, room, eight, new, the structure was replaced
} RtPlaces;

// Which objects the last full build of a scene found, read back from its instance metadata.
typedef struct { id<MTLBuffer> back; uint64_t ticket; uint32_t seq, n; uint32_t *key; } RtSceneList;

// XNATIVE_RT_PLACES_LOG=1: one build of a big scene, its object list as the processor read it and what the GPU made of it.
enum { kRplJobs = 24 };
typedef struct {
  _Atomic uint32_t busy;                 // 0 free, 1 taken or waiting for the GPU, 2 being compared
  RplDesc *list;                         // the processor's copy, room for `room`
  id<MTLBuffer> back;                    // the metadata, then the rows
  uint64_t backBytes, ticket, va, frame, ns_read;
  uint32_t room, n, nth, unread, flags;
  BOOL ptrs, topo;
} RplJob;
// The build before of a scene; only the comparing thread touches it.
typedef struct { uint64_t va; uint32_t nth, n, nlist; RplObj *o; RplDesc *list; } RplWas;
typedef struct {
  dispatch_queue_t q;
  RplJob job[kRplJobs];
  uint32_t order[kRplJobs], head, count; // the ones waiting for the GPU, oldest first
  struct { uint64_t va; uint32_t nth; } scene[16];
  RplWas was[16];
  uint32_t full, told;
} RplLog;

struct ExecRt {
  pthread_mutex_t mu;
  RplLog *places;                          // XNATIVE_RT_PLACES_LOG=1, else NULL
  RtPlaces *spots;                         // RT_PLACES
  BOOL sceneHold;                          // XNATIVE_RT_SCENE_HOLD=1: see rtRetirePartLocked
  struct { uint32_t live, kept; } holdMb[512];   // the most in 30 frames, MiB; the last one is for all later frames
  int holdPlant; BOOL holdPoison;          // tests only: XNATIVE_RT_HOLD_PLANT, XNATIVE_RT_HOLD_POISON
  uint64_t holdCap, slotsOff;              // slotsOff: scenes switched off and not built since
  RtSceneList sceneList[XN_RT_MAX_TLAS];
  id<MTLDevice> device;
  Mem *mem;
  id<MTLComputePipelineState> psoConvertInst;
  id<MTLComputePipelineState> psoExtractBlas;
  id<MTLComputePipelineState> psoDirect, psoRehydrate, psoFinish;
  id<MTLComputePipelineState> psoWoke[2], psoLend, psoHeal; uint32_t healLost; BOOL healOwed; uint64_t healed, healFailed; id<MTLBuffer> wokeBuf; uint64_t wokeBuilds, offBuilds, offLate, offRestless, offFrame; uint32_t offFrameTris;   // RT_OFF: the same decode jobs, and the one that lends places; words: sums (4), then 4 for each slot, see rt_off_lend
  id<MTLComputePipelineState> psoHealth; id<MTLBuffer> healthBuf; NSMutableArray<ExecRtHealth *> *healthPending; RthSlots healthSlots; RthStats health; uint64_t healthSaid, healthSaidAt; BOOL healthTried;   // RT_HEALTH (exec_rt_health.h): RthWords[RTH_SLOTS], the looks under way oldest first; under mu
  id<MTLBuffer> tableBuf;                  // GpuRtTable (shared, resident; GPU-ordered updates via write_buf)
  id<MTLBuffer> blasHashBuf;               // GpuRtBlasEntry[XN_RT_BLAS_HASH_SIZE] (shared, resident)
  id<MTLBuffer> slotAuxBuf;                // RtBlasSlotAux[XN_RT_BLAS_HASH_SIZE] (shared, resident: hdr_sig, err_code, last_use)
  id<MTLBuffer> missBuf[4];                // RtMissBuf[kRtMissRings] (shared, resident)
  uint64_t missTicket[4];                  // GPU submission ticket that wrote slot (0 = free)
  uint64_t missInvalGen[4];                // rt->invalGen when slot was submitted
  uint32_t missTlasSeq[4];                 // tlasSeq when missBuf slot was submitted
  BOOL     missDrained[4];                 // YES when slot has been drained or is idle
  id<MTLBuffer> compactSizeBuf;            // uint64_t[kRtCompactSlots] (shared, resident) for async static BLAS compaction
  RtCompactSlot compactSlots[kRtCompactSlots];
  uint32_t compactCursor;
  uint32_t pendingCompactions;
  uint32_t compactPct;
  uint32_t compactInterval;
  uint32_t lastCompactTlasSeq;             // tlasSeq of last executed compaction batch
  uint64_t invalGen;                       // monotonic counter bumped on execRtInvalidateRange
  uint32_t tlasSeq;                        // monotonic 32-bit TLAS build seq for M1 true LRU timestamps
  uint32_t completedTlasSeq;               // highest tlasSeq whose rt_convert_instances has completed on GPU
  id<MTLAccelerationStructure> dummyBlas;  // 0-triangle built primitive AS for masked/empty instances
  BOOL dummyBlasBuilt;
  id<MTLAccelerationStructure> standIn;    // RT_PLACES: one small triangle, always masked, for a place whose object has no triangle now
  id<MTLBuffer> standInPoints;
  BOOL standInBuilt;
  GpuRtBlasEntry *blasShadow;              // CPU shadow for lockstep slot allocation without racing in-flight GPU reads
  uint64_t tlasSlotVa[XN_RT_MAX_TLAS];
  uint32_t tlasLastBuildSeq[XN_RT_MAX_TLAS];
  RslObjects lossObjects[XN_RT_MAX_TLAS];  // by slot: the objects behind the switch-off that comes next (scenes only)
  uint32_t tlasCountShadow;
  uint64_t tableWrote, tableTicket;        // the slots written in this ticket since the last wait: see tableEntry
  RslLog *scenes;                          // only mode: the state of every scene, for the alarm ray_blind; else NULL
  BOOL scenesTold;
  // only-mode TLAS instance verdicts, summed over every drained ring sample (RT_ST_* words).
  int diag;                                // XNATIVE_HW_RT_DIAG: [HW_RT_DIAG] output + GPU diag bit
  BOOL statsSuffix;                        // RtTrace suffix allocated in tableBuf
  uint64_t missTlasVa[4];                  // TLAS dst VA of the ring sample
  uint32_t missInstCount[4];
  BOOL missRefit[4];                       // the sampled TLAS was refit, not built
  uint64_t statTlasMiss[kRtTlasMissN];     // full guest TLAS builds that stayed builds, by RtTlasMissWhy
  uint64_t statTlasMissFlags[64];          // the same builds by guest flags (6 D3D12 bits)
  uint64_t statFinishOverlap, statFinishSerial; // direct BLAS batches with / without the overlapped finish
  uint64_t diagSamples, diagDropSamples, diagLines, diagRule;
  uint64_t diagSum[RT_ST_SAMPLES];         // by RT_ST_* word; RT_ST_NSAMPLES is the samples asked for
  uint32_t diagXfLines[RT_ST_SAMPLES];      // examples told, by RT_ST_XF_* word
  uint64_t statBlasUpdReq, statBlasUpdRefit, statBlasUpdRebuild[5]; // RtUpdWhy
  uint64_t statBlasDrop[9];                // RtDropWhy
  NSMutableDictionary<NSNumber *, NSNumber *> *diagWhy; // diag only: BLAS VA -> RtDropWhy | tlasSeq << 8
  uint64_t totalBlasBytes;                 // sum of physical allocatedSize (as + primPtrs + vertsBuf) across blasMap
  uint64_t totalTlasBytes;                 // sum of physical allocatedSize (as + instMeta) across tlasMap
  uint64_t fixedRtBytes;                   // physical allocatedSize of static RT tables/hash/aux/miss/dummyBlas
  uint64_t totalDeferredBytes;             // physical allocatedSize of standalone pre-compaction oldAs in deferredRetire
  uint64_t totalDeferredHeapBytes;         // suballocation bytes of heap-backed pre-compaction oldAs in deferredRetire (for cap/diag, NOT double-counted in liveBytes)
  uint64_t pendingRetireBytes;             // physical allocatedSize of retired RT allocs awaiting GPU completion
  uint64_t lastSeenTicket;                 // highest cur_ticket observed (bounds retire_ticket for t_inv_rt)
  BOOL     hasTicketClock;                 // YES once ops->cur_ticket or ops->ended_ticket has been seen
  RtPendingRetire retireRing[kRtRetireRingCap];
  uint32_t retireHead, retireCount;
  uint64_t maxBlasBytes;                   // physical RT byte budget (default 1536 MiB on >=12 GiB Macs, XNATIVE_HW_RT_BUDGET_MB)
  NSMutableDictionary<NSNumber *, ExecRtBlasRec *> *blasMap;
  NSMutableDictionary<NSNumber *, ExecRtTlasRec *> *tlasMap;
  NSMutableSet<NSNumber *> *staticPendingSet;
  NSMutableSet<NSNumber *> *badBlasSet;
  NSMutableDictionary<NSNumber *, NSNumber *> *badRetryCount;
  NSMutableArray<ExecRtDeferredAs *> *deferredRetire; // hold oldAs after compaction until live TLASes rebuild
  uint64_t deadScanGen;                    // rt->gen at the last scan for overwritten BLASes
  uint32_t evictEmptyTier;                 // cached empty-eviction tier (0=none, 1=pass0, 2=pass0+1) for evictEmptySeq
  uint32_t evictEmptySeq;
  uint64_t keepFullNs;                     // the last round that a full Mac asked for (execRtKeepLimit)
  RtStaticJob *staticQ;
  uint32_t staticQHead, staticQTail, staticQCap;
  BOOL only, includeVertices;
  uint64_t postQueries;
  int enabled;
  _Atomic uint32_t activeTlasCount;
  uint64_t gen;
  uint64_t statTlasRefits;
  uint32_t usesAt;                         // belongs to the last use read last (lastUseLocked): for that object, scene builds from this one on count as unfinished
  ExecRtFreedQ freed;                      // exec_rt_freed.h, own lock
  NSMutableArray<ExecRtBlasRec *> *freedRecs;   // marked, not dropped yet
  uint32_t freedSeq;                       // tlasSeq of the last reading
  struct { uint64_t named, ranges, marked, dropped; } freedNote;
  struct { uint64_t from, lists, bad, sum, most; } missNote;   // [RT_MISSING], 30 frames
  struct { uint64_t at, rounds, objects, byCount, sorts, nothing, scans, scanNs, scanMax; } keepNote;  // [RT_KEEP], every 300 frames
  uint64_t statBlasBuilds, statStaticBlasBuilds, statTlasBuilds, statRefits, statCopies;
  uint64_t statCompacted, statEvicted, statDeadDrops, statLiveEvicts, statPass1Evicts, statPass2Evicts;
  uint64_t statCopyCompactDirect;
  uint64_t statCompactSkippedBudget, statCompactDeferredBatch;
  uint64_t statTopoCompact, statTopoNew, statTopoRealloc, statTopoEvict, statTopoInval;
  BOOL heapPoolEnabled;
  XnRtHeapPool heapPool;                   // Segregated stagingPool + compactedPool 4 MiB MTLHeapTypePlacement slabs
  uint64_t statTrimCount;                  // High-water buffer/AS trims behind GPU fence
  uint64_t statTrimSavedBytes;
};

static inline uint64_t rtHashVa(uint64_t va) {
  uint64_t x = va >> 8;
  x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
  return x ^ (x >> 33);
}

static inline uint64_t growBytes(uint64_t need, uint64_t cur, uint64_t minBytes) {
  uint64_t b = need > minBytes ? need : minBytes;
  uint64_t h = cur ? (cur + (cur >> 1)) : 0ull;
  if (h > b) b = h;
  return (b + 255ull) & ~255ull;
}

static inline void subBytesSafe(uint64_t *total, uint64_t delta) {
  *total = (*total >= delta) ? (*total - delta) : 0ull;
}

// Exact physical Metal allocation footprint (matches xnMetalAllocBytes in xn_ledger.h).
static inline uint64_t rtAllocBytes(id<MTLAllocation> alloc, uint64_t fallback) {
  if (alloc && [alloc respondsToSelector:@selector(allocatedSize)]) {
    uint64_t sz = (uint64_t)[alloc allocatedSize];
    if (sz > 0ull) return sz;
  }
  return fallback;
}

// Total live Metal bytes currently resident in ExecRt
// (standalone BLAS + TLAS + static tables + standalone deferred-retire oldAs + live MTLHeap slabs).
// Heap-backed BLASes have as_alloc_bytes==0 because their backing MTLHeap is counted once in heapPool.total_heap_bytes.
static inline uint64_t rtLiveBytesLocked(const ExecRt *rt) {
  return rt->fixedRtBytes + rt->totalTlasBytes + rt->totalBlasBytes +
         rt->totalDeferredBytes + rt->heapPool.total_heap_bytes;
}

static void drainPendingRetireLocked(ExecRt *rt, uint64_t ended) {
  while (rt->retireCount > 0u) {
    RtPendingRetire *ent = &rt->retireRing[rt->retireHead];
    if (ent->retire_ticket > ended) break;
    subBytesSafe(&rt->pendingRetireBytes, ent->bytes);
    rt->retireHead = (rt->retireHead + 1u) & (kRtRetireRingCap - 1u);
    rt->retireCount--;
  }
}

// Retire a Metal allocation through ops->retire_alloc and track its in-flight GPU footprint until ticket completion.
static void rtRetireAllocLocked(ExecRt *rt, const ExecRtOps *ops, id<MTLAllocation> alloc, uint64_t bytes) {
  if (!alloc) return;
  if (ops && (ops->cur_ticket || ops->ended_ticket)) rt->hasTicketClock = YES;
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
  if (curTkt > rt->lastSeenTicket) rt->lastSeenTicket = curTkt;
  if (ops && ops->retire_alloc) {
    ops->retire_alloc(ops->ctx, alloc);
    if (bytes > 0ull && rt->hasTicketClock) {
      uint64_t retireTkt = curTkt ? curTkt : (rt->lastSeenTicket + 1ull);
      if (rt->retireCount > 0u) {
        uint32_t tailIdx = (rt->retireHead + rt->retireCount - 1u) & (kRtRetireRingCap - 1u);
        if (rt->retireRing[tailIdx].retire_ticket == retireTkt || rt->retireCount == kRtRetireRingCap) {
          if (retireTkt > rt->retireRing[tailIdx].retire_ticket) rt->retireRing[tailIdx].retire_ticket = retireTkt;
          rt->retireRing[tailIdx].bytes += bytes;
          rt->pendingRetireBytes += bytes;
          return;
        }
      }
      uint32_t insIdx = (rt->retireHead + rt->retireCount) & (kRtRetireRingCap - 1u);
      rt->retireRing[insIdx] = (RtPendingRetire){ .retire_ticket = retireTkt, .bytes = bytes };
      rt->retireCount++;
      rt->pendingRetireBytes += bytes;
    }
  }
}

// ---- Metal backend for segregated stagingPool vs compactedPool MTLHeapTypePlacement ----
typedef struct {
  ExecRt *rt;
  const ExecRtOps *ops;
} ExecRtHeapCtx;

static void *rtHeapCreateCb(void *ctx, uint32_t kind, uint64_t size, uint64_t *outAllocBytes) {
  ExecRtHeapCtx *hc = (ExecRtHeapCtx *)ctx;
  if (!hc || !hc->rt || !hc->rt->device || !hc->ops || !hc->ops->add_resident) return NULL;
  MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
  hd.type = MTLHeapTypePlacement;
  hd.storageMode = MTLStorageModePrivate;
  hd.cpuCacheMode = MTLCPUCacheModeDefaultCache;
  hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  hd.size = (NSUInteger)size;
  id<MTLHeap> h = [hc->rt->device newHeapWithDescriptor:hd];
  if (!h) return NULL;
  h.label = (kind == EXEC_RT_HEAP_STAGING) ? @"xnative-rt-staging" : @"xnative-rt-compacted";
  uint64_t ab = rtAllocBytes(h, (uint64_t)[h size]);
  // Register ONLY the MTLHeap itself to XN_LEDGER_RAY_TRACING (never sub-allocated resources -> zero double-count).
  hc->ops->add_resident(hc->ops->ctx, h);
  if (outAllocBytes) *outAllocBytes = ab;
  return (void *)CFBridgingRetain(h);
}

static void rtHeapRetireCb(void *ctx, void *rawHeap, uint64_t allocBytes) {
  ExecRtHeapCtx *hc = (ExecRtHeapCtx *)ctx;
  if (!rawHeap) return;
  id<MTLHeap> h = CFBridgingRelease(rawHeap);
  if (hc && hc->rt && hc->ops && hc->ops->retire_alloc) {
    rtRetireAllocLocked(hc->rt, hc->ops, h, allocBytes);
  }
}

static void rtHeapReleaseObjCb(void *ctx, void *rawObj) {
  (void)ctx;
  if (!rawObj) return;
  (void)CFBridgingRelease(rawObj);
}

static inline XnRtHeapBackend rtHeapBackendForOps(const ExecRtOps *ops) {
  return (XnRtHeapBackend){
    .create_heap = (ops && ops->add_resident) ? rtHeapCreateCb : NULL,
    .retire_heap = (ops && ops->retire_alloc) ? rtHeapRetireCb : NULL,
    .release_obj = rtHeapReleaseObjCb,
  };
}

// Retire either a heap-backed sub-allocation (retained inside heapPool.retire_q until GPU completion;
// never registered to XN_LEDGER_RAY_TRACING) or a standalone allocation via ops->retire_alloc.
static void rtRetireResourceLocked(ExecRt *rt, const ExecRtOps *ops, id<MTLAllocation> alloc,
                                   uint64_t standaloneBytes, XnRtHeapLease lease) {
  if (!alloc) return;
  if (lease.slab_id != 0u) {
    if (ops && (ops->cur_ticket || ops->ended_ticket)) rt->hasTicketClock = YES;
    uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
    if (curTkt > rt->lastSeenTicket) rt->lastSeenTicket = curTkt;
    uint64_t retireTkt = curTkt ? curTkt : UINT64_MAX;
    xnRtHeapPoolRetire(&rt->heapPool, (void *)CFBridgingRetain(alloc), lease, retireTkt);
    return;
  }
  rtRetireAllocLocked(rt, ops, alloc, standaloneBytes);
}

static void rtAbortUnusedResourceLocked(ExecRt *rt, const ExecRtOps *ops, id<MTLAllocation> alloc,
                                        uint64_t standaloneBytes, XnRtHeapLease lease) {
  if (!alloc) return;
  if (lease.slab_id != 0u) {
    ExecRtHeapCtx hc = { .rt = rt, .ops = ops };
    XnRtHeapBackend be = rtHeapBackendForOps(ops);
    xnRtHeapPoolAbortUnused(&rt->heapPool, lease, &be, &hc);
    return;
  }
  rtRetireAllocLocked(rt, ops, alloc, standaloneBytes);
}

static id<MTLAccelerationStructure> rtAllocBlasAsLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t allocSize,
                                                        BOOL isUpdatable, BOOL willCompact, BOOL isCompacted,
                                                        XnRtHeapLease *outLease, uint64_t *outStandaloneBytes) {
  if (outLease) memset(outLease, 0, sizeof *outLease);
  if (outStandaloneBytes) *outStandaloneBytes = 0ull;
  uint32_t wantKind = execRtHeapPoolClass(allocSize, isUpdatable ? 1 : 0, willCompact ? 1 : 0,
                                          isCompacted ? 1 : 0, rt->heapPoolEnabled ? 1 : 0);
  if (wantKind != EXEC_RT_HEAP_NONE && ops && ops->add_resident) {
    MTLSizeAndAlign sa = [rt->device heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)allocSize];
    uint64_t reqSize = (uint64_t)sa.size;
    uint64_t reqAlign = (uint64_t)sa.align;
    if (reqSize > 0ull && reqSize <= EXEC_RT_HEAP_MAX_ALLOC &&
        reqAlign > 0ull && (reqAlign & (reqAlign - 1ull)) == 0ull) {
      ExecRtHeapCtx hc = { .rt = rt, .ops = ops };
      XnRtHeapBackend be = rtHeapBackendForOps(ops);
      XnRtHeapLease lease = {0};
      void *rawHeap = NULL;
      if (xnRtHeapPoolAlloc(&rt->heapPool, wantKind, reqSize, reqAlign, &be, &hc, &lease, &rawHeap)) {
        id<MTLHeap> heap = (__bridge id<MTLHeap>)rawHeap;
        id<MTLAccelerationStructure> as = [heap newAccelerationStructureWithSize:(NSUInteger)allocSize
                                                                          offset:(NSUInteger)lease.offset];
        if (as) {
          if (outLease) *outLease = lease;
          return as;
        }
        xnRtHeapPoolAbortUnused(&rt->heapPool, lease, &be, &hc);
      }
      rt->heapPool.stat_fallbacks++;
    } else if (reqSize > EXEC_RT_HEAP_MAX_ALLOC) {
      rt->heapPool.stat_fallbacks++;
    }
  } else if (rt->heapPoolEnabled && allocSize > EXEC_RT_HEAP_MAX_ALLOC) {
    rt->heapPool.stat_fallbacks++;
  }
  uint64_t standaloneBytes = 0ull;
  id<MTLAccelerationStructure> as = [rt->device newAccelerationStructureWithSize:(NSUInteger)allocSize];
  if (!as) return nil;
  standaloneBytes = rtAllocBytes(as, allocSize);
  if (ops && ops->add_resident) ops->add_resident(ops->ctx, as);
  if (outStandaloneBytes) *outStandaloneBytes = standaloneBytes;
  return as;
}

static id<MTLBuffer> rtAllocBlasBufLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t allocBytes,
                                          XnRtHeapLease *outLease, uint64_t *outStandaloneBytes) {
  if (outLease) memset(outLease, 0, sizeof *outLease);
  if (outStandaloneBytes) *outStandaloneBytes = 0ull;
  const MTLResourceOptions bufOpts = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked;
  if (rt->heapPoolEnabled && allocBytes > 0ull && allocBytes <= EXEC_RT_HEAP_MAX_ALLOC && ops && ops->add_resident) {
    MTLSizeAndAlign sa = [rt->device heapBufferSizeAndAlignWithLength:(NSUInteger)allocBytes options:bufOpts];
    uint64_t reqSize = (uint64_t)sa.size;
    uint64_t reqAlign = (uint64_t)sa.align;
    if (reqSize > 0ull && reqSize <= EXEC_RT_HEAP_MAX_ALLOC &&
        reqAlign > 0ull && (reqAlign & (reqAlign - 1ull)) == 0ull) {
      ExecRtHeapCtx hc = { .rt = rt, .ops = ops };
      XnRtHeapBackend be = rtHeapBackendForOps(ops);
      XnRtHeapLease lease = {0};
      void *rawHeap = NULL;
      if (xnRtHeapPoolAlloc(&rt->heapPool, EXEC_RT_HEAP_COMPACTED, reqSize, reqAlign, &be, &hc, &lease, &rawHeap)) {
        id<MTLHeap> heap = (__bridge id<MTLHeap>)rawHeap;
        id<MTLBuffer> buf = [heap newBufferWithLength:(NSUInteger)allocBytes
                                              options:bufOpts
                                               offset:(NSUInteger)lease.offset];
        if (buf) {
          if (outLease) *outLease = lease;
          return buf;
        }
        xnRtHeapPoolAbortUnused(&rt->heapPool, lease, &be, &hc);
      }
      rt->heapPool.stat_fallbacks++;
    } else if (reqSize > EXEC_RT_HEAP_MAX_ALLOC) {
      rt->heapPool.stat_fallbacks++;
    }
  } else if (rt->heapPoolEnabled && allocBytes > EXEC_RT_HEAP_MAX_ALLOC) {
    rt->heapPool.stat_fallbacks++;
  }
  uint64_t standaloneBytes = 0ull;
  id<MTLBuffer> buf = [rt->device newBufferWithLength:(NSUInteger)allocBytes options:bufOpts];
  if (!buf) return nil;
  standaloneBytes = rtAllocBytes(buf, allocBytes);
  if (ops && ops->add_resident) ops->add_resident(ops->ctx, buf);
  if (outStandaloneBytes) *outStandaloneBytes = standaloneBytes;
  return buf;
}

static inline uint64_t rtEstAllocExtraLocked(const ExecRt *rt, uint64_t reqBytes) {
  if (reqBytes == 0ull) return 0ull;
  if (rt->heapPoolEnabled && reqBytes <= EXEC_RT_HEAP_MAX_ALLOC) {
    return execRtAlignUpPow2(reqBytes, EXEC_RT_HEAP_MIN_ALIGN);
  }
  return execRtAlignAllocBytes(reqBytes);
}

static void drainDeferredRetireLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t curTicket);

// Clear XN_RT_TLAS_VALID on live TLAS slots that could reference a retired/evicted/reallocated BLAS AS.
static void sceneLostLocked(ExecRt *rt, uint32_t slot, uint64_t va, RslState state, RslWhy why) {
  if (!rt->scenes) return;
  rslLost(rt->scenes, va, state, why, xnProf3dFrame(), slot < XN_RT_MAX_TLAS ? &rt->lossObjects[slot] : NULL);
  if (slot < XN_RT_MAX_TLAS) rt->lossObjects[slot] = (RslObjects){0};
}
// The game's bytes as the CPU sees them now. NO if unmapped. Never waits.
static BOOL peekGuest(Mem *mem, uint64_t va, void *dst, uint64_t bytes) {
  if (!mem || va < MEM_LO || va > MEM_HI - bytes) return NO;
  for (uint64_t k = 0; k < bytes;) {
    const uint64_t off = (va + k) & (MEM_PAGE - 1ull), n = MIN(MEM_PAGE - off, bytes - k);
    const uint32_t page = memGpuPageAt(mem, va + k);
    const uint8_t *b = page == MEM_NONE ? NULL : memPagePinRead(mem, page, (uint32_t)off, (uint32_t)n);
    if (!b) return NO;
    memcpy((uint8_t *)dst + k, b + off, n);
    memPageUnpin(mem, page);
    k += n;
  }
  return YES;
}
static BOOL peekInstance(const ExecRt *rt, const ExecRtTlasRec *tr, uint32_t i, uint64_t *object) {   // its D3D12_RAYTRACING_INSTANCE_DESC names a bottom level at byte 56
  uint64_t at = tr->list_va + i * 64ull;
  if (tr->list_ptrs && !peekGuest(rt->mem, tr->list_va + i * 8ull, &at, 8)) return NO;
  if (!peekGuest(rt->mem, at + 56u, object, 8)) return NO;
  *object &= kRtVaMask;
  return YES;
}
static BOOL peekMarks(const ExecRt *rt, const ExecRtTlasRec *tr, uint64_t m[3]) {
  const uint32_t n = tr->inst_count, at[3] = {0, n / 2u, n - 1u};
  for (int k = 0; k < 3; k++) if (!n || !peekInstance(rt, tr, at[k], &m[k])) return NO;
  return YES;
}
static int byValue(const void *a, const void *b) { const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
// Does the scene's last build name this object? 1 yes, 0 no, -1 not known. The list is read once for a build, at the first question. mayRead: NO
// where mem's lock may be held.
static int sceneNamesLocked(ExecRt *rt, ExecRtTlasRec *tr, uint64_t object, BOOL mayRead) {
  if (!tr || !object) return -1;
  if (!tr->list || tr->list_seq != tr->last_tlas_seq) {
    uint64_t m[3];
    if (!mayRead) return -1;
    tr->list = [NSData data]; tr->list_seq = tr->last_tlas_seq;   // empty: could not be read
    if (!tr->list_marked || !peekMarks(rt, tr, m) || memcmp(m, tr->list_marks, sizeof m)) return -1;   // something else is there by now
    NSMutableData *d = [NSMutableData dataWithLength:(NSUInteger)tr->inst_count * 8u];
    uint64_t *v = d.mutableBytes;
    for (uint32_t i = 0; i < tr->inst_count; i++) if (!peekInstance(rt, tr, i, &v[i])) return -1;
    qsort(v, tr->inst_count, 8, byValue);
    tr->list = d;
  }
  if (!tr->list.length) return -1;
  return bsearch(&object, tr->list.bytes, tr->list.length / 8u, 8, byValue) != NULL;
}
static void noteObjectLocked(ExecRt *rt, ExecRtTlasRec *tr, uint64_t object, BOOL mayRead) {
  if (!rt->scenes || tr->slot >= XN_RT_MAX_TLAS) return;
  RslObjects *o = &rt->lossObjects[tr->slot];
  const int in = sceneNamesLocked(rt, tr, object & kRtVaMask, mayRead);
  if (in > 0 ? !o->in : !o->va) o->va = object & kRtVaMask;
  if (in > 0) o->in++; else if (in == 0) o->out++; else o->unknown++;
}
// The switch is on: these scenes would have gone dark now.
static void scenesKeptLocked(ExecRt *rt, uint64_t mask, RslWhy why) {
  for (uint64_t m = mask; m; m &= m - 1ull) {
    const uint32_t s = (uint32_t)__builtin_ctzll(m);
    if (rt->scenes && rt->tlasSlotVa[s] && !(rt->slotsOff >> s & 1u)) rslKept(rt->scenes, rt->tlasSlotVa[s], why, xnProf3dFrame(), &rt->lossObjects[s]);
    rt->lossObjects[s] = (RslObjects){0};
  }
}
uint32_t g_xn_rt_count_late;   // for the test only: the count goes as one copy a scene
static void invalidateTlasSlotLocked(ExecRt *rt, const ExecRtOps *ops, uint32_t i, RslWhy why) {
  if (i >= XN_RT_MAX_TLAS || rt->tlasSlotVa[i] == 0ull) return;
  rt->slotsOff |= 1ull << i;
  sceneLostLocked(rt, i, rt->tlasSlotVa[i], RSL_IS_OFF, why);
  uint32_t zeroFlags = 0u;
  uint64_t flagsOff = offsetof(GpuRtTable, tlas) + (uint64_t)i * sizeof(GpuRtTlasEntry) +
                      offsetof(GpuRtTlasEntry, flags);
  if (ops && ops->write_buf) {
    ops->write_buf(ops->ctx, rt->tableBuf, flagsOff, &zeroFlags, sizeof zeroFlags);
  } else if (rt->tableBuf) {
    memcpy((uint8_t *)rt->tableBuf.contents + flagsOff, &zeroFlags, sizeof zeroFlags);
  }
}

// How many places of the scene table count. It only grows, and a place above it was never written, so all zero: the processor can raise it at once, also under a
// running shader. As a copy on the GPU it went wrong: scenes built together each copied their own number to the same word, with no order between the copies, and
// when a smaller one won, rays met no scene in the last places until the next build (test_ray_scene_held_gpu, cases 20 and 22).
static uint32_t tableCountLocked(ExecRt *rt, uint32_t slot) {
  if (slot + 1u > rt->tlasCountShadow) {
    rt->tlasCountShadow = slot + 1u;
    if (!g_xn_rt_count_late) __atomic_store_n(&((GpuRtTable *)rt->tableBuf.contents)->count, rt->tlasCountShadow, __ATOMIC_RELEASE);
  }
  return rt->tlasCountShadow;
}
// A scene's entry in the table. A second write to the same place in one ticket waits for the first: copies have no order of their own.
static void tableEntry(ExecRt *rt, const ExecRtOps *ops, uint32_t slot, const GpuRtTlasEntry *e) {
  const uint64_t now = ops->cur_ticket ? ops->cur_ticket(ops->ctx) : 0ull, bit = 1ull << slot;
  if (now != rt->tableTicket) { rt->tableTicket = now; rt->tableWrote = 0ull; }
  if (rt->tableWrote & bit) {
    if (ops->barrier) ops->barrier(ops->ctx, MTLStageBlit | MTLStageDispatch, MTLStageBlit, NO);
    rt->tableWrote = 0ull;
  }
  rt->tableWrote |= bit;
  ops->write_buf(ops->ctx, rt->tableBuf, offsetof(GpuRtTable, tlas) + (uint64_t)slot * sizeof *e, e, sizeof *e);
}

static inline uint32_t blasLuLocked(const ExecRt *rt, const ExecRtBlasRec *rec) {
  uint32_t rawLu = 0u;
  if (rt->slotAuxBuf && rec->hash_slot < XN_RT_BLAS_HASH_SIZE) {
    rawLu = ((const RtBlasSlotAux *)rt->slotAuxBuf.contents)[rec->hash_slot].last_use;
  }
  return (rawLu > rec->lu_floor) ? rawLu : rec->lu_floor;
}

static inline uint64_t endedTicketLocked(ExecRt *rt, const ExecRtOps *ops) {
  if (ops && (ops->ended_ticket || ops->cur_ticket)) rt->hasTicketClock = YES;
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
  if (curTkt > rt->lastSeenTicket) rt->lastSeenTicket = curTkt;
  if (curTkt != 0ull) xnRtHeapPoolStampTickets(&rt->heapPool, curTkt);
  uint64_t ended = (ops && ops->ended_ticket) ? ops->ended_ticket(ops->ctx) : 0ull;
  ExecRtHeapCtx hc = { .rt = rt, .ops = ops };
  XnRtHeapBackend be = rtHeapBackendForOps(ops);
  xnRtHeapPoolDrain(&rt->heapPool, ended, &be, &hc);
  if (ended != 0ull) {
    drainPendingRetireLocked(rt, ended);
    for (ExecRtTlasRec *tr in [rt->tlasMap allValues]) {
      if (tr->last_tlas_ticket != 0ull && ended >= tr->last_tlas_ticket && tr->last_tlas_seq > rt->completedTlasSeq) {
        rt->completedTlasSeq = tr->last_tlas_seq;
      }
    }
  }
  return ended;
}

static inline BOOL tlasCompletedLocked(const ExecRt *rt, const ExecRtTlasRec *tr, uint64_t ended) {
  return execRtTlasEnded(tr->last_tlas_seq, tr->last_tlas_ticket, ended, rt->completedTlasSeq, 0u) != 0;
}
// The same for an object whose last use was read with lastUseLocked: a scene that ended after that reading may be missing in it.
static inline BOOL tlasCompletedForUseLocked(const ExecRt *rt, const ExecRtTlasRec *tr, uint64_t ended) {
  return execRtTlasEnded(tr->last_tlas_seq, tr->last_tlas_ticket, ended, rt->completedTlasSeq, rt->usesAt) != 0;
}

// The last use of an object that is about to lose a part, for rtRetirePartLocked and markTlasTopoForBlasLocked: each of them goes by the reading
// before it. First which scenes have ended, then the stamp. That is what endedTicketLocked found last; an older answer only keeps more, so call it
// before, under the same hold of mu.
static inline uint32_t lastUseLocked(ExecRt *rt, const ExecRtBlasRec *rec) {
  rt->usesAt = rt->completedTlasSeq + 1u;
  atomic_thread_fence(memory_order_acquire);
  return blasLuLocked(rt, rec);
}

static void invalidateTlasSlotsMaskLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t slotMask, RslWhy why) {
  if (slotMask == 0ull) return;
  BOOL anyInval = NO;
  for (uint32_t i = 0; i < XN_RT_MAX_TLAS; i++) {
    if (!(slotMask & (1ull << i)) || rt->tlasSlotVa[i] == 0ull) continue;
    if (!anyInval && ops && ops->barrier) {
      ops->barrier(ops->ctx, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, MTLStageBlit, NO);
    }
    anyInval = YES;
    invalidateTlasSlotLocked(rt, ops, i, why);
  }
  if (anyInval && ops && ops->barrier) {
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
  }
}

// Keep the object, index map and vertices until every scene that might use them is rebuilt or gone.
// Only GPU-written instance metadata can rule out a reference because the GPU may change the list after the CPU reads it.
ExecRtHoldStats g_execRtHold;
enum { kHoldPlantList = 1, kHoldPlantEarly = 2, kHoldPlantNoList = 3, kHoldEntries = 4096 };
static uint64_t holdNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void retireFinalLocked(ExecRt *rt, const ExecRtOps *ops, id<MTLAllocation> a, uint64_t bytes, XnRtHeapLease lease) {
  if (rt->holdPoison && ops && ops->need_stage && rt->dummyBlasBuilt) {   // tests: whoever still reads it finds nothing
    const MTLStages all = MTLStageAccelerationStructure | MTLStageBlit | MTLStageDispatch;
    ops->barrier(ops->ctx, all, all, NO);
    if ([(id)a conformsToProtocol:@protocol(MTLAccelerationStructure)])
      [ops->need_stage(ops->ctx, MTLStageAccelerationStructure) copyAccelerationStructure:rt->dummyBlas toAccelerationStructure:(id<MTLAccelerationStructure>)a];
    else ops->fill_buf(ops->ctx, (id<MTLBuffer>)a, 0, ((id<MTLBuffer>)a).length, 0xff);
    ops->barrier(ops->ctx, all, all, NO);
    g_execRtHold.poisoned++;
  }
  rtRetireResourceLocked(rt, ops, a, bytes, lease);
}

static void keptGoneLocked(ExecRt *rt, const ExecRtOps *ops, ExecRtDeferredAs *d) {
  retireFinalLocked(rt, ops, d->as, d->bytes, d->as_lease);
  if (d->kept) {
    const uint64_t f = xnProf3dFrame() - d->frame;
    if (f > g_execRtHold.longest_frames) g_execRtHold.longest_frames = f;
    subBytesSafe(&g_execRtHold.now_bytes, d->kept);
    g_execRtHold.now--;
  } else {
    g_execRtHold.smaller_gone++;
    subBytesSafe(&rt->totalDeferredBytes, d->bytes);
    subBytesSafe(&rt->totalDeferredHeapBytes, d->heap_bytes);
  }
}

static void holdLimitLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t mask, uint64_t va, uint64_t bytes) {
  const uint64_t n = ++g_execRtHold.limit_hits;
  mask &= ~rt->slotsOff;
  g_execRtHold.scenes_off += (uint64_t)__builtin_popcountll(mask);
  char scenes[400] = ""; size_t k = 0;
  for (uint64_t m = mask; m; m &= m - 1ull) {
    const uint32_t s = (uint32_t)__builtin_ctzll(m);
    if (k < sizeof scenes) k += (size_t)snprintf(scenes + k, sizeof scenes - k, " %llx", (unsigned long long)rt->tlasSlotVa[s]);
    ExecRtTlasRec *tr = rt->tlasMap[@(rt->tlasSlotVa[s])];
    if (tr) noteObjectLocked(rt, tr, va, NO);   // also reached when the game frees memory: only a list read before
  }
  if (n <= 200u)
    fprintf(stderr, "[RT_HOLD] LIMIT frame %llu (number %llu): %.1f MiB kept of %.1f, object %llx of %.1f MiB goes; dark until their next build:%s\n", (unsigned long long)xnProf3dFrame(),
            (unsigned long long)n, (double)g_execRtHold.now_bytes / 1048576.0, (double)rt->holdCap / 1048576.0, (unsigned long long)va, (double)bytes / 1048576.0, scenes);
  invalidateTlasSlotsMaskLocked(rt, ops, mask, RSL_W_LIMIT);
}

static uint64_t scenesThatMayUseLocked(ExecRt *rt, const ExecRtOps *ops, uint32_t birth, uint32_t lu) {
  const uint64_t ended = endedTicketLocked(rt, ops);
  uint64_t mask = 0ull;
  for (uint32_t s = 0; s < XN_RT_MAX_TLAS; s++) {
    if (!rt->tlasSlotVa[s] || (rt->slotsOff >> s & 1u)) continue;
    ExecRtTlasRec *tr = rt->tlasMap[@(rt->tlasSlotVa[s])];
    if (!tr || (tr->as && execRtTlasAffectedByBlas(tr->last_build_seq, tr->last_tlas_seq, tlasCompletedForUseLocked(rt, tr, ended) ? 1 : 0, birth, lu)))
      mask |= 1ull << s;
  }
  return mask;
}

// Lets go of one part of an object that is replaced, dropped or freed. birth, lu: of the object as it was.
static void rtRetirePartLocked(ExecRt *rt, const ExecRtOps *ops, uint32_t birth, uint32_t lu, uint64_t va, id<MTLAllocation> a, uint64_t bytes, XnRtHeapLease lease) {
  if (!a) return;
  if (!rt->sceneHold) { retireFinalLocked(rt, ops, a, bytes, lease); return; }
  const uint64_t t0 = holdNs(), mask = scenesThatMayUseLocked(rt, ops, birth, lu), size = lease.slab_id ? lease.size : bytes;
  if (!mask || rt->holdPlant == kHoldPlantEarly) retireFinalLocked(rt, ops, a, bytes, lease);
  else if (size > rt->holdCap) {
    holdLimitLocked(rt, ops, mask, va, size);
    retireFinalLocked(rt, ops, a, bytes, lease);
  } else {
    for (NSUInteger i = 0; i < rt->deferredRetire.count && (g_execRtHold.now_bytes + size > rt->holdCap || g_execRtHold.now >= kHoldEntries);) {   // oldest first
      ExecRtDeferredAs *old = rt->deferredRetire[i];
      if (!old->kept) { i++; continue; }
      if (old->tlas_mask & ~rt->slotsOff) holdLimitLocked(rt, ops, old->tlas_mask, old->guest_va, old->kept);
      keptGoneLocked(rt, ops, old);
      [rt->deferredRetire removeObjectAtIndex:i];
    }
    const uint64_t still = mask & ~rt->slotsOff;
    if (!still) retireFinalLocked(rt, ops, a, bytes, lease);
    else {
      const uint64_t cur = ops && ops->cur_ticket ? ops->cur_ticket(ops->ctx) : 0ull;
      ExecRtDeferredAs *d = [ExecRtDeferredAs new];
      d->as = a; d->as_lease = lease; d->bytes = bytes; d->guest_va = va; d->frame = xnProf3dFrame();
      d->kept = size ? size : 1ull;
      d->enqueue_ticket = cur ? cur : rt->lastSeenTicket;
      d->tlas_mask = still;
      d->retire_after_seq = rt->tlasSeq;
      [rt->deferredRetire addObject:d];
      g_execRtHold.kept++; g_execRtHold.now++; g_execRtHold.now_bytes += d->kept;
      if (g_execRtHold.now_bytes > g_execRtHold.max_bytes) g_execRtHold.max_bytes = g_execRtHold.now_bytes;
    }
  }
  g_execRtHold.ns_change += holdNs() - t0; g_execRtHold.changes++;
}

static int keyCmp(const void *a, const void *b) { const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
// 0: the scene in this slot does not have the object. 1: it does, or that is not known (yet).
static int sceneHasLocked(ExecRt *rt, const ExecRtOps *ops, uint32_t slot, uint64_t va) {
  if (rt->holdPlant == kHoldPlantList) return 0;
  if (rt->holdPlant == kHoldPlantNoList) return 1;
  ExecRtTlasRec *tr = rt->tlasMap[@(rt->tlasSlotVa[slot])];
  if (!tr || !tr->instMeta || !tr->inst_count || tr->last_build_seq != tr->last_tlas_seq) return 1;   // after a refit the metadata tells the newer list only
  RtSceneList *l = &rt->sceneList[slot];
  const uint64_t cur = ops && ops->cur_ticket ? ops->cur_ticket(ops->ctx) : 0ull, ended = ops && ops->ended_ticket ? ops->ended_ticket(ops->ctx) : 0ull;
  if (l->back && ended >= l->ticket) {
    const GpuRtInstMeta *m = l->back.contents;
    const uint32_t count = (uint32_t)(l->back.length / sizeof *m);
    free(l->key);
    l->key = malloc(count * sizeof *l->key); l->n = 0;
    if (!l->key) l->seq = 0;
    else { for (uint32_t i = 0; i < count; i++) if (m[i].blas_base_shr8) l->key[l->n++] = m[i].blas_base_shr8; qsort(l->key, l->n, sizeof *l->key, keyCmp); }
    rtRetireAllocLocked(rt, ops, l->back, 0);
    l->back = nil;
  }
  if (l->seq != tr->last_tlas_seq) {
    const uint64_t bytes = (uint64_t)tr->inst_count * sizeof(GpuRtInstMeta);
    if (l->back || !cur || !ops->copy_buf || !ops->barrier || tr->instMeta.length < bytes) return 1;
    id<MTLBuffer> b = [rt->device newBufferWithLength:bytes options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!b) return 1;
    ops->add_resident(ops->ctx, b);
    ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit, MTLStageBlit, NO);
    ops->copy_buf(ops->ctx, tr->instMeta, 0, b, 0, bytes);
    l->back = b; l->ticket = cur; l->seq = tr->last_tlas_seq;
    g_execRtHold.lists++;
    return 1;
  }
  if (l->back || !l->key) return 1;
  const uint32_t key = (uint32_t)((va & kRtVaMask) >> 8);
  return bsearch(&key, l->key, l->n, sizeof key, keyCmp) != NULL;
}

// The scenes this one is still kept for. A scene built every frame drops out by itself; the list is asked for only when one is not.
static uint64_t scenesStillLocked(ExecRt *rt, const ExecRtOps *ops, const ExecRtDeferredAs *d, uint64_t cur) {
  uint64_t left = 0ull;
  const BOOL old = rt->tlasSeq - d->retire_after_seq >= 8u || cur >= d->enqueue_ticket + kRtDeferredRetireMaxTkt / 2u;
  for (uint64_t m = d->tlas_mask & ~rt->slotsOff; m; m &= m - 1ull) {
    const uint32_t s = (uint32_t)__builtin_ctzll(m);
    if (!rt->tlasSlotVa[s] || rt->tlasLastBuildSeq[s] > d->retire_after_seq) continue;
    if (old && !sceneHasLocked(rt, ops, s, d->guest_va)) { g_execRtHold.not_in++; continue; }
    left |= 1ull << s;
  }
  return left;
}
static void holdLookLocked(ExecRt *rt) {
  const uint64_t w = MIN(xnProf3dFrame() / 30u, 511u);
  const uint32_t live = (uint32_t)((rtLiveBytesLocked(rt) + g_execRtHold.now_bytes) >> 20), kept = (uint32_t)((g_execRtHold.now_bytes + (1u << 20) - 1u) >> 20);
  if (live > rt->holdMb[w].live) rt->holdMb[w].live = live;
  if (kept > rt->holdMb[w].kept) rt->holdMb[w].kept = kept;
}
static void drainKeptLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t cur) {
  const uint64_t t0 = holdNs();
  const BOOL full = execRtDeferredCompactCapped(rt->totalDeferredBytes, rt->totalDeferredHeapBytes, execRtMaxDeferredCompactBytes(rt->maxBlasBytes)) != 0;
  NSMutableIndexSet *done = nil;
  for (NSUInteger i = 0; i < rt->deferredRetire.count; i++) {
    ExecRtDeferredAs *d = rt->deferredRetire[i];
    if (cur <= d->enqueue_ticket) continue;
    d->tlas_mask = scenesStillLocked(rt, ops, d, cur);
    if (d->tlas_mask) {
      if (d->kept || cur < d->enqueue_ticket + kRtDeferredRetireMaxTkt) continue;
      if (!full) {
        if (!d->told) {
          for (uint64_t m = d->tlas_mask; m; m &= m - 1ull) { ExecRtTlasRec *tr = rt->tlasMap[@(rt->tlasSlotVa[__builtin_ctzll(m)])]; if (tr) noteObjectLocked(rt, tr, d->guest_va, YES); }
          scenesKeptLocked(rt, d->tlas_mask, RSL_W_COMPACTED);
        }
        d->told = YES;
        continue;
      }
      const uint64_t size = MAX(d->bytes + d->heap_bytes, 1ull);
      if (g_execRtHold.now_bytes + size <= rt->holdCap && g_execRtHold.now < kHoldEntries) {   // the room for old copies is full, the one for kept objects is not: from now on it is one of those
        subBytesSafe(&rt->totalDeferredBytes, d->bytes); subBytesSafe(&rt->totalDeferredHeapBytes, d->heap_bytes);
        d->kept = size; d->frame = xnProf3dFrame();
        g_execRtHold.kept++; g_execRtHold.now++; g_execRtHold.now_bytes += size;
        if (g_execRtHold.now_bytes > g_execRtHold.max_bytes) g_execRtHold.max_bytes = g_execRtHold.now_bytes;
        continue;
      }
      holdLimitLocked(rt, ops, d->tlas_mask, d->guest_va, d->bytes + d->heap_bytes);   // compaction would stand still for ever
    }
    keptGoneLocked(rt, ops, d);
    if (!done) done = [NSMutableIndexSet indexSet];
    [done addIndex:i];
  }
  if (done) [rt->deferredRetire removeObjectsAtIndexes:done];
  g_execRtHold.ns_drain += holdNs() - t0; g_execRtHold.drains++;
}
int execRtSceneHold(const ExecRt *rt) { return rt && rt->sceneHold; }

// Per-TLAS-site topology invalidation for an existing BLAS AS that is being retired,
// replaced, evicted, invalidated, or compacted-swapped. Only TLASes that could possibly reference that
// BLAS AS (per execRtTlasAffectedByBlas) have their per-TLAS topo_gen bumped (and optionally their live
// GpuRtTable slot invalidated). Returns the number of TLAS records bumped.
static uint32_t markTlasTopoForBlasLocked(ExecRt *rt, const ExecRtOps *ops, uint32_t blasBirthSeq,
                                          uint32_t blasLu, BOOL invalSlots, uint64_t *outAffectedSlotMask, RslWhy why, uint64_t object) {
  // object: the guest address behind blasBirthSeq. why RSL_W_NONE: nothing is switched off because of it
  uint64_t ended = endedTicketLocked(rt, ops);
  uint64_t slotMask = 0ull;
  uint32_t bumped = 0u;
  for (ExecRtTlasRec *tr in [rt->tlasMap allValues]) {
    if (!tr->as) continue;
    BOOL completed = tlasCompletedForUseLocked(rt, tr, ended);
    if (execRtTlasAffectedByBlas(tr->last_build_seq, tr->last_tlas_seq, completed ? 1 : 0, blasBirthSeq, blasLu)) {
      tr->topo_gen++;
      bumped++;
      if (tr->slot < XN_RT_MAX_TLAS && rt->tlasSlotVa[tr->slot] == tr->guest_va) {
        slotMask |= (1ull << tr->slot);
        if (why != RSL_W_NONE) noteObjectLocked(rt, tr, object, why != RSL_W_OBJ_FREED);
      }
    }
  }
  for (uint32_t s = 0; s < XN_RT_MAX_TLAS; s++) {
    if (rt->tlasSlotVa[s] != 0ull && rt->tlasMap[@(rt->tlasSlotVa[s])] == nil) {
      slotMask |= (1ull << s);
    }
  }
  if ((invalSlots || outAffectedSlotMask) && rt->sceneHold && why != RSL_W_NONE) scenesKeptLocked(rt, slotMask, why);
  if (invalSlots && slotMask != 0ull && !rt->sceneHold) invalidateTlasSlotsMaskLocked(rt, ops, slotMask, why);
  if (outAffectedSlotMask) *outAffectedSlotMask = slotMask;
  return bumped;
}

// Per-TLAS-site topology bump for a brand-new (or bad-recovered) BLAS registration where
// no old MTLAccelerationStructure was retired. Only TLASes that previously had unresolved/missing instances
// (or in-flight TLASes in beside mode) need a full rebuild to un-mask newly resolved slots.
static uint32_t markTlasTopoForNewBlasLocked(ExecRt *rt, const ExecRtOps *ops) {
  uint64_t ended = endedTicketLocked(rt, ops);
  const GpuRtTable *tbl = rt->tableBuf ? (const GpuRtTable *)rt->tableBuf.contents : NULL;
  uint32_t bumped = 0u;
  for (ExecRtTlasRec *tr in [rt->tlasMap allValues]) {
    if (!tr->as) continue;
    BOOL completed = tlasCompletedLocked(rt, tr, ended);
    uint32_t gpuFlags = (tbl && tr->slot < XN_RT_MAX_TLAS && rt->tlasSlotVa[tr->slot] == tr->guest_va)
                            ? tbl->tlas[tr->slot].flags
                            : 0u;
    if (completed && (gpuFlags & (XN_RT_TLAS_VALID | 4u)) == XN_RT_TLAS_VALID) {
      tr->had_missing = NO;
    }
    if (execRtTlasAffectedByNewBlas(rt->only ? 1 : 0, completed ? 1 : 0, tr->had_missing ? 1 : 0, gpuFlags)) {
      tr->topo_gen++;
      bumped++;
    }
  }
  return bumped;
}

static uint32_t staticQCountLocked(const ExecRt *rt) {
  if (!rt->staticQCap) return 0u;
  return (rt->staticQTail - rt->staticQHead) & (rt->staticQCap - 1u);
}

static void staticQPushLocked(ExecRt *rt, RtStaticJob job) {
  NSNumber *key = @(job.blas_va);
  if ([rt->staticPendingSet containsObject:key]) return;
  uint32_t cnt = staticQCountLocked(rt);
  if (rt->staticQCap == 0u || cnt + 1u >= rt->staticQCap) {
    uint32_t newCap = rt->staticQCap ? (rt->staticQCap * 2u) : 256u;
    if (newCap > 65536u) return;
    RtStaticJob *nq = (RtStaticJob *)calloc(newCap, sizeof(RtStaticJob));
    if (!nq) return;
    for (uint32_t i = 0; i < cnt; i++) {
      nq[i] = rt->staticQ[(rt->staticQHead + i) & (rt->staticQCap - 1u)];
    }
    free(rt->staticQ);
    rt->staticQ = nq;
    rt->staticQHead = 0u;
    rt->staticQTail = cnt;
    rt->staticQCap = newCap;
  }
  rt->staticQ[rt->staticQTail] = job;
  rt->staticQTail = (rt->staticQTail + 1u) & (rt->staticQCap - 1u);
  [rt->staticPendingSet addObject:key];
}

static int staticQPopLocked(ExecRt *rt, RtStaticJob *out) {
  if (staticQCountLocked(rt) == 0u) return 0;
  *out = rt->staticQ[rt->staticQHead];
  rt->staticQHead = (rt->staticQHead + 1u) & (rt->staticQCap - 1u);
  [rt->staticPendingSet removeObject:@(out->blas_va)];
  return 1;
}

static void staticQRemoveRangeLocked(ExecRt *rt, uint64_t start, uint64_t end) {
  uint32_t cnt = staticQCountLocked(rt);
  if (!cnt) return;
  uint32_t mask = rt->staticQCap - 1u;
  uint32_t writePos = 0u;
  RtStaticJob *tmp = (RtStaticJob *)malloc((size_t)cnt * sizeof(RtStaticJob));
  if (!tmp) return;
  for (uint32_t i = 0; i < cnt; i++) {
    RtStaticJob j = rt->staticQ[(rt->staticQHead + i) & mask];
    if (j.blas_va >= start && j.blas_va < end) {
      [rt->staticPendingSet removeObject:@(j.blas_va)];
    } else {
      tmp[writePos++] = j;
    }
  }
  for (uint32_t i = 0; i < writePos; i++) rt->staticQ[i] = tmp[i];
  rt->staticQHead = 0u;
  rt->staticQTail = writePos;
  free(tmp);
}

// Tombstones a BLAS slot ONLY if it currently belongs to `va`. Never writes guest_va=0 (preserves probe chains).
static int blasHashTombstoneSlot(ExecRt *rt, const ExecRtOps *ops, uint32_t slot, uint64_t va, GpuRtBlasEntry *outEntry) {
  if (slot >= XN_RT_BLAS_HASH_SIZE) return 0;
  GpuRtBlasEntry *ht = rt->blasShadow;
  if (ht[slot].guest_va != va) return 0;
  ht[slot] = (GpuRtBlasEntry){ .guest_va = kRtTombstoneVa };
  RtBlasSlotAux zeroAux = {0};
  uint64_t auxOff = (uint64_t)slot * sizeof(RtBlasSlotAux);
  if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->slotAuxBuf, auxOff, &zeroAux, sizeof zeroAux);
  else if (rt->slotAuxBuf) ((RtBlasSlotAux *)rt->slotAuxBuf.contents)[slot] = zeroAux;
  if (outEntry) *outEntry = ht[slot];
  return 1;
}

// Compute effective LRU score for a BLAS record using GPU-stamped last_use, lu_floor, built_tlas_seq, and last_gen.
static inline uint64_t blasLruKeyLocked(const ExecRt *rt, const ExecRtBlasRec *rec) {
  uint32_t rawLu = 0u;
  if (rt->slotAuxBuf && rec->hash_slot < XN_RT_BLAS_HASH_SIZE) {
    rawLu = ((const RtBlasSlotAux *)rt->slotAuxBuf.contents)[rec->hash_slot].last_use;
  }
  uint32_t effSeq = execRtBlasEffectiveSeq(rawLu, rec->lu_floor, rec->built_tlas_seq);
  return ((uint64_t)effSeq << 32) | (rec->last_gen & 0xffffffffull);
}

// With mu held, count why a BLAS VA left the registry; with diag also remember it per VA, so a later
// RT_INST_MISSING instance sample can say whether its BLAS was never registered or dropped (and when).
static void diagNoteDropLocked(ExecRt *rt, uint64_t va, RtDropWhy why) {
  rt->statBlasDrop[why]++;
  if (rt->sceneHold) {
    ExecRtHoldStats *h = &g_execRtHold;
    const uint64_t f = xnProf3dFrame();
    if (f != h->frame) { h->frame = f; h->drops_now = 0; }
    if (++h->drops_now > h->drops_most) { h->drops_most = h->drops_now; h->drops_most_frame = f; }
  }
  if (!rt->diag) return;
  if (!rt->diagWhy) rt->diagWhy = [NSMutableDictionary new];
  if (rt->diagWhy.count >= 65536u) [rt->diagWhy removeAllObjects];
  rt->diagWhy[@(va & kRtVaMask)] = @((uint64_t)why | ((uint64_t)rt->tlasSeq << 8));
}

// Drop one cached BLAS (mu held): tombstone its slot, retire its Metal objects behind the GPU, forget the record.
static uint32_t dropCachedBlasLocked(ExecRt *rt, const ExecRtOps *ops, ExecRtBlasRec *vr, uint32_t rawLu,
                                     BOOL *wroteHash, uint64_t *invalSlotMask, RslWhy why) {
  uint32_t topo = 0u;
  // First which scenes are finished, then the last use: a scene that ends in between would otherwise pass for one that never named the object.
  (void)endedTicketLocked(rt, ops);
  rawLu = MAX(rawLu, lastUseLocked(rt, vr));
  uint32_t lu = (rawLu > vr->lu_floor) ? rawLu : vr->lu_floor; // respect in-place reuse lower bound
  uint32_t birthSeq = vr->as_birth_seq;

  GpuRtBlasEntry tomb = {0};
  if (blasHashTombstoneSlot(rt, ops, vr->hash_slot, vr->guest_va, &tomb)) {
    uint64_t off = (uint64_t)vr->hash_slot * sizeof(GpuRtBlasEntry);
    if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->blasHashBuf, off, &tomb, sizeof tomb);
    else ((GpuRtBlasEntry *)rt->blasHashBuf.contents)[vr->hash_slot] = tomb;
    *wroteHash = YES;
  }
  if (vr->as) {
    uint64_t affMask = 0ull;
    topo += markTlasTopoForBlasLocked(rt, ops, birthSeq, lu, NO, &affMask, why, vr->guest_va);
    if (!rt->sceneHold) *invalSlotMask |= affMask;   // else told as kept by the call above
    rtRetirePartLocked(rt, ops, birthSeq, lu, vr->guest_va, vr->as, vr->as_alloc_bytes, vr->as_lease);
    subBytesSafe(&rt->totalBlasBytes, vr->as_alloc_bytes);
    vr->as = nil;
    vr->as_lease = (XnRtHeapLease){0};
    vr->as_size = 0ull;
    vr->as_alloc_bytes = 0ull;
  } else if (!vr->is_bad) {
    topo += markTlasTopoForBlasLocked(rt, ops, birthSeq, lu, NO, NULL, RSL_W_NONE, 0ull);
  }
  if (vr->primPtrs) {
    rtRetirePartLocked(rt, ops, birthSeq, lu, vr->guest_va, vr->primPtrs, vr->prim_bytes, vr->prim_lease);
    subBytesSafe(&rt->totalBlasBytes, vr->prim_bytes);
    vr->primPtrs = nil;
    vr->prim_lease = (XnRtHeapLease){0};
    vr->prim_bytes = 0ull;
  }
  if (vr->vertsBuf) {
    rtRetirePartLocked(rt, ops, birthSeq, lu, vr->guest_va, vr->vertsBuf, vr->verts_bytes, vr->verts_lease);
    subBytesSafe(&rt->totalBlasBytes, vr->verts_bytes);
    vr->vertsBuf = nil;
    vr->verts_lease = (XnRtHeapLease){0};
    vr->verts_bytes = 0ull;
  }
  vr->compact_pending = NO;
  vr->compact_slot_p1 = 0u;
  diagNoteDropLocked(rt, vr->guest_va, why == RSL_W_OBJ_FREED ? kRtDropFreed : kRtDropEvict);
  [rt->blasMap removeObjectForKey:@(vr->guest_va)];
  return topo;
}

// The title never says that it is done with a BLAS: it writes another over its memory. Of two cached BLASes whose
// guest ranges overlap, the one built first is gone (mu held). Every other one may be named again by a later TLAS,
// and with XNATIVE_HW_RT=only nothing could rebuild it, since its guest nodes were never written.
static uint32_t dropOverwrittenFastLocked(ExecRt *rt, const ExecRtOps *ops, BOOL *wroteHash, uint64_t *invalSlotMask) {
  static XnRtRange *buf;   // mu held: one user
  static __unsafe_unretained ExecRtBlasRec **rec;
  static uint8_t *dead;
  static uint32_t cap;
  const uint32_t n = (uint32_t)rt->blasMap.count;
  if (n < 2u) return 0u;
  if (n > cap) {
    const uint32_t c = n + n / 2u;
    free(buf); free(rec); free(dead);
    buf = (XnRtRange *)malloc(2ull * c * sizeof *buf);
    rec = (__unsafe_unretained ExecRtBlasRec **)calloc(c, sizeof *rec);
    dead = (uint8_t *)malloc(c);
    cap = buf && rec && dead ? c : 0u;
    if (!cap) { free(buf); free(rec); free(dead); buf = NULL; rec = NULL; dead = NULL; return 0u; }
  }
  [rt->blasMap getObjects:rec andKeys:NULL count:n];
  for (uint32_t i = 0; i < n; i++) buf[i] = (XnRtRange){ rec[i]->guest_va, rec[i]->guest_span, rec[i]->last_gen, i, 0u };
  const XnRtRange *v = xnRtRangeSort(buf, buf + cap, n);
  if (!xnRtRangeDead(v, n, dead)) return 0u;
  NSMutableArray<ExecRtBlasRec *> *gone = [NSMutableArray new];   // held: dropping takes them out of the map
  for (uint32_t i = 0; i < n; i++) if (execRtLetGo(dead[i], rec[v[i].id]->copying)) [gone addObject:rec[v[i].id]];
  const RtBlasSlotAux *aux = rt->slotAuxBuf ? (const RtBlasSlotAux *)rt->slotAuxBuf.contents : NULL;
  uint32_t topo = 0u;
  for (ExecRtBlasRec *vr in gone) {
    const uint32_t rawLu = (aux && vr->hash_slot < XN_RT_BLAS_HASH_SIZE) ? aux[vr->hash_slot].last_use : 0u;
    topo += dropCachedBlasLocked(rt, ops, vr, rawLu, wroteHash, invalSlotMask, RSL_W_OVERWRITTEN);
    rt->statEvicted++;
    rt->statDeadDrops++;
  }
  return topo;
}
// Graduated 3-tier LRU eviction on exact physical Metal RT footprint (mu held).
// - Reclaims any GPU-completed deferredRetire oldAs objects and retired ticket bytes BEFORE evicting live BLASes.
// - Pass 0 (live + extra > effectiveBudget): evicts cold BLASes outside (128, 32) TLAS builds down to 85% budget.
// - Pass 1 (live + extra > 1.05x softCap): smoothly trims warm-unreferenced BLASes outside (24, 12) TLAS builds
//   down to 92% budget — NEVER evicts BLASes referenced in the current or in-flight TLASes!
// - Pass 2 (live + extra > 1.125x hardCap or count >= kRtMaxCachedBlas): emergency fallback down to 100% budget.
// How full the Mac's memory is, in percent: what can't be dropped (wired, compressed, the programs' own), as tools/bench/xn_bench.py counts it.
// 0 if unknown. Read at most every 100 ms (mu held).
static uint32_t rtMacUsedPct(uint64_t now) {
  static uint64_t at, size;
  static uint32_t pct;
  if (at && now - at < 100000000ull) return pct;
  at = now; pct = 0u;
  size_t len = sizeof size;
  if (!size && sysctlbyname("hw.memsize", &size, &len, NULL, 0) != 0) size = 0;
  vm_statistics64_data_t v;
  mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
  static mach_port_t host;
  if (!host) host = mach_host_self();
  if (!size || host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&v, &n) != KERN_SUCCESS) return 0u;
  const uint64_t own = v.internal_page_count > v.purgeable_count ? (uint64_t)v.internal_page_count - v.purgeable_count : 0ull;
  return pct = (uint32_t)((((uint64_t)v.wire_count + v.compressor_page_count + own) * (uint64_t)vm_page_size * 100ull) / size);
}
// What the title freed (exec_rt_freed.h, mu held). Reads the notes, marks their structures, and drops the marked ones that no scene named
// for a while. Every 32 scene builds, so that one look at all records serves all ranges. The title is ahead of this thread: work it submitted
// before the free, such as a copy of the structure, may still have to be encoded. So the wait counts from the reading of the note at the earliest.
static void dropFreedBlasesLocked(ExecRt *rt, const ExecRtOps *ops) {
  if (!rt->only || rt->tlasSeq - rt->freedSeq < EXEC_RT_FREED_EVERY) return;
  rt->freedSeq = rt->tlasSeq;
  uint32_t n = 0u, np = 0u;
  ExecRtFreedNote *note = execRtFreedTake(&rt->freed, &n), *page = NULL;
  void (^mark)(ExecRtBlasRec *, uint64_t) = ^(ExecRtBlasRec *rec, uint64_t seq) {
    if (!rec || !execRtFreedApplies(seq, rec->born) || rec->freed > rec->born) return;
    rec->freed = seq;
    rec->freed_at = rt->tlasSeq;
    if (!rec->freed_listed) [rt->freedRecs addObject:rec];   // else built again and freed again since the last reading
    rec->freed_listed = YES;
    rt->freedNote.marked++;
  };
  for (uint32_t i = 0; i < n; i++) {
    if (note[i].bytes) { rt->freedNote.ranges++; continue; }
    rt->freedNote.named++;
    mark(rt->blasMap[@(note[i].va & kRtVaMask)], note[i].seq);
  }
  if ((np = execRtFreedPages(note, n, &page)) != 0u)
    for (ExecRtBlasRec *rec in rt->blasMap.objectEnumerator) {
      const uint64_t seq = execRtFreedSeqAt(page, np, rec->guest_va);
      if (seq) mark(rec, seq);
    }
  free(page); free(note);
  if (!rt->freedRecs.count) return;

  const RtBlasSlotAux *aux = rt->slotAuxBuf ? (const RtBlasSlotAux *)rt->slotAuxBuf.contents : NULL;
  NSMutableArray<ExecRtBlasRec *> *left = [NSMutableArray new];
  uint32_t topo = 0u;
  BOOL wroteHash = NO;
  uint64_t slots = 0ull, bytes = 0ull;
  uint32_t most = EXEC_RT_FREED_AT_ONCE;   // the rest at the next reading: what an old scene may still use is held, and that room is small
  for (ExecRtBlasRec *rec in rt->freedRecs) {
    if (rt->blasMap[@(rec->guest_va)] != rec || rec->freed <= rec->born) { rec->freed_listed = NO; continue; }   // gone, or written again since
    const uint32_t raw = aux && rec->hash_slot < XN_RT_BLAS_HASH_SIZE ? aux[rec->hash_slot].last_use : 0u;
    if (most == 0u || bytes > rt->holdCap / 4u || rec->compact_pending || !execRtLetGo(execRtFreedMayDrop(rt->tlasSeq, MAX(rec->freed_at, execRtBlasEffectiveSeq(raw, rec->lu_floor, rec->built_tlas_seq))), rec->copying)) {
      [left addObject:rec];
      continue;
    }
    most--; bytes += rec->as_alloc_bytes + rec->as_lease.size + rec->prim_bytes + rec->prim_lease.size + rec->verts_bytes + rec->verts_lease.size;
    topo += dropCachedBlasLocked(rt, ops, rec, raw, &wroteHash, &slots, RSL_W_OBJ_FREED);
    rt->freedNote.dropped++;
  }
  rt->freedRecs = left;
  if (topo) rt->statTopoEvict++;
  if (wroteHash && ops && ops->barrier)
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
  if (slots != 0ull) invalidateTlasSlotsMaskLocked(rt, ops, slots, RSL_W_OBJ_FREED);
}

static void evictBlasIfNeededLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t extraBytes) {
  (void)endedTicketLocked(rt, ops);
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
  if (curTkt != 0ull) drainDeferredRetireLocked(rt, ops, curTkt);

  dropFreedBlasesLocked(rt, ops);

  uint32_t topoBumped = 0u;
  BOOL wroteHash = NO;
  uint64_t invalSlotMask = 0ull;
  // Only mode: past the budget the overwritten ones go first; what is left may still be in use and is kept up to
  // twice the budget. A scan needs new builds to find anything.
  uint64_t budget = rt->maxBlasBytes;
  if (rt->only) {
    if ((rtLiveBytesLocked(rt) + extraBytes > budget || rt->blasMap.count >= kRtMaxCachedBlas) &&
        rt->gen - rt->deadScanGen >= 64u) {
      rt->deadScanGen = rt->gen;
      const uint64_t t0 = holdNs();
      topoBumped += dropOverwrittenFastLocked(rt, ops, &wroteHash, &invalSlotMask);
      const uint64_t dt = holdNs() - t0;
      rt->keepNote.scans++; rt->keepNote.scanNs += dt;
      if (dt > rt->keepNote.scanMax) rt->keepNote.scanMax = dt;
      if (topoBumped > 0u) rt->statTopoEvict++;
      if (wroteHash && ops && ops->barrier)
        ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
      if (invalSlotMask != 0ull) invalidateTlasSlotsMaskLocked(rt, ops, invalSlotMask, RSL_W_OVERWRITTEN);
      topoBumped = 0u; wroteHash = NO; invalSlotMask = 0ull;
    }
    budget *= 2ull;
    const uint32_t mb = __atomic_load_n(&g_xn_rt_limit_mb, __ATOMIC_RELAXED);
    if (mb) budget = (uint64_t)mb << 20;
  }
  const uint32_t rule = rt->only ? __atomic_load_n(&g_xn_rt_evict_less, __ATOMIC_RELAXED) : 0u;
  const int less = rule != 0u;
  uint32_t usedPct = 0u;
  const uint64_t usual = budget;
  if (rule >= 2u) {
    const uint64_t have = rtLiveBytesLocked(rt) + extraBytes;
    if (have > budget - budget / 50ull) {   // below that no limit is near: no need to ask
      const uint64_t now = holdNs();
      usedPct = rtMacUsedPct(now);
      const uint32_t full = __atomic_load_n(&g_xn_rt_full_pct, __ATOMIC_RELAXED);
      // What was thrown out needs a moment to reach the Mac: a full Mac asks for the next round 250 ms later.
      const BOOL again = usedPct >= full && rt->keepFullNs && now - rt->keepFullNs < 250000000ull;
      if (usedPct >= full && !again) rt->keepFullNs = now;
      budget = execRtKeepLimit(budget, have, again ? 1u : usedPct, again ? 2u : full);
    }
  }

  // Snapshot eviction plan ONCE before retiring any victims so pendingRetireBytes cannot self-amplify.
  // Credit heap-pool slices already sitting in retire_q (bounded by total_heap_bytes) against Pass 0/1
  // while keeping raw physical rtLiveBytesLocked() for Pass 2 hardCap safety.
  uint64_t rawLive = rtLiveBytesLocked(rt);
  uint64_t poolPending = rt->heapPool.pending_free_bytes;
  if (poolPending > rt->heapPool.total_heap_bytes) poolPending = rt->heapPool.total_heap_bytes;
  ExecRtEvictPlan plan = (less ? execRtPlanEvictionLess : execRtPlanEviction)(budget, rt->pendingRetireBytes + poolPending);
  if (rule >= 2u && budget < usual + usual / 2ull && usedPct) { plan.pass0LivePin = 128u; plan.pass0BuildPin = 32u; }   // a full Mac: room matters more than what was used a while ago
  uint64_t liveBytes = (rawLive > poolPending) ? (rawLive - poolPending) : 0ull;
  BOOL triggeredByCount = (rt->blasMap.count >= kRtMaxCachedBlas);
  BOOL triggeredByBytes = (liveBytes + extraBytes > plan.effectiveBudget) || (rawLive + extraBytes > plan.hardCapBytes);
  if (!triggeredByCount && !triggeredByBytes) {
    return;
  }
  NSUInteger targetCount = (kRtMaxCachedBlas * 9u) / 10u;
  // Avoid O(N log N) re-sort on every BLAS build in a frame when below the next active tier threshold.
  if (!triggeredByCount && execRtEvictWait(rt->evictEmptyTier, rt->evictEmptySeq, rt->tlasSeq, less, rawLive, liveBytes, extraBytes, &plan)) return;
  const RtBlasSlotAux *auxArr = rt->slotAuxBuf ? (const RtBlasSlotAux *)rt->slotAuxBuf.contents : NULL;
  if (!triggeredByCount) {
    __block int found = 0;
    [rt->blasMap enumerateKeysAndObjectsUsingBlock:^(id key, ExecRtBlasRec *rec, BOOL *stop) {
      (void)key;
      const uint32_t rawLu = (auxArr && rec->hash_slot < XN_RT_BLAS_HASH_SIZE) ? auxArr[rec->hash_slot].last_use : 0u;
      if (execRtLetGo(!execRtEvictSkipCandidate(0, rec->is_bad ? 1 : 0, 0, rec->compact_pending ? 1 : 0, rt->tlasSeq, rawLu, rec->lu_floor, rec->built_tlas_seq, &plan), rec->copying)) { found = 1; *stop = YES; }
    }];
    if (execRtEvictNothing(0, found, liveBytes, extraBytes, &plan)) {
      rt->evictEmptyTier = 1u; rt->evictEmptySeq = rt->tlasSeq; rt->keepNote.nothing++;
      return;
    }
  }
  rt->keepNote.sorts++;
  NSArray<ExecRtBlasRec *> *all = [rt->blasMap allValues];
  uint64_t usedLately = 0ull;   // in the last 128 scene builds
  // Snapshot effective recency once under rt->mu so concurrent GPU atomic_fetch_max on slotAuxBuf cannot
  // break strict weak ordering during sort.
  for (ExecRtBlasRec *rec in all) {
    uint32_t rawLu = (auxArr && rec->hash_slot < XN_RT_BLAS_HASH_SIZE) ? auxArr[rec->hash_slot].last_use : 0u;
    rec->evict_sort_seq = execRtBlasEffectiveSeq(rawLu, rec->lu_floor, rec->built_tlas_seq);
    if (rt->tlasSeq - rec->evict_sort_seq <= 128u) usedLately += rec->as_alloc_bytes + rec->prim_bytes + rec->verts_bytes;
  }
  NSArray<ExecRtBlasRec *> *sorted = [all sortedArrayUsingComparator:^NSComparisonResult(ExecRtBlasRec *a, ExecRtBlasRec *b) {
    if (a->evict_sort_seq < b->evict_sort_seq) return NSOrderedAscending;
    if (a->evict_sort_seq > b->evict_sort_seq) return NSOrderedDescending;
    if (a->last_gen < b->last_gen) return NSOrderedAscending;
    if (a->last_gen > b->last_gen) return NSOrderedDescending;
    return NSOrderedSame;
  }];
  uint32_t evicted = 0u;
  uint32_t youngest = 0u;
  const uint64_t liveBefore = rtLiveBytesLocked(rt);

  // A pass that went through the whole list without reaching its target leaves only pinned ones, whether it dropped some or
  // not: the next builds of this frame would sort the same list again for nothing.
  BOOL spent = YES;
  for (int pass = 0; pass < 3; pass++) {
    uint64_t curRaw = rtLiveBytesLocked(rt);
    uint64_t curPend = rt->heapPool.pending_free_bytes;
    if (curPend > rt->heapPool.total_heap_bytes) curPend = rt->heapPool.total_heap_bytes;
    uint64_t curLive = (pass < 2 && curRaw > curPend) ? (curRaw - curPend) : curRaw;
    if (pass == 1) {
      if (spent) {
        rt->evictEmptyTier = 1u;
        rt->evictEmptySeq = rt->tlasSeq;
      }
      BOOL softOver = (rt->blasMap.count >= kRtMaxCachedBlas) ||
                      (curLive + extraBytes > plan.softCapBytes);
      if (!softOver) break;
    } else if (pass == 2) {
      if (spent) {
        rt->evictEmptyTier = 2u;
        rt->evictEmptySeq = rt->tlasSeq;
      }
      BOOL hardOver = (rt->blasMap.count >= kRtMaxCachedBlas) ||
                      (curRaw + extraBytes > plan.hardCapBytes);
      if (!hardOver) break;
    }
    uint64_t targetBytes = (pass == 0) ? plan.pass0Target
                         : ((pass == 1) ? plan.pass1Target : plan.pass2Target);
    spent = YES;
    for (ExecRtBlasRec *vr in sorted) {
      if (rt->blasMap[@(vr->guest_va)] != vr) continue; // already evicted in earlier pass
      curRaw = rtLiveBytesLocked(rt);
      curPend = rt->heapPool.pending_free_bytes;
      if (curPend > rt->heapPool.total_heap_bytes) curPend = rt->heapPool.total_heap_bytes;
      curLive = (curRaw > curPend) ? (curRaw - curPend) : 0ull;
      BOOL overCount = (pass == 0 && triggeredByCount) ? (rt->blasMap.count > targetCount)
                                                       : (rt->blasMap.count >= kRtMaxCachedBlas);
      BOOL overBytes = (triggeredByBytes || pass > 0) ? (curLive + extraBytes > targetBytes) : NO;
      if (!overCount && !overBytes) { spent = NO; break; }
      if (evicted >= 512u && curLive + extraBytes <= budget &&
          rt->blasMap.count < kRtMaxCachedBlas) { spent = NO; break; }
      uint32_t rawLu = (auxArr && vr->hash_slot < XN_RT_BLAS_HASH_SIZE) ? auxArr[vr->hash_slot].last_use : 0u;
      if (!execRtLetGo(!execRtEvictSkipCandidate(pass, vr->is_bad ? 1 : 0, overCount ? 1 : 0,
                                                 vr->compact_pending ? 1 : 0, rt->tlasSeq, rawLu,
                                                 vr->lu_floor, vr->built_tlas_seq, &plan), vr->copying)) {
        continue;
      }
      youngest = MAX(youngest, vr->evict_sort_seq);
      topoBumped += dropCachedBlasLocked(rt, ops, vr, rawLu, &wroteHash, &invalSlotMask, RSL_W_EVICTED);
      rt->statLiveEvicts++;
      evicted++;
      rt->statEvicted++;
      if (pass == 1) { rt->statPass1Evicts++; }
      else if (pass == 2) { rt->statPass2Evicts++; }
    }
  }
  if (topoBumped > 0u) {
    rt->statTopoEvict++;
  }
  if (evicted) { rt->keepNote.rounds++; rt->keepNote.objects += evicted; rt->keepNote.byCount += triggeredByCount ? 1u : 0u; }
  if (evicted)
    fprintf(stderr, "[RT_EVICT] f3d=%llu: %u objects thrown out, %.0f -> %.0f MiB of %.0f, %lu left; the youngest was last used %u scene builds ago; before, %.0f MiB were used in the last 128; the Mac's memory %u%% full\n", (unsigned long long)xnProf3dFrame(), evicted,
            (double)liveBefore / 1048576.0, (double)rtLiveBytesLocked(rt) / 1048576.0, (double)budget / 1048576.0, (unsigned long)rt->blasMap.count, rt->tlasSeq - youngest, (double)usedLately / 1048576.0, usedPct);
  if (wroteHash && ops && ops->barrier) {
    // Order tombstone Blits before any subsequent blasHashBuf/slotAuxBuf writes or Dispatch reads.
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
  }
  if (invalSlotMask != 0ull) {
    invalidateTlasSlotsMaskLocked(rt, ops, invalSlotMask, RSL_W_EVICTED);
  }
}

// Upsert BLAS entry into shadow hash table (mu held). On probe-window saturation, evicts oldest LRU entry.
static uint32_t blasHashUpsert(ExecRt *rt, const ExecRtOps *ops, uint64_t va, uint64_t resId,
                               uint64_t primPtrsGpu, uint64_t geomBasesGpu, uint32_t geomCount, uint32_t totalTris,
                               uint32_t flags, BOOL clearAux, GpuRtBlasEntry *outEntry) {
  GpuRtBlasEntry *ht = rt->blasShadow;
  uint32_t mask = XN_RT_BLAS_HASH_SIZE - 1u;
  uint32_t slot = (uint32_t)rtHashVa(va) & mask;
  uint32_t freeSlot = UINT32_MAX;
  for (uint32_t probe = 0; probe < 128u; probe++) {
    uint32_t idx = (slot + probe) & mask;
    if (ht[idx].guest_va == va) { freeSlot = idx; break; }
    if (ht[idx].guest_va == 0ull || ht[idx].guest_va == kRtTombstoneVa || !(ht[idx].flags & 1u)) {
      if (freeSlot == UINT32_MAX) freeSlot = idx;
      if (ht[idx].guest_va == 0ull) break;
    }
  }
  if (freeSlot == UINT32_MAX) {
    uint64_t oldestKey = UINT64_MAX;
    uint32_t victimIdx = slot;
    ExecRtBlasRec *victimRec = nil;
    for (uint32_t probe = 0; probe < 128u; probe++) {
      uint32_t idx = (slot + probe) & mask;
      uint64_t vva = ht[idx].guest_va;
      ExecRtBlasRec *vr = (vva >= 0x10000ull) ? rt->blasMap[@(vva)] : nil;
      uint64_t k = vr ? blasLruKeyLocked(rt, vr) : 0ull;
      if (k < oldestKey) { oldestKey = k; victimIdx = idx; victimRec = vr; }
    }
    if (victimRec) {
      BOOL retiredAs = (victimRec->as != nil);
      uint32_t vBirth = victimRec->as_birth_seq;
      const uint32_t usesAt = rt->usesAt;   // the caller may be in the middle of replacing another object
      uint32_t vLu = lastUseLocked(rt, victimRec);
      BOOL vWasBad = victimRec->is_bad;
      if (victimRec->as) rtRetirePartLocked(rt, ops, vBirth, vLu, victimRec->guest_va, victimRec->as, victimRec->as_alloc_bytes, victimRec->as_lease);
      if (victimRec->primPtrs) rtRetirePartLocked(rt, ops, vBirth, vLu, victimRec->guest_va, victimRec->primPtrs, victimRec->prim_bytes, victimRec->prim_lease);
      if (victimRec->vertsBuf) rtRetirePartLocked(rt, ops, vBirth, vLu, victimRec->guest_va, victimRec->vertsBuf, victimRec->verts_bytes, victimRec->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, victimRec->as_alloc_bytes + victimRec->prim_bytes + victimRec->verts_bytes);
      victimRec->as_lease = victimRec->prim_lease = victimRec->verts_lease = (XnRtHeapLease){0};
      victimRec->compact_pending = NO;
      victimRec->compact_slot_p1 = 0u;
      diagNoteDropLocked(rt, victimRec->guest_va, kRtDropEvict);
      [rt->blasMap removeObjectForKey:@(victimRec->guest_va)];
      if (retiredAs || !vWasBad) {
        if (markTlasTopoForBlasLocked(rt, ops, vBirth, vLu, retiredAs, NULL, RSL_W_HASH_FULL, victimRec->guest_va) > 0u) rt->statTopoEvict++;
      }
      rt->usesAt = usesAt;
    }
    freeSlot = victimIdx;
  }
  if (clearAux) {
    RtBlasSlotAux zeroAux = {0};
    uint64_t auxOff = (uint64_t)freeSlot * sizeof(RtBlasSlotAux);
    if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->slotAuxBuf, auxOff, &zeroAux, sizeof zeroAux);
    else if (rt->slotAuxBuf) ((RtBlasSlotAux *)rt->slotAuxBuf.contents)[freeSlot] = zeroAux;
  }

  GpuRtBlasEntry e = {
    .guest_va = va,
    .mtl_res_id = resId,
    .prim_ptrs_gpu = primPtrsGpu,
    .geom_bases_gpu = geomBasesGpu,
    .geom_count = geomCount,
    .total_tris = totalTris,
    .flags = flags,
    .indexed_tris = 0u
  };
  ht[freeSlot] = e;
  if (outEntry) *outEntry = e;
  return freeSlot;
}

static void invalidateBlasVa(ExecRt *rt, const ExecRtOps *ops, uint64_t dstVa, RtDropWhy why) {
  if (!dstVa) return;
  GpuRtBlasEntry tomb = {0};
  uint32_t slot = XN_RT_BLAS_HASH_SIZE;
  int cleared = 0;
  pthread_mutex_lock(&rt->mu);
  diagNoteDropLocked(rt, dstVa, why);
  [rt->badBlasSet removeObject:@(dstVa)];
  [rt->badRetryCount removeObjectForKey:@(dstVa)];
  ExecRtBlasRec *rec = rt->blasMap[@(dstVa)];
  if (rec) {
    slot = rec->hash_slot;
    uint32_t oldBirth = rec->as_birth_seq;
    (void)endedTicketLocked(rt, ops);
    uint32_t oldLu = lastUseLocked(rt, rec);
    BOOL wasBad = rec->is_bad;
    cleared = blasHashTombstoneSlot(rt, ops, slot, dstVa, &tomb);
    BOOL retiredAs = (rec->as != nil);
    if (rec->as) rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->as, rec->as_alloc_bytes, rec->as_lease);
    if (rec->primPtrs) rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->primPtrs, rec->prim_bytes, rec->prim_lease);
    if (rec->vertsBuf) rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
    subBytesSafe(&rt->totalBlasBytes, rec->as_alloc_bytes + rec->prim_bytes + rec->verts_bytes);
    rec->as_lease = rec->prim_lease = rec->verts_lease = (XnRtHeapLease){0};
    rec->compact_pending = NO;
    rec->compact_slot_p1 = 0u;
    [rt->blasMap removeObjectForKey:@(dstVa)];
    if (retiredAs || !wasBad) {
      if (markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, retiredAs, NULL, RSL_W_OBJ_DROPPED, dstVa) > 0u) rt->statTopoInval++;
    }
  }
  pthread_mutex_unlock(&rt->mu);
  if (cleared && slot < XN_RT_BLAS_HASH_SIZE) {
    uint64_t off = (uint64_t)slot * sizeof(GpuRtBlasEntry);
    if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->blasHashBuf, off, &tomb, sizeof tomb);
    else ((GpuRtBlasEntry *)rt->blasHashBuf.contents)[slot] = tomb;
  }
}

// Publish a lightweight permanently-bad BLAS sentinel (flags = 1|4) so rt_convert_instances
// falls back cleanly to SW without flooding missBuf with the same unbuildable BLAS every frame.
static void markBadBlasPermanentLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t bva) {
  NSNumber *key = @(bva);
  [rt->badBlasSet addObject:key];
  [rt->badRetryCount removeObjectForKey:key];
  ExecRtBlasRec *rec = rt->blasMap[key];
  BOOL existed = (rec != nil);
  BOOL wasBad = (rec != nil && rec->is_bad);
  uint32_t oldBirth = rec ? rec->as_birth_seq : 0u;
  if (rec) (void)endedTicketLocked(rt, ops);
  uint32_t oldLu = rec ? lastUseLocked(rt, rec) : 0u;
  BOOL retiredAs = NO;
  if (!rec) {
    rec = [ExecRtBlasRec new];
    rec->guest_va = bva;
    rt->blasMap[key] = rec;
  } else {
    if (rec->as) {
      retiredAs = YES;
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->as, rec->as_alloc_bytes, rec->as_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->as_alloc_bytes);
      rec->as = nil;
      rec->as_lease = (XnRtHeapLease){0};
      rec->as_size = 0ull;
      rec->as_alloc_bytes = 0ull;
    }
    if (rec->primPtrs) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->primPtrs, rec->prim_bytes, rec->prim_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->prim_bytes);
      rec->primPtrs = nil;
      rec->prim_lease = (XnRtHeapLease){0};
      rec->prim_bytes = 0ull;
    }
    if (rec->vertsBuf) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->verts_bytes);
      rec->vertsBuf = nil;
      rec->verts_lease = (XnRtHeapLease){0};
      rec->verts_bytes = 0ull;
    }
    rec->compact_pending = NO;
    rec->compact_slot_p1 = 0u;
    rec->compacted = NO;
  }
  rec->total_tris = 1u;
  rec->is_bad = YES;
  rec->last_gen = ++rt->gen; rec->born = execRtFreedBorn(&rt->freed);
  rec->guest_span = 0ull;
  rec->as_birth_seq = rt->tlasSeq;
  rec->lu_floor = 0u;
  GpuRtBlasEntry badEnt;
  uint32_t slot = blasHashUpsert(rt, ops, bva, 0ull, 0ull, 0ull, 1u, 1u, 1u | 4u, YES, &badEnt);
  rec->hash_slot = slot;
  uint64_t off = (uint64_t)slot * sizeof(GpuRtBlasEntry);
  if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->blasHashBuf, off, &badEnt, sizeof badEnt);
  else ((GpuRtBlasEntry *)rt->blasHashBuf.contents)[slot] = badEnt;
  if (existed && (!wasBad || retiredAs)) {
    if (markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, retiredAs, NULL, RSL_W_OBJ_BAD, bva) > 0u) rt->statTopoInval++;
  }
}

static void invalidateTlasVa(ExecRt *rt, const ExecRtOps *ops, uint64_t dstVa, RslWhy why) {
  if (!dstVa) return;
  uint32_t slot = XN_RT_MAX_TLAS;
  pthread_mutex_lock(&rt->mu);
  sceneLostLocked(rt, XN_RT_MAX_TLAS, dstVa, RSL_IS_OUT, why);
  ExecRtTlasRec *rec = rt->tlasMap[@(dstVa)];
  if (rec) {
    if (rec->slot < XN_RT_MAX_TLAS && rt->tlasSlotVa[rec->slot] == dstVa) {
      slot = rec->slot;
      rt->tlasSlotVa[slot] = 0ull;
    }
    rec->slot = XN_RT_MAX_TLAS;
    if (rec->as) {
      rtRetireAllocLocked(rt, ops, rec->as, rec->as_alloc_bytes);
      subBytesSafe(&rt->totalTlasBytes, rec->as_alloc_bytes);
      rec->as = nil;
      rec->as_size = 0ull;
      rec->as_alloc_bytes = 0ull;
    }
    if (rec->instMeta) {
      rtRetireAllocLocked(rt, ops, rec->instMeta, rec->meta_alloc_bytes);
      subBytesSafe(&rt->totalTlasBytes, rec->meta_alloc_bytes);
      rec->instMeta = nil;
      rec->meta_alloc_bytes = 0ull;
    }
    [rt->tlasMap removeObjectForKey:@(dstVa)];
  }
  pthread_mutex_unlock(&rt->mu);
  if (slot < XN_RT_MAX_TLAS) {
    GpuRtTlasEntry zeroT = {0};
    uint64_t off = offsetof(GpuRtTable, tlas) + (uint64_t)slot * sizeof(GpuRtTlasEntry);
    if (ops && ops->write_buf) tableEntry(rt, ops, slot, &zeroT);
    else memset((uint8_t *)rt->tableBuf.contents + off, 0, sizeof zeroT);
  }
}

// Allocate or reuse a TLAS slot (mu held), clearing any evicted victim's rec->slot.
static uint32_t allocTlasSlotLocked(ExecRt *rt, uint64_t dstVa) {
  uint32_t slot = XN_RT_MAX_TLAS;
  for (uint32_t i = 0; i < XN_RT_MAX_TLAS; i++) {
    if (rt->tlasSlotVa[i] == dstVa || rt->tlasSlotVa[i] == 0ull) { slot = i; break; }
  }
  if (slot == XN_RT_MAX_TLAS) {
    slot = (uint32_t)(rt->gen % XN_RT_MAX_TLAS);
    uint64_t oldVa = rt->tlasSlotVa[slot];
    if (oldVa && oldVa != dstVa) {
      ExecRtTlasRec *victim = rt->tlasMap[@(oldVa)];
      if (victim && victim->slot == slot) victim->slot = XN_RT_MAX_TLAS;
      sceneLostLocked(rt, XN_RT_MAX_TLAS, oldVa, RSL_IS_OUT, RSL_W_SLOT_TAKEN);
    }
  }
  rt->tlasSlotVa[slot] = dstVa;
  return slot;
}

static void ensureStandInBuilt(ExecRt *rt, const ExecRtOps *ops) {
  if (!rt->spots || rt->standInBuilt || !__atomic_load_n(&g_xn_rt_places, __ATOMIC_RELAXED)) return;
  static const float points[9] = {0, 0, 0, 0.1f, 0, 0, 0, 0.1f, 0};
  if (!rt->standInPoints) rt->standInPoints = [rt->device newBufferWithBytes:points length:sizeof points options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
  if (!rt->standInPoints) return;
  MTL4AccelerationStructureTriangleGeometryDescriptor *td = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
  td.vertexFormat = MTLAttributeFormatFloat3;
  td.vertexStride = 12u;
  td.vertexBuffer = MTL4BufferRangeMake(rt->standInPoints.gpuAddress, sizeof points);
  td.triangleCount = 1u;
  MTL4PrimitiveAccelerationStructureDescriptor *desc = [MTL4PrimitiveAccelerationStructureDescriptor new];
  desc.geometryDescriptors = @[td];
  const MTLAccelerationStructureSizes sizes = [rt->device accelerationStructureSizesWithDescriptor:desc];
  if (!sizes.accelerationStructureSize || !(rt->standIn = [rt->device newAccelerationStructureWithSize:sizes.accelerationStructureSize])) return;
  ops->add_resident(ops->ctx, rt->standInPoints);
  ops->add_resident(ops->ctx, rt->standIn);
  const uint64_t len = sizes.buildScratchBufferSize, at = len ? ops->alloc_scratch(ops->ctx, len) : 0ull;
  [ops->need_stage(ops->ctx, MTLStageAccelerationStructure) buildAccelerationStructure:rt->standIn descriptor:desc scratchBuffer:MTL4BufferRangeMake(at, len)];
  ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure | MTLStageDispatch, NO);
  rt->standInBuilt = YES;
}

static void ensureDummyBlasBuilt(ExecRt *rt, const ExecRtOps *ops) {
  ensureStandInBuilt(rt, ops);
  if (!rt->dummyBlas || rt->dummyBlasBuilt) return;
  MTL4AccelerationStructureTriangleGeometryDescriptor *td =
      [MTL4AccelerationStructureTriangleGeometryDescriptor new];
  td.vertexFormat = MTLAttributeFormatFloat3;
  td.vertexStride = 12u;
  td.vertexBuffer = MTL4BufferRangeMake(rt->tableBuf.gpuAddress, 64ull);
  td.triangleCount = 0u;
  MTL4PrimitiveAccelerationStructureDescriptor *desc = [MTL4PrimitiveAccelerationStructureDescriptor new];
  desc.geometryDescriptors = @[td];
  MTLAccelerationStructureSizes sizes = [rt->device accelerationStructureSizesWithDescriptor:desc];
  uint64_t sLen = sizes.buildScratchBufferSize;
  uint64_t sGpu = sLen ? ops->alloc_scratch(ops->ctx, sLen) : 0ull;
  id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
  [enc buildAccelerationStructure:rt->dummyBlas descriptor:desc scratchBuffer:MTL4BufferRangeMake(sGpu, sLen)];
  ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure | MTLStageDispatch, NO);
  rt->dummyBlasBuilt = YES;
}

// The compiler's weak xnHwRtEnv hook stays unset. Runtime AS selection
// must not change the compiler fingerprint or invalidate specialized stages.
// precedence --hw-rt (including off) > XNATIVE_HW_RT (0|off|beside|1|only) > built-in default "only".
static XnHwRtMode cliMode;
static int cliSet;
static XnHwRtMode envMode;
static pthread_once_t envOnce = PTHREAD_ONCE_INIT;
static void readRtMode(void) { envMode = xnParseHwRt(xnProdOr(getenv("XNATIVE_HW_RT"), XN_PROD_HW_RT)); }

void xnSetHwRtMode(XnHwRtMode mode) { cliMode = mode; cliSet = 1; }
XnHwRtMode xnHwRtMode(void) {
  if (cliSet) return cliMode;
  pthread_once(&envOnce, readRtMode);
  return envMode;
}

// Trace data is a suffix of the resident table, never allocated when
// tracing is off. Read only after the last ticket has retired.
typedef struct {
  uint32_t direct, rehydrate, rejected, extracted;
  uint32_t errIndex, errPosition, errUnsupported, pad; // rt_finish_direct: error bits of rejected direct jobs
} RtTrace;

ExecRt *execRtCreate(id<MTLDevice> device, Mem *mem, XnLedger *ledger, uintptr_t owner,
                     id<MTLComputePipelineState> psoConvertInst,
                     id<MTLComputePipelineState> psoExtractBlas, BOOL includeVertices) {
  ExecRt *rt = (ExecRt *)calloc(1, sizeof *rt);
  if (!rt) return NULL;
  pthread_mutex_init(&rt->mu, NULL);
  pthread_mutex_init(&rt->freed.mu, NULL);
  rt->freedRecs = [NSMutableArray new];
  rt->device = device;
  rt->mem = mem;
  rt->psoConvertInst = psoConvertInst;
  rt->psoExtractBlas = psoExtractBlas;
  rt->includeVertices = includeVertices;
  rt->blasMap = [NSMutableDictionary new];
  rt->tlasMap = [NSMutableDictionary new];
  rt->staticPendingSet = [NSMutableSet new];
  rt->badBlasSet = [NSMutableSet new];
  rt->badRetryCount = [NSMutableDictionary new];
  rt->deferredRetire = [NSMutableArray new];

  XnHwRtMode want = xnHwRtMode();
  rt->only = want == XN_HW_RT_ONLY;
  // XNATIVE_HW_RT_DIAG=1 adds the [HW_RT_DIAG] TLAS coverage breakdown.
  const char *dg = getenv("XNATIVE_HW_RT_DIAG");
  rt->diag = dg && *dg && atoi(dg) > 0;
  { const char *pl = getenv("XNATIVE_RT_PLACES"); if (pl && *pl) g_xn_rt_places = atoi(pl) > 0; }
  g_xn_rt_off = xnLookStart("XNATIVE_RT_OFF");
  { const char *rh = getenv("XNATIVE_RT_HEALTH"); if (rh && *rh) g_xn_rt_health = atoi(rh) > 0; }
  { const char *el = getenv("XNATIVE_RT_EVICT_LESS"); if (el && *el) g_xn_rt_evict_less = (uint32_t)MIN(MAX(atoi(el), 0), 2); }
  const char *bmb = getenv("XNATIVE_HW_RT_BUDGET_MB");
  uint64_t defBudgetMb = execRtDefaultBudgetMb(device ? (uint64_t)[device recommendedMaxWorkingSetSize] : 0ull);
  uint64_t budgetMb = (bmb && *bmb && atoi(bmb) > 0) ? (uint64_t)atoi(bmb) : defBudgetMb;
  if (budgetMb < 16ull) budgetMb = 16ull;
  if (budgetMb > 8192ull) budgetMb = 8192ull;
  rt->maxBlasBytes = budgetMb << 20;
  const char *hold = getenv("XNATIVE_RT_SCENE_HOLD"), *holdMb = getenv("XNATIVE_RT_HOLD_MB"), *plant = getenv("XNATIVE_RT_HOLD_PLANT");
  rt->sceneHold = !hold || !*hold || atoi(hold) > 0;   // on by default; 0: such scenes go dark until their next build
  rt->holdPoison = getenv("XNATIVE_RT_HOLD_POISON") != NULL;
  rt->holdPlant = !plant ? 0 : !strcmp(plant, "list") ? kHoldPlantList : !strcmp(plant, "early") ? kHoldPlantEarly : !strcmp(plant, "nolist") ? kHoldPlantNoList : 0;
  rt->holdCap = holdMb && *holdMb ? (uint64_t)atoi(holdMb) << 20 : MAX(rt->maxBlasBytes >> 3, 32ull << 20);
  g_execRtHold = (ExecRtHoldStats){0};
  if (rt->sceneHold) fprintf(stderr, "[RT_HOLD] on: ray scenes stay on when an object goes away; at most %.0f MiB kept\n", (double)rt->holdCap / 1048576.0);
  rt->compactPct = execRtCompactPctVal(getenv("XNATIVE_HW_RT_COMPACT_PCT"));
  rt->compactInterval = execRtCompactIntervalVal(getenv("XNATIVE_HW_RT_COMPACT_INTERVAL"));
  rt->heapPoolEnabled = execRtHeapPoolEnabledVal(getenv("XNATIVE_HW_RT_HEAP_POOL")) != 0;
  xnRtHeapPoolInit(&rt->heapPool);
  rt->enabled = (want > 0 && device && [device supportsRaytracing] && psoConvertInst && psoExtractBlas) ? 1 : 0;

  if (!rt->enabled) {
    if (want > 0) fprintf(stderr, "[HW_RT] disabled (supportsRaytracing=%d)\n", device ? (int)[device supportsRaytracing] : 0);
    return rt;
  }

  MTLResourceOptions opts = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
  MTLCompileOptions *directOptions = [MTLCompileOptions new];
  directOptions.mathMode = MTLMathModeSafe;
  NSError *error = nil;
  NSString *source = @(exec_rt_direct);
  if (rt->only) source = [source stringByAppendingString:@(exec_rt_instances)];
  id<MTLLibrary> directLib = [device newLibraryWithSource:source options:directOptions error:&error];
  if (directLib) {
    rt->psoDirect = [device newComputePipelineStateWithFunction:[directLib newFunctionWithName:@"rt_decode_direct"] error:&error];
    rt->psoRehydrate = [device newComputePipelineStateWithFunction:[directLib newFunctionWithName:@"rt_decode_rehydrate"] error:&error];
    rt->psoFinish = [device newComputePipelineStateWithFunction:[directLib newFunctionWithName:@"rt_finish_direct"] error:&error];
  }
  if (rt->only && directLib) {
    rt->psoConvertInst = [device newComputePipelineStateWithFunction:[directLib newFunctionWithName:@"rt_registry_instances"] error:&error];
  }
  { MTLCompileOptions *so = [MTLCompileOptions new]; so.mathMode = MTLMathModeSafe; so.preprocessorMacros = @{@"RT_WOKE": @1};   // RT_OFF: the same text with the marks and lists
    id<MTLLibrary> sl = [device newLibraryWithSource:source options:so error:&error];
    if (sl) for (int k = 0; k < 2; k++) rt->psoWoke[k] = [device newComputePipelineStateWithFunction:[sl newFunctionWithName:k ? @"rt_decode_rehydrate" : @"rt_decode_direct"] error:&error];
    if (sl) rt->psoLend = [device newComputePipelineStateWithFunction:[sl newFunctionWithName:@"rt_off_lend"] error:&error];
    if (sl) rt->psoHeal = [device newComputePipelineStateWithFunction:[sl newFunctionWithName:@"rt_off_heal"] error:&error];
    rt->wokeBuf = [device newBufferWithLength:16u + 16u * XN_RT_BLAS_HASH_SIZE options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!rt->psoWoke[0] || !rt->psoWoke[1] || !rt->psoLend || !rt->psoHeal || !rt->wokeBuf) { fprintf(stderr, "[RT_OFF] cannot run: %s\n", error.localizedDescription.UTF8String ?: "?"); rt->psoWoke[0] = nil; }
    else { memset(rt->wokeBuf.contents, 0, rt->wokeBuf.length); ((uint32_t *)rt->wokeBuf.contents)[3] = UINT32_MAX; atomic_store(&g_xn_rt_off_words, (const uint32_t *)rt->wokeBuf.contents); } }
  if (rt->only && (!rt->psoDirect || !rt->psoRehydrate || !rt->psoConvertInst || !rt->psoFinish)) {
    fprintf(stderr, "[RT] cannot initialize only mode: %s\n", error.description.UTF8String);
    rt->enabled = 0;
    return rt;
  }
  if (rt->only) rt->scenes = (RslLog *)calloc(1, sizeof *rt->scenes);
  if (rt->only) {
    id<MTLBuffer> lost = [device newBufferWithLength:16 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (lost && (rt->spots = (RtPlaces *)calloc(1, sizeof *rt->spots))) { memset(lost.contents, 0, 16); rt->spots->lost = lost; }
  }
  const char *places = getenv("XNATIVE_RT_PLACES_LOG");
  if (rt->only && places && atoi(places) > 0 && (rt->places = (RplLog *)calloc(1, sizeof *rt->places))) {
    rt->places->q = dispatch_queue_create("rt places log", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    fprintf(stderr, "[RT_PLACES] on: scenes with %d or more objects\n", RPL_MIN);
  }
  rt->statsSuffix = rt->diag;
  rt->tableBuf = [device newBufferWithLength:sizeof(GpuRtTable) + (rt->statsSuffix ? sizeof(RtTrace) : 0) options:opts];
  rt->blasHashBuf = [device newBufferWithLength:(NSUInteger)XN_RT_BLAS_HASH_SIZE * sizeof(GpuRtBlasEntry) options:opts];
  rt->slotAuxBuf = [device newBufferWithLength:(NSUInteger)XN_RT_BLAS_HASH_SIZE * sizeof(RtBlasSlotAux) options:opts];
  rt->compactSizeBuf = [device newBufferWithLength:(NSUInteger)kRtCompactSlots * sizeof(uint64_t) options:opts];
  rt->blasShadow = (GpuRtBlasEntry *)calloc(XN_RT_BLAS_HASH_SIZE, sizeof(GpuRtBlasEntry));
  BOOL missOk = YES;
  for (uint32_t r = 0; r < kRtMissRings; r++) {
    rt->missBuf[r] = [device newBufferWithLength:sizeof(RtMissBuf) options:opts];
    rt->missDrained[r] = YES;
    if (!rt->missBuf[r]) { missOk = NO; break; }
    memset(rt->missBuf[r].contents, 0, sizeof(RtMissBuf));
  }
  if (!rt->tableBuf || !rt->blasHashBuf || !rt->slotAuxBuf || !rt->compactSizeBuf || !rt->blasShadow || !missOk) {
    free(rt->blasShadow); rt->blasShadow = NULL;
    rt->enabled = 0;
    return rt;
  }
  memset(rt->tableBuf.contents, 0, rt->tableBuf.length);
  memset(rt->blasHashBuf.contents, 0, (size_t)XN_RT_BLAS_HASH_SIZE * sizeof(GpuRtBlasEntry));
  memset(rt->slotAuxBuf.contents, 0, (size_t)XN_RT_BLAS_HASH_SIZE * sizeof(RtBlasSlotAux));
  memset(rt->compactSizeBuf.contents, 0, (size_t)kRtCompactSlots * sizeof(uint64_t));
  GpuRtTable *tab = (GpuRtTable *)rt->tableBuf.contents;
  tab->enabled = 1u;
  tab->blas_hash_gpu = rt->blasHashBuf.gpuAddress;

  // Allocate shared 0-triangle dummy BLAS for masked/empty TLAS instance slots.
  MTL4AccelerationStructureTriangleGeometryDescriptor *td =
      [MTL4AccelerationStructureTriangleGeometryDescriptor new];
  td.vertexFormat = MTLAttributeFormatFloat3;
  td.vertexStride = 12u;
  td.vertexBuffer = MTL4BufferRangeMake(rt->tableBuf.gpuAddress, 64ull);
  td.triangleCount = 0u;
  MTL4PrimitiveAccelerationStructureDescriptor *dd = [MTL4PrimitiveAccelerationStructureDescriptor new];
  dd.geometryDescriptors = @[td];
  MTLAccelerationStructureSizes ds = [device accelerationStructureSizesWithDescriptor:dd];
  if (ds.accelerationStructureSize > 0u) {
    rt->dummyBlas = [device newAccelerationStructureWithSize:ds.accelerationStructureSize];
  }
  if (!rt->dummyBlas) {
    free(rt->blasShadow); rt->blasShadow = NULL;
    rt->tableBuf = nil; rt->blasHashBuf = nil; rt->slotAuxBuf = nil; rt->compactSizeBuf = nil;
    for (uint32_t r = 0; r < kRtMissRings; r++) rt->missBuf[r] = nil;
    rt->enabled = 0;
    return rt;
  }
  rt->fixedRtBytes =
      rtAllocBytes(rt->tableBuf, rt->tableBuf.length) +
      rtAllocBytes(rt->blasHashBuf, rt->blasHashBuf.length) +
      rtAllocBytes(rt->slotAuxBuf, rt->slotAuxBuf.length) +
      rtAllocBytes(rt->compactSizeBuf, rt->compactSizeBuf.length) +
      rtAllocBytes(rt->dummyBlas, ds.accelerationStructureSize);
  for (uint32_t r = 0; r < kRtMissRings; r++) {
    rt->fixedRtBytes += rtAllocBytes(rt->missBuf[r], rt->missBuf[r].length);
  }
  if (ledger) {
    xnLedgerAddMtl(ledger, rt->tableBuf, XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
    xnLedgerAddMtl(ledger, rt->blasHashBuf, XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
    xnLedgerAddMtl(ledger, rt->slotAuxBuf, XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
    xnLedgerAddMtl(ledger, rt->compactSizeBuf, XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
    xnLedgerAddMtl(ledger, rt->dummyBlas, XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
    for (uint32_t r = 0; r < kRtMissRings; r++) xnLedgerAddMtl(ledger, rt->missBuf[r], XN_LEDGER_RAY_TRACING, XN_LEDGER_AUTO_BYTES, owner);
  }
  const int vmode = execRtBlasVertsMode(rt->includeVertices ? 1 : 0, 0);
  fprintf(stderr, "[HW_RT] R86-67B finishOverlap=1 tlasRefitWide=%d tlasCapBucket=%d fastTrace=%d | R86-77B vertsMode=%s | W7-C budget=%lluMiB maxBlas=%lu compactPct=%u%% compactInt=%u | W16-D heapPool=%d\n",
          execRtTlasRefitWide(), execRtTlasCapBucket(),
          execRtFastTraceMode(),
          vmode == EXEC_RT_VERTS_OUT_OF_LINE ? "out-of-line" : "off",
          (unsigned long long)(rt->maxBlasBytes >> 20), (unsigned long)kRtMaxCachedBlas,
          rt->compactPct, rt->compactInterval, (int)rt->heapPoolEnabled);
  if (rt->diag)
    fprintf(stderr, "[HW_RT_DIAG] only=%d diag=%d shadowMask=0x%x\n", (int)rt->only, rt->diag, (unsigned)RT_DIAG_SHADOW_MASK);
  return rt;
}

static void diagPrintTotalsLocked(ExecRt *rt, const char *tag);
static void rthDrainLocked(ExecRt *rt, uint64_t ended);   // RT_HEALTH
static void rthSayLocked(ExecRt *rt, const char *when);

void execRtSummary(ExecRt *rt) {
  if (g_rt_whole_did) fprintf(stderr, "[RT_WHOLE] %llu compacting copies of objects the title may update were made whole\n", (unsigned long long)g_rt_whole_did);
  if (g_rt_off_did[0]) {
    const uint32_t *w = rt->wokeBuf.contents;
    fprintf(stderr, "[RT_OFF] trees built without empty triangles %llu, updated %llu times; places lent to triangles that lived again %u, most at once %u, fewest empty places left over then %d; WITHOUT A PLACE %u (objects built as before since then %llu); built anew because half the reserve was lent %llu, steady and at least a quarter empty, so built without %llu; not steady %llu; updates of trees with all their triangles that ran as without RT_OFF %llu\n",
      (unsigned long long)g_rt_off_did[0], (unsigned long long)g_rt_off_did[1], w[0], w[2], (int)w[3], w[1], (unsigned long long)rt->offLate, (unsigned long long)rt->wokeBuilds, (unsigned long long)rt->offBuilds, (unsigned long long)rt->offRestless, (unsigned long long)g_rt_off_plain);
  }
  if (rt && (rt->healed || rt->healFailed || rt->healLost)) fprintf(stderr, "[RT_OFF] objects built once more after their last update, because triangles were missing: %llu; not possible %llu\n", (unsigned long long)rt->healed, (unsigned long long)rt->healFailed);
  if (g_xn_rt_off_slim) for (int z = 0; z < 6; z++) fprintf(stderr, "[RT_OFF] built without, size %d (from %u triangles): %llu objects, %llu triangles, %llu left out\n", z, z ? 2048u << z : 0u, (unsigned long long)g_rt_off_size[z].n, (unsigned long long)g_rt_off_size[z].tris, (unsigned long long)g_rt_off_size[z].out);
  if (!rt) return;
  pthread_mutex_lock(&rt->mu);
  if (rt->healthPending) {   // RT_HEALTH: the GPU has ended everything by now, so every look can be read. Said once, and again only if something was counted since
    rthDrainLocked(rt, UINT64_MAX);
    const uint64_t sum = rt->health.builds + rt->health.updates + rt->health.checked + rt->health.looks + 1u;
    if (rt->healthSaidAt != sum) { rt->healthSaidAt = sum; rthSayLocked(rt, "at the end"); }
  }
  if (rt->sceneHold) {
    const ExecRtHoldStats *h = &g_execRtHold;
    fprintf(stderr, "[RT_HOLD] kept %llu parts, now %llu of %.1f MiB, at most %.1f MiB, longest %llu frames; limit reached %llu times, scenes off %llu; "
                    "lists read %llu, not in the scene %llu; old copies after getting smaller let go %llu; most objects dropped in one frame %llu (frame %llu); %.2f us per change (%llu), %.2f us per look (%llu)\n",
            (unsigned long long)h->kept, (unsigned long long)h->now, (double)h->now_bytes / 1048576.0, (double)h->max_bytes / 1048576.0,
            (unsigned long long)h->longest_frames, (unsigned long long)h->limit_hits, (unsigned long long)h->scenes_off, (unsigned long long)h->lists,
            (unsigned long long)h->not_in, (unsigned long long)h->smaller_gone, (unsigned long long)h->drops_most, (unsigned long long)h->drops_most_frame, h->changes ? (double)h->ns_change / 1e3 / (double)h->changes : 0.0, (unsigned long long)h->changes,
            h->drains ? (double)h->ns_drain / 1e3 / (double)h->drains : 0.0, (unsigned long long)h->drains);
    // For what an arrival needs, take the four entries from its frame on.
    fprintf(stderr, "[RT_HOLD] MiB for rays, all+kept, the most in 30 frames, by first frame:");
    for (uint32_t w = 0; w < 512u; w++) if (rt->holdMb[w].live) fprintf(stderr, " %u:%u+%u", w * 30u, rt->holdMb[w].live - MIN(rt->holdMb[w].kept, rt->holdMb[w].live), rt->holdMb[w].kept);
    fputc('\n', stderr);
  }
  if (rt->enabled && rt->diag) {
    diagPrintTotalsLocked(rt, rt->only ? "exit" : "exit(beside: no instance verdicts)");
    fprintf(stderr, "[HW_RT_DIAG] exit: tlas builds=%llu refits=%llu\n",
            (unsigned long long)rt->statTlasBuilds, (unsigned long long)rt->statTlasRefits);
    // full guest builds that stayed builds, and their guest flags (the TLAS refit-wide lever's reach).
    const uint64_t *m = rt->statTlasMiss;
    char fl[512];
    int at = 0;
    for (uint32_t f = 0; f < 64u && at < (int)sizeof fl - 24; f++)
      if (rt->statTlasMissFlags[f])
        at += snprintf(fl + at, sizeof fl - (size_t)at, " 0x%02x:%llu", f, (unsigned long long)rt->statTlasMissFlags[f]);
    fl[at] = 0;
    fprintf(stderr, "[HW_RT_DIAG] exit: tlas full builds noPrior=%llu ineligible=%llu flagsChanged=%llu count=%llu "
                    "age=%llu topo=%llu wide=%d byFlags:%s finish overlap=%llu serial=%llu\n",
            (unsigned long long)m[kRtTlasMissNoPrior], (unsigned long long)m[kRtTlasMissFlags],
            (unsigned long long)m[kRtTlasMissFlagsChanged], (unsigned long long)m[kRtTlasMissCount],
            (unsigned long long)m[kRtTlasMissAge], (unsigned long long)m[kRtTlasMissTopo],
            execRtTlasRefitWide(), at ? fl : " none",
            (unsigned long long)rt->statFinishOverlap, (unsigned long long)rt->statFinishSerial);
    fprintf(stderr, "[HW_RT_DIAG] exit: topoWhy(compact=%llu new=%llu realloc=%llu evict=%llu inval=%llu) "
                    "compactSkippedBudget=%llu compactDeferredBatch=%llu compacted=%llu copyCompDir=%llu "
                    "blasMem=%.1f/%.1fMiB(tlas=%.1f def=%.1f ret=%.1f fix=%.1f) cached=%lu/%lu overwritten=%llu evictedLive=%llu pass1Evict=%llu pass2Evict=%llu "
                    "heaps(stg=%u/%.1fMiB, cmp=%u/%.1fMiB, fallbacks=%llu, freed=%llu) trims=%llu(saved=%.1fMiB)\n",
            (unsigned long long)rt->statTopoCompact, (unsigned long long)rt->statTopoNew,
            (unsigned long long)rt->statTopoRealloc, (unsigned long long)rt->statTopoEvict,
            (unsigned long long)rt->statTopoInval,
            (unsigned long long)rt->statCompactSkippedBudget,
            (unsigned long long)rt->statCompactDeferredBatch,
            (unsigned long long)rt->statCompacted,
            (unsigned long long)rt->statCopyCompactDirect,
            (double)rtLiveBytesLocked(rt) / (1024.0 * 1024.0),
            (double)rt->maxBlasBytes / (1024.0 * 1024.0),
            (double)rt->totalTlasBytes / (1024.0 * 1024.0),
            (double)(rt->totalDeferredBytes + rt->totalDeferredHeapBytes) / (1024.0 * 1024.0),
            (double)rt->pendingRetireBytes / (1024.0 * 1024.0),
            (double)rt->fixedRtBytes / (1024.0 * 1024.0),
            (unsigned long)rt->blasMap.count, (unsigned long)kRtMaxCachedBlas,
            (unsigned long long)rt->statDeadDrops, (unsigned long long)rt->statLiveEvicts,
            (unsigned long long)rt->statPass1Evicts,
            (unsigned long long)rt->statPass2Evicts,
            rt->heapPool.stg_slabs, (double)rt->heapPool.stg_bytes / (1024.0 * 1024.0),
            rt->heapPool.cmp_slabs, (double)rt->heapPool.cmp_bytes / (1024.0 * 1024.0),
            (unsigned long long)rt->heapPool.stat_fallbacks,
            (unsigned long long)rt->heapPool.stat_freed_slabs,
            (unsigned long long)rt->statTrimCount,
            (double)rt->statTrimSavedBytes / (1024.0 * 1024.0));
  } else if (rt->enabled && (rt->heapPool.stat_created_slabs > 0ull || rt->statTrimCount > 0ull)) {
    fprintf(stderr, "[HW_RT] exit: heaps(stg=%u/%.1fMiB, cmp=%u/%.1fMiB, fallbacks=%llu, freed=%llu) trims=%llu(saved=%.1fMiB)\n",
            rt->heapPool.stg_slabs, (double)rt->heapPool.stg_bytes / (1024.0 * 1024.0),
            rt->heapPool.cmp_slabs, (double)rt->heapPool.cmp_bytes / (1024.0 * 1024.0),
            (unsigned long long)rt->heapPool.stat_fallbacks,
            (unsigned long long)rt->heapPool.stat_freed_slabs,
            (unsigned long long)rt->statTrimCount,
            (double)rt->statTrimSavedBytes / (1024.0 * 1024.0));
  }
  pthread_mutex_unlock(&rt->mu);
}

// The scenes named in the first kSceneTable bytes of every table that a root word points to. Such a descriptor is written by gfx_desc.c (createSRV):
// address, all ones, zero. The bytes are those the CPU sees now; what the game writes there before the GPU runs is not seen.
enum { kSceneTable = 1024 };
_Static_assert(sizeof kXnRtSceneSlots / sizeof *kXnRtSceneSlots == XN_RT_SHADERS, "run tools/rt/ray_scene_slots.py");
static void scenesInTables(ExecRt *rt, const struct ExecRtSceneStart *a, RslStart *s) {
  const uint32_t *load = kXnRtSceneSlots[s->shader].load, index = kXnRtSceneSlots[s->shader].index;
  const BOOL whole = kXnRtSceneSlots[s->shader].whole && kXnRtSceneSlots[s->shader].hash == kXnRtShaders[s->shader].hash;
  s->unsure = !whole;
  if (!a->root || !a->views) { s->part = 1; return; }
  for (uint32_t w = 0; w < a->nroot; w++) {
    const uint64_t va = (a->views & ~0xffffffffull) | a->root[w], end = a->views + a->nviews * 32ull;
    if ((a->root[w] & 31u) || va < a->views || va >= end) continue;   // not a table in the bound heap
    BOOL twice = NO;
    for (uint32_t k = 0; k < w; k++) twice |= a->root[k] == a->root[w];
    if (twice) continue;
    uint32_t loads = 0, any = 0;   // by all root words with this table
    for (uint32_t k = w; k < a->nroot; k++) if (a->root[k] == a->root[w]) { loads |= k == 4u || k == 5u ? load[k - 4u] : 0u; any |= index >> k & 1u; }
    uint32_t d[kSceneTable / 4];
    const uint32_t bytes = (uint32_t)MIN((uint64_t)kSceneTable, end - va) & ~31u;
    if (!peekGuest(rt->mem, va, d, bytes)) { s->part = 1; continue; }
    for (uint32_t i = 0; i < bytes / 4u; i += 8u) {
      const uint64_t scene = d[i] | (uint64_t)d[i + 1u] << 32;
      if (!scene || (scene & 0xffu) || d[i + 1u] > 0xffffu || d[i + 2u] != UINT32_MAX || d[i + 3u]) continue;
      if (s->ngiven == RSL_GIVEN) { s->part = 1; break; }
      s->given[s->ngiven++] = (RslGiven){scene & kRtVaMask, i * 4u, loads >> i / 8u & 1u ? RSL_LOADED : whole && !any ? RSL_STANDS : RSL_UNKNOWN};
    }
  }
}
void execRtSceneStart(ExecRt *rt, const struct ExecRtSceneStart *a) {
  if (!rt || !rt->scenes || !a->index) return;
  RslStart s = {.shader = a->index - 1u, .table = a->table, .bySwitch = a->by_switch, .indirect = a->indirect, .frame = a->frame};
  _Static_assert(sizeof s.reached == sizeof a->reached, "queues");
  memcpy(s.reached, a->reached, sizeof s.reached);
  s.root = a->root; s.nroot = a->nroot;
  if (a->table) scenesInTables(rt, a, &s);
  pthread_mutex_lock(&rt->mu);
  rslStart(rt->scenes, &s);
  pthread_mutex_unlock(&rt->mu);
}
static void sceneVerdictLocked(ExecRt *rt, uint32_t r) {
  const uint32_t *w = (const uint32_t *)rt->missBuf[r].contents;
  if (rt->scenes) rslVerdict(rt->scenes, rt->missTlasSeq[r], w[RT_ST_MISSING] + w[RT_ST_UNINDEXED], w[RT_ST_TOTAL]);
}
void execRtSceneSummary(ExecRt *rt, int drained) {
  if (!rt || !rt->scenes) return;
  pthread_mutex_lock(&rt->mu);
  if (!rt->scenesTold) {
    rt->scenesTold = YES;
    for (uint32_t r = 0; drained && r < kRtMissRings; r++) if (rt->missTicket[r] && !rt->missDrained[r]) sceneVerdictLocked(rt, r);
    rslPrint(rt->scenes, stderr);
  }
  pthread_mutex_unlock(&rt->mu);
}

void execRtSubopStats(ExecRt *rt, ExecRtSubopStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!rt) return;
  pthread_mutex_lock(&rt->mu);
  out->tlas_builds = rt->statTlasBuilds; out->tlas_refits = rt->statTlasRefits;
  out->blas_builds = rt->statBlasBuilds + rt->statStaticBlasBuilds; out->refits = rt->statRefits;
  out->copies = rt->statCopies; out->compacted = rt->statCompacted; out->post_queries = rt->postQueries;
  pthread_mutex_unlock(&rt->mu);
}

// XNATIVE_RT_PLACES_LOG: the game's own order of steps in every piece of work with ray builds, and what we did with the piece before.
// b new object, u updated object (triangles in thousands behind the colon), t scene list (objects), q size question, k smaller copy, c copy, d compute, | wait, . other.
void execRtLogSteps(ExecRt *rt, const ExecStream *s, uint32_t from, uint32_t to, uint64_t ticket) {
  if (!rt || !rt->places || !s) return;
  uint32_t first = to;
  for (uint32_t i = from; i < to && first == to; i++) if (s->ops[i].op == EXEC_OP_BUILD_AS || s->ops[i].op == EXEC_OP_COPY_AS) first = i;
  if (first == to) return;
  char row[3000];
  size_t at = 0;
  char last = 0;
  uint32_t run = 0;
  uint64_t sum = 0;
  for (uint32_t i = from; i <= to; i++) {
    char c = 0;
    uint64_t add = 0;
    if (i < to) {
      const ExecOp o = s->ops[i];
      if (o.op == EXEC_OP_LIST || o.op == EXEC_OP_LABEL) continue;
      c = o.op == EXEC_OP_DISPATCH ? 'd' : o.op == EXEC_OP_BARRIER ? '|' : '.';
      if (o.op == EXEC_OP_COPY_AS) { const uint32_t m = s->copy_as[o.at].mode; c = m == EXEC_RT_WRITE_COMPACT_SIZE ? 'q' : m == EXEC_RT_COPY_COMPACT ? 'k' : 'c'; }
      if (o.op == EXEC_OP_BUILD_AS) {
        const ExecBuildAS *b = &s->build_as[o.at];
        c = b->type != EXEC_RT_TYPE_BLAS ? 't' : b->src_va ? 'u' : 'b';
        if (c == 't') add = b->instance_count;
        else for (uint32_t g = b->first_geom; g < b->first_geom + b->geom_count && g < s->nrt_geoms; g++) add += (s->rt_geoms[g].index_count ? s->rt_geoms[g].index_count : s->rt_geoms[g].vertex_count) / 3u;
      }
    }
    if (c == last) { run++; sum += add; continue; }
    if (last && at < sizeof row - 48u) {
      at += (size_t)snprintf(row + at, sizeof row - at, " %c%u", last, run);
      if (sum) at += (size_t)snprintf(row + at, sizeof row - at, ":%llu", (unsigned long long)(last == 't' ? sum : (sum + 999u) / 1000u));
    }
    last = c; run = 1; sum = add;
  }
  static ExecRtSubopStats was;   // only the encoding thread comes here
  ExecRtSubopStats now;
  execRtSubopStats(rt, &now);
  fprintf(stderr, "[RT_STEPS] f3d=%llu ticket=%llu before(low=%llu upd=%llu top=%llu topupd=%llu copies=%llu small=%llu)%s\n", (unsigned long long)xnProf3dFrame(), (unsigned long long)ticket,
          (unsigned long long)(now.blas_builds - was.blas_builds), (unsigned long long)(now.refits - was.refits), (unsigned long long)(now.tlas_builds - was.tlas_builds),
          (unsigned long long)(now.tlas_refits - was.tlas_refits), (unsigned long long)(now.copies - was.copies), (unsigned long long)(now.compacted - was.compacted), row);
  was = now;
}
static void rplHandOver(RplLog *l, uint64_t ended);
static void spotsSay(const ExecRt *rt);
void execRtDestroy(ExecRt *rt) {
  if (!rt) return;
  execRtSummary(rt);
  if (rt->enabled) execRtSceneSummary(rt, 1);
  if (rt->spots) {
    spotsSay(rt);
    for (uint32_t i = 0; i < kRtSpotScenes; i++) rppFree(&rt->spots->scene[i].s);
    free(rt->spots->list); rt->spots->lost = nil; free(rt->spots); rt->spots = NULL;
  }
  if (rt->places) {   // the GPU has ended everything by now
    RplLog *l = rt->places;
    rplHandOver(l, UINT64_MAX);
    dispatch_sync(l->q, ^{ });
    fprintf(stderr, "[RT_PLACES] end: %u builds not logged for want of a free buffer, %u still waiting\n", l->full, l->count);
    for (uint32_t i = 0; i < kRplJobs; i++) { free(l->job[i].list); l->job[i].back = nil; }
    for (uint32_t i = 0; i < 16u; i++) { free(l->was[i].o); free(l->was[i].list); }
    l->q = nil; free(l); rt->places = NULL;
  }
  pthread_mutex_lock(&rt->mu);
  [rt->blasMap removeAllObjects];
  [rt->tlasMap removeAllObjects];
  [rt->staticPendingSet removeAllObjects];
  [rt->badBlasSet removeAllObjects];
  [rt->badRetryCount removeAllObjects];
  [rt->deferredRetire removeAllObjects];
  for (uint32_t i = 0; i < XN_RT_MAX_TLAS; i++) { free(rt->sceneList[i].key); rt->sceneList[i] = (RtSceneList){0}; }
  // Release sub-allocated objects FIRST, then backing MTLHeap slabs (gpu already drained at teardown).
  XnRtHeapBackend beDestroy = { .create_heap = NULL, .retire_heap = NULL, .release_obj = rtHeapReleaseObjCb };
  xnRtHeapPoolDestroy(&rt->heapPool, &beDestroy, NULL);
  rt->totalBlasBytes = rt->totalTlasBytes = rt->totalDeferredBytes = rt->totalDeferredHeapBytes = 0ull;
  rt->pendingRetireBytes = rt->fixedRtBytes = 0ull;
  rt->retireHead = rt->retireCount = 0u;
  rt->blasMap = nil;
  rt->freedRecs = nil;
  rt->tlasMap = nil;
  rt->staticPendingSet = nil;
  rt->badBlasSet = nil;
  rt->badRetryCount = nil;
  rt->deferredRetire = nil;
  rt->diagWhy = nil;
  free(rt->staticQ);
  rt->staticQ = NULL;
  rt->dummyBlas = nil;
  rt->standIn = nil;
  rt->standInPoints = nil;
  rt->tableBuf = nil;
  rt->blasHashBuf = nil;
  rt->slotAuxBuf = nil;
  rt->compactSizeBuf = nil;
  for (uint32_t r = 0; r < kRtMissRings; r++) rt->missBuf[r] = nil;
  free(rt->blasShadow);
  rt->blasShadow = NULL;
  free(rt->scenes);
  rt->scenes = NULL;
  rt->psoConvertInst = nil;
  rt->psoExtractBlas = nil;
  rt->psoDirect = rt->psoRehydrate = rt->psoFinish = rt->psoWoke[0] = rt->psoWoke[1] = rt->psoLend = rt->psoHeal = nil; atomic_store(&g_xn_rt_off_words, NULL); rt->wokeBuf = nil;
  rt->psoHealth = nil; rt->healthBuf = nil; rt->healthPending = nil;
  rt->device = nil;
  pthread_mutex_unlock(&rt->mu);
  pthread_mutex_destroy(&rt->mu);
  pthread_mutex_destroy(&rt->freed.mu);
  free(rt->freed.at);
  free(rt);
}

int execRtEnabled(const ExecRt *rt) { return rt && rt->enabled; }
int execRtOnly(const ExecRt *rt) { return rt && rt->enabled && rt->only; }   // fixed at creation

uint64_t execRtTableGpuAddr(const ExecRt *rt) {
  if (!rt || !rt->enabled || !rt->tableBuf) return 0ull;
  if (atomic_load_explicit(&((ExecRt *)rt)->activeTlasCount, memory_order_acquire) == 0u) return 0ull;
  return rt->tableBuf.gpuAddress;
}

// Register a valid 0-triangle BLAS backed by the shared dummyBlas (never retired on eviction).
static void registerEmptyBlas(ExecRt *rt, const ExecRtOps *ops, uint64_t dstVa, uint64_t hdrSig, BOOL isStatic) {
  ensureDummyBlasBuilt(rt, ops);
  pthread_mutex_lock(&rt->mu);
  evictBlasIfNeededLocked(rt, ops, 0ull);
  [rt->badBlasSet removeObject:@(dstVa)];
  [rt->badRetryCount removeObjectForKey:@(dstVa)];
  ExecRtBlasRec *rec = rt->blasMap[@(dstVa)];
  BOOL wasNew = (rec == nil);
  BOOL wasBad = (rec != nil && rec->is_bad);
  uint32_t oldBirth = rec ? rec->as_birth_seq : 0u;
  uint32_t oldLu = rec ? lastUseLocked(rt, rec) : 0u;
  BOOL retiredAs = NO;
  if (!rec) {
    rec = [ExecRtBlasRec new];
    rec->guest_va = dstVa;
    rt->blasMap[@(dstVa)] = rec;
  } else {
    if (rec->as) {
      retiredAs = YES;
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->as, rec->as_alloc_bytes, rec->as_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->as_alloc_bytes);
      rec->as = nil;
      rec->as_lease = (XnRtHeapLease){0};
      rec->as_size = 0ull;
      rec->as_alloc_bytes = 0ull;
    }
    if (rec->primPtrs) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->primPtrs, rec->prim_bytes, rec->prim_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->prim_bytes);
      rec->primPtrs = nil;
      rec->prim_lease = (XnRtHeapLease){0};
      rec->prim_bytes = 0ull;
    }
    if (rec->vertsBuf) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->verts_bytes);
      rec->vertsBuf = nil;
      rec->verts_lease = (XnRtHeapLease){0};
      rec->verts_bytes = 0ull;
    }
    rec->compact_pending = NO;
    rec->compact_slot_p1 = 0u;
    rec->compacted = NO;
  }
  rec->total_tris = 0u;
  rec->opq_tris = 0u;
  rec->nonopq_tris = 0u;
  rec->allow_update = NO; rec->health = nil;
  rec->is_static = isStatic;
  rec->is_bad = NO;
  rec->last_gen = ++rt->gen; rec->born = execRtFreedBorn(&rt->freed);
  rec->guest_span = 0ull;
  rec->built_tlas_seq = rt->tlasSeq;
  if (wasNew || wasBad || retiredAs) {
    rec->as_birth_seq = rt->tlasSeq;
    rec->lu_floor = 0u;
  }
  GpuRtBlasEntry blasEnt;
  uint32_t hashSlot = blasHashUpsert(rt, ops, dstVa, rt->dummyBlas.gpuResourceID._impl,
                                     0ull, 0ull, 1u, 0u, 3u, hdrSig == 0ull, &blasEnt);   // with a signature its row is written below, once
  rec->hash_slot = hashSlot;
  if (isStatic) rt->statStaticBlasBuilds++;
  else rt->statBlasBuilds++;
  if (retiredAs) {
    if (markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, YES, NULL, RSL_W_EMPTIED, dstVa) > 0u) rt->statTopoRealloc++;
  } else if (wasNew || wasBad) {
    if (markTlasTopoForNewBlasLocked(rt, ops) > 0u) {
      if (wasNew) rt->statTopoNew++;
      else rt->statTopoRealloc++;
    }
  }
  pthread_mutex_unlock(&rt->mu);

  uint64_t blasEntOff = (uint64_t)hashSlot * sizeof(GpuRtBlasEntry);
  ops->write_buf(ops->ctx, rt->blasHashBuf, blasEntOff, &blasEnt, sizeof blasEnt);
  if (hdrSig != 0ull) {
    RtBlasSlotAux aux = { .hdr_sig = hdrSig, .err_code = 0u, .last_use = rt->tlasSeq };
    ops->write_buf(ops->ctx, rt->slotAuxBuf, (uint64_t)hashSlot * sizeof(RtBlasSlotAux), &aux, sizeof aux);
  }
}

// Resolve the resident GPU pages for the execution ticket, not the CPU
// mapping (which may already reflect later map edits). The dispatches use
// the same resident windows and retirement fence as the guest builder.
static ExecRtSpan directSpan(Mem *mem, uint64_t va, uint64_t bytes) {
  if (!va || !bytes || va >= (1ull << 40) || bytes > (1ull << 40) - va) return (ExecRtSpan){0};
  uint64_t addr = memGpuAddr(mem, va, bytes);
  if (!addr) return (ExecRtSpan){0};
  for (uint64_t p = va & ~(MEM_PAGE - 1); p < va + bytes; p += MEM_PAGE)
    if (memGpuPageAt(mem, p) == MEM_NONE) return (ExecRtSpan){0};
  return (ExecRtSpan){addr, bytes};
}

static uint64_t directIndexBytes(Mem *mem, const ExecRtGeom *g) {
  uint32_t count = g->index_count / 3u;
  // Packed IB size is data-dependent. Bound all reads by the contiguous
  // resident prefix, including the header and 16-bit stream after the
  // triangle words. The plain 16-bit index count can over- or under-estimate it.
  uint64_t ib = (uint64_t)g->index_count * (g->index_format == 42 ? 4 : 2);
  if (g->index_format == 53) {
    if (!g->index_va || g->index_va >= (1ull << 40)) return 0;
    uint64_t end = (g->index_va & ~(MEM_PAGE - 1)) + MEM_PAGE;
    uint64_t limit = g->index_va + 12 + 16 * 0x1ffffull + count * 4ull + 2 * (0x1ffffull + 128);
    while (end < limit && end < (1ull << 40) && memGpuPageAt(mem, end) != MEM_NONE) end += MEM_PAGE;
    ib = end - g->index_va;
  }
  return ib;
}

// Keep a single job array across the BLAS batch and one tile list per
// decoder. All tile indices refer to the common job array.
typedef struct {
  NSMutableData *jobs;
  NSMutableData *tiles[2];
} DirectBatch;

// Preserve geometry order within each opacity bin. The guest metadata
// encodes geometry-local primitive indices. Build the inverse mapping from
// those same inputs, independent of guest leaf pairing or compaction.
static NSData *planDirect(ExecRt *rt, const RtBuildJob *jb, RtExtractBlasArgs *a,
                          DirectBatch *batch, uint64_t *jobOffset) {
  const ExecBuildAS *b = jb->build;
  if (!b || !b->blas_builder || !rt->psoDirect || !rt->psoRehydrate || !rt->psoFinish || !b->geom_count ||
      b->geom_count > a->max_tris) return nil;
  BOOL rehydrate = b->blas_builder == EXEC_RT_BUILDER_REHYDRATE;
  if (!rehydrate && (b->blas_builder != EXEC_RT_BUILDER_BUILD ||
      (!rt->only && !execRtDirectBuildSupported(b)))) return nil;
  // Direct IDs have 14 bits for geometry and 17 for local primitive.
  if (b->geom_count > 16384u) return nil;
  uint32_t n = b->geom_count;
  if (!batch->jobs) batch->jobs = [NSMutableData data];
  if (!batch->tiles[rehydrate]) batch->tiles[rehydrate] = [NSMutableData data];
  uint32_t first = (uint32_t)(batch->jobs.length / sizeof(ExecRtDirectJob));
  NSMutableData *shapes = [NSMutableData dataWithLength:n * sizeof(ExecRtDirectShape)];
  ExecRtDirectShape *shape = shapes.mutableBytes;
  ExecRtDirectJob *jobs = calloc(n, sizeof(*jobs));
  uint32_t tileCap = n + a->max_tris / 64u;
  ExecRtDirectTile *tiles = calloc(tileCap, sizeof(*tiles));
  uint32_t cursor[2] = {0u, jb->opq_tris}, nt = 0;
  BOOL valid = NO;
  if (!shape || !jobs || !tiles) goto done;
  for (uint32_t i = 0; i < n; ++i) {
    const ExecRtGeom *g = jb->geoms + i;
    uint32_t count = g->index_count / 3u;
    if (count > 131072u || !count || !g->vertex_count || g->vertex_stride > 65535u ||
        (g->vertex_format != 6 && g->vertex_format != 16)) goto done;
    uint32_t bin = (g->geom_flags & EXEC_RT_GEOM_OPAQUE) ? 0 : 1;
    uint32_t end = bin ? a->max_tris : jb->opq_tris;
    if (count > end - cursor[bin]) goto done;
    uint64_t prefix = g->vertex_format == 16 ? 32 : 0;
    uint64_t vb = prefix + (g->vertex_count - 1ull) * (g->vertex_stride & 0x7fffu) + (prefix ? 8 : 12);
    uint64_t ib = directIndexBytes(rt->mem, g);
    if (!execRtPlanDirect(g, directSpan(rt->mem, g->vertex_va - prefix, vb),
                          directSpan(rt->mem, g->index_va, ib), directSpan(rt->mem, g->transform_va, 48),
                          (ExecRtSpan){a->out_verts_gpu + 36ull * cursor[bin], 36ull * count},
                          (ExecRtSpan){a->out_aux_gpu + offsetof(RtBlasSlotAux, err_code), 4}, &jobs[i])) goto done;
    shape[i] = (ExecRtDirectShape){count, g->geom_flags};
    cursor[bin] += count;
    uint32_t more = execRtDirectTiles(jobs + i, first + i, tiles + nt, tileCap - nt);
    if (!more) goto done;
    nt += more;
  }
  if (cursor[0] != jb->opq_tris || cursor[1] != a->max_tris ||
      (rehydrate && !rt->only && !execRtRehydrateSupported(b, jobs, n))) goto done;
  *jobOffset = batch->jobs.length;
  [batch->jobs appendBytes:jobs length:n * sizeof(*jobs)];
  [batch->tiles[rehydrate] appendBytes:tiles length:nt * sizeof(*tiles)];
  a->direct_count = n;
  a->rehydrate = rehydrate;
  valid = YES;
done:
  free(tiles);
  free(jobs);
  return valid ? shapes : nil;
}

// O(1) lookup of an already-completed compaction size query for srcB (used by EXEC_RT_COPY_COMPACT
// to allocate dstB directly at compacted size instead of permanently wasting ~45-55% uncompacted headroom).
static uint64_t lookupCompletedCompactSizeLocked(const ExecRt *rt, uint64_t srcVa,
                                                 const ExecRtBlasRec *srcB, uint64_t ended) {
  if (!rt->compactSizeBuf || !srcB || ended == 0ull || srcB->compact_slot_p1 == 0u) return 0ull;
  uint32_t idx = srcB->compact_slot_p1 - 1u;
  if (idx >= kRtCompactSlots) return 0ull;
  const RtCompactSlot *s = &rt->compactSlots[idx];
  if (!s->in_use || ended < s->build_ticket) return 0ull;
  if (s->inval_gen != rt->invalGen || s->guest_va != srcVa ||
      s->build_gen != srcB->last_gen || s->old_size != srcB->as_size) return 0ull;
  uint64_t cSize = ((const uint64_t *)rt->compactSizeBuf.contents)[idx];
  return execRtCopyCompactAllocSize(srcB->as_size, cSize, 1);
}

// Pre-check whether scheduleCompactQueryLocked() will succeed so buildBlasBatch / copyAS only route
// BLASes into stagingPool when they are guaranteed to be scheduled for compaction (never stranding a staging slab).
static BOOL canScheduleCompactQueryLocked(const ExecRt *rt, uint64_t allocSize, BOOL allowUpd, BOOL compacted,
                                          uint64_t curTkt, uint64_t ended) {
  if (allowUpd || compacted || allocSize < EXEC_RT_HEAP_SMALL_CUTOFF || curTkt == 0ull || !rt->compactSizeBuf) {
    return NO;
  }
  if (!execRtShouldCompact(rtLiveBytesLocked(rt), rt->maxBlasBytes, rt->compactPct)) {
    return NO;
  }
  for (uint32_t probe = 0; probe < kRtCompactSlots; probe++) {
    uint32_t idx = (rt->compactCursor + probe) & (kRtCompactSlots - 1u);
    if (!rt->compactSlots[idx].in_use) return YES;
  }
  if (ended != 0ull) {
    for (uint32_t probe = 0; probe < kRtCompactSlots; probe++) {
      uint32_t idx = (rt->compactCursor + probe) & (kRtCompactSlots - 1u);
      const RtCompactSlot *s = &rt->compactSlots[idx];
      if (!s->in_use || ended < s->build_ticket) continue;
      ExecRtBlasRec *owner = rt->blasMap[@(s->guest_va)];
      BOOL stale = (s->inval_gen != rt->invalGen) || !owner || owner->is_bad || !owner->as ||
                   owner->allow_update || owner->last_gen != s->build_gen || owner->as_size != s->old_size;
      if (stale) return YES;
    }
  }
  return NO;
}

// Reserve a compaction size-query ring slot for a newly built or copied non-updatable BLAS >= 16 KiB.
// Reaps completed stale slots if the ring is full so invalidated entries can never clog compaction.
static uint32_t scheduleCompactQueryLocked(ExecRt *rt, const ExecRtOps *ops, ExecRtBlasRec *rec,
                                           uint64_t dstVa, uint32_t hashSlot, uint64_t curTkt, uint64_t ended) {
  if (!rec || rec->allow_update || rec->compacted || rec->compact_pending) return UINT32_MAX;
  if (rec->as_size < EXEC_RT_HEAP_SMALL_CUTOFF ||
      (rec->as_lease.slab_id == 0u && rec->as_alloc_bytes <= 16384ull) ||
      curTkt == 0ull || !rt->compactSizeBuf) {
    return UINT32_MAX;
  }
  if (!execRtShouldCompact(rtLiveBytesLocked(rt), rt->maxBlasBytes, rt->compactPct)) {
    rt->statCompactSkippedBudget++;
    return UINT32_MAX;
  }
  uint32_t chosen = UINT32_MAX;
  for (uint32_t probe = 0; probe < kRtCompactSlots; probe++) {
    uint32_t idx = (rt->compactCursor + probe) & (kRtCompactSlots - 1u);
    if (!rt->compactSlots[idx].in_use) { chosen = idx; break; }
  }
  if (chosen == UINT32_MAX && ended != 0ull) {
    for (uint32_t probe = 0; probe < kRtCompactSlots; probe++) {
      uint32_t idx = (rt->compactCursor + probe) & (kRtCompactSlots - 1u);
      RtCompactSlot *s = &rt->compactSlots[idx];
      if (!s->in_use || ended < s->build_ticket) continue;
      ExecRtBlasRec *owner = rt->blasMap[@(s->guest_va)];
      BOOL stale = (s->inval_gen != rt->invalGen) || !owner || owner->is_bad || !owner->as ||
                   owner->allow_update || owner->last_gen != s->build_gen || owner->as_size != s->old_size;
      if (stale) {
        if (owner && owner->last_gen == s->build_gen) {
          owner->compact_pending = NO;
          owner->compact_slot_p1 = 0u;
        }
        s->in_use = 0u;
        if (rt->pendingCompactions > 0u) rt->pendingCompactions--;
        chosen = idx;
        break;
      }
    }
  }
  if (chosen == UINT32_MAX) return UINT32_MAX;
  rt->compactCursor = (chosen + 1u) & (kRtCompactSlots - 1u);
  rt->compactSlots[chosen] = (RtCompactSlot){
    .guest_va = dstVa,
    .build_ticket = curTkt,
    .build_gen = rec->last_gen,
    .old_size = rec->as_size,
    .inval_gen = rt->invalGen,
    .hash_slot = hashSlot,
    .in_use = 1u
  };
  rt->pendingCompactions++;
  rec->compact_pending = YES;
  rec->compact_slot_p1 = chosen + 1u;
  (void)ops;
  return chosen;
}

// RT_OFF: builds of ours beside the title's, at most so many triangles in one frame, but always one object.
static BOOL rtOffMayBuildLocked(ExecRt *rt, uint32_t tris) {
  const uint64_t now = xnProf3dFrame() + 1u;
  if (rt->offFrame != now) { rt->offFrame = now; rt->offFrameTris = 0u; }
  if (rt->offFrameTris && rt->offFrameTris + tris > 60000u) return NO;
  rt->offFrameTris += tris;
  return YES;
}
// ---- RT_HEALTH (exec_rt_health.h): a count. Nothing is built differently for it. Under mu, but for the compile.
static const char *rthName(uint32_t kind) { return kind == RTH_SMALL ? "its box is under 5 cm" : kind == RTH_ZERO ? "3% or more of its points lie at 0" : kind == RTH_FINE ? "fine" : "nothing to judge"; }
// The exec thread, without mu, once, when the switch is first seen on: the compile takes some milliseconds.
static void rthMake(ExecRt *rt) {
  MTLCompileOptions *o = [MTLCompileOptions new]; o.mathMode = MTLMathModeSafe;
  NSError *error = nil;
  id<MTLLibrary> lib = [rt->device newLibraryWithSource:@(kRthKernel) options:o error:&error];
  id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"rt_health"] : nil;
  id<MTLComputePipelineState> pso = fn ? [rt->device newComputePipelineStateWithFunction:fn error:&error] : nil;
  id<MTLBuffer> buf = pso ? [rt->device newBufferWithLength:RTH_SLOTS * sizeof(RthWords) options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked] : nil;
  pthread_mutex_lock(&rt->mu);
  rt->healthTried = YES;
  if (buf) {
    memset(buf.contents, 0, buf.length);
    rt->psoHealth = pso; rt->healthBuf = buf; rt->healthPending = [NSMutableArray new]; rthSlotsStart(&rt->healthSlots); rt->healthSaid = xnProf3dFrame();
    fprintf(stderr, "[RT_HEALTH] on from f3d=%llu: counts ray objects the title may update that are built collapsed (box under %.0f cm, or %u%% or more of the points at 0) and updated in place afterwards. A count only: nothing is built differently\n",
            (unsigned long long)rt->healthSaid, (double)RTH_SIDE_M * 100.0, RTH_ZERO_PCT);
  } else fprintf(stderr, "[RT_HEALTH] cannot run: %s\n", error.localizedDescription.UTF8String ?: "no memory for its words");
  pthread_mutex_unlock(&rt->mu);
}
// One look at the corners this build or update is made from: a job for the batch's list, its words in a free slot. NO: no slot free.
static BOOL rthLookLocked(ExecRt *rt, ExecRtHealth *h, uint64_t corners, uint64_t ticket, BOOL later, NSMutableData *jobs, NSMutableArray<ExecRtHealth *> *looks) {
  const uint32_t slot = rthSlotTake(&rt->healthSlots);
  if (slot == UINT32_MAX) return NO;
  rthStart((RthWords *)rt->healthBuf.contents + slot);   // nobody writes there: the look that had the slot before has ended
  const RthJob j = {corners, rt->healthBuf.gpuAddress + (uint64_t)slot * sizeof(RthWords), h->t.tris, 0u};
  [jobs appendBytes:&j length:sizeof j]; [looks addObject:h]; [rt->healthPending addObject:h];
  h->slot = slot; h->ticket = ticket; h->later = later; h->lost = NO;
  return YES;
}
// The looks whose ticket the GPU has ended, oldest first.
static void rthDrainLocked(ExecRt *rt, uint64_t ended) {
  RthStats *s = &rt->health;
  NSUInteger done = 0;
  for (ExecRtHealth *h in rt->healthPending) {
    if (h->ticket > ended) break;
    done++;
    const RthWords w = ((const RthWords *)rt->healthBuf.contents)[h->slot < RTH_SLOTS ? h->slot : 0u];
    rthSlotGive(&rt->healthSlots, h->slot); h->slot = UINT32_MAX;
    if (h->lost) { h->lost = NO; if (!h->later) s->unchecked[1]++; continue; }   // its job was never handed over: the words say nothing
    RthTree *t = &h->t;
    if (!h->later) {   // the build
      if (rthBuilt(s, t, &w))
        fprintf(stderr, "[RT_HEALTH] built collapsed f3d=%u: object %llx, %u triangles, flags %x: %s (box %.3f m, %.1f%% of %u points at 0)%s; %u updates since\n", h->f3d, (unsigned long long)h->va, t->tris, h->flags, rthName(t->kind),
                (double)t->built.side, t->built.points ? 100.0 * (double)t->built.zero / (double)t->built.points : 0.0, t->built.points, t->by_off ? ", a tree RT_OFF built without its empty triangles: the points at 0 are its reserve" : "", t->updates);
    } else {           // a later look at a collapsed one
      RthVerdict v;
      if (rthLater(s, t, &w, &v) && s->told[2]++ < (uint64_t)RTH_TELL_WOKE)
        fprintf(stderr, "[RT_HEALTH] has its shape now f3d=%llu: object %llx, %u triangles, built f3d=%u when %s (box %.3f m, %.1f%% at 0); at its update %u: box %.3f m, %.1f%% at 0. It keeps the tree of that build%s\n",
                (unsigned long long)xnProf3dFrame(), (unsigned long long)h->va, t->tris, h->f3d, rthName(t->kind), (double)t->built.side, t->built.points ? 100.0 * (double)t->built.zero / (double)t->built.points : 0.0, t->look_at,
                (double)v.side, v.points ? 100.0 * (double)v.zero / (double)v.points : 0.0, t->by_off ? " (RT_OFF's own tree: places of its reserve were lent)" : "");
    }
  }
  if (done) [rt->healthPending removeObjectsInRange:NSMakeRange(0, done)];
}
static void rthSayLocked(ExecRt *rt, const char *when) {
  const RthStats *s = &rt->health;
#define RTH_U(x) (unsigned long long)(x)
  fprintf(stderr, "[RT_HEALTH] %s f3d=%llu: objects the title may update built in full %llu (%llu triangles), checked %llu (not checked: %llu no free slot, %llu job not handed over, %llu not decoded by us; %lu looks under way)"
                  " | COLLAPSED WHEN BUILT: box under 5 cm %llu (%llu triangles; every point at 0: %llu), 3%% or more of the points at 0 %llu (%llu triangles; of them %llu trees RT_OFF built with its reserve); fine %llu, nothing to judge %llu"
                  " | UPDATES ON COLLAPSED OBJECTS: %llu on %llu with a small box, %llu on %llu with points at 0"
                  " | SEEN WITH THEIR SHAPE IN A LATER UPDATE: %llu of the small ones, %llu of those with points at 0 (RT_OFF's own %llu); updates on them since %llu, most on one %llu (%llx, %llu triangles); later looks read %llu"
                  " | updates in all %llu (%llu more on objects built before the count), MOST UPDATES OF ONE OBJECT SINCE ITS BUILD %llu (%llx, %llu triangles)\n",
          when, RTH_U(xnProf3dFrame()), RTH_U(s->builds), RTH_U(s->build_tris), RTH_U(s->checked), RTH_U(s->unchecked[0]), RTH_U(s->unchecked[1]), RTH_U(s->unchecked[2]), (unsigned long)rt->healthPending.count,
          RTH_U(s->small), RTH_U(s->small_tris), RTH_U(s->all_zero), RTH_U(s->zero), RTH_U(s->zero_tris), RTH_U(s->zero_by_off), RTH_U(s->fine), RTH_U(s->nothing),
          RTH_U(s->bad_updates[0]), RTH_U(s->bad_updated[0]), RTH_U(s->bad_updates[1]), RTH_U(s->bad_updated[1]),
          RTH_U(s->woke[0]), RTH_U(s->woke[1]), RTH_U(s->woke_by_off), RTH_U(s->woke_updates), RTH_U(s->most_woke), RTH_U(s->most_woke_va), RTH_U(s->most_woke_tris), RTH_U(s->looks),
          RTH_U(s->updates), RTH_U(s->updates_unknown), RTH_U(s->most), RTH_U(s->most_va), RTH_U(s->most_tris));
#undef RTH_U
}

static void buildBlasBatch(ExecRt *rt, const ExecRtOps *ops,
                           const RtBuildJob *jobs, uint32_t njobs) {
  if (!njobs) return;
  typedef struct {
    __unsafe_unretained MTL4PrimitiveAccelerationStructureDescriptor *desc;
    __unsafe_unretained id<MTLAccelerationStructure> dstAs;
    __unsafe_unretained id<MTLAccelerationStructure> srcAs;
    uint64_t scratchLen, scratchOffset;
    uint64_t dstVa;
    uint64_t asSize;
    uint32_t maxTris;
    uint32_t hashSlot;
    uint32_t compactSlot; // UINT32_MAX if no compaction size query scheduled
    BOOL canRefit;
    BOOL isStatic;
    uint64_t jobOffset;
    uint64_t *postGpu;
  } PrepBlas;
  DirectBatch batch = {0};

  NSMutableArray *retainPool = [NSMutableArray arrayWithCapacity:(NSUInteger)njobs * 3u];
  PrepBlas *prep = (PrepBlas *)calloc(njobs, sizeof(PrepBlas));
  RtExtractBlasArgs *exArgs = (RtExtractBlasArgs *)calloc(njobs, sizeof(RtExtractBlasArgs));
  if (!prep || !exArgs) { free(prep); free(exArgs); return; }

  uint32_t nActive = 0u;
  NSMutableData *offJobs = nil, *offBins = nil; uint32_t offLists = 0u;
  uint64_t winGpu = memGpuTable(rt->mem);
  const int vertsMode = execRtBlasVertsMode(rt->includeVertices ? 1 : 0, 0);
  const BOOL outOfLineVerts = (vertsMode == EXEC_RT_VERTS_OUT_OF_LINE);
  const BOOL offAll = rt->psoWoke[0] && outOfLineVerts && __atomic_load_n(&g_xn_rt_off, __ATOMIC_RELAXED) != 0u;   // RT_OFF
  // RT_HEALTH, a count only: the looks of earlier batches that the GPU has ended are read here; this batch's own are gathered below and run beside its builds.
  const uint32_t healthAsk = __atomic_load_n(&g_xn_rt_health, __ATOMIC_RELAXED);
  if (__builtin_expect(healthAsk && !rt->healthTried, 0)) rthMake(rt);
  const BOOL healthOn = healthAsk && rt->psoHealth;
  NSMutableData *healthJobs = nil; NSMutableArray<ExecRtHealth *> *healthLooks = nil; BOOL healthSent = NO;
  if (__builtin_expect(rt->healthPending != nil, 0)) {
    pthread_mutex_lock(&rt->mu);
    rthDrainLocked(rt, ops->ended_ticket ? ops->ended_ticket(ops->ctx) : 0ull);
    const uint64_t f = xnProf3dFrame();
    if (f >= rt->healthSaid + 300u && (healthOn || rt->healthPending.count)) { rt->healthSaid = f; rthSayLocked(rt, "so far"); }
    pthread_mutex_unlock(&rt->mu);
    if (healthOn) { healthJobs = [NSMutableData data]; healthLooks = [NSMutableArray array]; }
  }
  for (uint32_t j = 0; j < njobs; j++) {
    const RtBuildJob *jb = &jobs[j];
    uint64_t dstVa = jb->dst_va & kRtVaMask;
    if (!dstVa) continue;
    if (jb->is_empty || jb->max_tris == 0u) {
      registerEmptyBlas(rt, ops, dstVa, jb->hdr_sig, jb->is_static);
      continue;
    }
    uint32_t maxTris = jb->max_tris;
    if (maxTris > EXEC_RT_BVH_MAX_TRIS) maxTris = EXEC_RT_BVH_MAX_TRIS;

    uint32_t effOpq = 0u, effNonOpq = 0u;
    if (jb->opq_tris > 0u && jb->opq_tris + jb->nonopq_tris == maxTris) {
      effOpq = jb->opq_tris;
      effNonOpq = jb->nonopq_tris;
    }

    uint64_t vertsBytes = (uint64_t)maxTris * 36ull; // 3 * float3 (12B) per triangle
    uint64_t vertsGpu = 0ull;
    if (!outOfLineVerts) {
      vertsGpu = ops->alloc_scratch(ops->ctx, vertsBytes);
      if (!vertsGpu) {
        // ALWAYS invalidate stale hash entry on allocation failure (static AND dynamic!).
        invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
        continue;
      }
    }

    MTL4PrimitiveAccelerationStructureDescriptor *desc = [MTL4PrimitiveAccelerationStructureDescriptor new];
    MTL4AccelerationStructureTriangleGeometryDescriptor *td0 = nil, *td1 = nil;
    uint32_t hashGeomCount = 1u;
    if (effOpq > 0u && effNonOpq > 0u) {
      // 2-geometry split: geom 0 = opaque [0..effOpq), geom 1 = non-opaque [effOpq..maxTris).
      // Store effOpq in GpuRtBlasEntry.geom_count so g_rt_fill_cand computes base = (gid==0 ? 0 : geom_count) with 0 extra loads.
      td0 = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
      td0.vertexFormat = MTLAttributeFormatFloat3;
      td0.vertexStride = 12u;
      if (!outOfLineVerts) td0.vertexBuffer = MTL4BufferRangeMake(vertsGpu, (uint64_t)effOpq * 36ull);
      td0.triangleCount = (NSUInteger)effOpq;
      td0.opaque = YES;
      td0.allowDuplicateIntersectionFunctionInvocation = NO;   // Metal's default is YES

      td1 = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
      td1.vertexFormat = MTLAttributeFormatFloat3;
      td1.vertexStride = 12u;
      if (!outOfLineVerts) td1.vertexBuffer = MTL4BufferRangeMake(vertsGpu + (uint64_t)effOpq * 36ull, (uint64_t)effNonOpq * 36ull);
      td1.triangleCount = (NSUInteger)effNonOpq;
      td1.opaque = NO;
      td1.allowDuplicateIntersectionFunctionInvocation = NO;

      desc.geometryDescriptors = @[td0, td1];
      hashGeomCount = effOpq;
    } else {
      td0 = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
      td0.vertexFormat = MTLAttributeFormatFloat3;
      td0.vertexStride = 12u;
      if (!outOfLineVerts) td0.vertexBuffer = MTL4BufferRangeMake(vertsGpu, vertsBytes);
      td0.triangleCount = (NSUInteger)maxTris;
      td0.opaque = (effOpq > 0u && effNonOpq == 0u) ? YES : NO;
      td0.allowDuplicateIntersectionFunctionInvocation = NO;
      desc.geometryDescriptors = @[td0];
      hashGeomCount = 1u;
    }
    desc.usage = execRtBlasUsage(jb->build_flags, jb->is_static ? 1 : 0);
    const BOOL rehydrate = jb->build && jb->build->blas_builder == EXEC_RT_BUILDER_REHYDRATE;
    const MTLAccelerationStructureUsage wish = (MTLAccelerationStructureUsage)execRtQuickUsage((uint32_t)desc.usage, jb->build_flags, 2u, rehydrate);   // the same triangles, so the same nearest hits; an object keeps the tree it was built with
    uint64_t toldSize = 0ull;   // what the title set aside; 0: the size of the tree built below
    if (wish != desc.usage) {
      if (!rehydrate) toldSize = [rt->device accelerationStructureSizesWithDescriptor:desc].accelerationStructureSize;   // a rehydrated one lies in a range we never sized
      desc.usage = wish;
    }

    MTLAccelerationStructureSizes sizes = [rt->device accelerationStructureSizesWithDescriptor:desc];
    if (sizes.accelerationStructureSize == 0u) {
      invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
      continue;
    }

    BOOL isUpdate = (!jb->is_static) && ((jb->build_flags & EXEC_RT_BUILD_PERFORM_UPDATE) != 0u);
    BOOL allowUpd = (!jb->is_static) && ((jb->build_flags & EXEC_RT_BUILD_ALLOW_UPDATE) != 0u);
    uint64_t srcVa = (isUpdate && jb->src_va) ? (jb->src_va & kRtVaMask) : dstVa;

    pthread_mutex_lock(&rt->mu);
    uint64_t needPrimBytes = (uint64_t)maxTris * 4ull;
    const uint64_t vertsAlloc = vertsBytes + (offAll ? rtOffMarks(maxTris) : 0ull);
    uint64_t needVertsBytes = outOfLineVerts ? vertsAlloc : 0ull;
    uint64_t estExtraBytes = rtEstAllocExtraLocked(rt, sizes.accelerationStructureSize) +
                             rtEstAllocExtraLocked(rt, needPrimBytes) +
                             rtEstAllocExtraLocked(rt, needVertsBytes);
    evictBlasIfNeededLocked(rt, ops, estExtraBytes);
    uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
    uint64_t endedTkt = endedTicketLocked(rt, ops);
    [rt->badBlasSet removeObject:@(dstVa)];
    ExecRtBlasRec *rec = rt->blasMap[@(dstVa)];
    BOOL wasNew = (rec == nil);
    BOOL wasBad = (rec != nil && rec->is_bad);
    BOOL hadPriorAs = (rec != nil && rec->as != nil);
    uint32_t oldBirth = rec ? rec->as_birth_seq : 0u;
    uint32_t oldLu = rec ? lastUseLocked(rt, rec) : 0u;
    ExecRtBlasRec *srcRec = (srcVa == dstVa) ? rec : rt->blasMap[@(srcVa)];
    BOOL canRefit = isUpdate && srcRec && srcRec->as && srcRec->allow_update &&
                    srcRec->total_tris == maxTris &&
                    srcRec->opq_tris == effOpq && srcRec->nonopq_tris == effNonOpq;
    RtUpdWhy updWhy = (!srcRec || !srcRec->as) ? kRtUpdNoSrc
                    : !srcRec->allow_update ? kRtUpdSrcNotUpdatable : kRtUpdShape;

    if (!rec) {
      rec = [ExecRtBlasRec new];
      rec->guest_va = dstVa;
      rt->blasMap[@(dstVa)] = rec;
    }
    BOOL retiredOldAs = NO;
    // Never reuse a stagingPool AS in place when transitioning to allowUpd (would pin staging slab!).
    BOOL stagingToUpd = (rec->as != nil && rec->as_lease.kind == EXEC_RT_HEAP_STAGING && allowUpd);
    BOOL reusedInPlace = (rec->as != nil && rec->as_size >= sizes.accelerationStructureSize && !stagingToUpd);
    if (!reusedInPlace) {
      if (rec->as) {
        retiredOldAs = YES;
        rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->as, rec->as_alloc_bytes, rec->as_lease);
        subBytesSafe(&rt->totalBlasBytes, rec->as_alloc_bytes);
        rec->as = nil;
        rec->as_lease = (XnRtHeapLease){0};
        rec->as_size = 0ull;
        rec->as_alloc_bytes = 0ull;
      }
      uint64_t allocSize = (jb->is_static || !allowUpd)
          ? ((sizes.accelerationStructureSize + 255ull) & ~255ull)
          : growBytes(sizes.accelerationStructureSize, rec->as_size, 4096ull);
      BOOL willCompact = canScheduleCompactQueryLocked(rt, allocSize, allowUpd, NO, curTkt, endedTkt);
      XnRtHeapLease asLease = {0};
      uint64_t asStandaloneBytes = 0ull;
      rec->as = rtAllocBlasAsLocked(rt, ops, allocSize, allowUpd, willCompact, NO, &asLease, &asStandaloneBytes);
      if (!rec->as) {
        if (retiredOldAs) markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, YES, NULL, RSL_W_OBJ_MEMORY, dstVa);
        pthread_mutex_unlock(&rt->mu);
        invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
        continue;
      }
      rec->as_size = allocSize;
      rec->as_lease = asLease;
      rec->as_alloc_bytes = asStandaloneBytes;
      rec->compacted = NO;
      rec->compact_pending = NO;
      rec->compact_slot_p1 = 0u;
      rt->totalBlasBytes += asStandaloneBytes;
      if (canRefit) updWhy = kRtUpdRealloc;
      canRefit = NO;
    } else if (reusedInPlace) {
      // A size query of the build before belongs to the old last_gen: when it is read, nobody clears our mark any more,
      // and a marked structure is never compacted, evicted or dropped as freed. Its slot ends by itself (last_gen differs).
      rec->compact_pending = NO;
      rec->compact_slot_p1 = 0u;
    }

    const BOOL keepsMap = rec->primPtrs && rec->primPtrs.length >= needPrimBytes;
    const BOOL keepsCorners = outOfLineVerts && rec->vertsBuf && rec->vertsBuf.length >= vertsAlloc;
    if (!keepsMap) {
      if (rec->primPtrs) {
        rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->primPtrs, rec->prim_bytes, rec->prim_lease);
        subBytesSafe(&rt->totalBlasBytes, rec->prim_bytes);
        rec->primPtrs = nil;
        rec->prim_lease = (XnRtHeapLease){0};
        rec->prim_bytes = 0ull;
      }
      uint64_t allocBytes = (jb->is_static || !allowUpd)
          ? ((needPrimBytes + 255ull) & ~255ull)
          : growBytes(needPrimBytes, 0ull, 4096ull);
      XnRtHeapLease primLease = {0};
      uint64_t primStandaloneBytes = 0ull;
      rec->primPtrs = rtAllocBlasBufLocked(rt, ops, allocBytes, &primLease, &primStandaloneBytes);
      if (rec->primPtrs) {
        rec->prim_lease = primLease;
        rec->prim_bytes = primStandaloneBytes;
        rt->totalBlasBytes += primStandaloneBytes;
      }
    }
    if (!rec->primPtrs) {
      if (retiredOldAs) markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, YES, NULL, RSL_W_OBJ_MEMORY, dstVa);
      pthread_mutex_unlock(&rt->mu);
      invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
      continue;
    }
    if (outOfLineVerts) {
      if (!keepsCorners) {
        if (rec->vertsBuf) {
          rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
          subBytesSafe(&rt->totalBlasBytes, rec->verts_bytes);
          rec->vertsBuf = nil;
          rec->verts_lease = (XnRtHeapLease){0};
          rec->verts_bytes = 0ull;
        }
        uint64_t allocBytes = (jb->is_static || !allowUpd)
            ? ((vertsAlloc + 255ull) & ~255ull)
            : growBytes(vertsAlloc, 0ull, 4096ull);
        XnRtHeapLease vertsLease = {0};
        uint64_t vertsStandaloneBytes = 0ull;
        rec->vertsBuf = rtAllocBlasBufLocked(rt, ops, allocBytes, &vertsLease, &vertsStandaloneBytes);
        if (rec->vertsBuf) {
          rec->verts_lease = vertsLease;
          rec->verts_bytes = vertsStandaloneBytes;
          rt->totalBlasBytes += vertsStandaloneBytes;
        }
      }
      if (!rec->vertsBuf) {
        if (retiredOldAs) markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, YES, NULL, RSL_W_OBJ_MEMORY, dstVa);
        pthread_mutex_unlock(&rt->mu);
        invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
        continue;
      }
      vertsGpu = rec->vertsBuf.gpuAddress;
      if (td1) {
        td0.vertexBuffer = MTL4BufferRangeMake(vertsGpu, (uint64_t)effOpq * 36ull);
        td1.vertexBuffer = MTL4BufferRangeMake(vertsGpu + (uint64_t)effOpq * 36ull, (uint64_t)effNonOpq * 36ull);
      } else {
        td0.vertexBuffer = MTL4BufferRangeMake(vertsGpu, vertsBytes);
      }
      [retainPool addObject:rec->vertsBuf];
    } else if (rec->vertsBuf) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->verts_bytes);
      rec->vertsBuf = nil;
      rec->verts_lease = (XnRtHeapLease){0};
      rec->verts_bytes = 0ull;
    }
    // scenes from before may reference a part that goes on: they must not pass for older than it, nor its last use for too early.
    execRtPartsBorn(rt->tlasSeq, reusedInPlace || keepsMap || keepsCorners, &rec->as_birth_seq, &rec->lu_floor);

    rec->total_tris = maxTris;
    rec->opq_tris = effOpq;
    rec->nonopq_tris = effNonOpq;
    // A direct job can refit only a matching in-place direct shape.
    // Defer the decision until we have the output/error GPU addresses.
    rec->allow_update = canRefit ? srcRec->allow_update : allowUpd;
    rec->is_static = jb->is_static;
    rec->is_bad = NO;
    rec->last_gen = ++rt->gen; rec->born = execRtFreedBorn(&rt->freed);
    // A rehydrated BLAS lies in a range sized by the title's file, not by us. An update lies in one as large as its
    // source, which the title may have compacted before.
    rec->guest_span = isUpdate ? (srcRec ? srcRec->guest_span : 0ull)
                    : rehydrate ? 0ull : toldSize ? toldSize : sizes.accelerationStructureSize;
    rec->built_tlas_seq = rt->tlasSeq;
    id<MTLAccelerationStructure> dstAs = rec->as;
    id<MTLAccelerationStructure> srcAs = canRefit ? srcRec->as : nil;
    uint64_t primPtrsGpu = rec->primPtrs.gpuAddress;
    uint64_t geomBasesGpu = outOfLineVerts ? vertsGpu : 0ull;
    uint64_t recAsSize = rec->as_size;
    // Snapshot before upsert. Defer slotAuxBuf zeroing until !reuse so reused direct refits
    // skip the 16B Blit (rt_finish_direct clears aux[2] err_code on the GPU).
    uint32_t oldSlot = rec->hash_slot;
    GpuRtBlasEntry prior = {0};
    if (canRefit && srcRec == rec && rec->directMap && oldSlot < XN_RT_BLAS_HASH_SIZE)
      prior = rt->blasShadow[oldSlot];
    GpuRtBlasEntry blasEnt;
    uint32_t hashSlot = blasHashUpsert(rt, ops, dstVa, dstAs.gpuResourceID._impl,
                                       primPtrsGpu, geomBasesGpu, hashGeomCount, maxTris, 3u | (effOpq ? 8u : 0u), NO, &blasEnt);
    rec->hash_slot = hashSlot;

    // Schedule async compacted-size query for newly built non-updatable BLASes >= 16 KiB.
    uint32_t cSlot = (!canRefit) ? scheduleCompactQueryLocked(rt, ops, rec, dstVa, hashSlot, curTkt, endedTkt) : UINT32_MAX;

    if (jb->is_static) rt->statStaticBlasBuilds++;
    else rt->statBlasBuilds++;
    uint64_t blasEntOff = (uint64_t)hashSlot * sizeof(GpuRtBlasEntry);
    [retainPool addObject:desc];
    [retainPool addObject:dstAs];
    if (srcAs) [retainPool addObject:srcAs];

    exArgs[nActive] = (RtExtractBlasArgs){
      .window_gpu = winGpu,
      .blas_guest_va = dstVa,
      .out_verts_gpu = vertsGpu,
      .out_ptrs_gpu = primPtrsGpu,
      .out_cnt_gpu = rt->blasHashBuf.gpuAddress + blasEntOff + offsetof(GpuRtBlasEntry, indexed_tris),
      .out_aux_gpu = rt->slotAuxBuf.gpuAddress + (uint64_t)hashSlot * sizeof(RtBlasSlotAux),
      .max_tris = maxTris,
      .hint_root = jb->hint_root,
      .opq_cap = effOpq,
      .nonopq_cap = effNonOpq
    };
    uint64_t jobOffset = 0;
    NSData *shape = planDirect(rt, jb, &exArgs[nActive], &batch, &jobOffset);
    if (rt->only && !shape) {
      uint32_t few = 0;
      for (uint32_t g = 0; jb->geoms && jb->build && g < jb->build->geom_count; g++) few += jb->geoms[g].index_count < 3u;
      xnHuntCase(XN_HUNT_A18, dstVa, jb->build ? jb->build->geom_count : 0u);
      if (few) xnHuntCase(XN_HUNT_A18Z, dstVa, few);
      pthread_mutex_unlock(&rt->mu);
      invalidateBlasVa(rt, ops, dstVa, kRtDropPlan);
      continue;
    }
    if (rt->statsSuffix) exArgs[nActive].stats = rt->tableBuf.gpuAddress + sizeof(GpuRtTable);
    const char srcBy = srcRec ? srcRec->made_by : 0; const uint32_t srcSeq = srcRec ? srcRec->made_seq : 0u, srcFlags = srcRec ? srcRec->directFlags : 0u; const BOOL srcShape = srcRec && srcRec->directShape, wasRefit = canRefit;
    const BOOL offOn = offAll && shape && maxTris >= g_xn_rt_off_min && !rec->offNever;   // RT_OFF
    BOOL offSlim = !allowUpd || __atomic_load_n(&g_xn_rt_off, __ATOMIC_RELAXED) == 3u;   // an object that is never updated loses nothing
    if (canRefit && !shape && srcRec->offNan) canRefit = NO;
    if (canRefit && (shape || srcRec->directShape)) {
      canRefit = shape && execRtDirectRefit(jb->build, srcRec->directFlags, srcRec->directShape.bytes,
                                            (uint32_t)(srcRec->directShape.length / sizeof(ExecRtDirectShape)), shape.bytes);
      if (canRefit && srcRec->offNan != offOn) canRefit = NO;
      if (canRefit && offOn && (srcRec != rec || srcAs != dstAs || srcRec->offVerts != vertsGpu)) canRefit = NO;   // the places in the corners before are not there
      if (canRefit && offOn && srcRec->hash_slot < XN_RT_BLAS_HASH_SIZE) {
        uint32_t *w = (uint32_t *)rt->wokeBuf.contents + 4 + 4u * srcRec->hash_slot;
        uint32_t over = __atomic_exchange_n(w, 0u, __ATOMIC_RELAXED), empty = __atomic_exchange_n(w + 1, 0u, __ATOMIC_RELAXED), again = __atomic_exchange_n(w + 2, 0u, __ATOMIC_RELAXED), told = __atomic_exchange_n(w + 3, 0u, __ATOMIC_RELAXED), room = rtOffRoom(maxTris, YES);
        if (told > 2u) { empty = (uint32_t)(empty * 2ull / told); again = (uint32_t)(again * 2ull / told); }   // several updates ended since the last look (two reports each): their mean
        const BOOL fresh = srcRec->offSeen; srcRec->offSeen = endedTkt >= srcRec->offTicket;   // what is there before the tree's own build has ended speaks of the tree before
        // Keep the full tree if too many empty triangles may return at once for the reserve.
        if (!srcRec->offSlim && fresh && again > room / 2u) { if (!srcRec->offRestless) rt->offRestless++; srcRec->offRestless = YES; }
        if (!srcRec->offSlim && fresh && told) srcRec->offWatch = empty < room + maxTris / 4u ? 0u : srcRec->offWatch ? srcRec->offWatch : MAX(rt->tlasSeq, 1u);   // seen a quarter empty: from now on looked at in every update, until it is built without them or is not any more
        if (over) {   // more lived again than there were empty places: with everything from now on. Also when the report is about the tree before: it is the same object
          canRefit = NO; rec->offNever = YES;
          if (++rt->offLate <= 40u) fprintf(stderr, "[RT_OFF] LOST f3d=%llu object %llx of %u triangles: %u without a place, its tree was %u scene builds old; built with everything from now on\n",
                                            (unsigned long long)xnProf3dFrame(), (unsigned long long)dstVa, maxTris, over, rt->tlasSeq - srcRec->offSeq);
        } else if (srcRec->offSlim && fresh && again > room / 2u) { canRefit = NO; rt->wokeBuilds++; }   // not steady any more: with everything, until it is
        else if (fresh && !srcRec->offSlim && !srcRec->offRestless && srcRec->offWatch && empty >= room + maxTris / 4u && rt->tlasSeq - srcRec->offSeq > 60u && rt->tlasSeq - srcRec->offWatch > 50u && rtOffMayBuildLocked(rt, maxTris)) { canRefit = NO; offSlim = YES; rt->offBuilds++; g_xn_rt_off_slim++;
          const uint32_t z = maxTris < 4096u ? 0u : MIN(20u - (uint32_t)__builtin_clz(maxTris), 5u); g_rt_off_size[z].n++; g_rt_off_size[z].tris += maxTris; g_rt_off_size[z].out += empty - MIN(empty, room); }   // a quarter of the tree is empty: worth one build
      }   // RT_OFF was switched: built anew once
      if (!canRefit) updWhy = kRtUpdDirect;
    }
    rec->directMap = shape != nil;
    if (shape) {
      blasEnt.flags |= 16u;
      rt->blasShadow[hashSlot].flags = blasEnt.flags;
    }
    BOOL reuse = shape && canRefit && hashSlot == oldSlot && execRtSameDirectBinding(&prior, &blasEnt);
    if (shape) exArgs[nActive].reuse_map = reuse;
    rec->directShape = allowUpd ? shape : nil;
    rec->directFlags = jb->build_flags;
    if (retiredOldAs) {
      if (markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, YES, NULL, RSL_W_REBUILT, dstVa) > 0u) rt->statTopoRealloc++;
    } else if (!wasNew && !wasBad && !hadPriorAs && !reusedInPlace) {
      // Transitioned from empty dummyBlas entry to a newly allocated BLAS AS (resource ID changed, dummyBlas never retired).
      if (markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, NO, NULL, RSL_W_NONE, 0ull) > 0u) rt->statTopoRealloc++;
    } else if (wasNew || wasBad) {
      if (markTlasTopoForNewBlasLocked(rt, ops) > 0u) {
        if (wasNew) rt->statTopoNew++;
        else rt->statTopoRealloc++;
      }
    }
    // Note: when reusedInPlace && !wasNew && !wasBad, rec->as and its gpuResourceID are unchanged; Metal 4 TLAS
    // refit reads the updated BLAS root AABB in place without needing a full TLAS rebuild.
    if (rt->places && !canRefit)   // every object built in full: who asked, and why an update was not one
      fprintf(stderr, "[RT_FULL] f3d=%llu dst=%llx src=%llx asked=%s flags=%x known=%d tris=%u%s%s geoms=%u src(by=%c age=%u flags=%x shape=%d can=%d)\n", (unsigned long long)xnProf3dFrame(),
              (unsigned long long)dstVa, (unsigned long long)srcVa, jb->is_static ? "ours" : isUpdate ? "update" : "build", jb->build_flags, !wasNew, maxTris, isUpdate ? " why=" : "",
              !isUpdate ? "" : updWhy == kRtUpdNoSrc ? "nosrc" : updWhy == kRtUpdSrcNotUpdatable ? "srcfixed" : updWhy == kRtUpdShape ? "tris" : updWhy == kRtUpdRealloc ? "realloc" : "direct",
              jb->build ? jb->build->geom_count : 0u, srcBy ? srcBy : '-', rt->tlasSeq - srcSeq, srcFlags, srcShape, wasRefit);
    if (offAll && (wasNew || hashSlot != oldSlot) && hashSlot < XN_RT_BLAS_HASH_SIZE) memset((uint32_t *)rt->wokeBuf.contents + 4 + 4u * hashSlot, 0, 16);   // the place in the table was another object's: its last reports are not about this one
    if (!canRefit) { rec->offSlim = offSlim; rec->offRestless = NO; rec->offNan = offOn && !rec->offNever; rec->offVerts = vertsGpu; rec->offTicket = curTkt; rec->offSeq = rt->tlasSeq; rec->offSeen = NO; rec->offWatch = 0u; rec->offTurn = 0u; }   // RT_OFF
    else if (srcRec != rec) { rec->offNan = srcRec->offNan; rec->offSlim = srcRec->offSlim; }
    // A tree with all its triangles needs nothing of RT_OFF in an update: its corners and numbers are what the plain decode writes, its marks stay those of the build. It is only looked at to see whether a build without the
    // empty ones would pay: in every update at first and while it is a quarter empty, else in one of four.
    const BOOL offLook = !canRefit || rec->offSlim || rec->offWatch || rt->tlasSeq - rec->offSeq <= 75u || ++rec->offTurn % 4u == 0u;
    if (rec->offNan && shape && !offLook) g_rt_off_plain++;
    if (rec->offNan && shape && offLook) {
      ExecRtDirectJob *dj = (ExecRtDirectJob *)((char *)batch.jobs.mutableBytes + jobOffset);
      const uint32_t nj = exArgs[nActive].direct_count, base = (uint32_t)(jobOffset / sizeof(ExecRtDirectJob));
      if (!offJobs) { offJobs = [NSMutableData data]; offBins = [NSMutableData data]; }
      const uint32_t bin0 = (uint32_t)(offBins.length / sizeof(RtOffBin));
      RtOffBin two[2] = {{.room = rtOffRoom(effOpq, allowUpd), .whole = !rec->offSlim}, {.room = rtOffRoom(maxTris - effOpq, allowUpd), .whole = !rec->offSlim}};
      if (canRefit) for (int k = 0; k < 2; k++) { two[k].slot = rt->wokeBuf.gpuAddress + 16u + 16ull * hashSlot; two[k].sums = rt->wokeBuf.gpuAddress; two[k].lists = ++offLists; }   // a number for now, the address comes with the lists
      [offBins appendBytes:two length:sizeof two];
      offJobs.length = (base + nj) * sizeof(RtOffJob);
      RtOffJob *oj = (RtOffJob *)offJobs.mutableBytes + base;
      for (uint32_t j = 0; j < nj; j++) {
        dj[j].stride |= 0x10000u | (canRefit ? 0x20000u : 0u);
        oj[j] = (RtOffJob){primPtrsGpu + (dj[j].output - vertsGpu) / 36u * 4u, 0x80000000u | j << 17, bin0 + ((jb->geoms[j].geom_flags & EXEC_RT_GEOM_OPAQUE) && effOpq ? 0u : 1u), vertsGpu + vertsBytes + (dj[j].output - vertsGpu) / 36u, 0};
      }
      exArgs[nActive].reuse_map |= 2u;
      g_rt_off_did[canRefit]++;
    }
    rec->made_by = canRefit ? 'U' : 'B'; rec->made_seq = rec->offLastSeq = rt->tlasSeq; rec->offLast = curTkt;
    if (__builtin_expect(healthOn || rec->health || (canRefit && srcRec->health), 0)) {   // RT_HEALTH: which tree this record holds from now on, and what is done to it. It decides nothing
      RthStats *hs = &rt->health;
      if (!canRefit) {   // a tree of its own, from these corners
        ExecRtHealth *h = nil;
        if (healthOn && rec->allow_update) {
          h = [ExecRtHealth new];
          h->va = dstVa; h->f3d = (uint32_t)xnProf3dFrame(); h->flags = jb->build_flags; h->slot = UINT32_MAX; h->t.tris = maxTris; h->t.by_off = rec->offNan && rec->offSlim;
          hs->builds++; hs->build_tris += maxTris;
          if (!shape) hs->unchecked[2]++;   // not decoded by our own job in front of the build: its corners are not there yet when a look would run
          else if (!rthLookLocked(rt, h, vertsGpu, curTkt, NO, healthJobs, healthLooks)) hs->unchecked[0]++;
        }
        rec->health = h;
      } else {           // srcRec's tree, updated; if into another record, that one holds it now as well
        ExecRtHealth *h = srcRec->health;
        if (srcRec != rec) rec->health = h;
        if (!h) hs->updates_unknown += healthOn;
        else if (rthUpdated(hs, &h->t, dstVa) && healthOn && shape && h->slot == UINT32_MAX && rthLookLocked(rt, h, vertsGpu, curTkt, YES, healthJobs, healthLooks)) rthLooked(&h->t);   // does it have its shape now?
      }
    }
    if (canRefit) rt->statRefits++;
    if (isUpdate) {
      rt->statBlasUpdReq++;
      if (canRefit) rt->statBlasUpdRefit++;
      else rt->statBlasUpdRebuild[updWhy]++;
    }
    pthread_mutex_unlock(&rt->mu);
    if (!reuse) {
      RtBlasSlotAux zeroAux = {0};
      ops->write_buf(ops->ctx, rt->slotAuxBuf, (uint64_t)hashSlot * sizeof(RtBlasSlotAux), &zeroAux, sizeof zeroAux);
      ops->write_buf(ops->ctx, rt->blasHashBuf, blasEntOff, &blasEnt, sizeof blasEnt);
    }
    prep[nActive] = (PrepBlas){
      .jobOffset = jobOffset,
      .desc = desc,
      .dstAs = dstAs,
      .srcAs = srcAs,
      .scratchLen = canRefit ? sizes.refitScratchBufferSize : sizes.buildScratchBufferSize,
      .dstVa = dstVa,
      .asSize = recAsSize,
      .maxTris = maxTris,
      .hashSlot = hashSlot,
      .compactSlot = cSlot,
      .postGpu = jb->post_gpu,
      .canRefit = canRefit,
      .isStatic = jb->is_static
    };
    nActive++;
  }

  if (nActive > 0u) {
    // 1. Ensure guest BVH builder dispatches & blasHashBuf writes are visible, then batch-extract triangles.
    ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit, MTLStageDispatch, YES);
    // rt_finish_direct (exec_rt_direct.inc) reads the decode error
    // word, the prior `indexed` and the job array; it writes `indexed` (blasHashBuf), the primitive map (primPtrs),
    // RtTrace stats and, ONLY for a job without decode jobs (a.jobs == 0), the decoded vertices. The AS stage reads
    // only the decoded vertices (vertexBuffer / primitiveDataBuffer) and the source AS. So when every active job is a
    // direct job with an uploaded job array, nothing the AS stage consumes is written by the finish: one barrier
    // Dispatch -> Dispatch|AS after the decode orders both the finish and the builds/refits after the decode, and the
    // finish runs beside the AS stage instead of ahead of it. The final AS|Dispatch|Blit barrier orders the finish
    // before every later reader (TLAS conversion, ray queries). The finish itself is NOT skipped: for reuse_map=1 it
    // still unpublishes a BLAS whose decode failed this frame (indexed = 0) and republishes / remaps one whose prior
    // build failed (published != count); both depend on GPU-only data.
    BOOL overlapFinish = NO;
    if (batch.jobs.length) {
      uint64_t jobsGpu = ops->upload_bytes(ops->ctx, batch.jobs.bytes, batch.jobs.length);
      uint64_t offJobsGpu = 0, offBinsGpu = 0;
      if (offJobs) {   // RT_OFF
        const uint64_t lists = offLists ? ops->alloc_scratch(ops->ctx, offLists * 2ull * RT_OFF_CAP * 8ull) : 0ull;
        RtOffBin *b = offBins.mutableBytes;
        for (uint32_t k = 0; k < offBins.length / sizeof *b; k++) if (b[k].lists) { b[k].cap = lists ? RT_OFF_CAP : 0u; b[k].lists = lists ? lists + (b[k].lists - 1u) * 2ull * RT_OFF_CAP * 8ull : 0ull; }   // no lists: nothing can be lent, counted as without a place
        offJobs.length = batch.jobs.length / sizeof(ExecRtDirectJob) * sizeof(RtOffJob);
        offJobsGpu = ops->upload_bytes(ops->ctx, offJobs.bytes, offJobs.length); offBinsGpu = ops->upload_bytes(ops->ctx, offBins.bytes, offBins.length);
        ops->add_resident(ops->ctx, rt->wokeBuf);
        if (!offJobsGpu || !offBinsGpu) jobsGpu = 0ull;   // as without room for the jobs themselves: these objects stay out of the scene
      }
      for (unsigned k = 0; k < 2; ++k) {
        NSData *tiles = batch.tiles[k];
        if (!jobsGpu || !tiles.length) continue;
        uint64_t tilesGpu = ops->upload_bytes(ops->ctx, tiles.bytes, tiles.length);
        if (!tilesGpu) continue;
        uint64_t buffers[] = {jobsGpu, tilesGpu, offJobsGpu, offBinsGpu};
        ops->need_stage(ops->ctx, MTLStageDispatch);
        ops->dispatch_kernel(ops->ctx, offJobs ? rt->psoWoke[k] : k ? rt->psoRehydrate : rt->psoDirect, buffers, offJobs ? 4u : 2u,
                             MTLSizeMake(64u * (tiles.length / sizeof(ExecRtDirectTile)), 1, 1));
        for (uint32_t i = 0; i < nActive; ++i) {
          if (exArgs[i].direct_count && exArgs[i].rehydrate == k)
            exArgs[i].direct_jobs = jobsGpu + prep[i].jobOffset;
        }
      }
      if (offLists && jobsGpu) {   // RT_OFF: revived triangles into empty places
        ops->barrier(ops->ctx, MTLStageDispatch, MTLStageDispatch, NO);
        NSMutableData *lend = [NSMutableData data]; const RtOffBin *const b = offBins.bytes;   // 64 lanes each: bin, first lane. A tree with all its triangles only reports, a new one does nothing here
        for (uint32_t k = 0; k < offBins.length / sizeof *b; k++) if (b[k].slot) for (uint32_t at = 0; at < (b[k].whole ? 64u : RT_OFF_CAP); at += 64u) { const uint32_t t[2] = {k, at}; [lend appendBytes:t length:sizeof t]; }
        const uint64_t lendGpu = ops->upload_bytes(ops->ctx, lend.bytes, lend.length);
        uint64_t buffers[] = {jobsGpu, lendGpu, offJobsGpu, offBinsGpu};
        ops->need_stage(ops->ctx, MTLStageDispatch);
        if (!lendGpu) fprintf(stderr, "[RT_OFF] no memory for the list of the lender: triangles that live again are missing in this update\n");
        else ops->dispatch_kernel(ops->ctx, rt->psoLend, buffers, 4u, MTLSizeMake(64u * (lend.length / 8u), 1, 1));
      }
      // Every active job decoded on the GPU (none takes the finish's vertex zero-fill or the guest extractor).
      overlapFinish = execRtFinishOverlap(exArgs, nActive) != 0;
      ops->barrier(ops->ctx, MTLStageDispatch,
                   overlapFinish ? (MTLStageDispatch | MTLStageAccelerationStructure) : MTLStageDispatch, NO);
      if (ops->cut) ops->cut(ops->ctx);
      // RT_HEALTH: one job reads the corners the decode has just written (behind the wait above) and writes only words of our own, beside the finish and the builds.
      // Nothing on the GPU reads those words; the processor does, once this ticket has ended (rthDrainLocked).
      if (__builtin_expect(healthJobs.length && jobsGpu, 0)) {
        const RthJob *hj = healthJobs.bytes; const uint32_t nj = (uint32_t)(healthJobs.length / sizeof *hj);
        NSMutableData *tl = [NSMutableData data];
        for (uint32_t k = 0; k < nj; k++) { const NSUInteger at = tl.length; tl.length = at + rthTileCount(hj[k].tris) * sizeof(RthTile); rthTiles((RthTile *)((char *)tl.mutableBytes + at), k, hj[k].tris); }
        const uint64_t hjGpu = tl.length ? ops->upload_bytes(ops->ctx, healthJobs.bytes, healthJobs.length) : 0ull, htGpu = hjGpu ? ops->upload_bytes(ops->ctx, tl.bytes, tl.length) : 0ull;
        if (htGpu) {
          const uint64_t buffers[] = {hjGpu, htGpu};
          ops->add_resident(ops->ctx, rt->healthBuf);
          ops->need_stage(ops->ctx, MTLStageDispatch);
          ops->dispatch_kernel(ops->ctx, rt->psoHealth, buffers, 2u, MTLSizeMake((NSUInteger)RTH_LANES * (tl.length / sizeof(RthTile)), 1, 1));
          healthSent = YES;
        }
      }
    }
    // Group like jobs without changing AS build order. The fallback only
    // runs for unsupported beside-mode inputs or guest-only static BLASes.
    uint32_t split = 0;
    for (uint32_t i = 0; i < nActive; ++i) {
      if (!exArgs[i].direct_count) continue;
      RtExtractBlasArgs tmp = exArgs[split];
      exArgs[split++] = exArgs[i];
      exArgs[i] = tmp;
    }
    uint64_t argsGpu = ops->upload_bytes(ops->ctx, exArgs, (uint64_t)nActive * sizeof(*exArgs));
    ops->need_stage(ops->ctx, MTLStageDispatch);
    if (split) ops->dispatch_kernel(ops->ctx, rt->psoFinish, &argsGpu, 1u, MTLSizeMake(split * 64u, 1, 1));
    if (!rt->only && nActive > split) {
      argsGpu += split * sizeof(*exArgs);
      ops->dispatch_kernel(ops->ctx, rt->psoExtractBlas, &argsGpu, 1u, MTLSizeMake((nActive - split) * 64u, 1, 1));
    }
    if (!overlapFinish) ops->barrier(ops->ctx, MTLStageDispatch, MTLStageAccelerationStructure, NO);
    if (split) {
      pthread_mutex_lock(&rt->mu);
      if (overlapFinish) rt->statFinishOverlap++;
      else rt->statFinishSerial++;
      pthread_mutex_unlock(&rt->mu);
    }

    // take() already gives disjoint ticket-owned GPU ranges. Reserve a
    // single span for small batches, keeping the existing chunk lifetime
    // and the same AS barriers. Never replace an in-flight chunk.
    uint64_t span = 0;
    for (uint32_t k = 0; k < nActive; k++) {
      if (!execRtScratchAppend(&span, prep[k].scratchLen, &prep[k].scratchOffset)) {
        span = 0;
        break;
      }
    }
    uint64_t scratch = span ? ops->alloc_scratch(ops->ctx, span) : 0;

    // 2. Encode all Metal 4 BLAS builds/refits on the acceleration structure stage.
    id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
    BOOL anyCompactQuery = NO;
    for (uint32_t k = 0; k < nActive; k++) {
      uint64_t sLen = prep[k].scratchLen;
      uint64_t sGpu = !sLen ? 0 : scratch ? scratch + prep[k].scratchOffset
                                        : ops->alloc_scratch(ops->ctx, sLen);
      MTL4BufferRange scratchRange = MTL4BufferRangeMake(sGpu, sLen);
      { const uint32_t full = prep[k].canRefit && prep[k].srcAs ? 0u : 2u;
        __atomic_fetch_add(&g_xn_rt_counted[full], 1u, __ATOMIC_RELAXED); __atomic_fetch_add(&g_xn_rt_counted[full + 1u], prep[k].maxTris, __ATOMIC_RELAXED); }
      execRtStepBuild(ops->cur_ticket ? ops->cur_ticket(ops->ctx) : 0ull, prep[k].dstVa, prep[k].maxTris, prep[k].canRefit && prep[k].srcAs, 0, prep[k].srcAs == prep[k].dstAs);
      if (prep[k].canRefit && prep[k].srcAs) {
        [enc refitAccelerationStructure:prep[k].srcAs
                             descriptor:prep[k].desc
                            destination:(prep[k].srcAs == prep[k].dstAs ? nil : prep[k].dstAs)
                          scratchBuffer:scratchRange
                                options:MTLAccelerationStructureRefitOptionVertexData];
      } else {
        [enc buildAccelerationStructure:prep[k].dstAs descriptor:prep[k].desc scratchBuffer:scratchRange];
        if (prep[k].compactSlot != UINT32_MAX) anyCompactQuery = YES;
      }
      // a guest size query rides on refits too (deferred WRITE_COMPACT_SIZE of an updated BLAS).
      if (prep[k].postGpu && *prep[k].postGpu) anyCompactQuery = YES;
    }
    if (anyCompactQuery) {
      ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure, NO);
      id<MTL4ComputeCommandEncoder> cenc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
      uint64_t cBase = rt->compactSizeBuf ? rt->compactSizeBuf.gpuAddress : 0ull;
      uint32_t posted = 0;
      for (uint32_t k = 0; k < nActive; k++) {
        // Guest and private compaction sizes share the AS dependency.
        // Use the exact object held by this build, even under cache eviction.
        if (prep[k].postGpu && *prep[k].postGpu) {
          [cenc writeCompactedAccelerationStructureSize:prep[k].dstAs
                                               toBuffer:MTL4BufferRangeMake(*prep[k].postGpu, 8)];
          *prep[k].postGpu = 0;
          ++posted;
        }
        if (prep[k].compactSlot == UINT32_MAX || !rt->compactSizeBuf) continue;
        [cenc writeCompactedAccelerationStructureSize:prep[k].dstAs
                                             toBuffer:MTL4BufferRangeMake(cBase + (uint64_t)prep[k].compactSlot * 8ull, 8ull)];
      }
      if (posted) {
        pthread_mutex_lock(&rt->mu);
        rt->postQueries += posted;
        pthread_mutex_unlock(&rt->mu);
      }
    }
    ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit,
                 MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit, YES);
  }
  if (__builtin_expect(healthLooks.count && !healthSent, 0)) {   // RT_HEALTH: no room for the decode's lists or for the look's own: these looks saw nothing
    pthread_mutex_lock(&rt->mu);
    for (ExecRtHealth *h in healthLooks) h->lost = YES;
    pthread_mutex_unlock(&rt->mu);
  }

  free(prep);
  free(exArgs);
  [retainPool removeAllObjects];
}

static void buildDynamicBlases(ExecRt *rt, const ExecRtOps *ops,
                          const ExecBuildAS *const *builds, uint32_t nbuilds,
                          const ExecRtGeom *geoms, uint32_t ngeoms, uint64_t *post) {
  if (!rt || !rt->enabled || !ops || !builds || !nbuilds) return;
  RtBuildJob batch[EXEC_RT_BLAS_RUN_CAP];
  uint32_t nb = 0u;
  uint64_t batchVerts = 0ull;

  for (uint32_t bi = 0; bi < nbuilds; bi++) {
    const ExecBuildAS *b = builds[bi];
    if (!b || b->type != EXEC_RT_TYPE_BLAS) continue;
    uint64_t dstVa = b->dst_va & kRtVaMask;
    if (!dstVa) continue;
    uint64_t srcVa = ((b->flags & EXEC_RT_BUILD_PERFORM_UPDATE) && b->src_va) ? (b->src_va & kRtVaMask) : dstVa;

    // Flush queued batch if this build aliases any already-queued dst_va (preserves exact sequential semantics).
    BOOL collides = NO;
    for (uint32_t k = 0; k < nb; k++) {
      if (batch[k].dst_va == dstVa || batch[k].dst_va == srcVa) { collides = YES; break; }
    }
    if (collides && nb > 0u) {
      buildBlasBatch(rt, ops, batch, nb);
      nb = 0u; batchVerts = 0ull;
    }

    if (!geoms || !b->geom_count || b->first_geom > ngeoms || b->geom_count > ngeoms - b->first_geom) {
      // geom_count == 0 is used by gfx_cmdlist.c to signal procedural AABB / unsupported BLAS.
      invalidateBlasVa(rt, ops, dstVa, kRtDropNoGeom);
      continue;
    }

    uint64_t totalTris64 = 0ull;
    uint64_t opqTris64 = 0ull;
    uint64_t nonOpqTris64 = 0ull;
    for (uint32_t i = 0; i < b->geom_count; i++) {
      const ExecRtGeom *g = &geoms[b->first_geom + i];
      uint32_t tc = 0u;
      if (g->index_va && g->index_count >= 3u) tc = g->index_count / 3u;
      else if (g->vertex_va && g->vertex_count >= 3u) tc = g->vertex_count / 3u;
      totalTris64 += tc;
      { static uint64_t seen, once; once += (g->geom_flags & EXEC_RT_GEOM_NO_DUP_ANYHIT) != 0u;   // exec thread
        if (++seen == 4096u || seen == 262144u) fprintf(stderr, "[RT_REPEAT] the game marks %llu of %llu geometries \"report each triangle once\"\n", (unsigned long long)once, (unsigned long long)seen); }
      if (g->geom_flags & EXEC_RT_GEOM_OPAQUE) opqTris64 += tc;
      else nonOpqTris64 += tc;
    }
    if (totalTris64 > EXEC_RT_BVH_MAX_TRIS) {
      invalidateBlasVa(rt, ops, dstVa, kRtDropTooMany);
      continue;
    }
    uint32_t totalTris = (uint32_t)totalTris64;
    uint64_t needVerts = (uint64_t)totalTris * 36ull;
    if (nb >= 128u || (nb > 0u && batchVerts + needVerts > kRtDynBatchScratchCap)) {
      buildBlasBatch(rt, ops, batch, nb);
      nb = 0u; batchVerts = 0ull;
    }
    batch[nb++] = (RtBuildJob){
      .build = b,
      .geoms = geoms + b->first_geom,
      .post_gpu = (post && post[bi]) ? &post[bi] : NULL,
      .dst_va = dstVa,
      .src_va = b->src_va & kRtVaMask,
      .hdr_sig = 0ull,
      .max_tris = totalTris,
      .opq_tris = (uint32_t)opqTris64,
      .nonopq_tris = (uint32_t)nonOpqTris64,
      .hint_root = 0u,
      .build_flags = b->flags,
      .is_static = NO,
      .is_empty = (totalTris == 0u)
    };
    batchVerts += needVerts;
  }
  if (nb > 0u) {
    buildBlasBatch(rt, ops, batch, nb);
  }
}

void execRtBuildBlasBatch(ExecRt *rt, const ExecRtOps *ops,
                          const ExecBuildAS *const *builds, uint32_t nbuilds,
                          const ExecRtGeom *geoms, uint32_t ngeoms) {
  buildDynamicBlases(rt, ops, builds, nbuilds, geoms, ngeoms, NULL);
}

// Compare physical pages on the executor timeline. Guest VA inequality
// alone cannot rule out aliases through a second mapping.
static BOOL disjointPages(Mem *mem, uint32_t output, uint64_t va, uint64_t bytes) {
  if (!va || !bytes || va >= (1ull << 40) || bytes > (1ull << 40) - va) return NO;
  for (uint64_t p = va & ~(MEM_PAGE - 1); p < va + bytes; p += MEM_PAGE) {
    uint32_t page = memGpuPageAt(mem, p);
    if (page == output || page == MEM_NONE) return NO;
  }
  return YES;
}

static BOOL independentInputs(Mem *mem, uint32_t output, const ExecRtGeom *g, uint32_t count) {
  for (uint32_t j = 0; j < count; ++j, ++g) {
    // Compare the entire addressable packed stream, including the
    // variable-length tail, using exactly the bound passed to the GPU.
    if ((g->index_format != 53 && g->index_format != 57 && g->index_format != 42) ||
        (g->vertex_format != 6 && g->vertex_format != 16) ||
        g->index_count < 3 || g->index_count / 3 > 131072u ||
        !g->vertex_count || g->vertex_stride > 65535) return NO;
    uint64_t prefix = g->vertex_format == 16 ? 32 : 0;
    uint64_t vb = prefix + (g->vertex_count - 1ull) * (g->vertex_stride & 0x7fffu) + (prefix ? 8 : 12);
    uint64_t ib = directIndexBytes(mem, g);
    if (!disjointPages(mem, output, g->vertex_va - prefix, vb) ||
        !disjointPages(mem, output, g->index_va, ib) ||
        (g->transform_va && !disjointPages(mem, output, g->transform_va, 48))) return NO;
  }
  return YES;
}

uint32_t execRtBuildPairs(ExecRt *rt, const ExecRtOps *ops,
                          const ExecStream *s, uint32_t first, uint32_t end) {
  if (!rt || !rt->enabled || !rt->only || !s->rt_geoms) return 0;
  uint32_t limit = execRtPairPrefix(s, first, end, MEM_PAGE);
  if (limit < 2) return 0;
  const ExecBuildAS *builds[EXEC_RT_PAIR_LIMIT];
  uint64_t post[EXEC_RT_PAIR_LIMIT];
  uint32_t n = 0, output = MEM_NONE;
  for (; n < limit; ++n) {
    const ExecOp *pair = &s->ops[first + n * 2];
    const ExecBuildAS *b = &s->build_as[pair[0].at];
    const ExecCopyAS *q = &s->copy_as[pair[1].at];
    if (!n) output = memGpuPageAt(rt->mem, q->dst_va);
    post[n] = directSpan(rt->mem, q->dst_va, 8).address;
    if (!post[n] || memGpuPageAt(rt->mem, b->dst_va) == output ||
        !independentInputs(rt->mem, output, s->rt_geoms + b->first_geom, b->geom_count)) break;
    builds[n] = b;
  }
  if (n < 2) return 0;
  buildDynamicBlases(rt, ops, builds, n, s->rt_geoms, s->nrt_geoms, post);
  // A rejected/empty build did not encode its query. Preserve the
  // usual missing-AS handling, including the isolated zero fill.
  for (uint32_t k = 0; k < n; ++k)
    if (post[k]) execRtCopyAS(rt, ops, &s->copy_as[s->ops[first + 2*k + 1].at]);
  return n;
}

// physical-page checks for the deferred-query BLAS run (exec_rt_batch.h covers VA keys). Size queries are
// no-ops outside only mode, so beside mode accepts. Mirrors execRtBuildPairs: a build encoded before a deferred query
// must not read (direct inputs) or own (dst page) the page the query writes.
int execRtBatchBuildOk(ExecRt *rt, const ExecStream *s, const ExecBuildAS *b, const ExecCopyAS *const *pend, uint32_t npend) {
  if (!rt || !rt->enabled || !rt->only) return 1;
  if (!s || !s->rt_geoms || !b->geom_count || b->first_geom >= s->nrt_geoms ||
      b->geom_count > s->nrt_geoms - b->first_geom) return 0;
  for (uint32_t c = 0; c < npend; ++c) {
    uint32_t output = memGpuPageAt(rt->mem, pend[c]->dst_va);
    if (output == MEM_NONE || memGpuPageAt(rt->mem, b->dst_va) == output ||
        !independentInputs(rt->mem, output, s->rt_geoms + b->first_geom, b->geom_count)) return 0;
  }
  return 1;
}

int execRtBatchCompactOk(ExecRt *rt, const ExecCopyAS *q, const ExecBuildAS *const *builds, uint32_t nb,
                         const ExecCopyAS *const *pend, uint32_t npend) {
  if (!rt || !rt->enabled || !rt->only) return 1;
  if (!directSpan(rt->mem, q->dst_va, 8).address) return 0;
  uint32_t output = memGpuPageAt(rt->mem, q->dst_va);
  if (output == MEM_NONE) return 0;
  for (uint32_t k = 0; k < nb; ++k)
    if (memGpuPageAt(rt->mem, builds[k]->dst_va) == output) return 0;
  // Two words alias physically iff same backing page and same in-page offset (8B aligned, so no partial overlap).
  for (uint32_t c = 0; c < npend; ++c)
    if (memGpuPageAt(rt->mem, pend[c]->dst_va) == output &&
        ((pend[c]->dst_va ^ q->dst_va) & (MEM_PAGE - 1)) == 0) return 0;
  return 1;
}

// RT_JOIN: may this later build be encoded in front of the run's size queries and the small copies behind them? By physical page:
// it must not read or own a page that a query or a copy writes, nor own one that a copy reads.
int execRtJoinTailOk(ExecRt *rt, const ExecStream *s, const ExecBuildAS *b, const ExecCopyAS *const *q, uint32_t nq,
                     const ExecCopy *const *c, uint32_t nc) {
  if (!rt || !rt->enabled || !rt->only || !s || !s->rt_geoms || !b->geom_count || b->first_geom >= s->nrt_geoms ||
      b->geom_count > s->nrt_geoms - b->first_geom) return 0;
  const uint32_t own = memGpuPageAt(rt->mem, b->dst_va);
  uint32_t page[EXEC_RT_BLAS_RUN_CAP + EXEC_RT_JOIN_COPIES], n = 0u;
  if (nq > EXEC_RT_BLAS_RUN_CAP || nc > EXEC_RT_JOIN_COPIES) return 0;
  for (uint32_t k = 0; k < nq + nc; ++k) {
    const uint64_t va = k < nq ? q[k]->dst_va : c[k - nq]->to_va, bytes = k < nq ? 8u : c[k - nq]->bytes;
    const uint32_t p = memGpuPageAt(rt->mem, va);
    if (p == MEM_NONE || p == own || (va & (MEM_PAGE - 1)) + bytes > MEM_PAGE) return 0;
    if (k >= nq) {
      const uint64_t f = c[k - nq]->from_va;
      if ((f & (MEM_PAGE - 1)) + bytes > MEM_PAGE || memGpuPageAt(rt->mem, f) == own) return 0;
    }
    uint32_t i = 0u;
    while (i < n && page[i] != p) ++i;
    if (i == n) page[n++] = p;
  }
  for (uint32_t i = 0; i < n; ++i)
    if (!independentInputs(rt->mem, page[i], s->rt_geoms + b->first_geom, b->geom_count)) return 0;
  return 1;
}

void execRtBuildBlasRun(ExecRt *rt, const ExecRtOps *ops,
                        const ExecBuildAS *const *builds, uint32_t nbuilds,
                        const ExecCopyAS *const *queries, const uint32_t *query_build, uint32_t nqueries,
                        const ExecRtGeom *geoms, uint32_t ngeoms) {
  if (!rt || !rt->enabled || !ops || !builds || !nbuilds) return;
  if (!rt->only || !nqueries) {   // beside mode: WRITE_COMPACT_SIZE encodes nothing (execRtCompactSizes)
    buildDynamicBlases(rt, ops, builds, nbuilds, geoms, ngeoms, NULL);
    return;
  }
  uint64_t *post = (uint64_t *)calloc(nbuilds, sizeof *post);
  if (!post) {
    buildDynamicBlases(rt, ops, builds, nbuilds, geoms, ngeoms, NULL);
    for (uint32_t c = 0; c < nqueries; ++c) execRtCopyAS(rt, ops, queries[c]);
    return;
  }
  for (uint32_t c = 0; c < nqueries; ++c)
    if (query_build[c] < nbuilds) post[query_build[c]] = directSpan(rt->mem, queries[c]->dst_va, 8).address;
  // Each query is written from the exact AS object its build used, after that sub-batch's AS->AS barrier.
  buildDynamicBlases(rt, ops, builds, nbuilds, geoms, ngeoms, post);
  // A rejected / empty build posted nothing: the usual missing-AS handling (isolated zero fill), in op order.
  for (uint32_t c = 0; c < nqueries; ++c)
    if (query_build[c] >= nbuilds || post[query_build[c]]) execRtCopyAS(rt, ops, queries[c]);
  free(post);
}

static void buildBlas(ExecRt *rt, const ExecRtOps *ops,
                      const ExecBuildAS *b, const ExecRtGeom *geoms, uint32_t ngeoms) {
  execRtBuildBlasBatch(rt, ops, &b, 1u, geoms, ngeoms);
}

// Drain old pre-compaction AS objects once every affected live TLAS slot (d->tlas_mask) has
// rebuilt past retire_after_seq (zero TLAS invalidation during streaming!) or after kRtDeferredRetireMaxTkt fallback.
static void drainDeferredRetireLocked(ExecRt *rt, const ExecRtOps *ops, uint64_t curTicket) {
  if (rt->sceneHold) holdLookLocked(rt);
  if (!rt->deferredRetire.count) return;
  (void)endedTicketLocked(rt, ops);
  if (rt->sceneHold) { drainKeptLocked(rt, ops, curTicket); return; }
  NSMutableIndexSet *doneIdx = nil;
  BOOL didInval = NO;
  for (NSUInteger i = 0; i < rt->deferredRetire.count; i++) {
    ExecRtDeferredAs *d = rt->deferredRetire[i];
    if (curTicket <= d->enqueue_ticket) continue; // Keep alive at least past the swap ticket
    BOOL allRebuilt = (d->tlas_mask == 0ull) || (rt->completedTlasSeq >= d->retire_after_seq);
    if (allRebuilt && d->tlas_mask != 0ull) {
      for (uint32_t s = 0; s < XN_RT_MAX_TLAS; s++) {
        if (!(d->tlas_mask & (1ull << s))) continue;
        if (rt->tlasSlotVa[s] != 0ull && rt->tlasLastBuildSeq[s] <= d->retire_after_seq) {
          allRebuilt = NO;
          break;
        }
      }
    }
    BOOL timedOut = (curTicket >= d->enqueue_ticket + (uint64_t)kRtDeferredRetireMaxTkt);
    if (!allRebuilt && !timedOut) continue;
    if (!allRebuilt && timedOut) {
      // Fallback for persistent non-rebuilt TLAS slots: selectively invalidate only stale slots in d->tlas_mask.
      for (uint32_t s = 0; s < XN_RT_MAX_TLAS; s++) {
        if (!(d->tlas_mask & (1ull << s))) continue;
        if (rt->tlasSlotVa[s] != 0ull && rt->tlasLastBuildSeq[s] <= d->retire_after_seq) {
          if (!didInval && ops && ops->barrier) {
            ops->barrier(ops->ctx, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, MTLStageBlit, NO);
          }
          didInval = YES;
          ExecRtTlasRec *staleRec = rt->tlasMap[@(rt->tlasSlotVa[s])];
          if (staleRec) noteObjectLocked(rt, staleRec, d->guest_va, YES);
          invalidateTlasSlotLocked(rt, ops, s, RSL_W_COMPACTED);
          if (staleRec) staleRec->topo_gen++;
        }
      }
    }
    rtRetireResourceLocked(rt, ops, d->as, d->bytes, d->as_lease);
    subBytesSafe(&rt->totalDeferredBytes, d->bytes);
    subBytesSafe(&rt->totalDeferredHeapBytes, d->heap_bytes);
    if (!doneIdx) doneIdx = [NSMutableIndexSet indexSet];
    [doneIdx addIndex:i];
  }
  if (didInval && ops && ops->barrier) {
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
  }
  if (doneIdx) [rt->deferredRetire removeObjectsAtIndexes:doneIdx];
}

// Ticket-synchronized zero-stall async compaction of completed static BLASes (saves ~40-60% BLAS RAM).
static void drainCompactBlases(ExecRt *rt, const ExecRtOps *ops, uint64_t ended) {
  if (!rt->compactSizeBuf || ended == 0ull) return;
  typedef struct {
    __unsafe_unretained id<MTLAccelerationStructure> srcAs;
    __unsafe_unretained id<MTLAccelerationStructure> dstAs;
    uint32_t hashSlot;
    uint64_t newResId;
  } CompJob;
  CompJob cjobs[kRtCompactBatchMax];
  uint32_t nComp = 0u;
  NSMutableArray *retainPool = nil;
  uint64_t curTicket = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;

  const uint64_t *sizes = (const uint64_t *)rt->compactSizeBuf.contents;
  pthread_mutex_lock(&rt->mu);
  drainDeferredRetireLocked(rt, ops, curTicket);

  if (rt->pendingCompactions == 0u) {
    pthread_mutex_unlock(&rt->mu);
    return;
  }

  // Gate compaction swaps below XNATIVE_HW_RT_COMPACT_PCT% of RT budget (0 new gpuResourceIDs, 0 topo_gen churn).
  uint64_t liveBytes = rtLiveBytesLocked(rt);
  if (!execRtShouldCompact(liveBytes, rt->maxBlasBytes, rt->compactPct)) {
    for (uint32_t i = 0; rt->pendingCompactions && i < kRtCompactSlots; i++) {
      RtCompactSlot *s = &rt->compactSlots[i];
      if (!s->in_use) continue;
      if (ended < s->build_ticket) continue;
      ExecRtBlasRec *rec = rt->blasMap[@(s->guest_va)];
      if (rec && rec->last_gen == s->build_gen) {
        rec->compact_pending = NO;
        rec->compact_slot_p1 = 0u;
      }
      s->in_use = 0u;
      rt->pendingCompactions--;
      rt->statCompactSkippedBudget++;
    }
    pthread_mutex_unlock(&rt->mu);
    return;
  }

  // Batch compaction swaps across XNATIVE_HW_RT_COMPACT_INTERVAL TLAS builds (default 16).
  if (!execRtCompactBatchReady(liveBytes, rt->maxBlasBytes, rt->compactPct,
                               rt->pendingCompactions, kRtCompactSlots, kRtCompactBatchMax,
                               rt->tlasSeq, rt->lastCompactTlasSeq, rt->compactInterval)) {
    rt->statCompactDeferredBatch++;
    pthread_mutex_unlock(&rt->mu);
    return;
  }

  // Keep ticket retirement above independent of the size-query ring.
  // Cap simultaneous pre-compaction deferredRetire footprint (standalone + heap-backed oldAs)
  // so compaction waves never bypass maxDeferredBytes under XNATIVE_HW_RT_HEAP_POOL=1.
  uint64_t maxDeferredBytes = execRtMaxDeferredCompactBytes(rt->maxBlasBytes);
  uint32_t compTopoBumped = 0u;
  (void)endedTicketLocked(rt, ops);   // for lastUseLocked below: with nothing kept, drainDeferredRetireLocked above has not asked
  for (uint32_t i = 0; rt->pendingCompactions && i < kRtCompactSlots && nComp < kRtCompactBatchMax; i++) {
    if (nComp > 0u && execRtDeferredCompactCapped(rt->totalDeferredBytes, rt->totalDeferredHeapBytes, maxDeferredBytes)) {
      break;
    }
    RtCompactSlot *s = &rt->compactSlots[i];
    if (!s->in_use) continue;
    if (ended < s->build_ticket) continue; // Still in-flight on GPU — NEVER touch!

    uint64_t cSize = sizes[i];
    ExecRtBlasRec *rec = rt->blasMap[@(s->guest_va)];
    BOOL valid = (s->inval_gen == rt->invalGen) && rec && !rec->is_bad && rec->as &&
                 !rec->allow_update && rec->last_gen == s->build_gen &&
                 rec->as_size == s->old_size && rec->hash_slot == s->hash_slot;
    // Only clear compact_pending if rec is still the exact generation that owns this slot.
    if (rec && rec->last_gen == s->build_gen) {
      rec->compact_pending = NO;
      rec->compact_slot_p1 = 0u;
    }
    s->in_use = 0u;
    rt->pendingCompactions--;

    if (!valid) continue;
    // Require genuine >=15% + >=4KiB savings for heap-backed BLASes too (never burn GPU AS copy
    // + TLAS topo_gen churn for negligible savings); standalone BLASes also require 16 KiB physical page shrink.
    uint64_t alignedC = (rec->as_lease.slab_id != 0u)
        ? execRtCompactWorthwhile(rec->as_size, 0ull, cSize)
        : execRtCompactWorthwhile(rec->as_size, rec->as_alloc_bytes, cSize);
    if (alignedC == 0ull) {
      rec->compacted = YES; // Already tight enough (or won't save >=15% / 16 KiB standalone page); don't re-query.
      continue;
    }
    XnRtHeapLease compactLease = {0};
    uint64_t compactStandaloneBytes = 0ull;
    id<MTLAccelerationStructure> compactAs =
        rtAllocBlasAsLocked(rt, ops, alignedC, NO, NO, YES, &compactLease, &compactStandaloneBytes);
    if (!compactAs) continue;
    if (!retainPool) retainPool = [NSMutableArray arrayWithCapacity:kRtCompactBatchMax * 2u];
    id<MTLAccelerationStructure> oldAs = rec->as;
    XnRtHeapLease oldLease = rec->as_lease;
    uint64_t oldAllocBytes = rec->as_alloc_bytes;
    uint64_t oldHeapBytes = oldLease.slab_id ? oldLease.size : 0ull;
    uint32_t oldBirth = rec->as_birth_seq;
    uint32_t oldLu = lastUseLocked(rt, rec);
    [retainPool addObject:oldAs];
    [retainPool addObject:compactAs];

    rec->as = compactAs;
    rec->as_lease = compactLease;
    rec->as_size = alignedC;
    rec->as_alloc_bytes = compactStandaloneBytes;
    rec->compacted = YES;
    // Birth and use floor stay: no scene has compactAs yet, but the triangle map and the vertices go on, and scenes built before this read them.
    // Move standalone oldAs bytes into totalDeferredBytes; track heap-backed oldAs
    // suballocation bytes separately in totalDeferredHeapBytes (enforces maxDeferredBytes without double-counting
    // against heapPool.total_heap_bytes in rtLiveBytesLocked!).
    subBytesSafe(&rt->totalBlasBytes, oldAllocBytes);
    rt->totalBlasBytes += compactStandaloneBytes;
    rt->totalDeferredBytes += oldAllocBytes;
    rt->totalDeferredHeapBytes += oldHeapBytes;
    uint64_t affSlotMask = 0ull;
    // Only mark TLASes that could possibly reference oldAs -> force full TLAS build before oldAs retires.
    compTopoBumped += markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, NO, &affSlotMask, RSL_W_NONE, 0ull);
    ExecRtDeferredAs *def = [ExecRtDeferredAs new];
    def->as = oldAs;
    def->as_lease = oldLease;
    def->bytes = oldAllocBytes;
    def->heap_bytes = oldHeapBytes;
    def->enqueue_ticket = curTicket;
    def->tlas_mask = affSlotMask;
    def->retire_after_seq = rt->tlasSeq;
    def->guest_va = rec->guest_va;
    [rt->deferredRetire addObject:def];

    rt->blasShadow[rec->hash_slot].mtl_res_id = compactAs.gpuResourceID._impl;
    rt->statCompacted++;

    cjobs[nComp++] = (CompJob){
      .srcAs = oldAs,
      .dstAs = compactAs,
      .hashSlot = rec->hash_slot,
      .newResId = compactAs.gpuResourceID._impl
    };
  }
  if (nComp > 0u) {
    if (compTopoBumped > 0u) rt->statTopoCompact++;
    rt->lastCompactTlasSeq = rt->tlasSeq;
  }
  pthread_mutex_unlock(&rt->mu);

  if (nComp > 0u) {
    ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit | MTLStageDispatch,
                 MTLStageAccelerationStructure, NO);
    id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
    for (uint32_t k = 0; k < nComp; k++) {
      [enc copyAndCompactAccelerationStructure:cjobs[k].srcAs toAccelerationStructure:cjobs[k].dstAs];
    }
    ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageBlit | MTLStageDispatch, NO);
    for (uint32_t k = 0; k < nComp; k++) {
      uint64_t off = (uint64_t)cjobs[k].hashSlot * sizeof(GpuRtBlasEntry) + offsetof(GpuRtBlasEntry, mtl_res_id);
      ops->write_buf(ops->ctx, rt->blasHashBuf, off, &cjobs[k].newResId, sizeof(uint64_t));
    }
    // Order blasHashBuf resource-ID Blits before any subsequent Blit/Dispatch/AS in this ticket.
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure, NO);
    [retainPool removeAllObjects];
  }
}

// With mu held, fold one completed only-mode ring sample (RT_ST_* words of rt_registry_instances). The
// cumulative sums are always kept (a few adds per drained sample); output and the GPU sample words need diag.
static const char *const kRtInstClassName[RT_INST_CLASSES] = {"active", "missing-blas", "unindexed-blas",
                                                              "bad-xform", "bad-flags"};
static float diagF32(uint32_t bits) { float f; memcpy(&f, &bits, sizeof f); return f; }

static void diagPrintTotalsLocked(ExecRt *rt, const char *tag) {
  const uint64_t *w = rt->diagSum;
  uint64_t dropped = w[RT_ST_MISSING] + w[RT_ST_UNINDEXED] + w[RT_ST_BAD_XFORM] + w[RT_ST_BAD_FLAGS];
  fprintf(stderr, "[HW_RT_DIAG] %s: samples=%llu dropSamples=%llu inst: active=%llu resolved=%llu dropped=%llu "
                  "(missing=%llu unindexed=%llu badXform=%llu badFlags=%llu) shadow(0xa0) resolved=%llu dropped=%llu "
                  "guestOff=%llu nullBlas=%llu\n",
          tag, (unsigned long long)rt->diagSamples, (unsigned long long)rt->diagDropSamples,
          (unsigned long long)w[RT_ST_TOTAL], (unsigned long long)w[RT_ST_RESOLVED], (unsigned long long)dropped,
          (unsigned long long)w[RT_ST_MISSING], (unsigned long long)w[RT_ST_UNINDEXED],
          (unsigned long long)w[RT_ST_BAD_XFORM], (unsigned long long)w[RT_ST_BAD_FLAGS],
          (unsigned long long)w[RT_ST_SHADOW_ON], (unsigned long long)w[RT_ST_SHADOW_OFF],
          (unsigned long long)w[RT_ST_GUEST_OFF], (unsigned long long)w[RT_ST_NULL_BLAS]);
  if (rt->diag)
    fprintf(stderr, "[HW_RT_DIAG] %s: badXform by kind: garbage=%llu line=%llu flat=%llu tiny=%llu\n", tag,
            (unsigned long long)w[RT_ST_XF_GARBAGE], (unsigned long long)w[RT_ST_XF_LINE],
            (unsigned long long)w[RT_ST_XF_FLAT], (unsigned long long)w[RT_ST_XF_TINY]);
  const uint64_t *u = rt->statBlasUpdRebuild, *d = rt->statBlasDrop;
  fprintf(stderr, "[HW_RT_DIAG] %s: blas updates=%llu refit=%llu rebuilt=%llu (noSrc=%llu srcNotUpdatable=%llu "
                  "shape=%llu realloc=%llu direct=%llu) drops: noGeom=%llu tooMany=%llu alloc=%llu plan=%llu "
                  "evict=%llu freed=%llu copySrc=%llu deserialize=%llu\n",
          tag, (unsigned long long)rt->statBlasUpdReq, (unsigned long long)rt->statBlasUpdRefit,
          (unsigned long long)(rt->statBlasUpdReq - rt->statBlasUpdRefit),
          (unsigned long long)u[kRtUpdNoSrc], (unsigned long long)u[kRtUpdSrcNotUpdatable],
          (unsigned long long)u[kRtUpdShape], (unsigned long long)u[kRtUpdRealloc], (unsigned long long)u[kRtUpdDirect],
          (unsigned long long)d[kRtDropNoGeom], (unsigned long long)d[kRtDropTooMany], (unsigned long long)d[kRtDropAlloc],
          (unsigned long long)d[kRtDropPlan], (unsigned long long)d[kRtDropEvict], (unsigned long long)d[kRtDropFreed],
          (unsigned long long)d[kRtDropCopySrc], (unsigned long long)d[kRtDropDeserialize]);
  if (rt->statsSuffix && rt->tableBuf) {
    // Racy mid-run (the GPU may still add), exact at exit.
    const RtTrace *st = (const RtTrace *)((const GpuRtTable *)rt->tableBuf.contents + 1);
    fprintf(stderr, "[HW_RT_DIAG] %s: blas decode direct=%u rehydrate=%u rejected=%u (index=%u position=%u unsupported=%u)\n",
            tag, st->direct, st->rehydrate, st->rejected, st->errIndex, st->errPosition, st->errUnsupported);
  }
}

static void diagAccumulateLocked(ExecRt *rt, uint32_t r, const uint32_t *w) {
  uint32_t dropped = w[RT_ST_MISSING] + w[RT_ST_UNINDEXED] + w[RT_ST_BAD_XFORM] + w[RT_ST_BAD_FLAGS];
  for (uint32_t k = RT_ST_TOTAL; k < RT_ST_SAMPLES; k++) rt->diagSum[k] += w[k];
  rt->diagSamples++;
  if (dropped) rt->diagDropSamples++;
  if (!rt->diag) return;
  const uint32_t rule = __atomic_load_n(&g_xn_rt_limit_mb, __ATOMIC_RELAXED) << 2 | __atomic_load_n(&g_xn_rt_evict_less, __ATOMIC_RELAXED);
  if (rule != rt->diagRule) { rt->diagRule = rule; rt->diagLines = 0; }   // a control script changed the limit: 64 full reports for each
  if (dropped && (rt->diagLines < 64u || (rt->diagDropSamples & 511u) == 0u)) {
    rt->diagLines++;
    fprintf(stderr, "[HW_RT_DIAG] drop tlas=0x%llx seq=%u %s inst=%u active=%u resolved=%u missing=%u unindexed=%u "
                    "badXform=%u badFlags=%u shadow(0xa0) resolved=%u dropped=%u guestOff=%u nullBlas=%u\n",
            (unsigned long long)rt->missTlasVa[r], rt->missTlasSeq[r], rt->missRefit[r] ? "refit" : "build",
            rt->missInstCount[r], w[RT_ST_TOTAL],
            w[RT_ST_RESOLVED], w[RT_ST_MISSING], w[RT_ST_UNINDEXED], w[RT_ST_BAD_XFORM], w[RT_ST_BAD_FLAGS],
            w[RT_ST_SHADOW_ON], w[RT_ST_SHADOW_OFF], w[RT_ST_GUEST_OFF], w[RT_ST_NULL_BLAS]);
    const RtBlasSlotAux *aux = (const RtBlasSlotAux *)rt->slotAuxBuf.contents;
    uint32_t ns = MIN(w[RT_ST_NSAMPLES], (uint32_t)RT_ST_MAX_SAMPLES);
    for (uint32_t k = 0; k < ns && k < 8u; k++) {
      const uint32_t *e = w + RT_ST_SAMPLES + k * RT_ST_SAMPLE_WORDS;
      uint32_t cls = e[2] & 0xffu;
      uint64_t bva = (uint64_t)e[1] << 8;
      char host[160];
      ExecRtBlasRec *rec = rt->blasMap[@(bva)];
      NSNumber *why = rt->diagWhy[@(bva)];
      if (rec) {
        uint32_t err = rec->hash_slot < XN_RT_BLAS_HASH_SIZE ? aux[rec->hash_slot].err_code : 0u;
        snprintf(host, sizeof host, "registered tris=%u static=%d allowUpd=%d direct=%d bad=%d err=0x%x",
                 rec->total_tris, (int)rec->is_static, (int)rec->allow_update, (int)rec->directMap,
                 (int)rec->is_bad, err);
      } else if (why) {
        uint64_t v = why.unsignedLongLongValue;
        uint32_t reason = (uint32_t)(v & 0xffu);
        snprintf(host, sizeof host, "dropped:%s@tlasSeq%llu",
                 reason < sizeof kRtDropName / sizeof *kRtDropName ? kRtDropName[reason] : "?",
                 (unsigned long long)(v >> 8));
      } else {
        snprintf(host, sizeof host, "%s", kRtDropName[kRtDropNone]);
      }
      fprintf(stderr, "[HW_RT_DIAG]   inst[%u] %s blas=0x%llx mask=0x%02x flags=0x%x gpu(blasFlags=0x%x indexed=%u/%u) "
                      "id=0x%x contrib=0x%x host-now: %s\n",
              e[0], cls < RT_INST_CLASSES ? kRtInstClassName[cls] : "?", (unsigned long long)bva,
              (e[2] >> 8) & 0xffu, (e[2] >> 16) & 0xffu, e[3], e[4], e[5], e[6], e[7], host);
      if (cls != RT_INST_BAD_XFORM) continue;
      float m[12];
      for (uint32_t j = 0; j < 12u; j++) m[j] = diagF32(e[8 + j]);
      const uint32_t kind = rt_inst_xform_word(m);
      if (rt->diagXfLines[kind]++ < 16u)
        fprintf(stderr, "[HW_RT_DIAG]     transform %s: [%.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g]\n",
                kind == RT_ST_XF_GARBAGE ? "garbage" : kind == RT_ST_XF_LINE ? "line or point" : kind == RT_ST_XF_FLAT ? "flat sheet" : "tiny volume",
                (double)m[0], (double)m[1], (double)m[2], (double)m[3], (double)m[4], (double)m[5], (double)m[6], (double)m[7],
                (double)m[8], (double)m[9], (double)m[10], (double)m[11]);
    }
  }
  if ((rt->diagSamples % 600u) == 0u) diagPrintTotalsLocked(rt, "periodic");
}

// Ticket-synchronized zero-stall drain of completed missBuf slots + batched lazy static .rpf BLAS builds.
// RT_OFF: an object whose last update brought more triangles back than there were places, and that the title doesn't update again: built once more with all its triangles, from our own copy (rt_off_heal). An object that is updated
// again needs nothing here: buildBlasBatch sees the same report and builds it from the title's data. Everything goes into new memory, because rays of an earlier picture may still read the old one: no order of the title's stands between them and this build.
// At most one object for each scene. XNATIVE_RT_OFF_HEAL=0: off, for the test.
typedef struct { uint64_t corners, map, marks, to_corners, to_map; } RtHealJob;   // exec_rt_direct.inc
typedef struct { uint32_t job, at, n, first; } RtHealTile;
static void rtOffHeal(ExecRt *rt, const ExecRtOps *ops) {
  if (!rt->psoHeal || !rt->wokeBuf || !g_xn_rt_off_heal) return;
  const uint32_t *const w = rt->wokeBuf.contents;
  pthread_mutex_lock(&rt->mu);
  const uint32_t lost = __atomic_load_n(w + 1, __ATOMIC_RELAXED);
  if (lost != rt->healLost) { rt->healLost = lost; rt->healOwed = YES; }
  if (!rt->healOwed) { pthread_mutex_unlock(&rt->mu); return; }
  const uint64_t ended = endedTicketLocked(rt, ops);
  ExecRtBlasRec *rec = nil; BOOL more = NO;
  for (ExecRtBlasRec *r in [rt->blasMap allValues]) {
    if (!r->offSlim || !r->offNan || !r->as || r->is_bad || !r->primPtrs || !r->vertsBuf || r->hash_slot >= XN_RT_BLAS_HASH_SIZE || !__atomic_load_n(w + 4u + 4u * r->hash_slot, __ATOMIC_RELAXED)) continue;
    if (rec || ended < r->offLast || rt->tlasSeq - r->made_seq <= 10u) more = YES;   // not ended, or the title may still be at it: it builds five scenes for a picture
    else rec = r;
  }
  if (!rec) { rt->healOwed = more; pthread_mutex_unlock(&rt->mu); return; }
  const uint32_t tris = rec->total_tris, opq = rec->opq_tris, n = (uint32_t)(rec->directShape.length / sizeof(ExecRtDirectShape)), slot = rec->hash_slot;
  const uint64_t va = rec->guest_va;
  if (!rtOffMayBuildLocked(rt, tris)) { pthread_mutex_unlock(&rt->mu); return; }
  rec->offNever = YES;   // whatever happens here, the title's next build or update of it is a build with everything
  __atomic_store_n((uint32_t *)rt->wokeBuf.contents + 4u + 4u * slot, 0u, __ATOMIC_RELAXED);
  // Its geometries lie as planDirect laid them: opaque ones from 0, the others behind them.
  NSMutableData *tiles = [NSMutableData data]; const ExecRtDirectShape *const sh = rec->directShape.bytes; uint32_t cursor[2] = {0u, opq};
  for (uint32_t j = 0; j < n; j++) {
    uint32_t *at = &cursor[(sh[j].flags & EXEC_RT_GEOM_OPAQUE) ? 0 : 1];
    for (uint32_t k = 0; k < sh[j].triangles; k += 64u) { const RtHealTile t = {0u, *at + k, MIN(sh[j].triangles - k, 64u), (0x80000000u | j << 17) + k}; [tiles appendBytes:&t length:sizeof t]; }
    *at += sh[j].triangles;
  }
  const uint64_t corners = (uint64_t)tris * 36ull, all = corners + rtOffMarks(tris);
  if (!n || cursor[0] != opq || cursor[1] != tris || rec->vertsBuf.length < all) { rt->healFailed++; pthread_mutex_unlock(&rt->mu); return; }
  MTL4PrimitiveAccelerationStructureDescriptor *desc = [MTL4PrimitiveAccelerationStructureDescriptor new];
  NSMutableArray *parts = [NSMutableArray array];
  for (int k = 0; k < 2; k++) {
    const uint32_t count = k ? tris - opq : opq;
    if (!count) continue;
    MTL4AccelerationStructureTriangleGeometryDescriptor *g = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
    g.vertexFormat = MTLAttributeFormatFloat3; g.vertexStride = 12u; g.triangleCount = count; g.opaque = !k; g.allowDuplicateIntersectionFunctionInvocation = NO;
    [parts addObject:g];
  }
  desc.geometryDescriptors = parts; desc.usage = execRtBlasUsage(rec->directFlags, 0);
  const MTLAccelerationStructureSizes sizes = [rt->device accelerationStructureSizesWithDescriptor:desc];
  const uint64_t asSize = growBytes(sizes.accelerationStructureSize, 0ull, 4096ull), primSize = growBytes((uint64_t)tris * 4ull, 0ull, 4096ull), vertsSize = growBytes(all, 0ull, 4096ull);
  evictBlasIfNeededLocked(rt, ops, rtEstAllocExtraLocked(rt, asSize) + rtEstAllocExtraLocked(rt, primSize) + rtEstAllocExtraLocked(rt, vertsSize));
  if (rt->blasMap[@(va)] != rec || !rec->as || !rec->primPtrs || !rec->vertsBuf || rec->hash_slot != slot) { rt->healFailed++; pthread_mutex_unlock(&rt->mu); return; }   // thrown out to make room
  XnRtHeapLease lease[3] = {{0}}; uint64_t bytes[3] = {0};
  id<MTLAccelerationStructure> as = sizes.accelerationStructureSize ? rtAllocBlasAsLocked(rt, ops, asSize, YES, NO, NO, &lease[0], &bytes[0]) : nil;
  id<MTLBuffer> prim = as ? rtAllocBlasBufLocked(rt, ops, primSize, &lease[1], &bytes[1]) : nil, verts = prim ? rtAllocBlasBufLocked(rt, ops, vertsSize, &lease[2], &bytes[2]) : nil;
  const RtHealJob job = {rec->vertsBuf.gpuAddress, rec->primPtrs.gpuAddress, rec->vertsBuf.gpuAddress + corners, verts.gpuAddress, prim.gpuAddress};
  const uint64_t scratch = verts ? ops->alloc_scratch(ops->ctx, sizes.buildScratchBufferSize) : 0ull;
  const uint64_t jobGpu = scratch ? ops->upload_bytes(ops->ctx, &job, sizeof job) : 0ull, tilesGpu = jobGpu ? ops->upload_bytes(ops->ctx, tiles.bytes, tiles.length) : 0ull;
  if (!tilesGpu) {   // no memory: as it was, until the title's next update
    if (as) retireFinalLocked(rt, ops, as, bytes[0], lease[0]);
    if (prim) retireFinalLocked(rt, ops, prim, bytes[1], lease[1]);
    if (verts) retireFinalLocked(rt, ops, verts, bytes[2], lease[2]);
    rt->healFailed++; pthread_mutex_unlock(&rt->mu); return;
  }
  { uint32_t from = 0u; for (MTL4AccelerationStructureTriangleGeometryDescriptor *g in parts) { g.vertexBuffer = MTL4BufferRangeMake(job.to_corners + from * 36ull, g.triangleCount * 36ull); from += (uint32_t)g.triangleCount; } }
  const uint32_t birth = rec->as_birth_seq, lu = lastUseLocked(rt, rec);
  __unsafe_unretained id<MTLAllocation> old[3] = {rec->as, rec->primPtrs, rec->vertsBuf};
  const uint64_t oldBytes[3] = {rec->as_alloc_bytes, rec->prim_bytes, rec->verts_bytes}; const XnRtHeapLease oldLease[3] = {rec->as_lease, rec->prim_lease, rec->verts_lease};
  for (int k = 0; k < 3; k++) { rtRetirePartLocked(rt, ops, birth, lu, va, old[k], oldBytes[k], oldLease[k]); subBytesSafe(&rt->totalBlasBytes, oldBytes[k]); rt->totalBlasBytes += bytes[k]; }
  rec->as = as; rec->as_size = asSize; rec->as_lease = lease[0]; rec->as_alloc_bytes = bytes[0];
  rec->primPtrs = prim; rec->prim_lease = lease[1]; rec->prim_bytes = bytes[1];
  rec->vertsBuf = verts; rec->verts_lease = lease[2]; rec->verts_bytes = bytes[2];
  rec->as_birth_seq = rt->tlasSeq; rec->lu_floor = 0u; rec->last_gen = ++rt->gen; rec->built_tlas_seq = rt->tlasSeq; rec->made_by = 'B'; rec->made_seq = rt->tlasSeq;
  rec->offSlim = rec->offNan = NO; rec->offWatch = 0u; rec->directShape = nil;   // no shape: an update of it can't be one in place
  rec->health = nil;   // RT_HEALTH: a new tree from the corners of its last update; its next update is a full build, counted there
  GpuRtBlasEntry e;
  const uint32_t at = blasHashUpsert(rt, ops, va, as.gpuResourceID._impl, prim.gpuAddress, verts.gpuAddress, opq && opq < tris ? opq : 1u, tris, 3u | (opq ? 8u : 0u) | 16u, YES, &e);
  rec->hash_slot = at;
  if (markTlasTopoForBlasLocked(rt, ops, birth, lu, YES, NULL, RSL_W_REBUILT, va) > 0u) rt->statTopoRealloc++;
  rt->healed++; rt->healOwed = YES;   // look again: there may be more
  if (rt->healed <= 40u) fprintf(stderr, "[RT_OFF] built once more with all its triangles: f3d=%llu object %llx of %u triangles, %u scene builds after its last update\n", (unsigned long long)xnProf3dFrame(), (unsigned long long)va, tris, rt->tlasSeq - rec->offLastSeq);
  pthread_mutex_unlock(&rt->mu);

  e.indexed_tris = tris;   // rt_finish_direct writes it for the others
  ops->write_buf(ops->ctx, rt->blasHashBuf, (uint64_t)at * sizeof e, &e, sizeof e);
  ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure, MTLStageDispatch, YES);
  ops->need_stage(ops->ctx, MTLStageDispatch);
  const uint64_t buffers[2] = {jobGpu, tilesGpu};
  ops->dispatch_kernel(ops->ctx, rt->psoHeal, buffers, 2u, MTLSizeMake(64u * (tiles.length / sizeof(RtHealTile)), 1, 1));
  ops->barrier(ops->ctx, MTLStageDispatch, MTLStageAccelerationStructure, NO);
  [ops->need_stage(ops->ctx, MTLStageAccelerationStructure) buildAccelerationStructure:as descriptor:desc scratchBuffer:MTL4BufferRangeMake(scratch, sizes.buildScratchBufferSize)];
  ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit, MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit, YES);
}

static void drainAndBuildStaticBlases(ExecRt *rt, const ExecRtOps *ops) {
  rtOffHeal(rt, ops);
  RtBuildJob batch[kRtStaticBatchLimit];
  uint32_t nBatch = 0u;
  uint64_t ended = (ops && ops->ended_ticket) ? ops->ended_ticket(ops->ctx) : 0ull;

  // 0. Compact any static BLASes whose size query ticket has completed (frees 40-60% RAM BEFORE new builds!).
  drainCompactBlases(rt, ops, ended);

  pthread_mutex_lock(&rt->mu);
  // 1. ONLY inspect missBuf slots whose GPU submission ticket has COMPLETED (ended >= missTicket[r]).
  const RtBlasSlotAux *auxArr = (const RtBlasSlotAux *)rt->slotAuxBuf.contents;
  for (uint32_t r = 0; r < kRtMissRings; r++) {
    if (rt->missTicket[r] == 0ull || rt->missDrained[r]) continue;
    if (ended < rt->missTicket[r]) continue; // Still in-flight on GPU — NEVER touch!

    if (rt->missTlasSeq[r] > rt->completedTlasSeq) rt->completedTlasSeq = rt->missTlasSeq[r];
    const RtMissBuf *mb = (const RtMissBuf *)rt->missBuf[r].contents;
    if (rt->only) { diagAccumulateLocked(rt, r, (const uint32_t *)mb); sceneVerdictLocked(rt, r); }
    {   // rays pass through an object without a mesh, which makes them cheaper: a comparison of speeds has to know
      const uint64_t f = xnProf3dFrame(), miss = (uint64_t)mb->miss_not_in_ht + mb->miss_unindexed;
      if (f >= rt->missNote.from + 30u) {
        if (rt->missNote.sum)
          fprintf(stderr, "[RT_MISSING] f3d=%llu..%llu: %llu of %llu scenes, at most %llu objects in one, MiB for rays %.0f\n", (unsigned long long)rt->missNote.from, (unsigned long long)f - 1u,
                  (unsigned long long)rt->missNote.bad, (unsigned long long)rt->missNote.lists, (unsigned long long)rt->missNote.most,
                  (double)rtLiveBytesLocked(rt) / 1048576.0);
        memset(&rt->missNote, 0, sizeof rt->missNote);
        rt->missNote.from = f;
      }
      if (f >= rt->keepNote.at + 300u) {
        rt->keepNote.at = f;
        fprintf(stderr, "[RT_OVER] f3d=%llu: fast; %llu searches for overwritten structures, %.3f ms each, %.3f at most\n", (unsigned long long)f, (unsigned long long)rt->keepNote.scans,
                rt->keepNote.scans ? (double)rt->keepNote.scanNs / 1e6 / (double)rt->keepNote.scans : 0.0, (double)rt->keepNote.scanMax / 1e6);
        rt->keepNote.scans = rt->keepNote.scanNs = rt->keepNote.scanMax = 0u;
        fprintf(stderr, "[RT_KEEP] f3d=%llu: %.0f MiB for rays, %lu objects of at most %lu; so far %llu rounds threw out %llu objects, %llu of the rounds because of the number; the list was sorted %llu times, %llu times there was nothing to drop; the Mac's memory %u%% full; freed by the title: %llu structures and %llu page ranges named, %llu of ours found, %llu dropped for it, %lu waiting (scenes still name them, or RT_FREED is 0), %llu notes lost\n", (unsigned long long)f,
                (double)rtLiveBytesLocked(rt) / 1048576.0, (unsigned long)rt->blasMap.count, (unsigned long)kRtMaxCachedBlas, (unsigned long long)rt->keepNote.rounds,
                (unsigned long long)rt->keepNote.objects, (unsigned long long)rt->keepNote.byCount, (unsigned long long)rt->keepNote.sorts, (unsigned long long)rt->keepNote.nothing, rtMacUsedPct(holdNs()),
                (unsigned long long)rt->freedNote.named, (unsigned long long)rt->freedNote.ranges, (unsigned long long)rt->freedNote.marked, (unsigned long long)rt->freedNote.dropped,
                (unsigned long)rt->freedRecs.count, (unsigned long long)atomic_load_explicit(&rt->freed.lost, memory_order_relaxed));
      }
      rt->missNote.lists++; rt->missNote.sum += miss; rt->missNote.bad += miss != 0u; rt->missNote.most = MAX(rt->missNote.most, miss);
    }
    ExecRtTlasRec *missRec = rt->tlasMap[@(rt->missTlasVa[r])];
    if (missRec) {
      missRec->had_missing = ((mb->miss_not_in_ht + mb->miss_unindexed) != 0u);
    }

    // Discard items from submissions recorded before an execRtInvalidateRange.
    if (!rt->only && rt->missInvalGen[r] == rt->invalGen) {
      uint32_t cnt = mb->count;
      if (cnt > kRtMissCap) cnt = kRtMissCap;
      for (uint32_t i = 0; i < cnt; i++) {
        uint64_t bva = mb->items[i].blas_va;
        if (bva < 0x10000ull || (bva & 0xffull) != 0ull) continue;
        bva &= kRtVaMask;
        NSNumber *key = @(bva);
        if ([rt->badBlasSet containsObject:key]) continue;

        uint32_t h0 = mb->items[i].hdr0;
        uint32_t h3 = mb->items[i].num_prims;
        uint32_t h10 = mb->items[i].end_off;
        uint32_t hroot = mb->items[i].root_ptr;
        uint32_t h13 = mb->items[i].leaf_off;
        uint32_t reason = mb->items[i].reason;

        ExecRtBlasRec *existing = rt->blasMap[key];
        if (existing) {
          if (existing->is_bad) continue;
          if (reason == 3u) {
            // Header signature mismatch (guest .rpf VA reused!) -> force fresh rebuild!
            ExecRtBvhHeader parsed;
            if (execRtParseBvhHeader(h0, h3, h10, hroot, h13, &parsed)) {
              RtStaticJob sj = {
                .blas_va = bva,
                .hdr_sig = execRtBvhHdrSig(h0, h3, h10, hroot, h13),
                .est_tris = parsed.est_tris,
                .root_ptr = parsed.has_valid_root ? parsed.root_ptr : 0u,
                .build_flags = existing->allow_update ? EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
                .is_static = (uint8_t)(existing->is_static ? 1u : 0u),
                .is_empty = (uint8_t)(parsed.is_empty ? 1u : 0u),
                .force_rebuild = 1u
              };
              staticQPushLocked(rt, sj);
            }
          } else if (reason == 2u && existing->hash_slot < XN_RT_BLAS_HASH_SIZE) {
            uint32_t ev = auxArr[existing->hash_slot].err_code;
            if (ev & 0x80000000u) {
              uint32_t code = ev & 0x7fffffffu;
              // Self-heal ERR_OPQ_MISMATCH (6) by rebuilding as safe 1-geom non-opaque BLAS.
              if (code == EXEC_RT_BVH_ERR_OPQ_MISMATCH) {
                RtStaticJob sj = {
                  .blas_va = bva,
                  .hdr_sig = execRtBvhHdrSig(h0, h3, h10, hroot, h13),
                  .est_tris = existing->total_tris,
                  .root_ptr = hroot,
                  .build_flags = existing->allow_update ? EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
                  .is_static = (uint8_t)(existing->is_static ? 1u : 0u),
                  .is_empty = 0u,
                  .force_rebuild = 1u
                };
                staticQPushLocked(rt, sj);
                continue;
              }
              // Retry transient ERR_BAD_HDR (4) up to kRtMaxTransientRetry times before blacklisting.
              if (code == EXEC_RT_BVH_ERR_BAD_HDR) {
                uint32_t tries = rt->badRetryCount[key].unsignedIntValue + 1u;
                if (tries <= kRtMaxTransientRetry) {
                  rt->badRetryCount[key] = @(tries);
                  RtStaticJob sj = {
                    .blas_va = bva,
                    .hdr_sig = execRtBvhHdrSig(h0, h3, h10, hroot, h13),
                    .est_tris = existing->total_tris,
                    .root_ptr = hroot,
                    .build_flags = existing->allow_update ? EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
                    .is_static = (uint8_t)(existing->is_static ? 1u : 0u),
                    .is_empty = 0u,
                    .force_rebuild = 1u
                  };
                  staticQPushLocked(rt, sj);
                  continue;
                }
              }
              markBadBlasPermanentLocked(rt, ops, bva);
            } else if (ev > existing->total_tris && ev <= EXEC_RT_BVH_MAX_TRIS) {
              // Self-heal capacity overflow while preserving is_static and allow_update!
              RtStaticJob sj = {
                .blas_va = bva,
                .hdr_sig = execRtBvhHdrSig(h0, h3, h10, hroot, h13),
                .est_tris = ev,
                .root_ptr = hroot,
                .build_flags = existing->allow_update ? EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
                .is_static = (uint8_t)(existing->is_static ? 1u : 0u),
                .is_empty = 0u,
                .force_rebuild = 1u
              };
              staticQPushLocked(rt, sj);
            }
          }
          continue;
        }

        if ([rt->staticPendingSet containsObject:key]) continue;

        // If memory hasn't been populated yet (all zeros), retry next frame without blacklisting.
        if (h0 == 0u && h3 == 0u && h10 == 0u && hroot == 0u && h13 == 0u) continue;

        ExecRtBvhHeader parsed;
        if (!execRtParseBvhHeader(h0, h3, h10, hroot, h13, &parsed)) {
          uint32_t tries = rt->badRetryCount[key].unsignedIntValue + 1u;
          if (tries <= kRtMaxTransientRetry) {
            rt->badRetryCount[key] = @(tries);
          } else {
            markBadBlasPermanentLocked(rt, ops, bva);
          }
          continue;
        }

        RtStaticJob sj = {
          .blas_va = bva,
          .hdr_sig = execRtBvhHdrSig(h0, h3, h10, hroot, h13),
          .est_tris = parsed.est_tris,
          .root_ptr = parsed.has_valid_root ? parsed.root_ptr : 0u,
          .build_flags = 0u,
          .is_static = 1u,
          .is_empty = (uint8_t)(parsed.is_empty ? 1u : 0u),
          .force_rebuild = 0u
        };
        staticQPushLocked(rt, sj);
      }
    }

    // Mark completed ring slot free for reuse.
    rt->missDrained[r] = YES;
    rt->missTicket[r] = 0ull;
  }

  // 2. Pop up to kRtStaticBatchLimit AND <= 32 MiB vertex scratch per frame (M1).
  uint64_t batchScratch = 0ull;
  while (nBatch < kRtStaticBatchLimit && staticQCountLocked(rt) > 0u) {
    RtStaticJob peek = rt->staticQ[rt->staticQHead];
    uint64_t needVerts = peek.is_empty ? 0ull : ((uint64_t)peek.est_tris * 36ull);
    if (nBatch > 0u && batchScratch + needVerts > kRtStaticScratchCap) break;
    RtStaticJob sj;
    if (!staticQPopLocked(rt, &sj)) break;
    ExecRtBlasRec *cur = rt->blasMap[@(sj.blas_va)];
    if (cur && !sj.force_rebuild && (sj.is_empty || cur->total_tris >= sj.est_tris)) continue;
    batchScratch += needVerts;
    batch[nBatch++] = (RtBuildJob){
      .dst_va = sj.blas_va,
      .src_va = 0ull,
      .hdr_sig = sj.hdr_sig,
      .max_tris = sj.est_tris,
      .hint_root = sj.root_ptr,
      .build_flags = sj.build_flags,
      .is_static = (sj.is_static != 0u),
      .is_empty = (sj.is_empty != 0u)
    };
  }
  pthread_mutex_unlock(&rt->mu);

  if (nBatch > 0u) {
    buildBlasBatch(rt, ops, batch, nBatch);
  }
}

// one TLAS build split into CPU prep (registry, slot, table/missBuf blits, convert args) and GPU encode, so
// execRtBuildTlasBatch can encode N converts -> 1 barrier -> N builds -> 1 barrier. buildTlas keeps the exact
// single-TLAS sequence. Descriptor / AS objects are retained by the caller's pool until encoded.
typedef struct {
  __unsafe_unretained MTL4InstanceAccelerationStructureDescriptor *desc;
  __unsafe_unretained id<MTLAccelerationStructure> dstAs;
  __unsafe_unretained id<MTLAccelerationStructure> srcAs;
  RtConvInstArgs ca;
  uint64_t dstVa, scratchLen;
  uint32_t instCount, capCount, slot;
  BOOL canRefit;
  uint32_t threads;                         // of the conversion
  __unsafe_unretained id<MTLBuffer> meta;   // for rplCopy
  BOOL topoMoved;                           // a mesh the scene may use was built, moved or lost since its last build
} RtTlasPrep;

static unsigned rtSpotsMatrix(const float *m) { return rt_inst_matrix_ok(m); }
void execRtPlacesPack(ExecRt *rt, int fits) { if (rt && rt->spots && !fits) { rt->spots->off = 1u; if (g_xn_rt_places) fprintf(stderr, "[RT_PLACES_ON] off: the shader pack's ray shaders don't read the object's number\n"); } }
// Under mu. The scene's places for this build, or NULL: build it as before.
static RppScene *spotsPlanLocked(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *b, uint64_t va, uint32_t n) {
  RtPlaces *k = rt->spots;
  if (!k || !rt->standInBuilt || !__atomic_load_n(&g_xn_rt_places, __ATOMIC_RELAXED) || k->off || n < RPP_LEAST || b->is_ptr_array || !b->instances_va || (b->flags & EXEC_RT_BUILD_PERFORM_UPDATE)) return NULL;
  if (!k->lost_in) { ops->add_resident(ops->ctx, k->lost); k->lost_in = YES; }
  const uint32_t lost = *(volatile uint32_t *)k->lost.contents;
  if (lost) {   // the list changed between our look and the GPU's: never seen, and never to be risked twice
    k->off = 2u;
    fprintf(stderr, "[RT_PLACES_ON] off: %u objects had no place\n", lost);
    return NULL;
  }
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t s = 0;
  while (s < kRtSpotScenes && k->scene[s].va && k->scene[s].va != va) s++;
  if (s == kRtSpotScenes) { xnHuntCase(XN_HUNT_A19, va, n); return NULL; }
  if (k->room < n) {
    RplDesc *l = realloc(k->list, (size_t)(n + n / 4u) * sizeof *l);
    if (!l) return NULL;
    k->list = l; k->room = n + n / 4u;
  }
  if (!peekGuest(rt->mem, b->instances_va, k->list, (uint64_t)n * sizeof *k->list)) { k->unread++; return NULL; }
  ExecRtTlasRec *rec = rt->tlasMap[@(va)];
  const int known = rec && rec->as && k->scene[s].va && rec->spots_seq && rec->spots_seq == rec->last_tlas_seq;
  const int begin = !k->scene[s].va;
  RppScene *p = &k->scene[s].s;
  if (!rppPlan(p, k->list, n, rtSpotsMatrix, known)) return NULL;
  k->scene[s].va = va;
  if (begin && (s & 1u)) p->updates = RPP_UPDATES / 2u;   // the big scenes take their full builds in different frames
  if (p->full) k->full[!strcmp(p->why, "first") ? 0 : !strcmp(p->why, "room") ? 1 : !strcmp(p->why, "eight") ? 2 : 3]++;
  k->news += p->news;
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  k->ns += ns; if (ns > k->most_ns) k->most_ns = ns;
  static uint64_t said[kRtSpotScenes];   // under mu
  if (!p->full && xnProf3dFrame() >= said[s] + 60ull) {
    said[s] = xnProf3dFrame();
    uint32_t most = 0, at = 0;
    for (uint32_t h = 0; h < p->hashes; h++) if (p->now[h] > most) { most = p->now[h]; at = p->key[h]; }
    fprintf(stderr, "[RT_PLACES_NOW] f3d=%llu scene=%llx find=%d objects=%u still=%u moved=%u new=%u gone=%u looks=%llu us=%.0f most_of_a_mesh=%u mesh=%x\n", (unsigned long long)xnProf3dFrame(), (unsigned long long)va,
            !p->slow, n, p->still, p->moved, p->news, p->gone, (unsigned long long)p->steps, (double)ns / 1e3, most, at);
  }
  return p;
}
static void spotsSay(const ExecRt *rt) {
  const RtPlaces *k = rt->spots;
  if (!k) return;
  const uint64_t full = k->full[0] + k->full[1] + k->full[2] + k->full[3], all = k->updates + full;
  if (!all) return;
  fprintf(stderr, "[RT_PLACES_ON] f=%llu updates=%llu full=%llu first=%llu room=%llu eight=%llu new=%llu replaced=%llu objects_new=%llu us=%.0f most_us=%.0f unread=%llu lost=%u off=%u\n",
          (unsigned long long)xnProf3dFrame(), (unsigned long long)k->updates, (unsigned long long)full, (unsigned long long)k->full[0], (unsigned long long)k->full[1], (unsigned long long)k->full[2],
          (unsigned long long)k->full[3], (unsigned long long)k->full[4], (unsigned long long)k->news, (double)k->ns / 1e3 / (double)all, (double)k->most_ns / 1e3, (unsigned long long)k->unread,
          *(uint32_t *)k->lost.contents, k->off);
}

static BOOL prepTlas(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *b, RtTlasPrep *out, NSMutableArray *pool) {
  uint64_t dstVa = b->dst_va & kRtVaMask;
  if (!dstVa) return NO;
  uint32_t instCount = b->instances_va ? b->instance_count : 0u;
  if (instCount > (1u << 20)) instCount = (1u << 20);

  BOOL isUpdate = (b->flags & EXEC_RT_BUILD_PERFORM_UPDATE) != 0u;
  BOOL allowUpd = (b->flags & EXEC_RT_BUILD_ALLOW_UPDATE) != 0u;
  uint64_t srcVa = (isUpdate && b->src_va) ? (b->src_va & kRtVaMask) : dstVa;
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;

  uint32_t priorCap = 0u, srcCap = 0u;
  pthread_mutex_lock(&rt->mu);
  ExecRtTlasRec *peekRec = rt->tlasMap[@(dstVa)];
  ExecRtTlasRec *peekSrc = (srcVa == dstVa) ? peekRec : rt->tlasMap[@(srcVa)];
  if (isUpdate && peekSrc && peekSrc->as && peekSrc->allow_update && peekSrc->inst_count == instCount)
    srcCap = peekSrc->cap_count;
  if (peekRec && peekRec->as && peekRec->buildFlags == b->flags)
    priorCap = peekRec->cap_count;
  RppScene *spots = spotsPlanLocked(rt, ops, b, dstVa, instCount);
  pthread_mutex_unlock(&rt->mu);

  uint32_t capCount = spots ? spots->cap : (isUpdate && srcCap >= instCount && srcCap > 0u)
      ? srcCap
      : execRtTlasCapCountForOp(instCount, priorCap, b->flags, isUpdate ? 1 : 0,
                                execRtTlasRefitWide(), execRtTlasCapBucket());

  uint64_t mtlDescBytes = MAX((uint64_t)capCount, 1ull) * (uint64_t)sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
  // With places one more: the conversion writes the objects without a place there.
  uint64_t mtlDescGpu = ops->alloc_scratch(ops->ctx, mtlDescBytes + (spots ? sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) : 0u));
  // Only mode: the instances' transforms follow their metadata, for shaders that read them back after a hit.
  uint64_t metaBytes = MAX((uint64_t)instCount, 1ull) * (uint64_t)sizeof(GpuRtInstMeta) * (rt->only ? 2ull : 1ull);

  MTL4InstanceAccelerationStructureDescriptor *desc = [MTL4InstanceAccelerationStructureDescriptor new];
  desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
  desc.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor;
  desc.instanceDescriptorBuffer = MTL4BufferRangeMake(mtlDescGpu, mtlDescBytes);
  desc.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
  desc.instanceCount = (NSUInteger)capCount;
  desc.usage = execRtTlasUsage(b->flags, capCount) | (spots ? MTLAccelerationStructureUsageRefit : 0);

  MTLAccelerationStructureSizes sizes = [rt->device accelerationStructureSizesWithDescriptor:desc];
  if (sizes.accelerationStructureSize == 0u) {
    invalidateTlasVa(rt, ops, dstVa, RSL_W_NO_SIZE);
    return NO;
  }

  pthread_mutex_lock(&rt->mu);
  ExecRtTlasRec *rec = rt->tlasMap[@(dstVa)];
  ExecRtTlasRec *srcRec = (srcVa == dstVa) ? rec : rt->tlasMap[@(srcVa)];
  // Both refit paths need the same topology, and a full build can use a refit only if the active instance count is unchanged.
  BOOL canRefit = execRtTlasCanRefit(
      isUpdate ? 1 : 0,
      (srcRec && srcRec->as) ? 1 : 0,
      (srcRec == rec) ? 1 : 0,
      (srcRec && srcRec->allow_update) ? 1 : 0,
      b->flags, instCount, capCount,
      srcRec ? srcRec->buildFlags : 0u,
      srcRec ? srcRec->inst_count : 0u,
      srcRec ? srcRec->cap_count : 0u,
      srcRec ? srcRec->nativeRefits : 0u,
      srcRec ? srcRec->built_topo_gen : 0ull,
      srcRec ? srcRec->topo_gen : 1ull,
      execRtTlasRefitWide()) != 0;
  // With places every descriptor is written anew, also when a mesh was moved in memory: an update needs the same number of places, no more.
  if (spots && !spots->full && rec && rec->as && rec->cap_count == capCount && rec->buildFlags != b->flags) xnHuntCase(XN_HUNT_T3F, dstVa, (uint64_t)rec->buildFlags << 32 | b->flags);
  if (spots) canRefit = !spots->full && rec && rec->as && rec->cap_count == capCount;
  else if (!canRefit && !isUpdate) {
    RtTlasMissWhy why = execRtTlasMissWhyEx(
        (rec && rec->as) ? 1 : 0, b->flags, instCount, capCount,
        rec ? rec->buildFlags : 0u,
        rec ? rec->inst_count : 0u,
        rec ? rec->cap_count : 0u,
        rec ? rec->nativeRefits : 0u,
        rec ? rec->built_topo_gen : 0ull,
        rec ? rec->topo_gen : 1ull,
        execRtTlasRefitWide());
    if (why < kRtTlasMissN) {
      rt->statTlasMiss[why]++;
      rt->statTlasMissFlags[b->flags & 63u]++;
    }
  }

  if (!rec) {
    rec = [ExecRtTlasRec new];
    rec->guest_va = dstVa;
    rec->slot = XN_RT_MAX_TLAS;
    rec->topo_gen = 1ull;
    rt->tlasMap[@(dstVa)] = rec;
  }
  if (rec->slot >= XN_RT_MAX_TLAS || rt->tlasSlotVa[rec->slot] != dstVa) {
    rec->slot = allocTlasSlotLocked(rt, dstVa);
  }
  // Prune completed unslotted TLASes if tlasMap grows past XN_RT_MAX_TLAS so abandoned TLAS VAs never leak.
  if (rt->tlasMap.count > XN_RT_MAX_TLAS) {
    uint64_t endedPrune = endedTicketLocked(rt, ops);
    NSMutableArray<NSNumber *> *pruneKeys = nil;
    for (NSNumber *tk in rt->tlasMap) {
      ExecRtTlasRec *tr = rt->tlasMap[tk];
      if (tr == rec || tr == srcRec) continue;
      if (tr->slot >= XN_RT_MAX_TLAS && (tr->last_tlas_ticket == 0ull || endedPrune >= tr->last_tlas_ticket)) {
        if (!pruneKeys) pruneKeys = [NSMutableArray new];
        [pruneKeys addObject:tk];
      }
    }
    for (NSNumber *tk in pruneKeys) {
      ExecRtTlasRec *tr = rt->tlasMap[tk];
      if (tr->as) {
        rtRetireAllocLocked(rt, ops, tr->as, tr->as_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, tr->as_alloc_bytes);
        tr->as = nil;
        tr->as_size = 0ull;
        tr->as_alloc_bytes = 0ull;
      }
      if (tr->instMeta) {
        rtRetireAllocLocked(rt, ops, tr->instMeta, tr->meta_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, tr->meta_alloc_bytes);
        tr->instMeta = nil;
        tr->meta_alloc_bytes = 0ull;
      }
      [rt->tlasMap removeObjectForKey:tk];
    }
  }
  // Shrink oversized TLAS AS behind GPU fence after 120 consecutive <25% builds (8 MiB floor).
  // Only trim on full builds (!canRefit) so we never break an active TLAS refit chain.
  uint64_t trimAsTarget = 0ull;
  if (rec->as && rec->as_size >= sizes.accelerationStructureSize) {
    if (!canRefit) {
      trimAsTarget = execRtTrimStep(&rec->asTrim, sizes.accelerationStructureSize, rec->as_size,
                                    EXEC_RT_TRIM_TLAS_FLOOR, EXEC_RT_TRIM_WINDOW_FRAMES);
    } else if (rec->as_size > EXEC_RT_TRIM_TLAS_FLOOR) {
      if (sizes.accelerationStructureSize >= (rec->as_size >> 2)) {
        rec->asTrim = (XnRtTrimTracker){0};
      } else {
        if (sizes.accelerationStructureSize > rec->asTrim.window_peak)
          rec->asTrim.window_peak = sizes.accelerationStructureSize;
        if (rec->asTrim.low_frames < EXEC_RT_TRIM_WINDOW_FRAMES) rec->asTrim.low_frames++;
      }
    }
  } else {
    rec->asTrim = (XnRtTrimTracker){0};
  }
  if (!rec->as || rec->as_size < sizes.accelerationStructureSize || trimAsTarget > 0ull) {
    uint64_t prevAsAllocBytes = rec->as_alloc_bytes;
    uint64_t allocSize = (trimAsTarget > 0ull)
        ? trimAsTarget
        : growBytes(sizes.accelerationStructureSize, rec->as_size, 4096ull);
    id<MTLAccelerationStructure> nextAs = [rt->device newAccelerationStructureWithSize:allocSize];
    if (!nextAs) {
      if (trimAsTarget > 0ull && rec->as) {
        // Trim alloc failed: keep existing valid AS cleanly.
      } else {
        if (rec->as) {
          rtRetireAllocLocked(rt, ops, rec->as, rec->as_alloc_bytes);
          subBytesSafe(&rt->totalTlasBytes, rec->as_alloc_bytes);
          rec->as = nil;
          rec->as_alloc_bytes = 0ull;
        }
        rec->as_size = 0ull;
        pthread_mutex_unlock(&rt->mu);
        invalidateTlasVa(rt, ops, dstVa, RSL_W_NO_MEMORY);
        return NO;
      }
    } else {
      if (rec->as) {
        rtRetireAllocLocked(rt, ops, rec->as, rec->as_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, rec->as_alloc_bytes);
      }
      uint64_t asAllocBytes = rtAllocBytes(nextAs, allocSize);
      rec->as = nextAs;
      rec->as_size = allocSize;
      rec->as_alloc_bytes = asAllocBytes;
      rt->totalTlasBytes += asAllocBytes;
      ops->add_resident(ops->ctx, rec->as);
      if (trimAsTarget > 0ull && prevAsAllocBytes > asAllocBytes) {
        rt->statTrimCount++;
        rt->statTrimSavedBytes += (prevAsAllocBytes - asAllocBytes);
      }
      canRefit = NO;
    }
  }
  // Shrink oversized TLAS instMeta behind GPU fence after 120 consecutive <25% builds (2 MiB floor).
  uint64_t trimMetaTarget = 0ull;
  if (rec->instMeta && rec->instMeta.length >= metaBytes) {
    trimMetaTarget = execRtTrimStep(&rec->metaTrim, metaBytes, (uint64_t)rec->instMeta.length,
                                    EXEC_RT_TRIM_META_FLOOR, EXEC_RT_TRIM_WINDOW_FRAMES);
  } else {
    rec->metaTrim = (XnRtTrimTracker){0};
  }
  if (!rec->instMeta || rec->instMeta.length < metaBytes || trimMetaTarget > 0ull) {
    uint64_t oldLen = rec->instMeta ? rec->instMeta.length : 0ull;
    uint64_t prevMetaAllocBytes = rec->meta_alloc_bytes;
    uint64_t allocBytes = (trimMetaTarget > 0ull)
        ? trimMetaTarget
        : growBytes(metaBytes, oldLen, 4096ull);
    id<MTLBuffer> nextMeta = [rt->device newBufferWithLength:allocBytes
                                                     options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
    if (nextMeta) {
      if (rec->instMeta) {
        rtRetireAllocLocked(rt, ops, rec->instMeta, rec->meta_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, rec->meta_alloc_bytes);
      }
      uint64_t metaAllocBytes = rtAllocBytes(nextMeta, allocBytes);
      rec->instMeta = nextMeta;
      rec->meta_alloc_bytes = metaAllocBytes;
      rt->totalTlasBytes += metaAllocBytes;
      ops->add_resident(ops->ctx, rec->instMeta);
      if (trimMetaTarget > 0ull && prevMetaAllocBytes > metaAllocBytes) {
        rt->statTrimCount++;
        rt->statTrimSavedBytes += (prevMetaAllocBytes - metaAllocBytes);
      }
    } else if (trimMetaTarget == 0ull && rec->instMeta) {
      rtRetireAllocLocked(rt, ops, rec->instMeta, rec->meta_alloc_bytes);
      subBytesSafe(&rt->totalTlasBytes, rec->meta_alloc_bytes);
      rec->instMeta = nil;
      rec->meta_alloc_bytes = 0ull;
    }
  }
  if (!rec->instMeta) {
    pthread_mutex_unlock(&rt->mu);
    invalidateTlasVa(rt, ops, dstVa, RSL_W_NO_ROWS);
    return NO;
  }
  rec->inst_count = instCount;
  rec->cap_count = capCount;
  rec->buildFlags = b->flags;
  if (spots) {
    g_xn_rt_places_did[canRefit ? 0 : 1]++;
    if (canRefit) rt->spots->updates++;
    else if (!spots->full) { rt->spots->full[4]++; spots->updates = spots->fresh = 0u; }   // the structure was replaced: the places hold, the tree is new
  }
  rec->nativeRefits = canRefit && !isUpdate ? rec->nativeRefits + 1 : 0;
  rec->generation = ++rt->gen;
  rec->allow_update = canRefit ? srcRec->allow_update : allowUpd;
  out->topoMoved = NO;
  if (canRefit) {
    rec->topo_gen = srcRec->topo_gen;
    rec->built_topo_gen = srcRec->built_topo_gen;
  } else {
    out->topoMoved = rec->built_topo_gen != rec->topo_gen;
    rec->built_topo_gen = rec->topo_gen;
  }
  uint32_t slot = rec->slot;
  id<MTLAccelerationStructure> dstAs = rec->as;
  id<MTLAccelerationStructure> srcAs = canRefit ? srcRec->as : nil;
  id<MTLBuffer> meta = rec->instMeta;
  uint64_t metaGpu = meta.gpuAddress;
  uint64_t dummyResId = rt->dummyBlas ? rt->dummyBlas.gpuResourceID._impl : 0ull;
  uint32_t tlasSeq = ++rt->tlasSeq;
  uint32_t priorBuildSeq = srcRec ? srcRec->last_build_seq : 0u;
  rec->last_build_seq = execRtTlasLastBuildSeqNext(priorBuildSeq, tlasSeq, canRefit ? 1 : 0);
  rec->last_tlas_seq = tlasSeq;
  rec->spots_seq = spots ? tlasSeq : 0u;
  rec->last_tlas_ticket = curTkt;
  rt->tlasLastBuildSeq[slot] = rec->last_build_seq;
  if (rt->scenes) {   // where the scene's objects are listed, for sceneNamesLocked
    rt->lossObjects[slot] = (RslObjects){0};
    rec->list = nil; rec->list_va = b->instances_va; rec->list_ptrs = b->is_ptr_array != 0;
    rec->list_marked = peekMarks(rt, rec, rec->list_marks);
  }
  rt->slotsOff &= ~(1ull << slot);
  if (rt->scenes) rslBuilt(rt->scenes, dstVa, tlasSeq, instCount, (ops && ops->cur_queue) ? ops->cur_queue(ops->ctx) : 0u, curTkt);

  // Acquire a strictly free (completed & drained) missBuf slot; if all 4 are in-flight, pass 0 (skip harvesting).
  id<MTLBuffer> curMissBuf = nil;
  if (curTkt != 0ull && instCount > 0u) {
    for (uint32_t r = 0; r < kRtMissRings; r++) {
      if (rt->missTicket[r] == 0ull && rt->missDrained[r]) {
        curMissBuf = rt->missBuf[r];
        rt->missTicket[r] = curTkt;
        rt->missInvalGen[r] = rt->invalGen;
        rt->missTlasSeq[r] = tlasSeq;
        rt->missTlasVa[r] = dstVa;
        rt->missInstCount[r] = instCount;
        rt->missRefit[r] = canRefit;
        rt->missDrained[r] = NO;
        break;
      }
    }
  }

  GpuRtTlasEntry tlasEnt = {
    .guest_va = dstVa,
    .mtl_res_id = dstAs.gpuResourceID._impl,
    .inst_meta_gpu = metaGpu,
    .inst_count = instCount,
    .flags = XN_RT_TLAS_VALID | XN_RT_TLAS_HAS_META,
    .generation = rec->generation,
    .rows_gpu = rt->only ? metaGpu + (uint64_t)instCount * sizeof(GpuRtInstMeta) : 0ull
  };
  const uint32_t newCount = tableCountLocked(rt, slot);
  atomic_store_explicit(&rt->activeTlasCount, newCount, memory_order_release);
  rt->statTlasBuilds++;
  if (canRefit) { rt->statRefits++; rt->statTlasRefits++; }
  pthread_mutex_unlock(&rt->mu);

  if (rt->only) {
    // Unreplaced guest readers must see an empty root, never recycled scene data.
    uint64_t offset = 0;
    id<MTLBuffer> guest = (__bridge id<MTLBuffer>)memGpuBuffer(rt->mem, dstVa, sizeof execRtEmptyTlasHeader, &offset);
    if (guest) ops->write_buf(ops->ctx, guest, offset, execRtEmptyTlasHeader, sizeof execRtEmptyTlasHeader);
  }
  // Publish TLAS entry and clear the acquired missBuf slot on the GPU stream (strictly ordered before rt_convert_instances).
  uint64_t slotOff = offsetof(GpuRtTable, tlas) + (uint64_t)slot * sizeof(GpuRtTlasEntry);
  tableEntry(rt, ops, slot, &tlasEnt);
  if (g_xn_rt_count_late) ops->write_buf(ops->ctx, rt->tableBuf, offsetof(GpuRtTable, count), &newCount, sizeof newCount);
  if (xnAlarmPlant("ray_scene")) {   // the fault itself: every ray misses until the next build
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit, NO);   // two writes to the same place
    pthread_mutex_lock(&rt->mu);
    invalidateTlasSlotLocked(rt, ops, slot, RSL_W_PLANTED);
    pthread_mutex_unlock(&rt->mu);
  }
  if (xnAlarmPlant("ray_slot")) {   // the scene is built, but its address is in no slot until the next build
    const GpuRtTlasEntry none = {0};
    ops->barrier(ops->ctx, MTLStageBlit, MTLStageBlit, NO);
    ops->write_buf(ops->ctx, rt->tableBuf, slotOff, &none, sizeof none);
    pthread_mutex_lock(&rt->mu);
    rt->tlasSlotVa[slot] = 0ull; rec->slot = XN_RT_MAX_TLAS;
    sceneLostLocked(rt, slot, dstVa, RSL_IS_OUT, RSL_W_PLANTED);
    pthread_mutex_unlock(&rt->mu);
  }
  if (curMissBuf) {
    // see kRtMissHdrClearBytes for the reader / writer audit.
    ops->fill_buf(ops->ctx, curMissBuf, 0ull, kRtMissHdrClearBytes, 0u);
  }

  // Convert D3D12_RAYTRACING_INSTANCE_DESC[] -> MTLIndirectAccelerationStructureInstanceDescriptor[] + GpuRtInstMeta[] on GPU.
  out->ca = (RtConvInstArgs){
    .window_gpu = memGpuTable(rt->mem),
    .instances_va = b->instances_va,
    .blas_hash_gpu = rt->blasHashBuf.gpuAddress,
    .slot_aux_gpu = rt->slotAuxBuf.gpuAddress,
    .out_mtl_gpu = mtlDescGpu,
    .out_meta_gpu = metaGpu,
    .tlas_guest_va = dstVa,
    .tlas_flags_gpu = rt->tableBuf.gpuAddress + slotOff + offsetof(GpuRtTlasEntry, flags),
    .dummy_blas_res_id = dummyResId,
    .miss_buf_gpu = curMissBuf ? curMissBuf.gpuAddress : 0ull,
    .inst_count = instCount,
    // Only mode: bit 0 = pointer layout, RT_DIAG_FLAG = diag counters/samples (rt_registry_instances).
    .is_ptr_array = rt->only ? ((b->is_ptr_array ? 1u : 0u) | (rt->diag ? (uint32_t)RT_DIAG_FLAG : 0u))
                             : b->is_ptr_array,
    .hash_mask = xnAlarmPlant("ray_mesh") ? 0u : XN_RT_BLAS_HASH_SIZE - 1u,   // planted: it looks in one place only and finds no mesh
    .tlas_seq = tlasSeq,
    .cap_count = capCount,
    .pad = rt->only ? 1u : 0u   // rt_registry_instances: write the transforms too
  };
  out->threads = capCount;
  if (spots) {
    out->ca.places_gpu = ops->upload_bytes(ops->ctx, spots->place, (uint64_t)instCount * 4ull);
    out->ca.empty_gpu = spots->nempty ? ops->upload_bytes(ops->ctx, spots->empty, (uint64_t)spots->nempty * sizeof *spots->empty) : 0ull;
    out->ca.empty_count = spots->nempty;
    if (!g_xn_rt_places_bare) { out->ca.none_res_id = dummyResId; out->ca.dummy_blas_res_id = rt->standIn.gpuResourceID._impl; }
    out->ca.lost_gpu = rt->spots->lost.gpuAddress;
    out->threads = instCount + spots->nempty;
    if ((rt->spots->updates + rt->spots->full[0] + rt->spots->full[2]) % 1200u == 0u) spotsSay(rt);
  }
  [pool addObject:desc];
  [pool addObject:dstAs];
  if (srcAs) [pool addObject:srcAs];
  if (rt->places) [pool addObject:meta];
  out->meta = rt->places ? meta : nil;
  out->desc = desc;
  out->dstAs = dstAs;
  out->srcAs = srcAs;
  out->dstVa = dstVa;
  out->scratchLen = canRefit ? sizes.refitScratchBufferSize : sizes.buildScratchBufferSize;
  out->instCount = instCount;
  out->capCount = capCount;
  out->slot = slot;
  out->canRefit = canRefit;
  return YES;
}

// The game asks for a build. The scene log hears of it before anything can fail, and again if we could not do it.
static BOOL prepAskedTlas(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *b, RtTlasPrep *out, NSMutableArray *pool) {
  const uint64_t va = b->dst_va & kRtVaMask;
  if (!va || !rt->scenes) return prepTlas(rt, ops, b, out, pool);
  pthread_mutex_lock(&rt->mu);
  const RslScene *was = rslFind(rt->scenes, va);
  const BOOL again = was && was->state == RSL_ON;
  rslAsk(rt->scenes, va, xnProf3dFrame());
  pthread_mutex_unlock(&rt->mu);
  if (again && xnAlarmPlant("ray_old")) return NO;   // the build is left out: the scene before it stays
  ExecBuildAS none = *b;
  none.instance_count = 0u;
  if (prepTlas(rt, ops, xnAlarmPlant("ray_empty") ? &none : b, out, pool)) return YES;
  pthread_mutex_lock(&rt->mu);
  rslAsk(rt->scenes, va, xnProf3dFrame());
  pthread_mutex_unlock(&rt->mu);
  return NO;
}

// ---- XNATIVE_RT_PLACES_LOG=1 (exec_rt_places.h). A log only: nothing here changes what is built.
static uint64_t rplNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void rplCompare(RplLog *l, RplJob *j) {   // on the log's own thread, one build after the other
  const uint64_t t0 = rplNs();
  const GpuRtInstMeta *m = j->back.contents;
  const float *rows = (const float *)(m + j->n);
  RplWas *w = NULL;
  for (uint32_t i = 0; i < 16u && !w; i++) if (l->was[i].va == j->va || !l->was[i].va) w = &l->was[i];
  if (!w) return;
  uint32_t live = 0, unknown = 0, flat = 0, diff = 0, kinds = 0, old = 0, first = UINT32_MAX;
  RplObj *o = calloc((size_t)j->n + 1u, sizeof *o);
  if (!o) return;
  uint32_t no = 0;
  for (uint32_t i = 0; i < j->n; i++) {
    const RplDesc *d = &j->list[i];
    int part;
    const uint32_t k = rplDiffer(d, &m[i], rows + (size_t)i * 12u, &part);
    if (k) {
      diff++; kinds |= k;
      if (first == UINT32_MAX) first = i;
      if (w->list && i < w->nlist && !rplDiffer(&w->list[i], &m[i], rows + (size_t)i * 12u, &part)) old++;   // the GPU used what the build before had here
    }
    if (!rplLive(d)) continue;
    live++;
    if (!m[i].inst_node_ptr) unknown++;
    if (!rt_inst_matrix_ok(d->row)) { flat++; continue; }   // no ray can meet it: it would get no place
    o[no++] = (RplObj){.mesh = (uint32_t)(rplMesh(d) >> 8), .p = {d->row[3], d->row[7], d->row[11]}, .map = m[i].blas_prim_ptrs};
  }
  RplMatch r = {0};
  const BOOL follows = w->va && w->nth + 1u == j->nth && w->o;
  if (follows && !rplMatch(w->o, w->n, o, no, &r)) { free(o); return; }
  fprintf(stderr, "[RT_PLACES] f=%llu va=%llx nth=%u n=%u live=%u unknown=%u flat=%u diff=%u kinds=%x old=%u unread=%u follows=%d still=%u moved=%u new=%u gone=%u remade=%u sure=%u cam=%.3f,%.3f,%.3f far=%.2f topo=%d flags=%x ptrs=%d read_us=%.1f match_us=%.1f\n",
          (unsigned long long)j->frame, (unsigned long long)j->va, j->nth, j->n, live, unknown, flat, diff, kinds, old, j->unread, (int)follows, r.still, r.moved,
          r.fresh, r.gone, r.remade, r.sure, (double)r.cam[0], (double)r.cam[1], (double)r.cam[2], (double)r.farthest, (int)j->topo, j->flags, (int)j->ptrs, (double)j->ns_read / 1e3, (double)(rplNs() - t0) / 1e3);
  if (first != UINT32_MAX && l->told < 40u) {
    const RplDesc *d = &j->list[first];
    const float *g = rows + (size_t)first * 12u;
    l->told++;
    fprintf(stderr, "[RT_PLACES] differs f=%llu va=%llx object %u: processor id=%x flags=%x mesh=%llx at %.3f %.3f %.3f, GPU known=%d id=%x flags=%x mesh=%llx at %.3f %.3f %.3f\n",
            (unsigned long long)j->frame, (unsigned long long)j->va, first, d->id_mask, d->contribution_flags, (unsigned long long)rplMesh(d), (double)d->row[3], (double)d->row[7], (double)d->row[11],
            m[first].inst_node_ptr != 0u, m[first].word0, m[first].word1, (unsigned long long)m[first].blas_base_shr8 << 8, (double)g[3], (double)g[7], (double)g[11]);
  }
  free(w->o); free(w->list);
  w->va = j->va; w->nth = j->nth; w->o = o; w->n = no;
  w->list = malloc((size_t)j->n * sizeof *w->list); w->nlist = w->list ? j->n : 0u;
  if (w->list) memcpy(w->list, j->list, (size_t)j->n * sizeof *w->list);
}
static void rplHandOver(RplLog *l, uint64_t ended) {   // what the GPU has ended, in the order of the builds
  while (l->count && l->job[l->order[l->head]].ticket <= ended) {
    RplJob *j = &l->job[l->order[l->head]];
    l->head = (l->head + 1u) % kRplJobs; l->count--;
    atomic_store(&j->busy, 2u);
    dispatch_async(l->q, ^{ rplCompare(l, j); atomic_store(&j->busy, 0u); });
  }
}
static void rplDrain(ExecRt *rt, const ExecRtOps *ops) {
  rplHandOver(rt->places, ops->ended_ticket ? ops->ended_ticket(ops->ctx) : 0ull);
}
// Reads the game's list as the design would: now, while the build is encoded. NULL: nothing to log.
static RplJob *rplRead(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *b, const RtTlasPrep *p) {
  RplLog *l = rt->places;
  if (!l || !rt->only || p->instCount < RPL_MIN || !ops->cur_ticket || !ops->ended_ticket || !ops->copy_buf) return NULL;
  rplDrain(rt, ops);
  uint32_t s = 0;
  while (s < 16u && l->scene[s].va && l->scene[s].va != p->dstVa) s++;
  if (s == 16u) return NULL;
  l->scene[s].va = p->dstVa;
  const uint32_t nth = ++l->scene[s].nth, n = p->instCount;   // counted also when no job is free: then the next build does not "follow"
  const uint64_t cur = ops->cur_ticket(ops->ctx);
  RplJob *j = NULL;
  for (uint32_t i = 0; i < kRplJobs && !j; i++) if (!atomic_load(&l->job[i].busy)) j = &l->job[i];
  if (!j || !cur) { l->full++; return NULL; }
  if (j->room < n) {
    RplDesc *list = realloc(j->list, (size_t)(n + n / 4u) * sizeof *list);
    if (!list) return NULL;
    j->list = list; j->room = n + n / 4u;
  }
  const uint64_t bytes = (uint64_t)n * (sizeof(GpuRtInstMeta) + 48u);
  if (!j->back || j->backBytes < bytes) {
    id<MTLBuffer> back = [rt->device newBufferWithLength:bytes + bytes / 4u options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!back) return NULL;
    pthread_mutex_lock(&rt->mu);
    if (j->back) rtRetireAllocLocked(rt, ops, j->back, 0);
    pthread_mutex_unlock(&rt->mu);
    ops->add_resident(ops->ctx, back);
    j->back = back; j->backBytes = bytes + bytes / 4u;
  }
  const uint64_t t0 = rplNs();
  j->ptrs = b->is_ptr_array != 0; j->unread = 0u;
  if (!j->ptrs) {   // a page at a time; one that can't be read must not hide the others
    for (uint32_t i = 0; i < n;) {
      const uint64_t va = b->instances_va + (uint64_t)i * 64ull, left = (MEM_PAGE - (va & (MEM_PAGE - 1ull)) + 63ull) / 64ull;
      const uint32_t some = (uint32_t)MIN((uint64_t)(n - i), left);
      if (!peekGuest(rt->mem, va, &j->list[i], (uint64_t)some * 64ull)) { memset(&j->list[i], 0, (size_t)some * 64u); j->unread += some; }
      i += some;
    }
  } else for (uint32_t i = 0; i < n; i++) {
    uint64_t at = 0;
    memset(&j->list[i], 0, 64);
    if (!peekGuest(rt->mem, b->instances_va + i * 8ull, &at, 8)) { j->unread++; continue; }
    if (at >= 0x10000ull && !peekGuest(rt->mem, at & 0xffffffffffull, &j->list[i], 64)) { memset(&j->list[i], 0, 64); j->unread++; }
  }
  j->ns_read = rplNs() - t0;
  atomic_store(&j->busy, 1u);
  j->va = p->dstVa; j->n = n; j->nth = nth; j->frame = xnProf3dFrame(); j->flags = b->flags; j->ticket = cur; j->topo = p->topoMoved;
  return j;
}
// After the builds: the metadata and rows the GPU made from the list. The scene's next conversion waits for copies by itself.
static void rplCopy(ExecRt *rt, const ExecRtOps *ops, const RtTlasPrep *p, RplJob *j) {
  if (!j) return;
  RplLog *l = rt->places;
  if (!p->meta || p->meta.length < (uint64_t)j->n * (sizeof(GpuRtInstMeta) + 48u)) { atomic_store(&j->busy, 0u); return; }
  ops->barrier(ops->ctx, MTLStageDispatch, MTLStageBlit, NO);
  ops->copy_buf(ops->ctx, p->meta, 0, j->back, 0, (uint64_t)j->n * (sizeof(GpuRtInstMeta) + 48u));
  j->ticket = ops->cur_ticket(ops->ctx);
  l->order[(l->head + l->count++) % kRplJobs] = (uint32_t)(j - l->job);
}

static void encodeTlasConvert(ExecRt *rt, const ExecRtOps *ops, const RtTlasPrep *p) {
  uint64_t argsGpu = ops->upload_bytes(ops->ctx, &p->ca, sizeof p->ca);
  ops->need_stage(ops->ctx, MTLStageDispatch);
  ops->dispatch_kernel(ops->ctx, rt->psoConvertInst, &argsGpu, 1u, MTLSizeMake(p->threads, 1, 1));
}

static void encodeTlasBuild(const ExecRtOps *ops, const RtTlasPrep *p) {
  uint64_t scratchGpu = p->scratchLen ? ops->alloc_scratch(ops->ctx, p->scratchLen) : 0ull;
  MTL4BufferRange scratchRange = MTL4BufferRangeMake(scratchGpu, p->scratchLen);
  id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
  execRtStepBuild(ops->cur_ticket ? ops->cur_ticket(ops->ctx) : 0ull, p->dstVa, p->instCount, p->canRefit && p->srcAs, 1, p->srcAs == p->dstAs);
  if (p->canRefit && p->srcAs) {
    [enc refitAccelerationStructure:p->srcAs
                         descriptor:p->desc
                        destination:(p->srcAs == p->dstAs ? nil : p->dstAs)
                      scratchBuffer:scratchRange];
  } else {
    [enc buildAccelerationStructure:p->dstAs descriptor:p->desc scratchBuffer:scratchRange];
  }
}

static void buildTlas(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *b) {
  if (!(b->dst_va & kRtVaMask)) return;
  ensureDummyBlasBuilt(rt, ops);
  // Drain any GPU-completed missBuf slots and lazily build up to kRtStaticBatchLimit static .rpf BLASes.
  drainAndBuildStaticBlases(rt, ops);
  NSMutableArray *pool = [NSMutableArray arrayWithCapacity:3];
  RtTlasPrep p;
  if (!prepAskedTlas(rt, ops, b, &p, pool)) return;
  if (p.capCount > 0u) {
    ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure, MTLStageDispatch, YES);
    encodeTlasConvert(rt, ops, &p);
    ops->barrier(ops->ctx, MTLStageDispatch, MTLStageAccelerationStructure, NO);
  } else {
    ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure, MTLStageAccelerationStructure, YES);
  }
  encodeTlasBuild(ops, &p);
  ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit, MTLStageDispatch, p.capCount == 0u);
  if (rt->places) rplCopy(rt, ops, &p, rplRead(rt, ops, b, &p));
}

// only mode writes an empty guest header at every TLAS dst during prep, i.e. before any batched convert
// reads instances. Reject a TLAS whose header page backs another member's instance array (either direction).
static BOOL tlasHeaderClear(Mem *mem, const ExecBuildAS *hdr, const ExecBuildAS *inst) {
  uint64_t bytes = execRtTlasInstBytes(inst);
  if (!bytes) return YES;
  uint32_t page = memGpuPageAt(mem, hdr->dst_va & kRtVaMask);
  if (page == MEM_NONE) return YES;   // memGpuBuffer finds no backing: no header write
  return disjointPages(mem, page, inst->instances_va, bytes);
}

int execRtBatchTlasOk(ExecRt *rt, const ExecBuildAS *t, const ExecBuildAS *const *prior, uint32_t n) {
  if (!rt || !rt->enabled || !rt->only) return 1;
  for (uint32_t k = 0; k < n; ++k)
    if (!tlasHeaderClear(rt->mem, t, prior[k]) || !tlasHeaderClear(rt->mem, prior[k], t)) return 0;
  return 1;
}

uint32_t execRtBuildTlasBatch(ExecRt *rt, const ExecRtOps *ops, const ExecBuildAS *const *batch, uint32_t count,
                              const ExecRtGeom *geoms, uint32_t ngeoms) {
  if (!rt || !rt->enabled || !ops || !batch || !count) return 0;
  if (count > EXEC_RT_TLAS_RUN_CAP) count = EXEC_RT_TLAS_RUN_CAP;
  // Slot pre-check: allocTlasSlotLocked may evict a live slot when none is free. A batch member must never take
  // another member's slot (its table entry / flags word would be shared by two in-flight converts).
  BOOL slotsOk = count > 1u;
  if (slotsOk) {
    pthread_mutex_lock(&rt->mu);
    uint32_t need = 0u, freeSlots = 0u;
    for (uint32_t i = 0; i < XN_RT_MAX_TLAS; i++) if (rt->tlasSlotVa[i] == 0ull) freeSlots++;
    for (uint32_t k = 0; k < count; k++) {
      // Same test prepTlas uses before allocTlasSlotLocked (which may take any free slot otherwise).
      uint64_t va = batch[k]->dst_va & kRtVaMask;
      ExecRtTlasRec *rec = rt->tlasMap[@(va)];
      if (!rec || rec->slot >= XN_RT_MAX_TLAS || rt->tlasSlotVa[rec->slot] != va) need++;
    }
    slotsOk = need <= freeSlots;
    pthread_mutex_unlock(&rt->mu);
  }
  if (!slotsOk) {
    for (uint32_t k = 0; k < count; k++) execRtBuildAS(rt, ops, batch[k], geoms, ngeoms);
    return count;
  }
  // Static BLAS drains (and the dummy BLAS) first: TLAS members only ever see a more complete BLAS cache, and a
  // drain-time eviction can no longer invalidate a member already published in this batch.
  ensureDummyBlasBuilt(rt, ops);
  for (uint32_t k = 0; k < count; k++) drainAndBuildStaticBlases(rt, ops);
  NSMutableArray *pool = [NSMutableArray arrayWithCapacity:(NSUInteger)count * 3u];
  RtTlasPrep prep[EXEC_RT_TLAS_RUN_CAP];
  const ExecBuildAS *asked[EXEC_RT_TLAS_RUN_CAP];
  uint32_t n = 0u;
  BOOL anyInst = NO;
  for (uint32_t k = 0; k < count; k++) {
    if (prepAskedTlas(rt, ops, batch[k], &prep[n], pool)) {
      asked[n] = batch[k];
      anyInst |= prep[n].capCount > 0u;
      n++;
    }
  }
  if (n) {
    // Every table / missBuf / guest-header blit and prior AS work -> all converts (or straight to the builds).
    ops->barrier(ops->ctx, MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure,
                 anyInst ? MTLStageDispatch : MTLStageAccelerationStructure, YES);
    if (anyInst) {
      for (uint32_t k = 0; k < n; k++) if (prep[k].capCount) encodeTlasConvert(rt, ops, &prep[k]);
      ops->barrier(ops->ctx, MTLStageDispatch, MTLStageAccelerationStructure, NO);
    }
    // Disjoint dst / src ASes and separately allocated scratch: the builds run concurrently.
    for (uint32_t k = 0; k < n; k++) encodeTlasBuild(ops, &prep[k]);
    ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageDispatch | MTLStageBlit, MTLStageDispatch, !anyInst);
    if (rt->places) for (uint32_t k = 0; k < n; k++) rplCopy(rt, ops, &prep[k], rplRead(rt, ops, asked[k], &prep[k]));
  }
  [pool removeAllObjects];
  return count;
}

void execRtBuildAS(ExecRt *rt, const ExecRtOps *ops,
                   const ExecBuildAS *b, const ExecRtGeom *geoms, uint32_t ngeoms) {
  if (!rt || !rt->enabled || !ops || !b) return;
  if (b->type == EXEC_RT_TYPE_BLAS) buildBlas(rt, ops, b, geoms, ngeoms);
  else if (b->type == EXEC_RT_TYPE_TLAS) buildTlas(rt, ops, b);
}

uint32_t execRtCompactSizes(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *queries, uint32_t count) {
  if (!rt || !rt->enabled || !rt->only || !ops || !queries || !count) return 0;
  count = execRtCompactPrefix(queries, count, MEM_PAGE);
  id<MTL4ComputeCommandEncoder> enc = nil;
  uint32_t n = 0;
  for (; n < count; ++n) {
    const ExecCopyAS *c = &queries[n];
    ExecRtSpan dst = directSpan(rt->mem, c->dst_va, 8);
    if (!dst.address) break;
    uint64_t srcVa = c->src_va & kRtVaMask;
    pthread_mutex_lock(&rt->mu);
    ExecRtBlasRec *br = rt->blasMap[@(srcVa)];
    ExecRtTlasRec *tr = br ? nil : rt->tlasMap[@(srcVa)];
    id<MTLAccelerationStructure> as = br ? br->as : (tr ? tr->as : nil);
    if (as) ++rt->postQueries;
    pthread_mutex_unlock(&rt->mu);
    if (!as) {
      if (n) break; // Close the AS batch before the fallback blit.
      uint64_t offset = 0;
      id<MTLBuffer> out = (__bridge id<MTLBuffer>)memGpuBuffer(rt->mem, c->dst_va, 8, &offset);
      if (out) ops->fill_buf(ops->ctx, out, offset, 8, 0);
      return 1;
    }
    if (!n) {
      ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure, NO);
      enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
    }
    [enc writeCompactedAccelerationStructureSize:as toBuffer:MTL4BufferRangeMake(dst.address, 8)];
  }
  if (n) ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageBlit | MTLStageDispatch, YES);
  return n;
}

static BOOL blasHashHasRoomLocked(const ExecRt *rt, uint64_t va) {
  const GpuRtBlasEntry *ht = rt->blasShadow;
  uint32_t mask = XN_RT_BLAS_HASH_SIZE - 1u;
  uint32_t slot = (uint32_t)rtHashVa(va) & mask;
  for (uint32_t probe = 0; probe < 128u; probe++) {
    uint32_t idx = (slot + probe) & mask;
    if (ht[idx].guest_va == va || ht[idx].guest_va == 0ull ||
        ht[idx].guest_va == kRtTombstoneVa || !(ht[idx].flags & 1u))
      return YES;
  }
  return NO;
}

// How the copy is really made. The title sees no difference: it gets the size it was told, and guest_span keeps following c->mode. With a known smaller size it stays a compacting copy.
static uint32_t rtCopyMode(uint32_t mode, uint64_t knownC, BOOL allowUpd, BOOL shape) {
  return mode == EXEC_RT_COPY_COMPACT && !knownC && allowUpd && shape ? EXEC_RT_COPY_CLONE : mode;
}

typedef struct {
  uint32_t mode;
  uint32_t srcSlot, dstSlot;
  uint32_t ttris;
  uint32_t compactSlot; // UINT32_MAX if no fallback compaction size query scheduled
  GpuRtBlasEntry blasEnt;
  __unsafe_unretained id<MTLAccelerationStructure> sAs, dAs;
  __unsafe_unretained id<MTLBuffer> sPrimBuf, dPrimBuf;
  __unsafe_unretained id<MTLBuffer> sVertsBuf, dVertsBuf;
} RtCopyPrep;

uint32_t execRtCopyASBatch(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *const *copies, uint32_t count) {
  if (!rt || !rt->enabled || !ops || !copies || count < 2u) return 0u;
  if (count > EXEC_RT_COPY_BATCH_CAP) count = EXEC_RT_COPY_BATCH_CAP;
  const BOOL outOfLineVerts =
      execRtBlasVertsMode(rt->includeVertices ? 1 : 0, 0) == EXEC_RT_VERTS_OUT_OF_LINE;

  RtCopyPrep prep[EXEC_RT_COPY_BATCH_CAP];
  NSMutableArray *pool = [NSMutableArray arrayWithCapacity:(NSUInteger)count * 6u];
  uint32_t n = 0u;
  BOOL anyCompactQuery = NO;

  pthread_mutex_lock(&rt->mu);
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
  uint64_t ended = endedTicketLocked(rt, ops);
  // First pass: check eligible BLAS-copy prefix and total extra physical bytes before a single eviction pass.
  uint32_t elig = 0u;
  uint64_t totalExtra = 0ull;
  for (; elig < count; ++elig) {
    const ExecCopyAS *c = copies[elig];
    if (!c || (c->mode != EXEC_RT_COPY_CLONE && c->mode != EXEC_RT_COPY_COMPACT)) break;
    uint64_t srcVa = c->src_va & kRtVaMask;
    uint64_t dstVa = c->dst_va & kRtVaMask;
    if (!srcVa || !dstVa || srcVa == dstVa) break;
    ExecRtBlasRec *srcB = rt->blasMap[@(srcVa)];
    if (!srcB || srcB->is_bad || srcB->total_tris == 0u || !srcB->as || !srcB->primPtrs) break;
    if (outOfLineVerts && !srcB->vertsBuf) break;
    if (!rt->only && !srcB->directMap && c->mode == EXEC_RT_COPY_COMPACT) break;
    // Defensive disjointness check (also guaranteed by execRtCopyRunCollect).
    BOOL alias = NO;
    for (uint32_t j = 0; j < elig; ++j) {
      uint64_t pd = copies[j]->dst_va & kRtVaMask;
      uint64_t ps = copies[j]->src_va & kRtVaMask;
      if (dstVa == pd || dstVa == ps || srcVa == pd) { alias = YES; break; }
    }
    if (alias) break;
    uint64_t knownC = (c->mode == EXEC_RT_COPY_COMPACT && !srcB->compacted)
                          ? lookupCompletedCompactSizeLocked(rt, srcVa, srcB, ended)
                          : 0ull;
    uint64_t wantAsSize = (knownC > 0ull) ? knownC : srcB->as_size;
    totalExtra += rtEstAllocExtraLocked(rt, wantAsSize) +
                  rtEstAllocExtraLocked(rt, (uint64_t)srcB->total_tris * 4ull) +
                  (outOfLineVerts ? rtEstAllocExtraLocked(rt, (uint64_t)srcB->total_tris * 36ull) : 0ull);
  }
  if (elig < 2u) {
    pthread_mutex_unlock(&rt->mu);
    return 0u;
  }

  for (uint32_t k = 0; k < elig; ++k) rt->blasMap[@(copies[k]->src_va & kRtVaMask)]->copying = YES;   // all found above, under this lock
  evictBlasIfNeededLocked(rt, ops, totalExtra);
  for (uint32_t k = 0; k < elig; ++k) rt->blasMap[@(copies[k]->src_va & kRtVaMask)]->copying = NO;    // and none of them went

  // Second pass: allocate / upsert destinations under the single rt->mu acquisition.
  for (uint32_t k = 0; k < elig; ++k) {
    const ExecCopyAS *c = copies[k];
    uint64_t srcVa = c->src_va & kRtVaMask;
    uint64_t dstVa = c->dst_va & kRtVaMask;
    ExecRtBlasRec *srcB = rt->blasMap[@(srcVa)];
    if (!srcB || srcB->is_bad || srcB->total_tris == 0u || !srcB->as || !srcB->primPtrs) break;
    if (outOfLineVerts && !srcB->vertsBuf) break;
    if (!blasHashHasRoomLocked(rt, dstVa)) break;

    uint32_t ttris = srcB->total_tris;
    uint32_t srcOpq = srcB->opq_tris;
    uint32_t srcNonOpq = srcB->nonopq_tris;
    BOOL srcStatic = srcB->is_static;
    BOOL srcAllowUpd = srcB->allow_update;
    uint32_t srcSlot = srcB->hash_slot;
    id<MTLAccelerationStructure> sAs = srcB->as;
    id<MTLBuffer> sPrimBuf = srcB->primPtrs;
    id<MTLBuffer> sVertsBuf = outOfLineVerts ? srcB->vertsBuf : nil;
    uint64_t needPrimBytes = (uint64_t)ttris * 4ull;
    uint64_t needVertsBytes = outOfLineVerts ? (uint64_t)ttris * 36ull + (srcB->offNan ? rtOffMarks(ttris) : 0ull) : 0ull;
    uint64_t knownC = (c->mode == EXEC_RT_COPY_COMPACT && !srcB->compacted)
                          ? lookupCompletedCompactSizeLocked(rt, srcVa, srcB, ended)
                          : 0ull;
    const uint32_t mode = rtCopyMode(c->mode, knownC, srcAllowUpd, srcB->directShape != nil);
    g_rt_whole_did += mode != c->mode;
    uint64_t wantAsSize = (knownC > 0ull) ? knownC : srcB->as_size;
    BOOL dstIsCompacted = (knownC > 0ull || srcB->compacted ||
                           (!rt->heapPoolEnabled && srcB->as_alloc_bytes <= 16384ull) ||
                           wantAsSize < EXEC_RT_HEAP_SMALL_CUTOFF);
    uint64_t estWantAlloc = rtEstAllocExtraLocked(rt, wantAsSize);

    ExecRtBlasRec *dstB = rt->blasMap[@(dstVa)];
    BOOL dstWasNew = (dstB == nil);
    BOOL dstWasBad = (dstB != nil && dstB->is_bad);
    BOOL dstHadPriorAs = (dstB != nil && dstB->as != nil);
    uint32_t dstOldBirth = dstB ? dstB->as_birth_seq : 0u;
    uint32_t dstOldLu = dstB ? lastUseLocked(rt, dstB) : 0u;
    uint64_t dstCurFootprint = (dstB && dstB->as)
        ? (dstB->as_lease.slab_id ? dstB->as_lease.size : dstB->as_alloc_bytes)
        : 0ull;
    BOOL dstOversized = (dstIsCompacted && !srcAllowUpd && dstB != nil && dstB->as != nil &&
                         dstCurFootprint > estWantAlloc * 2ull &&
                         dstCurFootprint - estWantAlloc >= 65536ull);
    BOOL dstStagingEvict = (dstB != nil && dstB->as != nil &&
                            dstB->as_lease.kind == EXEC_RT_HEAP_STAGING && (dstIsCompacted || srcAllowUpd));
    BOOL dstReusedInPlace = (dstB != nil && dstB->as != nil && dstB->as_size >= wantAsSize &&
                             !dstOversized && !dstStagingEvict);
    id<MTLAccelerationStructure> dAs = dstReusedInPlace ? dstB->as : nil;
    XnRtHeapLease newAsLease = {0};
    uint64_t newAsStandaloneBytes = 0ull;
    BOOL newAsAlloc = NO;
    if (!dAs) {
      BOOL willCompact = canScheduleCompactQueryLocked(rt, wantAsSize, srcAllowUpd, dstIsCompacted, curTkt, ended);
      dAs = rtAllocBlasAsLocked(rt, ops, wantAsSize, srcAllowUpd, willCompact, dstIsCompacted,
                                &newAsLease, &newAsStandaloneBytes);
      if (!dAs) break;
      newAsAlloc = YES;
    }
    id<MTLBuffer> dPrimBuf = (dstB && dstB->primPtrs && dstB->primPtrs.length >= needPrimBytes) ? dstB->primPtrs : nil;
    XnRtHeapLease newPrimLease = {0};
    uint64_t newPrimStandaloneBytes = 0ull;
    BOOL newPrimAlloc = NO;
    if (!dPrimBuf) {
      uint64_t allocPrim = (srcStatic || !srcAllowUpd) ? ((needPrimBytes + 255ull) & ~255ull)
                                                       : growBytes(needPrimBytes, 0ull, 4096ull);
      dPrimBuf = rtAllocBlasBufLocked(rt, ops, allocPrim, &newPrimLease, &newPrimStandaloneBytes);
      if (!dPrimBuf) {
        if (newAsAlloc) rtAbortUnusedResourceLocked(rt, ops, dAs, newAsStandaloneBytes, newAsLease);
        dAs = nil;
        break;
      }
      newPrimAlloc = YES;
    }
    id<MTLBuffer> dVertsBuf = nil;
    XnRtHeapLease newVertsLease = {0};
    uint64_t newVertsStandaloneBytes = 0ull;
    BOOL newVertsAlloc = NO;
    if (outOfLineVerts) {
      dVertsBuf = (dstB && dstB->vertsBuf && dstB->vertsBuf.length >= needVertsBytes) ? dstB->vertsBuf : nil;
      if (!dVertsBuf) {
        uint64_t allocVerts = (srcStatic || !srcAllowUpd) ? ((needVertsBytes + 255ull) & ~255ull)
                                                          : growBytes(needVertsBytes, 0ull, 4096ull);
        dVertsBuf = rtAllocBlasBufLocked(rt, ops, allocVerts, &newVertsLease, &newVertsStandaloneBytes);
        if (!dVertsBuf) {
          if (newAsAlloc) rtAbortUnusedResourceLocked(rt, ops, dAs, newAsStandaloneBytes, newAsLease);
          if (newPrimAlloc) rtAbortUnusedResourceLocked(rt, ops, dPrimBuf, newPrimStandaloneBytes, newPrimLease);
          dAs = nil; dPrimBuf = nil;
          break;
        }
        newVertsAlloc = YES;
      }
    }

    [rt->badBlasSet removeObject:@(dstVa)];
    [rt->badRetryCount removeObjectForKey:@(dstVa)];
    if (!dstB) { dstB = [ExecRtBlasRec new]; dstB->guest_va = dstVa; rt->blasMap[@(dstVa)] = dstB; }

    BOOL retiredOldAs = NO;
    if (newAsAlloc) {
      if (dstB->as) {
        retiredOldAs = YES;
        rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->as, dstB->as_alloc_bytes, dstB->as_lease);
        subBytesSafe(&rt->totalBlasBytes, dstB->as_alloc_bytes);
      }
      dstB->as = dAs;
      dstB->as_lease = newAsLease;
      dstB->as_size = wantAsSize;
      dstB->as_alloc_bytes = newAsStandaloneBytes;
      rt->totalBlasBytes += newAsStandaloneBytes;
      if (knownC > 0ull && knownC < srcB->as_size) rt->statCopyCompactDirect++;
    }
    execRtPartsBorn(rt->tlasSeq, !newAsAlloc || !newPrimAlloc || (outOfLineVerts && !newVertsAlloc), &dstB->as_birth_seq, &dstB->lu_floor);
    if (newPrimAlloc) {
      if (dstB->primPtrs) {
        rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->primPtrs, dstB->prim_bytes, dstB->prim_lease);
        subBytesSafe(&rt->totalBlasBytes, dstB->prim_bytes);
      }
      dstB->primPtrs = dPrimBuf;
      dstB->prim_lease = newPrimLease;
      dstB->prim_bytes = newPrimStandaloneBytes;
      rt->totalBlasBytes += newPrimStandaloneBytes;
    }
    if (newVertsAlloc) {
      if (dstB->vertsBuf) {
        rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->vertsBuf, dstB->verts_bytes, dstB->verts_lease);
        subBytesSafe(&rt->totalBlasBytes, dstB->verts_bytes);
      }
      dstB->vertsBuf = dVertsBuf;
      dstB->verts_lease = newVertsLease;
      dstB->verts_bytes = newVertsStandaloneBytes;
      rt->totalBlasBytes += newVertsStandaloneBytes;
    } else if (!outOfLineVerts && dstB->vertsBuf) {
      rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->vertsBuf, dstB->verts_bytes, dstB->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, dstB->verts_bytes);
      dstB->vertsBuf = nil;
      dstB->verts_lease = (XnRtHeapLease){0};
      dstB->verts_bytes = 0ull;
    }

    dstB->directMap = srcB->directMap; dstB->health = srcB->health;   // RT_HEALTH: the same tree, copied
    dstB->directShape = mode == EXEC_RT_COPY_CLONE && srcAllowUpd ? srcB->directShape : nil;
    dstB->directFlags = srcB->directFlags; dstB->offNan = srcB->offNan; dstB->offSlim = srcB->offSlim; dstB->offRestless = NO; dstB->offNever = srcB->offNever; dstB->offWatch = 0u; dstB->offTurn = 0u; dstB->offSeq = rt->tlasSeq; dstB->offTicket = curTkt; dstB->offVerts = dstB->vertsBuf.gpuAddress; dstB->offSeen = NO; dstB->made_by = mode == EXEC_RT_COPY_CLONE ? 'C' : 'K'; dstB->made_seq = rt->tlasSeq;
    dstB->total_tris = ttris;
    dstB->opq_tris = srcOpq;
    dstB->nonopq_tris = srcNonOpq;
    dstB->allow_update = srcAllowUpd;
    dstB->is_static = srcStatic;
    dstB->is_bad = NO;
    uint64_t finalDstFootprint = dstB->as_lease.slab_id ? dstB->as_lease.size : dstB->as_alloc_bytes;
    dstB->compacted = dstIsCompacted && (!dstReusedInPlace || finalDstFootprint <= estWantAlloc);
    dstB->compact_pending = NO;
    dstB->compact_slot_p1 = 0u;
    dstB->last_gen = ++rt->gen; dstB->born = execRtFreedBorn(&rt->freed);
    dstB->guest_span = c->mode == EXEC_RT_COPY_COMPACT ? knownC : srcB->guest_span;
    dstB->built_tlas_seq = rt->tlasSeq;
    if (retiredOldAs) {
      if (markTlasTopoForBlasLocked(rt, ops, dstOldBirth, dstOldLu, YES, NULL, RSL_W_COPIED_OVER, dstVa) > 0u) rt->statTopoRealloc++;
    } else if (!dstWasNew && !dstWasBad && !dstHadPriorAs && newAsAlloc) {
      if (markTlasTopoForBlasLocked(rt, ops, dstOldBirth, dstOldLu, NO, NULL, RSL_W_NONE, 0ull) > 0u) rt->statTopoRealloc++;
    } else if (dstWasNew || dstWasBad) {
      if (markTlasTopoForNewBlasLocked(rt, ops) > 0u) {
        if (dstWasNew) rt->statTopoNew++;
        else rt->statTopoRealloc++;
      }
    }

    GpuRtBlasEntry blasEnt;
    uint32_t dstGeomCount = (srcOpq > 0u && srcNonOpq > 0u) ? srcOpq : 1u;
    uint32_t dstSlot = blasHashUpsert(rt, ops, dstVa, dAs.gpuResourceID._impl,
                                      dPrimBuf.gpuAddress, dVertsBuf ? dVertsBuf.gpuAddress : 0ull, dstGeomCount, ttris,
                                      3u | (srcOpq ? 8u : 0u) | (srcB->directMap ? 16u : 0u), YES, &blasEnt);
    dstB->hash_slot = dstSlot;
    uint32_t cSlot = scheduleCompactQueryLocked(rt, ops, dstB, dstVa, dstSlot, curTkt, ended);
    if (cSlot != UINT32_MAX) anyCompactQuery = YES;
    rt->statCopies++;

    [pool addObject:sAs];
    [pool addObject:dAs];
    [pool addObject:sPrimBuf];
    [pool addObject:dPrimBuf];
    if (sVertsBuf) [pool addObject:sVertsBuf];
    if (dVertsBuf) [pool addObject:dVertsBuf];
    prep[n++] = (RtCopyPrep){
      .mode = mode,
      .srcSlot = srcSlot,
      .dstSlot = dstSlot,
      .ttris = ttris,
      .compactSlot = cSlot,
      .blasEnt = blasEnt,
      .sAs = sAs,
      .dAs = dAs,
      .sPrimBuf = sPrimBuf,
      .dPrimBuf = dPrimBuf,
      .sVertsBuf = sVertsBuf,
      .dVertsBuf = dVertsBuf,
    };
  }
  pthread_mutex_unlock(&rt->mu);

  if (!n) {
    [pool removeAllObjects];
    return 0u;
  }

  for (uint32_t k = 0; k < n; ++k) {
    ops->write_buf(ops->ctx, rt->blasHashBuf,
                   (uint64_t)prep[k].dstSlot * sizeof(GpuRtBlasEntry),
                   &prep[k].blasEnt, sizeof prep[k].blasEnt);
  }
  ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit | MTLStageDispatch,
               MTLStageAccelerationStructure | MTLStageBlit, NO);
  for (uint32_t k = 0; k < n; ++k) {
    ops->copy_buf(ops->ctx, prep[k].sPrimBuf, 0ull, prep[k].dPrimBuf, 0ull, (uint64_t)prep[k].ttris * 4ull);
    if (prep[k].sVertsBuf && prep[k].dVertsBuf) {
      ops->copy_buf(ops->ctx, prep[k].sVertsBuf, 0ull, prep[k].dVertsBuf, 0ull, MIN((uint64_t)prep[k].ttris * 36ull + rtOffMarks(prep[k].ttris), MIN(prep[k].sVertsBuf.length, prep[k].dVertsBuf.length)));   // with the marks of RT_OFF, where there are any
    }
    if (prep[k].dstSlot != prep[k].srcSlot) {
      uint64_t srcEntOff = (uint64_t)prep[k].srcSlot * sizeof(GpuRtBlasEntry);
      uint64_t dstEntOff = (uint64_t)prep[k].dstSlot * sizeof(GpuRtBlasEntry);
      ops->copy_buf(ops->ctx, rt->blasHashBuf, srcEntOff + offsetof(GpuRtBlasEntry, indexed_tris),
                    rt->blasHashBuf, dstEntOff + offsetof(GpuRtBlasEntry, indexed_tris), sizeof(uint32_t));
      ops->copy_buf(ops->ctx, rt->slotAuxBuf, (uint64_t)prep[k].srcSlot * sizeof(RtBlasSlotAux),
                    rt->slotAuxBuf, (uint64_t)prep[k].dstSlot * sizeof(RtBlasSlotAux), offsetof(RtBlasSlotAux, last_use));
    }
  }
  id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
  for (uint32_t k = 0; k < n; ++k) {
    if (prep[k].mode == EXEC_RT_COPY_COMPACT)
      [enc copyAndCompactAccelerationStructure:prep[k].sAs toAccelerationStructure:prep[k].dAs];
    else
      [enc copyAccelerationStructure:prep[k].sAs toAccelerationStructure:prep[k].dAs];
  }
  if (anyCompactQuery && rt->compactSizeBuf) {
    ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure, NO);
    id<MTL4ComputeCommandEncoder> cenc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
    uint64_t cBase = rt->compactSizeBuf.gpuAddress;
    for (uint32_t k = 0; k < n; ++k) {
      if (prep[k].compactSlot == UINT32_MAX) continue;
      [cenc writeCompactedAccelerationStructureSize:prep[k].dAs
                                           toBuffer:MTL4BufferRangeMake(cBase + (uint64_t)prep[k].compactSlot * 8ull, 8ull)];
    }
  }
  ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit,
               MTLStageAccelerationStructure | MTLStageDispatch, NO);
  [pool removeAllObjects];
  return n;
}

void execRtCopyAS(ExecRt *rt, const ExecRtOps *ops, const ExecCopyAS *c) {
  if (!rt || !rt->enabled || !ops || !c) return;
  uint64_t srcVa = c->src_va & kRtVaMask;
  if (c->mode == EXEC_RT_WRITE_COMPACT_SIZE) {
    execRtCompactSizes(rt, ops, c, 1);
    return;
  }
  uint64_t dstVa = c->dst_va & kRtVaMask;
  if (!dstVa) return;

  if (c->mode == EXEC_RT_COPY_DESERIALIZE) {
    invalidateBlasVa(rt, ops, dstVa, kRtDropDeserialize);
    invalidateTlasVa(rt, ops, dstVa, RSL_W_UNPACKED);
    return;
  }
  if (c->mode != EXEC_RT_COPY_CLONE && c->mode != EXEC_RT_COPY_COMPACT) return;
  if (!srcVa || srcVa == dstVa) return;

  pthread_mutex_lock(&rt->mu);
  uint64_t curTkt = (ops && ops->cur_ticket) ? ops->cur_ticket(ops->ctx) : 0ull;
  uint64_t ended = endedTicketLocked(rt, ops);
  ExecRtBlasRec *srcB = rt->blasMap[@(srcVa)];
  if (srcB && !srcB->is_bad) {
    const BOOL outOfLineVerts =
        execRtBlasVertsMode(rt->includeVertices ? 1 : 0, 0) == EXEC_RT_VERTS_OUT_OF_LINE;
    uint32_t ttris = srcB->total_tris;
    uint32_t srcOpq = srcB->opq_tris;
    uint32_t srcNonOpq = srcB->nonopq_tris;
    BOOL srcStatic = srcB->is_static;
    BOOL srcAllowUpd = srcB->allow_update;
    BOOL srcDirectMap = srcB->directMap;
    NSData *srcDirectShape = srcB->directShape;
    uint32_t srcDirectFlags = srcB->directFlags;
    const BOOL srcOffNan = srcB->offNan, srcOffSlim = srcB->offSlim, srcOffNever = srcB->offNever;
    ExecRtHealth *const srcHealth = srcB->health;   // RT_HEALTH
    uint64_t srcAsSize = srcB->as_size;
    uint64_t srcAsAllocBytes = srcB->as_alloc_bytes;
    BOOL srcCompacted = srcB->compacted;
    uint32_t srcSlot = srcB->hash_slot;
    id<MTLAccelerationStructure> sAs = srcB->as;
    id<MTLBuffer> sPrimBuf = srcB->primPtrs;
    id<MTLBuffer> sVertsBuf = outOfLineVerts ? srcB->vertsBuf : nil;
    uint64_t knownC = (c->mode == EXEC_RT_COPY_COMPACT && !srcCompacted)
                          ? lookupCompletedCompactSizeLocked(rt, srcVa, srcB, ended)
                          : 0ull;

    if (ttris == 0u || !sAs) {
      pthread_mutex_unlock(&rt->mu);
      registerEmptyBlas(rt, ops, dstVa, 0ull, srcStatic);
      return;
    }

    const uint32_t mode = rtCopyMode(c->mode, knownC, srcAllowUpd, srcDirectShape != nil);
    if (!rt->only && !srcDirectMap && c->mode == EXEC_RT_COPY_COMPACT) {
      pthread_mutex_unlock(&rt->mu);
      RtBuildJob job = {
        .dst_va = dstVa,
        .src_va = 0ull,
        .hdr_sig = 0ull,
        .max_tris = ttris,
        .opq_tris = srcOpq,
        .nonopq_tris = srcNonOpq,
        .hint_root = 0u,
        .build_flags = srcAllowUpd ? EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
        .is_static = srcStatic,
        .is_empty = NO
      };
      buildBlasBatch(rt, ops, &job, 1u);
      return;
    }

    // A clone preserves leaf offsets. Direct maps survive compaction as well.
    uint64_t wantAsSize = (knownC > 0ull) ? knownC : srcAsSize;
    BOOL dstIsCompacted = (knownC > 0ull || srcCompacted ||
                           (!rt->heapPoolEnabled && srcAsAllocBytes <= 16384ull) ||
                           wantAsSize < EXEC_RT_HEAP_SMALL_CUTOFF);
    uint64_t estWantAlloc = rtEstAllocExtraLocked(rt, wantAsSize);
    uint64_t needPrimBytes = (uint64_t)ttris * 4ull;
    uint64_t needVertsBytes = outOfLineVerts ? (uint64_t)ttris * 36ull + (srcOffNan ? rtOffMarks(ttris) : 0ull) : 0ull;
    uint64_t estExtraBytes = estWantAlloc + rtEstAllocExtraLocked(rt, needPrimBytes) +
                             rtEstAllocExtraLocked(rt, needVertsBytes);
    srcB->copying = YES;
    evictBlasIfNeededLocked(rt, ops, estExtraBytes);
    srcB->copying = NO;
    [rt->badBlasSet removeObject:@(dstVa)];
    [rt->badRetryCount removeObjectForKey:@(dstVa)];
    ExecRtBlasRec *dstB = rt->blasMap[@(dstVa)];
    BOOL dstWasNew = (dstB == nil);
    BOOL dstWasBad = (dstB != nil && dstB->is_bad);
    BOOL dstHadPriorAs = (dstB != nil && dstB->as != nil);
    uint32_t dstOldBirth = dstB ? dstB->as_birth_seq : 0u;
    uint32_t dstOldLu = dstB ? lastUseLocked(rt, dstB) : 0u;
    if (!dstB) { dstB = [ExecRtBlasRec new]; dstB->guest_va = dstVa; rt->blasMap[@(dstVa)] = dstB; }
    BOOL retiredOldAs = NO;
    uint64_t dstCurFootprint = dstB->as
        ? (dstB->as_lease.slab_id ? dstB->as_lease.size : dstB->as_alloc_bytes)
        : 0ull;
    BOOL dstOversized = (dstIsCompacted && !srcAllowUpd && dstB->as != nil &&
                         dstCurFootprint > estWantAlloc * 2ull &&
                         dstCurFootprint - estWantAlloc >= 65536ull);
    BOOL dstStagingEvict = (dstB->as != nil && dstB->as_lease.kind == EXEC_RT_HEAP_STAGING &&
                            (dstIsCompacted || srcAllowUpd));
    BOOL dstReusedInPlace = (dstB->as != nil && dstB->as_size >= wantAsSize && !dstOversized && !dstStagingEvict);
    if (!dstReusedInPlace) {
      if (dstB->as) {
        retiredOldAs = YES;
        rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->as, dstB->as_alloc_bytes, dstB->as_lease);
        subBytesSafe(&rt->totalBlasBytes, dstB->as_alloc_bytes);
        dstB->as = nil;
        dstB->as_lease = (XnRtHeapLease){0};
        dstB->as_size = 0ull;
        dstB->as_alloc_bytes = 0ull;
      }
      BOOL willCompact = canScheduleCompactQueryLocked(rt, wantAsSize, srcAllowUpd, dstIsCompacted, curTkt, ended);
      XnRtHeapLease asLease = {0};
      uint64_t asStandaloneBytes = 0ull;
      dstB->as = rtAllocBlasAsLocked(rt, ops, wantAsSize, srcAllowUpd, willCompact, dstIsCompacted,
                                     &asLease, &asStandaloneBytes);
      if (dstB->as) {
        dstB->as_lease = asLease;
        dstB->as_size = wantAsSize;
        dstB->as_alloc_bytes = asStandaloneBytes;
        rt->totalBlasBytes += asStandaloneBytes;
        if (knownC > 0ull && knownC < srcAsSize) rt->statCopyCompactDirect++;
      }
    }
    const BOOL keepsMap = dstB->primPtrs && dstB->primPtrs.length >= needPrimBytes;
    const BOOL keepsCorners = outOfLineVerts && dstB->vertsBuf && dstB->vertsBuf.length >= needVertsBytes;
    if (!keepsMap) {
      if (dstB->primPtrs) {
        rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->primPtrs, dstB->prim_bytes, dstB->prim_lease);
        subBytesSafe(&rt->totalBlasBytes, dstB->prim_bytes);
        dstB->primPtrs = nil;
        dstB->prim_lease = (XnRtHeapLease){0};
        dstB->prim_bytes = 0ull;
      }
      uint64_t allocBytes = (srcStatic || !srcAllowUpd) ? ((needPrimBytes + 255ull) & ~255ull)
                                                        : growBytes(needPrimBytes, 0ull, 4096ull);
      XnRtHeapLease primLease = {0};
      uint64_t primStandaloneBytes = 0ull;
      dstB->primPtrs = rtAllocBlasBufLocked(rt, ops, allocBytes, &primLease, &primStandaloneBytes);
      if (dstB->primPtrs) {
        dstB->prim_lease = primLease;
        dstB->prim_bytes = primStandaloneBytes;
        rt->totalBlasBytes += primStandaloneBytes;
      }
    }
    if (outOfLineVerts) {
      if (!keepsCorners) {
        if (dstB->vertsBuf) {
          rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->vertsBuf, dstB->verts_bytes, dstB->verts_lease);
          subBytesSafe(&rt->totalBlasBytes, dstB->verts_bytes);
          dstB->vertsBuf = nil;
          dstB->verts_lease = (XnRtHeapLease){0};
          dstB->verts_bytes = 0ull;
        }
        uint64_t allocBytes = (srcStatic || !srcAllowUpd) ? ((needVertsBytes + 255ull) & ~255ull)
                                                          : growBytes(needVertsBytes, 0ull, 4096ull);
        XnRtHeapLease vertsLease = {0};
        uint64_t vertsStandaloneBytes = 0ull;
        dstB->vertsBuf = rtAllocBlasBufLocked(rt, ops, allocBytes, &vertsLease, &vertsStandaloneBytes);
        if (dstB->vertsBuf) {
          dstB->verts_lease = vertsLease;
          dstB->verts_bytes = vertsStandaloneBytes;
          rt->totalBlasBytes += vertsStandaloneBytes;
        }
      }
    } else if (dstB->vertsBuf) {
      rtRetirePartLocked(rt, ops, dstOldBirth, dstOldLu, dstB->guest_va, dstB->vertsBuf, dstB->verts_bytes, dstB->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, dstB->verts_bytes);
      dstB->vertsBuf = nil;
      dstB->verts_lease = (XnRtHeapLease){0};
      dstB->verts_bytes = 0ull;
    }
    id<MTLAccelerationStructure> dAs = dstB->as;
    id<MTLBuffer> dPrimBuf = dstB->primPtrs;
    id<MTLBuffer> dVertsBuf = outOfLineVerts ? dstB->vertsBuf : nil;
    if (!dAs || !dPrimBuf || !sPrimBuf || (outOfLineVerts && (!dVertsBuf || !sVertsBuf))) {
      if (retiredOldAs) markTlasTopoForBlasLocked(rt, ops, dstOldBirth, dstOldLu, YES, NULL, RSL_W_OBJ_MEMORY, dstVa);
      pthread_mutex_unlock(&rt->mu);
      invalidateBlasVa(rt, ops, dstVa, kRtDropAlloc);
      return;
    }
    execRtPartsBorn(rt->tlasSeq, dstReusedInPlace || keepsMap || keepsCorners, &dstB->as_birth_seq, &dstB->lu_floor);
    dstB->directMap = srcDirectMap; dstB->health = srcHealth;   // RT_HEALTH: the same tree, copied
    // A clone also copies the direct index map. Retain its immutable
    // shape so the next update can run the usual ordered-bin checks.
    g_rt_whole_did += mode != c->mode;
    dstB->directShape = mode == EXEC_RT_COPY_CLONE && srcAllowUpd ? srcDirectShape : nil;
    dstB->directFlags = srcDirectFlags; dstB->offNan = srcOffNan; dstB->offSlim = srcOffSlim; dstB->offRestless = NO; dstB->offNever = srcOffNever; dstB->offWatch = 0u; dstB->offTurn = 0u; dstB->offSeq = rt->tlasSeq; dstB->offTicket = curTkt; dstB->offVerts = dstB->vertsBuf.gpuAddress; dstB->offSeen = NO; dstB->made_by = mode == EXEC_RT_COPY_CLONE ? 'C' : 'K'; dstB->made_seq = rt->tlasSeq;
    dstB->total_tris = ttris;
    dstB->opq_tris = srcOpq;
    dstB->nonopq_tris = srcNonOpq;
    dstB->allow_update = srcAllowUpd;
    dstB->is_static = srcStatic;
    dstB->is_bad = NO;
    uint64_t finalDstFootprint = dstB->as_lease.slab_id ? dstB->as_lease.size : dstB->as_alloc_bytes;
    dstB->compacted = dstIsCompacted && (!dstReusedInPlace || finalDstFootprint <= estWantAlloc);
    dstB->compact_pending = NO;
    dstB->compact_slot_p1 = 0u;
    dstB->last_gen = ++rt->gen; dstB->born = execRtFreedBorn(&rt->freed);
    dstB->guest_span = c->mode == EXEC_RT_COPY_COMPACT ? knownC : srcB->guest_span;
    dstB->built_tlas_seq = rt->tlasSeq; // keep built_tlas_seq monotonic with clone
    if (retiredOldAs) {
      if (markTlasTopoForBlasLocked(rt, ops, dstOldBirth, dstOldLu, YES, NULL, RSL_W_COPIED_OVER, dstVa) > 0u) rt->statTopoRealloc++;
    } else if (!dstWasNew && !dstWasBad && !dstHadPriorAs && !dstReusedInPlace) {
      if (markTlasTopoForBlasLocked(rt, ops, dstOldBirth, dstOldLu, NO, NULL, RSL_W_NONE, 0ull) > 0u) rt->statTopoRealloc++;
    } else if (dstWasNew || dstWasBad) {
      if (markTlasTopoForNewBlasLocked(rt, ops) > 0u) {
        if (dstWasNew) rt->statTopoNew++;
        else rt->statTopoRealloc++;
      }
    }
    GpuRtBlasEntry blasEnt;
    uint32_t dstGeomCount = (srcOpq > 0u && srcNonOpq > 0u) ? srcOpq : 1u;
    uint32_t dstSlot = blasHashUpsert(rt, ops, dstVa, dAs.gpuResourceID._impl,
                                      dPrimBuf.gpuAddress, dVertsBuf ? dVertsBuf.gpuAddress : 0ull, dstGeomCount, ttris,
                                      3u | (srcOpq ? 8u : 0u) | (srcDirectMap ? 16u : 0u), YES, &blasEnt);
    dstB->hash_slot = dstSlot;
    uint32_t cSlot = scheduleCompactQueryLocked(rt, ops, dstB, dstVa, dstSlot, curTkt, ended);
    rt->statCopies++;
    pthread_mutex_unlock(&rt->mu);

    uint64_t srcEntOff = (uint64_t)srcSlot * sizeof(GpuRtBlasEntry);
    uint64_t dstEntOff = (uint64_t)dstSlot * sizeof(GpuRtBlasEntry);
    ops->write_buf(ops->ctx, rt->blasHashBuf, dstEntOff, &blasEnt, sizeof blasEnt);
    ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit | MTLStageDispatch,
                 MTLStageAccelerationStructure | MTLStageBlit, NO);
    ops->copy_buf(ops->ctx, sPrimBuf, 0ull, dPrimBuf, 0ull, (uint64_t)ttris * 4ull);
    if (sVertsBuf && dVertsBuf) {
      ops->copy_buf(ops->ctx, sVertsBuf, 0ull, dVertsBuf, 0ull, MIN((uint64_t)ttris * 36ull + rtOffMarks(ttris), MIN(sVertsBuf.length, dVertsBuf.length)));
    }
    if (dstSlot != srcSlot) {
      ops->copy_buf(ops->ctx, rt->blasHashBuf, srcEntOff + offsetof(GpuRtBlasEntry, indexed_tris),
                    rt->blasHashBuf, dstEntOff + offsetof(GpuRtBlasEntry, indexed_tris), sizeof(uint32_t));
      // Copy ONLY hdr_sig + err_code (12B), NEVER overwrite dstSlot's last_use with srcSlot's older last_use!
      ops->copy_buf(ops->ctx, rt->slotAuxBuf, (uint64_t)srcSlot * sizeof(RtBlasSlotAux),
                    rt->slotAuxBuf, (uint64_t)dstSlot * sizeof(RtBlasSlotAux), offsetof(RtBlasSlotAux, last_use));
    }
    id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
    if (mode == EXEC_RT_COPY_COMPACT)
      [enc copyAndCompactAccelerationStructure:sAs toAccelerationStructure:dAs];
    else
      [enc copyAccelerationStructure:sAs toAccelerationStructure:dAs];
    if (cSlot != UINT32_MAX && rt->compactSizeBuf) {
      ops->barrier(ops->ctx, MTLStageAccelerationStructure, MTLStageAccelerationStructure, NO);
      id<MTL4ComputeCommandEncoder> cenc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
      [cenc writeCompactedAccelerationStructureSize:dAs
                                           toBuffer:MTL4BufferRangeMake(rt->compactSizeBuf.gpuAddress + (uint64_t)cSlot * 8ull, 8ull)];
    }
    ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit,
                 MTLStageAccelerationStructure | MTLStageDispatch, NO);
    return;
  }

  ExecRtTlasRec *srcT = rt->tlasMap[@(srcVa)];
  if (srcT && srcT->as) {
    ExecRtTlasRec *dstT = rt->tlasMap[@(dstVa)];
    if (!dstT) {
      dstT = [ExecRtTlasRec new]; dstT->guest_va = dstVa; dstT->slot = XN_RT_MAX_TLAS;
      dstT->topo_gen = 1ull;
      rt->tlasMap[@(dstVa)] = dstT;
    }
    if (dstT->slot >= XN_RT_MAX_TLAS || rt->tlasSlotVa[dstT->slot] != dstVa) {
      dstT->slot = allocTlasSlotLocked(rt, dstVa);
    }
    if (!dstT->as || dstT->as_size < srcT->as_size) {
      if (dstT->as) {
        rtRetireAllocLocked(rt, ops, dstT->as, dstT->as_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, dstT->as_alloc_bytes);
        dstT->as = nil;
        dstT->as_size = 0ull;
        dstT->as_alloc_bytes = 0ull;
      }
      dstT->as = [rt->device newAccelerationStructureWithSize:srcT->as_size];
      if (dstT->as) {
        uint64_t asAllocBytes = rtAllocBytes(dstT->as, srcT->as_size);
        dstT->as_size = srcT->as_size;
        dstT->as_alloc_bytes = asAllocBytes;
        rt->totalTlasBytes += asAllocBytes;
        ops->add_resident(ops->ctx, dstT->as);
      }
    }
    // A TLAS copy needs its own snapshot of the instance map. The source
    // can be rebuilt before the next dispatch. Preserve the GPU's partial
    // or invalid flags, never republish an invalidated source as valid.
    uint64_t metaBytes = (uint64_t)srcT->inst_count * sizeof(GpuRtInstMeta) * (rt->only ? 2ull : 1ull);
    if (!dstT->instMeta || dstT->instMeta.length < metaBytes) {
      if (dstT->instMeta) {
        rtRetireAllocLocked(rt, ops, dstT->instMeta, dstT->meta_alloc_bytes);
        subBytesSafe(&rt->totalTlasBytes, dstT->meta_alloc_bytes);
        dstT->instMeta = nil;
        dstT->meta_alloc_bytes = 0ull;
      }
      uint64_t allocMeta = MAX(metaBytes, 256ull);
      dstT->instMeta = [rt->device newBufferWithLength:allocMeta
                        options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
      if (dstT->instMeta) {
        uint64_t metaAllocBytes = rtAllocBytes(dstT->instMeta, allocMeta);
        dstT->meta_alloc_bytes = metaAllocBytes;
        rt->totalTlasBytes += metaAllocBytes;
        ops->add_resident(ops->ctx, dstT->instMeta);
      }
    }
    id<MTLAccelerationStructure> sAs = srcT->as, dAs = dstT->as;
    id<MTLBuffer> srcMeta = srcT->instMeta, dstMeta = dstT->instMeta;
    uint32_t srcSlot = srcT->slot;
    if (!dstMeta || !srcMeta || srcSlot >= XN_RT_MAX_TLAS || rt->tlasSlotVa[srcSlot] != srcVa) dAs = nil;
    dstT->inst_count = srcT->inst_count;
    dstT->spots_seq = 0u;   // another scene now: its next build is a full one
    dstT->cap_count = srcT->cap_count;
    dstT->buildFlags = UINT32_MAX;
    dstT->nativeRefits = 0;
    dstT->allow_update = srcT->allow_update;
    dstT->generation = ++rt->gen;
    dstT->topo_gen = srcT->topo_gen;
    dstT->built_topo_gen = dAs ? srcT->built_topo_gen : 0ull;
    dstT->last_build_seq = dAs ? srcT->last_build_seq : 0u;
    dstT->last_tlas_seq = dAs ? srcT->last_tlas_seq : 0u;
    dstT->last_tlas_ticket = dAs ? srcT->last_tlas_ticket : 0ull;
    dstT->had_missing = dAs ? srcT->had_missing : NO;
    uint32_t slot = dstT->slot;
    rt->tlasLastBuildSeq[slot] = dstT->last_build_seq;
    rt->slotsOff = (rt->slotsOff & ~(1ull << slot)) | (dAs && !(rt->slotsOff >> srcSlot & 1u) ? 0ull : 1ull << slot);   // its flags are copied too
    if (rt->scenes) {
      rslAsk(rt->scenes, dstVa, xnProf3dFrame());
      if (dAs) rslCopied(rt->scenes, dstVa, srcVa, ops->cur_queue ? ops->cur_queue(ops->ctx) : 0u, curTkt);
      else rslLost(rt->scenes, dstVa, RSL_IS_OFF, RSL_W_COPY_PART, xnProf3dFrame(), NULL);
      if (dAs) { dstT->list = nil; dstT->list_va = srcT->list_va; dstT->list_ptrs = srcT->list_ptrs; dstT->list_marked = srcT->list_marked; memcpy(dstT->list_marks, srcT->list_marks, sizeof dstT->list_marks); }
    }
    if (dAs && srcSlot < XN_RT_MAX_TLAS && slot < XN_RT_MAX_TLAS) {
      for (ExecRtDeferredAs *def in rt->deferredRetire) {
        if (def->tlas_mask & (1ull << srcSlot)) def->tlas_mask |= (1ull << slot);
      }
    }
    const uint32_t highWater = tableCountLocked(rt, slot);
    atomic_store_explicit(&rt->activeTlasCount, highWater, memory_order_release);
    GpuRtTlasEntry tlasEnt = {
      .guest_va = dstVa,
      .mtl_res_id = dAs ? dAs.gpuResourceID._impl : 0ull,
      .inst_meta_gpu = dAs ? dstMeta.gpuAddress : 0ull,
      .inst_count = dstT->inst_count,
      .flags = 0u,
      .generation = dstT->generation,
      .rows_gpu = dAs && rt->only ? dstMeta.gpuAddress + (uint64_t)dstT->inst_count * sizeof(GpuRtInstMeta) : 0ull
    };
    if (dAs) rt->statCopies++;
    pthread_mutex_unlock(&rt->mu);
    uint64_t slotOff = offsetof(GpuRtTable, tlas) + (uint64_t)slot * sizeof(GpuRtTlasEntry);
    tableEntry(rt, ops, slot, &tlasEnt);
    if (g_xn_rt_count_late) ops->write_buf(ops->ctx, rt->tableBuf, offsetof(GpuRtTable, count), &highWater, sizeof highWater);
    if (dAs) {
      ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit | MTLStageDispatch,
                   MTLStageAccelerationStructure | MTLStageBlit, NO);
      if (metaBytes) ops->copy_buf(ops->ctx, srcMeta, 0, dstMeta, 0, metaBytes);
      uint64_t flags = offsetof(GpuRtTable, tlas) + srcSlot * sizeof(GpuRtTlasEntry) + offsetof(GpuRtTlasEntry, flags);
      ops->copy_buf(ops->ctx, rt->tableBuf, flags, rt->tableBuf, slotOff + offsetof(GpuRtTlasEntry, flags), 4);
      id<MTL4ComputeCommandEncoder> enc = ops->need_stage(ops->ctx, MTLStageAccelerationStructure);
      if (c->mode == EXEC_RT_COPY_COMPACT)
        [enc copyAndCompactAccelerationStructure:sAs toAccelerationStructure:dAs];
      else
        [enc copyAccelerationStructure:sAs toAccelerationStructure:dAs];
      ops->barrier(ops->ctx, MTLStageAccelerationStructure | MTLStageBlit, MTLStageDispatch, NO);
    }
    return;
  }
  pthread_mutex_unlock(&rt->mu);
  invalidateBlasVa(rt, ops, dstVa, kRtDropCopySrc);
  invalidateTlasVa(rt, ops, dstVa, RSL_W_NO_SOURCE);
}

// Any thread: the title freed the structure at va (bytes 0) or took back [va, va + bytes) of its streaming pool.
void execRtFreed(ExecRt *rt, uint64_t va, uint64_t bytes) {
  if (rt && rt->only) execRtFreedNote(&rt->freed, va & (bytes ? ~0ull : kRtVaMask), bytes);
}

void execRtInvalidateRange(ExecRt *rt, const ExecRtOps *ops, uint64_t va, uint64_t bytes) {
  if (!rt || !rt->enabled || !bytes) return;
  uint64_t start = va & kRtVaMask;
  uint64_t end = (va + bytes + 0xffull) & kRtVaMask;
  if (end <= start) return;

  pthread_mutex_lock(&rt->mu);
  rt->invalGen++; // discard any in-flight missBuf snapshots recorded before this invalidation
  staticQRemoveRangeLocked(rt, start, end);

  NSMutableArray<NSNumber *> *dropBad = nil;
  for (NSNumber *k in rt->badBlasSet) {
    uint64_t bva = k.unsignedLongLongValue;
    if (bva >= start && bva < end) {
      if (!dropBad) dropBad = [NSMutableArray new];
      [dropBad addObject:k];
    }
  }
  for (NSNumber *k in dropBad) {
    [rt->badBlasSet removeObject:k];
    [rt->badRetryCount removeObjectForKey:k];
  }

  NSMutableArray<NSNumber *> *dropRetry = nil;
  for (NSNumber *k in rt->badRetryCount) {
    uint64_t bva = k.unsignedLongLongValue;
    if (bva >= start && bva < end) {
      if (!dropRetry) dropRetry = [NSMutableArray new];
      [dropRetry addObject:k];
    }
  }
  for (NSNumber *k in dropRetry) [rt->badRetryCount removeObjectForKey:k];

  NSMutableArray<NSNumber *> *dropB = nil;
  for (NSNumber *k in rt->blasMap) {
    uint64_t bva = k.unsignedLongLongValue;
    if (bva >= start && bva < end) {
      if (!dropB) dropB = [NSMutableArray new];
      [dropB addObject:k];
    }
  }
  uint32_t invalTopoBumped = 0u;
  uint64_t invalSlotMask = 0ull;
  if (dropB) (void)endedTicketLocked(rt, ops);
  for (NSNumber *k in dropB) {
    ExecRtBlasRec *rec = rt->blasMap[k];
    uint32_t oldBirth = rec->as_birth_seq;
    uint32_t oldLu = lastUseLocked(rt, rec);
    BOOL wasBad = rec->is_bad;
    GpuRtBlasEntry tomb = {0};
    if (blasHashTombstoneSlot(rt, ops, rec->hash_slot, rec->guest_va, &tomb)) {
      uint64_t off = (uint64_t)rec->hash_slot * sizeof(GpuRtBlasEntry);
      if (ops && ops->write_buf) ops->write_buf(ops->ctx, rt->blasHashBuf, off, &tomb, sizeof tomb);
      else ((GpuRtBlasEntry *)rt->blasHashBuf.contents)[rec->hash_slot] = tomb;
    }
    if (rec->as) {
      uint64_t affMask = 0ull;
      invalTopoBumped += markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, NO, &affMask, RSL_W_OBJ_FREED, k.unsignedLongLongValue);
      if (!rt->sceneHold) invalSlotMask |= affMask;
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->as, rec->as_alloc_bytes, rec->as_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->as_alloc_bytes);
      rec->as_lease = (XnRtHeapLease){0};
    } else if (!wasBad) {
      invalTopoBumped += markTlasTopoForBlasLocked(rt, ops, oldBirth, oldLu, NO, NULL, RSL_W_NONE, 0ull);
    }
    if (rec->primPtrs) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->primPtrs, rec->prim_bytes, rec->prim_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->prim_bytes);
      rec->prim_lease = (XnRtHeapLease){0};
    }
    if (rec->vertsBuf) {
      rtRetirePartLocked(rt, ops, oldBirth, oldLu, rec->guest_va, rec->vertsBuf, rec->verts_bytes, rec->verts_lease);
      subBytesSafe(&rt->totalBlasBytes, rec->verts_bytes);
      rec->verts_lease = (XnRtHeapLease){0};
    }
    rec->compact_pending = NO;
    rec->compact_slot_p1 = 0u;
    diagNoteDropLocked(rt, k.unsignedLongLongValue, kRtDropFreed);
    [rt->blasMap removeObjectForKey:k];
  }
  if (invalTopoBumped > 0u) {
    rt->statTopoInval++;
  }
  if (invalSlotMask != 0ull) invalidateTlasSlotsMaskLocked(rt, ops, invalSlotMask, RSL_W_OBJ_FREED);

  NSMutableArray<NSNumber *> *dropT = nil;
  for (NSNumber *k in rt->tlasMap) {
    uint64_t tva = k.unsignedLongLongValue;
    if (tva >= start && tva < end) {
      if (!dropT) dropT = [NSMutableArray new];
      [dropT addObject:k];
    }
  }
  GpuRtTlasEntry zeroT = {0};
  for (NSNumber *k in dropT) {
    ExecRtTlasRec *rec = rt->tlasMap[k];
    if (rec->slot < XN_RT_MAX_TLAS && rt->tlasSlotVa[rec->slot] == rec->guest_va) {
      rt->tlasSlotVa[rec->slot] = 0ull;
      uint64_t slotOff = offsetof(GpuRtTable, tlas) + (uint64_t)rec->slot * sizeof(GpuRtTlasEntry);
      if (ops && ops->write_buf) tableEntry(rt, ops, rec->slot, &zeroT);
      else memset((uint8_t *)rt->tableBuf.contents + slotOff, 0, sizeof zeroT);
    }
    rec->slot = XN_RT_MAX_TLAS;
    sceneLostLocked(rt, XN_RT_MAX_TLAS, rec->guest_va, RSL_IS_OUT, RSL_W_SCENE_FREED);
    if (rec->as) {
      rtRetireAllocLocked(rt, ops, rec->as, rec->as_alloc_bytes);
      subBytesSafe(&rt->totalTlasBytes, rec->as_alloc_bytes);
    }
    if (rec->instMeta) {
      rtRetireAllocLocked(rt, ops, rec->instMeta, rec->meta_alloc_bytes);
      subBytesSafe(&rt->totalTlasBytes, rec->meta_alloc_bytes);
    }
    [rt->tlasMap removeObjectForKey:k];
  }
  pthread_mutex_unlock(&rt->mu);
}
