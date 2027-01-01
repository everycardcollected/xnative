// Thin C I/O shim over the Rust coherence engine inside `XnRa`.
// All coherence state (`Stor`, `CohTexAll`, `Slot`, `by_va`, `by_page`, `todo`, `snap`/`merge`,
// `handed`, `wb_list`, `dead`) and `emit_jobs` live in Rust (`src/core_rs/coherence.rs`).
// Strict lock order: `window` -> `big` -> `gone_mu` -> `ra->coh` (leaf; Rust NEVER calls back into C),
// with leaf `emit_mu` / `cb_mu` never acquiring any other Tex lock.
// Release the resource lock before calling any callback.
#include "tex_internal.h"
#include "tex_raw_note.h"
#include "mem.h"
#include "xn_ra.h"
#include "xn_prof.h"
#include "xn_hunt.h"
#include "xn_tm_cost.h"
#include "xn_waketrace.h"
#include "xn_audit.h"
#include "xn_mc2rec.h"
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  PART                 = 16384,
  HIST_SLOT_EMPTY      = 0u,
  HIST_SLOT_OCCUPIED   = 1u,
  HIST_SLOT_TOMBSTONE  = 2u,
};

typedef struct {
  uint32_t handle;
  uint32_t tid;
  uint16_t seen_mask;
  uint8_t  state;
  uint8_t  ever_uploaded;
  uint8_t  was_readd_evict;
  uint8_t  _pad[3];
} TexHistEntry;

_Static_assert(sizeof(TexLevel) == sizeof(XnCohTexLevel), "TexLevel/XnCohTexLevel ABI mismatch");
_Static_assert(sizeof(TexPlane) == sizeof(XnCohTexPlane), "TexPlane/XnCohTexPlane ABI mismatch");
_Static_assert(sizeof(TexAll) == sizeof(XnCohTexAll), "TexAll/XnCohTexAll ABI mismatch");
_Static_assert(offsetof(TexAll, planes) == offsetof(XnCohTexAll, planes), "TexAll.planes offset mismatch");
_Static_assert(offsetof(TexAll, bytes) == offsetof(XnCohTexAll, bytes), "TexAll.bytes offset mismatch");
_Static_assert(sizeof(GpuConvertJob) == sizeof(XnCohConvertJob), "GpuConvertJob/XnCohConvertJob ABI mismatch");
_Static_assert(sizeof(TexMapRange) == sizeof(XnCohMapRange) &&
               offsetof(TexMapRange, va) == offsetof(XnCohMapRange, va) &&
               offsetof(TexMapRange, pages) == offsetof(XnCohMapRange, pages),
               "TexMapRange/XnCohMapRange ABI mismatch");
_Static_assert(offsetof(GpuConvertJob, param) == offsetof(XnCohConvertJob, param), "GpuConvertJob.param offset mismatch");
_Static_assert(offsetof(GpuConvertJob, to_title) == offsetof(XnCohConvertJob, to_title) && offsetof(GpuConvertJob, to_title) == 12 &&
               offsetof(GpuConvertJob, src_kind) == offsetof(XnCohConvertJob, src_kind) && offsetof(GpuConvertJob, src_kind) == 14,
               "GpuConvertJob.to_title/src_kind");

typedef struct { TexJob *at; uint32_t head, n, cap; uint8_t on_stack; } Jobs;

typedef struct {
  XnCohChange *at;
  uint32_t n, cap;
} Changes;

typedef struct { uint64_t va; uint32_t n; int bare; } TexRunEdit;   // bare: no texture lies there
struct Tex {
  Mem *mem;
  XnRa *ra;
  TexRun run; void *run_ctx;
  TexRunScoped run_scoped; void *run_scoped_ctx;   // under cb_mu
  int (*outside)(void *, uint32_t, uint32_t); void *outside_ctx;   // texSetOutside, under cb_mu
  _Atomic(TexEpochFn) executed_fn; void *_Atomic executed_ctx;   // set once before guest work
  pthread_mutex_t raw_mu; TexRawWrite *raw_held; uint32_t raw_cap; _Atomic uint32_t nraw_held;   // writes by address behind a wait
  _Atomic uint64_t raw_first;   // the lowest position among them
  _Atomic uint32_t raw_ranges;   // a claimed part has bytes that were written by address (xn_coh_raw_tidy)
  _Atomic(TexEpochFn) rb_epoch_fn; void *_Atomic rb_epoch_ctx; // set once before guest work
  void (*gone)(void *, uint32_t, uint32_t, uint64_t); void *gone_ctx;
  int (*demat)(void *, uint32_t, int); void *demat_ctx;
  void (*map_wake)(void *); void *map_wake_ctx;   // execPoke wake when map_fence_active != 0 (under cb_mu)
  pthread_mutex_t big, window, cb_mu;   // big: only through big_lock / big_unlock
  uint64_t big_t0; XnStallKind big_kind;  // XNATIVE_STALL_XRAY: this hold's start and holder, under big
  XnWtWaker big_wk, opened_wk; _Atomic uint32_t big_waiters;   // wake trace: under big and window
  pthread_cond_t opened;
  pthread_t owner;
  _Atomic int owned;
  int unhanded;
  _Atomic uint32_t turn;
  TexRunEdit *told; uint32_t run_n, run_at, run_cap;   // texMappedRun: the edits texMapped is still to be called for; its thread only
  Jobs out, mapped, premap;   // premap: texRemapExport's undelivered jobs
  Changes changes;
  // Handles given back to the executor (see gaveBack); gone_mu -> ra->coh, never acquires `big`.
  pthread_mutex_t gone_mu;
  uint32_t *gone_set, gone_cap, last_purged_gone_n;
  _Atomic uint32_t gone_n;
  // Keep the handles alive until the executor has received the upload jobs.
  pthread_mutex_t emit_mu;
  pthread_cond_t emit_cv;
  uint32_t emit_inflight;
  int sync_emit_active;
  pthread_t sync_emit_owner;
  // Track which upload batches were widened and why.
  _Atomic uint32_t widen_flags;
  _Atomic uint64_t conv_jobs[TEX_CONV_NSRC], conv_bytes[TEX_CONV_NSRC];
  _Atomic uint64_t revive_calls[TEX_REVIVE_NCAUSE], revive_jobs[TEX_REVIVE_NCAUSE], revive_bytes[TEX_REVIVE_NCAUSE];
  // Conversion-reason telemetry with collision-free exact-handle map
  // (leaf hist_mu; never acquires any other Tex lock) and Coherence-authoritative readd tracking.
  _Atomic uint64_t reason_jobs[TEX_CONV_REASON_N], reason_bytes[TEX_CONV_REASON_N];
  pthread_mutex_t hist_mu;
  TexHistEntry *hist_tab;
  uint32_t hist_cap, hist_used, hist_tombstones;
  uint32_t *tid_handle;      // under t->big: TexId -> exec_handle registered by tex_add_impl
  uint32_t tid_handle_cap;
  uint64_t last_coh_readd;   // under t->big: last observed Coherence conv_readd[0] count
  // SharedLinear (texSetSharedLinear; under cb_mu): the host's producer-frontier wait and private swap.
  TexSlWaitFn sl_wait; TexSlDetachFn sl_detach; void *sl_ctx;
  _Atomic uint64_t sl_n[TEX_SL_NSTATS];
};

// XNATIVE_STALL_XRAY: t->big with its wait and hold times, by holder.
static inline void big_lock(Tex *t, XnStallKind kind) {
  const uint64_t t0 = xnStallT0();
  if (!xnWtOn()) pthread_mutex_lock(&t->big);
  else if (pthread_mutex_trylock(&t->big)) {
    atomic_fetch_add_explicit(&t->big_waiters, 1, memory_order_relaxed);
    const uint64_t wt = xnWtBegin(XN_WT_TEX_STORE, 0);
    pthread_mutex_lock(&t->big);
    xnWtEnd(wt, XN_WT_TEX_STORE, 0, &t->big_wk, false);
    atomic_fetch_sub_explicit(&t->big_waiters, 1, memory_order_relaxed);
  }
  t->big_t0 = 0ull;
  if (__builtin_expect(t0 != 0ull, 0)) {
    const uint64_t now = xnProfNowNs();
    xnStallAdd(XN_ST_BIG_WAIT, now - t0);
    t->big_t0 = now;
    t->big_kind = kind;
  }
}
static inline void big_unlock(Tex *t) {
  const uint64_t t0 = t->big_t0;
  const XnStallKind kind = t->big_kind;
  if (xnWtOn() && atomic_load_explicit(&t->big_waiters, memory_order_relaxed)) xnWtSignal(XN_WT_TEX_STORE, 0, &t->big_wk);
  pthread_mutex_unlock(&t->big);
  xnStallEnd(kind, t0);
}

static _Noreturn void die(const char *name) { fprintf(stderr, "tex: abort %s\n", name); abort(); }

// Collision-free open-addressed per-handle conversion history & live TexId map.
// Protected by leaf `t->hist_mu` (never acquires any other Tex lock).
static inline uint32_t hist_hash(uint32_t h) {
  h ^= h >> 16;
  h *= 0x7feb352du;
  h ^= h >> 15;
  h *= 0x846ca68bu;
  h ^= h >> 16;
  return h;
}

static void hist_rehash_locked(Tex *t, uint32_t new_cap) {
  if (new_cap < 1024u) new_cap = 1024u;
  TexHistEntry *nt = calloc(new_cap, sizeof *nt);
  if (!nt) die("memory");
  const uint32_t mask = new_cap - 1u;
  for (uint32_t i = 0; i < t->hist_cap; i++) {
    if (t->hist_tab[i].state != HIST_SLOT_OCCUPIED) continue;
    uint32_t idx = hist_hash(t->hist_tab[i].handle) & mask;
    while (nt[idx].state == HIST_SLOT_OCCUPIED) idx = (idx + 1u) & mask;
    nt[idx] = t->hist_tab[i];
  }
  free(t->hist_tab);
  t->hist_tab = nt;
  t->hist_cap = new_cap;
  t->hist_tombstones = 0u;
}

static TexHistEntry *hist_find_locked(Tex *t, uint32_t handle) {
  if (!t->hist_tab || !t->hist_cap || !handle) return NULL;
  const uint32_t mask = t->hist_cap - 1u;
  uint32_t idx = hist_hash(handle) & mask;
  for (uint32_t step = 0; step < t->hist_cap; step++) {
    TexHistEntry *e = &t->hist_tab[idx];
    if (e->state == HIST_SLOT_EMPTY) return NULL;
    if (e->state == HIST_SLOT_OCCUPIED && e->handle == handle) return e;
    idx = (idx + 1u) & mask;
  }
  return NULL;
}

static TexHistEntry *hist_get_or_insert_locked(Tex *t, uint32_t handle) {
  if (!handle) return NULL;
  if (!t->hist_tab || (uint64_t)(t->hist_used + t->hist_tombstones + 1u) * 2ull >= (uint64_t)t->hist_cap) {
    uint32_t new_cap;
    if (t->hist_cap >= 1024u && (uint64_t)t->hist_used * 4ull < (uint64_t)t->hist_cap) {
      new_cap = t->hist_cap; // compact tombstones without growing
    } else {
      new_cap = t->hist_cap ? (t->hist_cap * 2u) : 1024u;
    }
    hist_rehash_locked(t, new_cap);
  }
  const uint32_t mask = t->hist_cap - 1u;
  uint32_t idx = hist_hash(handle) & mask;
  TexHistEntry *first_tomb = NULL;
  for (uint32_t step = 0; step < t->hist_cap; step++) {
    TexHistEntry *e = &t->hist_tab[idx];
    if (e->state == HIST_SLOT_EMPTY) {
      TexHistEntry *dst = first_tomb ? first_tomb : e;
      if (first_tomb) t->hist_tombstones--;
      memset(dst, 0, sizeof *dst);
      dst->handle = handle;
      dst->state = HIST_SLOT_OCCUPIED;
      t->hist_used++;
      return dst;
    }
    if (e->state == HIST_SLOT_OCCUPIED && e->handle == handle) return e;
    if (e->state == HIST_SLOT_TOMBSTONE && !first_tomb) first_tomb = e;
    idx = (idx + 1u) & mask;
  }
  if (first_tomb) {
    t->hist_tombstones--;
    memset(first_tomb, 0, sizeof *first_tomb);
    first_tomb->handle = handle;
    first_tomb->state = HIST_SLOT_OCCUPIED;
    t->hist_used++;
    return first_tomb;
  }
  return NULL;
}

static void hist_erase_locked(Tex *t, uint32_t handle) {
  TexHistEntry *e = hist_find_locked(t, handle);
  if (!e) return;
  e->state = HIST_SLOT_TOMBSTONE;
  e->handle = 0u;
  e->tid = 0u;
  e->seen_mask = 0u;
  e->ever_uploaded = 0u;
  e->was_readd_evict = 0u;
  t->hist_used--;
  t->hist_tombstones++;
}

static inline void conv_hist_mark_demat(Tex *t, uint32_t handle) {
  if (!t || !handle) return;
  pthread_mutex_lock(&t->hist_mu);
  TexHistEntry *e = hist_get_or_insert_locked(t, handle);
  if (e) {
    e->seen_mask = 0u;
    e->ever_uploaded = 0u;
    e->was_readd_evict = 1u;
  }
  pthread_mutex_unlock(&t->hist_mu);
}

static uint32_t bc_widen_flags(uint32_t widen_flags) {
  return widen_flags ? widen_flags | (uint32_t)XN_COH_WIDEN_BLOCK : widen_flags;
}

static void *grow(void *p, uint32_t *cap, uint32_t want, size_t size) {
  if (want <= *cap) return p;
  *cap = want * 2 + 64;
  if (!(p = realloc(p, *cap * size))) die("memory");
  return p;
}

static void wake_turn_only(Tex *t) {
  atomic_fetch_add(&t->turn, 1);
  os_sync_wake_by_address_all(&t->turn, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
static void next_turn(Tex *t) {
  wake_turn_only(t);
  // Immediately wake exec when a VA map-fence is armed (rare; called with zero Tex locks held).
  if (__builtin_expect(t->ra && xn_coh_map_fence_active(t->ra) != 0, 0)) {
    pthread_mutex_lock(&t->cb_mu);
    void (*wake)(void *) = t->map_wake;
    void *ctx = t->map_wake_ctx;
    pthread_mutex_unlock(&t->cb_mu);
    if (wake) wake(ctx);
  }
}
static void wait_turn(Tex *t, uint32_t seen) {
  XN_WT_SCOPE(XN_WT_TEX_CHANGE, 0, NULL);
  os_sync_wait_on_address(&t->turn, seen, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
}

static void append_jobs(Jobs *dst, const XnCohConvertJob *src, uint32_t n) {
  if (!n) return;
  if (dst->n == 0) dst->head = 0;
  if (dst->head + dst->n + n > dst->cap) {
    if (dst->head > 0 && dst->n + n <= dst->cap) {
      memmove(dst->at, dst->at + dst->head, dst->n * sizeof *dst->at);
      dst->head = 0;
    } else if (dst->on_stack) {
      uint32_t ncap = (dst->n + n) * 2u + 64u;
      TexJob *nb = malloc(ncap * sizeof *nb);
      if (!nb) die("memory");
      if (dst->n) memcpy(nb, dst->at + dst->head, dst->n * sizeof *nb);
      dst->at = nb;
      dst->head = 0;
      dst->cap = ncap;
      dst->on_stack = 0;
    } else {
      if (dst->head > 0) {
        memmove(dst->at, dst->at + dst->head, dst->n * sizeof *dst->at);
        dst->head = 0;
      }
      dst->at = grow(dst->at, &dst->cap, dst->n + n, sizeof *dst->at);
    }
  }
  memcpy(dst->at + dst->head + dst->n, src, n * sizeof *dst->at);
  dst->n += n;
}

static void fill_coh_layout(XnCohLayout *out, const TexDesc *d, const TexAll *a, uint64_t va, uint8_t family) {
  memset(out, 0, sizeof *out);
  out->va = va;
  out->bytes = a->bytes;
  out->plane_at[0] = a->plane[0].at;
  out->plane_at[1] = a->planes > 1 ? a->plane[1].at : 0;
  out->plane_bytes[0] = a->plane[0].bytes;
  out->plane_bytes[1] = a->planes > 1 ? a->plane[1].bytes : 0;
  out->meta_at[0] = a->meta_at[0];
  out->meta_at[1] = a->meta_at[1];
  out->meta_bytes[0] = a->meta_bytes[0];
  out->meta_bytes[1] = a->meta_bytes[1];
  out->mode = a->mode;
  out->dim = d->dimension;
  out->width = d->width;
  out->height = d->height;
  out->depth = d->depth;
  out->levels = d->levels;
  out->slices = d->slices;
  out->format = d->format;
  out->planes = (uint8_t)a->planes;
  out->nmeta = (uint8_t)a->nmeta;
  out->family = family;
  out->plane0_e = (uint8_t)a->plane[0].e;
  out->plane0_block = (uint8_t)a->plane[0].block;
}

static void apply_marks(Tex *t, const XnCohMark *mk, uint32_t n) {
  uint32_t page[256];
  const XnTmCost *c = xnTmCost();
  if (c) c->open(XN_COST_MARK);
  for (uint32_t i = 0; i < n;) {
    uint32_t cnt = 0, parts = 0, r = mk[i].right;
    while (i < n && cnt < 256) {
      uint32_t k = i, m = 0;
      for (; k < n && mk[k].page == mk[i].page && mk[k].right == r; k++) m |= 1u << mk[k].part;
      if (!m || (cnt && m != parts)) break;
      parts = m; page[cnt++] = mk[i].page; i = k;
    }
    if (c && !(r & MEM_W)) for (uint32_t k = 0; k < cnt; k++) c->armed(XN_COST_MARK, page[k], parts);
    const uint64_t mt0 = xnStallT0();
    if (memMark(t->mem, page, cnt, parts, r == (MEM_R | MEM_W) ? MEM_W : r) != MEM_OK) die("mark-refused");
    xnStallEnd(XN_ST_MARKS, mt0);
  }
  if (c) c->close();
}
// A SharedLinear storage flipped to PrivateTwin while direct reads were on: its Gpu parts (R, never W) lose R.
// Never waits (memMarkRevokeRead: only parts lacking W are touched; a reader that began before saw the shared bytes,
// still the GPU's copy until the exec swap that follows). Marks still granting R (a part that left Gpu meanwhile) skip.
static void sl_apply_revokes_locked(Tex *t) {
  XnCohMark mbuf[64];
  XnCohMarkList ml = {0};
  (void)xn_coh_sl_take_revokes(t->ra, mbuf, 64, &ml);
  uint32_t page[256];
  for (uint32_t i = 0; i < ml.count;) {
    uint32_t cnt = 0, parts = 0;
    while (i < ml.count && cnt < 256) {
      uint32_t k = i, m = 0;
      for (; k < ml.count && ml.items[k].page == ml.items[i].page; k++)
        if (!(ml.items[k].right & MEM_R)) m |= 1u << ml.items[k].part;
      if (!m) { i = k; continue; }
      if (cnt && m != parts) break;
      parts = m; page[cnt++] = ml.items[i].page; i = k;
    }
    if (cnt && memMarkRevokeRead(t->mem, page, cnt, parts) != MEM_OK) die("mark-refused");
  }
  xn_coh_marks_free(&ml);
}

static void flush_range_batch(Tex *t, const XnCohRange *batch, uint32_t n, int to_title, Jobs *to) {
  if (!n) return;
  XnCohConvertJob jbuf[64];
  XnCohJobList jlist = {0};
  const uint32_t wf = to_title ? 0u : atomic_load_explicit(&t->widen_flags, memory_order_relaxed);
  if (wf) xn_coh_emit_jobs_batch_widen(t->ra, batch, n, wf, jbuf, 64, &jlist);
  else xn_coh_emit_jobs_batch(t->ra, batch, n, (uint8_t)(to_title ? 1 : 0), jbuf, 64, &jlist);
  append_jobs(to, jlist.items, jlist.count);
  xn_coh_jobs_free(&jlist);
}

static void emit_merge_for_slot(Tex *t, uint32_t sid, uint32_t slot_idx, uint32_t page, uint8_t part, Jobs *to) {
  if (page == MEM_NONE) return;
  const uint8_t *base = (const uint8_t *)memPagePin(t->mem, page);
  if (!base) return;
  XnCohConvertJob jbuf[64];
  XnCohJobList jlist = {0};
  xn_coh_diff_merge_jobs(t->ra, sid, slot_idx, part, base + (size_t)part * PART, 0, jbuf, 64, &jlist);
  memPageUnpin(t->mem, page);
  append_jobs(to, jlist.items, jlist.count);
  xn_coh_jobs_free(&jlist);
}

static void append_changes(Changes *dst, const XnCohChange *src, uint32_t n) {
  if (!n) return;
  dst->at = grow(dst->at, &dst->cap, dst->n + n, sizeof *dst->at);
  memcpy(dst->at + dst->n, src, n * sizeof *src);
  dst->n += n;
}

static void marks_of_changes(Tex *t, Changes *ch, uint8_t when, uint32_t stamp, XnCohMarkList *init_mk) {
  if (init_mk && init_mk->count) apply_marks(t, init_mk->items, init_mk->count);
  uint32_t from = 0;
  while (from < ch->n) {
    uint32_t end = ch->n;
    int any_merge = 0;
    for (uint32_t i = from; i < end; i++) {
      if (ch->at[i].merges) { any_merge = 1; break; }
    }
    if (!any_merge) break;
    XnCohChange cbuf[32];
    XnCohChangeList clist = {0};
    XnCohMark mbuf[64];
    XnCohMarkList mlist = {0};
    xn_coh_confirm_marks(t->ra, ch->at, end, from, when, stamp,
                         cbuf, 32, &clist, mbuf, 64, &mlist);
    if (clist.count) append_changes(ch, clist.items, clist.count);
    if (mlist.count) apply_marks(t, mlist.items, mlist.count);
    xn_coh_changes_free(&clist);
    xn_coh_marks_free(&mlist);
    from = end;
  }
}

static int cmp_coh_range(const void *a, const void *b) {
  const XnCohRange *ra = (const XnCohRange *)a;
  const XnCohRange *rb = (const XnCohRange *)b;
  if (ra->stor_id != rb->stor_id) return ra->stor_id < rb->stor_id ? -1 : 1;
  if (ra->lo != rb->lo) return ra->lo < rb->lo ? -1 : 1;
  if (ra->hi != rb->hi) return ra->hi < rb->hi ? -1 : 1;
  return 0;
}

// cause: XN_CV_* (the streaming census).
static void jobs_of_changes(Tex *t, Changes *ch, Jobs *to, int cause) {
  XnCohRange rstack[128];
  XnCohRange *ranges = rstack;
  uint32_t nr = 0, rcap = 128;
  int sorted = 1;
  for (uint32_t i = 0; i < ch->n; i++) {
    const XnCohChange *c = &ch->at[i];
    if (c->merges) {
      for (uint8_t p = 0; p < 4; p++) {
        if ((c->merges >> p) & 1u) {
          emit_merge_for_slot(t, c->stor_id, c->slot_idx, c->page, p, to);
        }
      }
    }
    if (!c->parts) continue;
    for (uint8_t p = 0; p < 4; p++) {
      if (!((c->parts >> p) & 1u)) continue;
      if (__builtin_expect(g_xn_stall_on, 0)) xnConvPart(cause, c->page, p);
      const uint64_t l = c->span_lo[p], h = c->span_hi[p];
      if (l >= h) continue;
      if (nr && ranges[nr - 1].stor_id == c->stor_id && l == ranges[nr - 1].hi) {
        ranges[nr - 1].hi = h;
        continue;
      }
      if (nr) {
        const XnCohRange *prev = &ranges[nr - 1];
        if (c->stor_id < prev->stor_id || (c->stor_id == prev->stor_id && l < prev->lo)) {
          sorted = 0;
        }
      }
      if (nr == rcap) {
        uint32_t ncap = rcap * 2u;
        XnCohRange *nb = (ranges == rstack) ? malloc(ncap * sizeof *nb) : realloc(ranges, ncap * sizeof *nb);
        if (!nb) die("memory");
        if (ranges == rstack) memcpy(nb, rstack, nr * sizeof *nb);
        ranges = nb;
        rcap = ncap;
      }
      ranges[nr++] = (XnCohRange){ .stor_id = c->stor_id, .lo = l, .hi = h };
    }
  }
  if (nr > 1 && !sorted) {
    if (nr <= 32) {
      for (uint32_t i = 1; i < nr; i++) {
        XnCohRange key = ranges[i];
        uint32_t j = i;
        while (j > 0 && (ranges[j - 1].stor_id > key.stor_id ||
                         (ranges[j - 1].stor_id == key.stor_id && ranges[j - 1].lo > key.lo))) {
          ranges[j] = ranges[j - 1];
          j--;
        }
        ranges[j] = key;
      }
    } else {
      qsort(ranges, nr, sizeof *ranges, cmp_coh_range);
    }
  }
  if (nr > 1) {
    uint32_t w = 0;
    for (uint32_t i = 1; i < nr; i++) {
      if (ranges[i].stor_id == ranges[w].stor_id && ranges[i].lo <= ranges[w].hi) {
        if (ranges[i].hi > ranges[w].hi) ranges[w].hi = ranges[i].hi;
      } else {
        ranges[++w] = ranges[i];
      }
    }
    nr = w + 1;
  }
  // Widening sees every range of the batch at once (a 64-range chunk boundary would split a level's gaps).
  const uint32_t step = atomic_load_explicit(&t->widen_flags, memory_order_relaxed) ? (nr ? nr : 1u) : 64u;
  for (uint32_t off = 0; off < nr; off += step) {
    uint32_t chunk = nr - off;
    if (chunk > step) chunk = step;
    flush_range_batch(t, ranges + off, chunk, 0, to);
  }
  if (ranges != rstack) free(ranges);
  ch->n = 0;
}

// handles given back to the executor
// A job built before its texture was released can still be waiting in a queue (texMapped hands jobs out in batches and lets
// go of `big` between them) when the handle goes back to the executor; delivered after that, it names a texture that is about
// to die or is already dead, and an executor that faults on one refuses every submission after it. Handles are
// never reused, so a handle once given back stays in this set and its jobs are dropped at delivery. Its own mutex, not `big`:
// handles are given back from the page-touch path too, which does not hold `big`.
static void goneAddLocked(Tex *t, uint32_t h) { // open addressing, 0 = empty
  if (!h) return;
  if ((t->gone_n + 1) * 2 > t->gone_cap) {
    uint32_t nc = t->gone_cap ? t->gone_cap * 2 : 4096;
    uint32_t *ns = calloc(nc, sizeof *ns);
    if (!ns) die("memory");
    for (uint32_t j = 0; j < t->gone_cap; j++) {
      uint32_t v = t->gone_set[j];
      if (!v) continue;
      uint32_t i = (v * 2654435761u) & (nc - 1);
      while (ns[i]) i = (i + 1) & (nc - 1);
      ns[i] = v;
    }
    free(t->gone_set); t->gone_set = ns; t->gone_cap = nc;
  }
  uint32_t i = (h * 2654435761u) & (t->gone_cap - 1);
  while (t->gone_set[i]) { if (t->gone_set[i] == h) return; i = (i + 1) & (t->gone_cap - 1); }
  t->gone_set[i] = h;
  atomic_fetch_add_explicit(&t->gone_n, 1u, memory_order_release);
}
static int goneHasLocked(const Tex *t, uint32_t h) {
  if (!h || !t->gone_cap) return 0;
  for (uint32_t i = (h * 2654435761u) & (t->gone_cap - 1);; i = (i + 1) & (t->gone_cap - 1)) {
    if (!t->gone_set[i]) return 0;
    if (t->gone_set[i] == h) return 1;
  }
}
static void gaveBack(Tex *t, uint32_t handle, uint32_t stencil) {
  pthread_mutex_lock(&t->gone_mu);
  goneAddLocked(t, handle); goneAddLocked(t, stencil);
  pthread_mutex_unlock(&t->gone_mu);
}
static _Atomic uint64_t g_gone_dropped;

static void emit_pin(Tex *t) {
  pthread_mutex_lock(&t->emit_mu);
  t->emit_inflight++;
  pthread_mutex_unlock(&t->emit_mu);
}
static void emit_unpin(Tex *t) {
  pthread_mutex_lock(&t->emit_mu);
  if (t->emit_inflight > 0 && --t->emit_inflight <= 1u) pthread_cond_broadcast(&t->emit_cv);
  pthread_mutex_unlock(&t->emit_mu);
}
static void sync_emit_release_locked(Tex *t) {
  // Synchronize sync_emit_active strictly under leaf t->emit_mu (eliminates C data race with wait_emit_quiesce).
  pthread_mutex_lock(&t->emit_mu);
  if (t->sync_emit_active) {
    t->sync_emit_active = 0;
    if (t->emit_inflight > 0 && --t->emit_inflight <= 1u) pthread_cond_broadcast(&t->emit_cv);
  }
  pthread_mutex_unlock(&t->emit_mu);
}
static void wait_emit_quiesce(Tex *t) {
  // Called with ZERO Tex locks held (outside window/big/gone_mu/cb_mu).
  pthread_t self = pthread_self();
  pthread_mutex_lock(&t->emit_mu);
  for (;;) {
    uint32_t self_held = (t->sync_emit_active && pthread_equal(t->sync_emit_owner, self)) ? 1u : 0u;
    if (t->emit_inflight <= self_held) break;
    { XN_WT_SCOPE(XN_WT_TEX_CHANGE, 0, NULL); pthread_cond_wait(&t->emit_cv, &t->emit_mu); }
  }
  pthread_mutex_unlock(&t->emit_mu);
}

// Purge pending conversion jobs referencing released handle(s) while holding `t->big`
// so texRemove()/texRetire()/current() never leave dead-handle jobs in t->mapped or t->out.
static uint32_t purge_jobs_for_handles_locked(Jobs *q, uint32_t h1, uint32_t h2) {
  if (!q || !q->n || (!h1 && !h2)) return 0u;
  uint32_t k = 0u, dropped = 0u;
  for (uint32_t m = 0u; m < q->n; m++) {
    const TexJob *j = &q->at[q->head + m];
    if ((h1 && j->texture == h1) || (h2 && j->texture == h2)) { dropped++; continue; }
    if (k != m) q->at[q->head + k] = *j;
    k++;
  }
  if (dropped) {
    q->n = k;
    if (!k) q->head = 0u;
  }
  return dropped;
}

static void purge_jobs_against_gone_locked(Tex *t, Jobs *q) {
  if (!q || !q->n) return;
  uint32_t k = 0u, dropped = 0u;
  for (uint32_t m = 0u; m < q->n; m++) {
    const TexJob *j = &q->at[q->head + m];
    if (goneHasLocked(t, j->texture)) { dropped++; continue; }
    if (k != m) q->at[q->head + k] = *j;
    k++;
  }
  if (dropped) {
    q->n = k;
    if (!k) q->head = 0u;
  }
}

static void purge_pending_jobs_locked(Tex *t, uint32_t handle, uint32_t stencil) {
  if (!handle && !stencil) return;
  gaveBack(t, handle, stencil);
  (void)purge_jobs_for_handles_locked(&t->mapped, handle, stencil);
  (void)purge_jobs_for_handles_locked(&t->out, handle, stencil);
  (void)purge_jobs_for_handles_locked(&t->premap, handle, stencil);
}

// Atomically claim ready-gone entries from Rust AND publish their tombstones under t->gone_mu
// BEFORE releasing t->gone_mu, so deliver() (which also filters under t->gone_mu) can never hand
// out a job for a handle whose retirement has been claimed (even from touch() without t->big).
static void take_ready_gone_atomic(Tex *t, XnCohGone *gbuf, uint32_t gcap, XnCohGoneList *glist) {
  pthread_mutex_lock(&t->gone_mu);
  xn_coh_take_ready_gone(t->ra, gbuf, gcap, glist);
  for (uint32_t i = 0; i < glist->count; i++) {
    goneAddLocked(t, glist->items[i].handle);
    goneAddLocked(t, glist->items[i].stencil);
  }
  pthread_mutex_unlock(&t->gone_mu);
}

static void sweep_all_gone_locked(Tex *t) {
  // Called under t->big. Also purges tombstones published earlier by touch()/tell() without t->big.
  uint32_t gn = atomic_load_explicit(&t->gone_n, memory_order_acquire);
  if (gn == t->last_purged_gone_n) return;
  pthread_mutex_lock(&t->gone_mu);
  purge_jobs_against_gone_locked(t, &t->mapped);
  purge_jobs_against_gone_locked(t, &t->out);
  purge_jobs_against_gone_locked(t, &t->premap);
  t->last_purged_gone_n = atomic_load_explicit(&t->gone_n, memory_order_acquire);
  pthread_mutex_unlock(&t->gone_mu);
}

static void drain_ready_gone_locked(Tex *t, XnCohGone *gbuf, uint32_t gcap, XnCohGoneList *glist) {
  take_ready_gone_atomic(t, gbuf, gcap, glist);
  for (uint32_t i = 0; i < glist->count; i++) {
    (void)purge_jobs_for_handles_locked(&t->mapped, glist->items[i].handle, glist->items[i].stencil);
    (void)purge_jobs_for_handles_locked(&t->out, glist->items[i].handle, glist->items[i].stencil);
  }
  sweep_all_gone_locked(t);
}

static void dispatch_gone_list(Tex *t, const XnCohGoneList *glist) {
  if (!glist || !glist->count) return;
  wait_emit_quiesce(t);
  pthread_mutex_lock(&t->hist_mu);
  for (uint32_t i = 0; i < glist->count; i++) {
    if (glist->items[i].handle) hist_erase_locked(t, glist->items[i].handle);
    if (glist->items[i].stencil) hist_erase_locked(t, glist->items[i].stencil);
  }
  pthread_mutex_unlock(&t->hist_mu);
  pthread_mutex_lock(&t->cb_mu);
  void (*gone_fn)(void *, uint32_t, uint32_t, uint64_t) = t->gone;
  void *gone_ctx = t->gone_ctx;
  pthread_mutex_unlock(&t->cb_mu);
  for (uint32_t i = 0; xnrecOn() && i < glist->count; i++) {
    XnrecGone r = {glist->items[i].after_ticket, glist->items[i].handle, glist->items[i].stencil};
    xnrecEmit(XNREC_TWIN_GONE, &r, sizeof r);
  }
  if (gone_fn) {
    for (uint32_t i = 0; i < glist->count; i++) {
      gone_fn(gone_ctx, glist->items[i].handle, glist->items[i].stencil, glist->items[i].after_ticket);
    }
  }
}

static void tell(Tex *t) {
  XnCohGone gbuf[32];
  XnCohGoneList glist = {0};
  take_ready_gone_atomic(t, gbuf, 32, &glist);
  dispatch_gone_list(t, &glist);
  xn_coh_gone_free(&glist);
}

static void reap(Tex *t) {
  xn_coh_reap_dead(t->ra);
}

enum { DELIVER_PIN_NONE = 0, DELIVER_PIN_SYNC = 1, DELIVER_PIN_EMIT = 2 };

static uint32_t deliver(Tex *t, Jobs *q, TexJob *out, uint32_t max, int pin_mode) {
  if (q->n) {
    uint32_t k = 0, dropped = 0;
    pthread_mutex_lock(&t->gone_mu);
    if (t->gone_cap) {
      for (uint32_t m = 0; m < q->n; m++) {
        const TexJob *j = &q->at[q->head + m];
        if (goneHasLocked(t, j->texture)) { dropped++; continue; }
        if (k != m) q->at[q->head + k] = *j;
        k++;
      }
      if (dropped) {
        q->n = k;
        if (!k) q->head = 0;
      }
    }
    // Atomically acquire the emit pin BEFORE releasing t->gone_mu (lock DAG: window -> big -> gone_mu -> emit_mu leaf)
    // so a concurrent touch()/tell() claiming ready-gone after gone_mu unlocks MUST wait in wait_emit_quiesce()
    // until the caller finishes handing out this job batch to execConvert.
    if (q->n > 0 && pin_mode != DELIVER_PIN_NONE) {
      pthread_mutex_lock(&t->emit_mu);
      if (pin_mode == DELIVER_PIN_SYNC) {
        if (!t->sync_emit_active) {
          t->sync_emit_active = 1;
          t->sync_emit_owner = pthread_self();
          t->emit_inflight++;
        }
      } else if (pin_mode == DELIVER_PIN_EMIT) {
        t->emit_inflight++;
      }
      pthread_mutex_unlock(&t->emit_mu);
    }
    pthread_mutex_unlock(&t->gone_mu);
    if (dropped) {
      uint64_t all = atomic_fetch_add_explicit(&g_gone_dropped, dropped, memory_order_relaxed) + dropped;
      if (all - dropped < 16u) fprintf(stderr, "[xnative] tex: dropped %u queued job(s) for released texture(s) (%llu in all)\n", dropped, (unsigned long long)all);
    }
  }
  const uint32_t all = q->n, n = all < max ? all : max;
  if (n) {
    memcpy(out, q->at + q->head, n * sizeof *out);
    if (n == all) q->head = 0;
    else q->head += n;
  }
  q->n = all - n;
  return all;
}

// the window
static void enter(Tex *t) {
  pthread_mutex_lock(&t->window);
  while (atomic_load_explicit(&t->owned, memory_order_relaxed) && !pthread_equal(t->owner, pthread_self()))
    { XN_WT_SCOPE(XN_WT_TEX_CHANGE, 0, &t->opened_wk); pthread_cond_wait(&t->opened, &t->window); }
  t->owner = pthread_self();
  atomic_store_explicit(&t->owned, 1, memory_order_seq_cst);
  pthread_mutex_unlock(&t->window);
  big_lock(t, XN_ST_HOLD_SYNC);
}
static void open_window(Tex *t) {
  pthread_mutex_lock(&t->window);
  atomic_store_explicit(&t->owned, 0, memory_order_seq_cst);
  if (xnWtOn()) xnWtSignal(XN_WT_TEX_CHANGE, 0, &t->opened_wk);
  pthread_cond_signal(&t->opened);
  pthread_mutex_unlock(&t->window);
}
static int mine(Tex *t) {
  if (!atomic_load_explicit(&t->owned, memory_order_acquire)) return 0;
  pthread_mutex_lock(&t->window);
  const int yes = atomic_load_explicit(&t->owned, memory_order_relaxed) && pthread_equal(t->owner, pthread_self());
  pthread_mutex_unlock(&t->window);
  return yes;
}
static uint32_t leave(Tex *t, TexJob *out, uint32_t max) {
  const uint32_t n = deliver(t, &t->out, out, max, DELIVER_PIN_SYNC);
  t->unhanded |= n != 0;
  const int closed = t->unhanded;
  if (!closed) {
    t->unhanded = 0;
    sync_emit_release_locked(t);
    xn_coh_handed_done(t->ra);
  }
  big_unlock(t);
  if (!closed) open_window(t);
  return n;
}

static uint64_t rb_epoch_now(Tex *t);
static uint64_t executed_now(Tex *t) {
  TexEpochFn fn = atomic_load_explicit(&t->executed_fn, memory_order_acquire);
  return fn ? fn(atomic_load_explicit(&t->executed_ctx, memory_order_acquire)) : UINT64_MAX;
}
static void raw_span(Tex *t, uint64_t va, uint64_t bytes, uint64_t epoch, const TexRawWrite *w) {
  for (uint64_t at = va, end = va + bytes, n; at < end; at += n) {
    const uint64_t off = at & (MEM_PAGE - 1);
    n = MEM_PAGE - off < end - at ? MEM_PAGE - off : end - at;
    uint32_t pg = memGpuPageAt(t->mem, at - off);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, at - off);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg))
      xn_coh_raw_wrote_page(t->ra, pg, (uint32_t)off, (uint32_t)(off + n), epoch, w->at, w->later, w->nlater);
  }
}
typedef struct { Tex *t; const TexRawWrite *w; uint64_t epoch; } RawEnter;
static void raw_enter(void *ctx) {
  const RawEnter *e = ctx;
  const TexRawWrite *w = e->w;
  if (!w->pitch || w->width >= w->pitch) { raw_span(e->t, w->va, w->bytes, e->epoch, w); return; }
  for (uint64_t at = 0; at < w->bytes; at += w->pitch) raw_span(e->t, w->va + at, w->width < w->bytes - at ? w->width : w->bytes - at, e->epoch, w);
}
static void raw_wrote(Tex *t, const TexRawWrite *w) {
  texInvalidateRawRange(t, w->va, w->bytes);
  if (w->loose || !texSurfaceNewer(t, w->va, w->bytes)) return;
  texRawNoteEnter(&t->raw_ranges, raw_enter, &(RawEnter){t, w, rb_epoch_now(t)});
}
static uint32_t raw_tidy_now(void *ctx) {
  Tex *t = ctx;
  return xn_coh_raw_tidy(t->ra, rb_epoch_now(t), executed_now(t));
}
static void raw_tidy(Tex *t) { texRawNoteTidy(&t->raw_ranges, raw_tidy_now, t); }
// The held writes that have run since are told now, before anybody decides whose bytes are newer.
static void raw_held_ran(Tex *t) {
  raw_tidy(t);
  if (__builtin_expect(!atomic_load_explicit(&t->nraw_held, memory_order_acquire), 1)) return;
  const uint64_t passed = executed_now(t);
  if (passed < atomic_load_explicit(&t->raw_first, memory_order_acquire)) return;
  pthread_mutex_lock(&t->raw_mu);
  uint32_t k = 0;
  uint64_t first = UINT64_MAX;
  const uint32_t n = atomic_load_explicit(&t->nraw_held, memory_order_relaxed);
  for (uint32_t i = 0; i < n; i++) {
    const TexRawWrite w = t->raw_held[i];
    if (w.at > passed) { t->raw_held[k++] = w; if (w.at < first) first = w.at; continue; }
    raw_wrote(t, &w);
    free((void *)w.later);
  }
  atomic_store_explicit(&t->raw_first, first, memory_order_release);
  atomic_store_explicit(&t->nraw_held, k, memory_order_release);
  pthread_mutex_unlock(&t->raw_mu);
}
void texRawWrote(Tex *t, const TexRawWrite *w, int held) {
  if (!t || !w->va || !w->bytes || w->va + w->bytes < w->va) return;
  if (!held) { raw_wrote(t, w); return; }
  texInvalidateRawRange(t, w->va, w->bytes);
  int covered = 0;
  for (uint64_t at = w->va & ~(MEM_PAGE - 1ull); at < w->va + w->bytes && !covered; at += MEM_PAGE) {
    uint32_t pg = memGpuPageAt(t->mem, at);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, at);
    covered = pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg);
  }
  if (!covered) return;
  TexRawWrite h = *w;
  if (w->nlater) {
    XnCohWrote *all = malloc(w->nlater * sizeof *all);
    if (!all) die("memory");
    memcpy(all, w->later, w->nlater * sizeof *all);
    h.later = all;
  } else h.later = NULL;
  pthread_mutex_lock(&t->raw_mu);
  const uint32_t n = atomic_load_explicit(&t->nraw_held, memory_order_relaxed);
  t->raw_held = grow(t->raw_held, &t->raw_cap, n + 1, sizeof *t->raw_held);
  t->raw_held[n] = h;
  if (!n || h.at < atomic_load_explicit(&t->raw_first, memory_order_relaxed)) atomic_store_explicit(&t->raw_first, h.at, memory_order_release);
  atomic_store_explicit(&t->nraw_held, n + 1, memory_order_release);
  pthread_mutex_unlock(&t->raw_mu);
}

static void stale_store_tell(Tex *t);
uint32_t texSync(Tex *t, TexJob *out, uint32_t max) {
  raw_held_ran(t);
  // Lock-free empty fast-out: SeqCst total order with enter() (`owned=1` -> `sync_begin`
  // clears `sync_dirty`) and open_window() (`handed_done` -> `owned=0`) guarantees linearizability
  // without acquiring `t->window`, `t->big`, or `ra->coh` on no-op syncs.
  if (!xn_coh_has_sync_work(t->ra) && !atomic_load_explicit(&t->owned, memory_order_seq_cst)) {
    return 0;
  }
  uint64_t t0 = xnProfNowNs();
  const XnTmCost *cost = xnTmCost();
  if (cost) cost->open(XN_COST_MARK);
  enter(t);
  // Prior chunk has already been handed to execConvert; release emit pin BEFORE marks_of_changes (memMark).
  sync_emit_release_locked(t);
  XnCohChange cbuf[64];
  XnCohChangeList clist = {0};
  XnCohMark mbuf[128];
  XnCohMarkList mlist = {0};
  uint32_t stamp = xn_coh_sync_begin(t->ra, cbuf, 64, &clist, mbuf, 128, &mlist);
  if (clist.count) append_changes(&t->changes, clist.items, clist.count);
  xn_coh_changes_free(&clist);
  marks_of_changes(t, &t->changes, XN_COH_WHEN_SYNC, stamp, &mlist);
  xn_coh_marks_free(&mlist);
  jobs_of_changes(t, &t->changes, &t->out, XN_CV_SYNC);
  reap(t);
  uint32_t ret = leave(t, out, max);
  stale_store_tell(t);
  if (cost) cost->close();
  uint64_t dt = xnProfNowNs() - t0;
  if (ret || dt > 10000ull) xnProfAddTexConv(dt);   // the jobs are counted where the executor takes them
  return ret;
}

uint32_t texSyncOneMipsCause(Tex *t, TexId id, uint32_t mip_mask, TexReviveCause cause,
                             void (*emit)(void *ctx, const GpuConvertJob *jobs, uint32_t n), void *ctx) {
  if (!t || !id) return 0;
  const uint32_t c = ((unsigned)cause < TEX_REVIVE_NCAUSE) ? (uint32_t)cause : (uint32_t)TEX_REVIVE_OTHER;
  atomic_fetch_add_explicit(&t->revive_calls[c], 1u, memory_order_relaxed);
  TexJob jstack[32];
  Jobs one_jobs = {.at = jstack, .n = 0, .cap = 32, .on_stack = 1};
  big_lock(t, XN_ST_HOLD_REVIVE);
  XnCohChange cbuf[32];
  XnCohChangeList clist = {0};
  XnCohMark mbuf[64];
  XnCohMarkList mlist = {0};
  uint32_t stamp = xn_coh_sync_one_mips(t->ra, id, mip_mask, cbuf, 32, &clist, mbuf, 64, &mlist);
  if (clist.count) {
    int any_merge = 0;
    for (uint32_t i = 0; i < clist.count; i++) {
      if (clist.items[i].merges) { any_merge = 1; break; }
    }
    if (!any_merge) {
      if (mlist.count) apply_marks(t, mlist.items, mlist.count);
      Changes view = {.at = clist.items, .n = clist.count, .cap = clist.count};
      jobs_of_changes(t, &view, &one_jobs, XN_CV_REVIVE);
    } else {
      Changes one_ch = {0};
      append_changes(&one_ch, clist.items, clist.count);
      marks_of_changes(t, &one_ch, XN_COH_WHEN_SYNC, stamp, &mlist);
      jobs_of_changes(t, &one_ch, &one_jobs, XN_CV_REVIVE);
      free(one_ch.at);
    }
  } else if (mlist.count) {
    apply_marks(t, mlist.items, mlist.count);
  }
  xn_coh_changes_free(&clist);
  xn_coh_marks_free(&mlist);
  int pinned = 0;
  if (one_jobs.n) {
    pthread_mutex_lock(&t->gone_mu);
    purge_jobs_against_gone_locked(t, &one_jobs);
    if (one_jobs.n && emit) {
      emit_pin(t);
      pinned = 1;
    }
    pthread_mutex_unlock(&t->gone_mu);
  }
  big_unlock(t);
  uint32_t n = one_jobs.n;
  if (pinned) {
    texConvNote(t, TEX_CONV_REVIVE, one_jobs.at, n);
    uint64_t b = 0;
    for (uint32_t i = 0; i < n; i++) b += one_jobs.at[i].bytes;
    atomic_fetch_add_explicit(&t->revive_jobs[c], n, memory_order_relaxed);
    atomic_fetch_add_explicit(&t->revive_bytes[c], b, memory_order_relaxed);
  }
  if (pinned) {
    XNREC_REASON_BEGIN(XNREC_R_SYNC_ONE);
    emit(ctx, one_jobs.at, n);
    XNREC_REASON_END();
    emit_unpin(t);
  }
  if (!one_jobs.on_stack) free(one_jobs.at);
  return n;
}

void texHanded(Tex *t) {
  if (!mine(t)) return;
  big_lock(t, XN_ST_HOLD_OTHER);
  if (t->out.n) die("job-overflow");
  t->unhanded = 0;
  sync_emit_release_locked(t);
  xn_coh_handed_done(t->ra);
  raw_tidy(t);   // the executor has the uploads now: here is their position
  big_unlock(t);
  open_window(t);
}

uint32_t texEnded(Tex *t, uint64_t ticket, TexJob *out, uint32_t max) {
  (void)out; (void)max;
  if (xn_coh_ended_check(t->ra, ticket) < 0) die("ticket-order");
  return 0;
}

// write-backs (CPU page fault handler)
// SharedLinear faults: order only, never a job
#define SL_ADD(t, k, v) atomic_fetch_add_explicit(&(t)->sl_n[(k)], (uint64_t)(v), memory_order_relaxed)
// The distinct storages of items as wait targets: exec handle + the item's guest bytes. 0 targets: none named.
static uint32_t sl_targets(Tex *t, const XnCohTouchItem *it, uint32_t n, TexSlTarget *tg, uint32_t cap, int *over) {
  uint32_t nt = 0;
  for (uint32_t k = 0; k < n; k++) {
    const uint32_t h = xn_coh_stor_handle(t->ra, it[k].stor_id);
    if (!h) { *over = 1; continue; }
    const uint64_t va = it[k].stor_va + it[k].lo, bytes = it[k].hi > it[k].lo ? it[k].hi - it[k].lo : 0;
    uint32_t j = 0;
    while (j < nt && tg[j].handle != h) j++;
    if (j < nt) {   // widen the range
      const uint64_t lo = tg[j].va < va ? tg[j].va : va, hi0 = tg[j].va + tg[j].bytes, hi1 = va + bytes;
      tg[j].va = lo; tg[j].bytes = (hi0 > hi1 ? hi0 : hi1) - lo;
      continue;
    }
    if (nt == cap) { *over = 1; continue; }
    tg[nt++] = (TexSlTarget){.handle = h, .va = va, .bytes = bytes};
  }
  return nt;
}
// Wait a SharedWait's (or an alias activation's SharedLinear olds') producer frontier. Returns 1 ok, 0 a waited
// producer failed / was recovered (or the device died): the caller publishes with ok = 0 (counted, logged once).
static int sl_wait_items(Tex *t, const XnCohTouchItem *it, uint32_t n, int readers, int is_write, int count_kind, int force_all) {
  pthread_mutex_lock(&t->cb_mu);
  TexSlWaitFn sw = t->sl_wait; void *ctx = t->sl_ctx;
  pthread_mutex_unlock(&t->cb_mu);
  if (!sw || !n) return 1;   // no GPU behind this Tex (unit tests without a host): nothing can be in flight
  XnCohRbScope sc = {0};
  xn_coh_readback_scope(t->ra, it, n, &sc);
  TexSlTarget tg[64];
  int over = 0;
  const uint32_t nt = sl_targets(t, it, n, tg, 64, &over);
  uint32_t flags = sc.flags;
  if (over || force_all) flags |= TEX_SL_WAIT_ALL;
  if (flags & (XN_COH_RB_UNKNOWN | XN_COH_RB_ALIAS | TEX_SL_WAIT_ALL) || !sc.epoch) SL_ADD(t, TEX_SL_SCOPE_ALL, 1);
  TexSlWaitOut o = {0};
  const uint64_t t0 = xnProfNowNs();
  const int r = sw(ctx, tg, nt, sc.epoch, flags, readers ? TEX_SL_WAIT_READERS : 0u, &o);
  const uint64_t dt = xnProfNowNs() - t0;
  SL_ADD(t, TEX_SL_WAIT_TICKETS, o.ntickets);
  SL_ADD(t, TEX_SL_HELD_SKIP, o.held_skip);
  SL_ADD(t, TEX_SL_PRECOMMIT, o.precommit);
  SL_ADD(t, TEX_SL_WAIT_EPOCH, o.n_epoch);
  SL_ADD(t, TEX_SL_WAIT_UAV_EXTRA, o.n_uav_extra);
  if (count_kind) {
    const int waited = o.waited || o.precommit;
    if (is_write) { SL_ADD(t, waited ? TEX_SL_WRITES_WAIT : TEX_SL_WRITES_NOWAIT, 1); if (waited) SL_ADD(t, TEX_SL_WRITE_WAIT_NS, dt); }
    else { SL_ADD(t, waited ? TEX_SL_READS_WAIT : TEX_SL_READS_NOWAIT, 1); if (waited) SL_ADD(t, TEX_SL_READ_WAIT_NS, dt); }
  } else {
    SL_ADD(t, TEX_SL_OLDS_WAIT, 1);
  }
  if (r < 0) SL_ADD(t, TEX_SL_DEAD, 1);
  if (r == 0 || r < 0) {
    const uint64_t c = atomic_fetch_add_explicit(&t->sl_n[TEX_SL_FAILED], 1, memory_order_relaxed) + 1;
    if (c <= 8u)
      fprintf(stderr, "[SHARED_LIN] [RED] a producer of handle %u %s: its bytes are published as UNCERTAIN (#%llu)\n",
              nt ? tg[0].handle : 0u, r < 0 ? "is lost (device dead)" : "failed / was recovered", (unsigned long long)c);
  }
  return r > 0;
}
// Swap the exec textures of storages the coherence flipped to PrivateTwin (a remapped page): outside every Tex lock.
static void sl_process_detached(Tex *t) {
  pthread_mutex_lock(&t->cb_mu);
  TexSlDetachFn df = t->sl_detach; void *ctx = t->sl_ctx;
  pthread_mutex_unlock(&t->cb_mu);
  // Direct-read Gpu parts of the flipped storages lose MEM_R BEFORE their exec texture is swapped.
  big_lock(t, XN_ST_HOLD_OTHER);
  sl_apply_revokes_locked(t);
  big_unlock(t);
  for (;;) {
    uint32_t sids[32], hs[32];
    const uint32_t n = xn_coh_sl_take_detached(t->ra, sids, hs, 32);
    for (uint32_t k = 0; k < n; k++) {
      const int ok = df ? df(ctx, hs[k]) : 0;
      SL_ADD(t, ok ? TEX_SL_DETACH_OK : TEX_SL_DETACH_FAIL, 1);
      // Which textures leave SharedLinear (a CPU-written upload texture, a remap): the first 64, for the
      // GPU validation (a GPU-written readback texture must never be here because of a neighbour store).
      static _Atomic uint32_t logged;
      const uint32_t c = atomic_fetch_add_explicit(&logged, 1u, memory_order_relaxed);
      if (c < 64u)
        fprintf(stderr, "[SHARED_LIN] to_private #%u handle %u va 0x%llx swap %s\n", c + 1u, hs[k],
                (unsigned long long)xn_coh_stor_va(t->ra, sids[k]), ok ? "ok" : "FAILED (stays order-waited)");
      xn_coh_sl_detach_done(t->ra, sids[k], (uint8_t)(ok ? 1 : 0));
    }
    if (n < 32) break;
  }
}

// What one touch did (recorded only when the recorder is on).
typedef struct { uint64_t shared_wait_ns, rb_ns, rb_bytes; uint32_t outcome, rounds, shared_waits, n_rb_jobs; } TouchRec;
// XNATIVE_RB_DIAG: attribute one slow (>= XN_RB_SLOW_NS) fault readback to its first item's storage.
static void rb_slow_note(Tex *t, uint32_t kind, uint64_t ns, uint64_t ticket, uint32_t access, const XnCohTouchItem *items,
                         uint32_t nitems, const XnCohConvertJob *jobs, uint32_t njobs, uint32_t scope_flags) {
  XnRbSlowInfo s = {.frame = xnProf3dFrame(), .ns = ns, .kind = kind, .access = access, .waited_tk = ticket,
                    .nitems = nitems, .njobs = njobs, .scope_flags = scope_flags};
  for (uint32_t k = 0; k < njobs; k++) s.rb_bytes += jobs[k].bytes;
  XnCohStorDiag d;
  if (nitems && xn_coh_stor_diag(t->ra, items[0].stor_id, &d)) {
    s.stor_ok = 1; s.va = d.va; s.bytes = d.bytes; s.fmt = d.format; s.dim = d.dim; s.w = d.width; s.h = d.height;
    s.mips = d.levels; s.slices = d.slices; s.write_gen = d.write_gen; s.rb_epoch = d.rb_epoch; s.n_cpu = d.n_cpu;
    s.n_stale = d.n_stale; s.n_gpu = d.n_gpu; s.n_both = d.n_both; s.rep = d.rep;
  } else if (nitems) {
    s.va = items[0].stor_va;
  } else if (njobs) {
    s.va = jobs[0].va;
  }
  xnRbSlowEmit(&s);
  xnAuditRbSlow(s.va, s.ns, s.fmt, s.w, s.h, s.kind);   // [AUDIT] rb_slow top VAs
}
static void raw_held_ran(Tex *t);
static int touch_impl(Tex *t, uint32_t page, uint32_t part, uint32_t access, TouchRec *tr);
// A CPU store waited for the GPU: which one, and whose bytes it touches. The 1st, 2nd, 4th, 8th ... of 1 ms and more.
static void store_wait_note(Tex *t, const char *kind, uint64_t ns, uint32_t page, uint32_t part, uint64_t fva, uint32_t fbytes, int by_hand) {
  static _Atomic uint64_t count;
  if (ns < 1000000ull) return;
  const uint64_t n = atomic_fetch_add_explicit(&count, 1, memory_order_relaxed) + 1;
  if (n & (n - 1)) return;
  static const char *const state[] = {"none", "both", "cpu", "gpu", "stale", "meta"};
  uint64_t w[XN_COH_STORE_WHO] = {0}, s[XN_COH_STALE_NSTATS] = {0};
  const uint64_t lo = fva % MEM_PAGE;
  xn_coh_store_who(t->ra, page, (uint8_t)part, lo, lo + (fbytes ? fbytes : 1u), w);
  (void)xn_coh_stale_stats(t->ra, s, XN_COH_STALE_NSTATS);
  fprintf(stderr, "[STORE_WAIT] #%llu %s %.1f ms: store 0x%llx+%u src=%u by_hand=%d | under it %llu, first 0x%llx+%llu %s shared=%llu fmt=%llu %llux%llu"
          " | newer beside it 0x%llx+%llu | waited: no_hand=%llu meta=%llu twin=%llu both=%llu stale=%llu own=%llu other=%llu\n",
          (unsigned long long)n, kind, (double)ns / 1e6, (unsigned long long)fva, fbytes, memLastTouchSrc(), by_hand, (unsigned long long)w[0],
          (unsigned long long)w[1], (unsigned long long)w[2], w[3] < 6 ? state[w[3]] : "?", (unsigned long long)w[4], (unsigned long long)w[5],
          (unsigned long long)(w[6] >> 32), (unsigned long long)(w[6] & 0xffffffffull), (unsigned long long)w[7], (unsigned long long)w[8],
          (unsigned long long)s[3], (unsigned long long)s[4], (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7],
          (unsigned long long)s[8], (unsigned long long)s[9]);
}
// Shows in play that such stores happen: looked at every 1024th sync, told when the count has doubled.
static void stale_store_tell(Tex *t) {
  static _Atomic uint32_t syncs;
  static _Atomic uint64_t told;
  if (atomic_fetch_add_explicit(&syncs, 1, memory_order_relaxed) & 1023u) return;
  uint64_t s[XN_COH_STALE_NSTATS] = {0};
  (void)xn_coh_stale_stats(t->ra, s, XN_COH_STALE_NSTATS);
  const uint64_t last = atomic_load_explicit(&told, memory_order_relaxed);
  if (!s[0] || s[0] < 2 * last) return;
  atomic_store_explicit(&told, s[0], memory_order_relaxed);
  fprintf(stderr, "[STALE_STORE] on=1: %llu stores beside newer GPU bytes without a wait, %llu ranges uploaded, %llu parts whole; still waited %llu\n",
          (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2],
          (unsigned long long)(s[3] + s[4] + s[5] + s[6] + s[7] + s[8] + s[9]));
}
// [LIN_ELIG] (XNATIVE_RB_DIAG): every storage of one fault readback (below).
static void lin_diag_note(Tex *t, uint64_t ns, uint64_t fva, uint32_t fbytes, const XnCohTouchItem *items,
                          uint32_t nitems);
// Always-on attribution of the first 16 distinct slow (>= 5.0 ms) sync readback storages.
static _Atomic uint32_t g_rb_slow_attr_count;
static void rb_slow_attr_note(Tex *t, uint64_t ns, uint64_t fva, uint32_t fbytes, uint32_t access, int allow_by_hand,
                              const XnCohTouchItem *items, uint32_t nitems);
static int touch_seen(Tex *t, uint32_t page, uint32_t part, uint32_t access, TouchRec *tr) {
  const int ret = touch_impl(t, page, part, access, tr);
  const XnTmCost *c = xnTmCost();
  if (c && ret == 1 && access == MEM_W) c->wrote(XN_COST_MARK, page, 1u << part);
  else if (c && ret >= 0x10 && access == MEM_W) c->wrote(XN_COST_MARK, page, ((uint32_t)ret & 15u) | 1u << part);
  return ret;
}
static int touch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  if (!xnrecOn()) return touch_seen(ctx, page, part, access, NULL);
  TouchRec tr = {0};
  const uint64_t t0 = xnrecNowNs();
  uint32_t fbytes = 0;
  const uint64_t fva = memLastTouchRange(&fbytes, NULL);
  const int ret = touch_seen(ctx, page, part, access, &tr);
  XnrecFault r = {.fva = fva, .total_ns = xnrecNowNs() - t0, .eager_ns = tr.shared_wait_ns, .rb_ns = tr.rb_ns, .rb_bytes = tr.rb_bytes,
                  .page = page, .part = part, .access = access, .fbytes = fbytes, .outcome = tr.outcome, .rounds = tr.rounds,
                  .n_eager = tr.shared_waits, .n_rb_jobs = tr.n_rb_jobs, .ret = (uint32_t)ret, .src = memLastTouchSrc()};
  xnrecEmit(XNREC_FAULT, &r, sizeof r);
  return ret;
}
static int touch_impl(Tex *t, uint32_t page, uint32_t part, uint32_t access, TouchRec *tr) {
  raw_held_ran(t);
  // Lock-free 256 KiB atomic bitset fast-out: if no live texture covers `page`,
  // restore MEM_RW on all 4 parts of the 64 KiB page in one mprotect without taking cb_mu, memPagePin, or the coherence mutex.
  if (!xn_coh_is_page_covered(t->ra, page)) { if (tr) tr->outcome |= XNREC_FO_UNCOVERED; return 0x10 | 0xF; }
  const uint8_t is_write = access == MEM_W ? 1u : 0u;
  uint32_t fbytes = 0;
  int allow_by_hand = 0;
  uint64_t fva = memLastTouchRange(&fbytes, &allow_by_hand);
  const uint8_t *base = (const uint8_t *)memPagePin(t->mem, page);
  const uint8_t *part_bytes = base ? base + (size_t)part * PART : NULL;

  pthread_mutex_lock(&t->cb_mu);
  TexRun run_fn = t->run; void *run_ctx = t->run_ctx;
  TexRunScoped rs_fn = t->run_scoped; void *rs_ctx = t->run_scoped_ctx;
  int (*outside)(void *, uint32_t, uint32_t) = t->outside; void *outside_ctx = t->outside_ctx;
  pthread_mutex_unlock(&t->cb_mu);

  int ret = 1;
  uint8_t outside_data = 0;
  for (uint8_t first_iter = 1;; first_iter = 0) {
    if (tr) tr->rounds++;
    const uint32_t turn = atomic_load(&t->turn);
    uint64_t out_ticket = 0;   // SHARED_WAIT: 1 = also wait the in-flight readers
    uint8_t has_dead = 0;
    uint8_t grant_mask = (uint8_t)(1u << part);
    XnCohTouchItem ibuf[64];
    XnCohTouchItemList ilist = {0};
    int32_t act = xn_coh_touch_begin_ex(
        t->ra, page, (uint8_t)part, is_write, first_iter,
        1u, fva, fbytes, (uint8_t)(allow_by_hand ? 1 : 0),
        1u, base,
        &out_ticket, &has_dead, &grant_mask, ibuf, 64, &ilist, outside_data);
    if (act == XN_COH_TOUCH_BY_HAND) {
      if (tr) tr->outcome |= XNREC_FO_BY_HAND;
      // With "by hand" has_dead says that stores are owed to outdated textures (STALE_STORE): they may become ranges raw_tidy has
      // to look after. Not for every store by hand: raw_tidy takes the coherence's lock at the next fault.
      if (has_dead && !atomic_load_explicit(&t->raw_ranges, memory_order_relaxed))
        atomic_store_explicit(&t->raw_ranges, 1, memory_order_release);
      xn_coh_touch_items_free(&ilist);
      ret = 2;
      break;
    }
    if (act == XN_COH_TOUCH_META_FAULT) {
      xn_coh_touch_items_free(&ilist);
      // The core's lock is free again, so the other owner may be asked.
      if (outside && !outside_data && outside(outside_ctx, page, part)) { outside_data = 1; continue; }
      // After a GPU failure (device lost / timeout) the bytes a failed ticket owed never arrive: refuse
      // the access (memHostRead fails, a guest fault is not granted) instead of aborting the reading thread, which
      // would lose every exit summary. Before one: an invariant break, abort.
      if (t->mem && memGpuFailed(t->mem)) {
        static _Atomic int logged;
        if (!atomic_exchange(&logged, 1))
          fprintf(stderr, "[RED] tex: metadata-read of page %u part %u after a GPU failure: access refused (logged once)\n",
                  page, part);
        ret = 0;
        break;   // the common exit below unpins base
      }
      if (base) memPageUnpin(t->mem, page);
      die("metadata-read");
    }
    if (act == XN_COH_TOUCH_SHARED_WAIT) {
      // SharedLinear holders: no job, only order. Wait their producer frontier (readers: also their
      // in-flight readers, a write over their bytes), publish, retry (a writer marked meanwhile keeps its part Gpu).
      // A CPU store into a SharedLinear storage's own bytes flipped it to PrivateTwin in touch_begin: swap
      // its exec texture to a private one FIRST, then arm (sl_wait_begin) and wait: every ticket that could read the old
      // shared texture committed before the swap, so this one readers wait covers them all, and the retry grants
      // the store with no further GPU wait (nor any later store).
      const int readers = out_ticket != 0;
      sl_process_detached(t);
      if (readers) xn_coh_sl_wait_begin(t->ra, (uint8_t)part, ilist.items, ilist.count);
      uint64_t rb_t0 = xnProfNowNs();
      const int ok = sl_wait_items(t, ilist.items, ilist.count, readers, is_write, 1, 0);
      const uint64_t sl_dt = xnProfNowNs() - rb_t0;
      const uint64_t sl_va = ilist.count ? (ilist.items[0].stor_va + ilist.items[0].lo) : fva;
      xnProfAddReadback(sl_dt, sl_va, access);   // SharedLinear waits always visible in FRAME_PROF
      if (is_write) store_wait_note(t, "order", sl_dt, page, part, fva, fbytes, allow_by_hand);
      if (tr) { tr->outcome |= XNREC_FO_WAIT_EAGER; tr->shared_waits++; tr->shared_wait_ns += sl_dt; }
      if (__builtin_expect(g_xn_rb_diag_on, 0) && sl_dt >= XN_RB_SLOW_NS)   // slow SharedLinear waits too
        rb_slow_note(t, 1, sl_dt, 0, access, ilist.items, ilist.count, NULL, 0, 0);
      xn_coh_touch_shared_done(t->ra, (uint8_t)part, ilist.items, ilist.count, (uint8_t)readers, (uint8_t)ok);
      xn_coh_touch_items_free(&ilist);
      next_turn(t);
      continue;
    }
    if (act == XN_COH_TOUCH_WAIT_TURN) {
      if (tr) tr->outcome |= XNREC_FO_WAIT_TURN;
      xn_coh_touch_items_free(&ilist);
      wait_turn(t, turn);
      continue;
    }
    if (act == XN_COH_TOUCH_DONE) {
      if (tr) tr->outcome |= XNREC_FO_DONE;
      xn_coh_touch_items_free(&ilist);
      if (has_dead) tell(t);
      grant_mask = (uint8_t)((grant_mask & 0xFu) | (1u << part));
      ret = (grant_mask & ~(uint8_t)(1u << part)) ? (int)(0x10u | grant_mask) : 1;
      break;
    }
    // XN_COH_TOUCH_READBACK
    if (!run_fn) {
      xn_coh_touch_items_free(&ilist);
      if (base) memPageUnpin(t->mem, page);
      die("no-run");
    }
    XnCohConvertJob jbuf[128];
    XnCohJobList jlist = {0};
    xn_coh_touch_readback_jobs(t->ra, (uint8_t)part, part_bytes, ilist.items, ilist.count, 0, jbuf, 128, &jlist);
    uint64_t rb_ticket = 0;
    uint32_t rb_scope_flags = 0;
    if (jlist.count) {
      uint64_t rb_t0 = xnProfNowNs();
      uint64_t rb_va = jlist.items[0].va;
      XNREC_REASON_BEGIN(XNREC_R_FAULT_RB);
      if (rs_fn) {
        // The producer scope, read after the jobs (the epoch only grows; a later mark moves the
        // write generation, which xn_coh_touch_readback_done rechecks).
        XnCohRbScope sc = {0};
        xn_coh_readback_scope(t->ra, ilist.items, ilist.count, &sc);
        rb_scope_flags = sc.flags;
        int scoped = 0;
        rb_ticket = rs_fn(rs_ctx, (const GpuConvertJob *)jlist.items, jlist.count, sc.epoch, sc.flags, &scoped);
      } else {
        rb_ticket = run_fn(run_ctx, (const GpuConvertJob *)jlist.items, jlist.count);
      }
      XNREC_REASON_END();
      uint64_t rb_dt = xnProfNowNs() - rb_t0;
      if (tr) {
        tr->outcome |= XNREC_FO_READBACK; tr->rb_ns += rb_dt; tr->n_rb_jobs += (uint32_t)jlist.count;
        for (uint32_t k = 0; k < jlist.count; k++) tr->rb_bytes += jlist.items[k].bytes;
      }
      xnProfAddReadbackKind(rb_dt, rb_va, access);
      if (is_write) store_wait_note(t, "readback", rb_dt, page, part, fva, fbytes, allow_by_hand);
      xnFltNote(XN_FLT_F_RB_SYNC);
      if (__builtin_expect(g_xn_rb_diag_on, 0) && rb_dt >= XN_RB_SLOW_NS)
        rb_slow_note(t, 0, rb_dt, rb_ticket, access, ilist.items, ilist.count, jlist.items, jlist.count, rb_scope_flags);
      if (__builtin_expect(rb_dt >= XN_RB_SLOW_NS && atomic_load_explicit(&g_rb_slow_attr_count, memory_order_relaxed) < 16u, 0))
        rb_slow_attr_note(t, rb_dt, fva, fbytes, access, allow_by_hand, ilist.items, ilist.count);
      if (__builtin_expect(g_xn_rb_diag_on, 0)) lin_diag_note(t, rb_dt, fva, fbytes, ilist.items, ilist.count);
    }
    xn_coh_jobs_free(&jlist);
    xn_coh_touch_readback_done(t->ra, (uint8_t)part, rb_ticket, ilist.items, ilist.count);
    xn_coh_touch_items_free(&ilist);
    next_turn(t);
  }
  if (base) memPageUnpin(t->mem, page);
  return ret;
}

typedef struct {
  Tex *tex;
  uint32_t n;
  uint64_t ticket, va, bytes;
  void *ctx;
  TexHomeNote note;
  _Atomic int arrived;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  TexHomeCheck *check;
  uint8_t *saved;
  XnCohRawCommitItem items[];
} ViewExport;

static void view_release(ViewExport *v) {
  Tex *t = v->tex;
  if (!v->ticket) v->note(v->ctx, v->va, v->bytes, 1);
  XnCohMarkList marks = {0};
  big_lock(t, XN_ST_HOLD_OTHER);
  xn_coh_view_end(t->ra, v->items, v->n, v->ticket, &marks);
  if (marks.count) apply_marks(t, marks.items, marks.count);
  xn_coh_marks_free(&marks);
  big_unlock(t);
  next_turn(t);
  tell(t);
  free(v->saved);
  free(v);
}

// A refusal can arrive inside the queue call. Report failure after the caller has announced the queued write.
static void view_arrived(ViewExport *v) {
  if (atomic_exchange(&v->arrived, 1)) view_release(v);
}

static void view_ended(void *ctx, uint64_t ticket) {
  ViewExport *v = ctx;
  if (!v->check) {
    v->ticket = ticket;
    view_arrived(v);
    return;
  }
  // Only the caller can run the comparison. The completion thread must never wait on itself.
  pthread_mutex_lock(&v->mu);
  v->ticket = ticket;
  pthread_cond_signal(&v->cv);
  pthread_mutex_unlock(&v->mu);
}

static _Thread_local ViewExport *checking;
static int same_draw(ViewExport *v, uint32_t i) {
  XnCohStorDiag d;
  return xn_coh_stor_diag(v->tex->ra, v->items[i].stor_id, &d) && d.write_gen == v->items[i].write_gen;
}
static void compare_visit(ViewExport *v, const XnCohOldItemList *old) {
  static _Atomic uint32_t said;
  // Two pieces of a visitor can meet in the same part.
  uint8_t *seen = v->saved + (size_t)v->n * PART;
  for (uint32_t k = 0; k < old->count; k++) {
    const XnCohOldItem *o = old->items + k;
    for (uint32_t i = 0; i < v->n; i++) {
      XnCohRawCommitItem *it = v->items + i;
      if (seen[i] || it->stor_id != o->stor_id || it->slot_idx != o->slot_idx || it->part != o->part || it->page != o->page || !same_draw(v, i)) continue;
      const uint8_t *p = memPagePin(v->tex->mem, it->page);
      if (!p) break;
      const uint64_t va = xn_coh_stor_va(v->tex->ra, o->stor_id) + o->lo;
      const uint8_t *a = v->saved + (size_t)i * PART + va % PART, *b = p + va % MEM_PAGE;
      const size_t n = o->hi - o->lo;
      seen[i] = 1;
      v->check->compared++;
      v->check->skipped--;
      if (memcmp(a, b, n)) {
        v->check->differing++;
        if (atomic_fetch_add(&said, 1) < 8) {
          size_t j = 0;
          while (a[j] == b[j]) j++;
          fprintf(stderr, "[HOME_ASYNC] byte %llx queued %02x visitor %02x\n", (unsigned long long)(va + j), a[j], b[j]);
        }
      }
      memPageUnpin(v->tex->mem, it->page);
      break;
    }
  }
}

uint32_t texHomeView(Tex *t, uint64_t va, uint64_t bytes, void *ctx, TexHomeQueue queue, TexHomeNote note, TexHomeVisit visit, TexHomeCheck *check) {
  const uint64_t base = va & ~(MEM_PAGE - 1ull);
  const uint32_t n = (uint32_t)((va + bytes - base + MEM_PAGE - 1) / MEM_PAGE);
  ViewExport *v = calloc(1, sizeof *v + (size_t)n * 4 * sizeof *v->items);
  uint32_t *pages = malloc((size_t)n * sizeof *pages);
  if (!v || !pages) die("memory");
  XnCohJobList jobs = {0};
  raw_held_ran(t);
  big_lock(t, XN_ST_HOLD_OTHER);
  for (uint32_t i = 0; i < n; i++) pages[i] = memGpuPageAt(t->mem, base + (uint64_t)i * MEM_PAGE);
  uint32_t why = xn_coh_view_begin(t->ra, va, va + bytes, pages, n, !queue, v->items, &v->n, &jobs);
  // A shared storage can change handles before the last texture goes.
  if (jobs.count) emit_pin(t);
  big_unlock(t);
  free(pages);
  if (why || !jobs.count) { free(v); return why ? why : TEX_HOME_JOINED; }
  v->tex = t;
  v->va = va; v->bytes = bytes; v->ctx = ctx; v->note = note;
  if (visit) {
    v->check = check;
    v->ticket = UINT64_MAX;
    pthread_mutex_init(&v->mu, NULL);
    pthread_cond_init(&v->cv, NULL);
  }
  queue(ctx, (const GpuConvertJob *)jobs.items, jobs.count, view_ended, v);
  emit_unpin(t);
  xn_coh_jobs_free(&jobs);
  note(ctx, va, bytes, 0);
  if (!visit) { view_arrived(v); return TEX_HOME_OK; }

  pthread_mutex_lock(&v->mu);
  while (v->ticket == UINT64_MAX) pthread_cond_wait(&v->cv, &v->mu);
  pthread_mutex_unlock(&v->mu);
  pthread_cond_destroy(&v->cv);
  pthread_mutex_destroy(&v->mu);
  check->skipped += v->n;
  if (!(v->saved = calloc(v->n, PART + 1))) die("memory");
  int any = 0;
  for (uint32_t i = 0; v->ticket && i < v->n; i++) {
    XnCohRawCommitItem *it = v->items + i;
    const uint8_t *p = memPagePin(t->mem, it->page);
    if (!p) { any = 0; break; }
    memcpy(v->saved + (size_t)i * PART, p + it->part * PART, PART);
    memPageUnpin(t->mem, it->page);
    any |= same_draw(v, i);
  }
  if (any) {
    checking = v;
    visit(ctx, va, bytes);
    checking = NULL;
  }
  view_release(v);
  return TEX_HOME_CHECKED;
}

// current()
static void current(Tex *t, uint32_t sid, int undefined, uint8_t start_state) {
  raw_held_ran(t);
  Jobs back = {0};
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohOldItem obuf[64];
  XnCohOldItemList olist = {0};
  uint64_t waited = 0;   // for the readback column, which has the page faults' waits
  for (;;) {
    const uint32_t turn = atomic_load(&t->turn);
    XnCohMark mbuf[64];
    XnCohMarkList mlist = {0};
    int ready = xn_coh_visit_begin(t->ra, sid, undefined != 0, mbuf, 64, &mlist, obuf, 64, &olist,
                                   checking ? checking->items : NULL, checking ? checking->n : 0);
    if (ready) {
      if (mlist.count) apply_marks(t, mlist.items, mlist.count);
      xn_coh_marks_free(&mlist);
      break;
    }
    xn_coh_marks_free(&mlist);
    xn_coh_old_items_free(&olist);
    big_unlock(t);
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    wait_turn(t, turn);
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w0;
    waited += dt;
    if (g_xn_home_wait.on) g_xn_home_wait.turn_ns += dt;
    big_lock(t, XN_ST_HOLD_OTHER);
  }
  XnCohRange rb_batch[64];
  uint32_t nrb = 0;
  // An old SharedLinear holder's bytes are guest memory already: no export job, only its producers' order
  // (waited below, outside `big`).
  XnCohTouchItem sl_old[16];
  uint32_t nsl_old = 0, sl_old_over = 0;
  for (uint32_t i = 0; i < olist.count; i++) {
    const XnCohOldItem *o = &olist.items[i];
    if (xn_coh_stor_is_shared_linear(t->ra, o->stor_id)) {
      if (nsl_old < 16) sl_old[nsl_old++] = (XnCohTouchItem){.stor_id = o->stor_id, .slot_idx = o->slot_idx, .page = o->page,
                                                             .part_plus_one = (uint8_t)(o->part + 1u), .lo = o->lo, .hi = o->hi,
                                                             .stor_va = 0};
      else sl_old_over = 1;
      continue;
    }
    if (o->has_merge) {
      if (nrb) { flush_range_batch(t, rb_batch, nrb, 1, &back); nrb = 0; }
      emit_merge_for_slot(t, o->stor_id, o->slot_idx, o->page, o->part, &back);
    }
    if (nrb && rb_batch[nrb - 1].stor_id == o->stor_id && rb_batch[nrb - 1].hi == o->lo) {
      rb_batch[nrb - 1].hi = o->hi;
    } else {
      rb_batch[nrb++] = (XnCohRange){ .stor_id = o->stor_id, .lo = o->lo, .hi = o->hi };
      if (nrb == 64) { flush_range_batch(t, rb_batch, nrb, 1, &back); nrb = 0; }
    }
  }
  if (nrb) flush_range_batch(t, rb_batch, nrb, 1, &back);
  if (nsl_old) {
    big_unlock(t);
    // stor_va: the storages' own VA (lo/hi are relative to it); an overflow waits every in-flight ticket.
    for (uint32_t k = 0; k < nsl_old; k++) sl_old[k].stor_va = xn_coh_stor_va(t->ra, sl_old[k].stor_id);
    (void)sl_wait_items(t, sl_old, nsl_old, 0, 0, 0, (int)sl_old_over);
    big_lock(t, XN_ST_HOLD_OTHER);
  }
  if (back.n) {
    XnCohStorDiag dg;
    if (g_xn_home_wait.on && olist.count && xn_coh_stor_diag(t->ra, olist.items[0].stor_id, &dg)) {
      g_xn_home_wait.format = dg.format; g_xn_home_wait.width = dg.width; g_xn_home_wait.height = dg.height; g_xn_home_wait.jobs += back.n;
      g_xn_home_wait.va = dg.va; g_xn_home_wait.bytes = dg.bytes; g_xn_home_wait.removed = dg.removed;
      g_xn_home_wait.gen = dg.write_gen; g_xn_home_wait.epoch = dg.rb_epoch; g_xn_home_wait.poison = dg.rb_poison;
      pthread_mutex_lock(&t->hist_mu);
      const TexHistEntry *e = hist_find_locked(t, dg.handle);
      g_xn_home_wait.surface = e ? e->tid : 0;
      pthread_mutex_unlock(&t->hist_mu);
      g_xn_home_wait.first = UINT64_MAX;
      g_xn_home_wait.last = 0;
      for (uint32_t i = 0; i < olist.count; i++) {
        const XnCohOldItem *o = olist.items + i;
        if (o->stor_id != olist.items[0].stor_id) continue;
        if (dg.va + o->lo < g_xn_home_wait.first) g_xn_home_wait.first = dg.va + o->lo;
        if (dg.va + o->hi > g_xn_home_wait.last) g_xn_home_wait.last = dg.va + o->hi;
      }
    }
    pthread_mutex_lock(&t->cb_mu);
    TexRun run_fn = t->run; void *run_ctx = t->run_ctx;
    pthread_mutex_unlock(&t->cb_mu);
    big_unlock(t);
    if (!run_fn) die("no-run");
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t a0 = xnrecOn() ? xnrecNowNs() : 0;
    XNREC_REASON_BEGIN(XNREC_R_ALIAS);
    const uint64_t by = run_fn(run_ctx, back.at, back.n);
    XNREC_REASON_END();
    waited += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w0;
    if (xnrecOn()) {
      XnrecAlias r = {xnrecNowNs() - a0, 0, sid, back.n};
      for (uint32_t k = 0; k < back.n; k++) r.back_bytes += back.at[k].bytes;
      xnrecEmit(XNREC_ALIAS, &r, sizeof r);
    }
    big_lock(t, XN_ST_HOLD_OTHER);
    if (checking) compare_visit(checking, &olist);
    else xn_coh_home_by(t->ra, by, olist.items, olist.count);
  }
  if (checking) {
    xn_coh_old_items_free(&olist);
    big_unlock(t);
    free(back.at);
    return;
  }
  if (waited) xnProfAddReadback(waited, xn_coh_stor_va(t->ra, sid), 0);
  XnCohMark fmbuf[128];
  XnCohMarkList fmlist = {0};
  uint8_t has_dead = 0;
  XnCohGone gbuf[32];
  XnCohGoneList glist = {0};
  xn_coh_current_finish(t->ra, sid, start_state, olist.items, olist.count, fmbuf, 128, &fmlist, &has_dead);
  xn_coh_old_items_free(&olist);
  if (fmlist.count) apply_marks(t, fmlist.items, fmlist.count);
  xn_coh_marks_free(&fmlist);
  if (has_dead) drain_ready_gone_locked(t, gbuf, 32, &glist);
  big_unlock(t);
  next_turn(t);
  dispatch_gone_list(t, &glist);
  xn_coh_gone_free(&glist);
  free(back.at);
}

// Public Tex API
Tex *texCreate(Mem *m) {
  Tex *t = calloc(1, sizeof *t);
  if (!t) return NULL;
  t->mem = m;
  t->ra = xn_ra_create(2);
  if (!t->ra) { free(t); return NULL; }
  pthread_mutex_init(&t->big, NULL);
  pthread_mutex_init(&t->window, NULL);
  pthread_mutex_init(&t->cb_mu, NULL);
  pthread_mutex_init(&t->gone_mu, NULL);
  pthread_mutex_init(&t->emit_mu, NULL);
  pthread_mutex_init(&t->raw_mu, NULL);
  pthread_mutex_init(&t->hist_mu, NULL);
  pthread_cond_init(&t->emit_cv, NULL);
  pthread_cond_init(&t->opened, NULL);
  memSetTouch(m, touch, t);
  return t;
}

void *texRa(Tex *t) { return t ? (void *)t->ra : NULL; }

uint32_t texJobsRange(Tex *t, TexId id, uint64_t lo_va, uint64_t hi_va, int to_title, TexJob *out, uint32_t max) {
  return texJobsRangeArea(t, id, NULL, lo_va, hi_va, to_title, out, max);
}
uint32_t texJobsRangeArea(Tex *t, TexId id, const XnCohArea *area, uint64_t lo_va, uint64_t hi_va, int to_title, TexJob *out, uint32_t max) {
  if (!t || !id || lo_va >= hi_va) return 0;
  XnCohJobList jl = {0};
  xn_coh_tex_jobs_range(t->ra, id, area, area ? 1 : 0, lo_va, hi_va, (uint8_t)(to_title ? 1 : 0), (XnCohConvertJob *)out, out ? max : 0, &jl);
  const uint32_t n = jl.count;
  if (jl.heap_owned && out && max) memcpy(out, jl.items, (size_t)(n < max ? n : max) * sizeof *out);
  xn_coh_jobs_free(&jl);
  return n;
}

void texSetGone(Tex *t, void (*gone)(void *, uint32_t, uint32_t, uint64_t), void *ctx) {
  pthread_mutex_lock(&t->cb_mu); t->gone = gone; t->gone_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}
void texSetRunScoped(Tex *t, TexRunScoped run, void *ctx) {
  pthread_mutex_lock(&t->cb_mu); t->run_scoped = run; t->run_scoped_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}
void texSetRbEpoch(Tex *t, TexEpochFn fn, void *ctx) {
  if (!t) return;
  atomic_store_explicit(&t->rb_epoch_ctx, ctx, memory_order_release);
  atomic_store_explicit(&t->rb_epoch_fn, fn, memory_order_release);
}
void texSetExecuted(Tex *t, TexEpochFn fn, void *ctx) {
  if (!t) return;
  atomic_store_explicit(&t->executed_ctx, ctx, memory_order_release);
  atomic_store_explicit(&t->executed_fn, fn, memory_order_release);
}
// The stamp for a GPU-write mark. The caller has already put the writing item (or it ended): the
// counter read now is >= its arrival. 0: no source (an unstamped mark, the storage falls back to all-HW).
static uint64_t rb_epoch_now(Tex *t) {
  TexEpochFn fn = atomic_load_explicit(&t->rb_epoch_fn, memory_order_acquire);
  return fn ? fn(atomic_load_explicit(&t->rb_epoch_ctx, memory_order_acquire)) : 0;
}
void texSetRun(Tex *t, TexRun run, void *ctx) {
  pthread_mutex_lock(&t->cb_mu); t->run = run; t->run_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}
void texSetWaitTicket(Tex *t, void (*wait_ticket)(void *, uint64_t), void *ctx) {
  if (!t) return;
  // Startup and replay still synchronize with callback readers here.
  (void)wait_ticket; (void)ctx;
  pthread_mutex_lock(&t->cb_mu); pthread_mutex_unlock(&t->cb_mu);
}
void texSetOutside(Tex *t, int (*covers)(void *, uint32_t, uint32_t), void *ctx) {
  if (!t) return;
  pthread_mutex_lock(&t->cb_mu); t->outside = covers; t->outside_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}
void texSetSharedLinear(Tex *t, TexSlWaitFn wait, TexSlDetachFn detach, void *ctx) {
  if (!t) return;
  pthread_mutex_lock(&t->cb_mu); t->sl_wait = wait; t->sl_detach = detach; t->sl_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}
int texSharedLinearReady(Tex *t) {
  if (!t) return 0;
  pthread_mutex_lock(&t->cb_mu);
  const int on = t->sl_wait != NULL;
  pthread_mutex_unlock(&t->cb_mu);
  return on;
}
uint32_t texSlFlipHandle(Tex *t, uint32_t exec_handle) {
  if (!t || !exec_handle) return 0;
  const uint32_t n = xn_coh_sl_flip_handle(t->ra, exec_handle);
  // The flipped storages' direct-read Gpu parts lose MEM_R before the exec swaps the texture (it returns to
  // swap right after this).
  if (n) { big_lock(t, XN_ST_HOLD_OTHER); sl_apply_revokes_locked(t); big_unlock(t); }
  return n;
}
void texSlDoneHandle(Tex *t, uint32_t exec_handle, int swapped) {
  if (!t || !exec_handle) return;
  // The coherence queued the flipped storages for sl_take_detached too: the swap is done (or refused) here instead.
  (void)xn_coh_sl_detach_done_handle(t->ra, exec_handle, (uint8_t)(swapped ? 1 : 0));
  SL_ADD(t, swapped ? TEX_SL_DETACH_OK : TEX_SL_DETACH_FAIL, 1);
}
int texGpuWroteDoneSl(Tex *t, TexId id, uint64_t epoch, int failed) {
  if (!t || !id) return 0;
  // The coherence's fault-gated mode (only its own tests run it) settles the storage's Gpu parts back to
  // Both when no newer write is pending: those marks are applied under `big` like every mark list.
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohMark mbuf[64];
  XnCohMarkList ml = {0};
  const int r = xn_coh_gpu_wrote_done_sl(t->ra, id, epoch, (uint8_t)(failed ? 1 : 0), mbuf, 64, &ml);
  if (ml.count) apply_marks(t, ml.items, ml.count);
  xn_coh_marks_free(&ml);
  big_unlock(t);
  return r != 0;
}
uint32_t texSlNoteFailed(Tex *t, uint64_t lo) { return t ? xn_coh_sl_note_failed(t->ra, lo) : 0; }
int texIsSharedLinear(Tex *t, TexId id) { return (t && id) ? xn_coh_is_shared_linear(t->ra, id) != 0 : 0; }
_Static_assert(TEX_SL_COH_NSTATS == XN_COH_SL_NSTATS, "[SHARED_LIN] coherence counters");
uint32_t texSetSlKeepOnWrite(Tex *t, uint32_t n) {
  return t ? xn_coh_set_sl_keep_on_write(t->ra, n) : 0;
}
void texSharedLinStats(Tex *t, uint64_t out_tex[TEX_SL_NSTATS], uint64_t out_coh[TEX_SL_COH_NSTATS]) {
  for (uint32_t k = 0; k < TEX_SL_NSTATS; k++) out_tex[k] = t ? atomic_load_explicit(&t->sl_n[k], memory_order_relaxed) : 0;
  for (uint32_t k = 0; k < TEX_SL_COH_NSTATS; k++) out_coh[k] = 0;
  if (t) (void)xn_coh_sl_stats(t->ra, out_coh, TEX_SL_COH_NSTATS);
}
int texLinearPlan(const TexDesc *d, uint64_t va, uint32_t *metal_out, uint64_t *pitch, uint64_t *bytes, uint32_t *reason) {
  uint32_t metal = 0, r = TEX_LIN_REJ_FORMAT;
  if (metal_out) *metal_out = 0;
  if (pitch) *pitch = 0;
  if (bytes) *bytes = 0;
  if (!d || !texLinFormatOk(d->format, &metal)) { if (reason) *reason = d ? TEX_LIN_REJ_FORMAT : TEX_LIN_REJ_DESC; return 0; }
  TexLayout l;
  if (texLayout(d, &l, NULL) != TEX_OK) { if (reason) *reason = TEX_LIN_REJ_DESC; return 0; }
  const int ok = texLinearElig(d, &l, va, texLinEligAlign(metal), pitch, bytes, &r);
  if (reason) *reason = r;
  if (ok && metal_out) *metal_out = metal;
  return ok;
}
void texSetDematerialize(Tex *t, int (*demat)(void *, uint32_t, int), void *ctx) {
  if (!t) return;
  pthread_mutex_lock(&t->cb_mu); t->demat = demat; t->demat_ctx = ctx; pthread_mutex_unlock(&t->cb_mu);
}

void texSetExplicitWrite(Tex *t, int enable) {
  if (!t) return;
  big_lock(t, XN_ST_HOLD_OTHER);
  xn_coh_set_explicit_write(t->ra, (uint8_t)(enable ? 1 : 0));
  big_unlock(t);
}

TexErr texJoin(Tex *t, const TexDesc *d, uint64_t va, int writable, TexId *out, uint32_t *out_handle, uint32_t *out_stencil) {
  TexAll a; TexFormat f; char why[96];
  *out = 0;
  if (out_handle) *out_handle = 0;
  if (out_stencil) *out_stencil = 0;
  TexErr err = texAll(d, &a, why);
  if (!err) err = texFormat(d->format, &f, why);
  if (err) return err;
  if (d->samples > 1) return TEX_REFUSED;
  if (va % 256 || va < MEM_LO || va > MEM_HI || a.bytes > MEM_HI - va) return TEX_E_DESC;
  const uint8_t family = texBits(d->format).family;
  XnCohLayout lay;
  fill_coh_layout(&lay, d, &a, va, family);
  big_lock(t, XN_ST_HOLD_OTHER);
  reap(t);
  uint32_t tid = 0, sid = 0, h = 0, st = 0;
  uint8_t stale = 0;
  uint32_t rc = xn_coh_join(t->ra, &lay, (uint8_t)(writable != 0), &tid, &sid, &h, &st, &stale);
  big_unlock(t);
  if (xnrecOn()) {
    XnrecJoin r = {va, tid, h, st, (uint8_t)(writable != 0), stale, (uint8_t)rc, 0};
    xnrecEmit(XNREC_TWIN_JOIN, &r, sizeof r);
  }
  if (rc != 0) return (TexErr)rc;
  *out = tid;
  if (out_handle) *out_handle = h;
  if (out_stencil) *out_stencil = st;
  if (stale) {
    current(t, sid, 0, 2 /* PartState::Cpu */);
    xn_coh_unpin_stor(t->ra, sid);
  }
  return TEX_OK;
}

void texRevive(Tex *t, TexId id) {
  if (!t || !id) return;
  big_lock(t, XN_ST_HOLD_OTHER);
  uint32_t sid = xn_coh_revive_prepare(t->ra, id);
  big_unlock(t);
  if (sid) {
    current(t, sid, 0, 2 /* PartState::Cpu */);
    xn_coh_unpin_stor(t->ra, sid);
  }
}

static TexErr tex_add_impl(Tex *t, const TexDesc *d, uint64_t va, uint32_t *io_handle, uint32_t *io_stencil,
                           int writable, int try_join, uint32_t add_flags, TexId *out) {
  TexAll a; TexFormat f; char why[96];
  *out = 0;
  if (!io_handle) return TEX_E_DESC;
  const uint32_t exec_handle = *io_handle;
  const uint32_t exec_stencil = io_stencil ? *io_stencil : 0u;
  TexErr err = texAll(d, &a, why);
  if (!err) err = texFormat(d->format, &f, why);
  if (err) return err;
  if (d->samples > 1) return TEX_REFUSED;
  if (va % 256 || va < MEM_LO || va > MEM_HI || a.bytes > MEM_HI - va) return TEX_E_DESC;
  const uint8_t family = texBits(d->format).family;
  XnCohLayout lay;
  fill_coh_layout(&lay, d, &a, va, family);
  const uint64_t first = va & ~(MEM_PAGE - 1);
  const uint32_t nslots = (uint32_t)((va + a.bytes - first + MEM_PAGE - 1) / MEM_PAGE);
  uint32_t pstack[64];
  uint32_t *pages = nslots <= 64 ? pstack : malloc(nslots * sizeof(uint32_t));
  if (!pages) return TEX_E_FULL;

  big_lock(t, XN_ST_HOLD_OTHER);
  reap(t);
  if (try_join) {
    uint32_t jtid = 0, jsid = 0, jh = 0, jst = 0;
    uint8_t jstale = 0;
    uint32_t jrc = xn_coh_join(t->ra, &lay, (uint8_t)(writable != 0), &jtid, &jsid, &jh, &jst, &jstale);
    if (jrc == 0) {
      big_unlock(t);
      if (pages != pstack) free(pages);
      if (xnrecOn()) {
        XnrecJoin r = {va, jtid, jh, jst, (uint8_t)(writable != 0), jstale, 0, 0};
        xnrecEmit(XNREC_TWIN_JOIN, &r, sizeof r);
      }
      *io_handle = jh;
      if (io_stencil) *io_stencil = jst;
      *out = jtid;
      if (jstale) {
        current(t, jsid, 0, 2 /* PartState::Cpu */);
        xn_coh_unpin_stor(t->ra, jsid);
      }
      return TEX_OK;
    }
    if (jrc == TEX_E_FULL) {
      big_unlock(t);
      if (pages != pstack) free(pages);
      return TEX_E_FULL;
    }
  }
  for (uint32_t i = 0; i < nslots; i++) pages[i] = memGpuPageAt(t->mem, first + (uint64_t)i * MEM_PAGE);
  uint32_t tid = 0, sid = 0;
  uint8_t fresh = 0;
  const uint8_t sl = (add_flags & TEX_ADD_SHARED_LINEAR) ? 1u : 0u;
  uint32_t rc = xn_coh_add_ex(t->ra, &lay, (const XnCohTexAll *)&a, exec_handle, exec_stencil,
                              (uint8_t)(writable != 0), pages, nslots, sl, &tid, &sid, &fresh);
  if (rc == 0 && sl) SL_ADD(t, fresh ? TEX_SL_ADD_SL : TEX_SL_ADD_JOINED, 1);
  if (rc == 0 && (exec_handle || exec_stencil)) {
    if (tid >= t->tid_handle_cap) {
      const uint32_t old_cap = t->tid_handle_cap;
      t->tid_handle = grow(t->tid_handle, &t->tid_handle_cap, tid + 1u, sizeof *t->tid_handle);
      memset(t->tid_handle + old_cap, 0, (size_t)(t->tid_handle_cap - old_cap) * sizeof *t->tid_handle);
    }
    t->tid_handle[tid] = exec_handle;
    int is_readd = 0;
    if (fresh) {
      // Consume Coherence's authoritative readd counter (computed under exact Rust readd_key
      // only when a storage was genuinely removed and a fresh matching storage is added).
      uint64_t cv[XN_COH_CONV_NSTATS] = {0};
      (void)xn_coh_conv_stats(t->ra, cv, XN_COH_CONV_NSTATS);
      is_readd = (cv[6] > t->last_coh_readd);
      t->last_coh_readd = cv[6];
    }
    pthread_mutex_lock(&t->hist_mu);
    if (exec_handle) {
      TexHistEntry *e = hist_get_or_insert_locked(t, exec_handle);
      if (e) {
        e->tid = tid;
        if (fresh) {
          e->seen_mask = 0u;
          e->ever_uploaded = 0u;
          e->was_readd_evict = is_readd ? 1u : 0u;
        }
      }
    }
    if (fresh && exec_stencil && exec_stencil != exec_handle) {
      TexHistEntry *es = hist_get_or_insert_locked(t, exec_stencil);
      if (es) {
        es->tid = tid;
        es->seen_mask = 0u;
        es->ever_uploaded = 0u;
        es->was_readd_evict = is_readd ? 1u : 0u;
      }
    }
    pthread_mutex_unlock(&t->hist_mu);
  }
  big_unlock(t);
  if (pages != pstack) free(pages);
  if (rc != 0) return (TexErr)rc;
  if (xnrecOn()) {
    XnrecTwin r = {.va = lay.va, .bytes = lay.bytes, .plane_bytes = {lay.plane_bytes[0], lay.plane_bytes[1]},
                   .meta_bytes = lay.meta_bytes[0] + lay.meta_bytes[1], .tid = tid, .handle = exec_handle,
                   .stencil = exec_stencil, .mode = lay.mode, .dim = lay.dim, .width = lay.width, .height = lay.height,
                   .depth = lay.depth, .levels = lay.levels, .slices = lay.slices, .format = lay.format,
                   .sparse_tail = UINT32_MAX, .planes = lay.planes, .nmeta = lay.nmeta, .family = lay.family,
                   .e = lay.plane0_e, .block = lay.plane0_block, .writable = (uint8_t)writable, .snapshot = 0, .fresh = fresh};
    xnrecTwin(&r);
  }

  *out = tid;
  current(t, sid, writable == 1, writable == 1 ? 3 /* Gpu */ : 2 /* Cpu */);
  xn_coh_unpin_stor(t->ra, sid);
  return TEX_OK;
}

TexErr texAdd(Tex *t, const TexDesc *d, uint64_t va, uint32_t exec_handle, uint32_t exec_stencil, int writable, TexId *out) {
  return tex_add_impl(t, d, va, &exec_handle, &exec_stencil, writable, 0, 0, out);
}

TexErr texAddOrJoin(Tex *t, const TexDesc *d, uint64_t va, uint32_t *io_handle, uint32_t *io_stencil, int writable, TexId *out) {
  return tex_add_impl(t, d, va, io_handle, io_stencil, writable, 1, 0, out);
}
TexErr texAddOrJoinEx(Tex *t, const TexDesc *d, uint64_t va, uint32_t *io_handle, uint32_t *io_stencil, int writable,
                      uint32_t flags, TexId *out) {
  return tex_add_impl(t, d, va, io_handle, io_stencil, writable, 1, flags, out);
}

void texRemove(Tex *t, TexId id, uint64_t after_ticket) {
  if (xnrecOn()) xnrecU64x2(XNREC_TWIN_REMOVE, id, after_ticket);
  big_lock(t, XN_ST_HOLD_OTHER);
  if (id < t->tid_handle_cap && t->tid_handle[id]) {
    const uint32_t old_h = t->tid_handle[id];
    t->tid_handle[id] = 0u;
    pthread_mutex_lock(&t->hist_mu);
    TexHistEntry *e = hist_find_locked(t, old_h);
    if (e && e->tid == id) e->tid = 0u;
    pthread_mutex_unlock(&t->hist_mu);
  }
  XnCohMark mbuf[64];
  XnCohMarkList mlist = {0};
  XnCohGone imm_gone = {0};
  XnCohGone gbuf[32];
  XnCohGoneList glist = {0};
  uint8_t has_dead = 0;
  xn_coh_remove(t->ra, id, after_ticket, mbuf, 64, &mlist, &imm_gone, &has_dead);
  if (mlist.count) apply_marks(t, mlist.items, mlist.count);
  xn_coh_marks_free(&mlist);
  // Purge pending conversion lists (t->mapped and t->out) and record
  // released handles in gone_set atomically under t->big BEFORE unlocking or invoking gone_fn.
  if (imm_gone.handle || imm_gone.stencil) {
    purge_pending_jobs_locked(t, imm_gone.handle, imm_gone.stencil);
  }
  if (has_dead) drain_ready_gone_locked(t, gbuf, 32, &glist);
  else sweep_all_gone_locked(t);
  big_unlock(t);
  if (imm_gone.handle || imm_gone.stencil) {
    wait_emit_quiesce(t);
    pthread_mutex_lock(&t->hist_mu);
    if (imm_gone.handle) hist_erase_locked(t, imm_gone.handle);
    if (imm_gone.stencil) hist_erase_locked(t, imm_gone.stencil);
    pthread_mutex_unlock(&t->hist_mu);
    pthread_mutex_lock(&t->cb_mu);
    void (*gone_fn)(void *, uint32_t, uint32_t, uint64_t) = t->gone;
    void *gone_ctx = t->gone_ctx;
    pthread_mutex_unlock(&t->cb_mu);
    if (xnrecOn()) {
      XnrecGone r = {imm_gone.after_ticket, imm_gone.handle, imm_gone.stencil};
      xnrecEmit(XNREC_TWIN_GONE, &r, sizeof r);
    }
    if (gone_fn) gone_fn(gone_ctx, imm_gone.handle, imm_gone.stencil, imm_gone.after_ticket);
  }
  dispatch_gone_list(t, &glist);
  xn_coh_gone_free(&glist);
}

void texRetire(Tex *t, uint64_t va, uint64_t bytes) {
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohMark mbuf[64];
  XnCohMarkList mlist = {0};
  XnCohGone gbuf[32];
  XnCohGoneList glist = {0};
  uint8_t has_dead = 0;
  xn_coh_retire(t->ra, va, bytes, mbuf, 64, &mlist, &has_dead);
  if (mlist.count) xnHuntCase(XN_HUNT_A27, va, mlist.count);   // pixels that only the GPU's copy had
  if (mlist.count) apply_marks(t, mlist.items, mlist.count);
  xn_coh_marks_free(&mlist);
  if (has_dead) drain_ready_gone_locked(t, gbuf, 32, &glist);
  else sweep_all_gone_locked(t);
  big_unlock(t);
  dispatch_gone_list(t, &glist);
  xn_coh_gone_free(&glist);
}

void texInvalidateRawRange(Tex *t, uint64_t va, uint64_t bytes) {
  if (!t || !bytes) return;
  uint64_t end = va + bytes;
  if (end < va) end = ~0ull;
  uint64_t cur = va;
  const uint64_t epoch = rb_epoch_now(t);   // after the raw writer was put (or ended)
  while (cur < end) {
    uint64_t pva = cur & ~(MEM_PAGE - 1ull);
    uint64_t next = pva + MEM_PAGE;
    uint64_t hi = (next > pva && next < end) ? next : end;
    uint32_t pg = memGpuPageAt(t->mem, pva);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, pva);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg)) {
      uint32_t lo_off = (uint32_t)(cur - pva);
      uint32_t hi_off = (uint32_t)(hi - pva);
      xn_coh_invalidate_raw_page_ep(t->ra, pg, lo_off, hi_off, epoch);
    }
    if (next <= pva || next >= end) break;
    cur = next;
  }
}

// Returns EVERY job's count and writes the first min(count, max); a caller seeing more than
// it had room for grows and calls again (gfx_raw_export.h). A count that stopped at max would silently
// drop the rest of the exports, and a raw reader would then read stale guest bytes.
uint32_t texRawUploads(Tex *t, uint64_t va, uint64_t bytes, int how, const XnCohWrote *drawn, uint32_t ndrawn, GpuConvertJob *out, uint32_t max) {
  uint32_t total = 0;
  if (!t || va + bytes < va) return 0;
  for (uint64_t at = va, end = va + bytes, n; at < end; at += n) {
    const uint64_t off = at & (MEM_PAGE - 1);
    n = MEM_PAGE - off < end - at ? MEM_PAGE - off : end - at;
    uint32_t pg = memGpuPageAt(t->mem, at - off);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, at - off);
    if (pg == MEM_NONE || !xn_coh_is_page_covered(t->ra, pg)) continue;
    const uint32_t room = out && total < max ? max - total : 0;
    total += xn_coh_raw_upload_page(t->ra, pg, (uint32_t)off, (uint32_t)(off + n), how, drawn, ndrawn, room ? (XnCohConvertJob *)(out + total) : NULL, room);
  }
  return total;
}

uint32_t texExportGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max) {
  if (!t || !bytes) return 0;
  raw_held_ran(t);
  if (!out) max = 0;
  uint64_t end = va + bytes;
  if (end < va) end = ~0ull;
  uint64_t cur = va;
  uint32_t total = 0;
  while (cur < end) {
    uint64_t pva = cur & ~(MEM_PAGE - 1ull);
    uint64_t next = pva + MEM_PAGE;
    uint64_t hi = (next > pva && next < end) ? next : end;
    uint32_t pg = memGpuPageAt(t->mem, pva);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, pva);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg)) {
      uint32_t lo_off = (uint32_t)(cur - pva);
      uint32_t hi_off = (uint32_t)(hi - pva);
      const uint32_t room = total < max ? max - total : 0;
      total += xn_coh_export_gpu_raw_page(t->ra, pg, lo_off, hi_off, room ? (XnCohConvertJob *)(out + total) : NULL, room);
    }
    if (next <= pva || next >= end) break;
    cur = next;
  }
  return total;
}

int texSurfaceNewer(Tex *t, uint64_t va, uint64_t bytes) {
  if (!t) return 0;
  for (uint64_t at = va, end = va + bytes, n; at < end; at += n) {
    const uint64_t off = at & (MEM_PAGE - 1);
    n = MEM_PAGE - off < end - at ? MEM_PAGE - off : end - at;
    const uint32_t pg = memGpuPageAt(t->mem, at - off);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg) && xn_coh_gpu_newer_in_page(t->ra, pg, (uint32_t)off, (uint32_t)(off + n))) return 1;
  }
  return 0;
}

uint32_t texSnapshotGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, XnCohRawCommitItem *out, uint32_t max) {
  if (!t || !bytes) return 0;
  if (!out) max = 0;
  uint64_t end = va + bytes;
  if (end < va) end = ~0ull;
  uint64_t cur = va;
  uint32_t total = 0;
  while (cur < end) {
    uint64_t pva = cur & ~(MEM_PAGE - 1ull);
    uint64_t next = pva + MEM_PAGE;
    uint64_t hi = (next > pva && next < end) ? next : end;
    uint32_t pg = memGpuPageAt(t->mem, pva);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, pva);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg)) {
      uint32_t lo_off = (uint32_t)(cur - pva);
      uint32_t hi_off = (uint32_t)(hi - pva);
      const uint32_t room = total < max ? max - total : 0;
      total += xn_coh_snapshot_gpu_raw_page(t->ra, pg, lo_off, hi_off, room ? (out + total) : NULL, room);
    }
    if (next <= pva || next >= end) break;
    cur = next;
  }
  return total;
}

void texCommitGpuRawItems(Tex *t, const XnCohRawCommitItem *items, uint32_t nitems) {
  if (!t || !items || !nitems) return;
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohMark mbuf[32];
  XnCohMarkList mlist = {0};
  uint32_t transitioned = xn_coh_commit_gpu_raw_items(t->ra, items, nitems, mbuf, 32, &mlist);
  if (transitioned && mlist.count) apply_marks(t, mlist.items, mlist.count);
  xn_coh_marks_free(&mlist);
  big_unlock(t);
}

void texCommitGpuRawRange(Tex *t, uint64_t va, uint64_t bytes) {
  if (!t || !bytes) return;
  uint64_t end = va + bytes;
  if (end < va) end = ~0ull;
  uint64_t cur = va;
  big_lock(t, XN_ST_HOLD_OTHER);
  while (cur < end) {
    uint64_t pva = cur & ~(MEM_PAGE - 1ull);
    uint64_t next = pva + MEM_PAGE;
    uint64_t hi = (next > pva && next < end) ? next : end;
    uint32_t pg = memGpuPageAt(t->mem, pva);
    if (pg == MEM_NONE) pg = memPageAt(t->mem, pva);
    if (pg != MEM_NONE && xn_coh_is_page_covered(t->ra, pg)) {
      uint32_t lo_off = (uint32_t)(cur - pva);
      uint32_t hi_off = (uint32_t)(hi - pva);
      XnCohMark mbuf[16];
      XnCohMarkList mlist = {0};
      uint32_t transitioned = xn_coh_commit_gpu_raw_page(t->ra, pg, lo_off, hi_off, mbuf, 16, &mlist);
      if (transitioned && mlist.count) apply_marks(t, mlist.items, mlist.count);
      xn_coh_marks_free(&mlist);
    }
    if (next <= pva || next >= end) break;
    cur = next;
  }
  big_unlock(t);
}

void texRecordGpuRawExportJobs(Tex *t, uint64_t count, uint64_t bytes) {
  if (!t || !count) return;
  xn_coh_record_raw_export_jobs(t->ra, count, bytes);
}

int texHasMappedCpu(Tex *t, TexId id) {
  return (t && id) ? (xn_coh_stor_has_mapped_cpu(t->ra, id) != 0) : 0;
}

static uint32_t demat_sweep(Tex *t, uint32_t grace_sweeps, uint32_t limit,
                            int (*demat_fn)(void *, uint32_t, int), void *demat_ctx) {
  if (!t || !demat_fn) return 0;

  uint32_t ndemat = 0;
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohDematSweepCand dbuf[256];
  XnCohDematSweepCandList dlist = {0};
  xn_coh_demat_sweep_cands(t->ra, grace_sweeps, dbuf, 256, &dlist);
  for (uint32_t k = 0; k < dlist.count && ndemat < limit; k++) {
    uint8_t flags = dlist.items[k].flags;
    if (!(flags & XN_COH_DEMAT_ROWLESS)) continue;
    uint32_t h = xn_coh_demat_check_cand_ex(t->ra, dlist.items[k].stor_id, &flags);
    if (h && demat_fn(demat_ctx, h, (int)flags)) {
      xn_coh_mark_dematerialized(t->ra, dlist.items[k].stor_id);
      conv_hist_mark_demat(t, h);
      ndemat++;
    }
  }
  xn_coh_demat_sweep_cands_free(&dlist);
  big_unlock(t);
  return ndemat;
}

uint32_t texReclaimRowless(Tex *t, uint32_t grace_sweeps,
                            int (*demat_fn)(void *, uint32_t, int), void *ctx) {
  // Bound retirements while the coherence lock is held on the present path.
  return demat_sweep(t, grace_sweeps, 32, demat_fn, ctx);
}

void texUndrawnFrame(Tex *t, uint64_t frame, XnCohUndrawn *out) { if (t) xn_coh_undrawn_frame(t->ra, frame, out); }
void texGpuWroteArea(Tex *t, TexId id, const XnCohArea *area, uint8_t tag, uint64_t stamp_epoch) { (void)texGpuWroteEnded(t, id, area, tag, stamp_epoch, UINT64_MAX); }
int texGpuWroteEnded(Tex *t, TexId id, const XnCohArea *area, uint8_t tag, uint64_t stamp_epoch, uint64_t ticket) {
  if (!t) return 1;
  big_lock(t, XN_ST_HOLD_OTHER);
  XnCohMark mbuf[64];
  XnCohMarkList mlist = {0};
  const int news = xn_coh_gpu_wrote_ended(t->ra, id, area, area ? 1 : 0, tag, stamp_epoch ? stamp_epoch : rb_epoch_now(t), ticket, mbuf, 64, &mlist);
  if (mlist.count) apply_marks(t, mlist.items, mlist.count);
  xn_coh_marks_free(&mlist);
  big_unlock(t);
  return news;
}
// See tex.h (pre_pt_remap). Items are grouped by (old page, part) so a pending CPU merge diffs against that
// part's own bytes (xn_coh_touch_readback_jobs: the merge's upload jobs come before the export of the same item).
static void premap_collect_locked(Tex *t, uint64_t va, const uint32_t *pages, uint32_t n) {
  if (!xn_coh_has_va_slots(t->ra, va, n)) return;
  for (uint32_t i = 0; i < n; i++) {
    const uint64_t at = va + (uint64_t)i * MEM_PAGE;
    if (at < MEM_LO || at >= MEM_HI) continue;
    XnCohTouchItem ibuf[64];
    XnCohTouchItemList il = {0};
    if (!xn_coh_remap_export_items(t->ra, at, pages ? pages[i] : MEM_NONE, ibuf, 64, &il) || !il.count) {
      xn_coh_touch_items_free(&il);
      continue;
    }
    uint8_t *done = calloc(il.count, 1);
    XnCohTouchItem *grp = malloc(il.count * sizeof *grp);
    if (!done || !grp) die("memory");
    for (uint32_t k = 0; k < il.count; k++) {
      if (done[k]) continue;
      const uint32_t pg = il.items[k].page, ppo = il.items[k].part_plus_one;   // remap items always carry part + 1
      if (ppo < 1u || ppo > 4u) { done[k] = 1; continue; }
      const uint32_t part = ppo - 1u;
      uint32_t ng = 0;
      for (uint32_t m = k; m < il.count; m++)
        if (!done[m] && il.items[m].page == pg && il.items[m].part_plus_one == ppo) { grp[ng++] = il.items[m]; done[m] = 1; }
      const uint8_t *base = (const uint8_t *)memPagePin(t->mem, pg);
      XnCohConvertJob jbuf[128];
      XnCohJobList jl = {0};
      xn_coh_touch_readback_jobs(t->ra, (uint8_t)part, base ? base + (size_t)part * PART : NULL, grp, ng, 1, jbuf, 128, &jl);
      if (base) memPageUnpin(t->mem, pg);
      append_jobs(&t->premap, jl.items, jl.count);
      xn_coh_jobs_free(&jl);
    }
    free(done); free(grp);
    xn_coh_touch_items_free(&il);
  }
}
uint32_t texRemapExport(Tex *t, uint64_t va, const uint32_t *pages, uint32_t n, TexJob *out, uint32_t max) {
  if (!t) return 0;
  raw_held_ran(t);
  big_lock(t, XN_ST_HOLD_OTHER);
  if (!t->premap.n) premap_collect_locked(t, va, pages, n);   // else: the rest of the previous call's jobs
  const uint32_t all = deliver(t, &t->premap, out, max, DELIVER_PIN_NONE);
  big_unlock(t);
  return all;
}
void texSetConvCoalesce(Tex *t, uint32_t widen_flags) {
  if (t) atomic_store_explicit(&t->widen_flags, bc_widen_flags(widen_flags), memory_order_relaxed);
}
void texConvNote(Tex *t, TexConvSrc src, const GpuConvertJob *jobs, uint32_t n) {
  if (!t || (unsigned)src >= TEX_CONV_NSRC || !n || !jobs) return;
  uint64_t b = 0;
  uint64_t rj[TEX_CONV_REASON_WIDEN_EXTRA] = {0};
  uint64_t rb[TEX_CONV_REASON_WIDEN_EXTRA] = {0};
  pthread_mutex_lock(&t->hist_mu);
  for (uint32_t i = 0; i < n; ) {
    const uint32_t h = jobs[i].texture;
    uint32_t j = i + 1u;
    while (j < n && jobs[j].texture == h) j++;
    uint16_t run_mips = 0u;
    for (uint32_t k = i; k < j; k++) {
      b += jobs[k].bytes;
      const uint32_t lvl = jobs[k].level < 16u ? (uint32_t)jobs[k].level : 15u;
      run_mips |= (uint16_t)(1u << lvl);
    }
    int was_uploaded = 0;
    int was_readd = 0;
    uint16_t prev_mips = 0u;
    if (h) {
      TexHistEntry *e = hist_get_or_insert_locked(t, h);
      if (e) {
        was_uploaded = e->ever_uploaded != 0u;
        was_readd = e->was_readd_evict != 0u;
        prev_mips = e->seen_mask;
        e->seen_mask |= run_mips;
        e->ever_uploaded = 1u;
        e->was_readd_evict = 0u;
      }
    }
    for (uint32_t k = i; k < j; k++) {
      const uint32_t lvl = jobs[k].level < 16u ? (uint32_t)jobs[k].level : 15u;
      const uint16_t mbit = (uint16_t)(1u << lvl);
      uint32_t reason;
      if (src == TEX_CONV_MAP) {
        reason = TEX_CONV_REASON_MAP_UPDATE;
      } else if (!was_uploaded) {
        reason = was_readd ? TEX_CONV_REASON_READD_AFTER_EVICT : TEX_CONV_REASON_FIRST_USE;
      } else if (!(prev_mips & mbit)) {
        reason = TEX_CONV_REASON_VIEW_EXPAND;
      } else {
        reason = TEX_CONV_REASON_CPU_DIRTY;
      }
      rj[reason]++;
      rb[reason] += jobs[k].bytes;
    }
    i = j;
  }
  pthread_mutex_unlock(&t->hist_mu);
  atomic_fetch_add_explicit(&t->conv_jobs[src], n, memory_order_relaxed);
  atomic_fetch_add_explicit(&t->conv_bytes[src], b, memory_order_relaxed);
  for (uint32_t r = 0; r < TEX_CONV_REASON_WIDEN_EXTRA; r++) {
    if (rj[r]) {
      atomic_fetch_add_explicit(&t->reason_jobs[r], rj[r], memory_order_relaxed);
      atomic_fetch_add_explicit(&t->reason_bytes[r], rb[r], memory_order_relaxed);
    }
  }
  xnAuditConvJobs((uint32_t)src, jobs, n);   // [AUDIT] conv_top per texture
}
void texConvStats(Tex *t, TexConvStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!t) return;
  for (uint32_t k = 0; k < TEX_CONV_NSRC; k++) {
    out->jobs[k] = atomic_load_explicit(&t->conv_jobs[k], memory_order_relaxed);
    out->bytes[k] = atomic_load_explicit(&t->conv_bytes[k], memory_order_relaxed);
  }
  for (uint32_t k = 0; k < TEX_REVIVE_NCAUSE; k++) {
    out->revive_calls[k] = atomic_load_explicit(&t->revive_calls[k], memory_order_relaxed);
    out->revive_jobs[k] = atomic_load_explicit(&t->revive_jobs[k], memory_order_relaxed);
    out->revive_bytes[k] = atomic_load_explicit(&t->revive_bytes[k], memory_order_relaxed);
  }
  for (uint32_t k = 0; k < TEX_CONV_REASON_WIDEN_EXTRA; k++) {
    out->reason_jobs[k] = atomic_load_explicit(&t->reason_jobs[k], memory_order_relaxed);
    out->reason_bytes[k] = atomic_load_explicit(&t->reason_bytes[k], memory_order_relaxed);
  }
  uint64_t v[XN_COH_CONV_NSTATS] = {0};
  (void)xn_coh_conv_stats(t->ra, v, XN_COH_CONV_NSTATS);
  out->widen_merges = v[0]; out->widen_levels = v[1]; out->widen_jobs = v[2];
  out->widen_exact_bytes = v[3]; out->widen_bytes = v[4]; out->widen_gap_refused = v[5];
  out->readd = v[6]; out->readd_bytes = v[7]; out->readd_ro = v[8];
  out->reason_jobs[TEX_CONV_REASON_WIDEN_EXTRA] = out->widen_jobs;
  out->reason_bytes[TEX_CONV_REASON_WIDEN_EXTRA] =
      (out->widen_bytes > out->widen_exact_bytes) ? (out->widen_bytes - out->widen_exact_bytes) : 0ull;
  (void)xn_coh_pt_stats(t->ra, out->pt, XN_COH_PT_NSTATS);
  _Static_assert(XN_BCX_NSTATS <= sizeof out->bcx / sizeof out->bcx[0], "TexConvStats.bcx");
  _Static_assert(XN_BCX_NSTATS == 136 && XN_BCX_MROW_JOBS == 128 && XN_BCX_MROW_REFUSED == 131 && XN_BCX_PARTIAL_VIA_MERGE == 106 && XN_BCX_BW_OVERLAP == 40 &&
                 XN_BCX_MISS_RECT == XN_BCX_MISS + XN_BCM_N && XN_BCX_MODE_RECT == XN_BCX_MODE_CNT + XN_BCX_MODE_BUCKETS &&
                 XN_BCX_EXACT_64K == 107 && XN_BCX_L_RECT == XN_BCX_L_CNT + XN_BCX_L_CLASSES &&
                 XN_BCX_L_MROW == XN_BCX_L_RECT + XN_BCX_L_CLASSES && XN_BCX_BW_VIA_EXACT == XN_BCX_L_MROW + XN_BCX_L_CLASSES &&
                 XN_BCX_BW_VIA_ROWS == 127,
                 "include/xn_ra.h XN_BCX_* must mirror tex_jobs.rs BCX_*");
  (void)xn_coh_bc_exact_stats(t->ra, out->bcx, XN_BCX_NSTATS);
}

void texSetMapWake(Tex *t, void (*wake)(void *ctx), void *ctx) {
  if (!t) return;
  pthread_mutex_lock(&t->cb_mu);
  t->map_wake = wake;
  t->map_wake_ctx = ctx;
  pthread_mutex_unlock(&t->cb_mu);
}

int texMapAcquire(Tex *t, uint64_t fence_id, const TexMapRange *ranges, uint32_t nranges) {
  if (!t || !ranges || !nranges || !fence_id) return 1;
  return xn_coh_map_fence_acquire(t->ra, fence_id, (const XnCohMapRange *)ranges, nranges) != 0 ? 1 : 0;
}

void texMapRelease(Tex *t, uint64_t fence_id) {
  if (!t) return;
  if (xn_coh_map_fence_release(t->ra, fence_id)) wake_turn_only(t);
}

void texMappedRun(Tex *t, const TexEdit *e, uint32_t n) {
  if (!t) return;
  t->run_n = t->run_at = 0;
  if (n > t->run_cap) {
    free(t->told);
    t->run_cap = n < 64u ? 64u : n;
    if (!(t->told = malloc((size_t)t->run_cap * sizeof *t->told))) die("memory");
  }
  big_lock(t, XN_ST_HOLD_OTHER);
  const int left = t->mapped.n != 0;   // jobs of the edit before: texMapped would deliver them
  for (uint32_t i = 0; i < n; i++) t->told[i] = (TexRunEdit){e[i].va, e[i].n, !left && !xn_coh_has_va_slots(t->ra, e[i].va, e[i].n)};
  big_unlock(t);
  t->run_n = n;
}
static uint32_t mapped_one(Tex *t, uint64_t va, const uint32_t *pages, uint32_t n, TexJob *out, uint32_t max);
uint32_t texMapped(Tex *t, uint64_t va, const uint32_t *pages, uint32_t n, TexJob *out, uint32_t max) {
  const TexRunEdit *r = t->run_at < t->run_n ? &t->told[t->run_at] : NULL;
  if (r && (r->va != va || r->n != n)) { t->run_n = 0; r = NULL; }   // not the edit that was told: ask as usual from here on
  if (r && r->bare) { t->run_at++; return 0; }
  const uint32_t all = mapped_one(t, va, pages, n, out, max);
  if (r && all <= max) t->run_at++;
  return all;
}
static uint32_t mapped_one(Tex *t, uint64_t va, const uint32_t *pages, uint32_t n, TexJob *out, uint32_t max) {
  pthread_mutex_lock(&t->cb_mu);
  int (*demat_fn)(void *, uint32_t, int) = t->demat;
  void *demat_ctx = t->demat_ctx;
  pthread_mutex_unlock(&t->cb_mu);

  big_lock(t, XN_ST_HOLD_OTHER);
  // Linearized under `big` with texAdd()'s memGpuPageAt() + xn_coh_add_ex():
  // either texAdd runs first (then has_va_slots sees its slots) or texMapped runs first
  // (then memGpuSubmit already wrote m->gpu[] so texAdd's memGpuPageAt sees the new page).
  const int resume = (t->mapped.n != 0);
  if (!resume && !xn_coh_has_va_slots(t->ra, va, n)) {
    big_unlock(t);
    return 0;
  }
  // Private change list flushed BEFORE any `big` unlock (prevents cross-caller
  // theft or stale StorId reuse across wait_turn).
  Changes map_ch = {0};
  uint32_t dstack[64];
  uint32_t *dcands = dstack;
  uint32_t ndcands = 0, dcap = 64;
  for (uint32_t i = 0; i < n && !resume; i++) {
    const uint64_t at = va + (uint64_t)i * MEM_PAGE;
    if (at < MEM_LO || at >= MEM_HI) continue;
    const uint32_t page = pages ? pages[i] : MEM_NONE;
    for (;;) {
      uint32_t turn = atomic_load(&t->turn);
      if (!xn_coh_mapped_va_is_busy(t->ra, at)) break;
      if (map_ch.n) {
        marks_of_changes(t, &map_ch, XN_COH_WHEN_MAP, 0, NULL);
        jobs_of_changes(t, &map_ch, &t->mapped, XN_CV_MAP);
      }
      big_unlock(t);
      wait_turn(t, turn);
      big_lock(t, XN_ST_HOLD_OTHER);
    }
    XnCohChange cbuf[16];
    XnCohChangeList clist = {0};
    XnCohMark mbuf[32];
    XnCohMarkList mlist = {0};
    uint32_t dmbuf[16];
    XnCohU32List dmlist = {0};
    xn_coh_mapped_apply_page(t->ra, at, page, (uint8_t)(demat_fn != NULL),
                             cbuf, 16, &clist, mbuf, 32, &mlist, dmbuf, 16, &dmlist);
    if (clist.count) append_changes(&map_ch, clist.items, clist.count);
    if (mlist.count) apply_marks(t, mlist.items, mlist.count);
    for (uint32_t k = 0; k < dmlist.count; k++) {
      if (ndcands == dcap) {
        uint32_t ncap = dcap * 2u;
        uint32_t *nb = (dcands == dstack) ? malloc(ncap * sizeof *nb) : realloc(dcands, ncap * sizeof *nb);
        if (!nb) break;
        if (dcands == dstack) memcpy(nb, dstack, ndcands * sizeof *nb);
        dcands = nb; dcap = ncap;
      }
      dcands[ndcands++] = dmlist.items[k];
    }
    xn_coh_changes_free(&clist);
    xn_coh_marks_free(&mlist);
    xn_coh_u32_list_free(&dmlist);
  }
  if (map_ch.n) {
    marks_of_changes(t, &map_ch, XN_COH_WHEN_MAP, 0, NULL);
    jobs_of_changes(t, &map_ch, &t->mapped, XN_CV_MAP);
  }
  free(map_ch.at);
  const uint32_t all = deliver(t, &t->mapped, out, max, DELIVER_PIN_NONE);
  if (ndcands && demat_fn) {
    for (uint32_t k = 0; k < ndcands; k++) {
      uint8_t flags = XN_COH_DEMAT_ROWLESS;
      uint32_t h = xn_coh_demat_check_cand_ex(t->ra, dcands[k], &flags);
      if (h && demat_fn(demat_ctx, h, (int)flags)) {
        xn_coh_mark_dematerialized(t->ra, dcands[k]);
        conv_hist_mark_demat(t, h);
      }
    }
  }
  big_unlock(t);
  if (dcands != dstack) free(dcands);
  sl_process_detached(t);     // a remapped SharedLinear storage gets its private exec texture
  return all;
}

void texActivate(Tex *t, TexId id) {
  uint8_t wr = 0;
  uint32_t sid = xn_coh_activate_prepare(t->ra, id, &wr);
  if (!sid) return;
  current(t, sid, 1, wr ? 3 /* Gpu */ : 2 /* Cpu */);
  xn_coh_unpin_stor(t->ra, sid);
}

TexId texAt(Tex *t, uint64_t va) {
  if (!t || va < MEM_LO || va >= MEM_HI) return 0;
  return xn_coh_tex_at(t->ra, va);
}

_Static_assert(sizeof(XnCohCounts) == sizeof(TexCounts), "XnCohCounts/TexCounts ABI mismatch");
_Static_assert(sizeof(XnCohBreakdown) == sizeof(TexBreakdown), "XnCohBreakdown/TexBreakdown ABI mismatch");

TexCounts texCount(Tex *t) {
  XnCohCounts c = {0};
  if (t) xn_coh_counts(t->ra, &c);
  TexCounts out;
  memcpy(&out, &c, sizeof out);
  return out;
}

void texMemStats(Tex *t, TexBreakdown *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!t) return;
  XnCohBreakdown b = {0};
  xn_coh_mem_stats(t->ra, &b);
  memcpy(out, &b, sizeof *out);
}

int texProbeVa(Tex *t, uint64_t va, TexProbeInfo *out) {
  if (!out) return 0;
  memset(out, 0, sizeof *out);
  if (!t || va < MEM_LO || va >= MEM_HI) return 0;
  XnCohProbeInfo p = {0};
  if (!xn_coh_probe_va(t->ra, va, &p)) return 0;
  out->found = p.found;
  out->stor_va = p.stor_va;
  out->bytes = p.bytes;
  out->handle = p.handle;
  out->writable = p.writable;
  out->mode = p.mode;
  out->width = p.width;
  out->height = p.height;
  out->format = p.format;
  out->nslots = p.nslots;
  out->n_cpu = p.n_cpu;
  out->n_gpu = p.n_gpu;
  out->n_both = p.n_both;
  out->n_stale = p.n_stale;
  return 1;
}

void texDestroy(Tex *t) {
  if (!t) return;
  uint32_t lbuf[64];
  XnCohU32List llist = {0};
  xn_coh_all_live_tex_ids(t->ra, lbuf, 64, &llist);
  for (uint32_t i = 0; i < llist.count; i++) texRemove(t, llist.items[i], 0);
  xn_coh_u32_list_free(&llist);
  memSetTouch(t->mem, NULL, NULL);
  XnCohRange dbuf[64];
  XnCohRangeList dlist = {0};
  xn_coh_dead_ranges(t->ra, dbuf, 64, &dlist);
  for (uint32_t i = 0; i < dlist.count; i++) texRetire(t, dlist.items[i].lo, dlist.items[i].hi);
  xn_coh_ranges_free(&dlist);
  reap(t);
  xn_ra_destroy(t->ra);
  pthread_mutex_destroy(&t->big);
  pthread_mutex_destroy(&t->window);
  pthread_mutex_destroy(&t->cb_mu);
  pthread_mutex_destroy(&t->gone_mu);
  pthread_mutex_destroy(&t->emit_mu);
  for (uint32_t i = 0; i < t->nraw_held; i++) free((void *)t->raw_held[i].later);
  free(t->raw_held);
  pthread_mutex_destroy(&t->raw_mu);
  pthread_mutex_destroy(&t->hist_mu);
  pthread_cond_destroy(&t->emit_cv);
  free(t->gone_set);
  pthread_cond_destroy(&t->opened);
  free(t->out.at);
  free(t->mapped.at);
  free(t->told);
  free(t->premap.at);
  free(t->changes.at);
  free(t->hist_tab);
  free(t->tid_handle);
  free(t);
}

// Read-only twin registry snapshot for the capture twin placement record
#include "tex_twins.h"
int texTwinInfoH(void *tex, uint32_t tid, uint32_t handle, XnCohTwinInfo *out, uint32_t *flags) {
  Tex *t = (Tex *)tex;
  uint32_t fl = 0;
  const int r = t && out ? xn_coh_twin_info_h(t->ra, tid, handle, out, &fl) : 0;
  if (flags) *flags = fl | (r ? 0u : (uint32_t)TEX_HS_GONE);
  return r;
}

uint32_t texCaptureTwins(void *tex, XnCohTwinInfo **out) {
  if (out) *out = NULL;
  Tex *t = (Tex *)tex;
  if (!t || !out) return 0;
  for (int tries = 0; tries < 4; tries++) {
    uint32_t n = xn_coh_twin_infos(t->ra, NULL, 0);
    if (!n) return 0;
    uint32_t cap = n + 64u;
    XnCohTwinInfo *buf = malloc((size_t)cap * sizeof *buf);
    if (!buf) return 0;
    uint32_t got = xn_coh_twin_infos(t->ra, buf, cap);
    if (got <= cap) {
      *out = buf;
      return got;
    }
    free(buf);
  }
  return 0;
}

// [LIN_ELIG] exact linear eligibility of every fault-readback storage (tex.h texLinEligReport).
// Diagnostics only: never a coherence decision, no wait. A call's category is that of the storage furthest from a
// zero-copy binding (ok < discontig < cross_extent < other_rej < tiled_mode < unresolved): a readback is removable only
// when every storage it covers is bindable. Per storage, ms_share = the call's ms / its distinct storages.
enum { LIN_CAT_OK, LIN_CAT_DISCONTIG, LIN_CAT_CROSS, LIN_CAT_OTHER, LIN_CAT_TILED, LIN_CAT_UNRES, LIN_CAT_N };
static const char *const lin_cat_name[LIN_CAT_N] = {"linear_binding_ok", "linear_discontig", "linear_cross_extent",
                                                    "linear_other_rej", "tiled_mode", "unresolved"};
enum { LIN_MEM_UNPROBED = MEM_LIN_REJ_COUNT, LIN_MEM_N = MEM_LIN_REJ_COUNT + 1, LIN_VA_CAP = 8192, LIN_REC_CAP = 64 };
static _Atomic uint32_t g_lin_align[256];   // by Metal pixel format; 0 unknown
static _Atomic(TexLinProbeFn) g_lin_probe;
static void *_Atomic g_lin_probe_ctx;
typedef struct {
  uint64_t va, bytes, lin_bytes, offset, ns, ns_share, calls;
  uint32_t fmt, dim, w, h, depth, mips, slices, mode, eq, pitch, cat, tex_rej, mem_rej, extent, first_page, page_count;
  uint64_t own, nbr, unk;
  uint8_t used, align_assumed;
} LinVa;
static struct {
  pthread_mutex_t mu;
  uint64_t call_n[LIN_CAT_N], call_ns[LIN_CAT_N], stor_n[LIN_CAT_N], stor_ns_share[LIN_CAT_N];
  uint64_t tex_rej[TEX_LIN_REJ_COUNT], mem_rej[LIN_MEM_N], own, nbr, unk, align_assumed, items, stors, max_stors;
  uint64_t rec_dropped, va_dropped, va_used;
  LinVa va[LIN_VA_CAP];
} g_lin = {.mu = PTHREAD_MUTEX_INITIALIZER};
int texLinEligOn(void) { return g_xn_rb_diag_on; }
void texLinEligSetAlign(uint32_t metal, uint32_t align) { if (metal < 256) atomic_store(&g_lin_align[metal], align); }
uint32_t texLinEligAlign(uint32_t metal) { return metal < 256 ? atomic_load(&g_lin_align[metal]) : 0; }
void texLinEligSetProbe(TexLinProbeFn fn, void *ctx) { atomic_store(&g_lin_probe_ctx, ctx); atomic_store(&g_lin_probe, fn); }
typedef struct { LinVa v; uint32_t stor_id; } LinRec;
static uint32_t lin_category(uint32_t tex_rej, uint32_t mem_rej) {
  if (tex_rej == TEX_LIN_REJ_MODE) return LIN_CAT_TILED;
  if (tex_rej != TEX_LIN_OK) return LIN_CAT_OTHER;
  return mem_rej == MEM_LIN_OK ? LIN_CAT_OK : mem_rej == MEM_LIN_REJ_DISCONTIG ? LIN_CAT_DISCONTIG
       : mem_rej == MEM_LIN_REJ_CROSS_EXTENT ? LIN_CAT_CROSS : LIN_CAT_OTHER;
}
// One storage: its layout's verdict and its placement's (rec->v.stor ok; else unresolved).
static void lin_classify(const XnCohStorDiag *d, LinVa *v) {
  memset(v, 0, sizeof *v);
  v->va = d->va; v->bytes = d->bytes; v->fmt = d->format; v->dim = d->dim; v->w = d->width; v->h = d->height;
  v->depth = d->depth; v->mips = d->levels; v->slices = d->slices; v->mode = d->mode; v->eq = 0xffffffffu;
  const TexDesc desc = {.format = d->format, .dimension = d->dim, .width = d->width, .height = d->height,
                        .depth = d->depth, .levels = d->levels, .slices = d->slices, .samples = 1, .mode = d->mode};
  TexLayout l; TexAll a; TexSub s;
  uint32_t tr = TEX_LIN_REJ_DESC;
  if (d->mode == TEX_MODE_NONE) tr = TEX_LIN_REJ_MODE;
  else if (texLayout(&desc, &l, NULL) == TEX_OK && texAll(&desc, &a, NULL) == TEX_OK) {
    v->eq = a.plane[0].eq;
    if (texSub(&desc, &l, 0, 0, &s) == TEX_OK) v->pitch = s.row_pitch;
    uint32_t metal = 0;
    (void)texLinFormatOk(d->format, &metal);
    uint32_t align = texLinEligAlign(metal);
    if (!align) { align = 256; v->align_assumed = 1; }
    uint64_t pitch = 0, bytes = 0;
    (void)texLinearElig(&desc, &l, d->va, align, &pitch, &bytes, &tr);
    if (pitch) v->pitch = (uint32_t)pitch;
    v->lin_bytes = bytes;
  }
  v->tex_rej = tr;
  v->mem_rej = LIN_MEM_UNPROBED;
  const TexLinProbeFn probe = atomic_load(&g_lin_probe);
  if (probe) {
    uint32_t ext = 0, fp = 0, pc = 0; uint64_t off = 0;
    v->mem_rej = probe(atomic_load(&g_lin_probe_ctx), d->va, v->lin_bytes ? v->lin_bytes : d->bytes, &ext, &fp, &pc, &off);
    if (v->mem_rej > MEM_LIN_REJ_COUNT) v->mem_rej = MEM_LIN_REJ_COUNT;   // unknown: counted as unprobed
    v->extent = ext; v->first_page = fp; v->page_count = pc; v->offset = off;
  }
  v->cat = lin_category(tr, v->mem_rej);
}
static pthread_mutex_t g_rb_slow_attr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_rb_slow_attr_vas[16];
static void rb_slow_attr_note(Tex *t, uint64_t ns, uint64_t fva, uint32_t fbytes, uint32_t access, int allow_by_hand,
                              const XnCohTouchItem *items, uint32_t nitems) {
  for (uint32_t k = 0; k < nitems; k++) {
    if (atomic_load_explicit(&g_rb_slow_attr_count, memory_order_acquire) >= 16u) return;
    XnCohStorDiag d;
    const int ok = xn_coh_stor_diag(t->ra, items[k].stor_id, &d);
    const uint64_t stor_va = ok ? d.va : items[k].stor_va;
    uint32_t slot = 0;
    pthread_mutex_lock(&g_rb_slow_attr_mu);
    const uint32_t n = atomic_load_explicit(&g_rb_slow_attr_count, memory_order_relaxed);
    int seen = 0;
    for (uint32_t i = 0; i < n; i++) {
      if (g_rb_slow_attr_vas[i] == stor_va) { seen = 1; break; }
    }
    if (!seen && n < 16u) {
      g_rb_slow_attr_vas[n] = stor_va;
      slot = n + 1u;
      atomic_store_explicit(&g_rb_slow_attr_count, slot, memory_order_release);
    }
    pthread_mutex_unlock(&g_rb_slow_attr_mu);
    if (!slot) continue;
    uint64_t stor_bytes = 0;
    uint32_t dim = 0, mode = 0, fmt = 0, w = 0, h = 0, depth = 0, mips = 0, slices = 0;
    uint32_t tex_rej = TEX_LIN_REJ_DESC, mem_rej = LIN_MEM_UNPROBED;
    if (ok) {
      LinVa v;
      lin_classify(&d, &v);
      stor_bytes = d.bytes; dim = d.dim; mode = d.mode; fmt = d.format;
      w = d.width; h = d.height; depth = d.depth; mips = d.levels; slices = d.slices;
      tex_rej = v.tex_rej; mem_rej = v.mem_rej;
    }
    const uint32_t overlap =
        (fbytes > 0 && fva > 0 && stor_bytes > 0 && fva < stor_va + stor_bytes && stor_va < fva + (uint64_t)fbytes) ? 1u : 0u;
    fprintf(stderr,
            "[RB_SLOW_ATTR #%u/16] dt=%.1fms fva=0x%llx fbytes=%u acc=%u by_hand=%u "
            "stor=0x%llx+%llu dim=%u mode=%u fmt=%u %ux%ux%u mips=%u slices=%u overlap=%u sl_rej=(tex=%u,mem=%u)\n",
            slot, (double)ns / 1e6, (unsigned long long)fva, fbytes, access, allow_by_hand ? 1u : 0u,
            (unsigned long long)stor_va, (unsigned long long)stor_bytes, dim, mode, fmt, w, h, depth, mips, slices,
            overlap, tex_rej, mem_rej);
  }
}
static LinVa *lin_va_slot(const LinVa *k) { // g_lin.mu held; NULL when full
  uint64_t h = (k->va ^ (uint64_t)k->fmt << 40 ^ (uint64_t)k->w << 20 ^ k->h ^ (uint64_t)k->mode << 56) * 0x9e3779b97f4a7c15ull;
  for (uint32_t i = 0; i < LIN_VA_CAP; i++) {
    LinVa *e = &g_lin.va[((h >> 51) + i) & (LIN_VA_CAP - 1)];
    if (!e->used) { *e = *k; e->used = 1; e->calls = 0; e->ns = e->ns_share = e->own = e->nbr = e->unk = 0; g_lin.va_used++; return e; }
    if (e->va == k->va && e->fmt == k->fmt && e->w == k->w && e->h == k->h && e->mode == k->mode && e->dim == k->dim) return e;
  }
  return NULL;
}
static void lin_diag_note(Tex *t, uint64_t ns, uint64_t fva, uint32_t fbytes, const XnCohTouchItem *items,
                          uint32_t nitems) {
  LinRec rec[LIN_REC_CAP];
  uint32_t n = 0, dropped = 0;
  for (uint32_t k = 0; k < nitems; k++) {
    uint32_t j = 0;
    while (j < n && rec[j].stor_id != items[k].stor_id) j++;
    if (j < n) continue;
    if (n == LIN_REC_CAP) { dropped++; continue; }
    rec[n].stor_id = items[k].stor_id;
    XnCohStorDiag d;
    if (xn_coh_stor_diag(t->ra, items[k].stor_id, &d)) lin_classify(&d, &rec[n].v);
    else { memset(&rec[n].v, 0, sizeof rec[n].v); rec[n].v.va = items[k].stor_va; rec[n].v.cat = LIN_CAT_UNRES;
           rec[n].v.tex_rej = TEX_LIN_REJ_DESC; rec[n].v.mem_rej = LIN_MEM_UNPROBED; rec[n].v.eq = 0xffffffffu; }
    n++;
  }
  uint32_t call_cat = LIN_CAT_OK;
  for (uint32_t j = 0; j < n; j++) if (rec[j].v.cat > call_cat) call_cat = rec[j].v.cat;
  if (!n) call_cat = LIN_CAT_UNRES;
  const uint64_t share = n ? ns / n : 0;
  pthread_mutex_lock(&g_lin.mu);
  g_lin.call_n[call_cat]++; g_lin.call_ns[call_cat] += ns;
  g_lin.items += nitems; g_lin.stors += n; g_lin.rec_dropped += dropped;
  if (n > g_lin.max_stors) g_lin.max_stors = n;
  for (uint32_t j = 0; j < n; j++) {
    LinVa *v = &rec[j].v;
    g_lin.stor_n[v->cat]++; g_lin.stor_ns_share[v->cat] += share;
    if (v->tex_rej < TEX_LIN_REJ_COUNT) g_lin.tex_rej[v->tex_rej]++;
    if (v->mem_rej < LIN_MEM_N) g_lin.mem_rej[v->mem_rej]++;
    g_lin.align_assumed += v->align_assumed;
    // The triggering access on the storage's own bytes, or beside them (a neighbour in the same 16 KiB part).
    const int unk = !fbytes || !fva, own = !unk && fva < v->va + v->bytes && v->va < fva + fbytes;
    if (unk) g_lin.unk++; else if (own) g_lin.own++; else g_lin.nbr++;
    LinVa *e = lin_va_slot(v);
    if (!e) { g_lin.va_dropped++; continue; }
    e->calls++; e->ns += ns; e->ns_share += share;
    if (unk) e->unk++; else if (own) e->own++; else e->nbr++;
    // The latest verdict and placement (a surface can move or change its pages).
    e->cat = v->cat; e->tex_rej = v->tex_rej; e->mem_rej = v->mem_rej; e->extent = v->extent; e->first_page = v->first_page;
    e->page_count = v->page_count; e->offset = v->offset; e->pitch = v->pitch; e->lin_bytes = v->lin_bytes;
    e->align_assumed |= v->align_assumed;
  }
  pthread_mutex_unlock(&g_lin.mu);
}
static const char *lin_mem_name(uint32_t r) { return r == LIN_MEM_UNPROBED ? "unprobed" : memLinReasonName(r); }
static int lin_by_ns(const void *a, const void *b) {
  const LinVa *x = *(const LinVa *const *)a, *y = *(const LinVa *const *)b;
  return x->ns != y->ns ? (x->ns < y->ns) - (x->ns > y->ns) : (x->va > y->va) - (x->va < y->va);
}
void texLinEligReport(const char *why) {
  static _Atomic int done;
  if (!texLinEligOn() || atomic_exchange(&done, 1)) return;
  if (!why) why = "exit";
  // A crash may have stopped a thread inside lin_diag_note: wait for the lock at most ~200 ms, then say so.
  int locked = 0;
  for (int i = 0; i < 200 && !(locked = pthread_mutex_trylock(&g_lin.mu) == 0); i++) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
  if (!locked) { fprintf(stderr, "[LIN_ELIG_SUM] %s: telemetry lock busy, summary skipped\n", why); return; }
  uint64_t calls = 0, ns = 0;
  for (int c = 0; c < LIN_CAT_N; c++) { calls += g_lin.call_n[c]; ns += g_lin.call_ns[c]; }
  fprintf(stderr, "[LIN_ELIG_SUM] %s: calls=%llu ms=%.3f storages=%llu items=%llu max_storages_per_call=%llu "
                  "(call category = its storage furthest from a zero-copy binding)\n", why, (unsigned long long)calls,
          (double)ns / 1e6, (unsigned long long)g_lin.stors, (unsigned long long)g_lin.items, (unsigned long long)g_lin.max_stors);
  {
    char line[1024]; int at = snprintf(line, sizeof line, "[LIN_ELIG_SUM] %s sync calls:", why);
    for (int c = 0; c < LIN_CAT_N && at > 0 && (size_t)at < sizeof line; c++)
      at += snprintf(line + at, sizeof line - (size_t)at, " %s=%llu/%.3fms", lin_cat_name[c],
                     (unsigned long long)g_lin.call_n[c], (double)g_lin.call_ns[c] / 1e6);
    fprintf(stderr, "%s\n", line);
  }
  {
    char line[1024]; int at = snprintf(line, sizeof line, "[LIN_ELIG_SUM] %s storages (ms_share):", why);
    for (int c = 0; c < LIN_CAT_N && at > 0 && (size_t)at < sizeof line; c++)
      at += snprintf(line + at, sizeof line - (size_t)at, " %s=%llu/%.3fms", lin_cat_name[c],
                     (unsigned long long)g_lin.stor_n[c], (double)g_lin.stor_ns_share[c] / 1e6);
    fprintf(stderr, "%s\n", line);
  }
  {
    char line[1024]; int at = snprintf(line, sizeof line, "[LIN_ELIG_SUM] %s tex_rej:", why);
    for (uint32_t r = 0; r < TEX_LIN_REJ_COUNT && at > 0 && (size_t)at < sizeof line; r++)
      at += snprintf(line + at, sizeof line - (size_t)at, " %s=%llu", texLinReasonName(r), (unsigned long long)g_lin.tex_rej[r]);
    if (at > 0 && (size_t)at < sizeof line) at += snprintf(line + at, sizeof line - (size_t)at, " | mem:");
    for (uint32_t r = 0; r < LIN_MEM_N && at > 0 && (size_t)at < sizeof line; r++)
      at += snprintf(line + at, sizeof line - (size_t)at, " %s=%llu", lin_mem_name(r), (unsigned long long)g_lin.mem_rej[r]);
    fprintf(stderr, "%s\n", line);
  }
  fprintf(stderr, "[LIN_ELIG_SUM] %s access: own=%llu neighbour=%llu unknown=%llu | align_assumed=%llu probe=%s | "
                  "va_entries=%llu va_dropped=%llu rec_dropped=%llu (all 0 dropped = complete coverage)\n",
          why, (unsigned long long)g_lin.own, (unsigned long long)g_lin.nbr, (unsigned long long)g_lin.unk,
          (unsigned long long)g_lin.align_assumed, atomic_load(&g_lin_probe) ? "mem" : "none",
          (unsigned long long)g_lin.va_used, (unsigned long long)g_lin.va_dropped, (unsigned long long)g_lin.rec_dropped);
  const LinVa **list = g_lin.va_used ? malloc((size_t)g_lin.va_used * sizeof *list) : NULL;
  uint32_t m = 0;
  if (list) for (uint32_t i = 0; i < LIN_VA_CAP; i++) if (g_lin.va[i].used && m < g_lin.va_used) list[m++] = &g_lin.va[i];
  if (list) qsort(list, m, sizeof *list, lin_by_ns);
  for (uint32_t i = 0; i < m; i++) {
    const LinVa *e = list[i];
    fprintf(stderr, "[LIN_ELIG_VA] va=0x%llx bytes=%llu fmt=%u dim=%u %ux%ux%u mips=%u slices=%u mode=%u eq=%u pitch=%u "
                    "lin_bytes=%llu cat=%s tex=%s mem=%s ext=%u first_page=%u pages=%u off=0x%llx sync=%llu "
                    "ms=%.3f ms_share=%.3f own=%llu nbr=%llu unk=%llu%s\n",
            (unsigned long long)e->va, (unsigned long long)e->bytes, e->fmt, e->dim, e->w, e->h, e->depth, e->mips, e->slices,
            e->mode, e->eq, e->pitch, (unsigned long long)e->lin_bytes, lin_cat_name[e->cat], texLinReasonName(e->tex_rej),
            lin_mem_name(e->mem_rej), e->extent, e->first_page, e->page_count, (unsigned long long)e->offset,
            (unsigned long long)e->calls, (double)e->ns / 1e6, (double)e->ns_share / 1e6,
            (unsigned long long)e->own, (unsigned long long)e->nbr, (unsigned long long)e->unk,
            e->align_assumed ? " align=assumed256" : "");
  }
  if (g_lin.va_used && !list) fprintf(stderr, "[LIN_ELIG_SUM] %s: per-VA list unavailable (no memory): %llu entries\n", why,
                                      (unsigned long long)g_lin.va_used);
  free(list);
  pthread_mutex_unlock(&g_lin.mu);
}
