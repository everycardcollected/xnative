// ID3D12CommandQueue: submission, waiting for pipelines that are not built yet, texture coherence, labels, frame thumbnails, frame pacer.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "xn_gap_diag.h"
#include "gfx_internal.h"
#include "gfx_show_even.h"
#include "gfx_read_hold.h"
#include "xn_alarm.h"
#include "gfx_front.h"
#include "exec_dev.h"
#include "xn_mc2rec.h"
#include "xn_h.h"
#include "xn_prof.h"
#include "xn_hunt.h"
#include "xn_tm_cost.h"
#include "xn_waketrace.h"
#include "xn_audit.h"
#include "gfx_raw_export.h"
#include "xn_stream_pace.h"
#include <dispatch/dispatch.h>
#include <stdatomic.h>

// Deferred resource retirement off the render thread (defer_res)
// ExecuteCommandLists drains d->defer_res (resources the guest released inside its submit window) after its
// streams are submitted. A backlog above XN_PACE_DEFER_RES_ASYNC is handed, in order,
// to one serial background queue that runs exactly the same gfxResourceFinishDeferred per resource. Sound as the
// inline drain: it still runs strictly after this submit (texRemove / execReleaseAfterQueued take the
// arrival when they run, later = more conservative); each resource still holds the device life reference
// retireResNowOrDefer took when it deferred it (gfxLifeAdd), so the device cannot be destroyed under the worker; a
// resource that finds another submit window open re-defers itself (retireResNowOrDefer). texRemove and its locks
// (t->big, coherence, mem->lock, e->lock) are the ones every guest Release thread already takes (resDestroy).
typedef struct { uint32_t n; GfxResource *r[]; } DeferResJob;
static _Atomic uint64_t g_defer_res_stats[4];   // jobs offloaded, resources offloaded, inline drains, max backlog
static _Thread_local int g_in_defer_res_worker;
static void defer_res_job_run(void *ctx) {
  DeferResJob *job = ctx;
  g_in_defer_res_worker = 1;
  for (uint32_t i = 0; i < job->n; i++) gfxResourceFinishDeferred(job->r[i]);
  g_in_defer_res_worker = 0;
  free(job);
}
static dispatch_queue_t defer_res_queue(void) {
  static dispatch_once_t once;
  static dispatch_queue_t q;
  dispatch_once(&once, ^{
    q = dispatch_queue_create("gfx.defer_res", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  });
  return q;
}
// 1: the n resources were handed to the worker (it owns them); 0: drain them inline.
static int defer_res_offload(GfxResource *const *res, uint32_t n) {
  if (!n) return 0;
  uint64_t mx = atomic_load_explicit(&g_defer_res_stats[3], memory_order_relaxed);
  while (n > mx && !atomic_compare_exchange_weak_explicit(&g_defer_res_stats[3], &mx, n, memory_order_relaxed, memory_order_relaxed)) {}
  dispatch_queue_t q = defer_res_queue();
  DeferResJob *job = (q && n > XN_PACE_DEFER_RES_ASYNC) ? malloc(sizeof *job + (size_t)n * sizeof job->r[0]) : NULL;
  if (!job) { atomic_fetch_add_explicit(&g_defer_res_stats[2], 1u, memory_order_relaxed); return 0; }
  job->n = n;
  memcpy(job->r, res, (size_t)n * sizeof job->r[0]);
  atomic_fetch_add_explicit(&g_defer_res_stats[0], 1u, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_defer_res_stats[1], n, memory_order_relaxed);
  dispatch_async_f(q, job, defer_res_job_run);
  return 1;
}
void gfxDeferResStats(uint64_t out[4]) {
  for (int k = 0; k < 4; k++) out[k] = atomic_load_explicit(&g_defer_res_stats[k], memory_order_relaxed);
}
void gfxDeferResQuiesce(void) {
  if (g_in_defer_res_worker) return;   // guard against self-deadlock if last device life ref drops on the worker
  dispatch_queue_t q = defer_res_queue();
  if (q) dispatch_sync(q, ^{});
}

_Static_assert(sizeof(GfxPsoWaitItem) == sizeof(GfxPsoPreWaitItem),
               "GfxPsoWaitItem and GfxPsoPreWaitItem sizes must match");
_Static_assert(offsetof(GfxPsoWaitItem, pso) == offsetof(GfxPsoPreWaitItem, pso) &&
               offsetof(GfxPsoWaitItem, is_rect) == offsetof(GfxPsoPreWaitItem, is_rect) &&
               offsetof(GfxPsoWaitItem, timed_out) == offsetof(GfxPsoPreWaitItem, timed_out),
               "GfxPsoWaitItem and GfxPsoPreWaitItem field layouts must match");

// A soft miss and a failed compile are different states. Pin pending draws
// separately from the strict wait so an expired live budget can never refuse a batch.
typedef GFX_VEC(GfxPendOp) LiveBatch;

static void liveEncounterLocked(GfxDevice *d, GfxPso *p, unsigned variant, uint64_t frame) {
  if (d->live_frame != frame) {
    d->live_frame = frame;
    d->live_spent_ns = d->live_cold = d->live_waiting = 0;
    pthread_cond_broadcast(&d->pso_wait_cv);
  }
  if (p->live_seen[variant] != frame) {
    p->live_seen[variant] = frame;
    if (++d->live_cold == 5) pthread_cond_broadcast(&d->pso_wait_cv);
  }
}

void gfxLiveEncounter(GfxDevice *d, GfxPso *p, unsigned variant) {
  pthread_mutex_lock(&d->pso_wait_mu);
  liveEncounterLocked(d, p, variant, xnProf3dFrame());
  pthread_mutex_unlock(&d->pso_wait_mu);
}

// This frame's live wait cap in ns (under pso_wait_mu; 0: do not wait). Default (live_budget_ms < 0):
// 0 on every 3D frame: frame 0 is already strictly gated in liveRasterDraw/liveStippleDraw, and later cold live draws are
// safe to skip and compile on bgPwWorker for the next frame, where waiting would stall the frame by up to 48 ms.
// live_budget_ms N, tests only: N ms, at most 14 in a burst (48 = bounded wait cap in every frame; 0 = never wait).
// g_xn_unready_wait (30 ms), only with XNATIVE_SKIP_UNREADY_DRAWS=1: a pipeline that is being fetched from the
// cache takes some 10 ms, and a draw left out for that long is a hole in one picture. So the first
// picture that needs a pipeline waits for it, 30 ms at most for all of them together. One that is not there by then has to be compiled, which
// takes seconds: nothing waits for it again, and its draws are left out until it is there.
uint32_t g_xn_unready_wait = 30u;   // 0 only in tests, for what happens without this wait
static uint32_t unreadyWaitMs(const GfxDevice *d) { return d->skip_unready_draws ? g_xn_unready_wait : 0u; }
static uint64_t liveCapNsLocked(const GfxDevice *d, uint64_t frame) {
  (void)frame;
  const uint32_t once = unreadyWaitMs(d);
  if (once) return once * 1000000ull;
  if (d->live_budget_ms < 0) return 0ull;
  uint64_t n = (uint64_t)d->live_budget_ms * 1000000ull;
  return (d->live_cold > 4 && n > 14000000ull) ? 14000000ull : n;
}

static void atomicMaxU64(_Atomic uint64_t *a, uint64_t v) {
  uint64_t cur = atomic_load_explicit(a, memory_order_relaxed);
  while (v > cur && !atomic_compare_exchange_weak_explicit(a, &cur, v, memory_order_relaxed, memory_order_relaxed)) {}
}

static void releaseLiveBatch(LiveBatch *batch) {
  for (uint32_t i = 0; i < batch->n; i++) gfxLifeDrop(&batch->v[i].pso->o);
  free(batch->v);
}

// Under pso_wait_mu: nothing (more) to wait for in this draw?
static int liveOver(const GfxPendOp *op, int once) {
  const unsigned v = gfxPendVariant(op);
  return gfxVariantReady(op->pso, v) || (once && op->pso->live_gave_up >> v & 1u);
}
static void waitLiveUnlocked(GfxDevice *d, LiveBatch *batch) {
  if (!batch->n) return;
  // Also retry a saturated handoff for a closed list submitted more than once.
  for (uint32_t i = 0; i < batch->n; i++) {
    GfxPendOp *op = &batch->v[i];
    if (!gfxVariantReady(op->pso, gfxPendVariant(op)))
      (void)gfxQueueLiveVariant(d, op->pso, gfxPendVariant(op));
  }
  pthread_mutex_lock(&d->pso_wait_mu);
  uint64_t frame = xnProf3dFrame();
  for (uint32_t i = 0; i < batch->n; i++)
    liveEncounterLocked(d, batch->v[i].pso, gfxPendVariant(&batch->v[i]), frame);
  // Do not double spend if two queues arrive at once. Other submissions
  // can still take any published handles when they patch their own copy.
  // With no cap, the variants above stay queued at live priority and are encountered; skip the wait.
  const int once = unreadyWaitMs(d) != 0u;
  uint32_t first = 0;
  while (first < batch->n && liveOver(&batch->v[first], once)) first++;
  if ((!d->live_waiting && !liveCapNsLocked(d, frame)) || (once && first == batch->n)) {
    atomic_fetch_add_explicit(&d->live_wait_skipped, 1, memory_order_relaxed);
  } else if (!d->live_waiting || once) {   // once: a second queue waits beside the first, its draws would be missing too
    const int second = d->live_waiting != 0;
    d->live_waiting = 1;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint32_t i = 0;
    int all_ready = 0;
    while (d->live_frame == frame && xnProf3dFrame() == frame && !atomic_load(&d->pso_quiesced)) {
      while (i < batch->n && liveOver(&batch->v[i], once)) ++i;
      if (i == batch->n) { all_ready = 1; break; }
      uint64_t cap = liveCapNsLocked(d, frame);
      uint64_t spent = d->live_spent_ns + (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start);
      if (spent >= cap) break;
      struct timespec rel = {0, (long)(cap - spent)};
      (void)pthread_cond_timedwait_relative_np(&d->pso_wait_cv, &d->pso_wait_mu, &rel);
    }
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    atomic_fetch_add_explicit(&d->live_budget_wait_ns, elapsed, memory_order_relaxed);
    atomic_fetch_add_explicit(&d->live_wait_cnt, 1, memory_order_relaxed);
    if (all_ready) atomic_fetch_add_explicit(&d->live_wait_ready, 1, memory_order_relaxed);
    atomicMaxU64(&d->live_wait_max_ns, elapsed);
    if (once) {
      uint32_t late = 0;
      // Another queue had used up this picture's time: these have not had their turn yet and get it in the next picture.
      if (!all_ready && elapsed * 2u >= liveCapNsLocked(d, frame)) for (uint32_t k = i; k < batch->n; k++) if (!liveOver(&batch->v[k], 1)) { batch->v[k].pso->live_gave_up |= (uint8_t)(1u << gfxPendVariant(&batch->v[k])); late++; }
      static _Atomic uint32_t said;
      if (elapsed >= 1000000ull && atomic_fetch_add_explicit(&said, 1u, memory_order_relaxed) < 2000u)
        fprintf(stderr, "[UNREADY_WAIT] f3d=%llu waited %.1f ms for %u kinds of draws, %u not ready in time and left out\n", (unsigned long long)frame, elapsed * 1e-6, batch->n - first, late);
    }
    if (d->live_frame == frame && !second) {
      d->live_spent_ns += elapsed;
      d->live_waiting = 0;
    }
  }
  pthread_mutex_unlock(&d->pso_wait_mu);
  releaseLiveBatch(batch);
}

static int pendFailed(const GfxPendOp *po) {
  unsigned v = gfxPendVariant(po);
  return gfxVariantReady(po->pso, v) && !gfxVariantHandle(po->pso, v);
}

// Collect all unique unready (GfxPso*, is_rect) across lists[0..n-1] while gfxLock(d) is held,
// pinning each GfxPso via gfxLifeAdd so it stays alive across the unlocked condvar wait.
// Also detaches one-shot b->used_psos ownership into (*out_used, *out_nused) so the caller can
// stamp variant-scoped first_use_ns and drop the temporary GfxPso refs immediately AFTER unlocking
// gfxLock(d) (an in-flight GfxAlloc must not keep a GfxPso alive after its first submission).
static void collectUnreadyLocked(GfxDevice *d, uint32_t qtype, UINT n, void *const *lists,
                                 uint64_t deadline_ns, LiveBatch *live,
                                 GfxPsoWaitItem *stack_buf, uint32_t stack_cap,
                                 GfxPsoWaitItem **out_buf, uint32_t *out_n,
                                 GfxUsedPso *used_stack, uint32_t used_stack_cap,
                                 GfxUsedPso **out_used, uint32_t *out_nused) {
  GfxPsoWaitItem *buf = stack_buf;
  uint32_t cnt = 0, cap = stack_cap;
  GfxUsedPso *ubuf = used_stack;
  uint32_t ucnt = 0, ucap = used_stack_cap;
  for (UINT i = 0; i < n; i++) {
    GfxBlob *b = gfxListBlobPeek(lists[i], qtype);
    if (!b) continue;
    if (b->nused_psos) {
      GfxUsedPso *up = b->used_psos;
      uint32_t nu = b->nused_psos;
      b->used_psos = NULL;
      b->nused_psos = 0u;
      if (ucnt + nu > ucap) {
        uint32_t ncap = ucap ? ucap * 2u : 64u;
        while (ncap < ucnt + nu) ncap *= 2u;
        GfxUsedPso *nb = (ubuf == used_stack) ? malloc((size_t)ncap * sizeof *nb)
                                              : realloc(ubuf, (size_t)ncap * sizeof *nb);
        if (!nb) abort();
        if (ubuf == used_stack && ucnt) memcpy(nb, used_stack, (size_t)ucnt * sizeof *nb);
        ubuf = nb; ucap = ncap;
      }
      memcpy(ubuf + ucnt, up, (size_t)nu * sizeof *up);
      ucnt += nu;
      free(up);
    }
    if (!b->npend_ops) continue;
    GfxPso *last_pso = NULL;
    uint32_t last_rect = UINT32_MAX;
    for (uint32_t k = 0; k < b->npend_ops; k++) {
      const GfxPendOp *op = &b->pend_ops[k];
      GfxPso *p = op->pso;
      uint32_t r = gfxPendVariant(op);
      if (op->kind & GFX_PENDING_LIVE) {
        if (live && !gfxVariantReady(p, r)) {
          uint32_t j = 0;
          while (j < live->n && (live->v[j].pso != p || gfxPendVariant(&live->v[j]) != r)) ++j;
          if (j == live->n) { gfxLifeAdd(&p->o); GFX_PUSH(*live, *op); }
        }
        continue;
      }
      if (p == last_pso && r == last_rect) continue;
      last_pso = p; last_rect = r;
      if (gfxPsoItemReadyByDeadline(p, r, deadline_ns)) continue;
      int dup = 0;
      for (uint32_t u = 0; u < cnt; u++) {
        if (buf[u].pso == p && buf[u].is_rect == r) { dup = 1; break; }
      }
      if (dup) continue;
      if (cnt == cap) {
        uint32_t ncap = cap * 2u;
        GfxPsoWaitItem *nb = (buf == stack_buf) ? malloc((size_t)ncap * sizeof *nb)
                                                : realloc(buf, (size_t)ncap * sizeof *nb);
        if (!nb) abort();
        if (buf == stack_buf) memcpy(nb, stack_buf, (size_t)cnt * sizeof *nb);
        buf = nb; cap = ncap;
      }
      gfxLifeAdd(&p->o);
      buf[cnt++] = (GfxPsoWaitItem){p, r, 0u};
    }
  }
  *out_buf = buf;
  *out_n = cnt;
  *out_used = ubuf;
  *out_nused = ucnt;
}

// Stamp first_use_ns and release detached b->used_psos refs strictly OUTSIDE gfxLock(d)
// (psoDestroy acquires gfxLock(d) if this drops the last ref).
static void finishUsedPsosUnlocked(GfxDevice *d, GfxUsedPso *used, uint32_t nused,
                                   GfxUsedPso *used_stack, uint64_t use_ns, GfxPsoLogBuf *log_buf) {
  if (!nused) {
    if (used && used != used_stack) free(used);
    return;
  }
  if (!use_ns) use_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (uint32_t u = 0; u < nused; u++) {
    GfxPso *p = used[u].pso;
    uint32_t r = (used[u].is_rect && !p->rect) ? 1u : 0u;
    gfxPsoNoteFirstUseDeferred(d, p, r, use_ns, log_buf);
    gfxLifeDrop(&p->o);
  }
  if (used && used != used_stack) free(used);
}

static void releaseWaitItems(GfxPsoWaitItem *items, uint32_t nwait, GfxPsoWaitItem *stack_buf) {
  for (uint32_t k = 0; k < nwait; k++) gfxLifeDrop(&items[k].pso->o);
  if (items && items != stack_buf) free(items);
}

// Promote every awaited PSO to urgent priority and wait on bounded condvar until all reach terminal
// READY/FAILED state or the shared deadline (`start_ns + timeout_ms`) expires.
// Caller MUST hold ZERO device/queue_mu/COM locks. Caller releases pinned refs via releaseWaitItems().
// Why a PSO variant is waited for strictly (see GFX_STRICT_*; mirrors liveRasterDraw).
uint32_t gfxPsoStrictReason(const GfxPso *p) {
  if (p->compute) return GFX_STRICT_DISPATCH;
  if (!p->live_raster) return GFX_STRICT_NOT_LIVE;
  if (!p->live_raster_uav && atomic_load_explicit(&p->stores_image, memory_order_acquire)) return GFX_STRICT_STORES_IMAGE;
  if (gfxPsoIsProtectedDisplayRt(p)) return GFX_STRICT_DISPLAY_RT;
  return GFX_STRICT_QUERY;   // live class: the draw itself was strict (query draw, or 3D frame 0)
}
const char *gfxPsoStrictReasonName(uint32_t why) {
  static const char *const n[5] = {"dispatch", "display_rt", "stores_image", "query", "not_live"};
  return why < 5 ? n[why] : "?";
}
enum { GFX_STRICT_WAIT_LOG_MAX = 256, GFX_STRICT_WAIT_LOG_LO_MAX = 256 };
static _Atomic uint32_t g_strict_wait_logged_lo;   // [16, 100) ms lines printed this process
static const char *pipeOutcomeName(unsigned o) {
  static const char *const n[6] = {"unknown", "mem_hit", "wait_hit", "archive_hit", "cold", "fail"};
  return o < 6u ? n[o] : "?";
}
// Count one strict wait (reasons per item, duration buckets) and name its slowest item: every wait >= 100 ms
// (up to 256 lines) and up to 256 more in [16, 100) ms. Every non-stipple variant of a >= 16 ms wait is
// harvested (gfxPsoNoteMissed), and the line carries the variant's work key, exec key32, shader-pack stages and
// whether its pipeline came from a cache (mem / archive) or a cold compile.
// joined: unready variants a low-QoS utility job was compiling when the wait began.
// The line goes to log_buf when there is one: the caller may hold its queue's order turn, where nothing is written.
static void noteStrictWait(GfxDevice *d, const GfxPsoWaitItem *items, uint32_t nwait, uint64_t t0, uint64_t t1,
                           uint32_t joined, GfxPsoLogBuf *log_buf) {
  const uint64_t ns = t1 > t0 ? t1 - t0 : 0;
  for (uint32_t k = 0; k < nwait; k++)
    atomic_fetch_add_explicit(&d->strict_why[gfxPsoStrictReason(items[k].pso)], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&d->strict_wait_n, 1, memory_order_relaxed);
  if (ns >= 16000000ull) atomic_fetch_add_explicit(&d->strict_wait_ge16, 1, memory_order_relaxed);
  if (ns >= 100000000ull) atomic_fetch_add_explicit(&d->strict_wait_ge100, 1, memory_order_relaxed);
  if (ns >= 1000000000ull) atomic_fetch_add_explicit(&d->strict_wait_ge1000, 1, memory_order_relaxed);
  atomicMaxU64(&d->strict_wait_max_ns, ns);
  for (uint32_t k = 0; k < nwait; k++)
    if (atomic_load_explicit(&items[k].pso->kept, memory_order_relaxed)) {
      atomic_fetch_add_explicit(&d->kept_wait_n, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&d->kept_wait_ns, ns, memory_order_relaxed);
      atomicMaxU64(&d->kept_wait_max_ns, ns);
      if (ns >= 5000000ull && !log_buf) fprintf(stderr, "[KEPT_WAIT] f=%u ms=%.1f n=%u\n", (unsigned)xnProf3dFrame(), (double)ns / 1e6, nwait);
      break;
    }
  xnAuditStrictWait(ns);
  if (ns >= 16000000ull)
    for (uint32_t k = 0; k < nwait; k++)
      if (!(items[k].is_rect & VARIANT_STIPPLE)) (void)gfxPsoNoteMissed(items[k].pso, items[k].is_rect & VARIANT_RECT);
  // Waited for in play: the next start of the game makes its shader pair ahead (XNATIVE_MISSED_LIST).
  if (ns >= 8000000ull && xnProf3dFrame())
    for (uint32_t k = 0; k < nwait; k++)
      if (!items[k].pso->compute && !(items[k].is_rect & VARIANT_STIPPLE) && gfxPsoStrictReason(items[k].pso) == GFX_STRICT_NOT_LIVE) gfxMissedNote(items[k].pso, 0);
  if (ns < 16000000ull || !nwait) return;
  if (ns < 100000000ull) {
    if (atomic_fetch_add_explicit(&g_strict_wait_logged_lo, 1, memory_order_relaxed) >= GFX_STRICT_WAIT_LOG_LO_MAX) return;
  } else if (atomic_fetch_add_explicit(&d->strict_wait_logged, 1, memory_order_relaxed) >= GFX_STRICT_WAIT_LOG_MAX) {
    return;
  }
  uint32_t slow = 0;
  uint64_t slow_ns = 0;
  for (uint32_t k = 0; k < nwait; k++) {   // the variant that became ready last (stipple variants: no stamp)
    if (items[k].is_rect & VARIANT_STIPPLE) continue;
    uint64_t r = atomic_load_explicit(&items[k].pso->ready_ns[(items[k].is_rect & VARIANT_RECT) ? 1 : 0], memory_order_acquire);
    if (r > slow_ns) { slow_ns = r; slow = k; }
  }
  GfxPso *p = items[slow].pso;
  const uint32_t sv = items[slow].is_rect;
  const ExecHandle ph = gfxVariantReady(p, sv) ? gfxVariantHandle(p, sv) : 0;
  const ExecObject *po = ph ? execObject(ph) : NULL;
  const unsigned pack = po ? (po->pack_stage[0] ? 1u : 0u) | (po->pack_stage[1] ? 2u : 0u) : 0u;
  const unsigned outc = (sv & VARIANT_STIPPLE) ? 0u
      : atomic_load_explicit(&p->pipe_outcome[(sv & VARIANT_RECT) && !p->rect ? 1 : 0], memory_order_relaxed);
  static const char *const ahead_name[6] = {"no", "queued", "copy", "copy_left", "boot", "capped"};
  const unsigned ahead = atomic_load_explicit(&p->ahead, memory_order_relaxed);
  const uint64_t b0 = atomic_load_explicit(&p->build_at_ns, memory_order_relaxed);
  char line[sizeof log_buf->strict_wait];
  const int len = snprintf(line, sizeof line, "[PSO_STRICT_WAIT] f=%u ms=%.1f kind=%s nrt=%u dsv=%u dw=%u img=%u heavy_q=%u n=%u joined_lowqos=%u "
                  "work_key=%016llx key32=%08x rect=%u stipple=%u pack=%u pipe=%s "
                  "vs=%016llx ps=%016llx ahead=%s age=%.0f until_build=%.1f shaders=%.1f pipeline=%.1f\n",
          (unsigned)xnProf3dFrame(), (double)ns / 1e6, gfxPsoStrictReasonName(gfxPsoStrictReason(p)), p->nrt, p->dsv,
          p->depth_write, (unsigned)atomic_load_explicit(&p->stores_image, memory_order_relaxed),
          execPsoHeavyQueued(), nwait, joined, (unsigned long long)gfxPsoWorkKey(p, sv & VARIANT_RECT),
          po ? po->key32 : 0u, (sv & VARIANT_RECT) ? 1u : 0u, (sv & VARIANT_STIPPLE) ? 1u : 0u, pack, pipeOutcomeName(outc),
          p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[0] : 0ull, p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[1] : 0ull, ahead_name[ahead < 6u ? ahead : 0u],
          t0 > p->created_ns ? (double)(t0 - p->created_ns) / 1e6 : 0.0, b0 ? ((double)b0 - (double)t0) / 1e6 : 0.0,   // ms from the announcement to the wait, from there to the build
          atomic_load_explicit(&p->build_stage_us, memory_order_relaxed) / 1e3, atomic_load_explicit(&p->build_pipe_us, memory_order_relaxed) / 1e3);
  if (len <= 0 || (size_t)len >= sizeof line) return;
  if (!log_buf) {
    fputs(line, stderr);
  } else if (log_buf->strict_len + (uint32_t)len <= sizeof log_buf->strict_wait) {
    memcpy(log_buf->strict_wait + log_buf->strict_len, line, (size_t)len);
    log_buf->strict_len += (uint32_t)len;
  } else {
    log_buf->dropped++;
  }
}

static int waitForUnreadyUnlocked(GfxDevice *d, GfxPsoWaitItem *items, uint32_t nwait,
                                  uint64_t start_ns, uint32_t timeout_ms,
                                  const char *where, GfxPsoWaitResult *out_res,
                                  GfxPsoLogBuf *log_buf) {
  const uint64_t probe_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint64_t deadline_ns = start_ns + (uint64_t)timeout_ms * 1000000ull;
  // Before promoting, attribute the cold variants: statically strict graphics PSOs the prewarm did
  // not finish (still on the idle queue: it was too late), and variants a low-QoS utility job is compiling now.
  uint32_t joined = 0;
  for (uint32_t k = 0; k < nwait; k++) {
    GfxPso *p = items[k].pso;
    if ((items[k].is_rect & VARIANT_STIPPLE) ? gfxVariantReady(p, items[k].is_rect) : gfxPsoReady(p, items[k].is_rect))
      continue;
    if (atomic_load_explicit(&p->pw_compiling, memory_order_acquire)) {
      joined++;
      // Boost any in-flight utility worker compiling this PSO to USER_INTERACTIVE at T=0
      // before iterating/blocking on urgent-ring promotion for large batches.
      gfxBgPsoBoostUtility(p);
    }
    if (!(items[k].is_rect & VARIANT_STIPPLE) && !p->compute && gfxPsoStrictReason(p) != GFX_STRICT_QUERY) {
      atomic_fetch_add_explicit(&d->strict_cold_first_use, 1, memory_order_relaxed);
      if (p->lazy && (atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire) & GFX_PW_IDLE_CS_BIT))
        atomic_fetch_add_explicit(&d->strict_cold_idle_q, 1, memory_order_relaxed);
    }
  }
  if (joined) atomic_fetch_add_explicit(&d->strict_joined_lowqos, 1, memory_order_relaxed);
  // Promote in reverse with to_front=1 so items[0] lands at the very front of the urgent deque.
  // When a utility worker is already compiling `p` (pw_compiling != 0, holding lz->mu),
  // enqueue the safety-net demand job at the back of the urgent deque (to_front=0) so urgent
  // workers compile genuinely cold items first instead of immediately blocking on lz->mu.
  for (uint32_t k = nwait; k-- > 0;) {
    if (items[k].is_rect & VARIANT_STIPPLE) {
      // A strict wait's stipple variant goes to the front of the live queue.
      if (!gfxVariantReady(items[k].pso, items[k].is_rect)) {
        (void)gfxQueueLiveVariantFront(d, items[k].pso, items[k].is_rect);
        if (atomic_load_explicit(&items[k].pso->pw_compiling, memory_order_acquire))
          gfxBgPsoBoostUtility(items[k].pso);
      }
      continue;
    }
    if (!gfxPsoReady(items[k].pso, items[k].is_rect)) {
      const int pw_busy = atomic_load_explicit(&items[k].pso->pw_compiling, memory_order_acquire) != 0;
      int rc = gfxBgPsoPromote(d, items[k].pso, (int)items[k].is_rect, pw_busy ? 0 : 1, deadline_ns);
      // A utility / prewarm worker already compiling it (pw_compiling, holding lz->mu) is boosted in the
      // converter lock too, also when the promote above timed out or found it urgent. After the promote: a flag set
      // first would make the promote return 0 without queuing its own urgent job.
      if (pw_busy || atomic_load_explicit(&items[k].pso->pw_compiling, memory_order_acquire))
        gfxBgPsoMarkUrgent(items[k].pso, (int)items[k].is_rect);
      if (rc == -ETIMEDOUT) break; // urgent ring stayed full past deadline -> fall straight into timeout snapshot
      if (rc == -1 && !atomic_load_explicit(&d->pso_quiesced, memory_order_acquire) &&
          !gfxPsoReady(items[k].pso, items[k].is_rect)) {
        (void)gfxPsoHandle(d, items[k].pso, (int)items[k].is_rect, where);
      }
    }
  }
  const int rc = gfxPsoWaitAllDeferred(d, items, nwait, start_ns, timeout_ms, out_res, log_buf);
  noteStrictWait(d, items, nwait, probe_t0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), joined, log_buf);
  return rc;
}

static int waitItemTimedOut(const GfxPsoWaitItem *items, const GfxPsoPreWaitItem *inline_items,
                            uint32_t nitems, const GfxPso *p, uint32_t is_rect) {
  uint32_t r = is_rect;
  if (items) {
    for (uint32_t i = 0; i < nitems; i++) {
      if (items[i].pso == p && items[i].is_rect == r) return items[i].timed_out != 0u;
    }
  } else if (inline_items) {
    for (uint32_t i = 0; i < nitems; i++) {
      if ((const GfxPso *)inline_items[i].pso == p && inline_items[i].is_rect == r) {
        return inline_items[i].timed_out != 0u;
      }
    }
  }
  return 0;
}

// Scan closed command lists (under gfxLock) once all referenced PSOs are terminal to detect any
// compile failure (handle == 0) before order_turn / ExecuteCommandLists so compile-failure refusal
// produces zero synchronous stderr I/O while order_turn is held.
static uint32_t scanCompileFailuresLocked(uint32_t qtype, UINT n, void *const *lists,
                                          int allow_live_draw_drop,
                                          uint64_t *out_fail_draws, uint64_t *out_fail_disps,
                                          GfxPso **out_first_pso, uint32_t *out_first_kind,
                                          int *out_first_mesh, uint32_t *out_first_rect,
                                          uint32_t *out_first_list) {
  uint32_t fail_cnt = 0;
  uint64_t fdraws = 0, fdisps = 0;
  GfxPso *first_pso = NULL;
  uint32_t first_kind = 0, first_rect = 0, first_list = 0;
  int first_mesh = 0;
  for (UINT i = 0; i < n; i++) {
    const GfxBlob *b = gfxListBlobPeek(lists[i], qtype);
    if (!b || !b->npend_ops) continue;
    for (uint32_t k = 0; k < b->npend_ops; k++) {
      const GfxPendOp *po = &b->pend_ops[k];
      if (pendFailed(po)) {
        if (allow_live_draw_drop && !(po->kind & GFX_PENDING_DISPATCH)) continue;
        if (po->kind & GFX_PENDING_DISPATCH) fdisps++;
        else               fdraws++;
        if (!first_pso) {
          first_pso = po->pso;
          first_kind = po->kind & GFX_PENDING_DISPATCH;
          first_mesh = po->pso->mesh;
          first_rect = (po->is_rect || po->pso->rect) ? 1u : 0u;
          first_list = i;
        }
        fail_cnt++;
      }
    }
  }
  if (out_fail_draws) *out_fail_draws = fdraws;
  if (out_fail_disps) *out_fail_disps = fdisps;
  if (out_first_pso)  *out_first_pso  = first_pso;
  if (out_first_kind) *out_first_kind = first_kind;
  if (out_first_mesh) *out_first_mesh = first_mesh;
  if (out_first_rect) *out_first_rect = first_rect;
  if (out_first_list) *out_first_list = first_list;
  return fail_cnt;
}

// Refusal state for an expired wait or a failed compile: strictly scoped to the submitting queue `q`
// (other queues & keep-resident stay unaffected). Caller holds `q->submit_mu` (and `order_turn` when via bridge).
// Performs ZERO synchronous stderr I/O while recording exec/gfx fault counts synchronously BEFORE returning so
// `--stop-frame` / `frames.tsv` / `counters.json` always observe the fault before order_turn releases;
// caller invokes emitRefusePsoWaitFaults() strictly AFTER releasing order_turn / cap_v2_rwlock / submit_mu.
static void refusePsoWaitTimeoutState(GfxDevice *d, GfxQueue *q, UINT n, void *const *lists,
                                      const GfxPsoWaitItem *items, const GfxPsoPreWaitItem *inline_items,
                                      uint32_t nitems, int timed_out, int compile_failed,
                                      uint64_t wait_ns, uint32_t timeout_ms,
                                      int timed_out_compute, int timed_out_mesh,
                                      const void *timed_out_pso, uint32_t timed_out_is_rect,
                                      const void *fail_pso, uint32_t fail_cnt, uint32_t fail_kind,
                                      int fail_mesh, uint32_t fail_rect, uint32_t fail_list,
                                      const char *W,
                                      uint32_t *out_refused_ops, uint64_t *out_dropped_draws,
                                      uint64_t *out_dropped_disps) {
  uint32_t refused_ops = 0;
  uint64_t dropped_draws = 0, dropped_disps = 0;
  pthread_mutex_lock(&d->queue_mu);
  gfxLock(d);
  ExecLabel rl_s[32];
  ExecLabel *rl = rl_s;
  uint32_t nrl = 0, rcap = 32;
  for (UINT i = 0; i < n; i++) {
    const GfxBlob *b = gfxListBlobPeek(lists[i], q->desc.Type);
    if (!b) continue;
    if (compile_failed) {
      for (uint32_t k = 0; k < b->npend_ops; k++) {
        const GfxPendOp *po = &b->pend_ops[k];
        if (pendFailed(po)) {
          if (po->kind & GFX_PENDING_DISPATCH) dropped_disps++;
          else               dropped_draws++;
        }
      }
    } else {
      dropped_draws += b->s.ndraws;
      dropped_disps += b->s.ndispatches;
      for (uint32_t k = 0; k < b->npend_ops; k++) {
        const GfxPendOp *po = &b->pend_ops[k];
        if (!(po->kind & GFX_PENDING_LIVE) && waitItemTimedOut(items, inline_items, nitems, po->pso, gfxPendVariant(po))) refused_ops++;
      }
    }
    if (d->exec && b->s.ops && b->s.labels) {
      for (uint32_t k = 0; k < b->s.nops; k++) {
        if (b->s.ops[k].op != EXEC_OP_LABEL) continue;
        uint32_t at = b->s.ops[k].at;
        if (at >= b->s.nlabels || b->s.labels[at].clock) continue;
        if (nrl == rcap) {
          uint32_t nc = rcap * 2u;
          ExecLabel *nb = (rl == rl_s) ? malloc((size_t)nc * sizeof *nb) : realloc(rl, (size_t)nc * sizeof *nb);
          if (!nb) break;
          if (rl == rl_s) memcpy(nb, rl_s, (size_t)nrl * sizeof *nb);
          rl = nb; rcap = nc;
        }
        rl[nrl++] = b->s.labels[at];
      }
    }
  }
  if (!compile_failed && !refused_ops && timed_out) refused_ops = 1u;
  if (dropped_draws) atomic_fetch_add_explicit(&d->drop_failed_draw, dropped_draws, memory_order_relaxed);
  if (dropped_disps) atomic_fetch_add_explicit(&d->drop_failed_disp, dropped_disps, memory_order_relaxed);
  if (dropped_draws + dropped_disps) xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, "whole submission refused", dropped_draws + dropped_disps, "%u draws, %u dispatches", (unsigned)dropped_draws, (unsigned)dropped_disps);
  if (refused_ops) atomic_fetch_add_explicit(&d->pso_wait_timed_out_ops, refused_ops, memory_order_relaxed);
  if (d->exec) execQueueFailProducerLabels(d->exec, q->index, rl, nrl);
  if (rl != rl_s) free(rl);
  gfxUnlock(d);
  pthread_mutex_unlock(&d->queue_mu);
  // Synchronous zero-stderr fault accounting BEFORE order_turn / submit_mu releases so concurrent
  // --stop-frame / frames.tsv / counters.json immediately observe the fault.
  if (compile_failed) {
    const char *kname = fail_kind ? "CS" : (fail_mesh ? "MS" : "GFX");
    gfxFaultRecordOnly(d, W, "%s pipeline %p (rect=%u) failed to compile (%u failed ops in list %u)",
                       kname, fail_pso, fail_rect, fail_cnt, fail_list);
    if (d->exec) execFaultCountOnly(d->exec, "pso-failed");
  } else if (timed_out) {
    const char *kname = timed_out_compute ? "CS" : (timed_out_mesh ? "MS" : "GFX");
    gfxFaultRecordOnly(d, W,
                       "queue %u timed out after %llums (limit=%ums) waiting on %s pipeline %p (rect=%u, refused_ops=%u)",
                       q->index, (unsigned long long)(wait_ns / 1000000ull), timeout_ms,
                       kname, timed_out_pso, timed_out_is_rect, refused_ops);
    if (d->exec) execFaultCountOnly(d->exec, "pso-wait-timeout");
  } else {
    gfxFaultRecordOnly(d, W,
                       "queue %u pre-wait failed before submit (dropped_draws=%llu dropped_disps=%llu)",
                       q->index, (unsigned long long)dropped_draws, (unsigned long long)dropped_disps);
    if (d->exec) execFaultCountOnly(d->exec, "pso-prewait-error");
  }
  if (out_refused_ops) *out_refused_ops = refused_ops;
  if (out_dropped_draws) *out_dropped_draws = dropped_draws;
  if (out_dropped_disps) *out_dropped_disps = dropped_disps;
}

static void emitRefusePsoWaitFaults(GfxDevice *d, uint32_t q_index, int timed_out, int compile_failed,
                                    uint64_t wait_ns, uint32_t timeout_ms,
                                    int timed_out_compute, int timed_out_mesh,
                                    const void *timed_out_pso, uint32_t timed_out_is_rect,
                                    const void *fail_pso, uint32_t fail_cnt, uint32_t fail_kind,
                                    int fail_mesh, uint32_t fail_rect, uint32_t fail_list,
                                    uint32_t refused_ops, uint64_t dropped_draws,
                                    uint64_t dropped_disps, const char *W) {
  if (!d) return;
  if (compile_failed) {
    const char *kname = fail_kind ? "CS" : (fail_mesh ? "MS" : "GFX");
    fprintf(stderr, "[PSO_SUBMIT_FAIL] %s PSO %p (rect=%u list=%u failed_ops=%u) refused entire ExecuteCommandLists batch\n",
            kname, fail_pso, fail_rect, fail_list, fail_cnt);
    gfxFaultCallbackOnly(d, "pso-failed", W,
                         "%s pipeline %p (rect=%u) failed to compile (%u failed ops in list %u)",
                         kname, fail_pso, fail_rect, fail_cnt, fail_list);
    if (d->exec) {
      execFaultEmitOnly(d->exec, "pso-failed",
                        "%s pipeline %p (rect=%u) failed to compile (%u failed ops in list %u)",
                        kname, fail_pso, fail_rect, fail_cnt, fail_list);
    }
  } else if (timed_out) {
    const char *kname = timed_out_compute ? "CS" : (timed_out_mesh ? "MS" : "GFX");
    gfxFaultCallbackOnly(d, "pso-wait-timeout", W,
                         "queue %u timed out after %llums (limit=%ums) waiting on %s pipeline %p (rect=%u, refused_ops=%u)",
                         q_index, (unsigned long long)(wait_ns / 1000000ull), timeout_ms,
                         kname, timed_out_pso, timed_out_is_rect, refused_ops);
    if (d->exec) {
      execFaultEmitOnly(d->exec, "pso-wait-timeout",
                        "queue %u timed out after %llums (limit=%ums) waiting on %s pipeline %p (rect=%u, refused_ops=%u)",
                        q_index, (unsigned long long)(wait_ns / 1000000ull), timeout_ms,
                        kname, timed_out_pso, timed_out_is_rect, refused_ops);
    }
  } else {
    gfxFaultCallbackOnly(d, "pso-prewait-error", W,
                         "queue %u pre-wait failed before submit (dropped_draws=%llu dropped_disps=%llu)",
                         q_index, (unsigned long long)dropped_draws, (unsigned long long)dropped_disps);
    if (d->exec) {
      execFaultEmitOnly(d->exec, "pso-prewait-error",
                        "queue %u pre-wait failed before submit (dropped_draws=%llu dropped_disps=%llu)",
                        q_index, (unsigned long long)dropped_draws, (unsigned long long)dropped_disps);
    }
  }
}

uint64_t gfxQueueOrderReserve(void *inner_queue) {
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (!q) return 0ull;
  pthread_mutex_lock(&q->order_mu);
  uint64_t turn = q->order_next++;
  pthread_mutex_unlock(&q->order_mu);
  return turn;
}

void gfxQueueOrderWait(void *inner_queue, uint64_t turn) {
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (!q) return;
  pthread_mutex_lock(&q->order_mu);
  while (q->order_serving != turn) {
    pthread_cond_wait(&q->order_cv, &q->order_mu);
  }
  pthread_mutex_unlock(&q->order_mu);
}

int gfxQueueOrderTryAcquire(void *inner_queue, uint64_t *out_turn) {
  if (out_turn) *out_turn = 0ull;
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (!q) return 1;
  if (pthread_mutex_trylock(&q->order_mu) != 0) return 0;
  if (q->order_next != q->order_serving) {
    pthread_mutex_unlock(&q->order_mu);
    return 0;
  }
  uint64_t turn = q->order_next++;
  pthread_mutex_unlock(&q->order_mu);
  if (out_turn) *out_turn = turn;
  return 1;
}

void gfxQueueOrderRelease(void *inner_queue, uint64_t turn) {
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (!q) return;
  pthread_mutex_lock(&q->order_mu);
  if (q->order_serving == turn) {
    q->order_serving++;
    pthread_cond_broadcast(&q->order_cv);
  }
  pthread_mutex_unlock(&q->order_mu);
}

int gfxQueuePreWaitPsos(void *inner_queue, uint32_t n, void *const *inner_lists, GfxPsoPreWait *out_pw) {
  if (out_pw) memset(out_pw, 0, sizeof *out_pw);
  if (!inner_queue || !n || !inner_lists) return 1;
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (!q) return 1;
  GfxDevice *d = q->o.dev;
  uint64_t start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t timeout_ms = gfxDevicePsoWaitTimeoutMs(d);
  uint64_t deadline_ns = start_ns + (uint64_t)timeout_ms * 1000000ull;
  GfxPsoLogBuf *log_buf = out_pw ? &out_pw->logs : NULL;
  GfxPsoWaitItem wait_s[GFX_PSO_PREWAIT_INLINE_CAP], *wait = NULL;
  uint32_t nwait = 0;
  GfxUsedPso used_s[64], *used = NULL;
  uint32_t nused = 0;
  GfxPso *fail_pso = NULL;
  uint32_t fail_cnt = 0, fail_kind = 0, fail_rect = 0, fail_list = 0;
  int fail_mesh = 0;
  LiveBatch live = {0};
  gfxLock(d);
  collectUnreadyLocked(d, q->desc.Type, n, inner_lists, deadline_ns, &live,
                       wait_s, GFX_PSO_PREWAIT_INLINE_CAP, &wait, &nwait,
                       used_s, 64u, &used, &nused);
  if (!nwait) {
    fail_cnt = scanCompileFailuresLocked(q->desc.Type, n, inner_lists, d->live_pso_budget, NULL, NULL,
                                         &fail_pso, &fail_kind, &fail_mesh, &fail_rect, &fail_list);
  }
  gfxUnlock(d);
  finishUsedPsosUnlocked(d, used, nused, used_s, start_ns, log_buf);
  // Give strict work its full deadline. Execute will revisit live work.
  if (nwait) releaseLiveBatch(&live);
  else waitLiveUnlocked(d, &live);
  if (!nwait) {
    if (fail_cnt) {
      if (out_pw) {
        out_pw->compile_failed = 1;
        out_pw->fail_pso = (const void *)fail_pso;
        out_pw->fail_cnt = fail_cnt;
        out_pw->fail_kind = fail_kind;
        out_pw->fail_mesh = fail_mesh;
        out_pw->fail_rect = fail_rect;
        out_pw->fail_list = fail_list;
      }
      return 0;
    }
    return 1;
  }
  GfxPsoWaitResult wres;
  int wok = waitForUnreadyUnlocked(d, wait, nwait, start_ns, timeout_ms,
                                   "ID3D12CommandQueue::ExecuteCommandLists", &wres, log_buf);
  if (wok) {
    releaseWaitItems(wait, nwait, wait_s);
    gfxLock(d);
    fail_cnt = scanCompileFailuresLocked(q->desc.Type, n, inner_lists, d->live_pso_budget, NULL, NULL,
                                         &fail_pso, &fail_kind, &fail_mesh, &fail_rect, &fail_list);
    gfxUnlock(d);
    if (fail_cnt) {
      if (out_pw) {
        out_pw->compile_failed = 1;
        out_pw->fail_pso = (const void *)fail_pso;
        out_pw->fail_cnt = fail_cnt;
        out_pw->fail_kind = fail_kind;
        out_pw->fail_mesh = fail_mesh;
        out_pw->fail_rect = fail_rect;
        out_pw->fail_list = fail_list;
      }
      return 0;
    }
    return 1;
  }
  if (out_pw) {
    if (nwait <= GFX_PSO_PREWAIT_INLINE_CAP) {
      for (uint32_t i = 0; i < nwait; i++) {
        out_pw->items_inline[i] = (GfxPsoPreWaitItem){
          .pso = (void *)wait[i].pso,
          .is_rect = wait[i].is_rect,
          .timed_out = wait[i].timed_out,
        };
      }
      if (wait != wait_s) free(wait);
      out_pw->items_heap = NULL;
      out_pw->nitems = nwait;
    } else {
      // nwait > GFX_PSO_PREWAIT_INLINE_CAP guarantees wait was already heap-allocated by collectUnreadyLocked (zero extra malloc).
      out_pw->items_heap = (GfxPsoPreWaitItem *)wait;
      out_pw->nitems = nwait;
    }
    out_pw->timed_out = 1;
    out_pw->timeout_ms = wres.timeout_ms;
    out_pw->wait_ns = wres.wait_ns;
    out_pw->timed_out_pso = wres.timed_out_pso;
    out_pw->timed_out_compute = wres.timed_out_compute;
    out_pw->timed_out_mesh = wres.timed_out_mesh;
    out_pw->timed_out_is_rect = wres.timed_out_is_rect;
  } else {
    releaseWaitItems(wait, nwait, wait_s);
  }
  return 0;
}

static void releasePreWaitItems(GfxPsoPreWait *pw) {
  if (!pw) return;
  GfxPsoWaitItem *heap_items = pw->items_heap ? (GfxPsoWaitItem *)pw->items_heap : NULL;
  uint32_t nitems = pw->nitems;
  if (heap_items) {
    releaseWaitItems(heap_items, nitems, NULL);
    pw->items_heap = NULL;
  } else if (nitems) {
    uint32_t cap = (uint32_t)(sizeof(pw->items_inline) / sizeof(pw->items_inline[0]));
    uint32_t lim = nitems < cap ? nitems : cap;
    for (uint32_t k = 0; k < lim; k++) {
      if (pw->items_inline[k].pso) gfxLifeDrop(&((GfxPso *)pw->items_inline[k].pso)->o);
      pw->items_inline[k].pso = NULL;
    }
  }
  pw->nitems = 0u;
}

void gfxQueueRefusePreWaitTimeout(void *inner_queue, uint32_t n, void *const *inner_lists, GfxPsoPreWait *pw) {
  GfxPsoWaitItem *heap_items = (pw && pw->items_heap) ? (GfxPsoWaitItem *)pw->items_heap : NULL;
  uint32_t nitems = pw ? pw->nitems : 0u;
  GfxPsoPreWaitItem *inline_items = (pw && !heap_items && nitems) ? pw->items_inline : NULL;
  GfxQueue *q = gfxAs(inner_queue, K_QUEUE);
  if (q && pw) {
    pthread_mutex_lock(&q->submit_mu);
    refusePsoWaitTimeoutState(q->o.dev, q, n, inner_lists, heap_items, inline_items, nitems,
                              pw->timed_out, pw->compile_failed, pw->wait_ns, pw->timeout_ms,
                              pw->timed_out_compute, pw->timed_out_mesh, pw->timed_out_pso,
                              pw->timed_out_is_rect, pw->fail_pso, pw->fail_cnt, pw->fail_kind,
                              pw->fail_mesh, pw->fail_rect, pw->fail_list,
                              "ID3D12CommandQueue::ExecuteCommandLists",
                              &pw->refused_ops, &pw->dropped_draws, &pw->dropped_disps);
    pthread_mutex_unlock(&q->submit_mu);
    pw->need_refusal_fault = 1;
  }
  releasePreWaitItems(pw);
}

void gfxQueuePreWaitDiscard(GfxPsoPreWait *pw) {
  if (!pw) return;
  releasePreWaitItems(pw);
  free(pw->logs.extra);
  pw->logs.extra = NULL;
  pw->logs.extra_count = 0u;
  pw->logs.extra_cap = 0u;
  pw->logs.count = 0u;
  pw->logs.has_timeout = 0u;
  pw->logs.dropped = 0u;
  pw->need_refusal_fault = 0;
}

void gfxQueuePreWaitFlushLogs(void *inner_queue, GfxPsoPreWait *pw) {
  if (!pw) return;
  GfxQueue *q = inner_queue ? gfxAs(inner_queue, K_QUEUE) : NULL;
  GfxDevice *d = q ? q->o.dev : NULL;
  gfxPsoFlushLogBuf(d, &pw->logs);
  if (pw->need_refusal_fault && q && d) {
    emitRefusePsoWaitFaults(d, q->index, pw->timed_out, pw->compile_failed,
                            pw->wait_ns, pw->timeout_ms,
                            pw->timed_out_compute, pw->timed_out_mesh, pw->timed_out_pso,
                            pw->timed_out_is_rect, pw->fail_pso, pw->fail_cnt, pw->fail_kind,
                            pw->fail_mesh, pw->fail_rect, pw->fail_list,
                            pw->refused_ops, pw->dropped_draws, pw->dropped_disps,
                            "ID3D12CommandQueue::ExecuteCommandLists");
  }
  pw->need_refusal_fault = 0;
}

// Patch resolved pipeline handles into submission-owned copies of draws/dispatches so the recorded
// GfxBlob remains strictly immutable (safe for inline_guard PROT_READ and multi-submission reuse).
static int patchSubmitPso(GfxDevice *d, GfxSubmit *sub, const GfxBlob *b, int count_skips) {
  if (!b || !b->npend_ops) return 1;
  if (b->s.ndraws) {
    sub->p_draws = malloc(b->s.ndraws * sizeof *sub->p_draws);
    if (!sub->p_draws) return 0;
    memcpy(sub->p_draws, b->s.draws, b->s.ndraws * sizeof *sub->p_draws);
    sub->s.draws = sub->p_draws;
  }
  if (b->s.ndispatches) {
    sub->p_disp = malloc(b->s.ndispatches * sizeof *sub->p_disp);
    if (!sub->p_disp) { free(sub->p_draws); sub->p_draws = NULL; return 0; }
    memcpy(sub->p_disp, b->s.dispatches, b->s.ndispatches * sizeof *sub->p_disp);
    sub->s.dispatches = sub->p_disp;
  }
  int omitted = 0;
  for (uint32_t i = 0; i < b->npend_ops; i++) {
    const GfxPendOp *po = &b->pend_ops[i];
    unsigned v = gfxPendVariant(po);
    ExecHandle ph = gfxVariantReady(po->pso, v) ? gfxVariantHandle(po->pso, v) : 0;
    if (!ph && !(po->kind & GFX_PENDING_DISPATCH) &&
        ((po->kind & GFX_PENDING_LIVE) || (d->live_pso_budget && pendFailed(po)))) {
      omitted = 1;
      if (count_skips) {
        if (pendFailed(po)) {
          atomic_fetch_add_explicit(&d->drop_failed_draw, 1, memory_order_relaxed);
          gfxDrawLeftOut(po->pso, "draw, pipeline failed to build", 1);
          if (__builtin_expect(g_xn_audit_on, 0))   // [AUDIT] pso_drops by guest shaders
            xnAuditPsoDropSlow(po->pso->lazy ? po->pso->lazy->desc.guest_hash : NULL,
                               po->pso->mesh ? XN_AUDIT_ST_MS : XN_AUDIT_ST_GFX, (po->is_rect || po->pso->rect) ? 1u : 0u);
          if (!atomic_exchange_explicit(&po->pso->fail_drop_logged, 1, memory_order_acq_rel)) {
            fprintf(stderr, "[PSO_DRAW_DROP] skipping failed %s draw PSO %p (rect=%u) in live mode to keep queue alive\n",
                    po->pso->mesh ? "MS" : "GFX", (void *)po->pso, (po->is_rect || po->pso->rect) ? 1u : 0u);
          }
        } else {
          atomic_fetch_add_explicit(&d->live_budget_skipped, 1, memory_order_relaxed);
          gfxDrawLeftOut(po->pso, "draw, pipeline still being built", 1);
          gfxDrawSkipLog(d, po->pso, v, "building", po->idx < b->s.ndraws ? &b->s.draws[po->idx] : NULL);
          if (v & VARIANT_STIPPLE) atomic_fetch_add_explicit(&d->live_budget_stipple_skipped, 1, memory_order_relaxed);
          if (po->pso->depth_write) atomic_fetch_add_explicit(&d->async_depth_write_skipped, 1, memory_order_relaxed);
          // the live omissions that live_class_vodka would make strict
          if (!po->pso->nrt) atomic_fetch_add_explicit(&d->live_depthonly_skipped, 1, memory_order_relaxed);
          else if (!po->pso->depth_enable || !po->pso->dsv) atomic_fetch_add_explicit(&d->live_nodepth_skipped, 1, memory_order_relaxed);
          // The skipped variant goes to worklist.xnw + the auto-hint harvest (once per PSO variant), so the
          // next precompile / launch covers it.
          (void)gfxPsoNoteMissed(po->pso, v & VARIANT_RECT);
        }
      }
    }
    if (po->kind & GFX_PENDING_DISPATCH) {
      if (po->idx < sub->s.ndispatches) sub->p_disp[po->idx].pipeline = ph;
    } else {
      if (po->idx < sub->s.ndraws) sub->p_draws[po->idx].pipeline = ph;
    }
  }
  if (omitted) {
    // Preserve every pass (even an empty clear/store), op and bind index.
    // Recording appends disjoint draw ranges in pass order.
    sub->p_passes = malloc(b->s.npasses * sizeof *sub->p_passes);
    if (!sub->p_passes) { free(sub->p_draws); free(sub->p_disp); return 0; }
    uint32_t out = 0;
    for (uint32_t i = 0; i < b->s.npasses; ++i) {
      ExecPass pass = b->s.passes[i];
      uint32_t first = out;
      for (uint32_t j = 0; j < pass.draws; ++j) {
        ExecDraw *x = &sub->p_draws[pass.first_draw + j];
        if (x->pipeline) sub->p_draws[out++] = *x;
      }
      pass.first_draw = first;
      pass.draws = out - first;
      sub->p_passes[i] = pass;
    }
    sub->s.passes = sub->p_passes;
    sub->s.ndraws = out;
  }
  return 1;
}

static void destroy(GfxObj *o) {
  GfxQueue *q = (GfxQueue *)o;
  gfxLock(o->dev);
  if (o->dev->exec) execQueueReset(o->dev->exec, q->index);
  o->dev->queue_used &= ~(1u << q->index);
  gfxUnlock(o->dev);
  pthread_mutex_destroy(&q->submit_mu);
  pthread_cond_destroy(&q->order_cv);
  pthread_mutex_destroy(&q->order_mu);
  free(q);
}

static void fail_producer_stream_labels_locked(GfxDevice *d, uint32_t qidx, const ExecStream *s) {
  if (!d || !d->exec) return;
  ExecLabel sbuf[16];
  ExecLabel *arr = sbuf;
  uint32_t cnt = 0, cap = 16;
  if (s && s->ops && s->labels) {
    for (uint32_t k = 0; k < s->nops; k++) {
      if (s->ops[k].op != EXEC_OP_LABEL) continue;
      uint32_t at = s->ops[k].at;
      if (at >= s->nlabels || s->labels[at].clock) continue;
      if (cnt == cap) {
        uint32_t nc = cap * 2u;
        ExecLabel *nb = (arr == sbuf) ? malloc((size_t)nc * sizeof *nb) : realloc(arr, (size_t)nc * sizeof *nb);
        if (!nb) break;
        if (arr == sbuf) memcpy(nb, sbuf, (size_t)cnt * sizeof *nb);
        arr = nb; cap = nc;
      }
      arr[cnt++] = s->labels[at];
    }
  }
  execQueueFailProducerLabels(d->exec, qidx, arr, cnt);
  if (arr != sbuf) free(arr);
}

static void finished(ExecStream *s, void *ctx) {     // any thread; captures GPU ticket and marks done, gfxReap waits for frontier >= ticket
  (void)s;
  GfxSubmit *sub = (GfxSubmit *)ctx;
  GfxDevice *d = sub->dev;
  uint64_t t = execCount(d->exec).tickets;
  atomic_store_explicit(&sub->retire_ticket, t, memory_order_release);
  atomic_store_explicit(&sub->done, 1, memory_order_seq_cst);
  // Wake the off-thread deferred-VA flusher AFTER publishing done=1, or flush_batch could miss it.
  // Safe: finished() runs on exec's worker thread (e->busy==1), so devDestroy's execDrain cannot free d yet.
  gfxVaWakeFlusher(d);
}

// Takes ownership of `n`. Lock held.
static HRESULT submit(GfxDevice *d, GfxQueue *q, GfxSubmit *n, const char *where) {
  ExecRefusal bad[4];
  n->dev = d;
  n->s.done = finished; n->s.ctx = n;
  uint32_t k = execCheckWith(d->exec, &n->s, bad, 4);
  if (k) {
    fail_producer_stream_labels_locked(d, q->index, &n->s);
    gfxFault(d, "exec-refused", where, "op %u: %.92s (%u refusals)", bad[0].op, bad[0].what, k);
    free(n->p_passes); free(n->p_draws); free(n->p_disp); free(n->own); free(n);
    return E_FAIL;
  }
  if (n->alloc) { gfxLifeAdd(&n->alloc->o); n->alloc->inflight++; }
  n->seq = ++d->seq;
  *d->inflight_tail = n; d->inflight_tail = &n->next;
  uint64_t t = execSubmit(d->exec, q->index, &n->s);
  if (!t) {
    atomic_store(&n->done, 1); gfxReap(d);           // never ran, so it must not pin its allocator
    gfxFault(d, "exec-refused", where, "execSubmit refused the stream");
    return E_FAIL;
  }
  return S_OK;
}

// Completed write-backs and uploads give the coherence checker candidates to compare.
static void h_settle(const GpuConvertJob *jobs, uint32_t n) {
  XnH *h = xnHGlobal();
  if (!h) return;
  for (uint32_t i = 0; i < n; i++) xnHNoteSettledRange(h, jobs[i].texture, jobs[i].va, jobs[i].va + jobs[i].bytes);
}

// raw-read export sources for gfx_raw_export.h (both return the full job count)
static uint32_t raw_range_src(void *ctx, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max) {
  return texExportGpuRawRange(((GfxDevice *)ctx)->tex, va, bytes, out, max);
}
static uint32_t raw_tex_src(void *ctx, const GfxWrote *w, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  Tex *t = ((GfxDevice *)ctx)->tex;
  // SharedLinear textures already live in guest memory; skip intra-batch to_title export.
  if (texIsSharedLinear(t, w->tex)) return 0;
  return texJobsRangeArea(t, w->tex, &w->area, lo, hi, 1, out, max);
}
static void emit_queue_sync_one_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintUpload((Exec *)ctx, jobs, n);
}
// [RAW_EXPORT] totals (gfxRawExportReport): lists with raw reads exported, jobs, collector growths past the initial 64
// jobs, batches whose written-twin set grew past 128 ids.
static _Atomic uint64_t g_raw_lists, g_raw_jobs, g_raw_grew, g_bw_grew;
static _Atomic uint64_t g_raw_up, g_raw_up_jobs, g_raw_up_bytes;   // writes by address that surfaces take behind the command (raw_uploads)
static _Atomic uint64_t g_raw_writes, g_raw_ns;   // writes by address looked up among the textures, and the time for that
static _Atomic uint64_t g_raw_over, g_raw_over_bytes, g_raw_over_held;   // writes by address where a surface had newer bytes (16 KiB parts)
void gfxRawExportStats(uint64_t out[4]) {
  out[0] = atomic_load_explicit(&g_raw_lists, memory_order_relaxed);
  out[1] = atomic_load_explicit(&g_raw_jobs, memory_order_relaxed);
  out[2] = atomic_load_explicit(&g_raw_grew, memory_order_relaxed);
  out[3] = atomic_load_explicit(&g_bw_grew, memory_order_relaxed);
}
void gfxRawExportReport(const char *why) {
  static _Atomic int done;
  uint64_t v[4];
  gfxRawExportStats(v);
  const uint64_t over = atomic_load_explicit(&g_raw_over, memory_order_relaxed);
  const uint64_t up = atomic_load_explicit(&g_raw_up, memory_order_relaxed);
  if ((!v[0] && !over && !up) || atomic_exchange(&done, 1)) return;
  fprintf(stderr, "[RAW_EXPORT] %s: lists=%llu jobs=%llu grew=%llu written_grew=%llu written_over_claims=%llu bytes=%llu held=%llu taken_behind_command=%llu jobs=%llu bytes=%llu looked_up=%llu lookup_ms=%.1f\n", why ? why : "exit",
          (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
          (unsigned long long)over, (unsigned long long)atomic_load_explicit(&g_raw_over_bytes, memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_raw_over_held, memory_order_relaxed), (unsigned long long)up,
          (unsigned long long)atomic_load_explicit(&g_raw_up_jobs, memory_order_relaxed), (unsigned long long)atomic_load_explicit(&g_raw_up_bytes, memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_raw_writes, memory_order_relaxed), (double)atomic_load_explicit(&g_raw_ns, memory_order_relaxed) / 1e6);
}

// The inputs of ray structure builds and copies count as reads by address, and what textures have there comes home in front of them.
// Copies: exec_rt.m finds the source by its address in its own tables and copies its own structure; it reads no guest memory there.
// Builds: vertices, indices and instances are never the content of a drawn texture. Where one still claims their memory, the title has
// given that memory from the texture to a buffer and a shader has written it by address, which nobody here sees. The texture's old
// bytes would then go over the new vertices, on the way to the build that reads them.
static int blobHasRawRead(const GfxBlob *b) {
  if (!b) return 0;
  for (uint32_t k = 0; k < b->s.ncopies; k++) {
    uint32_t kind = b->s.copies[k].kind;
    if ((kind == EXEC_COPY_MEMORY || kind == EXEC_COPY_TO_TEXTURE) && b->s.copies[k].from_va && b->s.copies[k].bytes)
      return 1;
  }
  if (b->s.ncopy_as || b->s.nbuild_as) return 1;
  return 0;
}

static void gfxCollectBlobRawReads(GfxDevice *d, const GfxBlob *b, const GfxWrote *batch_written, uint32_t nbatch_written,
                                   GfxRawWb *w) {
  if (!b || !d || !d->tex) return;
  for (uint32_t k = 0; k < b->s.ncopies; k++) {
    const ExecCopy *cp = &b->s.copies[k];
    if ((cp->kind == EXEC_COPY_MEMORY || cp->kind == EXEC_COPY_TO_TEXTURE) && cp->from_va && cp->bytes)
      gfx_raw_collect_range(w, cp->from_va, cp->bytes, batch_written, nbatch_written, raw_range_src, raw_tex_src, d);
  }
  for (uint32_t k = 0; k < b->s.ncopy_as; k++) {
    if (b->s.copy_as[k].src_va)
      gfx_raw_collect_range(w, b->s.copy_as[k].src_va, 65536ull, batch_written, nbatch_written, raw_range_src, raw_tex_src, d);
  }
  for (uint32_t k = 0; k < b->s.nbuild_as; k++) {
    const ExecBuildAS *ba = &b->s.build_as[k];
    if (ba->instances_va && ba->instance_count)
      gfx_raw_collect_range(w, ba->instances_va, (uint64_t)ba->instance_count * 64ull, batch_written, nbatch_written,
                            raw_range_src, raw_tex_src, d);
    for (uint32_t g = 0; g < ba->geom_count && ba->first_geom + g < b->s.nrt_geoms; g++) {
      const ExecRtGeom *eg = &b->s.rt_geoms[ba->first_geom + g];
      if (eg->vertex_va && eg->vertex_count && eg->vertex_stride)
        gfx_raw_collect_range(w, eg->vertex_va,
                              (uint64_t)eg->vertex_count * (ba->blas_builder ? eg->vertex_stride & 0x7fffu : eg->vertex_stride),
                              batch_written, nbatch_written, raw_range_src, raw_tex_src, d);
      if (eg->index_va && eg->index_count)
        gfx_raw_collect_range(w, eg->index_va,
                              (uint64_t)eg->index_count * (eg->index_format == DXGI_FORMAT_R32_UINT ? 4ull : 2ull),
                              batch_written, nbatch_written, raw_range_src, raw_tex_src, d);
    }
  }
}

// AS_CHECK: which of these jobs write into vertices that a build of this list reads (exec_as_check.inc)
static _Atomic uint64_t g_as_seen[5];   // lists that build, their triangle inputs, lists of these with anything to bring home, its pieces, pieces inside vertices
static void as_check_note(const GfxBlob *b, const GpuConvertJob *j, uint32_t n) {
  // The control for a silent check: what it had to look at, also where nothing came home.
  if (b->s.nbuild_as) {
    const uint64_t k = atomic_fetch_add_explicit(&g_as_seen[0], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_as_seen[1], b->s.nrt_geoms, memory_order_relaxed);
    if (n) { atomic_fetch_add_explicit(&g_as_seen[2], 1, memory_order_relaxed); atomic_fetch_add_explicit(&g_as_seen[3], n, memory_order_relaxed); }
    if (k % 64u == 0u) fprintf(stderr, "[AS_CHECK] looked at: %llu lists that build, %llu triangle inputs; %llu of the lists bring something home, %llu pieces, %llu inside vertices\n", (unsigned long long)k + 1u,
                               (unsigned long long)atomic_load(&g_as_seen[1]), (unsigned long long)atomic_load(&g_as_seen[2]), (unsigned long long)atomic_load(&g_as_seen[3]), (unsigned long long)atomic_load(&g_as_seen[4]));
  }
  for (uint32_t i = 0; i < n; i++) {
    XnAsHomeJob x = {.va = j[i].va, .bytes = j[i].bytes, .texture = j[i].texture};
    for (uint32_t k = 0; k < b->s.nbuild_as && !x.vhi; k++) {
      const ExecBuildAS *ba = &b->s.build_as[k];
      for (uint32_t g = 0; g < ba->geom_count && ba->first_geom + g < b->s.nrt_geoms; g++) {
        const ExecRtGeom *eg = &b->s.rt_geoms[ba->first_geom + g];
        const uint64_t step = ba->blas_builder ? eg->vertex_stride & 0x7fffu : eg->vertex_stride, hi = eg->vertex_va + (uint64_t)eg->vertex_count * step;
        if (!eg->vertex_va || !step || eg->vertex_va >= x.va + x.bytes || hi <= x.va) continue;
        x.vlo = eg->vertex_va; x.vhi = hi; x.stride = (uint32_t)step; x.format = eg->vertex_format;
        break;
      }
    }
    if (x.vhi) { atomic_fetch_add_explicit(&g_as_seen[4], 1, memory_order_relaxed); execAsHomeNote(&x, 1); }
  }
}
// Deferred PrivateTwin Gpu -> Both raw-export commit node. Snapshotted with write_gen
// at enqueue time, bound to the execConvertAsyncOnQueue ticket in raw_commit_on_submit (strictly before retire_hold
// releases), and applied ONLY on GPU ticket completion in gfxEnded -> gfxDrainRawCommits.
typedef struct GfxPendingRawCommit {
  GfxDevice *dev;
  uint64_t ticket;
  XnCohRawCommitItem *items;
  uint32_t nitems;
  struct GfxPendingRawCommit *next;
} GfxPendingRawCommit;

static void raw_commit_append_range(Tex *tex, uint64_t va, uint64_t bytes,
                                    XnCohRawCommitItem **buf, uint32_t *n, uint32_t *cap) {
  if (!tex || !bytes) return;
  uint32_t avail = (*cap > *n) ? (*cap - *n) : 0u;
  uint32_t got = texSnapshotGpuRawRange(tex, va, bytes, avail ? (*buf + *n) : NULL, avail);
  if (!got) return;
  if (got > avail) {
    uint32_t need = *n + got;
    uint32_t ncap = *cap ? *cap : 32u;
    while (ncap < need) ncap = ncap > UINT32_MAX / 2u ? need : ncap * 2u;
    XnCohRawCommitItem *nb = realloc(*buf, (size_t)ncap * sizeof *nb);
    if (!nb) return;
    *buf = nb;
    *cap = ncap;
    got = texSnapshotGpuRawRange(tex, va, bytes, *buf + *n, *cap - *n);
    if (got > *cap - *n) got = *cap - *n;
  }
  *n += got;
}

static GfxPendingRawCommit *gfxPrepareBlobRawCommit(GfxDevice *d, const GfxBlob *b) {
  if (!b || !d || !d->tex) return NULL;
  XnCohRawCommitItem *buf = NULL;
  uint32_t n = 0, cap = 0;
  for (uint32_t k = 0; k < b->s.ncopies; k++) {
    const ExecCopy *cp = &b->s.copies[k];
    if ((cp->kind == EXEC_COPY_MEMORY || cp->kind == EXEC_COPY_TO_TEXTURE) && cp->from_va && cp->bytes)
      raw_commit_append_range(d->tex, cp->from_va, cp->bytes, &buf, &n, &cap);
  }
  for (uint32_t k = 0; k < b->s.ncopy_as; k++) {
    if (b->s.copy_as[k].src_va)
      raw_commit_append_range(d->tex, b->s.copy_as[k].src_va, 65536ull, &buf, &n, &cap);
  }
  for (uint32_t k = 0; k < b->s.nbuild_as; k++) {
    const ExecBuildAS *ba = &b->s.build_as[k];
    if (ba->instances_va && ba->instance_count)
      raw_commit_append_range(d->tex, ba->instances_va, (uint64_t)ba->instance_count * 64ull, &buf, &n, &cap);
    for (uint32_t g = 0; g < ba->geom_count && ba->first_geom + g < b->s.nrt_geoms; g++) {
      const ExecRtGeom *eg = &b->s.rt_geoms[ba->first_geom + g];
      if (eg->vertex_va && eg->vertex_count && eg->vertex_stride)
        raw_commit_append_range(d->tex, eg->vertex_va,
                                (uint64_t)eg->vertex_count * (ba->blas_builder ? eg->vertex_stride & 0x7fffu : eg->vertex_stride),
                                &buf, &n, &cap);
      if (eg->index_va && eg->index_count)
        raw_commit_append_range(d->tex, eg->index_va,
                                (uint64_t)eg->index_count * (eg->index_format == DXGI_FORMAT_R32_UINT ? 4ull : 2ull),
                                &buf, &n, &cap);
    }
  }
  if (!n) { free(buf); return NULL; }
  GfxPendingRawCommit *node = calloc(1, sizeof *node);
  if (!node) { free(buf); return NULL; }
  node->dev = d;
  node->items = buf;
  node->nitems = n;
  return node;
}

// What gfx_raw_home asks for one list.
typedef struct { GfxDevice *d; const GfxBlob *b; const GfxWroteSet *written; GfxPendingRawCommit *rc; } RawHome;
static void raw_home_jobs(void *ctx, GfxRawWb *w) {
  const RawHome *h = (const RawHome *)ctx;
  gfxCollectBlobRawReads(h->d, h->b, h->written->at, h->written->n, w);
}
static int raw_home_parts(void *ctx) {
  RawHome *h = (RawHome *)ctx;
  h->rc = gfxPrepareBlobRawCommit(h->d, h->b);
  return h->rc != NULL;
}
static void raw_home_count(GfxDevice *d, const GfxRawWb *w) {
  uint64_t bytes = 0;
  for (uint32_t k = 0; k < w->n; k++) bytes += w->at[k].bytes;
  texRecordGpuRawExportJobs(d->tex, w->n, bytes);
}

static void raw_commit_on_submit(void *ctx, uint64_t ticket) {
  GfxPendingRawCommit *node = (GfxPendingRawCommit *)ctx;
  if (!node) return;
  GfxDevice *d = node->dev;
  if (!ticket || !d) {
    free(node->items);
    free(node);
    return;
  }
  node->ticket = ticket;
  pthread_mutex_lock(&d->raw_commit_mu);
  node->next = d->raw_commits;
  d->raw_commits = node;
  pthread_mutex_unlock(&d->raw_commit_mu);
}

void gfxDrainRawCommits(GfxDevice *d, uint64_t ticket, int failed) {
  if (!d || !ticket) return;
  GfxPendingRawCommit *ready = NULL;
  pthread_mutex_lock(&d->raw_commit_mu);
  GfxPendingRawCommit **pp = &d->raw_commits;
  while (*pp) {
    GfxPendingRawCommit *cur = *pp;
    if (cur->ticket <= ticket) {
      *pp = cur->next;
      cur->next = ready;
      ready = cur;
    } else {
      pp = &cur->next;
    }
  }
  pthread_mutex_unlock(&d->raw_commit_mu);
  while (ready) {
    GfxPendingRawCommit *cur = ready;
    ready = cur->next;
    if (!failed && cur->ticket == ticket && d->tex && cur->items && cur->nitems)
      texCommitGpuRawItems(d->tex, cur->items, cur->nitems);
    free(cur->items);
    free(cur);
  }
}

void gfxFreeRawCommits(GfxDevice *d) {
  if (!d) return;
  pthread_mutex_lock(&d->raw_commit_mu);
  GfxPendingRawCommit *all = d->raw_commits;
  d->raw_commits = NULL;
  pthread_mutex_unlock(&d->raw_commit_mu);
  while (all) {
    GfxPendingRawCommit *cur = all;
    all = cur->next;
    free(cur->items);
    free(cur);
  }
}

// GPU write marks (marks only: a CPU read of a PrivateTwin Gpu
// part faults and reads back with the producer scope, a SharedLinear one reads the guest bytes directly).
//  S. Stamp. A tag-3 mark of ticket T's own dirty slot (ended_ticket = T): execTicketArrivalHi(T) = the max arrival
//     dequeued by T's commit (tk_max), an arrival bound of every item holding the write (coherence.rs Stor::rb_epoch).
//     Unknown (0: a reused slot): the arrival counter now. Rows of the GLOBAL bitset are stamped by gfxMarkGpuWroteStamped
//     with execDrainStampCommitted read after their drain; tag 1 with the arrival read right after its SUBMIT put.
void gfxMarkGpuWroteEnded(GfxDevice *d, const GfxWrote *w, uint8_t tag, uint64_t ended_ticket) {
  const uint64_t stamp = (tag == 3 && ended_ticket) ? execTicketArrivalHi(d->exec, ended_ticket) : 0;
  if (tag != 3 || !ended_ticket) { gfxMarkGpuWroteStamped(d, w, tag, stamp); return; }
  // Late, and the bytes have been brought home meanwhile: the surface has nothing newer, and what was converted since is right.
  const int news = texGpuWroteEnded(d->tex, w->tex, &w->area, tag, stamp, ended_ticket);
  if (!d->tm) return;
  if (news) d->tm->surface_wrote(d->tm->g, XN_TM_Q_ENDED, w->tex, stamp);
  else if (d->tm->no_news && gfxNotesOn()) d->tm->no_news(d->tm->g, w->tex);
}
_Atomic uint64_t gfx_whole_marks[GFX_WHOLE_KINDS];
_Atomic uint64_t gfx_notes[GFX_NOTES];
int gfxNotesOn(void) {
  static _Atomic int on;   // 0 not asked yet, 1 no, 2 yes
  int v = atomic_load_explicit(&on, memory_order_relaxed);
  if (!v) { const char *s = getenv("XNATIVE_MEMGATE"); atomic_store_explicit(&on, v = s && (s[0] == '1' || s[0] == '3') ? 2 : 1, memory_order_relaxed); }
  return v == 2;
}
uint64_t gfxNoted(uint32_t what) { return what < GFX_NOTES ? atomic_load_explicit(&gfx_notes[what], memory_order_relaxed) : 0; }
void gfxNoteUndefined(void *res, int discard) {
  if (!gfxNotesOn()) return;
  const GfxResource *r = gfxAs(res, K_RESOURCE);
  gfxNote(GFX_N_UNDEFINED);
  if (r && r->tm_id) { gfxNote(GFX_N_UNDEFINED_TM); if (!discard) gfxNote(GFX_N_UNDEFINED_TM_KEEPS); }
}
uint64_t gfxWholeMarks(uint32_t why) { return why < GFX_WHOLE_KINDS ? atomic_load_explicit(&gfx_whole_marks[why], memory_order_relaxed) : 0; }
void gfxMarkGpuWroteStamped(GfxDevice *d, const GfxWrote *w, uint8_t tag, uint64_t stamp) {
  texGpuWroteArea(d->tex, w->tex, &w->area, tag, stamp);
  if (d->tm) d->tm->surface_wrote(d->tm->g, tag == 3 ? XN_TM_Q_ENDED : EXEC_MAINT_QUEUE, w->tex, stamp);   // execute reports the ones on a held queue itself
}

// For the texture memory owner: every guest range and every copy that the commands of `b`, now queued on q, write. The same writes as
// execute's texInvalidateRawRange calls below. at: the queue position after b.
static void tm_report(GfxDevice *d, const GfxQueue *q, const GfxBlob *b, uint64_t at) {
  const XnTmOps *tm = d->tm;
  XnTmGame *g = tm->g;
  const uint32_t qi = q->index;
  const XnTmCost *cost = xnTmCost();
  const uint64_t t0 = cost ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  if (!at) at = execArrivalEpoch(d->exec);
  for (uint32_t k = 0; k < b->s.ncopies; k++) {
    const ExecCopy *c = &b->s.copies[k];
    if (c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE)
      tm->wrote(g, qi, c->to_va, c->bytes, XN_TM_W_RAW, at);
  }
  for (uint32_t k = 0; k < b->s.nclears; k++) if (!b->s.clears[k].texture) tm->wrote(g, qi, b->s.clears[k].to_va, b->s.clears[k].bytes, XN_TM_W_RAW, at);
  for (uint32_t k = 0; k < b->s.nresolves; k++) tm->wrote(g, qi, b->s.resolves[k].to_va, (uint64_t)b->s.resolves[k].count * 8ull, XN_TM_W_RAW, at);
  for (uint32_t k = 0; k < b->s.nlabels; k++) tm->wrote(g, qi, b->s.labels[k].va, b->s.labels[k].bytes, XN_TM_W_RAW, at);
  for (uint32_t k = 0; k < b->s.nbuild_as; k++) tm->wrote(g, qi, b->s.build_as[k].dst_va, 65536u, XN_TM_W_RAW, at);
  for (uint32_t k = 0; k < b->s.ncopy_as; k++) tm->wrote(g, qi, b->s.copy_as[k].dst_va, 65536u, XN_TM_W_RAW, at);
  // A queue behind a wait: gfxMarkGpuWroteStamped cannot tell, so these are reported with their queue as well.
  if (execQueueWaits(d->exec, qi)) for (uint32_t k = 0; k < b->nwritten; k++) tm->surface_wrote(g, qi, b->written[k].tex, at);
  if (b->ntm_into) tm->copied(g, qi, b->tm_into, b->ntm_into, &b->s, at);
  if (cost) cost->step(XN_COST_REPORT, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
}

static void sync_tex_all(GfxDevice *d) {
  enum { CHUNK = 2048, MAX_H_UP = 32 };
  if (!d->sync_jobs) {
    d->sync_jobs = malloc(CHUNK * sizeof *d->sync_jobs);
    if (!d->sync_jobs) abort();
  }
  XnH *h = xnHGlobal();
  struct { uint32_t tex; uint64_t lo, hi; } h_up[MAX_H_UP];
  uint32_t nh_up = 0;
  GpuConvertJob *jobs = d->sync_jobs;
  for (;;) {
    uint32_t nj = texSync(d->tex, jobs, CHUNK);
    if (!nj) break;
    uint32_t send = nj < CHUNK ? nj : CHUNK;
    texConvNote(d->tex, TEX_CONV_SYNC, jobs, send);
    if (h) {
      for (uint32_t m = 0; m < send && nh_up < MAX_H_UP; m++) {
        uint32_t th = jobs[m].texture;
        uint64_t jlo = jobs[m].va, jhi = jlo + jobs[m].bytes;
        uint32_t u = 0;
        for (; u < nh_up; u++) if (h_up[u].tex == th) break;
        if (u < nh_up) {
          if (jlo < h_up[u].lo) h_up[u].lo = jlo;
          if (jhi > h_up[u].hi) h_up[u].hi = jhi;
        } else {
          h_up[nh_up].tex = th; h_up[nh_up].lo = jlo; h_up[nh_up].hi = jhi;
          nh_up++;
        }
      }
    }
    // Device-global CPU->GPU texture uploads route to MAINT (16, never held by title waits),
    // ordered strictly before subsequent title SUBMITs via exec's explicit need_maint_seq edge
    // and scoped as upload-only so failures invalidate dependent title submits without poisoning
    // unrelated DirectStorage execSignalMaint fences.
    h_settle(jobs, send);
    XNREC_REASON_BEGIN(XNREC_R_UPLOAD);
    if (send) execConvertMaintUpload(d->exec, jobs, send);
    XNREC_REASON_END();
    if (nj <= CHUNK) break;
  }
  texHanded(d->tex);
  // In-lane post-upload H probe on MAINT (strictly after execConvertMaintUpload and texHanded).
  if (h && nh_up) {
    for (uint32_t u = 0; u < nh_up; u++)
      xnHProbeInLane(h, XN_H_QUEUE_MAINT, h_up[u].tex, XN_H_CLS_UPLOAD, h_up[u].lo, h_up[u].hi);
  }
}

// List `at` copies into a texture over a surface that one of the lists [from, at) draws.
static int tm_copies_over(const XnTmOps *tm, GfxBlob *const *blobs, UINT from, UINT at) {
  const GfxBlob *b = blobs[at];
  if (!tm || !b) return 0;
  for (uint32_t k = 0; k < b->ntm_into + b->ntm_act; k++) {
    const uint32_t id = k < b->ntm_into ? b->tm_into[k] : b->tm_act[k - b->ntm_into];
    for (UINT j = from; j < at; j++)
      if (blobs[j]) for (uint32_t w = 0; w < blobs[j]->nwritten; w++) if (tm->over(tm->g, blobs[j]->written[w].tex, id)) return 1;
  }
  return 0;
}

// What op `k` of a list writes by address. 0: nothing, or it is not known to the byte (acceleration structures).
int gfxRawWriteOf(const ExecStream *s, uint32_t k, TexRawWrite *w) {
  const uint32_t at = s->ops[k].at;
  *w = (TexRawWrite){0};
  switch (s->ops[k].op) {
  case EXEC_OP_COPY: {
    const ExecCopy *c = &s->copies[at];
    if (c->kind != EXEC_COPY_MEMORY && c->kind != EXEC_COPY_FILL && c->kind != EXEC_COPY_FROM_TEXTURE) return 0;
    w->va = c->to_va; w->bytes = c->bytes;
    if (c->kind == EXEC_COPY_FROM_TEXTURE && c->row_bytes && c->bytes % c->row_bytes) { w->pitch = c->row_bytes; w->width = c->bytes % c->row_bytes; }   // the last row is short: that is a row's width
    break;
  }
  case EXEC_OP_CLEAR: if (s->clears[at].texture) return 0; w->va = s->clears[at].to_va; w->bytes = s->clears[at].bytes; break;
  case EXEC_OP_RESOLVE: w->va = s->resolves[at].to_va; w->bytes = 8ull * s->resolves[at].count; break;
  case EXEC_OP_LABEL: w->va = s->labels[at].va; w->bytes = s->labels[at].bytes; break;
  default: return 0;
  }
  return w->va && w->bytes;
}
static uint64_t raw_clock(uint64_t since) {
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (since) atomic_fetch_add_explicit(&g_raw_ns, now - since, memory_order_relaxed);
  return now;
}
// List `b`, submitted at queue position `at`: what its first `nops` ops wrote by address, told in its order against its own draws.
// may[0..nmay): what its shaders may have stored, also beyond the areas that it names.
static void raw_report(GfxDevice *d, const GfxBlob *b, uint32_t nops, uint64_t at, int held, const GfxMay *may, uint32_t nmay) {
  if (!b->nraw_ops) return;
  const uint64_t t0 = raw_clock(0);
  GfxWrote stack[32], *later = b->ndrawn + nmay <= 32 ? stack : malloc((b->ndrawn + nmay) * sizeof *later);
  if (!later) abort();
  for (uint32_t r = 0; r < b->nraw_ops && b->raw_ops[r] < nops; r++) {
    const uint32_t k = b->raw_ops[r];
    TexRawWrite w;
    if (!gfxRawWriteOf(&b->s, k, &w)) continue;
    w.at = at; w.later = later;
    for (uint32_t i = 0; i < b->ndrawn; i++) if (b->drawn[i].op > k) later[w.nlater++] = b->drawn[i].what;
    for (uint32_t i = 0; i < nmay; i++) {
      const uint32_t levels = gfx_uav_behind(&may[i], b->uav_moves, b->nuav_moves, b->stored, k);
      if (levels) later[w.nlater++] = (GfxWrote){may[i].w.tex, {levels, may[i].said.slice, may[i].said.slices}};
    }
    if (nops == b->s.nops && texSurfaceNewer(d->tex, w.va, w.bytes)) {
      atomic_fetch_add_explicit(&g_raw_over, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_raw_over_bytes, w.bytes, memory_order_relaxed);
      if (held) atomic_fetch_add_explicit(&g_raw_over_held, 1, memory_order_relaxed);
    }
    texRawWrote(d->tex, &w, held);
  }
  if (later != stack) free(later);
  if (nops == b->s.nops) atomic_fetch_add_explicit(&g_raw_writes, b->nraw_ops, memory_order_relaxed);
  raw_clock(t0);
}
// Does somebody draw behind op `k` of list `j`, in this run? A later run finds the write reported.
static int drawn_behind(const GfxBlob *const *blobs, UINT j, UINT end, uint32_t k) {
  if (blobs[j]->nuav_moves && blobs[j]->stored > k + 1) return 1;   // it may store into a level that this list does not name
  for (uint32_t i = 0; i < blobs[j]->ndrawn; i++) if (blobs[j]->drawn[i].op > k) return 1;
  while (++j < end) if (blobs[j] && blobs[j]->ndrawn) return 1;
  return 0;
}
// Where to cut ops [from, to) of list `b`: behind the first writes by address into a surface's memory that a draw of the list follows.
static uint32_t raw_next(GfxDevice *d, const GfxBlob *b, const GfxWroteSet *drawn, uint32_t from, uint32_t to) {
  for (uint32_t i = 0; i < b->nraw_ops && b->raw_ops[i] < to; i++) {
    TexRawWrite w;
    if (b->raw_ops[i] < from || !drawn_behind(&b, 0, 1, b->raw_ops[i]) || !gfxRawWriteOf(&b->s, b->raw_ops[i], &w) || !texRawUploads(d->tex, w.va, w.bytes, TEX_RAW_HELD, drawn->at, drawn->n, NULL, 0)) continue;
    while (i + 1 < b->nraw_ops && b->raw_ops[i + 1] == b->raw_ops[i] + 1 && b->raw_ops[i + 1] < to) i++;
    return b->raw_ops[i] + 1;
  }
  return to;
}
// Behind ops [from, to) of list `j` on its queue: the surfaces take what these wrote by address, if a draw can follow before the
// write is reported and synced (texRawUploads).
static void raw_uploads(GfxDevice *d, GfxQueue *q, const GfxBlob *const *blobs, UINT j, UINT end, const GfxWroteSet *drawn, uint32_t from, uint32_t to) {
  const GfxBlob *b = blobs[j];
  GpuConvertJob stack[64];
  GfxRawWb up;
  gfx_raw_wb_init(&up, stack, 64);
  const int held = execQueueWaits(d->exec, q->index);
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < b->nraw_ops && b->raw_ops[i] < to; i++) {
    TexRawWrite w;
    if (b->raw_ops[i] < from || !gfxRawWriteOf(&b->s, b->raw_ops[i], &w) || (!held && !drawn_behind(blobs, j, end, b->raw_ops[i]))) continue;
    uint32_t got = texRawUploads(d->tex, w.va, w.bytes, held ? TEX_RAW_HELD : 0, drawn->at, drawn->n, up.at + up.n, up.cap - up.n);
    while (got > up.cap - up.n) {
      gfx_raw_wb_reserve(&up, up.n + got);
      got = texRawUploads(d->tex, w.va, w.bytes, held ? TEX_RAW_HELD : 0, drawn->at, drawn->n, up.at + up.n, up.cap - up.n);
    }
    for (uint32_t m = 0; m < got; m++) bytes += up.at[up.n + m].bytes;
    up.n += got;
    if (got) atomic_fetch_add_explicit(&g_raw_up, 1, memory_order_relaxed);
  }
  if (up.n) {
    execConvertAsyncOnQueue(d->exec, q->index, up.at, up.n, NULL, NULL);
    atomic_fetch_add_explicit(&g_raw_up_jobs, up.n, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_raw_up_bytes, bytes, memory_order_relaxed);
  }
  gfx_raw_wb_free(&up);
}
// List `at` reads by address what one of the lists [from, at) writes by address, in a part that a surface has: the surface's bytes
// come out in front of the reader, and by then the write has to be reported, or they would go over it.
static int reads_behind_write(GfxDevice *d, GfxBlob *const *blobs, UINT from, UINT at) {
  const ExecStream *r = blobs[at] ? &blobs[at]->s : NULL;
  if (!r || !blobHasRawRead(blobs[at])) return 0;
  const int as = r->nbuild_as || r->ncopy_as;   // their inputs are many ranges: they count as reading everywhere
  int drawn = 0;
  for (UINT j = from; j < at; j++) drawn |= blobs[j] && blobs[j]->nwritten;
  for (UINT j = from; j < at; j++) for (uint32_t k = 0; blobs[j] && k < blobs[j]->nraw_ops; k++) {
    TexRawWrite w;
    if (!gfxRawWriteOf(&blobs[j]->s, blobs[j]->raw_ops[k], &w)) continue;
    const uint64_t lo = w.va & ~0x3fffull, hi = (w.va + w.bytes + 0x3fff) & ~0x3fffull;
    int hit = as;
    for (uint32_t c = 0; c < r->ncopies && !hit; c++) {
      const ExecCopy *cp = &r->copies[c];
      hit = (cp->kind == EXEC_COPY_MEMORY || cp->kind == EXEC_COPY_TO_TEXTURE) && cp->from_va < hi && cp->from_va + cp->bytes > lo;
    }
    if (hit && (drawn || texSurfaceNewer(d->tex, lo, hi - lo))) return 1;
  }
  return 0;
}
// Marks w. After a barrier for shader stores and a shader that stores, that is all the shader may have written of the texture: what
// gfx_uav_list found for this list, may[0..n). again: an entry before said so for the same texture.
static void mark_wrote(GfxDevice *d, const GfxWrote *w, int maybe, int again, const GfxMay *may, uint32_t n, uint64_t stamp) {
  int found = 0;
  if (maybe && !again && gfxNotesOn()) {   // wider than what the barrier names?
    gfxNote(GFX_N_STORE_MARKS);
    for (uint32_t i = 0; i < n; i++) if (may[i].w.tex == w->tex) { XnCohArea a = w->area; if (!gfx_area_join(&a, may[i].said) || memcmp(&a, &w->area, sizeof a)) { gfxNote(GFX_N_STORE_WIDER); break; } }
  }
  for (uint32_t i = 0; maybe && i < n; i++) if (may[i].w.tex == w->tex) { found = 1; if (!again) gfxMarkGpuWroteStamped(d, &may[i].w, 1, stamp); }
  if (!found) gfxMarkGpuWroteStamped(d, w, 1, stamp);
}
// One of the first n places of list `b` has handed over texture `tex`: what its shaders may have written was marked there. Behind it only what a
// barrier has named since counts, each area by itself; the others would claim the memory of the texture that has it now.
static int handed_over(const GfxBlob *b, uint32_t n, uint32_t tex) {
  for (uint32_t i = 0; i < n; i++) if (b->tm_over[i].surface.tex == tex) return 1;
  return 0;
}
// What tmOver noted for places up to op `at`, from entry `over` on: the surfaces count as written, then their bytes come home. Returns
// the next entry. Without gfxLock.
static uint32_t tm_over_here(GfxDevice *d, GfxQueue *q, const GfxBlob *b, uint32_t over, uint32_t at, const GfxMay *may, uint32_t nmay) {
  const XnTmOps *tm = d->tm;
  const uint32_t first = over;
  for (; over < b->ntm_over && b->tm_over[over].op <= at; over++) {
    const GfxTmOver *o = &b->tm_over[over];
    if (o->surface.tex == UINT32_MAX) continue;
    int again = 0;
    for (uint32_t m = first; m < over && !again; m++) again = b->tm_over[m].uav && b->tm_over[m].stored && b->tm_over[m].surface.tex == o->surface.tex;
    mark_wrote(d, &o->surface, o->uav && o->stored && !handed_over(b, first, o->surface.tex), again, may, nmay, execArrivalEpoch(d->exec));
  }
  // What this list wrote over the surface by address since stays: it is told before the bytes come home, and again at the end.
  if (!execQueueWaits(d->exec, q->index)) raw_report(d, b, at, execArrivalEpoch(d->exec), 0, may, nmay);
  for (uint32_t m = first; m < over; m++) if (m == first || b->tm_over[m].id != b->tm_over[m - 1].id) {
    if (b->tm_over[m].barrier) tm->barrier(tm->g, b->tm_over[m].id);
    else tm->home(tm->g, b->tm_over[m].id, XN_TM_COPY_OVER);
  }
  tm->sync(tm->g);
  return over;
}

static void execute(void *This, UINT n, void *const *lists) {
  static _Thread_local int s_qos_elevated = 0;
  if (__builtin_expect(!s_qos_elevated, 0)) {
    s_qos_elevated = 1;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  }
  static const char W[] = "ID3D12CommandQueue::ExecuteCommandLists";
  GfxQueue *q = This; GfxDevice *d = q->o.dev;
  gfxBgPsoIdleTick();
  if (!n) return;
  if (!lists) { gfxFault(d, "invalid", W, "null list array"); return; }

  GfxBlob *blobs_s[32];
  GfxAlloc *allocs_s[32];
  uint8_t ok_s[32];
  GfxBlob **blobs = n <= 32 ? blobs_s : calloc(n, sizeof *blobs);
  GfxAlloc **allocs = n <= 32 ? allocs_s : calloc(n, sizeof *allocs);
  uint8_t *ok = n <= 32 ? ok_s : calloc(n, sizeof *ok);
  if (!blobs || !allocs || !ok) {
    if (blobs != blobs_s) free(blobs);
    if (allocs != allocs_s) free(allocs);
    if (ok != ok_s) free(ok);
    gfxFault(d, "memory", W, "out of memory");
    return;
  }
  if (n <= 32) memset(ok_s, 0, n);

  // Per-queue submission serialization (lock order: cap_v2_rwlock -> q->submit_mu -> d->queue_mu -> {gfxLock(d), tex.big}):
  // prevents later same-queue Signal/Wait/Execute/Label/Map calls from overtaking a PSO-gated batch,
  // while leaving sibling queues and already-submitted earlier GPU work completely unblocked.
  uint64_t span_t0 = xnSpanT0();
  pthread_mutex_lock(&q->submit_mu);
  xnSpanEnd("ecl_submit_mu", 0, span_t0);
  span_t0 = xnSpanT0();
  uint64_t wait_start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint32_t wait_timeout_ms = gfxDevicePsoWaitTimeoutMs(d);
  uint64_t wait_deadline_ns = wait_start_ns + (uint64_t)wait_timeout_ms * 1000000ull;
  GfxPsoLogBuf exec_logs;
  memset(&exec_logs, 0, sizeof exec_logs);

  // The gate for cold PSOs: BEFORE acquiring queue_mu and BEFORE any texActivate /
  // sync_tex_all / execSubmit, collect all unique unready PSOs, release gfxLock(d), promote them to
  // urgent priority, and wait on bounded condvar until all reach terminal READY/FAILED state.
  {
    GfxPsoWaitItem wait_s[64], *wait = NULL;
    uint32_t nwait = 0;
    GfxUsedPso used_s[64], *used = NULL;
    uint32_t nused = 0;
    gfxLock(d);
    LiveBatch live = {0};
    collectUnreadyLocked(d, q->desc.Type, n, lists, wait_deadline_ns, &live, wait_s, 64u, &wait, &nwait,
                         used_s, 64u, &used, &nused);
    gfxUnlock(d);
    finishUsedPsosUnlocked(d, used, nused, used_s, wait_start_ns, &exec_logs);
    if (!nwait) waitLiveUnlocked(d, &live);
    if (nwait) {
      GfxPsoWaitResult wres;
      int wok = waitForUnreadyUnlocked(d, wait, nwait, wait_start_ns, wait_timeout_ms, W, &wres, &exec_logs);
      if (wok) waitLiveUnlocked(d, &live);
      else {
        releaseLiveBatch(&live);
        uint32_t refused_ops = 0;
        uint64_t dropped_draws = 0, dropped_disps = 0;
        refusePsoWaitTimeoutState(d, q, n, lists, wait, NULL, nwait, wres.timed_out, 0,
                                  wres.wait_ns, wres.timeout_ms,
                                  wres.timed_out_compute, wres.timed_out_mesh,
                                  wres.timed_out_pso, wres.timed_out_is_rect,
                                  NULL, 0, 0, 0, 0, 0, W,
                                  &refused_ops, &dropped_draws, &dropped_disps);
        releaseWaitItems(wait, nwait, wait_s);
        pthread_mutex_unlock(&q->submit_mu);
        gfxPsoFlushLogBuf(d, &exec_logs);
        emitRefusePsoWaitFaults(d, q->index, wres.timed_out, 0, wres.wait_ns, wres.timeout_ms,
                                wres.timed_out_compute, wres.timed_out_mesh, wres.timed_out_pso,
                                wres.timed_out_is_rect, NULL, 0, 0, 0, 0, 0,
                                refused_ops, dropped_draws, dropped_disps, W);
        if (blobs != blobs_s) free(blobs);
        if (allocs != allocs_s) free(allocs);
        if (ok != ok_s) free(ok);
        return;
      }
      releaseWaitItems(wait, nwait, wait_s);
    }
  }

  // Serialize queue submissions via `queue_mu` (lock order: q->submit_mu -> queue_mu -> {lock, tex.big}) so
  // `texActivate`, `sync_tex_all` (`texSync`/`memMark`/`execConvert`), and `gfxMarkGpuWrote*`
  // execute strictly OUTSIDE `gfxLock(d)` without stalling concurrent SRV/CopyDescriptors threads.
  xnSpanEnd("ecl_pipelines", 0, span_t0);
retry_submit:
  span_t0 = xnSpanT0();
  pthread_mutex_lock(&d->queue_mu);
  xnSpanEnd("ecl_queue_mu", 0, span_t0);
  uint32_t pinned = 0;
  int abort_all = 0;
  GfxUsedPso used2_s[64], *used2 = NULL;
  uint32_t nused2 = 0;
  gfxLock(d);
  gfxReap(d);
  {
    // Re-check for any unready PSOs (e.g., if a concurrent caller swapped a list between the gate and queue_mu).
    GfxPsoWaitItem wait_s[64], *wait = NULL;
    uint32_t nwait = 0;
    collectUnreadyLocked(d, q->desc.Type, n, lists, wait_deadline_ns, NULL, wait_s, 64u, &wait, &nwait,
                         used2_s, 64u, &used2, &nused2);
    if (nwait) {
      gfxUnlock(d);
      pthread_mutex_unlock(&d->queue_mu);
      finishUsedPsosUnlocked(d, used2, nused2, used2_s, wait_start_ns, &exec_logs);
      GfxPsoWaitResult wres;
      int wok = waitForUnreadyUnlocked(d, wait, nwait, wait_start_ns, wait_timeout_ms, W, &wres, &exec_logs);
      if (!wok) {
        uint32_t refused_ops = 0;
        uint64_t dropped_draws = 0, dropped_disps = 0;
        refusePsoWaitTimeoutState(d, q, n, lists, wait, NULL, nwait, wres.timed_out, 0,
                                  wres.wait_ns, wres.timeout_ms,
                                  wres.timed_out_compute, wres.timed_out_mesh,
                                  wres.timed_out_pso, wres.timed_out_is_rect,
                                  NULL, 0, 0, 0, 0, 0, W,
                                  &refused_ops, &dropped_draws, &dropped_disps);
        releaseWaitItems(wait, nwait, wait_s);
        pthread_mutex_unlock(&q->submit_mu);
        gfxPsoFlushLogBuf(d, &exec_logs);
        emitRefusePsoWaitFaults(d, q->index, wres.timed_out, 0, wres.wait_ns, wres.timeout_ms,
                                wres.timed_out_compute, wres.timed_out_mesh, wres.timed_out_pso,
                                wres.timed_out_is_rect, NULL, 0, 0, 0, 0, 0,
                                refused_ops, dropped_draws, dropped_disps, W);
        if (blobs != blobs_s) free(blobs);
        if (allocs != allocs_s) free(allocs);
        if (ok != ok_s) free(ok);
        return;
      }
      releaseWaitItems(wait, nwait, wait_s);
      goto retry_submit;
    }
  }
  for (UINT i = 0; i < n; i++) {
    GfxAlloc *a = NULL;
    GfxBlob *b = gfxListBlob(lists[i], q->desc.Type, W, &a);
    blobs[i] = b;
    allocs[i] = a;
    if (!b) {
      xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, "whole command list not submitted", 1, "list %u of %u", (unsigned)i, (unsigned)n);
      if (!d->cfg.lazy_pso) { abort_all = 1; break; }
      continue;
    }
    xnAlarmLooked(XN_ALARM_DRAW_LEFT_OUT, (uint64_t)b->s.ndraws + b->s.ndispatches);
    xnAlarmLooked(XN_ALARM_WORK_LEFT_OUT, b->s.nops);
  }
  if (abort_all) {
    gfxUnlock(d);
    pthread_mutex_unlock(&d->queue_mu);
    pthread_mutex_unlock(&q->submit_mu);
    finishUsedPsosUnlocked(d, used2, nused2, used2_s, wait_start_ns, &exec_logs);
    gfxPsoFlushLogBuf(d, &exec_logs);
    if (blobs != blobs_s) free(blobs);
    if (allocs != allocs_s) free(allocs);
    if (ok != ok_s) free(ok);
    return;
  }

  // All mandatory variants are terminal. If any variant failed to compile,
  // count it explicitly, release all locks, fault loudly, and refuse the ENTIRE submission before
  // texActivate / sync_tex_all / execSubmit so zero downstream ops can observe missing work.
  uint32_t pso_fail_cnt = 0, pso_fail_kind = 0, pso_fail_rect = 0, pso_fail_list = 0;
  int pso_fail_mesh = 0;
  GfxPso *pso_fail_first = NULL;
  for (UINT i = 0; i < n; i++) {
    GfxBlob *b = blobs[i];
    if (!b || !b->npend_ops) continue;
    for (uint32_t k = 0; k < b->npend_ops; k++) {
      const GfxPendOp *po = &b->pend_ops[k];
      if (pendFailed(po)) {
        // Under --live-pso-budget, omit a single unsupported graphics draw PSO inside
        // patchSubmitPso() instead of refusing the whole ExecuteCommandLists batch and
        // deadlocking the guest's frame fence. Keep strict batch refusal for compute
        // dispatches and when --live-pso-budget is disabled.
        if (d->live_pso_budget && !(po->kind & GFX_PENDING_DISPATCH)) continue;
        if (po->kind & GFX_PENDING_DISPATCH) atomic_fetch_add_explicit(&d->drop_failed_disp, 1, memory_order_relaxed);
        else               atomic_fetch_add_explicit(&d->drop_failed_draw, 1, memory_order_relaxed);
        if (__builtin_expect(g_xn_audit_on, 0))   // [AUDIT] pso_drops (batch refusal)
          xnAuditPsoDropSlow(po->pso->lazy ? po->pso->lazy->desc.guest_hash : NULL,
                             (po->kind & GFX_PENDING_DISPATCH) ? XN_AUDIT_ST_CS : po->pso->mesh ? XN_AUDIT_ST_MS : XN_AUDIT_ST_GFX,
                             (po->is_rect || po->pso->rect) ? 1u : 0u);
        if (!pso_fail_first) {
          pso_fail_first = po->pso;
          pso_fail_kind = po->kind & GFX_PENDING_DISPATCH;
          pso_fail_mesh = po->pso->mesh;
          pso_fail_rect = (po->is_rect || po->pso->rect) ? 1u : 0u;
          pso_fail_list = i;
        }
        pso_fail_cnt++;
      }
    }
  }
  if (pso_fail_cnt) {
    // Enqueue ordered producer failure + refused non-clock labels WHILE STILL HOLDING BOTH
    // gfxLock(d) and d->queue_mu so no concurrent Signal/Wait/Execute can slip ahead on q->index.
    if (d->exec) {
      ExecLabel rl_s[32];
      ExecLabel *rl = rl_s;
      uint32_t nrl = 0, rcap = 32;
      for (UINT i = 0; i < n; i++) {
        const GfxBlob *b = blobs[i];
        if (!b || !b->s.ops || !b->s.labels) continue;
        for (uint32_t k = 0; k < b->s.nops; k++) {
          if (b->s.ops[k].op != EXEC_OP_LABEL) continue;
          uint32_t at = b->s.ops[k].at;
          if (at >= b->s.nlabels || b->s.labels[at].clock) continue;
          if (nrl == rcap) {
            uint32_t nc = rcap * 2u;
            ExecLabel *nb = (rl == rl_s) ? malloc((size_t)nc * sizeof *nb) : realloc(rl, (size_t)nc * sizeof *nb);
            if (!nb) break;
            if (rl == rl_s) memcpy(nb, rl_s, (size_t)nrl * sizeof *nb);
            rl = nb; rcap = nc;
          }
          rl[nrl++] = b->s.labels[at];
        }
      }
      execQueueFailProducerLabels(d->exec, q->index, rl, nrl);
      if (rl != rl_s) free(rl);
    }
    gfxUnlock(d);
    pthread_mutex_unlock(&d->queue_mu);
    const char *kname = pso_fail_kind ? "CS" : (pso_fail_mesh ? "MS" : "GFX");
    gfxFaultRecordOnly(d, W, "%s pipeline %p (rect=%u) failed to compile (%u failed ops in list %u)",
                       kname, (void *)pso_fail_first, pso_fail_rect, pso_fail_cnt, pso_fail_list);
    if (d->exec) execFaultCountOnly(d->exec, "pso-failed");
    pthread_mutex_unlock(&q->submit_mu);
    finishUsedPsosUnlocked(d, used2, nused2, used2_s, wait_start_ns, &exec_logs);
    gfxPsoFlushLogBuf(d, &exec_logs);
    emitRefusePsoWaitFaults(d, q->index, 0, 1, 0, 0, 0, 0, NULL, 0,
                            (const void *)pso_fail_first, pso_fail_cnt, pso_fail_kind,
                            pso_fail_mesh, pso_fail_rect, pso_fail_list,
                            0, 0, 0, W);
    if (blobs != blobs_s) free(blobs);
    if (allocs != allocs_s) free(allocs);
    if (ok != ok_s) free(ok);
    return;
  }

  if (d->exec_submitting == 0) {
    uint64_t sseq = ++d->consumer_seq;
    for (UINT i = 0; i < n; i++) {
      if (blobs[i] && blobs[i]->blob_cons.active && blobs[i]->blob_cons.seq < sseq)
        sseq = blobs[i]->blob_cons.seq;
    }
    d->submitting_seq = sseq;
  }
  d->exec_submitting++;
  gfxConsumerSyncLocked(d);
  for (UINT i = 0; i < n; i++) {
    if (blobs[i] && allocs[i]) {
      gfxLifeAdd(&allocs[i]->o);
      allocs[i]->inflight++;
    }
    pinned = i + 1;
  }
  gfxLateViewsLocked(d);
  gfxUnlock(d);
  finishUsedPsosUnlocked(d, used2, nused2, used2_s, wait_start_ns, &exec_logs);

  for (UINT i = 0; i < n; ) {
    if (!blobs[i]) { i++; continue; }
    // Group a maximal contiguous run [i, run_end) where subsequent lists have no aliasing activations.
    // This saves per-list texSync/gfxLock/exec-wake/command-buffer commits and enables
    // exec to coalesce all lists in ExecuteCommandLists(n, lists) into one Metal 4 command buffer.
    UINT run_end = i + 1;
    while (run_end < n && run_end - i < 64) {   // SUB_ARR_MAX: every list of a run has its position
      if (reads_behind_write(d, blobs, i, run_end)) break;
      if (blobs[run_end] && blobs[run_end]->nactivate) break;
      if (tm_copies_over(d->tm, blobs, i, run_end)) break;   // its hold, or its aliasing barrier, brings the surface's bytes home, so the draw has to be marked first
      run_end++;
    }
    // Outside gfxLock(d): activate + sync global texture coherence onto MAINT once per run.
    {
      for (uint32_t k = 0; k < blobs[i]->nactivate; k++) texActivate(d->tex, blobs[i]->activate[k]);
      sync_tex_all(d);
      // Settle any lazily-deferred RO textures directly used by CopyTextureRegion / CopyResource /
      // Blit / Scale in this run strictly BEFORE submitting the GPU commands (ordered on MAINT via need_maint_seq).
      for (UINT j = i; j < run_end; j++) {
        const GfxBlob *b = blobs[j];
        if (!b || !b->nsync_tex) continue;
        for (uint32_t k = 0; k < b->nsync_tex; k++) {
          texRevive(d->tex, b->sync_tex[k]);
          (void)texSyncOneMipsCause(d->tex, b->sync_tex[k], UINT32_MAX, TEX_REVIVE_QUEUE, emit_queue_sync_one_cb, d->exec);
        }
      }
      // In-lane explicit-use H probes on q->index right after uploads and before title ops.
      XnH *h_use = xnHGlobal();
      if (h_use) {
        uint32_t uh[16], nuh = 0;
        for (UINT j = i; j < run_end && nuh < 16; j++) {
          const GfxBlob *b = blobs[j];
          if (!b) continue;
          for (uint32_t p = 0; p < b->s.npasses && nuh < 16; p++) {
            const ExecPass *ps = &b->s.passes[p];
            for (int c = 0; c < 8 && nuh < 16; c++) {
              if (ps->color[c].texture && ps->color[c].load == EXEC_LOAD) {
                uint32_t t = ps->color[c].texture, f = 0;
                for (uint32_t u = 0; u < nuh; u++) if (uh[u] == t) { f = 1; break; }
                if (!f) uh[nuh++] = t;
              }
            }
            if (ps->depth.texture && ps->depth.load == EXEC_LOAD && nuh < 16) {
              uint32_t t = ps->depth.texture, f = 0;
              for (uint32_t u = 0; u < nuh; u++) if (uh[u] == t) { f = 1; break; }
              if (!f) uh[nuh++] = t;
            }
          }
          for (uint32_t c = 0; c < b->s.ncopies && nuh < 16; c++) {
            uint32_t t = b->s.copies[c].from_texture;
            if (t) {
              uint32_t f = 0;
              for (uint32_t u = 0; u < nuh; u++) if (uh[u] == t) { f = 1; break; }
              if (!f) uh[nuh++] = t;
            }
          }
        }
        for (uint32_t u = 0; u < nuh; u++)
          xnHProbeInLane(h_use, q->index, uh[u], XN_H_CLS_USE, 0, 0);
      }
    }

    const XnTmOps *tm = d->tm;
    span_t0 = xnSpanT0();
    if (tm) {   // held until everything of the run is queued
      for (UINT j = i; j < run_end; j++) if (blobs[j]) for (uint32_t k = 0; k < blobs[j]->ntm_act; k++) tm->barrier(tm->g, blobs[j]->tm_act[k]);
      for (UINT j = i; j < run_end; j++) if (blobs[j]) tm->hold(tm->g, blobs[j]->tm_use, blobs[j]->ntm_use);
      tm->sync(tm->g);
    }
    xnSpanEnd("ecl_textures", 0, span_t0);

    int abort_run = 0;
    // The last: a list that copied_next or an aliasing barrier below may split.
    int batched = (run_end - i > 1u) || (blobs[i]->nwaits > 0) || (tm && (blobs[i]->ntm_into || blobs[i]->ntm_over));
    // Every twin written so far in this batch. It grows: a later raw
    // reader's in-lane export would miss an overlapping writer that is not in it.
    GfxWrote bw_stack[128];
    GfxWroteSet bw;
    gfx_wrote_init(&bw, bw_stack, 128);
    GfxWrote drawn_stack[64];
    GfxWroteSet drawn;   // in this run, for raw_uploads
    gfx_wrote_init(&drawn, drawn_stack, 64);
    uint32_t raw_ops = 0;
    for (UINT j = i; j < run_end; j++) raw_ops += blobs[j] ? blobs[j]->nraw_ops : 0;
    for (UINT j = i; raw_ops && j < run_end; j++) for (uint32_t k = 0; blobs[j] && k < blobs[j]->nwritten; k++) gfx_wrote_add(&drawn, blobs[j]->written[k]);
    // sub_arrival[j - i] = execArrivalEpoch read right after blobs[j]'s SUBMIT items were put (before any
    // later blob): an arrival bound of every item holding blobs[j]'s writes. 0 = unknown (stamped now: conservative).
    enum { SUB_ARR_MAX = 64 };
    uint64_t sub_arrival[SUB_ARR_MAX];
    memset(sub_arrival, 0, sizeof sub_arrival);
    // What the shaders of each list may have written although it names only some levels: may[may_at[j - i], may_at[j - i + 1]).
    GfxMaybe may = {0};
    uint32_t may_s[33], *may_at = run_end - i <= 32 ? may_s : malloc((run_end - i + 1) * sizeof *may_at);
    if (!may_at) abort();
    for (UINT j = i; j < run_end; j++) {   // all first: an upload behind one list asks what the next ones store
      const GfxBlob *b = blobs[j];
      may_at[j - i] = may.n;
      if (b && b->nuav_moves) gfx_uav_list(&d->uav_levels, b->uav_moves, b->nuav_moves, b->stored, &may);
    }
    may_at[run_end - i] = may.n;
    for (uint32_t k = 0; raw_ops && k < may.n; k++) gfx_wrote_add(&drawn, may.v[k].w);
    if (batched) execBatchBegin(d->exec);
    for (UINT j = i; j < run_end; j++) {
      GfxBlob *b = blobs[j];
      GfxAlloc *a = allocs[j];
      if (!b) continue;
      const uint32_t may_from = may_at[j - i];
      // Submit-time in-lane export placement: if this list reads raw guest memory overlapping any
      // PartState::Gpu twin (from a prior submit or an earlier list in this same ExecuteCommandLists
      // batch), export those twin parts in-lane on q->index strictly before this list inside the
      // same Metal 4 command buffer. Open execBatchBegin lazily only when an export is actually needed
      // so single-list raw copies without overlapping Gpu twins pay zero batching overhead.
      if (blobHasRawRead(b)) {
        GpuConvertJob raw_stack[64];
        GfxRawWb rw;
        gfx_raw_wb_init(&rw, raw_stack, 64);
        RawHome home = {.d = d, .b = b, .written = &bw};
        gfx_raw_home(&rw, raw_home_jobs, raw_home_parts, &home);   // never truncated (gfx_raw_export.h)
        if (__builtin_expect(__atomic_load_n(&g_xn_as_check, __ATOMIC_RELAXED), 0)) as_check_note(b, rw.at, rw.n);
        if (rw.n) {
          if (b->s.nbuild_as) {   // counter a34 of xn_hunt.h: what a ray build reads was not written in this list, so the old texture bytes may cover it
            uint32_t k = 0;
            while (k < b->s.nops && b->s.ops[k].op != EXEC_OP_DISPATCH && b->s.ops[k].op != EXEC_OP_BUILD_AS) k++;
            xnHunt(XN_HUNT_A34_OF);
            if (k < b->s.nops && b->s.ops[k].op == EXEC_OP_BUILD_AS) xnHuntCase(XN_HUNT_A34, rw.at[0].va, rw.n);
          }
          if (!batched) { execBatchBegin(d->exec); batched = 1; }
          raw_home_count(d, &rw);
          execConvertAsyncOnQueue(d->exec, q->index, rw.at, rw.n, home.rc ? raw_commit_on_submit : NULL, home.rc);
          atomic_fetch_add_explicit(&g_raw_lists, 1, memory_order_relaxed);
          atomic_fetch_add_explicit(&g_raw_jobs, rw.n, memory_order_relaxed);
        } else if (home.rc) raw_commit_on_submit(home.rc, 0);   // all came home by another way meanwhile: nothing to mark
        if (rw.grew) atomic_fetch_add_explicit(&g_raw_grew, rw.grew, memory_order_relaxed);
        gfx_raw_wb_free(&rw);
      }
      int refused = 0;
      const int raws = b->nraw_ops != 0;
      gfxLock(d);
      uint32_t over = 0;
      for (uint32_t k = 0, from = 0, more; k <= b->nwaits && !refused; k += !more) { // split stream at Wait32/64BitValueX points
        const uint32_t end = k < b->nwaits ? b->waits[k].op : b->s.nops;
        uint32_t to = end;
        // And in front of a copy into one of its textures over a surface that this list has drawn before (tmOver
        // in gfx_cmdlist.c). As at an aliasing barrier, the surface counts as written now, its bytes come home and its claim ends.
        if (tm && over < b->ntm_over && b->tm_over[over].op <= from) {
          gfxUnlock(d);
          over = tm_over_here(d, q, b, over, from, may.v + may_from, may_at[j - i + 1] - may_from);
          gfxLock(d);
        }
        if (tm && over < b->ntm_over && b->tm_over[over].op < to) to = b->tm_over[over].op;
        // And behind the copies into its textures. What comes next may write that memory, or tell somebody
        // who does, so the copied bytes have to be on their way back to it by then.
        if (tm && b->ntm_into) to = tm->copied_next(tm->g, b->tm_into, b->ntm_into, &b->s, from, to);
        // And behind a write by address into a surface's memory that a draw follows (raw_uploads).
        if (raws && b->ndrawn) { gfxUnlock(d); const uint64_t t0 = raw_clock(0); to = raw_next(d, b, &drawn, from, to); raw_clock(t0); gfxLock(d); }
        const int work = to > from || (!b->nwaits && !b->s.nops);
        more = to < end;
        if (work) {
          GfxSubmit *s = calloc(1, sizeof *s);
          if (!s) { gfxFault(d, "memory", W, "out of memory"); refused = 1; break; }
          s->s = b->s; s->alloc = a;
          s->va_spans = b->va_spans; s->nva_spans = b->nva_spans;
          s->has_indirect_va = b->has_indirect_va;
          if (!patchSubmitPso(d, s, b, !from)) {
            free(s);
            gfxFault(d, "memory", W, "out of memory");
            refused = 1;
            break;
          }
          if (from < to) s->s.ops += from;
          s->s.nops = to - from;
          refused = (submit(d, q, s, W) != S_OK);
          if (!refused && tm && b->ntm_into) tm->copied_into(tm->g, q->index, b->tm_into, b->ntm_into, &b->s, from, to);
          if (raws && !refused) { gfxUnlock(d); const uint64_t t0 = raw_clock(0); raw_uploads(d, q, (const GfxBlob *const *)blobs, j, run_end, &drawn, from, to); raw_clock(t0); gfxLock(d); }
        }
        from = to;
        if (!more && k < b->nwaits && !refused) {
          const GfxListWait *w = &b->waits[k];
          execWaitLabelPred(d->exec, q->index, w->va, w->bytes, w->bytes == 8 ? w->mask : (w->mask & 0xffffffffu), w->cmp, w->value);
        }
      }
      // An aliasing barrier that joined the last barrier of the list has its place behind all commands.
      if (tm && !refused && over < b->ntm_over) {
        if (gfxNotesOn()) {
          gfxNote(GFX_N_LAST_LISTS);
          for (uint32_t k = over; k < b->ntm_over; k++) if (b->tm_over[k].surface.tex != UINT32_MAX) gfxNote(GFX_N_LAST_MARKS);
        }
        gfxUnlock(d);
        over = tm_over_here(d, q, b, over, UINT32_MAX, may.v + may_from, may_at[j - i + 1] - may_from);
        gfxLock(d);
      }
      if (!refused && j - i < SUB_ARR_MAX) sub_arrival[j - i] = execArrivalEpoch(d->exec);
      gfxUnlock(d);
      if (refused) {
        if (d->cfg.lazy_pso) continue;
        abort_run = 1;
        break;
      }
      ok[j] = 1;
      for (uint32_t k = 0; k < b->nwritten; k++) gfx_wrote_add(&bw, b->written[k]);
      for (uint32_t k = may_from; k < may_at[j - i + 1]; k++) gfx_wrote_add(&bw, may.v[k].w);
    }
    {
      // The barriers of a list that was refused, and of those behind it, never ran: what they said about levels is forgotten, so these count
      // as writable again.
      for (UINT j = i; j < run_end; j++) for (uint32_t k = 0; !ok[j] && blobs[j] && k < blobs[j]->nuav_moves; k++) gfx_uav_forget(&d->uav_levels, blobs[j]->uav_moves[k].tex);
      for (UINT j = i; j < run_end; j++) {
        if (!ok[j]) continue;
        GfxBlob *b = blobs[j];
        const uint64_t stamp = j - i < SUB_ARR_MAX ? sub_arrival[j - i] : 0;
        const uint32_t from = may_at[j - i], n_may = may_at[j - i + 1] - from;
#define MAYBE(k) (n_may && b->written_uav && b->written_uav[k] && !handed_over(b, b->ntm_over, b->written[k].tex))
#define DONE(k) (b->written_over && b->written_over[k])
        for (uint32_t k = 0; k < b->nwritten; k++) {
          if (DONE(k)) continue;
          int again = 0;
          if (MAYBE(k)) for (uint32_t m = 0; m < k && !again; m++) again = MAYBE(m) && !DONE(m) && b->written[m].tex == b->written[k].tex;
          mark_wrote(d, &b->written[k], MAYBE(k), again, may.v + from, n_may, stamp);   // tag 1
        }
#undef MAYBE
#undef DONE
      }
    }
    if (bw.grew) atomic_fetch_add_explicit(&g_bw_grew, bw.grew, memory_order_relaxed);
    gfx_wrote_free(&bw);
    gfx_wrote_free(&drawn);
    if (tm) for (UINT j = i; j < run_end; j++) if (ok[j]) tm_report(d, q, blobs[j], j - i < SUB_ARR_MAX ? sub_arrival[j - i] : 0);
    if (batched) execBatchEnd(d->exec);
    if (tm) for (UINT j = i; j < run_end; j++) if (blobs[j]) tm->let_go(tm->g, blobs[j]->tm_use, blobs[j]->ntm_use);

    for (UINT j = i; j < run_end; j++) {
      if (!ok[j]) continue;
      GfxBlob *b = blobs[j];
      {
        // What it wrote by address (CopyBufferRegion, Fill, CopyFromTexture, raw Clear, Resolve, Label): placed twins take it
        // again, and surfaces lose their claim on it. BuildAS/CopyAS: the size is an estimate, so claims stay.
        const uint64_t at = j - i < SUB_ARR_MAX && sub_arrival[j - i] ? sub_arrival[j - i] : execArrivalEpoch(d->exec);
        raw_report(d, b, b->s.nops, at, execQueueWaits(d->exec, q->index), may.v + may_at[j - i], may_at[j - i + 1] - may_at[j - i]);
        for (uint32_t k = 0; k < b->s.nbuild_as; k++) {
          if (b->s.build_as[k].dst_va) texInvalidateRawRange(d->tex, b->s.build_as[k].dst_va, 65536ull);
        }
        for (uint32_t k = 0; k < b->s.ncopy_as; k++) {
          if (b->s.copy_as[k].dst_va) texInvalidateRawRange(d->tex, b->s.copy_as[k].dst_va, 65536ull);
        }
      }
    }
    free(may.v);
    if (may_at != may_s) free(may_at);
    if (abort_run) goto cleanup;
    i = run_end;
  }
cleanup:
  gfxLock(d);
  for (uint32_t i = 0; i < pinned; i++) {
    if (ok[i] && blobs[i] && blobs[i]->blob_cons.active) {
      gfxConsumerUnregisterLocked(d, &blobs[i]->blob_cons);
    }
    if (blobs[i] && allocs[i]) {
      allocs[i]->inflight--;
      gfxLifeDrop(&allocs[i]->o);
    }
  }
  uint32_t ndef = 0, ndef_res = 0;
  struct { uint32_t row, gen; } def_s[64], *def = NULL;
  GfxResource *def_res_s[64], **def_res = NULL;
  if (--d->exec_submitting == 0) {
    d->submitting_seq = 0;
    if (d->ndefer_rows) {
      ndef = d->ndefer_rows;
      def = ndef <= 64 ? def_s : malloc(ndef * sizeof *def);
      if (!def) abort();
      memcpy(def, d->defer_rows, ndef * sizeof *def);
      d->ndefer_rows = 0;
    }
    if (d->ndefer_res) {
      ndef_res = d->ndefer_res;
      def_res = ndef_res <= 64 ? def_res_s : malloc(ndef_res * sizeof *def_res);
      if (!def_res) abort();
      memcpy(def_res, d->defer_res, ndef_res * sizeof *def_res);
      d->ndefer_res = 0;
    }
    gfxVaFlushDeferredLocked(d);
  }
  gfxConsumerSyncLocked(d);
  gfxUnlock(d);
  for (uint32_t i = 0; i < ndef; i++) {
    execRowReleaseAfterQueuedGen(d->exec, def[i].row, def[i].gen);
  }
  if (def && def != def_s) free(def);
  pthread_mutex_unlock(&d->queue_mu);
  pthread_mutex_unlock(&q->submit_mu);
  // A large backlog (many placed textures released during the submit window) goes to the serial background
  // retire worker instead of running hundreds of texRemove + mprotect on the render thread (defer_res_offload).
  if (!defer_res_offload(def_res, ndef_res)) {
    for (uint32_t i = 0; i < ndef_res; i++) {
      gfxResourceFinishDeferred(def_res[i]);
    }
  }
  if (def_res && def_res != def_res_s) free(def_res);
  gfxPsoFlushLogBuf(d, &exec_logs);
  if (blobs != blobs_s) free(blobs);
  if (allocs != allocs_s) free(allocs);
  if (ok != ok_s) free(ok);
}

static HRESULT queueSignal(void *This, void *fence, UINT64 v) {
  GfxQueue *q = This; GfxFence *f = gfxAs(fence, K_FENCE);
  if (!f || f->o.dev != q->o.dev) return gfxRefuse(q->o.dev, E_INVALIDARG, "ID3D12CommandQueue::Signal", "bad fence");
  pthread_mutex_lock(&q->submit_mu);
  gfxLock(q->o.dev); if (v > f->cell->hi) f->cell->hi = v; execSignal(q->o.dev->exec, q->index, f->cell->fence, v); gfxUnlock(q->o.dev);
  pthread_mutex_unlock(&q->submit_mu);
  return S_OK;
}
static HRESULT queueWait(void *This, void *fence, UINT64 v) {
  GfxQueue *q = This; GfxFence *f = gfxAs(fence, K_FENCE);
  if (!f || f->o.dev != q->o.dev) return gfxRefuse(q->o.dev, E_INVALIDARG, "ID3D12CommandQueue::Wait", "bad fence");
  pthread_mutex_lock(&q->submit_mu);
  gfxLock(q->o.dev); if (v > f->cell->hi) f->cell->hi = v; execWait(q->o.dev->exec, q->index, f->cell->fence, v); gfxUnlock(q->o.dev);
  pthread_mutex_unlock(&q->submit_mu);
  return S_OK;
}
static HRESULT frequency(void *This, UINT64 *hz) {
  GfxQueue *q = This;
  if (!hz) return E_INVALIDARG;
  *hz = q->o.dev->cfg.timestamp_hz;
  return *hz ? S_OK : gfxRefuse(q->o.dev, E_NOTIMPL, "ID3D12CommandQueue::GetTimestampFrequency", "GfxConfig.timestamp_hz is 0");
}
static HRESULT calibration(void *This, UINT64 *g, UINT64 *c) {
  return gfxRefuse(((GfxObj *)This)->dev, E_NOTIMPL, "ID3D12CommandQueue::GetClockCalibration", "not implemented");
}
static D3D12_COMMAND_QUEUE_DESC *desc(void *This, D3D12_COMMAND_QUEUE_DESC *r) { *r = ((GfxQueue *)This)->desc; return r; }
static void noTiles(void *t, void *a, UINT b, const void *c, const void *e, void *f, UINT g, const UINT *h, const UINT *i, const UINT *j, UINT k) {
  gfxFault(((GfxObj *)t)->dev, "notimpl", "ID3D12CommandQueue::UpdateTileMappings", "not implemented");
}
static void noCopyTiles(void *t, void *a, const void *b, void *c, const void *e, const void *f, UINT g) {
  gfxFault(((GfxObj *)t)->dev, "notimpl", "ID3D12CommandQueue::CopyTileMappings", "not implemented");
}
// Debug annotations carry no rendering semantics.
static void marker(void *t, UINT a, const void *b, UINT c) {}
static void endEvent(void *t) {}
static const ID3D12CommandQueueVtbl vt = {GFX_VT_CHILD, noTiles, noCopyTiles, execute, marker, marker, endEvent, queueSignal, queueWait, frequency, calibration, desc};

HRESULT gfxCreateQueue(void *This, const D3D12_COMMAND_QUEUE_DESC *p, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateCommandQueue";
  GfxDevice *d = This;
  if (!out) return S_FALSE;
  *out = NULL;
  if (!p || p->NodeMask > 1) return gfxRefuse(d, E_INVALIDARG, W, "bad desc");
  if (p->Type != D3D12_COMMAND_LIST_TYPE_DIRECT && p->Type != D3D12_COMMAND_LIST_TYPE_COMPUTE && p->Type != D3D12_COMMAND_LIST_TYPE_COPY)
    return gfxRefuse(d, E_NOTIMPL, W, "queue type %u", p->Type);
  if (p->Flags & ~1u) return gfxRefuse(d, E_NOTIMPL, W, "flags %x", p->Flags);
  GfxQueue *q = calloc(1, sizeof *q);
  if (!q) return E_OUTOFMEMORY;
  gfxLock(d);
  uint32_t max_q = d->cfg.queues < EXEC_MAPS_QUEUE ? d->cfg.queues : EXEC_MAPS_QUEUE;
  uint32_t i = 0;
  while (i < max_q && d->queue_used >> i & 1) i++;
  if (i < max_q) d->queue_used |= 1u << i;
  gfxUnlock(d);
  if (i >= max_q) { free(q); return gfxRefuse(d, E_OUTOFMEMORY, W, "all %u exec queues are in use", max_q); }
  pthread_mutex_init(&q->submit_mu, NULL);
  pthread_mutex_init(&q->order_mu, NULL);
  pthread_cond_init(&q->order_cv, NULL);
  q->order_next = 0ull;
  q->order_serving = 0ull;
  q->desc = *p; q->index = i;
  ExecQueueType qt = (p->Type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? EXEC_QUEUE_COMPUTE :
                     (p->Type == D3D12_COMMAND_LIST_TYPE_COPY)    ? EXEC_QUEUE_COPY :
                                                                    EXEC_QUEUE_DIRECT;
  execSetQueueType(d->exec, i, qt);
  execQueueReset(d->exec, i);
  gfxObjInit(&q->o, d, K_QUEUE, &vt, destroy);
  return gfxObjOut(&q->o, id, out);
}

// label hooks
static int labelOk(uint64_t va, uint32_t bytes) { return (bytes == 4 || bytes == 8) && va && !(va & (bytes - 1)); }
HRESULT gfxQueueWaitLabel(void *queue, uint64_t va, uint32_t bytes, uint64_t mask, ExecCmp cmp, uint64_t value) {
  GfxQueue *q = gfxAs(queue, K_QUEUE);
  if (!q) return E_INVALIDARG;
  if (!labelOk(va, bytes) || (unsigned)cmp > EXEC_CMP_GT) return gfxRefuse(q->o.dev, E_INVALIDARG, "gfxQueueWaitLabel", "va %llx bytes %u cmp %d", (unsigned long long)va, bytes, (int)cmp);
  uint64_t full = bytes == 8 ? ~0ull : 0xffffffffull;
  pthread_mutex_lock(&q->submit_mu);
  gfxLock(q->o.dev);
  if (cmp == EXEC_CMP_GE && (mask & full) == full) execWaitLabel(q->o.dev->exec, q->index, va, bytes, value);
  else execWaitLabelPred(q->o.dev->exec, q->index, va, bytes, mask, cmp, value);
  gfxUnlock(q->o.dev);
  pthread_mutex_unlock(&q->submit_mu);
  return S_OK;
}
HRESULT gfxQueueWriteLabel(void *queue, uint64_t va, uint32_t bytes, uint64_t value) {
  GfxQueue *q = gfxAs(queue, K_QUEUE);
  if (!q) return E_INVALIDARG;
  GfxDevice *d = q->o.dev;
  if (!labelOk(va, bytes)) return gfxRefuse(d, E_INVALIDARG, "gfxQueueWriteLabel", "va %llx bytes %u", (unsigned long long)va, bytes);
  typedef struct { ExecOp op; ExecLabel l; } One;
  GfxSubmit *s = calloc(1, sizeof *s); One *o = calloc(1, sizeof *o);
  if (!s || !o) { free(s); free(o); return E_OUTOFMEMORY; }
  o->op = (ExecOp){EXEC_OP_LABEL, 0}; o->l = (ExecLabel){va, value, bytes, 0};
  s->own = o; s->s.version = EXEC_VERSION; s->s.nops = s->s.nlabels = 1; s->s.ops = &o->op; s->s.labels = &o->l;
  pthread_mutex_lock(&q->submit_mu);
  gfxLock(d);
  gfxReap(d);
  HRESULT hr = submit(d, q, s, "gfxQueueWriteLabel");
  if (hr == S_OK && d->tm) d->tm->wrote(d->tm->g, q->index, va, bytes, XN_TM_W_RAW, execArrivalEpoch(d->exec));
  gfxUnlock(d);
  pthread_mutex_unlock(&q->submit_mu);
  return hr;
}
uint32_t gfxQueueIndex(void *queue) {
  GfxQueue *q = gfxAs(queue, K_QUEUE);
  return q ? q->index : 0u;
}
typedef struct {
  ExecStream s;
  ExecOp *ops;
  ExecMap *maps;
  uint32_t *pages;
  void (*done)(void *);
  void *done_ctx;
} GfxMapSubmit;
static void map_submit_done(ExecStream *s, void *ctx) {
  (void)s;
  GfxMapSubmit *ms = (GfxMapSubmit *)ctx;
  if (ms->done) ms->done(ms->done_ctx);
  free(ms->ops); free(ms->maps); free(ms->pages); free(ms);
}
HRESULT gfxQueueMapPages(void *queue, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, void (*done)(void *), void *done_ctx) {
  GfxQueue *q = gfxAs(queue, K_QUEUE);
  if (!q) { if (done) done(done_ctx); return E_INVALIDARG; }
  if (!nmaps || !npages) { if (done) done(done_ctx); return S_OK; }
  GfxMapSubmit *ms = calloc(1, sizeof *ms);
  ExecOp *ops = malloc((size_t)nmaps * sizeof(ExecOp));
  ExecMap *mc = malloc((size_t)nmaps * sizeof(ExecMap));
  uint32_t *pc = malloc((size_t)npages * sizeof(uint32_t));
  if (!ms || !ops || !mc || !pc) {
    free(ms); free(ops); free(mc); free(pc);
    if (done) done(done_ctx);
    return E_OUTOFMEMORY;
  }
  for (uint32_t i = 0; i < nmaps; i++) ops[i] = (ExecOp){EXEC_OP_MAP, i};
  memcpy(mc, maps, (size_t)nmaps * sizeof(ExecMap));
  if (pages) memcpy(pc, pages, (size_t)npages * sizeof(uint32_t));
  else for (uint32_t i = 0; i < npages; i++) pc[i] = MEM_NONE;
  ms->ops = ops; ms->maps = mc; ms->pages = pc; ms->done = done; ms->done_ctx = done_ctx;
  ms->s = (ExecStream){.version = EXEC_VERSION, .nops = nmaps, .ops = ops, .nmaps = nmaps, .maps = mc,
                       .npage_list = npages, .page_list = pc, .done = map_submit_done, .ctx = ms};
  pthread_mutex_lock(&q->submit_mu);
  gfxLock(q->o.dev);
  uint64_t sub = execSubmit(q->o.dev->exec, q->index, &ms->s);
  gfxUnlock(q->o.dev);
  pthread_mutex_unlock(&q->submit_mu);
  if (!sub) {
    if (done) done(done_ctx);
    free(ops); free(mc); free(pc); free(ms);
    return E_FAIL;
  }
  return S_OK;
}

HRESULT gfxCopyPageMappingsBatch(uint32_t count, uint64_t batches_va,
                                 uint64_t pool_va, uint32_t pool_pages,
                                 uint32_t flags, uint64_t page_size,
                                 uint32_t page_none,
                                 GfxPageMapCounters *counters,
                                 const GfxPageMapOps *ops,
                                 uint32_t *out_mapped_pages,
                                 uint64_t *out_first_va,
                                 uint32_t *out_first_pg) {
  if (out_mapped_pages) *out_mapped_pages = 0u;
  if (out_first_va) *out_first_va = 0ull;
  if (out_first_pg) *out_first_pg = page_none;
  if (!ops || !ops->read_guest || !ops->page_at || !ops->submit_scatter || page_size == 0u) {
    return E_INVALIDARG;
  }

  if (counters) {
    atomic_fetch_add_explicit(&counters->calls, 1u, memory_order_relaxed);
    if (flags == GFX_PAGE_MAP_FLAG_NONE) {
      atomic_fetch_add_explicit(&counters->flag_none, 1u, memory_order_relaxed);
    }
    if (flags & GFX_PAGE_MAP_FLAG_NO_HAZARD) {
      atomic_fetch_add_explicit(&counters->no_hazard, 1u, memory_order_relaxed);
    }
  }

  uint32_t unknown = flags & ~GFX_PAGE_MAP_FLAG_KNOWN_MASK;
  if (unknown != 0u) {
    uint64_t unk_n = counters
        ? (atomic_fetch_add_explicit(&counters->unknown_flags, 1u, memory_order_relaxed) + 1u)
        : 1u;
    if (ops->log_msg && (unk_n <= 16u || (unk_n & (unk_n - 1u)) == 0u)) {
      char msg[192];
      snprintf(msg, sizeof msg,
               "[CopyPageMappingsBatchX] unknown_flags=0x%x (flags=0x%x, count=%u, hits=%llu)",
               unknown, flags, count, (unsigned long long)unk_n);
      ops->log_msg(ops->ctx, msg);
    }
  }

  if (flags & GFX_PAGE_MAP_FLAG_2MB_PAGES) {
    uint64_t ref_n = counters
        ? (atomic_fetch_add_explicit(&counters->refused_2mb, 1u, memory_order_relaxed) + 1u)
        : 1u;
    if (ops->log_msg && (ref_n <= 32u || (ref_n & (ref_n - 1u)) == 0u)) {
      char msg[192];
      snprintf(msg, sizeof msg,
               "[CopyPageMappingsBatchX] REFUSED D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES "
               "(flags=0x%x, count=%u, refused_2mb=%llu) -> E_NOTIMPL",
               flags, count, (unsigned long long)ref_n);
      ops->log_msg(ops->ctx, msg);
    }
    return E_NOTIMPL;
  }

  if (!count) return S_OK;
  if (!batches_va || (size_t)count > SIZE_MAX / sizeof(GfxPageMapBatch)) return E_INVALIDARG;

  GfxPageMapBatch *batches = malloc((size_t)count * sizeof *batches);
  if (!batches) return E_OUTOFMEMORY;
  if (ops->read_guest(ops->ctx, batches_va, batches, (size_t)count * sizeof *batches) != 0) {
    free(batches);
    return E_INVALIDARG;
  }

  uint64_t *vas = NULL;
  uint32_t *pgs = NULL;
  size_t n = 0, cap = 0;
  HRESULT hr = S_OK;

  for (uint32_t bi = 0; bi < count && hr == S_OK; bi++) {
    if (!batches[bi].count) continue;
    if (!batches[bi].ranges_va || (size_t)batches[bi].count > SIZE_MAX / sizeof(GfxPageMapRange)) {
      hr = E_INVALIDARG;
      break;
    }
    GfxPageMapRange *ranges = malloc((size_t)batches[bi].count * sizeof *ranges);
    if (!ranges) {
      hr = E_OUTOFMEMORY;
      break;
    }
    if (ops->read_guest(ops->ctx, batches[bi].ranges_va, ranges,
                        (size_t)batches[bi].count * sizeof *ranges) != 0) {
      free(ranges);
      hr = E_INVALIDARG;
      break;
    }
    uint64_t dst = batches[bi].destination;
    for (uint32_t ri = 0; ri < batches[bi].count && hr == S_OK; ri++) {
      uint32_t rkind = ranges[ri].kind;
      uint32_t rstart = ranges[ri].start;
      uint32_t rcnt = ranges[ri].count;
      if ((uint64_t)rcnt > UINT64_MAX / page_size) { hr = E_INVALIDARG; break; }
      uint64_t len = (uint64_t)rcnt * page_size;
      if (rkind == 3u) {
        if (counters) atomic_fetch_add_explicit(&counters->skip_ranges, 1u, memory_order_relaxed);
        if (dst > UINT64_MAX - len) { hr = E_INVALIDARG; break; }
        dst += len;
        continue;
      }
      if (rcnt == 0u) continue;
      if (!dst || (dst % page_size) != 0u || dst > UINT64_MAX - len) { hr = E_INVALIDARG; break; }
      if (rkind != 0u && rkind != 1u && rkind != 2u) { hr = E_INVALIDARG; break; }
      if (rkind == 0u || rkind == 1u) {
        uint32_t need = (rkind == 1u) ? 1u : rcnt;
        uint64_t end_idx = (uint64_t)rstart + (uint64_t)need;
        if (!pool_va || (pool_va % page_size) != 0u || end_idx > (uint64_t)pool_pages ||
            (end_idx - 1u) > (UINT64_MAX - pool_va) / page_size) {
          hr = E_INVALIDARG;
          break;
        }
      }
      if ((size_t)rcnt > (size_t)UINT32_MAX - n) { hr = E_INVALIDARG; break; }
      if (n + (size_t)rcnt > cap) {
        size_t nc = cap ? cap * 2u : 256u;
        while (nc < n + (size_t)rcnt) {
          if (nc > SIZE_MAX / 2u) { nc = n + (size_t)rcnt; break; }
          nc *= 2u;
        }
        if (nc > SIZE_MAX / sizeof *vas || nc > SIZE_MAX / sizeof *pgs) {
          hr = E_OUTOFMEMORY;
          break;
        }
        uint64_t *nv = realloc(vas, nc * sizeof *nv);
        if (!nv) { hr = E_OUTOFMEMORY; break; }
        vas = nv;
        uint32_t *np = realloc(pgs, nc * sizeof *np);
        if (!np) { hr = E_OUTOFMEMORY; break; }
        pgs = np;
        cap = nc;
      }
      for (uint32_t k = 0; k < rcnt; k++) {
        uint32_t pg = page_none;
        if (rkind == 0u || rkind == 1u) {
          uint64_t src_va = pool_va + ((uint64_t)rstart + (rkind == 1u ? 0ull : (uint64_t)k)) * page_size;
          pg = ops->page_at(ops->ctx, src_va);
          if (pg == page_none) { hr = E_INVALIDARG; break; }
        }
        vas[n] = dst + (uint64_t)k * page_size;
        pgs[n] = pg;
        n++;
      }
      dst += len;
    }
    free(ranges);
  }
  free(batches);

  if (hr == S_OK && n > 0) {
    if (out_mapped_pages) *out_mapped_pages = (uint32_t)n;
    if (out_first_va) *out_first_va = vas[0];
    if (out_first_pg) *out_first_pg = pgs[0];
    int rc = ops->submit_scatter(ops->ctx, vas, pgs, (uint32_t)n);
    if (rc != 0) hr = E_INVALIDARG;
  }
  free(vas);
  free(pgs);
  return hr;
}

// PIX marker slot counts & lightweight text pass label decoder

size_t gfxPixDecodeLabel(uint32_t metadata, const void *data, uint32_t size,
                         char *out, size_t out_cap) {
  if (!out || out_cap == 0u) return 0u;
  out[0] = '\0';
  if (!data || size == 0u) return 0u;
  size_t max_out = out_cap - 1u;
  size_t pos = 0u;
  if (metadata == GFX_PIX_META_ANSI) {
    const unsigned char *p = (const unsigned char *)data;
    for (uint32_t i = 0; i < size && pos < max_out; i++) {
      unsigned char ch = p[i];
      if (ch == 0u) break;
      out[pos++] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : ' ';
    }
  } else if (metadata == GFX_PIX_META_UNICODE) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t pairs = size / 2u;
    for (uint32_t i = 0; i < pairs && pos < max_out; i++) {
      uint16_t wc = (uint16_t)p[i * 2u] | ((uint16_t)p[i * 2u + 1u] << 8);
      if (wc == 0u) break;
      out[pos++] = (wc >= 0x20u && wc < 0x7Fu) ? (char)wc : (wc >= 0x80u ? '?' : ' ');
    }
  } else {
    // PIX3 binary blobs (meta=2) are not decoded.
    return 0u;
  }
  while (pos > 0u && out[pos - 1u] == ' ') pos--;
  out[pos] = '\0';
  return pos;
}

static void pixRecordSampleLabel(GfxPixCounters *c, const char *label) {
  if (!c || !label || !label[0]) return;
  if (atomic_load_explicit(&c->sample_count, memory_order_acquire) >= GFX_PIX_SAMPLE_LABELS) return;
  while (atomic_exchange_explicit(&c->sample_lock, 1u, memory_order_acquire) != 0u) {
    sched_yield();
  }
  uint32_t n = atomic_load_explicit(&c->sample_count, memory_order_relaxed);
  int dup = 0;
  for (uint32_t i = 0; i < n && i < GFX_PIX_SAMPLE_LABELS; i++) {
    if (strcmp(c->sample_labels[i], label) == 0) { dup = 1; break; }
  }
  if (!dup && n < GFX_PIX_SAMPLE_LABELS) {
    snprintf(c->sample_labels[n], GFX_PIX_LABEL_MAX, "%s", label);
    atomic_store_explicit(&c->sample_count, n + 1u, memory_order_release);
  }
  atomic_store_explicit(&c->sample_lock, 0u, memory_order_release);
}

void gfxPixRecordCall(GfxPixCounters *c, int is_queue, uint32_t slot,
                      uint32_t metadata, const void *data, uint32_t size,
                      char *out_label, size_t out_cap) {
  if (out_label && out_cap > 0u) out_label[0] = '\0';
  if (!c) return;
  int has_meta_payload = 0;
  if (is_queue) {
    if (slot >= 11u && slot <= 15u) {
      atomic_fetch_add_explicit(&c->queue_slots[slot - 11u], 1u, memory_order_relaxed);
      if (slot == 11u || slot == 12u) has_meta_payload = 1;
    }
  } else {
    if (slot >= 56u && slot <= 60u) {
      atomic_fetch_add_explicit(&c->list_slots[slot - 56u], 1u, memory_order_relaxed);
      if (slot == 56u || slot == 57u) has_meta_payload = 1;
    }
  }
  if (!has_meta_payload) return;
  uint32_t mb = metadata <= 2u ? metadata : 3u;
  atomic_fetch_add_explicit(&c->meta_counts[mb], 1u, memory_order_relaxed);
  char tmp[GFX_PIX_LABEL_MAX];
  size_t len = gfxPixDecodeLabel(metadata, data, size, tmp, sizeof tmp);
  if (len > 0u) {
    atomic_fetch_add_explicit(&c->decoded_labels, 1u, memory_order_relaxed);
    pixRecordSampleLabel(c, tmp);
    if (out_label && out_cap > 0u) {
      snprintf(out_label, out_cap, "%s", tmp);
    }
  }
}

// XNTB v1 thumbnail wire format & 64-frame flash record ring

static void lePut32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void lePut64(uint8_t *p, uint64_t v) {
  lePut32(p, (uint32_t)(v & 0xFFFFFFFFu));
  lePut32(p + 4, (uint32_t)(v >> 32));
}

static void lePutF32(uint8_t *p, float f) {
  uint32_t u = 0;
  memcpy(&u, &f, sizeof u);
  lePut32(p, u);
}

static uint32_t leGet32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t leGet64(const uint8_t *p) {
  return (uint64_t)leGet32(p) | ((uint64_t)leGet32(p + 4) << 32);
}

static float leGetF32(const uint8_t *p) {
  uint32_t u = leGet32(p);
  float f = 0.0f;
  memcpy(&f, &u, sizeof f);
  return f;
}

int gfxDxgiFormatIsHdr(uint32_t dxgi_fmt) {
  // True DXGI float/HDR formats: R32G32B32A32_FLOAT(2), R16G16B16A16_FLOAT(10),
  // R10G10B10A2_UNORM(24), R11G11B10_FLOAT(26).
  return (dxgi_fmt == 2u || dxgi_fmt == 10u || dxgi_fmt == 24u || dxgi_fmt == 26u) ? 1 : 0;
}

int gfxThumbWriteFileHeader(FILE *fp) {
  if (!fp) return -1;
  uint8_t buf[GFX_THUMB_FILE_HDR_SIZE];
  memset(buf, 0, sizeof buf);
  memcpy(buf, "XNTB", 4);
  lePut32(buf + 4,  GFX_THUMB_VERSION);
  lePut32(buf + 8,  GFX_THUMB_WIDTH);
  lePut32(buf + 12, GFX_THUMB_HEIGHT);
  lePut32(buf + 16, GFX_THUMB_REC_BYTES);
  lePut32(buf + 20, GFX_THUMB_COLORSPACE_BT601_FULL);
  lePut64(buf + 24, 0ull);
  return (fwrite(buf, 1, sizeof buf, fp) == sizeof buf && !ferror(fp)) ? 0 : -1;
}

int gfxThumbReadFileHeader(FILE *fp, GfxThumbFileHeader *out) {
  if (!fp || !out) return -1;
  uint8_t buf[GFX_THUMB_FILE_HDR_SIZE];
  if (fread(buf, 1, sizeof buf, fp) != sizeof buf) return -1;
  memcpy(out->magic, buf, 4);
  out->version      = leGet32(buf + 4);
  out->width        = leGet32(buf + 8);
  out->height       = leGet32(buf + 12);
  out->record_bytes = leGet32(buf + 16);
  out->colorspace   = leGet32(buf + 20);
  out->flags        = leGet64(buf + 24);
  if (memcmp(out->magic, "XNTB", 4) != 0 ||
      out->version != GFX_THUMB_VERSION ||
      out->width != GFX_THUMB_WIDTH ||
      out->height != GFX_THUMB_HEIGHT ||
      out->record_bytes != GFX_THUMB_REC_BYTES ||
      out->colorspace != GFX_THUMB_COLORSPACE_BT601_FULL ||
      out->flags != 0ull) {
    return -1;
  }
  return 0;
}

int gfxThumbWriteRecord(FILE *fp, const GfxThumbFrameHeader *hdr,
                        const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES]) {
  if (!fp || !hdr || !ycbcr) return -1;
  uint8_t buf[GFX_THUMB_REC_HDR_SIZE];
  memset(buf, 0, sizeof buf);
  lePut64(buf + 0,  hdr->frame_id);
  lePut64(buf + 8,  hdr->displayed_frame_id);
  lePut64(buf + 16, hdr->ticket);
  lePut32(buf + 24, hdr->src_w);
  lePut32(buf + 28, hdr->src_h);
  lePut32(buf + 32, hdr->nan_inf_count);
  lePutF32(buf + 36, isfinite(hdr->saturated_frac) ? hdr->saturated_frac : 0.0f);
  lePutF32(buf + 40, isfinite(hdr->mean_luma) ? hdr->mean_luma : 0.0f);
  lePutF32(buf + 44, isfinite(hdr->laplacian_var) ? hdr->laplacian_var : 0.0f);
  const int finite = isfinite(hdr->saturated_frac) && isfinite(hdr->mean_luma) && isfinite(hdr->laplacian_var);
  lePut32(buf + 48, hdr->flags | (finite ? 0u : GFX_THUMB_FLAG_NOT_FINITE));
  // reserved[0..2] at bytes 52..63 are ALWAYS explicitly zero-filled.
  lePut32(buf + 52, 0u);
  lePut32(buf + 56, 0u);
  lePut32(buf + 60, 0u);
  if (fwrite(buf, 1, sizeof buf, fp) != sizeof buf) return -1;
  if (fwrite(ycbcr, 1, GFX_THUMB_PIXELS_BYTES, fp) != GFX_THUMB_PIXELS_BYTES) return -1;
  return ferror(fp) ? -1 : 0;
}

int gfxThumbReadRecord(FILE *fp, GfxThumbFrameHeader *out_hdr,
                       uint8_t out_ycbcr[GFX_THUMB_PIXELS_BYTES]) {
  if (!fp || !out_hdr || !out_ycbcr) return -1;
  uint8_t buf[GFX_THUMB_REC_HDR_SIZE];
  if (fread(buf, 1, sizeof buf, fp) != sizeof buf) return -1;
  if (fread(out_ycbcr, 1, GFX_THUMB_PIXELS_BYTES, fp) != GFX_THUMB_PIXELS_BYTES) return -1;
  out_hdr->frame_id           = leGet64(buf + 0);
  out_hdr->displayed_frame_id = leGet64(buf + 8);
  out_hdr->ticket             = leGet64(buf + 16);
  out_hdr->src_w              = leGet32(buf + 24);
  out_hdr->src_h              = leGet32(buf + 28);
  out_hdr->nan_inf_count      = leGet32(buf + 32);
  out_hdr->saturated_frac     = leGetF32(buf + 36);
  out_hdr->mean_luma          = leGetF32(buf + 40);
  out_hdr->laplacian_var      = leGetF32(buf + 44);
  out_hdr->flags              = leGet32(buf + 48);
  out_hdr->reserved[0]        = leGet32(buf + 52);
  out_hdr->reserved[1]        = leGet32(buf + 56);
  out_hdr->reserved[2]        = leGet32(buf + 60);
  if ((out_hdr->flags & ~GFX_THUMB_FLAG_ALL_KNOWN) != 0u) return -1;
  if (out_hdr->reserved[0] != 0u || out_hdr->reserved[1] != 0u || out_hdr->reserved[2] != 0u) return -1;
  if (!isfinite(out_hdr->saturated_frac) || !isfinite(out_hdr->mean_luma) || !isfinite(out_hdr->laplacian_var)) return -1;
  return 0;
}

void gfxThumbComputeStats(const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES],
                          const uint32_t *gpu_tile_dark,
                          const uint32_t *gpu_tile_pixels,
                          float *out_mean_luma,
                          float *out_laplacian_var,
                          float out_tile_luma[GFX_TILE_COUNT],
                          float out_tile_dark_frac[GFX_TILE_COUNT]) {
  if (!ycbcr) return;
  double tile_sum[GFX_TILE_COUNT];
  uint32_t tile_dark_thumb[GFX_TILE_COUNT];
  memset(tile_sum, 0, sizeof tile_sum);
  memset(tile_dark_thumb, 0, sizeof tile_dark_thumb);

  // Active ROI excludes top/bottom 10 rows (letterbox bars: 10/90 == 120/1080).
  double roi_sum = 0.0;
  uint64_t roi_cnt = 0;
  for (uint32_t y = 0; y < GFX_THUMB_HEIGHT; y++) {
    uint32_t tr = y / 10u;
    for (uint32_t x = 0; x < GFX_THUMB_WIDTH; x++) {
      uint8_t luma = ycbcr[(y * GFX_THUMB_WIDTH + x) * 3u];
      uint32_t ti = tr * GFX_TILE_COLS + (x / 10u);
      tile_sum[ti] += (double)luma;
      if (luma < 8u) tile_dark_thumb[ti]++;
      if (y >= 10u && y < 80u) {
        roi_sum += (double)luma;
        roi_cnt++;
      }
    }
  }
  if (out_mean_luma) *out_mean_luma = roi_cnt ? (float)(roi_sum / (double)roi_cnt) : 0.0f;
  for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) {
    if (out_tile_luma) out_tile_luma[ti] = (float)(tile_sum[ti] / 100.0);
    if (out_tile_dark_frac) {
      if (gpu_tile_dark && gpu_tile_pixels && gpu_tile_pixels[ti] > 0u) {
        uint32_t dk = gpu_tile_dark[ti] > gpu_tile_pixels[ti] ? gpu_tile_pixels[ti] : gpu_tile_dark[ti];
        out_tile_dark_frac[ti] = (float)dk / (float)gpu_tile_pixels[ti];
      } else {
        out_tile_dark_frac[ti] = (float)tile_dark_thumb[ti] / 100.0f;
      }
    }
  }

  // Center-crop Laplacian variance on the 160x90 Y plane (x in [10..150), y in [10..80)).
  if (out_laplacian_var) {
    double sum = 0.0, sq_sum = 0.0;
    uint64_t n = 0;
    for (uint32_t y = 11u; y < 79u; y++) {
      for (uint32_t x = 11u; x < 149u; x++) {
        double c  = (double)ycbcr[(y * GFX_THUMB_WIDTH + x) * 3u];
        double u  = (double)ycbcr[((y - 1u) * GFX_THUMB_WIDTH + x) * 3u];
        double d  = (double)ycbcr[((y + 1u) * GFX_THUMB_WIDTH + x) * 3u];
        double lf = (double)ycbcr[(y * GFX_THUMB_WIDTH + (x - 1u)) * 3u];
        double rt = (double)ycbcr[(y * GFX_THUMB_WIDTH + (x + 1u)) * 3u];
        double lap = -4.0 * c + u + d + lf + rt;
        sum += lap;
        sq_sum += lap * lap;
        n++;
      }
    }
    double mean = n ? (sum / (double)n) : 0.0;
    double var = n ? (sq_sum / (double)n - mean * mean) : 0.0;
    *out_laplacian_var = var > 0.0 ? (float)var : 0.0f;
  }
}

int gfxFlashRingInit(GfxFlashRing *ring) {
  if (!ring) return -1;
  memset(ring, 0, sizeof *ring);
  ring->entries = calloc(GFX_FLASH_RING_CAP, sizeof(GfxFlashEntry));
  if (!ring->entries) return -1;
  return 0;
}

void gfxFlashRingDestroy(GfxFlashRing *ring) {
  if (!ring) return;
  free(ring->entries);
  memset(ring, 0, sizeof *ring);
}

const char *gfxDetectReasonName(uint32_t hit_mask) {
  if (hit_mask & GFX_DETECT_FLASH)    return "flash";
  if (hit_mask & GFX_DETECT_NAN_INF)  return "nan_inf";
  if (hit_mask & GFX_DETECT_BLACK)    return "black";
  if (hit_mask & GFX_DETECT_NEON)     return "neon";
  if (hit_mask & GFX_DETECT_TRIPWIRE) return "tripwire";
  return "none";
}

// JSON has no NaN or infinity. A brightness that is one of them is named, never written as a harmless 0.
static void flashNum(FILE *f, const char *before, float v, int digits, const char *after) {
  if (isfinite(v)) fprintf(f, "%s%.*f%s", before, digits, v, after);
  else fprintf(f, "%s\"%s\"%s", before, isnan(v) ? "nan" : v > 0.0f ? "inf" : "-inf", after);
}

static void sort4f(float v[4]) {
  for (int i = 0; i < 4; i++) {
    for (int j = i + 1; j < 4; j++) {
      if (v[j] < v[i]) { float t = v[i]; v[i] = v[j]; v[j] = t; }
    }
  }
}

int gfxFlashRingPush(GfxFlashRing *ring,
                     const GfxThumbFrameHeader *hdr,
                     const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES],
                     const float tile_luma[GFX_TILE_COUNT],
                     const float tile_dark_frac[GFX_TILE_COUNT],
                     const GfxFlashTripwireInfo *tw,
                     uint64_t draws,
                     GfxDetectResult *out_immediate,
                     GfxDetectResult *out_flash) {
  if (out_immediate) memset(out_immediate, 0, sizeof *out_immediate);
  if (out_flash) memset(out_flash, 0, sizeof *out_flash);
  if (!ring || !ring->entries || !hdr || !ycbcr) return -1;

  uint32_t slot = ring->head;
  GfxFlashEntry *e = &ring->entries[slot];
  memset(e, 0, sizeof *e);
  e->hdr = *hdr;
  e->hdr.reserved[0] = e->hdr.reserved[1] = e->hdr.reserved[2] = 0u;
  memcpy(e->ycbcr, ycbcr, GFX_THUMB_PIXELS_BYTES);
  if (tile_luma) {
    for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) {
      e->tile_luma[ti] = isfinite(tile_luma[ti]) ? tile_luma[ti] : 0.0f;
      e->tile_bad[ti] |= isfinite(tile_luma[ti]) ? 0u : 1u;
    }
  }
  if (tile_dark_frac) {
    for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) {
      e->tile_dark_frac[ti] = isfinite(tile_dark_frac[ti]) ? tile_dark_frac[ti] : 0.0f;
      e->tile_bad[ti] |= isfinite(tile_dark_frac[ti]) ? 0u : 2u;
    }
  }
  if (!tile_luma || !tile_dark_frac) {
    gfxThumbComputeStats(e->ycbcr, NULL, NULL, NULL, NULL,
                         tile_luma ? NULL : e->tile_luma,
                         tile_dark_frac ? NULL : e->tile_dark_frac);
  }
  e->draws = draws;
  if (tw) {
    e->tw = *tw;
    for (int k = 0; k < 4; k++) {
      uint32_t prev = ring->prev_tw_counts[k];
      e->tw.delta[k] = (tw->counts[k] >= prev) ? (tw->counts[k] - prev) : tw->counts[k];
      ring->prev_tw_counts[k] = tw->counts[k];
    }
    e->tw.row_history[GFX_FLASH_ROW_HIST_MAX - 1u] = '\0';
  }

  ring->head = (ring->head + 1u) % GFX_FLASH_RING_CAP;
  ring->total_pushed++;
  if (ring->count < GFX_FLASH_RING_CAP) ring->count++;

  // Arm gameplay-gated detectors (black, neon) once 3D gameplay begins (finite non-black 3D frame).
  // Requiring draws >= GFX_THUMB_GAMEPLAY_MIN_DRAWS (50) avoids arming on 2D title/menu transitions
  // (e.g. f=1759 draws=22) and matches tools/xnplay/detectors.py's [12.0, 255.01] luma bound.
  if (isfinite(e->hdr.mean_luma) && e->hdr.mean_luma >= 12.0f && e->hdr.mean_luma <= 255.01f &&
      draws >= GFX_THUMB_GAMEPLAY_MIN_DRAWS) {
    ring->gameplay_seen = 1;
  }
  e->gameplay_seen = ring->gameplay_seen;

  int any_hit = 0;

  // 1. Immediate per-frame detectors on newest frame.
  uint32_t imask = GFX_DETECT_NONE;
  if (ring->gameplay_seen && isfinite(e->hdr.mean_luma) && e->hdr.mean_luma < 3.0f) {
    imask |= GFX_DETECT_BLACK;
  }
  if (e->hdr.nan_inf_count > 0u) {
    imask |= GFX_DETECT_NAN_INF;
  }
  if (ring->gameplay_seen && isfinite(e->hdr.saturated_frac) && e->hdr.saturated_frac > 0.0025f) {
    imask |= GFX_DETECT_NEON;
  }
  if ((e->tw.delta[0] | e->tw.delta[1] | e->tw.delta[2] | e->tw.delta[3]) != 0u) {
    imask |= GFX_DETECT_TRIPWIRE;
  }
  if (imask != GFX_DETECT_NONE) {
    e->hdr.flags |= GFX_THUMB_FLAG_DETECTOR_HIT;
    any_hit = 1;
    if (out_immediate) {
      out_immediate->hit_mask = imask;
      out_immediate->hit_frame_id = e->hdr.frame_id;
      out_immediate->hit_ring_pos = slot;
    }
  }

  // 2. Delayed temporal flash detector on center = newest - 2 once 5 contiguous frames exist [t-2, t-1, t, t+1, t+2].
  // Skip evaluation across dropped-frame gaps (non-contiguous frame_id sequence).
  if (ring->count >= 5u) {
    uint32_t s_p2 = slot;
    uint32_t s_p1 = (slot + GFX_FLASH_RING_CAP - 1u) % GFX_FLASH_RING_CAP;
    uint32_t s_c  = (slot + GFX_FLASH_RING_CAP - 2u) % GFX_FLASH_RING_CAP;
    uint32_t s_m1 = (slot + GFX_FLASH_RING_CAP - 3u) % GFX_FLASH_RING_CAP;
    uint32_t s_m2 = (slot + GFX_FLASH_RING_CAP - 4u) % GFX_FLASH_RING_CAP;
    uint64_t f_m2 = ring->entries[s_m2].hdr.frame_id;
    uint64_t f_m1 = ring->entries[s_m1].hdr.frame_id;
    uint64_t f_c  = ring->entries[s_c].hdr.frame_id;
    uint64_t f_p1 = ring->entries[s_p1].hdr.frame_id;
    uint64_t f_p2 = ring->entries[s_p2].hdr.frame_id;
    int contiguous = (f_m1 == f_m2 + 1u) && (f_c == f_m1 + 1u) &&
                     (f_p1 == f_c + 1u)  && (f_p2 == f_p1 + 1u);
    if (contiguous) {
      GfxFlashEntry *ec = &ring->entries[s_c];
      ring->flash_checks_run++;
      uint32_t flash_tiles = 0u, changed_tiles = 0u, worst_tile = 0u;
      float worst_ratio = 2.0f, worst_luma = 0.0f, worst_med = 0.0f;
      float mean_m1 = ring->entries[s_m1].hdr.mean_luma;
      float mean_p1 = ring->entries[s_p1].hdr.mean_luma;
      // Dark-flash clause for a V-shaped dip (the same as in tools/xnplay/detectors.py):
      // catches 1-frame dark-tile corruption (e.g. black face) even when camera motion at t-2/t+2
      // widens the 4-neighbor spread, gated on gameplay_seen + steady [t-1,t+1] frame luma.
      int vdip_window_ok = ec->gameplay_seen &&
                           isfinite(mean_m1) && isfinite(mean_p1) &&
                           fabsf(mean_p1 - mean_m1) <= 15.0f;
      for (uint32_t ti = 0; ti < GFX_TILE_COUNT; ti++) {
        float t0 = ring->entries[s_m2].tile_luma[ti];
        float t1 = ring->entries[s_m1].tile_luma[ti];
        float t3 = ring->entries[s_p1].tile_luma[ti];
        float t4 = ring->entries[s_p2].tile_luma[ti];
        float nb[4] = {t0, t1, t3, t4};
        sort4f(nb);
        float med = 0.5f * (nb[1] + nb[2]);
        float spread = nb[3] - nb[0];
        float tol = fmaxf(12.0f, 0.25f * med);
        float cur = ec->tile_luma[ti];
        if (fabsf(cur - med) > tol) changed_tiles++;
        int med_hit = (med >= 20.0f && spread <= tol && cur < 0.25f * med);
        float mp = 0.5f * (t1 + t3);
        float lo = fminf(t1, t3);
        float vdip_tol = fmaxf(12.0f, 0.20f * mp);
        int vdip_hit = vdip_window_ok &&
                       mp >= 30.0f &&
                       fabsf(t3 - t1) <= vdip_tol &&
                       cur < 0.35f * lo &&
                       (lo - cur) >= 45.0f;
        if (med_hit || vdip_hit) {
          flash_tiles++;
          float ref_luma = med_hit ? med : mp;
          float ratio = cur / ref_luma;
          if (ratio < worst_ratio) {
            worst_ratio = ratio;
            worst_tile = ti;
            worst_luma = cur;
            worst_med = ref_luma;
          }
        }
      }
      if (flash_tiles >= 1u && changed_tiles < (GFX_TILE_COUNT / 2u)) {
        ec->hdr.flags |= GFX_THUMB_FLAG_DETECTOR_HIT;
        any_hit = 1;
        if (out_flash) {
          out_flash->hit_mask = GFX_DETECT_FLASH;
          out_flash->hit_frame_id = ec->hdr.frame_id;
          out_flash->hit_ring_pos = s_c;
          out_flash->flash_tiles = flash_tiles;
          out_flash->changed_tiles = changed_tiles;
          out_flash->worst_tile = worst_tile;
          out_flash->worst_tile_luma = worst_luma;
          out_flash->worst_tile_med = worst_med;
        }
      }
    }
  }
  return any_hit;
}

static void flashJsonEsc(FILE *fp, const char *s) {
  fputc('"', fp);
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      unsigned char ch = *p;
      if (ch == '"') fputs("\\\"", fp);
      else if (ch == '\\') fputs("\\\\", fp);
      else if (ch == '\n') fputs("\\n", fp);
      else if (ch == '\r') fputs("\\r", fp);
      else if (ch == '\t') fputs("\\t", fp);
      else if (ch < 0x20u) fprintf(fp, "\\u%04x", (unsigned)ch);
      else fputc((int)ch, fp);
    }
  }
  fputc('"', fp);
}

static FILE *flashOpenTmpAt(int dirfd, const char *base_name, char *tmp_out, size_t tmp_cap) {
  static _Atomic uint64_t s_ev_nonce = 0;
  uint64_t nonce = atomic_fetch_add_explicit(&s_ev_nonce, 1u, memory_order_relaxed) + 1u;
  int n = snprintf(tmp_out, tmp_cap, ".%s.tmp.%d.%llu", base_name, (int)getpid(), (unsigned long long)nonce);
  if (n < 0 || (size_t)n >= tmp_cap) return NULL;
  int fd = openat(dirfd, tmp_out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK, 0644);
  if (fd < 0) return NULL;
  FILE *fp = fdopen(fd, "wb");
  if (!fp) { close(fd); unlinkat(dirfd, tmp_out, 0); return NULL; }
  return fp;
}

static int flashSyncCloseAt(int dirfd, FILE *fp, const char *tmp_name) {
  int rc = ferror(fp) ? -1 : 0;
  if (fflush(fp) != 0) rc = -1;
  if (rc == 0 && fsync(fileno(fp)) != 0) rc = -1;
  if (fclose(fp) != 0) rc = -1;
  if (rc != 0) {
    unlinkat(dirfd, tmp_name, 0);
    return -1;
  }
  return 0;
}

int gfxFlashDumpEvent(const GfxFlashRing *ring,
                      const char *events_dir,
                      const GfxDetectResult *det,
                      const GfxAlwaysOnSummary *summary,
                      char *out_json_path, size_t json_cap,
                      char *out_thumbs_path, size_t thumbs_cap) {
  if (out_json_path && json_cap) out_json_path[0] = '\0';
  if (out_thumbs_path && thumbs_cap) out_thumbs_path[0] = '\0';
  if (!ring || !ring->entries || !events_dir || !*events_dir || !det) return -1;
  if (det->hit_mask == 0u || (det->hit_mask & ~GFX_DETECT_ALL_KNOWN) != 0u) return -1;
  if (det->hit_ring_pos >= GFX_FLASH_RING_CAP || ring->count == 0u) return -1;

  const GfxFlashEntry *hit = &ring->entries[det->hit_ring_pos];
  if (hit->hdr.frame_id != det->hit_frame_id) return -1;
  const char *reason = gfxDetectReasonName(det->hit_mask);
  if (strcmp(reason, "none") == 0) return -1;

  // Build chronological index order [oldest .. newest] and locate hit_ring_pos.
  uint32_t chrono[GFX_FLASH_RING_CAP];
  uint32_t oldest = (ring->count < GFX_FLASH_RING_CAP) ? 0u : ring->head;
  int hit_idx = -1;
  for (uint32_t i = 0; i < ring->count; i++) {
    uint32_t pos = (oldest + i) % GFX_FLASH_RING_CAP;
    chrono[i] = pos;
    if (pos == det->hit_ring_pos) hit_idx = (int)i;
  }
  if (hit_idx < 0) return -1;

  uint32_t win_n = ring->count < GFX_FLASH_EVENT_THUMBS_MAX ? ring->count : GFX_FLASH_EVENT_THUMBS_MAX;
  int start = hit_idx - (int)(win_n / 2u);
  if (start < 0) start = 0;
  if ((uint32_t)start + win_n > ring->count) start = (int)(ring->count - win_n);

  char thumbs_name[128], json_name[128], thumbs_tmp[192], json_tmp[192];
  char json_path[512], thumbs_path[512];
  int tn = snprintf(thumbs_name, sizeof thumbs_name, "event_f%llu_%s_thumbs.bin",
                    (unsigned long long)hit->hdr.frame_id, reason);
  int jn = snprintf(json_name, sizeof json_name, "event_f%llu_%s.json",
                    (unsigned long long)hit->hdr.frame_id, reason);
  int tp = snprintf(thumbs_path, sizeof thumbs_path, "%s/%s", events_dir, thumbs_name);
  int jp = snprintf(json_path, sizeof json_path, "%s/%s", events_dir, json_name);
  if (tn < 0 || (size_t)tn >= sizeof thumbs_name ||
      jn < 0 || (size_t)jn >= sizeof json_name ||
      tp < 0 || (size_t)tp >= sizeof thumbs_path ||
      jp < 0 || (size_t)jp >= sizeof json_path) {
    return -1;
  }

  // Anchor all event file operations to a verified non-symlink directory FD.
  int dirfd = open(events_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (dirfd < 0) return -1;

  // 1. Write & fsync surrounding up-to-16 thumbnails into a unique temp file before renaming anything.
  FILE *tfp = flashOpenTmpAt(dirfd, thumbs_name, thumbs_tmp, sizeof thumbs_tmp);
  if (!tfp) { close(dirfd); return -1; }
  int trc = gfxThumbWriteFileHeader(tfp);
  for (uint32_t i = 0; i < win_n && trc == 0; i++) {
    const GfxFlashEntry *fe = &ring->entries[chrono[(uint32_t)start + i]];
    trc = gfxThumbWriteRecord(tfp, &fe->hdr, fe->ycbcr);
  }
  if (trc != 0) {
    fclose(tfp);
    unlinkat(dirfd, thumbs_tmp, 0);
    close(dirfd);
    return -1;
  }
  if (flashSyncCloseAt(dirfd, tfp, thumbs_tmp) != 0) {
    close(dirfd);
    return -1;
  }

  // 2. Write & fsync event_f<fno>_<reason>.json into a unique temp file before committing either file.
  FILE *jfp = flashOpenTmpAt(dirfd, json_name, json_tmp, sizeof json_tmp);
  if (!jfp) {
    unlinkat(dirfd, thumbs_tmp, 0);
    close(dirfd);
    return -1;
  }
  GfxAlwaysOnSummary zsum = {0};
  if (!summary) summary = &zsum;

  fprintf(jfp, "{\n");
  fprintf(jfp, "  \"schema\": \"xnative.flash_event/1\",\n");
  fprintf(jfp, "  \"frame_id\": %llu,\n", (unsigned long long)hit->hdr.frame_id);
  fprintf(jfp, "  \"displayed_frame_id\": %llu,\n", (unsigned long long)hit->hdr.displayed_frame_id);
  fprintf(jfp, "  \"reason\": \"%s\",\n", reason);
  fprintf(jfp, "  \"reasons\": [");
  {
    static const struct { uint32_t bit; const char *name; } kR[] = {
      {GFX_DETECT_FLASH,    "flash"},
      {GFX_DETECT_NAN_INF,  "nan_inf"},
      {GFX_DETECT_BLACK,    "black"},
      {GFX_DETECT_NEON,     "neon"},
      {GFX_DETECT_TRIPWIRE, "tripwire"},
    };
    int first = 1;
    for (size_t ri = 0; ri < sizeof kR / sizeof kR[0]; ri++) {
      if (det->hit_mask & kR[ri].bit) {
        fprintf(jfp, "%s\"%s\"", first ? "" : ", ", kR[ri].name);
        first = 0;
      }
    }
  }
  fprintf(jfp, "],\n");
  fprintf(jfp, "  \"detectors_mask\": %u,\n", det->hit_mask);
  fprintf(jfp, "  \"ticket\": %llu,\n", (unsigned long long)hit->hdr.ticket);
  fprintf(jfp, "  \"src_w\": %u,\n", hit->hdr.src_w);
  fprintf(jfp, "  \"src_h\": %u,\n", hit->hdr.src_h);
  fprintf(jfp, "  \"draws\": %llu,\n", (unsigned long long)hit->draws);
  fprintf(jfp, "  \"metrics\": {\n");
  flashNum(jfp, "    \"mean_luma\": ", hit->hdr.mean_luma, 4, ",\n");
  flashNum(jfp, "    \"saturated_frac\": ", hit->hdr.saturated_frac, 6, ",\n");
  fprintf(jfp, "    \"nan_inf_count\": %u,\n", hit->hdr.nan_inf_count);
  flashNum(jfp, "    \"laplacian_var\": ", hit->hdr.laplacian_var, 4, ",\n");
  fprintf(jfp, "    \"flash_tiles\": %u,\n", det->flash_tiles);
  fprintf(jfp, "    \"changed_tiles\": %u,\n", det->changed_tiles);
  fprintf(jfp, "    \"worst_tile\": %u,\n", det->worst_tile);
  flashNum(jfp, "    \"worst_tile_luma\": ", det->worst_tile_luma, 3, ",\n");
  flashNum(jfp, "    \"worst_tile_med\": ", det->worst_tile_med, 3, "\n");
  fprintf(jfp, "  },\n");
  fprintf(jfp, "  \"tripwires\": {\n");
  fprintf(jfp, "    \"counts\": [%u, %u, %u, %u],\n",
          hit->tw.counts[0], hit->tw.counts[1], hit->tw.counts[2], hit->tw.counts[3]);
  fprintf(jfp, "    \"delta\": [%u, %u, %u, %u],\n",
          hit->tw.delta[0], hit->tw.delta[1], hit->tw.delta[2], hit->tw.delta[3]);
  fprintf(jfp, "    \"first_op\": [%u, %u, %u, %u],\n",
          hit->tw.first_op[0], hit->tw.first_op[1], hit->tw.first_op[2], hit->tw.first_op[3]);
  fprintf(jfp, "    \"first_row\": [%u, %u, %u, %u],\n",
          hit->tw.first_row[0], hit->tw.first_row[1], hit->tw.first_row[2], hit->tw.first_row[3]);
  fprintf(jfp, "    \"first_aux0\": [%u, %u, %u, %u],\n",
          hit->tw.first_aux0[0], hit->tw.first_aux0[1], hit->tw.first_aux0[2], hit->tw.first_aux0[3]);
  fprintf(jfp, "    \"first_aux1\": [%u, %u, %u, %u],\n",
          hit->tw.first_aux1[0], hit->tw.first_aux1[1], hit->tw.first_aux1[2], hit->tw.first_aux1[3]);
  fprintf(jfp, "    \"row_history\": ");
  flashJsonEsc(jfp, hit->tw.row_history);
  fprintf(jfp, "\n  },\n");
  fprintf(jfp, "  \"tiles\": {\n");
  fprintf(jfp, "    \"cols\": %u,\n    \"rows\": %u,\n    \"luma\": [", GFX_TILE_COLS, GFX_TILE_ROWS);
  for (uint32_t i = 0; i < GFX_TILE_COUNT; i++) {
    flashNum(jfp, i ? "," : "", hit->tile_bad[i] & 1u ? NAN : hit->tile_luma[i], 2, "");
  }
  fprintf(jfp, "],\n    \"dark_frac\": [");
  for (uint32_t i = 0; i < GFX_TILE_COUNT; i++) {
    flashNum(jfp, i ? "," : "", hit->tile_bad[i] & 2u ? NAN : hit->tile_dark_frac[i], 4, "");
  }
  fprintf(jfp, "]\n  },\n");
  fprintf(jfp, "  \"thumbs_file\": ");
  flashJsonEsc(jfp, thumbs_name);
  fprintf(jfp, ",\n  \"thumbs_frames\": [");
  for (uint32_t i = 0; i < win_n; i++) {
    const GfxFlashEntry *fe = &ring->entries[chrono[(uint32_t)start + i]];
    fprintf(jfp, "%s%llu", i ? "," : "", (unsigned long long)fe->hdr.frame_id);
  }
  fprintf(jfp, "],\n");
  char not_drawn[32] = "\"not measured\"";
  if (summary->drops_measured || summary->draws_not_drawn) snprintf(not_drawn, sizeof not_drawn, "%llu", (unsigned long long)summary->draws_not_drawn);
  fprintf(jfp, "  \"always_on\": {\"frames_submitted\": %llu, \"frames_displayed\": %llu, \"exec_faults\": %llu, \"draws_dropped\": %llu, \"draws_not_drawn\": %s, \"dispatches_dropped\": %llu, \"metal_peak_bytes\": %llu, \"max_exec_lag\": %llu}\n",
          (unsigned long long)summary->frames_submitted,
          (unsigned long long)summary->frames_displayed,
          (unsigned long long)summary->exec_faults,
          (unsigned long long)summary->draws_dropped, not_drawn,
          (unsigned long long)summary->dispatches_dropped,
          (unsigned long long)summary->metal_peak_bytes,
          (unsigned long long)summary->max_exec_lag);
  fprintf(jfp, "}\n");
  if (flashSyncCloseAt(dirfd, jfp, json_tmp) != 0) {
    unlinkat(dirfd, thumbs_tmp, 0);
    close(dirfd);
    return -1;
  }

  // 3. Both temp files are durable on disk; atomically publish thumbs then JSON, then fsync(dirfd).
  if (renameat(dirfd, thumbs_tmp, dirfd, thumbs_name) != 0) {
    unlinkat(dirfd, thumbs_tmp, 0);
    unlinkat(dirfd, json_tmp, 0);
    close(dirfd);
    return -1;
  }
  if (renameat(dirfd, json_tmp, dirfd, json_name) != 0) {
    unlinkat(dirfd, json_tmp, 0);
    unlinkat(dirfd, thumbs_name, 0);
    unlinkat(dirfd, json_name, 0); // never leave a dangling old JSON pointing to unlinked thumbs_name
    (void)fsync(dirfd);
    close(dirfd);
    return -1;
  }
  if (fsync(dirfd) != 0) {
    close(dirfd);
    return -1;
  }
  close(dirfd);

  if (out_json_path && json_cap) snprintf(out_json_path, json_cap, "%s", json_path);
  if (out_thumbs_path && thumbs_cap) snprintf(out_thumbs_path, thumbs_cap, "%s", thumbs_path);
  return 0;
}

// frame pacer (at most N = 2 frames in flight, fixed)

static void pacerAppendMsg(char *buf, size_t cap, const char *detail) {
  if (!buf || cap == 0u || !detail || !detail[0]) return;
  size_t cur = strlen(buf);
  if (cur == 0u) {
    snprintf(buf, cap, "%s", detail);
  } else if (cur + 2u < cap) {
    snprintf(buf + cur, cap - cur, "; %s", detail);
  }
}

static void pacerNoteUnimplLocked(GfxFramePacer *p, uint32_t bit, const char *detail,
                                  char *buf, size_t cap) {
  p->unimpl_total++;
  p->unimpl_mask |= bit;
  if (buf && cap > 0u && detail && detail[0] && !(p->unimpl_logged_mask & bit)) {
    p->unimpl_logged_mask |= bit;
    pacerAppendMsg(buf, cap, detail);
  }
}

static void pacerNoteDiagOnceLocked(GfxFramePacer *p, uint32_t diag_bit, const char *detail,
                                    char *buf, size_t cap) {
  if (!buf || cap == 0u || !detail || !detail[0]) return;
  if (!(p->diag_logged_mask & diag_bit)) {
    p->diag_logged_mask |= diag_bit;
    pacerAppendMsg(buf, cap, detail);
  }
}

static int pacerInCompletedRingLocked(const GfxFramePacer *p, uint64_t tok) {
  if (tok == 0ull) return 0;
  uint32_t n = p->completed_count < GFX_PACER_COMPLETED_CAP ? p->completed_count : GFX_PACER_COMPLETED_CAP;
  for (uint32_t i = 0u; i < n; i++) {
    if (p->completed_tokens[i] == tok) return 1;
  }
  return 0;
}

static int pacerIsCompletedTokenLocked(const GfxFramePacer *p, uint64_t tok) {
  if (tok == 0ull) return 0;
  if (p->contiguous_completed_token > 0ull && tok <= p->contiguous_completed_token) return 1;
  return pacerInCompletedRingLocked(p, tok);
}

static void pacerRecordCompletedTokenLocked(GfxFramePacer *p, uint64_t tok) {
  if (tok == 0ull) return;
  p->completed_tokens[p->completed_head & (GFX_PACER_COMPLETED_CAP - 1u)] = tok;
  p->completed_head++;
  if (p->completed_count < GFX_PACER_COMPLETED_CAP) p->completed_count++;
  while (pacerInCompletedRingLocked(p, p->contiguous_completed_token + 1ull)) {
    p->contiguous_completed_token++;
  }
}

static int pacerInCompletedSeqRingLocked(const GfxFramePacer *p, uint64_t seq) {
  if (seq == 0ull) return 0;
  uint32_t n = p->completed_seq_count < GFX_PACER_COMPLETED_CAP ? p->completed_seq_count : GFX_PACER_COMPLETED_CAP;
  for (uint32_t i = 0u; i < n; i++) {
    if (p->completed_seqs[i] == seq) return 1;
  }
  return 0;
}

static int pacerIsCompletedSeqLocked(const GfxFramePacer *p, uint64_t seq) {
  if (seq == 0ull) return 0;
  if (p->contiguous_completed_seq > 0ull && seq <= p->contiguous_completed_seq) return 1;
  return pacerInCompletedSeqRingLocked(p, seq);
}

static void pacerRecordCompletedSeqLocked(GfxFramePacer *p, uint64_t seq) {
  if (seq == 0ull) return;
  p->completed_seqs[p->completed_seq_head & (GFX_PACER_COMPLETED_CAP - 1u)] = seq;
  p->completed_seq_head++;
  if (p->completed_seq_count < GFX_PACER_COMPLETED_CAP) p->completed_seq_count++;
  while (pacerInCompletedSeqRingLocked(p, p->contiguous_completed_seq + 1ull)) {
    p->contiguous_completed_seq++;
  }
}

static void pacerRecordFailedLocked(GfxFramePacer *p, uint64_t seq, uint64_t tok) {
  uint32_t idx = p->failed_head & (GFX_PACER_COMPLETED_CAP - 1u);
  p->failed_seqs[idx] = seq;
  p->failed_tokens[idx] = tok;
  p->failed_head++;
  if (p->failed_count < GFX_PACER_COMPLETED_CAP) p->failed_count++;
}

static int pacerIsFailedSeqLocked(const GfxFramePacer *p, uint64_t seq) {
  if (seq == 0ull) return 0;
  uint32_t n = p->failed_count < GFX_PACER_COMPLETED_CAP ? p->failed_count : GFX_PACER_COMPLETED_CAP;
  for (uint32_t i = 0u; i < n; i++) {
    if (p->failed_seqs[i] == seq) return 1;
  }
  return 0;
}

static int pacerIsFailedTokenLocked(const GfxFramePacer *p, uint64_t tok) {
  if (tok == 0ull) return 0;
  uint32_t n = p->failed_count < GFX_PACER_COMPLETED_CAP ? p->failed_count : GFX_PACER_COMPLETED_CAP;
  for (uint32_t i = 0u; i < n; i++) {
    if (p->failed_tokens[i] == tok) return 1;
  }
  return 0;
}

static void pacerCompleteSlotLocked(GfxFramePacer *p, GfxPacerSlot *s) {
  uint64_t tok = s->token;
  uint64_t seq = s->pace_seq;
  s->active = 0u;
  if (p->in_flight > 0u) p->in_flight--;
  p->frames_completed++;
  pacerRecordCompletedTokenLocked(p, tok);
  pacerRecordCompletedSeqLocked(p, seq);
}

static void pacerReleaseSlotWithoutCompletionLocked(GfxFramePacer *p, GfxPacerSlot *s) {
  // Release capacity without fabricating DISPLAY_FLIP token completion.
  // Deliberately leaves s->fence_in_flight intact so a backstop-released slot's
  // ExecFence is never reused until its delayed GPU signal retires.
  s->active = 0u;
  if (p->in_flight > 0u) p->in_flight--;
}

static uint64_t pacerHandoffTimeoutNsLocked(const GfxFramePacer *p) {
  uint32_t ms = p->handoff_timeout_ms ? p->handoff_timeout_ms : GFX_PACER_HANDOFF_TIMEOUT_MS;
  return (uint64_t)ms * 1000000ull;
}

static uint64_t pacerPresentBackstopNsLocked(const GfxFramePacer *p) {
  uint32_t ms = p->present_backstop_ms ? p->present_backstop_ms : GFX_PACER_PRESENT_BACKSTOP_MS;
  return (uint64_t)ms * 1000000ull;
}

static int pacerExpireWedgedHandoffsLocked(GfxFramePacer *p, uint64_t now_ns,
                                           char *unimpl_buf, size_t unimpl_cap) {
  static const char kHandoffWedgeMsg[] =
      "windowed presenter handoff timed out after GPU done; releasing wedged slot";
  if (p->handoff_wedge_recoveries > 0ull) {
    // Emit deferred one-time diagnostic if an earlier MarkGpuDone(NULL) expired a slot.
    pacerNoteDiagOnceLocked(p, 1u << 0, kHandoffWedgeMsg, unimpl_buf, unimpl_cap);
  }
  uint64_t ho_ns = pacerHandoffTimeoutNsLocked(p);
  int changed = 0;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    GfxPacerSlot *s = &p->slots[i];
    if (!s->active || !s->gpu_done || !s->need_handoff || s->presented_done) continue;
    if (s->gpu_done_ns != 0ull && now_ns >= s->gpu_done_ns && (now_ns - s->gpu_done_ns) >= ho_ns) {
      s->presented_done = 1u;
      p->handoff_wedge_recoveries++;
      pacerNoteDiagOnceLocked(p, 1u << 0, kHandoffWedgeMsg, unimpl_buf, unimpl_cap);
      pacerCompleteSlotLocked(p, s);
      changed = 1;
    }
  }
  if (changed) pthread_cond_broadcast(&p->cv);
  return changed;
}

static uint64_t pacerNextHandoffDeadlineNsLocked(const GfxFramePacer *p) {
  uint64_t ho_ns = pacerHandoffTimeoutNsLocked(p);
  uint64_t earliest = UINT64_MAX;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    const GfxPacerSlot *s = &p->slots[i];
    if (!s->active || !s->gpu_done || !s->need_handoff || s->presented_done || s->gpu_done_ns == 0ull) continue;
    uint64_t dl = (UINT64_MAX - s->gpu_done_ns > ho_ns) ? (s->gpu_done_ns + ho_ns) : UINT64_MAX;
    if (dl < earliest) earliest = dl;
  }
  return earliest;
}

static XnWtWaker g_pacer_wk;   // p->mu: the last completion that woke the pacer's waiters (xn_waketrace.h)
static int pacerCondWaitUntilNsLocked(GfxFramePacer *p, uint64_t abs_deadline_ns) {
  XN_WT_SCOPE(XN_WT_PACER, 0, &g_pacer_wk);
  if (abs_deadline_ns == UINT64_MAX) {
    pthread_cond_wait(&p->cv, &p->mu);
    return 0;
  }
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (now >= abs_deadline_ns) return ETIMEDOUT;
  uint64_t rem = abs_deadline_ns - now;
  struct timespec rel;
  rel.tv_sec  = (time_t)(rem / 1000000000ull);
  rel.tv_nsec = (long)(rem % 1000000000ull);
  return pthread_cond_timedwait_relative_np(&p->cv, &p->mu, &rel);
}

static const GfxPacerSlot *pacerFindActiveByTokenLocked(const GfxFramePacer *p, uint64_t tok) {
  if (tok == 0ull) return NULL;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    if (p->slots[i].active && p->slots[i].token == tok) return &p->slots[i];
  }
  return NULL;
}

static GfxPacerSlot *pacerFindOldestActiveSlotLocked(GfxFramePacer *p) {
  GfxPacerSlot *best = NULL;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    if (p->slots[i].active && (!best || p->slots[i].pace_seq < best->pace_seq)) {
      best = &p->slots[i];
    }
  }
  return best;
}

static uint64_t pacerOldestActiveSeqLocked(const GfxFramePacer *p) {
  uint64_t oldest = UINT64_MAX;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    if (p->slots[i].active && p->slots[i].pace_seq < oldest) {
      oldest = p->slots[i].pace_seq;
    }
  }
  return oldest;
}

static int pacerHasActiveAtOrBeforeSeqLocked(const GfxFramePacer *p, uint64_t seq) {
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    if (p->slots[i].active && p->slots[i].pace_seq <= seq) return 1;
  }
  return 0;
}

static void pacerNotePresentFlagsLocked(GfxFramePacer *p, uint32_t present_flags,
                                        char *unimpl_buf, size_t unimpl_cap) {
  if ((present_flags & ~GFX_PRESENT_KNOWN_MASK) != 0u) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_PRESENT_UNKNOWN_FLAGS,
                          "PresentX unknown flags unobserved in F12a (counted; proceeding)",
                          unimpl_buf, unimpl_cap);
  }
  if (present_flags & GFX_PRESENT_FLAG_IMMEDIATE) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_PRESENT_IMMEDIATE,
                          "PresentX flag IMMEDIATE unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (present_flags & GFX_PRESENT_FLAG_PERSIST) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_PRESENT_PERSIST,
                          "PresentX flag PERSIST unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (present_flags & GFX_PRESENT_FLAG_DISABLE_VRR) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_PRESENT_DISABLE_VRR,
                          "PresentX flag DISABLE_VRR unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
}

uint32_t g_xn_show_even, g_xn_show_hold, g_xn_show_sync = 1u;
_Atomic uint64_t g_xn_show_due;
// SHOW_EVEN 1 to 6 hold a frame at its hand-over; 7 and 8 at its start (gfx_show_even.h).
static uint32_t showEvenK(void) { const uint32_t v = gfxShowEven(); return v < GFX_SHOW_AT_SUBMIT ? v : 0u; }
static pthread_mutex_t g_show_mu = PTHREAD_MUTEX_INITIALIZER;   // a leaf: nothing is locked or waited for under it
static GfxShowAuto g_show_auto;
static uint32_t g_show_running;           // g_show_mu: the value g_show_auto belongs to
static _Atomic uint32_t g_show_scene;     // 3D frames in a row
static _Atomic uint64_t g_show_newest;    // the newest frame the game handed over
static uint64_t g_show_reads, g_show_ahead, g_show_read_ns; static uint32_t g_show_off;   // g_show_mu: turns of the main loop, and how far they are ahead of the hand-overs
static int showScene(void) { return atomic_load_explicit(&g_show_scene, memory_order_relaxed) >= GFX_SHOW_SCENE_FRAMES; }
int gfxShowEvenKeeps(uint32_t even) { return even != 0u && (even < GFX_SHOW_AT_SUBMIT || showScene()); }
void gfxShowScene(uint64_t draws) {
  const uint32_t n = atomic_load_explicit(&g_show_scene, memory_order_relaxed);
  if (draws < GFX_SHOW_SCENE_DRAWS) { if (n) atomic_store_explicit(&g_show_scene, 0u, memory_order_relaxed); }
  else if (n < GFX_SHOW_SCENE_FRAMES) atomic_store_explicit(&g_show_scene, n + 1u, memory_order_relaxed);
}
void gfxShowSeen(uint64_t frame, uint64_t ready, uint64_t shown) {
  pthread_mutex_lock(&g_show_mu);
  if (g_show_running) gfxShowAutoSeen(&g_show_auto, frame, ready, shown);
  pthread_mutex_unlock(&g_show_mu);
}
// When may the frame start, asked at the place that value `at` holds? 0 = now.
static uint64_t showAutoStart(uint32_t at, uint64_t frame, uint64_t now) {
  const uint32_t v = gfxShowEven(), want = v >= GFX_SHOW_AT_SUBMIT && showScene() ? v : 0u;
  pthread_mutex_lock(&g_show_mu);
  if (g_show_running != want) { g_show_running = want; memset(&g_show_auto, 0, sizeof g_show_auto); }
  const uint64_t t = want == at ? gfxShowAutoStart(&g_show_auto, frame, now) : 0u;
  pthread_mutex_unlock(&g_show_mu);
  return t;
}
static void showSleepUntil(uint64_t t) {
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (t <= now) return;
  const struct timespec d = {0, (long)(t - now < GFX_SHOW_HOLD_NS ? t - now : GFX_SHOW_HOLD_NS)};
  nanosleep(&d, NULL);
}
static GfxReadHold g_read_hold;           // g_show_mu, as the three below
static uint32_t g_read_hold_v, g_read_hold_n; static uint64_t g_read_hold_sum;
// A new turn of the main loop: how long it waits before it reads the controller, us. SHOW_EVEN 7 and 8 hold by themselves, then this one rests; so it does without a 3D picture.
static uint32_t readHoldTurn(uint32_t even) {
  const uint32_t on = !even && showScene() ? GFX_READ_HOLD_MS : 0u;
  const uint32_t least = atomic_exchange_explicit(&g_xn_read_hold_least, UINT32_MAX, memory_order_relaxed);
  if (g_read_hold_v != on) { g_read_hold_v = on; g_read_hold = (GfxReadHold){0}; g_read_hold_n = 0u; g_read_hold_sum = 0u; return 0u; }
  if (!on) return 0u;
  const uint32_t h = gfxReadHoldTurn(&g_read_hold, least, on * 1000u);
  g_read_hold_sum += h;
  if (++g_read_hold_n == 600u) { fprintf(stderr, "[READ_HOLD] 600 turns: held %.2f ms on average, now %.2f\n", 1e-3 * (double)g_read_hold_sum / 600., 1e-3 * h); g_read_hold_n = 0u; g_read_hold_sum = 0u; }
  return h;
}
// Called at every read of the controller. The first one after 5 ms without any is a new turn of the main loop.
void gfxShowInput(void) {
  const uint32_t v = gfxShowEven();
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), newest = atomic_load_explicit(&g_show_newest, memory_order_relaxed);
  pthread_mutex_lock(&g_show_mu);
  const int fresh = now > g_show_read_ns + 5000000ull;
  if (fresh) {
    g_show_reads++;
    // Turns and hand-overs go one to one. The distance is kept; only when it is off by two for 10 turns it is taken anew.
    const int64_t off = (int64_t)(g_show_reads - newest) - (int64_t)g_show_ahead;
    if (off >= -1 && off <= 1) g_show_off = 0u;
    else if (++g_show_off >= 10u) { g_show_ahead = g_show_reads - newest; g_show_off = 0u; g_show_auto.lead_ns = 0u; }
  }
  g_show_read_ns = now;
  const uint32_t held = fresh ? readHoldTurn(v) : 0u;
  const uint64_t frame = g_show_reads - g_show_ahead + 1u;
  pthread_mutex_unlock(&g_show_mu);
  if (fresh && v == GFX_SHOW_AT_INPUT) {
    const uint64_t t = showAutoStart(GFX_SHOW_AT_INPUT, frame, now);
    if (t > now) {
      showSleepUntil(t);
      pthread_mutex_lock(&g_show_mu);
      g_show_read_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      pthread_mutex_unlock(&g_show_mu);
    }
  }
  if (held) {
    showSleepUntil(now + held * 1000ull);
    pthread_mutex_lock(&g_show_mu);
    g_show_read_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_unlock(&g_show_mu);
  }
}
// The game's next frame is held until its picture is wanted soon enough (gfx_show_even.h).
static int pacerHolds(void) { return showEvenK() != 0u; }
static uint64_t pacerHoldUntil(const GfxFramePacer *p) {
  return gfxShowEvenStart(atomic_load_explicit(&g_xn_show_due, memory_order_relaxed), p->in_flight, showEvenK());
}
static uint32_t pacerWaitCapacityLocked(GfxFramePacer *p, uint32_t present_flags,
                                        char *unimpl_buf, size_t unimpl_cap) {
  pacerNotePresentFlagsLocked(p, present_flags, unimpl_buf, unimpl_cap);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);
  if (p->shutting_down) return GFX_PACER_HR_S_FALSE;

  int do_not_wait = (present_flags & GFX_PRESENT_FLAG_DO_NOT_WAIT) != 0u;
  if (do_not_wait) {
    if (p->in_flight >= GFX_PACER_MAX_IN_FLIGHT) {
      atomic_fetch_add_explicit(&p->presents_do_not_wait, 1ull, memory_order_relaxed);
      atomic_fetch_add_explicit(&p->do_not_wait_drops, 1ull, memory_order_relaxed);
      return GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING;
    }
    return GFX_PACER_HR_S_OK;
  }

  if (p->in_flight >= GFX_PACER_MAX_IN_FLIGHT && !p->shutting_down) {
    p->presents_waited++;
    const uint64_t gap_t0 = now;   // [GUEST_PACER_WAIT kind=present] (XNATIVE_GAP_DIAG only)
    uint64_t backstop_ns = pacerPresentBackstopNsLocked(p);
    uint64_t backstop_dl = (UINT64_MAX - now > backstop_ns) ? (now + backstop_ns) : UINT64_MAX;
    while (p->in_flight >= GFX_PACER_MAX_IN_FLIGHT && !p->shutting_down) {
      now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap) &&
          p->in_flight < GFX_PACER_MAX_IN_FLIGHT) {
        break;
      }
      if (now >= backstop_dl) {
        GfxPacerSlot *oldest = pacerFindOldestActiveSlotLocked(p);
        if (oldest) {
          p->present_wedge_recoveries++;
          pacerNoteDiagOnceLocked(p, 1u << 1,
                                  "BeginPresent hit backstop waiting for GPU completion; releasing oldest wedged slot",
                                  unimpl_buf, unimpl_cap);
          if (oldest->gpu_done) {
            pacerCompleteSlotLocked(p, oldest);
          } else {
            // GPU fence has NOT fired: release capacity without fabricating DISPLAY_FLIP completion.
            pacerReleaseSlotWithoutCompletionLocked(p, oldest);
          }
          pthread_cond_broadcast(&p->cv);
        }
        break;
      }
      uint64_t ho_dl = pacerNextHandoffDeadlineNsLocked(p);
      uint64_t wake_dl = ho_dl < backstop_dl ? ho_dl : backstop_dl;
      (void)pacerCondWaitUntilNsLocked(p, wake_dl);
    }
    const uint64_t gap_min_ns = xnGapDiagMinNs();
    if (__builtin_expect(gap_min_ns != 0u, 0)) {
      uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (t1 - gap_t0 >= gap_min_ns)
        fprintf(stderr, "[GUEST_PACER_WAIT kind=present] blk_s=%.6f end_s=%.6f ms=%.3f in_flight=%u last_gpu_done_seq=%llu\n",
                xnGapSec(gap_t0), xnGapSec(t1), (double)(t1 - gap_t0) * 1e-6, (unsigned)p->in_flight,
                (unsigned long long)p->last_gpu_done_seq);
    }
  }
  // Applied here when the frame was not already paced in WaitFrameEventX(ORIGIN).
  if (pacerHolds() && !p->ema_origin_paced && !p->shutting_down) {
    uint64_t pace_dl = pacerHoldUntil(p);
    if (pace_dl != 0ull) {
      now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (!p->shutting_down && pace_dl != 0ull && now < pace_dl) {
        (void)pacerCondWaitUntilNsLocked(p, pace_dl);
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pace_dl = pacerHoldUntil(p);
      }
    }
  }
  return p->shutting_down ? GFX_PACER_HR_S_FALSE : GFX_PACER_HR_S_OK;
}

static uint32_t pacerAcceptSlotLocked(GfxFramePacer *p, uint64_t token, uint64_t frame_no,
                                      uint32_t present_flags, int need_handoff,
                                      uint64_t *out_pace_seq, uint32_t *out_slot_idx,
                                      char *unimpl_buf, size_t unimpl_cap) {
  int do_not_wait = (present_flags & GFX_PRESENT_FLAG_DO_NOT_WAIT) != 0u;
  uint64_t seq = p->next_seq;
  GfxPacerSlot *s = NULL;
  uint32_t slot_idx = 0u;
  uint32_t pref = (uint32_t)((seq - 1ull) & (GFX_PACER_RING_CAP - 1u));
  // Skip any slot that is active OR still has a delayed ExecFence signal in flight.
  if (!p->slots[pref].active && !p->slots[pref].fence_in_flight) {
    s = &p->slots[pref];
    slot_idx = pref;
  } else {
    for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
      if (!p->slots[i].active && !p->slots[i].fence_in_flight) {
        s = &p->slots[i];
        slot_idx = i;
        break;
      }
    }
  }
  if (!s) {
    // Fail closed when all 64 slots are occupied (active || fence_in_flight); never
    // overwrite or alias an occupied ExecFence slot.
    p->ring_evictions++;
    pacerNoteDiagOnceLocked(p, 1u << 2,
                            "pacer slot ring exhausted (all 64 fence slots in flight); failing closed",
                            unimpl_buf, unimpl_cap);
    pthread_cond_broadcast(&p->cv);
    if (do_not_wait) {
      atomic_fetch_add_explicit(&p->presents_do_not_wait, 1ull, memory_order_relaxed);
      atomic_fetch_add_explicit(&p->do_not_wait_drops, 1ull, memory_order_relaxed);
      return GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING;
    }
    return GFX_PACER_HR_S_FALSE;
  }

  p->next_seq = seq + 1ull;
  if (do_not_wait) atomic_fetch_add_explicit(&p->presents_do_not_wait, 1ull, memory_order_relaxed);

  // Only consume pending_token when PresentX carries that exact minted token (never clear via
  // null-token fallback or an unrelated larger token).
  if (token != 0ull && token == p->pending_token) {
    p->pending_token = 0ull;
    p->pending_premature = 0u;
  }

  int req_ho = (p->has_window && need_handoff && !p->decouple_handoff) ? 1 : 0;
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  p->ema_origin_paced = 0u;
  s->pace_seq = seq;
  s->token = token;
  s->frame_no = frame_no;
  s->accepted_ns = now;
  s->gpu_done_ns = 0ull;
  s->active = 1u;
  s->fence_in_flight = 1u;
  s->gpu_done = 0u;
  s->need_handoff = (uint8_t)req_ho;
  s->presented_done = req_ho ? 0u : 1u;
  p->in_flight++;
  p->presents_accepted++;
  atomic_store_explicit(&g_show_newest, frame_no, memory_order_relaxed);
  if (p->in_flight > p->max_in_flight_observed) p->max_in_flight_observed = p->in_flight;
  if (out_pace_seq) *out_pace_seq = seq;
  if (out_slot_idx) *out_slot_idx = slot_idx;
  return GFX_PACER_HR_S_OK;
}

int gfxFramePacerInit(GfxFramePacer *p, int has_window) {
  if (!p) return -1;
  memset(p, 0, sizeof *p);
  if (pthread_mutex_init(&p->mu, NULL) != 0) return -1;
  if (pthread_cond_init(&p->cv, NULL) != 0) {
    pthread_mutex_destroy(&p->mu);
    return -1;
  }
  p->has_window = has_window ? 1 : 0;
  p->decouple_handoff = 0;
  p->handoff_timeout_ms = GFX_PACER_HANDOFF_TIMEOUT_MS;
  p->present_backstop_ms = GFX_PACER_PRESENT_BACKSTOP_MS;
  p->next_token = 1ull;
  p->next_seq = 1ull;
  atomic_store_explicit(&p->presents_do_not_wait, 0ull, memory_order_relaxed);
  atomic_store_explicit(&p->do_not_wait_drops, 0ull, memory_order_relaxed);
  atomic_store_explicit(&p->initialized, 1, memory_order_release);
  return 0;
}

void gfxFramePacerSetHasWindow(GfxFramePacer *p, int has_window) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  p->has_window = has_window ? 1 : 0;
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerSetDecoupleHandoff(GfxFramePacer *p, int enable) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  p->decouple_handoff = enable ? 1 : 0;
  pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}


void gfxFramePacerSetTimeouts(GfxFramePacer *p, uint32_t handoff_timeout_ms, uint32_t present_backstop_ms) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  if (handoff_timeout_ms > 0u) p->handoff_timeout_ms = handoff_timeout_ms;
  if (present_backstop_ms > 0u) p->present_backstop_ms = present_backstop_ms;
  pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerShutdown(GfxFramePacer *p) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  p->shutting_down = 1;
  pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerDestroy(GfxFramePacer *p) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  gfxFramePacerShutdown(p);
  atomic_store_explicit(&p->initialized, 0, memory_order_release);
  pthread_cond_destroy(&p->cv);
  pthread_mutex_destroy(&p->mu);
}

void gfxFramePacerNoteUnimpl(GfxFramePacer *p, uint32_t bit, const char *detail,
                             char *unimpl_buf, size_t unimpl_cap) {
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  pacerNoteUnimplLocked(p, bit, detail, unimpl_buf, unimpl_cap);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerNoteDoNotWaitDrop(GfxFramePacer *p) {
  // Wait-free atomic accounting so DO_NOT_WAIT EBUSY never acquires p->mu.
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  atomic_fetch_add_explicit(&p->presents_do_not_wait, 1ull, memory_order_relaxed);
  atomic_fetch_add_explicit(&p->do_not_wait_drops, 1ull, memory_order_relaxed);
}

uint32_t gfxFramePacerSetInterval(GfxFramePacer *p, uint32_t interval_us, uint32_t period,
                                  uint32_t flags, int has_output,
                                  char *unimpl_buf, size_t unimpl_cap) {
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return GFX_PACER_HR_E_INVALIDARG;
  pthread_mutex_lock(&p->mu);
  int valid = 1;
  if (interval_us == 0u || period == 0u || (flags & ~GFX_FRAME_INTERVAL_FLAG_60FPS_PLUS) != 0u) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_INTERVAL_INVALID,
                          "SetFrameIntervalX invalid/unknown interval, period, or flags unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    valid = 0;
  }
  if (flags & GFX_FRAME_INTERVAL_FLAG_60FPS_PLUS) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_INTERVAL_60FPS_PLUS,
                          "SetFrameIntervalX flag 60FPS_PLUS unobserved in F12a (ignored; N=2 fixed)",
                          unimpl_buf, unimpl_cap);
  }
  if (has_output) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_INTERVAL_OUTPUT,
                          "SetFrameIntervalX non-null pOutput unobserved in F12a (ignored)",
                          unimpl_buf, unimpl_cap);
  }
  // Record interval/period for telemetry only when valid; N = GFX_PACER_MAX_IN_FLIGHT (2) is fixed.
  // Do NOT clear scheduled_flip/scheduled_origin: the title re-calls SetFrameIntervalX on frames 1-2
  // without re-scheduling DISPLAY_FLIP.
  if (valid) {
    p->interval_us = interval_us;
    p->period = period;
  }
  pthread_mutex_unlock(&p->mu);
  return GFX_PACER_HR_S_OK;
}

uint32_t gfxFramePacerScheduleEvent(GfxFramePacer *p, uint32_t event_type, uint32_t offset_us,
                                    int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                    char *unimpl_buf, size_t unimpl_cap) {
  (void)ancillary_count;
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return GFX_PACER_HR_E_INVALIDARG;
  pthread_mutex_lock(&p->mu);
  if (event_type > GFX_FRAME_EVENT_DISPLAY_FLIP || (flags & ~GFX_SCHED_EVENT_FLAG_DISABLE_SIGNAL) != 0u) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_SCHED_INVALID,
                          "ScheduleFrameEventX unknown event_type/flags unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    pthread_mutex_unlock(&p->mu);
    return GFX_PACER_HR_S_OK;
  }
  if (event_type == GFX_FRAME_EVENT_DISPLAY_VBLANK) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_SCHED_VBLANK,
                          "ScheduleFrameEventX DISPLAY_VBLANK unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (offset_us != 0u) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_SCHED_OFFSET,
                          "ScheduleFrameEventX non-zero offset_us unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (has_ancillary) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_SCHED_ANCILLARY,
                          "ScheduleFrameEventX ancillary signal list unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (flags & GFX_SCHED_EVENT_FLAG_DISABLE_SIGNAL) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_SCHED_DISABLE_SIGNAL,
                          "ScheduleFrameEventX flag DISABLE_SIGNAL unobserved in F12a",
                          unimpl_buf, unimpl_cap);
  }
  if (event_type == GFX_FRAME_EVENT_ORIGIN) p->scheduled_origin = 1u;
  else if (event_type == GFX_FRAME_EVENT_DISPLAY_FLIP) p->scheduled_flip = 1u;
  pthread_mutex_unlock(&p->mu);
  return GFX_PACER_HR_S_OK;
}

static uint32_t pacerWaitEventImpl(GfxFramePacer *p, uint32_t event_type, uint32_t timeout_ms,
                                   int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                   int has_token_ptr, uint64_t *in_out_token, int *out_token_written,
                                   char *unimpl_buf, size_t unimpl_cap);
// [GUEST_PACER_WAIT kind=origin|flip] (XNATIVE_GAP_DIAG only): WaitFrameEventX calls that blocked >= min_us.
uint32_t gfxFramePacerWaitEvent(GfxFramePacer *p, uint32_t event_type, uint32_t timeout_ms,
                                int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                int has_token_ptr, uint64_t *in_out_token, int *out_token_written,
                                char *unimpl_buf, size_t unimpl_cap) {
  const uint64_t gap_min_ns = xnGapDiagMinNs();
  const uint64_t t0 = gap_min_ns ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0u;
  uint32_t hr = pacerWaitEventImpl(p, event_type, timeout_ms, has_ancillary, ancillary_count, flags, has_token_ptr,
                                   in_out_token, out_token_written, unimpl_buf, unimpl_cap);
  if (event_type == GFX_FRAME_EVENT_DISPLAY_FLIP) {   // the game has just waited for the picture before the last one: its next frame begins
    const uint64_t frame = atomic_load_explicit(&g_show_newest, memory_order_relaxed) + 1u, now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (timeout_ms == GFX_PACER_TIMEOUT_INFINITE && hr == GFX_PACER_HR_S_OK) showSleepUntil(showAutoStart(GFX_SHOW_AT_SUBMIT, frame, now));
  }
  if (__builtin_expect(t0 != 0u, 0)) {
    uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (t1 - t0 >= gap_min_ns)
      fprintf(stderr, "[GUEST_PACER_WAIT kind=%s] blk_s=%.6f end_s=%.6f ms=%.3f hr=0x%x timeout_ms=%u\n",
              event_type == GFX_FRAME_EVENT_ORIGIN ? "origin" : event_type == GFX_FRAME_EVENT_DISPLAY_FLIP ? "flip" : "other",
              xnGapSec(t0), xnGapSec(t1), (double)(t1 - t0) * 1e-6, (unsigned)hr, (unsigned)timeout_ms);
  }
  return hr;
}
static uint32_t pacerWaitEventImpl(GfxFramePacer *p, uint32_t event_type, uint32_t timeout_ms,
                                   int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                   int has_token_ptr, uint64_t *in_out_token, int *out_token_written,
                                   char *unimpl_buf, size_t unimpl_cap) {
  (void)ancillary_count;
  if (out_token_written) *out_token_written = 0;
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return GFX_PACER_HR_E_INVALIDARG;
  pthread_mutex_lock(&p->mu);

  // Any unknown wait mode or flag fails loud (UNIMPL counter + one-time
  // log) and returns S_OK rather than dropping or falling into normal wait (S_FALSE).
  int unsupported = 0;
  if (event_type > GFX_FRAME_EVENT_DISPLAY_FLIP || (flags & ~GFX_WAIT_EVENT_KNOWN_MASK) != 0u) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_INVALID,
                          "WaitFrameEventX unknown event_type/flags unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    unsupported = 1;
  }
  if (has_ancillary) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_ANCILLARY,
                          "WaitFrameEventX ancillary wait list unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    unsupported = 1;
  }
  if (flags & GFX_WAIT_EVENT_FLAG_WAIT_ALL) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_ALL,
                          "WaitFrameEventX flag WAIT_ALL unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    unsupported = 1;
  }
  if (event_type == GFX_FRAME_EVENT_DISPLAY_VBLANK) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_VBLANK,
                          "WaitFrameEventX DISPLAY_VBLANK unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    unsupported = 1;
  }
  if (event_type == GFX_FRAME_EVENT_DISPLAY_FLIP && (flags & GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT)) {
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_PROC_NON_ORIGIN,
                          "WaitFrameEventX PROCESS_TOKEN_ON_TIMEOUT on DISPLAY_FLIP unobserved in F12a (counted; S_OK)",
                          unimpl_buf, unimpl_cap);
    unsupported = 1;
  }
  if (unsupported) {
    pthread_mutex_unlock(&p->mu);
    return GFX_PACER_HR_S_OK;
  }

  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);

  if (event_type == GFX_FRAME_EVENT_ORIGIN) {
    const int need_ema_wait = (pacerHolds() && p->pending_token == 0ull);
    uint64_t pace_dl = need_ema_wait ? pacerHoldUntil(p) : 0ull;
    if ((p->in_flight >= GFX_PACER_MAX_IN_FLIGHT || (pace_dl != 0ull && now < pace_dl)) &&
        !p->shutting_down && timeout_ms > 0u) {
      p->origin_waits++;
      uint64_t user_dl = UINT64_MAX;
      if (timeout_ms != GFX_PACER_TIMEOUT_INFINITE) {
        uint64_t add = (uint64_t)timeout_ms * 1000000ull;
        user_dl = (UINT64_MAX - now > add) ? (now + add) : UINT64_MAX;
      }
      while ((p->in_flight >= GFX_PACER_MAX_IN_FLIGHT || (pace_dl != 0ull && now < pace_dl)) &&
             !p->shutting_down) {
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pace_dl = need_ema_wait ? pacerHoldUntil(p) : 0ull;
        if (pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap) &&
            p->in_flight < GFX_PACER_MAX_IN_FLIGHT && (pace_dl == 0ull || now >= pace_dl)) {
          break;
        }
        if (p->in_flight < GFX_PACER_MAX_IN_FLIGHT && (pace_dl == 0ull || now >= pace_dl)) break;
        if (user_dl != UINT64_MAX && now >= user_dl) break;
        uint64_t ho_dl = pacerNextHandoffDeadlineNsLocked(p);
        uint64_t wake_dl = ho_dl < user_dl ? ho_dl : user_dl;
        if (p->in_flight < GFX_PACER_MAX_IN_FLIGHT && pace_dl != 0ull && pace_dl < wake_dl) {
          wake_dl = pace_dl;
        }
        (void)pacerCondWaitUntilNsLocked(p, wake_dl);
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pace_dl = need_ema_wait ? pacerHoldUntil(p) : 0ull;
      }
    }
    if (p->shutting_down) {
      pthread_mutex_unlock(&p->mu);
      return GFX_PACER_HR_S_FALSE;
    }
    now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pace_dl = need_ema_wait ? pacerHoldUntil(p) : 0ull;
    if (p->in_flight < GFX_PACER_MAX_IN_FLIGHT && (pace_dl == 0ull || now >= pace_dl)) {
      // Origin satisfied: mint ONE token per frame (never inflate across repeated calls before PresentX).
      if (p->pending_token == 0ull) {
        p->pending_token = p->next_token++;
        p->tokens_minted++;
        if (pacerHolds()) p->ema_origin_paced = 1u;
      }
      p->pending_premature = 0u;
      p->origin_ok++;
      if (has_token_ptr && in_out_token) {
        *in_out_token = p->pending_token;
        if (out_token_written) *out_token_written = 1;
      }
      pthread_mutex_unlock(&p->mu);
      return GFX_PACER_HR_S_OK;
    }
    // Timed out or timeout_ms == 0 poll while N frames are still in flight: never blocks on timeout == 0.
    p->origin_timeout_poll++;
    if (flags & GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT) {
      // Official PROCESS_TOKEN_ON_TIMEOUT exemption: generate at most one reusable premature token for
      // this frame; PresentX blocks if presented before in_flight < N.
      if (p->pending_token == 0ull) {
        p->pending_token = p->next_token++;
        p->tokens_minted++;
        p->origin_premature_tokens++;
        p->pending_premature = 1u;
      }
      if (has_token_ptr && in_out_token) {
        *in_out_token = p->pending_token;
        if (out_token_written) *out_token_written = 1;
      }
    }
    // Without PROCESS_TOKEN_ON_TIMEOUT, leave *in_out_token untouched (*out_token_written == 0).
    pthread_mutex_unlock(&p->mu);
    return GFX_PACER_HR_S_FALSE;
  }

  // event_type == GFX_FRAME_EVENT_DISPLAY_FLIP (2)
  uint64_t tok = (has_token_ptr && in_out_token) ? *in_out_token : 0ull;
  uint32_t hr = GFX_PACER_HR_S_FALSE;
  uint64_t user_dl = UINT64_MAX;
  if (timeout_ms == 0u) {
    user_dl = now;
  } else if (timeout_ms != GFX_PACER_TIMEOUT_INFINITE) {
    uint64_t add = (uint64_t)timeout_ms * 1000000ull;
    user_dl = (UINT64_MAX - now > add) ? (now + add) : UINT64_MAX;
  }

  if (tok == 0ull) {
    p->flip_null_token_calls++;
    uint64_t target_seq = pacerOldestActiveSeqLocked(p);
    if (target_seq == UINT64_MAX) {
      // Idle DISPLAY_FLIP(tok=0) has no active frame: account & log loud rather than returning silent S_OK.
      pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_FLIP_NULL_IDLE,
                            "WaitFrameEventX(DISPLAY_FLIP) called with tok=0 while idle",
                            unimpl_buf, unimpl_cap);
      p->flip_timeout++;
      hr = GFX_PACER_HR_S_FALSE;
    } else {
      if (timeout_ms > 0u && !p->shutting_down) {
        p->flip_waits++;
        while (pacerHasActiveAtOrBeforeSeqLocked(p, target_seq) && !p->shutting_down) {
          now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
          pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);
          if (!pacerHasActiveAtOrBeforeSeqLocked(p, target_seq)) break;
          if (user_dl != UINT64_MAX && now >= user_dl) break;
          uint64_t ho_dl = pacerNextHandoffDeadlineNsLocked(p);
          uint64_t wake_dl = ho_dl < user_dl ? ho_dl : user_dl;
          (void)pacerCondWaitUntilNsLocked(p, wake_dl);
        }
      }
      if (pacerIsFailedSeqLocked(p, target_seq)) {
        hr = GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED;
      } else if (!pacerHasActiveAtOrBeforeSeqLocked(p, target_seq) &&
                 pacerIsCompletedSeqLocked(p, target_seq) && !p->shutting_down) {
        p->flip_ok++;
        hr = GFX_PACER_HR_S_OK;
      } else {
        p->flip_timeout++;
        hr = GFX_PACER_HR_S_FALSE;
      }
    }
  } else if (pacerFindActiveByTokenLocked(p, tok) != NULL) {
    if (timeout_ms > 0u && !p->shutting_down) {
      p->flip_waits++;
      while (pacerFindActiveByTokenLocked(p, tok) != NULL && !p->shutting_down) {
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);
        if (pacerFindActiveByTokenLocked(p, tok) == NULL) break;
        if (user_dl != UINT64_MAX && now >= user_dl) break;
        uint64_t ho_dl = pacerNextHandoffDeadlineNsLocked(p);
        uint64_t wake_dl = ho_dl < user_dl ? ho_dl : user_dl;
        (void)pacerCondWaitUntilNsLocked(p, wake_dl);
      }
    }
    if (pacerIsFailedTokenLocked(p, tok)) {
      hr = GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED;
    } else if (pacerFindActiveByTokenLocked(p, tok) == NULL && pacerIsCompletedTokenLocked(p, tok) && !p->shutting_down) {
      p->flip_ok++;
      hr = GFX_PACER_HR_S_OK;
    } else {
      p->flip_timeout++;
      hr = GFX_PACER_HR_S_FALSE;
    }
  } else if (pacerIsFailedTokenLocked(p, tok)) {
    hr = GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED;
  } else if (pacerIsCompletedTokenLocked(p, tok)) {
    // Exact token was previously presented and has already completed.
    p->flip_ok++;
    hr = GFX_PACER_HR_S_OK;
  } else {
    // Unknown token (even if < a larger custom token) or pending/future token before PresentX:
    // fail loud and NEVER silently return S_OK before this exact token actually flips.
    pacerNoteUnimplLocked(p, GFX_PACER_UNIMPL_WAIT_FLIP_UNPRESENTED,
                          "WaitFrameEventX(DISPLAY_FLIP) called with unknown/un-presented token",
                          unimpl_buf, unimpl_cap);
    if (timeout_ms > 0u && timeout_ms != GFX_PACER_TIMEOUT_INFINITE && !p->shutting_down) {
      p->flip_waits++;
      while (!pacerIsCompletedTokenLocked(p, tok) && !pacerIsFailedTokenLocked(p, tok) && !p->shutting_down) {
        now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);
        if (pacerIsCompletedTokenLocked(p, tok) || pacerIsFailedTokenLocked(p, tok)) break;
        if (now >= user_dl) break;
        uint64_t ho_dl = pacerNextHandoffDeadlineNsLocked(p);
        uint64_t wake_dl = ho_dl < user_dl ? ho_dl : user_dl;
        (void)pacerCondWaitUntilNsLocked(p, wake_dl);
      }
    }
    if (pacerIsFailedTokenLocked(p, tok)) {
      hr = GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED;
    } else if (pacerIsCompletedTokenLocked(p, tok) && !p->shutting_down) {
      p->flip_ok++;
      hr = GFX_PACER_HR_S_OK;
    } else {
      p->flip_timeout++;
      hr = GFX_PACER_HR_S_FALSE;
    }
  }
  pthread_mutex_unlock(&p->mu);
  return hr;
}

uint32_t gfxFramePacerWaitPresentCapacity(GfxFramePacer *p, uint32_t present_flags,
                                          char *unimpl_buf, size_t unimpl_cap) {
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return GFX_PACER_HR_E_INVALIDARG;
  pthread_mutex_lock(&p->mu);
  uint32_t hr = pacerWaitCapacityLocked(p, present_flags, unimpl_buf, unimpl_cap);
  pthread_mutex_unlock(&p->mu);
  return hr;
}

uint32_t gfxFramePacerTryBeginPresent(GfxFramePacer *p, uint64_t token, uint64_t frame_no,
                                      uint32_t present_flags, int need_handoff,
                                      uint64_t *out_pace_seq, uint32_t *out_slot_idx,
                                      char *unimpl_buf, size_t unimpl_cap) {
  if (out_pace_seq) *out_pace_seq = 0ull;
  if (out_slot_idx) *out_slot_idx = 0u;
  if (unimpl_buf && unimpl_cap > 0u) unimpl_buf[0] = '\0';
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return GFX_PACER_HR_E_INVALIDARG;
  pthread_mutex_lock(&p->mu);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pacerExpireWedgedHandoffsLocked(p, now, unimpl_buf, unimpl_cap);
  if (p->shutting_down) {
    pthread_mutex_unlock(&p->mu);
    return GFX_PACER_HR_S_FALSE;
  }
  if (p->in_flight >= GFX_PACER_MAX_IN_FLIGHT) {
    if (present_flags & GFX_PRESENT_FLAG_DO_NOT_WAIT) {
      atomic_fetch_add_explicit(&p->presents_do_not_wait, 1ull, memory_order_relaxed);
      atomic_fetch_add_explicit(&p->do_not_wait_drops, 1ull, memory_order_relaxed);
      pthread_mutex_unlock(&p->mu);
      return GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING;
    }
    pthread_mutex_unlock(&p->mu);
    return GFX_PACER_HR_RETRY;
  }
  uint32_t hr = pacerAcceptSlotLocked(p, token, frame_no, present_flags, need_handoff,
                                      out_pace_seq, out_slot_idx, unimpl_buf, unimpl_cap);
  pthread_mutex_unlock(&p->mu);
  return hr;
}

void gfxFramePacerCancelPresent(GfxFramePacer *p, uint64_t pace_seq) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire) || pace_seq == 0ull) return;
  pthread_mutex_lock(&p->mu);
  int changed = 0;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    GfxPacerSlot *s = &p->slots[i];
    if ((s->active || s->fence_in_flight) && s->pace_seq == pace_seq) {
      // Called ONLY before execSignal is issued -> no GPU fence signal is in flight.
      s->fence_in_flight = 0u;
      if (s->active) pacerReleaseSlotWithoutCompletionLocked(p, s);
      changed = 1;
      break;
    }
  }
  if (changed) pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerFailPresent(GfxFramePacer *p, uint64_t pace_seq) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire) || pace_seq == 0ull) return;
  pthread_mutex_lock(&p->mu);
  int changed = 0;
  uint64_t tok = 0ull;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    GfxPacerSlot *s = &p->slots[i];
    if ((s->active || s->fence_in_flight) && s->pace_seq == pace_seq) {
      tok = s->token;
      // Clear fence_in_flight unconditionally (even for backstop-released !active slots)
      // so the per-slot ExecFence is never leaked.
      s->fence_in_flight = 0u;
      if (s->active) pacerReleaseSlotWithoutCompletionLocked(p, s);
      changed = 1;
      break;
    }
  }
  p->presents_failed++;
  pacerRecordFailedLocked(p, pace_seq, tok);
  (void)changed;
  pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerMarkGpuDone(GfxFramePacer *p, uint64_t completed_seq) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire) || completed_seq == 0ull) return;
  pthread_mutex_lock(&p->mu);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (completed_seq > p->last_gpu_done_seq) p->last_gpu_done_seq = completed_seq;

  // Exact per-slot pace_seq completion:
  // - Never sweep lower pace_seq values from other queues.
  // - Never early-complete windowed slots using ambiguous global drop counters; windowed slots
  //   complete strictly on exact gfxFramePacerMarkPresented(frame_no) or bounded handoff_timeout_ms.
  // - Retire fence_in_flight for backstop-released (!active) slots without touching in_flight or
  //   completed_tokens so the per-slot ExecFence becomes reusable only once its signal finishes.
  int wake = 0;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    GfxPacerSlot *s = &p->slots[i];
    if ((!s->active && !s->fence_in_flight) || s->pace_seq != completed_seq) continue;
    s->fence_in_flight = 0u;
    if (!s->active) {
      s->gpu_done = 1u;
      s->gpu_done_ns = now;
      break;
    }
    if (!s->gpu_done) {
      s->gpu_done = 1u;
      s->gpu_done_ns = now;
      wake = 1; // wake waiters so bounded handoff_timeout_ms starts immediately
    }
    if (!s->need_handoff || s->presented_done) {
      pacerCompleteSlotLocked(p, s);
      wake = 1;
    }
    break;
  }
  if (pacerExpireWedgedHandoffsLocked(p, now, NULL, 0u)) wake = 1;
  if (wake && xnWtOn()) xnWtSignal(XN_WT_PACER, 0, &g_pacer_wk);
  if (wake) pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}


void gfxFramePacerMarkPresented(GfxFramePacer *p, uint64_t frame_no) {
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire) || frame_no == 0ull) return;
  pthread_mutex_lock(&p->mu);
  int changed = 0;
  for (uint32_t i = 0u; i < GFX_PACER_RING_CAP; i++) {
    GfxPacerSlot *s = &p->slots[i];
    if (!s->active || s->frame_no != frame_no) continue;
    s->presented_done = 1u;
    if (s->gpu_done) {
      pacerCompleteSlotLocked(p, s);
      changed = 1;
    }
  }
  if (changed && xnWtOn()) xnWtSignal(XN_WT_PACER, 0, &g_pacer_wk);
  if (changed) pthread_cond_broadcast(&p->cv);
  pthread_mutex_unlock(&p->mu);
}

void gfxFramePacerGetStats(GfxFramePacer *p, GfxFramePacerStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  out->max_in_flight_limit = GFX_PACER_MAX_IN_FLIGHT;
  if (!p || !atomic_load_explicit(&p->initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&p->mu);
  out->current_in_flight        = p->in_flight;
  out->max_in_flight_observed   = p->max_in_flight_observed;
  out->has_window               = (uint32_t)p->has_window;
  out->tokens_minted            = p->tokens_minted;
  out->origin_ok                = p->origin_ok;
  out->origin_timeout_poll      = p->origin_timeout_poll;
  out->origin_premature_tokens  = p->origin_premature_tokens;
  out->origin_waits             = p->origin_waits;
  out->flip_ok                  = p->flip_ok;
  out->flip_timeout             = p->flip_timeout;
  out->flip_waits               = p->flip_waits;
  out->flip_null_token_calls    = p->flip_null_token_calls;
  out->presents_accepted        = p->presents_accepted;
  out->presents_waited          = p->presents_waited;
  out->presents_do_not_wait     = atomic_load_explicit(&p->presents_do_not_wait, memory_order_relaxed);
  out->do_not_wait_drops        = atomic_load_explicit(&p->do_not_wait_drops, memory_order_relaxed);
  out->frames_completed         = p->frames_completed;
  out->presents_failed          = p->presents_failed;
  out->handoff_wedge_recoveries = p->handoff_wedge_recoveries;
  out->present_wedge_recoveries = p->present_wedge_recoveries;
  out->ring_evictions           = p->ring_evictions;
  out->unimpl_total             = p->unimpl_total;
  out->unimpl_mask              = p->unimpl_mask;
  pthread_mutex_unlock(&p->mu);
}
