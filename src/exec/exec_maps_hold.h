// exec_maps_hold.h (XNATIVE_MAPS_EPOCH_HOLD): holds guest pure unmaps until the work before them is done.
// A guest pure unmap (XMemMapPhysicalPages(NULL) / a scatter of MEM_NONE entries) issued when execArrivals() was A may run narrowed
// (EXEC_MAPS_EPOCH: map_live_req, not every HW queue) once EpochMet(A): no exec item with arrival <= A is queued (fence-held ones
// included), running or in the open ticket (execMapsEpochReady, which freezes E = committed) and execEnded() >= E (execMapsEpochEnded).
// Every ticket that may hold work from before the guest's call has then ended on every HW queue; later work that reaches the VA is the
// guest using memory it unmapped, a GPU fault on the console too. The host keeps such a request here instead of queueing it on MAPS:
// - xnMapsHoldPump sends every item whose epoch is met, with the flag (proven); an item whose epoch is not met within
//   XN_MAPS_HOLD_PATIENCE presents, or when forced (exit) / exec is dead, goes without it (the all-HW drain).
// - Conflicts: any later map / decommit / release / title-queue map of a held VA (xnMapsHoldFlushVa) or a free of a held physical page
//   (xnMapsHoldFlushPages) first sends the overlapping held items, so that the later edit is behind the unmap on exec's queues. The
//   owner's pending record stays visible to its waits throughout.
// - xnMapsHoldFlushAll: the MAPS budget would block, or teardown.
// A conflict flush whose epoch is not met still knows A. It hands A to exec with the send (execMapsEpochBound), and the unmap then waits
// for every in-flight ticket that may hold an item with arrival <= A, plus map_live_req, instead of every ticket of every HW queue
// (exec.c, maps_fold_req). Patience / exit / full sends keep the all-HW drain.
// Sends happen under h->mu, in FIFO order, so two pumping threads never reorder them; the send callback must never take h->mu (it may
// complete the item inline: `it` is not touched after it returns). Lock order: h->mu -> owner's locks -> exec's e->lock. Exec's own
// threads must never block on h->mu.
// Header-only so the tests drive the same code xnative_run.m runs.
#ifndef XN_EXEC_MAPS_HOLD_H
#define XN_EXEC_MAPS_HOLD_H

#include "exec_dev.h"
#include "mem.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Defined in exec.c. The calling thread's next unproven execMapAsyncEpoch(e, maps, ...) is a conflict flush of a guest pure unmap issued
// at A = execArrivals(). maps NULL: cancel (the send did not consume it). Only xn_maps_hold_send_locked calls it.
void execMapsEpochBound(Exec *e, const ExecMap *maps, uint64_t A);
// XNATIVE_MEMGATE: what [MAPS_EARLY] knows of the calling thread's next send: `along` ranges the conflict did not hit; kind 1:
// some range was hit, 2: none was, 0: not counted.
void execMapsEpochEarly(uint32_t along, uint8_t kind);
// One request rule measured over MAPS live runs. hw0_tk: HW0 tickets in flight at those runs; hw0_skip: those the rule does not wait for;
// hw0_narrower: runs with at least one such ticket; hw0_free: runs whose rule waits for no in-flight HW0 ticket (mem.m skips its HW0
// drain); no_wait: ... for no in-flight ticket on any HW queue.
typedef struct { uint64_t runs, hw0_tk, hw0_skip, hw0_narrower, hw0_free, no_wait; } ExecMapsShadowRow;
// XN_SH_ALL_EXACT: map_live_req over every MAPS live run; XN_SH_BOUND_EXACT: the same over the conflict flushes only; XN_SH_BOUND:
// map_live_req + every ticket with tk_lo <= A over the same conflict flushes.
enum { XN_SH_ALL_EXACT = 0, XN_SH_BOUND_EXACT, XN_SH_BOUND, XN_SH_N };
enum { XN_MAPS_REQ_HIST = 6 };   // pages per request: 1, 2-4, 5-16, 17-64, 65-256, > 256
typedef struct {
  ExecMapsShadowRow shadow[XN_SH_N];
  // Applied: conflict unmaps that ran with the bounded wait; hw0_skipped: in-flight HW0 tickets they did not wait for; full_avoided:
  // applied runs for which mem.m queued no HW0 drain at all (the all-HW rule queues a full one); fallback: conflict unmaps with a bound
  // that kept the all-HW drain (mode gate, or a ticket not on a HW queue yet).
  uint64_t fold_applied, fold_hw0_skipped, fold_full_avoided, fold_fallback;
  // [MAPS_EARLY], by kind - 1: counted conflict unmaps run; those whose edit queued a wait for HW0 work; their ranges not hit.
  uint64_t early_runs[2], early_waited[2], early_along_waited[2];
  // Req_hist: execMapAsync map requests by page count; req_unmap: execMapAsync requests with an unmap; req_ex: status-bearing requests
  // (execMapAsyncEx / VaFree / Epoch). multi_*: groups with at least one multi-page request, and the requests / pages in them (tickets
  // saved = reqs - groups); single_*: the 1-page-only groups. overlap_split / cap_split: groups that ended at a request overlapping one
  // already in the group / at the page or run cap.
  uint64_t req_hist[XN_MAPS_REQ_HIST], req_unmap, req_ex;
  uint64_t multi_groups, multi_reqs, multi_pages, single_groups, single_reqs, overlap_split, cap_split;
} ExecMapsFoldStats;
void execMapsFoldStats(Exec *e, ExecMapsFoldStats *out);
// For unit tests (0 in every real run). NOBOUND drops the tk_lo <= A join; GROUP_OVERLAP groups overlapping requests; GROUP_LIVE groups
// requests that touch a mapped page.
enum { XN_NEG_FOLD_NOBOUND = 1u, XN_NEG_GROUP_OVERLAP = 2u, XN_NEG_GROUP_LIVE = 4u };
void execTestMapsFoldNeg(Exec *e, uint32_t mask);

enum { XN_MAPS_HOLD_MAX = 64, XN_MAPS_HOLD_PATIENCE = 3 };
// XN_NEG_HOLD_NOFLUSH (tests only): the conflict flushes do nothing (a remap of a held VA is not put behind the unmap).
enum { XN_NEG_HOLD_NOFLUSH = 1u };
// Why a request was not held at all (xnMapsHoldGate / the owner): toggle off, narrowing unavailable (P2 off, 1 HW queue, coherence mode),
// paused by a capture, not a pure unmap, a mixed scatter whose unmap and map VAs intersect.
enum { XN_HOLD_BYPASS_OFF = 0, XN_HOLD_BYPASS_NARROW, XN_HOLD_BYPASS_CAP, XN_HOLD_BYPASS_SHAPE, XN_HOLD_BYPASS_MIXED,
       XN_HOLD_BYPASS_N };

typedef struct XnMapsHoldItem {
  struct XnMapsHoldItem *next;
  ExecMap *maps;            // owned copy (xnMapsHoldItemInit; the owner calls xnMapsHoldItemFini once sent)
  uint32_t nmaps, npages;
  uint64_t va_min, va_max;  // hull of the runs (prefilter)
  uint32_t pg_min, pg_max;  // physical pages the GPU map showed at the call (has_pg: any)
  uint8_t has_pg, e_frozen;
  uint64_t A, E, hold_pres, t0_ns;
  uint32_t along; uint8_t early;   // [MAPS_EARLY], for execMapsEpochEarly
  _Atomic int held;         // 1 while on the hold list (the owner's waits flush instead of only waiting)
  void *ctx;                // the owner's record
} XnMapsHoldItem;

// Submit `it` to MAPS (execMapAsyncEpoch(proven)); on failure complete it inline. `it` may be freed before it returns.
typedef int (*XnMapsHoldSendFn)(void *host, XnMapsHoldItem *it, int proven);

// [MAPS_EARLY] (XNATIVE_MEMGATE): what a conflict flush sent unproven, by why it went: a range of it was wanted, a page it shows was
// freed, or the freed pages only lie between its lowest and highest one. Ranges not hit are followed until their epoch is met (kept: they
// could have stayed), a later edit wants them (later), or patience ends (old). saved: requests with no range hit then or later.
enum { XN_EARLY_VA = 0, XN_EARLY_PAGE, XN_EARLY_BETWEEN, XN_EARLY_N };
enum { XN_FATE_KEPT = 0, XN_FATE_LATER, XN_FATE_OLD, XN_FATE_N };
typedef struct { uint64_t reqs, hit, hit_pages, along, along_pages, fate[XN_FATE_N], saved, unfollowed; } XnMapsHoldEarly;

typedef struct {
  pthread_mutex_t mu;
  XnMapsHoldItem *head;
  uint32_t n;
  Exec *exec;
  XnMapsHoldSendFn send;
  void *host;
  _Atomic uint32_t neg;
  _Atomic uint64_t held_total, sent_proven, sent_unproven[EXEC_MEP_WHY_N], bypass[XN_HOLD_BYPASS_N];
  uint32_t (*page_at)(void *self, uint64_t va);   // [MAPS_EARLY]: the page the GPU map shows; NULL: nothing is counted
  void *page_self;
  XnMapsHoldEarly early[XN_EARLY_N];              // under mu, as rest
  XnMapsHoldItem *rest; _Atomic uint32_t nrest;   // copies: the ranges not hit (pages 0 once settled), npages of them left; ctx: their pages
} XnMapsHold;

static inline uint64_t xn_maps_hold_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static inline void xnMapsHoldInit(XnMapsHold *h, Exec *e, XnMapsHoldSendFn send, void *host) {
  memset(h, 0, sizeof *h);
  pthread_mutex_init(&h->mu, NULL);
  h->exec = e; h->send = send; h->host = host;
}
static inline void xn_maps_hold_rest_free(XnMapsHoldItem *c) { free(c->maps); free(c->ctx); free(c); }
static inline void xnMapsHoldDestroy(XnMapsHold *h) {
  for (XnMapsHoldItem *c; (c = h->rest);) { h->rest = c->next; xn_maps_hold_rest_free(c); }
  pthread_mutex_destroy(&h->mu);
}

// -1: the request may be held; else XN_HOLD_BYPASS_* (counted).
static inline int xnMapsHoldGate(XnMapsHold *h, int on, int cap_paused) {
  int why = -1;
  if (!on) why = XN_HOLD_BYPASS_OFF;
  else if (!execMapsLiveNarrowOn(h->exec)) why = XN_HOLD_BYPASS_NARROW;
  else if (cap_paused) why = XN_HOLD_BYPASS_CAP;
  if (why >= 0) atomic_fetch_add_explicit(&h->bypass[why], 1, memory_order_relaxed);
  return why;
}
static inline void xnMapsHoldBypass(XnMapsHold *h, int why) {
  if (why >= 0 && why < XN_HOLD_BYPASS_N) atomic_fetch_add_explicit(&h->bypass[why], 1, memory_order_relaxed);
}
static inline int xnMapsHoldPureUnmap(const uint32_t *pages, uint32_t npages) {
  if (!pages) return 1;
  for (uint32_t i = 0; i < npages; i++) if (pages[i] != MEM_NONE) return 0;
  return 1;
}

// Copies the runs; the VA hull and the physical-page range (pg_*: what the GPU map shows now) are the owner's to fill.
static inline int xnMapsHoldItemInit(XnMapsHoldItem *it, const ExecMap *maps, uint32_t nmaps, uint32_t npages, void *ctx) {
  memset(it, 0, sizeof *it);
  it->maps = malloc((size_t)nmaps * sizeof *maps);
  if (!it->maps) return 0;
  memcpy(it->maps, maps, (size_t)nmaps * sizeof *maps);
  it->nmaps = nmaps; it->npages = npages; it->ctx = ctx;
  it->va_min = UINT64_MAX;
  for (uint32_t i = 0; i < nmaps; i++) {
    const uint64_t lo = maps[i].va, hi = lo + (uint64_t)maps[i].pages * MEM_PAGE;
    if (lo < it->va_min) it->va_min = lo;
    if (hi > it->va_max) it->va_max = hi;
  }
  return 1;
}
static inline void xnMapsHoldItemFini(XnMapsHoldItem *it) { free(it->maps); it->maps = NULL; }

static inline void xnMapsHoldLock(XnMapsHold *h) { pthread_mutex_lock(&h->mu); }
static inline void xnMapsHoldUnlock(XnMapsHold *h) { pthread_mutex_unlock(&h->mu); }

// Under h->mu. 0: full (XN_MAPS_HOLD_MAX held; the owner sends it unproven, EXEC_MEP_WHY_FULL). A is taken here: every
// exec item that arrived before the guest's call (this one) has an arrival <= A.
static inline int xnMapsHoldAppendLocked(XnMapsHold *h, XnMapsHoldItem *it, uint64_t pres) {
  if (h->n >= XN_MAPS_HOLD_MAX) return 0;
  it->A = execArrivals(h->exec);
  it->hold_pres = pres;
  it->t0_ns = xn_maps_hold_now_ns();
  it->e_frozen = 0;
  it->next = NULL;
  atomic_store_explicit(&it->held, 1, memory_order_release);
  XnMapsHoldItem **pp = &h->head;
  while (*pp) pp = &(*pp)->next;
  *pp = it;
  h->n++;
  atomic_fetch_add_explicit(&h->held_total, 1, memory_order_relaxed);
  return 1;
}
// An unheld request (full): counted as an unproven send with hold time 0.
static inline void xnMapsHoldNoteFull(XnMapsHold *h) {
  execMapsEpochNote(h->exec, EXEC_MEP_WHY_FULL, 0);
  atomic_fetch_add_explicit(&h->sent_unproven[EXEC_MEP_WHY_FULL], 1, memory_order_relaxed);
}

// Under h->mu: EpochMet(A) (E frozen at the first execMapsEpochReady success).
static inline int xn_maps_hold_ready_locked(XnMapsHold *h, XnMapsHoldItem *it) {
  if (!it->e_frozen && execMapsEpochReady(h->exec, it->A, &it->E)) it->e_frozen = 1;
  return it->e_frozen && execMapsEpochEnded(h->exec, it->E);
}
// Under h->mu: `it` is already unlinked. why < 0: proven.
static inline void xn_maps_hold_send_locked(XnMapsHold *h, XnMapsHoldItem *it, int why) {
  const uint64_t dt = xn_maps_hold_now_ns() - it->t0_ns;
  execMapsEpochNote(h->exec, why, dt);
  if (why < 0) atomic_fetch_add_explicit(&h->sent_proven, 1, memory_order_relaxed);
  else atomic_fetch_add_explicit(&h->sent_unproven[why], 1, memory_order_relaxed);
  atomic_store_explicit(&it->held, 0, memory_order_release);
  // `it` is not touched after send (it may be gone), so A goes first; cleared after, whatever send did with it.
  const int bound = why == EXEC_MEP_WHY_CONFLICT;
  if (bound) { execMapsEpochBound(h->exec, it->maps, it->A); execMapsEpochEarly(it->along, it->early); }
  (void)h->send(h->host, it, why < 0);   // `it` may be gone
  if (bound) { execMapsEpochBound(h->exec, NULL, 0); execMapsEpochEarly(0, 0); }
}
// Under h->mu: classify every item with pick(it) -> -2 keep, -1 send proven, >= 0 send unproven (EXEC_MEP_WHY_*);
// unlink and send the chosen ones in FIFO order.
typedef int (*XnMapsHoldPick)(XnMapsHold *h, XnMapsHoldItem *it, void *arg);
static inline uint32_t xn_maps_hold_sweep_locked(XnMapsHold *h, XnMapsHoldPick pick, void *arg) {
  XnMapsHoldItem *out[XN_MAPS_HOLD_MAX];
  int why[XN_MAPS_HOLD_MAX];
  uint32_t n = 0;
  for (XnMapsHoldItem **pp = &h->head; *pp;) {
    XnMapsHoldItem *it = *pp;
    const int w = n < XN_MAPS_HOLD_MAX ? pick(h, it, arg) : -2;
    if (w == -2) { pp = &it->next; continue; }
    *pp = it->next;
    h->n--;
    out[n] = it; why[n] = w; n++;
  }
  for (uint32_t k = 0; k < n; k++) xn_maps_hold_send_locked(h, out[k], why[k]);
  return n;
}
typedef struct { const uint64_t *lo, *hi; uint32_t n; uint32_t pg_first, pg_last; int pages, all_why; } XnMapsHoldOv;
// Counting for [MAPS_EARLY]. Under h->mu.
static inline int xn_maps_hold_range_hit(const ExecMap *m, const uint32_t *pg, const XnMapsHoldOv *o) {   // pg: its pages
  if (o->pages) {
    for (uint32_t k = 0; k < m->pages; k++) if (pg[k] != MEM_NONE && pg[k] >= o->pg_first && pg[k] <= o->pg_last) return 1;
    return 0;
  }
  for (uint32_t r = 0; r < o->n; r++) if (o->lo[r] < m->va + (uint64_t)m->pages * MEM_PAGE && m->va < o->hi[r]) return 1;
  return 0;
}
static inline void xn_maps_hold_count_early(XnMapsHold *h, XnMapsHoldItem *it, const XnMapsHoldOv *o) {   // `it` goes unproven for o
  uint32_t np = 0, at = 0;
  for (uint32_t i = 0; i < it->nmaps; i++) np += it->maps[i].pages;
  uint32_t *pg = malloc((size_t)np * sizeof *pg);
  XnMapsHoldItem *c = malloc(sizeof *c);
  if (!pg || !c || !xnMapsHoldItemInit(c, it->maps, it->nmaps, 0, pg)) { free(pg); free(c); return; }
  XnMapsHoldEarly s = {.reqs = 1};
  for (uint32_t i = 0; i < c->nmaps; i++) {
    ExecMap *m = &c->maps[i];
    m->first_page = at;
    for (uint32_t k = 0; k < m->pages; k++) pg[at++] = h->page_at(h->page_self, m->va + (uint64_t)k * MEM_PAGE);
    if (xn_maps_hold_range_hit(m, pg + m->first_page, o)) { s.hit++; s.hit_pages += m->pages; m->pages = 0; }
    else { s.along++; s.along_pages += m->pages; }
  }
  c->A = it->A; c->hold_pres = it->hold_pres; c->npages = (uint32_t)s.along;
  c->early = o->pages ? s.hit ? XN_EARLY_PAGE : XN_EARLY_BETWEEN : XN_EARLY_VA;
  it->along = c->npages; it->early = s.hit ? 1u : 2u;
  XnMapsHoldEarly *t = &h->early[c->early];
  t->reqs++; t->hit += s.hit; t->hit_pages += s.hit_pages; t->along += s.along; t->along_pages += s.along_pages;
  if (s.along && h->nrest < XN_MAPS_HOLD_MAX) { c->next = h->rest; h->rest = c; h->nrest++; return; }
  t->unfollowed += s.along;
  xn_maps_hold_rest_free(c);
}
static inline void xn_maps_hold_rest_locked(XnMapsHold *h, const XnMapsHoldOv *o, uint64_t pres) {   // o NULL: a pump at present pres
  for (XnMapsHoldItem **pp = &h->rest, *c; (c = *pp);) {
    XnMapsHoldEarly *t = &h->early[c->early];
    const int met = xn_maps_hold_ready_locked(h, c), old = !o && pres - c->hold_pres >= XN_MAPS_HOLD_PATIENCE;
    for (uint32_t i = 0; i < c->nmaps; i++) {
      ExecMap *m = &c->maps[i];
      if (!m->pages || !(met || old || (o && xn_maps_hold_range_hit(m, (uint32_t *)c->ctx + m->first_page, o)))) continue;
      const int fate = met ? XN_FATE_KEPT : old ? XN_FATE_OLD : XN_FATE_LATER;
      t->fate[fate]++; m->pages = 0; c->npages--;
      if (fate != XN_FATE_KEPT) c->along = 1;   // one of them had to go early all the same
    }
    if (c->npages) { pp = &c->next; continue; }
    t->saved += c->early == XN_EARLY_BETWEEN && !c->along;
    *pp = c->next; h->nrest--;
    xn_maps_hold_rest_free(c);
  }
}
// The owner's waits, before they look for held items: an edit of [lo, hi), or with lo == hi a free of pages [first, first + n).
static inline void xnMapsHoldSeen(XnMapsHold *h, uint64_t lo, uint64_t hi, uint32_t first, uint32_t n) {
  if (!atomic_load_explicit(&h->nrest, memory_order_relaxed)) return;
  const XnMapsHoldOv o = {&lo, &hi, 1, first, first + n - 1u, lo == hi, -1};
  pthread_mutex_lock(&h->mu);
  xn_maps_hold_rest_locked(h, &o, 0);
  pthread_mutex_unlock(&h->mu);
}
typedef struct { uint64_t pres; int force_why, dead; } XnMapsHoldPumpArg;
static inline int xn_maps_hold_pick_pump(XnMapsHold *h, XnMapsHoldItem *it, void *arg) {
  const XnMapsHoldPumpArg *a = (const XnMapsHoldPumpArg *)arg;
  if (xn_maps_hold_ready_locked(h, it)) return -1;
  if (a->force_why >= 0) return a->force_why;
  if (a->dead) return EXEC_MEP_WHY_EXIT;
  if (a->pres - it->hold_pres >= XN_MAPS_HOLD_PATIENCE) return EXEC_MEP_WHY_PATIENCE;
  return -2;
}
// Send what is met; force_why >= 0 (EXEC_MEP_WHY_EXIT: exit drain / stopping) sends the rest unproven. pres: the
// owner's present count. Returns the number sent.
static inline uint32_t xnMapsHoldPumpLocked(XnMapsHold *h, uint64_t pres, int force_why) {
  if (h->nrest) xn_maps_hold_rest_locked(h, NULL, pres);
  if (!h->head) return 0;
  XnMapsHoldPumpArg a = {pres, force_why, execIsDead(h->exec) ? 1 : 0};
  return xn_maps_hold_sweep_locked(h, xn_maps_hold_pick_pump, &a);
}
static inline uint32_t xnMapsHoldPump(XnMapsHold *h, uint64_t pres, int force_why) {
  pthread_mutex_lock(&h->mu);
  const uint32_t n = xnMapsHoldPumpLocked(h, pres, force_why);
  pthread_mutex_unlock(&h->mu);
  return n;
}

// Conflict flushes.
static inline int xn_maps_hold_item_overlaps(const XnMapsHoldItem *it, const XnMapsHoldOv *o) {
  if (o->all_why >= 0) return 1;
  if (o->pages) return it->has_pg && o->pg_first <= it->pg_max && it->pg_min <= o->pg_last;
  for (uint32_t r = 0; r < o->n; r++) {
    if (!(o->lo[r] < it->va_max && it->va_min < o->hi[r])) continue;
    for (uint32_t m = 0; m < it->nmaps; m++) {
      const uint64_t a = it->maps[m].va, b = a + (uint64_t)it->maps[m].pages * MEM_PAGE;
      if (o->lo[r] < b && a < o->hi[r]) return 1;
    }
  }
  return 0;
}
static inline int xn_maps_hold_pick_ov(XnMapsHold *h, XnMapsHoldItem *it, void *arg) {
  const XnMapsHoldOv *o = (const XnMapsHoldOv *)arg;
  if (!xn_maps_hold_item_overlaps(it, o)) return -2;
  if (xn_maps_hold_ready_locked(h, it)) return -1;
  if (o->all_why >= 0) return o->all_why;
  if (h->page_at) xn_maps_hold_count_early(h, it, o);
  return EXEC_MEP_WHY_CONFLICT;
}
// Send the held items overlapping any [lo[r], hi[r]) (proven if met, else EXEC_MEP_WHY_CONFLICT).
static inline uint32_t xnMapsHoldFlushVa(XnMapsHold *h, const uint64_t *lo, const uint64_t *hi, uint32_t n) {
  if (atomic_load_explicit(&h->neg, memory_order_relaxed) & XN_NEG_HOLD_NOFLUSH) return 0;   // negative control only
  pthread_mutex_lock(&h->mu);
  uint32_t sent = 0;
  if (h->head) { XnMapsHoldOv o = {lo, hi, n, 0, 0, 0, -1}; sent = xn_maps_hold_sweep_locked(h, xn_maps_hold_pick_ov, &o); }
  pthread_mutex_unlock(&h->mu);
  return sent;
}
// Send the held items whose pages (at the call) overlap [first, first + n).
static inline uint32_t xnMapsHoldFlushPages(XnMapsHold *h, uint32_t first, uint32_t n) {
  if (!n || (atomic_load_explicit(&h->neg, memory_order_relaxed) & XN_NEG_HOLD_NOFLUSH)) return 0;
  pthread_mutex_lock(&h->mu);
  uint32_t sent = 0;
  if (h->head) { XnMapsHoldOv o = {NULL, NULL, 0, first, first + n - 1u, 1, -1}; sent = xn_maps_hold_sweep_locked(h, xn_maps_hold_pick_ov, &o); }
  pthread_mutex_unlock(&h->mu);
  return sent;
}
// Send every held item (proven if met, else why: EXEC_MEP_WHY_FULL for the budget, EXEC_MEP_WHY_EXIT at teardown).
static inline uint32_t xnMapsHoldFlushAll(XnMapsHold *h, int why) {
  pthread_mutex_lock(&h->mu);
  uint32_t sent = 0;
  if (h->head) { XnMapsHoldOv o = {NULL, NULL, 0, 0, 0, 0, why}; sent = xn_maps_hold_sweep_locked(h, xn_maps_hold_pick_ov, &o); }
  pthread_mutex_unlock(&h->mu);
  return sent;
}
static inline uint32_t xnMapsHoldCount(XnMapsHold *h) {
  pthread_mutex_lock(&h->mu);
  const uint32_t n = h->n;
  pthread_mutex_unlock(&h->mu);
  return n;
}

#endif
