// ID3D12Fence over ExecFence.
// exec.h has no execFenceDestroy, so an ExecFence keeps its cell pointer until execDestroy. Cells are therefore
// recycled within a device when provably idle and are never returned to malloc (they stay reachable from `all`).
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "gfx_internal.h"
#include "gfx_d3d12_xs.h"
#include "exec_dev.h"
#include "xn_gap_diag.h"
#include "xn_waketrace.h"
#include <stdio.h>

#define GFX_DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887A0005u)

static _Atomic(GfxCell *) all;

uint64_t gfxFenceValue(const GfxCell *c) { return __atomic_load_n(&c->v, __ATOMIC_ACQUIRE); }
uint64_t *gfxFenceCpuAddress(void *fence) {
  GfxFence *f = gfxAs(fence, K_FENCE);
  if (!f || !f->cell) return NULL;
  xnWtWatch(&f->cell->v);
  return &f->cell->v;
}
void gfxFenceMark(GfxFence *f, uint64_t v) { gfxLock(f->o.dev); if (v > f->cell->hi) f->cell->hi = v; gfxUnlock(f->o.dev); }

static void destroy(GfxObj *o) {
  GfxFence *f = (GfxFence *)o; GfxDevice *d = o->dev;
  gfxLock(d);
  f->cell->next = d->cells_free; d->cells_free = f->cell;
  gfxUnlock(d);
  free(f);
}
static GfxCell *cellGet(GfxDevice *d, uint64_t v) {
  for (GfxCell **p = &d->cells_free; *p; p = &(*p)->next) {
    GfxCell *c = *p;
    // Idle: everything ever queued on it has happened, and no callback is pending.
    if (gfxFenceValue(c) < c->hi || atomic_load(&c->notifies)) continue;
    *p = c->next;
    c->hi = v;
    execFenceSet(c->fence, v);
    return c;
  }
  GfxCell *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->v = v; c->hi = v;
  if (!(c->fence = execFence(d->exec, &c->v))) { free(c); return NULL; }
  c->all = atomic_load(&all);
  while (!atomic_compare_exchange_weak(&all, &c->all, c)) {}
  return c;
}

static UINT64 completed(void *t) {
  GfxCell *c = ((GfxFence *)t)->cell;
  if (execFenceHasFailure(c->fence)) return UINT64_MAX;
  return gfxFenceValue(c);
}

typedef struct { pthread_mutex_t m; pthread_cond_t c; int done, err; XnWtWaker wk; } Block;
typedef struct { GfxCell *cell; GfxDevice *d; HANDLE event; Block *block; uint64_t want; } Note;
static void fired_ex(void *ctx, int err) {
  Note *n = ctx;
  if (n->block) {
    pthread_mutex_lock(&n->block->m);
    n->block->err = err;
    n->block->done = 1;
    xnWtSignal(XN_WT_FENCE, n->want, &n->block->wk);
    pthread_cond_signal(&n->block->c);
    pthread_mutex_unlock(&n->block->m);
  } else {
    // Wake event waiters on BOTH completion (err=0) and scoped failure/device-lost (err=1) so
    // WaitForSingleObject(hEvent, INFINITE) never hangs; callers observe failure via
    // SetEventOnCompletion HRESULT or GetCompletedValue() == UINT64_MAX.
    n->d->cfg.set_event(n->d->cfg.ctx, n->event);
  }
  atomic_fetch_sub(&n->cell->notifies, 1);
  free(n);
}
static HRESULT notify(GfxFence *f, UINT64 v, HANDLE ev, const char *where) {
  GfxDevice *d = f->o.dev;
  if (ev && !d->cfg.set_event) return gfxRefuse(d, E_NOTIMPL, where, "GfxConfig.set_event is not wired");
  Note *n = malloc(sizeof *n);
  if (!n) return E_OUTOFMEMORY;
  Block b = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, {0, 0}};
  const uint64_t gap_min_ns = xnGapDiagMinNs();
  const uint64_t reg_ns = gap_min_ns ? xnGapNowNs() : 0u;
  *n = (Note){f->cell, d, ev, ev ? NULL : &b, v};
  atomic_fetch_add(&f->cell->notifies, 1);
  int rc = execFenceNotifyEx(f->cell->fence, v, fired_ex, n);
  if (ev) return rc < 0 ? GFX_DXGI_ERROR_DEVICE_REMOVED : S_OK;
  pthread_mutex_lock(&b.m);           // null event: block the caller, as the API specifies
  uint64_t wt = 0;
  while (!b.done) { if (!wt) wt = xnWtBegin(XN_WT_FENCE, v); pthread_cond_wait(&b.c, &b.m); }
  xnWtEnd(wt, XN_WT_FENCE, v, &b.wk, false);
  int err = b.err;
  pthread_mutex_unlock(&b.m);
  if (__builtin_expect(reg_ns != 0u, 0)) {   // [GUEST_FENCE_BLOCK] (XNATIVE_GAP_DIAG only)
    uint64_t now = xnGapNowNs();
    if (now - reg_ns >= gap_min_ns)
      fprintf(stderr, "[GUEST_FENCE_BLOCK cell=%p] v=%llu blk_s=%.6f end_s=%.6f ms=%.3f where=%s\n", (void *)f->cell,
              (unsigned long long)v, xnGapSec(reg_ns), xnGapSec(now), (double)(now - reg_ns) * 1e-6, where);
  }
  pthread_mutex_destroy(&b.m); pthread_cond_destroy(&b.c);
  return err ? GFX_DXGI_ERROR_DEVICE_REMOVED : S_OK;
}
static HRESULT onCompletion(void *t, UINT64 v, HANDLE ev) { return notify(t, v, ev, "ID3D12Fence::SetEventOnCompletion"); }
static HRESULT fenceSignal(void *t, UINT64 v) { gfxFenceMark(t, v); execFenceSet(((GfxFence *)t)->cell->fence, v); return S_OK; }
static const ID3D12FenceVtbl vt = {GFX_VT_CHILD, completed, onCompletion, fenceSignal};

static GfxFence *unwrap_fence(void *fence) {
  if (!fence) return NULL;
  GfxFence *gf = gfxAs(fence, K_FENCE);
  if (gf) return gf;
  GfxXsFence *xf = (GfxXsFence *)fence;
  if (xf->magic == GFX_XS_MAGIC && xf->kind == GFX_XS_KIND_FENCE && xf->inner) {
    return gfxAs(xf->inner, K_FENCE);
  }
  return NULL;
}

int gfxFenceCanSignalMaint(void *fence) {
  GfxFence *gf = unwrap_fence(fence);
  return (gf && gf->cell && gf->o.dev && gf->o.dev->exec) ? 1 : 0;
}

static HRESULT signal_maint(void *fence, uint64_t value, int owned, uint64_t own_lo, uint64_t own_hi) {
  if (!fence) return S_OK;
  GfxFence *gf = unwrap_fence(fence);
  if (!gf || !gf->cell || !gf->o.dev || !gf->o.dev->exec) {
    ID3D12Fence *f = (ID3D12Fence *)fence;
    return f->v->Signal(f, value);
  }
  GfxDevice *d = gf->o.dev;
  gfxLock(d);
  int ok = owned ? execSignalMaintOwned(d->exec, gf->cell->fence, value, own_lo, own_hi)
                 : execSignalMaint(d->exec, gf->cell->fence, value);
  if (ok && value > gf->cell->hi) gf->cell->hi = value;
  gfxUnlock(d);
  if (!ok) {
    return gfxRefuse(d, E_FAIL, "gfxFenceSignalMaint", "executor refused MAINT fence signal");
  }
  return S_OK;
}
HRESULT gfxFenceSignalMaint(void *fence, uint64_t value) {
  return signal_maint(fence, value, 0, 0, 0);
}
HRESULT gfxFenceSignalMaintOwned(void *fence, uint64_t value, uint64_t own_lo, uint64_t own_hi) {
  return signal_maint(fence, value, 1, own_lo, own_hi);
}

HRESULT gfxCreateFence(void *This, UINT64 v, UINT flags, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateFence";
  GfxDevice *d = This;
  if (!out) return S_FALSE;
  *out = NULL;
  if (flags) return gfxRefuse(d, E_NOTIMPL, W, "flags %x", flags);
  GfxFence *f = calloc(1, sizeof *f);
  if (!f) return E_OUTOFMEMORY;
  gfxLock(d); f->cell = cellGet(d, v); gfxUnlock(d);
  if (!f->cell) { free(f); return gfxRefuse(d, E_OUTOFMEMORY, W, "execFence failed"); }
  gfxObjInit(&f->o, d, K_FENCE, &vt, destroy);
  return gfxObjOut(&f->o, id, out);
}

HRESULT gfxMultiFence(void *This, void *const *fences, const UINT64 *v, UINT n, UINT flags, HANDLE ev) {
  static const char W[] = "ID3D12Device1::SetEventOnMultipleFenceCompletion";
  GfxDevice *d = This;
  if (!fences || !v || !n || flags > 1) return gfxRefuse(d, E_INVALIDARG, W, "bad argument");
  for (UINT i = 0; i < n; i++) if (!gfxAs(fences[i], K_FENCE)) return gfxRefuse(d, E_INVALIDARG, W, "fence %u", i);
  if (flags == 1 && n > 1) return gfxRefuse(d, E_NOTIMPL, W, "wait-any");
  if (ev && n > 1) return gfxRefuse(d, E_NOTIMPL, W, "wait-all with an event");
  for (UINT i = 0; i < n; i++) { HRESULT hr = notify(fences[i], v[i], ev, W); if (hr != S_OK) return hr; }
  return S_OK;
}
