// Release the table lock before waiting or touching memory that can fault.
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <os/lock.h>
#include <os/os_sync_wait_on_address.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_stream_pace.h"
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "mem.h"
#include "xn_ledger.h"
#include "xn_release.h"
#include "mem_extent.h"
#include "mem_runs.h"
#include "mem_linear.h"   // exact dense linear binding core (pure C, unit-tested)
#include "xn_prof.h"
#include "xn_tm_cost.h"
#include "xn_waketrace.h"
#include "../exec/exec_exit_drain.h"
#include "../exec/exec_bar_defer.h"   // memGpuPhysRunsSl builds its runs with XnBdRunB
#include "mem_list.h"
#include "xn_pool_view.h"
#if __has_feature(objc_arc)
#error "mem.m is built without ARC"
#endif
// extents are 64 MiB (EXT_DEFAULT = 1024 pages),
// eliminating 100% of heavy-scene MEM_LIN_REJ_CROSS_EXTENT readback stalls.
// POOL (512 GiB) and HOST (256 GiB) are invariant; EXTENTS_MAX sizes m->ext[] for the smallest extent (256 pages).
enum { EXT_MIN = 256, EXT_DEFAULT = 1024, EXT_MAX = 1024, HOST = 1 << 22, POOL = HOST * 2, EXTENTS_MAX = POOL / EXT_MIN, SLOTS = 128, HANDS = 4096, FLIGHT = 4096, ZERO = 2, NOWHERE = (1 << 30) / 65536 + 1, AWAY_MOST = 256, AWAY_LISTS = 4 }; // tile of the dead extent that is the zero page (0 and 1 are flipped); pages an entry of the table reaches
#define HP 16384ull
#define STEP (2ull << 30)
#define LINE (4ull << 30)
#define GRAINS ((uint32_t)((MEM_HI - MEM_LO) / MEM_PAGE))
#define PLACE 0x8200000000ull
enum { F_RES = 1, F_COMMIT = 2, F_MAP = 4, F_GPU = 8, F_BUSY = 16, F_DEFER_HIDE = 32, F_DEFER_SHOW = 64, F_DEFER = F_DEFER_HIDE | F_DEFER_SHOW }; // of a 64 KiB granule of addresses. BUSY: a change waits for the GPU or is being made; DEFER_HIDE/SHOW: CPU PTEs revoked via mprotect, mach_vm_map(NONE)/mach_vm_remap_new deferred until GPU retires old/new pages
enum { U_ON = 16 };                                                  // of a unit, beside MEM_R.. MEM_GUARD: committed
// Backings are numbered by 64 KiB: 0 to HOST - 1 are physical pages (Metal extents), HOST and up host-only memory.
typedef struct Change { struct Change *next; const uint32_t *pages; uint32_t n; } Change;       // pages whose aliases wait to change: no ticket that reaches them starts
typedef struct Bracket { struct Bracket *next; uint64_t va, bytes; pthread_t who; char *view; uint32_t *pages, n; int is_pin; int is_page; int is_write; uint32_t page, page_parts; } Bracket; // view: aliases of its own, where the owner has no contiguous bytes
typedef struct Edit { struct Edit *next; uint64_t ticket; uint32_t grain, n; uint32_t pages[]; } Edit;
typedef struct DeferOp { struct DeferOp *prev, *next; uint32_t grain, old_page, new_page, faults; } DeferOp;
typedef struct { int used; pthread_t who; uint64_t addr; uint32_t bytes, g0, g1; int scratch; uint32_t gpu_page[2]; } Hand;   // scratch: its two pages are mapped side by side. gpu_page: of g0 and g1, where only the GPU has them
enum { ASKER_EXTRA_PAGES = 16, BY_HAND_MAX_PARTS = 64 };
typedef struct Asker {
  struct Asker *next;
  uint32_t page, rounds;
  uint8_t parts;
  uint8_t extra_n;
  uint32_t extra_page[ASKER_EXTRA_PAGES];
  uint8_t extra_parts[ASKER_EXTRA_PAGES];
} Asker; // a thread that asks the handler; parts: 4-bit mask on page (+ up to 16 extra pages); rounds: how often a mark overtook it
typedef struct {
  uint32_t count;
  uint32_t grain[BY_HAND_MAX_PARTS];
  uint32_t page[BY_HAND_MAX_PARTS];
  uint8_t part[BY_HAND_MAX_PARTS];
  uint32_t rev[BY_HAND_MAX_PARTS];
} ByHandSpan;
typedef struct { uint32_t page, next; uint64_t from, to; } Reach;                                // a page the GPU no longer has: the tickets that had it
// decoupled 2-tier GPU backing pool constants & queued sparse-window demote/promote entries.
enum {
  HOST_CHUNK_PAGES = 1024u,
  HOST_CHUNKS_MAX  = HOST / HOST_CHUNK_PAGES,
  PAGE_PIN_MIGRATING = 1u << 31,
  DEMOTE_NONE = 0,
  DEMOTE_PENDING_UNMAP = 1,
  DEMOTE_UNMAPPED = 2,
  DEMOTE_HOST = 3,
};
typedef struct { uint32_t grain, page; } DemoteReq;
typedef struct { uint32_t g[MEM_DEMOTE_MAX_REFS]; } MemDemoteTrack; // compact prefix of tracked GPU granules (g + 1)
enum { COPY_STRIPES = 256, COPY_WRITER = 1u << 30, COPY_PARKED = 1u << 29, COPY_QUEUED = 1u << 28 };
enum { OWN_SLOTS = 4096, PAGE_LOCKS = 64, OUT_WAITED = 1u << 30 };
typedef struct { os_unfair_lock lock; char pad[124]; } CopyStripe;
// one memGpuRangeBarFacts cache entry. Key (first granule, granules), pages 0 = empty. facts: page bits only
// (MEM_BAR_WINDOW is a function of va, recomputed per call). complete: the walk reached an exact end, every page bit is
// exact; else only the set bits are known (a stop_mask walk) and the entry answers only queries those bits satisfy.
enum { BAR_SETS = 32, BAR_WAYS = 2, BAR_PAGE_BITS = MEM_BAR_UNBACKED | MEM_BAR_MULTI_VA | MEM_BAR_SL,
       BAR_ALL_BITS = BAR_PAGE_BITS | MEM_BAR_WINDOW };
typedef struct { uint32_t first, pages; uint64_t tgen, lgen; uint32_t facts, complete; } BarEnt;
// Write protection for texture memory, separate from the touch hook.
typedef struct {
  uint8_t *took;                  // [HOST], one bit per part where the guard took W
  uint32_t end, busy;             // pages from `end` on never had a bit; calls in flight (memSetGuard waits them out)
  int on;
  MemGuardTouch touch; MemGuardFresh fresh; void *ctx;
} Guard;
typedef struct { uint32_t n, slot; MTL4UpdateSparseBufferMappingOperation at[AWAY_MOST]; } Away;   // pieces of one window that are taken away (awayAdd)
struct Mem {
  _Atomic uint32_t copies;
  char copy_pad[124];
  CopyStripe stripe[COPY_STRIPES];
  int detached, resid_attach;
  int open;                          // under lock: the holder has not shut the gate (lockOpen)
  int flipped;                       // under lock: flipIn shut the gate, flipOut opens it again
  char out_pad[128];
  _Atomic uint32_t outs;             // protection calls under way without the lock (outBegin); OUT_WAITED: a holder waits for none
  char out_pad2[124];
  CopyStripe page_lock[PAGE_LOCKS];  // of a run of 8 granules of addresses: who holds it decides and sets their host protection
  _Atomic uint32_t brackets_by[OWN_SLOTS];   // host brackets (no pins, no pages) held, by hash of the holding thread
  XnWtWaker wt_lock, wt_moved; _Atomic uint32_t wt_waiters;   // wake trace: who last let go, stamped under lock
  os_unfair_lock lock; _Atomic uint64_t moved; uint32_t waitAll, waitHold; id<MTLDevice> device; XnLedger *ledger; id<MTLResidencySet> resSet[XN_LEDGER_BUCKET_COUNT]; id<MTLSharedEvent> event, turn; id<MTLBuffer> window[SLOTS], nowhere, steer, zero; uint64_t window_gpu[SLOTS]; uint32_t windows; id<MTLHeap> dead; uint32_t flip; Away away[AWAY_LISTS]; uint64_t zeroAt; uint32_t own;
  Extent *ext; uint8_t *flags, *prot, *unit, *taken, *dirty, *lacks; uint16_t *attr, *pageAttr; uint32_t *cpu, *gpu, *next, *prev, *head, *refs, *moving, *queued, *rev, *hist, *deferPin; uint64_t *since, *editAt;
  DeferOp **deferAt;
  Reach *reach; uint32_t reachN, reachRoom, reachFree; Change *changes; Bracket *brackets; Asker *askers; Edit *edits, *unlandedHead, *unlandedTail; DeferOp *deferHead, *deferTail; uint32_t deferCount, deferLiveFaults; uint64_t deferLiveEpoch, lastDrainLow, lastDrainSig; int deferDirty; uint64_t committed, low, lastEventTicket, tableGen; int failed, idle, gpu_fallback; // low: the oldest ticket that has not ended
  uint8_t ended_ring[FLIGHT];
  Hand hand[HANDS]; int hands; char *scratch; MemTouch touch; void *ctx; MemCounts count;
  uint32_t touch_busy;  // touch-hook calls in flight (memSetTouch waits them out)
  Guard guard;  // the touch hook keeps its own table in lacks
  uint64_t lock_t0;    // XNATIVE_STALL_XRAY: when the holder took the lock (0: not timed); under the lock
  int cap_quiesce; // Capture pauses writes only while armed.
  uint8_t *watch; MemWatchFn watch_fn; void *watch_ctx; // observer watch (memWatchEnable); NULL when off
  _Atomic uint64_t windowGeneration;
  _Atomic int exitGate;                       // EXIT-DRAIN: set once before exit; memGpuSubmit then keeps the books only
  _Atomic uint64_t eventWaitMax, turnWaitMax; // EXIT-DRAIN: the largest value a queue was told to wait for on event / turn
  // The queues that get page changes, by [is it the page queue]: how many calls each got since it last waited for itself, and the event for such waits (pageCall).
  struct { id<MTLSharedEvent> event; uint64_t n; uint32_t out; } row[2];
  // The page queue (memGpuPageQueue), which alone signals pageEvent, for the drawing queue, and pageDone, for the processor and itself. By ticket: the last list that went over it, the last one
  // that took a page from an address, the last one whose changes the drawing queue (editQ) carries out itself, and up to which of those editQ has been told to wait.
  id<MTL4CommandQueue> pageQ; id<MTLEvent> pageEvent; id<MTLSharedEvent> pageDone; const void *editQ;
  uint64_t pageTicket, awayTicket, ownTicket, ownWaited;
  // mapping generations (mapGen grows on every CPU or GPU map edit of a granule, queued or applied; grainGen[g]
  // = mapGen of g's last such edit) and the linear-binding page leases (mem_linear.h). Lock held for all of them.
  uint64_t mapGen, *grainGen;
  _Atomic uint64_t linGen; // incremented on every SharedLinear lease pin/unpin (keys XnBdBigCache has_sl)
  MemLinLeases lin;
  // immutable after memCreateWithResidency (extPages() falls back to EXT_DEFAULT for zero-init unit mocks).
  uint32_t ext_pages;
  // high-water mark of taken guest physical pages + decoupled 2-tier GPU slab pool (XNATIVE_MEM_DECOUPLE=1).
  uint32_t max_taken_page;
  int decouple;
  uint32_t slab_default_pages;
  uint32_t slab_contig_max_pages;
  MemSlabPool slab_pool;
  char **host_chunks;             // [HOST_CHUNKS_MAX]: lazily mmap'd 64 MiB MAP_ANON host_arena chunks
  _Atomic uint32_t *gpu_slot;     // [HOST]: MEM_NONE = host_arena; else (slab_idx << 10) | tile_idx
  _Atomic uint32_t *page_pins;    // [HOST]: lock-free memPagePin refcount; bit 31 = PAGE_PIN_MIGRATING
  MemDemoteTrack *demoted_gpu;    // [HOST]: compact prefix of up to MEM_DEMOTE_MAX_REFS (4) RO-demoted GPU granules (g + 1)
  uint32_t *gpu_head;             // [HOST]: decouple-only reverse list of GPU-mapped granules per physical page (g + 1)
  uint32_t *gpu_next;             // [GRAINS]: intrusive next link for gpu_head (g + 1)
  uint32_t *gpu_prev;             // [GRAINS]: intrusive prev link for gpu_head (g + 1)
  _Atomic uint8_t *demote_state;  // [HOST]: DEMOTE_NONE / PENDING_UNMAP / UNMAPPED / HOST
  DemoteReq *demote_q;
  uint32_t demote_qn, demote_qcap;
  DemoteReq *promote_q;
  uint32_t promote_qn, promote_qcap;
  _Atomic uint32_t promote_pending;
  _Atomic uint32_t demote_pending_q;
  uint32_t demote_scan_cursor;
  int test_no_host_vm;            // 1 only in CPU-only memDecoupleTestCreate harness (no MEM_LO..MEM_HI mach_vm)
  uint64_t stat_demoted_ro, stat_demoted_unmap, stat_promoted;
  uint64_t stat_ro_rej_map, stat_ro_rej_refs, stat_ro_rej_lacks, stat_ro_rej_busy;
  uint64_t stat_ro_rej_no_page, stat_ro_rej_gpu_mismatch, stat_ro_rej_cpu_mismatch;
  uint64_t stat_ro_rej_already_host, stat_ro_rej_already_demoted;
  _Atomic uint64_t stat_ring_staged_conv;
  // memGpuRangeBarFacts. exec_tid: the thread that last ran memGpuSubmitEx (pthread_self, relaxed; 0 before
  // the first submit). bar_cache / bar_mru: touched only by that thread on the fast path (plain memory, no lock).
  // bar_hits / bar_misses: single writer (the exec thread), relaxed load + store; bar_foreign: any thread, relaxed RMW.
  _Atomic uintptr_t exec_tid;
  BarEnt bar_cache[BAR_SETS][BAR_WAYS];
  uint8_t bar_mru[BAR_SETS];
  _Atomic uint64_t bar_hits, bar_misses, bar_foreign;
  // (mem_list.h) late: to be listed before the next submit locks. watched: a bit per extent that
  // should never be listed under the lock; list_locked counts those that were.
  MemLate late;
  _Atomic uint64_t watched[MEM_LATE_EXTENTS / 64], list_locked, list_ns_max;
};
_Static_assert(HOST / EXT_MIN <= MEM_LATE_EXTENTS, "a bit per extent");
static inline uint32_t extPages(const Mem *m) { return m->ext_pages ? m->ext_pages : EXT_DEFAULT; }
static inline uint32_t extCount(const Mem *m) { return POOL / extPages(m); }
static inline uint32_t gpuExtCount(const Mem *m) { return HOST / extPages(m); }
static inline int demoteTrackAny(const Mem *m, uint32_t p) { return m->demoted_gpu[p].g[0] != 0u; }
static inline uint32_t demoteTrackCount(const Mem *m, uint32_t p) {
  uint32_t n = 0u;
  while (n < MEM_DEMOTE_MAX_REFS && m->demoted_gpu[p].g[n] != 0u) n++;
  return n;
}
static inline int demoteTrackHas(const Mem *m, uint32_t p, uint32_t g) {
  uint32_t g1 = g + 1u;
  const MemDemoteTrack *tr = &m->demoted_gpu[p];
  for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS && tr->g[k] != 0u; k++)
    if (tr->g[k] == g1) return 1;
  return 0;
}
static inline void demoteTrackClear(Mem *m, uint32_t p) {
  memset(&m->demoted_gpu[p], 0, sizeof m->demoted_gpu[p]);
}
static inline void demoteTrackSet(Mem *m, uint32_t p, const uint32_t *gs, uint32_t n) {
  MemDemoteTrack *tr = &m->demoted_gpu[p];
  for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS; k++)
    tr->g[k] = (k < n) ? (gs[k] + 1u) : 0u;
}
static inline int demoteTrackRemove(Mem *m, uint32_t p, uint32_t g) {
  uint32_t g1 = g + 1u;
  MemDemoteTrack *tr = &m->demoted_gpu[p];
  for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS && tr->g[k] != 0u; k++) {
    if (tr->g[k] == g1) {
      for (uint32_t j = k + 1u; j < MEM_DEMOTE_MAX_REFS; j++) tr->g[j - 1u] = tr->g[j];
      tr->g[MEM_DEMOTE_MAX_REFS - 1u] = 0u;
      return 1;
    }
  }
  return 0;
}
static inline void gpuLink_(Mem *m, uint32_t g, uint32_t old_b, uint32_t new_b) {
  if (!m->gpu_head || old_b == new_b) return;
  if (old_b && old_b - 1u < HOST) {
    if (m->gpu_prev[g]) m->gpu_next[m->gpu_prev[g] - 1u] = m->gpu_next[g];
    else m->gpu_head[old_b - 1u] = m->gpu_next[g];
    if (m->gpu_next[g]) m->gpu_prev[m->gpu_next[g] - 1u] = m->gpu_prev[g];
  }
  m->gpu_next[g] = m->gpu_prev[g] = 0u;
  if (new_b && new_b - 1u < HOST) {
    uint32_t h = m->gpu_head[new_b - 1u];
    m->gpu_next[g] = h;
    if (h) m->gpu_prev[h - 1u] = g + 1u;
    m->gpu_head[new_b - 1u] = g + 1u;
  }
}
static _Noreturn void die(const char *name) { fprintf(stderr, "mem: abort %s\n", name); abort(); }
static task_t me(void) { return mach_task_self(); }
static uint32_t grain(uint64_t va) { return (uint32_t)((va - MEM_LO) / MEM_PAGE); }
static uint64_t addressOf(uint32_t g) { return MEM_LO + g * MEM_PAGE; }
static int inside(uint64_t va, uint64_t bytes) { return bytes && va >= MEM_LO && va < MEM_HI && bytes <= MEM_HI - va; }
static void stamp(Mem *m, uint32_t g) { if (m->grainGen) m->grainGen[g] = ++m->mapGen; } // a map edit of granule g (lock held)
static void *table(size_t n) { void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); return p == MAP_FAILED ? NULL : p; }
static inline char *hostArenaAddrAcquire(const Mem *m, uint32_t p) {
  char *chunk = __atomic_load_n(&m->host_chunks[p / HOST_CHUNK_PAGES], __ATOMIC_ACQUIRE);
  return chunk ? chunk + (p % HOST_CHUNK_PAGES) * MEM_PAGE : NULL;
}
static char *hostArenaEnsure(Mem *m, uint32_t p) {
  uint32_t c = p / HOST_CHUNK_PAGES;
  char *chunk = m->host_chunks[c];
  if (!chunk) {
    chunk = (char *)table((size_t)HOST_CHUNK_PAGES * MEM_PAGE);
    if (!chunk) return NULL;
    __atomic_store_n(&m->host_chunks[c], chunk, __ATOMIC_RELEASE);
  }
  return chunk + (p % HOST_CHUNK_PAGES) * MEM_PAGE;
}
static char *owner(Mem *m, uint32_t b) {
  if (!m->decouple || b >= HOST) {
    uint32_t ep = extPages(m);
    return m->ext[b / ep].base + (b % ep) * MEM_PAGE;
  }
  uint32_t gs = atomic_load_explicit(&m->gpu_slot[b], memory_order_relaxed);
  if (gs != MEM_NONE) {
    MemSlab *sl = &m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT];
    return sl->base ? sl->base + (gs & MEM_SLAB_TILE_MASK) * MEM_PAGE : NULL;
  }
  return hostArenaAddrAcquire(m, b);
}
// Short host copies borrow the mapping tables, never a pointer beyond
// the copy. All table writers already take m->lock. Close admission in
// the same word as the reader count, then drain before touching any table.
// Unlike a seqlock this also protects freed brackets and owner mappings.
//
// Two separate steps:
//  open  a holder that only reads the tables, or changes only what no short copy reads, takes the lock with lockOpen and
//        leaves the gate open: short copies go on beside it. What a short copy reads: cpu, gpu, flags, unit, lacks, the guard's took, refs, the
//        owner of a page (ext, gpu_slot, slabs, host chunks), demote state, watch, cap_quiesce, low, lin.pin.
//        Whoever changes one of these calls shut first. The functions that change them do so themselves, so a path that
//        turns out to need a change shuts the gate then. lock() shuts it at once and stays the rule; every lockOpen
//        says why it may. A lock taken back after a wait is a lock().
//        The bracket list is changed with the gate open, so short copies ask brackets_by[] instead of walking it.
//  wait  a copy that finds the gate shut for long waits for the gate, not for the lock: all waiting copies start together
//        when it opens, instead of one after the other through the lock.
// Planted faults for tests/unit/test_mem_gate.c only.
#ifndef XN_GATE_FAULT
#define XN_GATE_FAULT 0
#endif
// The wake trace marks only a lock that is taken, and reads no title memory (xn_waketrace.h): this is below any fault.
static void __attribute__((noinline)) lockTraced(Mem *m, XnWtKind kind) {
  if (os_unfair_lock_trylock(&m->lock)) return;
  atomic_fetch_add_explicit(&m->wt_waiters, 1, memory_order_relaxed);
  const uint64_t wt = xnWtBegin(kind, 0);
  os_unfair_lock_lock_with_flags(&m->lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
  xnWtEnd(wt, kind, 0, &m->wt_lock, false);
  atomic_fetch_sub_explicit(&m->wt_waiters, 1, memory_order_relaxed);
}
static void drain(Mem *m, int trace) {
  if ((atomic_fetch_or_explicit(&m->copies, COPY_WRITER, memory_order_acquire) & ~COPY_QUEUED) == 0) return;
#if XN_GATE_FAULT == 1
  return;
#endif
  for (int spin = 0; spin < 1024; ++spin)
    if ((atomic_load_explicit(&m->copies, memory_order_acquire) & ~COPY_QUEUED) == COPY_WRITER) return;
  atomic_fetch_or_explicit(&m->copies, COPY_PARKED, memory_order_acquire);
  const uint64_t wt = trace && xnWtOn() ? xnWtBegin(XN_WT_MEM_LOCK, 1) : 0;
  for (;;) {
    uint32_t seen = atomic_load_explicit(&m->copies, memory_order_acquire);
    if ((seen & ~COPY_QUEUED) == (COPY_WRITER | COPY_PARKED)) break;
    os_sync_wait_on_address(&m->copies, seen, sizeof m->copies, OS_SYNC_WAIT_ON_ADDRESS_NONE);
  }
  xnWtEnd(wt, XN_WT_MEM_LOCK, 1, NULL, false);
}
// Host protection outside the lock. A mark, or a grant after a fault, changes the tables (lacks, the guard's took, rev) under the lock, says
// outBegin, lets the lock go and then calls macOS (applyOut). Rules:
//  - The tables decide. applyOut takes the page locks of its granules and reads the wanted rights again under them, right before the
//    call. So two calls that come in the other order than their changes still end with what the tables say: whoever comes last
//    has seen both. A caller returns only after its own applyOut, so it also waits for one under way on the same granules.
//  - Everything but lacks, took and rev (which page an address shows, units, flags, demotion, watch) changes only behind shut(), and
//    that waits until no such call is under way. outBegin needs the lock, so none starts while a holder has it shut.
//  - Under a page lock: no other lock, no hook, no title memory.
static void outBegin(Mem *m) { atomic_fetch_add_explicit(&m->outs, 1, memory_order_relaxed); }   // with the lock
static void outEnd(Mem *m) {
  if (atomic_fetch_sub_explicit(&m->outs, 1, memory_order_release) == (OUT_WAITED | 1u))
    os_sync_wake_by_address_all(&m->outs, sizeof m->outs, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
static void outNone(Mem *m) {   // with the lock: until every protection call under way has ended
#if XN_GATE_FAULT == 8
  return;
#endif
  if (!atomic_load_explicit(&m->outs, memory_order_acquire)) return;
  for (int spin = 0; spin < 2048; ++spin) if (!atomic_load_explicit(&m->outs, memory_order_acquire)) return;
  atomic_fetch_or_explicit(&m->outs, OUT_WAITED, memory_order_acquire);
  for (uint32_t n; (n = atomic_load_explicit(&m->outs, memory_order_acquire)) != OUT_WAITED;)
    os_sync_wait_on_address(&m->outs, n, sizeof m->outs, OS_SYNC_WAIT_ON_ADDRESS_NONE);
  atomic_fetch_and_explicit(&m->outs, ~OUT_WAITED, memory_order_acquire);
}
static void shutGate(Mem *m, int trace) { drain(m, trace); outNone(m); }
// Before the first change to anything a short copy reads. The caller holds the lock.
static inline void shut(Mem *m) {
  if (__builtin_expect(m->open, 0)) {
    m->open = 0;
#if XN_GATE_FAULT != 2
    shutGate(m, 1);
#else
    atomic_fetch_or_explicit(&m->copies, COPY_WRITER, memory_order_acquire);
#endif
  }
}
// Around taking rights away in lacks and took: copies that saw the old rights end first, and none starts. Only for that; no call
// into macOS in between. With the gate already shut there is nothing to do.
static void flipIn(Mem *m) {
  if (!m->open) return;
  m->open = 0; m->flipped = 1;
#if XN_GATE_FAULT != 2
  drain(m, 1);
#else
  atomic_fetch_or_explicit(&m->copies, COPY_WRITER, memory_order_acquire);
#endif
}
static void gateOpenAgain(Mem *m) {
  uint32_t was = atomic_exchange_explicit(&m->copies, 0, memory_order_release);
#if XN_GATE_FAULT != 3
  if ((was & COPY_QUEUED) && xnWtOn()) xnWtSignal(XN_WT_MEM_GATE, 0, &m->wt_lock);   // copies asleep here are not in wt_waiters
  if (was & COPY_QUEUED) os_sync_wake_by_address_all(&m->copies, sizeof m->copies, OS_SYNC_WAKE_BY_ADDRESS_NONE);
#else
  (void)was;
#endif
}
static void flipOut(Mem *m) { if (m->flipped) { m->flipped = 0; gateOpenAgain(m); m->open = 1; } }
static void lockAt(Mem *m, int open, int trace) {
  if (trace && xnWtOn()) lockTraced(m, XN_WT_MEM_LOCK);
  else os_unfair_lock_lock_with_flags(&m->lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
  if (__builtin_expect(g_xn_stall_on, 0)) m->lock_t0 = xnProfNowNs();
  if (open) { m->open = 1; return; }
  shutGate(m, trace);
}
#define lock(m) lockAt((m), 0, 1)
#define lockOpen(m) lockAt((m), 1, 1)
#define lockAs(m, trace) lockAt((m), 0, (trace))
static void unlock(Mem *m) {
  if (xnWtOn() && atomic_load_explicit(&m->wt_waiters, memory_order_relaxed)) xnWtSignal(XN_WT_MEM_LOCK, 0, &m->wt_lock);
  if (__builtin_expect(m->lock_t0 != 0, 0)) { xnStallEnd(XN_ST_MHOLD, m->lock_t0); m->lock_t0 = 0; }
  if (m->open) m->open = 0;
  else gateOpenAgain(m);
  m->flipped = 0;
  os_unfair_lock_unlock(&m->lock);
}
static void copyLeave(Mem *m) {
  if ((atomic_fetch_sub_explicit(&m->copies, 1, memory_order_release) & ~COPY_QUEUED) == (COPY_WRITER | COPY_PARKED | 1))
    os_sync_wake_by_address_all(&m->copies, sizeof m->copies, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
static int copyEnter(Mem *m) {
  const uint64_t gate_t0 = xnStallT0();
  int waited = 0;
  for (int round = 0;; ++round) {
    for (int spin = 0; spin < 4096; ++spin) {
      uint32_t n = atomic_load_explicit(&m->copies, memory_order_relaxed);
      if (!(n & COPY_WRITER) && atomic_compare_exchange_weak_explicit(&m->copies, &n, n + 1,
                                                                    memory_order_acquire, memory_order_relaxed)) {
        if (waited) xnStallEnd(XN_ST_MGATE, gate_t0);
        if (!m->watch) return 1;
        copyLeave(m); // observers run under the original exclusive lock
        return 0;
      }
    }
    waited = 1;
    if (round == 16) break;   // shut again at every wake: go through the lock, which has an order
    uint32_t n = atomic_load_explicit(&m->copies, memory_order_relaxed);
    if (!(n & COPY_WRITER)) continue;
    if (!(n & COPY_QUEUED)) {
      if (!atomic_compare_exchange_strong_explicit(&m->copies, &n, n | COPY_QUEUED, memory_order_relaxed, memory_order_relaxed)) continue;
      n |= COPY_QUEUED;
    }
    // Compares n before it sleeps: a gate that opened meanwhile holds another value, so its wake cannot be lost.
    const uint64_t wt = xnWtOn() ? xnWtBegin(XN_WT_MEM_GATE, 0) : 0;
    os_sync_wait_on_address(&m->copies, n, sizeof m->copies, OS_SYNC_WAIT_ON_ADDRESS_NONE);
    if (wt) xnWtEnd(wt, XN_WT_MEM_GATE, 0, &m->wt_lock, false);
  }
  // If a writer is descheduled, donate priority via its unfair lock.
  // Join as a reader without closing the gate on the other workers.
  if (xnWtOn()) lockTraced(m, XN_WT_MEM_GATE);
  else os_unfair_lock_lock_with_flags(&m->lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
  int shared = !m->watch;
  if (shared) atomic_fetch_add_explicit(&m->copies, 1, memory_order_acquire);
  os_unfair_lock_unlock(&m->lock);
  xnStallEnd(XN_ST_MGATE, gate_t0);
  return shared;
}
// Host brackets by thread. Only the thread itself opens brackets in its name, so it cannot miss one of its own. Two threads
// may share a slot: then a copy is refused without need and takes the long way, which is always right.
static uint32_t ownSlot(pthread_t t) { uint64_t x = (uint64_t)(uintptr_t)t >> 4; return (uint32_t)((x * 0x9E3779B97F4A7C15ull) >> 52); }
_Static_assert(OWN_SLOTS == 1 << 12, "ownSlot takes 12 bits");
static void ownAdd(Mem *m, pthread_t t) {
#if XN_GATE_FAULT != 4
  atomic_fetch_add_explicit(&m->brackets_by[ownSlot(t)], 1, memory_order_relaxed);
#else
  (void)m; (void)t;
#endif
}
static void ownDrop(Mem *m, pthread_t t) {
#if XN_GATE_FAULT != 4
  atomic_fetch_sub_explicit(&m->brackets_by[ownSlot(t)], 1, memory_order_relaxed);
#else
  (void)m; (void)t;
#endif
}
static int ownBracket(Mem *m) {
  return atomic_load_explicit(&m->brackets_by[ownSlot(pthread_self())], memory_order_relaxed) != 0;
}

// Mapping safety alone does not serialize overlapping memcpy calls. Lock
// by physical backing and offset, so even different guest aliases agree.
// A range of at most one unit can touch two units. A move has at most
// four distinct stripes. Acquire their sorted union to avoid alias deadlocks.
static unsigned copyStripe(uint32_t bg, uint64_t va) {
  return (bg * 37u + (unsigned)(va % MEM_PAGE / MEM_UNIT)) % COPY_STRIPES;
}
typedef struct { unsigned n, index[4]; } CopyLocks;
static void copyAddStripe(CopyLocks *set, unsigned stripe) {
  unsigned i = set->n;
  while (i && set->index[i - 1] > stripe) --i;
  if (i && set->index[i - 1] == stripe) return;
  for (unsigned j = set->n; j > i; --j) set->index[j] = set->index[j - 1];
  set->index[i] = stripe;
  ++set->n;
}
static void copyAddRange(CopyLocks *set, uint32_t bg, uint64_t va, uint64_t n) {
  copyAddStripe(set, copyStripe(bg, va));
  if (va % MEM_UNIT + n > MEM_UNIT) copyAddStripe(set, copyStripe(bg, va + n - 1));
}
static void copyLock(Mem *m, const CopyLocks *set) {
  for (unsigned i = 0; i < set->n; ++i)
    os_unfair_lock_lock_with_flags(&m->stripe[set->index[i]].lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
}
static void copyUnlock(Mem *m, const CopyLocks *set) {
  for (unsigned i = set->n; i; --i) os_unfair_lock_unlock(&m->stripe[set->index[i - 1]].lock);
}

// Every predicate and waiter count is protected by lock. The address wait
// compares the generation before it sleeps, so a broadcast between unlock
// and parking cannot be lost. Callers recheck the predicate on every return,
// including a timeout, an interrupt or a generation mismatch.
static void waitChange(Mem *m, uint64_t timeout_ns) {
  m->waitAll++;
  uint64_t seen = atomic_load_explicit(&m->moved, memory_order_relaxed);
  const uint64_t wt = xnWtOn() ? xnWtBegin(XN_WT_MEM_CHANGE, 0) : 0;
  unlock(m);
  if (timeout_ns)
    os_sync_wait_on_address_with_timeout(&m->moved, seen, sizeof m->moved,
        OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, timeout_ns);
  else
    os_sync_wait_on_address(&m->moved, seen, sizeof m->moved, OS_SYNC_WAIT_ON_ADDRESS_NONE);
  lockAs(m, 0);   // part of this wait
  xnWtEnd(wt, XN_WT_MEM_CHANGE, 0, &m->wt_moved, false);
  m->waitAll--;
}
static void waitMoved(Mem *m) { waitChange(m, 0); }
static void waitHoldFor(Mem *m, uint64_t timeout_ns) { m->waitHold++; waitChange(m, timeout_ns); m->waitHold--; }
static void waitHold(Mem *m) { waitHoldFor(m, 0); }
static void woken(Mem *m) {
  if (!m->waitAll) return;
  if (xnWtOn()) xnWtSignal(XN_WT_MEM_CHANGE, 0, &m->wt_moved);
  atomic_fetch_add_explicit(&m->moved, 1, memory_order_release);
  os_sync_wake_by_address_all(&m->moved, sizeof m->moved, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
static void wokenHold(Mem *m) { if (m->waitHold) woken(m); }
// ---- the host's side
static vm_prot_t host(int r) { return (r & MEM_R ? VM_PROT_READ : 0) | (r & MEM_W ? VM_PROT_WRITE : 0); }
static int rightsOf(uint8_t u) { return u & U_ON && !(u & MEM_GUARD) ? u & (MEM_R | MEM_W) : 0; }
_Static_assert(HOST == MEM_PHYS_PAGES, "mem.h: MEM_PHYS_PAGES");
// What part `part` of physical page p lacks, whichever owner took it. The touch hook's own books stay on `lacks` alone.
static uint32_t guardTook(const Guard *gd, uint32_t p, uint32_t part) {
  if (__builtin_expect(gd->took == NULL, 1)) return 0;
  const uint32_t b = __atomic_load_n(&gd->took[p], __ATOMIC_ACQUIRE) >> part;
  return b & 1u ? MEM_W : 0u;
}
static int guardAny(const Mem *m, uint32_t p) { return __builtin_expect(m->guard.took != NULL, 0) && m->guard.took[p]; }
static uint8_t lacking(const Mem *m, uint32_t p, uint32_t part) { return (uint8_t)(__atomic_load_n(&m->lacks[p * 4ull + part], __ATOMIC_ACQUIRE) | guardTook(&m->guard, p, part)); }
// What a host page may have: the least of its four units', less what the page lacks
static int least(Mem *m, uint32_t g, int part) {
  int r = MEM_R | MEM_W; for (int i = 0; i < 4; i++) r &= rightsOf(m->unit[g * 16ull + (unsigned)(part * 4 + i)]);
  if (m->cpu[g] && m->cpu[g] - 1 < HOST) {
    uint32_t pg = m->cpu[g] - 1;
    r &= ~lacking(m, pg, (uint32_t)part);
    if (__builtin_expect(m->decouple, 0) && demoteTrackAny(m, pg)) r &= ~MEM_W;
  }
  if (__builtin_expect(m->cap_quiesce, 0)) r &= ~MEM_W;
  if (__builtin_expect(m->watch != NULL, 0) && m->cpu[g] && m->cpu[g] - 1 < HOST && m->watch[(m->cpu[g] - 1) * 4ull + (unsigned)part]) r = 0; // watched: the first access is seen
  return r;
}
static int protAt(Mem *m, uint64_t hp) { return __atomic_load_n(&m->prot[hp / 4], __ATOMIC_RELAXED) >> (hp % 4 * 2) & 3; }
static void setProt(Mem *m, uint64_t hp, int r) { int s = (int)(hp % 4) * 2; __atomic_store_n(&m->prot[hp / 4], (uint8_t)((__atomic_load_n(&m->prot[hp / 4], __ATOMIC_RELAXED) & ~(3 << s)) | r << s), __ATOMIC_RELAXED); }
static int protectHost(uint64_t from, uint64_t count, int want) {   // the call, counted while xn_tm_cost.h is on; also without the lock
  const XnTmCost *c = xnTmCost(); const uint64_t t = c ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  const int e = mprotect((void *)(MEM_LO + from * HP), count * HP, host(want));
  if (c) c->call(MEM_LO + from * HP, count, want, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t);
  return e;
}
static void applyAt(Mem *m, uint32_t g, uint32_t n) { // host protection as the tables say, adjacent equal changes in one call
  uint64_t from = 0, end = (uint64_t)(g + n) * 4, count = 0; int want = 0;
  for (uint64_t hp = (uint64_t)g * 4; hp <= end; hp++) {
    int change = 0, r = 0; if (hp < end && m->cpu[hp / 4] && !(m->flags[hp / 4] & F_DEFER)) { r = least(m, (uint32_t)(hp / 4), (int)(hp % 4)); change = r != protAt(m, hp); }
#ifdef XN_GATE_TEST
    for (volatile int spin = 0; change && spin < 400; spin++) {}   // the time the call takes, where a test can meet it
#endif
    if (count && (!change || r != want)) {
      if (!__builtin_expect(m->test_no_host_vm, 0) && protectHost(from, count, want)) die("lost-backing");
      for (uint64_t k = from; k < from + count; k++) setProt(m, k, want);
      count = 0;
    }
    // A right that goes leaves the table before the call, one that comes enters it after: the table never says more than the page allows (faultAt sends a thread back on its word).
    if (change) { if (!count) from = hp, want = r; count++; setProt(m, hp, r & protAt(m, hp)); }
  }
}
static void apply(Mem *m, uint32_t g, uint32_t n) { shut(m); applyAt(m, g, n); }   // with the lock, and nobody else
// Beside others (outBegin, or the lock): the page locks of the run in rising order, then the rights as the tables say now.
static void applyOut(void *ctx, uint32_t g, uint32_t n) {
  Mem *m = ctx; uint64_t set = 0;
  if ((g + n - 1) / 8 - g / 8 >= PAGE_LOCKS - 1) set = ~0ull;
  else for (uint32_t k = g / 8; k <= (g + n - 1) / 8; k++) set |= 1ull << k % PAGE_LOCKS;
#if XN_GATE_FAULT == 7
  set = 0;
#endif
  for (uint64_t s = set; s; s &= s - 1) os_unfair_lock_lock_with_flags(&m->page_lock[__builtin_ctzll(s)].lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
  applyAt(m, g, n);
  for (uint64_t s = set; s; s &= s - 1) os_unfair_lock_unlock(&m->page_lock[__builtin_ctzll(s)].lock);
}
static int hide(uint32_t g, uint32_t n) { mach_vm_address_t a = addressOf(g); return !mach_vm_map(me(), &a, n * MEM_PAGE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE); }
static int alias(uint64_t va, const char *from, uint64_t bytes, int r) {
  mach_vm_address_t a = va; vm_prot_t cur = host(r), max = VM_PROT_READ | VM_PROT_WRITE;
  return !mach_vm_remap_new(me(), &a, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, me(), (mach_vm_address_t)from, FALSE, &cur, &max, VM_INHERIT_NONE) && a == va;
}
static int marked(Mem *m, uint32_t b) { return b < HOST && (memcmp(&m->lacks[b * 4ull], "\0\0\0", 4) || guardAny(m, b) || (m->watch && memcmp(&m->watch[b * 4ull], "\0\0\0", 4)) || (__builtin_expect(m->decouple, 0) && demoteTrackAny(m, b))); }
static void link_(Mem *m, uint32_t g, uint32_t b /* backing + 1, 0 = nothing */) {
  uint32_t old = m->cpu[g]; shut(m);
  if (old != b) {
    stamp(m, g);
    if (__builtin_expect(m->decouple, 0) && old && old - 1u < HOST &&
        demoteTrackHas(m, old - 1u, g)) {
      uint32_t op = old - 1u;
      uint8_t ds = atomic_load_explicit(&m->demote_state[op], memory_order_relaxed);
      // Cancel PENDING_UNMAP when CPU detaches a tracked granule; keep DEMOTE_UNMAPPED and DEMOTE_HOST
      // intact until GPU unmap (memGpuSubmit) or re-promotion clears them so sparse-unmapped state never orphans!
      if (ds == DEMOTE_PENDING_UNMAP) {
        demoteTrackClear(m, op);
        atomic_store_explicit(&m->demote_state[op], DEMOTE_NONE, memory_order_release);
      }
    }
  }
  if (old) { if (m->prev[g]) m->next[m->prev[g] - 1] = m->next[g]; else m->head[old - 1] = m->next[g]; if (m->next[g]) m->prev[m->next[g] - 1] = m->prev[g]; m->count.mapped_runs--; }
  m->cpu[g] = b; m->next[g] = m->prev[g] = 0;
  if (b) { uint32_t h = m->head[b - 1]; m->next[g] = h; if (h) m->prev[h - 1] = g + 1; m->head[b - 1] = g + 1; m->count.mapped_runs++; }
}
static int joins(const Mem *m, uint32_t a, uint32_t b) {
  if (!m->decouple) return b == a + 1 && (b - 1) % extPages(m);
  uint32_t p0 = a - 1u, p1 = b - 1u;
  if (p0 >= HOST || p1 >= HOST) return p0 >= HOST && p1 >= HOST && p1 == p0 + 1u && (p1 % extPages(m)) != 0u;
  uint32_t gs0 = atomic_load_explicit(&m->gpu_slot[p0], memory_order_relaxed);
  uint32_t gs1 = atomic_load_explicit(&m->gpu_slot[p1], memory_order_relaxed);
  if (gs0 == MEM_NONE && gs1 == MEM_NONE) return p1 == p0 + 1u && (p1 % HOST_CHUNK_PAGES) != 0u;
  if (gs0 != MEM_NONE && gs1 != MEM_NONE)
    return (gs0 >> MEM_SLAB_TILE_SHIFT) == (gs1 >> MEM_SLAB_TILE_SHIFT) &&
           (gs1 & MEM_SLAB_TILE_MASK) == (gs0 & MEM_SLAB_TILE_MASK) + 1u;
  return 0;
}
// Scattered backings at one run of addresses: put together aside and shown in one call, so that readers meet one change of the map, not hundreds
static int show(Mem *m, uint64_t va, const uint32_t *to, uint32_t n, uint32_t runs, int r) {
  if (runs == 1) return alias(va, owner(m, to[0] - 1), n * MEM_PAGE, r);
  mach_vm_address_t aside = 0; if (mach_vm_map(me(), &aside, n * MEM_PAGE, 0, VM_FLAGS_ANYWHERE, 0, 0, 0, VM_PROT_NONE, 3, VM_INHERIT_NONE)) return 0;
  int ok = 1; for (uint32_t i = 0, k; ok && i < n; i = k) { for (k = i + 1; k < n && joins(m, to[k - 1], to[k]); k++) {} ok = alias(aside + i * MEM_PAGE, owner(m, to[i] - 1), (k - i) * MEM_PAGE, r); }
  ok = ok && alias(va, (char *)aside, n * MEM_PAGE, r); mach_vm_deallocate(me(), aside, n * MEM_PAGE); return ok;
}
// The aliases of granules gs[i] become backings to[i] (+ 1; 0: nothing) with one right. The host first, run by run; the tables when all of
// it stands. Refused: what was changed goes back.
static int install(Mem *m, const uint32_t *gs, const uint32_t *to, uint32_t n, uint32_t rights) {
  uint32_t i = 0, k; int r = rightsOf((uint8_t)((rights & 15) | U_ON));
  if (__builtin_expect(m->cap_quiesce, 0)) r &= ~MEM_W;
  for (; i < n; i = k) {
    int mk = to[i] && marked(m, to[i] - 1); uint32_t runs = 1;
    for (k = i + 1; k < n && gs[k] == gs[k - 1] + 1 && !to[k] == !to[i] && (!to[k] || marked(m, to[k] - 1) == mk); k++) runs += to[k] && !joins(m, to[k - 1], to[k]);
    if (!to[i]) { uint32_t any = 0; for (uint32_t j = i; j < k; j++) any |= m->cpu[gs[j]]; if (any && !hide(gs[i], k - i)) break; }
    else if (!show(m, addressOf(gs[i]), &to[i], k - i, runs, mk ? 0 : r)) break;
  }
  if (i < n) {
    k = i + 1; while (k < n && gs[k] == gs[k - 1] + 1) k++; // the run that failed may have gone part of the way
    for (uint32_t j = 0; j < k; j++) {
      uint32_t g = gs[j], b = m->cpu[g]; if (b ? !alias(addressOf(g), owner(m, b - 1), MEM_PAGE, 0) : !hide(g, 1)) die("lost-backing");
      m->prot[g] = 0; apply(m, g, 1);
    }
    return 0;
  }
  for (i = 0; i < n; i++) {
    uint32_t g = gs[i]; link_(m, g, to[i]); m->prot[g] = 0; memset(&m->unit[g * 16ull], to[i] ? (int)((rights & 15) | U_ON) : 0, 16); m->attr[g] = to[i] ? (uint16_t)(rights & ~15u) : 0;
    if (to[i]) for (int p = 0; p < 4; p++) setProt(m, g * 4ull + (unsigned)p, marked(m, to[i] - 1) ? 0 : r);
  }
  for (i = 0; i < n; i++) if (to[i] && marked(m, to[i] - 1)) apply(m, gs[i], 1);
  return 1;
}
// ---- single-owner class-partitioned MTLResidencySet backend for XnLedger
// Opaque inside MemResCtx: bucket 0 (STATIC) holds guest placement heaps & sparse windows (zero steady-state
// commits); bucket 1 (DYNAMIC) holds textures, PSOs, rings, RT, MetalFX & drawables.
typedef struct {
  int detached;
  id<MTLResidencySet> rset[XN_LEDGER_BUCKET_COUNT];
  NSMutableArray *pendingRelease[XN_LEDGER_BUCKET_COUNT]; // retains removed allocations strictly through bucket residency sync, released after unlock
} MemResCtx;
static void res_add(void *ctx, uint32_t bucket, const void *alloc) {
  MemResCtx *rc = (MemResCtx *)ctx;
  if (bucket < XN_LEDGER_BUCKET_COUNT && rc->rset[bucket]) [rc->rset[bucket] addAllocation:(id<MTLAllocation>)alloc];
}
static void res_remove(void *ctx, uint32_t bucket, const void *alloc) {
  MemResCtx *rc = (MemResCtx *)ctx;
  if (bucket >= XN_LEDGER_BUCKET_COUNT || !rc->rset[bucket]) return;
  if (rc->pendingRelease[bucket] && alloc) [rc->pendingRelease[bucket] addObject:(id)alloc];
  [rc->rset[bucket] removeAllocation:(id<MTLAllocation>)alloc];
}
// the ledger retains the set under its lock and makes the request after the unlock (XnLedgerResidencyOps), so adds,
// removes and commits on other threads never sit behind a driver re-wire. The retain keeps the set alive meanwhile.
static void *res_request_retain(void *ctx, uint32_t bucket) {
  MemResCtx *rc = (MemResCtx *)ctx;
  return bucket < XN_LEDGER_BUCKET_COUNT ? (void *)[rc->rset[bucket] retain] : NULL;
}
static void res_request_release(void *handle) {
  id<MTLResidencySet> set = (id<MTLResidencySet>)handle;
  @autoreleasepool { [set requestResidency]; }
  [set release];
}
static void res_commit(void *ctx, uint32_t bucket) {
  MemResCtx *rc = (MemResCtx *)ctx;
  if (bucket >= XN_LEDGER_BUCKET_COUNT || !rc->rset[bucket]) return;
  [rc->rset[bucket] commit];
}
static void *res_detach_retired(void *ctx, uint32_t bucket) {
  MemResCtx *rc = (MemResCtx *)ctx;
  if (bucket >= XN_LEDGER_BUCKET_COUNT || !rc->pendingRelease[bucket] || rc->pendingRelease[bucket].count == 0) return NULL;
  NSMutableArray *old = rc->pendingRelease[bucket];
  rc->pendingRelease[bucket] = [[NSMutableArray alloc] init];
  return (void *)old;
}
// Release removed allocations off the commit thread, after the residency commit and ledger unlock.
// Drain the release queue before destroying the residency sets.
static XnRelease g_res_rel;
static int g_res_rel_async = -1;
static _Thread_local int g_in_res_rel_worker;
static void res_let_go(void *arr) {
  g_in_res_rel_worker = 1;
  @autoreleasepool { [(NSMutableArray *)arr release]; }
  g_in_res_rel_worker = 0;
}
static void res_rel_init(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    g_res_rel_async = xnReleaseInit(&g_res_rel, res_let_go);
  });
}
static void res_release_retired(void *retired) {
  if (!retired) return;
  res_rel_init();
  NSMutableArray *arr = (NSMutableArray *)retired;
  if (!g_res_rel_async) { [arr release]; return; }
  uint64_t bytes = 0;
  for (id<MTLAllocation> a in arr) {   // what lies in a heap or on a buffer has no memory of its own
    const BOOL lies = ([(id)a respondsToSelector:@selector(heap)] && [(id<MTLResource>)a heap]) || ([(id)a respondsToSelector:@selector(buffer)] && [(id<MTLTexture>)a buffer]);
    if (!lies) bytes += (uint64_t)a.allocatedSize;
  }
  xnReleasePut(&g_res_rel, arr, (uint64_t)arr.count, bytes);
}
void memLedgerReleaseQuiesce(void) {
  if (g_in_res_rel_worker) return;
  res_rel_init();
  if (g_res_rel_async) xnReleaseWait(&g_res_rel);
}
int memLedgerReleaseStats(XnReleaseStats *out) {
  res_rel_init();
  *out = g_res_rel_async ? xnReleaseStatsGet(&g_res_rel) : (XnReleaseStats){0};
  return g_res_rel_async;
}
static void res_destroy(void *ctx) {
  MemResCtx *rc = (MemResCtx *)ctx;
  if (!rc) return;
  memLedgerReleaseQuiesce();   // every async release handed over so far has run
  for (uint32_t i = 0; i < XN_LEDGER_BUCKET_COUNT; i++) {
    [rc->pendingRelease[i] release];
    [rc->rset[i] release];
  }
  free(rc);
}

// ---- create
static MTLHeapDescriptor *heapOf(uint32_t pages) {
  MTLHeapDescriptor *d = [[MTLHeapDescriptor new] autorelease]; d.type = MTLHeapTypePlacement; d.storageMode = MTLStorageModeShared; d.hazardTrackingMode = MTLHazardTrackingModeUntracked; d.size = (NSUInteger)pages * MEM_PAGE; d.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64; return d;
}
static void freeAll(Mem *m) {
  if (m->ledger && xnLedgerIsPinned(m->ledger)) {
    fprintf(stderr, "[RED] mem: memDestroy pinning Mem, sparse buffers, and XnLedger/MTLResidencySets resident after GPU teardown timeout!\n");
    return;
  }
  if (m->flags) { munmap(m->flags, GRAINS); munmap(m->prot, GRAINS); munmap(m->unit, GRAINS * 16ull); munmap(m->attr, GRAINS * 2ull); munmap(m->cpu, GRAINS * 4ull); munmap(m->gpu, GRAINS * 4ull); munmap(m->next, GRAINS * 4ull); munmap(m->prev, GRAINS * 4ull); }
  if (m->deferAt) munmap(m->deferAt, GRAINS * sizeof *m->deferAt);
  if (m->grainGen) munmap(m->grainGen, GRAINS * 8ull);
  if (m->lin.pin) munmap(m->lin.pin, HOST * 4ull);
  if (m->lin.zombie) munmap(m->lin.zombie, HOST);
  for (uint32_t i = 0; i < m->lin.nrel; i++) [(id)m->lin.rel[i].buffer release]; // never retired (failed GPU)
  free(m->lin.rel);
  if (m->watch) munmap(m->watch, HOST * 4ull);
  if (m->guard.took) munmap(m->guard.took, HOST);
  if (m->taken) { munmap(m->taken, POOL); munmap(m->dirty, POOL); munmap(m->head, POOL * 4ull); munmap(m->lacks, HOST * 4ull); munmap(m->rev, HOST * 16ull); munmap(m->pageAttr, HOST * 2ull); munmap(m->refs, HOST * 4ull); munmap(m->moving, HOST * 4ull); munmap(m->queued, HOST * 4ull); munmap(m->hist, HOST * 4ull); munmap(m->deferPin, HOST * 4ull); munmap(m->since, HOST * 8ull); munmap(m->editAt, HOST * 8ull); }
  for (DeferOp *d = m->deferHead, *nx; d; d = nx) { nx = d->next; free(d); }
  for (Edit *u = m->unlandedHead, *nx; u; u = nx) { nx = u->next; free(u); }
  m->unlandedHead = m->unlandedTail = NULL;
  if (m->ext) munmap(m->ext, EXTENTS_MAX * sizeof *m->ext);
  if (m->host_chunks) {
    for (uint32_t c = 0; c < HOST_CHUNKS_MAX; c++)
      if (m->host_chunks[c]) munmap(m->host_chunks[c], (size_t)HOST_CHUNK_PAGES * MEM_PAGE);
    munmap(m->host_chunks, HOST_CHUNKS_MAX * sizeof *m->host_chunks);
  }
  if (m->gpu_slot) munmap(m->gpu_slot, HOST * sizeof *m->gpu_slot);
  if (m->page_pins) munmap(m->page_pins, HOST * sizeof *m->page_pins);
  if (m->demoted_gpu) munmap(m->demoted_gpu, HOST * sizeof *m->demoted_gpu);
  if (m->gpu_head) munmap(m->gpu_head, HOST * sizeof *m->gpu_head);
  if (m->gpu_next) munmap(m->gpu_next, GRAINS * sizeof *m->gpu_next);
  if (m->gpu_prev) munmap(m->gpu_prev, GRAINS * sizeof *m->gpu_prev);
  if (m->demote_state) munmap(m->demote_state, HOST * sizeof *m->demote_state);
  free(m->demote_q);
  free(m->promote_q);
  memSlabPoolDestroy(&m->slab_pool);
  if (m->scratch) munmap(m->scratch, HANDS * 2 * HP);
  for (int i = 0; i < SLOTS; i++) [m->window[i] release];
  [m->zero release]; [m->dead release]; [m->nowhere release]; [m->steer release];
  if (m->ledger) { if (m->detached) xnLedgerResidencyReport(m->ledger, "destroy"); xnLedgerDestroy(m->ledger); m->ledger = NULL; memset(m->resSet, 0, sizeof m->resSet); }
  [m->pageQ release]; [m->pageEvent release]; [m->pageDone release]; [m->event release]; [m->turn release]; [m->row[0].event release]; [m->row[1].event release]; [m->device release]; free(m->reach); free(m);
}
static uint64_t base(Mem *m, uint32_t s) { return s * m->own * STEP; }
static uint32_t slot(Mem *m, uint64_t va) { return (uint32_t)(va / STEP / m->own); }
// Create sparse windows on demand under the lock because the driver shares a limited address pool across processes.
// Include the preceding window because its last step overlaps this slot.
// Steer entries and window_gpu are written before the caller publishes F_RES (release), which lock-free readers check first.
static int opened(Mem *m, uint64_t va, uint64_t bytes) {
  uint32_t s0 = slot(m, va), s1 = slot(m, va + bytes - 1); if (s0 > slot(m, MEM_LO)) s0--;
  int grew = 0;
  for (uint32_t s = s0; s <= s1; s++) {
    if (m->window[s]) continue;
    id<MTLBuffer> w = [m->device newBufferWithLength:(m->own + 1) * STEP options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked placementSparsePageSize:MTLSparsePageSize64];
    if (!w || w.sparseBufferTier < MTLBufferSparseTier1) {
      [w release];
      fprintf(stderr, "[RED] mem: no GPU address space for window %u (%u open); the driver's sparse pool is exhausted (a reboot returns what dead processes kept)\n", s, m->windows);
      if (grew) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
      return 0;
    }
    m->window[s] = w; m->window_gpu[s] = w.gpuAddress; m->windows++;
    xnLedgerAddMtl(m->ledger, w, XN_LEDGER_GUEST_EXTENT, 0, (uintptr_t)m);
    grew = 1;
    uint64_t *st = (uint64_t *)m->steer.contents;
    for (uint64_t gib = base(m, s) >> 30; gib < (base(m, s) + m->own * STEP) >> 30 && gib < 1024; gib++)
      if ((gib << 30) >= MEM_LO && (gib << 30) < MEM_HI) __atomic_store_n(&st[gib], w.gpuAddress - base(m, s), __ATOMIC_RELEASE);
    // Each window can succeed independently, including before a later failure.
    atomic_fetch_add_explicit(&m->windowGeneration, 1, memory_order_release);
  }
  if (grew) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
  return 1;
}
// ---- Pure-C GPU slab pool core (zero Metal calls; unit-tested CPU-only) + Metal callbacks
static int slabFindFreeRun(const MemSlab *sl, uint32_t run_len, uint32_t *tile_out) {
  if (!sl || !sl->base || !run_len || run_len > sl->cap_pages || sl->cap_pages - sl->gpu_refs < run_len) return 0;
  uint32_t run = 0u, start = 0u;
  for (uint32_t w = 0u; w < MEM_SLAB_WORDS; w++) {
    const uint32_t base_t = w * 64u;
    if (base_t >= sl->cap_pages) break;
    const uint32_t lim = sl->cap_pages - base_t < 64u ? (sl->cap_pages - base_t) : 64u;
    uint64_t bits = sl->used_bits[w];
    if (bits == 0ull && lim == 64u) {
      if (!run) start = base_t;
      run += 64u;
      if (run >= run_len) { *tile_out = start; return 1; }
      continue;
    }
    if (bits == ~0ull) { run = 0u; continue; }
    for (uint32_t b = 0u; b < lim; b++) {
      if (!(bits & (1ull << b))) {
        if (!run) start = base_t + b;
        if (++run >= run_len) { *tile_out = start; return 1; }
      } else {
        run = 0u;
      }
    }
  }
  return 0;
}
static void slabMarkBits(MemSlab *sl, uint32_t tile0, uint32_t run_len, int set) {
  for (uint32_t i = 0u; i < run_len; i++) {
    uint32_t t = tile0 + i;
    if (set) sl->used_bits[t >> 6] |= (1ull << (t & 63u));
    else sl->used_bits[t >> 6] &= ~(1ull << (t & 63u));
  }
}
int memSlabPoolInit(MemSlabPool *pool, uint32_t max_slabs, uint32_t default_pages,
                    int (*create_slab)(void *, uint32_t, uint32_t, void **, void **, char **),
                    void (*destroy_slab)(void *, uint32_t, MemSlab *), void *cb_ctx) {
  if (!pool || !max_slabs || max_slabs > MEM_SLAB_MAX_SLABS || !default_pages || default_pages > MEM_SLAB_MAX_PAGES || !create_slab)
    return 0;
  memset(pool, 0, sizeof *pool);
  pool->slabs = (MemSlab *)table((size_t)max_slabs * sizeof *pool->slabs);
  if (!pool->slabs) return 0;
  pool->max_slabs = max_slabs;
  pool->default_pages = default_pages;
  pool->create_slab = create_slab;
  pool->destroy_slab = destroy_slab;
  pool->cb_ctx = cb_ctx;
  return 1;
}
void memSlabPoolDestroy(MemSlabPool *pool) {
  if (!pool || !pool->slabs) return;
  if (pool->destroy_slab) {
    for (uint32_t s = 0u; s < pool->high_slab; s++) {
      if (pool->slabs[s].base) {
        pool->destroy_slab(pool->cb_ctx, s, &pool->slabs[s]);
        memset(&pool->slabs[s], 0, sizeof pool->slabs[s]);
      }
    }
  }
  munmap(pool->slabs, (size_t)pool->max_slabs * sizeof *pool->slabs);
  memset(pool, 0, sizeof *pool);
}
static uint32_t slabCapForRun(uint32_t default_pages, uint32_t run_len) {
  if (run_len <= default_pages) return default_pages;
  uint32_t cap = default_pages;
  while (cap < run_len && cap < MEM_SLAB_MAX_PAGES) cap <<= 1;
  if (cap > MEM_SLAB_MAX_PAGES) cap = MEM_SLAB_MAX_PAGES;
  return cap;
}
uint32_t memSlabChunkLen(uint32_t default_pages, uint32_t contig_max_pages, uint32_t run_len, int is_contiguous) {
  if (!default_pages) default_pages = 16u;
  if (default_pages > MEM_SLAB_MAX_PAGES) default_pages = MEM_SLAB_MAX_PAGES;
  if (contig_max_pages < default_pages) contig_max_pages = default_pages;
  if (contig_max_pages > MEM_SLAB_MAX_PAGES) contig_max_pages = MEM_SLAB_MAX_PAGES;
  if (!run_len) return 0u;
  // Single contiguous SharedLinear-eligible run (<= contig_max_pages, default 16 MiB) stays in one slab;
  // bulk pool commits/maps (> contig_max_pages) and scattered mappings split into default_pages (1 MiB) slabs!
  if (is_contiguous && run_len <= contig_max_pages) return run_len;
  return run_len < default_pages ? run_len : default_pages;
}
int memSlabPoolAllocRun(MemSlabPool *pool, uint32_t run_len, uint32_t *slab_out, uint32_t *tile_out) {
  if (!pool || !pool->slabs || !run_len || run_len > MEM_SLAB_MAX_PAGES || !slab_out || !tile_out) return 0;
  const uint32_t want_cap = slabCapForRun(pool->default_pages, run_len);
  // Pass 1: reuse existing live slab of exact matching size class (strict size-class isolation).
  for (uint32_t s = 0u; s < pool->high_slab; s++) {
    MemSlab *sl = &pool->slabs[s];
    if (!sl->base) continue;
    if (sl->cap_pages != want_cap) continue;
    uint32_t t0 = 0u;
    if (slabFindFreeRun(sl, run_len, &t0)) {
      slabMarkBits(sl, t0, run_len, 1);
      sl->gpu_refs += run_len;
      *slab_out = s;
      *tile_out = t0;
      return 1;
    }
  }
  // Pass 2: allocate a new slab of size want_cap.
  uint32_t free_s = pool->max_slabs;
  for (uint32_t s = 0u; s < pool->max_slabs; s++) {
    if (!pool->slabs[s].base) { free_s = s; break; }
  }
  if (free_s == pool->max_slabs) return 0;
  void *heap = NULL, *dense = NULL;
  char *base = NULL;
  if (!pool->create_slab(pool->cb_ctx, free_s, want_cap, &heap, &dense, &base) || !base) return 0;
  MemSlab *sl = &pool->slabs[free_s];
  memset(sl, 0, sizeof *sl);
  sl->heap = heap;
  sl->dense = dense;
  __atomic_store_n(&sl->base, base, __ATOMIC_RELEASE);
  sl->cap_pages = want_cap;
  sl->gpu_refs = run_len;
  atomic_init(&sl->pins, 0u);
  slabMarkBits(sl, 0u, run_len, 1);
  if (free_s + 1u > pool->high_slab) pool->high_slab = free_s + 1u;
  pool->slabs_live++;
  if (pool->slabs_live > pool->slabs_peak) pool->slabs_peak = pool->slabs_live;
  pool->bytes_live += (uint64_t)want_cap * MEM_PAGE;
  if (pool->bytes_live > pool->bytes_peak) pool->bytes_peak = pool->bytes_live;
  pool->slabs_created++;
  *slab_out = free_s;
  *tile_out = 0u;
  return 1;
}
int memSlabPoolFreeSlot(MemSlabPool *pool, uint32_t gpu_slot) {
  if (!pool || !pool->slabs || gpu_slot == MEM_NONE) return 0;
  uint32_t s = gpu_slot >> MEM_SLAB_TILE_SHIFT;
  uint32_t t = gpu_slot & MEM_SLAB_TILE_MASK;
  if (s >= pool->max_slabs) return 0;
  MemSlab *sl = &pool->slabs[s];
  if (!sl->base || t >= sl->cap_pages) return 0;
  if (sl->used_bits[t >> 6] & (1ull << (t & 63u))) {
    sl->used_bits[t >> 6] &= ~(1ull << (t & 63u));
    if (sl->gpu_refs) sl->gpu_refs--;
  }
  return sl->gpu_refs == 0u;
}
int memSlabPoolCanReap(const MemSlab *slab, int past_edit) {
  if (!slab || !slab->base) return 0;
  return slab->gpu_refs == 0u && atomic_load_explicit(&slab->pins, memory_order_acquire) == 0u && past_edit != 0;
}
uint32_t memSlabPoolReap(MemSlabPool *pool, int (*is_past)(void *ctx, uint64_t edit), void *past_ctx) {
  if (!pool || !pool->slabs) return 0u;
  uint32_t reclaimed = 0u;
  for (uint32_t s = 0u; s < pool->high_slab; s++) {
    MemSlab *sl = &pool->slabs[s];
    if (!sl->base || sl->gpu_refs != 0u) continue;
    int ok_past = is_past ? is_past(past_ctx, sl->edit) : 1;
    if (!memSlabPoolCanReap(sl, ok_past)) continue;
    uint64_t bytes = (uint64_t)sl->cap_pages * MEM_PAGE;
    __atomic_store_n(&sl->base, NULL, __ATOMIC_RELEASE);
    if (pool->destroy_slab) pool->destroy_slab(pool->cb_ctx, s, sl);
    memset(sl, 0, sizeof *sl);
    if (pool->slabs_live) pool->slabs_live--;
    if (pool->bytes_live >= bytes) pool->bytes_live -= bytes; else pool->bytes_live = 0u;
    pool->slabs_reclaimed++;
    reclaimed++;
  }
  while (pool->high_slab > 0u && !pool->slabs[pool->high_slab - 1u].base) pool->high_slab--;
  return reclaimed;
}
int memMigrateAliasesHost(void *dst_page, const void *src_page, const uint64_t *alias_vas,
                          const uint8_t *part_rights4, uint32_t n_aliases) {
  if (!dst_page || !src_page) return 0;
  if (n_aliases && (!alias_vas || !part_rights4)) return 0;
  // Step 1: Revoke write permission on every writable alias (keeping PROT_READ intact: zero read faults!).
  for (uint32_t i = 0u; i < n_aliases; i++) {
    const uint8_t *pr = &part_rights4[i * 4u];
    int any_w = (pr[0] | pr[1] | pr[2] | pr[3]) & MEM_W;
    if (!any_w) continue;
    int all_r = (pr[0] & MEM_R) && (pr[1] & MEM_R) && (pr[2] & MEM_R) && (pr[3] & MEM_R);
    if (all_r) {
      if (mprotect((void *)(uintptr_t)alias_vas[i], MEM_PAGE, PROT_READ)) return 0;
    } else {
      for (uint32_t p = 0u; p < 4u; p++) {
        if (pr[p] & MEM_W) {
          if (mprotect((void *)(uintptr_t)(alias_vas[i] + p * HP), HP, host(pr[p] & ~MEM_W))) return 0;
        }
      }
    }
  }
  // Step 2: Exact 64 KiB lossless copy while source is immutable.
  memcpy(dst_page, src_page, MEM_PAGE);
  // Step 3: Atomically remap every alias to dst_page with its exact target protection.
  for (uint32_t i = 0u; i < n_aliases; i++) {
    const uint8_t *pr = &part_rights4[i * 4u];
    int r0 = pr[0] & (MEM_R | MEM_W);
    int same = ((pr[1] & (MEM_R | MEM_W)) == r0) && ((pr[2] & (MEM_R | MEM_W)) == r0) && ((pr[3] & (MEM_R | MEM_W)) == r0);
    if (same) {
      if (!alias(alias_vas[i], (const char *)dst_page, MEM_PAGE, r0)) return 0;
    } else {
      if (!alias(alias_vas[i], (const char *)dst_page, MEM_PAGE, 0)) return 0;
      for (uint32_t p = 0u; p < 4u; p++) {
        int rp = pr[p] & (MEM_R | MEM_W);
        if (rp && mprotect((void *)(uintptr_t)(alias_vas[i] + p * HP), HP, host(rp))) return 0;
      }
    }
  }
  return 1;
}
static int mtlSlabCreate(void *ctx, uint32_t slab_idx, uint32_t cap_pages,
                         void **heap_out, void **dense_out, char **base_out) { @autoreleasepool {
  (void)slab_idx;
  Mem *m = (Mem *)ctx;
  const uint64_t bytes = (uint64_t)cap_pages * MEM_PAGE;
  id<MTLHeap> h = [m->device newHeapWithDescriptor:heapOf(cap_pages)];
  id<MTLBuffer> d = [h newBufferWithLength:(NSUInteger)bytes options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked offset:0];
  char *base = d.contents;
  if (!base || (uint64_t)base % HP) {
    [d release]; [h release];
    return 0;
  }
  xnLedgerTrackMtl(m->ledger, h, XN_LEDGER_GUEST_EXTENT, bytes, (uintptr_t)m);
  m->count.wired_bytes += bytes;
  *heap_out = (void *)h;
  *dense_out = (void *)d;
  *base_out = base;
  return 1;
} }
static void mtlSlabDestroy(void *ctx, uint32_t slab_idx, MemSlab *sl) { @autoreleasepool {
  (void)slab_idx;
  Mem *m = (Mem *)ctx;
  uint64_t bytes = (uint64_t)sl->cap_pages * MEM_PAGE;
  [(id<MTLBuffer>)sl->dense release];
  [(id<MTLHeap>)sl->heap release];
  if (m->count.wired_bytes >= bytes) m->count.wired_bytes -= bytes; else m->count.wired_bytes = 0u;
} }
Mem *memCreate(void *deviceHandle, MemErr *why) {
  return memCreateWithResidency(deviceHandle, why, 0);
}
int memGpuResidencyDetached(const Mem *m) { return m && m->detached; }
int memGpuResidencyOnQueues(const Mem *m) { return m && (!m->detached || m->resid_attach); }
int memResidAttachWanted(void) { const char *s = getenv("XNATIVE_RESID_ATTACH"); return s && *s && atoi(s) != 0; }
Mem *memCreateWithResidency(void *deviceHandle, MemErr *why, int detached) { @autoreleasepool {
  id<MTLDevice> d = (id<MTLDevice>)deviceHandle; *why = MEM_FULL; uint64_t steps = d.maxBufferLength / STEP;
  if (!d || ![d supportsFamily:MTLGPUFamilyMetal4] || !d.supportsPlacementSparse || steps < 2 || [d sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64] != MEM_PAGE) return NULL;
  Mem *m = calloc(1, sizeof *m); if (!m) return NULL;
  m->lock = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
  atomic_init(&m->moved, 0);
  m->device = [d retain]; m->own = (uint32_t)steps - 1; m->low = 1;
  int ok = 1; // the tables are address space until something lies there
#define T_(p, n) ok &= (m->p = table(n)) != NULL
  T_(flags, GRAINS); T_(prot, GRAINS); T_(unit, GRAINS * 16ull); T_(attr, GRAINS * 2ull); T_(cpu, GRAINS * 4ull); T_(gpu, GRAINS * 4ull); T_(next, GRAINS * 4ull); T_(prev, GRAINS * 4ull); T_(deferAt, GRAINS * sizeof *m->deferAt);
  T_(taken, POOL); T_(dirty, POOL); T_(head, POOL * 4ull); T_(lacks, HOST * 4ull); T_(rev, HOST * 16ull); T_(pageAttr, HOST * 2ull); T_(refs, HOST * 4ull); T_(moving, HOST * 4ull); T_(queued, HOST * 4ull); T_(hist, HOST * 4ull); T_(deferPin, HOST * 4ull); T_(since, HOST * 8ull); T_(editAt, HOST * 8ull);
  T_(ext, EXTENTS_MAX * sizeof *m->ext); T_(scratch, HANDS * 2 * HP);
  T_(grainGen, GRAINS * 8ull); T_(lin.pin, HOST * 4ull); T_(lin.zombie, HOST);
#undef T_
  m->lin.phys_pages = HOST;
  m->ext_pages = EXT_DEFAULT;
  // XNATIVE_MEM_DECOUPLE selects separate host and GPU backing.
  // Slabs of 1 MiB = 16 pages; single contiguous SharedLinear-eligible
  // runs <= contig_max (16 MiB = 256 pages) get a single slab; bulk runs > contig_max and scattered pages split into slab_default_pages!
  const char *dec_env = getenv("XNATIVE_MEM_DECOUPLE");
  m->decouple = (dec_env && dec_env[0]) ? (atoi(dec_env) != 0) : 0;
  m->slab_default_pages = 16u;
  m->slab_contig_max_pages = 256u;
  if (m->decouple) {
    ok &= (m->host_chunks = table(HOST_CHUNKS_MAX * sizeof *m->host_chunks)) != NULL;
    ok &= (m->gpu_slot = table(HOST * sizeof *m->gpu_slot)) != NULL;
    ok &= (m->page_pins = table(HOST * sizeof *m->page_pins)) != NULL;
    ok &= (m->demoted_gpu = table(HOST * sizeof *m->demoted_gpu)) != NULL;
    ok &= (m->gpu_head = table(HOST * sizeof *m->gpu_head)) != NULL;
    ok &= (m->gpu_next = table(GRAINS * sizeof *m->gpu_next)) != NULL;
    ok &= (m->gpu_prev = table(GRAINS * sizeof *m->gpu_prev)) != NULL;
    ok &= (m->demote_state = table(HOST * sizeof *m->demote_state)) != NULL;
    if (ok) {
      // Zero is a valid GPU slot, so initialize every unused entry to MEM_NONE.
      memset(m->gpu_slot, 0xff, HOST * sizeof *m->gpu_slot);
    }
  }
  if (!ok) { free(m); return NULL; } // what could be mapped stays: the process has no memory
  MemResCtx *rctx = (MemResCtx *)calloc(1, sizeof *rctx);
  if (rctx) {
    m->detached = rctx->detached = detached != 0;
    m->resid_attach = m->detached && memResidAttachWanted();
    int r_ok = 1;
    for (uint32_t i = 0; i < XN_LEDGER_BUCKET_COUNT; i++) {
      rctx->rset[i] = [d newResidencySetWithDescriptor:[[MTLResidencySetDescriptor new] autorelease] error:nil];
      rctx->pendingRelease[i] = [[NSMutableArray alloc] init];
      if (!rctx->rset[i] || !rctx->pendingRelease[i]) r_ok = 0;
    }
    if (r_ok) {
      XnLedgerBackend be = { rctx, res_add, res_remove, res_commit, NULL, res_destroy, res_detach_retired, res_release_retired };
      m->ledger = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
      // In detached mode a commit that carried adds requests its set.
      const XnLedgerResidencyOps rops = { res_request_retain, res_request_release, rctx->detached };
      xnLedgerSetResidencyOps(m->ledger, &rops);
      if (rctx->detached)
        fprintf(stderr, "[RESID] detached: request on commit on (commits with adds only)\n");
      // the completion
      // queue's post-drop xnLedgerFlushRemovals (t_flush_retired, over budget = always) becomes a non-blocking
      // trylock + batch-threshold flush instead of a residency-set commit per execFinish.
      if (m->ledger) xnLedgerSetRemovePacing(m->ledger, XN_PACE_LEDGER_REMOVE_COUNT, XN_PACE_LEDGER_REMOVE_BYTES);
    }
    if (m->ledger) {
      for (uint32_t i = 0; i < XN_LEDGER_BUCKET_COUNT; i++) m->resSet[i] = rctx->rset[i];
    } else {
      res_destroy(rctx);
    }
  }
  m->event = [d newSharedEvent]; m->turn = [d newSharedEvent]; for (int k = 0; k < 2; k++) m->row[k].event = [d newSharedEvent];
  ok = (m->ledger != NULL) && m->event && m->turn && m->row[0].event && m->row[1].event;
  if (ok && m->decouple) {
    ok = memSlabPoolInit(&m->slab_pool, MEM_SLAB_MAX_SLABS, m->slab_default_pages, mtlSlabCreate, mtlSlabDestroy, m);
    if (ok) {
      fprintf(stderr, "[MEM_DECOUPLE] enabled: slab_default=%uMiB (%u pages), contig_max=%uMiB (%u pages), max_slabs=%u\n",
              (unsigned)((uint64_t)m->slab_default_pages * MEM_PAGE >> 20), m->slab_default_pages,
              (unsigned)((uint64_t)m->slab_contig_max_pages * MEM_PAGE >> 20), m->slab_contig_max_pages,
              MEM_SLAB_MAX_SLABS);
    }
  }
  ok = ok && slot(m, MEM_HI - 1) < SLOTS; // windows are made by memReserve when an address first needs one (opened)
  // The table of memGpuTable: a GiB of title addresses leads into the window that owns it, which reaches 2 GiB past its last one; every
  // other into a sparse buffer of which every page shows one page of zeros (zeroed in memCreate, mapped at the first submission): a
  // store there is found by memZeroClean. Unmapped pages of a window read zero and lose stores, which nothing finds.
  ok = ok && (m->nowhere = [d newBufferWithLength:2ull << 30 options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked placementSparsePageSize:MTLSparsePageSize64]) && (m->steer = [d newBufferWithLength:8192 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked]);
  for (uint64_t i = 0; ok && i < 1024; i++) { uint64_t va = i << 30; ((uint64_t *)m->steer.contents)[i] = m->nowhere.gpuAddress - va; } // opened points a GiB at its window
  MTLHeapDescriptor *h = heapOf(EXT_MIN); ok = ok && (m->dead = [d newHeapWithDescriptor:h]) && (m->zero = [m->dead newBufferWithLength:MEM_PAGE options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked offset:ZERO * MEM_PAGE]);
  if (!ok) { freeAll(m); return NULL; }
  memset(m->zero.contents, 0, MEM_PAGE);
  xnLedgerAddMtl(m->ledger, m->dead, XN_LEDGER_GUEST_EXTENT, (uint64_t)EXT_MIN * MEM_PAGE, (uintptr_t)m);
  xnLedgerAddMtl(m->ledger, m->nowhere, XN_LEDGER_GUEST_EXTENT, 0, (uintptr_t)m);
  xnLedgerAddMtl(m->ledger, m->steer, XN_LEDGER_GUEST_EXTENT, XN_LEDGER_AUTO_BYTES, (uintptr_t)m);
  xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
  mach_vm_address_t at = MEM_LO; if (mach_vm_map(me(), &at, MEM_HI - MEM_LO, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE)) die("foreign-overlap");
  *why = MEM_OK; return m;
} }
// ---- tickets
static int unfinished(Mem *m, uint64_t a, uint64_t b, uint64_t *which) { *which = a > m->low ? a : m->low; return *which <= b && *which <= m->committed; }
static void forget(Mem *m, uint32_t p) { // the page's past that has ended
  uint64_t t; for (uint32_t *at = &m->hist[p]; *at;) { Reach *r = &m->reach[*at - 1]; if (unfinished(m, r->from, r->to, &t)) { at = &r->next; continue; } uint32_t i = *at; *at = r->next; r->next = m->reachFree; m->reachFree = i; }
}
static int reached(Mem *m, uint32_t p, uint64_t *t) {
  if (m->refs[p] && unfinished(m, m->since[p], m->committed, t)) return 1;
  forget(m, p); return m->hist[p] && unfinished(m, m->reach[m->hist[p] - 1].from, m->reach[m->hist[p] - 1].to, t);
}
static void enter(Mem *m, Change *c, const uint32_t *pages, uint32_t n) { *c = (Change){m->changes, pages, n}; m->changes = c; for (uint32_t i = 0; i < n; i++) m->moving[pages[i]]++; }
static void leave(Mem *m, Change *c) { Change **at = &m->changes; while (*at != c) at = &(*at)->next; *at = c->next; for (uint32_t i = 0; i < c->n; i++) m->moving[c->pages[i]]--; woken(m); }
// Until no unfinished ticket reaches them: which ones is asked again after every end, and no new one starts. Then the edits that brought or
// took them: one runs between two tickets, so the end of the last ticket that had the page does not say that its unmap is over.
static void settle(Mem *m, const Change *c, uint32_t tag) {
  int counted = 0; uint64_t t, t0 = 0; for (uint32_t i = 0; i < c->n;) {
    if (reached(m, c->pages[i], &t)) { if (!counted++) { m->count.waits++; t0 = xnProfNowNs(); } if (t > m->count.wait_ticket_max) m->count.wait_ticket_max = t; waitMoved(m); i = 0; continue; }
    uint64_t v = m->editAt[c->pages[i]]; if (v && m->event.signaledValue < v) { if (!t0) t0 = xnProfNowNs(); unlock(m); [m->event waitUntilSignaledValue:v timeoutMS:100]; lock(m); i = 0; } else i++;
  }
  if (t0) xnProfAddMemSettleTag(xnProfNowNs() - t0, tag);
}
// ---- deferred hide/show (revokes CPU PTEs immediately via mprotect; defers mach_vm_map(NONE) / mach_vm_remap_new until GPU retires old & new pages)
// Separate fault flush thresholds by GPU stall cost:
//  - DEFER_FAULT_FLUSH_HIST (256): neither old nor new page has live GPU refs (refs==0; hist/editAt only) -> zero blocked() GPU freeze.
//  - DEFER_FAULT_FLUSH_LIVE (256) / DEFER_LIVE_FLUSH_BUDGET (512): prevents multi-thousand BY_HAND Mach exception
//    storms on sequential CPU sweeps while global coalesced sweep in flushDeferGranules clears all ready granules in 1 drain.
// Remapping a CPU alias leaves the GPU sparse window on the same physical pages and avoids repeated faults.
// XNATIVE_MEM_DEFER_REMAP=1 defers the remap until the GPU retires both pages.
static int memDeferRemapEnabled(void) {
  static _Atomic int mode = -1;
  int v = atomic_load_explicit(&mode, memory_order_relaxed);
  if (v < 0) {
    const char *e = getenv("XNATIVE_MEM_DEFER_REMAP");
    v = (e && e[0] && atoi(e) > 0) ? 1 : 0;
    atomic_store_explicit(&mode, v, memory_order_relaxed);
  }
  return v;
}
enum { DEFER_MAX = 65536u, DEFER_FAULT_FLUSH_HIST = 256u, DEFER_FAULT_FLUSH_LIVE = 256u, DEFER_LIVE_FLUSH_BUDGET = 512u };
static int pageSettledSig(Mem *m, uint32_t p, uint64_t sig) {
  uint64_t t;
  return p == MEM_NONE || p >= HOST || (!reached(m, p, &t) && (!m->editAt[p] || sig >= m->editAt[p]));
}
static int pageSettled(Mem *m, uint32_t p) {
  uint64_t t;
  return p == MEM_NONE || p >= HOST || (!reached(m, p, &t) && (!m->editAt[p] || m->event.signaledValue >= m->editAt[p]));
}
static void deferUnlink(Mem *m, DeferOp *d) {
  if (d->prev) d->prev->next = d->next; else m->deferHead = d->next;
  if (d->next) d->next->prev = d->prev; else m->deferTail = d->prev;
  m->deferAt[d->grain] = NULL;
  if (!--m->deferCount) m->deferLiveFaults = 0; // never carry stale live fault budget across empty periods
}
static void materializeDefer(Mem *m, DeferOp *d) { // caller holds lock(m), !F_BUSY, and both old_page & new_page are settled
  shut(m);
  uint32_t g = d->grain, old_p = d->old_page, new_p = d->new_page;
  deferUnlink(m, d);
  if (new_p == MEM_NONE) {
    if (old_p != MEM_NONE) {
      if (!hide(g, 1)) die("lost-backing");
      m->deferPin[old_p]--;
    }
    m->prot[g] = 0;
    __atomic_store_n(&m->flags[g], (uint8_t)(m->flags[g] & ~F_DEFER), __ATOMIC_RELEASE);
  } else {
    int r0 = least(m, g, 0), same = 1;
    for (int p = 1; p < 4; p++) if (least(m, g, p) != r0) { same = 0; break; }
    if (!alias(addressOf(g), owner(m, new_p), MEM_PAGE, same ? r0 : 0)) die("lost-backing");
    if (old_p != MEM_NONE) m->deferPin[old_p]--;
    m->prot[g] = 0;
    __atomic_store_n(&m->flags[g], (uint8_t)(m->flags[g] & ~F_DEFER), __ATOMIC_RELEASE);
    if (same) {
      for (int p = 0; p < 4; p++) setProt(m, (uint64_t)g * 4ull + (unsigned)p, r0);
    } else {
      apply(m, g, 1);
    }
  }
  free(d);
}
static void drainDeferReady(Mem *m) {
  if (m->failed || !m->deferHead) return;
  uint64_t sig = m->event.signaledValue;
  if (!m->deferDirty && m->low == m->lastDrainLow && sig == m->lastDrainSig) return;
  m->lastDrainLow = m->low;
  m->lastDrainSig = sig;
  m->deferDirty = 0;
  int did = 0, skipped_busy = 0, show_left = 0;
  for (DeferOp *d = m->deferHead, *nx; d; d = nx) {
    nx = d->next;
    if (m->flags[d->grain] & F_BUSY) { skipped_busy = 1; continue; }
    int old_ok = pageSettledSig(m, d->old_page, sig);
    int new_ok = pageSettledSig(m, d->new_page, sig);
    if (old_ok && new_ok) {
      materializeDefer(m, d);
      did = 1;
    } else if (old_ok && d->old_page != MEM_NONE && d->new_page != MEM_NONE) {
      // old_page is settled while new_page is still reached on GPU:
      // detach old_page via hide() without touching new_page so old_page is unpinned immediately
      // and cannot re-poison this granule if reused on GPU elsewhere.
      if (!hide(d->grain, 1)) die("lost-backing");
      m->deferPin[d->old_page]--;
      d->old_page = MEM_NONE;
      m->prot[d->grain] = 0;
      did = 1;
      show_left = 1;
    } else if (d->new_page != MEM_NONE) {
      show_left = 1;
    }
  }
  if (!skipped_busy && !show_left) m->deferLiveFaults = 0;
  if (skipped_busy) m->deferDirty = 1;
  if (did) woken(m);
}
static void flushDeferGranules(Mem *m, const uint32_t *gs, uint32_t g0, uint32_t n, uint32_t tag) { // caller holds F_BUSY on target granules
  shut(m);
  uint32_t np = 0;
  for (uint32_t i = 0; i < n; i++) {
    DeferOp *d = m->deferAt[gs ? gs[i] : g0 + i];
    if (!d) continue;
    if (d->old_page != MEM_NONE) np++;
    if (d->new_page != MEM_NONE) np++;
  }
  if (!np) return;
  uint32_t *pages = malloc(np * 4ull); if (!pages) die("lost-backing");
  uint32_t k = 0;
  for (uint32_t i = 0; i < n; i++) {
    DeferOp *d = m->deferAt[gs ? gs[i] : g0 + i];
    if (!d) continue;
    if (d->old_page != MEM_NONE) pages[k++] = d->old_page;
    if (d->new_page != MEM_NONE) pages[k++] = d->new_page;
  }
  Change c;
  enter(m, &c, pages, k); settle(m, &c, tag);
  for (uint32_t i = 0; i < n; i++) {
    DeferOp *d = m->deferAt[gs ? gs[i] : g0 + i];
    if (d) materializeDefer(m, d);
  }
  // While Change c still holds exec from starting new tickets that would re-poison refs[p]>=1
  // granules, materialize all other now-settled deferred ops across the address space for free.
  if (m->deferHead) {
    m->deferDirty = 1;
    drainDeferReady(m);
  }
  leave(m, &c);
  free(pages);
}
static void flushDeferRange(Mem *m, uint32_t g0, uint32_t n, uint32_t tag) { flushDeferGranules(m, NULL, g0, n, tag); }
static void flushDeferList(Mem *m, const uint32_t *sorted, uint32_t n, uint32_t tag) { flushDeferGranules(m, sorted, 0, n, tag); }
// ---- extents and numbers
static int make(Mem *m, uint32_t e) { @autoreleasepool {
  const uint32_t ep = extPages(m);
  const uint64_t bytes = (uint64_t)ep * MEM_PAGE;
  Extent *x = &m->ext[e]; if (x->base) return 1;
  if (e >= HOST / ep) { x->base = table((size_t)bytes); return x->base != NULL; }
  x->heap = [m->device newHeapWithDescriptor:heapOf(ep)]; x->dense = [x->heap newBufferWithLength:(NSUInteger)bytes options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked offset:0]; x->base = x->dense.contents;
  if (!x->base || (uint64_t)x->base % HP) { [x->dense release]; [x->heap release]; extentClear(x); return 0; }
  // Track physical extent heap on allocation (resident=0 until first GPU map in memGpuSubmit).
  xnLedgerTrackMtl(m->ledger, x->heap, XN_LEDGER_GUEST_EXTENT, bytes, (uintptr_t)m);
  m->count.wired_bytes += bytes; return 1;
} }
// An extent nobody has pages of goes when the GPU is past the edit that took its last one out.
static int past(Mem *m, uint64_t edit) {
  uint64_t t;
  if (!edit) return 1;
  uint64_t sig = m->event ? m->event.signaledValue : m->committed;
  return !unfinished(m, edit, edit, &t) && m->committed >= edit && sig >= edit;
}
static void reap_body(Mem *m);
// guest threads have no pool; the residency-set edits below may autorelease.
static void reap(Mem *m) { @autoreleasepool { reap_body(m); } }
static void reap_body(Mem *m) {
  drainDeferReady(m);
  if (m->failed || !m->idle) return; // after a GPU error nothing is given back
  m->idle = 0;
  atomic_thread_fence(memory_order_seq_cst); // pairs with memPagePin()'s seq_cst fetch_add before checking taken[p]
  if (m->decouple) {
    // Reap empty GPU slabs strictly under Invariant R1: gpu_refs == 0 && pins == 0 && past(edit).
    // Commit removals from the residency set before releasing buffers and heaps.
    MemSlabPool *pool = &m->slab_pool;
    uint32_t reclaim_stk[256];
    uint32_t *reclaim = reclaim_stk, cap = 256u, nreclaim = 0u;
    int gone = 0;
    for (uint32_t s = 0u; s < pool->high_slab; s++) {
      MemSlab *sl = &pool->slabs[s];
      if (!sl->base || sl->gpu_refs != 0u) continue;
      if (!memSlabPoolCanReap(sl, past(m, sl->edit))) { m->idle = 1; continue; }
      if (nreclaim == cap) {
        uint32_t ncap = cap * 2u;
        uint32_t *nr = (reclaim == reclaim_stk) ? malloc(ncap * sizeof *nr) : realloc(reclaim, ncap * sizeof *nr);
        if (!nr) { m->idle = 1; break; }
        if (reclaim == reclaim_stk) memcpy(nr, reclaim_stk, nreclaim * sizeof *nr);
        reclaim = nr; cap = ncap;
      }
      reclaim[nreclaim++] = s;
      if (sl->resident) { sl->resident = 0; gone = 1; }
      if (m->ledger) xnLedgerRemoveMtl(m->ledger, (id<MTLHeap>)sl->heap);
    }
    if (gone && m->ledger) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
    for (uint32_t i = 0u; i < nreclaim; i++) {
      uint32_t s = reclaim[i];
      MemSlab *sl = &pool->slabs[s];
      uint64_t bytes = (uint64_t)sl->cap_pages * MEM_PAGE;
      __atomic_store_n(&sl->base, NULL, __ATOMIC_RELEASE);
      if (pool->destroy_slab) pool->destroy_slab(pool->cb_ctx, s, sl);
      memset(sl, 0, sizeof *sl);
      if (pool->slabs_live) pool->slabs_live--;
      if (pool->bytes_live >= bytes) pool->bytes_live -= bytes; else pool->bytes_live = 0u;
      pool->slabs_reclaimed++;
    }
    while (pool->high_slab > 0u && !pool->slabs[pool->high_slab - 1u].base) pool->high_slab--;
    if (reclaim != reclaim_stk) free(reclaim);
    return;
  }
  // Snapshot reclaim set once so Pass 2 releases strictly the heaps removed from XnLedger in Pass 1.
  const uint32_t ep = extPages(m), nGpuExt = gpuExtCount(m);
  uint32_t reclaim[HOST / EXT_MIN], nreclaim = 0;
  int gone = 0;
  for (uint32_t e = 0; e < nGpuExt; e++) {
    Extent *x = &m->ext[e]; if (!x->base || x->used) continue;
    if (atomic_load_explicit(&x->pins, memory_order_acquire) || !past(m, x->edit)) { m->idle = 1; continue; }
    reclaim[nreclaim++] = e;
    if (x->resident) { x->resident = 0; gone = 1; }
    xnLedgerRemoveMtl(m->ledger, x->heap);
  }
  if (gone) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
  for (uint32_t i = 0; i < nreclaim; i++) {
    uint32_t e = reclaim[i];
    Extent *x = &m->ext[e];
    __atomic_store_n(&x->base, NULL, __ATOMIC_RELEASE); [x->dense release]; [x->heap release]; extentClear(x); memset(&m->dirty[e * ep], 0, ep); m->count.wired_bytes -= (uint64_t)ep * MEM_PAGE;
  }
}
// Page b was free and is handed out again. Tell the guard before zeroing it. If the guard tries to
// protect the page again at once, that waits for the lock, so for the zeros.
static void guardFresh(Mem *m, uint32_t b) {
  if (b >= HOST) return;
  Guard *gd = &m->guard;
  if (__builtin_expect(gd->took == NULL, 1) || !gd->took[b]) return;
  shut(m);   // short copies read took
  const uint32_t bits = gd->took[b];
  __atomic_store_n(&gd->took[b], 0, __ATOMIC_RELEASE);
  if (gd->fresh) gd->fresh(gd->ctx, b, bits);
}
static uint32_t numbers(Mem *m, uint32_t from, uint32_t to, uint32_t n, uint32_t align) { // the first of n consecutive free ones, taken and zero; MEM_NONE
  const uint32_t ep = extPages(m);
  const int no_straddle = from < HOST; // GPU runs <= 1 extent avoid crossing extent lines
  uint32_t first = memLinFindRun(m->taken, from, to, n, align, ep, no_straddle);
  if (first == MEM_NONE) return MEM_NONE;
  if (m->decouple && from < HOST) {
    // allocate physical pages in host_arena ONLY (gpu_slot = MEM_NONE; zero Metal VRAM until GPU-mapped!).
    for (uint32_t c = first / HOST_CHUNK_PAGES; c <= (first + n - 1u) / HOST_CHUNK_PAGES; c++) {
      if (!hostArenaEnsure(m, c * HOST_CHUNK_PAGES)) return MEM_NONE;
    }
    for (uint32_t k = 0; k < n; k++) {
      uint32_t b = first + k;
      atomic_store_explicit(&m->gpu_slot[b], MEM_NONE, memory_order_relaxed);
      atomic_store_explicit(&m->demote_state[b], DEMOTE_NONE, memory_order_relaxed);
      demoteTrackClear(m, b);
      guardFresh(m, b);
      if (m->dirty[b]) memset(hostArenaAddrAcquire(m, b), 0, MEM_PAGE);
      m->dirty[b] = 1;
      __atomic_store_n(&m->taken[b], 1, __ATOMIC_RELEASE);
    }
    if (first + n > m->max_taken_page) m->max_taken_page = first + n;
    return first;
  }
  uint32_t e; for (e = first / ep; e <= (first + n - 1) / ep && make(m, e); e++) {}
  if (e <= (first + n - 1) / ep) { m->idle = 1; return MEM_NONE; }
  for (uint32_t k = 0; k < n; k++) { uint32_t b = first + k; guardFresh(m, b); if (m->dirty[b]) memset(owner(m, b), 0, MEM_PAGE); m->dirty[b] = 1; m->ext[b / ep].used++; __atomic_store_n(&m->taken[b], 1, __ATOMIC_RELEASE); }
  if (from < HOST && first + n > m->max_taken_page) m->max_taken_page = first + n;
  return first;
}
static void drop(Mem *m, uint32_t b) { // the guard's bits stay with the number: guardFresh tells the guard when it is used again
  const uint32_t ep = extPages(m);
  if (m->decouple && b < HOST) {
    __atomic_store_n(&m->taken[b], 0, __ATOMIC_RELEASE);
    atomic_thread_fence(memory_order_seq_cst);
    // Drain any in-flight lock-free leaf memPagePin(m, b) before releasing backing.
    while (atomic_load_explicit(&m->page_pins[b], memory_order_acquire) != 0u) sched_yield();
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[b], memory_order_relaxed);
    if (gs != MEM_NONE) {
      atomic_store_explicit(&m->gpu_slot[b], MEM_NONE, memory_order_release);
      if (memSlabPoolFreeSlot(&m->slab_pool, gs)) m->idle = 1;
    }
    char *hp = hostArenaAddrAcquire(m, b);
    if (hp) {
      if (mmap(hp, MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) die("lost-backing");
      m->dirty[b] = 0;
    }
    demoteTrackClear(m, b);
    atomic_store_explicit(&m->demote_state[b], DEMOTE_NONE, memory_order_release);
    memset(&m->lacks[b * 4ull], 0, 4); if (m->watch) memset(&m->watch[b * 4ull], 0, 4); m->pageAttr[b] = 0; m->count.pages--;
    return;
  }
  __atomic_store_n(&m->taken[b], 0, __ATOMIC_RELEASE); m->idle |= !--m->ext[b / ep].used; if (b < HOST) { memset(&m->lacks[b * 4ull], 0, 4); if (m->watch) memset(&m->watch[b * 4ull], 0, 4); m->pageAttr[b] = 0; m->count.pages--; return; }
  m->dirty[b] = 0; if (mmap(owner(m, b), MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) die("lost-backing");
}
// the owner gives page b up; a live linear binding's page waits as a zombie until its lease retires.
static void dropOrDefer(Mem *m, uint32_t b) { if (b >= HOST || !memLinFreeOrDefer(&m->lin, b)) drop(m, b); }
MemErr memPages(Mem *m, uint32_t n, uint32_t align, uint32_t *first) {
  if (!n || !align || align & (align - 1)) return MEM_ALIGN;
  lock(m); reap(m); uint32_t p = numbers(m, 0, HOST, n, align); if (p != MEM_NONE) { m->count.pages += n; *first = p; } unlock(m); return p == MEM_NONE ? MEM_FULL : MEM_OK;
}
static int page(Mem *m, uint32_t p) { return p < HOST && m->taken[p] && !memLinIsZombie(&m->lin, p); } // a zombie is freed (but still taken)
const void *memPageBytes(Mem *m, uint32_t p) { // without the lock: a number is taken when its extent stands and its bytes are zero
  if (p >= HOST || !__atomic_load_n(&m->taken[p], __ATOMIC_ACQUIRE)) return NULL;
  if (m->decouple) {
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
    if (gs != MEM_NONE) {
      char *b = __atomic_load_n(&m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].base, __ATOMIC_ACQUIRE);
      return b ? b + (gs & MEM_SLAB_TILE_MASK) * MEM_PAGE : NULL;
    }
    return hostArenaAddrAcquire(m, p);
  }
  const uint32_t ep = extPages(m);
  char *b = __atomic_load_n(&m->ext[p / ep].base, __ATOMIC_ACQUIRE); return b ? b + (p % ep) * MEM_PAGE : NULL;
}
const void *memPagePin(Mem *m, uint32_t p) {
  if (!m || p >= HOST) return NULL;
  if (m->decouple) {
    for (;;) {
      uint32_t cur = atomic_load_explicit(&m->page_pins[p], memory_order_acquire);
      if (cur & PAGE_PIN_MIGRATING) { sched_yield(); continue; }
      if (!atomic_compare_exchange_weak_explicit(&m->page_pins[p], &cur, cur + 1u,
                                                 memory_order_acq_rel, memory_order_acquire))
        continue;
      atomic_thread_fence(memory_order_seq_cst);
      if (!__atomic_load_n(&m->taken[p], __ATOMIC_ACQUIRE)) {
        atomic_fetch_sub_explicit(&m->page_pins[p], 1u, memory_order_release);
        return NULL;
      }
      uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
      if (gs != MEM_NONE) {
        char *b = __atomic_load_n(&m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].base, __ATOMIC_ACQUIRE);
        if (!b) { atomic_fetch_sub_explicit(&m->page_pins[p], 1u, memory_order_release); return NULL; }
        return b + (gs & MEM_SLAB_TILE_MASK) * MEM_PAGE;
      }
      char *hp = hostArenaAddrAcquire(m, p);
      if (!hp) { atomic_fetch_sub_explicit(&m->page_pins[p], 1u, memory_order_release); return NULL; }
      return hp;
    }
  }
  const uint32_t ep = extPages(m);
  Extent *x = &m->ext[p / ep];
  atomic_fetch_add_explicit(&x->pins, 1u, memory_order_seq_cst);
  if (!__atomic_load_n(&m->taken[p], __ATOMIC_ACQUIRE)) {
    atomic_fetch_sub_explicit(&x->pins, 1u, memory_order_release);
    return NULL;
  }
  char *b = __atomic_load_n(&x->base, __ATOMIC_ACQUIRE);
  if (!b) {
    atomic_fetch_sub_explicit(&x->pins, 1u, memory_order_release);
    return NULL;
  }
  return b + (p % ep) * MEM_PAGE;
}
void memPageUnpin(Mem *m, uint32_t p) {
  if (!m || p >= HOST) return;
  if (m->decouple) {
    atomic_fetch_sub_explicit(&m->page_pins[p], 1u, memory_order_release);
    return;
  }
  atomic_fetch_sub_explicit(&m->ext[p / extPages(m)].pins, 1u, memory_order_release);
}
// pages: what a bracket reaches through a view, or where only the GPU has the address. The GPU's side may give the address up meanwhile; the bracket still has the page.
static int bracketHas(const Bracket *b, uint32_t first, uint32_t n) { for (uint32_t i = 0; i < b->n; i++) if (b->pages[i] >= first && b->pages[i] < first + n) return 1; return 0; }
static int pageHeld(Mem *m, uint32_t first, uint32_t n) {
  for (Bracket *b = m->brackets; b; b = b->next)
    if (b->is_page && b->page >= first && b->page < first + n) return 1;
  for (int i = 0; i < m->hands; i++)
    for (int k = 0; k < 2; k++) if (m->hand[i].used && m->hand[i].gpu_page[k] != MEM_NONE && m->hand[i].gpu_page[k] >= first && m->hand[i].gpu_page[k] < first + n) return 1;
  for (Bracket *b = m->brackets; b; b = b->next) if (!b->is_page && !b->is_pin && bracketHas(b, first, n)) return 1;
  return 0;
}
// The same for a thread that is reading or writing the pages now, by hand or in a bracket: 0 nobody, 1 somebody, 2 this thread.
static int pageInHand(Mem *m, uint32_t first, uint32_t n) {
  int h = 0;
  for (int i = 0; i < m->hands; i++)
    for (int k = 0; k < 2; k++) if (m->hand[i].used && m->hand[i].gpu_page[k] != MEM_NONE && m->hand[i].gpu_page[k] >= first && m->hand[i].gpu_page[k] < first + n) h = 1;
  for (Bracket *b = m->brackets; b; b = b->next)
    if (!b->is_page && !b->is_pin && bracketHas(b, first, n)) { if (pthread_equal(b->who, pthread_self())) return 2; h = 1; }
  return h;
}
// ---- Decoupled 2-tier GPU backing migration (host_arena <-> gpu_slab) + RO demote/promote queues
static int pageAnyBracketOrHand(Mem *m, uint32_t p, int include_pins) {
  if (pageHeld(m, p, 1u)) return 1;
  for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) {
    uint32_t g = a - 1u;
    if (m->flags[g] & (F_BUSY | F_DEFER)) return 1;
    uint64_t lo = addressOf(g), hi = lo + MEM_PAGE;
    for (int i = 0; i < m->hands; i++)
      if (m->hand[i].used == 1 && m->hand[i].addr < hi && lo < m->hand[i].addr + m->hand[i].bytes) return 1;
    for (Bracket *b = m->brackets; b; b = b->next) {
      if (b->is_page) continue;
      if (!include_pins && b->is_pin) continue;
      if (b->va < hi && lo < b->va + b->bytes) return 1;
    }
  }
  return 0;
}
static int queueDemoteReq(DemoteReq **arr, uint32_t *qn, uint32_t *qcap, uint32_t g, uint32_t p) {
  if (*qn == *qcap) {
    uint32_t ncap = *qcap ? *qcap * 2u : 256u;
    DemoteReq *nr = (DemoteReq *)realloc(*arr, (size_t)ncap * sizeof *nr);
    if (!nr) return 0;
    *arr = nr; *qcap = ncap;
  }
  (*arr)[(*qn)++] = (DemoteReq){g, p};
  return 1;
}
// Migrate a single page `p` (under lock(m), caller verified !pageAnyBracketOrHand and page_pins[p] == PAGE_PIN_MIGRATING)
// from `src_ptr` to `dst_ptr`, preserving exact per-16 KiB protections on every CPU alias in m->head[p].
static int migratePageBytesAndAliases(Mem *m, uint32_t p, char *dst_ptr, const char *src_ptr) {
  uint32_t n_al = 0u;
  for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) n_al++;
  if (!n_al) {
    memcpy(dst_ptr, src_ptr, MEM_PAGE);
    return 1;
  }
  uint64_t vas_stk[16];
  uint8_t pr_stk[64];
  uint64_t *vas = n_al <= 16u ? vas_stk : (uint64_t *)malloc((size_t)n_al * sizeof *vas);
  uint8_t *pr = n_al <= 16u ? pr_stk : (uint8_t *)malloc((size_t)n_al * 4u);
  if (!vas || !pr) {
    if (vas != vas_stk) free(vas);
    if (pr != pr_stk) free(pr);
    return 0;
  }
  uint32_t idx = 0u;
  for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) {
    uint32_t g = a - 1u;
    vas[idx] = addressOf(g);
    for (int part = 0; part < 4; part++) pr[idx * 4u + (unsigned)part] = (uint8_t)least(m, g, part);
    idx++;
  }
  int ok = __builtin_expect(m->test_no_host_vm, 0)
               ? (memcpy(dst_ptr, src_ptr, MEM_PAGE), 1)
               : memMigrateAliasesHost(dst_ptr, src_ptr, vas, pr, n_al);
  if (ok) {
    idx = 0u;
    for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) {
      uint32_t g = a - 1u;
      for (int part = 0; part < 4; part++) setProt(m, (uint64_t)g * 4ull + (unsigned)part, pr[idx * 4u + (unsigned)part]);
      stamp(m, g);
      idx++;
    }
  }
  if (vas != vas_stk) free(vas);
  if (pr != pr_stk) free(pr);
  return ok;
}
// Promote freshly allocated zeroed pages [first, first + n) (ZERO CPU aliases yet) into GPU slabs.
// Keep bulk commits on 64 MiB slabs so a linear readback texture can fit in one extent.
static int promoteFreshRunLocked(Mem *m, uint32_t first, uint32_t n) {
  if (!m->decouple || !n) return 1;
  uint32_t done = 0u;
  while (done < n) {
    uint32_t chunk = n - done;
    if (chunk > MEM_SLAB_MAX_PAGES) chunk = MEM_SLAB_MAX_PAGES;
    uint32_t slab_idx = 0u, tile0 = 0u;
    if (!memSlabPoolAllocRun(&m->slab_pool, chunk, &slab_idx, &tile0)) {
      for (uint32_t k = 0u; k < done; k++) {
        uint32_t p = first + k;
        uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed);
        if (gs != MEM_NONE) {
          atomic_store_explicit(&m->gpu_slot[p], MEM_NONE, memory_order_release);
          if (memSlabPoolFreeSlot(&m->slab_pool, gs)) m->idle = 1;
        }
      }
      return 0;
    }
    MemSlab *sl = &m->slab_pool.slabs[slab_idx];
    memset(sl->base + (size_t)tile0 * MEM_PAGE, 0, (size_t)chunk * MEM_PAGE);
    for (uint32_t i = 0u; i < chunk; i++) {
      uint32_t p = first + done + i;
      uint32_t gs = (slab_idx << MEM_SLAB_TILE_SHIFT) | (tile0 + i);
      atomic_store_explicit(&m->gpu_slot[p], gs, memory_order_release);
      m->stat_promoted++;
    }
    done += chunk;
  }
  return 1;
}
// Promote one prepared batch run[0..rk) of host-only pages into a single GPU slab chunk. Caller holds lock(m).
static int promoteRunBatchLocked(Mem *m, uint32_t *run, uint32_t rk) {
  if (!rk) return 1;
  // Wait out any transient bracket/hand/busy on pages in this run.
  for (uint32_t k = 0u; k < rk;) {
    uint32_t q = run[k];
    if (!m->taken[q] || atomic_load_explicit(&m->gpu_slot[q], memory_order_relaxed) != MEM_NONE) {
      memmove(&run[k], &run[k + 1u], (rk - k - 1u) * sizeof *run);
      rk--;
      continue;
    }
    if (pageAnyBracketOrHand(m, q, 1)) {
      waitHold(m);
      k = 0u;
      continue;
    }
    k++;
  }
  if (!rk) return 1;
  // Acquire PAGE_PIN_MIGRATING on every page in the run (lock-free leaf memPagePin drains in microseconds).
  for (uint32_t k = 0u; k < rk; k++) {
    uint32_t q = run[k];
    for (;;) {
      uint32_t zero = 0u;
      if (atomic_compare_exchange_weak_explicit(&m->page_pins[q], &zero, PAGE_PIN_MIGRATING,
                                                 memory_order_acq_rel, memory_order_acquire))
        break;
      sched_yield();
    }
  }
  uint32_t slab_idx = 0u, tile0 = 0u;
  if (!memSlabPoolAllocRun(&m->slab_pool, rk, &slab_idx, &tile0)) {
    for (uint32_t k = 0u; k < rk; k++)
      atomic_store_explicit(&m->page_pins[run[k]], 0u, memory_order_release);
    return 0;
  }
  MemSlab *sl = &m->slab_pool.slabs[slab_idx];
  for (uint32_t k = 0u; k < rk; k++) {
    uint32_t q = run[k];
    uint32_t gs = (slab_idx << MEM_SLAB_TILE_SHIFT) | (tile0 + k);
    char *dst = sl->base + (size_t)(tile0 + k) * MEM_PAGE;
    char *src = hostArenaEnsure(m, q);
    if (!src || !migratePageBytesAndAliases(m, q, dst, src)) die("lost-backing");
    atomic_store_explicit(&m->gpu_slot[q], gs, memory_order_release);
    atomic_store_explicit(&m->page_pins[q], 0u, memory_order_release);
    if (!m->deferPin[q]) {
      if (mmap(src, MEM_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
        die("lost-backing");
    }
    m->stat_promoted++;
  }
  return 1;
}
// Keep consecutive runs together when they fit and pack scattered pages into 1 MiB slabs under the lock.
static int promotePagesLocked(Mem *m, const uint32_t *pages, uint32_t n) {
  shut(m);
  if (!m->decouple || !pages || !n) return 1;
  const uint32_t def_p = m->slab_default_pages ? m->slab_default_pages : 16u;
  const uint32_t cmax_p = m->slab_contig_max_pages >= def_p ? m->slab_contig_max_pages : def_p;
  uint32_t run[MEM_SLAB_MAX_PAGES];
  uint32_t i = 0u;
  while (i < n) {
    uint32_t p = pages[i];
    if (p == MEM_NONE || p >= HOST || !m->taken[p] ||
        atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) != MEM_NONE) {
      i++;
      continue;
    }
    // Measure strictly consecutive unpromoted physical run starting at i.
    uint32_t contig = 1u;
    while (i + contig < n) {
      uint32_t q = pages[i + contig];
      if (q != p + contig || q >= HOST || !m->taken[q] ||
          atomic_load_explicit(&m->gpu_slot[q], memory_order_relaxed) != MEM_NONE)
        break;
      contig++;
    }
    if (contig > def_p) {
      uint32_t max_chunk = memSlabChunkLen(def_p, cmax_p, contig, 1);
      uint32_t rem = contig;
      while (rem > 0u) {
        uint32_t rk = rem < max_chunk ? rem : max_chunk;
        for (uint32_t k = 0u; k < rk; k++) run[k] = pages[i + k];
        if (!promoteRunBatchLocked(m, run, rk)) return 0;
        i += rk;
        rem -= rk;
      }
      continue;
    }
    uint32_t rk = 0u;
    while (i < n && rk < def_p) {
      uint32_t q = pages[i];
      if (q == MEM_NONE || q >= HOST || !m->taken[q] ||
          atomic_load_explicit(&m->gpu_slot[q], memory_order_relaxed) != MEM_NONE)
        break;
      // Leave the next long run intact.
      if (rk > 0u && q != run[rk - 1u] + 1u && i + def_p < n && pages[i + 1u] == q + 1u) {
        uint32_t peek = 1u;
        while (i + peek < n && peek <= def_p) {
          uint32_t pq = pages[i + peek];
          if (pq != q + peek || pq >= HOST || !m->taken[pq] ||
              atomic_load_explicit(&m->gpu_slot[pq], memory_order_relaxed) != MEM_NONE)
            break;
          peek++;
        }
        if (peek > def_p) break;
      }
      int dup = 0;
      for (uint32_t d = 0u; d < rk; d++) if (run[d] == q) { dup = 1; break; }
      if (dup) break;
      run[rk++] = q;
      i++;
    }
    if (!promoteRunBatchLocked(m, run, rk)) return 0;
  }
  return 1;
}
// Synchronous re-promotion when a CPU write hits a RO-demoted page (Invariant R2: placed-heap reuse as D3D12 buffer).
// Caller holds lock(m). Returns 1 on success.
static int ensureDemotedPagePromotedOnWriteLocked(Mem *m, uint32_t p) {
  if (!m->decouple || p >= HOST || !demoteTrackAny(m, p)) return 1;
  shut(m);
  // promotePagesLocked may waitHold (dropping lock(m)); loop until gpu_slot is populated or another thread finished.
  while (demoteTrackAny(m, p) && atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) == MEM_NONE) {
    if (!promotePagesLocked(m, &p, 1u)) return 0;
  }
  if (!demoteTrackAny(m, p)) return 1;
  MemDemoteTrack tr = m->demoted_gpu[p];
  uint8_t prev_st = atomic_load_explicit(&m->demote_state[p], memory_order_relaxed);
  demoteTrackClear(m, p);
  atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
  if (prev_st == DEMOTE_UNMAPPED || prev_st == DEMOTE_HOST) {
    for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS && tr.g[k] != 0u; k++) {
      uint32_t gk = tr.g[k] - 1u;
      if (m->gpu[gk] == p + 1u) {
        if (!queueDemoteReq(&m->promote_q, &m->promote_qn, &m->promote_qcap, gk, p)) die("lost-backing");
      }
    }
    atomic_store_explicit(&m->promote_pending, m->promote_qn, memory_order_release);
  }
  for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) apply(m, a - 1u, 1u);
  return 1;
}
// Best-effort demotion of a single settled page from gpu_slab -> host_arena. Caller holds lock(m).
// Returns 1 if migrated, 0 if skipped.
static int demotePageToHostLocked(Mem *m, uint32_t p, int is_ro) {
  if (!m->decouple || p >= HOST || !m->taken[p] || memLinIsZombie(&m->lin, p)) return 0;
  uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed);
  if (gs == MEM_NONE) return 0;
  if (m->queued[p] || m->moving[p] || m->deferPin[p] || memLinPagePinned(&m->lin, p)) return 0;
  if (!is_ro) {
    uint64_t t;
    // Demote both totally unmapped pool pages (head==0 && refs==0) AND pages that were
    // GPU-unmapped (refs==0 && editAt!=0 && past(editAt)) even if a CPU-only alias remains (migratePageBytesAndAliases
    // preserves all CPU aliases cleanly), while skipping freshly committed pages (head!=0 && editAt==0) awaiting initial GPU map.
    if (m->refs[p] || (m->head[p] && !m->editAt[p]) || reached(m, p, &t) || !past(m, m->editAt[p])) return 0;
  } else {
    if (atomic_load_explicit(&m->demote_state[p], memory_order_relaxed) != DEMOTE_UNMAPPED) return 0;
    if (!demoteTrackAny(m, p) || !past(m, m->editAt[p])) return 0;
  }
  if (pageAnyBracketOrHand(m, p, 1)) return 0;
  uint32_t zero = 0u;
  if (!atomic_compare_exchange_strong_explicit(&m->page_pins[p], &zero, PAGE_PIN_MIGRATING,
                                               memory_order_acq_rel, memory_order_acquire))
    return 0; // active memPagePin reader: skip cleanly
  char *dst = hostArenaEnsure(m, p);
  MemSlab *sl = &m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT];
  char *src = sl->base ? sl->base + (size_t)(gs & MEM_SLAB_TILE_MASK) * MEM_PAGE : NULL;
  if (!dst || !src || !migratePageBytesAndAliases(m, p, dst, src)) {
    atomic_store_explicit(&m->page_pins[p], 0u, memory_order_release);
    return 0;
  }
  atomic_store_explicit(&m->gpu_slot[p], MEM_NONE, memory_order_release);
  if (is_ro) {
    atomic_store_explicit(&m->demote_state[p], DEMOTE_HOST, memory_order_release);
    m->stat_demoted_ro++;
  } else {
    atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
    m->stat_demoted_unmap++;
  }
  atomic_store_explicit(&m->page_pins[p], 0u, memory_order_release);
  if (memSlabPoolFreeSlot(&m->slab_pool, gs)) m->idle = 1;
  return 1;
}
MemErr memFree(Mem *m, uint32_t first, uint32_t n) {
  if (!n || first >= HOST || n > HOST - first) return MEM_PAGES;
  uint32_t *list = malloc(n * 4ull); if (!list) return MEM_FULL;
  for (uint32_t i = 0; i < n; i++) list[i] = first + i;
  lock(m); MemErr e = MEM_OK; Change c = {0};
  while (pageInHand(m, first, n) == 1) waitHold(m);   // a copy or one access: it ends by itself. Refused, the title would lose the page for good
  if (pageHeld(m, first, n)) e = MEM_BUSY;
  for (uint32_t i = 0; !e && i < n; i++) e = !page(m, first + i) ? MEM_PAGES : m->head[first + i] || m->refs[first + i] || m->queued[first + i] || m->moving[first + i] ? MEM_BUSY : MEM_OK;
  if (!e) { enter(m, &c, list, n); settle(m, &c, 3); // new uses were refused only by number, so ask again
    for (;;) {
      int waited = 0;
      for (DeferOp *d = m->deferHead, *nx; d; d = nx) {
        nx = d->next;
        if (d->old_page == MEM_NONE || d->old_page < first || d->old_page >= first + n) continue;
        if (m->flags[d->grain] & F_BUSY) { waitMoved(m); waited = 1; break; }
        if (d->new_page == MEM_NONE || pageSettled(m, d->new_page)) {
          materializeDefer(m, d);
        } else {
          // old_page is settled (protected by Change c), while new_page is still reached on GPU:
          // detach old_page via hide() without touching new_page, keeping F_DEFER_SHOW pending.
          if (!hide(d->grain, 1)) die("lost-backing");
          m->deferPin[d->old_page]--;
          d->old_page = MEM_NONE;
          m->prot[d->grain] = 0;
        }
      }
      if (!waited) break;
    }
    if (pageHeld(m, first, n)) e = MEM_BUSY;
    for (uint32_t i = 0; !e && i < n; i++) e = !page(m, first + i) ? MEM_PAGES : m->head[first + i] || m->refs[first + i] || m->queued[first + i] || m->moving[first + i] > 1 || m->deferPin[first + i] ? MEM_BUSY : MEM_OK;
    for (uint32_t i = 0; !e && i < n; i++) dropOrDefer(m, first + i);
    leave(m, &c); if (!e) reap(m); }
  unlock(m); free(list); return e;
}
// ---- the gate every change of addresses goes through: no other change of them, no bracket, no by-hand access of these bytes
static int held(Mem *m, uint64_t lo, uint64_t hi, int include_pins) { // 0: nobody; 1: somebody; 2: a bracket of this thread
  int h = 0; for (int i = 0; !h && i < m->hands; i++) h = m->hand[i].used == 1 && m->hand[i].addr < hi && lo < m->hand[i].addr + m->hand[i].bytes;
  for (Bracket *b = m->brackets; b; b = b->next) {
    if (!include_pins && b->is_pin) continue;
    if (b->is_page) continue;
    if (b->va < hi && lo < b->va + b->bytes) { if (pthread_equal(b->who, pthread_self())) return 2; h = 1; }
  }
  return h;
}
static MemErr gate(Mem *m, const uint32_t *gs, uint32_t n, uint64_t va, uint64_t bytes) { // granules gs, or the bytes
  if (!gs) n = grain(va + bytes - 1) - grain(va) + 1;
  for (uint32_t i = 0; i < n;) {
    uint32_t g = gs ? gs[i] : grain(va) + i; int h = gs ? held(m, addressOf(g), addressOf(g + 1), 1) : i ? 0 : held(m, va, va + bytes, 1);
    if (h == 2) return MEM_BUSY;
    if (h || m->flags[g] & F_BUSY) { waitHold(m); i = 0; } else i++;
  }
  return MEM_OK;
}
static void busy(Mem *m, const uint32_t *gs, uint32_t n, int on) { for (uint32_t i = 0; i < n; i++) __atomic_store_n(&m->flags[gs[i]], (uint8_t)((m->flags[gs[i]] & ~F_BUSY) | (on ? F_BUSY : 0)), __ATOMIC_RELEASE); if (!on) woken(m); }
// Of granules that are to lose their backing: addresses or committed pages the GPU has or will have, or a page that is being mapped elsewhere
static MemErr wanted(Mem *m, uint32_t g, uint32_t n, uint32_t by) {
  for (uint32_t i = 0; i < n; i++) { uint32_t b = m->cpu[g + i]; if (m->gpu[g + i] || (b && m->flags[g + i] & F_COMMIT && b - 1 < HOST && (m->refs[b - 1] || m->queued[b - 1] || m->moving[b - 1] > by))) return MEM_BUSY; }
  for (Edit *x = m->edits; x; x = x->next) if (x->grain < g + n && g < x->grain + x->n) for (uint32_t i = 0; i < x->n; i++) if (x->grain + i >= g && x->grain + i < g + n && x->pages[i] != MEM_NONE) return MEM_BUSY;
  return MEM_OK;
}
// Behind the gate: granules gs become to[] when the GPU is past every page that comes or goes. With the lock, which it lets go to wait;
// what [g, g + k) must not be wanted for is asked after the last wait.
static MemErr change(Mem *m, const uint32_t *gs, const uint32_t *to, uint32_t n, uint32_t rights, uint32_t g, uint32_t k) {
  uint32_t *p = malloc((n * 2ull + 1) * 4), pages = 0; if (!p) return MEM_FULL;
  for (uint32_t i = 0; i < n; i++) { if (m->cpu[gs[i]] && m->cpu[gs[i]] - 1 < HOST) p[pages++] = m->cpu[gs[i]] - 1; if (to[i] && to[i] - 1 < HOST) p[pages++] = to[i] - 1; }
  Change c; busy(m, gs, n, 1); enter(m, &c, p, pages);
  for (uint32_t i = 0;;) { if (!i) settle(m, &c, 4); if (i == n) break; if (held(m, addressOf(gs[i]), addressOf(gs[i] + 1), 1)) { waitHold(m); i = 0; } else i++; } // a fault by hand may have come while it waited
  MemErr e = k ? wanted(m, g, k, 1) : MEM_OK; if (!e && !install(m, gs, to, n, rights)) e = MEM_FULL;
  leave(m, &c); busy(m, gs, n, 0); free(p); return e;
}
// ---- addresses
MemErr memReserve(Mem *m, uint64_t va, uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  if (!align) align = MEM_PAGE;
  if (!bytes || bytes % MEM_PAGE || va % MEM_PAGE || align & (align - 1) || align < MEM_PAGE) return MEM_ALIGN;
  if (lo < MEM_LO) lo = MEM_LO;
  if (!hi || hi > MEM_HI) hi = MEM_HI;
  if (va ? !inside(va, bytes) : lo >= hi || bytes > hi - lo) return MEM_RANGE;
  lock(m); uint32_t n = (uint32_t)(bytes / MEM_PAGE); MemErr e = MEM_TAKEN;
  if (va) { uint32_t g = grain(va), k = 0; while (k < n && !m->flags[g + k]) k++; if (k == n) e = MEM_OK; }
  else for (int pass = 0; e && pass < 2; pass++) { // above the image's room first
    uint64_t at = lo > PLACE || pass ? lo : PLACE; at = (at + align - 1) & ~(align - 1);
    while (at < hi && bytes <= hi - at) {
      if (bytes <= LINE && at / LINE != (at + bytes - 1) / LINE) { at = ((at / LINE + 1) * LINE + align - 1) & ~(align - 1); continue; } // descriptor tables have 32-bit bases
      uint32_t g = grain(at), k = 0; while (k < n && !m->flags[g + k]) k++; if (k == n) { va = at; e = MEM_OK; break; } at = (addressOf(g + k + 1) + align - 1) & ~(align - 1);
    }
  }
  if (!e && !opened(m, va, bytes)) e = MEM_FULL;
  if (!e) { uint32_t g0 = grain(va); for (uint32_t i = 0; i < n; i++) __atomic_store_n(&m->flags[g0 + i], F_RES, __ATOMIC_RELEASE); if (out) *out = va; }
  unlock(m); return e;
}
static MemErr reserved(Mem *m, uint32_t g, uint32_t n) { for (uint32_t i = 0; i < n; i++) if (!(m->flags[g + i] & F_RES)) return MEM_NOT_RESERVED; return MEM_OK; }
// Granules [g, g + n) but the first `skip0` and the last `skip1` lose their backing: mapped pages keep their numbers, committed ones go. The
// caller keeps all n busy, so nothing comes into them while it waits; the fallible part comes first.
static MemErr strip(Mem *m, uint32_t g, uint32_t n, uint32_t skip0, uint32_t skip1) {
  uint32_t k = 0; for (uint32_t i = skip0; i + skip1 < n; i++) k += m->cpu[g + i] != 0;
  uint32_t *gs = malloc((k + 1) * 12ull), *to = gs + k + 1, *was = to + k + 1, j = 0; if (!gs) return MEM_FULL;
  for (uint32_t i = skip0; i + skip1 < n; i++) if (m->cpu[g + i]) { gs[j] = g + i; to[j] = 0; was[j++] = m->flags[g + i] & F_COMMIT ? m->cpu[g + i] : 0; }
  MemErr e = k ? change(m, gs, to, k, 0, g, n) : MEM_OK;
  for (uint32_t i = 0; !e && i < k; i++) { __atomic_store_n(&m->flags[gs[i]], (uint8_t)(m->flags[gs[i]] & ~(F_COMMIT | F_MAP | F_GPU)), __ATOMIC_RELEASE); if (was[i] && !m->head[was[i] - 1]) dropOrDefer(m, was[i] - 1); } // a page somebody mapped by its number stays, as one of memPages
  free(gs); return e;
}
static void busyRange(Mem *m, uint32_t g, uint32_t n, int on) { shut(m); for (uint32_t i = 0; i < n; i++) busy(m, &(uint32_t){g + i}, 1, on); }
MemErr memRelease(Mem *m, uint64_t va, uint64_t bytes) {
  if (!bytes || va % MEM_PAGE || bytes % MEM_PAGE) return MEM_ALIGN;
  if (!inside(va, bytes)) return MEM_RANGE;
  lock(m); uint32_t g = grain(va), n = (uint32_t)(bytes / MEM_PAGE); MemErr e = gate(m, NULL, 0, va, bytes);
  if (!e) e = reserved(m, g, n); if (!e) e = wanted(m, g, n, 0);
  if (!e) { busyRange(m, g, n, 1); flushDeferRange(m, g, n, 1); e = strip(m, g, n, 0, 0); busyRange(m, g, n, 0); }
  if (!e) for (uint32_t i = 0; i < n; i++) __atomic_store_n(&m->flags[g + i], 0, __ATOMIC_RELEASE);
  unlock(m); return e;
}
static int units(uint64_t va, uint64_t bytes) { return bytes && !(va % MEM_UNIT) && !(bytes % MEM_UNIT); }
static uint64_t unitOf(uint64_t va) { return (va - MEM_LO) / MEM_UNIT; }
static uint32_t norm(uint32_t r) { return r & MEM_W ? r | MEM_R : r; }
enum { RIGHTS = 15, ATTRS = MEM_WC | MEM_NOCACHE | MEM_GPU_NONE | MEM_GPU_R | MEM_GPU_RW, CACHE = MEM_WC | MEM_NOCACHE };
MemErr memCommit(Mem *m, uint64_t va, uint64_t bytes, uint32_t rights, int gpu) {
  if (!units(va, bytes) || (gpu && (va % MEM_PAGE || bytes % MEM_PAGE)) || rights & ~(uint32_t)(RIGHTS | ATTRS)) return MEM_ALIGN;
  if (!inside(va, bytes)) return MEM_RANGE;
  rights = norm(rights); lock(m); uint32_t g = grain(va), n = grain(va + bytes - 1) - g + 1, want = 0; MemErr e = gate(m, NULL, 0, va, bytes);
  if (!e) e = reserved(m, g, n);
  for (uint32_t i = 0; !e && i < n; i++) if (m->flags[g + i] & F_MAP || (m->flags[g + i] & F_COMMIT && !(m->flags[g + i] & F_GPU) && gpu)) e = MEM_TAKEN; else want += !m->cpu[g + i];
  int flushed_busy = 0;
  if (!e && want) {
    for (uint32_t i = 0; i < n; i++) if (m->flags[g + i] & F_DEFER) { flushed_busy = 1; break; }
    if (flushed_busy) { busyRange(m, g, n, 1); flushDeferRange(m, g, n, 2); }
    uint32_t *gs = malloc(want * 8ull), *to = gs + want, k = 0, got = 0; if (!gs) { if (flushed_busy) busyRange(m, g, n, 0); unlock(m); return MEM_FULL; }
    for (uint32_t i = 0; i < n; i++) if (!m->cpu[g + i]) gs[k++] = g + i;
    uint32_t first = numbers(m, gpu ? 0 : HOST, gpu ? HOST : POOL, want, 1);
    if (first != MEM_NONE) { got = want; for (k = 0; k < want; k++) to[k] = first + k + 1; } else e = MEM_FULL;
    if (gpu) m->count.pages += got;
    if (!e && gpu && m->decouple && !promoteFreshRunLocked(m, first, want)) e = MEM_FULL;
    if (!e && !install(m, gs, to, want, 0)) e = MEM_FULL; // nobody's pages before: no ticket reaches them, so no wait
    if (!e) for (k = 0; k < want; k++) { __atomic_store_n(&m->flags[gs[k]], (uint8_t)(m->flags[gs[k]] | F_COMMIT | (gpu ? F_GPU : 0)), __ATOMIC_RELEASE); memset(&m->unit[gs[k] * 16ull], 0, 16); }
    else for (k = 0; k < got; k++) drop(m, to[k] - 1);
    free(gs);
  }
  if (!e) { memset(&m->unit[unitOf(va)], (int)((rights & RIGHTS) | U_ON), bytes / MEM_UNIT); for (uint32_t i = 0; i < n; i++) { m->attr[g + i] = (uint16_t)(rights & ATTRS); if (m->flags[g + i] & F_GPU) m->pageAttr[m->cpu[g + i] - 1] = (uint16_t)(rights & CACHE); } apply(m, g, n); }
  if (flushed_busy) busyRange(m, g, n, 0);
  unlock(m); return e;
}
MemErr memDecommit(Mem *m, uint64_t va, uint64_t bytes) {
  if (!units(va, bytes)) return MEM_ALIGN;
  if (!inside(va, bytes)) return MEM_RANGE;
  lock(m); while (__builtin_expect(m->cap_quiesce, 0)) waitMoved(m);
  uint32_t g = grain(va), n = grain(va + bytes - 1) - g + 1; MemErr e = gate(m, NULL, 0, va, bytes);
  if (!e) e = reserved(m, g, n);
  for (uint32_t i = 0; !e && i < n; i++) e = m->flags[g + i] & F_MAP ? MEM_TAKEN : m->flags[g + i] & F_GPU && (va > addressOf(g + i) || va + bytes < addressOf(g + i + 1)) ? MEM_ALIGN : MEM_OK;
  if (!e) e = wanted(m, g, n, 0);
  if (!e) { // only the first and the last granule can keep units: of these the rights go first, then the bytes
    uint64_t a = unitOf(va), b = a + bytes / MEM_UNIT; int rest[2] = {0, 0}; for (int x = 0; x < 2; x++) for (uint64_t u = (g + (x ? n - 1 : 0)) * 16ull, j = 0; j < 16; j++) rest[x] |= (u + j < a || u + j >= b) && m->unit[u + j] & U_ON;
    busyRange(m, g, n, 1); flushDeferRange(m, g, n, 1); e = strip(m, g, n, (uint32_t)rest[0], (uint32_t)(n > 1 ? rest[1] : 0));
    for (int x = 0; !e && x < (n > 1 ? 2 : 1); x++) if (rest[x]) { uint32_t h = g + (x ? n - 1 : 0); uint64_t u = a > h * 16ull ? a : h * 16ull, end = b < (h + 1) * 16ull ? b : (h + 1) * 16ull; memset(&m->unit[u], 0, end - u); apply(m, h, 1); memset(owner(m, m->cpu[h] - 1) + (u - h * 16ull) * MEM_UNIT, 0, (end - u) * MEM_UNIT); }
    busyRange(m, g, n, 0);
  }
  unlock(m); return e;
}
MemErr memProtect(Mem *m, uint64_t va, uint64_t bytes, uint32_t rights, uint32_t *old) {
  if (!units(va, bytes) || rights & ~(uint32_t)(RIGHTS | ATTRS)) return MEM_ALIGN;
  if (!inside(va, bytes)) return MEM_RANGE;
  rights = norm(rights); lock(m); uint32_t g = grain(va), n = grain(va + bytes - 1) - g + 1; MemErr e = gate(m, NULL, 0, va, bytes); if (!e) e = reserved(m, g, n); uint64_t u = unitOf(va), k = bytes / MEM_UNIT;
  for (uint64_t i = 0; !e && i < k; i++) if (!(m->unit[u + i] & U_ON)) e = MEM_NOT_COMMITTED;
  if (!e) { if (old) *old = (m->unit[u] & RIGHTS) | m->attr[g]; memset(&m->unit[u], (int)((rights & RIGHTS) | U_ON), k); apply(m, g, n); }
  unlock(m); return e;
}
static int state(Mem *m, uint64_t u, uint32_t *r) { uint32_t g = (uint32_t)(u / 16); uint8_t f = m->flags[g]; *r = 0; if (!(f & F_RES)) return MEM_FREE_; if (!(m->unit[u] & U_ON)) return MEM_RESERVED_; *r = (m->unit[u] & RIGHTS) | m->attr[g]; return f & F_MAP ? MEM_MAPPED_ : MEM_COMMITTED_; }
static int alike(Mem *m, uint64_t a, uint64_t b, uint64_t of) { // b beside a, a in of's run: the same, page numbers rising with the address
  (void)of; uint32_t ra, rb, ga = (uint32_t)(a / 16), gb = (uint32_t)(b / 16); int sa = state(m, a, &ra), sb = state(m, b, &rb); if (sa != sb || ra != rb) return 0;
  if (sa < MEM_COMMITTED_ || ga == gb) return 1;
  if ((m->flags[ga] & F_GPU) != (m->flags[gb] & F_GPU)) return 0;
  uint32_t pa = m->cpu[ga] - 1, pb = m->cpu[gb] - 1; return pa >= HOST ? pb >= HOST : a < b ? pb == pa + 1 : pa == pb + 1;
}
static int empty(Mem *m, uint32_t g) { return !m->cpu[g]; } // a granule with no backing is one state throughout
void memQuery(Mem *m, uint64_t va, MemInfo *i) {
  *i = (MemInfo){.state = MEM_FREE_, .page = MEM_NONE}; if (!inside(va, 1)) { i->base = va < MEM_LO ? 0 : MEM_HI; i->bytes = va < MEM_LO ? MEM_LO : 0 - MEM_HI; return; }
  lockOpen(m); /* only reads */ uint64_t u = unitOf(va), a = u, b = u + 1, end = GRAINS * 16ull; uint32_t r; i->state = state(m, u, &r); i->rights = r;
  uint64_t same = m->flags[u / 16] * 0x0101010101010101ull; int blank = i->state < MEM_COMMITTED_ && empty(m, (uint32_t)(u / 16)); // an empty granule's flags say all of it: eight at a time
  while (a) { while (blank && a % 128 == 0 && a && !memcmp(&m->flags[a / 16 - 8], &same, 8)) a -= 128; if (!a) break; uint32_t g = (uint32_t)((a - 1) / 16); if (!alike(m, a, a - 1, u)) break; a = empty(m, g) ? g * 16ull : a - 1; }
  while (b < end) { while (blank && b % 128 == 0 && b + 128 <= end && !memcmp(&m->flags[b / 16], &same, 8)) b += 128; if (b == end) break; if (!alike(m, b - 1, b, u)) break; b = empty(m, (uint32_t)(b / 16)) ? (b / 16 + 1) * 16 : b + 1; }
  i->base = MEM_LO + a * MEM_UNIT; i->bytes = (b - a) * MEM_UNIT; uint32_t g = (uint32_t)(a / 16);
  if (i->state >= MEM_COMMITTED_) { i->gpu = m->cpu[g] - 1 < HOST; i->page = i->gpu ? m->cpu[g] - 1 : MEM_NONE; }
  unlock(m);
}
uint32_t memPageAt(Mem *m, uint64_t va) {
  if (!inside(va, 1)) return MEM_NONE;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  uint32_t b = m->cpu[grain(va)];
  if (shared) copyLeave(m); else unlock(m);
  return b && b - 1 < HOST ? b - 1 : MEM_NONE;
}
uint32_t memPagePeek(Mem *m, uint64_t va) { const uint32_t b = inside(va, 1) ? __atomic_load_n(&m->cpu[grain(va)], __ATOMIC_RELAXED) : 0; return b && b - 1 < HOST ? b - 1 : MEM_NONE; }
int memCpuOnlyAt(Mem *m, uint64_t va) { if (!inside(va, 1)) return 0; lockOpen(m); /* only reads */ uint32_t g = grain(va), b = m->cpu[g]; int r = b && b - 1 >= HOST && m->flags[g] & F_COMMIT; unlock(m); return r; }
uint32_t memPageGpuMaps(Mem *m, uint32_t pg) { lockOpen(m); /* only reads */ uint32_t n = page(m, pg) ? m->refs[pg] : 0; unlock(m); return n; }
void memHInspectPage(Mem *m, uint32_t pg, uint32_t part, uint64_t va, char *out, uint32_t cap) {
  if (!out || !cap) return;
  out[0] = '\0';
  if (!m || pg >= HOST || part >= 4u) return;
  lock(m);
  int taken = m->taken[pg];
  uint8_t lacks = m->lacks[pg * 4ull + part];
  uint32_t rev = m->rev[pg * 4ull + part];
  uint32_t gpu_pg = MEM_NONE, cpu_pg = MEM_NONE;
  uint8_t va_fl = 0;
  if (inside(va, 1)) {
    uint32_t g = grain(va);
    gpu_pg = m->gpu[g] ? m->gpu[g] - 1u : MEM_NONE;
    cpu_pg = m->cpu[g] ? m->cpu[g] - 1u : MEM_NONE;
    va_fl = m->flags[g];
  }
  uint32_t n_al = 0;
  struct { uint64_t ava; uint32_t prot; uint8_t fl, u; } als[4];
  if (taken) {
    for (uint32_t a = m->head[pg]; a; a = m->next[a - 1]) {
      uint32_t g = a - 1;
      if (n_al < 4) {
        als[n_al].ava = addressOf(g);
        als[n_al].prot = (uint32_t)protAt(m, (uint64_t)g * 4ull + part);
        als[n_al].fl = m->flags[g];
        als[n_al].u = m->unit[g * 16ull + (uint64_t)part * 4ull];
      }
      n_al++;
    }
  }
  uint8_t pbytes[16];
  int have_p = 0;
  if (taken && (m->decouple ? owner(m, pg) != NULL : m->ext[pg / extPages(m)].base != NULL)) {
    uint64_t off = va % MEM_PAGE;
    if (off + 16 <= MEM_PAGE) {
      memcpy(pbytes, owner(m, pg) + off, 16);
      have_p = 1;
    }
  }
  uint32_t refs = m->refs[pg], queued = m->queued[pg];
  unlock(m);
  int pos = snprintf(out, cap, "taken=%d lacks=0x%x rev=%u refs=%u q=%u gpu_pg=%u cpu_pg=%u va_fl=0x%x aliases=%u[",
                     taken, lacks, rev, refs, queued, gpu_pg, cpu_pg, va_fl, n_al);
  for (uint32_t i = 0; i < n_al && i < 4 && pos > 0 && (uint32_t)pos + 40 < cap; i++) {
    pos += snprintf(out + pos, cap - (uint32_t)pos, "%s0x%llx(pr=%u,fl=0x%x,u=0x%x)",
                    i ? "," : "", (unsigned long long)als[i].ava, als[i].prot, als[i].fl, als[i].u);
  }
  if (pos > 0 && (uint32_t)pos + 64 < cap) {
    pos += snprintf(out + pos, cap - (uint32_t)pos, "]");
    if (have_p) {
      pos += snprintf(out + pos, cap - (uint32_t)pos, " P0=");
      for (int i = 0; i < 16 && pos > 0 && (uint32_t)pos + 4 < cap; i++)
        pos += snprintf(out + pos, cap - (uint32_t)pos, "%s%02x", i ? " " : "", pbytes[i]);
    }
  }
}
static int byNumber(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return (x > y) - (x < y); }
static int holds(const uint32_t *sorted, uint32_t n, uint32_t v) { return bsearch(&v, sorted, n, 4, byNumber) != NULL; }
static int already(Mem *m, uint32_t g, uint32_t to, uint32_t rights) {
  uint8_t w[16]; memset(w, to ? (int)((rights & RIGHTS) | U_ON) : 0, 16);
  return m->cpu[g] == to && (m->flags[g] & ~F_DEFER) == (F_RES | (to ? F_MAP : 0)) &&
         m->attr[g] == (to ? (uint16_t)(rights & ATTRS) : 0) &&
         !memcmp(&m->unit[g * 16ull], w, 16) &&
         (!to || m->pageAttr[to - 1] == (uint16_t)(rights & CACHE));
}
static MemErr map(Mem *m, uint64_t va0, const uint64_t *vas, const uint32_t *pages, uint32_t n, uint32_t rights) {
  if (!n || rights & ~(uint32_t)(RIGHTS | ATTRS)) return MEM_ALIGN;
  for (uint32_t i = 0; i < n; i++) { uint64_t va = vas ? vas[i] : va0 + i * MEM_PAGE; if (va % MEM_PAGE) return MEM_ALIGN; if (!inside(va, MEM_PAGE)) return MEM_RANGE; if (!vas && !inside(va0, n * MEM_PAGE)) return MEM_RANGE; if (!vas && i) break; }
  uint32_t n0 = n;
  uint32_t *gs = malloc(n0 * 20ull), *to = gs + n0, *sorted = to + n0, *cg = sorted + n0, *ct = cg + n0; if (!gs) return MEM_FULL;
  rights = norm(rights); for (uint32_t i = 0; i < n; i++) { gs[i] = sorted[i] = grain(vas ? vas[i] : va0 + i * MEM_PAGE); to[i] = pages && pages[i] != MEM_NONE ? pages[i] + 1 : 0; }
  if (vas) { // the same address twice: the last one counts, and it is one change
    qsort(sorted, n, 4, byNumber); int twice = 0; for (uint32_t i = 1; i < n; i++) twice |= sorted[i] == sorted[i - 1];
    if (twice) { uint32_t k = n; for (uint32_t i = n; i--;) { uint32_t j = k; while (j < n && gs[j] != gs[i]) j++; if (j == n) { k--; uint32_t a = gs[i], b = to[i]; gs[k] = a; to[k] = b; } } n -= k; memmove(gs, gs + k, n * 4ull); memmove(to, to + k, n * 4ull); memcpy(sorted, gs, n * 4ull); qsort(sorted, n, 4, byNumber); }
  }
  lock(m); MemErr e = gate(m, gs, n, 0, 0);
  for (uint32_t i = 0; !e && i < n; i++) e = reserved(m, gs[i], 1);
  for (uint32_t i = 0; !e && i < n; i++) e = m->flags[gs[i]] & F_COMMIT ? MEM_TAKEN : to[i] && !page(m, to[i] - 1) ? MEM_PAGES : MEM_OK;
  for (uint32_t i = 0; !e && i < n; i++) if (to[i] && m->pageAttr[to[i] - 1] != (rights & CACHE)) for (uint32_t a = m->head[to[i] - 1]; !e && a; a = m->next[a - 1]) if (!holds(sorted, n, a - 1)) e = MEM_CACHE;
  uint32_t c = 0;
  for (uint32_t i = 0; !e && i < n; i++) if (!already(m, gs[i], to[i], rights)) cg[c] = gs[i], ct[c++] = to[i];
  // the numbers are ours from here (moving), ALL addresses too (busy): what was checked stays so while the GPU is waited for
  if (!e && c) {
    // Unified zero-wait map/unmap/replace path:
    //  - kind 0: mach_page == want_page -> O(1) reclaim / rights update (zero Mach VM calls, zero settle)
    //  - kind 1: mach_page != want_page, both settled -> immediate batched show()/hide() (zero settle)
    //  - kind 2: mach_page != want_page, either reached/pending -> mprotect(PROT_NONE) + F_DEFER_HIDE / F_DEFER_SHOW (zero settle)
    int defer_on = memDeferRemapEnabled();
    uint64_t sig = defer_on ? m->event.signaledValue : 0;
    uint32_t need_new = 0;
    if (defer_on) {
      for (uint32_t i = 0; i < c; i++) {
        uint32_t g = cg[i], dst = ct[i];
        DeferOp *ex = m->deferAt[g];
        uint32_t mach_p = ex ? ex->old_page : (m->cpu[g] && m->cpu[g] - 1 < HOST ? m->cpu[g] - 1 : MEM_NONE);
        uint32_t want_p = dst ? (dst - 1) : MEM_NONE;
        if (mach_p != want_p && (!pageSettledSig(m, mach_p, sig) || !pageSettledSig(m, want_p, sig)) && !ex) need_new++;
      }
      if (need_new && m->deferCount + need_new > DEFER_MAX) {
        drainDeferReady(m);
        sig = m->event.signaledValue;
        need_new = 0;
        for (uint32_t i = 0; i < c; i++) {
          uint32_t g = cg[i], dst = ct[i];
          DeferOp *ex = m->deferAt[g];
          uint32_t mach_p = ex ? ex->old_page : (m->cpu[g] && m->cpu[g] - 1 < HOST ? m->cpu[g] - 1 : MEM_NONE);
          uint32_t want_p = dst ? (dst - 1) : MEM_NONE;
          if (mach_p != want_p && (!pageSettledSig(m, mach_p, sig) || !pageSettledSig(m, want_p, sig)) && !ex) need_new++;
        }
      }
    }
    if (m->deferCount + need_new <= DEFER_MAX) {
      uint8_t *kind = malloc(c);
      uint32_t *imm_g = malloc(c * 8ull), *imm_to = imm_g ? imm_g + c : NULL;
      DeferOp **pool = need_new ? calloc(need_new, sizeof *pool) : NULL;
      int alloc_ok = kind && imm_g && (!need_new || pool);
      for (uint32_t i = 0; alloc_ok && i < need_new; i++) alloc_ok = (pool[i] = malloc(sizeof(DeferOp))) != NULL;
      if (!alloc_ok) {
        if (pool) { for (uint32_t i = 0; i < need_new; i++) free(pool[i]); free(pool); }
        free(imm_g); free(kind);
        e = MEM_FULL;
      } else {
        uint32_t imm_n = 0;
        for (uint32_t i = 0; i < c; i++) {
          uint32_t g = cg[i], dst = ct[i];
          DeferOp *ex = m->deferAt[g];
          uint32_t mach_p = ex ? ex->old_page : (m->cpu[g] && m->cpu[g] - 1 < HOST ? m->cpu[g] - 1 : MEM_NONE);
          uint32_t want_p = dst ? (dst - 1) : MEM_NONE;
          if (mach_p == want_p) {
            kind[i] = 0;
          } else if (!defer_on || (pageSettledSig(m, mach_p, sig) && pageSettledSig(m, want_p, sig))) {
            kind[i] = 1;
            imm_g[imm_n] = g;
            imm_to[imm_n++] = dst;
          } else {
            kind[i] = 2;
          }
        }
        int r = rightsOf((uint8_t)((rights & RIGHTS) | U_ON));
        if (__builtin_expect(m->cap_quiesce, 0)) r &= ~MEM_W;
        uint32_t ii = 0, ik;
        for (; ii < imm_n; ii = ik) {
          int mk = imm_to[ii] && marked(m, imm_to[ii] - 1);
          uint32_t runs = 1;
          for (ik = ii + 1; ik < imm_n && imm_g[ik] == imm_g[ik - 1] + 1 && !imm_to[ik] == !imm_to[ii] && (!imm_to[ik] || marked(m, imm_to[ik] - 1) == mk); ik++)
            runs += imm_to[ik] && !joins(m, imm_to[ik - 1], imm_to[ik]);
          if (!imm_to[ii]) { if (!hide(imm_g[ii], ik - ii)) break; }
          else if (!show(m, addressOf(imm_g[ii]), &imm_to[ii], ik - ii, runs, mk ? 0 : r)) break;
        }
        if (ii < imm_n) {
          ik = ii + 1; while (ik < imm_n && imm_g[ik] == imm_g[ik - 1] + 1) ik++;
          for (uint32_t j = 0; j < ik; j++) {
            uint32_t g = imm_g[j];
            DeferOp *ex = m->deferAt[g];
            if (ex) {
              uint32_t op = ex->old_page;
              if (op != MEM_NONE ? !alias(addressOf(g), owner(m, op), MEM_PAGE, 0) : !hide(g, 1)) die("lost-backing");
            } else {
              uint32_t b = m->cpu[g];
              if (b ? !alias(addressOf(g), owner(m, b - 1), MEM_PAGE, 0) : !hide(g, 1)) die("lost-backing");
              m->prot[g] = 0; apply(m, g, 1);
            }
          }
          for (uint32_t i = 0; i < need_new; i++) free(pool[i]);
          e = MEM_FULL;
        } else {
          // Coalesce PROT_NONE revocations for newly deferred granules before mutating tables.
          for (uint32_t i = 0; i < c;) {
            if (kind[i] != 2 || m->deferAt[cg[i]] || !m->prot[cg[i]]) { i++; continue; }
            uint32_t j = i + 1;
            while (j < c && kind[j] == 2 && !m->deferAt[cg[j]] && m->prot[cg[j]] && cg[j] == cg[j - 1] + 1) j++;
            if (mprotect((void *)addressOf(cg[i]), (uint64_t)(j - i) * MEM_PAGE, PROT_NONE)) die("lost-backing");
            i = j;
          }
          uint32_t pool_i = 0; int unpinned = 0;
          for (uint32_t i = 0; i < c; i++) {
            uint32_t g = cg[i], dst = ct[i];
            DeferOp *ex = m->deferAt[g];
            if (kind[i] == 0) {
              if (ex) {
                deferUnlink(m, ex);
                if (ex->old_page != MEM_NONE) { m->deferPin[ex->old_page]--; unpinned = 1; }
                free(ex);
              }
              if (dst) m->pageAttr[dst - 1] = (uint16_t)(rights & CACHE);
              link_(m, g, dst);
              if (ex || !dst) m->prot[g] = 0;
              memset(&m->unit[g * 16ull], dst ? (int)((rights & RIGHTS) | U_ON) : 0, 16);
              m->attr[g] = dst ? (uint16_t)(rights & ATTRS) : 0;
              __atomic_store_n(&m->flags[g], (uint8_t)(F_RES | (dst ? F_MAP : 0)), __ATOMIC_RELEASE);
              if (dst) apply(m, g, 1);
            } else if (kind[i] == 1) {
              if (ex) {
                deferUnlink(m, ex);
                if (ex->old_page != MEM_NONE) { m->deferPin[ex->old_page]--; unpinned = 1; }
                free(ex);
              }
              if (dst) m->pageAttr[dst - 1] = (uint16_t)(rights & CACHE);
              link_(m, g, dst);
              m->prot[g] = 0;
              memset(&m->unit[g * 16ull], dst ? (int)((rights & RIGHTS) | U_ON) : 0, 16);
              m->attr[g] = dst ? (uint16_t)(rights & ATTRS) : 0;
              __atomic_store_n(&m->flags[g], (uint8_t)(F_RES | (dst ? F_MAP : 0)), __ATOMIC_RELEASE);
              if (dst) {
                if (marked(m, dst - 1)) apply(m, g, 1);
                else for (int p = 0; p < 4; p++) setProt(m, (uint64_t)g * 4ull + (unsigned)p, r);
              }
            } else {
              uint32_t mach_p = ex ? ex->old_page : (m->cpu[g] && m->cpu[g] - 1 < HOST ? m->cpu[g] - 1 : MEM_NONE);
              uint32_t want_p = dst ? (dst - 1) : MEM_NONE;
              if (ex) {
                ex->new_page = want_p;
                ex->faults = 0;
              } else {
                DeferOp *d = pool[pool_i++];
                *d = (DeferOp){m->deferTail, NULL, g, mach_p, want_p, 0};
                if (m->deferTail) m->deferTail->next = d; else m->deferHead = d;
                m->deferTail = d;
                m->deferAt[g] = d;
                m->deferCount++;
                if (mach_p != MEM_NONE) m->deferPin[mach_p]++;
              }
              m->deferDirty = 1;
              if (dst) m->pageAttr[dst - 1] = (uint16_t)(rights & CACHE);
              link_(m, g, dst);
              m->prot[g] = 0;
              memset(&m->unit[g * 16ull], dst ? (int)((rights & RIGHTS) | U_ON) : 0, 16);
              m->attr[g] = dst ? (uint16_t)(rights & ATTRS) : 0;
              __atomic_store_n(&m->flags[g], (uint8_t)(F_RES | (dst ? (F_MAP | F_DEFER_SHOW) : F_DEFER_HIDE)), __ATOMIC_RELEASE);
            }
          }
          for (uint32_t i = pool_i; i < need_new; i++) free(pool[i]);
          if (unpinned) woken(m);
        }
        free(pool); free(imm_g); free(kind);
      }
    } else {
      for (uint32_t i = 0; i < n; i++) if (to[i]) m->pageAttr[to[i] - 1] = (uint16_t)(rights & CACHE);
      busy(m, gs, n, 1);
      flushDeferList(m, sorted, n, 2);
      e = change(m, cg, ct, c, rights, 0, 0);
      for (uint32_t i = 0; i < n; i++) if (!e) __atomic_store_n(&m->flags[gs[i]], (uint8_t)(F_RES | (to[i] ? F_MAP : 0)), __ATOMIC_RELEASE); else if (to[i] && page(m, to[i] - 1) && m->head[to[i] - 1]) m->pageAttr[to[i] - 1] = m->attr[m->head[to[i] - 1] - 1] & CACHE;
      busy(m, gs, n, 0);
    }
  }
  unlock(m); free(gs); return e;
}
MemErr memMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint32_t rights) { return map(m, va, NULL, pages, n, rights); }
MemErr memScatter(Mem *m, const uint64_t *va, const uint32_t *pages, uint32_t n, uint32_t rights) { return map(m, 0, va, pages, n, rights); }
// ---- faults
static int allowed(uint8_t u, uint32_t access) { return u & U_ON && !(u & MEM_GUARD) && u & access; }
static uint32_t backingAt(Mem *m, uint32_t g) { return m->cpu[g] ? m->cpu[g] : (m->gpu_fallback && (m->flags[g] & F_RES) ? m->gpu[g] : 0); }
static int unitAllowed(Mem *m, uint64_t a, uint32_t access) {
  if (allowed(m->unit[unitOf(a)], access)) return 1;
  if (!m->gpu_fallback || access == MEM_X) return 0;
  uint32_t g = grain(a);
  return !m->cpu[g] && m->gpu[g] && (m->flags[g] & F_RES);
}
static int hookLacks(const Mem *m, uint32_t p, uint32_t part, uint32_t access) { return (__atomic_load_n(&m->lacks[p * 4ull + part], __ATOMIC_ACQUIRE) & (access == MEM_W ? MEM_W : MEM_R)) != 0; }
static int lacksPart(const Mem *m, uint32_t p, uint32_t part, uint32_t access) { return hookLacks(m, p, part, access) || (guardTook(&m->guard, p, part) & access); }
static int lacksAt(Mem *m, uint64_t va, uint32_t access) { uint32_t b = backingAt(m, grain(va)); return b && b - 1 < HOST && lacksPart(m, b - 1, (uint32_t)(va % MEM_PAGE / HP), access); }
// Rights given back: a copy beside it sees the old byte or the new one, and both are right (the owners have answered already).
static void grantMask(Mem *m, uint32_t p, uint32_t mask, uint32_t access) {
  uint8_t keep = (uint8_t)(access == MEM_W ? 0 : ~MEM_R);
  for (uint32_t k = 0; k < 4; k++) if (mask >> k & 1u) __atomic_store_n(&m->lacks[p * 4ull + k], m->lacks[p * 4ull + k] & keep, __ATOMIC_RELEASE);
}
// The lock goes, then macOS is called for these granules of addresses.
static void outside(Mem *m, uint32_t *gb, uint32_t gn) {
  outBegin(m); unlock(m);
  (void)memRunsFlush(gb, gn, applyOut, m);
  outEnd(m);
}
// The host protection of page p after a grant, on every alias. Lets the lock go; `again`: and takes it back.
static void grantShow(Mem *m, uint32_t p, int again) {
  uint32_t gb[64], gn = 0, a = m->head[p];
  const XnTmCost *c = xnTmCost(); if (c) c->open(XN_COST_GRANT);
  for (; a && gn < 64; a = m->next[a - 1]) gb[gn++] = a - 1;
  for (; a; a = m->next[a - 1]) applyOut(m, a - 1, 1);   // rare: that many addresses for one page
  outside(m, gb, gn);
  if (c) c->close();
  if (again) lockOpen(m); // the caller looks at everything again
}
static uint32_t filterGrantedMask(Mem *m, uint32_t p, uint32_t part, int ok, const uint32_t revs[4]) {
  uint32_t req = (ok >= 0x10) ? ((uint32_t)ok & 0xFu) : (1u << part);
  req |= (1u << part);
  uint32_t gm = 0;
  for (uint32_t k = 0; k < 4; k++) if ((req >> k & 1u) && m->rev[p * 4ull + k] == revs[k]) gm |= 1u << k;
  return gm;
}
// The owners that took the access from a part: noted with the lock, asked without it. The touch hook is asked only for what
// its own table lacks. The texture guard hears of the write after the hook allows it.
typedef struct { MemTouch touch; void *ctx; Guard guard; int hook, asked; } Owners;
typedef struct {
  int ok;                 // the hook's answer; 1: it was not asked
  int hand;               // the hook wants this access done by hand
  uint32_t open;          // the parts the guard gives up
} Answer;
static Owners ownersIn(Mem *m, uint32_t p, uint32_t part, uint32_t access) {
  Owners o = {.touch = m->touch, .ctx = m->ctx, .hook = hookLacks(m, p, part, access)};
  m->touch_busy += (uint32_t)o.hook;
  if (guardTook(&m->guard, p, part) & access) {
    o.guard = m->guard; o.asked = 1; m->guard.busy++;
  }
  return o;
}
static Answer ownersAsk(const Owners *o, uint32_t p, uint32_t part, uint32_t access, int hand) {
  const uint32_t bit = 1u << part;
  Answer r = {.ok = !o->hook ? 1 : o->touch ? o->touch(o->ctx, p, part, access) : 0};
  if (!r.ok) return r;
  r.hand = r.ok == 2 && hand;
  if (o->asked) { const Guard *gd = &o->guard; r.open = ((gd->touch ? gd->touch(gd->ctx, p, part) : 0) | bit) & 15u; }
  return r;
}
static void ownersOut(Mem *m, const Owners *o) { m->touch_busy -= (uint32_t)o->hook; m->guard.busy -= (uint32_t)o->asked; }
// The guard gives up parts where no mark or protection overtook the answer.
// Short copies go on beside it: they see the old bits or the new ones (grantMask).
static void guardGrant(Mem *m, uint32_t p, const Answer *r, const uint32_t revs[4]) {
  for (uint32_t k = 0; k < 4; k++) if (r->open >> k & 1u && m->rev[p * 4ull + k] == revs[k]) __atomic_and_fetch(&m->guard.took[p], (uint8_t)~(1u << k), __ATOMIC_RELEASE);
}
// The marked parts of [va, end) that lack the access: the handler is asked about the first one, without the lock. 1: there was none, and
// the lock was never let go; 0: asked, look again; -1: the handler refused, *bad says where.
// An answer overtaken by a mark is void. The asker is then known to memMark, which holds back before it overtakes it again: for a time
// that doubles each round, so it ends longer than any handler that ends by itself, and a handler that needs the marking thread is no deadlock.
static _Thread_local uint32_t g_last_touch_src = 0;
uint32_t memLastTouchSrc(void) { return g_last_touch_src; }
// observer watch. A watched 16 KiB part of a physical page has no host rights (least), so the first guest
// access faults; host brackets check the table. Either way the first access clears the watch, restores the page's
// protection as the tables say, and reports [va, end) to the callback (under the lock; the callback must not block).
static void applyAliases(Mem *m, uint32_t p) { for (uint32_t a = m->head[p]; a; a = m->next[a - 1]) apply(m, a - 1, 1); }
static void watchHit(Mem *m, uint64_t va, uint64_t end, uint32_t access, uint32_t src) {
  uint32_t parts = 0, last = MEM_NONE; shut(m);
  for (uint64_t a = va; a < end; a = (a / HP + 1) * HP) {
    uint32_t b = backingAt(m, grain(a));
    if (!b || b - 1 >= HOST) continue;
    uint64_t i = (b - 1) * 4ull + a % MEM_PAGE / HP;
    if (!m->watch[i]) continue;
    m->watch[i] = 0; parts++;
    if (b - 1 != last) { applyAliases(m, b - 1); last = b - 1; }
  }
  if (parts && m->watch_fn) m->watch_fn(m->watch_ctx, va, (uint32_t)(end - va > 0xffffffffull ? 0xffffffffull : end - va), parts, access, src);
}
static void watchHitPage(Mem *m, uint32_t p, uint32_t p0, uint32_t p1, uint32_t access) {
  uint32_t parts = 0; shut(m);
  for (uint32_t part = p0; part <= p1 && part < 4; part++) if (m->watch[p * 4ull + part]) { m->watch[p * 4ull + part] = 0; parts++; }
  if (!parts) return;
  applyAliases(m, p);
  if (m->watch_fn) m->watch_fn(m->watch_ctx, (uint64_t)p * MEM_PAGE + p0 * HP, (p1 - p0 + 1) * (uint32_t)HP, parts, access, MEM_SRC_PAGE);
}
void memWatchEnable(Mem *m, MemWatchFn fn, void *ctx) {
  if (!m) return;
  lock(m);
  if (!m->watch) m->watch = table(HOST * 4ull);
  m->watch_fn = fn; m->watch_ctx = ctx;
  unlock(m);
}
uint32_t memWatchArm(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !bytes || !inside(va, bytes)) return 0;
  lock(m);
  uint32_t parts = 0, last = MEM_NONE;
  if (m->watch) for (uint64_t a = va, end = va + bytes; a < end; a = (a / HP + 1) * HP) {
    uint32_t b = backingAt(m, grain(a));
    if (!b || b - 1 >= HOST || !m->taken[b - 1]) continue;
    uint64_t i = (b - 1) * 4ull + a % MEM_PAGE / HP;
    if (m->watch[i]) continue;
    m->watch[i] = 1; parts++;
    if (b - 1 != last) { applyAliases(m, b - 1); last = b - 1; }
  }
  unlock(m);
  return parts;
}
static _Thread_local uint64_t g_last_touch_va = 0;
static _Thread_local uint32_t g_last_touch_bytes = 0;
static _Thread_local int g_last_touch_allow_by_hand = 0;
uint64_t memLastTouchRange(uint32_t *bytes, int *allow_by_hand) {
  if (bytes) *bytes = g_last_touch_bytes;
  if (allow_by_hand) *allow_by_hand = g_last_touch_allow_by_hand;
  return g_last_touch_va;
}
static uint8_t rangeParts(uint32_t g, uint64_t va, uint64_t end) {
  uint64_t g_lo = addressOf(g), g_hi = g_lo + MEM_PAGE;
  uint64_t r_lo = va > g_lo ? va : g_lo;
  uint64_t r_hi = end < g_hi ? end : g_hi;
  uint32_t p0 = (uint32_t)((r_lo % MEM_PAGE) / HP);
  uint32_t p1 = (uint32_t)(((r_hi - 1) % MEM_PAGE) / HP);
  return (uint8_t)(((1u << (p1 - p0 + 1u)) - 1u) << p0);
}
static void askerNote(Asker *who, uint32_t p, uint8_t pmask) {
  if (who->page == MEM_NONE || who->page == p) {
    who->page = p;
    who->parts |= pmask;
    return;
  }
  for (uint8_t i = 0; i < who->extra_n; i++) {
    if (who->extra_page[i] == p) {
      who->extra_parts[i] |= pmask;
      return;
    }
  }
  if (who->extra_n < ASKER_EXTRA_PAGES) {
    who->extra_page[who->extra_n] = p;
    who->extra_parts[who->extra_n] = pmask;
    who->extra_n++;
  } else {
    who->page = p;
    who->parts = pmask;
  }
}
static int byHandValid(Mem *m, const ByHandSpan *bh, uint64_t a) {
  uint32_t g = grain(a), part = (uint32_t)(a % MEM_PAGE / HP);
  for (uint32_t k = 0; k < bh->count; k++) {
    if (bh->grain[k] == g && bh->part[k] == part) {
      uint32_t p = bh->page[k];
      return m->taken[p] && backingAt(m, g) == p + 1 && m->rev[p * 4ull + part] == bh->rev[k];
    }
  }
  return 0;
}
static int ask(Mem *m, Asker *who, uint64_t va, uint64_t end, uint32_t access, int allow_by_hand, uint64_t *bad) {
  for (uint64_t a = va; a < end; a = (a / HP + 1) * HP) if (lacksAt(m, a, access)) {
    uint32_t g = grain(a), p = backingAt(m, g) - 1, part = (uint32_t)(a % MEM_PAGE / HP);
    uint8_t pmask = rangeParts(g, va, end), had_mask = 0;
    uint32_t revs[4];
    for (uint32_t k = 0; k < 4; k++) {
      revs[k] = m->rev[p * 4ull + k];
      if ((pmask >> k & 1u) && !(lacking(m, p, k) & access)) had_mask |= (uint8_t)(1u << k);
    }
    m->count.touches++;
    askerNote(who, p, pmask);
    uint64_t part_end = (a / HP + 1) * HP;
    if (part_end > end) part_end = end;
    g_last_touch_va = a;
    g_last_touch_bytes = (uint32_t)(part_end - a);
    g_last_touch_allow_by_hand = allow_by_hand;
    xnFltNote(XN_FLT_F_TOUCH);   // XNATIVE_FLT_HIST
    const Owners own = ownersIn(m, p, part, access); unlock(m);
    const uint64_t t_touch = __builtin_expect(g_xn_flt_hist_on, 0) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    const Answer ans = ownersAsk(&own, p, part, access, allow_by_hand);
    if (__builtin_expect(t_touch != 0, 0)) g_xn_flt_touch_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t_touch;
    lockOpen(m); ownersOut(m, &own); // the tables that copies read change only through grants from here on
    if (!ans.ok) { *bad = a; return -1; }
    if (ans.hand) {
      if (m->taken[p] && m->rev[p * 4ull + part] == revs[part] && backingAt(m, grain(a)) == p + 1) {
        // Who said "by hand" keeps the protection; the others give the part up.
        guardGrant(m, p, &ans, revs);
        if (own.asked) {   // the lock stays too: the caller goes on
          const XnTmCost *c = xnTmCost(); if (c) c->open(XN_COST_GRANT);
          for (uint32_t x = m->head[p]; x; x = m->next[x - 1]) applyOut(m, x - 1, 1);
          if (c) c->close();
        }
        int ok_u = 1;
        for (uint64_t u = va; ok_u && u < end; u = (u / MEM_UNIT + 1) * MEM_UNIT)
          if (!unitAllowed(m, u, access)) ok_u = 0;
        if (ok_u) return 2;
      }
      who->rounds++;
      return 0;
    }
    if (m->taken[p] && m->rev[p * 4ull + part] == revs[part]) {
      xnFltNote(XN_FLT_F_GRANT);
      guardGrant(m, p, &ans, revs);
      grantMask(m, p, own.hook ? filterGrantedMask(m, p, part, ans.ok, revs) : 0, access);
      for (uint32_t k = 0; k < 4; k++) {
        if ((had_mask >> k & 1u) && m->rev[p * 4ull + k] != revs[k] && (lacking(m, p, k) & access)) {
          who->rounds++;
          break;
        }
      }
      grantShow(m, p, 1);
    } else who->rounds++;
    return 0;
  }
  return 1;
}
static void askerIn(Mem *m, Asker *a) { *a = (Asker){.next = m->askers, .page = MEM_NONE, .rounds = 0, .parts = 0, .extra_n = 0}; m->askers = a; }
static void askerOut(Mem *m, Asker *a) { Asker **at = &m->askers; while (*at != a) at = &(*at)->next; *at = a->next; if (a->rounds) woken(m); }
static uint32_t overtaken(Mem *m, uint32_t p, uint32_t parts) {
  uint32_t r = 0;
  for (Asker *a = m->askers; a; a = a->next) {
    if (a->rounds <= r) continue;
    int hit = (a->page == p && (a->parts & parts) != 0);
    for (uint8_t i = 0; !hit && i < a->extra_n; i++)
      if (a->extra_page[i] == p && (a->extra_parts[i] & parts) != 0) hit = 1;
    if (hit) r = a->rounds;
  }
  return r;
}
// Record the page and revision of each part handled by hand, then recheck the whole span under the lock.
// Apply the same backoff across parts and granules to prevent livelock.
static int askHost(Mem *m, Asker *who, uint64_t va, uint64_t end, uint32_t access, uint64_t *bad, ByHandSpan *bh) {
  if (bh) bh->count = 0;
  uint64_t p0 = va / HP, p1 = (end - 1) / HP;
  uint64_t nparts = p1 - p0 + 1;
  if (nparts > BY_HAND_MAX_PARTS)
    return ask(m, who, va, end, access, 0, bad);
  if (nparts == 1) {
    int r = ask(m, who, va, end, access, 1, bad);
    if (r == 2 && bh) {
      uint32_t g = grain(va), bg = backingAt(m, g), part = (uint32_t)(va % MEM_PAGE / HP);
      if (bg && bg - 1 < HOST) {
        bh->grain[0] = g;
        bh->page[0] = bg - 1;
        bh->part[0] = (uint8_t)part;
        bh->rev[0] = m->rev[(bg - 1) * 4ull + part];
        bh->count = 1;
      }
    }
    return r;
  }

  int any_lacks = 0;
  for (uint64_t i = 0; i < nparts; i++) {
    uint64_t a = i == 0 ? va : (p0 + i) * HP;
    if (lacksAt(m, a, access)) { any_lacks = 1; break; }
  }
  if (!any_lacks) return 1;

  uint32_t init_bg[BY_HAND_MAX_PARTS], init_rev[BY_HAND_MAX_PARTS];
  uint8_t init_had[BY_HAND_MAX_PARTS];
  for (uint64_t i = 0; i < nparts; i++) {
    uint64_t a = i == 0 ? va : (p0 + i) * HP;
    uint32_t g = grain(a), bg = backingAt(m, g), part = (uint32_t)(a % MEM_PAGE / HP);
    init_bg[i] = bg;
    if (bg && bg - 1 < HOST) {
      uint32_t p = bg - 1;
      askerNote(who, p, (uint8_t)(1u << part));
      uint64_t idx = p * 4ull + part;
      init_rev[i] = m->rev[idx];
      init_had[i] = !(lacking(m, p, part) & access);
    } else {
      init_rev[i] = 0;
      init_had[i] = 0;
    }
  }

  ByHandSpan local_bh = {0};
  uint64_t bh_mask = 0;
  for (uint64_t i = 0; i < nparts; i++) {
    uint64_t a = i == 0 ? va : (p0 + i) * HP;
    if (!lacksAt(m, a, access)) continue;
    uint32_t g = grain(a);
    if (m->flags[g] & F_BUSY) return 0;
    uint64_t part_end = (p0 + i + 1) * HP;
    if (part_end > end) part_end = end;
    uint32_t rounds0 = who->rounds;
    int r = ask(m, who, a, part_end, access, 1, bad);
    if (r < 0) return r;
    if (r == 0) {
      int bumped = (who->rounds != rounds0);
      for (uint32_t k = 0; !bumped && k < local_bh.count; k++) {
        uint32_t kg = local_bh.grain[k], kp = local_bh.page[k];
        if (!m->taken[kp] || backingAt(m, kg) != kp + 1 || m->rev[kp * 4ull + local_bh.part[k]] != local_bh.rev[k])
          bumped = 1;
      }
      for (uint64_t j = 0; !bumped && j < nparts; j++) {
        if (!init_had[j] || !init_bg[j] || init_bg[j] - 1 >= HOST) continue;
        uint64_t aj = j == 0 ? va : (p0 + j) * HP;
        uint32_t gj = grain(aj), pj = init_bg[j] - 1, partj = (uint32_t)(aj % MEM_PAGE / HP);
        uint64_t idxj = pj * 4ull + partj;
        if (backingAt(m, gj) == init_bg[j] && m->rev[idxj] != init_rev[j] && (lacking(m, pj, partj) & access))
          bumped = 1;
      }
      if (bumped && who->rounds == rounds0) who->rounds++;
      return 0;
    }
    if (r == 2) {
      uint32_t bg = backingAt(m, g);
      if (!bg || bg - 1 >= HOST) { who->rounds++; return 0; }
      uint32_t p = bg - 1, part = (uint32_t)(a % MEM_PAGE / HP);
      uint32_t k = local_bh.count++;
      local_bh.grain[k] = g;
      local_bh.page[k] = p;
      local_bh.part[k] = (uint8_t)part;
      local_bh.rev[k] = m->rev[p * 4ull + part];
      bh_mask |= (1ull << i);
    }
  }

  if (!local_bh.count) return 1;

  for (uint32_t g = grain(va); g <= grain(end - 1); g++)
    if (m->flags[g] & F_BUSY) return 0;
  for (uint64_t u = va; u < end; u = (u / MEM_UNIT + 1) * MEM_UNIT)
    if (!unitAllowed(m, u, access)) return 0;
  for (uint32_t k = 0; k < local_bh.count; k++) {
    uint32_t kg = local_bh.grain[k], kp = local_bh.page[k];
    if (!m->taken[kp] || backingAt(m, kg) != kp + 1 || m->rev[kp * 4ull + local_bh.part[k]] != local_bh.rev[k]) {
      who->rounds++;
      return 0;
    }
  }
  for (uint64_t i = 0; i < nparts; i++) {
    if (bh_mask & (1ull << i)) continue;
    uint64_t a = i == 0 ? va : (p0 + i) * HP;
    if (!backingAt(m, grain(a)) || lacksAt(m, a, access)) {
      who->rounds++;
      return 0;
    }
  }
  if (bh) *bh = local_bh;
  return 2;
}
static int contiguous(Mem *m, uint64_t va, uint64_t bytes) { for (uint32_t g = grain(va); g < grain(va + bytes - 1); g++) { uint32_t b0 = backingAt(m, g), b1 = backingAt(m, g + 1); if (!b0 || !b1 || !joins(m, b0, b1)) return 0; } return 1; }
static MemVerdict faultAt(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access, int no_hand);
// A private mapping joins nonadjacent pages for this access without changing GPU addresses or waiting for GPU work.
MemVerdict memFault(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access) { return faultAt(m, addr, bytes, access, 0); }
MemVerdict memFaultNoHand(Mem *m, uint64_t addr, uint32_t bytes) { return faultAt(m, addr, bytes, MEM_W, 1); }
static MemVerdict faultAt(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access, int no_hand) {
  MemVerdict v = {MEM_FAULT_NOT_OURS, addr, NULL}; if (addr < MEM_LO || addr >= MEM_HI || !bytes || bytes > 64) return v;
  // Reads the tables and takes a hand (hand[] is the lock's own). A guard, a deferred page, a grant or a demoted page shuts the gate
  // in the function that changes it.
  lockOpen(m); m->count.faults++; uint64_t end = addr + bytes, bad; int asked = 0; Asker me_; askerIn(m, &me_);
  if (no_hand) for (uint64_t a = addr; a < end && a < MEM_HI; a = (a / MEM_UNIT + 1) * MEM_UNIT) if (!unitAllowed(m, a, MEM_W)) access = MEM_R; // a write grant covers reads; a read-only unit gets a read
  g_last_touch_src = MEM_SRC_CPU;
  if (__builtin_expect(m->watch != NULL, 0)) watchHit(m, addr, end, access, MEM_SRC_CPU);
  for (;;) {
    while (__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) waitMoved(m);
    for (uint32_t g = grain(addr); g <= grain(end - 1);) {
      if (m->flags[g] & F_BUSY) { waitMoved(m); g = grain(addr); } else g++;
    }
    for (int pass = 0; pass < 2; pass++) for (uint64_t a = addr; a < end; a = (a / MEM_UNIT + 1) * MEM_UNIT) { // every unit's right first; then the lowest guard is taken
      uint8_t *u = a < MEM_HI ? &m->unit[unitOf(a)] : NULL;
      int ok_u = u && (pass ? !(*u & MEM_GUARD) : ((*u & U_ON && *u & access) || (m->gpu_fallback && access != MEM_X && !m->cpu[grain(a)] && m->gpu[grain(a)] && (m->flags[grain(a)] & F_RES))));
      if (ok_u) continue;
      v.what = pass ? MEM_FAULT_GUARD : MEM_FAULT_TITLE; v.fault_addr = a; if (pass) { shut(m); m->count.guard++; *u &= (uint8_t)~MEM_GUARD; apply(m, grain(a), 1); }
      askerOut(m, &me_); unlock(m); return v;
    }
    ByHandSpan bh = {0};
    int got = (!no_hand && access != MEM_X)
        ? askHost(m, &me_, addr, end, access, &bad, &bh)
        : ask(m, &me_, addr, end, access, 0, &bad);
    if (got < 0) { v.what = MEM_FAULT_TITLE; v.fault_addr = bad; askerOut(m, &me_); unlock(m); return v; }
    if (!got) { asked = 1; continue; }
    if (got == 2) asked = 1;
    if (__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) continue;
    if (__builtin_expect(m->decouple, 0) && (access & MEM_W)) {
      int did_prom = 0;
      for (uint32_t g = grain(addr); g <= grain(end - 1); g++) {
        uint32_t bg = backingAt(m, g);
        if (bg && bg - 1u < HOST && demoteTrackAny(m, bg - 1u)) {
          if (ensureDemotedPagePromotedOnWriteLocked(m, bg - 1u)) did_prom = 1;
        }
      }
      if (did_prom) continue;
    }
    uint32_t g0 = grain(addr), g1 = grain(end - 1);
    int any_busy = 0;
    for (uint32_t g = g0; g <= g1; g++) if (m->flags[g] & F_BUSY) { any_busy = 1; break; }
    if (any_busy) continue;
    // Opportunistically materialize any already-settled F_DEFER_SHOW granule in [g0, g1] (zero wait).
    int defer_show_left = 0, any_live = 0, hit_hist = 0, hit_live = 0;
    for (uint32_t g = g0; g <= g1; g++) {
      DeferOp *d = m->deferAt[g];
      if (!d || d->new_page == MEM_NONE) continue;
      if (!(m->flags[g] & F_BUSY) && pageSettled(m, d->old_page) && pageSettled(m, d->new_page)) {
        materializeDefer(m, d);
        woken(m);
        xnFltNote(XN_FLT_F_DEFER);
      } else {
        defer_show_left = 1;
        // Include queued[] so pending-edit pages aren't misclassified as zero-blk HIST.
        int gpu_live = (d->old_page != MEM_NONE && d->old_page < HOST && (m->refs[d->old_page] != 0 || m->queued[d->old_page] != 0)) ||
                       (d->new_page != MEM_NONE && d->new_page < HOST && (m->refs[d->new_page] != 0 || m->queued[d->new_page] != 0));
        if (gpu_live) any_live = 1;
        if (access != MEM_X && !asked && got == 1) {
          uint32_t f = ++d->faults;
          if (!gpu_live) {
            if (f >= DEFER_FAULT_FLUSH_HIST) hit_hist = 1;
          } else {
            // Decay global live fault budget across completed ticket windows so sparse faults don't cause periodic hitches.
            if (m->deferLiveFaults == 0u || m->low >= m->deferLiveEpoch + 4ull) {
              m->deferLiveFaults = 0u;
              m->deferLiveEpoch = m->low;
            }
            m->deferLiveFaults++;
            if (f >= DEFER_FAULT_FLUSH_LIVE || m->deferLiveFaults >= DEFER_LIVE_FLUSH_BUDGET) {
              hit_live = 1;
            }
          }
        }
      }
    }
    // For straddling ranges, only flush on HIST threshold if NO granule in [g0, g1] is gpu_live.
    int want_flush = (access == MEM_X) || no_hand || hit_live || (!any_live && hit_hist); // no_hand: by hand cannot reach the new page
    if (defer_show_left && want_flush && (access == MEM_X || held(m, addressOf(g0), addressOf(g1 + 1), 1) != 2)) {
      // Settle & materialize the faulting granule(s) (plus all ready deferred ops before waking exec).
      busyRange(m, g0, g1 - g0 + 1, 1);
      flushDeferRange(m, g0, g1 - g0 + 1, 0);
      xnFltNote(XN_FLT_F_DEFER);
      busyRange(m, g0, g1 - g0 + 1, 0);
      if (any_live || hit_live) m->deferLiveFaults = 0;
      continue;
    }
    int can = 1; for (uint64_t a = addr; a < end; a = (a / HP + 1) * HP) can &= (m->cpu[grain(a)] != 0) && (protAt(m, (a - MEM_LO) / HP) & (access == MEM_W ? MEM_W : MEM_R)) != 0;
    if (!can && access != MEM_X) { // another thread's grant may stand in the tables and not on the host yet: its call, or this one
      applyOut(m, g0, g1 - g0 + 1);
      can = 1; for (uint64_t a = addr; a < end; a = (a / HP + 1) * HP) can &= (m->cpu[grain(a)] != 0) && (protAt(m, (a - MEM_LO) / HP) & (access == MEM_W ? MEM_W : MEM_R)) != 0;
    }
    if ((can && !asked) || access == MEM_X) { v.what = MEM_FAULT_RETRY; askerOut(m, &me_); unlock(m); return v; } // who asked gets its access now, by hand, which marks wait for: sent to retry it could be overtaken for ever
    if (no_hand) { // the access is unknown: retry after the grant (a mark meanwhile only means another fault); no host right: refuse
      v.what = can ? MEM_FAULT_RETRY : MEM_FAULT_NOT_OURS; m->count.no_hand += can; m->count.no_hand_refused += !can;
      askerOut(m, &me_); unlock(m); return v;
    }
    int h = 0; while (h < HANDS && m->hand[h].used) h++;
    if (h == HANDS) { waitMoved(m); continue; }
    if (h >= m->hands) m->hands = h + 1;
    uint32_t b0 = backingAt(m, g0), b1 = backingAt(m, g1);
    const uint32_t gp0 = !m->cpu[g0] && b0 && b0 - 1 < HOST ? b0 - 1 : MEM_NONE, gp1 = g1 != g0 && !m->cpu[g1] && b1 && b1 - 1 < HOST ? b1 - 1 : MEM_NONE;
    if (contiguous(m, addr, bytes)) {
      m->hand[h] = (Hand){1, pthread_self(), addr, bytes, g0, g1, 0, {gp0, gp1}}; v.what = MEM_FAULT_BY_HAND; m->count.by_hand += !can; // what the host page could not say
      v.hand = owner(m, b0 - 1) + addr % MEM_PAGE;
    } else { // over the border of two pages
      m->hand[h] = (Hand){2, pthread_self(), addr, bytes, g0, g1, 0, {gp0, gp1}};
      char *s = m->scratch + (unsigned)h * 2 * HP;
      if (!alias((uint64_t)s, owner(m, b0 - 1) + MEM_PAGE - HP, HP, 3) || !alias((uint64_t)s + HP, owner(m, b1 - 1), HP, 3)) die("lost-backing");
      m->hand[h].scratch = 1; m->hand[h].used = 1;
      v.what = MEM_FAULT_BY_HAND; m->count.by_hand += !can; v.hand = s + addr % HP;
    }
    askerOut(m, &me_); unlock(m); return v;
  }
}
void memFaultDone(Mem *m, uint64_t addr, uint32_t bytes) {
  lockOpen(m); /* gives back a hand; the scratch mapping is this hand's alone */ int h = 0; while (h < HANDS && !(m->hand[h].used == 1 && pthread_equal(m->hand[h].who, pthread_self()) && m->hand[h].addr == addr && m->hand[h].bytes == bytes)) h++;
  if (h == HANDS) die("bracket-leak");
  Hand *x = &m->hand[h];
  if (x->scratch && mmap(m->scratch + (unsigned)h * 2 * HP, 2 * HP, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) die("lost-backing");
  x->used = 0; while (m->hands && !m->hand[m->hands - 1].used) m->hands--;
  woken(m); unlock(m);
}
// ---- brackets
static uint32_t *pagesOf(Mem *m, uint32_t g0, uint32_t n, uint32_t *k) { uint32_t *p = malloc(n * 4ull + 4); *k = 0; for (uint32_t i = 0; p && i < n; i++) { uint32_t bg = backingAt(m, g0 + i); if (bg && bg - 1 < HOST) p[(*k)++] = bg - 1; } return p; }
void *memHostBegin(Mem *m, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  uint64_t none; if (!bad) bad = &none;
  Bracket *b = calloc(1, sizeof *b); if (!b) die("lost-backing");
  // Reads the tables, then puts a bracket in the list, which copies do not walk (brackets_by[]). Marks wait for brackets under the lock.
  lockOpen(m); for (Bracket *o = m->brackets; o; o = o->next) if (!o->is_pin && !o->is_page && pthread_equal(o->who, pthread_self())) { *bad = MEM_BRACKET_HELD; unlock(m); free(b); return NULL; }
  *bad = va; if (!bytes || va < MEM_LO || va >= MEM_HI) { unlock(m); free(b); return NULL; }
  uint64_t end = bytes <= MEM_HI - va ? va + bytes : MEM_HI; int got; Asker me_; askerIn(m, &me_);
  ByHandSpan bh = {0};
  void *at = NULL;
  g_last_touch_src = MEM_SRC_HOST;
  if (__builtin_expect(m->watch != NULL, 0)) watchHit(m, va, end, access, MEM_SRC_HOST);
  for (;;) {
    do {
      while (__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) waitMoved(m);
      for (uint32_t g = grain(va); g <= grain(end - 1);) if (m->flags[g] & F_BUSY) { waitMoved(m); g = grain(va); } else g++; // behind a change that waits, or its thread could not submit what the change waits behind
      *bad = va; while (*bad < end && unitAllowed(m, *bad, access)) *bad = (*bad / MEM_UNIT + 1) * MEM_UNIT;
      got = *bad < end ? -1 : end - va != bytes ? (*bad = MEM_HI, -1) : askHost(m, &me_, va, end, access, bad, &bh);
      if (got < 0) { askerOut(m, &me_); unlock(m); free(b); return NULL; }
      if (got == 2) {
        for (uint32_t g = grain(va); g <= grain(end - 1); g++) if (m->flags[g] & F_BUSY) { got = 0; break; }
      }
      if (got && __builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) got = 0;
      if (got && __builtin_expect(m->decouple, 0) && (access & MEM_W)) {
        for (uint32_t g = grain(va); g <= grain(end - 1); g++) {
          uint32_t bg = backingAt(m, g);
          if (bg && bg - 1u < HOST && demoteTrackAny(m, bg - 1u)) {
            (void)ensureDemotedPagePromotedOnWriteLocked(m, bg - 1u);
            got = 0;
          }
        }
      }
    } while (!got);
    uint32_t g0 = grain(va), n = grain(end - 1) - g0 + 1;
    if (contiguous(m, va, bytes)) {
      uint32_t pn = 0, *pages = NULL; int gpu_only = 0;
      for (uint32_t i = 0; i < n && m->gpu_fallback; i++) gpu_only |= !m->cpu[g0 + i];
      if (gpu_only && !(pages = pagesOf(m, g0, n, &pn))) die("lost-backing");
      *b = (Bracket){m->brackets, va, bytes, pthread_self(), NULL, pages, pn, 0, 0, (access & MEM_W) != 0, 0, 0}; m->brackets = b; ownAdd(m, b->who);
      at = owner(m, backingAt(m, g0) - 1) + va % MEM_PAGE;
      break;
    }
    // Non-contiguous: settle BEFORE inserting b into m->brackets so memMark never deadlocks waiting on b while we wait on GPU!
    uint32_t pn = 0; uint32_t *pages = pagesOf(m, g0, n, &pn);
    if (!pages) die("lost-backing");
    uint32_t *snap = malloc(n * 4ull); if (!snap) die("lost-backing");
    for (uint32_t i = 0; i < n; i++) snap[i] = backingAt(m, g0 + i);
    Change c; enter(m, &c, pages, pn); settle(m, &c, 6);
    int ok_now = !(__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W));
    for (uint32_t i = 0; ok_now && i < n; i++) if ((m->flags[g0 + i] & F_BUSY) || backingAt(m, g0 + i) != snap[i]) ok_now = 0;
    for (uint64_t a = va; ok_now && a < end; a = (a / MEM_UNIT + 1) * MEM_UNIT) if (!unitAllowed(m, a, access)) ok_now = 0;
    int lacked = 0;
    for (uint64_t a = va; ok_now && a < end; a = (a / HP + 1) * HP) if (lacksAt(m, a, access) && !byHandValid(m, &bh, a)) { ok_now = 0; lacked = 1; }
    if (!ok_now) { if (lacked) me_.rounds++; free(snap); leave(m, &c); free(pages); continue; }
    mach_vm_address_t view = 0;
    if (mach_vm_map(me(), &view, n * MEM_PAGE, 0, VM_FLAGS_ANYWHERE, 0, 0, 0, VM_PROT_NONE, 3, VM_INHERIT_NONE)) die("lost-backing");
    for (uint32_t i = 0; i < n; i++) if (!alias(view + i * MEM_PAGE, owner(m, snap[i] - 1), MEM_PAGE, 3)) die("lost-backing");
    free(snap);
    leave(m, &c);
    *b = (Bracket){m->brackets, va, bytes, pthread_self(), (char *)view, pages, pn, 0, 0, (access & MEM_W) != 0, 0, 0}; m->brackets = b; ownAdd(m, b->who);
    at = b->view + va % MEM_PAGE;
    break;
  }
  askerOut(m, &me_); unlock(m); return at;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t bytes) {
  lockOpen(m); /* takes a bracket out of the list; its view is its own */ Bracket **at = &m->brackets, **any = NULL; for (; *at; at = &(*at)->next) if (!(*at)->is_pin && !(*at)->is_page && (*at)->va == va && (*at)->bytes == bytes) { any = at; if (pthread_equal((*at)->who, pthread_self())) break; }
  if (*at) any = at;
  if (!any) die("bracket-leak");
  Bracket *b = *any; uint32_t g0 = grain(va), n = grain(va + bytes - 1) - g0 + 1; ownDrop(m, b->who);
  if (b->view) {
    Change c; enter(m, &c, b->pages, b->n);
    *any = b->next; wokenHold(m); // unlink b BEFORE settle() so memMark never deadlocks waiting on b while we wait on GPU!
    settle(m, &c, 6);
    mach_vm_deallocate(me(), (mach_vm_address_t)b->view, n * MEM_PAGE);
    leave(m, &c);
  } else {
    *any = b->next; wokenHold(m);
  }
  unlock(m); free(b->pages); free(b);
}

// A texture can own a different byte range in this same protected 16 KiB
// page. Keep asking the coherence tracker about *each* access. ask() checks
// the backing and mark revision for a one-access grant. Recheck everything
// else after the callback drops and reacquires the lock.
static int scalarReady(Mem *m, uint64_t addr, uint32_t access) {
  uint32_t g = grain(addr);
  if (!m->cpu[g] || (m->flags[g] & (F_BUSY | F_DEFER)) || m->cap_quiesce || m->watch) return 0;
  if (__builtin_expect(m->decouple, 0) && (access & MEM_W) && m->cpu[g] - 1u < HOST && demoteTrackAny(m, m->cpu[g] - 1u))
    return 0;
  return allowed(m->unit[unitOf(addr)], access);
}

// unaligned: any alignment inside one MEM_UNIT. scalarReady and the grant==1 recheck look at addr's unit and
// part only, and ask() answers 2 (by hand) from the first part alone, so an access may never span two units.
static int tryScalar(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access,
                     void (*perform)(void *, void *), void *arg, int protected_only, int unaligned) {
  if (!perform || (access != MEM_R && access != MEM_W) ||
      !bytes || bytes > (unaligned ? 32 : 8) || (bytes & (bytes - 1)) || !inside(addr, bytes) ||
      (unaligned ? addr / MEM_UNIT != (addr + bytes - 1) / MEM_UNIT : (addr & (bytes - 1)) != 0)) return 0;
  lockOpen(m); // reads the tables, then one access of at most 32 bytes, which its stripe orders against copies
  int ok = (!protected_only || !(protAt(m, (addr - MEM_LO) / HP) & access)) &&
           scalarReady(m, addr, access);
  if (ok && lacksAt(m, addr, access)) {
    uint64_t bad;
    Asker a;
    askerIn(m, &a);
    g_last_touch_src = MEM_SRC_CPU;
    int grant = ask(m, &a, addr, addr + bytes, access, 1, &bad);
    askerOut(m, &a);
    ok = grant >= 0 && scalarReady(m, addr, access) &&
         (grant == 2 || !lacksAt(m, addr, access));
  }
  if (ok) {
    char *p = owner(m, m->cpu[grain(addr)] - 1) + addr % MEM_PAGE;
    if (m->open) {
      CopyLocks locks = {0};
      copyAddRange(&locks, m->cpu[grain(addr)], addr, bytes);
#if XN_GATE_FAULT != 5
      copyLock(m, &locks);
#endif
      perform(arg, p);
#if XN_GATE_FAULT != 5
      copyUnlock(m, &locks);
#endif
    } else perform(arg, p);
  }
  unlock(m);
  return ok;
}

int memTryScalar(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access,
                 void (*perform)(void *, void *), void *arg) {
  return tryScalar(m, addr, bytes, access, perform, arg, 1, 0);
}

int memTryScalarUnaligned(Mem *m, uint64_t addr, uint32_t bytes, uint32_t access,
                          void (*perform)(void *, void *), void *arg) {
  return tryScalar(m, addr, bytes, access, perform, arg, 1, 1);
}

static void scalarStore64(void *arg, void *alias) {
  __atomic_store_n((uint64_t *)alias, *(uint64_t *)arg, __ATOMIC_RELEASE);
}

int memTryStore64(Mem *m, uint64_t addr, uint64_t value) {
  return tryScalar(m, addr, 8, MEM_W, scalarStore64, &value, 0, 0);
}

// A page with write tracking may still have an authoritative CPU copy.
// Do not break protection or grant any later stores. A successful CAS is
// the guest release store itself, even if a concurrent writer races us.
int memTrySameStore8(Mem *m, uint64_t addr, uint8_t value) {
  if (!inside(addr, 1)) return 0;
  lockOpen(m); // only reads; the exchange puts back the value that is there, on a part that copies may not write
  int ok = scalarReady(m, addr, MEM_W) && allowed(m->unit[unitOf(addr)], MEM_R) &&
           lacksAt(m, addr, MEM_W) && !lacksAt(m, addr, MEM_R);
  if (ok) {
    uint8_t *p = (uint8_t *)owner(m, m->cpu[grain(addr)] - 1) + addr % MEM_PAGE;
    uint8_t expected = value;
    ok = __atomic_compare_exchange_n(p, &expected, value, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
  }
  unlock(m);
  return ok;
}

// Bounded memmove for the CRT. Resolve both sides under one lock. Even
// disjoint guest VAs can alias the same backing, so use memmove on the
// owner addresses. Leave observability and permission changes to gcopy.
static char *moveSpan(Mem *m, uint64_t va, uint64_t n, uint32_t access) {
  uint32_t g = grain(va), bg = m->cpu[g];
  if (!bg || (m->flags[g] & (F_BUSY | F_DEFER))) return NULL;
  if (__builtin_expect(m->decouple, 0) && (access & MEM_W) && bg - 1u < HOST && demoteTrackAny(m, bg - 1u)) return NULL;
  for (uint64_t a = va; a < va + n; a = (a / MEM_UNIT + 1) * MEM_UNIT)
    if (!allowed(m->unit[unitOf(a)], access) || lacksAt(m, a, access)) return NULL;
  return owner(m, bg - 1) + va % MEM_PAGE;
}

int memDirect(const Mem *m, uint64_t va, uint64_t bytes, uint32_t access) {
  if (!inside(va, bytes) || va % HP + bytes > HP) return 0;
  if (__builtin_expect(m->watch != NULL || m->cap_quiesce, 0)) return 0;
  const uint64_t hp = (va - MEM_LO) / HP;
  return (__atomic_load_n(&m->prot[hp / 4], __ATOMIC_RELAXED) >> (hp % 4 * 2) & access) == access;
}

int memTryMove(Mem *m, uint64_t dst, uint64_t src, uint64_t n) {
  if (!n || n > MEM_UNIT || !inside(dst, n) || !inside(src, n) ||
      src % MEM_PAGE + n > MEM_PAGE || dst % MEM_PAGE + n > MEM_PAGE) return 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  int ok = !m->cap_quiesce && !m->watch;
  if (ok && ownBracket(m)) ok = 0;
  if (ok) {
    const char *s = moveSpan(m, src, n, MEM_R);
    char *d = moveSpan(m, dst, n, MEM_W);
    ok = s && d;
    if (ok && shared) {
      CopyLocks locks = {0};
      copyAddRange(&locks, m->cpu[grain(src)], src, n);
      copyAddRange(&locks, m->cpu[grain(dst)], dst, n);
      copyLock(m, &locks);
      memmove(d, s, (size_t)n);
      copyUnlock(m, &locks);
    } else if (ok) memmove(d, s, (size_t)n);
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}

int memTryFill(Mem *m, uint64_t dst, uint8_t val, uint64_t n) {
  if (!n || n > MEM_UNIT || !inside(dst, n) || dst % MEM_PAGE + n > MEM_PAGE) return 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  int ok = !m->cap_quiesce && !m->watch;
  if (ok && ownBracket(m)) ok = 0;
  if (ok) {
    char *d = moveSpan(m, dst, n, MEM_W);
    ok = d != NULL;
    if (ok && shared) {
      CopyLocks locks = {0};
      copyAddRange(&locks, m->cpu[grain(dst)], dst, n);
      copyLock(m, &locks);
      memset(d, val, (size_t)n);
      copyUnlock(m, &locks);
    } else if (ok) memset(d, val, (size_t)n);
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}

int memTryCmp(Mem *m, uint64_t a, uint64_t b, uint64_t n, int *out) {
  if (!n || n > MEM_UNIT || !out || !inside(a, n) || !inside(b, n) ||
      a % MEM_PAGE + n > MEM_PAGE || b % MEM_PAGE + n > MEM_PAGE) return 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  int ok = !m->watch;
  if (ok && ownBracket(m)) ok = 0;
  if (ok) {
    const char *pa = moveSpan(m, a, n, MEM_R);
    const char *pb = moveSpan(m, b, n, MEM_R);
    ok = pa && pb;
    if (ok && shared) {
      CopyLocks locks = {0};
      copyAddRange(&locks, m->cpu[grain(a)], a, n);
      copyAddRange(&locks, m->cpu[grain(b)], b, n);
      copyLock(m, &locks);
      *out = memcmp(pa, pb, (size_t)n);
      copyUnlock(m, &locks);
    } else if (ok) *out = memcmp(pa, pb, (size_t)n);
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}

uint32_t g_xn_host_direct;
static MemTitleCopy g_title_read, g_title_write;
static _Thread_local uint8_t t_title;
void memSetTitleCopy(MemTitleCopy read, MemTitleCopy write) { g_title_read = read; g_title_write = write; }
void memDirectThread(void) { t_title = 1; }
static inline int directTry(const Mem *m, uint64_t va, void *buf, uint64_t n, uint32_t access) {   // one host page at most
  if (!__atomic_load_n(&g_xn_host_direct, __ATOMIC_RELAXED) || !g_title_read || !t_title || !memDirect(m, va, n, access)) return 0;
  return access == MEM_R ? g_title_read((uintptr_t)buf, va, n) : g_title_write(va, (uintptr_t)buf, n);
}
static int copyTry(Mem *m, uint64_t va, void *buf, uint64_t n, uint32_t access) {
  uintptr_t b = (uintptr_t)buf;
  if (!n || n > 4096 || !inside(va, n) || va / MEM_PAGE != (va + n - 1) / MEM_PAGE) return 0;
  if (b < MEM_HI && b + n > MEM_LO) return 0; // never fault inside guest VA range while holding m->lock
  uint32_t g = grain(va);
  int shared = copyEnter(m);
  if (!shared) lock(m);
  uint32_t bg = backingAt(m, g);
  int ok = !(m->cap_quiesce && (access & MEM_W)) && bg && !(m->flags[g] & F_BUSY);
  if (ok && __builtin_expect(m->decouple, 0) && (access & MEM_W) && bg - 1u < HOST && demoteTrackAny(m, bg - 1u)) ok = 0;
  if (ok && ownBracket(m)) ok = 0;
  for (uint64_t a = va; ok && a < va + n; a = (a / MEM_UNIT + 1) * MEM_UNIT)
    ok = unitAllowed(m, a, access) != 0;
  for (uint64_t a = va; ok && a < va + n; a = (a / HP + 1) * HP)
    ok = !lacksAt(m, a, access);
  if (ok) {
    if (__builtin_expect(m->watch != NULL, 0)) watchHit(m, va, va + n, access, MEM_SRC_HOST);
    char *p = owner(m, bg - 1) + va % MEM_PAGE;
    CopyLocks locks = {0};
    if (shared) {
      copyAddRange(&locks, bg, va, n);
      copyLock(m, &locks);
    }
    if (access == MEM_W) memcpy(p, buf, (size_t)n);
    else memcpy(buf, p, (size_t)n);
    if (shared) copyUnlock(m, &locks);
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}
// The caller's buffer may be guest memory itself. The copy to or from it can then fault, and an owner asked in that fault may wait for the
// GPU, or for a thread that waits for this thread's bracket to end. So such bytes go through the stack, with no bracket open when the buffer is touched.
enum { BOUNCE = 4096 };
static int guestBuf(const void *buf, uint64_t n) { const uintptr_t b = (uintptr_t)buf; return b < MEM_HI && b + n > MEM_LO; }
static int hostRead(Mem *m, uint64_t va, void *dst, uint64_t bytes, uint64_t *bad);
static int hostWrite(Mem *m, uint64_t va, const void *src, uint64_t bytes, uint64_t *bad);
static int bounceRead(Mem *m, uint64_t va, char *dst, uint64_t bytes, uint64_t *bad) {
  char b[BOUNCE];
  for (uint64_t at = 0, k; at < bytes; at += k) {
    k = bytes - at > BOUNCE ? BOUNCE : bytes - at;
    if (!hostRead(m, va + at, b, k, bad)) return 0;
    memcpy(dst + at, b, (size_t)k);
  }
  return 1;
}
static int bounceWrite(Mem *m, uint64_t va, const char *src, uint64_t bytes, uint64_t *bad) {
  char b[BOUNCE];
  for (uint64_t at = 0, k; at < bytes; at += k) {
    k = bytes - at > BOUNCE ? BOUNCE : bytes - at;
    memcpy(b, src + at, (size_t)k);
    if (!hostWrite(m, va + at, b, k, bad)) return 0;
  }
  return 1;
}
int memHostRead(Mem *m, uint64_t va, void *dst, uint64_t bytes, uint64_t *bad) {
  uint64_t none; if (!bad) bad = &none;
  return __builtin_expect(bytes && guestBuf(dst, bytes), 0) ? bounceRead(m, va, dst, bytes, bad) : hostRead(m, va, dst, bytes, bad);
}
static int hostRead(Mem *m, uint64_t va, void *dst, uint64_t bytes, uint64_t *bad) {
  for (uint64_t at = 0, k; at < bytes; at += k) {
    if (va + at < va) { *bad = va; return 0; }
    k = HP - ((va + at) & (HP - 1));
    if (k > bytes - at) k = bytes - at;
    if (directTry(m, va + at, (char *)dst + at, k, MEM_R) || copyTry(m, va + at, (char *)dst + at, k, MEM_R)) continue;
    void *p = memHostBegin(m, va + at, k, MEM_R, bad);
    if (!p) return 0;
    memcpy((char *)dst + at, p, (size_t)k);
    memHostEnd(m, va + at, k);
  }
  return 1;
}
int memHostWrite(Mem *m, uint64_t va, const void *src, uint64_t bytes, uint64_t *bad) {
  uint64_t none; if (!bad) bad = &none;
  return __builtin_expect(bytes && guestBuf(src, bytes), 0) ? bounceWrite(m, va, src, bytes, bad) : hostWrite(m, va, src, bytes, bad);
}
static int hostWrite(Mem *m, uint64_t va, const void *src, uint64_t bytes, uint64_t *bad) {
  for (uint64_t at = 0, k; at < bytes; at += k) {
    if (va + at < va) { *bad = va; return 0; }
    k = HP - ((va + at) & (HP - 1));
    if (k > bytes - at) k = bytes - at;
    if (directTry(m, va + at, (void *)((const char *)src + at), k, MEM_W) || copyTry(m, va + at, (void *)((const char *)src + at), k, MEM_W)) continue;
    void *p = memHostBegin(m, va + at, k, MEM_W, bad);
    if (!p) return 0;
    memcpy(p, (const char *)src + at, (size_t)k);
    memHostEnd(m, va + at, k);
  }
  return 1;
}
// One aligned word in one step that loses no store of the title, on the way of copyTry: the gate that copies share, not the lock behind which pages change.
static uint32_t changeWord(void *at, uint32_t mask, uint32_t value) {
  uint32_t *p = at, was = __atomic_load_n(p, __ATOMIC_RELAXED);
  while (!__atomic_compare_exchange_n(p, &was, (was & ~mask) | (value & mask), 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}   // release: what was written before it is there first
  return was;
}
static int changeTry(Mem *m, uint64_t va, uint32_t mask, uint32_t value, uint32_t *was) {
  const int shared = copyEnter(m);
  if (!shared) lock(m);
  const uint32_t bg = backingAt(m, grain(va));
  int ok = !m->cap_quiesce && !m->watch && bg && !(m->flags[grain(va)] & F_BUSY);
  if (ok && __builtin_expect(m->decouple, 0) && bg - 1u < HOST && demoteTrackAny(m, bg - 1u)) ok = 0;
  if (ok) ok = !ownBracket(m) && unitAllowed(m, va, MEM_W) && !lacksAt(m, va, MEM_W);
  if (ok) {
    CopyLocks locks = {0};
    if (shared) { copyAddRange(&locks, bg, va, 4); copyLock(m, &locks); }
    *was = changeWord(owner(m, bg - 1) + va % MEM_PAGE, mask, value);
    if (shared) copyUnlock(m, &locks);
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}
int memHostChange32(Mem *m, uint64_t va, uint32_t mask, uint32_t value, uint32_t *found) {
  if ((va & 3) || !inside(va, 4)) return 0;
  uint32_t was = 0;
  if (!changeTry(m, va, mask, value, &was)) {
    void *p = memHostBegin(m, va, 4, MEM_W, NULL);
    if (!p) return 0;
    was = changeWord(p, mask, value);
    memHostEnd(m, va, 4);
  }
  *found = was;
  return 1;
}
MemPin *memPinCreate(Mem *m, uint64_t va, uint64_t bytes, uint32_t access, void **host_ptr, MemErr *why) {
  if (host_ptr) *host_ptr = NULL;
  if (why) *why = MEM_OK;
  if (!bytes || va < MEM_LO || va >= MEM_HI || bytes > MEM_HI - va) { if (why) *why = MEM_RANGE; return NULL; }
  Bracket *b = calloc(1, sizeof *b); if (!b) { if (why) *why = MEM_FULL; return NULL; }
  lock(m);
  uint64_t end = va + bytes, bad = va; int got; Asker me_; askerIn(m, &me_);
  void *at = NULL;
  g_last_touch_src = MEM_SRC_PIN;
  if (__builtin_expect(m->watch != NULL, 0)) watchHit(m, va, end, access, MEM_SRC_PIN);
  for (;;) {
    do {
      while (__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) waitMoved(m);
      for (uint32_t g = grain(va); g <= grain(end - 1);) if (m->flags[g] & F_BUSY) { waitMoved(m); g = grain(va); } else g++;
      bad = va; while (bad < end && allowed(m->unit[unitOf(bad)], access)) bad = (bad / MEM_UNIT + 1) * MEM_UNIT;
      got = bad < end ? -1 : ask(m, &me_, va, end, access, 0, &bad);
      if (got < 0) { askerOut(m, &me_); unlock(m); free(b); if (why) *why = MEM_NOT_COMMITTED; return NULL; }
      if (got && __builtin_expect(m->cap_quiesce, 0) && (access & MEM_W)) got = 0;
      if (got && __builtin_expect(m->decouple, 0)) {
        // Long-lived MemPin (e.g. GPU fence cells) must live on stable GPU slab backing before handing out host_ptr.
        uint32_t g0p = grain(va), g1p = grain(end - 1);
        for (uint32_t g = g0p; g <= g1p; g++) {
          uint32_t bg = m->cpu[g];
          if (!bg || bg - 1u >= HOST) continue;
          uint32_t pg = bg - 1u;
          if (demoteTrackAny(m, pg)) { (void)ensureDemotedPagePromotedOnWriteLocked(m, pg); got = 0; }
          else if (atomic_load_explicit(&m->gpu_slot[pg], memory_order_relaxed) == MEM_NONE) {
            (void)promotePagesLocked(m, &pg, 1u);
            got = 0;
          }
        }
      }
    } while (!got);
    uint32_t g0 = grain(va), n = grain(end - 1) - g0 + 1;
    if (contiguous(m, va, bytes)) {
      *b = (Bracket){m->brackets, va, bytes, pthread_self(), NULL, NULL, 0, 1, 0, (access & MEM_W) != 0, 0, 0}; m->brackets = b;
      at = owner(m, m->cpu[g0] - 1) + va % MEM_PAGE;
      break;
    }
    uint32_t pn = 0; uint32_t *pages = pagesOf(m, g0, n, &pn);
    if (!pages) die("lost-backing");
    uint32_t *snap = malloc(n * 4ull); if (!snap) die("lost-backing");
    memcpy(snap, &m->cpu[g0], n * 4ull);
    Change c; enter(m, &c, pages, pn); settle(m, &c, 7);
    int ok_now = !(__builtin_expect(m->cap_quiesce, 0) && (access & MEM_W));
    for (uint32_t i = 0; ok_now && i < n; i++) if ((m->flags[g0 + i] & F_BUSY) || m->cpu[g0 + i] != snap[i]) ok_now = 0;
    for (uint64_t a = va; ok_now && a < end; a = (a / MEM_UNIT + 1) * MEM_UNIT) if (!allowed(m->unit[unitOf(a)], access)) ok_now = 0;
    for (uint64_t a = va; ok_now && a < end; a = (a / HP + 1) * HP) if (lacksAt(m, a, access)) ok_now = 0;
    free(snap);
    if (!ok_now) { leave(m, &c); free(pages); continue; }
    mach_vm_address_t view = 0;
    if (mach_vm_map(me(), &view, n * MEM_PAGE, 0, VM_FLAGS_ANYWHERE, 0, 0, 0, VM_PROT_NONE, 3, VM_INHERIT_NONE)) die("lost-backing");
    for (uint32_t i = 0; i < n; i++) if (!alias(view + i * MEM_PAGE, owner(m, m->cpu[g0 + i] - 1), MEM_PAGE, 3)) die("lost-backing");
    leave(m, &c);
    *b = (Bracket){m->brackets, va, bytes, pthread_self(), (char *)view, pages, pn, 1, 0, (access & MEM_W) != 0, 0, 0}; m->brackets = b;
    at = b->view + va % MEM_PAGE;
    break;
  }
  askerOut(m, &me_); unlock(m);
  if (host_ptr) *host_ptr = at;
  return (MemPin *)b;
}
void memPinRelease(Mem *m, MemPin *pin) {
  if (!pin) return;
  Bracket *target = (Bracket *)pin;
  lock(m);
  Bracket **at = &m->brackets; while (*at && *at != target) at = &(*at)->next;
  if (!*at || !target->is_pin) die("pin-leak");
  uint32_t g0 = grain(target->va), n = grain(target->va + target->bytes - 1) - g0 + 1;
  if (target->view) {
    Change c; enter(m, &c, target->pages, target->n);
    *at = target->next; wokenHold(m);
    settle(m, &c, 7);
    mach_vm_deallocate(me(), (mach_vm_address_t)target->view, n * MEM_PAGE);
    leave(m, &c);
  } else {
    *at = target->next; wokenHold(m);
  }
  unlock(m); free(target->pages); free(target);
}
void memSetGpuFallback(Mem *m, int on) { lock(m); m->gpu_fallback = on != 0; unlock(m); }
// With exclusions held, shutdown returns once no call of the previous hook is in flight, so its
// owner may free what the hook touches. A hook call blocked on its owner (pt_mem: an excluded unit) must be woken
// first, or this waits for it.
void memSetTouch(Mem *m, MemTouch f, void *ctx) {
  lock(m); m->touch = f; m->ctx = ctx;
  while (m->touch_busy) { unlock(m); usleep(100); lock(m); }
  unlock(m);
}
void memPageTouchWrite(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) {
  if (!m || !bytes || p >= HOST || off >= MEM_PAGE) return;
  uint32_t end = off + bytes > MEM_PAGE ? (uint32_t)MEM_PAGE : off + bytes;
  uint32_t p0 = off / HP, p1 = (end - 1) / HP;
  g_last_touch_src = MEM_SRC_PAGE;
  for (uint32_t part = p0; part <= p1; part++) {
    lockOpen(m); // only reads, or grants, which copies may see at any time
    while (__builtin_expect(m->cap_quiesce, 0)) waitMoved(m);
    if (!m->taken[p]) { unlock(m); return; }
    if (__builtin_expect(m->decouple, 0) && demoteTrackAny(m, p)) (void)ensureDemotedPagePromotedOnWriteLocked(m, p);
    if (__builtin_expect(m->watch != NULL, 0) && part == p0) watchHitPage(m, p, p0, p1, MEM_W);
    if (lacking(m, p, part) & MEM_W) {
      uint32_t revs[4]; for (uint32_t k = 0; k < 4; k++) revs[k] = m->rev[p * 4ull + k];
      m->count.touches++;
      g_last_touch_va = (uint64_t)part * HP;
      g_last_touch_bytes = 0;
      g_last_touch_allow_by_hand = 0;
      const Owners own = ownersIn(m, p, part, MEM_W); unlock(m);
      const Answer ans = ownersAsk(&own, p, part, MEM_W, 0);
      lockOpen(m); ownersOut(m, &own);
      if (ans.ok && m->taken[p] && m->rev[p * 4ull + part] == revs[part]) {
        guardGrant(m, p, &ans, revs);
        grantMask(m, p, own.hook ? filterGrantedMask(m, p, part, ans.ok, revs) : 0, MEM_W);
        grantShow(m, p, 0);
        continue;
      }
    }
    unlock(m);
  }
}
void *memPageHostBegin(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) {
  if (!m || !bytes || p >= HOST || off >= MEM_PAGE) return NULL;
  uint32_t end = off + bytes > MEM_PAGE ? (uint32_t)MEM_PAGE : off + bytes;
  uint32_t p0 = off / HP, p1 = (end - 1) / HP;
  uint32_t pmask = ((1u << (p1 - p0 + 1u)) - 1u) << p0;
  Bracket *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  lockOpen(m); // as memHostBegin; a page bracket is not one that copies ask about
  Asker me_; askerIn(m, &me_);
  g_last_touch_src = MEM_SRC_PAGE;
  if (__builtin_expect(m->watch != NULL, 0) && m->taken[p]) watchHitPage(m, p, p0, p1, MEM_W);
  for (;;) {
    while (__builtin_expect(m->cap_quiesce, 0)) waitMoved(m);
    if (!m->taken[p]) { askerOut(m, &me_); unlock(m); free(b); return NULL; }
    if (__builtin_expect(m->decouple, 0) && demoteTrackAny(m, p)) {
      (void)ensureDemotedPagePromotedOnWriteLocked(m, p);
      continue;
    }
    int asked = 0;
    for (uint32_t part = p0; part <= p1; part++) {
      if (lacking(m, p, part) & MEM_W) {
        uint32_t revs[4]; uint8_t had_mask = 0;
        for (uint32_t k = 0; k < 4; k++) {
          revs[k] = m->rev[p * 4ull + k];
          if ((pmask >> k & 1u) && !(lacking(m, p, k) & MEM_W)) had_mask |= (uint8_t)(1u << k);
        }
        m->count.touches++;
        me_.page = p; me_.parts = (uint8_t)pmask;
        uint32_t plo = part * HP > off ? part * HP : off;
        uint32_t phi = (part + 1u) * HP < end ? (part + 1u) * HP : end;
        g_last_touch_va = plo;
        g_last_touch_bytes = phi > plo ? (phi - plo) : 0u;
        g_last_touch_allow_by_hand = 0;
        const Owners own = ownersIn(m, p, part, MEM_W); unlock(m);
        const Answer ans = ownersAsk(&own, p, part, MEM_W, 0);
        lockOpen(m); ownersOut(m, &own);
        if (!ans.ok) { askerOut(m, &me_); unlock(m); free(b); return NULL; }
        if (m->taken[p] && m->rev[p * 4ull + part] == revs[part]) {
          guardGrant(m, p, &ans, revs);
          grantMask(m, p, own.hook ? filterGrantedMask(m, p, part, ans.ok, revs) : 0, MEM_W);
          for (uint32_t k = 0; k < 4; k++)
            if ((had_mask >> k & 1u) && m->rev[p * 4ull + k] != revs[k] && (lacking(m, p, k) & MEM_W)) { me_.rounds++; break; }
          grantShow(m, p, 1);
        } else me_.rounds++;
        asked = 1;
        break;
      }
    }
    if (!asked && !__builtin_expect(m->cap_quiesce, 0)) break;
  }
  b->next = m->brackets; b->who = pthread_self(); b->is_page = 1; b->is_write = 1; b->page = p; b->page_parts = pmask;
  m->brackets = b;
  char *ptr = (m->decouple ? owner(m, p) : (m->ext[p / extPages(m)].base ? owner(m, p) : NULL));
  if (ptr) ptr += off;
  askerOut(m, &me_);
  if (!ptr) { m->brackets = b->next; free(b); }
  unlock(m);
  return ptr;
}
void memPageHostEnd(Mem *m, uint32_t p) {
  if (!m || p >= HOST) return;
  lockOpen(m); // takes a page bracket out of the list
  Bracket **at = &m->brackets, *found = NULL;
  while (*at) {
    if ((*at)->is_page && (*at)->page == p && pthread_equal((*at)->who, pthread_self())) {
      found = *at; *at = found->next; break;
    }
    at = &(*at)->next;
  }
  if (found) wokenHold(m);
  unlock(m);
  free(found);
}
// The last aliases of a mark or an arm: the lock goes, then macOS is called. A caller comes back when the protection stands.
static void markShow(Mem *m, uint32_t *gb, uint32_t gn) {
  outside(m, gb, gn);
}
// Who may still write or read these parts of page pg through an access granted earlier: by hand or in a bracket, on every alias (pins
// are not waited for). 0: nobody; 1: somebody: wait for a hold to end, at most *ns (0: no limit), then ask again; 2: a bracket of the calling
// thread, which no wait ends. revoke: a right is taken away, so an asker that marks keep overtaking goes first (`until`: see Asker).
static int inUse(Mem *m, uint32_t pg, uint32_t parts, int revoke, uint64_t t0, uint64_t *until, uint64_t *ns) {
  *ns = 0;
  uint32_t o = revoke ? overtaken(m, pg, parts) : 0; uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), w = t0 + (1000ull << (o < 20 ? o : 20)); if (o && w > *until) *until = w;
  if (o && t < *until) { *ns = *until - t; return 1; }
  for (Bracket *b = m->brackets; b; b = b->next)
    if (b->is_page && b->page == pg && (b->page_parts & parts)) return pthread_equal(b->who, pthread_self()) ? 2 : 1;
  for (uint32_t a = m->head[pg]; a; a = m->next[a - 1]) for (uint32_t p = 0; p < 4; p++) if (parts >> p & 1) { uint64_t at = addressOf(a - 1) + p * HP; int h = held(m, at, at + HP, 0); if (h) return h; }
  if (m->gpu_fallback) {
    for (int h = 0; h < m->hands; h++) {
      const Hand *x = &m->hand[h];
      if (x->used != 1) continue;
      const uint32_t p0 = (uint32_t)(x->addr % MEM_PAGE / HP), p1 = (uint32_t)((x->addr + x->bytes - 1) % MEM_PAGE / HP);
      const uint32_t up = 15u << p0 & 15u, down = 15u >> (3u - p1);   // of the first page from p0 on, of the last one up to p1
      if (x->gpu_page[0] == pg && (x->g0 == x->g1 ? up & down : up) & parts) return 1;
      if (x->gpu_page[1] == pg && down & parts) return 1;
    }
    for (Bracket *b = m->brackets; b; b = b->next)
      if (!b->is_pin && !b->is_page && bracketHas(b, pg, 1)) return pthread_equal(b->who, pthread_self()) ? 2 : 1;
  }
  return 0;
}
MemErr memMark(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts, uint32_t rights) {
  if (!n || !parts || parts > 15 || (rights != 0 && rights != MEM_R && rights != MEM_W && rights != (MEM_R | MEM_W))) return MEM_ALIGN;
  uint64_t until = 0, t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), ns; uint8_t lacks = rights & MEM_W ? 0 : rights & MEM_R ? MEM_W : MEM_R | MEM_W; lockOpen(m); // looks and waits first; shut before the marks change
again:
  for (uint32_t i = 0; i < n; i++) { // accesses by hand and brackets of these bytes end first, on every alias
    if (!page(m, pages[i])) { unlock(m); return MEM_PAGES; }
    int u = inUse(m, pages[i], parts, lacks != 0, t0, &until, &ns);
    if (u == 2) { unlock(m); return MEM_BUSY; }
    if (u) { waitHoldFor(m, ns); goto again; }
  }
  // Update the tables of every page first, then the alias grains in runs of
  // consecutive grains (one apply, so adjacent equal changes are one mprotect), not one apply per page per alias.
  uint32_t gb[512], gn = 0;
#if XN_GATE_FAULT != 6
  flipIn(m);
#endif
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t p = 0; p < 4; p++) if (parts >> p & 1) { __atomic_store_n(&m->lacks[pages[i] * 4ull + p], lacks, __ATOMIC_RELEASE); m->rev[pages[i] * 4ull + p]++; }
  flipOut(m);
  for (uint32_t i = 0; i < n; i++) {
    for (uint32_t a = m->head[pages[i]]; a; a = m->next[a - 1]) {
      if (gn == sizeof gb / sizeof gb[0]) { (void)memRunsFlush(gb, gn, applyOut, m); gn = 0; }
      gb[gn++] = a - 1;
    }
  }
  m->count.marks += n; markShow(m, gb, gn); return MEM_OK;
}
// The texture guard keeps its write protection separate from the touch hook.
void memSetGuard(Mem *m, MemGuardTouch touch, MemGuardFresh fresh, void *ctx) {
  if (!m) return;
  lock(m);
  Guard *gd = &m->guard;
  if (touch && !gd->took) { uint8_t *t = table(HOST); if (!t) die("guard-table"); __atomic_store_n(&gd->took, t, __ATOMIC_RELEASE); }
  gd->on = touch != NULL; gd->touch = touch; gd->fresh = touch ? fresh : NULL; gd->ctx = ctx;
  while (gd->busy) { unlock(m); usleep(100); lock(m); }
  if (!gd->on && gd->took) for (uint32_t p = 0; p < gd->end; p++) if (gd->took[p]) { __atomic_store_n(&gd->took[p], 0, __ATOMIC_RELEASE); applyAliases(m, p); } // nobody asks for them any more
  unlock(m);
}
const void *memPagePinRead(Mem *m, uint32_t p, uint32_t off, uint32_t bytes) {
  return m && bytes && off < MEM_PAGE && bytes <= MEM_PAGE - off ? memPagePin(m, p) : NULL;
}

MemErr memGuardProtect(Mem *m, const uint32_t (*arm)[2], uint32_t n) {
  if (!m) return MEM_ALIGN;
  for (uint32_t i = 0; i < n; i++) { if (arm[i][1] > 15) return MEM_ALIGN; if (arm[i][0] >= HOST) return MEM_PAGES; }
  uint64_t until = 0, t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), ns;
  lockOpen(m); // looks and waits first; copies out before the first arm that takes a right
  Guard *gd = &m->guard;
  if (!gd->on) { unlock(m); return MEM_NOT_RESERVED; }
  uint32_t gb[512], gn = 0; MemErr e = MEM_OK;
  for (uint32_t i = 0; i < n;) {
    const uint32_t p = arm[i][0], parts = arm[i][1];
    // Also for parts that lack the right already: an access by hand, or a bracket, may be under way under any owner's protection. A free page
    // has no users.
    int u = parts && page(m, p) ? inUse(m, p, parts, 1, t0, &until, &ns) : 0;
    if (u == 2) { e = MEM_BUSY; break; }
    if (u) { // the arms before this one take effect before the lock goes, so they need no second look
      (void)memRunsFlush(gb, gn, applyOut, m); gn = 0;
      waitHoldFor(m, ns);
      if (!gd->on) { e = MEM_NOT_RESERVED; break; }
      continue;
    }
#if XN_GATE_FAULT != 9
    flipIn(m);
#endif
    __atomic_store_n(&gd->took[p], (uint8_t)(gd->took[p] | parts), __ATOMIC_RELEASE);
    if (p >= gd->end) gd->end = p + 1;
    for (uint32_t k = 0; k < 4; k++) if (parts >> k & 1) m->rev[p * 4ull + k]++; // an answer computed before this grants nothing
    for (uint32_t a = m->head[p]; a; a = m->next[a - 1]) {
      if (gn == sizeof gb / sizeof gb[0]) { (void)memRunsFlush(gb, gn, applyOut, m); gn = 0; }
      gb[gn++] = a - 1;
    }
    i++;
  }
  flipOut(m); markShow(m, gb, gn); return e;
}
// never-waiting edits of the R bit of write-protected parts (W stays lacking). memMark
// waits for host brackets / by-hand accesses because a mark may take W away from an access in progress; neither of these
// touches W: a part that lacks W has no host write bracket or by-hand write in progress (both are granted W first), and
// a read in progress may finish (it began before the protection changed: a permitted race outcome). So they run on any
// thread -- the exec thread's pre-commit revocation included -- with only the mem lock (a leaf here). Every edited part's
// rev moves, so a touch answer computed before it can never grant access after it (filterGrantedMask).
// Lets the lock go.
static void markReadBitAliases(Mem *m, const uint32_t *pages, uint32_t n) {
  uint32_t gb[512], gn = 0;
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t a = m->head[pages[i]]; a; a = m->next[a - 1]) {
      if (gn == sizeof gb / sizeof gb[0]) { (void)memRunsFlush(gb, gn, applyOut, m); gn = 0; }
      gb[gn++] = a - 1;
    }
  markShow(m, gb, gn);
}
MemErr memMarkRevokeRead(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts) {
  if (!m || !n || !pages || !parts || parts > 15) return MEM_ALIGN;
  lockOpen(m);
  for (uint32_t i = 0; i < n; i++) if (!page(m, pages[i])) { unlock(m); return MEM_PAGES; }
  flipIn(m);
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t p = 0; p < 4; p++) {
      if (!(parts >> p & 1)) continue;
      uint8_t *l = &m->lacks[pages[i] * 4ull + p];
      if (*l & MEM_W) __atomic_store_n(l, *l | MEM_R, __ATOMIC_RELEASE);   // a writable part is not a landed-readable one: never touched here
      m->rev[pages[i] * 4ull + p]++;
    }
  flipOut(m);
  m->count.marks += n; markReadBitAliases(m, pages, n); return MEM_OK;
}
// ---- GPU
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  if (!n || va % MEM_PAGE) return MEM_ALIGN;
  if (!inside(va, n * MEM_PAGE)) return MEM_RANGE;
  Edit *x = malloc(sizeof *x + n * 4ull); if (!x) return MEM_FULL;
  *x = (Edit){NULL, before, grain(va), n}; for (uint32_t i = 0; i < n; i++) x->pages[i] = pages ? pages[i] : MEM_NONE;
  lock(m); if (before <= m->committed) die("ticket-order");
  MemErr e = reserved(m, x->grain, n); for (uint32_t i = 0; !e && i < n; i++) if (x->pages[i] != MEM_NONE && !page(m, x->pages[i])) e = MEM_PAGES;
  if (!e && m->decouple && pages) {
    // promote any host-only pages to GPU slabs in contiguous runs before queueing GPU map edit.
    if (!promotePagesLocked(m, x->pages, n)) e = MEM_FULL;
    if (!e) {
      e = reserved(m, x->grain, n);
      for (uint32_t i = 0; !e && i < n; i++) if (x->pages[i] != MEM_NONE && !page(m, x->pages[i])) e = MEM_PAGES;
    }
    if (!e) {
      // If any mapped page was previously RO-demoted at another VA (or CopyPageMappingsBatchX pool VA), restore its sparse window mappings too.
      for (uint32_t i = 0; i < n; i++) {
        uint32_t p = x->pages[i];
        if (p == MEM_NONE || !demoteTrackAny(m, p)) continue;
        MemDemoteTrack tr = m->demoted_gpu[p];
        uint8_t prev_st = atomic_load_explicit(&m->demote_state[p], memory_order_relaxed);
        demoteTrackClear(m, p);
        atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
        if (prev_st == DEMOTE_UNMAPPED || prev_st == DEMOTE_HOST) {
          for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS && tr.g[k] != 0u; k++) {
            uint32_t gk = tr.g[k] - 1u;
            if (m->gpu[gk] == p + 1u) {
              if (!queueDemoteReq(&m->promote_q, &m->promote_qn, &m->promote_qcap, gk, p)) die("lost-backing");
            }
          }
          atomic_store_explicit(&m->promote_pending, m->promote_qn, memory_order_release);
        }
        for (uint32_t a = m->head[p]; a; a = m->next[a - 1u]) apply(m, a - 1u, 1u);
      }
    }
  }
  if (!e) { for (uint32_t i = 0; i < n; i++) { stamp(m, x->grain + i); if (x->pages[i] != MEM_NONE) m->queued[x->pages[i]]++; } Edit **at = &m->edits; while (*at && (*at)->ticket <= before) at = &(*at)->next; x->next = *at; *at = x; }
  unlock(m); if (e) free(x);
  return e;
}
void memGpuCancelMaps(Mem *m, uint64_t before) {
  if (!m) return;
  lock(m);
  Edit **at = &m->edits;
  while (*at) {
    Edit *x = *at;
    if (x->ticket == before) {
      *at = x->next;
      for (uint32_t i = 0; i < x->n; i++) {
        if (x->pages[i] != MEM_NONE && m->queued[x->pages[i]] > 0) m->queued[x->pages[i]]--;
      }
      free(x);
    } else {
      at = &x->next;
    }
  }
  unlock(m);
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  xnPoolViewUse(va);
  if (!inside(va, bytes)) return 0;
  uint32_t s = slot(m, va); uint64_t at = va - base(m, s); if (bytes > (m->own + 1) * STEP - at) return 0;
  for (uint32_t g = grain(va), g1 = grain(va + bytes - 1); g <= g1; g++)
    if (!(__atomic_load_n(&m->flags[g], __ATOMIC_ACQUIRE) & F_RES)) return 0;
  return m->window_gpu[s] + at;
}
void *memGpuBuffer(Mem *m, uint64_t va, uint64_t bytes, uint64_t *offset) { if (!memGpuAddr(m, va, bytes)) return NULL; uint32_t s = slot(m, va); *offset = va - base(m, s); return m->window[s]; }
uint64_t memGpuTable(Mem *m) { return m->steer.gpuAddress; }
uint64_t memGpuWindowGeneration(const Mem *m) {
  return atomic_load_explicit(&m->windowGeneration, memory_order_acquire);
}
const uint64_t *memGpuWindowTableHost(Mem *m) { return (m && m->steer) ? (const uint64_t *)m->steer.contents : NULL; }
int memZeroClean(Mem *m) { const char *z = m->zero.contents; return !*z && !memcmp(z, z + 1, MEM_PAGE - 1); }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { uint32_t p = inside(va, 1) ? __atomic_load_n(&m->gpu[grain(va)], __ATOMIC_ACQUIRE) : 0; return p ? p - 1 : MEM_NONE; }
// The encoding thread is the only writer of refs. A mapped page keeps
// its heap resident through the ticket that uses it. The check orders
// copies through this dense view against the shader's sparse view.
uint32_t memGpuCopyPage(Mem *m, uint32_t p, void **buffer, uint64_t *offset) {
  if (!m || p >= HOST || !m->refs[p]) return MEM_BAR_UNBACKED;
  // A page mapped at several addresses is still one place in memory, and the check waits for everything around each copy.
  if (memLinPagePinned(&m->lin, p)) return MEM_BAR_SL;
  if (m->decouple) {
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
    if (gs == MEM_NONE) return MEM_BAR_UNBACKED;
    *buffer = m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].dense;
    *offset = (gs & MEM_SLAB_TILE_MASK) * MEM_PAGE;
  } else {
    const uint32_t ep = extPages(m);
    *buffer = (void *)m->ext[p / ep].dense;
    *offset = (p % ep) * MEM_PAGE;
  }
  return *buffer ? 0u : MEM_BAR_UNBACKED;
}
XnLedger *memLedger(Mem *m) { return m ? m->ledger : NULL; }
void *memGpuResidency(Mem *m) { return m ? m->resSet[XN_LEDGER_BUCKET_STATIC] : NULL; }
void *memGpuResidencyDynamic(Mem *m) { return m ? m->resSet[XN_LEDGER_BUCKET_DYNAMIC] : NULL; }
int memGpuRequestResidency(Mem *m) { // 1 if requested; 0 if the ledger lock was busy
  if (!m || !m->ledger) return 0;
  return xnLedgerTryRequestResidency(m->ledger);
}
typedef struct { uint32_t slot, ext, page, at, n; } Op; // window pages from `page` show extent pages from `at`, or nothing (ext MEM_NONE)
static int byPlace(const void *a, const void *b) { const Op *x = a, *y = b; return x->slot != y->slot ? (x->slot > y->slot) - (x->slot < y->slot) : x->ext != y->ext ? (x->ext > y->ext) - (x->ext < y->ext) : (x->page > y->page) - (x->page < y->page); }
#define EDIT_SKIP 0xfffffffeu
static uint32_t places(Mem *m, uint32_t grain, uint32_t p, Op *o) {   // one page in its window, and in the one before where it lies in both
  const uint64_t va = addressOf(grain);
  const uint32_t s = slot(m, va);
  const uint64_t at = va - base(m, s);
  uint32_t e = MEM_NONE, tile = 0u;
  if (p != MEM_NONE && m->decouple) {
    const uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
    if (gs == MEM_NONE) die("unpromoted-gpu-slot");
    e = gs >> MEM_SLAB_TILE_SHIFT;
    tile = gs & MEM_SLAB_TILE_MASK;
  } else if (p != MEM_NONE) {
    e = p / extPages(m);
    tile = p % extPages(m);
  }
  o[0] = (Op){s, e, (uint32_t)(at / MEM_PAGE), tile, 1};
  if (at >= STEP || !s || !m->window[s - 1]) return 1;
  o[1] = (Op){s - 1, e, (uint32_t)((at + m->own * STEP) / MEM_PAGE), tile, 1};
  return 2;
}
static uint32_t pieces(Op *o, uint32_t k) {   // sorted by window, extent and place; what lies side by side in both is one piece
  uint32_t n = 0;
  qsort(o, k, sizeof *o, byPlace);
  for (uint32_t i = 0; i < k; i++) {
    Op *l = n ? &o[n - 1] : NULL;
    if (l && l->slot == o[i].slot && l->ext == o[i].ext && l->page + l->n == o[i].page && (o[i].ext == MEM_NONE || l->at + l->n == o[i].at)) l->n++;
    else o[n++] = o[i];
  }
  return n;
}
static int blocked(Mem *m, uint64_t ticket) {
  if (!m->changes) return 0;
  int drops_moving = 0;
  for (Edit *x = m->edits; x && x->ticket <= ticket; x = x->next) {
    for (uint32_t i = 0; i < x->n; i++) {
      uint32_t p = x->pages[i];
      if (p != MEM_NONE && m->moving[p]) return 1;
      uint32_t old = m->gpu[x->grain + i];
      if (old && m->moving[old - 1] && (p == MEM_NONE || p != old - 1)) drops_moving = 1;
    }
  }
  if (drops_moving) return 0; // admit ref-dropping edit ticket so moving page's reach closes immediately
  for (Change *c = m->changes; c; c = c->next) for (uint32_t i = 0; i < c->n; i++) if (m->refs[c->pages[i]]) return 1;
  return 0;
}
typedef struct { uint32_t g0, g1; } EditSpan;
static int bySpan(const void *a, const void *b) {
  const EditSpan *x = a, *y = b;
  return x->g0 != y->g0 ? (x->g0 > y->g0) - (x->g0 < y->g0) : (x->g1 > y->g1) - (x->g1 < y->g1);
}
static int roomForPast(Mem *m, uint32_t n) { if (m->reachRoom - m->reachN >= n) return 1; uint32_t r = m->reachRoom ? m->reachRoom * 2 : 4096; while (r - m->reachN < n) r *= 2; Reach *more = realloc(m->reach, r * sizeof *more); if (!more) return 0; m->reach = more; m->reachRoom = r; return 1; }
static void pruneUnlanded(Mem *m, uint64_t landed) {
  while (m->unlandedHead && m->unlandedHead->ticket <= landed) {
    Edit *u = m->unlandedHead;
    m->unlandedHead = u->next;
    if (!m->unlandedHead) m->unlandedTail = NULL;
    free(u);
  }
}
// Pieces that are taken away. Later jobs go on seeing them until something is mapped on the queue, and behind every list of edits one mapping is flipped
// (memGpuSubmitEx, memGpuReplayUnlanded): from there on they are gone (tests/unit/test_away_gpu.m). So they are only taken away, gathered over all edits
// of a ticket in calls of up to 256 pieces, and leave before anything that is mapped behind them.
// Up to version 81 a dead extent was put over each piece first. It ended the same, but putting something over a mapped page costs the GPU about 4 us, taking it away 0.5: the 512 pages that
// the streaming pool gives back at once held the GPU up for 4 to 5 ms.
// 1, XNATIVE_PAGE_QUEUE: pages that only come to empty addresses go over the page queue, if there is one and the drawing queue is at least so many tickets behind.
enum { PAGE_QUEUE_BUSY = 8 };
uint32_t g_xn_page_queue;
__attribute__((constructor)) static void page_queue_env(void) { const char *v = getenv("XNATIVE_PAGE_QUEUE"); if (v && *v) g_xn_page_queue = *v == '1'; }
void memGpuPageQueue(Mem *m, void *queue) {
  if (!m || !queue) return;
  lock(m);
  // pageEvent is private to the GPU: a queue that waits for another one's SHARED event can sleep on for seconds (exec_metal.m, p2StartEvent).
  if (!m->pageQ && (m->pageEvent = [m->device newEvent]) && (m->pageDone = [m->device newSharedEvent])) m->pageQ = [(id<MTL4CommandQueue>)queue retain];
  unlock(m);
}
// Between two lists of page changes the queue has to wait for itself. If the first takes pages away and the second brings some, and nobody waits in between, now and then pages of the second are lost: their addresses
// read zeros until they are changed again (M5 Pro, macOS 27.2; about one such pair in 2,000, tests/unit/test_page_queue_gpu.m with BACK=12). exec leaves that wait out between tickets without GPU work, so it
// stands here in front of a list, if nobody has waited for the last one. Signals between the calls of one list that the queue doesn't wait for lose changes as well (planted fault 10), so a list is handed over in few
// large calls (applyWords) with nothing between them but whole waits, behind every CALLS_IN_A_ROW calls. Lists of up to 385 calls in one row lost nothing either (ROW=1000000); 64 stays well within that.
// A wait costs about 0.2 ms, a call 1 to 2 us: behind every 8th call, as first built, lists of 30 to 300 calls held the GPU up for 1 to 8 ms (ROWS).
enum { CALLS_IN_A_ROW = 64, PIECES_IN_A_CALL = 256 };
uint32_t g_xn_page_row = CALLS_IN_A_ROW, g_xn_page_call = PIECES_IN_A_CALL;   // only tests set them: other rows; fewer pieces in a call, so that a list of few pages becomes a long row
static void rowWait(Mem *m, id<MTL4CommandQueue> q) {
  const int r = q == m->pageQ;
  [q signalEvent:m->row[r].event value:++m->row[r].n];
  [q waitForEvent:m->row[r].event value:m->row[r].n];
  m->row[r].out = 0;
}
static void pageCall(Mem *m, id<MTL4CommandQueue> q, id<MTLBuffer> window, id<MTLHeap> heap, const MTL4UpdateSparseBufferMappingOperation *at, uint32_t n) {
  uint32_t *out = &m->row[q == m->pageQ].out;
  for (uint32_t c; n; n -= c, at += c) {
    c = n < g_xn_page_call ? n : g_xn_page_call;
    if (*out >= g_xn_page_row) rowWait(m, q);
    [q updateBufferMappings:window heap:heap operations:at count:c];
    ++*out;
    m->count.page_calls++;
  }
}
static void awayOut(Mem *m, id<MTL4CommandQueue> q) {
  for (Away *a = m->away; a < m->away + AWAY_LISTS; a++) {
    if (a->n) pageCall(m, q, m->window[a->slot], nil, a->at, a->n);
    a->n = 0;
  }
}
static void awayAdd(Mem *m, id<MTL4CommandQueue> q, uint32_t slot, NSRange tiles) {
  Away *to = NULL;   // a list for each window: a page near the border of two lies in both
  for (Away *a = m->away; a < m->away + AWAY_LISTS; a++) {
    if (a->n && a->slot == slot) { to = a; break; }
    if (!a->n && !to) to = a;
  }
  if (!to || to->n == AWAY_MOST) { awayOut(m, q); to = m->away; }
  to->slot = slot;
  to->at[to->n++] = (MTL4UpdateSparseBufferMappingOperation){MTLSparseTextureMappingModeUnmap, tiles, 0};
}
static void applyOpsList(Mem *m, id<MTL4CommandQueue> q, Op *o, uint32_t n, int count_edits) {
  MTL4UpdateSparseBufferMappingOperation list[256];
  for (uint32_t i = 0, k; i < n; i = k) {
    uint32_t c = 0;
    for (k = i; k < n && c < 256 && o[k].slot == o[i].slot && o[k].ext == o[i].ext; k++)
      list[c++] = (MTL4UpdateSparseBufferMappingOperation){MTLSparseTextureMappingModeMap, NSMakeRange(o[k].page, o[k].n), o[k].at};
    if (count_edits) m->count.gpu_edits += c;
    if (o[i].ext == MEM_NONE) {
      for (uint32_t j = 0; j < c; j++) awayAdd(m, q, o[i].slot, list[j].bufferRange);
      continue;
    }
    awayOut(m, q);
    pageCall(m, q, m->window[o[i].slot], m->decouple ? (id<MTLHeap>)m->slab_pool.slabs[o[i].ext].heap : m->ext[o[i].ext].heap, list, c);
  }
}
// The GPU may carry out two changes of one address the wrong way round if they stand in one list, about 1 of 200 (tests/unit/test_away_gpu.m, M5 Pro, macOS 27.2): then the new page is lost,
// or the one taken away stays, until somebody maps the address again. Nothing runs between the edits of a list. So where an address comes more than once, only its last word is handed over.
typedef struct { uint32_t grain, seq, page; } Word;
static int byGrainSeq(const void *a, const void *b) {
  const Word *x = a, *y = b;
  return x->grain != y->grain ? (x->grain > y->grain) - (x->grain < y->grain) : (x->seq > y->seq) - (x->seq < y->seq);
}
static uint32_t lastWords(const Edit *x, uint64_t ticket, Word *w, uint64_t *too_many) {   // of the edits up to ticket, by address
  uint32_t k = 0, n = 0;
  for (; x && x->ticket <= ticket; x = x->next)
    for (uint32_t i = 0; i < x->n; i++) if (x->pages[i] != EDIT_SKIP) { w[k] = (Word){x->grain + i, k, x->pages[i]}; k++; }
  qsort(w, k, sizeof *w, byGrainSeq);
  for (uint32_t i = 0; i < k; i++) if (i + 1 == k || w[i + 1].grain != w[i].grain) w[n++] = w[i];
  *too_many = k - n;
  return n;
}
// o: room for two places of each word.
static void applyWords(Mem *m, id<MTL4CommandQueue> q, const Word *w, uint32_t n, Op *o, int count_edits) {
  uint32_t k = 0;
  for (uint32_t i = 0; i < n; i++) if (w[i].page != EDIT_SKIP) k += places(m, w[i].grain, w[i].page, o + k);
  applyOpsList(m, q, o, pieces(o, k), count_edits);
}
static uint32_t planReqs(Mem *m, const DemoteReq *reqs, uint32_t count, int is_unmap, Op *o) {
  uint32_t k = 0, n = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint64_t va = addressOf(reqs[i].grain);
    uint32_t s = slot(m, va);
    uint64_t at = va - base(m, s);
    uint32_t e = MEM_NONE, tile = 0u;
    if (!is_unmap) {
      uint32_t gs = atomic_load_explicit(&m->gpu_slot[reqs[i].page], memory_order_acquire);
      if (gs == MEM_NONE) continue;
      e = gs >> MEM_SLAB_TILE_SHIFT;
      tile = gs & MEM_SLAB_TILE_MASK;
    }
    o[k++] = (Op){s, e, (uint32_t)(at / MEM_PAGE), tile, 1};
    if (at < STEP && s && m->window[s - 1]) o[k++] = (Op){s - 1, e, (uint32_t)((at + m->own * STEP) / MEM_PAGE), tile, 1};
  }
  qsort(o, k, sizeof *o, byPlace);
  for (uint32_t i = 0; i < k; i++) {
    Op *l = n ? &o[n - 1] : NULL;
    if (l && l->slot == o[i].slot && l->ext == o[i].ext && l->page + l->n == o[i].page && (o[i].ext == MEM_NONE || l->at + l->n == o[i].at)) l->n++;
    else o[n++] = o[i];
  }
  return n;
}
static void applyZeroNowhere(Mem *m, id<MTL4CommandQueue> q) {
  for (uint32_t i = 0, c; i < NOWHERE; i += c) {
    MTL4UpdateSparseBufferMappingOperation z[256];
    for (c = 0; c < 256 && i + c < NOWHERE; c++)
      z[c] = (MTL4UpdateSparseBufferMappingOperation){MTLSparseTextureMappingModeMap, NSMakeRange(i + c, 1), ZERO};
    pageCall(m, q, m->nowhere, m->dead, z, c);
  }
}
static int demoteEntryValidLocked(const Mem *m, uint32_t g, uint32_t p, int check_queued) {
  if (p >= HOST || !demoteTrackHas(m, p, g)) return 0;
  if (m->gpu[g] != p + 1u) return 0;
  if (check_queued && m->queued[p] != 0u) return 0;
  if (atomic_load_explicit(&m->demote_state[p], memory_order_relaxed) != DEMOTE_PENDING_UNMAP) return 0;
  if (atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) == MEM_NONE) return 0;
  if (memLinPagePinned(&m->lin, p)) return 0;
  const MemDemoteTrack *tr = &m->demoted_gpu[p];
  uint32_t cnt = 0u;
  for (uint32_t k = 0u; k < MEM_DEMOTE_MAX_REFS && tr->g[k] != 0u; k++) {
    uint32_t gk = tr->g[k] - 1u;
    if (m->gpu[gk] != p + 1u) return 0;
    cnt++;
  }
  if (cnt == 0u || m->refs[p] != cnt) return 0;
  return 1;
}
// ---- extents listed ahead of their first mapping (mem_list.h)
static int listWanted(void *ctx, uint32_t e) {
  Mem *m = ctx;
  lock(m);
  const int yes = !m->decouple && e < gpuExtCount(m) && m->ext[e].heap && !m->ext[e].resident;
  if (yes) atomic_fetch_add_explicit(&m->ext[e].pins, 1, memory_order_relaxed);   // until the mark: reap must not swap the heap meanwhile
  unlock(m);
  return yes;
}
static void listList(void *ctx, uint32_t e) { @autoreleasepool {
  Mem *m = ctx;
  lock(m); id<MTLHeap> h = [m->ext[e].heap retain]; unlock(m);
  if (!h) return;
  const uint64_t t0 = xnProfNowNs();
  xnLedgerSetResidentMtl(m->ledger, h, 1);
  xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);   // returns when a request covers every add so far
  const uint64_t ns = xnProfNowNs() - t0;
  uint64_t was = atomic_load_explicit(&m->list_ns_max, memory_order_relaxed);
  while (ns > was && !atomic_compare_exchange_weak_explicit(&m->list_ns_max, &was, ns, memory_order_relaxed, memory_order_relaxed)) {}
  [h release];
} }
static void listMark(void *ctx, uint32_t e) { Mem *m = ctx; lock(m); m->ext[e].resident = 1; atomic_fetch_sub_explicit(&m->ext[e].pins, 1, memory_order_release); unlock(m); }
uint32_t memGpuExtentPages(const Mem *m) { return m && !m->decouple ? extPages(m) : 0; }
int memGpuListExtent(Mem *m, uint32_t e) { return memListOne(&(MemListOps){m, listWanted, listList, listMark}, e); }
void memGpuListLate(Mem *m, uint32_t e) { memLateAdd(&m->late, e); }
void memGpuWatchExtent(Mem *m, uint32_t e) { if (e < gpuExtCount(m)) atomic_fetch_or_explicit(&m->watched[e / 64], 1ull << e % 64, memory_order_relaxed); }
void memGpuListStats(Mem *m, uint64_t *locked, uint64_t *ns_max) {
  *locked = atomic_load_explicit(&m->list_locked, memory_order_relaxed);
  *ns_max = atomic_load_explicit(&m->list_ns_max, memory_order_relaxed);
}
MemErr memGpuSubmit(Mem *m, void *queueHandle, uint64_t ticket, int *barrier) {
  return memGpuSubmitEx(m, queueHandle, ticket, barrier, NULL);
}
MemErr memGpuSubmitEx(Mem *m, void *queueHandle, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) { @autoreleasepool {
  id<MTL4CommandQueue> q = (id<MTL4CommandQueue>)queueHandle; if (barrier) *barrier = 0;
  if (hw0 && hw0->out_mode) *hw0->out_mode = MEM_HW0_DRAIN_NONE;
  { // this thread is the GPU table's (and refs') single writer: memGpuRangeBarFacts' lock-free reader
    const uintptr_t self = (uintptr_t)pthread_self();
    if (atomic_load_explicit(&m->exec_tid, memory_order_relaxed) != self)
      atomic_store_explicit(&m->exec_tid, self, memory_order_relaxed);
  }
  // A block of the game's pool that was handed out before it was listed: list it now, while no game thread waits for us.
  if (__builtin_expect(atomic_load_explicit(&m->late.n, memory_order_acquire) != 0, 0) && q && !atomic_load_explicit(&m->exitGate, memory_order_acquire))
    memLateDrain(&m->late, &(MemListOps){m, listWanted, listList, listMark});
  lock(m); if (ticket != m->committed + 1) die("ticket-order");
  if (m->unlandedHead && m->event) pruneUnlanded(m, m->event.signaledValue);
  if (blocked(m, ticket)) {
    uint64_t bt0 = xnProfNowNs();
    do { waitMoved(m); } while (blocked(m, ticket));
    xnProfAddMemBlocked(xnProfNowNs() - bt0);
  }
  if (q && atomic_load_explicit(&m->exitGate, memory_order_acquire)) q = nil; // EXIT-DRAIN: past the exit gate, the books alone. Asked after the wait above, which lets go of the lock
  if (ticket - m->low >= FLIGHT) { unlock(m); return MEM_FULL; }
  // Opportunistically materialize settled F_DEFER_HIDE / F_DEFER_SHOW granules BEFORE
  // applying m->edits (which bumps refs[new_p] 0->1) and BEFORE advancing m->committed
  // (relies on exec calling memGpuSubmit BEFORE encoding/submitting ticket work).
  // Only scan when deferDirty or low/sig actually advanced (drainDeferReady early-outs otherwise).
  if (m->deferHead) drainDeferReady(m);
#define EDIT_NOOP(x, i) (exact && m->gpu[(x)->grain + (i)] == ((x)->pages[i] == MEM_NONE ? 0u : (x)->pages[i] + 1u))
  uint32_t total = 0, most = 0, grew = 0, ne = 0, live = 0; int need_drain = 0, exact = 1;   // most: the pages the largest plan below has
  for (Edit *x = m->edits; x && x->ticket <= ticket; x = x->next) {
    total += x->n;
    ne++;
  }
  if (ne <= 256u) {
    for (Edit *x = m->edits; exact && x && x->ticket <= ticket; x = x->next)
      for (Edit *y = m->edits; exact && y != x; y = y->next)
        if (x->grain < y->grain + y->n && y->grain < x->grain + x->n) exact = 0;
  } else {
    EditSpan *sp = malloc((size_t)ne * sizeof *sp);
    if (!sp) {
      exact = 0;
    } else {
      uint32_t si = 0;
      for (Edit *x = m->edits; x && x->ticket <= ticket; x = x->next)
        sp[si++] = (EditSpan){x->grain, x->grain + x->n};
      qsort(sp, si, sizeof *sp, bySpan);
      for (uint32_t i = 1; i < si; i++) if (sp[i - 1].g1 > sp[i].g0) { exact = 0; break; }
      free(sp);
    }
  }
  for (Edit *x = m->edits; x && x->ticket <= ticket; x = x->next) {
    for (uint32_t i = 0; i < x->n; i++) {
      if (!EDIT_NOOP(x, i)) {
        live++;
        if (m->gpu[x->grain + i] != 0) need_drain = 1;
      }
    }
  }
  // filter internal decouple promote/demote sparse-window queues for this ticket.
  // NEVER drain decouple queues on non-primary hw!=0 or mapQ (skip_decouple_ops=1), which must not emit a hw0 barrier.
  const int run_decouple = m->decouple && !(hw0 && hw0->skip_decouple_ops);
  uint32_t prom_n = 0u, dem_n = 0u;
  if (run_decouple) {
    for (uint32_t i = 0u; i < m->promote_qn; i++) {
      uint32_t g = m->promote_q[i].grain, p = m->promote_q[i].page;
      if (m->gpu[g] == p + 1u && !demoteTrackAny(m, p) &&
          atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) != MEM_NONE) {
        m->promote_q[prom_n++] = m->promote_q[i];
      }
    }
    m->promote_qn = prom_n;
    atomic_store_explicit(&m->promote_pending, prom_n, memory_order_release);
    for (uint32_t i = 0u; i < m->demote_qn; i++) {
      uint32_t g = m->demote_q[i].grain, p = m->demote_q[i].page;
      if (demoteEntryValidLocked(m, g, p, 1)) {
        m->demote_q[dem_n++] = m->demote_q[i];
      } else if (p < HOST && demoteTrackHas(m, p, g) &&
                 atomic_load_explicit(&m->demote_state[p], memory_order_relaxed) == DEMOTE_PENDING_UNMAP) {
        demoteTrackClear(m, p);
        atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
      }
    }
    m->demote_qn = dem_n;
    atomic_store_explicit(&m->demote_pending_q, dem_n, memory_order_release);
    most = prom_n;
    if (dem_n > most) most = dem_n;
    live += prom_n + dem_n;
    if (dem_n > 0u) need_drain = 1;
  }
  if (total > most) most = total;
  Op *o = live ? malloc(most * 2ull * sizeof *o) : NULL;
  Word *words = live && q ? malloc((total + 1ull) * sizeof *words) : NULL;
  if (live && (!o || (q && !words) || !roomForPast(m, live))) { free(words); free(o); unlock(m); return MEM_FULL; }
  uint32_t nwords = 0;
  if (words) {
    uint64_t too_many = 0;
    nwords = lastWords(m->edits, ticket, words, &too_many);
    for (uint32_t i = 0; i < nwords && (exact || !m->decouple); i++)   // it ends as it was (decoupled, the GPU may be behind the books: then only as EDIT_NOOP has it)
      if (m->gpu[words[i].grain] == (words[i].page == MEM_NONE ? 0u : words[i].page + 1u)) words[i].page = EDIT_SKIP;
    m->count.page_lists_twice += too_many > 0;
    m->count.page_twice += too_many;
  }
  const uint64_t calls_before = m->count.page_calls;
  const uint32_t ep = extPages(m);
  for (Edit *x = m->edits; x && x->ticket <= ticket; x = x->next) {
    for (uint32_t i = 0; i < x->n; i++) {
      if (q && !EDIT_NOOP(x, i) && x->pages[i] != MEM_NONE) {
        if (m->decouple) {
          uint32_t gs = atomic_load_explicit(&m->gpu_slot[x->pages[i]], memory_order_acquire);
          if (gs == MEM_NONE) die("unpromoted-gpu-slot");
          MemSlab *sl = &m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT];
          if (!sl->resident) { sl->resident = 1; xnLedgerSetResidentMtl(m->ledger, (id<MTLHeap>)sl->heap, 1); grew = 1; }
        } else {
          Extent *e = &m->ext[x->pages[i] / ep];
          if (!e->resident) {
            e->resident = 1; xnLedgerSetResidentMtl(m->ledger, e->heap, 1); grew = 1;
            const uint32_t en = x->pages[i] / ep;
            if (atomic_load_explicit(&m->watched[en / 64], memory_order_relaxed) >> en % 64 & 1) atomic_fetch_add_explicit(&m->list_locked, 1, memory_order_relaxed);
          }
        }
      }
    }
  }
  if (m->decouple && q) {
    for (uint32_t i = 0u; i < prom_n; i++) {
      uint32_t gs = atomic_load_explicit(&m->gpu_slot[m->promote_q[i].page], memory_order_acquire);
      if (gs == MEM_NONE) continue;
      MemSlab *sl = &m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT];
      if (!sl->resident) { sl->resident = 1; xnLedgerSetResidentMtl(m->ledger, (id<MTLHeap>)sl->heap, 1); grew = 1; }
    }
  }
  if (grew) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP); // commit strictly before updateBufferMappings
  int drain_mode = MEM_HW0_DRAIN_NONE;
  if (live && need_drain && q) {
    // narrowed live remaps/unmaps pass an exact hw0 bound (hw0->hw0_wait_ev)
    // proven by map_live_req. Replace the full m->turn self-drain with either a complete skip (bound 0
    // or already signaled on hw0_event) or a precise [q waitForEvent:hw0_event value:hw0_wait_ev].
    // Non-narrowed runs, missing hw0_event, or internal demote_q keep full m->turn drain.
    if (hw0 && hw0->precise_hw0 && dem_n == 0u) {
      const uint64_t w_ev = hw0->hw0_wait_ev;
      id<MTLEvent> h0ev = (__bridge id<MTLEvent>)hw0->hw0_event;
      if (w_ev == 0ull || hw0->hw0_done_ev >= w_ev) {
        drain_mode = MEM_HW0_DRAIN_SKIP;
      } else if (h0ev && [h0ev conformsToProtocol:@protocol(MTLSharedEvent)] &&
                 ((id<MTLSharedEvent>)h0ev).signaledValue >= w_ev) {
        drain_mode = MEM_HW0_DRAIN_SKIP;
      } else if (h0ev) {
        if (hw0->note_hw0_wait) hw0->note_hw0_wait(hw0->note_hw0_wait_ctx, w_ev);
        [q waitForEvent:h0ev value:w_ev];
        drain_mode = MEM_HW0_DRAIN_WAIT;
      } else {
        xnAtomicMaxU64(&m->turnWaitMax, ticket);
        [q signalEvent:m->turn value:ticket];
        [q waitForEvent:m->turn value:ticket];
        drain_mode = MEM_HW0_DRAIN_FULL;
      }
    } else {
      xnAtomicMaxU64(&m->turnWaitMax, ticket);
      [q signalEvent:m->turn value:ticket];
      [q waitForEvent:m->turn value:ticket];
      drain_mode = MEM_HW0_DRAIN_FULL;
    }
  }
  if (drain_mode == MEM_HW0_DRAIN_FULL) m->row[0].out = 0;
  if (live && q) {
    xnProfAddMemDrain(drain_mode == MEM_HW0_DRAIN_FULL ? 1 : 0);
    if (drain_mode == MEM_HW0_DRAIN_SKIP) xnProfAddMemPreciseHw0(0);
    else if (drain_mode == MEM_HW0_DRAIN_WAIT) xnProfAddMemPreciseHw0(1);
  }
  if (hw0 && hw0->out_mode) *hw0->out_mode = drain_mode;
  if (q && m->editQ != queueHandle) { m->editQ = queueHandle; m->ownTicket = m->lastEventTicket; m->ownWaited = 0; }   // another queue: it has waited for none of the lists before
  // Nothing is replaced: every address is empty in the books. But until the drawing queue is past the last list that took a page away, such an address can still show its old page on the GPU,
  // and that list would take the new one. Then, and without a page queue, the drawing queue gets this list as well. Also when it has little left to do: it would stand still all the same.
  id<MTL4CommandQueue> pq = q;
  if (live && q && !need_drain && m->pageQ && m->zeroAt && !m->decouple && ticket - m->low >= PAGE_QUEUE_BUSY && __atomic_load_n(&g_xn_page_queue, __ATOMIC_RELAXED)) {
    if (m->event.signaledValue >= m->awayTicket) pq = m->pageQ; else m->count.page_lists_held++;
  }
  int did = 0;
  for (Edit *x; (x = m->edits) && x->ticket <= ticket;) {
    int x_live = 0;
    for (uint32_t i = 0; i < x->n; i++) {
      if (EDIT_NOOP(x, i)) {
        if (x->pages[i] != MEM_NONE) m->queued[x->pages[i]]--;
        x->pages[i] = EDIT_SKIP;
      } else {
        x_live = 1;
      }
    }
    if (x_live) {
      for (uint32_t i = 0; i < x->n; i++) {
        uint32_t p = x->pages[i];
        if (p == EDIT_SKIP) continue;
        uint32_t old = m->gpu[x->grain + i];
        if (p != MEM_NONE) {
          m->queued[p]--; uint32_t nr = ++m->refs[p]; if (nr == 1u) m->since[p] = ticket;
          if (q) {
            m->editAt[p] = ticket;
            if (m->decouple) {
              uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
              if (gs != MEM_NONE) m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].edit = ticket;
            } else {
              m->ext[p / ep].edit = ticket;
            }
          }
        }
        if (old && q) {
          uint32_t op = old - 1u;
          m->editAt[op] = ticket;
          if (m->decouple) {
            uint32_t ogs = atomic_load_explicit(&m->gpu_slot[op], memory_order_acquire);
            if (ogs != MEM_NONE) m->slab_pool.slabs[ogs >> MEM_SLAB_TILE_SHIFT].edit = ticket;
          } else {
            m->ext[op / ep].edit = ticket;
          }
        }
        if (old) {
          uint32_t op = old - 1u;
          uint32_t nr = --m->refs[op];
          if (m->decouple && demoteTrackAny(m, op)) {
            demoteTrackRemove(m, op, x->grain + i);
            if (nr == 0u || !demoteTrackAny(m, op)) {
              demoteTrackClear(m, op);
              atomic_store_explicit(&m->demote_state[op], DEMOTE_NONE, memory_order_release);
            }
          }
          if (!nr) { forget(m, op);
          if (m->since[op] < ticket) { uint32_t r = m->reachFree; if (r) m->reachFree = m->reach[r - 1].next; else r = ++m->reachN; m->reach[r - 1] = (Reach){op, m->hist[op], m->since[op], ticket - 1}; m->hist[op] = r; } }
        }
        uint32_t new_g = p == MEM_NONE ? 0u : p + 1u;
        if (m->decouple) gpuLink_(m, x->grain + i, old, new_g);
        __atomic_store_n(&m->gpu[x->grain + i], new_g, __ATOMIC_RELEASE);
        stamp(m, x->grain + i);
      }
      __atomic_store_n(&m->tableGen, m->tableGen + 1u, __ATOMIC_RELEASE);   // memGpuTableGen (single writer)
      did = 1;
    }
    m->edits = x->next;
    // retain live GPU edits until m->event.signaledValue >= ticket so hw0 recovery can replay
    // unlanded mapping edits onto the replacement queue without failing closed.
    if (x_live && q) {
      x->ticket = ticket;
      x->next = NULL;
      if (m->unlandedTail) m->unlandedTail->next = x; else m->unlandedHead = x;
      m->unlandedTail = x;
    } else {
      free(x);
    }
  }
#undef EDIT_NOOP
  if (live && pq && m->row[pq == m->pageQ].out) rowWait(m, pq);
  if (words) applyWords(m, pq, words, nwords, o, 1);   // no queue: the books alone
  free(words);
  // apply internal decouple promote_q (re-map) and demote_q (sparse unmap) strictly under R1.
  if (run_decouple && (prom_n > 0u || dem_n > 0u)) {
    if (prom_n > 0u) {
      // Re-validate after m->edits ran so a same-ticket unmap/remap on g is never clobbered by a stale promote_q entry.
      uint32_t prom_live = 0u;
      for (uint32_t i = 0u; i < prom_n; i++) {
        uint32_t g = m->promote_q[i].grain, p = m->promote_q[i].page;
        if (m->gpu[g] == p + 1u && !demoteTrackAny(m, p) &&
            atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) != MEM_NONE) {
          m->promote_q[prom_live++] = m->promote_q[i];
        }
      }
      if (prom_live > 0u) {
        if (q) {
          uint32_t nop = planReqs(m, m->promote_q, prom_live, 0, o);
          applyOpsList(m, q, o, nop, 1);
          for (uint32_t i = 0u; i < prom_live; i++) {
            uint32_t p = m->promote_q[i].page;
            m->editAt[p] = ticket;
            uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
            if (gs != MEM_NONE) m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].edit = ticket;
            Edit *ue = malloc(sizeof *ue + 4ull);
            if (ue) {
              *ue = (Edit){NULL, ticket, m->promote_q[i].grain, 1u};
              ue->pages[0] = p;
              if (m->unlandedTail) m->unlandedTail->next = ue; else m->unlandedHead = ue;
              m->unlandedTail = ue;
            }
          }
        }
        did = 1;
      }
      m->promote_qn = 0u;
      atomic_store_explicit(&m->promote_pending, 0u, memory_order_release);
    }
    if (dem_n > 0u) {
      // Re-validate after m->edits ran so a same-ticket remap/unmap on g can never be clobbered by a stale demote_q entry.
      uint32_t dem_live = 0u;
      for (uint32_t i = 0u; i < dem_n; i++) {
        uint32_t g = m->demote_q[i].grain, p = m->demote_q[i].page;
        if (demoteEntryValidLocked(m, g, p, 1)) {
          m->demote_q[dem_live++] = m->demote_q[i];
        } else if (p < HOST && demoteTrackHas(m, p, g) &&
                   atomic_load_explicit(&m->demote_state[p], memory_order_relaxed) == DEMOTE_PENDING_UNMAP) {
          demoteTrackClear(m, p);
          atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
        }
      }
      if (dem_live > 0u) {
        if (q) {
          uint32_t nop = planReqs(m, m->demote_q, dem_live, 1, o);
          applyOpsList(m, q, o, nop, 1);
        }
        for (uint32_t i = 0u; i < dem_live; i++) {
          uint32_t g = m->demote_q[i].grain, p = m->demote_q[i].page;
          if (q) {
            m->editAt[p] = ticket;
            uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
            if (gs != MEM_NONE) m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].edit = ticket;
            Edit *ue = malloc(sizeof *ue + 4ull);
            if (ue) {
              *ue = (Edit){NULL, ticket, g, 1u};
              ue->pages[0] = MEM_NONE;
              if (m->unlandedTail) m->unlandedTail->next = ue; else m->unlandedHead = ue;
              m->unlandedTail = ue;
            }
          }
          if (demoteTrackHas(m, p, g))
            atomic_store_explicit(&m->demote_state[p], DEMOTE_UNMAPPED, memory_order_release);
        }
        did = 1;
      }
      m->demote_qn = 0u;
      atomic_store_explicit(&m->demote_pending_q, 0u, memory_order_release);
    }
  }
  if (did) { m->deferDirty = 1; if (barrier) *barrier = 1; }
  if (q) awayOut(m, q);
  if (pq != q) {
    // The page queue only waits for itself, so this is over within a fraction of a millisecond. The drawing queue finds it done when it comes here, and says so for everybody else.
    [pq signalEvent:m->pageEvent value:ticket];
    [pq signalEvent:m->pageDone value:ticket];
    [pq waitForEvent:m->pageDone value:ticket];
    m->row[1].out = 0;
    [q waitForEvent:m->pageEvent value:ticket];
    m->pageTicket = ticket;
    m->count.page_lists_beside++;
  } else if (live && q) {
    MTL4UpdateSparseBufferMappingOperation z = {MTLSparseTextureMappingModeMap, NSMakeRange((2ull << 30) / MEM_PAGE - 1, 1), m->flip ^= 1}; pageCall(m, q, m->nowhere, m->dead, &z, 1); // past what an entry of the table reaches
    m->ownTicket = ticket;
    if (need_drain) m->awayTicket = ticket;
  }
  if (live && q) {
    const uint64_t c = m->count.page_calls - calls_before;
    m->count.page_lists++;
    if (c > m->count.page_calls_most) m->count.page_calls_most = c;
  }
  if (q && !m->zeroAt) { m->zeroAt = m->ownTicket = ticket; if (barrier) *barrier = 1; applyZeroNowhere(m, q); }
  if (q && (live || m->zeroAt == ticket)) { [q signalEvent:m->event value:ticket]; m->lastEventTicket = ticket; } // the edits themselves are over when it is there
  (void)total;
  if (hw0 && hw0->out_table_gen) *hw0->out_table_gen = m->tableGen;
  free(o); m->committed = ticket; unlock(m); return MEM_OK;
} }
int memGpuReplayUnlanded(Mem *m, void *newQueueHandle) { @autoreleasepool {
  if (!m || !newQueueHandle) return -1;
  id<MTL4CommandQueue> nq = (id<MTL4CommandQueue>)newQueueHandle;
  lock(m);
  if (atomic_load_explicit(&m->exitGate, memory_order_acquire)) { unlock(m); return -1; }
  // What went over the page queue came to the GPU before this, or the new queue's word for the same address would not be the last.
  if (m->pageTicket && ![m->pageDone waitUntilSignaledValue:m->pageTicket timeoutMS:1000]) {
    fprintf(stderr, "[RED] mem: the page queue does not end: list %llu of %llu\n", (unsigned long long)m->pageDone.signaledValue, (unsigned long long)m->pageTicket);
    unlock(m);
    return -1;
  }
  const uint64_t landed = m->event ? m->event.signaledValue : 0;
  pruneUnlanded(m, landed);
  uint64_t total = 0;
  for (Edit *x = m->unlandedHead; x; x = x->next) total += x->n;
  Op *o = total ? malloc(total * 2ull * sizeof *o) : NULL;
  Word *words = total ? malloc(total * sizeof *words) : NULL;   // all lost lists together are one list
  if (total && (!o || !words)) { free(words); free(o); unlock(m); return -1; }
  const uint32_t ep = extPages(m);
  int grew = 0;
  for (Edit *x = m->unlandedHead; x; x = x->next) {
    for (uint32_t i = 0; i < x->n; i++) {
      uint32_t p = x->pages[i];
      if (p == EDIT_SKIP || p == MEM_NONE) continue;
      if (m->decouple) {
        uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
        if (gs == MEM_NONE) { free(words); free(o); unlock(m); return -1; }
        MemSlab *sl = &m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT];
        if (!sl->heap) { free(words); free(o); unlock(m); return -1; }
        if (!sl->resident) { sl->resident = 1; xnLedgerSetResidentMtl(m->ledger, (id<MTLHeap>)sl->heap, 1); grew = 1; }
      } else {
        Extent *e = &m->ext[p / ep];
        if (!e->heap) { free(words); free(o); unlock(m); return -1; }
        if (!e->resident) { e->resident = 1; xnLedgerSetResidentMtl(m->ledger, e->heap, 1); grew = 1; }
      }
    }
  }
  if (grew) xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_BEFORE_MAP);
  // The new queue has waited for nothing yet, and what it takes away here may be an address that is empty in the books: no list beside it before it is through.
  m->editQ = newQueueHandle;
  m->ownTicket = m->awayTicket = m->lastEventTicket;
  m->ownWaited = 0;
  m->row[0].out = 0;
  if (m->zeroAt > landed) applyZeroNowhere(m, nq);
  int replayed = 0;
  for (Edit *x = m->unlandedHead; x; x = x->next) replayed++;
  uint64_t too_many = 0;
  if (total) applyWords(m, nq, words, lastWords(m->unlandedHead, UINT64_MAX, words, &too_many), o, 0);
  free(words);
  awayOut(m, nq);
  if (replayed > 0) {
    MTL4UpdateSparseBufferMappingOperation z = {MTLSparseTextureMappingModeMap, NSMakeRange((2ull << 30) / MEM_PAGE - 1, 1), m->flip ^= 1};
    pageCall(m, nq, m->nowhere, m->dead, &z, 1);
  }
  const uint64_t turnWant = atomic_load_explicit(&m->turnWaitMax, memory_order_acquire);
  if (m->turn && turnWant && m->turn.signaledValue < turnWant) [nq signalEvent:m->turn value:turnWant];
  if (m->event && m->lastEventTicket > landed) [nq signalEvent:m->event value:m->lastEventTicket];
  free(o);
  unlock(m);
  return replayed;
} }
void memGpuWaitEdits(Mem *m, void *queueHandle, uint64_t ticket) { @autoreleasepool {
  if (!m || !queueHandle || !ticket) return;
  id<MTL4CommandQueue> q = (id<MTL4CommandQueue>)queueHandle;
  lock(m);
  const uint64_t last = m->lastEventTicket;
  uint64_t want = ticket < last ? ticket : last;
  if (queueHandle == m->editQ) {
    if (m->pageTicket) {   // it has waited for the page queue at each of its lists: what is left are the changes it carries out itself
      if (want > m->ownTicket) want = m->ownTicket;
      if (want <= m->ownWaited) want = 0; else m->ownWaited = want;
    }
    if (want && ticket >= last) m->row[0].out = 0;
  }
  unlock(m);
  if (want > 0) {
    xnAtomicMaxU64(&m->eventWaitMax, want);
    [q waitForEvent:m->event value:want];
  }
} }
void memGpuExitGate(Mem *m, MemExitGate *out, uint64_t timeout_ns) {
  memset(out, 0, sizeof *out);
  if (!m) return;
  // Match xnExitTrylockUntil's bound while a memGpuSubmit finishes.
  uint64_t deadline = xnExitNowNs() + timeout_ns;
  while (!(out->locked = os_unfair_lock_trylock(&m->lock)) && xnExitNowNs() < deadline) {
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
  atomic_store_explicit(&m->exitGate, 1, memory_order_release);
  out->event = (void *)m->event; out->turn = (void *)m->turn;
  out->event_want = atomic_load_explicit(&m->eventWaitMax, memory_order_acquire);
  out->turn_want = atomic_load_explicit(&m->turnWaitMax, memory_order_acquire);
  out->last_event_ticket = m->lastEventTicket;
  out->page_event = (void *)m->pageEvent; out->page_done = (void *)m->pageDone;
  out->page_want = m->pageTicket;
  if (out->locked) os_unfair_lock_unlock(&m->lock); // raw trylock above, no mapping edits
}
void memGpuProgressPeek(Mem *m, MemExitGate *out) {
  memset(out, 0, sizeof *out);
  if (!m) return;
  out->event = (void *)m->event; out->turn = (void *)m->turn;
  out->event_want = atomic_load_explicit(&m->eventWaitMax, memory_order_acquire);
  out->turn_want = atomic_load_explicit(&m->turnWaitMax, memory_order_acquire);
  out->last_event_ticket = m->lastEventTicket;
  out->page_event = (void *)m->pageEvent; out->page_done = (void *)m->pageDone;
  out->page_want = m->pageTicket;
}
int memGpuRangeAliased(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !inside(va, bytes)) return 1;
  uint32_t s = slot(m, va);
  // Adjacent sparse buffers overlap by STEP even when a physical page
  // has only one guest VA. Reject both the overlap and a crossing range.
  if ((s && va - base(m, s) < STEP) || slot(m, va + bytes - 1) != s) return 1;
  int alias = 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  for (uint32_t i = grain(va), last = grain(va + bytes - 1); i <= last; ++i) {
    uint32_t b = m->gpu[i];
    // SharedLinear textures live on m->ext[e].dense aliasing the same MTLHeap pages as m->window[slot].
    // A linear texture pin requires alias visibility even for a page with one mapping.
    if (!b || b - 1 >= HOST || m->refs[b - 1] != 1 || memLinPagePinned(&m->lin, b - 1)) { alias = 1; break; }
  }
  if (shared) copyLeave(m); else unlock(m);
  return alias;
}
int memGpuRangeHasSharedLinear(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !bytes || !inside(va, bytes) || !m->lin.pin) return 0;
  int hit = 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  for (uint32_t i = grain(va), last = grain(va + bytes - 1); i <= last; ++i) {
    uint32_t b = m->gpu[i];
    if (b && b - 1 < HOST && memLinPagePinned(&m->lin, b - 1)) { hit = 1; break; }
  }
  if (shared) copyLeave(m); else unlock(m);
  return hit;
}
int memGpuPhysRangeHasSharedLinear(Mem *m, uint32_t first_phys, uint32_t last_phys) {
  if (!m || !m->lin.pin || !m->lin.phys_pages || first_phys > last_phys) return 0;
  uint32_t hi = last_phys < m->lin.phys_pages ? last_phys : (m->lin.phys_pages - 1u);
  if (first_phys > hi) return 0;
  for (uint32_t p = first_phys; p <= hi; ++p) {
    if (__atomic_load_n(&m->lin.pin[p], __ATOMIC_ACQUIRE) != 0u) return 1;
  }
  return 0;
}
uint32_t memGpuRangeRbAlias(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !inside(va, bytes)) return MEM_RB_UNBACKED;
  uint32_t out = 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  for (uint32_t i = grain(va), last = grain(va + bytes - 1); i <= last; ++i) {
    uint32_t b = m->gpu[i];
    if (!b || b - 1 >= HOST) { out |= MEM_RB_UNBACKED; break; }
    if (m->refs[b - 1] != 1) out |= MEM_RB_MULTI_VA;
  }
  if (shared) copyLeave(m); else unlock(m);
  return out;
}
// exec thread only (memGpuSubmit's thread is the table's single writer, mem.h): plain relaxed loads of
// m->gpu[], no lock and no copyEnter CAS, one walk; the run builder is exec_bar_defer.h's (unit-tested with it).
_Static_assert(MEM_PAGE == (1ull << XN_BD_PG_SHIFT) && XN_BD_PHYS_OK == 0 && MEM_RB_UNBACKED != 0u, "phys runs");
uint32_t memGpuPhysRunsSl(Mem *m, uint64_t va, uint64_t bytes, uint64_t (*runs)[2], uint32_t cap,
                          uint32_t *out_n, int *out_has_sl) {
  *out_n = 0u;
  if (out_has_sl) *out_has_sl = 0;
  if (!bytes) return XN_BD_PHYS_OK;
  if (!m || !runs || !cap || !inside(va, bytes)) return MEM_RB_UNBACKED;
  const uint64_t hi = va + bytes;   // inside(): no wrap, hi <= MEM_HI
  XnBdRunB b;
  xn_bd_runb_init(&b, runs, cap);
  const uint64_t pg0 = va / MEM_PAGE;
  int has_sl = 0;
  for (uint32_t g = grain(va), g0 = g, last = grain(hi - 1u); g <= last; ++g) {
    const uint32_t e = __atomic_load_n(&m->gpu[g], __ATOMIC_RELAXED);
    if (!e || e - 1u >= HOST) return MEM_RB_UNBACKED;
    if (out_has_sl && !has_sl && memLinPagePinned(&m->lin, e - 1u)) has_sl = 1;
    xn_bd_runb_page(&b, va, hi, pg0 + (g - g0), e - 1u);
  }
  *out_n = xn_bd_runb_done(&b);
  if (out_has_sl) *out_has_sl = has_sl;
  return XN_BD_PHYS_OK;
}
uint64_t memLinLeaseGen(Mem *m) { return m ? atomic_load_explicit(&m->linGen, memory_order_acquire) : 0u; }
uint64_t memGpuTableGen(Mem *m) { return m ? __atomic_load_n(&m->tableGen, __ATOMIC_ACQUIRE) : 0u; }
uint32_t memGpuRangeUpAlias(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !bytes || !inside(va, bytes)) return MEM_RB_UNBACKED | MEM_RB_OUTSIDE;
  uint32_t out = 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  for (uint32_t i = grain(va), last = grain(va + bytes - 1); i <= last; ++i) {
    uint32_t b = m->gpu[i];
    if (!b) { out |= MEM_RB_UNBACKED | MEM_RB_UNMAPPED; continue; }
    if (b - 1 >= HOST) { out |= MEM_RB_UNBACKED | MEM_RB_HOSTPG; continue; }
    if (m->refs[b - 1] != 1) out |= MEM_RB_MULTI_VA;
  }
  if (shared) copyLeave(m); else unlock(m);
  return out;
}
// ---- memGpuRangeBarFacts (mem.h). Readers and writers of what one walk reads:
//   m->gpu[g]    written only by memGpuSubmitEx (exec thread, lock held, __atomic release store): relaxed atomic load.
//   m->refs[p]   written only by memGpuSubmitEx (exec thread, lock held): plain load on the exec thread (same thread as
//                the only writer); other threads read it under copyEnter / lock like the three legacy predicates.
//   lin.pin[p]   pinned / unpinned by guest and completion threads (lock held, atomic RMW, then linGen++ release):
//                acquire load. Pins are taken before the binding (so any texture over them) exists.
//   lin.pin / phys_pages / own: immutable after create.
// The CPU test harness also bumps tableGen after changing gpu[] or refs[].
_Static_assert(MEM_BAR_UNBACKED == MEM_RB_UNBACKED && MEM_BAR_MULTI_VA == MEM_RB_MULTI_VA, "RbAlias bits");
_Static_assert(BAR_SETS <= 256 && BAR_WAYS == 2, "bar_mru is one way index per set");
// inside(va, bytes) holds. memGpuRangeAliased's window test; a Mem without window geometry (own 0: the CPU-only
// harness) answers WINDOW, the conservative side.
static uint32_t barWindow(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m->own) return MEM_BAR_WINDOW;
  const uint32_t s = slot(m, va);
  return ((s && va - base(m, s) < STEP) || slot(m, va + bytes - 1) != s) ? MEM_BAR_WINDOW : 0u;
}
// One walk over granules [g, last] (g <= last). pstop: page bits that end the walk early once all are set (0: never).
// *complete = 1 iff every page bit returned is exact: the last granule was reached, or UNBACKED froze MULTI_VA and SL is
// set or impossible (no lease table), so no later page can change a bit.
static uint32_t barWalk(const Mem *m, uint32_t g, uint32_t last, uint32_t pstop, int *complete) {
  const int sl_possible = m->lin.pin != NULL;
  uint32_t f = 0u;
  for (;; ++g) {
    const uint32_t b = __atomic_load_n(&m->gpu[g], __ATOMIC_RELAXED);
    if (!b || b - 1u >= HOST) {
      f |= MEM_BAR_UNBACKED;                                    // memGpuRangeRbAlias stops here: MULTI_VA is final
    } else {
      if (!(f & MEM_BAR_UNBACKED) && m->refs[b - 1u] != 1u) f |= MEM_BAR_MULTI_VA;
      if (!(f & MEM_BAR_SL) && memLinPagePinned(&m->lin, b - 1u)) f |= MEM_BAR_SL;
    }
    if (g == last) break;
    if ((f & MEM_BAR_UNBACKED) && ((f & MEM_BAR_SL) || !sl_possible)) break;   // exact: nothing left to learn
    if (pstop && (f & pstop) == pstop) { *complete = 0; return f; }
  }
  *complete = 1;
  return f;
}
static inline uint32_t barSetOf(uint32_t first, uint32_t pages) {
  uint32_t h = first * 0x9E3779B1u ^ pages * 0x85EBCA77u;
  h ^= h >> 15;
  return h % BAR_SETS;
}
static inline void barCount(_Atomic uint64_t *c) {   // single writer (the exec thread): no RMW
  atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1u, memory_order_relaxed);
}
uint32_t memGpuRangeBarFacts(Mem *m, uint64_t va, uint64_t bytes, uint32_t stop_mask) {
  if (!m || !inside(va, bytes)) return MEM_BAR_UNBACKED | MEM_BAR_WINDOW;   // bytes 0 / wrap / outside: all three agree
  stop_mask &= BAR_ALL_BITS;
  uint32_t facts = barWindow(m, va, bytes);
  if (stop_mask && (facts & stop_mask) == stop_mask) return facts;          // stop_mask == WINDOW and it is set
  // Page bits that end the walk: none when stop_mask needs a WINDOW that is clear (never satisfiable: full walk).
  // Otherwise stop_mask's page bits, nonzero here (else the return above was taken).
  const uint32_t pstop = stop_mask && (!(stop_mask & MEM_BAR_WINDOW) || (facts & MEM_BAR_WINDOW))
                             ? (stop_mask & BAR_PAGE_BITS) : 0u;
  const uint32_t g0 = grain(va), last = grain(va + bytes - 1);
  int complete = 0;
  if (atomic_load_explicit(&m->exec_tid, memory_order_relaxed) != (uintptr_t)pthread_self()) {
    // Not the GPU table's writer (or no submit yet): the legacy predicates' shared-copy walk, no cache.
#ifdef XN_MEM_BAR_STRICT_EXEC
    if (atomic_load_explicit(&m->exec_tid, memory_order_relaxed)) die("bar-facts-thread");
#endif
    atomic_fetch_add_explicit(&m->bar_foreign, 1u, memory_order_relaxed);
    const int shared = copyEnter(m);
    if (!shared) lock(m);
    facts |= barWalk(m, g0, last, pstop, &complete);
    if (shared) copyLeave(m); else unlock(m);
    return facts;
  }
  // Exec thread. Generations BEFORE the walk: a pin / unpin stores its pins and then bumps linGen (release), so an
  // entry stamped lg holds facts no older than lg's stores; any later store is followed by a bump that retires it.
  // tableGen's only writer is this thread (program order).
  const uint64_t tg = __atomic_load_n(&m->tableGen, __ATOMIC_ACQUIRE);
  const uint64_t lg = atomic_load_explicit(&m->linGen, memory_order_acquire);
  const uint32_t pages = last - g0 + 1u, set = barSetOf(g0, pages);
  BarEnt *ways = m->bar_cache[set];
  int victim = -1;
  for (int w = 0; w < BAR_WAYS; ++w) {
    BarEnt *e = &ways[w];
    if (e->first != g0 || e->pages != pages) continue;
    if (e->tgen == tg && e->lgen == lg && (e->complete || (pstop && (e->facts & pstop) == pstop))) {
      m->bar_mru[set] = (uint8_t)w;
      barCount(&m->bar_hits);
      return facts | e->facts;
    }
    victim = w;   // same key, stale or too partial: replace it
  }
  barCount(&m->bar_misses);
  const uint32_t pf = barWalk(m, g0, last, pstop, &complete);
  if (victim < 0) victim = !ways[0].pages ? 0 : !ways[1].pages ? 1 : !m->bar_mru[set];
  ways[victim] = (BarEnt){g0, pages, tg, lg, pf, (uint32_t)complete};
  m->bar_mru[set] = (uint8_t)victim;
  return facts | pf;
}
void memGpuBarFactsStats(Mem *m, MemBarFactsStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!m) return;
  out->hits = atomic_load_explicit(&m->bar_hits, memory_order_relaxed);
  out->misses = atomic_load_explicit(&m->bar_misses, memory_order_relaxed);
  out->foreign = atomic_load_explicit(&m->bar_foreign, memory_order_relaxed);
}
// ---- exact dense linear binding (mem.h; the rules are mem_linear.h's, unit-tested without a device)
// With the lock or a shared copy: granules [va, va + length) as mem's tables say, plus their mapping generations.
static uint32_t linGather(Mem *m, uint64_t va, uint64_t length, MemLinPage *pg, uint64_t *gen, uint32_t *n_out) {
  const uint32_t ep = m->decouple ? MEM_SLAB_MAX_PAGES : extPages(m);
  const uint64_t n = memLinPageCount(va, length);
  *n_out = 0;
  if (!n || n > ep || !inside(va, length)) return MEM_LIN_REJ_RANGE;
  const uint32_t g0 = grain(va);
  for (uint32_t i = 0; i < (uint32_t)n; i++) {
    const uint32_t g = g0 + i; const uint8_t f = m->flags[g];
    pg[i] = (MemLinPage){m->cpu[g], m->gpu[g], (uint8_t)((f & F_RES) != 0), (uint8_t)((f & (F_BUSY | F_DEFER)) != 0)};
    gen[i] = m->grainGen ? m->grainGen[g] : 0;
  }
  for (const Edit *x = m->edits; x; x = x->next) // a queued GPU map edit: its interpretation is not settled
    for (uint32_t i = 0; i < (uint32_t)n; i++) if (g0 + i >= x->grain && g0 + i < x->grain + x->n) pg[i].pending = 1;
  *n_out = (uint32_t)n;
  return MEM_LIN_OK;
}
static uint32_t linProbe(Mem *m, uint64_t va, uint64_t length, MemLinearBinding *b) {
  const uint32_t ep = extPages(m);
  MemLinPage pg[EXT_MAX]; uint64_t gen[EXT_MAX]; uint32_t n = 0;
  uint32_t r = linGather(m, va, length, pg, gen, &n);
  if (r == MEM_LIN_OK && m->decouple) {
    // check exact physical page + GPU slab tile contiguity within ONE MemSlab.
    memset(b, 0, sizeof *b);
    for (uint32_t i = 0; i < n; i++) {
      if (!pg[i].reserved || !pg[i].gpu || pg[i].gpu - 1u >= HOST) return MEM_LIN_REJ_UNMAPPED;
      if (pg[i].cpu != pg[i].gpu) return MEM_LIN_REJ_CPU_GPU_MISMATCH;
      if (pg[i].pending) return MEM_LIN_REJ_PENDING_EDIT;
      uint32_t p = pg[i].gpu - 1u;
      if (atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire) == MEM_NONE ||
          atomic_load_explicit(&m->demote_state[p], memory_order_acquire) != DEMOTE_NONE)
        return MEM_LIN_REJ_UNMAPPED;
    }
    uint32_t first_p = pg[0].gpu - 1u;
    uint32_t first_gs = atomic_load_explicit(&m->gpu_slot[first_p], memory_order_acquire);
    uint32_t slab_idx = first_gs >> MEM_SLAB_TILE_SHIFT;
    uint32_t tile0 = first_gs & MEM_SLAB_TILE_MASK;
    for (uint32_t i = 1; i < n; i++) {
      uint32_t p = pg[i].gpu - 1u;
      if (p != first_p + i) return MEM_LIN_REJ_DISCONTIG;
      uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire);
      if ((gs >> MEM_SLAB_TILE_SHIFT) != slab_idx) return MEM_LIN_REJ_CROSS_EXTENT;
      if ((gs & MEM_SLAB_TILE_MASK) != tile0 + i) return MEM_LIN_REJ_DISCONTIG;
    }
    if (slab_idx >= m->slab_pool.max_slabs) return MEM_LIN_REJ_NO_DENSE;
    MemSlab *sl = &m->slab_pool.slabs[slab_idx];
    if (!sl->dense || tile0 + n > sl->cap_pages) return MEM_LIN_REJ_NO_DENSE;
    uint64_t offset = (uint64_t)tile0 * MEM_PAGE + va % MEM_PAGE;
    if (offset + length > (uint64_t)sl->cap_pages * MEM_PAGE) return MEM_LIN_REJ_RANGE;
    b->offset = offset;
    b->length = length;
    b->extent = slab_idx;
    b->first_page = first_p;
    b->page_count = n;
    b->mapping_gen = m->mapGen;
    return MEM_LIN_OK;
  }
  if (r == MEM_LIN_OK) r = memLinClassify(va, length, pg, n, ep, HOST, b);
  if (r == MEM_LIN_OK && (b->extent >= HOST / ep || !m->ext[b->extent].dense)) r = MEM_LIN_REJ_NO_DENSE;
  if (r == MEM_LIN_OK) b->mapping_gen = m->mapGen;
  else memset(b, 0, sizeof *b);
  return r;
}
static void linDrop(void *ctx, uint32_t p) { drop((Mem *)ctx, p); }
static void linRetired(void *ctx, const MemLinRel *r) {
  Mem *m = (Mem *)ctx;
  atomic_fetch_add_explicit(&m->linGen, 1u, memory_order_release);
  if (m->decouple) atomic_fetch_sub_explicit(&m->slab_pool.slabs[r->extent].pins, 1u, memory_order_release);
  else atomic_fetch_sub_explicit(&m->ext[r->extent].pins, 1u, memory_order_release);
  [(id)r->buffer release];
  m->idle = 1; // the extent/slab may be reapable now
}
static void linRetire(Mem *m) { // lock held
  if (m->failed || !m->lin.nrel) return; // after a GPU error nothing is given back
  memLinRetire(&m->lin, m->low ? m->low - 1 : 0, linDrop, linRetired, m);
}
int memAcquireLinearBinding(Mem *m, uint64_t va, uint64_t length, MemLinearBinding *out, uint32_t *reason_out) {
  uint32_t r = MEM_LIN_REJ_RANGE;
  if (out) memset(out, 0, sizeof *out);
  if (m && out) { @autoreleasepool {
    MemLinearBinding b;
    lock(m);
    r = linProbe(m, va, length, &b);
    if (r == MEM_LIN_OK) {
      if (m->decouple) {
        MemSlab *sl = &m->slab_pool.slabs[b.extent];
        atomic_fetch_add_explicit(&sl->pins, 1u, memory_order_seq_cst);
        b.buffer = (void *)[(id<MTLBuffer>)sl->dense retain];
      } else {
        atomic_fetch_add_explicit(&m->ext[b.extent].pins, 1u, memory_order_seq_cst); // the extent is never reaped while bound
        b.buffer = (void *)[m->ext[b.extent].dense retain];
      }
      b.lease = memLinPin(&m->lin, b.first_page, b.page_count);     // nor any of its pages recycled
      atomic_fetch_add_explicit(&m->linGen, 1u, memory_order_release);
    }
    unlock(m);
    if (r == MEM_LIN_OK) *out = b;
  } }
  if (reason_out) *reason_out = r;
  return r == MEM_LIN_OK;
}
uint32_t memCheckLinearBinding(Mem *m, uint64_t va, uint64_t length, MemLinearBinding *out) {
  MemLinearBinding b;
  memset(&b, 0, sizeof b);
  uint32_t r = MEM_LIN_REJ_RANGE;
  if (m) {
    int shared = copyEnter(m);
    if (!shared) lock(m);
    r = linProbe(m, va, length, &b);
    if (shared) copyLeave(m); else unlock(m);
  }
  if (out) *out = b;
  return r;
}
int memValidateLinearBinding(Mem *m, uint64_t va, const MemLinearBinding *b) {
  if (!m || !b || !b->lease) return 0;
  if (memLinPageCount(va, b->length) != b->page_count) return 0;
  if (!m->decouple) {
    const uint32_t ep = extPages(m);
    if (b->offset != (uint64_t)(b->first_page % ep) * MEM_PAGE + va % MEM_PAGE) return 0;
  }
  MemLinPage pg[EXT_MAX]; uint64_t gen[EXT_MAX]; uint32_t n = 0;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  int ok = linGather(m, va, b->length, pg, gen, &n) == MEM_LIN_OK && memLinStillBound(pg, gen, n, b);
  if (ok && m->decouple) {
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[b->first_page], memory_order_acquire);
    if (gs == MEM_NONE || (gs >> MEM_SLAB_TILE_SHIFT) != b->extent ||
        b->offset != (uint64_t)(gs & MEM_SLAB_TILE_MASK) * MEM_PAGE + va % MEM_PAGE ||
        atomic_load_explicit(&m->demote_state[b->first_page], memory_order_acquire) != DEMOTE_NONE)
      ok = 0;
  }
  if (shared) copyLeave(m); else unlock(m);
  return ok;
}
void memReleaseLinearBindingAfter(Mem *m, MemLinearBinding *b, uint64_t done_edit) {
  if (!m || !b || !b->lease) return;
  @autoreleasepool {
    const MemLinRel r = {done_edit, b->lease, b->buffer, b->first_page, b->page_count, b->extent, 0};
    lock(m);
    // After a GPU failure only a binding no ticket referenced (done_edit 0) goes back.
    memLinRelease(&m->lin, &r, m->failed ? 0 : (m->low ? m->low - 1 : 0), linDrop, linRetired, m);
    unlock(m);
  }
  b->lease = 0; b->buffer = NULL;
}
void memLinearStats(Mem *m, MemLinearStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!m) return;
  lock(m);
  const MemLinLeases *L = &m->lin;
  *out = (MemLinearStats){L->acquired, L->released, L->retired, L->live, L->nrel, L->deferred_drops, L->zombie_drops, L->rel_oom};
  unlock(m);
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) {
  lock(m);
  if (ticket < m->low || ticket > m->committed || m->ended_ring[ticket % FLIGHT]) die("ticket-order");
  m->ended_ring[ticket % FLIGHT] = 1;
  while (m->low <= m->committed && m->ended_ring[m->low % FLIGHT]) {
    m->ended_ring[m->low % FLIGHT] = 0;
    m->low++;
  }
  if (failed && !m->failed) {
    __atomic_store_n(&m->failed, 1, __ATOMIC_RELEASE);   // read lock-free by memGpuFailed
    fprintf(stderr, "[RED] mem: GPU work failed: no memory is given back from now on\n");
  }
  linRetire(m);   // leases whose done edit the frontier passed (zombie drops before reap)
  reap(m); woken(m); unlock(m);
}
int memGpuFailed(Mem *m) { return m && __atomic_load_n(&m->failed, __ATOMIC_ACQUIRE) ? 1 : 0; }
uint64_t memGpuFrontier(Mem *m) {
  int shared = copyEnter(m);
  if (!shared) lock(m);
  uint64_t f = m->low > 0 ? m->low - 1 : 0;
  if (shared) copyLeave(m); else unlock(m);
  return f;
}
// Init-only capture-replay helper (must be called before any GPU submit).
void memAliasGpuBand(Mem *m, uint32_t guest_gib, uint32_t mapped_gib, uint32_t count_gib) {
  lock(m);
  if (m->committed != 0) die("memAliasGpuBand after GPU submit");
  uint64_t *st = (uint64_t *)m->steer.contents;
  uint32_t hi_gib = (uint32_t)(MEM_HI >> 30);
  int64_t delta = ((int64_t)mapped_gib - (int64_t)guest_gib) << 30;
  for (uint32_t k = 0; k < count_gib; k++) {
    uint32_t src = guest_gib + k, dst = mapped_gib + k;
    if (src < 512 && dst >= 512 && dst < hi_gib && opened(m, (uint64_t)dst << 30, 1ull << 30))
      __atomic_store_n(&st[src], (uint64_t)((int64_t)st[dst] + delta), __ATOMIC_RELEASE);
  }
  atomic_fetch_add_explicit(&m->windowGeneration, 1, memory_order_release);
  unlock(m);
}
void memDestroy(Mem *m) { @autoreleasepool {
  if (!m) return;
  lock(m);
  if (m->ledger && xnLedgerIsPinned(m->ledger)) {
    fprintf(stderr, "[RED] mem: memDestroy pinning Mem, sparse buffers, and XnLedger/MTLResidencySets resident after GPU teardown timeout!\n");
    unlock(m);
    return;
  }
  int hands = 0; for (int h = 0; h < HANDS; h++) hands |= m->hand[h].used;
  if (m->brackets || hands) die("bracket-leak");
  uint64_t t; int on = m->edits != NULL; for (uint32_t i = 0; !on && i < HOST; i++) on = m->refs[i] != 0;
  if (on) die("gpu-mapped-at-destroy");
  if (unfinished(m, m->low, m->committed, &t)) die("ticket-order");
  const uint32_t ep = extPages(m), nExt = extCount(m), nGpuExt = gpuExtCount(m);
  uint64_t last = m->zeroAt;
  if (m->decouple) {
    for (uint32_t s = 0u; s < m->slab_pool.high_slab; s++)
      if (m->slab_pool.slabs[s].base && m->slab_pool.slabs[s].edit > last) last = m->slab_pool.slabs[s].edit;
  } else {
    for (uint32_t e = 0; e < nGpuExt; e++) if (m->ext[e].edit > last) last = m->ext[e].edit;
  }
  if (m->failed || (last && ![m->event waitUntilSignaledValue:last timeoutMS:10000])) { fprintf(stderr, "[RED] mem: the GPU is not past the last edit: everything is kept until exit\n"); unlock(m); return; }
  mach_vm_deallocate(me(), MEM_LO, MEM_HI - MEM_LO); // the aliases, then the windows, then what they showed
  for (int s = 0; s < SLOTS; s++) if (m->window[s]) xnLedgerRemoveMtl(m->ledger, m->window[s]);
  if (m->decouple) {
    for (uint32_t s = 0u; s < m->slab_pool.high_slab; s++)
      if (m->slab_pool.slabs[s].base) xnLedgerRemoveMtl(m->ledger, (id<MTLHeap>)m->slab_pool.slabs[s].heap);
  } else {
    for (uint32_t e = 0; e < nGpuExt; e++) if (m->ext[e].base) xnLedgerRemoveMtl(m->ledger, m->ext[e].heap);
  }
  xnLedgerRemoveMtl(m->ledger, m->dead);
  xnLedgerRemoveMtl(m->ledger, m->nowhere);
  xnLedgerRemoveMtl(m->ledger, m->steer);
  xnLedgerCommit(m->ledger, XN_LEDGER_COMMIT_SHUTDOWN);
  for (int s = 0; s < SLOTS; s++) { [m->window[s] release]; m->window[s] = nil; }
  for (uint32_t e = 0; e < nExt; e++) if (m->ext[e].base) { if (e < nGpuExt) { [m->ext[e].dense release]; [m->ext[e].heap release]; } else munmap(m->ext[e].base, (size_t)ep * MEM_PAGE); }
  unlock(m); freeAll(m);
} }
MemCounts memCount(Mem *m) { lockOpen(m); /* only reads */ MemCounts c = m->count; unlock(m); return c; }
void memMemStats(Mem *m, MemBreakdown *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!m) return;
  lock(m);
  const uint32_t ep = extPages(m), nExt = extCount(m), nGpuExt = gpuExtCount(m);
  if (m->decouple) {
    for (uint32_t s = 0u; s < m->slab_pool.high_slab; s++) {
      MemSlab *sl = &m->slab_pool.slabs[s];
      if (!sl->base) continue;
      out->extents_alloc++;
      out->extents_bytes += (uint64_t)sl->cap_pages * MEM_PAGE;
      if (sl->resident) out->extents_resident++;
    }
  } else {
    for (uint32_t e = 0; e < nGpuExt; e++) {
      if (m->ext[e].base) {
        out->extents_alloc++;
        out->extents_bytes += (uint64_t)ep * MEM_PAGE;
        if (m->ext[e].resident) out->extents_resident++;
      }
    }
  }
  for (uint32_t e = nGpuExt; e < nExt; e++) {
    if (m->ext[e].base) out->host_extents_alloc++;
  }
  out->committed_pages = m->count.pages;
  out->mapped_runs = m->count.mapped_runs;
  unlock(m);
}
// ---- Empirical page-class census + decouple control APIs
void memPageCensus(Mem *m, MemPageCensus *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!m) return;
  int shared = copyEnter(m);
  if (!shared) lock(m);
  const uint32_t lim = m->max_taken_page < HOST ? m->max_taken_page : HOST;
  const int dec = m->decouple;
  for (uint32_t p = 0u; p < lim; p++) {
    if (!m->taken[p]) continue;
    out->total_taken++;
    uint32_t r = m->refs[p];
    uint32_t h = m->head[p];
    if (r > 0u) out->gpu_mapped++;
    else if (h != 0u) out->cpu_only_mapped++;
    else out->unmapped_pool++;
    if (memLinPagePinned(&m->lin, p)) out->lin_pinned++;
    if (dec) {
      if (atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) == MEM_NONE) out->host_only_pages++;
      else out->gpu_backed_pages++;
      uint8_t ds = atomic_load_explicit(&m->demote_state[p], memory_order_relaxed);
      if (ds == DEMOTE_PENDING_UNMAP || ds == DEMOTE_UNMAPPED) out->demote_pending++;
    }
  }
  const uint32_t ep = extPages(m), nExt = extCount(m), nGpuExt = gpuExtCount(m);
  if (dec) {
    out->decouple_on = 1u;
    out->slab_default_mib = (uint32_t)((uint64_t)m->slab_default_pages * MEM_PAGE >> 20);
    out->slab_contig_max_mib = (uint32_t)((uint64_t)m->slab_contig_max_pages * MEM_PAGE >> 20);
    out->gpu_slabs_live = m->slab_pool.slabs_live;
    out->gpu_slabs_peak = m->slab_pool.slabs_peak;
    out->gpu_slab_bytes = m->slab_pool.bytes_live;
    out->slabs_reclaimed = m->slab_pool.slabs_reclaimed;
    out->demoted_ro = m->stat_demoted_ro;
    out->demoted_unmap = m->stat_demoted_unmap;
    out->promoted = m->stat_promoted;
    out->ring_staged_conv = atomic_load_explicit(&m->stat_ring_staged_conv, memory_order_relaxed);
    out->ro_rej_no_page = m->stat_ro_rej_no_page;
    out->ro_rej_gpu_mismatch = m->stat_ro_rej_gpu_mismatch;
    out->ro_rej_cpu_mismatch = m->stat_ro_rej_cpu_mismatch;
    out->ro_rej_already_host = m->stat_ro_rej_already_host;
    out->ro_rej_already_demoted = m->stat_ro_rej_already_demoted;
    out->ro_rej_map = m->stat_ro_rej_no_page + m->stat_ro_rej_gpu_mismatch + m->stat_ro_rej_cpu_mismatch +
                      m->stat_ro_rej_already_host + m->stat_ro_rej_already_demoted;
    out->ro_rej_refs = m->stat_ro_rej_refs;
    out->ro_rej_lacks = m->stat_ro_rej_lacks;
    out->ro_rej_busy = m->stat_ro_rej_busy;
    for (uint32_t s = 0u; s < m->slab_pool.high_slab; s++) {
      MemSlab *sl = &m->slab_pool.slabs[s];
      if (!sl->base) continue;
      out->ext_alloc++;
      out->ext_bytes += (uint64_t)sl->cap_pages * MEM_PAGE;
      if (sl->resident) out->ext_res++;
    }
  } else {
    for (uint32_t e = 0u; e < nGpuExt; e++) {
      if (m->ext[e].base) {
        out->ext_alloc++;
        out->ext_bytes += (uint64_t)ep * MEM_PAGE;
        if (m->ext[e].resident) out->ext_res++;
      }
    }
  }
  if (m->ext) {
    for (uint32_t e = nGpuExt; e < nExt; e++) {
      if (m->ext[e].base) out->host_ext_alloc++;
    }
  }
  if (shared) copyLeave(m); else unlock(m);
}
int memDecoupleEnabled(const Mem *m) { return m ? m->decouple : 0; }
int memHasPendingPromote(const Mem *m) {
  return (m && m->decouple && atomic_load_explicit(&m->promote_pending, memory_order_acquire) != 0u) ? 1 : 0;
}
int memHasPendingDecoupleOps(const Mem *m) {
  return (m && m->decouple &&
          (atomic_load_explicit(&m->promote_pending, memory_order_acquire) != 0u ||
           atomic_load_explicit(&m->demote_pending_q, memory_order_acquire) != 0u)) ? 1 : 0;
}
int memGpuRangeResident(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !m->decouple) return 1;
  if (!bytes || !inside(va, bytes)) return 0;
  for (uint32_t g = grain(va), last = grain(va + bytes - 1u); g <= last; g++) {
    uint32_t b = __atomic_load_n(&m->gpu[g], __ATOMIC_ACQUIRE);
    if (!b || b - 1u >= HOST) return 0;
    uint32_t p = b - 1u;
    if (atomic_load_explicit(&m->gpu_slot[p], memory_order_acquire) == MEM_NONE) return 0;
    if (atomic_load_explicit(&m->demote_state[p], memory_order_acquire) != DEMOTE_NONE) return 0;
  }
  return 1;
}
void memNoteRingStagedConv(Mem *m, uint64_t count) {
  if (m && count) atomic_fetch_add_explicit(&m->stat_ring_staged_conv, count, memory_order_relaxed);
}
uint32_t memDemoteRoPages(Mem *m, const uint64_t *vas, const uint32_t *pages, uint32_t n) {
  if (!m || !m->decouple || !vas || !pages || !n) return 0u;
  uint32_t accepted = 0u;
  lock(m);
  for (uint32_t i = 0u; i < n; i++) {
    uint64_t va = vas[i];
    uint32_t p = pages[i];
    if (p >= HOST || (va % MEM_PAGE) != 0u || !inside(va, MEM_PAGE)) continue;
    uint32_t g = grain(va);
    if (!page(m, p)) { m->stat_ro_rej_no_page++; continue; }
    if (m->gpu[g] != p + 1u) { m->stat_ro_rej_gpu_mismatch++; continue; }
    // CopyPageMappingsBatchX streaming sparse textures map p GPU-only at dst_va (m->cpu[g] == 0) while keeping
    // the CPU alias at pool_va in m->head[p]; only reject if va is CPU-mapped to a DIFFERENT physical page.
    if (m->cpu[g] != 0u && m->cpu[g] != p + 1u) { m->stat_ro_rej_cpu_mismatch++; continue; }
    if (atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) == MEM_NONE) {
      m->stat_ro_rej_already_host++;
      continue;
    }
    if (demoteTrackAny(m, p) ||
        atomic_load_explicit(&m->demote_state[p], memory_order_relaxed) != DEMOTE_NONE) {
      m->stat_ro_rej_already_demoted++;
      continue;
    }
    uint32_t refs = m->refs[p];
    if (refs == 0u || refs > MEM_DEMOTE_MAX_REFS) {
      m->stat_ro_rej_refs++;
      continue;
    }
    uint32_t found_g[MEM_DEMOTE_MAX_REFS];
    uint32_t found = 0u;
    found_g[found++] = g;
    int refs_overflow = 0;
    if (refs > 1u) {
      // Collect all distinct GPU-mapped granules for p: walk m->gpu_head[p] (captures both CopyPageMappingsBatchX
      // GPU-only streaming views and CPU+GPU pool VAs) plus m->head[p] as defense-in-depth. Fail closed unless
      // we identify EVERY single one of m->refs[p] GPU-mapped granules cleanly.
      for (uint32_t a = m->gpu_head ? m->gpu_head[p] : 0u; a && !refs_overflow; a = m->gpu_next[a - 1u]) {
        uint32_t cand = a - 1u;
        if (m->gpu[cand] != p + 1u) continue;
        int dup = 0;
        for (uint32_t k = 0u; k < found; k++) if (found_g[k] == cand) { dup = 1; break; }
        if (!dup) {
          if (found >= refs) { refs_overflow = 1; break; }
          found_g[found++] = cand;
        }
      }
      for (uint32_t a = m->head[p]; a && !refs_overflow; a = m->next[a - 1u]) {
        uint32_t cand = a - 1u;
        if (m->gpu[cand] != p + 1u) continue;
        int dup = 0;
        for (uint32_t k = 0u; k < found; k++) if (found_g[k] == cand) { dup = 1; break; }
        if (!dup) {
          if (found >= refs) { refs_overflow = 1; break; }
          found_g[found++] = cand;
        }
      }
    }
    if (refs_overflow || found != refs) {
      m->stat_ro_rej_refs++;
      continue;
    }
    if (m->queued[p] != 0u || m->moving[p] != 0u || m->deferPin[p] != 0u || memLinPagePinned(&m->lin, p)) {
      m->stat_ro_rej_busy++;
      continue;
    }
    // Require all 4 16 KiB parts to already lack MEM_W (Coherence state Both, strictly PROT_READ across every CPU alias).
    if (!(m->lacks[p * 4ull + 0u] & MEM_W) || !(m->lacks[p * 4ull + 1u] & MEM_W) ||
        !(m->lacks[p * 4ull + 2u] & MEM_W) || !(m->lacks[p * 4ull + 3u] & MEM_W)) {
      m->stat_ro_rej_lacks++;
      continue;
    }
    if (pageAnyBracketOrHand(m, p, 1)) { m->stat_ro_rej_busy++; continue; }
    uint32_t qn0 = m->demote_qn;
    int q_ok = 1;
    for (uint32_t k = 0u; k < found; k++) {
      if (!queueDemoteReq(&m->demote_q, &m->demote_qn, &m->demote_qcap, found_g[k], p)) {
        q_ok = 0;
        break;
      }
    }
    if (!q_ok) {
      m->demote_qn = qn0; // roll back partial entries so we never half-queue a multi-ref page
      break;
    }
    demoteTrackSet(m, p, found_g, found);
    atomic_store_explicit(&m->demote_state[p], DEMOTE_PENDING_UNMAP, memory_order_release);
    accepted++;
  }
  atomic_store_explicit(&m->demote_pending_q, m->demote_qn, memory_order_release);
  unlock(m);
  return accepted;
}
uint32_t memDemoteIdlePages(Mem *m, uint32_t max_pages) {
  if (!m || !m->decouple || !max_pages) return 0u;
  uint32_t migrated = 0u;
  uint32_t total_scanned = 0u;
  // Release the lock periodically while scanning all active pages for idle ones.
  for (;;) {
    lock(m);
    const uint32_t lim = m->max_taken_page < HOST ? m->max_taken_page : HOST;
    if (lim == 0u || total_scanned >= lim || migrated >= max_pages) {
      if (migrated > 0u || m->idle) reap(m);
      unlock(m);
      break;
    }
    uint32_t cur = m->demote_scan_cursor % lim;
    uint32_t slice_mig = 0u, slice_scan = 0u;
    while (total_scanned < lim && migrated < max_pages && slice_mig < 32u && slice_scan < 65536u) {
      uint32_t p = cur;
      if (++cur >= lim) cur = 0u;
      total_scanned++;
      slice_scan++;
      if (!m->taken[p]) continue;
      if (atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed) == MEM_NONE) continue;
      uint8_t ds = atomic_load_explicit(&m->demote_state[p], memory_order_relaxed);
      if (ds == DEMOTE_UNMAPPED) {
        if (demotePageToHostLocked(m, p, 1)) { migrated++; slice_mig++; }
      } else if (ds == DEMOTE_NONE && m->refs[p] == 0u && (m->head[p] == 0u || m->editAt[p] != 0u)) {
        if (demotePageToHostLocked(m, p, 0)) { migrated++; slice_mig++; }
      }
    }
    m->demote_scan_cursor = cur;
    int done = (total_scanned >= lim || migrated >= max_pages);
    if (done && (migrated > 0u || m->idle)) reap(m);
    unlock(m);
    if (done) break;
  }
  return migrated;
}
MemErr memPromoteVaToGpu(Mem *m, uint64_t va, uint64_t bytes) {
  if (!m || !bytes || (va % MEM_PAGE) != 0u || (bytes % MEM_PAGE) != 0u) return MEM_ALIGN;
  if (!inside(va, bytes)) return MEM_RANGE;
  lock(m);
  uint32_t g0 = grain(va), n = (uint32_t)(bytes / MEM_PAGE);
  MemErr e = gate(m, NULL, 0, va, bytes);
  if (!e) e = reserved(m, g0, n);
  if (e) { unlock(m); return e; }
  busyRange(m, g0, n, 1);
  flushDeferRange(m, g0, n, 2);
  for (uint32_t i = 0u; !e && i < n; i++) {
    uint32_t g = g0 + i;
    uint32_t old_b = m->cpu[g];
    if (!old_b || old_b - 1u < HOST) continue; // already unbacked or already GPU-capable (< HOST)
    if (!(m->flags[g] & F_COMMIT)) { e = MEM_TAKEN; break; }
    uint32_t old_p = old_b - 1u;
    uint32_t new_p = numbers(m, 0, HOST, 1u, 1u);
    if (new_p == MEM_NONE) { e = MEM_FULL; break; }
    m->count.pages++;
    if (m->decouple && !promoteFreshRunLocked(m, new_p, 1u)) {
      drop(m, new_p);
      e = MEM_FULL;
      break;
    }
    uint64_t ava = addressOf(g);
    uint8_t pr[4];
    for (int part = 0; part < 4; part++) pr[part] = (uint8_t)least(m, g, part);
    char *dst = owner(m, new_p);
    const char *src = owner(m, old_p);
    if (!dst || !src || !memMigrateAliasesHost(dst, src, &ava, pr, 1u)) {
      drop(m, new_p);
      e = MEM_FULL;
      break;
    }
    link_(m, g, new_p + 1u);
    for (int part = 0; part < 4; part++) setProt(m, (uint64_t)g * 4ull + (unsigned)part, pr[part]);
    m->pageAttr[new_p] = (uint16_t)(m->attr[g] & CACHE);
    __atomic_store_n(&m->flags[g], (uint8_t)(m->flags[g] | F_GPU), __ATOMIC_RELEASE);
    if (!m->head[old_p]) drop(m, old_p);
  }
  busyRange(m, g0, n, 0);
  unlock(m);
  return e;
}
const char *memText(MemErr e) { static const char *t[] = {"ok", "not aligned, or not a size or right this call takes", "outside the title's addresses", "taken", "not reserved", "not committed", "no such page", "another cache attribute than the page's other aliases", "Metal or the host has no more; nothing changed", "held by this thread's bracket, or still mapped"}; return (unsigned)e < sizeof t / sizeof *t ? t[e] : "?"; }

static void applyQuiesce(Mem *m) {
  __block uint64_t from = 0, count = 0; __block int want = 0;
  // As in applyAt: a right that goes leaves the table before the call, one that comes enters it after.
  void (^flush)(void) = ^{
    if (!count) return;
    if (mprotect((void *)(MEM_LO + from * HP), count * HP, host(want))) die("lost-backing");
    for (uint64_t k = from; k < from + count; k++) setProt(m, k, want);
    count = 0;
  };
  for (uint32_t g = 0; g < GRAINS; g++) {
    if (!m->cpu[g] || (m->flags[g] & F_DEFER)) { flush(); continue; }
    uint64_t hp0 = (uint64_t)g * 4ull;
    for (int p = 0; p < 4; p++) {
      uint64_t hp = hp0 + (unsigned)p;
      int r = least(m, g, p);
      int change = r != protAt(m, hp);
      if (count && (!change || r != want)) flush();
      if (change) {
        if (!count) { from = hp; want = r; }
        count++;
        setProt(m, hp, r & protAt(m, hp));
      }
    }
  }
  flush();
}

void memCaptureQuiesce(Mem *m, int on) {
  if (!m) return;
  lock(m);
  if (on) {
    if (!m->cap_quiesce) {
      m->cap_quiesce = 1;
      for (;;) {
        int busy = 0;
        for (Bracket *b = m->brackets; b; b = b->next) {
          if (!b->is_pin && b->is_write) { busy = 1; break; }
        }
        if (!busy) {
          for (int h = 0; h < m->hands; h++) {
            if (m->hand[h].used == 1) { busy = 1; break; }
          }
        }
        if (!busy) break;
        waitHold(m);
      }
      applyQuiesce(m);
    }
  } else {
    if (m->cap_quiesce) {
      m->cap_quiesce = 0;
      applyQuiesce(m);
      woken(m);
    }
  }
  unlock(m);
}

// The decoupling tests use anonymous memory in place of Metal slabs.
static int test_mock_slab_create(void *ctx, uint32_t slab_idx, uint32_t cap_pages,
                                 void **heap_out, void **dense_out, char **base_out) {
  (void)ctx; (void)slab_idx;
  size_t bytes = (size_t)cap_pages * MEM_PAGE;
  void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return 0;
  *heap_out = NULL;
  *dense_out = NULL;
  *base_out = (char *)p;
  return 1;
}
static void test_mock_slab_destroy(void *ctx, uint32_t slab_idx, MemSlab *sl) {
  (void)ctx; (void)slab_idx;
  if (sl && sl->base) munmap(sl->base, (size_t)sl->cap_pages * MEM_PAGE);
}
Mem *memDecoupleTestCreate(uint32_t default_pages, uint32_t contig_max_pages) {
  if (!default_pages || default_pages > MEM_SLAB_MAX_PAGES) default_pages = 16u;
  if (contig_max_pages < default_pages) contig_max_pages = default_pages;
  if (contig_max_pages > MEM_SLAB_MAX_PAGES) contig_max_pages = MEM_SLAB_MAX_PAGES;
  Mem *m = calloc(1, sizeof *m);
  if (!m) return NULL;
  m->lock = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
  m->decouple = 1;
  m->test_no_host_vm = 1;
  m->low = 1;
  m->ext_pages = EXT_DEFAULT;
  m->lin.phys_pages = HOST;
  m->slab_default_pages = default_pages;
  m->slab_contig_max_pages = contig_max_pages;
  int ok = 1;
#define MT_(p, n) ok &= (m->p = table(n)) != NULL
  MT_(flags, GRAINS); MT_(prot, GRAINS); MT_(unit, GRAINS * 16ull);
  MT_(cpu, GRAINS * 4ull); MT_(gpu, GRAINS * 4ull);
  MT_(next, GRAINS * 4ull); MT_(prev, GRAINS * 4ull);
  MT_(taken, POOL); MT_(dirty, POOL); MT_(head, POOL * 4ull);
  MT_(lacks, HOST * 4ull); MT_(rev, HOST * 16ull); MT_(attr, GRAINS * 2ull); MT_(pageAttr, HOST * 2ull);
  MT_(refs, HOST * 4ull); MT_(moving, HOST * 4ull); MT_(queued, HOST * 4ull);
  MT_(hist, HOST * 4ull); MT_(deferPin, HOST * 4ull);
  MT_(since, HOST * 8ull); MT_(editAt, HOST * 8ull);
  MT_(lin.pin, HOST * 4ull); MT_(lin.zombie, HOST);
  MT_(host_chunks, HOST_CHUNKS_MAX * sizeof *m->host_chunks);
  MT_(gpu_slot, HOST * sizeof *m->gpu_slot);
  MT_(page_pins, HOST * sizeof *m->page_pins);
  MT_(demoted_gpu, HOST * sizeof *m->demoted_gpu);
  MT_(gpu_head, HOST * sizeof *m->gpu_head);
  MT_(gpu_next, GRAINS * sizeof *m->gpu_next);
  MT_(gpu_prev, GRAINS * sizeof *m->gpu_prev);
  MT_(demote_state, HOST * sizeof *m->demote_state);
#undef MT_
  if (ok) {
    memset(m->gpu_slot, 0xff, HOST * sizeof *m->gpu_slot);
    ok = memSlabPoolInit(&m->slab_pool, MEM_SLAB_MAX_SLABS, default_pages,
                         test_mock_slab_create, test_mock_slab_destroy, m);
  }
  if (!ok) { memDecoupleTestDestroy(m); return NULL; }
  return m;
}
void memDecoupleTestDestroy(Mem *m) {
  if (!m) return;
  memSlabPoolDestroy(&m->slab_pool);
  if (m->host_chunks) {
    for (uint32_t c = 0u; c < HOST_CHUNKS_MAX; c++) {
      if (m->host_chunks[c]) munmap(m->host_chunks[c], (size_t)HOST_CHUNK_PAGES * MEM_PAGE);
    }
    munmap(m->host_chunks, HOST_CHUNKS_MAX * sizeof *m->host_chunks);
  }
  if (m->gpu_slot) munmap(m->gpu_slot, HOST * sizeof *m->gpu_slot);
  if (m->page_pins) munmap(m->page_pins, HOST * sizeof *m->page_pins);
  if (m->demoted_gpu) munmap(m->demoted_gpu, HOST * sizeof *m->demoted_gpu);
  if (m->gpu_head) munmap(m->gpu_head, HOST * sizeof *m->gpu_head);
  if (m->gpu_next) munmap(m->gpu_next, GRAINS * sizeof *m->gpu_next);
  if (m->gpu_prev) munmap(m->gpu_prev, GRAINS * sizeof *m->gpu_prev);
  if (m->demote_state) munmap(m->demote_state, HOST * sizeof *m->demote_state);
  free(m->demote_q);
  free(m->promote_q);
  free(m->reach);
  for (Edit *x = m->edits, *nx; x; x = nx) { nx = x->next; free(x); }
  if (m->flags) munmap(m->flags, GRAINS);
  if (m->prot) munmap(m->prot, GRAINS);
  if (m->unit) munmap(m->unit, GRAINS * 16ull);
  if (m->cpu) munmap(m->cpu, GRAINS * 4ull);
  if (m->gpu) munmap(m->gpu, GRAINS * 4ull);
  if (m->next) munmap(m->next, GRAINS * 4ull);
  if (m->prev) munmap(m->prev, GRAINS * 4ull);
  if (m->lacks) munmap(m->lacks, HOST * 4ull);
  if (m->rev) munmap(m->rev, HOST * 16ull);
  if (m->lin.pin) munmap(m->lin.pin, HOST * 4ull);
  if (m->lin.zombie) munmap(m->lin.zombie, HOST);
  if (m->taken) munmap(m->taken, POOL);
  if (m->dirty) munmap(m->dirty, POOL);
  if (m->head) munmap(m->head, POOL * 4ull);
  if (m->refs) munmap(m->refs, HOST * 4ull);
  if (m->moving) munmap(m->moving, HOST * 4ull);
  if (m->queued) munmap(m->queued, HOST * 4ull);
  if (m->hist) munmap(m->hist, HOST * 4ull);
  if (m->deferPin) munmap(m->deferPin, HOST * 4ull);
  if (m->since) munmap(m->since, HOST * 8ull);
  if (m->editAt) munmap(m->editAt, HOST * 8ull);
  free(m);
}
// Invalidate cached mappings after each test edit.
static void testTableEdited(Mem *m) { __atomic_store_n(&m->tableGen, m->tableGen + 1u, __ATOMIC_RELEASE); }
int memDecoupleTestCommitFresh(Mem *m, uint32_t first, uint32_t n) {
  if (!m || !n || first >= HOST || n > HOST - first) return 0;
  lock(m);
  testTableEdited(m);   // refs[] below
  for (uint32_t k = 0u; k < n; k++) {
    uint32_t p = first + k;
    m->taken[p] = 1u;
    atomic_store_explicit(&m->gpu_slot[p], MEM_NONE, memory_order_relaxed);
    atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_relaxed);
    demoteTrackClear(m, p);
    m->refs[p] = 1u;
  }
  if (first + n > m->max_taken_page) m->max_taken_page = first + n;
  int ok = promoteFreshRunLocked(m, first, n);
  unlock(m);
  return ok;
}
int memDecoupleTestPromotePages(Mem *m, const uint32_t *pages, uint32_t n) {
  if (!m || !pages || !n) return 0;
  lock(m);
  testTableEdited(m);   // refs[] below
  for (uint32_t i = 0u; i < n; i++) {
    uint32_t p = pages[i];
    if (p >= HOST) { unlock(m); return 0; }
    if (!hostArenaEnsure(m, p)) { unlock(m); return 0; }
    m->taken[p] = 1u;
    if (p + 1u > m->max_taken_page) m->max_taken_page = p + 1u;
    m->refs[p] = 1u;
  }
  int ok = promotePagesLocked(m, pages, n);
  unlock(m);
  return ok;
}
void memDecoupleTestMarkRoUnmapped(Mem *m, const uint32_t *pages, uint32_t n, uint64_t edit_ticket) {
  if (!m || !pages || !n) return;
  lock(m);
  if (edit_ticket > m->committed) m->committed = edit_ticket;
  if (edit_ticket + 1u > m->low) m->low = edit_ticket + 1u;
  for (uint32_t i = 0u; i < n; i++) {
    uint32_t p = pages[i];
    if (p >= HOST) continue;
    demoteTrackClear(m, p);
    m->demoted_gpu[p].g[0] = p + 1u;
    atomic_store_explicit(&m->demote_state[p], DEMOTE_UNMAPPED, memory_order_release);
    m->editAt[p] = edit_ticket;
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed);
    if (gs != MEM_NONE) m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].edit = edit_ticket;
  }
  unlock(m);
}
void memDecoupleTestMarkUnmapped(Mem *m, const uint32_t *pages, uint32_t n, uint64_t edit_ticket) {
  if (!m || !pages || !n) return;
  lock(m);
  if (edit_ticket > m->committed) m->committed = edit_ticket;
  if (edit_ticket + 1u > m->low) m->low = edit_ticket + 1u;
  testTableEdited(m);   // gpu[] / refs[] below
  for (uint32_t i = 0u; i < n; i++) {
    uint32_t p = pages[i];
    if (p >= HOST) continue;
    while (m->gpu_head && m->gpu_head[p]) {
      uint32_t gg = m->gpu_head[p] - 1u;
      gpuLink_(m, gg, p + 1u, 0u);
      __atomic_store_n(&m->gpu[gg], 0u, __ATOMIC_RELEASE);   // as memGpuSubmitEx (lock-free exec readers)
    }
    m->head[p] = 0u;
    m->refs[p] = 0u;
    demoteTrackClear(m, p);
    atomic_store_explicit(&m->demote_state[p], DEMOTE_NONE, memory_order_release);
    m->editAt[p] = edit_ticket;
    uint32_t gs = atomic_load_explicit(&m->gpu_slot[p], memory_order_relaxed);
    if (gs != MEM_NONE) m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].edit = edit_ticket;
  }
  unlock(m);
}
uint32_t memDecoupleTestPageSlabCap(const Mem *m, uint32_t page) {
  if (!m || !m->decouple || page >= HOST) return 0u;
  uint32_t gs = atomic_load_explicit(&m->gpu_slot[page], memory_order_acquire);
  if (gs == MEM_NONE) return 0u;
  return m->slab_pool.slabs[gs >> MEM_SLAB_TILE_SHIFT].cap_pages;
}
void memDecoupleTestSetupMap(Mem *m, uint64_t va, uint32_t page, int map_cpu, int map_gpu, uint8_t lacks_mask) {
  if (!m || !inside(va, MEM_PAGE) || (va % MEM_PAGE) != 0u) return;
  lock(m);
  uint32_t g = grain(va);
  m->flags[g] = F_RES | ((map_cpu > 0 || (map_cpu < 0 && m->cpu[g] != 0u)) ? F_MAP : 0u);
  if (map_cpu > 0 && page < HOST) {
    link_(m, g, page + 1u);
    memset(&m->unit[g * 16ull], (int)(MEM_R | MEM_W | U_ON), 16);
  } else if (map_cpu == 0) {
    link_(m, g, 0u);
    memset(&m->unit[g * 16ull], 0, 16);
  }
  if (map_gpu >= 0) {
    uint32_t old_g = m->gpu[g];
    if (old_g && old_g - 1u < HOST && m->refs[old_g - 1u] > 0u) m->refs[old_g - 1u]--;
    uint32_t new_g = (map_gpu > 0 && page < HOST) ? (page + 1u) : 0u;
    gpuLink_(m, g, old_g, new_g);
    __atomic_store_n(&m->gpu[g], new_g, __ATOMIC_RELEASE);   // as memGpuSubmitEx (lock-free exec readers)
    if (new_g) m->refs[page]++;
    testTableEdited(m);
  }
  if (page < HOST && lacks_mask != 0xffu) {
    for (uint32_t part = 0u; part < 4u; part++)
      m->lacks[page * 4ull + part] = (lacks_mask >> part & 1u) ? MEM_W : 0u;
  }
  if (map_cpu > 1) apply(m, g, 1);   // 2: with its host protection, as install leaves it
  unlock(m);
}
int memDecoupleTestSubmit(Mem *m, uint64_t ticket, int skip_decouple_ops, int *barrier_out) {
  if (!m) return -1;
  MemSubmitHw0 hw0 = {0};
  hw0.skip_decouple_ops = skip_decouple_ops;
  int bar = 0;
  MemErr e = memGpuSubmitEx(m, NULL, ticket, &bar, &hw0);
  if (barrier_out) *barrier_out = bar;
  if (e == MEM_OK) {
    lock(m);
    if (ticket + 1u > m->low) m->low = ticket + 1u;
    unlock(m);
  }
  return (int)e;
}
void memDecoupleTestGpuUnmapVa(Mem *m, uint64_t va, uint64_t ticket) {
  if (!m || !inside(va, MEM_PAGE) || (va % MEM_PAGE) != 0u) return;
  (void)memGpuMap(m, va, NULL, 1u, ticket);
  (void)memDecoupleTestSubmit(m, ticket, 0, NULL);
}
int memDecoupleTestTriggerWritePromote(Mem *m, uint32_t page) {
  if (!m || page >= HOST) return 0;
  lock(m);
  int ok = ensureDemotedPagePromotedOnWriteLocked(m, page);
  unlock(m);
  return ok;
}
uint8_t memDecoupleTestDemoteState(const Mem *m, uint32_t page) {
  if (!m || !m->decouple || page >= HOST) return 0u;
  return atomic_load_explicit(&m->demote_state[page], memory_order_acquire);
}
uint32_t memDecoupleTestTrackedCount(const Mem *m, uint32_t page) {
  if (!m || !m->decouple || page >= HOST) return 0u;
  return demoteTrackCount(m, page);
}
uint32_t memDecoupleTestPendingPromoteCount(const Mem *m) {
  if (!m || !m->decouple) return 0u;
  return atomic_load_explicit(&m->promote_pending, memory_order_acquire);
}
