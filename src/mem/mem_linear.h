// Exact dense linear binding: the pure-C core of memAcquireLinearBinding /
// memValidateLinearBinding / memReleaseLinearBindingAfter (mem.h). mem.m gathers its tables under its lock and calls
// these; tests/unit/test_linear_binding.c drives the very same functions against mock tables (no Metal device).
//
// Two parts:
//  1. memLinClassify: is guest [va, va + length) one exact run of physical pages inside one extent, in guest order,
//     with the CPU alias reaching the same page as the GPU mapping and no mapping edit outstanding?
//  2. MemLinLeases: a per-physical-page pin count. A page that its owner frees (memFree / a commit page stripped)
//     while a live binding pins it is not dropped but parked as a zombie (still taken: never handed out again by the
//     allocator, never mappable again); the last lease to retire drops it. A lease retires only after its done edit
//     (a GPU ticket) is behind the contiguous completion frontier.
#ifndef XNATIVE_MEM_LINEAR_H
#define XNATIVE_MEM_LINEAR_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"

// One guest 64 KiB granule as mem's tables say. cpu / gpu: backing + 1 (0: nothing), as m->cpu / m->gpu.
// reserved: F_RES. pending: an edit is outstanding (F_BUSY / F_DEFER, or a queued memGpuMap edit covers it).
typedef struct { uint32_t cpu, gpu; uint8_t reserved, pending; } MemLinPage;

// Pages touched by [va, va + length): 0 for length 0 or a wrapping range.
static inline uint64_t memLinPageCount(uint64_t va, uint64_t length) {
  if (!length || va + length < va) return 0;
  return (va + length - 1) / MEM_PAGE - va / MEM_PAGE + 1;
}

// Classify the n = memLinPageCount(va, length) granules pg[0..n) (guest order) of [va, va + length).
// ext_pages: pages per extent (one dense MTLBuffer); phys_pages: physical page numbers below this are Metal-owned
// (mem's HOST; at or above: host-only memory, never GPU-visible through a dense buffer).
// Returns MEM_LIN_OK with out filled (buffer / lease / mapping_gen left 0: the caller's), else the first rejection
// in guest order: RANGE (also: more pages than one extent holds), then per page UNMAPPED / CPU_GPU_MISMATCH / PENDING_EDIT, then DISCONTIG, then CROSS_EXTENT.
// A run of consecutive physical numbers that crosses an extent line is CROSS_EXTENT (Metal needs one buffer object);
// any other break of first_page + i (scatter, permutation, a gap) is DISCONTIG.
static inline uint32_t memLinClassify(uint64_t va, uint64_t length, const MemLinPage *pg, uint32_t n,
                                      uint32_t ext_pages, uint32_t phys_pages, MemLinearBinding *out) {
  if (out) memset(out, 0, sizeof *out);
  const uint64_t want = memLinPageCount(va, length);
  if (!want || !pg || !ext_pages || want != n || want > ext_pages) return MEM_LIN_REJ_RANGE;   // > one extent: never one buffer
  for (uint32_t i = 0; i < n; i++) {
    if (!pg[i].reserved || !pg[i].gpu || pg[i].gpu - 1u >= phys_pages) return MEM_LIN_REJ_UNMAPPED;
    if (pg[i].cpu != pg[i].gpu) return MEM_LIN_REJ_CPU_GPU_MISMATCH;
    if (pg[i].pending) return MEM_LIN_REJ_PENDING_EDIT;
  }
  const uint32_t first = pg[0].gpu - 1u;
  for (uint32_t i = 1; i < n; i++)
    if (pg[i].gpu - 1u != first + i) return MEM_LIN_REJ_DISCONTIG;
  if ((uint64_t)first + n > phys_pages) return MEM_LIN_REJ_UNMAPPED;
  if (first / ext_pages != (first + n - 1u) / ext_pages) return MEM_LIN_REJ_CROSS_EXTENT;
  const uint64_t offset = (uint64_t)(first % ext_pages) * MEM_PAGE + va % MEM_PAGE;
  if (offset + length > (uint64_t)ext_pages * MEM_PAGE) return MEM_LIN_REJ_RANGE;   // implied by one extent
  if (out) {
    out->offset = offset;
    out->length = length;
    out->extent = first / ext_pages;
    out->first_page = first;
    out->page_count = n;
  }
  return MEM_LIN_OK;
}

// Revalidation: the same granules, still exactly first_page + i, with no edit stamped after the binding's
// generation (gen[i]: the mapping generation of granule i's last CPU / GPU map edit, queued or applied).
static inline int memLinStillBound(const MemLinPage *pg, const uint64_t *gen, uint32_t n, const MemLinearBinding *b) {
  if (!b || !b->lease || !pg || !gen || n != b->page_count) return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!pg[i].reserved || pg[i].pending || pg[i].gpu != b->first_page + i + 1u || pg[i].cpu != pg[i].gpu) return 0;
    if (gen[i] > b->mapping_gen) return 0;
  }
  return 1;
}

// leases
typedef struct { uint64_t done, lease; void *buffer; uint32_t first, n, extent, _pad; } MemLinRel;
typedef struct {
  uint32_t *pin;        // [phys_pages]: live leases covering the page (pinned, or released but not yet retired)
  uint8_t *zombie;      // [phys_pages]: freed by its owner while pinned; dropped when the last lease retires
  MemLinRel *rel;       // released leases waiting for their done edit
  uint32_t nrel, cap, phys_pages, _pad;
  uint64_t next_lease;
  uint64_t acquired, released, retired, deferred_drops, zombie_drops, live, rel_oom;
} MemLinLeases;
typedef void (*MemLinDropFn)(void *ctx, uint32_t page);              // drop a zombie page now (mem.m: drop())
typedef void (*MemLinRetireFn)(void *ctx, const MemLinRel *r);       // after a lease's pages are unpinned: extent unpin, buffer release

static inline uint64_t memLinPin(MemLinLeases *L, uint32_t first, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) __atomic_fetch_add(&L->pin[first + i], 1u, __ATOMIC_RELEASE);
  L->acquired++; L->live++;
  return ++L->next_lease;
}
// Lock-free SharedLinear pin check for memGpuRangeAliased() under copyEnter().
// Any physical page pinned by a live or unretired SharedLinear binding aliases m->ext[e].dense
// against m->window[slot] on the same MTLHeap, so Metal barriers MUST retain ResourceAlias visibility.
static inline int memLinPagePinned(const MemLinLeases *L, uint32_t p) {
  return L && L->pin && p < L->phys_pages && __atomic_load_n(&L->pin[p], __ATOMIC_ACQUIRE) != 0u;
}
// The owner frees physical page p: 1 = deferred (a lease pins it: it stays taken as a zombie), 0 = drop it now.
static inline int memLinFreeOrDefer(MemLinLeases *L, uint32_t p) {
  if (!L->pin || p >= L->phys_pages || !__atomic_load_n(&L->pin[p], __ATOMIC_ACQUIRE)) return 0;
  L->zombie[p] = 1; L->deferred_drops++;
  return 1;
}
static inline int memLinIsZombie(const MemLinLeases *L, uint32_t p) { return L->zombie && p < L->phys_pages && L->zombie[p]; }
static inline void memLinUnpin(MemLinLeases *L, const MemLinRel *r, MemLinDropFn drop, MemLinRetireFn retire, void *ctx) {
  for (uint32_t i = 0; i < r->n; i++) {
    const uint32_t p = r->first + i;
    uint32_t cur = __atomic_load_n(&L->pin[p], __ATOMIC_RELAXED);
    if (cur) cur = __atomic_sub_fetch(&L->pin[p], 1u, __ATOMIC_RELEASE);
    if (!cur && L->zombie[p]) { L->zombie[p] = 0; L->zombie_drops++; if (drop) drop(ctx, p); }
  }
  L->retired++; if (L->live) L->live--;
  if (retire) retire(ctx, r);
}
// Retire every released lease whose done edit is behind `frontier` (the contiguous completion frontier).
static inline void memLinRetire(MemLinLeases *L, uint64_t frontier, MemLinDropFn drop, MemLinRetireFn retire, void *ctx) {
  uint32_t k = 0;
  for (uint32_t i = 0; i < L->nrel; i++) {
    if (L->rel[i].done <= frontier) { const MemLinRel r = L->rel[i]; memLinUnpin(L, &r, drop, retire, ctx); }
    else L->rel[k++] = L->rel[i];
  }
  L->nrel = k;
}
// Release a lease: retired at once when done <= frontier, else queued until memLinRetire passes it. A queue that cannot
// grow keeps the pins for good (never unsafe: the pages and extent simply stay; counted in rel_oom). Returns 1 if
// retired now.
static inline int memLinRelease(MemLinLeases *L, const MemLinRel *r, uint64_t frontier, MemLinDropFn drop,
                                MemLinRetireFn retire, void *ctx) {
  L->released++;
  if (r->done <= frontier) { memLinUnpin(L, r, drop, retire, ctx); return 1; }
  if (L->nrel == L->cap) {
    const uint32_t cap = L->cap ? L->cap * 2u : 64u;
    MemLinRel *more = (MemLinRel *)realloc(L->rel, (size_t)cap * sizeof *more);
    if (!more) { L->rel_oom++; return 0; }
    L->rel = more; L->cap = cap;
  }
  L->rel[L->nrel++] = *r;
  return 0;
}

// Non-straddling physical page run search (used by mem.m numbers())
// Find the first `align`-aligned run of `n` consecutive free (taken[i] == 0) pages in [from, to).
// When `no_straddle` is non-zero and `n <= ext_pages`, Pass 1 searches strictly for a run that stays
// inside a single extent (i / ext_pages == (i + n - 1) / ext_pages) so <= 1-extent GPU allocations
// never straddle an extent boundary and hit MEM_LIN_REJ_CROSS_EXTENT. If no single extent has room
// (fragmented pool), Pass 2 falls back to the first contiguous aligned run in [from, to) so allocation
// never fails spuriously. Returns the first page index, or MEM_NONE if no run fits.
static inline uint32_t memLinFindRun(const uint8_t *taken, uint32_t from, uint32_t to,
                                     uint32_t n, uint32_t align, uint32_t ext_pages, int no_straddle) {
  if (!taken || !n || !align || from > to || (uint64_t)n > (uint64_t)(to - from)) return MEM_NONE;
  const uint64_t a = align;
  const uint64_t start = ((uint64_t)from + a - 1u) / a * a;
  if (no_straddle && ext_pages && n <= ext_pages) {
    for (uint64_t i = start; i + n <= to;) {
      const uint64_t ext_end = (i / ext_pages + 1u) * ext_pages;
      if (i + n > ext_end) { i = (ext_end + a - 1u) / a * a; continue; }
      uint32_t k = 0;
      while (k < n && !taken[i + k]) k++;
      if (k == n) return (uint32_t)i;
      i = (i + k + a) / a * a;
    }
  }
  for (uint64_t i = start; i + n <= to;) {
    uint32_t k = 0;
    while (k < n && !taken[i + k]) k++;
    if (k == n) return (uint32_t)i;
    i = (i + k + a) / a * a;
  }
  return MEM_NONE;
}
#endif
