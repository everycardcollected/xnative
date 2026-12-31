// mem.h: One-copy unified <1 TiB title address space backed by Metal-owned 64 KiB pages.
// Versioned by Coordinator only.
#ifndef XNATIVE_MEM_H
#define XNATIVE_MEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_MEM_VERSION = 1 };

#define MEM_LO   0x8000000000ull            // 512 GiB
#define MEM_HI   0xff00000000ull            // 1 TiB - 4 GiB
#define MEM_PAGE 65536ull
#define MEM_UNIT 4096ull
#define MEM_NONE 0xffffffffu
enum { MEM_PHYS_PAGES = 1 << 22 };           // physical pages are numbered below this

typedef struct Mem Mem;
typedef struct MemPin MemPin;

typedef enum {
  MEM_OK, MEM_ALIGN, MEM_RANGE, MEM_TAKEN, MEM_NOT_RESERVED, MEM_NOT_COMMITTED,
  MEM_PAGES, MEM_CACHE, MEM_FULL, MEM_BUSY
} MemErr;

enum { MEM_R = 1, MEM_W = 2, MEM_X = 4, MEM_GUARD = 8 };
enum {
  MEM_COHERENT = 0, MEM_WC = 16, MEM_NOCACHE = 32,
  MEM_GPU_NONE = 64, MEM_GPU_R = 128, MEM_GPU_RW = 256
};

// Behavior for unmapped pages inside a reserved GPU window (e.g., missing corpus pages vs strict faults).
typedef enum {
  MEM_UNMAPPED_DEFAULT = 0,     // Existing sparse window behavior
  MEM_UNMAPPED_ZERO_PAGE = 1,   // Map unmapped GPU window slots to zero page (tracks stores via memZeroClean)
  MEM_UNMAPPED_FAULT_TRAP = 2   // Strict trap/check mode for tests & audits
} MemUnmappedMode;

Mem *memCreate(void *device /* id<MTLDevice> */, MemErr *why);
// Fixed at creation so queue attachment and ledger commits always agree.
Mem *memCreateWithResidency(void *device, MemErr *why, int detached);
int memGpuResidencyDetached(const Mem *);
// 1: the residency sets belong on the hardware queues, `shows`, p2Queue and mapQ. Always so when not detached; when detached only with
// XNATIVE_RESID_ATTACH=1 (default 0), which adds the sets to the queues and keeps detached mode's requests (on commit, 250 ms timer).
int memGpuResidencyOnQueues(const Mem *);
int memResidAttachWanted(void);   // XNATIVE_RESID_ATTACH is set and not 0
void memDestroy(Mem *);

// Virtual address reservations. Any auto-placed range <= 4 GiB never crosses a 4 GiB line.
MemErr memReserve(Mem *, uint64_t va, uint64_t bytes, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out);
MemErr memRelease(Mem *, uint64_t va, uint64_t bytes);
MemErr memCommit(Mem *, uint64_t va, uint64_t bytes, uint32_t rights, int gpu);
MemErr memDecommit(Mem *, uint64_t va, uint64_t bytes);
MemErr memProtect(Mem *, uint64_t va, uint64_t bytes, uint32_t rights, uint32_t *old_first);

typedef struct { uint64_t base, bytes; uint32_t rights; int state, gpu; uint32_t page; } MemInfo;
enum { MEM_FREE_, MEM_RESERVED_, MEM_COMMITTED_, MEM_MAPPED_ };
void memQuery(Mem *, uint64_t va, MemInfo *);

// Physical 64 KiB Metal-owned pages.
MemErr memPages(Mem *, uint32_t n, uint32_t align_pages, uint32_t *first);
MemErr memFree(Mem *, uint32_t first, uint32_t n);
MemErr memMap(Mem *, uint64_t va, const uint32_t *pages, uint32_t n, uint32_t rights);
MemErr memScatter(Mem *, const uint64_t *va, const uint32_t *pages, uint32_t n, uint32_t rights);
const void *memPageBytes(Mem *, uint32_t page);
const void *memPagePin(Mem *, uint32_t page);
void memPageUnpin(Mem *, uint32_t page);
// As memPagePin, with a check that the read lies within the page.
const void *memPagePinRead(Mem *, uint32_t page, uint32_t off, uint32_t bytes);
void memPageTouchWrite(Mem *, uint32_t page, uint32_t offset, uint32_t bytes);
// The caller writes every one of these bytes before memPageHostEnd (DirectStorage).
void *memPageHostBegin(Mem *, uint32_t page, uint32_t offset, uint32_t bytes);
void memPageHostEnd(Mem *, uint32_t page);
uint32_t memPageAt(Mem *, uint64_t va);
// To count with: memPageAt without the lock, so it never waits; it may be a moment old. For a thread that holds a page pin: drop() waits for
// the pins under the lock, so such a thread must not wait for the lock.
uint32_t memPagePeek(Mem *, uint64_t va);
// 1 if a CPU-only commit page backs va now (numbered from HOST up, never a GPU page: memPageAt says
// MEM_NONE for it), else 0.
int memCpuOnlyAt(Mem *, uint64_t va);
// the GPU VA mappings of physical page `page` that stand (committed map edits).
uint32_t memPageGpuMaps(Mem *, uint32_t page);
// inspect physical page lacks/rev/CPU aliases/GPU mapping/owner bytes (read-only).
void memHInspectPage(Mem *, uint32_t page, uint32_t part, uint64_t va, char *out, uint32_t cap);

// Fault handling & 4 KiB unit rights.
typedef enum {
  MEM_FAULT_TITLE, MEM_FAULT_GUARD, MEM_FAULT_RETRY, MEM_FAULT_BY_HAND, MEM_FAULT_NOT_OURS
} MemFault;
typedef struct { MemFault what; uint64_t fault_addr; void *hand; } MemVerdict;
MemVerdict memFault(Mem *, uint64_t addr, uint32_t bytes, uint32_t access);
void memFaultDone(Mem *, uint64_t addr, uint32_t bytes);
// A fault whose access is unknown (the translated code's host instruction did not decode): never BY_HAND. Asks the
// touch hook for a write wherever the guest unit allows writing (a write grant covers reads; else a read), then RETRY once
// the host page has the right; NOT_OURS when it cannot have it (no CPU mapping). Counted: no_hand, no_hand_refused.
MemVerdict memFaultNoHand(Mem *, uint64_t addr, uint32_t bytes);
// A single aligned release store through the backing of an already writable
// unit. Returns zero without writing when normal fault processing is needed.
int memTryStore64(Mem *, uint64_t addr, uint64_t value);
// Decline directly accessible pages. Otherwise perform one naturally
// aligned scalar access with the backing pinned by
// the mem lock. The operation must be a nonblocking leaf, must not call mem
// or retain the pointer, and may access only the granted bytes.
int memTryScalar(Mem *, uint64_t addr, uint32_t bytes, uint32_t access,
                 void (*perform)(void *arg, void *alias), void *arg);
// memTryScalar for a plain (non-atomic) load or store that need not be aligned, as long as it stays
// inside one MEM_UNIT (so one 16 KiB host part and one coherence verdict). perform must not need alignment.
int memTryScalarUnaligned(Mem *, uint64_t addr, uint32_t bytes, uint32_t access,
                          void (*perform)(void *arg, void *alias), void *arg);
// For a write mark tracking changes to readable bytes, complete an
// identical byte store without granting write access to the page. Use
// only with a tracker that observes contents, not individual accesses.
int memTrySameStore8(Mem *, uint64_t addr, uint8_t value);
// Single-granule, already accessible operands. Refusal has no side effects.
int memTryMove(Mem *m, uint64_t dst, uint64_t src, uint64_t bytes);
int memTryFill(Mem *m, uint64_t dst, uint8_t val, uint64_t bytes);
int memTryCmp(Mem *m, uint64_t a, uint64_t b, uint64_t bytes, int *out);
// The operand lies in one 16 KiB host page that the host lets the title access now, and nobody observes accesses. Takes no
// lock, so it is only a hint: the page may change at once, and the access then faults (xn_direct_copy.h).
int memDirect(const Mem *m, uint64_t va, uint64_t bytes, uint32_t access);
// memHostRead and memHostWrite of a thread that runs the title's code go to the title's own address first, without the gate, as
// its translated loads and stores do. Other threads keep the gate: a page that closes meanwhile needs a fault server, and what the
// servers wait for may be one of them.
typedef int (*MemTitleCopy)(uint64_t dst, uint64_t src, uint64_t bytes);   // 1 done, 0 faulted: xnDirectRead, xnDirectMove (xn_direct_copy.h)
void memSetTitleCopy(MemTitleCopy read, MemTitleCopy write);               // before any thread runs; without it everything takes the gate
extern uint32_t g_xn_host_direct;   // XNATIVE_HOST_DIRECT; a control script may change it at any time
void memDirectThread(void);         // this thread runs the title's code from now on

// Short-lived per-thread host bracket (system calls, bulk staged uploads).
#define MEM_BRACKET_HELD (~0ull)
void *memHostBegin(Mem *, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad);
void memHostEnd(Mem *, uint64_t va, uint64_t bytes);
int memHostRead(Mem *, uint64_t va, void *dst, uint64_t bytes, uint64_t *bad);
int memHostWrite(Mem *, uint64_t va, const void *src, uint64_t bytes, uint64_t *bad);
// Sets the bits of `mask` in one aligned word to those of `value` in one step, so no store of the title is lost. *found: the word before. 0: not writable.
int memHostChange32(Mem *, uint64_t va, uint32_t mask, uint32_t value, uint32_t *found);

// Long-lived transferable pin (e.g., fence cells owned by exec across threads without blocking thread brackets).
MemPin *memPinCreate(Mem *, uint64_t va, uint64_t bytes, uint32_t access, void **host_ptr, MemErr *why);
void memPinRelease(Mem *, MemPin *);

// Dirty marks & touch handler (preserves per-4 KiB / 16 KiB dirty precision).
typedef int (*MemTouch)(void *ctx, uint32_t page, uint32_t part, uint32_t access);
// Returns once no call of the previous hook is in flight (the owner may then free its state).
void memSetTouch(Mem *, MemTouch, void *ctx);
uint64_t memLastTouchRange(uint32_t *bytes, int *allow_by_hand);
// The path of the calling thread's last access check (MEM_SRC_*): a guest fault, a host bracket or copy, a pin, a
// physical-page host access. Read inside the touch handler to tell who asked.
enum { MEM_SRC_CPU = 1, MEM_SRC_HOST = 2, MEM_SRC_PIN = 3, MEM_SRC_PAGE = 4 };
uint32_t memLastTouchSrc(void);
// observer watch (off unless enabled; recording only, never a coherence decision). memWatchArm takes the
// host rights of the 16 KiB parts of [va, va + bytes) until their first access by the guest (fault) or a host
// bracket, copy or pin; that access restores the rights and calls fn(ctx, va, bytes, parts, access, src) under mem's
// lock (fn must not block or call mem). Physical-page accesses report va = page * MEM_PAGE + offset, src MEM_SRC_PAGE.
// Returns the parts newly armed.
typedef void (*MemWatchFn)(void *ctx, uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src);
void memWatchEnable(Mem *, MemWatchFn fn, void *ctx);
uint32_t memWatchArm(Mem *, uint64_t va, uint64_t bytes);
MemErr memMark(Mem *, const uint32_t *pages, uint32_t n, uint32_t parts, uint32_t rights);
// a never-waiting R-bit edit of write-protected parts (mem.m): parts that lack W lose R too.
MemErr memMarkRevokeRead(Mem *, const uint32_t *pages, uint32_t n, uint32_t parts);
// The guard: a second owner of write protection (the texture memory owner, xn_tm_guard.c), independent of the touch hook
// and memMark. A part is writable only while neither owner protects it; a write asks each owner that does. The touch hook
// first: if it refuses, the guard is not told. Unset (the default), mem behaves as if this did not exist.
//  touch: a write is about to land on a part the guard protects. Called without mem's lock, in the fault handler too. Returns
//    the parts (bit mask) that may be written without a fault from now on; `part` always counts as one of them. The answer is void
//    if a memGuardProtect or memMark of the part comes in between: then the write asks again.
//  fresh: a page that was freed while protected is about to be zeroed and handed out again; these parts are not protected any
//    more. Called with mem's lock held: it must not call mem, nor wait for a thread that may.
// touch = NULL takes the guard off, and its protections with it. Returns once no call of the previous one is in flight.
typedef uint32_t (*MemGuardTouch)(void *ctx, uint32_t page, uint32_t part);
typedef void (*MemGuardFresh)(void *ctx, uint32_t page, uint32_t parts);
void memSetGuard(Mem *, MemGuardTouch touch, MemGuardFresh fresh, void *ctx);
// Write-protects parts arm[i][1] (bit mask) of page arm[i][0] for the guard, on every CPU address of the page, now and
// later. Waits, as memMark does, for the host brackets and stores by hand that are under way there (not for a MemPin), so on
// return every write begun before is done and every later one calls touch first. A free page is protected without a wait:
// its number may be used again. MEM_BUSY: the calling thread holds a bracket there, so the promise cannot be kept (the
// arms before that one stand). MEM_NOT_RESERVED: no guard is set.
MemErr memGuardProtect(Mem *, const uint32_t (*arm)[2], uint32_t n);
void memSetUnmappedMode(Mem *, MemUnmappedMode mode);
void memSetGpuFallback(Mem *, int on);

// GPU mappings, window table, residency, and contiguous completion frontier.
MemErr memGpuMap(Mem *, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before_ticket);
uint64_t memGpuAddr(Mem *, uint64_t va, uint64_t bytes);
uint32_t memGpuPageAt(Mem *, uint64_t va);
uint64_t memGpuTable(Mem *);
const uint64_t *memGpuWindowTableHost(Mem *);
// Changes after publishing new GPU window bases, independent of page mappings.
uint64_t memGpuWindowGeneration(const Mem *);
int memZeroClean(Mem *);
void *memGpuBuffer(Mem *, uint64_t va, uint64_t bytes, uint64_t *offset);
void *memGpuResidency(Mem *);
int memGpuRequestResidency(Mem *); // keep the residency set wired while the GPU is idle; 0 if mem was busy (see exec_metal keepResident)
MemErr memGpuSubmit(Mem *, void *queue, uint64_t ticket, int *barrier);
// precise same-queue hw0 wait for narrowed live remaps.
// When precise_hw0 != 0, a live remap/unmap replaces the
// unconditional m->turn full self-drain with:
//   - MEM_HW0_DRAIN_SKIP: hw0_wait_ev == 0 or hw0_event (MTLSharedEvent) already signaled >= hw0_wait_ev.
//   - MEM_HW0_DRAIN_WAIT: [q waitForEvent:hw0_event value:hw0_wait_ev] (and invokes note_hw0_wait if set).
//   - MEM_HW0_DRAIN_FULL: fallback full m->turn signal+wait self-drain (when precise_hw0 == 0 or hw0_event == NULL).
enum {
  MEM_HW0_DRAIN_NONE = 0,
  MEM_HW0_DRAIN_SKIP = 1,
  MEM_HW0_DRAIN_WAIT = 2,
  MEM_HW0_DRAIN_FULL = 3
};
typedef struct {
  int precise_hw0;
  void *hw0_event;                             // id<MTLEvent> (GPU-private) of hw0
  uint64_t hw0_wait_ev;                        // exact hw0 ticket event to wait on (0 = none needed)
  uint64_t hw0_done_ev;                        // newest hw0 ticket known completed on GPU (lock-free skip watermark)
  void (*note_hw0_wait)(void *ctx, uint64_t);  // optional: records wait max on hw0_event for recovery/exit
  void *note_hw0_wait_ctx;
  int *out_mode;                               // optional: receives MEM_HW0_DRAIN_*
  int skip_decouple_ops;                       // 1 on non-primary hw!=0 or mapQ: defer decouple promote_q/demote_q to hw0
  uint64_t *out_table_gen;                     // optional: memGpuTableGen behind this call; left alone if the call fails
} MemSubmitHw0;
MemErr memGpuSubmitEx(Mem *, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0);
// (src/mem/mem_list.h): list an extent before its first GPU mapping, without the memory lock.
uint32_t memGpuExtentPages(const Mem *);          // pages per extent; 0 when GPU memory is not held in extents
int memGpuListExtent(Mem *, uint32_t extent);     // list, commit, request, then mark; 1 if it was not listed. Blocks.
void memGpuListLate(Mem *, uint32_t extent);      // the next submit does so before it takes the lock. Never blocks.
void memGpuWatchExtent(Mem *, uint32_t extent);   // count it if a submit has to list it under the lock after all
void memGpuListStats(Mem *, uint64_t *listed_under_lock, uint64_t *longest_ns);
// Replay unlanded live GPU mapping edits (ticket > event.signaledValue) + zeroAt/turn/event catch-up
// onto a fresh replacement MTL4CommandQueue after hw0 recovery. Returns count of replayed edits, or < 0 on error.
int memGpuReplayUnlanded(Mem *, void *newQueueHandle);
// Emits a queue-side wait on the sparse-edit completion event up to `ticket` (multi-queue serialization).
void memGpuWaitEdits(Mem *, void *queue, uint64_t ticket);
// Current committed mappings. Missing pages and overlapping Metal windows
// count as potential aliases. A result is valid only until the next map edit.
int memGpuRangeAliased(Mem *, uint64_t va, uint64_t bytes);
// 1 iff any backed page in [va, va + bytes) (or physical page range [first_phys, last_phys])
// is currently pinned by a SharedLinear texture lease (memLinPagePinned). Multi-VA non-SL pages, window STEP
// overlaps, and unbacked pages return 0.
int memGpuRangeHasSharedLinear(Mem *, uint64_t va, uint64_t bytes);
int memGpuPhysRangeHasSharedLinear(Mem *, uint32_t first_phys, uint32_t last_phys);
// what a producer-scoped fault readback into guest [va, va + bytes) must know about aliasing, by the
// committed mappings now. MEM_RB_UNBACKED: outside mem, or a page with no GPU backing (fall back to all-HW).
// MEM_RB_MULTI_VA: a page's physical backing is mapped at more than one guest VA (refs > 1): a convert through
// another VA reaches the same bytes. Unlike memGpuRangeAliased (a barrier-visibility test), window-STEP overlap
// and window-crossing ranges are not reported: they are two MTLBuffers over one guest VA, no ordering hazard.
enum { MEM_RB_UNBACKED = 1u, MEM_RB_MULTI_VA = 2u };
uint32_t memGpuRangeRbAlias(Mem *, uint64_t va, uint64_t bytes);
// memGpuRangeRbAlias for a MAINT upload's source, scanning every page (no early stop) and saying why a range
// is MEM_RB_UNBACKED: MEM_RB_OUTSIDE (not inside mem: alone), MEM_RB_UNMAPPED (a page with no GPU mapping at its VA),
// MEM_RB_HOSTPG (a GPU entry naming host-only memory; not made by memGpuMap). MULTI_VA is reported for the mapped
// pages even when others are unmapped.
enum { MEM_RB_OUTSIDE = 4u, MEM_RB_UNMAPPED = 8u, MEM_RB_HOSTPG = 16u };
uint32_t memGpuRangeUpAlias(Mem *, uint64_t va, uint64_t bytes);
// the three barrier predicates above from ONE page walk. Facts of guest [va, va + bytes):
//   MEM_BAR_UNBACKED  a page with no GPU mapping or naming host-only memory; also !m, bytes 0, wrap or outside mem
//                     (== MEM_RB_UNBACKED).
//   MEM_BAR_MULTI_VA  a page BEFORE the first UNBACKED page has refs != 1 (== MEM_RB_MULTI_VA: memGpuRangeRbAlias stops
//                     at the first unbacked page; later pages are moot, UNBACKED already decides every consumer).
//   MEM_BAR_SL        a backed page is pinned by a SharedLinear lease (every page, also past an unbacked one).
//   MEM_BAR_WINDOW    the range starts in a window's STEP overlap or crosses into the next window; also !m / bytes 0 /
//                     wrap / outside mem.
// Exact equivalences (bit-for-bit, any va / bytes, tests/unit/test_mem_bar_facts.c):
//   memGpuRangeAliased(m, va, bytes)          == (f != 0)
//   memGpuRangeHasSharedLinear(m, va, bytes)  == ((f & MEM_BAR_SL) != 0)
//   memGpuRangeRbAlias(m, va, bytes)          == (f & (MEM_BAR_UNBACKED | MEM_BAR_MULTI_VA))
// stop_mask 0: every bit is exact. stop_mask != 0: the walk may stop once (f & stop_mask) == stop_mask; then the bits
// outside stop_mask are a lower bound (a set bit is true, a clear one unknown). While (f & stop_mask) != stop_mask the
// walk ran to the end and every bit is exact.
// EXEC THREAD ONLY for the fast path (memGpuSubmitEx's thread, the GPU table's and refs' single writer): no lock, no
// CAS, one walk, and a small exec-thread-only cache keyed by (first granule, granules) and validated by
// (memGpuTableGen, memLinLeaseGen) read before the walk. Any other thread (or before the first memGpuSubmitEx) gets the
// same answer through the locked shared-copy walk and no cache (counted in MemBarFactsStats.foreign).
// Valid until the next memGpuSubmitEx / memLinLease change.
enum { MEM_BAR_UNBACKED = 1u, MEM_BAR_MULTI_VA = 2u, MEM_BAR_SL = 4u, MEM_BAR_WINDOW = 8u };
uint32_t memGpuRangeBarFacts(Mem *m, uint64_t va, uint64_t bytes, uint32_t stop_mask);
typedef struct {
  uint64_t hits;     // exec thread: answered from the cache
  uint64_t misses;   // exec thread: walked (and cached)
  uint64_t foreign;  // not the exec thread: locked walk, uncached
} MemBarFactsStats;
void memGpuBarFactsStats(Mem *, MemBarFactsStats *out);   // any thread; relaxed counters
// EXEC THREAD ONLY (the thread that calls memGpuSubmit, the GPU table's single writer): no lock, no
// atomic read-modify-write. The physical byte runs (page << 16 | offset) behind guest [va, va + bytes) by the committed
// GPU mappings: sorted, disjoint, coalesced; more than cap runs merge their closest physical neighbours (a superset:
// never loses coverage; exec_bar_defer.h xn_bd_run_insert). Returns 0 (XN_BD_PHYS_OK) with *out_n runs written, or
// MEM_RB_UNBACKED when any page is outside [MEM_LO, MEM_HI) (wrap-around included), has no GPU mapping or names
// host-only memory (also cap == 0 / runs == NULL): then *out_n = 0 and no run is reported (runs[] is scratch).
// bytes == 0: *out_n = 0, OK.
// with an exact per-page SharedLinear pin check (before run merging, so merged gaps
// between physical runs never falsely hit unrelated SL pages). out_has_sl may be NULL.
uint32_t memGpuPhysRunsSl(Mem *, uint64_t va, uint64_t bytes, uint64_t (*runs)[2], uint32_t cap, uint32_t *out_n, int *out_has_sl);
// Thread-safe (any thread) exact physical byte-run snapshot behind guest
// [va, va + bytes). Prefers m->cpu[g] (reflecting synchronous memMap/memScatter before async GPU map lands),
// falls back to m->gpu[g]. Only Metal-owned physical pages (< HOST) qualify; NEVER merges gaps between disjoint
// physical pages. Writes sorted, disjoint, strictly-coalesced [lo, hi) runs ((phys_page << 16) | off) to runs[].
enum { MEM_PHYS_RUNS_OK = 0u, MEM_PHYS_RUNS_UNBACKED = 1u, MEM_PHYS_RUNS_OVERFLOW = 2u };
uint32_t memPhysRuns(Mem *, uint64_t va, uint64_t bytes, uint64_t (*runs)[2], uint32_t cap, uint32_t *out_n);
// Monotonic generation incremented on every SharedLinear lease pin / unpin (keys cached has_sl in XnBdBigCache).
uint64_t memLinLeaseGen(Mem *);
// exact dense linear binding. A guest range qualifies only when, under one mapping snapshot,
// every 64 KiB granule of [va, va + length) is reserved, GPU-mapped to a Metal-owned physical page, CPU-aliased to that
// same page, has no edit outstanding (busy / deferred CPU remap / queued GPU map edit), and the pages are exactly
// first_page + i in guest order inside one extent (one 16 MiB heap and its shared `dense` MTLBuffer). Then the bytes are
// x->dense [offset, offset + length): offset = (first_page % 256) * MEM_PAGE + va % MEM_PAGE.
typedef struct {
  void *buffer;          // id<MTLBuffer> the extent's dense buffer, retained while bound (NULL from memCheckLinearBinding)
  uint64_t offset;       // byte offset inside buffer
  uint64_t length;       // == the length asked for
  uint64_t mapping_gen;  // mem's mapping generation when bound (memValidateLinearBinding: no edit since)
  uint32_t extent;       // first_page / 256
  uint32_t first_page;   // first physical page
  uint32_t page_count;   // contiguous 64 KiB physical pages
  uint64_t lease;        // 0 = unbound
} MemLinearBinding;
enum {
  MEM_LIN_OK = 0,
  MEM_LIN_REJ_RANGE = 1,            // length 0, wrap, outside mem, or more pages than one extent holds
  MEM_LIN_REJ_UNMAPPED = 2,         // a granule unreserved, without a GPU mapping, or naming host-only memory
  MEM_LIN_REJ_CPU_GPU_MISMATCH = 3, // the CPU alias reaches another backing than the GPU mapping (or none)
  MEM_LIN_REJ_PENDING_EDIT = 4,     // a map edit is in flight on a granule
  MEM_LIN_REJ_DISCONTIG = 5,        // physical pages not first_page + i in guest order (scatter, permutation, gap)
  MEM_LIN_REJ_CROSS_EXTENT = 6,     // consecutive pages, but across an extent line (two Metal buffers)
  MEM_LIN_REJ_NO_DENSE = 7,         // the extent has no dense buffer
  MEM_LIN_REJ_COUNT = 8
};
static inline const char *memLinReasonName(uint32_t r) {
  static const char *const n[MEM_LIN_REJ_COUNT] = {"ok", "range", "unmapped", "cpu_gpu_mismatch", "pending_edit",
                                                   "discontig", "cross_extent", "no_dense"};
  return r < MEM_LIN_REJ_COUNT ? n[r] : "?";
}
// 1 = bound (*reason_out MEM_LIN_OK): the extent is pinned (never reaped), each physical page is pinned (a memFree or a
// commit strip of it parks it as a zombie: still taken, never reallocated or remapped, until the lease retires) and the
// dense buffer is retained. 0 = refused (*out zeroed, *reason_out MEM_LIN_REJ_*). Any thread.
int memAcquireLinearBinding(Mem *, uint64_t va, uint64_t length, MemLinearBinding *out, uint32_t *reason_out);
// Read-only probe (diagnostics): the same verdict and placement, nothing pinned or retained (buffer NULL, lease 0).
// Valid only until the next map edit. Returns the MEM_LIN_* reason.
uint32_t memCheckLinearBinding(Mem *, uint64_t va, uint64_t length, MemLinearBinding *out);
// 1 while guest [va, va + b->length) still maps exactly b's pages with no map edit (applied or queued) since b was bound.
int memValidateLinearBinding(Mem *, uint64_t va, const MemLinearBinding *b);
// Give b back once the GPU is past done_edit (the last ticket that may reference it; 0 = none: at once). The pins,
// the dense retain and any zombie page drops happen when the contiguous completion frontier passes done_edit (here or in
// memGpuEnded); never earlier, never after a GPU failure. b->lease and b->buffer are cleared.
void memReleaseLinearBindingAfter(Mem *, MemLinearBinding *b, uint64_t done_edit);
typedef struct { uint64_t acquired, released, retired, live, pending_release, deferred_drops, zombie_drops, rel_oom; } MemLinearStats;
void memLinearStats(Mem *, MemLinearStats *out);
// the GPU table's version: grows whenever memGpuSubmit stores into it (exec thread; any thread may read it).
// Equal versions bracket bit-for-bit equal table entries, so (va, bytes, version) keys a cache of memGpuPhysRunsSl.
uint64_t memGpuTableGen(Mem *);
// Marks `ticket` completed; advances contiguous completion frontier before allowing page retirement.
void memGpuEnded(Mem *, uint64_t ticket, int failed);
// 1 once any GPU ticket failed (memGpuEnded failed: device lost / timeout); lock-free, any thread.
int memGpuFailed(Mem *);
uint64_t memGpuFrontier(Mem *);
// Capture-replay helper: alias unused GPU steer table GiBs (< 512 GiB) to mapped GiBs in [MEM_LO, MEM_HI).
void memAliasGpuBand(Mem *, uint32_t guest_gib, uint32_t mapped_gib, uint32_t count_gib);
// Armed-only capture write-quiesce. While on=1, guest CPU writes
// to [MEM_LO, MEM_HI) and host write brackets park cleanly until on=0 restores protections.
void memCaptureQuiesce(Mem *, int on);

typedef struct {
  uint64_t pages, mapped_runs, wired_bytes, faults, by_hand, guard, touches, marks, gpu_edits, waits, wait_ticket_max;
  uint64_t no_hand, no_hand_refused; // memFaultNoHand: retried after the touch hook was asked / refused (no host right)
} MemCounts;
MemCounts memCount(Mem *);
typedef struct {
  uint64_t extents_alloc, extents_resident, extents_bytes, host_extents_alloc, committed_pages, mapped_runs;
} MemBreakdown;
void memMemStats(Mem *, MemBreakdown *out);

// Empirical page-class census ([MEM_PAGE_CENSUS hb]) and decoupled 2-tier GPU backing pool
// (XNATIVE_MEM_DECOUPLE=0|1, default 0).
typedef struct {
  uint64_t total_taken;      // allocated guest physical pages in [0, HOST)
  uint64_t unmapped_pool;    // taken && head[p] == 0 && refs[p] == 0 (free-list XMemAllocatePhysicalPages)
  uint64_t gpu_mapped;       // taken && refs[p] > 0
  uint64_t cpu_only_mapped;  // taken && head[p] != 0 && refs[p] == 0
  uint64_t lin_pinned;       // taken && memLinPagePinned(p)
  uint64_t ext_res;          // resident GPU extents or live resident GPU slabs
  uint64_t ext_alloc;        // allocated GPU extents or live GPU slabs
  uint64_t ext_bytes;        // total GPU extent/slab bytes
  uint64_t host_ext_alloc;   // host-only extents (e >= HOST/ep)
  uint32_t decouple_on;
  uint32_t slab_default_mib;
  uint32_t slab_contig_max_mib;
  uint64_t gpu_slabs_live;
  uint64_t gpu_slabs_peak;
  uint64_t gpu_slab_bytes;
  uint64_t slabs_reclaimed;
  uint64_t host_only_pages;  // taken && gpu_slot[p] == MEM_NONE
  uint64_t gpu_backed_pages; // taken && gpu_slot[p] != MEM_NONE
  uint64_t demoted_ro;       // cumulative swizzled RO pages migrated to host_arena
  uint64_t demoted_unmap;    // cumulative unmapped pool pages migrated to host_arena
  uint64_t promoted;         // cumulative host_arena -> gpu_slab promotions
  uint64_t demote_pending;   // currently queued/unmapped waiting for migration
  uint64_t ring_staged_conv; // cumulative tex_conv uploads staged via upload ring
  uint64_t ro_rej_map;            // sum of ro_rej_no_page + gpu_mismatch + cpu_mismatch + already_host + already_demoted
  uint64_t ro_rej_no_page;        // memDemoteRoPages rejections: !page(m, p)
  uint64_t ro_rej_gpu_mismatch;   // memDemoteRoPages rejections: m->gpu[g] != p + 1
  uint64_t ro_rej_cpu_mismatch;   // memDemoteRoPages rejections: m->cpu[g] != 0 && m->cpu[g] != p + 1
  uint64_t ro_rej_already_host;   // memDemoteRoPages rejections: gpu_slot[p] == MEM_NONE
  uint64_t ro_rej_already_demoted;// memDemoteRoPages rejections: demoted_gpu[p] active || demote_state[p] != DEMOTE_NONE
  uint64_t ro_rej_refs;           // memDemoteRoPages rejections: refs == 0, refs > MEM_DEMOTE_MAX_REFS (4), or unidentifiable GPU aliases
  uint64_t ro_rej_lacks;          // memDemoteRoPages rejections: any 16 KiB part lacked MEM_W protection
  uint64_t ro_rej_busy;           // memDemoteRoPages rejections: queued / moving / deferPin / linPinned / bracket
} MemPageCensus;
void memPageCensus(Mem *, MemPageCensus *out);
int memDecoupleEnabled(const Mem *);
int memHasPendingPromote(const Mem *);
int memHasPendingDecoupleOps(const Mem *);
int memGpuRangeResident(Mem *, uint64_t va, uint64_t bytes);
void memNoteRingStagedConv(Mem *, uint64_t count);
uint32_t memDemoteRoPages(Mem *, const uint64_t *vas, const uint32_t *pages, uint32_t n);
uint32_t memDemoteIdlePages(Mem *, uint32_t max_pages);
MemErr memPromoteVaToGpu(Mem *, uint64_t va, uint64_t bytes);

// pure-C GPU slab pool core (used by mem.m under XNATIVE_MEM_DECOUPLE=1 and unit-tested CPU-only).
enum {
  MEM_SLAB_TILE_SHIFT = 10,
  MEM_SLAB_TILE_MASK  = (1u << MEM_SLAB_TILE_SHIFT) - 1u,
  MEM_SLAB_MAX_PAGES  = 1024u,
  MEM_SLAB_WORDS      = MEM_SLAB_MAX_PAGES / 64u,
  MEM_SLAB_MAX_SLABS  = 16384u,
  MEM_DEMOTE_MAX_REFS = 4u,
};
typedef struct MemSlab {
  void *heap;
  void *dense;
  char *base;
  uint32_t cap_pages;
  uint32_t gpu_refs;
  _Atomic uint32_t pins;
  int resident;
  uint64_t edit;
  uint64_t used_bits[MEM_SLAB_WORDS];
} MemSlab;
typedef struct MemSlabPool {
  MemSlab *slabs;
  uint32_t max_slabs;
  uint32_t default_pages;
  uint32_t slabs_live;
  uint32_t slabs_peak;
  uint32_t high_slab;
  uint64_t bytes_live;
  uint64_t bytes_peak;
  uint64_t slabs_created;
  uint64_t slabs_reclaimed;
  int (*create_slab)(void *ctx, uint32_t slab_idx, uint32_t cap_pages,
                     void **heap_out, void **dense_out, char **base_out);
  void (*destroy_slab)(void *ctx, uint32_t slab_idx, MemSlab *slab);
  void *cb_ctx;
} MemSlabPool;
int memSlabPoolInit(MemSlabPool *pool, uint32_t max_slabs, uint32_t default_pages,
                    int (*create_slab)(void *, uint32_t, uint32_t, void **, void **, char **),
                    void (*destroy_slab)(void *, uint32_t, MemSlab *), void *cb_ctx);
void memSlabPoolDestroy(MemSlabPool *pool);
int memSlabPoolAllocRun(MemSlabPool *pool, uint32_t run_len, uint32_t *slab_out, uint32_t *tile_out);
uint32_t memSlabChunkLen(uint32_t default_pages, uint32_t contig_max_pages, uint32_t run_len, int is_contiguous);
int memSlabPoolFreeSlot(MemSlabPool *pool, uint32_t gpu_slot);
int memSlabPoolCanReap(const MemSlab *slab, int past_edit);
uint32_t memSlabPoolReap(MemSlabPool *pool, int (*is_past)(void *ctx, uint64_t edit), void *past_ctx);
int memMigrateAliasesHost(void *dst_page, const void *src_page, const uint64_t *alias_vas,
                          const uint8_t *part_rights4, uint32_t n_aliases);

// CPU-only test harness for Mem decouple slab-splitting, RO demotion, and unmap reclamation (zero Metal).
Mem *memDecoupleTestCreate(uint32_t default_pages, uint32_t contig_max_pages);
void memDecoupleTestDestroy(Mem *m);
int memDecoupleTestCommitFresh(Mem *m, uint32_t first, uint32_t n);
int memDecoupleTestPromotePages(Mem *m, const uint32_t *pages, uint32_t n);
void memDecoupleTestMarkRoUnmapped(Mem *m, const uint32_t *pages, uint32_t n, uint64_t edit_ticket);
void memDecoupleTestMarkUnmapped(Mem *m, const uint32_t *pages, uint32_t n, uint64_t edit_ticket);
uint32_t memDecoupleTestPageSlabCap(const Mem *m, uint32_t page);
void memDecoupleTestSetupMap(Mem *m, uint64_t va, uint32_t page, int map_cpu, int map_gpu, uint8_t lacks_mask);
int memDecoupleTestSubmit(Mem *m, uint64_t ticket, int skip_decouple_ops, int *barrier_out);
void memDecoupleTestGpuUnmapVa(Mem *m, uint64_t va, uint64_t ticket);
int memDecoupleTestTriggerWritePromote(Mem *m, uint32_t page);
uint8_t memDecoupleTestDemoteState(const Mem *m, uint32_t page);
uint32_t memDecoupleTestTrackedCount(const Mem *m, uint32_t page);
uint32_t memDecoupleTestPendingPromoteCount(const Mem *m);
// The barrier tests take the same locks and update the same generations after each store as the production writers.
void memBarFactsTestSetOwn(Mem *m, uint32_t own);                  // window geometry (STEPs per window); 0 = none
void memBarFactsTestSetGpu(Mem *m, uint64_t va, uint32_t entry);   // raw GPU entry of va's granule (backing + 1 / 0)
void memBarFactsTestSetRefs(Mem *m, uint32_t page, uint32_t refs); // raw GPU mapping count of a physical page
void memBarFactsTestPin(Mem *m, uint32_t first, uint32_t n, int pin); // SharedLinear lease pin (1) / unpin (0)

const char *memText(MemErr);

#ifdef __cplusplus
}
#endif
#endif
