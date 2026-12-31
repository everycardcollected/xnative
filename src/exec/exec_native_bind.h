// Native bindings use buffer 1 for NativeRoot.
// Resolves static ExecBindSlot[] tables on the CPU into immutable per-dispatch NativeSlot[] +
// NativeRoot records in the ticket's upload ring, with fail-closed fallback on any hazard.
#ifndef XNATIVE_EXEC_NATIVE_BIND_H
#define XNATIVE_EXEC_NATIVE_BIND_H

#include "exec.h"
#include "gpu_abi.h"
#include "mem.h"
#include "v2/access2.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_class_facts.h"
#include "exec_ready_at_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  EXEC_BIND_OK = 0,
  EXEC_BIND_FALLBACK_LEGACY = 1,
} ExecBindResult;

#define EXEC_NB_DIRTY_RING 4096u
#define EXEC_NB_DIRTY_BUCKETS 4096u

typedef struct {
  uint64_t va;
  uint64_t bytes;
  uint64_t ticket;
  uint32_t back, _pad;       // a conversion into guest memory (execNbNoteBacks), not a copy or a fill
} ExecNbDirtyWrite;

typedef struct {
  ExecNbDirtyWrite ring[EXEC_NB_DIRTY_RING];
  uint32_t         count;
  uint32_t         head;
  uint64_t         overflow_ticket;
  // Upper bounds only. Bucket collisions and old entries can cause an
  // extra exact scan, never a missed overlap. The encoder owns this table.
  uint64_t         wide_ticket;
  uint64_t         page_ticket[EXEC_NB_DIRTY_BUCKETS];
  // bumped on every recorded GPU write (incl. coalesced, overflow and wide ones). A bind memo
  // entry that observed `gen` unchanged needs no range recheck (`ended` only grows: clean stays clean).
  uint64_t         gen;
  uint32_t         overflow_back;   // the write that overflowed was a conversion
  uint32_t         by_back;         // a read was refused only because of conversions. The caller of a bind sets it to 0 before
} ExecNbDirtyTracker;

// Row version for the bind memo. Low 8 bits = writers in progress,
// high 24 bits = completed-write sequence. Nesting-safe (concurrent writers just stack), never blocks.
#define EXEC_NB_ROWVER_BUSY_MASK 0xffu
static inline void execNbRowVerBegin(_Atomic uint32_t *v) {
  if (!v) return;
  atomic_fetch_add_explicit(v, 1u, memory_order_acq_rel);
  atomic_thread_fence(memory_order_release);
}
static inline void execNbRowVerEnd(_Atomic uint32_t *v) {
  if (!v) return;
  // -1 writer, +1 completed write: 0x100 - 1.
  atomic_fetch_add_explicit(v, EXEC_NB_ROWVER_BUSY_MASK, memory_order_release);
}
// Reader snapshot: must be taken BEFORE reading the row. A busy snapshot poisons the read.
static inline uint32_t execNbRowVerRead(const _Atomic uint32_t *v) {
  return atomic_load_explicit((_Atomic uint32_t *)v, memory_order_acquire);
}
static inline int execNbRowVerBusy(uint32_t snap) { return (snap & EXEC_NB_ROWVER_BUSY_MASK) != 0u; }

// Guest descriptor VA from a root user word (identical to the resolver's computation).
static inline uint64_t execNbDescVa(uint64_t view_heap, uint64_t sampler_heap, uint32_t user_val, uint32_t first_byte) {
  uint32_t hi0 = (uint32_t)(view_heap >> 32);
  uint32_t hi1 = (uint32_t)(sampler_heap >> 32);
  uint32_t pad1 = (uint32_t)(sampler_heap & 0xffffffffu);
  uint32_t lo = (user_val + first_byte) & ~3u;
  int is_samp_hi = (hi1 != 0u) && (pad1 != 0u) && (lo >= pad1) && ((lo - pad1) < 0x10000u);
  uint32_t hi = is_samp_hi ? hi1 : hi0;
  return (uint64_t)lo | ((lo >= 0x1000u) ? ((uint64_t)hi << 32) : 0ull);
}

// exported range hazard test (wraps the resolver's dirtyOverlaps): 1 iff [va, va+bytes) may
// overlap a GPU write that has not retired by `ended_ticket` (or the tracker overflowed past it).
int execNbRangeDirty(const ExecNbDirtyTracker *dt, uint64_t ended_ticket, uint64_t va, uint64_t bytes);

extern uint32_t (*g_xn_hunt_cpu_page)(Mem *, uint64_t va);   // [HUNT] t2c: memPagePeek in the game, NULL in the tests

// the one BIND_OP_CB V# decode (the resolver's CB slots, msc_bind_stage's heap-direct CB entries, the bind
// memo's CB re-resolve and execNbReadGuestCb all call these: bit-exact with each other by construction).
// Canonical guest VA: the V#'s 48-bit base (dword aligned), low 40 bits, with the heap high word (the sampler heap's
// when the low word falls in its 64 KiB window) for a VA >= 0x1000 in the first 4 GiB.
static inline uint64_t execNbCbGuestVa(const uint32_t w[4], uint64_t view_heap, uint64_t sampler_heap) {
  const uint64_t va = ((uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32)) & ~3ull;
  const uint32_t hi0 = (uint32_t)(view_heap >> 32), hi1 = (uint32_t)(sampler_heap >> 32);
  const uint32_t pad1 = (uint32_t)(sampler_heap & 0xffffffffu);
  uint64_t t = va & 0xffffffffffull;
  const uint32_t tlo = (uint32_t)t;
  const int tis_samp = (hi1 != 0u) && (pad1 != 0u) && (tlo >= pad1) && ((tlo - pad1) < 0x10000u);
  if (((uint32_t)(t >> 30) < 4u) && (t >= 0x1000ull)) t |= ((uint64_t)(tis_samp ? hi1 : hi0) << 32);
  return t;
}
// The V#'s byte size: stride * num_records, or num_records bytes when the stride is 0.
static inline uint64_t execNbCbBytes(const uint32_t w[4]) {
  const uint32_t stride = (w[1] >> 16) & 0x3fffu;
  return stride ? ((uint64_t)w[2] * (uint64_t)stride) : (uint64_t)w[2];
}
// Host GPU address (through the mem window table) and the dword limit (clamped to 0x40000004).
static inline void execNbCbDecode(const uint32_t w[4], uint64_t view_heap, uint64_t sampler_heap, const uint64_t *win,
                                  uint64_t *host, uint32_t *lim_dw) {
  const uint64_t sz = execNbCbBytes(w);
  *lim_dw = (uint32_t)((sz >> 2) < 0x40000004ull ? (sz >> 2) : 0x40000004ull);
  const uint64_t t = execNbCbGuestVa(w, view_heap, sampler_heap);
  *host = (t + win[(uint32_t)(t >> 30)]) & ~3ull;
}

// A slot that ends up empty although the game wrote something there. Words that are all zero are the game's own empty slot
// and are not reported; nor is our row 0, which is the empty view it asked for, unless marked as failed. NULL: nobody listens. pipe: the pipeline's handle, or 0 when the caller has none.
enum { EXEC_NB_EMPTY_FOREIGN = 1, EXEC_NB_EMPTY_STALE, EXEC_NB_EMPTY_ROW, EXEC_NB_EMPTY_CB, EXEC_NB_EMPTY_FAILED };
extern void (*g_execNbEmpty)(uint32_t pipe, uint32_t slot, int why, const uint32_t *w);
extern int (*g_execNbPlant)(void);   // NULL, or in a run with planted faults: 1 = this good view is to come out empty
static inline int execNbEmptyWhy(const uint32_t w[8], uint32_t view_rows) {   // for view words that did not resolve
  if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) return 0;
  const uint32_t row = w[4] & 0xffffffu;
  const int ours = ((w[0] ^ 0x54230001u) | (w[6] ^ ~w[4])) == 0u;
  if (ours && !w[4] && !w[5]) return w[7] == XN_DESC_IMAGE_W7_FAILED ? EXEC_NB_EMPTY_FAILED : 0;
  return !ours || !row || row >= view_rows ? EXEC_NB_EMPTY_FOREIGN : EXEC_NB_EMPTY_STALE;
}

// the tail of execNbReadGuestDesc for an already computed descriptor VA: fails (0) while the tracker overflowed
// past `ended`, on an unretired tracked GPU write overlapping [va, va + 4n), or on an unreadable VA; an unmapped page
// reads as zeros. n <= 8.
int execNbReadDescChecked(Mem *mem, const ExecNbDirtyTracker *dt, uint64_t ended, uint64_t va, uint32_t *out,
                          uint32_t n);
// n descriptors (nw[i] words at va[i]) with execNbReadDescChecked's checks; a run on one page is checked and pinned once.
int execNbReadDescsChecked(Mem *mem, const ExecNbDirtyTracker *dt, uint64_t ended, uint32_t n, const uint64_t *va,
                           const uint8_t *nw, uint32_t (*out)[8]);
// The resolver's decode of a BIND_OP_BUFFER slot.
void execNbBufDecode(const uint32_t w[4], const uint64_t *win, NativeSlot *out);

// Only the exec thread uses this descriptor cache for the current ticket.
// Caches what execNbResolveEx decodes from one guest descriptor: key (desc_va, opcode class, heap words, generation).
// The generation moves (O(1), execNbDcBegin) whenever the ticket, the GPU page table, the mem window table, the
// sampler epoch or the view / sampler row tables change. The resolver's per-slot dirty-range check stays BEFORE the
// lookup (a recorded GPU write over a cached descriptor still fails the bind). VIEW entries that read a view row also
// carry (row, rowVer sampled before the shadow read, never busy) and hit only while rowVer[row] is unchanged.
// Failures (pin failure, raw non-interned sampler, dirty range, bad class) are never cached.
enum { EXEC_NB_DC_SETS = 1024u, EXEC_NB_DC_WAYS = 2u };
enum {
  EXEC_NB_DC_FLUSH_TICKET = 0,
  EXEC_NB_DC_FLUSH_TBL,
  EXEC_NB_DC_FLUSH_WIN,
  EXEC_NB_DC_FLUSH_SAMP,
  EXEC_NB_DC_FLUSH_ROWS,
  EXEC_NB_DC_FLUSH_N
};
enum { EXEC_NB_DC_HIT_VIEW = 0, EXEC_NB_DC_HIT_CB, EXEC_NB_DC_HIT_BUF, EXEC_NB_DC_HIT_SAMP, EXEC_NB_DC_HIT_N };

// 64 bytes, so a 2-way set is exactly one 128-byte cache line (was 88 bytes: a set straddled up to three).
enum { EXEC_NB_DC_HEAPS = 16u };
typedef struct {
  uint64_t desc_va;
  uint32_t gen;                    // == cache gen (0: empty)
  uint16_t ch;                     // BIND_OP_* | heap id << 8 (ExecNbDescCache.heap: compared for every class)
  uint8_t dep, note;               // dep: (row, ver) valid; note: on_view_row(row) after the slot
  NativeSlot sl;
  union {
    uint32_t raw[4];               // CB / BUFFER: the raw V# (the only classes whose raw words a resolve reports)
    struct { uint32_t row, ver; }; // VIEW: row + rowVer sampled BEFORE the shadow read (never busy)
  };
} ExecNbDcEnt;
_Static_assert(sizeof(ExecNbDcEnt) == 64u, "a cache set is one 128-byte line");

// Single writer (the exec thread: relaxed load + store, no RMW); a reporting thread reads them race-free. A resolve
// counts in registers and adds its totals once, when it returns.
typedef struct {
  _Atomic uint64_t lookups, hit[EXEC_NB_DC_HIT_N], fills, nofill_busy, flush[EXEC_NB_DC_FLUSH_N];
} ExecNbDcStats;

typedef struct {
  _Alignas(128) ExecNbDcEnt ent[EXEC_NB_DC_SETS][EXEC_NB_DC_WAYS];
  uint8_t mru[EXEC_NB_DC_SETS];
  uint32_t gen;
  uint32_t nheap;                  // (view hi, sampler hi, sampler lo) tuples seen in this generation: heap[id]
  uint32_t heap[EXEC_NB_DC_HEAPS][3];
  uint64_t serial, win_gen, tbl_gen, samp_ep;
  uint32_t view_rows, sampler_rows;
  const void *view_shadow, *samplers, *row_ver;
  ExecNbDcStats *st;               // never NULL: &own unless the owner points it at a shared block
  ExecNbDcStats own;
} ExecNbDescCache;

static inline void execNbDcStat(_Atomic uint64_t *f, uint64_t n) {
  atomic_store_explicit(f, atomic_load_explicit(f, memory_order_relaxed) + n, memory_order_relaxed);
}
static inline uint64_t execNbDcStatGet(const _Atomic uint64_t *f) {
  return atomic_load_explicit((_Atomic uint64_t *)f, memory_order_relaxed);
}

static inline ExecNbDescCache *execNbDcNew(void) {
  void *p = NULL;
  if (posix_memalign(&p, _Alignof(ExecNbDescCache), sizeof(ExecNbDescCache)) != 0) return NULL;
  ExecNbDescCache *dc = (ExecNbDescCache *)p;
  memset(dc, 0, sizeof *dc);
  dc->gen = 1u;
  dc->st = &dc->own;
  return dc;
}
static inline void execNbDcFree(ExecNbDescCache *dc) { free(dc); }

// Empties the cache in O(1). On a wrap the table is cleared and gen restarts at 1, so no entry of an older generation
// can ever match again. Heap ids restart too (every entry naming one is dead).
static inline void execNbDcBump(ExecNbDescCache *dc) {
  dc->nheap = 0u;
  if (++dc->gen == 0u) {
    memset(dc->ent, 0, sizeof dc->ent);
    memset(dc->mru, 0, sizeof dc->mru);
    dc->gen = 1u;
  }
}

// Called before every resolve that may use the cache: O(1). Any changed input flushes everything (execNbDcBump).
static inline void execNbDcBegin(ExecNbDescCache *dc, uint64_t serial, uint64_t win_gen, uint64_t tbl_gen,
                                 uint64_t samp_ep, uint32_t view_rows, uint32_t sampler_rows, const void *view_shadow,
                                 const void *samplers, const void *row_ver) {
  int why = -1;
  if (serial != dc->serial) why = EXEC_NB_DC_FLUSH_TICKET;
  else if (tbl_gen != dc->tbl_gen) why = EXEC_NB_DC_FLUSH_TBL;
  else if (win_gen != dc->win_gen) why = EXEC_NB_DC_FLUSH_WIN;
  else if (samp_ep != dc->samp_ep) why = EXEC_NB_DC_FLUSH_SAMP;
  else if (view_rows != dc->view_rows || sampler_rows != dc->sampler_rows || view_shadow != dc->view_shadow ||
           samplers != dc->samplers || row_ver != dc->row_ver)
    why = EXEC_NB_DC_FLUSH_ROWS;
  if (why < 0) return;
  execNbDcStat(&dc->st->flush[why], 1u);
  dc->serial = serial;
  dc->win_gen = win_gen;
  dc->tbl_gen = tbl_gen;
  dc->samp_ep = samp_ep;
  dc->view_rows = view_rows;
  dc->sampler_rows = sampler_rows;
  dc->view_shadow = view_shadow;
  dc->samplers = samplers;
  dc->row_ver = row_ver;
  execNbDcBump(dc);
}

// The id of this resolve's heap words (one resolve has one tuple; a ticket has one or two). More than EXEC_NB_DC_HEAPS
// tuples in a generation: start a new one.
static inline uint32_t execNbDcHeapId(ExecNbDescCache *dc, uint32_t hi0, uint32_t hi1, uint32_t pad1) {
  for (uint32_t i = 0; i < dc->nheap; i++)
    if (dc->heap[i][0] == hi0 && dc->heap[i][1] == hi1 && dc->heap[i][2] == pad1) return i;
  if (dc->nheap == EXEC_NB_DC_HEAPS) execNbDcBump(dc);
  dc->heap[dc->nheap][0] = hi0;
  dc->heap[dc->nheap][1] = hi1;
  dc->heap[dc->nheap][2] = pad1;
  return dc->nheap++;
}

static inline uint32_t execNbDcSet(uint64_t desc_va) {
  return (uint32_t)((desc_va * 0x9e3779b97f4a7c15ull) >> 54) & (EXEC_NB_DC_SETS - 1u);
}

static inline int execNbDcKeyEq(const ExecNbDescCache *dc, const ExecNbDcEnt *e, uint64_t desc_va, uint32_t ch) {
  return ((e->desc_va ^ desc_va) | (uint64_t)((e->gen ^ dc->gen) | (e->ch ^ ch))) == 0u;
}

// A current entry for (desc_va, ch) in set s; a row-dependent entry also needs rowVer[row] == ver (rv: the table the
// entry was filled against; NULL never hits one). A hit becomes its set's MRU way.
static inline const ExecNbDcEnt *execNbDcFind(ExecNbDescCache *dc, uint32_t s, uint64_t desc_va, uint32_t ch,
                                              const _Atomic uint32_t *rv) {
  for (uint32_t w = 0; w < EXEC_NB_DC_WAYS; w++) {
    const ExecNbDcEnt *e = &dc->ent[s][w];
    if (!execNbDcKeyEq(dc, e, desc_va, ch)) continue;
    if (e->dep && (!rv || e->row >= dc->view_rows || execNbRowVerRead(&rv[e->row]) != e->ver)) continue;
    dc->mru[s] = (uint8_t)w;
    return e;
  }
  return NULL;
}

// The way a fill goes to: a current entry with the same key (a row-stale VIEW entry is replaced in place, never
// duplicated); else the set's MRU way while it is stale (empty / older generation); else the non-MRU way, so a stream
// of one-shot descriptors only churns one way of a set and a reused (hit = MRU) entry survives it.
static inline ExecNbDcEnt *execNbDcVictim(ExecNbDescCache *dc, uint32_t s, uint64_t desc_va, uint32_t ch) {
  for (uint32_t w = 0; w < EXEC_NB_DC_WAYS; w++)
    if (execNbDcKeyEq(dc, &dc->ent[s][w], desc_va, ch)) return &dc->ent[s][w];
  const uint32_t m = dc->mru[s] % EXEC_NB_DC_WAYS;
  if (dc->ent[s][m].gen != dc->gen) return &dc->ent[s][m];
  return &dc->ent[s][(m + 1u) % EXEC_NB_DC_WAYS];
}

// The resolver uses the cache only while it was begun for exactly this ctx's row tables (cheap pointer checks: a
// caller that forgot execNbDcBegin after switching tables gets an uncached resolve, never a stale hit).
static inline int execNbDcUsable(const ExecNbDescCache *dc, const void *view_shadow, uint32_t view_rows,
                                 const void *samplers, uint32_t sampler_rows, const void *row_ver) {
  return dc->view_shadow == view_shadow && dc->view_rows == view_rows && dc->samplers == samplers &&
         dc->sampler_rows == sampler_rows && dc->row_ver == row_ver;
}

// The one-line [DESC_CACHE] report (printed right after [BIND_MEMO]). hit% is of lookups.
static inline int execNbDcFormat(const ExecNbDcStats *s, int on, char *buf, size_t cap) {
  const uint64_t lk = execNbDcStatGet(&s->lookups);
  uint64_t h = 0u;
  for (int i = 0; i < EXEC_NB_DC_HIT_N; i++) h += execNbDcStatGet(&s->hit[i]);
#define G(f) (unsigned long long)execNbDcStatGet(&s->f)
  return snprintf(buf, cap,
      "[DESC_CACHE] on=%d verify=0 lookups=%llu hit=%.1f%%(view=%llu cb=%llu buf=%llu samp=%llu) fills=%llu "
      "nofill_busy=%llu flush(ticket=%llu tbl=%llu win=%llu samp=%llu rows=%llu) vcmp=0 vbad=not-measured vrace=not-measured",
      on, (unsigned long long)lk, lk ? 100.0 * (double)h / (double)lk : 0.0, G(hit[EXEC_NB_DC_HIT_VIEW]),
      G(hit[EXEC_NB_DC_HIT_CB]), G(hit[EXEC_NB_DC_HIT_BUF]), G(hit[EXEC_NB_DC_HIT_SAMP]), G(fills), G(nofill_busy),
      G(flush[EXEC_NB_DC_FLUSH_TICKET]), G(flush[EXEC_NB_DC_FLUSH_TBL]), G(flush[EXEC_NB_DC_FLUSH_WIN]),
      G(flush[EXEC_NB_DC_FLUSH_SAMP]), G(flush[EXEC_NB_DC_FLUSH_ROWS]));
#undef G
}

typedef struct {
  Mem                 *mem;
  const GpuViewRow    *view_shadow;
  const GpuViewRow    *views_live;
  uint32_t             view_rows;
  const GpuSamplerRow *samplers;
  uint32_t             sampler_rows;
  void                *(*alloc_upload)(void *ud, uint64_t bytes, uint64_t align, uint64_t *out_gpu);
  void                *alloc_ud;
  uint64_t             ended_ticket;
  const ExecNbDirtyTracker *dirty;
  uint32_t             pipe_handle;
  uint64_t             plan_hash;
  uint32_t             variant_id;
  uint64_t             epoch;
  void (*on_view_row)(void *ud, uint32_t row);
  // Optional caller-owned scratch populated by execNbResolveEx() with the
  // 4-dword V# of each resolved BIND_OP_CB / BIND_OP_BUFFER guest descriptor (slots 0..raw_v_cap-1),
  // eliminating duplicate execNbReadGuestDesc() / memPagePin() calls in msc_bind_stage() & bd_coll_nb().
  uint32_t           (*out_raw_v)[4];
  uint8_t             *out_raw_ok;
  uint32_t             raw_v_cap;
  // Optional caller-owned CPU slot table. When non-NULL and nslots <= slots_buf_cap the
  // NativeSlot[] is written here instead of the upload ring (no GPU root; *out_root_gpu = 0, BUFFER
  // slots carry write_or_compare_id = 0 since no raw tail exists). alloc_upload may then be NULL.
  NativeSlot          *slots_buf;
  uint32_t             slots_buf_cap;
  // optional per-slot view-row dependency capture for the bind memo. For each BIND_OP_VIEW
  // slot i < dep_cap carrying our row magic with 0 < row < view_rows, dep_row[i] = row and dep_ver[i]
  // = row_ver[row] acquire-loaded BEFORE the shadow read; every other slot gets dep_row[i] = UINT32_MAX.
  const _Atomic uint32_t *row_ver;
  uint32_t            *dep_row;
  uint32_t            *dep_ver;
  uint32_t             dep_cap;
  // optional descriptor decode cache (CPU slot mode only; never with facts or the shadow diagnostics).
  // The caller runs execNbDcBegin() for this ctx first. dc_row_ver is the rowVer table VIEW entries are validated
  // against (must equal row_ver when both are set; a mismatch disables the cache for the resolve).
  ExecNbDescCache     *dcache;
  const _Atomic uint32_t *dc_row_ver;
} ExecNbCtx;

static inline int execNbWriteWide(const ExecNbDirtyWrite *w) {
  return (UINT64_MAX - w->va < w->bytes ? UINT64_MAX : w->va + w->bytes) / MEM_PAGE - w->va / MEM_PAGE >= 128;
}
// Index the final range and ticket, including any older bytes promoted
// by coalescing. Bound the cost of recording large fills and copies.
static inline void execNbIndexWrite(ExecNbDirtyTracker *t, const ExecNbDirtyWrite *w) {
  uint64_t first = w->va / MEM_PAGE;
  uint64_t last = (UINT64_MAX - w->va < w->bytes ? UINT64_MAX : w->va + w->bytes) / MEM_PAGE;
  if (execNbWriteWide(w)) {
    if (w->ticket > t->wide_ticket) t->wide_ticket = w->ticket;
    return;
  }
  for (uint64_t page = first; page <= last; ++page) {
    uint64_t *high = &t->page_ticket[page % EXEC_NB_DIRTY_BUCKETS];
    if (*high < w->ticket) *high = w->ticket;
  }
}

static inline void execNbNoteWrite(ExecNbDirtyTracker *t, uint64_t va, uint64_t bytes,
                                   uint64_t ticket, uint64_t ended_ticket, uint32_t back) {
  if (!t || !bytes) return;
  t->gen++;
  uint64_t end = (UINT64_MAX - va < bytes) ? UINT64_MAX : (va + bytes);
  uint32_t reuse = UINT32_MAX;
  // Compact completed slots / coalesce overlapping or adjacent ranges in a single scan.
  for (uint32_t i = 0; i < t->count; i++) {
    ExecNbDirtyWrite *e = &t->ring[i];
    if (e->ticket <= ended_ticket) {
      if (reuse == UINT32_MAX) reuse = i;
      continue;
    }
    uint64_t ee = (UINT64_MAX - e->va < e->bytes) ? UINT64_MAX : (e->va + e->bytes);
    if (e->back == back && va <= ee && e->va <= end) {
      uint64_t nlo = va < e->va ? va : e->va;
      uint64_t nhi = end > ee ? end : ee;
      e->va = nlo;
      e->bytes = nhi - nlo;
      if (ticket > e->ticket) e->ticket = ticket;
      execNbIndexWrite(t, e);
      return;
    }
  }
  if (reuse != UINT32_MAX) {
    t->ring[reuse] = (ExecNbDirtyWrite){ va, bytes, ticket, back, 0u };
    execNbIndexWrite(t, &t->ring[reuse]);
    return;
  }
  if (t->count < EXEC_NB_DIRTY_RING) {
    t->ring[t->count++] = (ExecNbDirtyWrite){ va, bytes, ticket, back, 0u };
    execNbIndexWrite(t, &t->ring[t->count - 1]);
    return;
  }
  // All 4096 distinct in-flight ranges active: record overflow ticket (fail-closed until drained).
  if (ticket > t->overflow_ticket) t->overflow_ticket = ticket;
  t->overflow_back = back;
  uint32_t idx = t->head++ % EXEC_NB_DIRTY_RING;
  t->ring[idx] = (ExecNbDirtyWrite){ va, bytes, ticket, back, 0u };
  execNbIndexWrite(t, &t->ring[idx]);
}
static inline void execNbNoteGpuWrite(ExecNbDirtyTracker *t, uint64_t va, uint64_t bytes, uint64_t ticket, uint64_t ended_ticket) {
  execNbNoteWrite(t, va, bytes, ticket, ended_ticket, 0u);
}

// Conversions into guest memory are GPU writes too. Call it when they are encoded: a descriptor decoded earlier in this ticket (the cache
// below, the bind memo) must not be used over what they bring.
static inline void execNbNoteBacks(ExecNbDirtyTracker *t, const GpuConvertJob *j, uint32_t n, uint64_t ticket, uint64_t ended_ticket) {
  uint64_t lo = 0, hi = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!j[i].to_title || !j[i].bytes) continue;
    const uint64_t a = j[i].va, b = a + j[i].bytes;
    if (hi && a <= hi && b >= lo) { if (a < lo) lo = a; if (b > hi) hi = b; continue; }   // jobs come in the order of their addresses
    execNbNoteWrite(t, lo, hi - lo, ticket, ended_ticket, 1u);
    lo = a; hi = b;
  }
  execNbNoteWrite(t, lo, hi - lo, ticket, ended_ticket, 1u);
}


ExecBindResult execNbResolve(const ExecNbCtx *ctx,
                             const ExecBind *b,
                             const ExecStageData *sd,
                             const ExecStream *s,
                             const ExecBindSlot *slots,
                             uint32_t nslots,
                             uint64_t *out_root_gpu,
                             VariantProof *out_facts);

ExecBindResult execNbResolveEx(const ExecNbCtx *ctx,
                               const ExecBind *b,
                               const ExecStageData *sd,
                               const ExecStream *s,
                               const ExecBindSlot *slots,
                               uint32_t nslots,
                               uint64_t *out_root_gpu,
                               NativeSlot **out_slots_cpu,
                               VariantProof *out_facts);

// Read guest descriptor words at user[user_word] + first_byte with dirty-range hazard check (returns 1 if safe & read).
int execNbReadGuestDesc(const ExecNbCtx *ctx,
                        const ExecBind *b,
                        const ExecStageData *sd,
                        const ExecStream *s,
                        uint16_t user_word,
                        uint32_t first_byte,
                        uint32_t *out_words,
                        uint32_t nwords);

// Read the CBV descriptor at user[user_word] + first_byte
// (BIND_OP_CB), decode its guest VA / byte size exactly like execNbResolveEx's BIND_OP_CB case, then copy the first
// min(size, max_bytes) bytes of the constant buffer itself. Fails closed (returns 0, *out untouched past what was
// read) on an unreadable descriptor, a null / < 0x1000 / out-of-window VA, any unmapped page in the range, or an
// unretired GPU write (ExecNbDirtyTracker) overlapping the descriptor or the bytes. Returns the bytes copied.
uint32_t execNbReadGuestCb(const ExecNbCtx *ctx,
                           const ExecBind *b,
                           const ExecStageData *sd,
                           const ExecStream *s,
                           uint16_t user_word,
                           uint32_t first_byte,
                           void *out,
                           uint32_t max_bytes,
                           uint64_t *out_va,
                           uint64_t *out_size);

// Per-pipeline specialization proof pair: stage[0] = compute or geometry (VS/MS), stage[1] = pixel (PS).
typedef struct {
  VariantProof stage[2];
} ExecNbProofPair;

enum { EXEC_NB_SPEC_WARMUP = 16u };

// Heap-allocated live specialization & lazy fallback state attached to ExecObject.nb_state.
typedef struct {
  ExecNbProofPair   obs_proof;       // Running intersection across first EXEC_NB_SPEC_WARMUP draws/dispatches
  uint32_t          obs_count;
  uint8_t           spec_requested;  // 1 once async specialization has been queued
  uint8_t           spec_disabled;   // 1 if obs_proof has no specialization gain or specialized variant
  _Atomic uint32_t   spec_ready;      // 1 once spec_proof + spec_pipe are published (release/acquire)
  ExecNbProofPair    spec_proof;      // Proof required to dispatch spec_pipe (write-once before spec_ready=1)
  _Atomic ExecHandle spec_pipe;       // Fact-specialized bound pipeline handle (atomic for MSC async replace)
  _Atomic uint32_t  fallback_pipe;   // Cached on-demand legacy buffer(0) fallback handle
  // Our own Metal text made with facts (text_facts.tsv). text_req and text_asked belong to the encoding thread.
  const VariantProof *text_req[2];   // [0] geometry or compute, [1] pixel; NULL = no facts for this stage
  uint8_t            text_asked;
  XnClassTries       class_tries;    // exec_class_facts.h
  _Atomic ExecHandle text_pipe;      // drawn only while every bind of it satisfies text_req
  XnReadyPic         now;            // exec_ready_at_frame.h, encoding thread
} ExecNbPipeState;

// READY_AT_FRAME, encoding thread. pic is the picture's number, 0 while the switch is off: then every look counts, as it did before.
static inline void execNbLook(ExecNbPipeState *st, uint32_t pic) {
  if (pic && st->now.pic != pic)
    xnReadyLook(&st->now, pic, atomic_load_explicit(&st->spec_ready, memory_order_acquire) != 0u, atomic_load_explicit(&st->text_pipe, memory_order_acquire) != 0u, &st->class_tries);
}
static inline int execNbSpecInTime(ExecNbPipeState *st, uint32_t pic) { execNbLook(st, pic); return !pic || st->now.spec; }   // 0: it came during this picture, and is only there for what cannot be bound without it
static inline int execNbClassTry(ExecNbPipeState *st, uint32_t pic) { execNbLook(st, pic); return pic ? st->now.tries : xnClassTry(&st->class_tries); }
static inline ExecHandle execNbTextNow(ExecNbPipeState *st, uint32_t pic) {
  execNbLook(st, pic);
  return pic && !st->now.text ? 0u : atomic_load_explicit(&st->text_pipe, memory_order_acquire);
}

static inline int execNbProofSatisfies(const VariantProof *obs, const VariantProof *req) {
  for (int k = 0; k < 4; k++) {
    if ((req->null_mask[k]       & ~obs->null_mask[k])       != 0ull) return 0;
    if ((req->nonnull_mask[k]    & ~obs->nonnull_mask[k])    != 0ull) return 0;
    if ((req->float_view_mask[k] & ~obs->float_view_mask[k]) != 0ull) return 0;
    if ((req->uint_view_mask[k]  & ~obs->uint_view_mask[k])  != 0ull) return 0;
    if ((req->sint_view_mask[k]  & ~obs->sint_view_mask[k])  != 0ull) return 0;
    if ((req->linear_buf_mask[k] & ~obs->linear_buf_mask[k]) != 0ull) return 0;
    if ((req->unorm_view_mask[k] & ~obs->unorm_view_mask[k]) != 0ull) return 0;
    if ((req->snorm_view_mask[k] & ~obs->snorm_view_mask[k]) != 0ull) return 0;
  }
  uint32_t rn = req->n_min_bufs < VARIANT_MAX_MINBUF ? req->n_min_bufs : VARIANT_MAX_MINBUF;
  for (uint32_t i = 0; i < rn; i++) {
    const VariantMinBuf *m = &req->min_bufs[i];
    if (m->min_bytes > 0u && vproofLookupMinBuf(obs, m->bp_slot, m->user_word, m->first_byte) < m->min_bytes)
      return 0;
  }
  return 1;
}

static inline void execNbProofIntersect(VariantProof *dst, const VariantProof *src) {
  for (int k = 0; k < 4; k++) {
    dst->null_mask[k]       &= src->null_mask[k];
    dst->nonnull_mask[k]    &= src->nonnull_mask[k];
    dst->float_view_mask[k] &= src->float_view_mask[k];
    dst->uint_view_mask[k]  &= src->uint_view_mask[k];
    dst->sint_view_mask[k]  &= src->sint_view_mask[k];
    dst->linear_buf_mask[k] &= src->linear_buf_mask[k];
    dst->unorm_view_mask[k] &= src->unorm_view_mask[k];
    dst->snorm_view_mask[k] &= src->snorm_view_mask[k];
  }
  uint32_t sn = src->n_tb_specs < VARIANT_MAX_TB ? src->n_tb_specs : VARIANT_MAX_TB;
  for (uint32_t i = 0; i < sn; i++) {
    const VariantTbSpec *t = &src->tb_specs[i];
    vproofMergeTb(dst, t->bp_slot, t->user_word, t->first_byte, t->mode);
  }
  uint32_t dn = dst->n_min_bufs < VARIANT_MAX_MINBUF ? dst->n_min_bufs : VARIANT_MAX_MINBUF;
  for (uint32_t i = 0; i < dn; i++) {
    VariantMinBuf *dm = &dst->min_bufs[i];
    uint32_t sb = vproofLookupMinBuf(src, dm->bp_slot, dm->user_word, dm->first_byte);
    if (sb < dm->min_bytes) dm->min_bytes = sb;
  }
}

// Facts for our own Metal text: the line of text_facts.tsv for a plan, or NULL; whether this bind has them (adds what it reads to *seen); a log line when not.
const VariantProof *execNbTextFacts(uint64_t plan, uint32_t nslots);
int  execNbTextParse(const char *line, uint64_t *plan, uint32_t *nslots, VariantProof *p);
int  execNbTextHolds(const ExecNbCtx *ctx, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, const VariantProof *req, VariantProof *seen);
void execNbTextUses(uint64_t plan, uint64_t *held, uint64_t *asked);   // exec_metal.m: how often a line held, of how often it was asked
void execNbTextWhy(const ExecNbCtx *ctx, const ExecBind *b, const ExecStageData *sd, const ExecStream *s, const VariantProof *req, const VariantProof *seen);

void execNbFlushDiagnostics(void);
int  execNbDumpFactsEnabled(void);
// XNATIVE_LEARN_FACTS: gfx_pso.c turns it on with the file to keep (returns the lines in it), msc_bind_stage notes samples.
extern uint32_t g_xn_learn;
uint32_t execNbLearnInto(const char *path);
int  execNbLearnNote(uint64_t key, uint32_t nslots, const VariantProof *seen);
int  execNbLearnSave(void);
int  execNbFactParse(const char *line, uint64_t *key, uint32_t *nslots, uint64_t *seen, VariantProof *p);
void execNbRecordMscTbFacts(uint64_t plan_hash, uint32_t nslots, const VariantProof *vp);

#ifdef __cplusplus
}
#endif
#endif
