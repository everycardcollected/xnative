// gfx_device.c: object model, device vtable, guest memory helpers.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_mc2rec.h"
#include "xn_rawpages.h"
#include <unistd.h>
#include <time.h>
#include "gfx_internal.h"
#include "xn_alarm.h"
#include "gfx_native_bind.h"
#include "gfx_front.h"
#include "exec_dev.h"
#include "xn_rt_exec.h"          // execRtReport
#include "xn_prof.h"             // disarm wait timing
#include "xn_prod_defaults.h"

#define IID(n, a, b, c, ...) const GUID IID_##n = {a, b, c, {__VA_ARGS__}}
IID(IUnknown, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
IID(ID3D12Object, 0xc4fec28f, 0x7966, 0x4e95, 0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8);
IID(ID3D12DeviceChild, 0x905db94b, 0xa00c, 0x4140, 0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57);
IID(ID3D12Pageable, 0x63ee58fb, 0x1268, 0x4835, 0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6);
IID(ID3D12RootSignature, 0xc54a6b66, 0x72df, 0x4ee8, 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14);
IID(ID3D12Heap, 0x6b3b2502, 0x6e51, 0x45b3, 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3);
IID(ID3D12Resource, 0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);
IID(ID3D12CommandAllocator, 0x6102dee4, 0xaf59, 0x4b09, 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24);
IID(ID3D12Fence, 0x0a753dcf, 0xc4d8, 0x4b91, 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);
IID(ID3D12PipelineState, 0x765a30f3, 0xf624, 0x4c6f, 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45);
IID(ID3D12DescriptorHeap, 0x8efb471d, 0x616c, 0x4f49, 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);
IID(ID3D12CommandSignature, 0xc36a797c, 0xec80, 0x4f0a, 0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1);
IID(ID3D12CommandList, 0x7116d91c, 0xe7e4, 0x47ce, 0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5);
IID(ID3D12GraphicsCommandList, 0x5b160d0f, 0xac1b, 0x4185, 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55);
IID(ID3D12GraphicsCommandList1, 0x553103fb, 0x1fe7, 0x4557, 0xbb, 0x38, 0x94, 0x6d, 0x7d, 0x0e, 0x7c, 0xa7);
IID(ID3D12GraphicsCommandList2, 0x38c3e585, 0xff17, 0x412c, 0x91, 0x50, 0x4f, 0xc6, 0xf9, 0xd7, 0x2a, 0x28);
IID(ID3D12GraphicsCommandList3, 0x6fda83a7, 0xb84c, 0x4e38, 0x9a, 0xc8, 0xc7, 0xbd, 0x22, 0x01, 0x6b, 0x3d);
IID(ID3D12GraphicsCommandList4, 0x8754318e, 0xd3a9, 0x4541, 0x98, 0xcf, 0x64, 0x5b, 0x50, 0xdc, 0x48, 0x74);
IID(ID3D12GraphicsCommandList5, 0x55050859, 0x4024, 0x474c, 0x87, 0xf5, 0x64, 0x72, 0xea, 0xee, 0x44, 0xea);
IID(ID3D12GraphicsCommandList6, 0xc3827890, 0xe548, 0x4cfa, 0x96, 0xcf, 0x56, 0x89, 0xa9, 0x37, 0x0f, 0x80);
IID(ID3D12CommandQueue, 0x0ec870a6, 0x5d7e, 0x4c22, 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed);
IID(ID3D12Device, 0x189819f1, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7);
IID(ID3D12Device1, 0x77acce80, 0x638e, 0x4e65, 0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e);
IID(ID3D12Device2, 0x30baa41e, 0xb15b, 0x475c, 0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28);
static const GUID IID_ID3D12Device11_XS = {0x5405c344u, 0xd457u, 0x444eu, {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};
static const GUID IID_ID3D12GraphicsCommandList6_XS = {0xc3827890u, 0x4024u, 0x474cu, {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};

static int idEq(REFIID a, const GUID *b) { return !memcmp(a, b, sizeof *b); }

static int speaks(uint32_t kind, REFIID id) {
  if (idEq(id, &IID_IUnknown) || idEq(id, &IID_ID3D12Object)) return 1;
  if (kind == K_DEVICE) return idEq(id, &IID_ID3D12Device) || idEq(id, &IID_ID3D12Device1) || idEq(id, &IID_ID3D12Device2) || idEq(id, &IID_ID3D12Device11_XS);
  if (idEq(id, &IID_ID3D12DeviceChild)) return 1;
  if (kind == K_LIST) {
    static const GUID *const l[] = {&IID_ID3D12CommandList, &IID_ID3D12GraphicsCommandList, &IID_ID3D12GraphicsCommandList1,
      &IID_ID3D12GraphicsCommandList2, &IID_ID3D12GraphicsCommandList3, &IID_ID3D12GraphicsCommandList4,
      &IID_ID3D12GraphicsCommandList5, &IID_ID3D12GraphicsCommandList6, &IID_ID3D12GraphicsCommandList6_XS};
    for (unsigned i = 0; i < 9; i++) if (idEq(id, l[i])) return 1;
    return 0;
  }
  if (kind == K_ROOTSIG) return idEq(id, &IID_ID3D12RootSignature);
  if (idEq(id, &IID_ID3D12Pageable)) return 1;
  switch (kind) {
    case K_QUEUE: return idEq(id, &IID_ID3D12CommandQueue);
    case K_ALLOC: return idEq(id, &IID_ID3D12CommandAllocator);
    case K_FENCE: return idEq(id, &IID_ID3D12Fence);
    case K_RESOURCE: return idEq(id, &IID_ID3D12Resource);
    case K_HEAP: return idEq(id, &IID_ID3D12Heap);
    case K_DHEAP: return idEq(id, &IID_ID3D12DescriptorHeap);
    case K_PSO: return idEq(id, &IID_ID3D12PipelineState);
    case K_CMDSIG: return idEq(id, &IID_ID3D12CommandSignature);
  }
  return 0;
}

static void vaReclaimListUnlocked(GfxDevice *d, struct GfxVaDead *list);

void gfxLock(GfxDevice *d) {
  // Descriptor producers frequently acquire this lock back-to-back.
  // Keep ownership checks without queueing each acquisition behind a
  // sleeping waiter. The separate execution queue mutex still orders submits.
  os_unfair_lock_lock_with_flags(&d->lock, OS_UNFAIR_LOCK_FLAG_ADAPTIVE_SPIN);
}
void gfxUnlock(GfxDevice *d) {
  GfxObj *stack_drops[16];
  GfxObj **drops = NULL;
  uint32_t nd = d->ndefer_drops;
  if (nd) {
    if (nd <= 16u) {
      memcpy(stack_drops, d->defer_drops, (size_t)nd * sizeof *stack_drops);
      drops = stack_drops;
    } else {
      drops = malloc((size_t)nd * sizeof *drops);
      if (!drops) abort();
      memcpy(drops, d->defer_drops, (size_t)nd * sizeof *drops);
    }
    d->ndefer_drops = 0;
  }
  struct GfxVaDead *reclaim = NULL;
  if (d->defer_va_reclaim) {
    reclaim = d->defer_va_reclaim;
    d->defer_va_reclaim = NULL;
  }
  os_unfair_lock_unlock(&d->lock);
  for (uint32_t i = 0; i < nd; i++) gfxLifeDrop(drops[i]);
  if (drops && drops != stack_drops) free(drops);
  if (reclaim) vaReclaimListUnlocked(d, reclaim);
}

static void say(GfxDevice *d, HRESULT hr, const char *where, const char *why) {
  char line[320];
  snprintf(line, sizeof line, "gfx: %s: %s (0x%08x)", where, why, (unsigned)hr);
  if (d) {
    pthread_mutex_lock(&d->last_lock);
    d->last.hr = hr;
    snprintf(d->last.where, sizeof d->last.where, "%s", where);
    snprintf(d->last.why, sizeof d->last.why, "%s", why);
    pthread_mutex_unlock(&d->last_lock);
  }
  if (d && d->cfg.log) d->cfg.log(d->cfg.ctx, line);
  else fprintf(stderr, "%s\n", line);
}

HRESULT gfxRefuse(GfxDevice *d, HRESULT hr, const char *where, const char *fmt, ...) {
  char why[160];
  va_list ap; va_start(ap, fmt); vsnprintf(why, sizeof why, fmt, ap); va_end(ap);
  say(d, hr, where, why);
  return hr;
}

void gfxFault(GfxDevice *d, const char *name, const char *where, const char *fmt, ...) {
  char why[160], detail[256];
  va_list ap; va_start(ap, fmt); vsnprintf(why, sizeof why, fmt, ap); va_end(ap);
  snprintf(detail, sizeof detail, "%s: %s", where, why);
  say(d, E_FAIL, where, why);
  if (d->cfg.fault) { d->cfg.fault(d->cfg.ctx, name, detail); return; }
  fprintf(stderr, "gfx fault %s: %s\n", name, detail);
  abort();
}

void gfxFaultRecordOnly(GfxDevice *d, const char *where, const char *fmt, ...) {
  if (!d) return;
  char why[160];
  va_list ap; va_start(ap, fmt); vsnprintf(why, sizeof why, fmt, ap); va_end(ap);
  pthread_mutex_lock(&d->last_lock);
  d->last.hr = E_FAIL;
  snprintf(d->last.where, sizeof d->last.where, "%s", where ? where : "");
  snprintf(d->last.why, sizeof d->last.why, "%s", why);
  pthread_mutex_unlock(&d->last_lock);
}

void gfxFaultCallbackOnly(GfxDevice *d, const char *name, const char *where, const char *fmt, ...) {
  char why[160], detail[256], line[320];
  va_list ap; va_start(ap, fmt); vsnprintf(why, sizeof why, fmt, ap); va_end(ap);
  snprintf(line, sizeof line, "gfx: %s: %s (0x%08x)", where, why, (unsigned)E_FAIL);
  if (d && d->cfg.log) d->cfg.log(d->cfg.ctx, line);
  else fprintf(stderr, "%s\n", line);
  snprintf(detail, sizeof detail, "%s: %s", where, why);
  if (d && d->cfg.fault) { d->cfg.fault(d->cfg.ctx, name, detail); return; }
  fprintf(stderr, "gfx fault %s: %s\n", name, detail);
  abort();
}

// Invalidate value-only descriptor range hints on both insertion and
// removal. A fresh device may reuse the address of an earlier device.
static void heapsChanged(GfxDevice *d) {
  static _Atomic uint64_t next = 1;
  atomic_store_explicit(&d->heap_generation, atomic_fetch_add_explicit(&next, 1, memory_order_relaxed),
                        memory_order_release);
}

void gfxObjInit(GfxObj *o, GfxDevice *d, GfxKind k, const void *vt, void (*destroy)(GfxObj *)) {
  o->vt = vt; o->magic = GFX_MAGIC; o->kind = k; o->dev = d; o->destroy = destroy;
  atomic_init(&o->refs, 1); atomic_init(&o->life, 1);
  if (k == K_DEVICE) return;
  gfxLifeAdd(&d->o);
  gfxLock(d);
  o->next = d->objs; if (d->objs) d->objs->prev = o;
  d->objs = o; d->nobjs++;
  if (k == K_DHEAP) {
    GfxDHeap *h = (GfxDHeap *)o;
    h->dh_prev = NULL; h->dh_next = d->dheaps;
    if (d->dheaps) d->dheaps->dh_prev = h;
    d->dheaps = h;
    heapsChanged(d);
  }
  gfxUnlock(d);
}

HRESULT gfxObjOut(GfxObj *o, REFIID id, void **out) {
  HRESULT hr = gfxQI(o, id, out);
  gfxRelease(o);               // drop the creation reference; QI took the title's
  return hr;
}

void *gfxAs(const void *p, GfxKind k) {
  const GfxObj *o = p;
  return o && o->magic == GFX_MAGIC && o->kind == (uint32_t)k ? (void *)(uintptr_t)p : NULL;
}

void gfxLifeAdd(GfxObj *o) { atomic_fetch_add(&o->life, 1); }

void gfxLifeDrop(GfxObj *o) {
  if (atomic_fetch_sub(&o->life, 1) != 1) return;
  GfxDevice *d = o->dev;
  int dev = o->kind == K_DEVICE;
  if (!dev) {
    gfxLock(d);
    if (o->prev) o->prev->next = o->next; else d->objs = o->next;
    if (o->next) o->next->prev = o->prev;
    d->nobjs--;
    if (o->kind == K_DHEAP) {
      GfxDHeap *h = (GfxDHeap *)o;
      if (h->dh_prev) h->dh_prev->dh_next = h->dh_next; else d->dheaps = h->dh_next;
      if (h->dh_next) h->dh_next->dh_prev = h->dh_prev;
      h->dh_prev = h->dh_next = NULL;
      heapsChanged(d);
    } else if (o->kind == K_RESOURCE) {
      GfxResource *r = (GfxResource *)o;
      if (r->in_uav_list) {
        if (r->uav_prev) r->uav_prev->uav_next = r->uav_next; else d->uav_res = r->uav_next;
        if (r->uav_next) r->uav_next->uav_prev = r->uav_prev;
        r->uav_prev = r->uav_next = NULL; r->in_uav_list = 0;
      }
    }
    gfxUnlock(d);
  }
  for (GfxPriv *p = o->priv, *n; p; p = n) { n = p->next; free(p); }
  free(o->name);
  o->magic = 0;
  o->destroy(o);
  if (!dev) gfxLifeDrop(&d->o);
}

HRESULT gfxQI(void *This, REFIID id, void **out) {
  GfxObj *o = This;
  if (!out) return E_POINTER;
  *out = NULL;
  if (!id) return E_INVALIDARG;
  if (!speaks(o->kind, id)) return gfxRefuse(o->dev, E_NOINTERFACE, "IUnknown::QueryInterface", "iid %08x on object kind %u", id->a, o->kind);
  gfxAddRef(o);
  *out = o;
  return S_OK;
}
ULONG gfxAddRef(void *This) { return atomic_fetch_add(&((GfxObj *)This)->refs, 1) + 1; }
ULONG gfxRelease(void *This) {
  GfxObj *o = This;
  GfxDevice *d = o->dev;
  ULONG n = atomic_fetch_sub(&o->refs, 1) - 1;
  if (n) return n;
  gfxLifeAdd(&d->o);           // keep the device through the drain below
  gfxLifeDrop(o);
  if (!atomic_load(&d->o.refs)) {  // nobody is left to reap: finish outstanding work now
    for (int pass = 0; pass < 4; pass++) {
      gfxLock(d);
      gfxLateOverLocked(d, 0, UINT64_MAX);
      int need = (d->inflight != NULL || d->va_dead != NULL || d->ndefer_drops > 0);
      gfxUnlock(d);
      if (!need) break;
      execDrain(d->exec);
      gfxLock(d); gfxReap(d); gfxUnlock(d);
      if (execHasFailure(d->exec)) break;
    }
  }
  gfxLifeDrop(&d->o);
  return 0;
}

HRESULT gfxGetPriv(void *This, REFIID id, UINT *n, void *data) {
  GfxObj *o = This;
  if (!id || !n) return E_INVALIDARG;
  HRESULT hr = DXGI_ERROR_NOT_FOUND;
  gfxLock(o->dev);
  for (GfxPriv *p = o->priv; p; p = p->next) if (!memcmp(&p->id, id, sizeof *id)) {
    hr = data && *n < p->n ? DXGI_ERROR_MORE_DATA : S_OK;
    if (data && hr == S_OK) memcpy(data, p->data, p->n);
    *n = p->n;
    break;
  }
  if (hr == DXGI_ERROR_NOT_FOUND) *n = 0;
  gfxUnlock(o->dev);
  return hr;
}
HRESULT gfxSetPriv(void *This, REFIID id, UINT n, const void *data) {
  GfxObj *o = This;
  if (!id || (n && !data)) return E_INVALIDARG;
  GfxPriv *add = NULL;
  if (data) {
    if (!(add = malloc(sizeof *add + n))) return E_OUTOFMEMORY;
    add->id = *id; add->n = n; memcpy(add->data, data, n);
  }
  gfxLock(o->dev);
  for (GfxPriv **p = &o->priv; *p; p = &(*p)->next) if (!memcmp(&(*p)->id, id, sizeof *id)) {
    GfxPriv *dead = *p; *p = dead->next; free(dead); break;
  }
  if (add) { add->next = o->priv; o->priv = add; }
  gfxUnlock(o->dev);
  return S_OK;
}
HRESULT gfxSetPrivIface(void *This, REFIID id, const void *p) {
  return gfxRefuse(((GfxObj *)This)->dev, E_NOTIMPL, "ID3D12Object::SetPrivateDataInterface", "not implemented");
}
HRESULT gfxSetName(void *This, const WCHAR *s) {
  GfxObj *o = This;
  if (!s) return E_INVALIDARG;
  size_t n = 0; while (s[n]) n++;
  WCHAR *c = malloc((n + 1) * sizeof *c);
  if (!c) return E_OUTOFMEMORY;
  memcpy(c, s, (n + 1) * sizeof *c);
  gfxLock(o->dev); free(o->name); o->name = c; gfxUnlock(o->dev);
  return S_OK;
}
HRESULT gfxGetDevice(void *This, REFIID id, void **out) { return gfxQI(((GfxObj *)This)->dev, id, out); }

uint64_t gfxHash(const void *p, size_t n) {
  const uint8_t *b = p; uint64_t h = 0xcbf29ce484222325ull, w;
  for (; n >= 8; b += 8, n -= 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
  for (; n; b++, n--) h = (h ^ *b) * 0x100000001b3ull;
  return h;
}

enum {
  VA_DEAD_DEFERRED   = 0, // waiting on referencing in-flight GfxSubmit, exec_submitting, or execVaInUse
  VA_DEAD_MAPS_QUEUE = 1, // enqueued onto MAPS via execMapAsyncEx
};

// Lifetime & quarantine policy for gfxVaFree:
// - Every direct command-list VA consumer is tracked in GfxList.va_spans + ExecLabel VAs; dynamic/indirect
//   VA consumers (shader-visible descriptor heaps, TLAS pointer arrays) set GfxSubmit.has_indirect_va = 1
//   so MAPS unmaps conservatively defer until those submits retire; queued WAIT_LABEL & queued/in-flight
//   CONVERT jobs are tracked via execVaInUse().
// - Refcount `refs` decouples GfxVaDead callback lifetime from GfxDevice teardown (even if devDestroy
//   runs while execGate is armed and MAPS items are cancelled later during execDestroy).
// - Failed or cancelled unmaps (including any post-failure executor state) stay permanently quarantined
//   (never decommitted/released) so guest/GPU memory is never recycled beneath an uncertain mapping.
// With execMapsLiveNarrowOn, EXEC_MAPS_VA_FREE lets the executor wait only for access to this address.
// A shader can reach addresses outside the recorded spans through raw descriptors.
// Wait until every submission in flight at the free has retired, including one that is just being submitted.
// If the queue stalls, omit the flag and let the executor wait for all queues.
enum { GFX_VA_EPOCH_PATIENCE = 256 };
typedef struct GfxVaDead {
  struct GfxVaDead *next;
  uint64_t va, bytes;
  uint32_t npages;
  uint8_t state;
  uint8_t wait_submitting;
  uint8_t wait_exec_va;
  uint8_t epoch;        // the provenance gate is armed (at free time)
  uint8_t proven;       // set when queued: every GfxSubmit with seq <= epoch_seq was reaped
  uint64_t epoch_seq;
  uint64_t wait_seq;
  _Atomic int refs;
  _Atomic int done;
  _Atomic int quarantined;
  _Atomic uint64_t retire_ticket;
} GfxVaDead;

static void vaDeadDrop(GfxVaDead *v) {
  if (v && atomic_fetch_sub_explicit(&v->refs, 1, memory_order_acq_rel) == 1) free(v);
}

static void vaDeadDone(void *ctx, int ok, uint64_t ticket) {
  GfxVaDead *v = (GfxVaDead *)ctx;
  if (!ok || !ticket) {
    atomic_store_explicit(&v->quarantined, 1, memory_order_release);
  } else {
    atomic_store_explicit(&v->retire_ticket, ticket, memory_order_release);
  }
  atomic_store_explicit(&v->done, 1, memory_order_release);
  vaDeadDrop(v);
}

typedef struct { uint64_t va, bytes, ticket; } GfxVaFreeRec;
enum { GFX_VA_FREE_LOG = 1024 };
static pthread_mutex_t g_va_free_mu = PTHREAD_MUTEX_INITIALIZER;
static GfxVaFreeRec g_va_free_ring[GFX_VA_FREE_LOG];
static uint32_t g_va_free_idx = 0;

static void recordVaFree(uint64_t va, uint64_t bytes, uint64_t ticket) {
  pthread_mutex_lock(&g_va_free_mu);
  g_va_free_ring[g_va_free_idx++ & (GFX_VA_FREE_LOG - 1u)] = (GfxVaFreeRec){va, bytes, ticket};
  pthread_mutex_unlock(&g_va_free_mu);
}
int gfxVaRecentlyFreed(uint64_t addr, uint64_t *out_va, uint64_t *out_bytes, uint64_t *out_ticket) {
  pthread_mutex_lock(&g_va_free_mu);
  uint32_t n = g_va_free_idx < GFX_VA_FREE_LOG ? g_va_free_idx : GFX_VA_FREE_LOG;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t slot = (g_va_free_idx - 1u - i) & (GFX_VA_FREE_LOG - 1u);
    const GfxVaFreeRec *r = &g_va_free_ring[slot];
    if (r->bytes && addr >= r->va && addr < r->va + r->bytes) {
      if (out_va) *out_va = r->va;
      if (out_bytes) *out_bytes = r->bytes;
      if (out_ticket) *out_ticket = r->ticket;
      pthread_mutex_unlock(&g_va_free_mu);
      return 1;
    }
  }
  pthread_mutex_unlock(&g_va_free_mu);
  return 0;
}

static void vaReclaimListUnlocked(GfxDevice *d, GfxVaDead *list) {
  for (GfxVaDead *v = list, *nx; v; v = nx) {
    nx = v->next;
    uint64_t rt = atomic_load_explicit(&v->retire_ticket, memory_order_acquire);
    recordVaFree(v->va, v->bytes, rt);
    if (d->exec) execInvalidateRt(d->exec, v->va, v->bytes);
    MemErr e = memDecommit(d->mem, v->va, v->bytes);
    if (e == MEM_OK) e = memRelease(d->mem, v->va, v->bytes);
    if (e != MEM_OK) gfxFault(d, "mem", "gfxVaFree", "va %llx: %s", (unsigned long long)v->va, memText(e));
    vaDeadDrop(v);
  }
}

static int vaSpansOverlap(uint64_t a_va, uint64_t a_bytes, uint64_t b_va, uint64_t b_bytes) {
  if (!a_bytes || !b_bytes) return 0;
  uint64_t a_end = (a_bytes > UINT64_MAX - a_va) ? UINT64_MAX : a_va + a_bytes;
  uint64_t b_end = (b_bytes > UINT64_MAX - b_va) ? UINT64_MAX : b_va + b_bytes;
  return a_va < b_end && b_va < a_end;
}

static int submitOverlapsVaLocked(const GfxSubmit *s, uint64_t va, uint64_t bytes) {
  if (!s) return 0;
  if (s->has_indirect_va) return 1;
  for (uint32_t i = 0; i < s->nva_spans; i++) {
    if (vaSpansOverlap(va, bytes, s->va_spans[i].va, s->va_spans[i].bytes)) return 1;
  }
  if (s->s.nlabels && s->s.labels) {
    for (uint32_t i = 0; i < s->s.nlabels; i++) {
      uint64_t lb = s->s.labels[i].bytes ? s->s.labels[i].bytes : 4u;
      if (vaSpansOverlap(va, bytes, s->s.labels[i].va, lb)) return 1;
    }
  }
  return 0;
}

static uint64_t maxReferencingSubmitSeqLocked(const GfxDevice *d, uint64_t va, uint64_t bytes) {
  uint64_t max_seq = 0;
  for (const GfxSubmit *s = d->inflight; s; s = s->next) {
    if (submitOverlapsVaLocked(s, va, bytes) && s->seq > max_seq) max_seq = s->seq;
  }
  return max_seq;
}

static int hasReferencingSubmitAtOrBeforeLocked(const GfxDevice *d, uint64_t max_seq, uint64_t va, uint64_t bytes) {
  for (const GfxSubmit *s = d->inflight; s; s = s->next) {
    if (s->seq <= max_seq && submitOverlapsVaLocked(s, va, bytes)) return 1;
  }
  return 0;
}

// any GfxSubmit with seq <= max_seq not reaped yet (the epoch gate; no span test).
static int hasInflightAtOrBeforeLocked(const GfxDevice *d, uint64_t max_seq) {
  for (const GfxSubmit *s = d->inflight; s; s = s->next) if (s->seq <= max_seq) return 1;
  return 0;
}
// Class 0 uses the ordinary unmap, 1 can use EXEC_MAPS_VA_FREE and 2 waited too long for retirement.
static uint32_t vaDeadClassLocked(const GfxDevice *d, GfxVaDead *v) {
  if (!v->epoch) return 0u;
  v->proven = !hasInflightAtOrBeforeLocked(d, v->epoch_seq);
  return v->proven ? 1u : 2u;
}
static int vaDeadMapAsync(GfxDevice *d, uint32_t cls, const ExecMap *maps, uint32_t n, uint32_t npages,
                          ExecMapAsyncExFn fn, void *ctx) {
  if (!cls) return execMapAsyncEx(d->exec, maps, n, NULL, npages, fn, ctx);
  return execMapAsyncVaFree(d->exec, maps, n, npages, cls == 1u, fn, ctx);
}
// an armed item whose span wait is over: keep it deferred while its epoch is in flight, within the patience.
static int vaDeadEpochHoldLocked(const GfxDevice *d, const GfxVaDead *v) {
  return v->epoch && hasInflightAtOrBeforeLocked(d, v->epoch_seq) && d->seq - v->epoch_seq <= GFX_VA_EPOCH_PATIENCE;
}

static void enqueueVaDeadMapsLocked(GfxDevice *d, GfxVaDead *v) {
  const uint32_t cls = vaDeadClassLocked(d, v);
  v->state = VA_DEAD_MAPS_QUEUE;
  v->wait_submitting = 0;
  v->wait_exec_va = 0;
  v->wait_seq = 0;
  ExecMap map = {.va = v->va, .first_page = 0, .pages = v->npages};
  atomic_fetch_add_explicit(&v->refs, 1, memory_order_relaxed);
  if (!vaDeadMapAsync(d, cls, &map, 1, v->npages, vaDeadDone, v)) {
    atomic_store_explicit(&v->quarantined, 1, memory_order_release);
    atomic_store_explicit(&v->done, 1, memory_order_release);
    vaDeadDrop(v);
    if (!execIsDead(d->exec)) {
      gfxFault(d, "mem", "gfxVaFree", "execMapAsyncEx refused GPU page unmap for va 0x%llx (%llu bytes)",
               (unsigned long long)v->va, (unsigned long long)v->bytes);
    }
  }
}

typedef struct {
  uint32_t count;
  GfxVaDead *items[64];
} GfxVaDeadBatch;

static void vaDeadBatchDone(void *ctx, int ok, uint64_t ticket) {
  GfxVaDeadBatch *b = (GfxVaDeadBatch *)ctx;
  for (uint32_t i = 0; i < b->count; i++) {
    vaDeadDone(b->items[i], ok, ticket);
  }
  free(b);
}

// Every item of one batch has the same vaDeadClassLocked class (gfxVaFlushDeferredLocked batches per class).
static void enqueueVaDeadBatchLocked(GfxDevice *d, GfxVaDead **items, uint32_t count, uint32_t cls) {
  if (!count) return;
  if (count == 1u) {
    enqueueVaDeadMapsLocked(d, items[0]);
    return;
  }
  ExecMap maps[64];
  uint32_t max_pages = 0u;
  GfxVaDeadBatch *b = calloc(1, sizeof *b);
  if (!b) {
    for (uint32_t i = 0; i < count; i++) enqueueVaDeadMapsLocked(d, items[i]);
    return;
  }
  b->count = count;
  for (uint32_t i = 0; i < count; i++) {
    GfxVaDead *v = items[i];
    v->state = VA_DEAD_MAPS_QUEUE;
    v->wait_submitting = 0;
    v->wait_exec_va = 0;
    v->wait_seq = 0;
    maps[i] = (ExecMap){.va = v->va, .first_page = 0, .pages = v->npages};
    if (v->npages > max_pages) max_pages = v->npages;
    atomic_fetch_add_explicit(&v->refs, 1, memory_order_relaxed);
    b->items[i] = v;
  }
  if (!vaDeadMapAsync(d, cls, maps, count, max_pages, vaDeadBatchDone, b)) {
    for (uint32_t i = 0; i < count; i++) {
      GfxVaDead *v = items[i];
      atomic_store_explicit(&v->quarantined, 1, memory_order_release);
      atomic_store_explicit(&v->done, 1, memory_order_release);
      vaDeadDrop(v);
    }
    free(b);
    if (!execIsDead(d->exec)) {
      gfxFault(d, "mem", "gfxVaFree", "execMapAsyncEx refused batched GPU page unmap (%u ranges)", count);
    }
  }
}

void gfxVaFlushDeferredLocked(GfxDevice *d) {
  int failed_exec = execHasFailure(d->exec);
  uint32_t still_deferred = 0;
  GfxVaDead *ready[3][64];   // per vaDeadClassLocked class
  uint32_t nready[3] = {0, 0, 0};
  for (GfxVaDead *v = d->va_dead; v; v = v->next) {
    if (v->state != VA_DEAD_DEFERRED) continue;
    if (failed_exec) {
      atomic_store_explicit(&v->quarantined, 1, memory_order_release);
      atomic_store_explicit(&v->done, 1, memory_order_release);
      v->state = VA_DEAD_MAPS_QUEUE;
      v->wait_submitting = 0;
      v->wait_exec_va = 0;
      v->wait_seq = 0;
      continue;
    }
    if (v->wait_submitting) {
      if (d->exec_submitting > 0) { still_deferred++; continue; }
      v->wait_submitting = 0;
      v->epoch_seq = d->seq;   // every submit of the ExecuteCommandLists that was in progress at the free
      v->wait_seq = maxReferencingSubmitSeqLocked(d, v->va, v->bytes);
      v->wait_exec_va = execVaInUse(d->exec, v->va, v->bytes) ? 1u : 0u;
    }
    if (v->wait_seq > 0 && hasReferencingSubmitAtOrBeforeLocked(d, v->wait_seq, v->va, v->bytes)) {
      still_deferred++;
      continue;
    }
    if (v->wait_exec_va) {
      if (execVaInUse(d->exec, v->va, v->bytes)) { still_deferred++; continue; }
      v->wait_exec_va = 0;
    }
    if (vaDeadEpochHoldLocked(d, v)) { still_deferred++; continue; }
    const uint32_t cls = vaDeadClassLocked(d, v);
    ready[cls][nready[cls]++] = v;
    if (nready[cls] == 64u) {
      enqueueVaDeadBatchLocked(d, ready[cls], nready[cls], cls);
      nready[cls] = 0;
    }
  }
  for (uint32_t c = 0; c < 3u; c++) if (nready[c]) enqueueVaDeadBatchLocked(d, ready[c], nready[c], c);
  atomic_store_explicit(&d->va_deferred_count, still_deferred, memory_order_seq_cst);
}

static void gfxReapSubmits(GfxDevice *d);

void gfxVaWakeFlusher(GfxDevice *d) {
  if (!d || !atomic_load_explicit(&d->va_deferred_count, memory_order_seq_cst)) return;
  pthread_mutex_lock(&d->va_wake_mu);
  d->va_wake_gen++;
  pthread_cond_signal(&d->va_wake_cv);
  pthread_mutex_unlock(&d->va_wake_mu);
}

static void *vaFlusherThread(void *ctx) {
  GfxDevice *d = (GfxDevice *)ctx;
  uint64_t seen = 0;
  for (;;) {
    pthread_mutex_lock(&d->va_wake_mu);
    while (!d->va_flusher_stop && d->va_wake_gen == seen) {
      pthread_cond_wait(&d->va_wake_cv, &d->va_wake_mu);
    }
    int stop = d->va_flusher_stop;
    seen = d->va_wake_gen;
    pthread_mutex_unlock(&d->va_wake_mu);
    if (stop) break;
    // Take raw d->lock (NOT gfxUnlock) so vaFlusherThread NEVER drains d->defer_drops or
    // runs gfxLifeDrop -> devDestroy -> pthread_join(self) on itself.
    gfxLock(d);
    gfxReapSubmits(d);
    gfxVaFlushDeferredLocked(d);
    os_unfair_lock_unlock(&d->lock);
  }
  return NULL;
}

static void stopVaFlusher(GfxDevice *d) {
  if (!d) return;
  pthread_mutex_lock(&d->va_join_mu);
  if (d->va_flusher_started) {
    if (d->exec) execSetVaProgress(d->exec, NULL, d);
    pthread_mutex_lock(&d->va_wake_mu);
    d->va_flusher_stop = 1;
    pthread_cond_signal(&d->va_wake_cv);
    pthread_mutex_unlock(&d->va_wake_mu);
    pthread_join(d->va_flusher_thr, NULL);
    d->va_flusher_started = 0;
  }
  pthread_mutex_unlock(&d->va_join_mu);
}

static void onExecVaProgress(void *ctx) {
  gfxVaWakeFlusher((GfxDevice *)ctx);
}

static void reapVa(GfxDevice *d) {   // lock held; defers memDecommit/memRelease to gfxUnlock
  gfxVaFlushDeferredLocked(d);
  int failed_exec = execHasFailure(d->exec);
  uint64_t ended_ok = d->exec ? execEndedOk(d->exec) : 0;
  for (GfxVaDead **p = &d->va_dead; *p;) {
    GfxVaDead *v = *p;
    if (v->state != VA_DEAD_MAPS_QUEUE) { p = &v->next; continue; }
    if (atomic_load_explicit(&v->quarantined, memory_order_acquire) ||
        !atomic_load_explicit(&v->done, memory_order_acquire)) { p = &v->next; continue; }
    uint64_t rt = atomic_load_explicit(&v->retire_ticket, memory_order_acquire);
    if (failed_exec) {
      atomic_store_explicit(&v->quarantined, 1, memory_order_release);
      p = &v->next;
      continue;
    }
    if (!rt || ended_ok < rt) { p = &v->next; continue; }
    *p = v->next;
    v->next = d->defer_va_reclaim;
    d->defer_va_reclaim = v;
  }
}

HRESULT gfxVaAllocInBand(GfxDevice *d, uint64_t bytes, uint64_t align, uint32_t rights, uint64_t lo, uint64_t hi, uint64_t *va) {
  if (!bytes || bytes > MEM_HI - MEM_LO) return gfxRefuse(d, E_INVALIDARG, "gfxVaAlloc", "bad size %llu", (unsigned long long)bytes);
  bytes = (bytes + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
  if (align < MEM_PAGE) align = MEM_PAGE;
  gfxLock(d); gfxReap(d); gfxUnlock(d);
  MemErr e = memReserve(d->mem, 0, bytes, align, lo, hi, va);
  if (e != MEM_OK && (lo != MEM_LO || hi != MEM_HI)) e = memReserve(d->mem, 0, bytes, align, MEM_LO, MEM_HI, va);
  if (e != MEM_OK) return gfxRefuse(d, E_OUTOFMEMORY, "memReserve", "%s", memText(e));
  e = memCommit(d->mem, *va, bytes, rights, 1);
  if (e != MEM_OK) { memRelease(d->mem, *va, bytes); return gfxRefuse(d, E_OUTOFMEMORY, "memCommit", "%s", memText(e)); }
  uint32_t npages = (uint32_t)(bytes / MEM_PAGE);
  uint32_t *pages = malloc((size_t)npages * sizeof(uint32_t));
  if (!pages) { memDecommit(d->mem, *va, bytes); memRelease(d->mem, *va, bytes); return E_OUTOFMEMORY; }
  for (uint32_t i = 0; i < npages; i++) pages[i] = memPageAt(d->mem, *va + (uint64_t)i * MEM_PAGE);
  ExecMap map = {.va = *va, .first_page = 0, .pages = npages};
  int mapped = execMapAsync(d->exec, &map, 1, pages, npages, NULL, NULL);
  free(pages);
  if (!mapped) {
    memDecommit(d->mem, *va, bytes); memRelease(d->mem, *va, bytes);
    return gfxRefuse(d, E_FAIL, "gfxVaAlloc", "execMapAsync refused GPU page map");
  }
  return S_OK;
}
HRESULT gfxVaAlloc(GfxDevice *d, uint64_t bytes, uint64_t align, uint32_t rights, uint64_t *va) {
  return gfxVaAllocInBand(d, bytes, align, rights, MEM_LO, MEM_HI, va);
}
void gfxVaFree(GfxDevice *d, uint64_t va, uint64_t bytes) {
  if (!d) return;
  if (!bytes || va < MEM_LO || va >= MEM_HI || (va & (MEM_PAGE - 1))) {
    gfxFault(d, "mem", "gfxVaFree", "invalid va 0x%llx bytes %llu", (unsigned long long)va, (unsigned long long)bytes);
    return;
  }
  if (bytes > MEM_HI - va) {
    gfxFault(d, "mem", "gfxVaFree", "range overflow va 0x%llx bytes %llu", (unsigned long long)va, (unsigned long long)bytes);
    return;
  }
  uint64_t aligned = (bytes + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
  if (!aligned || aligned < bytes || aligned > MEM_HI - va || (aligned / MEM_PAGE) > UINT32_MAX) {
    gfxFault(d, "mem", "gfxVaFree", "aligned range overflow va 0x%llx bytes %llu", (unsigned long long)va, (unsigned long long)bytes);
    return;
  }
  uint32_t npages = (uint32_t)(aligned / MEM_PAGE);
  GfxVaDead *v = calloc(1, sizeof *v);
  if (!v) { gfxFault(d, "mem", "gfxVaFree", "out of memory deferring va %llx", (unsigned long long)va); return; }
  v->va = va;
  v->bytes = aligned;
  v->npages = npages;
  v->epoch = execMapsLiveNarrowOn(d->exec) ? 1u : 0u;
  atomic_init(&v->refs, 1);
  gfxLock(d);
  // Pre-publish va_deferred_count with SeqCst BEFORE inspecting inflight/execVaInUse so any
  // concurrent finished()/gfxEnded()/va_progress cannot miss waking vaFlusherThread (B6).
  atomic_fetch_add_explicit(&d->va_deferred_count, 1u, memory_order_seq_cst);
  gfxReapSubmits(d);
  v->next = d->va_dead;
  d->va_dead = v;
  if (execHasFailure(d->exec)) {
    atomic_store_explicit(&v->quarantined, 1, memory_order_release);
    atomic_store_explicit(&v->done, 1, memory_order_release);
    v->state = VA_DEAD_MAPS_QUEUE;
  } else if (d->exec_submitting > 0) {
    v->state = VA_DEAD_DEFERRED;
    v->wait_submitting = 1;
  } else {
    v->epoch_seq = d->seq;   // every GfxSubmit made so far (the in-flight ones are <= it)
    uint64_t wseq = maxReferencingSubmitSeqLocked(d, v->va, v->bytes);
    int ev_busy = execVaInUse(d->exec, v->va, v->bytes);
    if (wseq > 0 || ev_busy || vaDeadEpochHoldLocked(d, v)) {
      v->state = VA_DEAD_DEFERRED;
      v->wait_seq = wseq;
      v->wait_exec_va = ev_busy ? 1u : 0u;
    } else {
      enqueueVaDeadMapsLocked(d, v);
    }
  }
  reapVa(d);
  gfxUnlock(d);
}
int gfxGuestWrite(GfxDevice *d, uint64_t va, const void *src, size_t n) {
  uint64_t bad;
  const int ok = memHostWrite(d->mem, va, src, n, &bad);
  if (xnrecOn()) xnrecDescWriteBytes(va, src, n);   // Record the write only when tracing is enabled.
  return ok;
}
int gfxGuestRead(GfxDevice *d, uint64_t va, void *dst, size_t n) {
  uint64_t bad;
  return memHostRead(d->mem, va, dst, n, &bad);
}

void gfxLifeDropLater(GfxDevice *d, GfxObj *o) {
  if (d->ndefer_drops == d->cap_defer_drops) {
    uint32_t nc = d->cap_defer_drops ? d->cap_defer_drops * 2u : 16u;
    GfxObj **np = realloc(d->defer_drops, (size_t)nc * sizeof *np);
    if (!np) abort();
    d->defer_drops = np;
    d->cap_defer_drops = nc;
  }
  d->defer_drops[d->ndefer_drops++] = o;
}
static void gfxReapSubmits(GfxDevice *d) {
  uint64_t frontier = memGpuFrontier(d->mem);
  uint64_t ended = atomic_load_explicit(&d->ended_ticket, memory_order_acquire);
  uint64_t exec_ended = d->exec ? execEnded(d->exec) : 0;
  if (ended > frontier) frontier = ended;
  if (exec_ended > frontier) frontier = exec_ended;
  d->reaped_ticket = frontier;
  for (GfxSubmit **p = &d->inflight; *p;) {
    GfxSubmit *s = *p;
    if (!atomic_load_explicit(&s->done, memory_order_acquire)) { p = &s->next; continue; }
    uint64_t rt = atomic_load_explicit(&s->retire_ticket, memory_order_acquire);
    if (rt && frontier < rt) { p = &s->next; continue; }
    *p = s->next;
    if (s->alloc) {
      s->alloc->inflight--;
      gfxLifeDropLater(d, &s->alloc->o);
    }
    free(s->p_passes); free(s->p_draws); free(s->p_disp);
    free(s->own); free(s);
  }
  d->inflight_tail = &d->inflight;
  uint64_t low = d->seq;
  for (GfxSubmit *s = d->inflight; s; s = s->next) { if (s->seq - 1 < low) low = s->seq - 1; d->inflight_tail = &s->next; }
  d->done_seq = low;
}
void gfxReap(GfxDevice *d) {
  gfxReapSubmits(d);
  reapVa(d);
}

// These uploads follow GPU writes, so they cannot use the CPU upload shortcut.
static void emit_ended_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintUploadGpuEnded((Exec *)ctx, jobs, n);
}
// XNATIVE_READTHROUGH=count: the counters every 2 s. Weak defaults: binaries without the executor or xn_config never enter it.
__attribute__((weak)) int xnReadthroughFlag(void) { return 0; }
__attribute__((weak)) void execRtReport(Exec *e, FILE *out, const char *why) { (void)e, (void)out, (void)why; }
static void rt_count_report(GfxDevice *d) {
  static _Atomic uint64_t last_report_ns;
  if (xnReadthroughFlag() == 2 && d->exec) {  // the counting form
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), pr = atomic_load_explicit(&last_report_ns, memory_order_relaxed);
    if (t - pr >= 2000000000ull && atomic_compare_exchange_strong(&last_report_ns, &(uint64_t){pr}, t)) execRtReport(d->exec, stderr, "count");
  }
}
static void gfx_rp_write_sink(void *ctx, uint64_t ticket, const XnRpRun *runs, uint32_t nruns) {
  (void)ticket;
  GfxDevice *d = ctx;
  if (!d || !d->tex) return;
  for (uint32_t i = 0; i < nruns; i++) {
    uint32_t np = runs[i].pages & ~XN_RP_RUN_W;
    if (!np) continue;
    if (!(runs[i].pages & XN_RP_RUN_W)) continue;
    texInvalidateRawRange(d->tex, (uint64_t)runs[i].page << XN_RP_PAGE_SHIFT, (uint64_t)np << XN_RP_PAGE_SHIFT);
    if (d->tm) d->tm->wrote(d->tm->g, EXEC_MAINT_QUEUE, (uint64_t)runs[i].page << XN_RP_PAGE_SHIFT, (uint64_t)np << XN_RP_PAGE_SHIFT, XN_TM_W_RAW, execTicketArrivalHi(d->exec, ticket));
  }
}

// What a shader stored through row r of texture tid.
static GfxWrote row_wrote(const GfxDevice *d, uint32_t r, TexId tid) {
  GfxWrote w = {.tex = tid};
  if (!xn_ra_uav_area(d->ra, r, &w.area)) atomic_fetch_add_explicit(&gfx_whole_marks[GFX_WHOLE_ROW], 1, memory_order_relaxed);
  return w;
}
// Per-ticket exact UAV row drain from each ticket's own RAWPAGES slot (runs strictly before gfxEnded).
// Eliminates cross-ticket attribution races of the global uavDirty bitset; falls back to execDrainUavDirty
// only on NOSLOT (slot ring exhaustion) or when RAWPAGES is disabled.
static void gfx_rp_uav_row_sink(void *ctx, uint64_t ticket, uint32_t flags, const uint32_t *rows,
                                const uint32_t *masks, uint32_t n, const uint32_t *ops, uint32_t nops) {
  (void)masks; (void)ops; (void)nops;
  GfxDevice *d = ctx;
  if (!d || !d->ra) return;
  if (flags & XNREC_WS_NOSLOT) {
    atomic_store_explicit(&d->rp_uav_noslot_ticket, ticket, memory_order_release);
    return;
  }
  if (xnrecOn()) {
    if (n == 0) {
      xnrecWriteset(ticket, 0, NULL, NULL, 0);
    } else {
      for (uint32_t off = 0; off < n; off += 256u) {
        uint32_t chunk = (n - off) < 256u ? (n - off) : 256u;
        uint32_t tids[256];
        for (uint32_t i = 0; i < chunk; i++) {
          uint32_t r = rows[off + i];
          tids[i] = (r && r < d->cfg.view_rows) ? xn_ra_uav_owner_tag(d->ra, r) : 0u;
        }
        xnrecWriteset(ticket, off, rows + off, tids, chunk);
      }
    }
  }
  GfxWrote stack[256];
  GfxWroteSet seen;
  gfx_wrote_init(&seen, stack, 256);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t r = rows[i];
    if (!r || r >= d->cfg.view_rows) continue;
    TexId tid = xn_ra_uav_owner_tag(d->ra, r);
    if (tid) gfx_wrote_add(&seen, row_wrote(d, r, tid));
  }
  for (uint32_t j = 0; j < seen.n; j++) gfxMarkGpuWroteEnded(d, &seen.at[j], 3, ticket);   // rows exactly this ended ticket's (stamp tk_max[ticket])
  gfx_wrote_free(&seen);
  atomic_store_explicit(&d->rp_uav_handled_ticket, ticket, memory_order_release);
}

void gfxSharedLinRej(void *device, uint64_t out[5]) {
  GfxDevice *d = device;
  out[0] = d ? atomic_load_explicit(&d->sl_rej_tex, memory_order_relaxed) : 0;
  out[1] = d ? atomic_load_explicit(&d->sl_rej_usage, memory_order_relaxed) : 0;
  out[2] = d ? atomic_load_explicit(&d->sl_rej_join, memory_order_relaxed) : 0;
  out[3] = d ? atomic_load_explicit(&d->sl_rej_mem, memory_order_relaxed) : 0;
  out[4] = d ? atomic_load_explicit(&d->sl_rej_mtl, memory_order_relaxed) : 0;
}
int gfxSharedLinOn(void *device) { GfxDevice *d = device; return d ? d->shared_linear : 0; }
void gfxEnded(void *device, uint64_t ticket, int failed) {
  GfxDevice *d = device;
  uint64_t cur = atomic_load_explicit(&d->ended_ticket, memory_order_relaxed);
  while (ticket > cur && !atomic_compare_exchange_weak_explicit(&d->ended_ticket, &cur, ticket, memory_order_seq_cst, memory_order_relaxed)) {}
  // Drain exact GPU-written UAV texture rows BEFORE execFinish signals fences or reaps gone resources.
  // When RAWPAGES is active and this ticket's own slot drained cleanly via gfx_rp_uav_row_sink,
  // skip the racy global uavDirty drain; keep global drain as fallback for RAWPAGES=0 or NOSLOT.
  const int rp_handled = xnRawpagesFlag() != 0
      && atomic_load_explicit(&d->rp_uav_handled_ticket, memory_order_acquire) == ticket
      && atomic_load_explicit(&d->rp_uav_noslot_ticket, memory_order_acquire) != ticket;
  // Drain this ticket's dirty rows first and stamp them with its own arrival bound.
  // Use the committed bound after each drain of the shared bitset, which also receives rows from released slots.
  if (d->ra && d->exec && !rp_handled) {
    uint32_t rows[256];
    uint32_t nr, rec_first = 0;
    int noslot = 1, global_extra = 0;
    for (int pass = 0; pass < 2; pass++) {
      for (;;) {
        int ns = 1;
        nr = pass == 0 ? execDrainUavDirtyTicket(d->exec, ticket, rows, 256u, &ns) : execDrainUavDirty(d->exec, rows, 256u);
        if (pass == 0) noslot = ns;
        if (!nr) break;
        if (pass == 1 && !noslot) global_extra = 1;
        const uint64_t stamp = pass == 1 ? execDrainStampCommitted(d->exec) : 0;   // after the drain
        if (xnrecOn()) {  // Record drained rows and owners before processing them.
          uint32_t tids[256];
          for (uint32_t i = 0; i < nr; i++) tids[i] = (rows[i] && rows[i] < d->cfg.view_rows) ? xn_ra_uav_owner_tag(d->ra, rows[i]) : 0u;
          xnrecWriteset(ticket, rec_first, rows, tids, nr);
          rec_first += nr;
        }
        GfxWrote stack[256];
        GfxWroteSet seen;
        gfx_wrote_init(&seen, stack, 256);
        for (uint32_t i = 0; i < nr; i++) {
          uint32_t r = rows[i];
          if (!r || r >= d->cfg.view_rows) continue;
          TexId tid = xn_ra_uav_owner_tag(d->ra, r);
          if (tid) gfx_wrote_add(&seen, row_wrote(d, r, tid));
        }
        for (uint32_t i = 0; i < seen.n; i++) {
          const TexId tid = seen.at[i].tex;
          // A completed SharedLinear write already reached guest memory. A failed ticket still needs a record.
          if (pass == 0 && d->shared_linear && texGpuWroteDoneSl(d->tex, tid, execTicketArrivalHi(d->exec, ticket), failed)) {
            if (d->tm) d->tm->surface_wrote(d->tm->g, EXEC_MAINT_QUEUE, tid, execTicketArrivalHi(d->exec, ticket));
            continue;
          }
          if (pass == 0) gfxMarkGpuWroteEnded(d, &seen.at[i], 3, ticket);   // exact: stamp tk_max[ticket]
          else {
            gfxMarkGpuWroteStamped(d, &seen.at[i], 3, stamp);
          }
        }
        gfx_wrote_free(&seen);
        if (nr < 256u) break;
      }
    }
    execRbSlotNote(d->exec, noslot, global_extra);
    if (xnrecOn() && rec_first == 0) xnrecWriteset(ticket, 0, NULL, NULL, 0);  // measured empty
  } else if (d->exec) {
    int ns = 1;
    (void)execDrainUavDirtyTicket(d->exec, ticket, NULL, 0u, &ns);   // release (RB-1b): bits -> global bitset
  }
  // A failed ticket can write through targets, copies or dirty rows.
  // Mark those writes uncertain before the completion counter passes the ticket.
  if (failed && d->shared_linear && d->exec) (void)texSlNoteFailed(d->tex, execTicketArrivalLo(d->exec, ticket));
  // Commit raw reads only after GPU completion and after this ticket's dirty rows have advanced write_gen.
  gfxDrainRawCommits(d, ticket, failed);
  if (d->tex) {  // ticket-end write-backs of surfaces
    XNREC_REASON_BEGIN(XNREC_R_ENDED);
    (void)texEndedEmit(d->tex, ticket, emit_ended_cb, d->exec);
    XNREC_REASON_END();
  }
  // Taking gfxLock on the completion thread can deadlock a guest write waiting in execConvertSync.
  gfxVaWakeFlusher(d);
  rt_count_report(d);
  // EXEC_ENDED_EXIT_SKIPPED: never submitted (exec logs it as [EXIT_DRAIN] ... not a GPU fault).
  if (failed && failed != EXEC_ENDED_EXIT_SKIPPED) fprintf(stderr, "[gfxEnded] ticket %llu failed on the GPU\n", (unsigned long long)ticket);
}

static void texGone(void *ctx, uint32_t h, uint32_t st, uint64_t after) {
  (void)after;
  GfxDevice *d = ctx;
  if (h) execReleaseAfterQueued(d->exec, h);
  if (st) execReleaseAfterQueued(d->exec, st);
}

static void onExecRowFreed(void *ctx, uint32_t row, uint32_t generation) {
  GfxDevice *d = ctx;
  if (d && d->ra && generation) xn_ra_exec_row_freed(d->ra, row, generation);
}

void gfxConsumerRegisterLocked(GfxDevice *d, GfxConsumer *c, uint64_t seq) {
  if (!d || !c) return;
  if (c->active) {
    c->seq = seq;
    return;
  }
  c->seq = seq;
  c->prev = NULL;
  c->next = d->consumers_head;
  if (d->consumers_head) d->consumers_head->prev = c;
  d->consumers_head = c;
  c->active = 1;
}

void gfxConsumerUnregisterLocked(GfxDevice *d, GfxConsumer *c) {
  if (!d || !c || !c->active) return;
  if (c->prev) c->prev->next = c->next;
  else d->consumers_head = c->next;
  if (c->next) c->next->prev = c->prev;
  c->prev = c->next = NULL;
  c->seq = 0;
  c->active = 0;
}

void gfxConsumerSyncLocked(GfxDevice *d) {
  if (!d || !d->ra) return;
  uint64_t min_seq = 0;
  for (GfxConsumer *c = d->consumers_head; c; c = c->next) {
    if (c->seq && (!min_seq || c->seq < min_seq)) min_seq = c->seq;
  }
  if (d->exec_submitting && d->submitting_seq && (!min_seq || d->submitting_seq < min_seq)) {
    min_seq = d->submitting_seq;
  }
  xn_ra_set_consumer_watermarks(d->ra, d->consumer_seq, min_seq);
}

void gfxDeviceSetPsoLogForTest(GfxDevice *d, int enable) {
  if (!d) return;
  atomic_store_explicit(&d->pso_log_override, enable ? 1 : 0, memory_order_release);
}

void gfxDeviceQuiescePsoWorkers(void *dev) {
  GfxDevice *d = (GfxDevice *)dev;
  if (!d || d->o.magic != GFX_MAGIC || d->o.kind != K_DEVICE) return;
  atomic_store_explicit(&d->pso_quiesced, 1, memory_order_release);
  gfxNbStopDevice(d);
  gfxShaderLiveStop();
  gfxBgPsoStop(d);
  // Stop & join vaFlusherThread BEFORE callers invoke execDestroy(d->exec).
  stopVaFlusher(d);
  // a retirement wake that lost the race with the join must not strand a deferred VA unmap.
  // Synchronously reap + flush + drain while Exec is still live (bounded passes, like devDestroy).
  // Hold a device life ref: gfxUnlock may drop the last allocator ref.
  gfxLifeAdd(&d->o);
  for (int pass = 0; pass < 4; pass++) {
    gfxLock(d);
    gfxReap(d);
    // include d->ndefer_drops > 0 so allocator drops during gfxUnlock that queue new
    // gfxVaFree() unmaps are also drained before quiesce returns!
    int need = (d->inflight != NULL || d->va_dead != NULL || d->ndefer_drops > 0);
    gfxUnlock(d);
    if (!need) break;
    execDrain(d->exec);
    if (execHasFailure(d->exec)) { gfxLock(d); gfxReap(d); gfxUnlock(d); break; }
  }
  gfxLifeDrop(&d->o);
}

static void devDestroy(GfxObj *o) {
  GfxDevice *d = (GfxDevice *)o;
  atomic_store_explicit(&d->pso_quiesced, 1, memory_order_release);
  gfxNbStopDevice(d);
  gfxShaderLiveStop();
  gfxBgPsoStop(d);
  for (int pass = 0; pass < 4 && (d->inflight || d->va_dead); pass++) {
    execDrain(d->exec);
    gfxLock(d); gfxReap(d); gfxUnlock(d);
    if (execHasFailure(d->exec)) break;
  }
  gfxDeferResQuiesce();   // drain any offloaded defer_res jobs before tearing down device storage
  execDrain(d->exec);
  gfxNbStopDevice(d);
  stopVaFlusher(d);
  execSetRowFreed(d->exec, NULL, d);
  xnRpSetWriteSink(NULL, NULL);
  xnRpSetRowSink(NULL, NULL);
  for (GfxVaDead *v = d->defer_va_reclaim, *n; v; v = n) { n = v->next; vaDeadDrop(v); }
  d->defer_va_reclaim = NULL;
  for (GfxVaDead *v = d->va_dead, *n; v; v = n) { n = v->next; vaDeadDrop(v); }
  gfxFreeRawCommits(d);
  texSetGone(d->tex, NULL, NULL);
  pthread_mutex_destroy(&d->raw_commit_mu);
  pthread_cond_destroy(&d->va_wake_cv);
  pthread_mutex_destroy(&d->va_wake_mu);
  pthread_mutex_destroy(&d->va_join_mu);
  pthread_mutex_destroy(&d->queue_mu);
  gfx_uav_free(&d->uav_levels);
  pthread_mutex_destroy(&d->last_lock);
  pthread_cond_destroy(&d->pso_wait_cv);
  pthread_mutex_destroy(&d->pso_wait_mu);
  pthread_mutex_destroy(&d->pso_log_mu);
  free(d->x11_ring);
  free(d->defer_drops);
  free(d->defer_rows);
  free(d->defer_res);
  if (d->ra) {
    if (d->owns_ra) xn_ra_destroy(d->ra);
    else xn_ra_reset_gfx_domain(d->ra, 2);
  }
  free(d->row_res); free(d->row_uav); free(d->row_meta); free(d->own_of); free(d->samps); free(d->sync_jobs); free(d);
}

// ---- small device methods ----
static UINT nodeCount(void *t) { return 1; }
static UINT increment(void *t, UINT type) { return gfxStride(type); }
static HRESULT feature(void *t, UINT f, void *p, UINT n) {
  GfxDevice *d = t;
  UINT *u = p;
  if (!p) return E_INVALIDARG;
  if (f == D3D12_FEATURE_ARCHITECTURE && n == 16) {
    if (u[0]) return gfxRefuse(d, E_INVALIDARG, "ID3D12Device::CheckFeatureSupport", "node %u", u[0]);
    u[1] = 0; u[2] = 1; u[3] = 1; return S_OK; }   // not tile based, UMA, cache coherent
  if (f == D3D12_FEATURE_SHADER_MODEL && n == 4) { if (u[0] > 0x65) u[0] = 0x65; return S_OK; }
  if (f == D3D12_FEATURE_ROOT_SIGNATURE && n == 4) { if (u[0] > 2) u[0] = 2; return S_OK; }
  if (f == D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT && n == 8) { u[0] = u[1] = 40; return S_OK; }
  return gfxRefuse(d, E_NOTIMPL, "ID3D12Device::CheckFeatureSupport", "feature %u size %u", f, n);
}
static HRESULT createAlloc(void *t, UINT ty, REFIID id, void **o) { return gfxCreateAlloc(t, ty, id, o); }
static HRESULT createDHeap(void *t, const D3D12_DESCRIPTOR_HEAP_DESC *p, REFIID id, void **o) { return gfxCreateDescHeap(t, p, id, o); }
static D3D12_HEAP_PROPERTIES *customProps(void *t, D3D12_HEAP_PROPERTIES *r, UINT node, UINT type) {
  // UMA: every heap type is cacheable L0 memory.
  *r = (D3D12_HEAP_PROPERTIES){D3D12_HEAP_TYPE_CUSTOM, type == D3D12_HEAP_TYPE_UPLOAD ? 2 : 3, 1, 1, 1};
  return r;
}
static HRESULT resident(void *t, UINT n, void *const *o) {   // unified memory: committed objects are always resident
  for (UINT i = 0; i < n; i++) if (!o || !o[i] || ((GfxObj *)o[i])->magic != GFX_MAGIC)
    return gfxRefuse(t, E_INVALIDARG, "ID3D12Device::MakeResident/Evict", "object %u", i);
  return S_OK;
}
static HRESULT removed(void *t) { return S_OK; }
static LUID *luid(void *t, LUID *r) { r->LowPart = 0x584e; r->HighPart = 0; return r; }
#define NOHR(name, where, ...) static HRESULT name(void *t, __VA_ARGS__) { return gfxRefuse(t, E_NOTIMPL, where, "not implemented"); }
NOHR(noReserved, "ID3D12Device::CreateReservedResource", const D3D12_RESOURCE_DESC *a, UINT b, const D3D12_CLEAR_VALUE *c, REFIID e, void **f)
NOHR(noShared, "ID3D12Device::CreateSharedHandle", void *a, const void *b, DWORD c, const WCHAR *e, HANDLE *f)
NOHR(noOpen, "ID3D12Device::OpenSharedHandle", HANDLE a, REFIID b, void **c)
NOHR(noOpenName, "ID3D12Device::OpenSharedHandleByName", const WCHAR *a, DWORD b, HANDLE *c)
NOHR(noStable, "ID3D12Device::SetStablePowerState", BOOL a)
NOHR(noLibrary, "ID3D12Device1::CreatePipelineLibrary", const void *a, SIZE_T b, REFIID c, void **e)
NOHR(noPriority, "ID3D12Device1::SetResidencyPriority", UINT a, void *const *b, const UINT *c)
static void noTiling(void *t, void *a, UINT *b, void *c, void *e, UINT *f, UINT g, void *h) {
  gfxFault(t, "notimpl", "ID3D12Device::GetResourceTiling", "not implemented");
}

static const ID3D12Device2Vtbl vt = {
  gfxQI, gfxAddRef, gfxRelease, gfxGetPriv, gfxSetPriv, gfxSetPrivIface, gfxSetName,
  nodeCount, gfxCreateQueue, createAlloc, gfxCreateGfxPso, gfxCreateCsPso, gfxCreateList, feature, createDHeap, increment,
  gfxCreateRootSig, gfxCBV, gfxSRV, gfxUAV, gfxRTV, gfxDSV, gfxSampler, gfxCopyDescs, gfxCopyDescsSimple, gfxAllocInfo, customProps,
  gfxCommitted, gfxHeapCreate, gfxPlaced, noReserved, noShared, noOpen, noOpenName, resident, resident, gfxCreateFence, removed,
  gfxFootprints, gfxCreateQueryHeap, noStable, gfxCreateCmdSig, noTiling, luid,
  noLibrary, gfxMultiFence, noPriority, gfxCreatePsoStream};

const XnTmOps *g_xn_tm_ops;
HRESULT gfxCreateDevice(Mem *mem, Tex *tex, Exec *exec, const GfxConfig *cfg, REFIID id, void **out) {
  if (!out) return E_POINTER;
  *out = NULL;
  if (!mem || !tex || !exec || !cfg || !cfg->queues || cfg->queues > 16 || cfg->view_rows < 2 || cfg->sampler_rows < 2 ||
      cfg->sampler_rows > 1u << 24)
    return gfxRefuse(NULL, E_INVALIDARG, "gfxCreateDevice", "bad argument");
  // in-process gpuc (src/gpuc reads XNATIVE_GPUC2 / XNATIVE_MSC_* with plain getenv) must see the same
  // production defaults the gfx stage keys resolve. No-op for every name already set (xnative_run main did it).
  (void)xnApplyProdDefaults();
  GfxDevice *d = calloc(1, sizeof *d);
  if (!d) return E_OUTOFMEMORY;
  d->mem = mem; d->tex = tex; d->exec = exec; d->cfg = *cfg;
  d->tm = g_xn_tm_ops;
  d->ra = (XnRa *)texRa(tex);
  if (d->ra) {
    d->owns_ra = 0;
    xn_ra_set_row_capacity(d->ra, cfg->view_rows);
  } else {
    d->ra = xn_ra_create(cfg->view_rows);
    d->owns_ra = 1;
  }
  d->row_res = calloc(cfg->view_rows, sizeof *d->row_res);
  d->row_uav = calloc(cfg->view_rows, sizeof *d->row_uav);
  d->row_meta = calloc(cfg->view_rows, sizeof *d->row_meta);
  d->samps = calloc(cfg->sampler_rows, sizeof *d->samps);
  if (!d->ra || !d->row_res || !d->row_uav || !d->row_meta || !d->samps) {
    if (d->ra && d->owns_ra) xn_ra_destroy(d->ra);
    free(d->row_res); free(d->row_uav); free(d->row_meta); free(d->samps); free(d);
    return E_OUTOFMEMORY;
  }
  execSetRowFreed(exec, onExecRowFreed, d);
  gfxNbAttachDevice(d);
  gfxLearnStart();
  if (d->tm) d->tm->device(d->tm->g, d);
  // Reserve rows 1..XN_RAW_SAMPLER_ROWS for exec's prebuilt raw-S# sampler table when capacity allows.
  if (cfg->sampler_rows >= XN_RAW_SAMPLER_MIN_CAP) {
    for (uint32_t r = 1; r <= XN_RAW_SAMPLER_ROWS; r++) {
      d->samps[r].live = 1;
      d->samps[r].reserved = 1;
      d->samps[r].words[0] = d->samps[r].words[1] = d->samps[r].words[2] = d->samps[r].words[3] = 0xffffffffu;
    }
  }
  pthread_mutex_init(&d->queue_mu, NULL);
  gfx_uav_init(&d->uav_levels);
  d->lock = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
  pthread_mutex_init(&d->last_lock, NULL);
  pthread_mutex_init(&d->pso_wait_mu, NULL);
  pthread_cond_init(&d->pso_wait_cv, NULL);
  atomic_init(&d->pso_quiesced, 0);
  atomic_init(&d->pso_log_override, 0);
  atomic_init(&d->pso_wait_timeout_ms, GFX_PSO_WAIT_DEFAULT_MS);
  pthread_mutex_init(&d->pso_log_mu, NULL);
  pthread_mutex_init(&d->va_join_mu, NULL);
  pthread_mutex_init(&d->va_wake_mu, NULL);
  pthread_cond_init(&d->va_wake_cv, NULL);
  pthread_mutex_init(&d->raw_commit_mu, NULL);
  if (pthread_create(&d->va_flusher_thr, NULL, vaFlusherThread, d) != 0) {
    execSetRowFreed(exec, NULL, d);
    pthread_mutex_destroy(&d->raw_commit_mu);
    pthread_cond_destroy(&d->va_wake_cv);
    pthread_mutex_destroy(&d->va_wake_mu);
    pthread_mutex_destroy(&d->va_join_mu);
    pthread_mutex_destroy(&d->pso_log_mu);
    pthread_cond_destroy(&d->pso_wait_cv);
    pthread_mutex_destroy(&d->pso_wait_mu);
    pthread_mutex_destroy(&d->last_lock);
    pthread_mutex_destroy(&d->queue_mu);
    gfx_uav_free(&d->uav_levels);
    if (d->ra && d->owns_ra) xn_ra_destroy(d->ra);
    free(d->row_res); free(d->row_uav); free(d->row_meta); free(d->samps); free(d);
    return E_OUTOFMEMORY;
  }
  d->va_flusher_started = 1;
  execSetVaProgress(exec, onExecVaProgress, d);
  d->x11_ring = calloc(GFX_PSO_X11_RING_CAP, sizeof *d->x11_ring);
  d->x11_ring_cap = d->x11_ring ? GFX_PSO_X11_RING_CAP : 0u;
  d->inflight_tail = &d->inflight;
  d->inline_guard = !cfg->lazy_pso;
  d->sync_pso = getenv("XNATIVE_SYNC_PSO") != NULL;
  const char *live = xnProdOr(getenv("XNATIVE_LIVE_PSO_BUDGET"), XN_PROD_LIVE_PSO_BUDGET);
  d->live_pso_budget = cfg->async_pso && cfg->lazy_pso && !d->sync_pso && atoi(live);
  const char *sud = getenv("XNATIVE_SKIP_UNREADY_DRAWS");
  d->skip_unready_draws = sud && atoi(sud) != 0;
  d->live_budget_ms = -1;
  d->kept_draws = 2;
  gfxObjInit(&d->o, d, K_DEVICE, &vt, devDestroy);
  texSetGone(tex, texGone, d);
  d->shared_linear = texSharedLinearReady(tex);
  xnRpSetWriteSink(gfx_rp_write_sink, d);
  if (xnRawpagesFlag() != 0) xnRpSetRowSink(gfx_rp_uav_row_sink, d);
  texSetExplicitWrite(tex, 1);
  texSetConvCoalesce(tex, XN_COH_WIDEN_BOTH | XN_COH_WIDEN_LEVEL);   // Both-gap merge + whole-level promotion
  return gfxObjOut(&d->o, id, out);
}

struct XnRa *gfxDeviceRa(void *p) { GfxDevice *d = p; return d ? d->ra : NULL; }
uint32_t gfxLiveObjects(void *p) { GfxDevice *d = p; gfxLock(d); gfxReap(d); gfxUnlock(d); gfxLock(d); uint32_t n = d->nobjs; gfxUnlock(d); return n; }
GfxRefusal gfxLastRefusal(void *p) { GfxDevice *d = p; pthread_mutex_lock(&d->last_lock); GfxRefusal r = d->last; pthread_mutex_unlock(&d->last_lock); return r; }
GfxPsoStats gfxPsoStats(void *p) {
  GfxDevice *d = p;
  if (!d) return (GfxPsoStats){0};
  GfxPsoStats s;
  s.async_pso_inflight = atomic_load_explicit(&d->async_pso_inflight, memory_order_acquire);
  s.async_pso_completed = atomic_load_explicit(&d->async_pso_completed, memory_order_relaxed);
  s.async_pso_queued = atomic_load_explicit(&d->async_pso_queued, memory_order_relaxed);
  s.idle_prewarm_inflight = atomic_load_explicit(&d->idle_prewarm_inflight, memory_order_acquire);
  return s;
}
GfxDropCounts gfxDropCounts(void *p) {
  GfxDevice *d = p;
  GfxDropCounts c = {0};
  if (!d) return c;
  c.live_budget_skipped = atomic_load_explicit(&d->live_budget_skipped, memory_order_relaxed);
  c.live_budget_stipple_skipped = atomic_load_explicit(&d->live_budget_stipple_skipped, memory_order_relaxed);
  c.live_budget_fallback_skipped = atomic_load_explicit(&d->live_budget_fallback_skipped, memory_order_relaxed);
  c.live_budget_wait_ns = atomic_load_explicit(&d->live_budget_wait_ns, memory_order_relaxed);
  c.async_pso_skipped = atomic_load_explicit(&d->async_pso_skipped, memory_order_relaxed);
  c.async_stipple_skipped = atomic_load_explicit(&d->async_stipple_skipped, memory_order_relaxed);
  c.async_depth_write_skipped = atomic_load_explicit(&d->async_depth_write_skipped, memory_order_relaxed);
  c.live_budget_ms = d->live_budget_ms;
  c.live_class_vodka = d->live_class_vodka;
  c.live_wait_cnt = atomic_load_explicit(&d->live_wait_cnt, memory_order_relaxed);
  c.live_wait_ready = atomic_load_explicit(&d->live_wait_ready, memory_order_relaxed);
  c.live_wait_max_ns = atomic_load_explicit(&d->live_wait_max_ns, memory_order_relaxed);
  c.live_wait_skipped = atomic_load_explicit(&d->live_wait_skipped, memory_order_relaxed);
  c.live_depthonly_skipped = atomic_load_explicit(&d->live_depthonly_skipped, memory_order_relaxed);
  c.live_nodepth_skipped = atomic_load_explicit(&d->live_nodepth_skipped, memory_order_relaxed);
  for (int i = 0; i < 5; i++) c.strict_why[i] = atomic_load_explicit(&d->strict_why[i], memory_order_relaxed);
  c.strict_wait_n = atomic_load_explicit(&d->strict_wait_n, memory_order_relaxed);
  c.strict_wait_ge16 = atomic_load_explicit(&d->strict_wait_ge16, memory_order_relaxed);
  c.strict_wait_ge100 = atomic_load_explicit(&d->strict_wait_ge100, memory_order_relaxed);
  c.strict_wait_ge1000 = atomic_load_explicit(&d->strict_wait_ge1000, memory_order_relaxed);
  c.strict_wait_max_ns = atomic_load_explicit(&d->strict_wait_max_ns, memory_order_relaxed);
  c.kept_wait_n = atomic_load_explicit(&d->kept_wait_n, memory_order_relaxed);
  c.kept_wait_ns = atomic_load_explicit(&d->kept_wait_ns, memory_order_relaxed);
  c.kept_wait_max_ns = atomic_load_explicit(&d->kept_wait_max_ns, memory_order_relaxed);
  c.sib_queued = atomic_load_explicit(&g_gfx_sib_queued, memory_order_relaxed);
  c.sib_warmed = atomic_load_explicit(&g_gfx_sib_warmed, memory_order_relaxed);
  c.sib_hit = atomic_load_explicit(&g_gfx_sib_hit, memory_order_relaxed);
  c.auto_hints_added = atomic_load_explicit(&g_gfx_auto_hints_added, memory_order_relaxed);
  c.strict_cold_first_use = atomic_load_explicit(&d->strict_cold_first_use, memory_order_relaxed);
  c.strict_cold_idle_q = atomic_load_explicit(&d->strict_cold_idle_q, memory_order_relaxed);
  c.strict_joined_lowqos = atomic_load_explicit(&d->strict_joined_lowqos, memory_order_relaxed);
  c.nb_sync_fb_n = atomic_load_explicit(&d->nb_sync_fb_n, memory_order_relaxed);
  c.nb_sync_fb_max_ns = atomic_load_explicit(&d->nb_sync_fb_max_ns, memory_order_relaxed);
  c.strict_pw_queued = atomic_load_explicit(&g_gfx_strict_pw_queued, memory_order_relaxed);
  c.strict_pw_warmed = atomic_load_explicit(&g_gfx_strict_pw_warmed, memory_order_relaxed);
  { GfxIdleCsStats st; gfxBgPsoIdleCsStats(&st); c.strict_pw_on = (int)st.strict_on; }
  c.late_draw = atomic_load_explicit(&d->drop_late_draw, memory_order_relaxed);
  c.failed_draw = atomic_load_explicit(&d->drop_failed_draw, memory_order_relaxed);
  c.fmt_draw = atomic_load_explicit(&d->drop_fmt_draw, memory_order_relaxed);
  c.as_draw = atomic_load_explicit(&d->drop_as_draw, memory_order_relaxed);
  c.rect_indexed_draw = atomic_load_explicit(&d->drop_rect_idx_draw, memory_order_relaxed);
  c.late_disp = atomic_load_explicit(&d->drop_late_disp, memory_order_relaxed);
  c.failed_disp = atomic_load_explicit(&d->drop_failed_disp, memory_order_relaxed);
  return c;
}
int gfxFaultIsInline(void *p, uint64_t addr) {
  GfxDevice *d = p; int hit = 0;
  if (!__atomic_load_n(&d->sealed_chunks, __ATOMIC_ACQUIRE)) return 0;
  gfxLock(d);
  for (GfxChunk *c = d->sealed_chunks; c && !hit; c = c->snext) hit = addr >= c->va && addr < c->va + c->sealed;
  gfxUnlock(d);
  return hit;
}
void gfxProbeRow(void *p, uint32_t row, char *out, size_t max) {
  if (!out || !max) return;
  out[0] = 0;
  GfxDevice *d = p;
  if (!d || !row || row >= d->cfg.view_rows) { snprintf(out, max, "oob"); return; }
  GfxResource *r = NULL;
  gfxLock(d);
  r = d->row_res[row];
  if (r) gfxLifeAdd(&r->o);
  gfxUnlock(d);
  if (!r) { snprintf(out, max, "no-res"); return; }
  uint32_t pg_cpu = r->va ? memPageAt(d->mem, r->va) : MEM_NONE;
  uint32_t pg_gpu = r->va ? memGpuPageAt(d->mem, r->va) : MEM_NONE;
  TexProbeInfo tp = {0};
  if (r->va && d->tex) texProbeVa(d->tex, r->va, &tp);
  int lazy = r->tex ? execTextureIsLazy(r->tex) : -1;
  snprintf(out, max, "va=0x%llx %llux%ux%u m=%u fmt=%u wr=%u lazy=%d pg_c=%u pg_g=%u tp(f=%d sl=%u c=%u g=%u b=%u s=%u wr=%u)",
           (unsigned long long)r->va, (unsigned long long)r->desc.Width, r->desc.Height, r->desc.DepthOrArraySize,
           r->desc.MipLevels, r->desc.Format, (unsigned)(r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? 1 : 0),
           lazy, pg_cpu == MEM_NONE ? 0xffffffffu : pg_cpu, pg_gpu == MEM_NONE ? 0xffffffffu : pg_gpu,
           tp.found, tp.nslots, tp.n_cpu, tp.n_gpu, tp.n_both, tp.n_stale, tp.writable);
  gfxLifeDrop(&r->o);
}

// ---- F12a pacing measurement table, real thread CPU clocks, T2 JSON & frames.tsv ----

static uint32_t pacingKeyHash(const GfxPacingKey *k) {
  uint32_t h = 2166136261u;
  const uint32_t words[8] = {k->call_kind, k->a0, k->a1, k->a2, k->a3, k->a4, k->a5, k->a6};
  for (uint32_t i = 0; i < 8u; i++) {
    h ^= words[i];
    h *= 16777619u;
  }
  return h;
}

static int pacingKeyEq(const GfxPacingKey *a, const GfxPacingKey *b) {
  return a->call_kind == b->call_kind &&
         a->a0 == b->a0 && a->a1 == b->a1 && a->a2 == b->a2 &&
         a->a3 == b->a3 && a->a4 == b->a4 && a->a5 == b->a5 && a->a6 == b->a6;
}

int gfxPacingRecord(GfxPacingTable *t, const GfxPacingKey *key,
                    uint32_t unknown_flag_bits, uint32_t unknown_event) {
  if (!t || !key || !key->call_kind) return 0;

  atomic_fetch_add_explicit(&t->total_calls, 1u, memory_order_relaxed);
  if (unknown_flag_bits != 0u) {
    atomic_fetch_add_explicit(&t->unknown_flags, 1u, memory_order_relaxed);
  }
  if (unknown_event != 0u) {
    atomic_fetch_add_explicit(&t->unknown_event_types, 1u, memory_order_relaxed);
  }
  if (key->call_kind == GFX_PACING_CALL_PRESENT_X) {
    if (key->a0 & GFX_PRESENT_FLAG_IMMEDIATE) {
      atomic_fetch_add_explicit(&t->present_immediate, 1u, memory_order_relaxed);
    }
    if (key->a0 & GFX_PRESENT_FLAG_DO_NOT_WAIT) {
      atomic_fetch_add_explicit(&t->present_do_not_wait, 1u, memory_order_relaxed);
    }
    if (key->a2 != 0u) {
      atomic_fetch_add_explicit(&t->present_src_rect_calls, 1u, memory_order_relaxed);
    }
  }

  uint32_t start = pacingKeyHash(key) % GFX_PACING_MAX_TUPLES;
  // Lock-free fast path for already-registered tuples.
  for (uint32_t step = 0; step < GFX_PACING_MAX_TUPLES; step++) {
    uint32_t idx = (start + step) % GFX_PACING_MAX_TUPLES;
    uint32_t st = atomic_load_explicit(&t->slots[idx].state, memory_order_acquire);
    if (st == 2u) {
      if (pacingKeyEq(&t->slots[idx].key, key)) {
        atomic_fetch_add_explicit(&t->slots[idx].count, 1u, memory_order_relaxed);
        goto done_record;
      }
    } else {
      break;
    }
  }

  // Cold path: claim a new slot under lightweight spinlock so concurrent first sightings never duplicate.
  while (atomic_exchange_explicit(&t->insert_lock, 1u, memory_order_acquire) != 0u) {
    sched_yield();
  }
  int placed = 0;
  for (uint32_t step = 0; step < GFX_PACING_MAX_TUPLES; step++) {
    uint32_t idx = (start + step) % GFX_PACING_MAX_TUPLES;
    uint32_t st = atomic_load_explicit(&t->slots[idx].state, memory_order_relaxed);
    if (st == 2u) {
      if (pacingKeyEq(&t->slots[idx].key, key)) {
        atomic_fetch_add_explicit(&t->slots[idx].count, 1u, memory_order_relaxed);
        placed = 1;
        break;
      }
    } else if (st == 0u) {
      t->slots[idx].key = *key;
      atomic_store_explicit(&t->slots[idx].count, 1u, memory_order_relaxed);
      atomic_store_explicit(&t->slots[idx].state, 2u, memory_order_release);
      placed = 1;
      break;
    }
  }
  atomic_store_explicit(&t->insert_lock, 0u, memory_order_release);
  if (!placed) {
    atomic_fetch_add_explicit(&t->overflow_calls, 1u, memory_order_relaxed);
  }

done_record:
  {
    uint64_t prev_log = atomic_load_explicit(&t->text_logged, memory_order_relaxed);
    while (prev_log < GFX_PACING_TEXT_LOG_CAP) {
      if (atomic_compare_exchange_weak_explicit(&t->text_logged, &prev_log, prev_log + 1u,
                                                memory_order_relaxed, memory_order_relaxed)) {
        return 1;
      }
    }
    return 0;
  }
}

int gfxPacingRecordSetInterval(GfxPacingTable *t, uint32_t interval_us, uint32_t period,
                               uint32_t flags, uint32_t has_output) {
  GfxPacingKey k = {
    .call_kind = GFX_PACING_CALL_SET_FRAME_INTERVAL,
    .a0 = interval_us,
    .a1 = period,
    .a2 = flags,
    .a3 = has_output ? 1u : 0u,
  };
  return gfxPacingRecord(t, &k, flags & ~GFX_FRAME_INTERVAL_KNOWN_MASK, 0u);
}

int gfxPacingRecordScheduleEvent(GfxPacingTable *t, uint32_t event_type, uint32_t offset_us,
                                 uint32_t has_ancillary, uint32_t ancil_count, uint32_t flags) {
  GfxPacingKey k = {
    .call_kind = GFX_PACING_CALL_SCHEDULE_FRAME_EVENT,
    .a0 = event_type,
    .a1 = offset_us,
    .a2 = flags,
    .a3 = has_ancillary ? 1u : 0u,
    .a4 = has_ancillary ? ancil_count : 0u,
  };
  return gfxPacingRecord(t, &k, flags & ~GFX_SCHED_EVENT_KNOWN_MASK,
                         event_type > GFX_FRAME_EVENT_MAX_KNOWN ? 1u : 0u);
}

int gfxPacingRecordWaitEvent(GfxPacingTable *t, uint32_t event_type, uint32_t timeout_ms,
                             uint32_t has_ancillary, uint32_t ancil_count, uint32_t flags,
                             uint32_t has_token_ptr) {
  GfxPacingKey k = {
    .call_kind = GFX_PACING_CALL_WAIT_FRAME_EVENT,
    .a0 = event_type,
    .a1 = timeout_ms,
    .a2 = flags,
    .a3 = has_ancillary ? 1u : 0u,
    .a4 = has_token_ptr ? 1u : 0u,
    .a5 = has_ancillary ? ancil_count : 0u,
  };
  return gfxPacingRecord(t, &k, flags & ~GFX_WAIT_EVENT_KNOWN_MASK,
                         event_type > GFX_FRAME_EVENT_MAX_KNOWN ? 1u : 0u);
}

int gfxPacingRecordPresentX(GfxPacingTable *t, uint32_t flags, uint32_t plane_count,
                            uint32_t src_rect_mask, const int32_t *first_src_rect4,
                            uint32_t plane_flags_or, uint32_t color_space_p0,
                            uint32_t scale_filter_p0, uint32_t has_params) {
  if (t && src_rect_mask != 0u && first_src_rect4 != NULL) {
    uint32_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&t->sample_src_rect_seen, &expected, 1u,
                                                memory_order_acq_rel, memory_order_relaxed)) {
      memcpy(t->sample_src_rect, first_src_rect4, 4u * sizeof(int32_t));
      atomic_store_explicit(&t->sample_src_rect_seen, 2u, memory_order_release);
    }
  }
  GfxPacingKey k = {
    .call_kind = GFX_PACING_CALL_PRESENT_X,
    .a0 = flags,
    .a1 = plane_count,
    .a2 = src_rect_mask,
    .a3 = plane_flags_or,
    .a4 = color_space_p0,
    .a5 = scale_filter_p0,
    .a6 = has_params ? 1u : 0u,
  };
  uint32_t unk = (flags & ~GFX_PRESENT_KNOWN_MASK) | (plane_flags_or & ~GFX_PRESENT_PLANE_KNOWN_MASK);
  return gfxPacingRecord(t, &k, unk, 0u);
}

uint64_t gfxFrontMachThreadCpuNs(uint32_t mach_thread_port) {
  if (mach_thread_port == MACH_PORT_NULL) return 0ull;
  thread_basic_info_data_t info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  kern_return_t kr = thread_info((thread_t)mach_thread_port, THREAD_BASIC_INFO,
                                 (thread_info_t)&info, &count);
  if (kr != KERN_SUCCESS) return 0ull;
  uint64_t user_ns = (uint64_t)info.user_time.seconds * 1000000000ull +
                     (uint64_t)info.user_time.microseconds * 1000ull;
  uint64_t sys_ns  = (uint64_t)info.system_time.seconds * 1000000000ull +
                     (uint64_t)info.system_time.microseconds * 1000ull;
  return user_ns + sys_ns;
}

uint64_t gfxFrontCurrentThreadCpuNs(void) {
  // pthread_mach_thread_np does not increment port refcount (no Mach port leak per frame).
  return gfxFrontMachThreadCpuNs((uint32_t)pthread_mach_thread_np(pthread_self()));
}

uint64_t gfxFrontCpuDeltaNs(uint64_t prev_ns, uint64_t cur_ns) {
  return cur_ns >= prev_ns ? (cur_ns - prev_ns) : 0ull;
}

static void jsonWriteEscaped(FILE *fp, const char *s) {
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

static const char *pacingCallName(uint32_t kind) {
  switch (kind) {
    case GFX_PACING_CALL_SET_FRAME_INTERVAL:   return "SetFrameIntervalX";
    case GFX_PACING_CALL_SCHEDULE_FRAME_EVENT: return "ScheduleFrameEventX";
    case GFX_PACING_CALL_WAIT_FRAME_EVENT:     return "WaitFrameEventX";
    case GFX_PACING_CALL_PRESENT_X:            return "PresentX";
    default:                                   return "Unknown";
  }
}

typedef struct {
  GfxPacingKey key;
  uint64_t count;
} PacingRowSnap;

static int pacingRowCmp(const void *va, const void *vb) {
  const PacingRowSnap *a = (const PacingRowSnap *)va;
  const PacingRowSnap *b = (const PacingRowSnap *)vb;
  if (a->key.call_kind != b->key.call_kind) return a->key.call_kind < b->key.call_kind ? -1 : 1;
  if (a->count != b->count) return a->count > b->count ? -1 : 1;
  const uint32_t wa[7] = {a->key.a0, a->key.a1, a->key.a2, a->key.a3, a->key.a4, a->key.a5, a->key.a6};
  const uint32_t wb[7] = {b->key.a0, b->key.a1, b->key.a2, b->key.a3, b->key.a4, b->key.a5, b->key.a6};
  for (int i = 0; i < 7; i++) {
    if (wa[i] != wb[i]) return wa[i] < wb[i] ? -1 : 1;
  }
  return 0;
}

static void dropLine(FILE *fp, const GfxAlwaysOnSummary *sum, const char *name, uint64_t v) {
  if (sum->drops_measured || v) fprintf(fp, "    \"%s\": %llu,\n", name, (unsigned long long)v);
  else fprintf(fp, "    \"%s\": \"not measured\",\n", name);
}

int gfxFrontWriteCountersJson(FILE *fp,
                              const GfxPacingTable *pacing,
                              const GfxConsoleStateCounters *cs,
                              const GfxPageMapCounters *pm,
                              const GfxPixCounters *pix,
                              const GfxAlwaysOnSummary *sum) {
  if (!fp) return -1;
  GfxAlwaysOnSummary zsum = {0};
  const int no_sum = !sum;
  if (!sum) sum = &zsum;

  fprintf(fp, "{\n");
  fprintf(fp, "  \"schema\": \"xnative.t2_counters/1\",\n");
  if (no_sum) fprintf(fp, "  \"always_on_measured\": false,\n");   // the zeros below come from nowhere
  fprintf(fp, "  \"alarms\": ");
  xnAlarmsWriteJson(fp, "  ");
  fprintf(fp, ",\n");
  fprintf(fp, "  \"always_on\": {\n");
  fprintf(fp, "    \"frames_submitted\": %llu,\n", (unsigned long long)sum->frames_submitted);
  fprintf(fp, "    \"frames_displayed\": %llu,\n", (unsigned long long)sum->frames_displayed);
  fprintf(fp, "    \"frames_replaced\": %llu,\n", (unsigned long long)sum->frames_replaced);
  fprintf(fp, "    \"exec_faults\": %llu,\n", (unsigned long long)sum->exec_faults);
  fprintf(fp, "    \"exec_failed_tickets\": %llu,\n", (unsigned long long)sum->exec_failed_tickets);
  if (sum->fault_trap_stages || sum->exec_descriptor_faults)
    fprintf(fp, "    \"exec_descriptor_faults\": %llu,\n", (unsigned long long)sum->exec_descriptor_faults);
  else fprintf(fp, "    \"exec_descriptor_faults\": \"not measured\",\n");
  fprintf(fp, "    \"exec_descriptor_faults_stages\": %llu,\n", (unsigned long long)sum->fault_trap_stages);
  dropLine(fp, sum, "draws_not_drawn", sum->draws_not_drawn);
  dropLine(fp, sum, "draws_dropped", sum->draws_dropped);
  dropLine(fp, sum, "live_budget_skipped", sum->live_budget_skipped);
  dropLine(fp, sum, "live_budget_stipple_skipped", sum->live_budget_stipple_skipped);
  dropLine(fp, sum, "live_budget_fallback_skipped", sum->live_budget_fallback_skipped);
  dropLine(fp, sum, "async_pso_skipped", sum->async_pso_skipped);
  fprintf(fp, "    \"live_budget_wait_ns\": %llu,\n", (unsigned long long)sum->live_budget_wait_ns);
  dropLine(fp, sum, "dispatches_dropped", sum->dispatches_dropped);
  fprintf(fp, "    \"host_only_commits\": %llu,\n", (unsigned long long)sum->host_only_commits);
  fprintf(fp, "    \"copy_desc_oversize\": %llu,\n", (unsigned long long)sum->copy_desc_oversize);
  fprintf(fp, "    \"metal_peak_bytes\": %llu,\n", (unsigned long long)sum->metal_peak_bytes);
  fprintf(fp, "    \"host_rss_peak_bytes\": %llu,\n", (unsigned long long)sum->host_rss_peak_bytes);
  fprintf(fp, "    \"cold_pso_compiles\": %llu,\n", (unsigned long long)sum->cold_pso_compiles);
  fprintf(fp, "    \"stage_cache_misses\": %llu,\n", (unsigned long long)sum->stage_cache_misses);
  fprintf(fp, "    \"idle_prewarm_compiles\": %llu,\n", (unsigned long long)sum->idle_prewarm_compiles);
  fprintf(fp, "    \"idle_prewarm_stage_misses\": %llu,\n", (unsigned long long)sum->idle_prewarm_stage_misses);
  fprintf(fp, "    \"exec_exit_skipped_tickets\": %llu,\n", (unsigned long long)sum->exec_exit_skipped_tickets);
  fprintf(fp, "    \"metallib_compiles\": %llu,\n", (unsigned long long)sum->metallib_compiles);
  fprintf(fp, "    \"guest_page_faults\": %llu,\n", (unsigned long long)sum->guest_page_faults);
  fprintf(fp, "    \"max_exec_lag\": %llu,\n", (unsigned long long)sum->max_exec_lag);
  fprintf(fp, "    \"longest_commit_gap_ms\": %llu,\n", (unsigned long long)sum->longest_commit_gap_ms);
  fprintf(fp, "    \"present_dropped\": %llu,\n", (unsigned long long)sum->present_dropped);
  fprintf(fp, "    \"pacer\": {\"max_in_flight_limit\": %u, \"max_in_flight_observed\": %u, \"tokens_minted\": %llu, \"do_not_wait_drops\": %llu, \"handoff_wedge_recoveries\": %llu, \"present_wedge_recoveries\": %llu, \"ring_evictions\": %llu, \"flip_null_token_calls\": %llu, \"unimpl_total\": %llu, \"unimpl_mask\": %u},\n",
          GFX_PACER_MAX_IN_FLIGHT, sum->pacer_max_in_flight,
          (unsigned long long)sum->pacer_tokens_minted,
          (unsigned long long)sum->pacer_do_not_wait_drops,
          (unsigned long long)sum->pacer_handoff_wedge_recoveries,
          (unsigned long long)sum->pacer_present_wedge_recoveries,
          (unsigned long long)sum->pacer_ring_evictions,
          (unsigned long long)sum->pacer_flip_null_token_calls,
          (unsigned long long)sum->pacer_unimpl_total,
          sum->pacer_unimpl_mask);
  // Counted by the shaders themselves, and only by those compiled with the check.
  const uint32_t tw[4] = {sum->tripwire_gen_mis, sum->tripwire_dummy, sum->tripwire_foreign, sum->tripwire_uav_drop};
  static const char *const twn[4] = {"gen_mis", "dummy", "foreign", "uav_drop"};
  fprintf(fp, "    \"tripwires\": {");
  for (int i = 0; i < 4; i++) {
    if (sum->tripwire_stages || tw[i]) fprintf(fp, "\"%s\": %u, ", twn[i], tw[i]);
    else fprintf(fp, "\"%s\": \"not measured\", ", twn[i]);
  }
  fprintf(fp, "\"stages\": %llu}\n", (unsigned long long)sum->tripwire_stages);
  fprintf(fp, "  },\n");

  // F12a pacing tuples
  fprintf(fp, "  \"f12a_pacing\": {\n");
  if (pacing) {
    PacingRowSnap rows[GFX_PACING_MAX_TUPLES];
    uint32_t nrows = 0;
    for (uint32_t i = 0; i < GFX_PACING_MAX_TUPLES; i++) {
      if (atomic_load_explicit(&pacing->slots[i].state, memory_order_acquire) == 2u) {
        rows[nrows].key = pacing->slots[i].key;
        rows[nrows].count = atomic_load_explicit(&pacing->slots[i].count, memory_order_relaxed);
        nrows++;
      }
    }
    if (nrows > 1u) qsort(rows, nrows, sizeof rows[0], pacingRowCmp);
    fprintf(fp, "    \"total_calls\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->total_calls, memory_order_relaxed));
    fprintf(fp, "    \"unknown_flags\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->unknown_flags, memory_order_relaxed));
    fprintf(fp, "    \"unknown_event_types\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->unknown_event_types, memory_order_relaxed));
    fprintf(fp, "    \"overflow_calls\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->overflow_calls, memory_order_relaxed));
    fprintf(fp, "    \"present_immediate\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->present_immediate, memory_order_relaxed));
    fprintf(fp, "    \"present_do_not_wait\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->present_do_not_wait, memory_order_relaxed));
    fprintf(fp, "    \"present_src_rect_calls\": %llu,\n", (unsigned long long)atomic_load_explicit(&pacing->present_src_rect_calls, memory_order_relaxed));
    if (atomic_load_explicit(&pacing->sample_src_rect_seen, memory_order_acquire) == 2u) {
      fprintf(fp, "    \"sample_src_rect\": [%d, %d, %d, %d],\n",
              pacing->sample_src_rect[0], pacing->sample_src_rect[1],
              pacing->sample_src_rect[2], pacing->sample_src_rect[3]);
    } else {
      fprintf(fp, "    \"sample_src_rect\": null,\n");
    }
    fprintf(fp, "    \"tuples\": [\n");
    for (uint32_t i = 0; i < nrows; i++) {
      const GfxPacingKey *k = &rows[i].key;
      fprintf(fp, "      {\"call\": \"%s\", ", pacingCallName(k->call_kind));
      if (k->call_kind == GFX_PACING_CALL_SET_FRAME_INTERVAL) {
        fprintf(fp, "\"interval_us\": %u, \"period\": %u, \"flags\": %u, \"has_output\": %u, ",
                k->a0, k->a1, k->a2, k->a3);
      } else if (k->call_kind == GFX_PACING_CALL_SCHEDULE_FRAME_EVENT) {
        fprintf(fp, "\"event_type\": %u, \"offset_us\": %u, \"flags\": %u, \"has_ancillary\": %u, \"ancil_count\": %u, ",
                k->a0, k->a1, k->a2, k->a3, k->a4);
      } else if (k->call_kind == GFX_PACING_CALL_WAIT_FRAME_EVENT) {
        fprintf(fp, "\"event_type\": %u, \"timeout_ms\": %u, \"flags\": %u, \"has_ancillary\": %u, \"has_token_ptr\": %u, \"ancil_count\": %u, ",
                k->a0, k->a1, k->a2, k->a3, k->a4, k->a5);
      } else if (k->call_kind == GFX_PACING_CALL_PRESENT_X) {
        fprintf(fp, "\"flags\": %u, \"plane_count\": %u, \"src_rect_mask\": %u, \"plane_flags_or\": %u, \"color_space_p0\": %u, \"scale_filter_p0\": %u, \"has_params\": %u, ",
                k->a0, k->a1, k->a2, k->a3, k->a4, k->a5, k->a6);
      }
      fprintf(fp, "\"count\": %llu}%s\n", (unsigned long long)rows[i].count, (i + 1u < nrows) ? "," : "");
    }
    fprintf(fp, "    ]\n");
  } else {
    fprintf(fp, "    \"total_calls\": 0, \"unknown_flags\": 0, \"tuples\": []\n");
  }
  fprintf(fp, "  },\n");

  // F13 page mapping flags + SKIP ranges
  fprintf(fp, "  \"f13_page_mapping\": {\n");
  if (pm) {
    fprintf(fp, "    \"calls\": %llu,\n", (unsigned long long)atomic_load_explicit(&pm->calls, memory_order_relaxed));
    fprintf(fp, "    \"flag_none\": %llu,\n", (unsigned long long)atomic_load_explicit(&pm->flag_none, memory_order_relaxed));
    fprintf(fp, "    \"no_hazard\": %llu,\n", (unsigned long long)atomic_load_explicit(&pm->no_hazard, memory_order_relaxed));
    fprintf(fp, "    \"refused_2mb\": %llu,\n", (unsigned long long)atomic_load_explicit(&pm->refused_2mb, memory_order_relaxed));
    fprintf(fp, "    \"unknown_flags\": %llu,\n", (unsigned long long)atomic_load_explicit(&pm->unknown_flags, memory_order_relaxed));
    fprintf(fp, "    \"skip_ranges\": %llu\n", (unsigned long long)atomic_load_explicit(&pm->skip_ranges, memory_order_relaxed));
  } else {
    fprintf(fp, "    \"calls\": 0, \"flag_none\": 0, \"no_hazard\": 0, \"refused_2mb\": 0, \"unknown_flags\": 0, \"skip_ranges\": 0\n");
  }
  fprintf(fp, "  },\n");

  // T2 ignored console state counters
  fprintf(fp, "  \"t2_console_state\": {\n");
  if (cs) {
    fprintf(fp, "    \"resetx\": {\"calls\": %llu, \"nonzero_flags\": %llu, \"flags_or\": %u, \"minimal\": %llu, \"dont_sync_clear\": %llu, \"dont_sync_copy\": %llu, \"guardband\": %llu, \"unknown_flags\": %llu},\n",
            (unsigned long long)atomic_load_explicit(&cs->resetx_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_nonzero_flags, memory_order_relaxed),
            atomic_load_explicit(&cs->resetx_flags_or, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_flag_minimal, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_flag_dont_sync_clear, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_flag_dont_sync_copy, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_flag_guardband, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->resetx_unknown_flags, memory_order_relaxed));
    fprintf(fp, "    \"driver_hint\": {\"list_calls\": %llu, \"dev_calls\": %llu, \"last_feature\": %llu, \"last_value\": %llu},\n",
            (unsigned long long)atomic_load_explicit(&cs->driver_hint_list_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->driver_hint_dev_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->driver_hint_last_feature, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->driver_hint_last_value, memory_order_relaxed));
    for (unsigned slot = 0; slot < 3; slot++) {
      fprintf(fp, "    \"query_types_%u\": {", slot + 28);
      const char *sep = "";
      for (unsigned type = 0; type < 16; type++) {
        uint64_t n = atomic_load_explicit(&cs->query_types[slot][type], memory_order_relaxed);
        if (!n) continue;
        fprintf(fp, "%s\"%u\": %llu", sep, type, (unsigned long long)n);
        sep = ", ";
      }
      fprintf(fp, "},\n");
    }
    fprintf(fp, "    \"query_slots\": {\"begin\": %llu, \"end\": %llu, \"resolve\": %llu, \"predication\": %llu, \"force_z_order\": %llu},\n",
            (unsigned long long)atomic_load_explicit(&cs->query_calls[0], memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->query_calls[1], memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->query_calls[2], memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->query_calls[3], memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->query_calls[4], memory_order_relaxed));
    fprintf(fp, "    \"sample_mask_histogram\": {\"overflow\": %llu, \"ffffffffffffffff\": %llu",
            (unsigned long long)atomic_load_explicit(&cs->mask_overflow, memory_order_relaxed),
            (unsigned long long)(atomic_load(&cs->om_sample_mask_calls) - atomic_load(&cs->om_sample_mask_non_all_ones)));
    for (unsigned i = 0; i < 64; i++) {
      uint64_t key = atomic_load(&cs->mask_key[i]);
      if (key) fprintf(fp, ", \"%016llx\": %llu", (unsigned long long)~key, (unsigned long long)atomic_load(&cs->mask_calls[i]));
    }
    fprintf(fp, "},\n");
    fprintf(fp, "    \"om_sample_mask_x\": {\"calls\": %llu, \"non_all_ones\": %llu, \"low32_all_ones\": %llu, \"last_non_all\": %llu},\n",
            (unsigned long long)atomic_load_explicit(&cs->om_sample_mask_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->om_sample_mask_non_all_ones, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->om_sample_mask_low32_all_ones, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->om_sample_mask_last_non_all, memory_order_relaxed));
    fprintf(fp, "    \"rs_shading_rate\": {\"calls\": %llu, \"non_1x1\": %llu, \"rate_or\": %u, \"image_calls\": %llu, \"image_non_null\": %llu, \"rate_x_calls\": %llu},\n",
            (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_non_1x1, memory_order_relaxed),
            atomic_load_explicit(&cs->rs_shading_rate_or, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_image_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_image_non_null, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->rs_shading_rate_x_calls, memory_order_relaxed));
    fprintf(fp, "    \"clear_rtv_numrects_all_ones\": %llu,\n",
            (unsigned long long)atomic_load_explicit(&cs->clear_rtv_numrects_all_ones, memory_order_relaxed));
    fprintf(fp, "    \"copy_flags\": {\"copy_queue_creates\": %llu, \"copy_queue_nonzero_flags\": %llu, \"copy_queue_flags_or\": %u, \"any_queue_nonzero_flags\": %llu, \"any_queue_flags_or\": %u, \"copy_cmd_nonzero_flags\": %llu, \"copy_cmd_flags_or\": %u},\n",
            (unsigned long long)atomic_load_explicit(&cs->copy_queue_creates, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->copy_queue_nonzero_flags, memory_order_relaxed),
            atomic_load_explicit(&cs->copy_queue_flags_or, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->any_queue_nonzero_flags, memory_order_relaxed),
            atomic_load_explicit(&cs->any_queue_flags_or, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->copy_cmd_nonzero_flags, memory_order_relaxed),
            atomic_load_explicit(&cs->copy_cmd_flags_or, memory_order_relaxed));
    fprintf(fp, "    \"split_barriers\": {\"legacy_begin\": %llu, \"legacy_end\": %llu, \"legacy_same_list_pairs\": %llu, \"legacy_cross_list_begins\": %llu, \"legacy_cross_list_ends\": %llu, \"enhanced_begin\": %llu, \"enhanced_end\": %llu, \"enhanced_same_list_pairs\": %llu, \"enhanced_cross_list_begins\": %llu, \"enhanced_cross_list_ends\": %llu, \"active_entries\": %u, \"overflow_events\": %llu}\n",
            (unsigned long long)atomic_load_explicit(&cs->split_legacy_begin, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_legacy_end, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_legacy_same_list_pairs, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_legacy_cross_list_begins, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_legacy_cross_list_ends, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_enhanced_begin, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_enhanced_end, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_enhanced_same_list_pairs, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_enhanced_cross_list_begins, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_enhanced_cross_list_ends, memory_order_relaxed),
            atomic_load_explicit(&cs->split_tracker_active, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&cs->split_tracker_overflow, memory_order_relaxed));
  } else {
    fprintf(fp, "    \"clear_rtv_numrects_all_ones\": 0\n");
  }
  fprintf(fp, "  },\n");

  // T5 PIX markers
  fprintf(fp, "  \"t5_pix_markers\": {\n");
  if (pix) {
    uint64_t q[5], l[5], m[4];
    for (int i = 0; i < 5; i++) {
      q[i] = atomic_load_explicit(&pix->queue_slots[i], memory_order_relaxed);
      l[i] = atomic_load_explicit(&pix->list_slots[i], memory_order_relaxed);
    }
    for (int i = 0; i < 4; i++) {
      m[i] = atomic_load_explicit(&pix->meta_counts[i], memory_order_relaxed);
    }
    fprintf(fp, "    \"queue_slots_11_15\": [%llu, %llu, %llu, %llu, %llu],\n",
            (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
            (unsigned long long)q[3], (unsigned long long)q[4]);
    fprintf(fp, "    \"list_slots_56_60\": [%llu, %llu, %llu, %llu, %llu],\n",
            (unsigned long long)l[0], (unsigned long long)l[1], (unsigned long long)l[2],
            (unsigned long long)l[3], (unsigned long long)l[4]);
    fprintf(fp, "    \"meta_unicode\": %llu, \"meta_ansi\": %llu, \"meta_pix3blob\": %llu, \"meta_other\": %llu,\n",
            (unsigned long long)m[0], (unsigned long long)m[1], (unsigned long long)m[2], (unsigned long long)m[3]);
    fprintf(fp, "    \"decoded_labels\": %llu,\n",
            (unsigned long long)atomic_load_explicit(&pix->decoded_labels, memory_order_relaxed));
    fprintf(fp, "    \"v2_decoder_needed\": %s,\n", (l[3] + l[4] > 0u) ? "true" : "false");
    fprintf(fp, "    \"sample_labels\": [");
    uint32_t sc = atomic_load_explicit(&pix->sample_count, memory_order_acquire);
    if (sc > GFX_PIX_SAMPLE_LABELS) sc = GFX_PIX_SAMPLE_LABELS;
    for (uint32_t i = 0; i < sc; i++) {
      if (i > 0u) fputs(", ", fp);
      jsonWriteEscaped(fp, pix->sample_labels[i]);
    }
    fprintf(fp, "]\n");
  } else {
    fprintf(fp, "    \"queue_slots_11_15\": [0, 0, 0, 0, 0], \"list_slots_56_60\": [0, 0, 0, 0, 0], \"v2_decoder_needed\": false, \"sample_labels\": []\n");
  }
  fprintf(fp, "  }\n");
  fprintf(fp, "}\n");
  return ferror(fp) ? -1 : 0;
}

int gfxFrontWriteCountersFile(const char *path,
                              const GfxPacingTable *pacing,
                              const GfxConsoleStateCounters *cs,
                              const GfxPageMapCounters *pm,
                              const GfxPixCounters *pix,
                              const GfxAlwaysOnSummary *sum) {
  if (!path || !*path) return -1;
  static _Atomic uint64_t s_nonce = 0;
  uint64_t nonce = atomic_fetch_add_explicit(&s_nonce, 1u, memory_order_relaxed) + 1u;
  size_t plen = strlen(path);
  char *tmp = malloc(plen + 64u);
  if (!tmp) return -1;
  snprintf(tmp, plen + 64u, "%s.tmp.%d.%llu", path, (int)getpid(), (unsigned long long)nonce);
  FILE *fp = fopen(tmp, "wb");
  if (!fp) { free(tmp); return -1; }
  int rc = gfxFrontWriteCountersJson(fp, pacing, cs, pm, pix, sum);
  if (fflush(fp) != 0) rc = -1;
  if (rc == 0 && fsync(fileno(fp)) != 0) rc = -1;
  if (fclose(fp) != 0) rc = -1;
  if (rc != 0 || rename(tmp, path) != 0) {
    unlink(tmp);
    free(tmp);
    return -1;
  }
  free(tmp);
  return 0;
}

static uint64_t skipsGrown(uint64_t *seen, uint64_t total) {
  const uint64_t n = total > *seen ? total - *seen : 0;
  *seen += n;
  return n;
}
void gfxFrontFrameSkips(GfxSkipsSeen *seen, const GfxDropCounts *total, GfxFrameTsvRow *row) {
  row->skip_draws = skipsGrown(&seen->draws, total->live_budget_skipped);
  row->skip_stipple = skipsGrown(&seen->stipple, total->live_budget_stipple_skipped);
  row->skip_legacy = skipsGrown(&seen->legacy, total->live_budget_fallback_skipped);
}

int gfxFrontWriteFramesTsvHeader(FILE *fp) {
  if (!fp) return -1;
  fprintf(fp,
          "f\td\twall_ms\tugpu_ms\tspan_ms\tgpu_sum_ms\tgpu_cnt\t"
          "gpu_wait_ms\tgpu_wait_cnt\treadback_ms\treadback_cnt\t"
          "mapsync_ms\tmapsync_cnt\tpso_ms\tpso_cnt\ttex_conv_ms\ttex_conv_cnt\ttex_conv_jobs\t"
          "present_ms\trender_cpu_ms\tguest_cpu_ms\tsettle_ms\tsettle_cnt\tblk_ms\tblk_cnt\t"
          "drain_cnt\tdrain_edits\tenc\tbar\tdisp\tflt\tmtl_gb\trss_gb\tring_pool_mb\tring_flt_mb\t"
          "displayed\tcadence_ms\tdrops\ttw_gen\ttw_dummy\ttw_foreign\ttw_uav\texec_fault\t"
          "pso_exec_ms\tpso_gate_ms\tnb_sync_n\t"
          "conv_submit_jobs\tconv_submit_mib\tconv_early_jobs\tconv_early_mib\tconv_revive_jobs\tconv_revive_mib\t"
          "conv_map_jobs\tconv_map_mib\tconv_gpu_jobs\tconv_gpu_mib\tconv_other_jobs\tconv_other_mib\t"
          "skip_draws\tskip_stipple\tskip_legacy\n");
  return ferror(fp) ? -1 : 0;
}

int gfxFrontWriteFramesTsvRow(FILE *fp, const GfxFrameTsvRow *r) {
  if (!fp || !r) return -1;
  fprintf(fp,
          "%llu\t%llu\t%.3f\t%.3f\t%.3f\t%.3f\t%llu\t"
          "%.3f\t%llu\t%.3f\t%llu\t"
          "%.3f\t%llu\t%.3f\t%llu\t%.3f\t%llu\t%llu\t"
          "%.3f\t%.3f\t%.3f\t%.3f\t%llu\t%.3f\t%llu\t"
          "%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%.4f\t%.4f\t%.2f\t%.2f\t",
          (unsigned long long)r->f, (unsigned long long)r->d,
          r->wall_ms, r->ugpu_ms, r->span_ms, r->gpu_sum_ms, (unsigned long long)r->gpu_cnt,
          r->gpu_wait_ms, (unsigned long long)r->gpu_wait_cnt,
          r->readback_ms, (unsigned long long)r->readback_cnt,
          r->mapsync_ms, (unsigned long long)r->mapsync_cnt,
          r->pso_ms, (unsigned long long)r->pso_cnt,
          r->tex_conv_ms, (unsigned long long)r->tex_conv_cnt, (unsigned long long)r->tex_conv_jobs,
          r->present_ms, r->render_cpu_ms, r->guest_cpu_ms,
          r->settle_ms, (unsigned long long)r->settle_cnt,
          r->blk_ms, (unsigned long long)r->blk_cnt,
          (unsigned long long)r->drain_cnt, (unsigned long long)r->drain_edits,
          (unsigned long long)r->enc, (unsigned long long)r->bar,
          (unsigned long long)r->disp, (unsigned long long)r->flt,
          r->mtl_gb, r->rss_gb, r->ring_pool_mb, r->ring_flt_mb);
  if (r->has_displayed) {
    fprintf(fp, "%llu\t%.3f\t", (unsigned long long)r->displayed, r->cadence_ms);
  } else {
    fprintf(fp, "\t\t");
  }
  fprintf(fp, "%llu\t%u\t%u\t%u\t%u\t%llu\t%.3f\t%.3f\t%llu",
          (unsigned long long)r->drops,
          r->tw_gen, r->tw_dummy, r->tw_foreign, r->tw_uav,
          (unsigned long long)r->exec_fault,
          r->pso_exec_ms, r->pso_gate_ms, (unsigned long long)r->nb_sync_n);
  for (int i = 0; i < 6; i++) fprintf(fp, "\t%llu\t%.3f", (unsigned long long)r->conv_jobs[i], (double)r->conv_bytes[i] / 1048576.0);
  fprintf(fp, "\t%llu\t%llu\t%llu\n", (unsigned long long)r->skip_draws, (unsigned long long)r->skip_stipple, (unsigned long long)r->skip_legacy);
  return ferror(fp) ? -1 : 0;
}
