// Metal allocation ledger and owner of the residency sets.
// Pure C11 with zero Metal dependency so both production Metal 4 (`mem.m`/`exec_metal.m`/`exec_rt.m`)
// and CPU-only tests (`test_xn_ledger`, `tests/storm/`) share one exact accounting & commit-rule engine.
//
// Lock discipline: `XnLedger.mu` is a strict LEAF mutex. Backends MUST NOT acquire `mem->lock`,
// `exec->lock`, or `ExecMetal.lock` inside any backend callback. Residency requests never run under it (see
// XnLedgerResidencyOps); a request callback may run on several threads at once and must not call back into a commit.
#ifndef XNATIVE_XN_LEDGER_H
#define XNATIVE_XN_LEDGER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnLedger XnLedger;

typedef enum {
  XN_LEDGER_GUEST_EXTENT = 0, // Guest 64 MiB physical heaps, sparse windows, dead/nowhere/steer
  XN_LEDGER_TEX_STORAGE  = 1, // Texture twins, swizzle views, dummy textures
  XN_LEDGER_UPLOAD_RING  = 2, // Shared/private upload rings, readback/pass-dump/frame status buffers
  XN_LEDGER_PIPELINE     = 3, // Graphics / compute / mesh pipeline states
  XN_LEDGER_RAY_TRACING  = 4, // BLAS/TLAS, RT scratch, tables, miss rings
  XN_LEDGER_METALFX      = 5, // MetalFX temporal/spatial scaler intermediates
  XN_LEDGER_DRAWABLE        = 6, // Present / shown / composite drawable targets
  XN_LEDGER_EXEC_MISC       = 7, // Persistent executor tables (views, samplers, fault, queries, tripwire)
  XN_LEDGER_TEX_SPARSE_HEAP = 8, // Placement-sparse BC1-BC7 32 MiB heaps (BUCKET_STATIC)
  XN_LEDGER_CLASS_COUNT     = 9,
} XnLedgerClass;

typedef enum {
  XN_LEDGER_COMMIT_TICKET         = 0, // Once per ticket commit when dirty
  XN_LEDGER_COMMIT_BEFORE_PUBLISH = 1, // strictly before writing new gpuResourceID to VIEWS[]
  XN_LEDGER_COMMIT_BEFORE_MAP     = 2, // strictly before updateBufferMappings / new sparse window
  XN_LEDGER_COMMIT_SHUTDOWN       = 3, // Teardown / pass-dump cleanup
  XN_LEDGER_COMMIT_REASON_COUNT   = 4,
} XnLedgerCommitReason;

typedef enum {
  XN_LEDGER_BUCKET_STATIC  = 0, // XN_LEDGER_GUEST_EXTENT + XN_LEDGER_TEX_SPARSE_HEAP (placement heaps, sparse windows)
  XN_LEDGER_BUCKET_DYNAMIC = 1, // All other classes (tex_storage, upload_ring, pipeline, rt, metalfx, drawable, exec_misc)
  XN_LEDGER_BUCKET_COUNT   = 2,
} XnLedgerBucket;

static inline XnLedgerBucket xnLedgerClassBucket(XnLedgerClass cls) {
  return (cls == XN_LEDGER_GUEST_EXTENT || cls == XN_LEDGER_TEX_SPARSE_HEAP)
             ? XN_LEDGER_BUCKET_STATIC
             : XN_LEDGER_BUCKET_DYNAMIC;
}

#define XN_LEDGER_DEFAULT_BUDGET_BYTES       (12ull << 30)  // 12 GiB accounting budget
#define XN_LEDGER_PRESSURE_REC_48G_MIN       (32ull << 30)  // 32 GiB working-set threshold for 48 GB Mac profile
#define XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES (26ull << 30)  // 26 GiB default pressure threshold on 48 GB Macs (above 11.7 GiB mem_ext)
#define XN_LEDGER_REMOVE_BATCH_COUNT         512u           // batch pure-removal dynamic commits until >=512 removals...
#define XN_LEDGER_REMOVE_BATCH_BYTES         (256ull << 20) // ...or >=256 MiB retired bytes (or next add-commit / 1 Hz / shutdown)

typedef struct {
  void *ctx;
  void (*add)(void *ctx, uint32_t bucket, const void *alloc);
  void (*remove)(void *ctx, uint32_t bucket, const void *alloc);
  void (*commit)(void *ctx, uint32_t bucket);
  void (*request_residency)(void *ctx);
  void (*destroy)(void *ctx);
  // Optional retirement hooks: detach_retired(ctx, bucket) runs under ledger lock right after commit(bucket);
  // release_retired runs strictly AFTER ledger lock unlocks, keeping removed allocations retained until committed.
  void *(*detach_retired)(void *ctx, uint32_t bucket);
  void (*release_retired)(void *retired);
} XnLedgerBackend;

// Who asked for a residency request.
typedef enum {
  XN_LEDGER_REQ_COMMIT  = 0, // a commit that carried adds (XnLedgerResidencyOps.on_commit)
  XN_LEDGER_REQ_TIMER   = 1, // xnLedgerTryRequestResidency (keep-resident timer)
  XN_LEDGER_REQ_STARTUP = 2, // xnLedgerRequestResidency
  XN_LEDGER_REQ_PATH_COUNT = 3,
} XnLedgerReqPath;

// Per-set residency requests outside the ledger lock. With these set, backend.request_residency is not used.
typedef struct {
  void *(*retain)(void *ctx, uint32_t bucket); // ledger lock held: a retained handle of the bucket's set (NULL: none)
  void (*request_release)(void *handle);       // ledger lock NOT held: request residency, then drop the retain
  int on_commit; // 1: a commit with net adds requests its set (detached mode: nothing else wires them), and commits
                 //    return only once the adds in their scope are covered. 0: requests come from the timer / startup.
} XnLedgerResidencyOps;

typedef struct {
  uint64_t cls_count[XN_LEDGER_CLASS_COUNT];
  uint64_t cls_bytes[XN_LEDGER_CLASS_COUNT];
  uint64_t cls_peak_bytes[XN_LEDGER_CLASS_COUNT];
  uint64_t live_count;
  uint64_t live_bytes;
  uint64_t peak_bytes;
  uint64_t budget_bytes;
  uint64_t total_adds;
  uint64_t total_removes;
  uint64_t total_commits;
  uint64_t commits_by_reason[XN_LEDGER_COMMIT_REASON_COUNT];
  uint64_t commits_by_bucket[XN_LEDGER_BUCKET_COUNT];
  uint64_t residency_requests;
  uint64_t double_adds;
  uint64_t unknown_removes;
  // Paced removal flushes (xnLedgerTryFlushRemovalsBatch / a paced xnLedgerFlushRemovals): commits run,
  // calls that found the ledger busy (trylock failed: never blocks), calls below the batch thresholds.
  uint64_t waiting_n, waiting_bytes;   // taken out, but their set has not been committed since: they still live
  uint64_t paced_flushes;
  uint64_t paced_busy;
  uint64_t paced_not_due;
  // Every residency request (one per set), all paths and by XnLedgerReqPath; commits that carried no add (no
  // request); committers that waited for another thread's request; the set commit calls themselves (ledger lock held).
  uint64_t resid_req_cnt;
  double resid_req_ms_total, resid_req_ms_max;
  uint64_t resid_slow_cnt;   // of them, 20 ms or more: the `[RESID] requestResidency took` lines
  uint64_t resid_path_cnt[XN_LEDGER_REQ_PATH_COUNT];
  double resid_path_ms[XN_LEDGER_REQ_PATH_COUNT], resid_path_ms_max[XN_LEDGER_REQ_PATH_COUNT];
  uint64_t resid_rm_only_commits;
  uint64_t resid_wait_cnt;
  double resid_wait_ms_total, resid_wait_ms_max;
  double commit_ms_total, commit_ms_max;
  int dirty;
} XnLedgerStats;

// One residency request of one set, and what was committed to that set between the request before it and this one.
// Times are CLOCK_UPTIME_RAW. removed_n counts an entry that left before it was ever committed, too.
typedef struct {
  uint64_t start_ns, end_ns, prev_end_ns;              // prev_end_ns 0: the set's first request
  uint64_t added_n, added_bytes, removed_n, removed_bytes, commits, rm_only_commits, n_live;
  uint32_t bucket, path;                               // XnLedgerBucket, XnLedgerReqPath
} XnLedgerResidRec;
enum { XN_LEDGER_SLOW_RING = 8 };
typedef struct {
  uint64_t running_since[XN_LEDGER_BUCKET_COUNT];      // a request of the set is running since then (0: none)
  uint64_t set_commit_since;                           // a set commit is running since then, with the ledger locked (0: none)
  XnLedgerResidRec last[XN_LEDGER_BUCKET_COUNT];       // the last one that ended
  uint64_t slow_total;                                 // requests of 20 ms or more so far; number k (from 0) is at [k % ring]
  XnLedgerResidRec slow[XN_LEDGER_SLOW_RING], quiet[XN_LEDGER_SLOW_RING];   // quiet: the set's last one under 20 ms before it
} XnLedgerResidWatch;
// For a watcher thread. Takes no lock, so nobody ever waits for the watcher, and it sees a request or a set commit that hangs.
// 0: a request ended at every try to read; then only the two *_since are set.
int xnLedgerResidWatch(XnLedger *l, XnLedgerResidWatch *out);

XnLedger *xnLedgerCreate(const XnLedgerBackend *backend, uint64_t budget_bytes);
void      xnLedgerDestroy(XnLedger *l);
// Pin this ledger (and its backend MTLResidencySets) resident until process exit after an unconfirmed
// GPU teardown timeout so subsequent xnLedgerDestroy() / memDestroy() never release live residency sets.
void      xnLedgerPinForShutdown(XnLedger *l);
int       xnLedgerIsPinned(const XnLedger *l);

// The residency/accounting mutation entry points:
// Allocations enter and leave the residency sets ONLY through these functions.
// Returns 1 if newly added (resident=1), 0 if invalid or already present (already-present increments double_adds).
int xnLedgerAdd(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner);
// Track an allocated physical resource in the ledger (resident=0) without adding to the residency set yet;
// promote to resident=1 later via xnLedgerSetResident(). Returns 1 if newly tracked, 0 if invalid/duplicate.
int xnLedgerTrack(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner);
// Transition a tracked entry between resident=0 and resident=1 (calling backend->add / backend->remove).
// Returns 1 if residency membership changed, 0 if unchanged or not tracked.
int xnLedgerSetResident(XnLedger *l, const void *alloc, int resident);
// Idempotent ensure helper for cached resources (e.g. cached PSOs): adds (resident=1) if absent without
// counting double_adds; promotes resident=0 -> 1 if tracked non-resident. Returns 1 if newly added, 0 otherwise.
int xnLedgerEnsure(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner);
// Returns 1 if removed (calling backend->remove iff resident==1), 0 if absent (absent increments unknown_removes).
int xnLedgerRemove(XnLedger *l, const void *alloc);
// Removes all live allocations tagged with `owner` (used on subsystem teardown such as execDestroy).
uint32_t xnLedgerRemoveOwner(XnLedger *l, uintptr_t owner);

// Commit pending add/remove mutations per bucket & reason (no-op if not needed). Returns 1 if any backend->commit ran.
//   BEFORE_MAP:     commits STATIC bucket if dirty (adds or removes).
//   BEFORE_PUBLISH: commits any bucket with pending adds (never triggers on pure removals).
//   TICKET:         commits any bucket with pending adds, OR pure removals >= batch count/bytes threshold.
//   SHUTDOWN:       commits ALL buckets with any pending adds or removes.
int xnLedgerCommit(XnLedger *l, XnLedgerCommitReason reason);
// Commit strictly the bucket(s) of any uncommitted resident allocation in `allocs[0..count-1]`.
// Returns 1 if a commit ran, 0 if all supplied resident allocations were already committed.
int xnLedgerEnsureCommitted(XnLedger *l, const void *const *allocs, uint32_t count, XnLedgerCommitReason reason);
// Flush any pending DYNAMIC removals immediately (e.g. post-batch under memory pressure), released strictly post-commit
// and post-unlock, without touching STATIC. Returns 1 if DYNAMIC committed.
int xnLedgerFlushRemovals(XnLedger *l);
// Non-blocking variant of xnLedgerFlushRemovals() using trylock (used by 1 Hz idle timer before first ticket).
int xnLedgerTryFlushRemovals(XnLedger *l);
// Paced, non-blocking DYNAMIC removal flush: trylock (a busy ledger is skipped, never waited), then commit
// only when >= `count` removals or >= `bytes` removed bytes are pending (both 0: any pending removal). Below the
// thresholds the removals stay retained until the next ticket add-commit, threshold, 1 Hz heartbeat or SHUTDOWN
// commit (bounded retention; released strictly post-commit, post-unlock). Returns 1 if DYNAMIC committed.
int xnLedgerTryFlushRemovalsBatch(XnLedger *l, uint32_t count, uint64_t bytes);
// Make xnLedgerFlushRemovals() paced (= xnLedgerTryFlushRemovalsBatch(l,
// count, bytes)); count == 0 && bytes == 0 restores the flush-everything-now behaviour. Set before concurrent use.
void xnLedgerSetRemovePacing(XnLedger *l, uint32_t count, uint64_t bytes);
// Detached startup must wire both buckets even if another ledger user is active.
void xnLedgerRequestResidency(XnLedger *l);
// Non-blocking 1 Hz keep-resident heartbeat. Drains any pending DYNAMIC mutations strictly BEFORE
// requesting residency so idle/post-last-ticket removals never stay wired indefinitely. Returns 1 if ran, 0 if busy.
int xnLedgerTryRequestResidency(XnLedger *l);
// Install the unlocked per-set request callbacks. Call before the first add.
void xnLedgerSetResidencyOps(XnLedger *l, const XnLedgerResidencyOps *ops);
// The [RESID] summary line on stderr, once per ledger.
void xnLedgerResidencyReport(XnLedger *l, const char *why);

// High-water mark for reclaiming recoverable texture backing. Separate
// from the accounting budget, which also covers fixed guest allocations.
uint64_t xnLedgerReclaimThreshold(uint64_t recommended_bytes);

uint64_t xnLedgerDefaultPressureBudget(uint64_t recommended_bytes);
void     xnLedgerSetPressureBudget(XnLedger *l, uint64_t pressure_bytes);
void     xnLedgerConfigurePressureBudget(XnLedger *l, uint64_t recommended_bytes);
// Single synchronized DYNAMIC removal-flush decision under l->mu.
// If DYNAMIC removals are pending AND either actual pressure (>= pressure_budget_bytes) OR
// the pacing/batch threshold is met, commits DYNAMIC immediately (bypassing pacing when over
// pressure) and releases retired allocations strictly post-unlock. Returns 1 if DYNAMIC committed.
int      xnLedgerFlushRemovalsIfNeeded(XnLedger *l, uint64_t mtl_alloc);

// Returns 1 if `alloc` is currently tracked (resident or non-resident).
int xnLedgerContains(const XnLedger *l, const void *alloc);
// Returns 1 if `alloc` is currently tracked, resident==1, AND committed (no pending uncommitted add).
int xnLedgerIsCommitted(const XnLedger *l, const void *alloc);

void xnLedgerSnapshot(const XnLedger *l, XnLedgerStats *out);
// Walks the entire allocation table under lock and verifies every per-class sum, total sum,
// and live count matches exact entries, with 0 double_adds and 0 unknown_removes. Returns 1 iff valid.
int  xnLedgerVerify(const XnLedger *l);

// Internal accessors for the ledger & its opaque dynamic residency bucket owned by Mem (src/mem/mem.m;
// paired with memGpuResidency() in include/mem.h for the static guest-extent/sparse bucket).
typedef struct Mem Mem;
XnLedger *memLedger(Mem *m);
void     *memGpuResidencyDynamic(Mem *m);
// mem.m: wait until every retired-allocation array handed to the async UTILITY
// release queue has been released; what waits there (returns whether there is such a queue).
// waiting: handed over and not let go yet, with the batch under way. oldest_ns: how long the oldest of them has waited. most_bytes: the most that ever waited.
typedef struct { uint64_t waiting, waiting_bytes, oldest_ns, most_bytes, batches, objects; } XnReleaseStats;
void      memLedgerReleaseQuiesce(void);
int       memLedgerReleaseStats(XnReleaseStats *out);

#ifdef __cplusplus
}
#endif

#define XN_LEDGER_AUTO_BYTES UINT64_MAX

#ifdef __OBJC__
#import <Metal/Metal.h>
static inline const void *xnLedgerPtrMtl(id<MTLAllocation> a) {
#if __has_feature(objc_arc)
  return (__bridge const void *)a;
#else
  return (const void *)a;
#endif
}
static inline uint64_t xnMetalAllocBytes(id<MTLAllocation> a) {
  return (a && [a respondsToSelector:@selector(allocatedSize)]) ? (uint64_t)[a allocatedSize] : 0ull;
}
static inline int xnLedgerAddMtl(XnLedger *l, id<MTLAllocation> a, XnLedgerClass cls, uint64_t bytes_override, uintptr_t owner) {
  if (!l || !a) return 0;
  uint64_t b = (bytes_override == XN_LEDGER_AUTO_BYTES) ? xnMetalAllocBytes(a) : bytes_override;
  return xnLedgerAdd(l, xnLedgerPtrMtl(a), cls, b, owner);
}
static inline int xnLedgerTrackMtl(XnLedger *l, id<MTLAllocation> a, XnLedgerClass cls, uint64_t bytes_override, uintptr_t owner) {
  if (!l || !a) return 0;
  uint64_t b = (bytes_override == XN_LEDGER_AUTO_BYTES) ? xnMetalAllocBytes(a) : bytes_override;
  return xnLedgerTrack(l, xnLedgerPtrMtl(a), cls, b, owner);
}
static inline int xnLedgerSetResidentMtl(XnLedger *l, id<MTLAllocation> a, int resident) {
  return (l && a) ? xnLedgerSetResident(l, xnLedgerPtrMtl(a), resident) : 0;
}
static inline int xnLedgerEnsureMtl(XnLedger *l, id<MTLAllocation> a, XnLedgerClass cls, uint64_t bytes_override, uintptr_t owner) {
  if (!l || !a) return 0;
  uint64_t b = (bytes_override == XN_LEDGER_AUTO_BYTES) ? xnMetalAllocBytes(a) : bytes_override;
  return xnLedgerEnsure(l, xnLedgerPtrMtl(a), cls, b, owner);
}
static inline int xnLedgerRemoveMtl(XnLedger *l, id<MTLAllocation> a) {
  return (l && a) ? xnLedgerRemove(l, xnLedgerPtrMtl(a)) : 0;
}
static inline int xnLedgerEnsureCommittedMtl(XnLedger *l, id<MTLAllocation> a, id<MTLAllocation> b,
                                             id<MTLAllocation> c, id<MTLAllocation> d_, XnLedgerCommitReason reason) {
  if (!l) return 0;
  const void *ptrs[4];
  uint32_t n = 0;
  if (a) ptrs[n++] = xnLedgerPtrMtl(a);
  if (b) ptrs[n++] = xnLedgerPtrMtl(b);
  if (c) ptrs[n++] = xnLedgerPtrMtl(c);
  if (d_) ptrs[n++] = xnLedgerPtrMtl(d_);
  return n ? xnLedgerEnsureCommitted(l, ptrs, n, reason) : 0;
}
#endif
#endif
