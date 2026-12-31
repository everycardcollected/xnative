// exec_p2_sched.h: XNATIVE_P2_TIMELINE ([P2_TL] / [P2_TL_SUM]) bookkeeping and the completion watermark of present2. Pure C11, tested by
// tests/unit/test_p2_sched.c.
#ifndef XN_EXEC_P2_SCHED_H
#define XN_EXEC_P2_SCHED_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// XNATIVE_P2_TIMELINE: hw0 ticket GPU spans (union of the ticket's hw0 command buffers, CACurrentMediaTime seconds), newest last.
enum { XN_P2TL_RING = 512u, XN_P2TL_PEND = 8u, XN_P2TL_STAT_CAP = 65536u };
typedef struct { uint64_t ticket; double s, e; } XnTlIv;
typedef struct { XnTlIv iv[XN_P2TL_RING]; uint32_t head, n; double max_s; } XnTlRing;
static inline void xn_tl_ring_push(XnTlRing *r, uint64_t ticket, double s, double e) {
  if (!(e > s) || s <= 0.0) return;
  r->iv[r->head] = (XnTlIv){ticket, s, e};
  r->head = (r->head + 1u) % XN_P2TL_RING;
  if (r->n < XN_P2TL_RING) r->n++;
  if (s > r->max_s) r->max_s = s;
}
static inline int xn_tl_iv_cmp(const void *a, const void *b) {
  const XnTlIv *x = (const XnTlIv *)a, *y = (const XnTlIv *)b;
  return x->s < y->s ? -1 : x->s > y->s ? 1 : (x->ticket < y->ticket ? -1 : x->ticket > y->ticket);
}
// Seconds of [ps, pe] covered by the union of the ring's intervals (overlaps counted once); *t0 / *t1 = the smallest /
// largest ticket with a positive overlap (0 / 0 when none).
static inline double xn_tl_overlap(const XnTlRing *r, double ps, double pe, uint64_t *t0, uint64_t *t1) {
  XnTlIv c[XN_P2TL_RING];
  uint32_t m = 0;
  *t0 = 0u; *t1 = 0u;
  if (!(pe > ps)) return 0.0;
  for (uint32_t i = 0; i < r->n; i++) {
    const XnTlIv *v = &r->iv[i];
    const double a = v->s > ps ? v->s : ps, b = v->e < pe ? v->e : pe;
    if (!(b > a)) continue;
    c[m++] = (XnTlIv){v->ticket, a, b};
    if (!*t0 || v->ticket < *t0) *t0 = v->ticket;
    if (v->ticket > *t1) *t1 = v->ticket;
  }
  if (m > 1u) qsort(c, m, sizeof *c, xn_tl_iv_cmp);
  double cov = 0.0, cs = 0.0, ce = 0.0;
  for (uint32_t i = 0; i < m; i++) {
    if (i == 0 || c[i].s > ce) { cov += ce - cs; cs = c[i].s; ce = c[i].e; }
    else if (c[i].e > ce) ce = c[i].e;
  }
  if (m) cov += ce - cs;
  return cov;
}

// Running sample set: mean over every sample, median over the first XN_P2TL_STAT_CAP.
typedef struct { double *v; uint32_t n, cap; uint64_t count; double sum; } XnTlStat;
static inline void xn_tl_stat_add(XnTlStat *st, double x) {
  if (x < 0.0) return;   // absent sample (e.g. no timestamps)
  st->count++; st->sum += x;
  if (st->n == st->cap && st->cap < XN_P2TL_STAT_CAP) {
    uint32_t nc = st->cap ? st->cap * 2u : 256u;
    double *nv = (double *)realloc(st->v, (size_t)nc * sizeof *nv);
    if (nv) { st->v = nv; st->cap = nc; }
  }
  if (st->n < st->cap) st->v[st->n++] = x;
}
static inline int xn_tl_dcmp(const void *a, const void *b) {
  const double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y ? 1 : 0;
}
static inline double xn_tl_stat_median(const XnTlStat *st) {
  if (!st->n) return -1.0;
  double *t = (double *)malloc((size_t)st->n * sizeof *t);
  if (!t) return -1.0;
  memcpy(t, st->v, (size_t)st->n * sizeof *t);
  qsort(t, st->n, sizeof *t, xn_tl_dcmp);
  const double m = (st->n & 1u) ? t[st->n / 2u] : 0.5 * (t[st->n / 2u - 1u] + t[st->n / 2u]);
  free(t);
  return m;
}
static inline double xn_tl_stat_mean(const XnTlStat *st) { return st->count ? st->sum / (double)st->count : -1.0; }
static inline void xn_tl_stat_free(XnTlStat *st) { free(st->v); memset(st, 0, sizeof *st); }

// One completed P2. Durations in ms (-1 = not measured); p2_s / p2_e on the hw0 ring's clock.
typedef struct {
  uint64_t f3, frame, last_hw0, wait_hw0;
  int slot, fg;
  double p2_s, p2_e, copy_ms, fi_ms, gc_ms, cycle_ms;
} XnP2TlRec;
typedef struct {
  XnTlRing hw0;
  XnP2TlRec pend[XN_P2TL_PEND]; uint32_t npend;   // completed, overlap not final yet (oldest first)
  double last_p2_s;
  XnTlStat p2_ms, fi_ms, gc_ms, ovl_ms, cycle_ms;
  uint64_t n;
} XnP2Tl;

static inline int xn_p2tl_fmt(const XnP2TlRec *r, double ovl_ms, uint64_t t0, uint64_t t1, char *out, size_t cap) {
  return snprintf(out, cap, "[P2_TL f=%llu slot=%d fg=%d] frame=%llu last_hw0=%llu wait_hw0=%llu p2_s=%.6f p2_e=%.6f "
                  "p2_ms=%.3f copy_ms=%.3f fi_ms=%.3f gc_ms=%.3f hw0_ovl_ms=%.3f hw0_ovl_t0=%llu hw0_ovl_t1=%llu "
                  "p2_cycle_ms=%.3f sched_mode=0 delay_t=6 hw0_seen=0 hold_ms=0.000 forced_flush=0 release=none skipped=0",
                  (unsigned long long)r->f3, r->slot, r->fg, (unsigned long long)r->frame,
                  (unsigned long long)r->last_hw0, (unsigned long long)r->wait_hw0, r->p2_s, r->p2_e,
                  (r->p2_e > r->p2_s) ? (r->p2_e - r->p2_s) * 1e3 : -1.0, r->copy_ms, r->fi_ms, r->gc_ms, ovl_ms,
                  (unsigned long long)t0, (unsigned long long)t1, r->cycle_ms);
}
// Folds a finalized record into the summary (only FG P2s feed the timing medians; every record feeds the counts).
static inline void xn_p2tl_account(XnP2Tl *tl, const XnP2TlRec *r, double ovl_ms) {
  tl->n++;
  if (!r->fg) return;
  if (r->p2_e > r->p2_s) xn_tl_stat_add(&tl->p2_ms, (r->p2_e - r->p2_s) * 1e3);
  xn_tl_stat_add(&tl->fi_ms, r->fi_ms);
  xn_tl_stat_add(&tl->gc_ms, r->gc_ms);
  xn_tl_stat_add(&tl->ovl_ms, ovl_ms);
  xn_tl_stat_add(&tl->cycle_ms, r->cycle_ms);
}
// Finalizes the k oldest queued records: overlap, summary, and one [P2_TL] line each via emit (when non-NULL).
typedef void (*XnP2TlEmit)(void *ctx, const char *line);
static inline void xn_p2tl_pop(XnP2Tl *tl, uint32_t k, XnP2TlEmit emit, void *ctx) {
  if (k > tl->npend) k = tl->npend;
  for (uint32_t i = 0; i < k; i++) {
    const XnP2TlRec *r = &tl->pend[i];
    uint64_t t0 = 0, t1 = 0;
    const double ovl = xn_tl_overlap(&tl->hw0, r->p2_s, r->p2_e, &t0, &t1) * 1e3;
    xn_p2tl_account(tl, r, ovl);
    if (emit) { char line[640]; xn_p2tl_fmt(r, ovl, t0, t1, line, sizeof line); emit(ctx, line); }
  }
  memmove(tl->pend, tl->pend + k, (size_t)(tl->npend - k) * sizeof *tl->pend);
  tl->npend -= k;
}
// How many queued records (oldest first) are final: the hw0 ring holds a ticket starting at or after their end.
// hw0 completions are reported in ticket order, so every hw0 ticket overlapping such a P2 is already in the ring.
static inline uint32_t xn_p2tl_final_n(const XnP2Tl *tl) {
  uint32_t k = 0;
  while (k < tl->npend && tl->hw0.max_s >= tl->pend[k].p2_e) k++;
  return k;
}
// A P2 completed: its cycle (from the previous P2 start), queued, then every final record emitted. A queue that
// would overflow (hw0 completions stalled) finalizes its oldest record with what the ring holds.
static inline void xn_p2tl_on_p2(XnP2Tl *tl, XnP2TlRec r, XnP2TlEmit emit, void *ctx) {
  r.cycle_ms = (tl->last_p2_s > 0.0 && r.p2_s > tl->last_p2_s) ? (r.p2_s - tl->last_p2_s) * 1e3 : -1.0;
  if (r.p2_s > 0.0) tl->last_p2_s = r.p2_s;
  if (tl->npend == XN_P2TL_PEND) xn_p2tl_pop(tl, 1u, emit, ctx);
  tl->pend[tl->npend++] = r;
  xn_p2tl_pop(tl, xn_p2tl_final_n(tl), emit, ctx);
}
// An hw0 ticket completed (span [s, e]): ring push, then every final record emitted.
static inline void xn_p2tl_on_hw0(XnP2Tl *tl, uint64_t ticket, double s, double e, XnP2TlEmit emit, void *ctx) {
  xn_tl_ring_push(&tl->hw0, ticket, s, e);
  xn_p2tl_pop(tl, xn_p2tl_final_n(tl), emit, ctx);
}
static inline int xn_p2tl_sum_fmt(const XnP2Tl *tl, char *out, size_t cap) {
  return snprintf(out, cap, "[P2_TL_SUM] n=%llu sched_mode=0 delay_t=6 max_hold_ms=16 p2_ms med=%.3f mean=%.3f "
                  "fi_ms med=%.3f mean=%.3f gc_ms med=%.3f mean=%.3f hw0_ovl_ms med=%.3f mean=%.3f p2_cycle_ms med=%.3f "
                  "mean=%.3f delayed_n=0 forced_n=0 skipped_diag_n=0 by_release none=%llu delay=0 reuse=0 "
                  "timeout=0 present=0 exit=0 cpu_wait=0 abandon=0 held=0",
                  (unsigned long long)tl->n,
                  xn_tl_stat_median(&tl->p2_ms), xn_tl_stat_mean(&tl->p2_ms), xn_tl_stat_median(&tl->fi_ms),
                  xn_tl_stat_mean(&tl->fi_ms), xn_tl_stat_median(&tl->gc_ms), xn_tl_stat_mean(&tl->gc_ms),
                  xn_tl_stat_median(&tl->ovl_ms), xn_tl_stat_mean(&tl->ovl_ms), xn_tl_stat_median(&tl->cycle_ms),
                  xn_tl_stat_mean(&tl->cycle_ms), (unsigned long long)tl->n);
}
static inline void xn_p2tl_free(XnP2Tl *tl) {
  xn_tl_stat_free(&tl->p2_ms); xn_tl_stat_free(&tl->fi_ms); xn_tl_stat_free(&tl->gc_ms);
  xn_tl_stat_free(&tl->ovl_ms); xn_tl_stat_free(&tl->cycle_ms);
}

// GPU-private P2 event: completion watermark and deferred raises. Tracks P2 completion values (1, 2, 3, ...) contiguously, so
// `contiguous` never passes a P2 still in flight, even if Metal delivers MTL4CommitFeedback handlers out of order or an abandoned P2
// retires while an earlier one is still on the GPU.
// - `contiguous` is the largest `v` such that every P2 `1..v` has completed (or failed/abandoned).
// - `done_mask` bit `k` (0 <= k < 64) is 1 iff `contiguous + 1 + k` completed out of order.
// - `raise_mask` bit `k` is 1 iff `contiguous + 1 + k` was abandoned or failed and needs a GPU event raise (`p2_event_raise`) once
//   `contiguous` reaches it: never before earlier P2s finish, and raised to the new `contiguous`, so it never goes below a value already
//   signaled.
typedef struct {
  uint64_t contiguous;
  uint64_t done_mask;
  uint64_t raise_mask;
} XnP2DoneTracker;


// Records completion of P2 value `dval` (>= 1). `need_gpu_raise`: 1 for abandoned held P2 or failed P2 commit (the GPU queue may never
// execute its signalEvent), 0 for normal GPU completion (p2Queue has executed its signalEvent). Writes `*raise_to` with the value to
// raise `p2DoneEvent` to via `p2_event_raise` (0 = no raise needed now). Returns the new `contiguous` watermark.
static inline uint64_t xn_p2_done_complete(XnP2DoneTracker *tr, uint64_t dval, int need_gpu_raise,
                                           uint64_t *raise_to) {
  if (raise_to) *raise_to = 0u;
  if (!tr || !dval) return tr ? tr->contiguous : 0u;
  if (dval <= tr->contiguous) {
    if (need_gpu_raise && raise_to) *raise_to = tr->contiguous;
    return tr->contiguous;
  }
  const uint64_t delta = dval - tr->contiguous - 1u;
  if (delta < 64u) {
    const uint64_t bit = 1ull << delta;
    tr->done_mask |= bit;
    if (need_gpu_raise) tr->raise_mask |= bit;
  } else {
    // More than 64 P2s ahead of contiguous: never advance `contiguous` past uncompleted earlier work.
    if (need_gpu_raise && raise_to) *raise_to = dval;
    return tr->contiguous;
  }
  int any_raise = 0;
  while (tr->done_mask & 1ull) {
    tr->contiguous++;
    if (tr->raise_mask & 1ull) any_raise = 1;
    tr->done_mask >>= 1;
    tr->raise_mask >>= 1;
  }
  if (any_raise && raise_to) *raise_to = tr->contiguous;
  return tr->contiguous;
}

// May `[hq->queue waitForEvent:d->p2DoneEvent value:want]` be skipped? 1 only when `want == 0` or the watermark (`completed` for the
// GPU-private event, `shared_signaled` for a shared one) proves all P2 work through `want` has completed.
static inline int xn_p2_done_reached_val(uint64_t want, int is_shared, uint64_t completed, uint64_t shared_signaled) {
  if (!want) return 1;
  return (is_shared ? shared_signaled : completed) >= want ? 1 : 0;
}
#endif
