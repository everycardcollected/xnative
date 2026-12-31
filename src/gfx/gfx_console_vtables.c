// Console d3d12_xs.dll COM proxy vtables, inline fast-path kill switches, and deterministic traps for unimplemented slots.
#include "gfx_d3d12_xs.h"
#include "gfx_front.h"
#include "xn_alarm.h"
#include "xn_alloc_info.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Helper: proxy validation & unwrapping

static int xs_is(const void *p, GfxXsKind kind) {
  const GfxXsBase *b = (const GfxXsBase *)p;
  return b != NULL && b->magic == GFX_XS_MAGIC && b->kind == (uint32_t)kind;
}

void *gfxXsUnwrap(const void *proxy, GfxXsKind kind) {
  return xs_is(proxy, kind) ? ((const GfxXsBase *)proxy)->inner : NULL;
}

static void *unwrap_or_pass(const void *p, GfxXsKind kind) {
  if (!p) return NULL;
  const GfxXsBase *b = (const GfxXsBase *)p;
  if (b->magic == GFX_XS_MAGIC && b->kind == (uint32_t)kind) return b->inner;
  return (void *)(uintptr_t)p;
}

static void *unwrap_any(const void *p) {
  if (!p) return NULL;
  const GfxXsBase *b = (const GfxXsBase *)p;
  if (b->magic == GFX_XS_MAGIC) return b->inner;
  return (void *)(uintptr_t)p;
}

static GfxXsDevice *owner_dev(void *This) {
  if (!This) return NULL;
  const GfxXsBase *b = (const GfxXsBase *)This;
  if (b->magic != GFX_XS_MAGIC) return NULL;
  switch (b->kind) {
    case GFX_XS_KIND_DEVICE:   return (GfxXsDevice *)This;
    case GFX_XS_KIND_QUEUE:    return ((GfxXsQueue *)This)->dev;
    case GFX_XS_KIND_ALLOC:    return ((GfxXsAllocator *)This)->dev;
    case GFX_XS_KIND_LIST:     return ((GfxXsCommandList *)This)->dev;
    case GFX_XS_KIND_FENCE:    return ((GfxXsFence *)This)->dev;
    case GFX_XS_KIND_RESOURCE: return ((GfxXsResource *)This)->dev;
    case GFX_XS_KIND_DHEAP:    return ((GfxXsDescHeap *)This)->dev;
    default:                   return NULL;
  }
}

// Deterministic unimplemented-slot trap dispatcher

HRESULT gfxXsTrap(void *This, const char *iface, uint32_t slot, uint32_t byte_offset) {
  GfxXsTrapInfo info;
  info.iface       = iface ? iface : "unknown";
  info.slot        = slot;
  info.byte_offset = byte_offset;
  info.triggered   = 1;

  GfxXsDevice *dev = owner_dev(This);
  if (dev) {
    dev->last_trap = info;
    dev->trap_count++;
    if (dev->trap_fn) {
      dev->trap_fn(dev->trap_ctx, &info);
      return E_NOTIMPL;
    }
  }
  fprintf(stderr, "gfx_xs TRAP: unimplemented console vtable slot %s slot %u (+0x%03x)\n",
          info.iface, info.slot, info.byte_offset);
  return E_NOTIMPL;
}

void gfxXsSetTrapHandler(GfxXsDevice *dev, GfxXsTrapFn fn, void *ctx) {
  if (!dev || dev->magic != GFX_XS_MAGIC || dev->kind != GFX_XS_KIND_DEVICE) return;
  dev->trap_fn  = fn;
  dev->trap_ctx = ctx;
}

// Generated per-slot trap functions: no slot is NULL.

#define DEF_TRAP(prefix, iface_str, slot) \
  static HRESULT prefix##_trap_##slot(void *This) { \
    return gfxXsTrap(This, iface_str, (slot), (uint32_t)((slot) * 8u)); \
  }

// ID3D12DeviceX reserved slots
DEF_TRAP(dev, "ID3D12DeviceX", 44)  DEF_TRAP(dev, "ID3D12DeviceX", 45)
DEF_TRAP(dev, "ID3D12DeviceX", 46)  DEF_TRAP(dev, "ID3D12DeviceX", 47)
DEF_TRAP(dev, "ID3D12DeviceX", 49)  DEF_TRAP(dev, "ID3D12DeviceX", 50)
DEF_TRAP(dev, "ID3D12DeviceX", 51)  DEF_TRAP(dev, "ID3D12DeviceX", 52)
DEF_TRAP(dev, "ID3D12DeviceX", 53)  DEF_TRAP(dev, "ID3D12DeviceX", 54)
DEF_TRAP(dev, "ID3D12DeviceX", 56)
DEF_TRAP(dev, "ID3D12DeviceX", 58)  DEF_TRAP(dev, "ID3D12DeviceX", 59)
DEF_TRAP(dev, "ID3D12DeviceX", 60)  DEF_TRAP(dev, "ID3D12DeviceX", 61)
DEF_TRAP(dev, "ID3D12DeviceX", 63)  DEF_TRAP(dev, "ID3D12DeviceX", 64)
DEF_TRAP(dev, "ID3D12DeviceX", 65)  DEF_TRAP(dev, "ID3D12DeviceX", 66)
DEF_TRAP(dev, "ID3D12DeviceX", 68)  DEF_TRAP(dev, "ID3D12DeviceX", 69)
DEF_TRAP(dev, "ID3D12DeviceX", 70)  DEF_TRAP(dev, "ID3D12DeviceX", 71)
DEF_TRAP(dev, "ID3D12DeviceX", 72)
DEF_TRAP(dev, "ID3D12DeviceX", 74)  DEF_TRAP(dev, "ID3D12DeviceX", 75)
DEF_TRAP(dev, "ID3D12DeviceX", 76)  DEF_TRAP(dev, "ID3D12DeviceX", 77)
DEF_TRAP(dev, "ID3D12DeviceX", 78)  DEF_TRAP(dev, "ID3D12DeviceX", 79)
DEF_TRAP(dev, "ID3D12DeviceX", 80)  DEF_TRAP(dev, "ID3D12DeviceX", 81)
DEF_TRAP(dev, "ID3D12DeviceX", 82)  DEF_TRAP(dev, "ID3D12DeviceX", 83)
DEF_TRAP(dev, "ID3D12DeviceX", 84)  DEF_TRAP(dev, "ID3D12DeviceX", 85)
DEF_TRAP(dev, "ID3D12DeviceX", 87)  DEF_TRAP(dev, "ID3D12DeviceX", 88)
DEF_TRAP(dev, "ID3D12DeviceX", 89)  DEF_TRAP(dev, "ID3D12DeviceX", 90)
DEF_TRAP(dev, "ID3D12DeviceX", 91)  DEF_TRAP(dev, "ID3D12DeviceX", 92)
DEF_TRAP(dev, "ID3D12DeviceX", 93)  DEF_TRAP(dev, "ID3D12DeviceX", 94)
DEF_TRAP(dev, "ID3D12DeviceX", 95)  DEF_TRAP(dev, "ID3D12DeviceX", 96)
DEF_TRAP(dev, "ID3D12DeviceX", 97)  DEF_TRAP(dev, "ID3D12DeviceX", 98)
DEF_TRAP(dev, "ID3D12DeviceX", 99)  DEF_TRAP(dev, "ID3D12DeviceX", 100)
DEF_TRAP(dev, "ID3D12DeviceX", 102) DEF_TRAP(dev, "ID3D12DeviceX", 103)
DEF_TRAP(dev, "ID3D12DeviceX", 104) DEF_TRAP(dev, "ID3D12DeviceX", 105)
DEF_TRAP(dev, "ID3D12DeviceX", 106) DEF_TRAP(dev, "ID3D12DeviceX", 107)
DEF_TRAP(dev, "ID3D12DeviceX", 108) DEF_TRAP(dev, "ID3D12DeviceX", 109)
DEF_TRAP(dev, "ID3D12DeviceX", 110) DEF_TRAP(dev, "ID3D12DeviceX", 111)
DEF_TRAP(dev, "ID3D12DeviceX", 112) DEF_TRAP(dev, "ID3D12DeviceX", 113)
DEF_TRAP(dev, "ID3D12DeviceX", 114) DEF_TRAP(dev, "ID3D12DeviceX", 115)
DEF_TRAP(dev, "ID3D12DeviceX", 116) DEF_TRAP(dev, "ID3D12DeviceX", 117)
DEF_TRAP(dev, "ID3D12DeviceX", 118) DEF_TRAP(dev, "ID3D12DeviceX", 119)
DEF_TRAP(dev, "ID3D12DeviceX", 120) DEF_TRAP(dev, "ID3D12DeviceX", 121)
DEF_TRAP(dev, "ID3D12DeviceX", 122) DEF_TRAP(dev, "ID3D12DeviceX", 123)
DEF_TRAP(dev, "ID3D12DeviceX", 124) DEF_TRAP(dev, "ID3D12DeviceX", 125)
DEF_TRAP(dev, "ID3D12DeviceX", 126) DEF_TRAP(dev, "ID3D12DeviceX", 127)
DEF_TRAP(dev, "ID3D12DeviceX", 128) DEF_TRAP(dev, "ID3D12DeviceX", 129)
DEF_TRAP(dev, "ID3D12DeviceX", 130) DEF_TRAP(dev, "ID3D12DeviceX", 131)
DEF_TRAP(dev, "ID3D12DeviceX", 132)

// ID3D12CommandQueueX reserved slots
DEF_TRAP(q, "ID3D12CommandQueueX", 14) DEF_TRAP(q, "ID3D12CommandQueueX", 15)
DEF_TRAP(q, "ID3D12CommandQueueX", 21) DEF_TRAP(q, "ID3D12CommandQueueX", 22)
DEF_TRAP(q, "ID3D12CommandQueueX", 25) DEF_TRAP(q, "ID3D12CommandQueueX", 26)
DEF_TRAP(q, "ID3D12CommandQueueX", 27) DEF_TRAP(q, "ID3D12CommandQueueX", 28)
DEF_TRAP(q, "ID3D12CommandQueueX", 29) DEF_TRAP(q, "ID3D12CommandQueueX", 30)
DEF_TRAP(q, "ID3D12CommandQueueX", 31)
DEF_TRAP(q, "ID3D12CommandQueueX", 33) DEF_TRAP(q, "ID3D12CommandQueueX", 34)

// ID3D12GraphicsCommandListX reserved slots
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 59)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 60)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 62)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 63)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 64)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 65)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 66)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 67)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 68)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 69)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 74)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 75)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 76)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 77)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 78)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 79)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 81)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 82)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 83)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 84)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 85)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 86)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 87)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 88)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 89)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 91)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 92)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 93)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 94)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 95)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 96)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 97)  DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 98)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 99)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 101) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 102)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 103) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 104)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 105) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 106)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 107) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 108)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 109) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 110)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 111) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 112)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 113) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 114)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 115) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 116)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 117) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 118)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 119) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 120)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 121) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 122)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 123) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 124)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 125) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 126)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 127) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 128)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 130) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 131)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 132) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 133)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 134) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 135)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 136) DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 137)
DEF_TRAP(cl, "ID3D12GraphicsCommandListX", 138)

// ID3D12FenceX reserved slot
DEF_TRAP(fn, "ID3D12FenceX", 11)

#undef DEF_TRAP

// Forward declarations of static vtables
static const ID3D12DeviceXsVtbl              g_device_vtbl;
static const ID3D12CommandQueueXsVtbl        g_queue_vtbl;
static const ID3D12GraphicsCommandListXsVtbl g_cmdlist_vtbl;
static const ID3D12CommandAllocatorXsVtbl    g_alloc_vtbl;
static const ID3D12FenceXsVtbl               g_fence_vtbl;
static const ID3D12ResourceXsVtbl            g_res_vtbl;
static const ID3D12DescriptorHeapXsVtbl      g_dheap_vtbl;

// Shared IUnknown / ID3D12Object / ID3D12DeviceChild proxy helpers

static _Atomic uint32_t *refs_of(void *This) {
  const GfxXsBase *b = (const GfxXsBase *)This;
  switch (b->kind) {
    case GFX_XS_KIND_DEVICE:   return &((GfxXsDevice *)This)->refs;
    case GFX_XS_KIND_QUEUE:    return &((GfxXsQueue *)This)->refs;
    case GFX_XS_KIND_ALLOC:    return &((GfxXsAllocator *)This)->refs;
    case GFX_XS_KIND_LIST:     return &((GfxXsCommandList *)This)->refs;
    case GFX_XS_KIND_FENCE:    return &((GfxXsFence *)This)->refs;
    case GFX_XS_KIND_RESOURCE: return &((GfxXsResource *)This)->refs;
    case GFX_XS_KIND_DHEAP:    return &((GfxXsDescHeap *)This)->refs;
    default:                   return NULL;
  }
}

static ULONG xs_AddRef(void *This) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return 0;
  _Atomic uint32_t *r = refs_of(This);
  return r ? atomic_fetch_add(r, 1u) + 1u : 0u;
}

static ULONG xs_Release(void *This) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return 0;
  GfxXsBase *b = (GfxXsBase *)This;
  _Atomic uint32_t *r = refs_of(This);
  if (!r) return 0;
  ULONG left = atomic_fetch_sub(r, 1u) - 1u;
  if (left > 0) return left;

  GfxXsDevice *parent = (b->kind == GFX_XS_KIND_DEVICE) ? NULL : owner_dev(This);
  IUnknown *inner = (IUnknown *)b->inner;
  b->magic = 0;
  if (inner) inner->v->Release(inner);
  free(This);
  if (parent) xs_Release(parent);
  return 0;
}

static HRESULT xs_QueryInterface(void *This, REFIID riid, void **out) {
  if (!out) return E_POINTER;
  *out = NULL;
  if (!This || !riid || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return E_INVALIDARG;
  IUnknown *inner = (IUnknown *)((GfxXsBase *)This)->inner;
  void *tmp = NULL;
  HRESULT hr = inner->v->QueryInterface(inner, riid, &tmp);
  if (hr != S_OK) return hr;
  ((IUnknown *)tmp)->v->Release(tmp);
  xs_AddRef(This);
  *out = This;
  return S_OK;
}

static HRESULT xs_GetPrivateData(void *This, REFIID id, UINT *n, void *data) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return E_INVALIDARG;
  ID3D12Device *obj = (ID3D12Device *)((GfxXsBase *)This)->inner;
  return obj->v->GetPrivateData(obj, id, n, data);
}

static HRESULT xs_SetPrivateData(void *This, REFIID id, UINT n, const void *data) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return E_INVALIDARG;
  ID3D12Device *obj = (ID3D12Device *)((GfxXsBase *)This)->inner;
  return obj->v->SetPrivateData(obj, id, n, data);
}

static HRESULT xs_SetPrivateDataInterface(void *This, REFIID id, const void *p) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return E_INVALIDARG;
  ID3D12Device *obj = (ID3D12Device *)((GfxXsBase *)This)->inner;
  return obj->v->SetPrivateDataInterface(obj, id, p);
}

static HRESULT xs_SetName(void *This, const WCHAR *name) {
  if (!This || ((const GfxXsBase *)This)->magic != GFX_XS_MAGIC) return E_INVALIDARG;
  ID3D12Device *obj = (ID3D12Device *)((GfxXsBase *)This)->inner;
  return obj->v->SetName(obj, name);
}

static HRESULT xs_GetDevice(void *This, REFIID riid, void **out) {
  if (!out) return E_POINTER;
  *out = NULL;
  GfxXsDevice *dev = owner_dev(This);
  if (!dev) return E_INVALIDARG;
  return xs_QueryInterface(dev, riid, out);
}

// Wrapper constructors

static HRESULT wrap_queue(GfxXsDevice *dev, ID3D12CommandQueue *inner, void **out) {
  GfxXsQueue *q = (GfxXsQueue *)calloc(1, sizeof *q);
  if (!q) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  q->v     = &g_queue_vtbl;
  q->magic = GFX_XS_MAGIC;
  q->kind  = GFX_XS_KIND_QUEUE;
  q->inner = inner;
  q->dev   = dev;
  atomic_init(&q->refs, 1u);
  xs_AddRef(dev);
  *out = q;
  return S_OK;
}

static HRESULT wrap_alloc(GfxXsDevice *dev, ID3D12CommandAllocator *inner, void **out) {
  GfxXsAllocator *a = (GfxXsAllocator *)calloc(1, sizeof *a);
  if (!a) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  a->v     = &g_alloc_vtbl;
  a->magic = GFX_XS_MAGIC;
  a->kind  = GFX_XS_KIND_ALLOC;
  a->inner = inner;
  a->dev   = dev;
  atomic_init(&a->refs, 1u);
  xs_AddRef(dev);
  *out = a;
  return S_OK;
}

static HRESULT wrap_cmdlist(GfxXsDevice *dev, ID3D12GraphicsCommandList6 *inner, void **out) {
  GfxXsCommandList *l = (GfxXsCommandList *)calloc(1, sizeof *l);
  if (!l) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  l->v                  = &g_cmdlist_vtbl;
  l->magic              = GFX_XS_MAGIC;
  l->kind               = GFX_XS_KIND_LIST;
  l->inner              = inner;
  // Inline PM4 kill switches: [list+0x18] = [list+0x28] = [list+0x30] = 0
  l->pm4_cur            = 0;
  l->pm4_reserved       = 0;
  l->pm4_dispatch_limit = 0;
  l->pm4_limit          = 0;
  l->dev                = dev;
  atomic_init(&l->refs, 1u);
  xs_AddRef(dev);
  *out = l;
  return S_OK;
}

static HRESULT wrap_fence(GfxXsDevice *dev, ID3D12Fence *inner, UINT64 initial_val, void **out) {
  GfxXsFence *f = (GfxXsFence *)calloc(1, sizeof *f);
  if (!f) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  f->v         = &g_fence_vtbl;
  f->magic     = GFX_XS_MAGIC;
  f->kind      = GFX_XS_KIND_FENCE;
  f->inner     = inner;
  f->dev       = dev;
  f->cpu_value = initial_val;
  atomic_init(&f->refs, 1u);
  xs_AddRef(dev);
  *out = f;
  return S_OK;
}

static HRESULT wrap_resource(GfxXsDevice *dev, ID3D12Resource *inner, D3D12_GPU_VIRTUAL_ADDRESS placed_va, void **out) {
  GfxXsResource *r = (GfxXsResource *)calloc(1, sizeof *r);
  if (!r) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  r->v         = &g_res_vtbl;
  r->magic     = GFX_XS_MAGIC;
  r->kind      = GFX_XS_KIND_RESOURCE;
  r->inner     = inner;
  r->dev       = dev;
  r->placed_va = placed_va;
  atomic_init(&r->refs, 1u);
  xs_AddRef(dev);
  *out = r;
  return S_OK;
}

static HRESULT wrap_dheap(GfxXsDevice *dev, ID3D12DescriptorHeap *inner, void **out) {
  GfxXsDescHeap *h = (GfxXsDescHeap *)calloc(1, sizeof *h);
  if (!h) { inner->v->Release(inner); return E_OUTOFMEMORY; }
  h->v     = &g_dheap_vtbl;
  h->magic = GFX_XS_MAGIC;
  h->kind  = GFX_XS_KIND_DHEAP;
  h->inner = inner;
  h->dev   = dev;
  atomic_init(&h->refs, 1u);
  xs_AddRef(dev);
  *out = h;
  return S_OK;
}

// ID3D12Device / ID3D12DeviceX methods

static UINT dev_GetNodeCount(void *This) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->GetNodeCount(d->inner);
}

static HRESULT dev_CreateCommandQueue(void *This, const D3D12_COMMAND_QUEUE_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  D3D12_COMMAND_QUEUE_DESC norm;
  const D3D12_COMMAND_QUEUE_DESC *use = desc;
  if (desc) {
    norm = *desc;
    // Console queues carry extra scheduling hint flags (e.g. async/high-priority bit 1);
    // strip console-only bits before forwarding to inner gfx queue creation.
    norm.Flags &= 1u;
    use = &norm;
  }
  if (!out) return d->inner->v->CreateCommandQueue(d->inner, use, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateCommandQueue(d->inner, use, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_queue(d, (ID3D12CommandQueue *)inner, out);
}

static HRESULT dev_CreateCommandAllocator(void *This, UINT type, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!out) return d->inner->v->CreateCommandAllocator(d->inner, type, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateCommandAllocator(d->inner, type, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_alloc(d, (ID3D12CommandAllocator *)inner, out);
}

static HRESULT dev_CreateGraphicsPipelineState(void *This, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateGraphicsPipelineState(d->inner, desc, riid, out);
}

static HRESULT dev_CreateComputePipelineState(void *This, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateComputePipelineState(d->inner, desc, riid, out);
}

static HRESULT dev_CreateCommandList(void *This, UINT nodeMask, UINT type, void *alloc, void *pso, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  void *inner_alloc = unwrap_or_pass(alloc, GFX_XS_KIND_ALLOC);
  if (!out) return d->inner->v->CreateCommandList(d->inner, nodeMask, type, inner_alloc, pso, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateCommandList(d->inner, nodeMask, type, inner_alloc, pso, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_cmdlist(d, (ID3D12GraphicsCommandList6 *)inner, out);
}

static HRESULT dev_CheckFeatureSupport(void *This, UINT feat, void *data, UINT sz) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CheckFeatureSupport(d->inner, feat, data, sz);
}

static HRESULT dev_CreateDescriptorHeap(void *This, const D3D12_DESCRIPTOR_HEAP_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!out) return d->inner->v->CreateDescriptorHeap(d->inner, desc, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateDescriptorHeap(d->inner, desc, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_dheap(d, (ID3D12DescriptorHeap *)inner, out);
}

HRESULT gfxXsCreateDescHeapAtVa(GfxXsDevice *d, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                                uint64_t external_va, REFIID riid, void **out) {
  if (!xs_is(d, GFX_XS_KIND_DEVICE) || !out) return E_INVALIDARG;
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = gfxCreateDescHeapAtVa(d->inner, desc, external_va, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_dheap(d, (ID3D12DescriptorHeap *)inner, out);
}

static UINT dev_GetDescriptorHandleIncrementSize(void *This, UINT type) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->GetDescriptorHandleIncrementSize(d->inner, type);
}

static HRESULT dev_CreateRootSignature(void *This, UINT nodeMask, const void *blob, SIZE_T len, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateRootSignature(d->inner, nodeMask, blob, len, riid, out);
}

static void dev_CreateConstantBufferView(void *This, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (desc && desc->BufferLocation) {
    D3D12_CONSTANT_BUFFER_VIEW_DESC norm = *desc;
    // Console RDNA2 CBVs allow 16-byte aligned sizes; avoid over-rounding past page ends.
    norm.SizeInBytes = (norm.SizeInBytes + 15u) & ~15u;
    if (norm.SizeInBytes == 0) norm.SizeInBytes = 16u;
    if (norm.SizeInBytes > 65536u) norm.SizeInBytes = 65536u;
    d->inner->v->CreateConstantBufferView(d->inner, &norm, dest);
    return;
  }
  d->inner->v->CreateConstantBufferView(d->inner, desc, dest);
}

static void dev_CreateShaderResourceView(void *This, void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CreateShaderResourceView(d->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), desc, dest);
}

static void dev_CreateUnorderedAccessView(void *This, void *res, void *counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CreateUnorderedAccessView(d->inner,
      unwrap_or_pass(res, GFX_XS_KIND_RESOURCE),
      unwrap_or_pass(counter, GFX_XS_KIND_RESOURCE),
      desc, dest);
}

static void dev_CreateRenderTargetView(void *This, void *res, const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CreateRenderTargetView(d->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), desc, dest);
}

static void dev_CreateDepthStencilView(void *This, void *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CreateDepthStencilView(d->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), desc, dest);
}

static void dev_CreateSampler(void *This, const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CreateSampler(d->inner, desc, dest);
}

static void dev_CopyDescriptors(void *This, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE *ds, const UINT *dn,
                                UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE *ss, const UINT *sn, UINT type) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CopyDescriptors(d->inner, nd, ds, dn, ns, ss, sn, type);
}

static void dev_CopyDescriptorsSimple(void *This, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, UINT type) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->CopyDescriptorsSimple(d->inner, n, dst, src, type);
}

// One kind for each bit, so that the summary lists them all; xn_alarm.c says which are known to be harmless.
static __attribute__((noinline, cold)) void flags_dropped(const D3D12_RESOURCE_DESC *in, uint32_t lost) {
  static const char *const kKind[2][32] = {
    {
     "texture: flag 00000001 dropped", "texture: flag 00000002 dropped", "texture: flag 00000004 dropped", "texture: flag 00000008 dropped",
     "texture: flag 00000010 dropped", "texture: flag 00000020 dropped", "texture: flag 00000040 dropped", "texture: flag 00000080 dropped",
     "texture: flag 00000100 dropped", "texture: flag 00000200 dropped", "texture: flag 00000400 dropped", "texture: flag 00000800 dropped",
     "texture: flag 00001000 dropped", "texture: flag 00002000 dropped", "texture: flag 00004000 dropped", "texture: flag 00008000 dropped",
     "texture: flag 00010000 dropped", "texture: flag 00020000 dropped", "texture: flag 00040000 dropped", "texture: flag 00080000 dropped",
     "texture: flag 00100000 dropped", "texture: flag 00200000 dropped", "texture: flag 00400000 dropped", "texture: flag 00800000 dropped",
     "texture: flag 01000000 dropped", "texture: flag 02000000 dropped", "texture: flag 04000000 dropped", "texture: flag 08000000 dropped",
     "texture: flag 10000000 dropped", "texture: flag 20000000 dropped", "texture: flag 40000000 dropped", "texture: flag 80000000 dropped",
    },
    {
     "buffer: flag 00000001 dropped", "buffer: flag 00000002 dropped", "buffer: flag 00000004 dropped", "buffer: flag 00000008 dropped",
     "buffer: flag 00000010 dropped", "buffer: flag 00000020 dropped", "buffer: flag 00000040 dropped", "buffer: flag 00000080 dropped",
     "buffer: flag 00000100 dropped", "buffer: flag 00000200 dropped", "buffer: flag 00000400 dropped", "buffer: flag 00000800 dropped",
     "buffer: flag 00001000 dropped", "buffer: flag 00002000 dropped", "buffer: flag 00004000 dropped", "buffer: flag 00008000 dropped",
     "buffer: flag 00010000 dropped", "buffer: flag 00020000 dropped", "buffer: flag 00040000 dropped", "buffer: flag 00080000 dropped",
     "buffer: flag 00100000 dropped", "buffer: flag 00200000 dropped", "buffer: flag 00400000 dropped", "buffer: flag 00800000 dropped",
     "buffer: flag 01000000 dropped", "buffer: flag 02000000 dropped", "buffer: flag 04000000 dropped", "buffer: flag 08000000 dropped",
     "buffer: flag 10000000 dropped", "buffer: flag 20000000 dropped", "buffer: flag 40000000 dropped", "buffer: flag 80000000 dropped",
    },
  };
  xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, (uint64_t)__builtin_popcount(lost) - 1u);   // the caller looked once
  for (; lost; lost &= lost - 1u)
    xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, kKind[in->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER][__builtin_ctz(lost)], 1, "flags %08x, %llux%ux%u format %u layout %x",
               (unsigned)in->Flags, (unsigned long long)in->Width, (unsigned)in->Height, (unsigned)in->DepthOrArraySize, (unsigned)in->Format, (unsigned)in->Layout);
}
static void norm_console_res_desc(const D3D12_RESOURCE_DESC *in, D3D12_RESOURCE_DESC *out) {
  *out = *in;
  // Keep standard D3D12 flags (RT=1, DS=2, UAV=4, DENY_SRV=8) plus console layout metadata flags
  // (DENY_COLOR=0x100000, ALLOW_DCC=0x400000, DENY_HTILE=0x80000000) so texLayout matches xg_xs.dll.
  out->Flags &= (0xFu | 0x100000u | 0x400000u | 0x80000000u);
  xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
  uint32_t lost = (uint32_t)(in->Flags & ~out->Flags);
  if (xnAlarmPlant("create")) lost |= 0x40u;   // as if the game had set a bit that nobody knows
  if (__builtin_expect(lost != 0u, 0)) flags_dropped(in, lost);
  // Preserve explicit console swizzle layouts (0x100..0x11F) and ROW_MAJOR (1); map other unknown values to 0.
  if (out->Dimension >= D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
      out->Layout >= 2u && !(out->Layout >= 0x100u && out->Layout <= 0x11Fu)) {
    xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "texture: unknown layout, ours is chosen", 1, "layout %x format %u", (unsigned)out->Layout, (unsigned)in->Format);
    out->Layout = 0u; // D3D12_TEXTURE_LAYOUT_UNKNOWN
  }
}

// Console ABI: RCX = &ret, RDX = This (the inner method takes This, ret).
static D3D12_RESOURCE_ALLOCATION_INFO *dev_GetResourceAllocationInfo(
    D3D12_RESOURCE_ALLOCATION_INFO *ret, void *This, UINT visibleMask, UINT numResourceDescs,
    const D3D12_RESOURCE_DESC *pResourceDescs) {
  if (!ret || !xs_is(This, GFX_XS_KIND_DEVICE)) return NULL;
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (pResourceDescs && numResourceDescs > 0) {
    D3D12_RESOURCE_DESC few[XN_ALLOC_FEW], *norm = xnAllocRoom(few, numResourceDescs, sizeof *few);
    if (!norm) {
      *ret = (D3D12_RESOURCE_ALLOCATION_INFO){.SizeInBytes = ~0ull};   // the API's error value
      return ret;
    }
    for (UINT i = 0; i < numResourceDescs; i++) norm_console_res_desc(&pResourceDescs[i], &norm[i]);
    D3D12_RESOURCE_ALLOCATION_INFO *o = d->inner->v->GetResourceAllocationInfo(d->inner, ret, visibleMask, numResourceDescs, norm);
    xnAllocRoomDone(few, norm);
    return o;
  }
  return d->inner->v->GetResourceAllocationInfo(d->inner, ret, visibleMask, numResourceDescs, pResourceDescs);
}

// Console ABI: RCX = &ret, RDX = This (the inner method takes This, ret).
static D3D12_HEAP_PROPERTIES *dev_GetCustomHeapProperties(
    D3D12_HEAP_PROPERTIES *ret, void *This, UINT nodeMask, UINT heapType) {
  if (!ret || !xs_is(This, GFX_XS_KIND_DEVICE)) return NULL;
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->GetCustomHeapProperties(d->inner, ret, nodeMask, heapType);
}

static HRESULT dev_CreateCommittedResource(void *This, const D3D12_HEAP_PROPERTIES *hp, UINT hf,
                                           const D3D12_RESOURCE_DESC *desc, UINT state,
                                           const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  D3D12_RESOURCE_DESC norm;
  const D3D12_RESOURCE_DESC *use = desc ? (norm_console_res_desc(desc, &norm), &norm) : NULL;
  if (!out) return d->inner->v->CreateCommittedResource(d->inner, hp, hf, use, state, cv, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateCommittedResource(d->inner, hp, hf, use, state, cv, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_resource(d, (ID3D12Resource *)inner, 0, out);
}

static HRESULT dev_CreateHeap(void *This, const D3D12_HEAP_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateHeap(d->inner, desc, riid, out);
}

static HRESULT dev_CreatePlacedResource(void *This, void *heap, UINT64 off, const D3D12_RESOURCE_DESC *desc,
                                        UINT state, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  D3D12_RESOURCE_DESC norm;
  const D3D12_RESOURCE_DESC *use = desc ? (norm_console_res_desc(desc, &norm), &norm) : NULL;
  if (!out) return d->inner->v->CreatePlacedResource(d->inner, heap, off, use, state, cv, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreatePlacedResource(d->inner, heap, off, use, state, cv, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_resource(d, (ID3D12Resource *)inner, 0, out);
}

static HRESULT dev_CreateReservedResource(void *This, const D3D12_RESOURCE_DESC *desc, UINT state,
                                          const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateReservedResource(d->inner, desc, state, cv, riid, out);
}

static HRESULT dev_CreateSharedHandle(void *This, void *obj, const void *attr, DWORD access, const WCHAR *name, HANDLE *out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateSharedHandle(d->inner, unwrap_any(obj), attr, access, name, out);
}

static HRESULT dev_OpenSharedHandle(void *This, HANDLE h, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->OpenSharedHandle(d->inner, h, riid, out);
}

static HRESULT dev_OpenSharedHandleByName(void *This, const WCHAR *name, DWORD access, HANDLE *out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->OpenSharedHandleByName(d->inner, name, access, out);
}

static HRESULT dev_MakeResident(void *This, UINT n, void *const *objs) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!n) return S_OK;
  if (!objs) return E_INVALIDARG;
  void *stack_arr[16];
  void **arr = (n <= 16u) ? stack_arr : (void **)malloc((size_t)n * sizeof(void *));
  if (!arr) return E_OUTOFMEMORY;
  for (UINT i = 0; i < n; i++) arr[i] = unwrap_any(objs[i]);
  HRESULT hr = d->inner->v->MakeResident(d->inner, n, arr);
  if (arr != stack_arr) free(arr);
  return hr;
}

static HRESULT dev_Evict(void *This, UINT n, void *const *objs) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!n) return S_OK;
  if (!objs) return E_INVALIDARG;
  void *stack_arr[16];
  void **arr = (n <= 16u) ? stack_arr : (void **)malloc((size_t)n * sizeof(void *));
  if (!arr) return E_OUTOFMEMORY;
  for (UINT i = 0; i < n; i++) arr[i] = unwrap_any(objs[i]);
  HRESULT hr = d->inner->v->Evict(d->inner, n, arr);
  if (arr != stack_arr) free(arr);
  return hr;
}

static HRESULT dev_CreateFence(void *This, UINT64 val, UINT flags, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  // Console titles pass D3D12_FENCE_FLAG_SHARED (1) / SHARED_CROSS_ADAPTER (2) / NON_MONITORED (4);
  // on single-adapter unified memory all fences share the same timeline, so normalize known flags.
  UINT inner_flags = (flags & ~0x7u);
  if (!out) return d->inner->v->CreateFence(d->inner, val, inner_flags, riid, NULL);
  *out = NULL;
  void *inner = NULL;
  HRESULT hr = d->inner->v->CreateFence(d->inner, val, inner_flags, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_fence(d, (ID3D12Fence *)inner, val, out);
}

static HRESULT dev_GetDeviceRemovedReason(void *This) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->GetDeviceRemovedReason(d->inner);
}

static void dev_GetCopyableFootprints(void *This, const D3D12_RESOURCE_DESC *desc, UINT first, UINT n, UINT64 base,
                                      D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layouts, UINT *rows, UINT64 *rowb, UINT64 *total) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  D3D12_RESOURCE_DESC norm;
  const D3D12_RESOURCE_DESC *use = desc ? (norm_console_res_desc(desc, &norm), &norm) : NULL;
  d->inner->v->GetCopyableFootprints(d->inner, use, first, n, base, layouts, rows, rowb, total);
}

static HRESULT dev_CreateQueryHeap(void *This, const void *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->CreateQueryHeap(d->inner, desc, riid, out);
}

static HRESULT dev_SetStablePowerState(void *This, D3D12_BOOL enable) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->SetStablePowerState(d->inner, enable);
}

static HRESULT dev_CreateCommandSignature(void *This, const D3D12_COMMAND_SIGNATURE_DESC *desc, void *rs, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (desc && desc->pArgumentDescs && desc->NumArgumentDescs > 0 && desc->NumArgumentDescs <= 16) {
    D3D12_COMMAND_SIGNATURE_DESC norm = *desc;
    D3D12_INDIRECT_ARGUMENT_DESC args[16];
    for (UINT i = 0; i < desc->NumArgumentDescs; i++) {
      args[i] = desc->pArgumentDescs[i];
      // console indirect DISPATCH_L2 == 105 -> standard compute DISPATCH.
      if (args[i].Type == 105u) args[i].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
      // console indirect DISPATCH_MESH_X == 107 (console gen9 ABI): the same 1-D mesh record exec
      // normalizes for type 10 ({X, _, _} -> {X, 1, 1}).
      if (args[i].Type == 107u) args[i].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    }
    norm.pArgumentDescs = args;
    return d->inner->v->CreateCommandSignature(d->inner, &norm, rs, riid, out);
  }
  return d->inner->v->CreateCommandSignature(d->inner, desc, rs, riid, out);
}

static void dev_GetResourceTiling(void *This, void *res, UINT *ntiles, void *packed, void *shape, UINT *nsub, UINT first, void *tilings) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->inner->v->GetResourceTiling(d->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), ntiles, packed, shape, nsub, first, tilings);
}

static LUID *dev_GetAdapterLuid(void *This, LUID *ret) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  return d->inner->v->GetAdapterLuid(d->inner, ret);
}

// Console-only ID3D12DeviceX methods

// Slot 48 (+0x180)
static HRESULT dev_CreateCommandQueueX(void *This, const D3D12XBOX_COMMAND_QUEUE_DESC *xdesc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!xdesc) return E_INVALIDARG;
  d->console_calls++;
  D3D12_COMMAND_QUEUE_DESC base = {
    .Type     = xdesc->Type,
    .Priority = xdesc->Priority,
    .Flags    = xdesc->Flags,
    .NodeMask = xdesc->NodeMask
  };
  return dev_CreateCommandQueue(This, &base, riid, out);
}

// Slot 55 (+0x1b8)
static HRESULT dev_CreatePipelineStateX_Graphics1(void *This, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  return d->inner->v->CreateGraphicsPipelineState(d->inner, desc, riid, out);
}

// Slot 57 (+0x1c8)
static HRESULT dev_CreatePipelineStateX_Graphics2(void *This, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  return d->inner->v->CreateGraphicsPipelineState(d->inner, desc, riid, out);
}

// Slot 62 (+0x1f0) — 5-arg console form (This, desc, flags, riid, out)
static HRESULT dev_CreateComputePipelineStateX(void *This, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc, UINT flags, REFIID riid, void **out) {
  (void)flags;
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  return d->inner->v->CreateComputePipelineState(d->inner, desc, riid, out);
}

// Slot 67 (+0x218) — SHIFTED +20 from Windows ID3D12Device2::CreatePipelineState (slot 47)
static HRESULT dev_CreatePipelineState_Stream(void *This, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  return gfxCreatePsoStreamEx(d->inner, desc, 1, riid, out);
}

// Slot 73 (+0x248) — desc-struct form
static HRESULT dev_CreateCommandListX(void *This, const D3D12XBOX_COMMAND_LIST_DESC *xdesc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  if (!xdesc) return E_INVALIDARG;
  d->console_calls++;
  return dev_CreateCommandList(This, xdesc->NodeMask, xdesc->Type, xdesc->pCommandAllocator, xdesc->pInitialState, riid, out);
}

// Slot 86 (+0x2b0)
static HRESULT dev_CreatePipelineStateX_MeshOrRT(void *This, const D3D12_PIPELINE_STATE_STREAM_DESC *desc, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  return gfxCreatePsoStreamEx(d->inner, desc, 1, riid, out);
}

// Slot 101 (+0x328)
static HRESULT dev_CreateStateObject(void *This, const void *desc, REFIID riid, void **out) {
  (void)riid;
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  if (out) *out = NULL;
  if (!desc || !out) return E_INVALIDARG;
  return E_NOTIMPL;
}

// Slot 133 (+0x428) — direct GPU VA placed resource (no ID3D12Heap)
static HRESULT dev_CreatePlacedResourceX(void *This, D3D12_GPU_VIRTUAL_ADDRESS gpu_va,
                                         const D3D12_RESOURCE_DESC *desc, UINT initial_state,
                                         const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
  GfxXsDevice *d = (GfxXsDevice *)This;
  d->console_calls++;
  if (!gpu_va || !desc || !out) {
    if (out) *out = NULL;
    return E_INVALIDARG;
  }
  *out = NULL;
  D3D12_RESOURCE_DESC norm;
  norm_console_res_desc(desc, &norm);
  void *inner = NULL;
  HRESULT hr = gfxCreatePlacedResourceAtVa(d->inner, gpu_va, &norm, initial_state, cv, riid, &inner);
  if (hr != S_OK) return hr;
  return wrap_resource(d, (ID3D12Resource *)inner, gpu_va, out);
}

// ID3D12CommandQueue / ID3D12CommandQueueX methods

static void q_UpdateTileMappings(void *This, void *res, UINT n, const void *a, const void *b,
                                 void *heap, UINT nr, const UINT *c, const UINT *d, const UINT *e, UINT flags) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->inner->v->UpdateTileMappings(q->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), n, a, b, heap, nr, c, d, e, flags);
}

static void q_CopyTileMappings(void *This, void *dst, const void *a, void *src, const void *b, const void *c, UINT flags) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->inner->v->CopyTileMappings(q->inner, unwrap_or_pass(dst, GFX_XS_KIND_RESOURCE), a,
                                unwrap_or_pass(src, GFX_XS_KIND_RESOURCE), b, c, flags);
}

uint64_t gfxQueueOrderReserveXs(void *xs_queue) {
  return xs_queue ? gfxQueueOrderReserve(unwrap_or_pass(xs_queue, GFX_XS_KIND_QUEUE)) : 0ull;
}

void gfxQueueOrderWaitXs(void *xs_queue, uint64_t turn) {
  if (xs_queue) gfxQueueOrderWait(unwrap_or_pass(xs_queue, GFX_XS_KIND_QUEUE), turn);
}

int gfxQueueOrderTryAcquireXs(void *xs_queue, uint64_t *out_turn) {
  if (out_turn) *out_turn = 0ull;
  return xs_queue ? gfxQueueOrderTryAcquire(unwrap_or_pass(xs_queue, GFX_XS_KIND_QUEUE), out_turn) : 1;
}

void gfxQueueOrderReleaseXs(void *xs_queue, uint64_t turn) {
  if (xs_queue) gfxQueueOrderRelease(unwrap_or_pass(xs_queue, GFX_XS_KIND_QUEUE), turn);
}

void gfxQueueUnwrapListsXs(uint32_t n, void *const *xs_lists, void **out_inner) {
  if (!n || !xs_lists || !out_inner) return;
  for (uint32_t i = 0; i < n; i++) out_inner[i] = unwrap_or_pass(xs_lists[i], GFX_XS_KIND_LIST);
}

void gfxQueueClearPendingWaitsXs(uint32_t n, void *const *xs_lists) {
  if (!n || !xs_lists) return;
  for (uint32_t i = 0; i < n; i++) {
    if (xs_is(xs_lists[i], GFX_XS_KIND_LIST)) {
      ((GfxXsCommandList *)xs_lists[i])->npending_waits = 0u;
    }
  }
}

static void q_ExecuteCommandLists(void *This, UINT n, void *const *lists) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  if (!n) { q->inner->v->ExecuteCommandLists(q->inner, 0, NULL); return; }
  if (!lists) { q->inner->v->ExecuteCommandLists(q->inner, n, NULL); return; }
  void *stack_arr[16];
  void **arr = (n <= 16u) ? stack_arr : (void **)malloc((size_t)n * sizeof(void *));
  if (!arr) return;
  for (UINT i = 0; i < n; i++) {
    if (xs_is(lists[i], GFX_XS_KIND_LIST)) {
      GfxXsCommandList *cl = (GfxXsCommandList *)lists[i];
      for (uint32_t w = 0; w < cl->npending_waits; w++) {
        if (cl->pending_waits[w].after_list) continue;
        uint64_t va = cl->pending_waits[w].va;
        uint64_t val = cl->pending_waits[w].val;
        uint64_t mask = cl->pending_waits[w].mask ? cl->pending_waits[w].mask : ~0ull;
        ExecCmp cmp = (ExecCmp)(cl->pending_waits[w].cmp <= EXEC_CMP_GT ? cl->pending_waits[w].cmp : EXEC_CMP_GE);
        if (va) (void)gfxQueueWaitLabel(q->inner, va, 8u, mask, cmp, val);
      }
    }
    arr[i] = unwrap_or_pass(lists[i], GFX_XS_KIND_LIST);
  }
  q->inner->v->ExecuteCommandLists(q->inner, n, arr);
  for (UINT i = 0; i < n; i++) {
    if (xs_is(lists[i], GFX_XS_KIND_LIST)) {
      GfxXsCommandList *cl = (GfxXsCommandList *)lists[i];
      for (uint32_t w = 0; w < cl->npending_waits; w++) {
        if (!cl->pending_waits[w].after_list) continue;
        uint64_t va = cl->pending_waits[w].va;
        uint64_t val = cl->pending_waits[w].val;
        uint64_t mask = cl->pending_waits[w].mask ? cl->pending_waits[w].mask : ~0ull;
        ExecCmp cmp = (ExecCmp)(cl->pending_waits[w].cmp <= EXEC_CMP_GT ? cl->pending_waits[w].cmp : EXEC_CMP_GE);
        if (va) (void)gfxQueueWaitLabel(q->inner, va, 8u, mask, cmp, val);
      }
      cl->npending_waits = 0;
    }
  }
  if (arr != stack_arr) free(arr);
}

static void q_SetMarker(void *This, UINT meta, const void *data, UINT sz) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->inner->v->SetMarker(q->inner, meta, data, sz);
}

static void q_BeginEvent(void *This, UINT meta, const void *data, UINT sz) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->inner->v->BeginEvent(q->inner, meta, data, sz);
}

static void q_EndEvent(void *This) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->inner->v->EndEvent(q->inner);
}

// Slot 16 (+0x080, SHIFT +2)
static HRESULT q_Signal(void *This, void *fence, UINT64 val) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  void *inner_f = unwrap_or_pass(fence, GFX_XS_KIND_FENCE);
  return q->inner->v->Signal(q->inner, inner_f, val);
}

// Slot 17 (+0x088, SHIFT +2)
static HRESULT q_Wait(void *This, void *fence, UINT64 val) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  return q->inner->v->Wait(q->inner, unwrap_or_pass(fence, GFX_XS_KIND_FENCE), val);
}

// Slot 18 (+0x090, SHIFT +2)
static HRESULT q_GetTimestampFrequency(void *This, UINT64 *freq) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  return q->inner->v->GetTimestampFrequency(q->inner, freq);
}

// Slot 19 (+0x098, SHIFT +2)
static HRESULT q_GetClockCalibration(void *This, UINT64 *gpu, UINT64 *cpu) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  return q->inner->v->GetClockCalibration(q->inner, gpu, cpu);
}

// Slot 20 (+0x0a0, SHIFT +2)
static D3D12_COMMAND_QUEUE_DESC *q_GetDesc(void *This, D3D12_COMMAND_QUEUE_DESC *ret) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  return q->inner->v->GetDesc(q->inner, ret);
}

// Slot 23 (+0x0b8, CONSOLE_ONLY)
static HRESULT q_SuspendX(void *This, UINT flags) {
  (void)flags;
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->dev->console_calls++;
  q->dev->suspended = 1u;
  return S_OK;
}

// Slot 24 (+0x0c0, CONSOLE_ONLY)
static HRESULT q_ResumeX(void *This) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->dev->console_calls++;
  q->dev->suspended = 0u;
  return S_OK;
}

// Slot 32 (+0x100, CONSOLE_ONLY)
static HRESULT q_PresentX(void *This, UINT plane_count, const void *planes, const void *params) {
  (void)planes;
  GfxXsQueue *q = (GfxXsQueue *)This;
  if (plane_count > 8u) return E_INVALIDARG;
  q->dev->console_calls++;
  q->present_count++;
  q->dev->last_present_token = params ? *(const uint64_t *)params : (uint64_t)q->present_count;
  return S_OK;
}

// Slot 35 (+0x118, CONSOLE_ONLY, 5 args incl. This)
static void q_ExecuteCommandListsX(void *This, UINT count, void *const *lists, UINT64 frame_token, UINT flags) {
  GfxXsQueue *q = (GfxXsQueue *)This;
  q->dev->console_calls++;
  q->execx_count++;
  q->dev->last_execx_token = frame_token;
  q->dev->last_execx_flags = flags;
  q_ExecuteCommandLists(This, count, lists);
}

// ID3D12GraphicsCommandList / List1 / List6 / ListX methods

static UINT cl_GetType(void *This) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  return l->inner->v->GetType(l->inner);
}

static HRESULT cl_Close(void *This) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  return l->inner->v->Close(l->inner);
}

static HRESULT cl_Reset(void *This, void *alloc, void *pso) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->pm4_cur = 0; l->pm4_dispatch_limit = 0; l->pm4_limit = 0;
  return l->inner->v->Reset(l->inner, unwrap_or_pass(alloc, GFX_XS_KIND_ALLOC), pso);
}

static void cl_ClearState(void *This, void *pso) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ClearState(l->inner, pso);
}

static void cl_DrawInstanced(void *This, UINT vc, UINT ic, UINT sv, UINT si) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->DrawInstanced(l->inner, vc, ic, sv, si);
}

static void cl_DrawIndexedInstanced(void *This, UINT idxc, UINT ic, UINT sidx, INT bv, UINT si) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->DrawIndexedInstanced(l->inner, idxc, ic, sidx, bv, si);
}

static void cl_Dispatch(void *This, UINT x, UINT y, UINT z) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->Dispatch(l->inner, x, y, z);
}

static void cl_CopyBufferRegion(void *This, void *dst, UINT64 doff, void *src, UINT64 soff, UINT64 n) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->CopyBufferRegion(l->inner,
      unwrap_or_pass(dst, GFX_XS_KIND_RESOURCE), doff,
      unwrap_or_pass(src, GFX_XS_KIND_RESOURCE), soff, n);
}

static void cl_CopyTextureRegion(void *This, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                                 const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  D3D12_TEXTURE_COPY_LOCATION dloc, sloc;
  const D3D12_TEXTURE_COPY_LOCATION *dp = dst, *sp = src;
  if (dst) { dloc = *dst; dloc.pResource = unwrap_or_pass(dst->pResource, GFX_XS_KIND_RESOURCE); dp = &dloc; }
  if (src) { sloc = *src; sloc.pResource = unwrap_or_pass(src->pResource, GFX_XS_KIND_RESOURCE); sp = &sloc; }
  l->inner->v->CopyTextureRegion(l->inner, dp, x, y, z, sp, box);
}

static void cl_CopyResource(void *This, void *dst, void *src) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  // A whole-resource copy to the same console resource changes no bytes.
  // Keep desktop validation and invalid/null argument diagnostics intact.
  if (dst && dst == src && xs_is(dst, GFX_XS_KIND_RESOURCE)) return;
  l->inner->v->CopyResource(l->inner,
      unwrap_or_pass(dst, GFX_XS_KIND_RESOURCE),
      unwrap_or_pass(src, GFX_XS_KIND_RESOURCE));
}

static void cl_CopyTiles(void *This, void *res, const void *a, const void *b, void *buf, UINT64 off, UINT flags) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->CopyTiles(l->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), a, b,
                         unwrap_or_pass(buf, GFX_XS_KIND_RESOURCE), off, flags);
}

static void cl_ResolveSubresource(void *This, void *dst, UINT ds, void *src, UINT ss, UINT fmt) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ResolveSubresource(l->inner,
      unwrap_or_pass(dst, GFX_XS_KIND_RESOURCE), ds,
      unwrap_or_pass(src, GFX_XS_KIND_RESOURCE), ss, fmt);
}

static void cl_IASetPrimitiveTopology(void *This, UINT topo) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->IASetPrimitiveTopology(l->inner, topo);
}

static void cl_RSSetViewports(void *This, UINT n, const D3D12_VIEWPORT *v) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->RSSetViewports(l->inner, n, v);
}

static void cl_RSSetScissorRects(void *This, UINT n, const D3D12_RECT *r) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->RSSetScissorRects(l->inner, n, r);
}

static void cl_OMSetBlendFactor(void *This, const FLOAT *f) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->OMSetBlendFactor(l->inner, f);
}

static void cl_OMSetStencilRef(void *This, UINT ref) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->OMSetStencilRef(l->inner, ref);
}

static void cl_SetPipelineState(void *This, void *pso) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetPipelineState(l->inner, pso);
}

static void cl_ResourceBarrier(void *This, UINT n, const D3D12_RESOURCE_BARRIER *b) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  if (!n || !b) { l->inner->v->ResourceBarrier(l->inner, n, b); return; }
  D3D12_RESOURCE_BARRIER stack_b[16];
  D3D12_RESOURCE_BARRIER *arr = (n <= 16u) ? stack_b : (D3D12_RESOURCE_BARRIER *)malloc((size_t)n * sizeof *arr);
  if (!arr) return;
  for (UINT i = 0; i < n; i++) {
    arr[i] = b[i];
    if (arr[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
      arr[i].Transition.pResource = unwrap_or_pass(arr[i].Transition.pResource, GFX_XS_KIND_RESOURCE);
    } else if (arr[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
      arr[i].UAV.pResource = unwrap_or_pass(arr[i].UAV.pResource, GFX_XS_KIND_RESOURCE);
    } else if (arr[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
      arr[i].Aliasing.pResourceBefore = unwrap_or_pass(arr[i].Aliasing.pResourceBefore, GFX_XS_KIND_RESOURCE);
      arr[i].Aliasing.pResourceAfter  = unwrap_or_pass(arr[i].Aliasing.pResourceAfter, GFX_XS_KIND_RESOURCE);
    }
  }
  l->inner->v->ResourceBarrier(l->inner, n, arr);
  if (arr != stack_b) free(arr);
}

static void cl_ExecuteBundle(void *This, void *bundle) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ExecuteBundle(l->inner, unwrap_or_pass(bundle, GFX_XS_KIND_LIST));
}

// Slots 28..31 (MOVED -24 from Windows 52..55)
static void cl_BeginQuery(void *This, void *heap, UINT type, UINT index) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->BeginQuery(l->inner, heap, type, index);
}

static void cl_EndQuery(void *This, void *heap, UINT type, UINT index) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->EndQuery(l->inner, heap, type, index);
}

static void cl_ResolveQueryData(void *This, void *heap, UINT type, UINT start, UINT count, void *dst, UINT64 off) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ResolveQueryData(l->inner, heap, type, start, count, unwrap_or_pass(dst, GFX_XS_KIND_RESOURCE), off);
}

static void cl_SetPredication(void *This, void *buf, UINT64 off, UINT op) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetPredication(l->inner, unwrap_or_pass(buf, GFX_XS_KIND_RESOURCE), off, op);
}

// Slots 32..55 (SHIFTED +4 from Windows 28..51)
static void cl_SetDescriptorHeaps(void *This, UINT n, void *const *heaps) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  if (!n || !heaps) { l->inner->v->SetDescriptorHeaps(l->inner, n, heaps); return; }
  void *stack_h[8];
  void **arr = (n <= 8u) ? stack_h : (void **)malloc((size_t)n * sizeof(void *));
  if (!arr) return;
  for (UINT i = 0; i < n; i++) arr[i] = unwrap_or_pass(heaps[i], GFX_XS_KIND_DHEAP);
  l->inner->v->SetDescriptorHeaps(l->inner, n, arr);
  if (arr != stack_h) free(arr);
}

static void cl_SetComputeRootSignature(void *This, void *rs) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRootSignature(l->inner, rs);
}

static void cl_SetGraphicsRootSignature(void *This, void *rs) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRootSignature(l->inner, rs);
}

static void cl_SetComputeRootDescriptorTable(void *This, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRootDescriptorTable(l->inner, idx, h);
}

static void cl_SetGraphicsRootDescriptorTable(void *This, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRootDescriptorTable(l->inner, idx, h);
}

static void cl_SetComputeRoot32BitConstant(void *This, UINT idx, UINT val, UINT off) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRoot32BitConstant(l->inner, idx, val, off);
}

static void cl_SetGraphicsRoot32BitConstant(void *This, UINT idx, UINT val, UINT off) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRoot32BitConstant(l->inner, idx, val, off);
}

static void cl_SetComputeRoot32BitConstants(void *This, UINT idx, UINT n, const void *data, UINT off) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRoot32BitConstants(l->inner, idx, n, data, off);
}

static void cl_SetGraphicsRoot32BitConstants(void *This, UINT idx, UINT n, const void *data, UINT off) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRoot32BitConstants(l->inner, idx, n, data, off);
}

static void cl_SetComputeRootConstantBufferView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRootConstantBufferView(l->inner, idx, va);
}

static void cl_SetGraphicsRootConstantBufferView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRootConstantBufferView(l->inner, idx, va);
}

static void cl_SetComputeRootShaderResourceView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRootShaderResourceView(l->inner, idx, va);
}

static void cl_SetGraphicsRootShaderResourceView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRootShaderResourceView(l->inner, idx, va);
}

static void cl_SetComputeRootUnorderedAccessView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetComputeRootUnorderedAccessView(l->inner, idx, va);
}

static void cl_SetGraphicsRootUnorderedAccessView(void *This, UINT idx, UINT64 va) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetGraphicsRootUnorderedAccessView(l->inner, idx, va);
}

static void cl_IASetIndexBuffer(void *This, const D3D12_INDEX_BUFFER_VIEW *ibv) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->IASetIndexBuffer(l->inner, ibv);
}

static void cl_IASetVertexBuffers(void *This, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *vbv) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->IASetVertexBuffers(l->inner, start, n, vbv);
}

static void cl_SOSetTargets(void *This, UINT start, UINT n, const void *views) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SOSetTargets(l->inner, start, n, views);
}

static void cl_OMSetRenderTargets(void *This, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs,
                                  D3D12_BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->OMSetRenderTargets(l->inner, n, rtvs, single, dsv);
}

static void cl_ClearDepthStencilView(void *This, D3D12_CPU_DESCRIPTOR_HANDLE dsv, UINT flags,
                                     FLOAT depth, uint8_t stencil, UINT nrects, const D3D12_RECT *rects) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ClearDepthStencilView(l->inner, dsv, flags, depth, stencil, nrects, rects);
}

static void cl_ClearRenderTargetView(void *This, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT *color,
                                     UINT nrects, const D3D12_RECT *rects) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ClearRenderTargetView(l->inner, rtv, color, nrects, rects);
}

static void cl_ClearUnorderedAccessViewUint(void *This, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                            void *res, const UINT *vals, UINT nrects, const D3D12_RECT *rects) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ClearUnorderedAccessViewUint(l->inner, g, c, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), vals, nrects, rects);
}

static void cl_ClearUnorderedAccessViewFloat(void *This, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c,
                                             void *res, const FLOAT *vals, UINT nrects, const D3D12_RECT *rects) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ClearUnorderedAccessViewFloat(l->inner, g, c, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), vals, nrects, rects);
}

static void cl_DiscardResource(void *This, void *res, const void *region) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->DiscardResource(l->inner, unwrap_or_pass(res, GFX_XS_KIND_RESOURCE), region);
}

static void cl_SetMarker(void *This, UINT meta, const void *data, UINT sz) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->SetMarker(l->inner, meta, data, sz);
}

static void cl_BeginEvent(void *This, UINT meta, const void *data, UINT sz) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->BeginEvent(l->inner, meta, data, sz);
}

static void cl_EndEvent(void *This) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->EndEvent(l->inner);
}

// Slot 61 (+0x1e8, SHIFT +2)
static void cl_ExecuteIndirect(void *This, void *sig, UINT max, void *args, UINT64 aoff, void *cnt, UINT64 coff) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->ExecuteIndirect(l->inner, sig, max,
      unwrap_or_pass(args, GFX_XS_KIND_RESOURCE), aoff,
      unwrap_or_pass(cnt, GFX_XS_KIND_RESOURCE), coff);
}

// Slot 70 (+0x230, SHIFT +8)
static void cl_OMSetDepthBounds(void *This, FLOAT min_z, FLOAT max_z) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->OMSetDepthBounds(l->inner, min_z, max_z);
}

// Slot 71 (+0x238, CONSOLE_ONLY)
static void cl_WriteLabelX(void *This, UINT64 va, UINT64 val, UINT flags) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->label_writes++;
  l->last_label_va  = va;
  l->last_label_val = val;
  uint32_t bytes = ((flags & 1u) || ((va & 7u) == 4u)) ? 4u : 8u;
  (void)gfxListWriteLabel(l->inner, va, bytes, val);
}

// Slot 72 (+0x240, CONSOLE_ONLY)
static void cl_WriteTimestampX(void *This, void *heap, UINT index) {
  (void)heap; (void)index;
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->timestamp_writes++;
}

// Slot 73 (+0x248, CONSOLE_ONLY)
static void cl_WaitLabelX(void *This, UINT64 va, UINT64 val, UINT64 mask, UINT cmp) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->label_waits++;
  l->last_label_va  = va;
  l->last_label_val = val;
  if (xnAlarmLimit("label waits in one list, the wait is dropped", l->npending_waits + 1u, 16u) > l->npending_waits) {
    l->pending_waits[l->npending_waits].va   = va;
    l->pending_waits[l->npending_waits].val  = val;
    l->pending_waits[l->npending_waits].mask = mask;
    l->pending_waits[l->npending_waits].cmp  = cmp;
    l->pending_waits[l->npending_waits].after_list = (l->label_writes > 0) ? 1u : 0u;
    l->npending_waits++;
  }
}

// Slot 80 (+0x280, CONSOLE_ONLY, 4 args incl. flags)
static void cl_DispatchX(void *This, UINT x, UINT y, UINT z, UINT flags) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->last_dispatchx_flags      = flags;
  l->dev->last_dispatchx_flags = flags;
  gfxListDispatchX(l->inner, x, y, z, flags);
}

// Slot 90 (+0x2d0, CONSOLE_ONLY)
static void cl_WriteEventX(void *This, UINT event_type, UINT64 va, UINT64 val) {
  (void)event_type;
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->event_writes++;
  if (va) (void)gfxListWriteLabel(l->inner, va, 8u, val);
}

// Slot 100 (+0x320, CONSOLE_ONLY): DispatchMeshX(x, flags, indirect_va, payload)
static void cl_DispatchMeshX(void *This, UINT x, UINT64 flags, UINT64 indirect_va, UINT64 payload) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  if (indirect_va == 0 && x > 0) {
    l->inner->v->DispatchMesh(l->inner, x, 1u, 1u);
  } else {
    static _Atomic uint32_t dmx_log = 0;
    if (atomic_fetch_add(&dmx_log, 1) < 12) {
      fprintf(stderr, "[DispatchMeshX] unsupported form x=%u flags=0x%llx indirect_va=0x%llx payload=0x%llx\n",
              x, (unsigned long long)flags, (unsigned long long)indirect_va, (unsigned long long)payload);
    }
  }
}

// Slot 129 (+0x408, SHIFT +50)
static void cl_DispatchMesh(void *This, UINT x, UINT y, UINT z) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->inner->v->DispatchMesh(l->inner, x, y, z);
}

// Slot 139 (+0x458, CONSOLE_ONLY / SHIFT +129 from Reset)
static HRESULT cl_ResetX(void *This, void *alloc, void *pso, UINT flags) {
  GfxXsCommandList *l = (GfxXsCommandList *)This;
  l->dev->console_calls++;
  l->last_resetx_flags      = flags;
  l->dev->last_resetx_flags = flags;
  return cl_Reset(This, alloc, pso);
}

// ID3D12CommandAllocator / AllocatorX methods

static HRESULT alloc_Reset(void *This) {
  GfxXsAllocator *a = (GfxXsAllocator *)This;
  return a->inner->v->Reset(a->inner);
}

// Slot 9 (+0x048, CONSOLE_ONLY)
static HRESULT alloc_SetCallbackX(void *This, void *cb, void *ctx) {
  GfxXsAllocator *a = (GfxXsAllocator *)This;
  a->dev->console_calls++;
  a->callback     = cb;
  a->callback_ctx = ctx;
  return S_OK;
}

// ID3D12Fence / FenceX methods

static UINT64 fence_GetCompletedValue(void *This) {
  GfxXsFence *f = (GfxXsFence *)This;
  UINT64 v = f->inner->v->GetCompletedValue(f->inner);
  f->cpu_value = v;
  return v;
}

static HRESULT fence_SetEventOnCompletion(void *This, UINT64 val, HANDLE ev) {
  GfxXsFence *f = (GfxXsFence *)This;
  return f->inner->v->SetEventOnCompletion(f->inner, val, ev);
}

static HRESULT fence_Signal(void *This, UINT64 val) {
  GfxXsFence *f = (GfxXsFence *)This;
  HRESULT hr = f->inner->v->Signal(f->inner, val);
  if (hr == S_OK) f->cpu_value = val;
  return hr;
}

// Slot 12 (+0x060, CONSOLE_ONLY) — returns live uint64_t* cell directly
static uint64_t *fence_GetCpuAddressX(void *This) {
  GfxXsFence *f = (GfxXsFence *)This;
  f->dev->console_calls++;
  uint64_t *live = gfxFenceCpuAddress(f->inner);
  if (live) return live;
  f->cpu_value = f->inner->v->GetCompletedValue(f->inner);
  return &f->cpu_value;
}

// ID3D12Resource methods

static HRESULT res_Map(void *This, UINT sub, const D3D12_RANGE *range, void **out) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->Map(r->inner, sub, range, out);
}

static void res_Unmap(void *This, UINT sub, const D3D12_RANGE *range) {
  GfxXsResource *r = (GfxXsResource *)This;
  r->inner->v->Unmap(r->inner, sub, range);
}

static D3D12_RESOURCE_DESC *res_GetDesc(void *This, D3D12_RESOURCE_DESC *ret) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->GetDesc(r->inner, ret);
}

static UINT64 res_GetGPUVirtualAddress(void *This) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->GetGPUVirtualAddress(r->inner);
}

static HRESULT res_WriteToSubresource(void *This, UINT sub, const D3D12_BOX *box, const void *src, UINT row, UINT depth) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->WriteToSubresource(r->inner, sub, box, src, row, depth);
}

static HRESULT res_ReadFromSubresource(void *This, void *dst, UINT row, UINT depth, UINT sub, const D3D12_BOX *box) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->ReadFromSubresource(r->inner, dst, row, depth, sub, box);
}

static HRESULT res_GetHeapProperties(void *This, D3D12_HEAP_PROPERTIES *props, UINT *flags) {
  GfxXsResource *r = (GfxXsResource *)This;
  return r->inner->v->GetHeapProperties(r->inner, props, flags);
}

// ID3D12DescriptorHeap methods (console ABI: 8-byte struct returned in RAX)

static D3D12_DESCRIPTOR_HEAP_DESC *dh_GetDesc(void *This, D3D12_DESCRIPTOR_HEAP_DESC *ret) {
  GfxXsDescHeap *h = (GfxXsDescHeap *)This;
  return h->inner->v->GetDesc(h->inner, ret);
}

static D3D12_CPU_DESCRIPTOR_HANDLE dh_GetCPUDescriptorHandleForHeapStart(void *This) {
  GfxXsDescHeap *h = (GfxXsDescHeap *)This;
  D3D12_CPU_DESCRIPTOR_HANDLE out = { 0 };
  if (xs_is(This, GFX_XS_KIND_DHEAP)) {
    h->inner->v->GetCPUDescriptorHandleForHeapStart(h->inner, &out);
  }
  return out;
}

static D3D12_GPU_DESCRIPTOR_HANDLE dh_GetGPUDescriptorHandleForHeapStart(void *This) {
  GfxXsDescHeap *h = (GfxXsDescHeap *)This;
  D3D12_GPU_DESCRIPTOR_HANDLE out = { 0 };
  if (xs_is(This, GFX_XS_KIND_DHEAP)) {
    h->inner->v->GetGPUDescriptorHandleForHeapStart(h->inner, &out);
  }
  return out;
}

// Static console COM vtable tables (designated initializers, no NULL slots)

#define XS_VT_OBJECT_INIT \
  .QueryInterface          = xs_QueryInterface, \
  .AddRef                  = xs_AddRef, \
  .Release                 = xs_Release, \
  .GetPrivateData          = xs_GetPrivateData, \
  .SetPrivateData          = xs_SetPrivateData, \
  .SetPrivateDataInterface = xs_SetPrivateDataInterface, \
  .SetName                 = xs_SetName

#define XS_VT_CHILD_INIT \
  XS_VT_OBJECT_INIT, \
  .GetDevice               = xs_GetDevice

#define BIND_TRAP(prefix, slot) ._reserved_##slot = prefix##_trap_##slot

static const ID3D12DeviceXsVtbl g_device_vtbl = {
  XS_VT_OBJECT_INIT,
  .GetNodeCount                     = dev_GetNodeCount,
  .CreateCommandQueue               = dev_CreateCommandQueue,
  .CreateCommandAllocator           = dev_CreateCommandAllocator,
  .CreateGraphicsPipelineState      = dev_CreateGraphicsPipelineState,
  .CreateComputePipelineState       = dev_CreateComputePipelineState,
  .CreateCommandList                = dev_CreateCommandList,
  .CheckFeatureSupport              = dev_CheckFeatureSupport,
  .CreateDescriptorHeap             = dev_CreateDescriptorHeap,
  .GetDescriptorHandleIncrementSize = dev_GetDescriptorHandleIncrementSize,
  .CreateRootSignature              = dev_CreateRootSignature,
  .CreateConstantBufferView         = dev_CreateConstantBufferView,
  .CreateShaderResourceView         = dev_CreateShaderResourceView,
  .CreateUnorderedAccessView        = dev_CreateUnorderedAccessView,
  .CreateRenderTargetView           = dev_CreateRenderTargetView,
  .CreateDepthStencilView           = dev_CreateDepthStencilView,
  .CreateSampler                    = dev_CreateSampler,
  .CopyDescriptors                  = dev_CopyDescriptors,
  .CopyDescriptorsSimple            = dev_CopyDescriptorsSimple,
  .GetResourceAllocationInfo        = dev_GetResourceAllocationInfo,
  .GetCustomHeapProperties          = dev_GetCustomHeapProperties,
  .CreateCommittedResource          = dev_CreateCommittedResource,
  .CreateHeap                       = dev_CreateHeap,
  .CreatePlacedResource             = dev_CreatePlacedResource,
  .CreateReservedResource           = dev_CreateReservedResource,
  .CreateSharedHandle               = dev_CreateSharedHandle,
  .OpenSharedHandle                 = dev_OpenSharedHandle,
  .OpenSharedHandleByName           = dev_OpenSharedHandleByName,
  .MakeResident                     = dev_MakeResident,
  .Evict                            = dev_Evict,
  .CreateFence                      = dev_CreateFence,
  .GetDeviceRemovedReason           = dev_GetDeviceRemovedReason,
  .GetCopyableFootprints            = dev_GetCopyableFootprints,
  .CreateQueryHeap                  = dev_CreateQueryHeap,
  .SetStablePowerState              = dev_SetStablePowerState,
  .CreateCommandSignature           = dev_CreateCommandSignature,
  .GetResourceTiling                = dev_GetResourceTiling,
  .GetAdapterLuid                   = dev_GetAdapterLuid,
  BIND_TRAP(dev, 44), BIND_TRAP(dev, 45), BIND_TRAP(dev, 46), BIND_TRAP(dev, 47),
  .CreateCommandQueueX              = dev_CreateCommandQueueX,
  BIND_TRAP(dev, 49), BIND_TRAP(dev, 50), BIND_TRAP(dev, 51), BIND_TRAP(dev, 52), BIND_TRAP(dev, 53), BIND_TRAP(dev, 54),
  .CreatePipelineStateX_Graphics1   = dev_CreatePipelineStateX_Graphics1,
  BIND_TRAP(dev, 56),
  .CreatePipelineStateX_Graphics2   = dev_CreatePipelineStateX_Graphics2,
  BIND_TRAP(dev, 58), BIND_TRAP(dev, 59), BIND_TRAP(dev, 60), BIND_TRAP(dev, 61),
  .CreateComputePipelineStateX      = dev_CreateComputePipelineStateX,
  BIND_TRAP(dev, 63), BIND_TRAP(dev, 64), BIND_TRAP(dev, 65), BIND_TRAP(dev, 66),
  .CreatePipelineState_Stream       = dev_CreatePipelineState_Stream,
  BIND_TRAP(dev, 68), BIND_TRAP(dev, 69), BIND_TRAP(dev, 70), BIND_TRAP(dev, 71), BIND_TRAP(dev, 72),
  .CreateCommandListX               = dev_CreateCommandListX,
  BIND_TRAP(dev, 74), BIND_TRAP(dev, 75), BIND_TRAP(dev, 76), BIND_TRAP(dev, 77), BIND_TRAP(dev, 78), BIND_TRAP(dev, 79),
  BIND_TRAP(dev, 80), BIND_TRAP(dev, 81), BIND_TRAP(dev, 82), BIND_TRAP(dev, 83), BIND_TRAP(dev, 84), BIND_TRAP(dev, 85),
  .CreatePipelineStateX_MeshOrRT    = dev_CreatePipelineStateX_MeshOrRT,
  BIND_TRAP(dev, 87), BIND_TRAP(dev, 88), BIND_TRAP(dev, 89), BIND_TRAP(dev, 90), BIND_TRAP(dev, 91),
  BIND_TRAP(dev, 92), BIND_TRAP(dev, 93), BIND_TRAP(dev, 94), BIND_TRAP(dev, 95), BIND_TRAP(dev, 96),
  BIND_TRAP(dev, 97), BIND_TRAP(dev, 98), BIND_TRAP(dev, 99), BIND_TRAP(dev, 100),
  .CreateStateObject                = dev_CreateStateObject,
  BIND_TRAP(dev, 102), BIND_TRAP(dev, 103), BIND_TRAP(dev, 104), BIND_TRAP(dev, 105), BIND_TRAP(dev, 106),
  BIND_TRAP(dev, 107), BIND_TRAP(dev, 108), BIND_TRAP(dev, 109), BIND_TRAP(dev, 110), BIND_TRAP(dev, 111),
  BIND_TRAP(dev, 112), BIND_TRAP(dev, 113), BIND_TRAP(dev, 114), BIND_TRAP(dev, 115), BIND_TRAP(dev, 116),
  BIND_TRAP(dev, 117), BIND_TRAP(dev, 118), BIND_TRAP(dev, 119), BIND_TRAP(dev, 120), BIND_TRAP(dev, 121),
  BIND_TRAP(dev, 122), BIND_TRAP(dev, 123), BIND_TRAP(dev, 124), BIND_TRAP(dev, 125), BIND_TRAP(dev, 126),
  BIND_TRAP(dev, 127), BIND_TRAP(dev, 128), BIND_TRAP(dev, 129), BIND_TRAP(dev, 130), BIND_TRAP(dev, 131),
  BIND_TRAP(dev, 132),
  .CreatePlacedResourceX            = dev_CreatePlacedResourceX
};

static const ID3D12CommandQueueXsVtbl g_queue_vtbl = {
  XS_VT_CHILD_INIT,
  .UpdateTileMappings    = q_UpdateTileMappings,
  .CopyTileMappings      = q_CopyTileMappings,
  .ExecuteCommandLists   = q_ExecuteCommandLists,
  .SetMarker             = q_SetMarker,
  .BeginEvent            = q_BeginEvent,
  .EndEvent              = q_EndEvent,
  BIND_TRAP(q, 14), BIND_TRAP(q, 15),
  .Signal                = q_Signal,
  .Wait                  = q_Wait,
  .GetTimestampFrequency = q_GetTimestampFrequency,
  .GetClockCalibration   = q_GetClockCalibration,
  .GetDesc               = q_GetDesc,
  BIND_TRAP(q, 21), BIND_TRAP(q, 22),
  .SuspendX              = q_SuspendX,
  .ResumeX               = q_ResumeX,
  BIND_TRAP(q, 25), BIND_TRAP(q, 26), BIND_TRAP(q, 27), BIND_TRAP(q, 28),
  BIND_TRAP(q, 29), BIND_TRAP(q, 30), BIND_TRAP(q, 31),
  .PresentX              = q_PresentX,
  BIND_TRAP(q, 33), BIND_TRAP(q, 34),
  .ExecuteCommandListsX  = q_ExecuteCommandListsX
};

static const ID3D12GraphicsCommandListXsVtbl g_cmdlist_vtbl = {
  XS_VT_CHILD_INIT,
  .GetType                             = cl_GetType,
  .Close                               = cl_Close,
  .Reset                               = cl_Reset,
  .ClearState                          = cl_ClearState,
  .DrawInstanced                       = cl_DrawInstanced,
  .DrawIndexedInstanced                = cl_DrawIndexedInstanced,
  .Dispatch                            = cl_Dispatch,
  .CopyBufferRegion                    = cl_CopyBufferRegion,
  .CopyTextureRegion                   = cl_CopyTextureRegion,
  .CopyResource                        = cl_CopyResource,
  .CopyTiles                           = cl_CopyTiles,
  .ResolveSubresource                  = cl_ResolveSubresource,
  .IASetPrimitiveTopology              = cl_IASetPrimitiveTopology,
  .RSSetViewports                      = cl_RSSetViewports,
  .RSSetScissorRects                   = cl_RSSetScissorRects,
  .OMSetBlendFactor                    = cl_OMSetBlendFactor,
  .OMSetStencilRef                     = cl_OMSetStencilRef,
  .SetPipelineState                    = cl_SetPipelineState,
  .ResourceBarrier                     = cl_ResourceBarrier,
  .ExecuteBundle                       = cl_ExecuteBundle,
  .BeginQuery                          = cl_BeginQuery,
  .EndQuery                            = cl_EndQuery,
  .ResolveQueryData                    = cl_ResolveQueryData,
  .SetPredication                      = cl_SetPredication,
  .SetDescriptorHeaps                  = cl_SetDescriptorHeaps,
  .SetComputeRootSignature             = cl_SetComputeRootSignature,
  .SetGraphicsRootSignature            = cl_SetGraphicsRootSignature,
  .SetComputeRootDescriptorTable       = cl_SetComputeRootDescriptorTable,
  .SetGraphicsRootDescriptorTable      = cl_SetGraphicsRootDescriptorTable,
  .SetComputeRoot32BitConstant         = cl_SetComputeRoot32BitConstant,
  .SetGraphicsRoot32BitConstant        = cl_SetGraphicsRoot32BitConstant,
  .SetComputeRoot32BitConstants        = cl_SetComputeRoot32BitConstants,
  .SetGraphicsRoot32BitConstants       = cl_SetGraphicsRoot32BitConstants,
  .SetComputeRootConstantBufferView    = cl_SetComputeRootConstantBufferView,
  .SetGraphicsRootConstantBufferView   = cl_SetGraphicsRootConstantBufferView,
  .SetComputeRootShaderResourceView    = cl_SetComputeRootShaderResourceView,
  .SetGraphicsRootShaderResourceView   = cl_SetGraphicsRootShaderResourceView,
  .SetComputeRootUnorderedAccessView   = cl_SetComputeRootUnorderedAccessView,
  .SetGraphicsRootUnorderedAccessView  = cl_SetGraphicsRootUnorderedAccessView,
  .IASetIndexBuffer                    = cl_IASetIndexBuffer,
  .IASetVertexBuffers                  = cl_IASetVertexBuffers,
  .SOSetTargets                        = cl_SOSetTargets,
  .OMSetRenderTargets                  = cl_OMSetRenderTargets,
  .ClearDepthStencilView               = cl_ClearDepthStencilView,
  .ClearRenderTargetView               = cl_ClearRenderTargetView,
  .ClearUnorderedAccessViewUint        = cl_ClearUnorderedAccessViewUint,
  .ClearUnorderedAccessViewFloat       = cl_ClearUnorderedAccessViewFloat,
  .DiscardResource                     = cl_DiscardResource,
  .SetMarker                           = cl_SetMarker,
  .BeginEvent                          = cl_BeginEvent,
  .EndEvent                            = cl_EndEvent,
  BIND_TRAP(cl, 59), BIND_TRAP(cl, 60),
  .ExecuteIndirect                     = cl_ExecuteIndirect,
  BIND_TRAP(cl, 62), BIND_TRAP(cl, 63), BIND_TRAP(cl, 64), BIND_TRAP(cl, 65),
  BIND_TRAP(cl, 66), BIND_TRAP(cl, 67), BIND_TRAP(cl, 68), BIND_TRAP(cl, 69),
  .OMSetDepthBounds                    = cl_OMSetDepthBounds,
  .WriteLabelX                         = cl_WriteLabelX,
  .WriteTimestampX                     = cl_WriteTimestampX,
  .WaitLabelX                          = cl_WaitLabelX,
  BIND_TRAP(cl, 74), BIND_TRAP(cl, 75), BIND_TRAP(cl, 76), BIND_TRAP(cl, 77), BIND_TRAP(cl, 78), BIND_TRAP(cl, 79),
  .DispatchX                           = cl_DispatchX,
  BIND_TRAP(cl, 81), BIND_TRAP(cl, 82), BIND_TRAP(cl, 83), BIND_TRAP(cl, 84), BIND_TRAP(cl, 85),
  BIND_TRAP(cl, 86), BIND_TRAP(cl, 87), BIND_TRAP(cl, 88), BIND_TRAP(cl, 89),
  .WriteEventX                         = cl_WriteEventX,
  BIND_TRAP(cl, 91),  BIND_TRAP(cl, 92),  BIND_TRAP(cl, 93),  BIND_TRAP(cl, 94),  BIND_TRAP(cl, 95),
  BIND_TRAP(cl, 96),  BIND_TRAP(cl, 97),  BIND_TRAP(cl, 98),  BIND_TRAP(cl, 99),
  .DispatchMeshX                       = cl_DispatchMeshX,
  BIND_TRAP(cl, 101), BIND_TRAP(cl, 102), BIND_TRAP(cl, 103), BIND_TRAP(cl, 104), BIND_TRAP(cl, 105),
  BIND_TRAP(cl, 106), BIND_TRAP(cl, 107), BIND_TRAP(cl, 108), BIND_TRAP(cl, 109), BIND_TRAP(cl, 110),
  BIND_TRAP(cl, 111), BIND_TRAP(cl, 112), BIND_TRAP(cl, 113), BIND_TRAP(cl, 114), BIND_TRAP(cl, 115),
  BIND_TRAP(cl, 116), BIND_TRAP(cl, 117), BIND_TRAP(cl, 118), BIND_TRAP(cl, 119), BIND_TRAP(cl, 120),
  BIND_TRAP(cl, 121), BIND_TRAP(cl, 122), BIND_TRAP(cl, 123), BIND_TRAP(cl, 124), BIND_TRAP(cl, 125),
  BIND_TRAP(cl, 126), BIND_TRAP(cl, 127), BIND_TRAP(cl, 128),
  .DispatchMesh                        = cl_DispatchMesh,
  BIND_TRAP(cl, 130), BIND_TRAP(cl, 131), BIND_TRAP(cl, 132), BIND_TRAP(cl, 133), BIND_TRAP(cl, 134),
  BIND_TRAP(cl, 135), BIND_TRAP(cl, 136), BIND_TRAP(cl, 137), BIND_TRAP(cl, 138),
  .ResetX                              = cl_ResetX
};

static const ID3D12CommandAllocatorXsVtbl g_alloc_vtbl = {
  XS_VT_CHILD_INIT,
  .Reset        = alloc_Reset,
  .SetCallbackX = alloc_SetCallbackX
};

static const ID3D12FenceXsVtbl g_fence_vtbl = {
  XS_VT_CHILD_INIT,
  .GetCompletedValue    = fence_GetCompletedValue,
  .SetEventOnCompletion = fence_SetEventOnCompletion,
  .Signal               = fence_Signal,
  BIND_TRAP(fn, 11),
  .GetCpuAddressX       = fence_GetCpuAddressX
};

static const ID3D12ResourceXsVtbl g_res_vtbl = {
  XS_VT_CHILD_INIT,
  .Map                  = res_Map,
  .Unmap                = res_Unmap,
  .GetDesc              = res_GetDesc,
  .GetGPUVirtualAddress = res_GetGPUVirtualAddress,
  .WriteToSubresource   = res_WriteToSubresource,
  .ReadFromSubresource  = res_ReadFromSubresource,
  .GetHeapProperties    = res_GetHeapProperties
};

static const ID3D12DescriptorHeapXsVtbl g_dheap_vtbl = {
  XS_VT_CHILD_INIT,
  .GetDesc                            = dh_GetDesc,
  .GetCPUDescriptorHandleForHeapStart = dh_GetCPUDescriptorHandleForHeapStart,
  .GetGPUDescriptorHandleForHeapStart = dh_GetGPUDescriptorHandleForHeapStart
};

#undef BIND_TRAP

HRESULT gfxXsWrapDevice(ID3D12Device2 *inner, GfxXsDevice **out) {
  if (!out) return E_POINTER;
  *out = NULL;
  if (!inner) return E_INVALIDARG;

  GfxXsDevice *dev = (GfxXsDevice *)calloc(1, sizeof *dev);
  if (!dev) return E_OUTOFMEMORY;

  inner->v->AddRef(inner);
  dev->v                  = &g_device_vtbl;
  dev->magic              = GFX_XS_MAGIC;
  dev->kind               = GFX_XS_KIND_DEVICE;
  dev->inner              = inner;
  // Console inline fast-path kill switch: byte [dev + 0x18] = 1 forces vtable +0x88 CBV path
  dev->disable_inline_cbv = 1u;
  atomic_init(&dev->refs, 1u);

  *out = dev;
  return S_OK;
}

ExecHandle gfxXsResourceTex(const void *xs_res, uint32_t *out_w, uint32_t *out_h, uint32_t *out_dxgi_fmt) {
  if (!xs_is(xs_res, GFX_XS_KIND_RESOURCE)) return 0;
  const GfxXsResource *xr = (const GfxXsResource *)xs_res;
  return gfxResourceTex(xr->inner, out_w, out_h, out_dxgi_fmt);
}

struct XnRa *gfxXsDeviceRa(const void *xs_dev) {
  if (!xs_is(xs_dev, GFX_XS_KIND_DEVICE)) return NULL;
  const GfxXsDevice *xd = (const GfxXsDevice *)xs_dev;
  return gfxDeviceRa(xd->inner);
}
uint64_t gfxXsResourceRaId(const void *xs_res) {
  if (!xs_is(xs_res, GFX_XS_KIND_RESOURCE)) return 0;
  const GfxXsResource *xr = (const GfxXsResource *)xs_res;
  return gfxResourceRaId(xr->inner);
}
void gfxXsResourceReviveSrv(const void *xs_res, const D3D12_SHADER_RESOURCE_VIEW_DESC *srv_desc) {
  if (!xs_is(xs_res, GFX_XS_KIND_RESOURCE)) return;
  const GfxXsResource *xr = (const GfxXsResource *)xs_res;
  gfxResourceReviveSrv(xr->inner, srv_desc);
}
void gfxXsResourceRevive(const void *xs_res) {
  if (!xs_is(xs_res, GFX_XS_KIND_RESOURCE)) return;
  gfxResourceRevive(((const GfxXsResource *)xs_res)->inner);
}

void gfxXsListProbeSrvs(const void *xs_list, const char *tag) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST)) return;
  const GfxXsCommandList *xl = (const GfxXsCommandList *)xs_list;
  gfxProbeListSrvs(xl->inner, tag);
}

HRESULT gfxXsBlitUpscale(const void *xs_list, const void *xs_src, uint32_t sw, uint32_t sh,
                         const void *xs_dst, uint32_t dw, uint32_t dh) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !xs_is(xs_src, GFX_XS_KIND_RESOURCE) || !xs_is(xs_dst, GFX_XS_KIND_RESOURCE))
    return E_INVALIDARG;
  const GfxXsCommandList *xl = (const GfxXsCommandList *)xs_list;
  const GfxXsResource *sr = (const GfxXsResource *)xs_src;
  const GfxXsResource *dr = (const GfxXsResource *)xs_dst;
  return gfxListBlitUpscale(xl->inner, sr->inner, sw, sh, dr->inner, dw, dh);
}

HRESULT gfxXsScale(const void *xs_list, const GfxScale *p) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !p ||
      !xs_is(p->color, GFX_XS_KIND_RESOURCE) || !xs_is(p->output, GFX_XS_KIND_RESOURCE) ||
      !xs_is(p->depth, GFX_XS_KIND_RESOURCE) || !xs_is(p->motion, GFX_XS_KIND_RESOURCE))
    return E_INVALIDARG;
  GfxScale q = *p;
  q.color = ((const GfxXsResource *)p->color)->inner;
  q.output = ((const GfxXsResource *)p->output)->inner;
  q.depth = ((const GfxXsResource *)p->depth)->inner;
  q.motion = ((const GfxXsResource *)p->motion)->inner;
  q.reactive = xs_is(p->reactive, GFX_XS_KIND_RESOURCE) ? ((const GfxXsResource *)p->reactive)->inner : NULL;
  return gfxListScale(((const GfxXsCommandList *)xs_list)->inner, &q);
}

HRESULT gfxXsBuildAS(const void *xs_list, uint64_t desc_guest_va) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !desc_guest_va) return E_INVALIDARG;
  return gfxListBuilderAS(((const GfxXsCommandList *)xs_list)->inner, 1, desc_guest_va, 0, EXEC_RT_BUILDER_BUILD, 0);
}

HRESULT gfxXsBuildASBatched2X(const void *xs_list, uint32_t count, uint64_t descs_guest_va, uint32_t stride) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !descs_guest_va || !count) return E_INVALIDARG;
  return gfxListBuilderAS(((const GfxXsCommandList *)xs_list)->inner, count, descs_guest_va, stride, EXEC_RT_BUILDER_BUILD, 0);
}

HRESULT gfxXsBuildASBatched2XWithPost(const void *xs_list, uint32_t count, uint64_t descs_guest_va) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !descs_guest_va || !count) return E_INVALIDARG;
  return gfxListBuilderAS(((const GfxXsCommandList *)xs_list)->inner, count, descs_guest_va, 80, EXEC_RT_BUILDER_BUILD, 1);
}

void gfxXsPostBuildAS(const void *xs_list, uint64_t desc, uint32_t count, uint64_t post) {
  if (xs_is(xs_list, GFX_XS_KIND_LIST))
    gfxListPostBuildAS(((const GfxXsCommandList *)xs_list)->inner, desc, count, post);
}

HRESULT gfxXsRehydrateASBatched(const void *xs_list, uint32_t count, uint64_t descs_guest_va) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !descs_guest_va || !count) return E_INVALIDARG;
  return gfxListBuilderAS(((const GfxXsCommandList *)xs_list)->inner, count, descs_guest_va, 48, EXEC_RT_BUILDER_REHYDRATE, 0);
}

HRESULT gfxXsCopyAS(const void *xs_list, uint64_t dst_va, uint64_t src_va, uint32_t mode) {
  if (!xs_is(xs_list, GFX_XS_KIND_LIST) || !dst_va || !src_va) return E_INVALIDARG;
  return gfxListCopyAS(((const GfxXsCommandList *)xs_list)->inner, dst_va, src_va, mode);
}
