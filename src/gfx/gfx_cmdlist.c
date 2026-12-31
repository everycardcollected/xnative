// Command allocators, the inline-cursor guard, command list recording into an ExecStream, and the background pipeline compile pools.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <errno.h>
#include <pthread/qos.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "gfx_internal.h"
#include "xn_alarm.h"
#include "xn_pool_view.h"
#include "gfx_front.h"
#include "gfx_native_bind.h"
#include "xn_prof.h"
#include "xn_hunt.h"
#include "xn_mc2rec.h"
#include "../exec/exec_bar_chain.h"

typedef struct { GfxSlot s; uint32_t flags; float c[4]; } Pending;      // whole-view clear waiting for a pass to fold into
typedef struct { GfxRootSig *rs; uint32_t consts[GFX_MAX_PARAMS][GFX_MAX_CONSTS]; uint64_t va[GFX_MAX_PARAMS]; int dirty; uint32_t bind; } Root;
enum { GFX_MAX_DISCARD = 32 };
typedef struct { GfxResource *res; uint32_t serial; } GfxDiscardEntry;

uint32_t g_xn_queries_told;   // toldVisible
typedef struct GfxList {
  GfxObj o;
  uint32_t type;
  uint64_t epoch;
  int open; HRESULT err;
  uint8_t bar_same;                     // the next barrier op comes from the same call of the game as the last one (EXEC_BARRIER_SAME_CALL)
  GfxAlloc *a; GfxBlob *blob;
  GFX_VEC(ExecOp) ops; GFX_VEC(ExecPass) passes; GFX_VEC(ExecDraw) draws; GFX_VEC(ExecDispatch) disp; GFX_VEC(ExecCopy) copies;
  GFX_VEC(ExecClear) clears; GFX_VEC(ExecRect) rects; GFX_VEC(ExecBarrier) barriers; GFX_VEC(ExecBarRange) bar_ranges; GFX_VEC(ExecLabel) labels;
  GFX_VEC(ExecRaster) rasters; GFX_VEC(ExecBind) binds; GFX_VEC(uint32_t) upload;
  GFX_VEC(ExecBuildAS) build_as; GFX_VEC(ExecCopyAS) copy_as; GFX_VEC(ExecRtGeom) rt_geoms; GFX_VEC(ExecResolve) resolves;
  uint32_t query, query_drew;           // the open occlusion query (slot + 1, 0 none), draws under it
  uint8_t query_missed;                 // the query around it misses draws
  uint8_t query_told;                   // this recording counts nothing, g_xn_queries_told
  uint32_t query_outer, query_inside;   // the query open around it (slot + 1), how many inside have ended
  uint32_t query_zero;                  // the last EXEC_OP_QUERY_ZERO in ops (index + 1); 0: none yet, or answers were read since
  GFX_VEC(GfxWrote) written; GFX_VEC(TexId) activate; GFX_VEC(TexId) sync_tex; GFX_VEC(uint32_t) tm_use; GFX_VEC(uint32_t) tm_into; GFX_VEC(uint32_t) tm_act; GFX_VEC(Pending) pend;
  GFX_VEC(GfxTmOver) tm_over; GFX_VEC(uint32_t) tm_seq, written_seq, written_told; GFX_VEC(GfxDrawn) drawn; uint32_t seq;   // tmOver; by tm_into[], by written[]
  GFX_VEC(uint8_t) written_uav; GFX_VEC(GfxUavMove) uav_moves; uint32_t stored; uint8_t gone_over;   // stored: as in GfxBlob; by written[]: a barrier for shader stores said it, 2: another one has ended that since (for gone_over). gone_over: 1 tmOver has handed over such a one, 2 counted
  GFX_VEC(GfxPendOp) pend_ops; GFX_VEC(GfxUsedPso) used_psos; GFX_VEC(GfxListWait) waits;
  GFX_VEC(GfxVaSpan) va_spans;
  uint8_t has_indirect_va, quad_coverage;
  GfxPso *last_used_pso;
  uint32_t last_used_rect;
  // state
  GfxPso *pso;
  Root root[2];                        // 0 graphics, 1 compute
  GfxDHeap *views, *samplers;
  D3D12_VIEWPORT vp; D3D12_RECT sc; int has_vp, has_sc, raster_dirty;
  float blend[4], bounds[2]; uint32_t stencil, topo; uint16_t rate[2];
  D3D12_INDEX_BUFFER_VIEW ib; D3D12_VERTEX_BUFFER_VIEW vb[GFX_MAX_VB];
  uint64_t vb_table; GfxPso *vb_pso;
  GfxSlot rt[8], ds; uint32_t nrt;
  int pass;                            // open pass index, -1 none
  int uav_image_work;                  // at least one draw/dispatch uses a PSO with stores_image != 0
  GfxDiscardEntry discarded[GFX_MAX_DISCARD];
  uint32_t ndiscarded;
  // inline guard
  GFX_VEC(GfxBlock) blocks; GFX_VEC(GfxRange) ranges;
  GfxConsumer open_cons;               // active once list records work/descriptor state
  int cons_registered;                 // recording-thread-private mirror of open_cons.active
} GfxList;

static HRESULT lerr(GfxList *l, HRESULT hr, const char *where, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static HRESULT lerr(GfxList *l, HRESULT hr, const char *where, const char *fmt, ...) {
  char why[160];
  va_list ap; va_start(ap, fmt); vsnprintf(why, sizeof why, fmt, ap); va_end(ap);
  if (l->err == S_OK) l->err = hr;
  return gfxRefuse(l->o.dev, hr, where, "%s", why);
}
#define LIST(name) "ID3D12GraphicsCommandList::" name
// Recording entry: a poisoned list ignores further calls because Close/ExecuteCommandLists will report the first error.
static int rec(GfxList *l, const char *where) {
  if (!l->open) { lerr(l, E_FAIL, where, "command list is closed"); return 0; }
  return l->err == S_OK;
}
static void recordVaSpan(GfxList *l, uint64_t va, uint64_t bytes) {
  if (!l || !va) return;
  if (!bytes) bytes = 1u;
  uint64_t end = (bytes > UINT64_MAX - va) ? UINT64_MAX : va + bytes;
  GFX_PUSH(l->va_spans, ((GfxVaSpan){va, end - va}));
}
static int cmpVaSpan(const void *a, const void *b) {
  const GfxVaSpan *x = (const GfxVaSpan *)a, *y = (const GfxVaSpan *)b;
  if (x->va < y->va) return -1;
  if (x->va > y->va) return 1;
  if (x->bytes > y->bytes) return -1;
  if (x->bytes < y->bytes) return 1;
  return 0;
}
static void coalesceVaSpans(GfxList *l) {
  if (!l || l->va_spans.n <= 1u) return;
  qsort(l->va_spans.v, l->va_spans.n, sizeof(GfxVaSpan), cmpVaSpan);
  uint32_t out = 0;
  for (uint32_t i = 0; i < l->va_spans.n; i++) {
    uint64_t va = l->va_spans.v[i].va;
    uint64_t bytes = l->va_spans.v[i].bytes;
    uint64_t end = (bytes > UINT64_MAX - va) ? UINT64_MAX : va + bytes;
    if (out > 0) {
      uint64_t pva = l->va_spans.v[out - 1].va;
      uint64_t pend = (l->va_spans.v[out - 1].bytes > UINT64_MAX - pva) ? UINT64_MAX : pva + l->va_spans.v[out - 1].bytes;
      if (va <= pend) {
        if (end > pend) l->va_spans.v[out - 1].bytes = end - pva;
        continue;
      }
    }
    l->va_spans.v[out++] = (GfxVaSpan){va, end - va};
  }
  l->va_spans.n = out;
}
static void recordResVa(GfxList *l, const GfxResource *r) {
  if (!l || !r) return;
  if (r->va && r->bytes) recordVaSpan(l, r->va, r->bytes);
  if (r->heap && r->heap->va && r->heap->bytes) recordVaSpan(l, r->heap->va, r->heap->bytes);
}
static void recordDHeapVa(GfxList *l, const GfxDHeap *dh) {
  if (!l || !dh) return;
  if (dh->va && dh->bytes) recordVaSpan(l, dh->va, dh->bytes);
}

// inline-cursor guard
#define CANARY 0x494E4C2D57524954ull
static void canaryPut(uint8_t *p) { uint64_t v = CANARY ^ (uintptr_t)p; memcpy(p, &v, 8); memcpy(p + 8, &v, 8); }
static int canaryOk(const uint8_t *p) { uint64_t v = CANARY ^ (uintptr_t)p, a[2]; memcpy(a, p, 16); return a[0] == v && a[1] == v; }
static uint64_t up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static uint64_t sealAlign(void) { uint64_t p = (uint64_t)getpagesize(); return p > MEM_UNIT ? p : MEM_UNIT; }
static int poisoned(const uint8_t *p, uint64_t n) { for (; n; p++, n--) if (*p != GFX_POISON) return 0; return 1; }

static int inlineFault(GfxDevice *d, const char *where, const char *what, uint64_t va) {
  gfxFault(d, "inline-write", where, "%s at %llx", what, (unsigned long long)va);
  return 0;
}
static GfxChunk *chunkFor(GfxAlloc *a, uint64_t need) {
  for (GfxChunk *c = a->chunks; c; c = c->next) if (c->bytes - c->used >= need) return c;
  GfxChunk *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->bytes = up(need, MEM_PAGE);
  if (gfxVaAlloc(a->o.dev, c->bytes, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, &c->va) != S_OK) { free(c); return NULL; }
  if (a->o.dev->inline_guard) memset((void *)(uintptr_t)c->va, GFX_POISON, c->bytes);
  c->next = a->chunks; a->chunks = c;
  return c;
}
static uint8_t *inlineRaw(GfxList *l, uint32_t bytes) {
  int guard = l->o.dev->inline_guard;
  uint64_t pay = up(bytes, 16), need = guard ? (pay + 2 * GFX_INLINE_CANARY) : pay;
  GfxChunk *c = chunkFor(l->a, need);
  if (!c) return NULL;
  uint32_t i = 0;
  while (i < l->ranges.n && l->ranges.v[i].chunk != c) i++;
  if (i == l->ranges.n) GFX_PUSH(l->ranges, (GfxRange){c, c->used, 0, 0});
  uint8_t *p = (uint8_t *)(uintptr_t)(c->va + c->used);
  c->used += need;
  if (!guard) return p;
  canaryPut(p); canaryPut(p + 16 + pay);
  return p + 16;
}
static uint8_t *inlineAlloc(GfxList *l, uint32_t bytes, const char *where) {
  uint8_t *p = inlineRaw(l, bytes);
  if (!p) lerr(l, E_OUTOFMEMORY, where, "inline memory");
  return p;
}
static void inlineCommit(GfxList *l, uint8_t *p, uint32_t n) {
  if (!l->o.dev->inline_guard) return;
  memset(p + n, GFX_POISON, up(n, 16) - n);
  n = (uint32_t)up(n, 16);
  GFX_PUSH(l->blocks, (GfxBlock){p, n, gfxHash(p, n)});
}
static int guardOpen(GfxList *l, const char *where) {
  GfxDevice *d = l->o.dev;
  if (!d->inline_guard) return 1;
  for (uint32_t i = 0; i < l->blocks.n; i++) {
    GfxBlock *b = &l->blocks.v[i];
    if (!canaryOk(b->p - 16) || !canaryOk(b->p + b->n)) return inlineFault(d, where, "canary overwritten around committed inline data", (uintptr_t)b->p);
    if (gfxHash(b->p, b->n) != b->hash) return inlineFault(d, where, "committed inline data changed", (uintptr_t)b->p);
  }
  for (uint32_t i = 0; i < l->ranges.n; i++) {
    GfxChunk *c = l->ranges.v[i].chunk;
    if (!poisoned((uint8_t *)(uintptr_t)(c->va + c->used), c->bytes - c->used)) return inlineFault(d, where, "write past the inline cursor", c->va + c->used);
  }
  return 1;
}
static int guardBlob(GfxDevice *d, const GfxBlob *b, const char *where) {
  if (!d->inline_guard) return 1;
  if (b->bytes && gfxHash(b->region, b->bytes) != b->hash) return inlineFault(d, where, "closed command stream changed", (uintptr_t)b->region);
  for (uint32_t i = 0; i < b->nranges; i++) {
    uint64_t va = b->ranges[i].chunk->va + b->ranges[i].at;
    if (gfxHash((void *)(uintptr_t)va, b->ranges[i].bytes) != b->ranges[i].hash) return inlineFault(d, where, "closed allocator memory changed", va);
  }
  return 1;
}

// allocators
static void sealDrop(GfxDevice *d, GfxChunk *c) {
  for (GfxChunk **p = &d->sealed_chunks; *p; p = &(*p)->snext) if (*p == c) {
    if (p == &d->sealed_chunks) __atomic_store_n(&d->sealed_chunks, c->snext, __ATOMIC_RELEASE);
    else *p = c->snext;
    break;
  }
  c->sealed = 0; c->snext = NULL;
}
static void *blobPoolTake(GfxAlloc *a, size_t need, size_t *out_cap) {
  uint32_t best = UINT32_MAX;
  for (uint32_t i = 0; i < a->pool_n; i++) {
    size_t c = a->pool[i].cap;
    if (c >= need && c <= need * 4u) {
      if (best == UINT32_MAX || c < a->pool[best].cap) best = i;
    }
  }
  if (best != UINT32_MAX) {
    void *ptr = a->pool[best].ptr;
    size_t cap = a->pool[best].cap;
    a->pool_bytes -= cap;
    a->pool[best] = a->pool[--a->pool_n];
    *out_cap = cap;
    return ptr;
  }
  *out_cap = need;
  return malloc(need);
}
static void blobPoolPut(GfxAlloc *a, void *ptr, size_t cap) {
  if (a->pool_n < GFX_BLOB_POOL_MAX && cap <= GFX_BLOB_POOL_BYTES && a->pool_bytes + cap <= GFX_BLOB_POOL_BYTES) {
    a->pool[a->pool_n++] = (GfxBlobPoolEntry){ptr, cap};
    a->pool_bytes += cap;
  } else {
    free(ptr);
  }
}
static void blobPoolDrain(GfxAlloc *a) {
  for (uint32_t i = 0; i < a->pool_n; i++) free(a->pool[i].ptr);
  a->pool_n = 0;
  a->pool_bytes = 0;
}
// Reclaim blob regions back to `a->pool` and unregister consumer watermarks (safe while holding gfxLock)
// and return detached blob chain whose GfxPso refs MUST be dropped via blobsDropRefsUnlocked() strictly
// OUTSIDE gfxLock(d) (psoDestroy acquires non-recursive gfxLock(d) if this drops the last reference).
static GfxBlob *blobsDetachLocked(GfxAlloc *a) {
  GfxDevice *d = a->o.dev;
  GfxBlob *list = a->blobs;
  a->blobs = NULL;
  int changed = 0;
  for (GfxBlob *b = list; b; b = b->next) {
    if (b->blob_cons.active) {
      gfxConsumerUnregisterLocked(d, &b->blob_cons);
      changed = 1;
    }
    if (b->region) {
      if (b->is_mmap) munmap(b->region, b->bytes);
      else blobPoolPut(a, b->region, b->cap);
      b->region = NULL;
    }
  }
  if (changed) gfxConsumerSyncLocked(d);
  return list;
}
static void blobsDropRefsUnlocked(GfxBlob *list) {
  for (GfxBlob *b = list, *n; b; b = n) {
    n = b->next;
    for (uint32_t i = 0; i < b->npend_ops; i++) gfxLifeDrop(&b->pend_ops[i].pso->o);
    for (uint32_t i = 0; i < b->nused_psos; i++) gfxLifeDrop(&b->used_psos[i].pso->o);
    free(b->pend_ops); free(b->used_psos); free(b->waits); free(b->va_spans);
    free(b->ranges); free(b->written); free(b->activate); free(b->sync_tex); free(b->tm_use); free(b->tm_into); free(b->tm_act); free(b->tm_over); free(b->written_over); free(b->written_uav); free(b->uav_moves); free(b->drawn); free(b->raw_ops);
    if (xnrecOn()) xnrecStreamGone(&b->s);   // its root notes go with it
    free(b);
  }
}
static void allocDestroy(GfxObj *o) {
  GfxAlloc *a = (GfxAlloc *)o; GfxDevice *d = o->dev;
  gfxLock(d);
  GfxBlob *detached = blobsDetachLocked(a);
  gfxUnlock(d);
  blobsDropRefsUnlocked(detached);
  blobPoolDrain(a);
  for (GfxChunk *c = a->chunks, *n; c; c = n) {
    n = c->next;
    gfxLock(d); sealDrop(d, c); gfxUnlock(d);
    gfxVaFree(d, c->va, c->bytes);
    free(c);
  }
  free(a);
}
static HRESULT allocReset(void *t) {
  static const char W[] = "ID3D12CommandAllocator::Reset";
  GfxAlloc *a = t; GfxDevice *d = a->o.dev;
  HRESULT hr = S_OK;
  GfxBlob *detached = NULL;
  gfxLock(d);
  gfxReap(d);
  if (a->inflight) { gfxFault(d, "inline-write", W, "%u submissions from this allocator are still in flight", a->inflight); hr = E_FAIL; goto out; }
  if (a->open) { hr = gfxRefuse(d, E_FAIL, W, "a command list is recording into this allocator"); goto out; }
  for (GfxBlob *b = a->blobs; b; b = b->next) if (!guardBlob(d, b, W)) hr = E_FAIL;
  if (hr != S_OK) goto out;
  detached = blobsDetachLocked(a);
  a->epoch++;
  for (GfxChunk *c = a->chunks; c; c = c->next) {
    if (c->sealed) {
      MemErr e = memProtect(d->mem, c->va, c->sealed, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, NULL);
      if (e != MEM_OK) { gfxFault(d, "mem", W, "unseal: %s", memText(e)); hr = E_FAIL; goto out; }
      sealDrop(d, c);
    }
    if (d->inline_guard && c->used) memset((void *)(uintptr_t)c->va, GFX_POISON, c->used);
    c->used = 0;
  }
out:
  gfxUnlock(d);
  blobsDropRefsUnlocked(detached);
  return hr;
}
static const ID3D12CommandAllocatorVtbl avt = {GFX_VT_CHILD, allocReset};
HRESULT gfxCreateAlloc(void *This, UINT type, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateCommandAllocator";
  GfxDevice *d = This;
  if (!out) return S_FALSE;
  *out = NULL;
  if (type != 0 && type != 2 && type != 3) return gfxRefuse(d, E_NOTIMPL, W, "type %u", type);
  GfxAlloc *a = calloc(1, sizeof *a);
  if (!a) return E_OUTOFMEMORY;
  a->type = type; a->epoch = 1;
  gfxObjInit(&a->o, d, K_ALLOC, &avt, allocDestroy);
  return gfxObjOut(&a->o, id, out);
}

// list lifecycle
static void detach(GfxList *l) {       // stop recording into / referring to the allocator
  if (!l->a) return;
  if (l->open) {
    uint64_t al = l->o.dev->inline_guard ? sealAlign() : 256ull;
    for (uint32_t i = 0; i < l->ranges.n; i++) l->ranges.v[i].chunk->used = up(l->ranges.v[i].chunk->used, al);
    gfxLock(l->o.dev);
    l->a->open = NULL;
    if (l->open_cons.active) {
      gfxConsumerUnregisterLocked(l->o.dev, &l->open_cons);
      gfxConsumerSyncLocked(l->o.dev);
    }
    gfxUnlock(l->o.dev);
  } else if (l->blob) {
    // A closed command list reset or destroyed unsubmitted drops `l->blob` permanently.
    // Check `l->epoch == l->a->epoch` under gfxLock (allocReset may already have freed `l->blob`
    // via blobsFree) and unregister `blob_cons` immediately so abandoned lists cannot pin sweep.
    gfxLock(l->o.dev);
    if (l->epoch == l->a->epoch && l->blob->blob_cons.active) {
      gfxConsumerUnregisterLocked(l->o.dev, &l->blob->blob_cons);
      gfxConsumerSyncLocked(l->o.dev);
    }
    gfxUnlock(l->o.dev);
  }
  gfxLifeDrop(&l->a->o);
  l->a = NULL; l->blob = NULL; l->open = 0; l->cons_registered = 0;
}
static void markConsumer(GfxList *l) {
  if (l->cons_registered) return;
  GfxDevice *d = l->o.dev;
  gfxLock(d);
  gfxConsumerRegisterLocked(d, &l->open_cons, ++d->consumer_seq);
  gfxConsumerSyncLocked(d);
  gfxUnlock(d);
  l->cons_registered = 1;
}
static void bgGfxEnqueue(GfxDevice *dev, GfxPso *p, int is_rect);
static int utilityEnqueue(GfxDevice *dev, GfxPso *p, unsigned variant, int live, int front);
static void speculateGraphics(GfxDevice *dev, GfxPso *p) {
  if ((!p->async_eligible && !p->live_raster) || !utilityEnqueue(dev, p, 0, 1, 0)) bgGfxEnqueue(dev, p, 0);
}
static uint32_t bgPsoEnqueue(GfxDevice *dev, GfxPso **psos, uint32_t n);

static void releasePendOps(GfxList *l) {
  for (uint32_t i = 0; i < l->pend_ops.n; i++) gfxLifeDrop(&l->pend_ops.v[i].pso->o);
  l->pend_ops.n = 0;
}
static void releaseUsedPsos(GfxList *l) {
  for (uint32_t i = 0; i < l->used_psos.n; i++) gfxLifeDrop(&l->used_psos.v[i].pso->o);
  l->used_psos.n = 0;
  l->last_used_pso = NULL;
  l->last_used_rect = 0u;
}
static void recordUsedPso(GfxList *l, GfxPso *p, uint32_t is_rect) {
  if (!l || !p) return;
  uint32_t r = (is_rect && !p->rect) ? 1u : 0u;
  if (atomic_load_explicit(&p->first_use_ns[r], memory_order_relaxed) != 0u) return;
  if (p == l->last_used_pso && r == l->last_used_rect) return;
  l->last_used_pso = p;
  l->last_used_rect = r;
  for (uint32_t i = 0; i < l->used_psos.n; i++) {
    if (l->used_psos.v[i].pso == p && l->used_psos.v[i].is_rect == r) return;
  }
  gfxLifeAdd(&p->o);
  GFX_PUSH(l->used_psos, ((GfxUsedPso){p, r}));
}
static void listDestroy(GfxObj *o) {
  GfxList *l = (GfxList *)o;
  if (xnrecOn()) xnrecListReset(l);
  releasePendOps(l);
  releaseUsedPsos(l);
  detach(l);
  free(l->ops.v); free(l->passes.v); free(l->draws.v); free(l->disp.v); free(l->copies.v); free(l->clears.v); free(l->rects.v); free(l->barriers.v); free(l->bar_ranges.v);
  free(l->resolves.v); free(l->labels.v); free(l->rasters.v); free(l->binds.v); free(l->upload.v); free(l->build_as.v); free(l->copy_as.v); free(l->rt_geoms.v); free(l->written.v); free(l->written_uav.v); free(l->uav_moves.v); free(l->tm_act.v); free(l->tm_over.v); free(l->tm_seq.v); free(l->written_seq.v); free(l->written_told.v); free(l->drawn.v); free(l->activate.v); free(l->sync_tex.v); free(l->tm_use.v); free(l->tm_into.v); free(l->pend.v); free(l->pend_ops.v); free(l->used_psos.v); free(l->waits.v); free(l->va_spans.v);
  free(l->blocks.v); free(l->ranges.v); free(l);
}
static void stateReset(GfxList *l, GfxPso *pso) {
  l->pso = pso;
  l->quad_coverage = 15u;
  memset(l->root, 0, sizeof l->root);
  l->root[0].dirty = l->root[1].dirty = 1;
  l->views = l->samplers = NULL;
  l->has_vp = l->has_sc = 0; l->raster_dirty = 1;
  for (int i = 0; i < 4; i++) l->blend[i] = 1;
  l->bounds[0] = 0; l->bounds[1] = 1; l->stencil = 0; l->topo = 0; l->rate[0] = l->rate[1] = 1;
  memset(&l->ib, 0, sizeof l->ib); memset(l->vb, 0, sizeof l->vb); l->vb_table = 0; l->vb_pso = NULL;
  memset(l->rt, 0, sizeof l->rt); memset(&l->ds, 0, sizeof l->ds); l->nrt = 0;
}
static HRESULT start(GfxList *l, void *alloc, void *pso, const char *where) {
  GfxDevice *d = l->o.dev; GfxAlloc *a = gfxAs(alloc, K_ALLOC); GfxPso *p = gfxAs(pso, K_PSO);
  if (!a || a->o.dev != d || a->type != l->type) return gfxRefuse(d, E_INVALIDARG, where, "bad allocator");
  if (pso && !p) return gfxRefuse(d, E_INVALIDARG, where, "bad pipeline state");
  gfxLock(d);
  int busy = a->open != NULL;
  if (!busy) a->open = l;
  gfxUnlock(d);
  if (busy) return gfxRefuse(d, E_INVALIDARG, where, "another list is recording into this allocator");
  gfxLifeAdd(&a->o);
  releasePendOps(l);
  releaseUsedPsos(l);
  detach(l);
  if (xnrecOn()) xnrecListReset(l);    // a new recording, no root notes yet
  l->a = a; l->epoch = a->epoch; l->open = 1; l->cons_registered = 0; l->err = S_OK; l->pass = -1; l->uav_image_work = 0; l->has_indirect_va = 0; l->ndiscarded = 0; l->stored = l->gone_over = 0;
  l->ops.n = l->passes.n = l->draws.n = l->disp.n = l->copies.n = l->clears.n = l->rects.n = l->barriers.n = l->bar_ranges.n = l->labels.n = l->resolves.n = l->rasters.n = 0; l->query = l->query_drew = l->query_outer = l->query_inside = l->query_zero = 0; l->query_missed = 0; l->query_told = __atomic_load_n(&g_xn_queries_told, __ATOMIC_RELAXED) != 0u;
  l->binds.n = l->upload.n = l->build_as.n = l->copy_as.n = l->rt_geoms.n = l->written.n = l->activate.n = l->sync_tex.n = l->tm_use.n = l->tm_into.n = l->tm_act.n = l->tm_over.n = l->tm_seq.n = l->written_seq.n = l->written_told.n = l->written_uav.n = l->uav_moves.n = l->drawn.n = l->seq = l->pend.n = l->blocks.n = l->ranges.n = l->waits.n = l->va_spans.n = 0;
  stateReset(l, p);
  if (p && d->cfg.lazy_pso && !d->sync_pso && atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
    if (p->compute) bgPsoEnqueue(d, &p, 1);
    else speculateGraphics(d, p);
  }
  return S_OK;
}
static HRESULT listReset(void *t, void *alloc, void *pso) {
  GfxList *l = t;
  if (l->open) return gfxRefuse(l->o.dev, E_FAIL, LIST("Reset"), "command list is still open");
  return start(l, alloc, pso, LIST("Reset"));
}
static void clearState(void *t, void *pso) {
  GfxList *l = t;
  if (!rec(l, LIST("ClearState"))) return;
  if (pso && !gfxAs(pso, K_PSO)) { lerr(l, E_INVALIDARG, LIST("ClearState"), "bad pipeline state"); return; }
  l->pass = -1; l->ndiscarded = 0;
  stateReset(l, pso);
}
static UINT getType(void *t) { return ((GfxList *)t)->type; }

// The next op writes `area` of r.
static void wroteBy(GfxList *l, GfxResource *r, XnCohArea area, uint8_t uav) {
  if (r && r->tm_id) {
    for (uint32_t i = l->tm_into.n; i-- > 0;) if (l->tm_into.v[i] == r->tm_id) { l->tm_seq.v[i] = l->seq; return; }
    GFX_PUSH(l->tm_into, r->tm_id);
    GFX_PUSH(l->tm_seq, l->seq);
    return;
  }
  if (!r || !r->has_id) return;
  l->seq++;
  // For writes by address in this list: which of its draws come behind them. Joined areas would not say it.
  uint32_t k = l->drawn.n;
  while (k > 0 && (l->drawn.v[k - 1].what.tex != r->id || memcmp(&l->drawn.v[k - 1].what.area, &area, sizeof area))) k--;
  if (k) l->drawn.v[k - 1].op = l->ops.n, l->drawn.v[k - 1].uav = uav; else GFX_PUSH(l->drawn, ((GfxDrawn){{r->id, area}, l->ops.n, uav, r->va, r->va + r->bytes}));
  // What tmOver has handed over is marked at its place in the list. Joined with a later write it would be marked again behind the
  // list, over what was written there in between.
  for (uint32_t i = l->written.n; i-- > 0;) {
    GfxWrote *w = &l->written.v[i];
    if (w->tex != r->id || (l->written_uav.v[i] != 0) != (uav != 0)) continue;
    if (l->written_told.v[i] == l->written_seq.v[i] ? memcmp(&w->area, &area, sizeof area) != 0 : !gfx_area_join(&w->area, area)) continue;
    l->written_seq.v[i] = l->seq;
    l->written_uav.v[i] = uav;
    return;
  }
  GFX_PUSH(l->written, ((GfxWrote){r->id, area}));
  GFX_PUSH(l->written_seq, l->seq);
  GFX_PUSH(l->written_told, 0);
  GFX_PUSH(l->written_uav, uav);
}
static void wroteArea(GfxList *l, GfxResource *r, XnCohArea area) { wroteBy(l, r, area, 0); }
// `a` lies in `b`. No levels and slices: everything.
static int inArea(XnCohArea a, XnCohArea b) {
  return (!b.levels || (a.levels && !(a.levels & ~b.levels))) && (!b.slices || (a.slices && a.slice >= b.slice && gfx_slice_end(a) <= gfx_slice_end(b)));
}
// The levels of r go into the state in which shaders store, or leave it. Only textures with more than one can have a level that nobody names.
static void uavMove(GfxList *l, const GfxResource *r, XnCohArea area, uint8_t what) {
  if (!r || !r->has_id) return;
  if (what == GFX_UAV_OUT && gfxNotesOn())
    for (uint32_t i = 0; i < l->written.n; i++)
      if (l->written.v[i].tex == r->id && l->written_uav.v[i] && ((!area.levels && !area.slices) || r->td.levels * r->td.slices < 2 || !memcmp(&l->written.v[i].area, &area, sizeof area))) l->written_uav.v[i] = 2;
  const int one = r->td.levels * r->td.slices < 2;   // whatever the barrier calls it, it is everything
  for (uint32_t i = 0; what == GFX_UAV_OUT && i < l->drawn.n; i++) if (l->drawn.v[i].what.tex == r->id && (one || inArea(l->drawn.v[i].what.area, area))) l->drawn.v[i].uav = 0;
  if (one || !(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return;
  GFX_PUSH(l->uav_moves, ((GfxUavMove){r->id, (uint16_t)r->td.levels, (uint16_t)r->td.slices, area, what, l->stored, r->va, r->va + r->bytes, 0, 0}));
}
// An aliasing barrier, or what does its work: memory goes from `from` to `to`, each NULL if it is not said. A surface that loses it stays in its state, but
// a shader that stores behind this place stores somewhere else, until a barrier names the surface or gives it the memory back. Without an aliasing
// barrier the list cannot tell: a write by address over a surface in that state, and then a store into another image, counts as a store into the surface.
static void memoryGoes(GfxList *l, const GfxResource *from, const GfxResource *to) {
  const GfxUavMove m = {.tex = UINT32_MAX, .what = GFX_UAV_TAKEN, .stored = l->stored, .lo = to ? to->va : 0, .hi = to ? to->va + to->bytes : 0,
                        .from = from ? from->has_id ? from->id : UINT32_MAX - 1 : UINT32_MAX, .to = to && to->has_id ? to->id : UINT32_MAX};
  for (uint32_t i = 0; i < l->drawn.n; i++) {
    GfxDrawn *w = &l->drawn.v[i];
    if (w->uav == 2 && w->what.tex == m.to) w->uav = 1;
    else if (w->uav == 1 && gfx_uav_taken(&m, w->what.tex, w->lo, w->hi)) w->uav = 2;
  }
  if (l->uav_moves.n) GFX_PUSH(l->uav_moves, m);
}
// A draw or dispatch with p. Which image it stores into is not known here.
static void shaderStores(GfxList *l, const GfxPso *p) {
  if (!atomic_load_explicit(&p->stores_image, memory_order_acquire)) return;
  l->stored = l->ops.n + 1;
  for (uint32_t i = 0; i < l->drawn.n; i++) if (l->drawn.v[i].uav == 1) l->drawn.v[i].op = l->ops.n;
  if (l->gone_over != 1) return;
  l->gone_over = 0;   // looked at once for each time that tmOver hands something over
  for (uint32_t i = 0; i < l->written.n && !l->gone_over; i++) if (l->written_uav.v[i] == 1 && l->written_told.v[i] == l->written_seq.v[i]) l->gone_over = 2;
  if (l->gone_over) gfxNote(GFX_N_STORE_AFTER_OVER);
}
static XnCohArea oneArea(uint32_t level, uint32_t slice, uint32_t slices) { return (XnCohArea){level < 32 ? 1u << level : 0, slice, slices}; }
static void wroteSlot(GfxList *l, const GfxSlot *s) { wroteArea(l, s->res, oneArea(s->level, s->slice, s->slices)); }
// Somebody writes r, and nobody says which level and slice.
static void wroteSome(GfxList *l, GfxResource *r, int why) {
  if (r && r->has_id && r->td.levels * r->td.slices > 1) atomic_fetch_add_explicit(&gfx_whole_marks[why], 1, memory_order_relaxed);
  wroteBy(l, r, (XnCohArea){0}, why == GFX_WHOLE_BARRIER);
}
// A barrier announces shader stores into subresource `sub`, or all. What the shaders really store is reported again when the ticket ends.
static void wroteSub(GfxList *l, GfxResource *r, uint32_t sub) {
  if (sub == D3D12_REQ_SUBRESOURCE_ALL || !r->td.levels || !r->td.slices) wroteSome(l, r, GFX_WHOLE_BARRIER);
  else wroteBy(l, r, oneArea(sub % r->td.levels, sub / r->td.levels % r->td.slices, 1), 1);
}
static XnCohArea subArea(const GfxResource *r, uint32_t sub) {
  return sub == D3D12_REQ_SUBRESOURCE_ALL || !r->td.levels || !r->td.slices ? (XnCohArea){0} : oneArea(sub % r->td.levels, sub / r->td.levels % r->td.slices, 1);
}
// COMMON lets a texture with simultaneous access into any state without a word.
enum { SIMULTANEOUS_ACCESS = 0x20 };   // D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS
static uint8_t leftUav(const GfxResource *r, uint32_t after) { return !after && r->desc.Flags & SIMULTANEOUS_ACCESS ? GFX_UAV_UNKNOWN : GFX_UAV_OUT; }
static void stores(GfxList *l, GfxResource *r, uint32_t sub) {
  if (r) uavMove(l, r, subArea(r, sub), GFX_UAV_INTO);
  wroteSub(l, r, sub);
}
// The next op copies into r. If it lies over a surface that was written in this list since the last copy into r,
// the surface has to be marked and its bytes brought home first: the copy is the newer one of the two, and marks that come only
// behind the list would say the opposite. execute cuts the list here. The memory is r's from here on: a shader that stores behind this place
// stores somewhere else, unless a barrier names the surface again, so the surface is not marked again behind the list. A shader that does store
// into the surface there, without such a barrier, is not noticed: the list cannot tell it from a store into another image.
static void tmOver(GfxList *l, const GfxResource *r, uint32_t barrier) {
  const XnTmOps *tm = l->o.dev->tm;
  if (!tm || !r || !r->tm_id) return;
  uint32_t seen = 0;
  int hit = 0;
  for (uint32_t i = l->tm_into.n; i-- > 0;) if (l->tm_into.v[i] == r->tm_id) { seen = l->tm_seq.v[i]; break; }
  for (uint32_t i = 0; i < l->written.n; i++) {
    if (l->written_seq.v[i] <= seen || !tm->over(tm->g, l->written.v[i].tex, r->tm_id)) continue;
    GFX_PUSH(l->tm_over, ((GfxTmOver){l->ops.n, r->tm_id, l->written_seq.v[i] > l->written_told.v[i] ? l->written.v[i] : (GfxWrote){.tex = UINT32_MAX}, barrier, l->written_uav.v[i] != 0, l->stored != 0}));
    l->written_told.v[i] = l->written_seq.v[i];
    hit = 1;
    if (l->written_uav.v[i] == 1 && !l->gone_over && gfxNotesOn()) l->gone_over = 1;
  }
  if (hit && !barrier) memoryGoes(l, NULL, r);
}
static int isDiscarded(const GfxList *l, const GfxResource *r) {
  if (!r) return 0;
  for (uint32_t i = 0; i < l->ndiscarded; i++)
    if (l->discarded[i].res == r && l->discarded[i].serial == r->serial) return 1;
  return 0;
}
static void undiscard(GfxList *l, const GfxResource *r) {
  if (!r) return;
  for (uint32_t i = 0; i < l->ndiscarded; i++) {
    if (l->discarded[i].res == r && l->discarded[i].serial == r->serial) {
      l->discarded[i] = l->discarded[--l->ndiscarded];
      return;
    }
  }
}
static void markDiscarded(GfxList *l, GfxResource *r) {
  if (!r || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || isDiscarded(l, r)) return;
  if (l->ndiscarded < GFX_MAX_DISCARD)
    l->discarded[l->ndiscarded++] = (GfxDiscardEntry){r, r->serial};
}

// passes
#define OP(l, k, i) GFX_PUSH((l)->ops, (ExecOp){(k), (i)})
static ExecTarget target(const GfxSlot *s, ExecHandle h) {
  return (ExecTarget){.texture = h, .level = (uint16_t)s->tlevel, .slice = (uint16_t)s->tslice, .load = EXEC_LOAD};
}
static int sameView(const GfxSlot *a, const GfxSlot *b) {
  return a->res && a->h == b->h && a->hs == b->hs && a->tlevel == b->tlevel && a->tslice == b->tslice && a->slices == b->slices;
}
static void shape(ExecPass *p, const GfxSlot *s) {
  uint32_t w = gfxMip((uint32_t)s->res->desc.Width, s->level), h = gfxMip(s->res->desc.Height, s->level);
  if (!p->width || w < p->width) p->width = w;
  if (!p->height || h < p->height) p->height = h;
  if (!p->layers || s->slices < p->layers) p->layers = s->slices;
}
static void foldDepth(ExecPass *p, const Pending *c) {
  if (c->flags & 1) { p->depth.load = EXEC_CLEAR; p->depth.clear[0] = c->c[0]; }
  if (c->flags & 2 && p->stencil.texture) { p->stencil.load = EXEC_CLEAR; p->stencil.clear[0] = c->c[1]; }
}
static void flushClears(GfxList *l) {  // clears nothing folded: one clear-only pass per view
  for (uint32_t i = 0; i < l->pend.n; i++) {
    Pending *c = &l->pend.v[i];
    ExecPass p; memset(&p, 0, sizeof p);
    int disc = isDiscarded(l, c->s.res);
    if (c->s.kind == SLOT_DSV) {
      p.depth = target(&c->s, c->s.h);
      if (disc && !(c->s.flags & 1)) p.depth.load = EXEC_DISCARD;
      if (c->s.hs) {
        p.stencil = target(&c->s, c->s.hs);
        if (disc && !(c->s.flags & 2)) p.stencil.load = EXEC_DISCARD;
      }
      foldDepth(&p, c);
    } else { p.color[0] = target(&c->s, c->s.h); p.color[0].load = EXEC_CLEAR; memcpy(p.color[0].clear, c->c, 16); }
    undiscard(l, c->s.res);
    shape(&p, &c->s);
    p.first_draw = l->draws.n;
    GFX_PUSH(l->passes, p); OP(l, EXEC_OP_PASS, l->passes.n - 1);
  }
  l->pend.n = 0;
}
static void settle(GfxList *l) { l->pass = -1; flushClears(l); }

static int skipMismatchedDsv(const GfxList *l) {
  if (!l->ds.res || !l->pso || l->pso->dsv != 0) return 0;
  uint32_t dw = gfxMip((uint32_t)l->ds.res->desc.Width, l->ds.level), dh = gfxMip(l->ds.res->desc.Height, l->ds.level);
  for (uint32_t i = 0; i < l->nrt; i++) if (l->rt[i].res) {
    uint32_t rw = gfxMip((uint32_t)l->rt[i].res->desc.Width, l->rt[i].level), rh = gfxMip(l->rt[i].res->desc.Height, l->rt[i].level);
    if (rw != dw || rh != dh) return 1;
  }
  return 0;
}
// Counter a25s of xn_hunt.h: the open pass has no targets and is as large as its first draw's scissor; this draw's reaches further and is cut.
static void huntSmallPass(const GfxList *l) {
  const ExecPass *p = &l->passes.v[l->pass];
  for (uint32_t i = 0; i < 8; i++) if (p->color[i].texture) return;
  if (p->depth.texture || p->stencil.texture) return;
  if ((int64_t)l->sc.right > (int64_t)p->width || (int64_t)l->sc.bottom > (int64_t)p->height)
    xnHuntCase(XN_HUNT_A25S, (uint64_t)p->width << 32 | p->height, (uint64_t)(uint32_t)l->sc.right << 32 | (uint32_t)l->sc.bottom);
}
static void openPass(GfxList *l) {
  ExecPass p; memset(&p, 0, sizeof p);
  uint32_t n = 0;
  int skip_ds = skipMismatchedDsv(l);
  for (uint32_t i = 0; i < l->nrt; i++) if (l->rt[i].res) {
    p.color[i] = target(&l->rt[i], l->rt[i].h);
    if (isDiscarded(l, l->rt[i].res)) p.color[i].load = EXEC_DISCARD;
    shape(&p, &l->rt[i]); wroteSlot(l, &l->rt[i]);
  }
  if (l->ds.res && !skip_ds) {
    int ds_disc = isDiscarded(l, l->ds.res);
    p.depth = target(&l->ds, l->ds.h); p.depth.read_only = l->ds.flags & 1;
    if (ds_disc && !p.depth.read_only) p.depth.load = EXEC_DISCARD;
    if (l->ds.hs) {
      p.stencil = target(&l->ds, l->ds.hs); p.stencil.read_only = l->ds.flags >> 1 & 1;
      if (ds_disc && !p.stencil.read_only) p.stencil.load = EXEC_DISCARD;
    }
    shape(&p, &l->ds);
    if ((l->ds.flags & 1) == 0 || (l->ds.hs && !(l->ds.flags & 2))) wroteSlot(l, &l->ds);
  }
  for (uint32_t i = 0; i < l->nrt; i++) if (l->rt[i].res) undiscard(l, l->rt[i].res);
  if (l->ds.res && !skip_ds) undiscard(l, l->ds.res);
  for (uint32_t i = 0; i < l->pend.n; i++) {   // fold matching clears into load actions
    Pending c = l->pend.v[i]; int hit = 0;
    if (c.s.kind == SLOT_DSV) {
      // A read-only plane cannot take a clear load action.
      if (!skip_ds && sameView(&l->ds, &c.s) && !((l->ds.flags & c.flags))) { foldDepth(&p, &c); hit = 1; }
    } else for (uint32_t k = 0; k < l->nrt; k++) if (sameView(&l->rt[k], &c.s)) { p.color[k].load = EXEC_CLEAR; memcpy(p.color[k].clear, c.c, 16); hit = 1; }
    if (!hit) l->pend.v[n++] = c;
  }
  l->pend.n = n;
  flushClears(l);
  if (!p.width) {                               // no attachments: the pass covers the scissor
    p.width = l->sc.right > 0 ? (uint32_t)l->sc.right : 1; p.height = l->sc.bottom > 0 ? (uint32_t)l->sc.bottom : 1; p.layers = 1;
  }
  p.first_draw = l->draws.n;
  GFX_PUSH(l->passes, p); OP(l, EXEC_OP_PASS, l->passes.n - 1);
  l->pass = (int)l->passes.n - 1;
}

// root arguments
static uint32_t upload(GfxList *l, const uint32_t *w, uint32_t n) {
  while (l->upload.n & 3) GFX_PUSH(l->upload, 0);
  uint32_t at = l->upload.n * 4;
  for (uint32_t i = 0; i < n; i++) GFX_PUSH(l->upload, w[i]);
  return at;
}
static void evalBindWords(GfxList *l, const GfxBindMap *m, const Root *r, uint32_t w[GFX_MAX_USER]) {
  for (uint32_t i = 0; i < m->n; i++) {
    GfxBindWord b = m->w[i];
    switch (b.src) {
      case GFX_SRC_CONST: w[i] = r->consts[b.param][b.index]; break;
      case GFX_SRC_VA_LO: case GFX_SRC_TABLE: w[i] = (uint32_t)r->va[b.param]; break;
      case GFX_SRC_VA_HI: w[i] = (uint32_t)(r->va[b.param] >> 32); break;
      case GFX_SRC_VIEW_HI: w[i] = l->views ? (uint32_t)(l->views->va & 0xFFFFFFFFu) : 0; break;
      case GFX_SRC_SAMPLER_HI: w[i] = l->samplers ? (uint32_t)(l->samplers->va & 0xFFFFFFFFu) : 0; break;
      case GFX_SRC_VB_LO: w[i] = (uint32_t)l->vb_table; break;
      case GFX_SRC_VB_HI: w[i] = (uint32_t)(l->vb_table >> 32); break;
      default: w[i] = 0;
    }
  }
}
static ExecStageData stageData(GfxList *l, const GfxBindMap *m, const Root *r, int spilled) {
  uint32_t w[GFX_MAX_USER];
  if (!m->n) return (ExecStageData){0, 0};
  if (spilled && l->pso->spill_map.n > 16u) {
    uint32_t sw[GFX_MAX_USER];
    memset(sw, 0, sizeof sw);
    evalBindWords(l, &l->pso->spill_map, r, sw);
    uint32_t nspill = l->pso->spill_map.n - 16u;
    uint32_t sbytes = (nspill * 4u + 15u) & ~15u;
    uint8_t *q = inlineAlloc(l, sbytes, "Dispatch");
    uint64_t spill_va = 0;
    if (q) {
      memcpy(q, sw + 16, nspill * 4u);
      if (sbytes > nspill * 4u) memset(q + nspill * 4u, 0, sbytes - nspill * 4u);
      inlineCommit(l, q, sbytes);
      spill_va = (uintptr_t)q;
      if (xnrecOn()) xnrecListNote(l, XNREC_DE_RANGE, XNREC_DR_SPILL, spill_va, sbytes);
    }
    memset(w, 0, sizeof w);
    w[0] = (uint32_t)spill_va;
    if (m->n >= 2u) w[1] = (uint32_t)(spill_va >> 32);
    for (uint32_t i = 2u; i < m->n && i < l->pso->spill_map.n; i++) w[i] = sw[i];
    return (ExecStageData){upload(l, w, m->n), m->n};
  }
  evalBindWords(l, m, r, w);
  return (ExecStageData){upload(l, w, m->n), m->n};
}
_Static_assert(XNREC_BUFUAV_W4 == XN_DESC_BUFUAV_W4, "the recorder's UAV tag is gfx's");
// Recording only: the raw addresses a new bind hands the shaders. Root CBV/SRV/UAV words carry a VA
// with no size (UNBOUNDED); vertex buffer views have one.
static void recNoteMap(GfxList *l, const GfxBindMap *m, const Root *r) {
  for (uint32_t i = 0; i < m->n; i++) {
    const GfxBindWord w = m->w[i];
    if (w.src != GFX_SRC_VA_LO || !r->rs || w.param >= r->rs->nparams || !r->va[w.param]) continue;
    xnrecListNote(l, XNREC_DE_ROOT, r->rs->p[w.param].type, r->va[w.param], 0);
  }
}
static void recNoteBind(GfxList *l, const Root *r, int compute) {
  const GfxPso *p = l->pso;
  if (!p) return;
  xnrecListPso(l, p);                    // the shaders this bind's draws or dispatches run
  if (compute) {
    recNoteMap(l, &p->map[2], r);
    if (p->spill_compute) recNoteMap(l, &p->spill_map, r);
    return;
  }
  recNoteMap(l, &p->map[0], r);
  recNoteMap(l, &p->map[1], r);
  for (uint32_t i = 0; i < p->nel; i++) {
    const D3D12_VERTEX_BUFFER_VIEW *v = &l->vb[p->el[i].slot];
    if (v->BufferLocation && v->SizeInBytes) xnrecListNote(l, XNREC_DE_RANGE, XNREC_DR_VB, v->BufferLocation, v->SizeInBytes);
  }
}
static uint32_t bind(GfxList *l, int compute) {
  Root *r = &l->root[compute];
  if (!r->dirty) return r->bind;
  if (xnrecOn()) recNoteBind(l, r, compute);
  ExecBind b; memset(&b, 0, sizeof b);
  if (compute) b.compute = stageData(l, &l->pso->map[2], r, l->pso->spill_compute);
  else { b.geometry = stageData(l, &l->pso->map[0], r, 0); b.pixel = stageData(l, &l->pso->map[1], r, 0); }
  if (l->views) { b.view_heap = l->views->va; b.nviews = l->views->desc.NumDescriptors; }
  if (l->samplers) { b.sampler_heap = l->samplers->va; b.nsamplers = l->samplers->desc.NumDescriptors; }
  GFX_PUSH(l->binds, b);
  r->dirty = 0;
  return r->bind = l->binds.n - 1;
}

// draw / dispatch
static void noteFmtMismatch(int is_dsv, uint32_t slot, uint32_t have, uint32_t want) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static struct { int is_dsv; uint32_t slot, have, want; uint64_t count; } h[16];
  static uint32_t nh = 0;
  pthread_mutex_lock(&mu);
  uint32_t i = 0;
  for (; i < nh; i++) {
    if (h[i].is_dsv == is_dsv && h[i].slot == slot && h[i].have == have && h[i].want == want) {
      h[i].count++;
      break;
    }
  }
  if (i == nh && nh < 16u) {
    h[nh].is_dsv = is_dsv; h[nh].slot = slot; h[nh].have = have; h[nh].want = want; h[nh].count = 1;
    nh++;
    fprintf(stderr, "[FMT_MISMATCH #%u] %s slot=%u bound=%u pso_expects=%u (skipping draw)\n",
            nh, is_dsv ? "DSV" : "RTV", slot, have, want);
  }
  pthread_mutex_unlock(&mu);
}
static GfxPso *readyDraw(GfxList *l, int mesh, const char *W) {
  GfxPso *p = l->pso;
  if (l->type != D3D12_COMMAND_LIST_TYPE_DIRECT) { lerr(l, E_INVALIDARG, W, "draw on a non-direct list"); return 0; }
  if (!p || p->compute) { lerr(l, E_INVALIDARG, W, "no graphics pipeline bound"); return 0; }
  if (p->dropped || xnAlarmPlant("draw")) {
    atomic_fetch_add_explicit(&l->o.dev->drop_as_draw, 1, memory_order_relaxed);
    gfxDrawLeftOut(p, "draw, its amplification shader is not supported", 1);
    return 0;
  }
  if (p->mesh != mesh) { lerr(l, E_INVALIDARG, W, mesh ? "pipeline has no mesh shader" : "pipeline is a mesh pipeline"); return 0; }
  if (p->rs != l->root[0].rs) { lerr(l, E_INVALIDARG, W, "graphics root signature does not match the pipeline"); return 0; }
  if (!l->has_vp || !l->has_sc) { lerr(l, E_INVALIDARG, W, "no viewport or scissor set"); return 0; }
  if (!mesh) {
    static const uint8_t kind[6] = {0, 1, 2, 2, 3, 3};
    uint8_t k = (l->topo == 17 || l->topo == 19) ? 3 : l->topo < 6 ? kind[l->topo] : 0;
    if (!l->topo || k != p->topo) { lerr(l, E_INVALIDARG, W, "topology %u does not match pipeline topology type %u", l->topo, p->topo); return 0; }
  }
  uint32_t mismatch = 8;
  for (uint32_t i = 0; i < 8; i++) {
    uint32_t have = i < l->nrt && l->rt[i].res ? l->rt[i].format : 0, want = i < p->nrt ? p->rtv[i] : 0;
    if (have != want && l->o.dev->cfg.lazy_pso) {
      mismatch = i;
    } else if (have != want) {
      lerr(l, E_INVALIDARG, W, "render target %u is format %u, pipeline expects %u", i, have, want);
      return 0;
    }
    if (have && l->rt[i].res->desc.SampleDesc.Count != p->samples) { lerr(l, E_INVALIDARG, W, "render target %u sample count", i); return 0; }
  }
  uint32_t have = l->ds.res ? l->ds.format : 0;
  if (have != p->dsv) {
    if (l->o.dev->cfg.lazy_pso) {
      atomic_fetch_add_explicit(&l->o.dev->drop_fmt_draw, 1, memory_order_relaxed);
      gfxDrawLeftOut(p, "draw, depth format differs from the pipeline", 1);
      noteFmtMismatch(1, 0, have, p->dsv);
      return 0;
    }
    lerr(l, E_INVALIDARG, W, "depth target is format %u, pipeline expects %u", have, p->dsv);
    return 0;
  }
  if (l->ds.res && l->ds.res->desc.SampleDesc.Count != p->samples) { lerr(l, E_INVALIDARG, W, "depth target sample count"); return 0; }
  if ((p->depth_write && l->ds.flags & 1) || (p->stencil_write && l->ds.flags & 2)) { lerr(l, E_INVALIDARG, W, "pipeline writes a read-only depth/stencil view"); return 0; }
  if (mismatch < 8) {
    uint32_t formats[8] = {0};
    for (uint32_t i = 0; i < l->nrt && i < 8; ++i)
      if (l->rt[i].res) formats[i] = l->rt[i].format;
    GfxPso *v = gfxPsoForTargets(p, formats);
    if (!v) {
      atomic_fetch_add_explicit(&l->o.dev->drop_fmt_draw, 1, memory_order_relaxed);
      gfxDrawLeftOut(p, "draw, colour format differs from the pipeline", 1);
      noteFmtMismatch(0, mismatch, formats[mismatch], p->rtv[mismatch]);
    }
    return v;
  }
  return p;
}
static void vertexTable(GfxList *l, const char *W) {
  GfxPso *p = l->pso;
  if (!p->nel || l->vb_pso == p) return;
  uint32_t t[GFX_MAX_ELEMENTS][4];
  for (uint32_t i = 0; i < p->nel; i++) {
    const GfxElement *e = &p->el[i]; const D3D12_VERTEX_BUFFER_VIEW *v = &l->vb[e->slot];
    memset(t[i], 0, 16);
    xnAlarmLooked(XN_ALARM_EMPTY_BINDING, 1);
    if (!v->BufferLocation || v->SizeInBytes <= e->offset) {   // unbound stream: null V#
      if (v->BufferLocation) xnAlarmBad(XN_ALARM_EMPTY_BINDING, "vertex buffer ends before the element starts: zeros", 1, "pipeline %p slot %u, %u bytes, offset %u", (void *)p, e->slot, v->SizeInBytes, e->offset);
      continue;
    }
    uint32_t left = v->SizeInBytes - e->offset, n = v->StrideInBytes ? left / v->StrideInBytes + (left % v->StrideInBytes ? 1 : 0) : left;
    if (!gfxBufferWords(t[i], v->BufferLocation + e->offset, v->StrideInBytes, n, e->format, 0, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)) {
      lerr(l, E_INVALIDARG, W, "vertex buffer %u cannot be encoded", e->slot); return; }
  }
  uint8_t *q = inlineAlloc(l, p->nel * 16, W);
  if (!q) return;
  memcpy(q, t, p->nel * 16); inlineCommit(l, q, p->nel * 16);
  l->vb_table = (uintptr_t)q; l->vb_pso = p; l->root[0].dirty = 1;
}
static uint32_t raster(GfxList *l, int mesh) {
  ExecRaster r; memset(&r, 0, sizeof r);
  const D3D12_RASTERIZER_DESC *q = &l->pso->rast;
  memcpy(r.viewport, &l->vp, 24); memcpy(r.scissor, &l->sc, 16);
  r.depth_bias = l->pso->bias; r.depth_bias_slope = q->SlopeScaledDepthBias; r.depth_bias_clamp = q->DepthBiasClamp;
  memcpy(r.blend, l->blend, 16);
  if (l->pso->depth_bounds_enable) memcpy(r.depth_bounds, l->bounds, 8);
  else { r.depth_bounds[0] = 0.0f; r.depth_bounds[1] = 1.0f; }
  r.stencil_ref_front = r.stencil_ref_back = l->stencil;
  r.cull = (uint8_t)(q->CullMode - 1); r.front_ccw = q->FrontCounterClockwise != 0; r.depth_clip = q->DepthClipEnable != 0;
  r.topology = mesh ? (l->pso->wide ? EXEC_TOPO_WIDE_LIST : 4u) : (uint8_t)l->topo;             // D3D12 primitive topology: 1..5, 17 (rectlist)
  if (!mesh && l->pso->wide) r.topology = r.topology == 4u ? EXEC_TOPO_WIDE_LIST : r.topology == 5u ? EXEC_TOPO_WIDE_STRIP : r.topology;
  memcpy(r.shading_rate, l->rate, 4);
  if (!l->rasters.n || memcmp(&l->rasters.v[l->rasters.n - 1], &r, sizeof r)) GFX_PUSH(l->rasters, r);
  return l->rasters.n - 1;
}
// PresentX uses two separate RGBA8 planes (scene and UI) without a depth test.
// Protect display formats ONLY when not depth-tested (gfxPsoIsProtectedDisplayRt):
// 3D scene geometry with dsv != 0 && depth_enable != 0 skips asynchronously instead of freezing.
static int liveRasterDraw(const GfxPso *p, const ExecDraw *draw) {
  if (!p->live_raster || draw->query ||
      (!p->live_raster_uav && atomic_load_explicit(&p->stores_image, memory_order_acquire))) return 0;
  if (gfxPsoIsProtectedDisplayRt(p)) return 0;
  return xnProf3dFrame() != 0;
}
// Stippled 3D depth-tested draws (OMSetSampleMaskX LOD fade/dither) skip asynchronously
// under live_pso_budget even if static raster analysis was conservative on the base PSO;
// 2D UI (dsv == 0), depth-disabled init (!depth_enable), queries and frame 0 stay strict.
static int liveStippleDraw(const GfxDevice *dev, const GfxPso *p, const ExecDraw *draw, int masked) {
  if (!masked || !dev->live_pso_budget || dev->live_class_vodka) return 0;
  if (!p->dsv || !p->depth_enable || draw->query) return 0;
  if (dev->kept_draws >= 2 && !p->nrt && p->dsv == 55u) return 0;   // shadow maps: GfxDevice.kept_draws
  if (gfxPsoIsProtectedDisplayRt(p)) return 0;
  return xnProf3dFrame() != 0;
}
// One triangle over the whole picture, made from the corner number alone, that paints colour and leaves the depth as it is.
static int keptTriangle(const GfxDevice *dev, const GfxPso *p, const ExecDraw *d) {
  return dev->kept_draws && !p->mesh && !p->nel && p->nrt && !p->depth_write && d->count[0] == 3u && d->instances == 1u;
}

static void pendingDraw(GfxList *l, GfxPso *p, ExecDraw d, int mesh, int is_rect, unsigned kind) {
  if (l->pass >= 0 && l->ds.res && (l->passes.v[l->pass].depth.texture == 0) != skipMismatchedDsv(l)) l->pass = -1;
  if (l->pass < 0) openPass(l);
  d.pipeline = 0;
  d.raster = raster(l, mesh);
  d.bind = bind(l, 0);
  if (atomic_load_explicit(&p->stores_image, memory_order_acquire)) l->ndiscarded = 0;
  GFX_PUSH(l->draws, d);
  l->passes.v[l->pass].draws++;
  gfxLifeAdd(&p->o);
  GFX_PUSH(l->pend_ops, ((GfxPendOp){kind, l->draws.n - 1, (uint32_t)is_rect, p}));
}

// Which draws the game counts pixels for: the first 48 per process, by shader.
static void queryDrawNote(GfxDevice *dev, const GfxPso *p, const ExecDraw *d, uint32_t nrt) {
  atomic_fetch_add_explicit(&dev->query_draws, 1, memory_order_relaxed);
  if (atomic_load_explicit(&dev->query_logged, memory_order_relaxed) >= 48u ||
      atomic_fetch_add_explicit(&dev->query_logged, 1, memory_order_relaxed) >= 48u) return;
  const uint64_t *h = p->lazy ? p->lazy->desc.guest_hash : NULL;
  fprintf(stderr, "[QUERY_DRAW] f3d=%llu slot=%u vs=%016llx ps=%016llx nrt=%u dsv=%u depth_test=%u dw=%u count=%u inst=%u flags=%x\n",
          (unsigned long long)xnProf3dFrame(), d->query - 1u, h ? (unsigned long long)h[0] : 0ull, h ? (unsigned long long)h[1] : 0ull,
          nrt, p->dsv, p->depth_enable, p->depth_write, d->count[0], d->instances, d->flags);
}
uint32_t g_xn_mask_first = 1; // "set MASK_FIRST 0/1": gfx_pso.c buildMaskFirst; does something only with XNATIVE_MASK_FIRST=1
uint32_t g_xn_full_masks;   // test only: "set FULL_MASKS 1" ignores the fade masks, every pixel is drawn; 2 only for shaders that write images (the ground)
uint32_t g_xn_draw_list;   // control switch DRAW_LIST, measuring only: 1 = every draw recorded gets a [DRAW] line
static void drawListLog(const GfxList *l, GfxPso *p, const ExecDraw *d, int mesh, const char *W) {
  const uint64_t *h = p->lazy ? p->lazy->desc.guest_hash : NULL;
  fprintf(stderr, "[DRAW] f3d=%llu %llx.%u %s vs=%016llx ps=%016llx nrt=%u rt0=%u dsv=%u dw=%u n=%u,%u,%u inst=%u ib=%llx first=%u base=%u\n", (unsigned long long)xnProf3dFrame(),
          (unsigned long long)(uintptr_t)l, l->pass, mesh ? "mesh" : strstr(W, "Indirect") ? "ind" : "vert", h ? (unsigned long long)h[0] : 0ull, h ? (unsigned long long)h[1] : 0ull, p->nrt,
          (unsigned)p->rtv[0], p->dsv, p->depth_write, d->count[0], d->count[1], d->count[2], d->instances, (unsigned long long)d->index_va, d->first, d->base_vertex);
}
static void draw(GfxList *l, ExecDraw d, int mesh, const char *W) {
  // Root bindings, vertex layout and raster state are identical. Only
  // the pipeline handle, reflection and submission pins use the variant.
  GfxPso *p = readyDraw(l, mesh, W);
  if (!p) return;
  const uint32_t look = __atomic_load_n(&g_xn_draw_list, __ATOMIC_RELAXED);
  if (__builtin_expect(look == 1u, 0)) drawListLog(l, p, &d, mesh, W);
  markConsumer(l);
  vertexTable(l, W);
  if (l->err != S_OK) return;
  int is_rect = (!mesh && l->topo == 17u);
  GfxDevice *dev = l->o.dev;
  if (l->query) { d.query = l->query; l->query_drew++; queryDrawNote(dev, p, &d, l->nrt); }
  else if (l->query_outer) { atomic_fetch_add_explicit(&dev->query_bad, 1, memory_order_relaxed); l->query_missed = 1; }   // the outer slot cannot count a second run of draws
  int rect_slot = is_rect && !p->rect;
  int need_compile = !gfxPsoReady(p, is_rect);
  // The early omit is only for a disabled live budget. In live mode even a cold draw is recorded for submission.
  int protected_draw = p->async_eligible &&
      (p->lazy->hinted || p->lazy->prewarm || p->lazy->protect_depth);
  int masked = l->quad_coverage != 15u;
  const uint32_t whole = __atomic_load_n(&g_xn_full_masks, __ATOMIC_RELAXED);
  if (__builtin_expect(masked && whole, 0) && (whole == 1u || atomic_load_explicit(&p->stores_image, memory_order_acquire))) masked = 0;
  // Correct picture first: a draw is left out only with skip_unready_draws. Otherwise it stays pending and submission waits.
  int live = dev->skip_unready_draws && (liveRasterDraw(p, &d) || liveStippleDraw(dev, p, &d, masked));
  const int kept = keptTriangle(dev, p, &d);
  if (live && kept) { live = 0; atomic_store_explicit(&p->kept, 1, memory_order_relaxed); }
  if (live) d.flags |= EXEC_DRAW_LIVE;
  if (dev->skip_unready_draws && !dev->live_pso_budget && p->async_eligible && !d.query && !protected_draw && !kept) {
    unsigned index = is_rect || p->rect;
    if (masked) d.pipeline = atomic_load_explicit(&p->stippled[index], memory_order_acquire);
    unsigned variant = masked ? VARIANT_STIPPLE | index : (unsigned)rect_slot;
    if (masked && (atomic_load_explicit(&p->lazy->stipple_failed, memory_order_acquire) & (1u << index))) {
      lerr(l, E_FAIL, W, "async stipple pipeline unavailable"); return;
    }
    if (masked ? !d.pipeline : need_compile) {
      // If the queue is full, retry on the next recording. In particular,
      // never let backpressure turn into a synchronous stipple compile.
      (void)utilityEnqueue(dev, p, variant, 1, 0);
      // Publication may race the handoff. Stipple workers publish the base first.
      if (masked) d.pipeline = atomic_load_explicit(&p->stippled[index], memory_order_acquire);
      need_compile = !gfxPsoReady(p, is_rect);
      if (need_compile || (masked && !d.pipeline)) {
        atomic_fetch_add_explicit(&dev->async_pso_skipped, 1, memory_order_relaxed);
        gfxDrawLeftOut(p, "draw, pipeline not ready while recording", 1);
        if (masked) atomic_fetch_add_explicit(&dev->async_stipple_skipped, 1, memory_order_relaxed);
        if (p->depth_write) atomic_fetch_add_explicit(&dev->async_depth_write_skipped, 1, memory_order_relaxed);
        return;
      }
    }
  }
  recordUsedPso(l, p, (uint32_t)is_rect);
  if (__builtin_expect(masked || g_xnAlarmPlant, 0)) {   // shader_bridge.c takes the early test away from the masked version
    const int plant = xnAlarmPlant("mask");
    if (masked) xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
    if ((masked && p->early_writer) || plant)
      xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, plant ? "draw: depth test first is lost, planted" : "draw: partly masked, writes memory, depth test first is lost", 1, "pixel %016llx, mask %x",
                 p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[1] : 0ull, l->quad_coverage);
  }
  shaderStores(l, p);
  if (masked) d.flags |= (15u ^ l->quad_coverage) << EXEC_DRAW_DISABLED_SHIFT;
  if (live || (masked && dev->live_pso_budget)) {
    unsigned variant = masked ? VARIANT_STIPPLE | (is_rect || p->rect) : (unsigned)rect_slot;
    if (!gfxVariantReady(p, variant)) {
      // A cold companion owns a separate utility bit. It builds the exact
      // base/rect first. Never join the compiler's lazy mutex on this path.
      (void)gfxQueueLiveVariant(dev, p, variant);
      if (live) gfxLiveEncounter(dev, p, variant);
      unsigned kind = (live ? GFX_PENDING_LIVE : 0) | (masked ? GFX_PENDING_STIPPLE : 0);
      pendingDraw(l, p, d, mesh, is_rect, kind);
      return;
    }
    d.pipeline = gfxVariantHandle(p, variant);
    if (masked && !d.pipeline) { lerr(l, E_FAIL, W, "stipple pipeline unavailable"); return; }
  } else if (masked) {
    if (!d.pipeline && (!gfxPsoHandle(dev, p, is_rect, W) ||
                        !(d.pipeline = gfxPsoStipple(dev, p, is_rect)))) {
      lerr(l, E_FAIL, W, "stipple pipeline unavailable"); return;
    }
  }
  if (!d.pipeline && need_compile && l->o.dev->cfg.lazy_pso && !l->o.dev->sync_pso) {
    bgGfxEnqueue(l->o.dev, p, is_rect);
    int ready_now = gfxPsoReady(p, is_rect);
    if (!ready_now) {
      pendingDraw(l, p, d, mesh, is_rect, 0);
      return;
    }
  }
  ExecHandle ph = d.pipeline ? d.pipeline : gfxPsoHandle(l->o.dev, p, is_rect, W);
  if (!ph) {
    if (l->o.dev->cfg.lazy_pso) {
      // Never silently drop an individual draw. Retain it in pend_ops so
      // ExecuteCommandLists refuses and faults the entire submission consistently.
      pendingDraw(l, p, d, mesh, is_rect, 0);
      return;
    }
    lerr(l, E_FAIL, W, "lazy PSO compile failed");
    return;
  }
  if (l->pass >= 0 && l->ds.res && (l->passes.v[l->pass].depth.texture == 0) != skipMismatchedDsv(l)) l->pass = -1;
  if (l->pass >= 0 && !l->ds.res) huntSmallPass(l);
  if (l->pass < 0) openPass(l);
  d.pipeline = ph; d.raster = raster(l, mesh); d.bind = bind(l, 0);
  if (atomic_load_explicit(&p->stores_image, memory_order_acquire)) { l->uav_image_work = 1; l->ndiscarded = 0; }
  if (__builtin_expect(masked && p->early_writer && !d.query && __atomic_load_n(&g_xn_mask_first, __ATOMIC_RELAXED), 0)) {
    const ExecHandle z = atomic_load_explicit(&p->mask_first[0][0], memory_order_acquire), c = atomic_load_explicit(&p->mask_first[0][1], memory_order_acquire);
    if (z && c && !is_rect && !p->rect) {
      const int both = __atomic_load_n(&g_xn_mask_first, __ATOMIC_RELAXED) == 2u;   // exec's xn_pass_twice.inc: the two steps and the draw itself, each marked
      const ExecDraw whole = d;
      if (both) d.flags |= EXEC_DRAW_ARM_B | EXEC_DRAW_ARM_Z;
      d.pipeline = z; GFX_PUSH(l->draws, d); l->passes.v[l->pass].draws++;
      d.flags &= ~(uint32_t)EXEC_DRAW_ARM_Z; d.pipeline = c;
      if (both) { GFX_PUSH(l->draws, d); l->passes.v[l->pass].draws++; d = whole; d.flags |= EXEC_DRAW_ARM_A; }
    }
  }
  GFX_PUSH(l->draws, d);
  l->passes.v[l->pass].draws++;
}
static int indexBuffer(GfxList *l, ExecDraw *d, const char *W) {
  if (!l->ib.BufferLocation) { lerr(l, E_INVALIDARG, W, "no index buffer bound"); return 0; }
  d->flags |= EXEC_DRAW_INDEXED | (l->ib.Format == DXGI_FORMAT_R32_UINT ? EXEC_DRAW_INDEX32 : 0);
  d->index_va = l->ib.BufferLocation; d->index_bytes = l->ib.SizeInBytes;
  return 1;
}
static void drawInstanced(void *t, UINT n, UINT inst, UINT first, UINT base) {
  GfxList *l = t;
  if (!rec(l, LIST("DrawInstanced")) || !n || !inst) return;      // empty draws have no effect in D3D12
  draw(l, (ExecDraw){.count = {n, 0, 0}, .instances = inst, .first = first, .base_instance = base}, 0, LIST("DrawInstanced"));
}
static void drawIndexed(void *t, UINT n, UINT inst, UINT first, INT bv, UINT base) {
  GfxList *l = t;
  if (!rec(l, LIST("DrawIndexedInstanced")) || !n || !inst) return;
  ExecDraw d = {.count = {n, 0, 0}, .instances = inst, .first = first, .base_vertex = (uint32_t)bv, .base_instance = base};
  if (indexBuffer(l, &d, LIST("DrawIndexedInstanced"))) draw(l, d, 0, LIST("DrawIndexedInstanced"));
}
static void dispatchMesh(void *t, UINT x, UINT y, UINT z) {
  static const char W[] = "ID3D12GraphicsCommandList6::DispatchMesh";
  GfxList *l = t;
  if (!rec(l, W)) return;
  if (x > 65535 || y > 65535 || z > 65535 || (uint64_t)x * y * z > 1u << 22) { lerr(l, E_INVALIDARG, W, "%u x %u x %u groups", x, y, z); return; }
  if (x && y && z) draw(l, (ExecDraw){.flags = EXEC_DRAW_MESH, .count = {x, y, z}, .instances = 1}, 1, W);
}
static int readyDispatch(GfxList *l, const char *W) {
  if (l->type == D3D12_COMMAND_LIST_TYPE_COPY) { lerr(l, E_INVALIDARG, W, "dispatch on a copy list"); return 0; }
  if (!l->pso || !l->pso->compute) { lerr(l, E_INVALIDARG, W, "no compute pipeline bound"); return 0; }
  if (l->pso->rs != l->root[1].rs) { lerr(l, E_INVALIDARG, W, "compute root signature does not match the pipeline"); return 0; }
  return 1;
}
// The pipeline is not ready. The dispatch is never dropped alone: it stays in pend_ops, and ExecuteCommandLists
// either has the pipeline by then or refuses the whole submission.
static void dispatchLater(GfxList *l, ExecDispatch d) {
  settle(l);
  l->ndiscarded = 0;
  d.pipeline = 0; d.bind = bind(l, 1);
  GFX_PUSH(l->disp, d); OP(l, EXEC_OP_DISPATCH, l->disp.n - 1);
  gfxLifeAdd(&l->pso->o);
  GFX_PUSH(l->pend_ops, ((GfxPendOp){1u, l->disp.n - 1, 0u, l->pso}));
}
static void dispatch(GfxList *l, ExecDispatch d) {
  markConsumer(l);
  recordUsedPso(l, l->pso, 0u);
  shaderStores(l, l->pso);
  if (atomic_load_explicit(&l->pso->lazy_pending, memory_order_acquire)) {
    if (l->o.dev->cfg.lazy_pso && !l->o.dev->sync_pso) {
      bgPsoEnqueue(l->o.dev, &l->pso, 1);
      if (atomic_load_explicit(&l->pso->lazy_pending, memory_order_acquire)) {
        dispatchLater(l, d);
        return;
      }
    } else if (gfxPsoEnsure(l->o.dev, l->pso, "Dispatch") != S_OK) {
      if (!l->o.dev->cfg.lazy_pso) {
        lerr(l, E_FAIL, "Dispatch", "lazy compute PSO compile failed");
        return;
      }
    }
  }
  if (!l->pso->h) {
    if (l->o.dev->cfg.lazy_pso) {
      dispatchLater(l, d);
      return;
    }
    lerr(l, E_FAIL, "Dispatch", "compute PSO compile failed");
    return;
  }
  settle(l);
  l->ndiscarded = 0;
  d.pipeline = l->pso->h; d.bind = bind(l, 1);
  if (atomic_load_explicit(&l->pso->stores_image, memory_order_acquire)) l->uav_image_work = 1;
  GFX_PUSH(l->disp, d); OP(l, EXEC_OP_DISPATCH, l->disp.n - 1);
}
static void dispatchCS(void *t, UINT x, UINT y, UINT z) {
  GfxList *l = t;
  if (!rec(l, LIST("Dispatch"))) return;
  uint32_t max_g = l->o.dev->cfg.lazy_pso ? 0x1000000u : 65535u;
  if (x > max_g || y > max_g || z > max_g) { lerr(l, E_INVALIDARG, LIST("Dispatch"), "%u x %u x %u groups", x, y, z); return; }
  if (x && y && z && readyDispatch(l, LIST("Dispatch"))) dispatch(l, (ExecDispatch){.count = {x, y, z}});
}
static GfxResource *buffer(GfxList *l, void *p, uint64_t off, uint64_t n, const char *W) {
  GfxResource *r = gfxAs(p, K_RESOURCE);
  if (!r || r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) { lerr(l, E_INVALIDARG, W, "not a buffer"); return NULL; }
  if (off > r->desc.Width || n > r->desc.Width - off) {
    lerr(l, E_INVALIDARG, W, "[%llu +%llu] is outside the %llu byte buffer", (unsigned long long)off, (unsigned long long)n, (unsigned long long)r->desc.Width); return NULL; }
  return r;
}
static void executeIndirect(void *t, void *sig, UINT max, void *args, UINT64 aoff, void *cnt, UINT64 coff) {
  static const char W[] = LIST("ExecuteIndirect");
  GfxList *l = t; GfxCmdSig *s = gfxAs(sig, K_CMDSIG); GfxResource *c = NULL;
  if (!rec(l, W)) return;
  if (!s || aoff & 3 || coff & 3) { lerr(l, E_INVALIDARG, W, "bad command signature or unaligned offset"); return; }
  if (!max) return;
  uint32_t need = s->type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? 16 : s->type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 20 : 12;
  GfxResource *a = buffer(l, args, aoff, (uint64_t)s->stride * (max - 1) + need, W);
  if (!a || (cnt && !(c = buffer(l, cnt, coff, 4, W)))) return;
  recordResVa(l, a);
  if (c) recordResVa(l, c);
  uint64_t ava = a->va + aoff, cva = c ? c->va + coff : 0;
  if (s->type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
    if (cva) { lerr(l, E_NOTIMPL, W, "dispatch with a count buffer (ExecDispatch has no count_va)"); return; }
    if (readyDispatch(l, W)) dispatch(l, (ExecDispatch){.flags = EXEC_DRAW_INDIRECT, .args_va = ava, .args_stride = s->stride, .args_max = max});
    return;
  }
  ExecDraw d = {.flags = EXEC_DRAW_INDIRECT, .args_va = ava, .args_stride = s->stride, .args_max = max, .count_va = cva};
  // console mesh launches are 1-D: a DISPATCH_MESH record carries only ThreadGroupCountX in dword 0
  // ({X, Reserved0 = 0, Reserved1/payload, payload}); titles write {X, 0, 0, 0}. exec normalizes it to {X, 1, 1}
  // (exec_ind_plan.h EXEC_IND_KIND_MESH_1D).
  int mesh = s->type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
  if (mesh) d.flags |= EXEC_DRAW_MESH;
  if (s->type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && !indexBuffer(l, &d, W)) return;
  draw(l, d, mesh, W);
}

// copies
// Upload deferred parts of read-only placed textures before the GPU copies or scales them.
// A writable (RT / DS / UAV) texture that a command reads or writes outside any SRV/UAV descriptor row
// (copy / blit / scale source or destination, render-target / depth bind, RTV / DSV / UAV clear) is recorded too,
// tagged GFX_SYNC_TEX_WRITABLE (bit 31 == coherence.rs SYNC_ONE_WRITABLE_USE; tex ids are < 2^20). ExecuteCommandLists
// runs texRevive + texSyncOneMipsCause on every entry before submitting: texRevive of a tagged id is an O(1) id miss
// (no announce / storage_rev churn / alias re-announce of hot targets every submit); the tagged sync notes the GPU
// use (a retired GPU-idle CPU-taken storage is revived and its CPU stores are merged into the twin now, before this
// list reads or overwrites it) and settles pending `Cpu` slots; a hot target with none costs O(1). Untagged, a
// target whose RTV/DSV pin is gone (its transient heap slot was reused) and that has no SRV/UAV row would be read
// stale, or get older CPU bytes merged over the GPU result by the post-submit write mark.
#define GFX_SYNC_TEX_WRITABLE 0x80000000u
static void syncTmLevel(GfxList *l, const GfxResource *r, uint32_t level) {   // UINT32_MAX: all levels
  const uint32_t use = XN_TM_USE(r->tm_id, level);
  for (uint32_t i = l->tm_use.n; i-- > 0;) if (l->tm_use.v[i] == use || l->tm_use.v[i] == XN_TM_USE(r->tm_id, UINT32_MAX)) return;
  GFX_PUSH(l->tm_use, use);
}
static void syncTex(GfxList *l, const GfxResource *r) {
  if (r && r->tm_id) { syncTmLevel(l, r, UINT32_MAX); return; }
  if (!r || !r->has_id) return;
  const TexId e = (r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                      ? (r->id | GFX_SYNC_TEX_WRITABLE) : r->id;
  for (uint32_t i = l->sync_tex.n; i-- > 0;) if (l->sync_tex.v[i] == e) return;
  GFX_PUSH(l->sync_tex, e);
}
static void copyOp(GfxList *l, ExecCopy c) { GFX_PUSH(l->copies, c); OP(l, EXEC_OP_COPY, l->copies.n - 1); }
static void copyBuffer(void *t, void *dst, UINT64 doff, void *src, UINT64 soff, UINT64 n) {
  static const char W[] = LIST("CopyBufferRegion");
  GfxList *l = t;
  if (!rec(l, W)) return;
  GfxResource *d = buffer(l, dst, doff, n, W), *s = d ? buffer(l, src, soff, n, W) : NULL;
  if (!s || !n) return;
  uint64_t a = s->va + soff, b = d->va + doff;
  if (a < b + n && b < a + n) { lerr(l, E_INVALIDARG, W, "source and destination overlap"); return; }
  recordResVa(l, s); recordResVa(l, d);
  settle(l);
  copyOp(l, (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = a, .to_va = b, .bytes = n});
}
void gfxCopyMemory(void *list, uint64_t dst_va, uint64_t src_va, uint64_t bytes) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !dst_va || !src_va || !bytes || !rec(l, "CopyMemory")) return;
  recordVaSpan(l, src_va, bytes); recordVaSpan(l, dst_va, bytes);
  settle(l);
  copyOp(l, (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = src_va, .to_va = dst_va, .bytes = bytes});
}
typedef struct { GfxResource *r; uint32_t level, slice, d3d_plane, plane, w, h, d; ExecHandle tex; } Sub;
static int sub(GfxList *l, void *p, uint32_t i, Sub *o, const char *W) {
  GfxResource *r = gfxAs(p, K_RESOURCE);
  if (!r || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || i >= gfxSubCount(r)) { lerr(l, E_INVALIDARG, W, "bad texture or subresource %u", i); return 0; }
  uint32_t per = r->desc.MipLevels * gfxLayers(r), dp = i / per;
  uint32_t ep = r->tf.metal == 260 ? (dp ? 2u : 1u) : 0u; // MTLPixelFormatDepth32Float_Stencil8: 1=depth, 2=stencil
  *o = (Sub){r, i % r->desc.MipLevels, i / r->desc.MipLevels % gfxLayers(r), dp, ep, 0, 0, 0, 0};
  o->w = gfxMip(r->td.width, o->level); o->h = gfxMip(r->td.height, o->level); o->d = gfxMip(r->td.depth, o->level);
  o->tex = dp && r->stencil ? r->stencil : r->tex;
  return 1;
}
static uint32_t planeBytes(const Sub *s) { return s->d3d_plane ? 1u : s->r->tf.bytes; }
static void copyTexture(void *t, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box) {
  static const char W[] = LIST("CopyTextureRegion");
  GfxList *l = t; Sub a, b;
  if (!rec(l, W)) return;
  if (!dst || !src || dst->Type > 1 || src->Type > 1) { lerr(l, E_INVALIDARG, W, "bad location"); return; }
  int df = dst->Type == 1, sf = src->Type == 1;           // PLACED_FOOTPRINT
  if (df && sf) { lerr(l, E_NOTIMPL, W, "footprint to footprint"); return; }
  if ((!sf && !sub(l, src->pResource, src->SubresourceIndex, &a, W)) || (!df && !sub(l, dst->pResource, dst->SubresourceIndex, &b, W))) return;
  const D3D12_SUBRESOURCE_FOOTPRINT *f = sf ? &src->PlacedFootprint.Footprint : df ? &dst->PlacedFootprint.Footprint : NULL;
  uint32_t sw = sf ? f->Width : a.w, sh = sf ? f->Height : a.h, sd = sf ? f->Depth : a.d;
  D3D12_BOX r = box ? *box : (D3D12_BOX){0, 0, 0, sw, sh, sd};
  if (r.right <= r.left || r.bottom <= r.top || r.back <= r.front) {
    if (box) return;                                       // empty box: defined as no operation
    lerr(l, E_INVALIDARG, W, "empty source"); return; }
  uint32_t w = r.right - r.left, h = r.bottom - r.top, d = r.back - r.front;
  uint32_t dw = df ? f->Width : b.w, dh = df ? f->Height : b.h, dd = df ? f->Depth : b.d;
  const Sub *tex = sf ? &b : &a;
  uint32_t bw = tex->r->tf.block_w, bh = tex->r->tf.block_h;
  uint32_t dbw = (!f) ? b.r->tf.block_w : bw, dbh = (!f) ? b.r->tf.block_h : bh;
  uint32_t dw_need = (!f && (bw != dbw || bh != dbh)) ? ((w + bw - 1) / bw) * dbw : w;
  uint32_t dh_need = (!f && (bw != dbw || bh != dbh)) ? ((h + bh - 1) / bh) * dbh : h;
  // Block formats address texels in whole blocks, so a mip's addressable size rounds up.
  #define FIT(at, n, size, bl) ((at) <= up(size, bl) && (n) <= up(size, bl) - (at))
  if (!FIT(r.left, w, sw, bw) || !FIT(r.top, h, sh, bh) || !FIT(r.front, d, sd, 1) || !FIT(x, dw_need, dw, dbw) || !FIT(y, dh_need, dh, dbh) || !FIT(z, d, dd, 1)) {
    lerr(l, E_INVALIDARG, W, "region %ux%ux%u does not fit", w, h, d); return; }
  if ((r.left % bw) || (x % dbw) || (r.top % bh) || (y % dbh)) { lerr(l, E_INVALIDARG, W, "region is not block aligned"); return; }
  ExecCopy c; memset(&c, 0, sizeof c);
  c.size[0] = w; c.size[1] = h; c.size[2] = d;
  if (!f) {
    if (a.r == b.r && a.tex == b.tex && a.plane == b.plane && a.level == b.level && a.slice == b.slice) { lerr(l, E_NOTIMPL, W, "copy within one subresource"); return; }
    int block_compat = (a.r->tf.block_w == b.r->tf.block_w && a.r->tf.block_h == b.r->tf.block_h) ||
                       (a.r->tf.block_w == a.r->tf.block_h && b.r->tf.block_w == b.r->tf.block_h && (a.r->tf.block_w == 1 || b.r->tf.block_w == 1));
    if (planeBytes(&a) != planeBytes(&b) || !block_compat || a.r->td.samples != b.r->td.samples) {
      lerr(l, E_INVALIDARG, W, "formats %u and %u are not copy compatible", a.r->desc.Format, b.r->desc.Format); return; }
    c.kind = EXEC_COPY_TEXTURE; c.from_texture = a.tex; c.to_texture = b.tex; c.plane = a.plane;
    c.from_level = (uint16_t)a.level; c.from_slice = (uint16_t)a.slice; c.to_level = (uint16_t)b.level; c.to_slice = (uint16_t)b.slice;
    c.from_origin[0] = r.left; c.from_origin[1] = r.top; c.from_origin[2] = r.front; c.to_origin[0] = x; c.to_origin[1] = y; c.to_origin[2] = z;
  } else {
    uint64_t off = sf ? src->PlacedFootprint.Offset : dst->PlacedFootprint.Offset;
    uint32_t el = planeBytes(tex), px = sf ? r.left : x, py = sf ? r.top : y, pz = sf ? r.front : z;
    uint32_t pmask = l->o.dev->cfg.lazy_pso ? 63u : 255u;
    uint64_t omask = l->o.dev->cfg.lazy_pso ? 63ull : 511ull;
    if ((f->RowPitch & pmask) || (off & omask) || (uint64_t)((f->Width + bw - 1) / bw) * el > f->RowPitch) { lerr(l, E_INVALIDARG, W, "footprint pitch %u offset %llu", f->RowPitch, (unsigned long long)off); return; }
    uint64_t rows = (h + bh - 1) / bh, frows = (f->Height + bh - 1) / bh, pitch = f->RowPitch, rowb = (uint64_t)((w + bw - 1) / bw) * el;
    uint64_t at = off + (uint64_t)pz * frows * pitch + (uint64_t)(py / bh) * pitch + (uint64_t)(px / bw) * el;
    // ExecCopy has one pitch; with several depth slices the slice pitch is the footprint's, so bytes spans whole slices.
    uint64_t bytes = (d > 1 ? (uint64_t)(d - 1) * frows * pitch : 0) + (rows - 1) * pitch + rowb;
    if (d > 1 && rows != frows) { lerr(l, E_NOTIMPL, W, "partial-height copy of %u depth slices (ExecCopy has no slice pitch)", d); return; }
    GfxResource *buf = buffer(l, sf ? src->pResource : dst->pResource, at, bytes, W);
    if (!buf) return;
    recordResVa(l, buf);
    c.plane = tex->plane; c.bytes = bytes; c.row_bytes = pitch;
    if (sf) { c.kind = EXEC_COPY_TO_TEXTURE; c.from_va = buf->va + at; c.to_texture = b.tex; c.to_level = (uint16_t)b.level; c.to_slice = (uint16_t)b.slice;
      c.to_origin[0] = x; c.to_origin[1] = y; c.to_origin[2] = z; }
    else { c.kind = EXEC_COPY_FROM_TEXTURE; c.to_va = buf->va + at; c.from_texture = a.tex; c.from_level = (uint16_t)a.level; c.from_slice = (uint16_t)a.slice;
      c.from_origin[0] = r.left; c.from_origin[1] = r.top; c.from_origin[2] = r.front; }
  }
  if (!sf) { recordResVa(l, a.r); if (a.r->tm_id) syncTmLevel(l, a.r, a.level); else syncTex(l, a.r); }
  if (!df) { recordResVa(l, b.r); if (b.r->tm_id) syncTmLevel(l, b.r, b.level); else syncTex(l, b.r); }
  markConsumer(l);
  settle(l);
  if (!df) tmOver(l, b.r, 0);
  copyOp(l, c);
  if (!df) { wroteArea(l, b.r, oneArea(b.level, b.slice, 1)); undiscard(l, b.r); }
}
static void copyResource(void *t, void *dst, void *src) {
  static const char W[] = LIST("CopyResource");
  GfxList *l = t; GfxResource *d = gfxAs(dst, K_RESOURCE), *s = gfxAs(src, K_RESOURCE);
  if (!rec(l, W)) return;
  if (!d || !s || d == s || d->desc.Dimension != s->desc.Dimension) {
    lerr(l, E_INVALIDARG, W, "bad resources (same=%d dst_dim=%d src_dim=%d)", d == s,
         d ? (int)d->desc.Dimension : -1, s ? (int)s->desc.Dimension : -1);
    return;
  }
  if (d->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (d->desc.Width != s->desc.Width) { lerr(l, E_INVALIDARG, W, "sizes differ"); return; }
    copyBuffer(t, dst, 0, src, 0, d->desc.Width);
    return;
  }
  if (d->td.width != s->td.width || d->td.height != s->td.height || d->td.depth != s->td.depth || d->td.levels != s->td.levels || d->td.slices != s->td.slices ||
      d->td.samples != s->td.samples || d->tf.bytes != s->tf.bytes || d->tf.block_w != s->tf.block_w || d->tf.stencil != s->tf.stencil) {
    lerr(l, E_INVALIDARG, W, "textures differ in shape or format class"); return; }
  recordResVa(l, d); recordResVa(l, s);
  syncTex(l, s); syncTex(l, d);
  markConsumer(l);
  settle(l);
  tmOver(l, d, 0);
  for (uint32_t i = 0; i < gfxSubCount(d); i++) {
    Sub a, b;
    if (!sub(l, src, i, &a, W) || !sub(l, dst, i, &b, W)) return;
    copyOp(l, (ExecCopy){.kind = EXEC_COPY_TEXTURE, .from_texture = a.tex, .to_texture = b.tex, .from_level = (uint16_t)a.level, .from_slice = (uint16_t)a.slice,
      .to_level = (uint16_t)b.level, .to_slice = (uint16_t)b.slice, .plane = a.plane, .size = {a.w, a.h, a.d}});
  }
  wroteArea(l, d, (XnCohArea){0}); undiscard(l, d);
}

// barriers
static uint32_t stages(uint32_t s) {
  uint32_t r = s ? 0 : EXEC_STAGE_ALL;
  if (s & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL | EXEC_STAGE_COMPUTE;
  if (s & D3D12_RESOURCE_STATE_INDEX_BUFFER) r |= EXEC_STAGE_GEOMETRY;
  if (s & D3D12_RESOURCE_STATE_RENDER_TARGET) r |= EXEC_STAGE_PIXEL;
  if (s & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL | EXEC_STAGE_COMPUTE;
  if (s & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) r |= EXEC_STAGE_PIXEL;
  if (s & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_COMPUTE;
  if (s & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) r |= EXEC_STAGE_PIXEL;
  if (s & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_COMPUTE;
  if (s & (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE)) r |= EXEC_STAGE_COPY;
  return r;
}
// Coalescing keeps an enclosing page interval. Gaps can only make the
// execution-time proof more conservative. Unknown scope always wins.
enum { BAR_AND_FLAGS = EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_RAR |
                       EXEC_BARRIER_COPY_ONLY,
       BAR_OR_FLAGS = EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_AFTER_WRITES | EXEC_BARRIER_SL_TEX,
       BAR_CLS_FLAGS = EXEC_BARRIER_RAR | EXEC_BARRIER_AFTER_WRITES | EXEC_BARRIER_COPY_ONLY };
static void barRangeAdd(GfxBarrierRanges *rr, uint32_t fp, uint32_t ep) {
  if (!rr || rr->overflow) return;
  if (ep <= fp) { rr->overflow = 1u; rr->n = 0u; return; }
  uint32_t dst = UINT32_MAX;
  for (uint32_t i = 0u; i < rr->n; i++) {
    if (fp <= rr->r[i].end_page && ep >= rr->r[i].first_page) {
      if (rr->r[i].first_page < fp) fp = rr->r[i].first_page;
      if (rr->r[i].end_page > ep) ep = rr->r[i].end_page;
      if (dst == UINT32_MAX) {
        dst = i;
        rr->r[i].first_page = fp;
        rr->r[i].end_page = ep;
      } else {
        rr->r[dst].first_page = fp;
        rr->r[dst].end_page = ep;
        rr->r[i] = rr->r[--rr->n];
        i--;
      }
    }
  }
  if (dst != UINT32_MAX) return;
  if (rr->n < EXEC_BAR_MAX_RANGES) rr->r[rr->n++] = (ExecBarRange){fp, ep};
  else { rr->overflow = 1u; rr->n = 0u; }
}
static void mergeScope(ExecBarrier *e, ExecBarrier other) {
  uint32_t flags = ((e->after & other.after) & BAR_AND_FLAGS) |
                   ((e->after | other.after) & BAR_OR_FLAGS); // an aliasing request is never dropped, nor a write
  if (!e->end_page || !other.end_page || ((e->after | other.after) & EXEC_BARRIER_NEEDS_ALIAS)) {
    if (e->end_page || other.end_page || ((e->after | other.after) & EXEC_BARRIER_NEEDS_ALIAS))
      flags |= EXEC_BARRIER_NEEDS_ALIAS;
    e->first_page = e->end_page = 0;
  } else {
    if (other.first_page < e->first_page) e->first_page = other.first_page;
    if (other.end_page > e->end_page) e->end_page = other.end_page;
  }
  e->after = (e->after & EXEC_STAGE_ALL) | flags;
}
void gfxBarrierIncludeRanges(ExecBarrier *e, GfxBarrierRanges *ranges, void *resource, int war, uint32_t cls) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  ExecBarrier part = {0};
  if (r && r->va >= MEM_LO && r->va < MEM_HI && r->bytes && r->bytes <= MEM_HI - r->va) {
    part.first_page = (uint32_t)(r->va / MEM_PAGE);
    part.end_page = (uint32_t)((r->va + r->bytes - 1) / MEM_PAGE) + 1;
    const int is_buf = (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (is_buf) part.after |= EXEC_BARRIER_BUFFER_ONLY;
    else part.after |= EXEC_BARRIER_TEX_ONLY;
    if (war) part.after |= EXEC_BARRIER_WAR_ONLY;
    // SharedLinear textures alias m->ext[e].dense against m->window[slot] on the same MTLHeap.
    // Mark NEEDS_ALIAS | SL_TEX (NULL UAV barriers keep NEEDS_ALIAS only, never SL_TEX).
    if (r->tex && execTextureIsShared(r->tex)) {
      part.after |= EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX;
      part.first_page = part.end_page = 0;
      if (ranges) { ranges->overflow = 1u; ranges->n = 0u; }
    } else if (ranges && (is_buf || !r->tex)) {
      // Only buffers (and fail-closed unmaterialized non-buffer resources with !r->tex) can alias
      // m->window[]; standalone private non-SL MTLTextures have their own Metal storage and never alias guest
      // buffer windows. Omitting private textures from bar_ranges[] prevents false multi-VA/streaming alias
      // escalations on mixed buffer+texture barriers while keeping buffer & SharedLinear tracking exact.
      barRangeAdd(ranges, part.first_page, part.end_page);
    }
  } else {
    part.after = EXEC_BARRIER_NEEDS_ALIAS;
    if (ranges) { ranges->overflow = 1u; ranges->n = 0u; }
  }
  part.after |= cls & BAR_CLS_FLAGS;
  if (!e->end_page && !(e->after & EXEC_BARRIER_NEEDS_ALIAS)) {
    part.after |= e->after & (EXEC_STAGE_ALL | BAR_OR_FLAGS);
    part.before = e->before;
    *e = part;
  } else mergeScope(e, part);
}
void gfxBarrierIncludeCls(ExecBarrier *e, void *resource, int war, uint32_t cls) {
  gfxBarrierIncludeRanges(e, NULL, resource, war, cls);
}
void gfxBarrierInclude(ExecBarrier *e, void *resource, int war) { gfxBarrierIncludeCls(e, resource, war, EXEC_BARRIER_AFTER_WRITES); }
static void pushBarrierRanges(GfxList *l, ExecBarrier e, const GfxBarrierRanges *ranges) {
  if (!(e.after & EXEC_STAGE_ALL) || !e.before) return;
  settle(l);
  // Coalesce back-to-back EXEC_OP_BARRIER ops when mathematically exact (no intervening GPU op,
  // flushed clear, or WaitValueX split point) without widening cross-product stage pairs.
  const uint32_t apart = EXEC_BARRIER_CHAIN_ONLY;   // stands for itself, exec.h
  if (l->ops.n > 0 && l->ops.v[l->ops.n - 1].op == EXEC_OP_BARRIER && !((e.after | l->barriers.v[l->ops.v[l->ops.n - 1].at].after) & apart) &&
      (l->waits.n == 0 || l->waits.v[l->waits.n - 1].op < l->ops.n)) {
    ExecBarrier *prev = &l->barriers.v[l->ops.v[l->ops.n - 1].at];
    uint32_t pa = prev->after & EXEC_STAGE_ALL, ea = e.after & EXEC_STAGE_ALL;
    if (pa == ea || prev->before == e.before ||
        (!(ea & ~pa) && !(e.before & ~prev->before)) ||
        (!(pa & ~ea) && !(prev->before & ~e.before))) {
      // Private non-SL texture-only barriers omit their VAs from bar_ranges[] (range_n == 0 without
      // overflow), so coalescing TEX_ONLY + BUFFER_ONLY preserves the exact buffer sub-ranges cleanly.
      const int prev_exact = prev->end_page > prev->first_page && !(prev->after & EXEC_BARRIER_NEEDS_ALIAS) &&
                             (prev->range_n > 0u || (prev->after & EXEC_BARRIER_TEX_ONLY) != 0u);
      const int cur_exact  = ranges && !ranges->overflow && e.end_page > e.first_page &&
                             !(e.after & EXEC_BARRIER_NEEDS_ALIAS) &&
                             (ranges->n > 0u || (e.after & EXEC_BARRIER_TEX_ONLY) != 0u);
      const int can_exact = prev_exact && cur_exact;
      mergeScope(prev, e);
      prev->after |= ea;
      prev->before |= e.before;
      if (can_exact) {
        GfxBarrierRanges merged = {0};
        for (uint32_t k = 0u; k < prev->range_n; k++) {
          const ExecBarRange r0 = l->bar_ranges.v[prev->range_off + k];
          barRangeAdd(&merged, r0.first_page, r0.end_page);
        }
        for (uint32_t k = 0u; k < ranges->n; k++)
          barRangeAdd(&merged, ranges->r[k].first_page, ranges->r[k].end_page);
        if (!merged.overflow && merged.n > 0u) {
          if (prev->range_n > 0u && prev->range_off + prev->range_n == l->bar_ranges.n) l->bar_ranges.n = prev->range_off;
          else prev->range_off = l->bar_ranges.n;
          for (uint32_t k = 0u; k < merged.n; k++) GFX_PUSH(l->bar_ranges, merged.r[k]);
          prev->range_n = merged.n;
        } else {
          if (prev->range_n > 0u && prev->range_off + prev->range_n == l->bar_ranges.n) l->bar_ranges.n = prev->range_off;
          prev->range_off = 0u;
          prev->range_n = 0u;
        }
      } else {
        if (prev->range_n > 0u && prev->range_off + prev->range_n == l->bar_ranges.n) l->bar_ranges.n = prev->range_off;
        prev->range_off = 0u;
        prev->range_n = 0u;
      }
      l->bar_same = 0;   // the op holds an earlier call too: what follows of this call may follow that one
      return;
    }
  }
  if (ranges && !ranges->overflow && ranges->n > 0u && e.end_page > e.first_page && !(e.after & EXEC_BARRIER_NEEDS_ALIAS)) {
    e.range_off = l->bar_ranges.n;
    e.range_n = ranges->n;
    for (uint32_t k = 0u; k < ranges->n; k++) GFX_PUSH(l->bar_ranges, ranges->r[k]);
  } else {
    e.range_off = 0u;
    e.range_n = 0u;
  }
  e.after = (e.after & ~(uint32_t)EXEC_BARRIER_SAME_CALL) | (l->bar_same ? EXEC_BARRIER_SAME_CALL : 0u);
  l->bar_same = 1;
  GFX_PUSH(l->barriers, e); OP(l, EXEC_OP_BARRIER, l->barriers.n - 1);
}
// A barrier call of the game begins: what it pushes from here on stands side by side.
void gfxListBarrierCall(void *list) { GfxList *l = gfxAs(list, K_LIST); if (l) l->bar_same = 0; }
// A read -> read record, whose stages readers `x` had and readers `y` get (EXEC_STAGE_*). Only told where the readers change (exec_bar_chain.h).
__attribute__((weak)) uint32_t g_xn_wait_chain;   // the real one, with its default, is in exec_metal.m; this one is only for tests that link this layer without it
__attribute__((weak)) uint32_t g_xn_wait_reads;   // the same
__attribute__((weak)) _Atomic uint64_t g_xn_wait_reads_told[2];   // records made here; of them inside an open pass, which a record that acts ends
void gfxListReadersChange(void *list, void *res, uint32_t x, uint32_t y) {
  const uint32_t chain = g_xn_wait_chain, to = xn_chn_new_readers(chain, x, y & EXEC_STAGE_ALL, EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY);
  if (__builtin_expect(!to, 1)) return;
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !rec(l, "ID3D12GraphicsCommandList7::Barrier")) return;
  ExecBarrier e = {0};
  gfxBarrierIncludeCls(&e, res, 0, EXEC_BARRIER_RAR);
  e.after |= (x & EXEC_STAGE_ALL) | EXEC_BARRIER_CHAIN_ONLY;
  e.before = to;
  atomic_fetch_add_explicit(&g_xn_wait_reads_told[0], 1, memory_order_relaxed);
  if (l->pass >= 0) atomic_fetch_add_explicit(&g_xn_wait_reads_told[1], 1, memory_order_relaxed);
  if (xn_chn_look_only(chain, g_xn_wait_reads)) {   // no op and no settle: the list stays as it would be without
    e.after |= EXEC_BARRIER_LOOK_ONLY | (l->bar_same ? EXEC_BARRIER_SAME_CALL : 0u);
    e.range_off = l->disp.n; e.range_n = l->copies.n;
    GFX_PUSH(l->barriers, e);
    return;
  }
  pushBarrierRanges(l, e, NULL);
}
static void barrier(void *t, UINT n, const D3D12_RESOURCE_BARRIER *b) {
  static const char W[] = LIST("ResourceBarrier");
  GfxList *l = t;
  if (!rec(l, W) || !n) return;
  if (!b) { lerr(l, E_INVALIDARG, W, "null barriers"); return; }
  l->bar_same = 0;
  ExecBarrier e = {0};
  GfxBarrierRanges ranges = {0};
  for (UINT i = 0; i < n; i++) {
    const D3D12_RESOURCE_BARRIER *q = &b[i];
    if (q->Flags > 2) { lerr(l, E_INVALIDARG, W, "flags %x", q->Flags); return; }
    if (q->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
      GfxResource *r = gfxAs(q->Transition.pResource, K_RESOURCE);
      uint32_t x = q->Transition.StateBefore, y = q->Transition.StateAfter;
      if (!r || (q->Transition.Subresource != D3D12_REQ_SUBRESOURCE_ALL && q->Transition.Subresource >= gfxSubCount(r))) {
        lerr(l, E_INVALIDARG, W, "transition %u", i); return; }
      recordResVa(l, r);
      if (x == y) {
        if (l->o.dev->cfg.lazy_pso) continue;
        lerr(l, E_INVALIDARG, W, "transition %u", i); return;
      }
      if (q->Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY && !(y & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) uavMove(l, r, subArea(r, q->Transition.Subresource), leftUav(r, y));
      if ((x | y) & ~0xEFFu) {
        if (!l->o.dev->cfg.lazy_pso) { lerr(l, E_NOTIMPL, W, "state %x -> %x", x, y); return; }
        if (q->Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
        gfxBarrierIncludeRanges(&e, &ranges, NULL, 0, EXEC_BARRIER_AFTER_WRITES);   // unclassified: AFTER_WRITES
        e.after |= (x & ~0xEFFu) ? EXEC_STAGE_ALL : stages(x);
        e.before |= (y & ~0xEFFu) ? EXEC_STAGE_ALL : stages(y);
        if (y & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) stores(l, r, q->Transition.Subresource);
        continue;
      }
      if (q->Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;   // the matching END_ONLY carries the whole barrier
      // Pure READ -> READ transitions (non-COMMON, no write bits on either side) are layout/cache no-ops on Metal.
      enum { D3D12_WRITE_STATES = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
             D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_STREAM_OUT |
             D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST };
      if (x && y && !(x & D3D12_WRITE_STATES) && !(y & D3D12_WRITE_STATES)) { gfxListReadersChange(l, r, stages(x), stages(y)); continue; }
      // read -> read never gets here (no RAR); COMMON (0) after may hide any access (AFTER_WRITES).
      const uint32_t cls = ((!y || (y & D3D12_WRITE_STATES)) ? EXEC_BARRIER_AFTER_WRITES : 0u) |
                           (stages(x) == EXEC_STAGE_COPY ? EXEC_BARRIER_COPY_ONLY : 0u);
      gfxBarrierIncludeRanges(&e, &ranges, r, x && !(x & D3D12_WRITE_STATES) && (y & D3D12_WRITE_STATES), cls);
      e.after |= stages(x); e.before |= stages(y);
      if (y & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) stores(l, r, q->Transition.Subresource);
    } else if (q->Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
      GfxResource *ur = q->UAV.pResource ? gfxAs(q->UAV.pResource, K_RESOURCE) : NULL;
      if (q->UAV.pResource && !ur) { lerr(l, E_INVALIDARG, W, "UAV barrier %u", i); return; }
      if (ur) recordResVa(l, ur);
      gfxBarrierIncludeRanges(&e, &ranges, ur, 0, EXEC_BARRIER_AFTER_WRITES);   // a UAV barrier orders writes (AFTER_WRITES)
      // Aligned buffer copies use Metal Blit. A dispatch in a previous
      // encoder is outside the copy's intra-encoder ordering point.
      e.after |= stages(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      e.before |= stages(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) | EXEC_STAGE_COPY;
    } else if (q->Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
      GfxResource *r = gfxAs(q->Aliasing.pResourceAfter, K_RESOURCE);
      if (q->Aliasing.pResourceAfter && !r) { lerr(l, E_INVALIDARG, W, "aliasing barrier %u", i); return; }
      if (r) recordResVa(l, r);
      gfxNote(r && r->tm_id ? GFX_N_ALIAS_TM : GFX_N_ALIAS);
      memoryGoes(l, gfxAs(q->Aliasing.pResourceBefore, K_RESOURCE), r);
      // texActivate runs at submit, before the whole stream. That is only right if nothing ran in this list yet.
      if (r && r->has_id) {
        if (l->ops.n || l->pend.n) { lerr(l, E_NOTIMPL, W, "texture aliasing barrier after work in the same list (ExecStream has no activate op)"); return; }
        GFX_PUSH(l->activate, r->id);
      }
      // XNATIVE_TEXMEM=new: what surfaces have newer of its bytes comes home, as texActivate does: before the list runs, and for what
      // this list has drawn over it, here.
      if (r && r->tm_id) {
        atomic_fetch_add_explicit(&g_xn_tm_events[XN_TM_BARRIERS], 1, memory_order_relaxed);
        settle(l);
        tmOver(l, r, 1);
        uint32_t k = 0;
        while (k < l->tm_act.n && l->tm_act.v[k] != r->tm_id) k++;
        if (k == l->tm_act.n) GFX_PUSH(l->tm_act, r->tm_id);
      }
      e = (ExecBarrier){.after = EXEC_STAGE_ALL | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_AFTER_WRITES,
                        .before = EXEC_STAGE_ALL};
      ranges.overflow = 1u;
      ranges.n = 0u;
      l->ndiscarded = 0;
    } else { lerr(l, E_NOTIMPL, W, "barrier type %u", q->Type); return; }
  }
  if (!(e.after & EXEC_STAGE_ALL)) return;
  pushBarrierRanges(l, e, &ranges);
}
uint32_t gfxBarrierSyncToStages(uint32_t s) {
  if (!s) return 0;
  if (s & D3D12_BARRIER_SYNC_ALL) return EXEC_STAGE_ALL;
  uint32_t r = 0;
  if (s & D3D12_BARRIER_SYNC_DRAW) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL;
  if (s & (D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_VERTEX_SHADING)) r |= EXEC_STAGE_GEOMETRY;
  if (s & (D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_RENDER_TARGET)) r |= EXEC_STAGE_PIXEL;
  if (s & (D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_RAYTRACING | D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE)) r |= EXEC_STAGE_COMPUTE;
  if (s & D3D12_BARRIER_SYNC_COPY) r |= EXEC_STAGE_COPY | EXEC_STAGE_COMPUTE;
  if (s & D3D12_BARRIER_SYNC_RESOLVE) r |= EXEC_STAGE_COPY | EXEC_STAGE_COMPUTE | EXEC_STAGE_PIXEL;
  if (s & D3D12_BARRIER_SYNC_EXECUTE_INDIRECT) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_COMPUTE;
  if (s & D3D12_BARRIER_SYNC_ALL_SHADING) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL | EXEC_STAGE_COMPUTE;
  if (s & D3D12_BARRIER_SYNC_NON_PIXEL_SHADING) r |= EXEC_STAGE_GEOMETRY | EXEC_STAGE_COMPUTE;
  if (s & (D3D12_BARRIER_SYNC_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO |
           D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE)) r |= EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY;
  if (s & D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW) r |= EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY | EXEC_STAGE_PIXEL;
  if (s & ~(0x0180FFFFu | D3D12_BARRIER_SYNC_SPLIT)) r = EXEC_STAGE_ALL;
  return r;
}
void gfxListStageBarrier(void *list, uint32_t after_stages, uint32_t before_stages) {
  gfxListScopedBarrier(list, after_stages, before_stages, (ExecBarrier){.after = EXEC_BARRIER_AFTER_WRITES});   // unclassified
}
void gfxListScopedBarrierRanges(void *list, uint32_t after_stages, uint32_t before_stages, ExecBarrier scope,
                                const GfxBarrierRanges *ranges) {
  GfxList *l = gfxAs(list, K_LIST);
  after_stages &= EXEC_STAGE_ALL;
  before_stages &= EXEC_STAGE_ALL;
  if (!l || !after_stages || !before_stages || !rec(l, "ID3D12GraphicsCommandList7::Barrier")) return;
  if (after_stages == EXEC_STAGE_ALL && before_stages == EXEC_STAGE_ALL) l->ndiscarded = 0;
  scope.after = after_stages | (scope.after & EXEC_BARRIER_FLAGS);
  scope.before = before_stages;
  pushBarrierRanges(l, scope, ranges);
}
void gfxListScopedBarrier(void *list, uint32_t after_stages, uint32_t before_stages, ExecBarrier scope) {
  gfxListBarrierCall(list);
  gfxListScopedBarrierRanges(list, after_stages, before_stages, scope, NULL);
}
void gfxListMarkRead(void *list) {
  GfxList *l = gfxAs(list, K_LIST);
  if (l) (void)rec(l, "ID3D12GraphicsCommandList7::Barrier");
}
// levels 0: `first` is one subresource, or all of them. An area without levels: everything.
static XnCohArea rangeArea(const GfxResource *r, uint32_t first, uint32_t levels, uint32_t slice, uint32_t slices) {
  if (!levels) return subArea(r, first);
  return first < 32 && levels < 32 - first && slices ? (XnCohArea){((1u << levels) - 1) << first, slice, slices} : (XnCohArea){0};
}
void gfxListMarkWritten(void *list, void *res, uint32_t first, uint32_t levels, uint32_t slice, uint32_t slices) {
  GfxList *l = gfxAs(list, K_LIST);
  GfxResource *r = gfxAs(res, K_RESOURCE);
  if (!l || !r || !rec(l, "ID3D12GraphicsCommandList7::Barrier")) return;
  const XnCohArea area = rangeArea(r, first, levels, slice, slices);
  uavMove(l, r, area, GFX_UAV_INTO);
  if (area.levels) wroteBy(l, r, area, 1); else wroteSome(l, r, GFX_WHOLE_BARRIER);
}
// A barrier from layout UNDEFINED: the memory is res's from here on.
void gfxListTakesMemory(void *list, void *res) {
  GfxList *l = gfxAs(list, K_LIST);
  const GfxResource *r = gfxAs(res, K_RESOURCE);
  if (l && r) memoryGoes(l, NULL, r);
}
// The same subresources leave the state in which shaders store; unknown: into one that lets a shader store without another barrier.
void gfxListMarkNotUav(void *list, void *res, uint32_t first, uint32_t levels, uint32_t slice, uint32_t slices, int unknown) {
  GfxList *l = gfxAs(list, K_LIST);
  GfxResource *r = gfxAs(res, K_RESOURCE);
  if (!l || !r || !rec(l, "ID3D12GraphicsCommandList7::Barrier")) return;
  if (levels && !(first < 32 && levels < 32 - first && slices)) unknown = 1, levels = 0, first = D3D12_REQ_SUBRESOURCE_ALL;   // no area can say it
  uavMove(l, r, rangeArea(r, first, levels, slice, slices), unknown ? GFX_UAV_UNKNOWN : GFX_UAV_OUT);
}
void gfxListSnapMark(void *list, uint32_t texture) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !texture || (texture & EXEC_LIST_SNAP) || !rec(l, "ID3D12GraphicsCommandList7::Barrier")) return;
  settle(l);
  OP(l, EXEC_OP_LIST, texture | EXEC_LIST_SNAP);
}

// simple state
static void topology(void *t, UINT v) {
  GfxList *l = t;
  if (!rec(l, LIST("IASetPrimitiveTopology"))) return;
  if (v > 5 && v != 17) {
    xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, v == 19 ? "quad list, the whole command list is refused" : "topology we do not know, the whole command list is refused", 1, "topology %u", v);
    lerr(l, E_NOTIMPL, LIST("IASetPrimitiveTopology"), "topology %u", v);
    return;
  }
  l->topo = v;
}
static void viewports(void *t, UINT n, const D3D12_VIEWPORT *v) {
  GfxList *l = t;
  if (!rec(l, LIST("RSSetViewports"))) return;
  if (n != 1) xnAlarmLimit("viewports, the list is refused", n, 1);
  if (n != 1 || !v) { lerr(l, n > 1 ? E_NOTIMPL : E_INVALIDARG, LIST("RSSetViewports"), "%u viewports (ExecRaster has one)", n); return; }
  if (!(v->Width >= 0) || !(v->Height >= 0)) { lerr(l, E_INVALIDARG, LIST("RSSetViewports"), "negative viewport"); return; }
  l->vp = *v; l->has_vp = 1;
}
static void scissors(void *t, UINT n, const D3D12_RECT *r) {
  GfxList *l = t;
  if (!rec(l, LIST("RSSetScissorRects"))) return;
  if (n != 1) xnAlarmLimit("scissor rectangles, the list is refused", n, 1);
  if (n != 1 || !r) { lerr(l, n > 1 ? E_NOTIMPL : E_INVALIDARG, LIST("RSSetScissorRects"), "%u scissors (ExecRaster has one)", n); return; }
  l->sc = *r; l->has_sc = 1;
}
static void blendFactor(void *t, const FLOAT *f) { GfxList *l = t; if (rec(l, LIST("OMSetBlendFactor"))) for (int i = 0; i < 4; i++) l->blend[i] = f ? f[i] : 1; }
static void stencilRef(void *t, UINT v) { GfxList *l = t; if (rec(l, LIST("OMSetStencilRef"))) l->stencil = v; }
static void depthBounds(void *t, FLOAT a, FLOAT b) { GfxList *l = t; if (rec(l, "ID3D12GraphicsCommandList1::OMSetDepthBounds")) { l->bounds[0] = a; l->bounds[1] = b; } }
static void shadingRate(void *t, UINT rate, const UINT *comb) {
  static const char W[] = "ID3D12GraphicsCommandList5::RSSetShadingRate";
  GfxList *l = t;
  if (!rec(l, W)) return;
  if (comb && (comb[0] || comb[1])) { lerr(l, E_NOTIMPL, W, "combiners"); return; }
  if (rate != 0 && rate != 1 && rate != 4 && rate != 5 && rate != 6 && rate != 9 && rate != 10) { lerr(l, E_INVALIDARG, W, "rate %u", rate); return; }
  l->rate[0] = (uint16_t)(1u << (rate >> 2)); l->rate[1] = (uint16_t)(1u << (rate & 3));
}
static void pipeline(void *t, void *p) {
  GfxList *l = t; GfxPso *q = gfxAs(p, K_PSO);
  if (!rec(l, LIST("SetPipelineState"))) return;
  if (!q) { lerr(l, E_INVALIDARG, LIST("SetPipelineState"), "bad pipeline state"); return; }
  if (q != l->pso) { l->pso = q; l->root[q->compute].dirty = 1; }
  if (l->o.dev->cfg.lazy_pso && !l->o.dev->sync_pso &&
      atomic_load_explicit(&q->lazy_pending, memory_order_acquire)) {
    if (q->compute) bgPsoEnqueue(l->o.dev, &q, 1);
    else speculateGraphics(l->o.dev, q);
  }
}
static void heaps(void *t, UINT n, void *const *h) {
  static const char W[] = LIST("SetDescriptorHeaps");
  GfxList *l = t; GfxDHeap *v = NULL, *s = NULL;
  if (!rec(l, W)) return;
  if (n > 2 || (n && !h)) { lerr(l, E_INVALIDARG, W, "%u heaps", n); return; }
  for (UINT i = 0; i < n; i++) {
    GfxDHeap *q = gfxAs(h[i], K_DHEAP);
    if (!q || !(q->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) { lerr(l, E_INVALIDARG, W, "heap %u is not shader visible", i); return; }
    GfxDHeap **at = q->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? &s : &v;
    if (*at) { lerr(l, E_INVALIDARG, W, "two heaps of one type"); return; }
    *at = q;
  }
  for (int k = 0; k < 2; k++) {
    Root *r = &l->root[k];
    if (v == l->views && s == l->samplers) break;
    r->dirty = 1;
    for (uint32_t i = 0; r->rs && i < r->rs->nparams; i++)      // tables into a replaced heap are no longer valid
      if (r->rs->p[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && (r->rs->p[i].consts ? s != l->samplers : v != l->views)) r->va[i] = 0;
  }
  l->views = v; l->samplers = s;
  if (v) { recordDHeapVa(l, v); l->has_indirect_va = 1; }
  if (s) recordDHeapVa(l, s);
  if (v || s) markConsumer(l);
}
static void setRootSig(GfxList *l, int k, void *p, const char *W) {
  if (!rec(l, W)) return;
  GfxRootSig *rs = gfxAs(p, K_ROOTSIG);
  if (!rs) { lerr(l, E_INVALIDARG, W, "bad root signature"); return; }
  Root *r = &l->root[k];
  if (r->rs == rs) return;
  memset(r, 0, sizeof *r); r->rs = rs; r->dirty = 1;
}
static Root *param(GfxList *l, int k, UINT i, uint8_t type, const char *W) {
  if (!rec(l, W)) return NULL;
  Root *r = &l->root[k];
  if (!r->rs || i >= r->rs->nparams || r->rs->p[i].type != type) { lerr(l, E_INVALIDARG, W, "root parameter %u is missing or of another type", i); return NULL; }
  markConsumer(l);
  r->dirty = 1;
  return r;
}
static void table(GfxList *l, int k, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h, const char *W) {
  Root *r = param(l, k, i, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, W);
  if (!r) return;
  GfxDHeap *p = r->rs->p[i].consts ? l->samplers : l->views;
  if (!p || h.ptr < p->va || h.ptr >= p->va + p->bytes || (h.ptr - p->va) % p->stride) {
    lerr(l, E_INVALIDARG, W, "table handle %llx is outside the bound descriptor heap", (unsigned long long)h.ptr); return; }
  recordDHeapVa(l, p);
  r->va[i] = h.ptr;
}
static void constants(GfxList *l, int k, UINT i, UINT n, const void *p, UINT off, const char *W) {
  Root *r = param(l, k, i, D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, W);
  if (!r) return;
  if (n && !p) { lerr(l, E_INVALIDARG, W, "constants %u+%u of %u", off, n, r->rs->p[i].consts); return; }
  if (off > r->rs->p[i].consts || n > r->rs->p[i].consts - off) {
    if (l->o.dev->cfg.lazy_pso) {
      if (off >= r->rs->p[i].consts) return;
      n = r->rs->p[i].consts - off;
    } else {
      lerr(l, E_INVALIDARG, W, "constants %u+%u of %u", off, n, r->rs->p[i].consts);
      return;
    }
  }
  if (n) memcpy(&r->consts[i][off], p, n * 4);
}
static void rootVa(GfxList *l, int k, UINT i, uint8_t type, UINT64 va, const char *W) {
  Root *r = param(l, k, i, type, W);
  if (!r) return;
  if (va & (type == D3D12_ROOT_PARAMETER_TYPE_CBV ? 255 : 3)) { lerr(l, E_INVALIDARG, W, "address %llx is misaligned", (unsigned long long)va); return; }
  if (va) { recordVaSpan(l, va, 1); xnPoolViewUseOf(XN_PV_ROOT, va, 0); }
  r->va[i] = va;
}
static void cRS(void *t, void *p) { setRootSig(t, 1, p, LIST("SetComputeRootSignature")); }
static void gRS(void *t, void *p) { setRootSig(t, 0, p, LIST("SetGraphicsRootSignature")); }
static void cT(void *t, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { table(t, 1, i, h, LIST("SetComputeRootDescriptorTable")); }
static void gT(void *t, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { table(t, 0, i, h, LIST("SetGraphicsRootDescriptorTable")); }
static void c1(void *t, UINT i, UINT v, UINT o) { constants(t, 1, i, 1, &v, o, LIST("SetComputeRoot32BitConstant")); }
static void g1(void *t, UINT i, UINT v, UINT o) { constants(t, 0, i, 1, &v, o, LIST("SetGraphicsRoot32BitConstant")); }
static void cN(void *t, UINT i, UINT n, const void *p, UINT o) { constants(t, 1, i, n, p, o, LIST("SetComputeRoot32BitConstants")); }
static void gN(void *t, UINT i, UINT n, const void *p, UINT o) { constants(t, 0, i, n, p, o, LIST("SetGraphicsRoot32BitConstants")); }
static void cCbv(void *t, UINT i, UINT64 v) { rootVa(t, 1, i, D3D12_ROOT_PARAMETER_TYPE_CBV, v, LIST("SetComputeRootConstantBufferView")); }
static void gCbv(void *t, UINT i, UINT64 v) { rootVa(t, 0, i, D3D12_ROOT_PARAMETER_TYPE_CBV, v, LIST("SetGraphicsRootConstantBufferView")); }
static void cSrv(void *t, UINT i, UINT64 v) { rootVa(t, 1, i, D3D12_ROOT_PARAMETER_TYPE_SRV, v, LIST("SetComputeRootShaderResourceView")); }
static void gSrv(void *t, UINT i, UINT64 v) { rootVa(t, 0, i, D3D12_ROOT_PARAMETER_TYPE_SRV, v, LIST("SetGraphicsRootShaderResourceView")); }
static void cUav(void *t, UINT i, UINT64 v) { rootVa(t, 1, i, D3D12_ROOT_PARAMETER_TYPE_UAV, v, LIST("SetComputeRootUnorderedAccessView")); }
static void gUav(void *t, UINT i, UINT64 v) { rootVa(t, 0, i, D3D12_ROOT_PARAMETER_TYPE_UAV, v, LIST("SetGraphicsRootUnorderedAccessView")); }
static void setIB(void *t, const D3D12_INDEX_BUFFER_VIEW *v) {
  GfxList *l = t;
  if (!rec(l, LIST("IASetIndexBuffer"))) return;
  if (!v) { memset(&l->ib, 0, sizeof l->ib); return; }
  if ((v->Format != DXGI_FORMAT_R16_UINT && v->Format != DXGI_FORMAT_R32_UINT) || v->BufferLocation & (v->Format == DXGI_FORMAT_R32_UINT ? 3 : 1)) {
    lerr(l, E_INVALIDARG, LIST("IASetIndexBuffer"), "format %u address %llx", v->Format, (unsigned long long)v->BufferLocation); return; }
  l->ib = *v;
  if (v->BufferLocation) recordVaSpan(l, v->BufferLocation, v->SizeInBytes ? v->SizeInBytes : 1u);
}
static void setVB(void *t, UINT first, UINT n, const D3D12_VERTEX_BUFFER_VIEW *v) {
  GfxList *l = t;
  if (!rec(l, LIST("IASetVertexBuffers"))) return;
  if (first > GFX_MAX_VB || n > GFX_MAX_VB - first) { lerr(l, E_INVALIDARG, LIST("IASetVertexBuffers"), "slots %u+%u", first, n); return; }
  for (UINT i = 0; i < n; i++) {
    l->vb[first + i] = v ? v[i] : (D3D12_VERTEX_BUFFER_VIEW){0, 0, 0};
    if (v && v[i].BufferLocation) recordVaSpan(l, v[i].BufferLocation, v[i].SizeInBytes ? v[i].SizeInBytes : 1u);
  }
  l->vb_pso = NULL;
}

// targets and clears
static int viewSlot(GfxList *l, D3D12_CPU_DESCRIPTOR_HANDLE h, uint32_t kind, GfxSlot *o, const char *W) {
  GfxDevice *d = l->o.dev;
  gfxLock(d);
  GfxSlot *s = gfxSlotAt(d, h.ptr, NULL, NULL);
  if (s) *o = *s;
  gfxUnlock(d);
  if (!s) { lerr(l, E_INVALIDARG, W, "handle %llx is outside every descriptor heap", (unsigned long long)h.ptr); return 0; }
  if (o->kind == SLOT_NULL) { memset(o, 0, sizeof *o); return 1; }
  if (o->kind != kind || !o->res) { lerr(l, E_INVALIDARG, W, "handle %llx does not hold a live view of the right kind", (unsigned long long)h.ptr); return 0; }
  recordResVa(l, o->res);
  return 1;
}
static void setTargets(void *t, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *h, BOOL one, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv) {
  static const char W[] = LIST("OMSetRenderTargets");
  GfxList *l = t; GfxSlot rt[8], ds;
  if (!rec(l, W)) return;
  if (n > 8 || (n && !h)) { lerr(l, E_INVALIDARG, W, "%u targets", n); return; }
  memset(rt, 0, sizeof rt); memset(&ds, 0, sizeof ds);
  for (UINT i = 0; i < n; i++) if (!viewSlot(l, one ? (D3D12_CPU_DESCRIPTOR_HANDLE){h->ptr + (SIZE_T)i * gfxStride(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)} : h[i], SLOT_RTV, &rt[i], W)) return;
  if (dsv && !viewSlot(l, *dsv, SLOT_DSV, &ds, W)) return;
  int same = n == l->nrt && ds.res == l->ds.res && (!ds.res || (sameView(&ds, &l->ds) && ds.flags == l->ds.flags && ds.format == l->ds.format));
  for (UINT i = 0; same && i < n; i++) same = rt[i].res == l->rt[i].res && (!rt[i].res || (sameView(&rt[i], &l->rt[i]) && rt[i].format == l->rt[i].format));
  // Bound targets (read-only depth too) are GPU uses outside any descriptor row: sync them at submit.
  for (UINT i = 0; i < n; i++) if (rt[i].res) { recordResVa(l, rt[i].res); syncTex(l, rt[i].res); }
  if (ds.res) { recordResVa(l, ds.res); syncTex(l, ds.res); }
  if (same) return;                    // coalesce: rebinding identical targets keeps the pass open
  l->pass = -1;
  memcpy(l->rt, rt, sizeof rt); l->ds = ds; l->nrt = n;
  if (n || ds.res) markConsumer(l);
}
static int wholeRect(const GfxSlot *s, UINT n, const D3D12_RECT *r) {
  if (!n) return 1;
  for (UINT i = 0; i < n; i++)
    if (r[i].left <= 0 && r[i].top <= 0 && r[i].right >= (INT)gfxMip((uint32_t)s->res->desc.Width, s->level) && r[i].bottom >= (INT)gfxMip(s->res->desc.Height, s->level)) return 1;
  return 0;
}
static uint32_t pushRects(GfxList *l, const GfxSlot *s, UINT n, const D3D12_RECT *r, uint32_t *first) {
  INT w = (INT)gfxMip((uint32_t)s->res->desc.Width, s->level), h = (INT)gfxMip(s->res->desc.Height, s->level);
  *first = l->rects.n;
  for (UINT i = 0; i < n; i++) {       // clip; D3D12 ignores empty rects
    ExecRect c = {r[i].left < 0 ? 0 : r[i].left, r[i].top < 0 ? 0 : r[i].top, r[i].right > w ? w : r[i].right, r[i].bottom > h ? h : r[i].bottom};
    if (c.right > c.left && c.bottom > c.top) GFX_PUSH(l->rects, c);
  }
  return l->rects.n - *first;
}
static void pend(GfxList *l, GfxSlot s, uint32_t flags, const float c[4]) {
  l->pass = -1;
  for (uint32_t i = 0; i < l->pend.n; i++) {
    Pending *p = &l->pend.v[i];
    if (!sameView(&p->s, &s)) continue;
    p->flags |= flags;
    if (s.kind == SLOT_DSV) { if (flags & 1) p->c[0] = c[0]; if (flags & 2) p->c[1] = c[1]; }
    else memcpy(p->c, c, 16);
    return;
  }
  for (uint32_t i = 0; i < l->pend.n; i++) {   // counter a25c of xn_hunt.h: another view of the same pixels waits too, and the order of the two may be lost
    const GfxSlot *o = &l->pend.v[i].s;
    if (s.res && o->res == s.res && o->kind == s.kind && o->level == s.level && o->slice < s.slice + s.slices && s.slice < o->slice + o->slices) {
      xnHuntCase(XN_HUNT_A25C, s.res->va, (uint64_t)s.level << 32 | s.slice);
      break;
    }
  }
  Pending p = {s, flags, {c[0], c[1], c[2], c[3]}};
  GFX_PUSH(l->pend, p);
}
static void rectClear(GfxList *l, const GfxSlot *s, ExecHandle h, uint32_t plane, const uint32_t w[4], UINT n, const D3D12_RECT *r) {
  uint32_t first, k = pushRects(l, s, n, r, &first);
  if (!k) return;
  for (uint32_t i = 0; i < s->slices; i++) {
    ExecClear c = {.texture = h, .level = (uint16_t)s->tlevel, .slice = (uint16_t)(s->tslice + i), .plane = plane, .first_rect = first, .rects = k};
    memcpy(c.words, w, 16);
    GFX_PUSH(l->clears, c); OP(l, EXEC_OP_CLEAR, l->clears.n - 1);
  }
}
static void clearRTV(void *t, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT *c, UINT n, const D3D12_RECT *r) {
  static const char W[] = LIST("ClearRenderTargetView");
  GfxList *l = t; GfxSlot s;
  if (!rec(l, W)) return;
  if (l->type != 0) { lerr(l, E_INVALIDARG, W, "not a direct list"); return; }
  if (!c || (n && !r)) { lerr(l, E_INVALIDARG, W, "bad argument"); return; }
  if (!viewSlot(l, h, SLOT_RTV, &s, W)) return;
  if (!s.res) return;                  // null view
  markConsumer(l);
  wroteSlot(l, &s);
  syncTex(l, s.res);                   // even a whole clear (its write mark must not merge older CPU bytes)
  if (wholeRect(&s, n, r)) { pend(l, s, 0, c); return; }
  uint32_t v[4], w[4]; char why[96] = "";
  memcpy(v, c, 16);
  if (texClearWords(s.format, v, w, why) != TEX_OK) { lerr(l, E_NOTIMPL, W, "texClearWords: %s", why); return; }
  settle(l);
  undiscard(l, s.res);
  rectClear(l, &s, s.h, 0, w, n, r);
}
static void clearDSV(void *t, D3D12_CPU_DESCRIPTOR_HANDLE h, UINT flags, FLOAT depth, uint8_t st, UINT n, const D3D12_RECT *r) {
  static const char W[] = LIST("ClearDepthStencilView");
  GfxList *l = t; GfxSlot s;
  if (!rec(l, W)) return;
  if (l->type != 0) { lerr(l, E_INVALIDARG, W, "not a direct list"); return; }
  if (!flags || flags > 3 || (n && !r)) { lerr(l, E_INVALIDARG, W, "bad argument"); return; }
  if (!viewSlot(l, h, SLOT_DSV, &s, W)) return;
  if (!s.res) return;
  if (flags & s.flags) { lerr(l, E_INVALIDARG, W, "view is read only"); return; }
  if (!s.hs) flags &= ~2u;             // clearing a plane the format lacks is defined as ignored
  if (!flags) return;
  markConsumer(l);
  wroteSlot(l, &s);
  syncTex(l, s.res);                   // as in clearRTV
  float c[4] = {depth, (float)st, 0, 0};
  if (wholeRect(&s, n, r)) { pend(l, s, flags, c); return; }
  settle(l);
  undiscard(l, s.res);
  uint32_t dw[4] = {0}, sw[4] = {st, 0, 0, 0};
  if (s.res->tf.metal == 250u) {
    float dc = depth < 0.0f ? 0.0f : depth > 1.0f ? 1.0f : depth;
    dw[0] = (uint32_t)((double)dc * 65535.0 + 0.5);
  } else {
    memcpy(dw, &depth, 4);
  }
  uint32_t dplane = s.res->tf.metal == 260 ? 1u : 0u, splane = s.res->tf.metal == 260 ? 2u : 0u;
  if (flags & 1) rectClear(l, &s, s.h, dplane, dw, n, r);
  if (flags & 2) rectClear(l, &s, s.hs, splane, sw, n, r);
}
static void clearUAV(GfxList *l, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, void *res, const uint32_t *v, int isf, UINT n, const D3D12_RECT *rc, const char *W) {
  GfxResource *r = gfxAs(res, K_RESOURCE); GfxDevice *d = l->o.dev; GfxSlot s; memset(&s, 0, sizeof s); GfxDHeap *hp = NULL;
  if (!rec(l, W)) return;
  if (l->type == D3D12_COMMAND_LIST_TYPE_COPY || !r || !v || (n && !rc)) { lerr(l, E_INVALIDARG, W, "bad argument"); return; }
  if (!l->views || g.ptr < l->views->va || g.ptr >= l->views->va + l->views->bytes || (g.ptr - l->views->va) % l->views->stride) {
    lerr(l, E_INVALIDARG, W, "GPU handle %llx is outside the bound heap", (unsigned long long)g.ptr); return; }
  int live = 0, is_stencil = 0;
  int is_buf = (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
  uint32_t w[8] = {0};
  gfxLock(d);
  hp = gfxHeapAt(d, h.ptr, NULL);
  if (hp && hp->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && gfxGuestRead(d, h.ptr, w, 32)) {
    if (!is_buf && w[0] == XN_DESC_IMAGE_W0 && w[6] == ~w[4]) {
      // Image UAV clears look up format/level/slices directly by interned row (w[4]),
      // so descriptors raw-copied in guest memory without CopyDescriptors work cleanly.
      uint8_t is_uav = 0;
      if (w[4] > 0 && w[4] < d->cfg.view_rows && xn_ra_row_is_live(d->ra, w[4], w[5], &is_uav) && is_uav) {
        GfxRowMeta rm = d->row_meta[w[4]];
        s.kind = SLOT_IMAGE; s.uav = 1; s.row = w[4]; s.gen = w[5];
        s.res = rm.res; s.res_serial = rm.res_serial;
        s.format = rm.format; s.level = rm.level; s.slice = rm.slice; s.slices = rm.slices;
        is_stencil = rm.stencil != 0;
        live = (rm.res != NULL);
      }
    } else if (is_buf) {
      // Buffer UAV clears validate native V# words + metadata together (no shadow slots),
      // so both CopyDescriptors and raw guest-memory copies work cleanly.
      uint32_t bfmt = 0, braw = 0, bstride = 0, bser = 0;
      uint64_t bva = 0, bbytes = 0;
      if ((r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
          gfxDecodeBufUavDesc(w, r->va, r->desc.Width, &bfmt, &braw, &bstride, &bser, &bva, &bbytes) &&
          (bser == 0u || bser == r->serial)) {
        s.kind = SLOT_BUF; s.uav = 1; s.raw = (uint8_t)braw;
        s.stride = bstride;
        s.format = bfmt;
        s.res = bser ? r : NULL; s.res_serial = bser;
        s.va = bva; s.bytes = bbytes;
        live = 1;
      }
    }
  }
  gfxUnlock(d);
  if (!live || !s.uav ||
      (s.res ? s.res != r || s.res_serial != r->serial : s.kind != SLOT_BUF)) {
    lerr(l, E_INVALIDARG, W, "CPU handle %llx does not hold a live UAV of this resource", (unsigned long long)h.ptr); return; }
  recordResVa(l, r);
  if (l->views) recordDHeapVa(l, l->views);
  markConsumer(l);
  ExecClear c; memset(&c, 0, sizeof c);
  char why[96] = "";
  if (s.kind == SLOT_BUF && (s.raw || s.stride)) {
    if (isf) { lerr(l, E_INVALIDARG, W, "float clear of a raw or structured view"); return; }
    for (int i = 0; i < 4; i++) c.words[i] = v[0];
  } else if (!isf && s.format) {
    if (texClearBits(s.format, v, c.words, why) != TEX_OK) { lerr(l, E_NOTIMPL, W, "texClearBits: %s", why); return; }
  } else if (texClearWords(s.format, v, c.words, why) != TEX_OK) { lerr(l, E_NOTIMPL, W, "texClearWords: %s", why); return; }
  if (s.kind == SLOT_BUF) {
    if (n) { lerr(l, E_NOTIMPL, W, "rects on a buffer UAV"); return; }
    if (!s.bytes) return; // validated 0-element buffer UAV clear is a clean no-op (avoid 0-byte EXEC_OP_CLEAR)
    c.to_va = s.va; c.bytes = s.bytes;
    if (!s.raw && !s.stride) {
      uint32_t el = gfxElementBytes(s.format), k = el && el <= 16 && 16 % el == 0 ? el : 16;
      for (uint32_t at = k; at < 16; at += k) memcpy((uint8_t *)c.words + at, c.words, k);
    }
    settle(l);
    GFX_PUSH(l->clears, c); OP(l, EXEC_OP_CLEAR, l->clears.n - 1);
    return;
  }
  settle(l);
  if (n && !(c.rects = pushRects(l, &s, n, rc, &c.first_rect))) return;
  int st = is_stencil || (r->tf.stencil && s.format == 62);
  c.texture = st && r->stencil ? r->stencil : r->tex; c.level = (uint16_t)s.level;
  c.plane = r->tf.metal == 260 ? (st ? 2u : 1u) : 0u;
  uint32_t zs = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? gfxMip(r->desc.DepthOrArraySize, s.level) : s.slices;
  for (uint32_t i = 0; i < zs; i++) { c.slice = (uint16_t)(s.slice + i); GFX_PUSH(l->clears, c); OP(l, EXEC_OP_CLEAR, l->clears.n - 1); }
  // The clear writes r->tex directly (its row was live at record time, maybe not at submit).
  wroteSlot(l, &s); undiscard(l, r); syncTex(l, r);
}
static void clearUint(void *t, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, void *r, const UINT *v, UINT n, const D3D12_RECT *rc) {
  clearUAV(t, g, h, r, v, 0, n, rc, LIST("ClearUnorderedAccessViewUint"));
}
static void clearFloat(void *t, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, void *r, const FLOAT *v, UINT n, const D3D12_RECT *rc) {
  uint32_t w[4];
  if (v) memcpy(w, v, 16);
  clearUAV(t, g, h, r, v ? w : NULL, 1, n, rc, LIST("ClearUnorderedAccessViewFloat"));
}

// labels
static HRESULT label(GfxList *l, uint64_t va, uint32_t bytes, uint64_t v, uint32_t clock, const char *W) {
  if (!rec(l, W)) return E_FAIL;
  if ((bytes != 4 && bytes != 8) || !va || va & 3) return lerr(l, E_INVALIDARG, W, "va %llx bytes %u", (unsigned long long)va, bytes);
  recordVaSpan(l, va, bytes);
  settle(l);
  GFX_PUSH(l->labels, (ExecLabel){va, v, bytes, clock}); OP(l, EXEC_OP_LABEL, l->labels.n - 1);
  return S_OK;
}
HRESULT gfxListWriteLabel(void *list, uint64_t va, uint32_t bytes, uint64_t v) {
  GfxList *l = gfxAs(list, K_LIST);
  return l ? label(l, va, bytes, v, 0, "gfxListWriteLabel") : E_INVALIDARG;
}
HRESULT gfxListWriteClock(void *list, uint64_t va) {
  GfxList *l = gfxAs(list, K_LIST);
  return l ? label(l, va, 8, 0, 1, "gfxListWriteClock") : E_INVALIDARG;
}
HRESULT gfxListWaitValue(void *list, uint64_t va, uint32_t bytes, uint32_t func, uint64_t mask, uint64_t value) {
  static const char W[] = "ID3D12GraphicsCommandList::WaitValueX";
  GfxList *l = gfxAs(list, K_LIST);
  if (!l) return E_INVALIDARG;
  if (!rec(l, W)) return E_FAIL;
  if ((bytes != 4 && bytes != 8) || !va || (va & 3)) return lerr(l, E_INVALIDARG, W, "va %llx bytes %u", (unsigned long long)va, bytes);
  if (func == 8) return S_OK; // D3D12_COMPARISON_FUNC_ALWAYS
  ExecCmp c;
  switch (func) {
    case 3: c = EXEC_CMP_EQ; break;
    case 5: c = EXEC_CMP_GT; break;
    case 6: c = EXEC_CMP_NE; break;
    case 7: c = EXEC_CMP_GE; break;
    default: return lerr(l, E_NOTIMPL, W, "comparison %u", func);
  }
  settle(l);
  GFX_PUSH(l->waits, ((GfxListWait){l->ops.n, bytes, va, mask, value, c}));
  return S_OK;
}
// Known gap: console DispatchX launches compute waves in order when its out-of-order flag is 0. Here only
// USE_THREAD_DIMENSIONS (0x20) is read, and consecutive DispatchX calls without a barrier get none between them.
// A barrier after every dispatch would cost far more (+136 ms on one captured frame) than the picture gains.
void gfxListDispatchX(void *list, uint32_t x, uint32_t y, uint32_t z, uint32_t flags) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !rec(l, "ID3D12GraphicsCommandList::DispatchX")) return;
  uint32_t use_threads = (flags & 0x20u) != 0u; // RDNA2 COMPUTE_DISPATCH_INITIATOR.USE_THREAD_DIMENSIONS
  uint32_t max_dim = use_threads ? 0x40000000u : (l->o.dev->cfg.lazy_pso ? 0x1000000u : 65535u);
  if (x > max_dim || y > max_dim || z > max_dim) {
    lerr(l, E_INVALIDARG, "DispatchX", "%u x %u x %u (flags=0x%x)", x, y, z, flags);
    return;
  }
  if (x && y && z && readyDispatch(l, "DispatchX"))
    dispatch(l, (ExecDispatch){.flags = use_threads ? EXEC_DRAW_THREADS : 0u, .count = {x, y, z}});
}
HRESULT gfxListBlitUpscale(void *list, void *src_res, uint32_t sw, uint32_t sh, void *dst_res, uint32_t dw, uint32_t dh) {
  static const char W[] = "gfxListBlitUpscale";
  GfxList *l = gfxAs(list, K_LIST);
  GfxResource *sr = gfxAs(src_res, K_RESOURCE), *dr = gfxAs(dst_res, K_RESOURCE);
  if (!l || !sr || !dr || !sr->tex || !dr->tex) return E_INVALIDARG;
  if (!rec(l, W)) return E_FAIL;
  if (!sw) sw = (uint32_t)sr->desc.Width;
  if (!sh) sh = sr->desc.Height;
  if (!dw) dw = (uint32_t)dr->desc.Width;
  if (!dh) dh = dr->desc.Height;
  if (!sw || !sh || !dw || !dh) return E_INVALIDARG;
  recordResVa(l, sr); recordResVa(l, dr);
  syncTex(l, sr); syncTex(l, dr);
  markConsumer(l);
  settle(l);
  ExecCopy c = {.kind = EXEC_COPY_BLIT, .from_texture = sr->tex, .to_texture = dr->tex,
                .size = {sw, sh, 1}, .to_origin = {dw, dh, 1}};
  tmOver(l, dr, 0);
  GFX_PUSH(l->copies, c);
  OP(l, EXEC_OP_COPY, l->copies.n - 1);
  wroteSome(l, dr, GFX_WHOLE_SCALE); undiscard(l, dr);
  return S_OK;
}
HRESULT gfxListScale(void *list, const GfxScale *p) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !p) return E_INVALIDARG;
  GfxResource *c = gfxAs(p->color, K_RESOURCE), *o = gfxAs(p->output, K_RESOURCE),
              *z = gfxAs(p->depth, K_RESOURCE), *m = gfxAs(p->motion, K_RESOURCE),
              *r = gfxAs(p->reactive, K_RESOURCE);
  if (!c || !o || !z || !m || !c->tex || !o->tex || !z->tex || !m->tex) return E_INVALIDARG;
  if (!rec(l, "gfxListScale")) return E_FAIL;
  recordResVa(l, c); recordResVa(l, o); recordResVa(l, z); recordResVa(l, m);
  syncTex(l, c); syncTex(l, o); syncTex(l, z); syncTex(l, m);
  if (r) { recordResVa(l, r); syncTex(l, r); }
  markConsumer(l);
  settle(l);
  ExecCopy x = {.kind = EXEC_COPY_SCALE, .from_texture = c->tex, .to_texture = o->tex,
                .size = {p->in[0], p->in[1], 1}, .to_origin = {p->out[0], p->out[1], 1},
                .from_va = z->tex | ((uint64_t)m->tex << 32), .to_va = (r && r->tex) ? r->tex : 0, .fill = p->flags};
  // The FFX frameTimeDelta (ms) float bits ride in the unused high 32 bits of to_va (EXEC_COPY_SCALE only:
  // every consumer masks the reactive handle to 32 bits; replay.m keeps the high bits when it remaps the handle).
  // 0 (0.0f): not supplied, exec falls back to the CPU present interval.
  uint32_t ftd_bits = 0u;
  memcpy(&ftd_bits, &p->frame_time_delta_ms, 4);
  x.to_va |= (uint64_t)ftd_bits << 32;
  memcpy(&x.bytes, p->jitter, 8);
  memcpy(&x.row_bytes, p->motion_scale, 8);
  memcpy(&x.from_origin[0], &p->pre_exposure, 4);
  // Scale is 2D. Pack camera parameters in the remaining unused origin
  // fields without changing the ExecCopy capture layout.
  if (p->camera[0] || p->camera[1] || p->camera[2]) {
    memcpy(&x.from_origin[1], p->camera, 8);
    memcpy(&x.to_origin[2], &p->camera[2], 4);
  }
  tmOver(l, o, 0);
  GFX_PUSH(l->copies, x);
  OP(l, EXEC_OP_COPY, l->copies.n - 1);
  wroteSome(l, o, GFX_WHOLE_SCALE); undiscard(l, o);
  return S_OK;
}
static void writeImmediate(void *t, UINT n, const void *p, const void *modes) {
  static const char W[] = "ID3D12GraphicsCommandList2::WriteBufferImmediate";
  GfxList *l = t;
  typedef struct { UINT64 dst; UINT value; } Param;
  if (!rec(l, W)) return;
  if (n && !p) { lerr(l, E_INVALIDARG, W, "null parameters"); return; }
  for (UINT i = 0; i < n; i++) {
    UINT m = modes ? ((const UINT *)modes)[i] : 0;
    if (m == 1) { lerr(l, E_NOTIMPL, W, "MARKER_IN (a label op orders after prior work)"); return; }
    label(l, ((const Param *)p)[i].dst, 4, ((const Param *)p)[i].value, 0, W);
  }
}
static void predication(void *t, void *b, UINT64 off, UINT op) {
  GfxList *l = t;
  if (rec(l, LIST("SetPredication")) && b) lerr(l, E_NOTIMPL, LIST("SetPredication"), "not implemented");   // null = predication off, the only supported state
}
static void protectedSession(void *t, void *s) {
  static const char W[] = "ID3D12GraphicsCommandList3::SetProtectedResourceSession";
  GfxList *l = t;
  if (rec(l, W) && s) lerr(l, E_NOTIMPL, W, "not implemented");
}
// Debug annotations carry no rendering semantics.
static void marker(void *t, UINT a, const void *b, UINT c) {}
static void endEvent(void *t) {}

#define NO(name, where, ...) static void name(void *t, ##__VA_ARGS__) { if (rec(t, where)) lerr(t, E_NOTIMPL, where, "not implemented"); }
NO(noCopyTiles, LIST("CopyTiles"), void *a, const void *b, const void *c, void *d, UINT64 e, UINT f)
NO(noResolve, LIST("ResolveSubresource"), void *a, UINT b, void *c, UINT d, UINT e)
NO(noBundle, LIST("ExecuteBundle"), void *a)
NO(noSO, LIST("SOSetTargets"), UINT a, UINT b, const void *c)
// DiscardResource counters (relaxed; [DISCARD] once at exit by gfxDiscardReport): calls recorded, honoured
// (the discard took effect), pass_ended (it ended the open render pass: one more encoder).
static _Atomic uint64_t g_discard_calls, g_discard_honoured, g_discard_pass_ended;
void gfxDiscardReport(const char *why) {
  static _Atomic int done;
  if (atomic_exchange_explicit(&done, 1, memory_order_relaxed)) return;
  fprintf(stderr, "[DISCARD] calls=%llu honoured=%llu pass_ended=%llu (%s)\n",
          (unsigned long long)atomic_load_explicit(&g_discard_calls, memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_discard_honoured, memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_discard_pass_ended, memory_order_relaxed), why ? why : "-");
}
static void discardResource(void *t, void *res, const void *region) {
  static const char W[] = LIST("DiscardResource");
  GfxList *l = t;
  if (!rec(l, W)) return;
  GfxResource *r = gfxAs(res, K_RESOURCE);
  if (!r) { lerr(l, E_INVALIDARG, W, "bad resource"); return; }
  atomic_fetch_add_explicit(&g_discard_calls, 1, memory_order_relaxed);
  if (region != NULL || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
  atomic_fetch_add_explicit(&g_discard_honoured, 1, memory_order_relaxed);
  markConsumer(l);
  if (l->pass >= 0) {
    int bound = (l->ds.res == r);
    for (uint32_t i = 0; !bound && i < l->nrt; i++) if (l->rt[i].res == r) bound = 1;
    if (bound) { l->pass = -1; atomic_fetch_add_explicit(&g_discard_pass_ended, 1, memory_order_relaxed); }
  }
  uint32_t kept = 0;
  for (uint32_t i = 0; i < l->pend.n; i++)
    if (l->pend.v[i].s.res != r) l->pend.v[kept++] = l->pend.v[i];
  l->pend.n = kept;
  markDiscarded(l, r);
}
// occlusion queries: draws between Begin and End carry the slot, the executor counts their passing samples
static void qhDestroy(GfxObj *o) { free(((GfxQueryHeap *)o)->inside); free(o); }
static const ID3D12CommandSignatureVtbl qhvt = {GFX_VT_CHILD};   // same slots as ID3D12QueryHeap: Pageable, no methods
HRESULT gfxCreateQueryHeap(void *This, const void *desc, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateQueryHeap";
  GfxDevice *d = This;
  if (out) *out = NULL;
  uint32_t q[3];                                       // D3D12_QUERY_HEAP_DESC: Type, Count, NodeMask
  if (!desc) return gfxRefuse(d, E_INVALIDARG, W, "no desc");
  memcpy(q, desc, sizeof q);
  if (!q[1] || q[2] > 1) return gfxRefuse(d, E_INVALIDARG, W, "count %u node %u", q[1], q[2]);
  uint32_t base = 0, slots = q[0] == 0 ? q[1] : 0;     // D3D12_QUERY_HEAP_TYPE_OCCLUSION
  gfxLock(d);
  int full = slots > GFX_QUERY_SLOTS - d->query_slots;
  if (!full) { base = d->query_slots; d->query_slots += slots; }
  gfxUnlock(d);
  fprintf(stderr, "[QUERY_HEAP] type=%u count=%u base=%u%s\n", q[0], q[1], base,
          full ? " REFUSED: no slots left" : slots ? "" : " (nothing counts into this type)");
  if (full) return gfxRefuse(d, E_OUTOFMEMORY, W, "%u occlusion slots asked, %u left", slots, GFX_QUERY_SLOTS - d->query_slots);
  GfxQueryHeap *h = calloc(1, sizeof *h);
  if (!h) return E_OUTOFMEMORY;
  h->type = q[0]; h->count = q[1]; h->base = base; h->slots = slots;
  if (slots && !(h->inside = calloc(slots, sizeof *h->inside))) { free(h); return E_OUTOFMEMORY; }
  gfxObjInit(&h->o, d, K_QHEAP, &qhvt, qhDestroy);
  return out ? gfxObjOut(&h->o, id, out) : (gfxRelease(h), S_FALSE);
}
// Slot + 1, or 0 after a message: only occlusion (0) and binary occlusion (1) queries exist here.
static uint32_t querySlot(GfxList *l, void *heap, UINT type, UINT index, const char *W) {
  GfxQueryHeap *h = gfxAs(heap, K_QHEAP);
  if (h && type <= 1u && index < h->slots) return h->base + index + 1u;
  if (atomic_fetch_add_explicit(&l->o.dev->query_bad, 1, memory_order_relaxed) < 16u)
    fprintf(stderr, "[QUERY_BAD] %s heap=%p type=%u index=%u slots=%u: not carried out\n", W, heap, type, index, h ? h->slots : 0u);
  return 0;
}
static void queryBad(GfxList *l, uint64_t n) { atomic_fetch_add_explicit(&l->o.dev->query_bad, n, memory_order_relaxed); }
// The alarm: n results that the game never gets, or gets wrong. One result can stand under two kinds.
static void queryLost(uint32_t n, const char *kind, UINT type, UINT index) { xnAlarmBad(XN_ALARM_QUERY_UNANSWERED, kind, n, "type %u, number %u, %u results", type, index, n); }
// Metal counts a draw into one slot only. The game keeps one query open around all others of a frame, numbered right
// before them: its answer is its own count plus those of the n slots after it, added up when it is resolved.
// A query counts from zero, whatever its slot still holds. The zeroing ends the open pass, so a slot that follows
// the ones already zeroed joins them (the game: one zeroing a frame): nothing has counted into it since.
static void queryZero(GfxList *l, uint32_t slot) {
  if (l->query_zero) {
    uint32_t *at = &l->ops.v[l->query_zero - 1u].at;
    if (slot == (*at & 0xffffu) + (*at >> 16) + 1u) { *at += 1u << 16; return; }
  }
  settle(l);
  OP(l, EXEC_OP_QUERY_ZERO, slot);
  if (l->err != S_OK) return;
  l->query_zero = l->ops.n;
  ExecBarrier e; memset(&e, 0, sizeof e);
  gfxBarrierInclude(&e, NULL, 1);
  e.after |= EXEC_STAGE_COMPUTE; e.before |= EXEC_STAGE_ALL;
  pushBarrierRanges(l, e, NULL);
}
// With QUERIES_TOLD nothing is counted and every query is answered "visible", so a lamp can glow through a wall.
// Each list keeps the query mode it had when recording began.
static int toldVisible(GfxList *l, uint64_t va, uint32_t n, int binary) {
  uint64_t v[64], bad = 0;
  for (uint32_t i = 0; i < 64u; i++) v[i] = binary ? 1u : 1000000u;
  for (uint32_t i = 0; i < n; i += 64u)
    if (!memHostWrite(l->o.dev->mem, va + 8ull * i, v, 8ull * (n - i < 64u ? n - i : 64u), &bad)) return 0;
  return 1;
}
static void beginQuery(void *t, void *heap, UINT type, UINT index) {
  GfxList *l = t;
  if (!rec(l, LIST("BeginQuery"))) { queryBad(l, 1); queryLost(1, "BeginQuery in a list that is closed or refused", type, index); return; }
  if (l->query_told) return;
  uint32_t q = querySlot(l, heap, type, index, "BeginQuery");
  if (!q) { l->query = 0; queryLost(1, "BeginQuery on a heap, type or number we don't have", type, index); return; }
  const uint32_t outer = l->query ? l->query : l->query_outer, inside = l->query ? 0u : l->query_inside;
  if (outer) {
    if ((l->query && l->query_outer) || q != outer + inside + 1u) {
      l->query_missed = 1;
      if (atomic_fetch_add_explicit(&l->o.dev->query_bad, 1, memory_order_relaxed) < 16u)
        fprintf(stderr, "[QUERY_BAD] BeginQuery slot %u inside slot %u with %u before it: the outer count misses it\n", q - 1u, outer - 1u, inside);
    } else if (l->query) { l->query_outer = l->query; l->query_inside = 0; }
  }
  l->query = q; l->query_drew = 0;
  queryZero(l, q - 1u);
}
static void endQuery(void *t, void *heap, UINT type, UINT index) {
  GfxList *l = t;
  if (!rec(l, LIST("EndQuery"))) { queryBad(l, 1); queryLost(1, "EndQuery in a list that is closed or refused", type, index); return; }
  if (l->query_told) return;
  uint32_t q = querySlot(l, heap, type, index, "EndQuery");
  if (!q) { queryLost(1, "EndQuery on a heap, type or number we don't have", type, index); return; }
  uint32_t inside = 0;
  if (q == l->query) {
    if (!l->query_drew) atomic_fetch_add_explicit(&l->o.dev->query_empty, 1, memory_order_relaxed);
    if (l->query_outer && q == l->query_outer + l->query_inside + 1u) l->query_inside++;
    l->query = l->query_drew = 0;
  } else if (!l->query && q == l->query_outer) {
    inside = l->query_inside;
    l->query_outer = l->query_inside = 0;
    if (l->query_missed) queryLost(1, "wrong count, a query around others misses draws", type, index);
    l->query_missed = 0;
  } else { queryBad(l, 1); queryLost(1, "EndQuery on a query that is not open", type, index); return; }   // ends a query that is not open
  atomic_store_explicit(&((GfxQueryHeap *)heap)->inside[index], (uint16_t)inside, memory_order_relaxed);
  atomic_fetch_add_explicit(&l->o.dev->query_ended, 1, memory_order_relaxed);
}
static void resolveQuery(void *t, void *heap, UINT type, UINT first, UINT n, void *dst, UINT64 off) {
  static const char W[] = LIST("ResolveQueryData");
  GfxList *l = t;
  if (!n) return;
  atomic_fetch_add_explicit(&l->o.dev->query_asked, n, memory_order_relaxed);
  xnAlarmLooked(XN_ALARM_QUERY_UNANSWERED, n);
  if (!rec(l, W)) { queryBad(l, n); queryLost(n, "result never written, its list is closed or refused", type, first); return; }
  GfxQueryHeap *h = gfxAs(heap, K_QHEAP);
  if (!querySlot(l, heap, type, first, "ResolveQueryData")) { queryBad(l, n - 1u); queryLost(n, "result never written, from a heap, type or number we don't have", type, first); return; }
  if (n > h->slots - first || off & 7) { queryBad(l, n); queryLost(n, "result never written, its range or place is not valid", type, first); lerr(l, E_INVALIDARG, W, "queries [%u +%u] of %u, offset %llu", first, n, h->slots, (unsigned long long)off); return; }
  GfxResource *r = buffer(l, dst, off, 8ull * n, W);
  if (!r) { queryBad(l, n); queryLost(n, "result never written, its destination is not known", type, first); return; }
  atomic_fetch_add_explicit(&l->o.dev->query_done, n, memory_order_relaxed);
  if (l->query_told) {
    if (!toldVisible(l, r->va + off, n, type == 1u)) queryLost(n, "result never written, its destination can't be written by the processor", type, first);
    return;
  }
  xnAlarmOpen(XN_ALARM_QUERY_UNANSWERED, n);   // until the GPU is told to write them (exec_metal.m EXEC_OP_RESOLVE)
  recordResVa(l, r);
  markConsumer(l);
  settle(l);
  uint64_t k = atomic_fetch_add_explicit(&l->o.dev->query_resolves, 1, memory_order_relaxed);
  if (k < 8u) fprintf(stderr, "[QUERY_RESOLVE] f3d=%llu first=%u n=%u type=%u to=%llx heap_type=%u\n", (unsigned long long)xnProf3dFrame(),
                      h->base + first, n, type, (unsigned long long)(r->va + off), r->heap ? r->heap->desc.Properties.Type : r->props.Type);
  uint32_t inside = atomic_load_explicit(&h->inside[first], memory_order_relaxed);
  if (inside >= n) { queryBad(l, 1); queryLost(1, "wrong count, a query around others was asked for without them", type, first); inside = n - 1u; }   // the counts inside were resolved apart from their outer query
  GFX_PUSH(l->resolves, ((ExecResolve){.first = h->base + first, .count = n, .to_va = r->va + off, .binary = type == 1u, .inside = inside}));
  OP(l, EXEC_OP_RESOLVE, l->resolves.n - 1);
  l->query_zero = 0;   // zeroing more slots with the earlier ones would now be before this read
  // The results can be read, and nothing after this counts into the slots before they are copied.
  ExecBarrier e; memset(&e, 0, sizeof e);
  gfxBarrierInclude(&e, NULL, 1);
  e.after |= EXEC_STAGE_COMPUTE; e.before |= EXEC_STAGE_ALL;
  pushBarrierRanges(l, e, NULL);
}
void gfxQueryReport(void *dev, const char *why) {
  GfxDevice *d = gfxAs(dev, K_DEVICE);
  if (!d) return;
  uint64_t written = 0, lost = 0;
  execQueryResults(&written, &lost);
  fprintf(stderr, "[QUERIES] %s: slots=%u results: asked=%llu recorded=%llu written=%llu no_address=%llu; ended=%llu empty=%llu draws=%llu resolves=%llu bad=%llu\n", why, d->query_slots,
          (unsigned long long)atomic_load(&d->query_asked), (unsigned long long)atomic_load(&d->query_done), (unsigned long long)written, (unsigned long long)lost,
          (unsigned long long)atomic_load(&d->query_ended), (unsigned long long)atomic_load(&d->query_empty), (unsigned long long)atomic_load(&d->query_draws),
          (unsigned long long)atomic_load(&d->query_resolves), (unsigned long long)atomic_load(&d->query_bad));
}
#define L1 "ID3D12GraphicsCommandList1::"
#define L4 "ID3D12GraphicsCommandList4::"
NO(noAtomic, L1 "AtomicCopyBufferUINT", void *a, UINT64 b, void *c, UINT64 d, UINT e, void *const *f, const void *g)
NO(noAtomic64, L1 "AtomicCopyBufferUINT64", void *a, UINT64 b, void *c, UINT64 d, UINT e, void *const *f, const void *g)
NO(noSamplePos, L1 "SetSamplePositions", UINT a, UINT b, void *c)
NO(noResolveR, L1 "ResolveSubresourceRegion", void *a, UINT b, UINT c, UINT d, void *e, UINT f, void *g, UINT h, UINT i)
NO(noInstMask, L1 "SetViewInstanceMask", UINT a)
NO(noBeginRP, L4 "BeginRenderPass", UINT a, const void *b, const void *c, UINT d)
NO(noEndRP, L4 "EndRenderPass")
NO(noInitMeta, L4 "InitializeMetaCommand", void *a, const void *b, SIZE_T c)
NO(noExecMeta, L4 "ExecuteMetaCommand", void *a, const void *b, SIZE_T c)

// Metal 4 HW Raytracing Acceleration Structure recording (D3D12 DXR + guest BVH builder)
typedef struct {
  uint32_t Type;            // 0 = TRIANGLES, 1 = PROCEDURAL_PRIMITIVE_AABBS
  uint32_t Flags;           // D3D12_RAYTRACING_GEOMETRY_FLAGS
  uint64_t Transform3x4;
  uint32_t IndexFormat;
  uint32_t VertexFormat;
  uint32_t IndexCount;
  uint32_t VertexCount;
  uint64_t IndexBuffer;
  uint64_t VertexBufferAddr;
  uint64_t VertexBufferStride;
} D3D12RtGeomDesc;

typedef struct {
  uint64_t DestAccelerationStructureData;
  uint32_t Type;            // 0 = TOP_LEVEL, 1 = BOTTOM_LEVEL
  uint32_t Flags;           // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS
  uint32_t NumDescs;
  uint32_t DescsLayout;     // 0 = ARRAY, 1 = ARRAY_OF_POINTERS
  uint64_t DescsPtr;        // InstanceDescs (TLAS GPU VA) or pGeometryDescs/ppGeometryDescs (BLAS CPU VA)
  uint64_t SourceAccelerationStructureData;
  uint64_t ScratchAccelerationStructureData;
} D3D12BuildASDesc;

static int validateBuildASDesc(const D3D12BuildASDesc *bd) {
  if (!bd || !bd->DestAccelerationStructureData) return 0;
  if ((bd->DestAccelerationStructureData & 0xffull) != 0ull) return 0;
  if (bd->Type > 1u || bd->DescsLayout > 1u) return 0;
  uint32_t maxN = (bd->Type == 0u) ? (1u << 20) : 65536u;
  if (bd->NumDescs > maxN) return 0;
  return 1;
}

static HRESULT recordBuildASDesc(GfxList *l, const D3D12BuildASDesc *bd, int ptrs_in_guest, uint32_t builder) {
  if (!l || !validateBuildASDesc(bd)) return E_INVALIDARG;
  if (!rec(l, L4 "BuildRaytracingAccelerationStructure")) return E_FAIL;
  markConsumer(l);
  GfxDevice *d = l->o.dev;
  ExecBuildAS eb = {0};
  eb.dst_va = bd->DestAccelerationStructureData & 0xffffffff00ull;
  eb.src_va = bd->SourceAccelerationStructureData & 0xffffffff00ull;
  if (eb.dst_va) recordVaSpan(l, eb.dst_va, 256u);
  if (eb.src_va) recordVaSpan(l, eb.src_va, 256u);
  if (bd->ScratchAccelerationStructureData) recordVaSpan(l, bd->ScratchAccelerationStructureData, 256u);
  eb.type = bd->Type;
  eb.flags = bd->Flags;
  if (bd->Type == 0u) {
    // Top-level acceleration structure (TLAS): both ARRAY_OF_POINTERS and ordinary instance
    // arrays embed BLAS GPU VAs read indirectly by the GPU.
    eb.instances_va = bd->DescsPtr;
    eb.instance_count = bd->NumDescs;
    eb.is_ptr_array = (bd->DescsLayout == 1u) ? 1u : 0u;
    l->has_indirect_va = 1;
    if (eb.instances_va && eb.instance_count) recordVaSpan(l, eb.instances_va, (uint64_t)eb.instance_count * (eb.is_ptr_array ? 8ull : 64ull));
  } else {
    // Bottom-level acceleration structure (BLAS)
    uint32_t n = bd->NumDescs;
    if (!((bd->DestAccelerationStructureData | bd->SourceAccelerationStructureData) & ~0xffffffff00ull))
      eb.blas_builder = builder;
    eb.first_geom = l->rt_geoms.n;
    uint32_t primBase = 0u;
    int unsupported = (n == 0u || !bd->DescsPtr);
    for (uint32_t i = 0; !unsupported && i < n; i++) {
      D3D12RtGeomDesc gd = {0};
      int ok = 0;
      if (ptrs_in_guest) {
        uint64_t gva = bd->DescsPtr;
        if (bd->DescsLayout == 1u) {
          if (gfxGuestRead(d, bd->DescsPtr + (uint64_t)i * 8ull, &gva, 8) && gva) {
            ok = gfxGuestRead(d, gva, &gd, sizeof gd);
          }
        } else {
          gva = bd->DescsPtr + (uint64_t)i * sizeof(D3D12RtGeomDesc);
          ok = gfxGuestRead(d, gva, &gd, sizeof gd);
        }
      } else {
        const D3D12RtGeomDesc *gp = NULL;
        if (bd->DescsLayout == 1u) {
          const D3D12RtGeomDesc *const *pp = (const D3D12RtGeomDesc *const *)(uintptr_t)bd->DescsPtr;
          gp = pp ? pp[i] : NULL;
        } else {
          gp = &((const D3D12RtGeomDesc *)(uintptr_t)bd->DescsPtr)[i];
        }
        if (gp) { gd = *gp; ok = 1; }
      }
      if (!ok) {
        // Push an empty geometry slot so subsequent GeometryIndex values remain 1:1 aligned.
        GFX_PUSH(l->rt_geoms, ((ExecRtGeom){.prim_base = primBase}));
        continue;
      }
      if (gd.Type != 0u) {
        // Procedural AABB geometry: invalidate BLAS via geom_count=0 so HW RT falls back to software BVH4.
        unsupported = 1;
        break;
      }
      ExecRtGeom eg = {
        .vertex_va = gd.VertexBufferAddr,
        .vertex_stride = gd.VertexBufferStride,
        .vertex_count = gd.VertexCount,
        .vertex_format = gd.VertexFormat,
        .index_va = gd.IndexBuffer,
        .index_count = gd.IndexCount,
        .index_format = gd.IndexFormat,
        .transform_va = gd.Transform3x4,
        .geom_flags = gd.Flags,
        .prim_base = primBase,
      };
      uint32_t tris = (gd.IndexBuffer && gd.IndexCount >= 3u) ? (gd.IndexCount / 3u)
                    : (gd.VertexCount >= 3u ? (gd.VertexCount / 3u) : 0u);
      primBase += tris;
      if (eb.blas_builder && eg.vertex_format == 16 && eg.vertex_va >= 32)
        recordVaSpan(l, eg.vertex_va - 32, 32);
      uint64_t stride = eb.blas_builder ? eg.vertex_stride & 0x7fffu : eg.vertex_stride;
      if (eg.vertex_va) recordVaSpan(l, eg.vertex_va, eg.vertex_count && stride ? (uint64_t)eg.vertex_count * stride : 1u);
      if (eg.index_va) recordVaSpan(l, eg.index_va, eg.index_count ? (uint64_t)eg.index_count * (eg.index_format == DXGI_FORMAT_R32_UINT ? 4ull : 2ull) : 1u);
      if (eg.transform_va) recordVaSpan(l, eg.transform_va, 48u);
      GFX_PUSH(l->rt_geoms, eg);
    }
    if (unsupported) {
      // Roll back pushed geoms and STILL record EXEC_OP_BUILD_AS with geom_count=0 to invalidate stale BLAS.
      l->rt_geoms.n = eb.first_geom;
      eb.geom_count = 0u;
    } else {
      eb.geom_count = l->rt_geoms.n - eb.first_geom;
    }
  }
  l->pass = -1;
  uint32_t at = l->build_as.n;
  GFX_PUSH(l->build_as, eb);
  GFX_PUSH(l->ops, (ExecOp){EXEC_OP_BUILD_AS, at});
  return S_OK;
}

HRESULT gfxListBuildASGuest(void *list, uint64_t desc_guest_va) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !desc_guest_va) return E_INVALIDARG;
  D3D12BuildASDesc bd = {0};
  if (!gfxGuestRead(l->o.dev, desc_guest_va, &bd, sizeof bd)) return E_INVALIDARG;
  return recordBuildASDesc(l, &bd, 1, EXEC_RT_BUILDER_NONE);
}


// console batched desc2 has the postbuild count at +48 and the guest pointer at +56.
// Snapshot the CPU array now. The GPU writes each result in command-list order.
void gfxListPostBuildAS(void *list, uint64_t desc, uint32_t count, uint64_t post) {
  GfxList *l = gfxAs(list, K_LIST);
  uint64_t source;
  if (!l || !post || !gfxGuestRead(l->o.dev, desc, &source, 8)) return;
  for (uint32_t j = 0; j < count && j < 16; ++j) {
    struct { uint64_t dst; uint32_t kind, pad; } q;
    if (!gfxGuestRead(l->o.dev, post + j * 16ull, &q, sizeof q) ||
        q.kind || !q.dst || (q.dst & 7u)) continue;
    recordVaSpan(l, q.dst, 8);
    uint32_t at = l->copy_as.n;
    GFX_PUSH(l->copy_as, (ExecCopyAS){.dst_va = q.dst, .src_va = source, .mode = EXEC_RT_WRITE_COMPACT_SIZE});
    GFX_PUSH(l->ops, (ExecOp){EXEC_OP_COPY_AS, at});
  }
}

HRESULT gfxListBuilderAS(void *list, uint32_t count, uint64_t descs_guest_va, uint32_t stride, uint32_t builder, int postbuild) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !descs_guest_va || !count) return E_INVALIDARG;
  if (stride < sizeof(D3D12BuildASDesc)) stride = sizeof(D3D12BuildASDesc);
  static _Atomic int g_logged_clamp = 0, g_logged_reject = 0;
  if (count > 4096u) {
    if (atomic_exchange_explicit(&g_logged_clamp, 1, memory_order_relaxed) == 0) {
      fprintf(stderr, "[HW_RT] batched AS build count=%u clamped to 4096\n", count);
    }
    count = 4096u;
  }
  for (uint32_t i = 0; i < count; i++) {
    D3D12BuildASDesc bd = {0};
    if (!gfxGuestRead(l->o.dev, descs_guest_va + (uint64_t)i * (uint64_t)stride, &bd, sizeof bd)) continue;
    if (!validateBuildASDesc(&bd)) {
      if (atomic_exchange_explicit(&g_logged_reject, 1, memory_order_relaxed) == 0) {
        fprintf(stderr, "[HW_RT] rejected batched AS desc[%u] dst=0x%llx type=%u layout=%u ndescs=%u stride=%u\n",
                i, (unsigned long long)bd.DestAccelerationStructureData, bd.Type, bd.DescsLayout, bd.NumDescs, stride);
      }
      continue;
    }
    if (recordBuildASDesc(l, &bd, 1, builder) == S_OK && stride == 80 &&
        builder == EXEC_RT_BUILDER_BUILD && postbuild) {
      uint64_t desc = descs_guest_va + (uint64_t)i * stride;
      struct { uint32_t count, pad; uint64_t ptr; } info;
      if (gfxGuestRead(l->o.dev, desc + 48, &info, sizeof info) && info.count)
        gfxListPostBuildAS(list, desc, info.count, info.ptr);
    }
  }
  return S_OK;
}

HRESULT gfxListCopyAS(void *list, uint64_t dst_va, uint64_t src_va, uint32_t mode) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || !dst_va || !src_va) return E_INVALIDARG;
  if (mode != EXEC_RT_COPY_CLONE && mode != EXEC_RT_COPY_COMPACT && mode != EXEC_RT_COPY_DESERIALIZE) return S_OK;
  if (!rec(l, L4 "CopyRaytracingAccelerationStructure")) return E_FAIL;
  recordVaSpan(l, dst_va & 0xffffffff00ull, 256u);
  recordVaSpan(l, src_va & 0xffffffff00ull, 256u);
  markConsumer(l);
  l->pass = -1;
  uint32_t at = l->copy_as.n;
  GFX_PUSH(l->copy_as, (ExecCopyAS){.dst_va = dst_va & 0xffffffff00ull, .src_va = src_va & 0xffffffff00ull, .mode = mode, .pad = 0u});
  GFX_PUSH(l->ops, (ExecOp){EXEC_OP_COPY_AS, at});
  return S_OK;
}

static void buildAS(void *t, const void *desc, UINT npost, const void *post) {
  (void)npost; (void)post;
  GfxList *l = t;
  if (!l || !desc) return;
  D3D12BuildASDesc bd = {0};
  if (!gfxGuestRead(l->o.dev, (uint64_t)(uintptr_t)desc, &bd, sizeof bd)) return;
  (void)recordBuildASDesc(l, &bd, 1, EXEC_RT_BUILDER_NONE);
}
static void emitAS(void *t, const void *desc, UINT nsrc, const UINT64 *srcs) {
  (void)t; (void)desc; (void)nsrc; (void)srcs;
}
static void copyAS(void *t, UINT64 dst, UINT64 src, UINT mode) {
  (void)gfxListCopyAS(t, dst, src, mode);
}
NO(noPso1, L4 "SetPipelineState1", void *a)
NO(noRays, L4 "DispatchRays", const void *a)
NO(noRateImg, "ID3D12GraphicsCommandList5::RSSetShadingRateImage", void *a)

// persistent background async PSO pools (2-tier priority: urgent vs background)
// Each pool maintains an urgent deque (actively awaited at the ExecuteCommandLists cold-PSO gate)
// and a background FIFO (speculative SetPipelineState / recording-time compiles).
// Dedicated urgent-only workers (QOS_CLASS_USER_INTERACTIVE) guarantee blocking draws/dispatches
// start immediately even when all general workers are busy compiling slow background shaders,
// and general workers always drain the urgent deque before touching the background queue.
enum {
  BG_PSO_WORKERS = 10, BG_PSO_URGENT_RESERVE = 2,
  BG_GFX_WORKERS = 8,  BG_GFX_URGENT_RESERVE = 2,
  BG_PSO_CAP = 4096,   BG_PSO_MASK = BG_PSO_CAP - 1,
  BG_PW_WORKERS = 5, BG_PW_GENERAL = 2, BG_PW_CAP = 8192,
  BG_PW_SPARE = 4   // the one worker of g_pw_spare_q; it takes nothing else
};
typedef struct { GfxDevice *dev; GfxPso *pso; int is_rect; } BgPsoItem;
static _Atomic uint32_t g_demand_active = 0; // queued + in-flight demand compiles (g_bg + g_bgg, urgent + bg)
static pthread_mutex_t g_bg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_bg_cv = PTHREAD_COND_INITIALIZER;
static BgPsoItem       g_bg_q[BG_PSO_CAP];
static uint32_t        g_bg_head = 0, g_bg_tail = 0;
static BgPsoItem       g_bg_urg_q[BG_PSO_CAP];
static uint32_t        g_bg_urg_head = 0, g_bg_urg_tail = 0;
static int             g_bg_started = 0, g_bg_stop = 0;
static pthread_t       g_bg_thr[BG_PSO_WORKERS];
static GfxDevice      *g_bg_cur_dev[BG_PSO_WORKERS];

static pthread_mutex_t g_bgg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_bgg_cv = PTHREAD_COND_INITIALIZER;
static BgPsoItem       g_bgg_q[BG_PSO_CAP];
static uint32_t        g_bgg_head = 0, g_bgg_tail = 0;
static BgPsoItem       g_bgg_urg_q[BG_PSO_CAP];
static uint32_t        g_bgg_urg_head = 0, g_bgg_urg_tail = 0;
static int             g_bgg_started = 0, g_bgg_stop = 0;
static pthread_t       g_bgg_thr[BG_GFX_WORKERS];
static GfxDevice      *g_bgg_cur_dev[BG_GFX_WORKERS];

// Bounded non-urgent recording-time compiles, without a priority inversion
// g_bg_normal_max (2; tests set others, >= 16 = uncapped) caps the GFX_PRIO_NORMAL jobs (popped from
// g_bg_q / g_bgg_q) running at once across BOTH pools via g_bg_normal_active; urgent deques, the urgent-only reserve
// workers and urgent pops by general workers are never gated or counted. A freed slot wakes both pools' workers.
// Capped mode also runs non-urgent jobs at USER_INITIATED -8 (as bgPwWorker's prewarms: P-core eligible,
// guest NORMAL threads win ties) and urgent pops at USER_INITIATED 0 (reserve workers stay USER_INTERACTIVE); and
// bgPromoteCompiling overrides the general worker compiling a promoted PSO to USER_INTERACTIVE until its job ends (as
// gfxBgPsoBoostUtility), so a strict waiter never waits on a -8 (or 0) compile.
// Per worker, under its pool mutex: the urgent flag of the PSO slot it is compiling (&bg_urgent / &bg_rect_urgent:
// identifies PSO + rect slot, as gfxBgPsoPromote's uflag) and its active override (ended by the worker after the job).
enum { BG_NORMAL_MAX_DEFAULT = 2u, BG_NORMAL_MAX_LEGACY = 16u };
static _Atomic uint32_t g_bg_normal_max = BG_NORMAL_MAX_DEFAULT;
static _Atomic uint32_t g_bg_normal_active;   // counted non-urgent jobs in flight, both pools
static _Atomic uint64_t g_bg_normal_capped, g_bg_prom_boosts;
static _Atomic int    *g_bg_cur_uflag[BG_PSO_WORKERS];
static pthread_override_t g_bg_qos_ov[BG_PSO_WORKERS];
static _Atomic int    *g_bgg_cur_uflag[BG_GFX_WORKERS];
static pthread_override_t g_bgg_qos_ov[BG_GFX_WORKERS];

static pthread_mutex_t g_pw_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_pw_cv = PTHREAD_COND_INITIALIZER;
typedef struct { GfxDevice *dev; GfxPso *pso; unsigned variant; } UtilityItem;
typedef struct {
  UtilityItem items[BG_PW_CAP];
  uint32_t head, tail;
} UtilityQueue;
static UtilityQueue g_pw_live_q, g_pw_prewarm_q, g_pw_idle_cs_q;
// Give VARIANT_LEGACY a dedicated worker because compiling Metal text can block draws with cached pipelines.
static UtilityQueue g_pw_spare_q;
// Only base variants can be speculative. Clear this tag on dequeue, leaving
// the normal variant bit set until publication or cancellation.
enum { PW_SPECULATIVE = 1u << 16, PW_IDLE_CS = 1u << 17, BG_PW_IDLE_MIN_FRAME = 90 };
_Static_assert(PW_IDLE_CS == GFX_PW_IDLE_CS_BIT, "gfx_queue.c reads the idle bit");
static _Atomic int     g_pw_idle_woken = 0;
static int             g_pw_started = 0, g_pw_stop = 0;
static pthread_t       g_pw_thr[BG_PW_WORKERS];
static GfxDevice      *g_pw_cur_dev[BG_PW_WORKERS];
static const GfxPso   *g_pw_cur_pso[BG_PW_WORKERS];
static pthread_override_t g_pw_qos_ov[BG_PW_WORKERS];
static GfxDevice      *g_pw_class_dev;   // gfxBgPsoClassWake: its parked .st.classes are to be loaded; owns one life pin

// Starting at 3D frame 90, up to two workers compile queued boot compute pipelines while no draw or dispatch waits for a compile.
// Overflow items keep their pins and job counts until they enter the queue or the device stops.
enum { BG_PW_IDLE_WORKERS = BG_PW_GENERAL < 2 ? BG_PW_GENERAL : 2, BG_PW_IDLE_OVF_MAX = 1u << 18 };
static _Atomic uint32_t g_pw_idle_cap = BG_PW_CAP;                // usable g_pw_idle_cs_q depth (tests lower it)
static UtilityItem    *g_pw_idle_ovf;                             // FIFO [ovf_head, ovf_n), under g_pw_mu
static uint32_t        g_pw_idle_ovf_head, g_pw_idle_ovf_n, g_pw_idle_ovf_cap;
static _Atomic uint32_t g_pw_idle_ovf_len, g_pw_idle_q_len;       // mirrors (under g_pw_mu) for lock-free ticks
static uint64_t       *g_pw_idle_keys;                            // open addressing, 0 = empty, under g_pw_mu
static uint32_t        g_pw_idle_keys_cap, g_pw_idle_keys_n;
static _Atomic uint64_t g_pw_idle_queued, g_pw_idle_overflowed, g_pw_idle_refilled, g_pw_idle_deduped,
                        g_pw_idle_dropped, g_pw_idle_warmed;
static _Atomic int     g_pw_idle_drop_logged;
static _Atomic int      g_pw_idle_mem_pause = 0;
static _Atomic uint64_t g_pw_idle_mem_pauses = 0;
// Strict-first items (PW_STRICT_ITEM) pause only at critical VM pressure. A 48 GB Mac sits
// at warn (2) all through normal play at ~22 GB, so a pause at warn would leave them unwarmed, and each first draw would
// block ExecuteCommandLists. Non-strict idle items keep the warn pause.
static _Atomic int      g_pw_idle_mem_strict_pause = 0;
enum { PW_IDLE_MIN_FREE_MB = 1280 };
static _Atomic int     g_pw_idle_halt;   // exit: no idle item starts (gfxPsoIdleCsHalt); queued ones stay pinned
// Compiling new graphics pipelines while idle avoids a stall on the first draw.
// Mode 1 starts at 3D frame 90. Mode 2 includes boot pipelines. Both skip released items and cap unique keys.
enum { PW_GFX_MAX_DEFAULT = 4096u };
static _Atomic int      g_pw_gfx_mode = 1;
static _Atomic uint32_t g_pw_gfx_max = PW_GFX_MAX_DEFAULT;
static _Atomic uint64_t g_pw_idle_gfx_queued, g_pw_idle_gfx_boot, g_pw_idle_gfx_capped, g_pw_idle_gfx_released,
                        g_pw_idle_gfx_warmed;
// Statically strict graphics PSOs (gfxPsoStrictReason != GFX_STRICT_QUERY: a first draw that
// finds them cold blocks ExecuteCommandLists) go to the HEAD of the idle queue, also when declared at boot (before 3D
// frame 90, which mode 1 otherwise skips), under their own cap for items that wait at the same time (PW_STRICT_MAX_DEFAULT; g_pw_gfx_max is not charged).
// Workers may start a strict item during a demand compile. Other idle items wait. Strict stipple
// waits (gfx_queue.c) go to the front of the live queue (gfxQueueLiveVariantFront). g_pw_strict_on 0 (tests only):
// no strict-first order, counters only. g_pw_strict_n: strict items queued or parked (under g_pw_mu).
enum { PW_STRICT_ITEM = 1u << 18, PW_STRICT_MAX_DEFAULT = 8192u };   // PW_STRICT_ITEM: on an idle UtilityItem.variant
// The rectangle-list form of a pipeline made ahead (gfx_pso.c "Rectangle forms made ahead", gfxBgPsoRectAlso): an idle
// item of its own. The bit is on the item's variant AND in utility_pending (one such item per pipeline at a time);
// such an item never carries PW_IDLE_CS, which belongs to the pipeline's own idle item.
enum { PW_RECT_ITEM = 1u << 19 };
static _Atomic int      g_pw_strict_on = 1;
static _Atomic uint32_t g_pw_strict_max = PW_STRICT_MAX_DEFAULT;
static _Atomic uint32_t g_pw_strict_n;
static _Atomic uint64_t g_pw_strict_capped;
static _Atomic uint64_t g_pw_copies;
_Atomic uint64_t g_gfx_strict_pw_queued, g_gfx_strict_pw_warmed;   // process-wide ([PSO_STRICT_WAIT] exit line)
static _Atomic int      g_pw_test_pause;   // test hook: no utility worker pops while set (gfxPwPauseForTest)

static inline void pwIdleMirrorLocked(void) {
  atomic_store_explicit(&g_pw_idle_q_len, g_pw_idle_cs_q.tail - g_pw_idle_cs_q.head, memory_order_relaxed);
  atomic_store_explicit(&g_pw_idle_ovf_len, g_pw_idle_ovf_n - g_pw_idle_ovf_head, memory_order_relaxed);
}
// The dedup key: the declared work key mixed with the root signature (it shapes the compiled pipeline). 0: none.
static uint64_t pwIdleKey(const GfxPso *p) {
  uint64_t k = p->lazy ? p->lazy->work_key : 0;
  if (!k) return 0;
  if (p->rs) k ^= gfxHash(p->rs->key, sizeof p->rs->key) * 0x9e3779b97f4a7c15ull;
  return k ? k : 1ull;
}
// 1: `key` was already handed over (or key == 0: never deduped). Under g_pw_mu.
static int pwIdleKeySeenLocked(uint64_t key) {
  if (!key || !g_pw_idle_keys_cap) return 0;
  for (uint32_t i = (uint32_t)key & (g_pw_idle_keys_cap - 1u);; i = (i + 1u) & (g_pw_idle_keys_cap - 1u)) {
    if (!g_pw_idle_keys[i]) return 0;
    if (g_pw_idle_keys[i] == key) return 1;
  }
}
// Remember `key` (best effort: out of memory just means no dedup for it). Under g_pw_mu.
static void pwIdleKeyAddLocked(uint64_t key) {
  if (!key) return;
  if ((g_pw_idle_keys_n + 1u) * 2u > g_pw_idle_keys_cap) {
    uint32_t nc = g_pw_idle_keys_cap ? g_pw_idle_keys_cap * 2u : 1024u;
    uint64_t *nk = calloc(nc, sizeof *nk);
    if (!nk) return;
    for (uint32_t j = 0; j < g_pw_idle_keys_cap; j++) {
      uint64_t k = g_pw_idle_keys[j];
      if (!k) continue;
      uint32_t i = (uint32_t)k & (nc - 1u);
      while (nk[i]) i = (i + 1u) & (nc - 1u);
      nk[i] = k;
    }
    free(g_pw_idle_keys); g_pw_idle_keys = nk; g_pw_idle_keys_cap = nc;
  }
  uint32_t i = (uint32_t)key & (g_pw_idle_keys_cap - 1u);
  while (g_pw_idle_keys[i] && g_pw_idle_keys[i] != key) i = (i + 1u) & (g_pw_idle_keys_cap - 1u);
  if (!g_pw_idle_keys[i]) { g_pw_idle_keys[i] = key; g_pw_idle_keys_n++; }
}
// Park one item past the queue. 0: bound reached or out of memory (the caller counts and logs the drop).
static int pwIdleOvfPushLocked(UtilityItem it) {
  if (g_pw_idle_ovf_n - g_pw_idle_ovf_head >= BG_PW_IDLE_OVF_MAX) return 0;
  if (g_pw_idle_ovf_n == g_pw_idle_ovf_cap) {
    if (g_pw_idle_ovf_head) {   // compact the consumed prefix first
      memmove(g_pw_idle_ovf, g_pw_idle_ovf + g_pw_idle_ovf_head, (size_t)(g_pw_idle_ovf_n - g_pw_idle_ovf_head) * sizeof *g_pw_idle_ovf);
      g_pw_idle_ovf_n -= g_pw_idle_ovf_head; g_pw_idle_ovf_head = 0;
    }
    if (g_pw_idle_ovf_n == g_pw_idle_ovf_cap) {
      uint32_t nc = g_pw_idle_ovf_cap ? g_pw_idle_ovf_cap * 2u : 1024u;
      UtilityItem *nv = realloc(g_pw_idle_ovf, (size_t)nc * sizeof *nv);
      if (!nv) return 0;
      g_pw_idle_ovf = nv; g_pw_idle_ovf_cap = nc;
    }
  }
  g_pw_idle_ovf[g_pw_idle_ovf_n++] = it;
  return 1;
}
// Park one item at the FRONT of the overflow (the item a strict head insertion displaced from the full queue's
// tail: it still precedes every parked item). 0: bound reached or out of memory. Under g_pw_mu.
static int pwIdleOvfPushFrontLocked(UtilityItem it) {
  if (g_pw_idle_ovf_n - g_pw_idle_ovf_head >= BG_PW_IDLE_OVF_MAX) return 0;
  if (g_pw_idle_ovf_head) { g_pw_idle_ovf[--g_pw_idle_ovf_head] = it; return 1; }
  if (g_pw_idle_ovf_n == g_pw_idle_ovf_cap) {
    uint32_t nc = g_pw_idle_ovf_cap ? g_pw_idle_ovf_cap * 2u : 1024u;
    UtilityItem *nv = realloc(g_pw_idle_ovf, (size_t)nc * sizeof *nv);
    if (!nv) return 0;
    g_pw_idle_ovf = nv; g_pw_idle_ovf_cap = nc;
  }
  memmove(g_pw_idle_ovf + 1, g_pw_idle_ovf, (size_t)g_pw_idle_ovf_n * sizeof *g_pw_idle_ovf);
  g_pw_idle_ovf[0] = it;
  g_pw_idle_ovf_n++;
  return 1;
}
// Move parked items into the queue while it has room (FIFO kept). Returns how many moved. Under g_pw_mu.
static uint32_t pwIdleRefillLocked(void) {
  uint32_t moved = 0;
  const uint32_t cap = atomic_load_explicit(&g_pw_idle_cap, memory_order_relaxed);
  while (g_pw_idle_ovf_head != g_pw_idle_ovf_n && g_pw_idle_cs_q.tail - g_pw_idle_cs_q.head < cap) {
    g_pw_idle_cs_q.items[g_pw_idle_cs_q.tail++ % BG_PW_CAP] = g_pw_idle_ovf[g_pw_idle_ovf_head++];
    moved++;
  }
  if (g_pw_idle_ovf_head == g_pw_idle_ovf_n) g_pw_idle_ovf_head = g_pw_idle_ovf_n = 0;
  if (moved) atomic_fetch_add_explicit(&g_pw_idle_refilled, moved, memory_order_relaxed);
  pwIdleMirrorLocked();
  return moved;
}
static void pwIdleDropLog(const char *why) {
  atomic_fetch_add_explicit(&g_pw_idle_dropped, 1, memory_order_relaxed);
  if (!atomic_exchange_explicit(&g_pw_idle_drop_logged, 1, memory_order_relaxed))
    fprintf(stderr, "[PSO_IDLE_CS] [RED] a boot compute PSO was not handed to the idle prewarm (%s); it compiles at first "
            "dispatch (logged once, counted in dropped=)\n", why);
}

static inline void demandDone(uint32_t n) {
  if (!n) return;
  uint32_t prev = atomic_fetch_sub_explicit(&g_demand_active, n, memory_order_acq_rel);
  if (prev <= n) {
    pthread_mutex_lock(&g_pw_mu);
    pthread_cond_broadcast(&g_pw_cv);
    pthread_mutex_unlock(&g_pw_mu);
  }
}

// helpers of the cap (see g_bg_normal_active)
static uint32_t bgNormalMax(void) { return atomic_load_explicit(&g_bg_normal_max, memory_order_relaxed); }
static inline int bgNormalLegacy(void) { return bgNormalMax() >= BG_NORMAL_MAX_LEGACY; }
// A general worker about to pop a non-urgent item, under its pool mutex. 1: took a counted slot (bgNormalRelease
// after the job); 0: uncapped (nothing to release); -1: at the cap (the caller waits on its pool condvar; a
// release broadcasts it). `force` (pool stopping) takes a slot past the cap so a draining pool never parks.
static int bgNormalTryAcquire(int force) {
  if (bgNormalLegacy()) return 0;
  const uint32_t max = bgNormalMax();
  uint32_t c = atomic_load_explicit(&g_bg_normal_active, memory_order_relaxed);
  do {
    if (c >= max && !force) return -1;
  } while (!atomic_compare_exchange_weak_explicit(&g_bg_normal_active, &c, c + 1u, memory_order_acq_rel,
                                                  memory_order_relaxed));
  return 1;
}
// Wake the OTHER pool's workers after a counted slot was released (the releasing worker's own pool is broadcast by its
// normal end-of-job section, after the decrement, under its own mutex). Called with no pool mutex held: taking the
// mutex orders the broadcast after any parked worker's cap check, so the wakeup cannot be lost.
static void bgNormalWakeOther(int gfx_pool) {
  pthread_mutex_t *mu = gfx_pool ? &g_bg_mu : &g_bgg_mu;
  pthread_cond_t *cv = gfx_pool ? &g_bg_cv : &g_bgg_cv;
  pthread_mutex_lock(mu);
  pthread_cond_broadcast(cv);
  pthread_mutex_unlock(mu);
}
// A general worker's QoS for its next job: USER_INITIATED 0 (urgent pop, or uncapped) or -8 (capped non-urgent).
static void bgWorkerJobQos(int non_urgent, int *cur_rel) {
  const int want = (non_urgent && !bgNormalLegacy()) ? -8 : 0;
  if (want != *cur_rel && pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, want) == 0) *cur_rel = want;
}
// Override every general worker of the pool that is compiling the PSO slot `uflag` to USER_INTERACTIVE (once per job;
// the worker ends it when the job finishes). No-op when uncapped or when the slot is not being compiled.
static void bgBoostCompiling(int gfx_pool, _Atomic int *uflag, const _Atomic int *cflag) {
  if (!uflag || bgNormalLegacy() || (cflag && !atomic_load_explicit(cflag, memory_order_acquire))) return;
  pthread_mutex_t *mu = gfx_pool ? &g_bgg_mu : &g_bg_mu;
  _Atomic int **cur = gfx_pool ? g_bgg_cur_uflag : g_bg_cur_uflag;
  pthread_override_t *ov = gfx_pool ? g_bgg_qos_ov : g_bg_qos_ov;
  const pthread_t *thr = gfx_pool ? g_bgg_thr : g_bg_thr;
  const int n = gfx_pool ? BG_GFX_WORKERS : BG_PSO_WORKERS;
  const int reserve = gfx_pool ? BG_GFX_URGENT_RESERVE : BG_PSO_URGENT_RESERVE;   // already USER_INTERACTIVE
  pthread_mutex_lock(mu);
  if (gfx_pool ? g_bgg_started : g_bg_started) {
    for (int i = reserve; i < n; i++) {
      if (cur[i] != uflag || ov[i]) continue;
      pthread_override_t o = pthread_override_qos_class_start_np(thr[i], QOS_CLASS_USER_INTERACTIVE, 0);
      if (o) {
        ov[i] = o;
        atomic_fetch_add_explicit(&g_bg_prom_boosts, 1, memory_order_relaxed);
      }
    }
  }
  pthread_mutex_unlock(mu);
}
void gfxBgPsoNormalCapStats(GfxBgPsoNormalCapStats *out) {
  if (!out) return;
  out->normal_max = bgNormalMax();
  out->legacy = bgNormalLegacy();
  out->normal_active = atomic_load_explicit(&g_bg_normal_active, memory_order_relaxed);
  out->capped = atomic_load_explicit(&g_bg_normal_capped, memory_order_relaxed);
  out->boosts = atomic_load_explicit(&g_bg_prom_boosts, memory_order_relaxed);
}
void gfxBgPsoNormalMaxForTest(uint32_t max) {
  atomic_store_explicit(&g_bg_normal_max, max ? (max >= BG_NORMAL_MAX_LEGACY ? BG_NORMAL_MAX_LEGACY : max) : BG_NORMAL_MAX_DEFAULT,
                        memory_order_relaxed);
}

static void *bgPwWorker(void *arg) {
  uint32_t wid = (uint32_t)(uintptr_t)arg;
  qos_class_t qos = QOS_CLASS_UNSPECIFIED;
  int rel_prio = 0;
  for (;;) {
    pthread_mutex_lock(&g_pw_mu);
    // Reserve workers for live draws even if speculative compiles block.
    // Only speculative work yields to the synchronous submission gate.
    UtilityQueue *q;
    for (;;) {
      if (wid == BG_PW_SPARE) {
        q = &g_pw_spare_q;
        if (q->head != q->tail) break;
        if (g_pw_stop) { pthread_mutex_unlock(&g_pw_mu); return NULL; }
        pthread_cond_wait(&g_pw_cv, &g_pw_mu);
        continue;
      }
      q = &g_pw_live_q;
      if (q->head != q->tail) break;
      q = &g_pw_prewarm_q;
      if (q->head != q->tail && (g_pw_stop || (wid < BG_PW_GENERAL &&
          !atomic_load_explicit(&g_demand_active, memory_order_acquire)))) break;
      q = &g_pw_idle_cs_q;
      // A strict head item does not yield to active demand (g_pw_strict_n: cheap pre-check).
      if (q->head != q->tail && !atomic_load_explicit(&g_pw_idle_halt, memory_order_acquire)) {
        const int strict_head = atomic_load_explicit(&g_pw_strict_n, memory_order_relaxed) &&
                                (q->items[q->head % BG_PW_CAP].variant & PW_STRICT_ITEM);
        // Idle queue only. A strict head item pauses only at critical pressure (strict pause flag).
        const int mem_paused = (strict_head && !(atomic_load_explicit(&g_gfx_r8668b_legacy, memory_order_relaxed) &
                                                 GFX_R8668B_LEGACY_STRICT_PAUSE))
            ? atomic_load_explicit(&g_pw_idle_mem_strict_pause, memory_order_acquire)
            : atomic_load_explicit(&g_pw_idle_mem_pause, memory_order_acquire);
        if (g_pw_stop || (wid < BG_PW_IDLE_WORKERS && xnProf3dFrame() >= BG_PW_IDLE_MIN_FRAME && !mem_paused &&
            (!atomic_load_explicit(&g_demand_active, memory_order_acquire) || strict_head))) break;
      }
      if (g_pw_stop) { pthread_mutex_unlock(&g_pw_mu); return NULL; }
      if (g_pw_class_dev && wid < BG_PW_GENERAL && !atomic_load_explicit(&g_demand_active, memory_order_acquire) &&
          !atomic_load_explicit(&g_pw_idle_halt, memory_order_acquire) &&
          !atomic_load_explicit(&g_pw_test_pause, memory_order_acquire)) { q = NULL; break; }
      pthread_cond_wait(&g_pw_cv, &g_pw_mu);
    }
    if (!q) {   // no pipeline to build: the optional versions parked during a strict wait
      GfxDevice *cd = g_pw_class_dev;
      g_pw_class_dev = NULL;
      g_pw_cur_dev[wid] = cd;   // gfxBgPsoStop waits for it
      pthread_mutex_unlock(&g_pw_mu);
      if (qos != QOS_CLASS_USER_INITIATED || rel_prio != -8) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -8);
        qos = QOS_CLASS_USER_INITIATED;
        rel_prio = -8;
      }
      xnProfSetSpecCompile(1);   // nobody waits for it, as for an idle item
      gfxPsoCompileScope(GFX_PRIO_SPEC, NULL);
      gfxPsoDrainDeferredClasses(cd);
      gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
      xnProfSetSpecCompile(0);
      gfxLifeDrop(&cd->o);
      pthread_mutex_lock(&g_pw_mu);
      g_pw_cur_dev[wid] = NULL;
      pthread_cond_broadcast(&g_pw_cv);
      pthread_mutex_unlock(&g_pw_mu);
      continue;
    }
    if (atomic_load_explicit(&g_pw_test_pause, memory_order_acquire) && !g_pw_stop) {   // test hook only
      pthread_cond_wait(&g_pw_cv, &g_pw_mu);
      pthread_mutex_unlock(&g_pw_mu);
      continue;
    }
    UtilityItem it = q->items[q->head++ % BG_PW_CAP];
    int strict_item = 0, rect_item = 0;
    if (q == &g_pw_prewarm_q)
      atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, ~PW_SPECULATIVE, memory_order_release);
    else if (q == &g_pw_idle_cs_q) {
      strict_item = (it.variant & PW_STRICT_ITEM) != 0;
      rect_item = (it.variant & PW_RECT_ITEM) != 0;
      it.variant &= ~(PW_STRICT_ITEM | PW_RECT_ITEM);
      if (strict_item) atomic_fetch_sub_explicit(&g_pw_strict_n, 1, memory_order_relaxed);
      atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, rect_item ? ~PW_RECT_ITEM : ~PW_IDLE_CS, memory_order_release);
      (void)pwIdleRefillLocked();   // keep the queue fed from the overflow
    }
    g_pw_cur_dev[wid] = it.dev;
    g_pw_cur_pso[wid] = it.pso;
    // A strict wait that finds this PSO here attributes its wait to a utility job (joined_lowqos)
    // and boosts this worker to QOS_CLASS_USER_INTERACTIVE via gfxBgPsoBoostUtility.
    atomic_fetch_add_explicit(&it.pso->pw_compiling, 1, memory_order_acq_rel);
    pthread_mutex_unlock(&g_pw_mu);
    // A draw can wait for an idle compile, so keep these workers eligible for performance cores.
    const qos_class_t desired = QOS_CLASS_USER_INITIATED;
    const int desired_rel = (q == &g_pw_live_q || (q == &g_pw_spare_q && !it.pso->compute)) ? 0 : -8;
    if (qos != desired || rel_prio != desired_rel) {
      pthread_set_qos_class_self_np(desired, desired_rel);
      qos = desired;
      rel_prio = desired_rel;
    }
    // An idle boot-CS compile is speculative: nobody waits for it. Its time stays out of the frame's pso_ms,
    // its cold pipeline / stage compiles are counted apart, and a cache flush (exit) does not wait for it.
    const int spec = (q == &g_pw_idle_cs_q);
    if (spec) xnProfSetSpecCompile(1);
    // Async live draws are normal, hint / idle prewarms speculative; either is granted the converter as
    // urgent once a strict wait promotes this PSO (gfx_pso.c convBoost).
    gfxPsoCompileScope(desired_rel == 0 ? GFX_PRIO_NORMAL : GFX_PRIO_SPEC, it.pso);
    gfxPsoSpareScope(q == &g_pw_spare_q);
    // A speculative failure must leave the lazy blobs available for demand.
    // Every idle item (boot CS, graphics) is a base-variant prewarm (trylock: never blocks demand).
    const int idle_gfx = (q == &g_pw_idle_cs_q) && !it.pso->compute;
    if (idle_gfx && !atomic_load_explicit(&it.pso->o.refs, memory_order_acquire)) {
      atomic_fetch_add_explicit(&g_pw_idle_gfx_released, 1, memory_order_relaxed);
    } else if (rect_item) {
      (void)gfxPsoTryPrewarmRect(it.dev, it.pso);   // the rectangle form of a pipeline a draw already uses as triangles
    } else if (it.variant & VARIANT_LEGACY) {
      gfxNbPrewarmFallback(it.dev, gfxVariantHandle(it.pso, it.variant));
    } else if (q != &g_pw_idle_cs_q && (it.variant || (it.pso->async_eligible && !it.pso->lazy->prewarm) ||
               (q == &g_pw_live_q && it.pso->live_raster && !it.pso->lazy->prewarm))) {
      unsigned rect = it.variant & VARIANT_RECT;
      ExecHandle base = gfxPsoHandle(it.dev, it.pso, rect, "AsyncDraw");
      if ((it.variant & VARIANT_STIPPLE) && (!base || !gfxPsoStipple(it.dev, it.pso, rect))) {
        atomic_fetch_or_explicit(&it.pso->lazy->stipple_failed, 1u << rect, memory_order_release);
        atomic_store_explicit(&it.pso->stipple_ready_ns[rect], clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_release);
        gfxPsoNotifyReady(it.dev);
      }
    } else {
      // Reuse this job's lifetime pin. A speculative companion failure
      // is retryable by the first actual masked draw. Never poison it.
      const int was_pending = atomic_load_explicit(&it.pso->lazy_pending, memory_order_acquire);
      const HRESULT phr = gfxPsoTryPrewarm(it.dev, it.pso);
      if (q == &g_pw_idle_cs_q && was_pending && phr == S_OK && !atomic_load_explicit(&it.pso->lazy_pending, memory_order_acquire)) {
        atomic_fetch_add_explicit(&g_pw_idle_warmed, 1, memory_order_relaxed);
        if (idle_gfx) atomic_fetch_add_explicit(&g_pw_idle_gfx_warmed, 1, memory_order_relaxed);
        if (strict_item) atomic_fetch_add_explicit(&g_gfx_strict_pw_warmed, 1, memory_order_relaxed);
        if (idle_gfx && atomic_load_explicit(&it.pso->lazy->sib_queued, memory_order_acquire))
          atomic_fetch_add_explicit(&g_gfx_sib_warmed, 1, memory_order_relaxed);
      }
      if (phr == S_OK && it.pso->lazy->prewarm_stipple &&
          gfxPsoReady(it.pso, it.pso->rect) && it.pso->h)
        (void)gfxPsoStipple(it.dev, it.pso, it.pso->rect);
      // The pipeline was made ahead (or is ready): make its rectangle-list form in the same go, if the game draws its
      // vertex shader that way (gfx_pso.c "Rectangle forms made ahead"; at most a few hundred pipelines per cache).
      if (phr == S_OK && !it.pso->compute && gfxPsoReady(it.pso, it.pso->rect))
        (void)gfxPsoTryPrewarmRect(it.dev, it.pso);
    }
    if (spec) xnProfSetSpecCompile(0);
    gfxPsoSpareScope(0);
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    atomic_fetch_sub_explicit(&it.pso->pw_compiling, 1, memory_order_acq_rel);
    if (q != &g_pw_idle_cs_q)
      atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, ~(1u << it.variant), memory_order_release);
    if (q == &g_pw_idle_cs_q) gfxPsoIdleJobFinished(it.dev, 1);   // silent bucket (not the HUD's)
    else gfxPsoJobFinished(it.dev, 1);
    gfxLifeDrop(&it.pso->o);
    pthread_mutex_lock(&g_pw_mu);
    g_pw_cur_pso[wid] = NULL;
    pthread_override_t qos_ov = g_pw_qos_ov[wid];
    g_pw_qos_ov[wid] = NULL;
    pthread_mutex_unlock(&g_pw_mu);
    if (qos_ov) (void)pthread_override_qos_class_end_np(qos_ov);
    pthread_mutex_lock(&g_pw_mu);
    g_pw_cur_dev[wid] = NULL;
    pthread_cond_broadcast(&g_pw_cv);
    pthread_mutex_unlock(&g_pw_mu);
  }
  return NULL;
}

// Move a queued (pso, variant) item to the head of `q`, order of the rest kept. 1: moved. Under g_pw_mu.
static int pwQueueMoveFrontLocked(UtilityQueue *q, const GfxPso *p, unsigned variant) {
  for (uint32_t i = q->head; i != q->tail; ++i) {
    UtilityItem it = q->items[i % BG_PW_CAP];
    if (it.pso != p || it.variant != variant) continue;
    for (; i != q->head; --i) q->items[i % BG_PW_CAP] = q->items[(i - 1) % BG_PW_CAP];
    q->items[q->head % BG_PW_CAP] = it;
    return 1;
  }
  return 0;
}
static inline void pwQueuePutLocked(UtilityQueue *q, UtilityItem it, int front) {
  if (front) q->items[--q->head % BG_PW_CAP] = it;   // BG_PW_CAP divides 2^32: the uint32 wrap is exact
  else q->items[q->tail++ % BG_PW_CAP] = it;
}

// Start the utility workers once. Under g_pw_mu.
static void pwStartLocked(void) {
  if (g_pw_started) return;
  // Fill the general slots first even if thread creation partially fails.
  for (int i = 0; i < BG_PW_WORKERS; i++) {
    if (pthread_create(&g_pw_thr[g_pw_started], NULL, bgPwWorker,
                       (void *)(uintptr_t)g_pw_started) == 0)
      ++g_pw_started;
  }
}

// Optional .st.classes versions are parked and no strict wait is left: hand them to a utility worker. One device at a
// time (the game has one); while another one stands here, the next finished build of `d` loads them.
void gfxBgPsoClassWake(GfxDevice *d) {
  pthread_mutex_lock(&g_pw_mu);
  if (!g_pw_class_dev && !g_pw_stop && !atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
    pwStartLocked();
    if (g_pw_started) {
      gfxLifeAdd(&d->o);
      g_pw_class_dev = d;
      pthread_cond_broadcast(&g_pw_cv);
    }
  }
  pthread_mutex_unlock(&g_pw_mu);
}

// A successful handoff owns one life pin until completion or quiesce.
// Separate bits from demand queues: a blocking user can still promote immediately.
// front (live only): insert at the head of the live queue, or move an already queued item there (a strict
// wait); a variant already being compiled just stays (it is not in the queue).
static int utilityEnqueue(GfxDevice *dev, GfxPso *p, unsigned variant, int live, int front) {
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return 0;
  front = front && live;
  unsigned bit = 1u << variant;
  unsigned pending = atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire);
  if (!front && (pending & bit) && (!live || variant || !(pending & PW_SPECULATIVE))) return 1;
  int queued = 0;
  const int spare = (variant & VARIANT_LEGACY) != 0;
  UtilityQueue *q = spare ? &g_pw_spare_q : live ? &g_pw_live_q : &g_pw_prewarm_q;
  pthread_mutex_lock(&g_pw_mu);
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_pw_stop) goto done;
  pending = atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire);
  if (pending & bit) {
    // A SetPipelineState or first draw can promote an existing hint. Move
    // its pin and accounting intact, preserving FIFO order in both queues.
    if (live && !variant && (pending & PW_SPECULATIVE)) {
      if (q->tail - q->head >= BG_PW_CAP) goto done;
      UtilityQueue *spec = &g_pw_prewarm_q;
      for (uint32_t i = spec->head; i != spec->tail; ++i) {
        UtilityItem it = spec->items[i % BG_PW_CAP];
        if (it.pso != p) continue;
        for (; i != spec->head; --i)
          spec->items[i % BG_PW_CAP] = spec->items[(i - 1) % BG_PW_CAP];
        ++spec->head;
        pwQueuePutLocked(q, it, front);
        atomic_fetch_and_explicit(&p->lazy->utility_pending, ~PW_SPECULATIVE, memory_order_release);
        pthread_cond_broadcast(&g_pw_cv);
        break;
      }
    } else if (front && pwQueueMoveFrontLocked(q, p, variant)) {
      pthread_cond_broadcast(&g_pw_cv);
    }
    queued = 1;
    goto done;
  }
  pwStartLocked();
  if (g_pw_started && q->tail - q->head < BG_PW_CAP) {
    gfxLifeAdd(&p->o);
    gfxPsoJobQueued(dev);
    atomic_fetch_or_explicit(&p->lazy->utility_pending, bit | (live ? 0 : PW_SPECULATIVE), memory_order_release);
    pwQueuePutLocked(q, (UtilityItem){dev, p, variant}, front);
    if (spare && !p->compute)   // before the compute ones, behind the draws that already wait
      for (uint32_t i = q->tail - 1u; i != q->head && q->items[(i - 1u) % BG_PW_CAP].pso->compute; --i) {
        const UtilityItem c = q->items[(i - 1u) % BG_PW_CAP];
        q->items[(i - 1u) % BG_PW_CAP] = q->items[i % BG_PW_CAP];
        q->items[i % BG_PW_CAP] = c;
      }
    if (spare) pthread_cond_broadcast(&g_pw_cv);   // a signal could wake a worker that does not take it
    else if (live) pthread_cond_broadcast(&g_pw_cv);
    else if (!atomic_load_explicit(&g_demand_active, memory_order_acquire)) pthread_cond_broadcast(&g_pw_cv);
    queued = 1;
  }
done:
  pthread_mutex_unlock(&g_pw_mu);
  return queued;
}

int gfxQueueLiveVariant(GfxDevice *d, GfxPso *p, unsigned variant) {
  return utilityEnqueue(d, p, variant, 1, 0);
}
// A strict wait's live variant (stipple) goes to the front of the live queue (g_pw_strict_on 0: the back).
int gfxQueueLiveVariantFront(GfxDevice *d, GfxPso *p, unsigned variant) {
  return utilityEnqueue(d, p, variant, 1, atomic_load_explicit(&g_pw_strict_on, memory_order_relaxed));
}

void gfxBgPsoPrewarm(GfxDevice *dev, GfxPso *p) {
  if (!dev || !p || !p->lazy || !p->lazy->prewarm) return;
  if (atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) utilityEnqueue(dev, p, 0, 0, 0);
}

int gfxBgPsoAhead(GfxDevice *dev, GfxPso *p) {
  return utilityEnqueue(dev, p, 0, 0, 0);
}

// Hand one PSO to the idle queue (gfx: a graphics PSO, capped by g_pw_gfx_max unique keys).
// Returns 1 when handed over (the sibling prewarm counts it).
// strict (graphics only, the caller already applied g_pw_strict_on): head insertion, own cap
// g_pw_strict_max for those that wait at the same time (not g_pw_gfx_max / gfx_queued); a full queue moves its last item to the front of the overflow. A
// strict item over its cap falls back to the plain path (dropped if it was only wanted as strict at boot).
static int pwIdleHandOff(GfxDevice *dev, GfxPso *p, int gfx, int boot, int strict) {
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return 0;
  if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) return 0;
  if (atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire) & (PW_IDLE_CS | 1u)) return 0;
  const uint64_t key = pwIdleKey(p);
  int handed = 0;
  pthread_mutex_lock(&g_pw_mu);
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_pw_stop) {
    pthread_mutex_unlock(&g_pw_mu);
    return 0;
  }
  if (!(atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire) & (PW_IDLE_CS | 1u))) {
    // A copy (same key, another object) is not ready because the first one is: its first draw still has to build it, and a strict one is waited for
    // (25 to 68 ms, even when the pipeline comes from memory). So strict copies announced in play go on like the first.
    const int copy = pwIdleKeySeenLocked(key);
    const int copy_too = copy && strict && gfx && !boot &&
        atomic_load_explicit(&g_pw_strict_n, memory_order_relaxed) < atomic_load_explicit(&g_pw_strict_max, memory_order_relaxed);
    if (copy_too) atomic_fetch_add_explicit(&g_pw_copies, 1, memory_order_relaxed);
    atomic_store_explicit(&p->ahead, copy_too ? GFX_AHEAD_COPY : copy ? GFX_AHEAD_COPY_LEFT : GFX_AHEAD_CAPPED, memory_order_relaxed);
    if (copy && !copy_too) {
      atomic_fetch_add_explicit(&g_pw_idle_deduped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&g_pw_mu);
      return 0;
    }
    strict = strict && gfx;
    if (strict && atomic_load_explicit(&g_pw_strict_n, memory_order_relaxed) >=
                  atomic_load_explicit(&g_pw_strict_max, memory_order_relaxed)) {
      atomic_fetch_add_explicit(&g_pw_strict_capped, 1, memory_order_relaxed);
      strict = 0;
      if (boot && !gfxBgPsoGfxPrewarmWanted(1)) { pthread_mutex_unlock(&g_pw_mu); return 0; }
    }
    if (gfx && !strict && atomic_load_explicit(&g_pw_idle_gfx_queued, memory_order_relaxed) >=
               atomic_load_explicit(&g_pw_gfx_max, memory_order_relaxed)) {
      atomic_fetch_add_explicit(&g_pw_idle_gfx_capped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&g_pw_mu);
      return 0;
    }
    pwStartLocked();
    const UtilityItem it = {dev, p, strict ? PW_STRICT_ITEM : 0u};
    const uint32_t qcap = atomic_load_explicit(&g_pw_idle_cap, memory_order_relaxed);
    UtilityQueue *iq = &g_pw_idle_cs_q;
    if (!g_pw_started) {
      pwIdleDropLog("no utility worker thread");
    } else if (strict && iq->tail - iq->head < qcap) {
      pwQueuePutLocked(iq, it, 1);   // strict first
      handed = 1;
    } else if (strict && iq->tail != iq->head && pwIdleOvfPushFrontLocked(iq->items[(iq->tail - 1u) % BG_PW_CAP])) {
      --iq->tail;                    // full: its last item parks first in the overflow, the strict one leads
      pwQueuePutLocked(iq, it, 1);
      atomic_fetch_add_explicit(&g_pw_idle_overflowed, 1, memory_order_relaxed);
      handed = 1;
    } else if (!strict && g_pw_idle_ovf_head == g_pw_idle_ovf_n &&
               g_pw_idle_cs_q.tail - g_pw_idle_cs_q.head < atomic_load_explicit(&g_pw_idle_cap, memory_order_relaxed)) {
      g_pw_idle_cs_q.items[g_pw_idle_cs_q.tail++ % BG_PW_CAP] = it;   // FIFO: only while nothing is parked
      handed = 1;
    } else if (pwIdleOvfPushLocked(it)) {
      atomic_fetch_add_explicit(&g_pw_idle_overflowed, 1, memory_order_relaxed);
      handed = 1;
    } else {
      pwIdleDropLog("overflow bound or out of memory");
    }
    if (handed) {
      if (!copy) atomic_store_explicit(&p->ahead, GFX_AHEAD_QUEUED, memory_order_relaxed);
      gfxLifeAdd(&p->o);
      gfxPsoIdleJobQueued(dev);   // background hydration: not shown as "Compiling N shaders"
      atomic_fetch_or_explicit(&p->lazy->utility_pending, PW_IDLE_CS, memory_order_release);
      pwIdleKeyAddLocked(key);
      atomic_fetch_add_explicit(&g_pw_idle_queued, 1, memory_order_relaxed);
      if (strict) {
        atomic_fetch_add_explicit(&g_gfx_strict_pw_queued, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_pw_strict_n, 1, memory_order_relaxed);
      } else if (gfx) {
        atomic_fetch_add_explicit(&g_pw_idle_gfx_queued, 1, memory_order_relaxed);
        if (boot) atomic_fetch_add_explicit(&g_pw_idle_gfx_boot, 1, memory_order_relaxed);
      }
      pwIdleMirrorLocked();
      if (xnProf3dFrame() >= BG_PW_IDLE_MIN_FRAME &&
          (strict || !atomic_load_explicit(&g_demand_active, memory_order_acquire)))
        pthread_cond_broadcast(&g_pw_cv);
    }
  }
  pthread_mutex_unlock(&g_pw_mu);
  return handed;
}

void gfxBgPsoDeferComputePrewarm(GfxDevice *dev, GfxPso *p) {
  if (!dev || !p || !p->lazy || !p->compute) return;
  pwIdleHandOff(dev, p, 0, 0, 0);
}
// A sibling of a first-used graphics PSO (gfxPsoSiblings), on the idle queue like a post-boot graphics
// prewarm (same dedup, cap, pins, silent bucket). g_pw_gfx_mode does not gate it.
int gfxBgPsoSiblingPrewarm(GfxDevice *dev, GfxPso *p) {
  if (!dev || !p || !p->lazy || p->compute) return 0;
  int strict = atomic_load_explicit(&g_pw_strict_on, memory_order_relaxed) &&
               (gfxPsoStrictReason(p) != GFX_STRICT_QUERY);
  return pwIdleHandOff(dev, p, 1, 0, strict);
}
// The rectangle-list form of a pipeline that is in use as triangles, as an idle item of its own (PW_RECT_ITEM): same
// queue, pins, silent job bucket and stop handling as every idle item; one per pipeline at a time (the pending bit).
// No key dedup and no cap of its own: gfxPsoRectLikely bounds it to pipelines whose vertex shader the game draws as a
// rectangle list, a few hundred per cache. Returns 1 when handed over.
int gfxBgPsoRectAlso(GfxDevice *dev, GfxPso *p) {
  if (!dev || !p || !p->lazy || p->compute) return 0;
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return 0;
  if (atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire) & PW_RECT_ITEM) return 0;
  int handed = 0;
  pthread_mutex_lock(&g_pw_mu);
  if (!atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) && !g_pw_stop &&
      !(atomic_load_explicit(&p->lazy->utility_pending, memory_order_acquire) & PW_RECT_ITEM)) {
    pwStartLocked();
    const UtilityItem it = {dev, p, PW_RECT_ITEM};
    if (!g_pw_started) {
      // no worker thread: the first rectangle draw builds it
    } else if (g_pw_idle_ovf_head == g_pw_idle_ovf_n &&
               g_pw_idle_cs_q.tail - g_pw_idle_cs_q.head < atomic_load_explicit(&g_pw_idle_cap, memory_order_relaxed)) {
      g_pw_idle_cs_q.items[g_pw_idle_cs_q.tail++ % BG_PW_CAP] = it;   // FIFO: only while nothing is parked
      handed = 1;
    } else if (pwIdleOvfPushLocked(it)) {
      atomic_fetch_add_explicit(&g_pw_idle_overflowed, 1, memory_order_relaxed);
      handed = 1;
    }
    if (handed) {
      gfxLifeAdd(&p->o);
      gfxPsoIdleJobQueued(dev);
      atomic_fetch_or_explicit(&p->lazy->utility_pending, PW_RECT_ITEM, memory_order_release);
      atomic_fetch_add_explicit(&g_pw_idle_queued, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_gfx_rect_also_queued, 1, memory_order_relaxed);
      pwIdleMirrorLocked();
      if (xnProf3dFrame() >= BG_PW_IDLE_MIN_FRAME && !atomic_load_explicit(&g_demand_active, memory_order_acquire))
        pthread_cond_broadcast(&g_pw_cv);
    }
  }
  pthread_mutex_unlock(&g_pw_mu);
  return handed;
}
int gfxBgPsoGfxPrewarmWanted(int boot) {
  const int m = atomic_load_explicit(&g_pw_gfx_mode, memory_order_relaxed);
  return m >= (boot ? 2 : 1);
}
// strict (statically strict PSO, g_pw_strict_on) bypasses the boot gate of mode 1 (mode 0 stays
// off) and takes the strict path of pwIdleHandOff.
void gfxBgPsoDeferGfxPrewarm(GfxDevice *dev, GfxPso *p, int boot, int strict) {
  strict = strict && atomic_load_explicit(&g_pw_strict_on, memory_order_relaxed);
  // Keep mode 1's boot gate: the title declares ~55k non-live graphics PSOs at boot (<0.3% used per scene),
  // so bypassing boot floods the idle queue ahead of compute PSOs. Post-boot streaming strict PSOs (and mode 2
  // boot strict PSOs) still lead at the head of the idle queue and compile during demand compiles.
  if (!dev || !p || !p->lazy || p->compute) return;
  if (!gfxBgPsoGfxPrewarmWanted(boot)) { if (boot) atomic_store_explicit(&p->ahead, GFX_AHEAD_BOOT, memory_order_relaxed); return; }
  pwIdleHandOff(dev, p, 1, boot, strict);
}
void gfxBgPsoIdleTick(void) {
  gfxPsoAnnTick();   // [PSO_ANN 1S]: close a second of announcements that is over (also during loading)
  if (xnProf3dFrame() < BG_PW_IDLE_MIN_FRAME) return;
  if (!atomic_load_explicit(&g_pw_idle_woken, memory_order_relaxed) &&
      !atomic_exchange_explicit(&g_pw_idle_woken, 1, memory_order_acq_rel)) {
    pthread_mutex_lock(&g_pw_mu);
    pthread_cond_broadcast(&g_pw_cv);
    pthread_mutex_unlock(&g_pw_mu);
  }
  // Re-feed parked boot CS once the queue has room (lock-free check: nothing parked or no room -> return).
  if (!atomic_load_explicit(&g_pw_idle_ovf_len, memory_order_relaxed) ||
      atomic_load_explicit(&g_pw_idle_q_len, memory_order_relaxed) >= atomic_load_explicit(&g_pw_idle_cap, memory_order_relaxed)) return;
  pthread_mutex_lock(&g_pw_mu);
  if (pwIdleRefillLocked() && !atomic_load_explicit(&g_demand_active, memory_order_acquire)) pthread_cond_broadcast(&g_pw_cv);
  pthread_mutex_unlock(&g_pw_mu);
}

// Kernel VM pressure level (kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical, 0 unknown).
// The file cache can keep free memory low even when the system has no memory pressure.
// Pauses at warn or worse, resumes at normal/unknown.
// Strict-first items (PW_STRICT_ITEM) pause only at critical (4) and resume below it; mem_paused / mem_pauses
// count the warn pause of every other idle item.
void gfxPsoIdleSetMemPressure(int pressure_level) {
  const int crit = pressure_level >= 4;
  if (pressure_level >= 2) {
    if (crit) atomic_store_explicit(&g_pw_idle_mem_strict_pause, 1, memory_order_release);
    if (!atomic_exchange_explicit(&g_pw_idle_mem_pause, 1, memory_order_acq_rel))
      atomic_fetch_add_explicit(&g_pw_idle_mem_pauses, 1, memory_order_relaxed);
  }
  const int clr_pause = pressure_level <= 1 && atomic_load_explicit(&g_pw_idle_mem_pause, memory_order_relaxed);
  const int clr_strict = !crit && atomic_load_explicit(&g_pw_idle_mem_strict_pause, memory_order_relaxed);
  if (clr_pause || clr_strict) {
    pthread_mutex_lock(&g_pw_mu);
    if (clr_pause) atomic_store_explicit(&g_pw_idle_mem_pause, 0, memory_order_release);
    if (clr_strict) atomic_store_explicit(&g_pw_idle_mem_strict_pause, 0, memory_order_release);
    pthread_cond_broadcast(&g_pw_cv);
    pthread_mutex_unlock(&g_pw_mu);
  }
}

void gfxBgPsoIdleCsStats(GfxIdleCsStats *out) {
  if (!out) return;
  out->queued = atomic_load_explicit(&g_pw_idle_queued, memory_order_relaxed);
  out->overflowed = atomic_load_explicit(&g_pw_idle_overflowed, memory_order_relaxed);
  out->refilled = atomic_load_explicit(&g_pw_idle_refilled, memory_order_relaxed);
  out->deduped = atomic_load_explicit(&g_pw_idle_deduped, memory_order_relaxed);
  out->dropped = atomic_load_explicit(&g_pw_idle_dropped, memory_order_relaxed);
  out->warmed = atomic_load_explicit(&g_pw_idle_warmed, memory_order_relaxed);
  out->gfx_queued = atomic_load_explicit(&g_pw_idle_gfx_queued, memory_order_relaxed);
  out->gfx_boot = atomic_load_explicit(&g_pw_idle_gfx_boot, memory_order_relaxed);
  out->gfx_capped = atomic_load_explicit(&g_pw_idle_gfx_capped, memory_order_relaxed);
  out->gfx_released = atomic_load_explicit(&g_pw_idle_gfx_released, memory_order_relaxed);
  out->gfx_warmed = atomic_load_explicit(&g_pw_idle_gfx_warmed, memory_order_relaxed);
  out->gfx_mode = (uint32_t)atomic_load_explicit(&g_pw_gfx_mode, memory_order_relaxed);
  out->mem_pauses = atomic_load_explicit(&g_pw_idle_mem_pauses, memory_order_relaxed);
  out->mem_paused = (uint32_t)atomic_load_explicit(&g_pw_idle_mem_pause, memory_order_acquire);
  out->mem_strict_paused = (uint32_t)atomic_load_explicit(&g_pw_idle_mem_strict_pause, memory_order_acquire);
  out->strict_on = (uint32_t)atomic_load_explicit(&g_pw_strict_on, memory_order_relaxed);
  out->strict_max = atomic_load_explicit(&g_pw_strict_max, memory_order_relaxed);
  out->strict_queued = atomic_load_explicit(&g_gfx_strict_pw_queued, memory_order_relaxed);
  out->strict_warmed = atomic_load_explicit(&g_gfx_strict_pw_warmed, memory_order_relaxed);
  out->strict_capped = atomic_load_explicit(&g_pw_strict_capped, memory_order_relaxed);
  out->strict_depth = atomic_load_explicit(&g_pw_strict_n, memory_order_relaxed);
  pthread_mutex_lock(&g_pw_mu);
  out->depth = (g_pw_idle_cs_q.tail - g_pw_idle_cs_q.head) + (g_pw_idle_ovf_n - g_pw_idle_ovf_head);
  pthread_mutex_unlock(&g_pw_mu);
}

void gfxPsoIdleCsHalt(void) {
  if (atomic_exchange_explicit(&g_pw_idle_halt, 1, memory_order_acq_rel)) return;
  pthread_mutex_lock(&g_pw_mu);   // a worker re-checks the halt under g_pw_mu before it pops
  pthread_cond_broadcast(&g_pw_cv);
  pthread_mutex_unlock(&g_pw_mu);
}
void gfxPsoIdleCsLog(const char *tag) {
  GfxIdleCsStats st;
  gfxBgPsoIdleCsStats(&st);
  uint64_t ns = 0, cnt = 0;
  xnProfSpecPsoTotals(&ns, &cnt);
  fprintf(stderr, "[PSO_IDLE_CS] %s: queued=%llu overflowed=%llu refilled=%llu deduped=%llu dropped=%llu warmed=%llu "
          "depth=%u halted=%d spec_builds=%llu spec_build_ms=%.1f spec_stage_misses=%llu | gfx mode=%u max=%u queued=%llu "
          "boot=%llu capped=%llu released=%llu warmed=%llu | mem_pauses=%llu mem_paused=%u min_free_mb=%u | copies=%llu strict on=%u "
          "max=%u queued=%llu warmed=%llu capped=%llu depth=%u\n",
          tag ? tag : "exit",
          (unsigned long long)st.queued, (unsigned long long)st.overflowed, (unsigned long long)st.refilled,
          (unsigned long long)st.deduped, (unsigned long long)st.dropped, (unsigned long long)st.warmed, st.depth,
          atomic_load_explicit(&g_pw_idle_halt, memory_order_relaxed), (unsigned long long)cnt, (double)ns / 1e6,
          (unsigned long long)gfxStageCacheSpecMisses(), st.gfx_mode,
          atomic_load_explicit(&g_pw_gfx_max, memory_order_relaxed), (unsigned long long)st.gfx_queued,
          (unsigned long long)st.gfx_boot, (unsigned long long)st.gfx_capped, (unsigned long long)st.gfx_released,
          (unsigned long long)st.gfx_warmed, (unsigned long long)st.mem_pauses, st.mem_paused,
          (unsigned)PW_IDLE_MIN_FREE_MB, (unsigned long long)atomic_load(&g_pw_copies), st.strict_on, st.strict_max,
          (unsigned long long)st.strict_queued, (unsigned long long)st.strict_warmed,
          (unsigned long long)st.strict_capped, st.strict_depth);
  gfxPsoRectLog(tag);   // rectangle forms made together with their pipelines
}

void gfxBgPsoIdleCsConfigForTest(uint32_t cap) {
  pthread_mutex_lock(&g_pw_mu);
  if (cap) atomic_store_explicit(&g_pw_idle_cap, cap < BG_PW_CAP ? cap : BG_PW_CAP, memory_order_relaxed);
  atomic_store_explicit(&g_pw_idle_halt, 0, memory_order_release);   // the test resumes after gfxPsoIdleCsHalt
  pthread_cond_broadcast(&g_pw_cv);
  pthread_mutex_unlock(&g_pw_mu);
}

// Test hook: the graphics idle-prewarm mode (0/1/2) and its unique-key cap (0: keep).
void gfxBgPsoGfxPrewarmConfigForTest(int mode, uint32_t max) {
  atomic_store_explicit(&g_pw_gfx_mode, mode < 0 ? 0 : mode > 2 ? 2 : mode, memory_order_relaxed);
  if (max) atomic_store_explicit(&g_pw_gfx_max, max, memory_order_relaxed);
}
// Test hooks: the strict-first switch and its cap (max 0: keep); pause / resume every utility worker's pop;
// snapshot a utility queue from its head (which 0: live, 1: speculative prewarm, 2: idle), returns the item count.
void gfxBgPsoStrictPrewarmConfigForTest(int on, uint32_t max) {
  atomic_store_explicit(&g_pw_strict_on, on ? 1 : 0, memory_order_relaxed);
  if (max) atomic_store_explicit(&g_pw_strict_max, max, memory_order_relaxed);
}
void gfxPwPauseForTest(int pause) {
  pthread_mutex_lock(&g_pw_mu);
  atomic_store_explicit(&g_pw_test_pause, pause ? 1 : 0, memory_order_release);
  pthread_cond_broadcast(&g_pw_cv);
  pthread_mutex_unlock(&g_pw_mu);
}
uint32_t gfxPwQueueSnapshotForTest(int which, GfxPso **pso, unsigned *variant, uint32_t max) {
  UtilityQueue *q = which == 0 ? &g_pw_live_q : which == 1 ? &g_pw_prewarm_q : which == 3 ? &g_pw_spare_q : &g_pw_idle_cs_q;
  pthread_mutex_lock(&g_pw_mu);
  uint32_t n = 0;
  for (uint32_t i = q->head; i != q->tail && n < max; ++i, ++n) {
    if (pso) pso[n] = q->items[i % BG_PW_CAP].pso;
    if (variant) variant[n] = q->items[i % BG_PW_CAP].variant;
  }
  pthread_mutex_unlock(&g_pw_mu);
  return n;
}

static void *bgGfxWorker(void *arg) {
  uint32_t wid = (uint32_t)(uintptr_t)arg;
  int urgent_only = (wid < BG_GFX_URGENT_RESERVE);
  pthread_set_qos_class_self_np(urgent_only ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED, 0);
  int cur_rel = 0;   // general worker's current USER_INITIATED relative priority
  for (;;) {
    pthread_mutex_lock(&g_bgg_mu);
    BgPsoItem it;
    int from_urg = 0;   // converter-lock class of this job (gfxPsoCompileScope)
    int got = 0, slot = 0, capped = 0;   // slot 1 = holds a counted non-urgent slot
    for (;;) {
      if (g_bgg_urg_head != g_bgg_urg_tail) {
        it = g_bgg_urg_q[g_bgg_urg_head++ & BG_PSO_MASK];
        from_urg = 1;
        got = 1;
        break;
      }
      if (!urgent_only && g_bgg_head != g_bgg_tail) {
        slot = bgNormalTryAcquire(g_bgg_stop);
        if (slot >= 0) {
          it = g_bgg_q[g_bgg_head++ & BG_PSO_MASK];
          got = 1;
          break;
        }
        if (!capped) atomic_fetch_add_explicit(&g_bg_normal_capped, 1, memory_order_relaxed);
        capped = 1;
      }
      if (g_bgg_stop) break;
      pthread_cond_wait(&g_bgg_cv, &g_bgg_mu);
    }
    if (!got) {
      pthread_mutex_unlock(&g_bgg_mu);
      break;
    }
    int use_rect_slot = it.is_rect && !it.pso->rect;
    atomic_store_explicit(use_rect_slot ? &it.pso->bg_rect_compiling : &it.pso->bg_compiling, 1, memory_order_release);
    g_bgg_cur_dev[wid] = it.dev;
    g_bgg_cur_uflag[wid] = use_rect_slot ? &it.pso->bg_rect_urgent : &it.pso->bg_urgent;
    pthread_cond_broadcast(&g_bgg_cv);
    pthread_mutex_unlock(&g_bgg_mu);
    if (!urgent_only) bgWorkerJobQos(!from_urg, &cur_rel);
    gfxPsoCompileScope(from_urg ? GFX_PRIO_URGENT : GFX_PRIO_NORMAL, it.pso);
    gfxPsoHandle(it.dev, it.pso, it.is_rect, "Draw");
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    gfxPsoJobFinished(it.dev, 1);
    gfxLifeDrop(&it.pso->o);
    demandDone(1);
    pthread_mutex_lock(&g_bgg_mu);
    g_bgg_cur_dev[wid] = NULL;
    g_bgg_cur_uflag[wid] = NULL;
    pthread_override_t qos_ov = g_bgg_qos_ov[wid];
    g_bgg_qos_ov[wid] = NULL;
    if (slot > 0) atomic_fetch_sub_explicit(&g_bg_normal_active, 1u, memory_order_acq_rel);
    pthread_cond_broadcast(&g_bgg_cv);
    pthread_mutex_unlock(&g_bgg_mu);
    if (qos_ov) (void)pthread_override_qos_class_end_np(qos_ov);
    if (slot > 0) bgNormalWakeOther(1);
  }
  return NULL;
}

static void bgGfxStartLocked(void) {
  if (!g_bgg_started) {
    g_bgg_stop = 0;
    for (int i = 0; i < BG_GFX_WORKERS; i++) pthread_create(&g_bgg_thr[i], NULL, bgGfxWorker, (void *)(uintptr_t)i);
    g_bgg_started = 1;
  }
}

static void bgGfxEnqueue(GfxDevice *dev, GfxPso *p, int is_rect) {
  if (!dev || !p || atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return;
  int use_rect_slot = is_rect && !p->rect;
  _Atomic int *qflag = use_rect_slot ? &p->bg_rect_queued : &p->bg_queued;
  _Atomic int *uflag = use_rect_slot ? &p->bg_rect_urgent : &p->bg_urgent;
  int still_needed = use_rect_slot ? !atomic_load_explicit(&p->rect_done, memory_order_acquire)
                                   : atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
  if (!still_needed || atomic_load_explicit(qflag, memory_order_acquire)) return;
  pthread_mutex_lock(&g_bgg_mu);
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_bgg_stop) {
    pthread_mutex_unlock(&g_bgg_mu);
    return;
  }
  still_needed = use_rect_slot ? !atomic_load_explicit(&p->rect_done, memory_order_acquire)
                               : atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
  if (!still_needed || atomic_load_explicit(qflag, memory_order_acquire)) {
    pthread_mutex_unlock(&g_bgg_mu);
    return;
  }
  bgGfxStartLocked();
  // Recording-time speculative enqueue MUST stay non-blocking when rings are full (submit-time promote handles bounded wait).
  int want_urg = atomic_load_explicit(uflag, memory_order_acquire) != 0;
  int use_urg = want_urg && (g_bgg_urg_tail - g_bgg_urg_head < BG_PSO_CAP);
  int use_bg  = !use_urg && (g_bgg_tail - g_bgg_head < BG_PSO_CAP);
  if ((use_urg || use_bg) && !atomic_exchange_explicit(qflag, 1, memory_order_acq_rel)) {
    gfxLifeAdd(&p->o);
    gfxPsoJobQueued(dev);
    atomic_fetch_add_explicit(&g_demand_active, 1, memory_order_acq_rel);
    if (use_urg) g_bgg_urg_q[g_bgg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    else         g_bgg_q[g_bgg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    pthread_cond_broadcast(&g_bgg_cv);
  }
  pthread_mutex_unlock(&g_bgg_mu);
}

static void *bgPsoWorker(void *arg) {
  uint32_t wid = (uint32_t)(uintptr_t)arg;
  int urgent_only = (wid < BG_PSO_URGENT_RESERVE);
  pthread_set_qos_class_self_np(urgent_only ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED, 0);
  int cur_rel = 0;   // general worker's current USER_INITIATED relative priority
  for (;;) {
    pthread_mutex_lock(&g_bg_mu);
    BgPsoItem it;
    int from_urg = 0;   // converter-lock class of this job (gfxPsoCompileScope)
    int got = 0, slot = 0, capped = 0;   // slot 1 = holds a counted non-urgent slot
    for (;;) {
      if (g_bg_urg_head != g_bg_urg_tail) {
        it = g_bg_urg_q[g_bg_urg_head++ & BG_PSO_MASK];
        from_urg = 1;
        got = 1;
        break;
      }
      if (!urgent_only && g_bg_head != g_bg_tail) {
        slot = bgNormalTryAcquire(g_bg_stop);
        if (slot >= 0) {
          it = g_bg_q[g_bg_head++ & BG_PSO_MASK];
          got = 1;
          break;
        }
        if (!capped) atomic_fetch_add_explicit(&g_bg_normal_capped, 1, memory_order_relaxed);
        capped = 1;
      }
      if (g_bg_stop) break;
      pthread_cond_wait(&g_bg_cv, &g_bg_mu);
    }
    if (!got) {
      pthread_mutex_unlock(&g_bg_mu);
      break;
    }
    atomic_store_explicit(&it.pso->bg_compiling, 1, memory_order_release);
    g_bg_cur_dev[wid] = it.dev;
    g_bg_cur_uflag[wid] = &it.pso->bg_urgent;
    pthread_cond_broadcast(&g_bg_cv);
    pthread_mutex_unlock(&g_bg_mu);
    if (atomic_load_explicit(&it.pso->lazy_pending, memory_order_acquire)) {
      if (!urgent_only) bgWorkerJobQos(!from_urg, &cur_rel);
      gfxPsoCompileScope(from_urg ? GFX_PRIO_URGENT : GFX_PRIO_NORMAL, it.pso);
      gfxPsoEnsure(it.dev, it.pso, "Dispatch");
      gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    }
    gfxPsoJobFinished(it.dev, 1);
    gfxLifeDrop(&it.pso->o);
    demandDone(1);
    pthread_mutex_lock(&g_bg_mu);
    g_bg_cur_dev[wid] = NULL;
    g_bg_cur_uflag[wid] = NULL;
    pthread_override_t qos_ov = g_bg_qos_ov[wid];
    g_bg_qos_ov[wid] = NULL;
    if (slot > 0) atomic_fetch_sub_explicit(&g_bg_normal_active, 1u, memory_order_acq_rel);
    pthread_cond_broadcast(&g_bg_cv);
    pthread_mutex_unlock(&g_bg_mu);
    if (qos_ov) (void)pthread_override_qos_class_end_np(qos_ov);
    if (slot > 0) bgNormalWakeOther(0);
  }
  return NULL;
}

static void bgPsoStartLocked(void) {
  if (!g_bg_started) {
    g_bg_stop = 0;
    for (int i = 0; i < BG_PSO_WORKERS; i++) pthread_create(&g_bg_thr[i], NULL, bgPsoWorker, (void *)(uintptr_t)i);
    g_bg_started = 1;
  }
}

static uint32_t bgPsoEnqueue(GfxDevice *dev, GfxPso **psos, uint32_t n) {
  if (!dev || !psos || !n || atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return 0;
  uint32_t added = 0;
  pthread_mutex_lock(&g_bg_mu);
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_bg_stop) {
    pthread_mutex_unlock(&g_bg_mu);
    return 0;
  }
  bgPsoStartLocked();
  for (uint32_t i = 0; i < n; i++) {
    GfxPso *p = psos[i];
    if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) continue;
    if (atomic_load_explicit(&p->bg_queued, memory_order_acquire)) continue;
    // Recording-time speculative enqueue MUST stay non-blocking when rings are full.
    int use_urg = atomic_load_explicit(&p->bg_urgent, memory_order_acquire) && (g_bg_urg_tail - g_bg_urg_head < BG_PSO_CAP);
    int use_bg  = !use_urg && (g_bg_tail - g_bg_head < BG_PSO_CAP);
    if (!use_urg && !use_bg) continue;
    if (atomic_exchange_explicit(&p->bg_queued, 1, memory_order_acq_rel)) continue;
    gfxLifeAdd(&p->o);
    gfxPsoJobQueued(dev);
    atomic_fetch_add_explicit(&g_demand_active, 1, memory_order_acq_rel);
    if (use_urg) g_bg_urg_q[g_bg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
    else         g_bg_q[g_bg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
    added++;
  }
  if (added) pthread_cond_broadcast(&g_bg_cv);
  pthread_mutex_unlock(&g_bg_mu);
  return added;
}

// The PSO a strict wait promotes is already being compiled by a recording-time background worker (cflag /
// bg_compiling, set when the worker popped it; possibly blocked in the converter lock g_conv). Mark it urgent anyway:
// gfx_pso.c convBoost reads the flag whenever g_conv is handed off, so the in-flight job is granted the converter as
// urgent (and its translation runs at USER_INITIATED); otherwise the strict wait queues behind g_conv for seconds.
// Nothing is queued: the job exists. Returns 0.
// Also override the general worker of pool gfx_pool (0: g_bg compute, 1: g_bgg graphics) that is compiling
// this slot (cflag set) to USER_INTERACTIVE until its job ends (bgBoostCompiling; not when uncapped), so a
// promoted -8 / 0 compile cannot invert behind the strict waiter.
static int bgPromoteCompiling(int gfx_pool, _Atomic int *uflag, const _Atomic int *cflag) {
  if (!(atomic_load_explicit(&g_gfx_r8668b_legacy, memory_order_relaxed) & GFX_R8668B_LEGACY_PROMOTE))
    atomic_store_explicit(uflag, 1, memory_order_release);
  bgBoostCompiling(gfx_pool, uflag, cflag);
  return 0;
}
void gfxBgPsoBoostUtility(const GfxPso *p) {
  if (!p || !atomic_load_explicit(&p->pw_compiling, memory_order_acquire)) return;
  pthread_mutex_lock(&g_pw_mu);
  for (int i = 0; i < g_pw_started; i++) {
    if (g_pw_cur_pso[i] == p && !g_pw_qos_ov[i]) {
      pthread_override_t ov = pthread_override_qos_class_start_np(g_pw_thr[i], QOS_CLASS_USER_INTERACTIVE, 0);
      if (ov) g_pw_qos_ov[i] = ov;
    }
  }
  pthread_mutex_unlock(&g_pw_mu);
}
void gfxBgPsoMarkUrgent(GfxPso *p, int is_rect) {
  if (!p || p->dropped) return;
  gfxBgPsoBoostUtility(p);
  if (p->compute) {
    if (atomic_load_explicit(&p->lazy_pending, memory_order_acquire))
      (void)bgPromoteCompiling(0, &p->bg_urgent, &p->bg_compiling);
    return;
  }
  const int use_rect_slot = is_rect && !p->rect;
  const int still_needed = use_rect_slot ? !atomic_load_explicit(&p->rect_done, memory_order_acquire)
                                         : atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
  if (still_needed)
    (void)bgPromoteCompiling(1, use_rect_slot ? &p->bg_rect_urgent : &p->bg_urgent,
                             use_rect_slot ? &p->bg_rect_compiling : &p->bg_compiling);
}

// Promote a blocking PSO to the urgent tier (called from ExecuteCommandLists with NO device/queue locks held).
// Honors `deadline_ns` (CLOCK_UPTIME_RAW ns; 0 => now + device timeout).
// Returns: 0 = already ready/compiling/urgent, 1 = promoted existing queued item, 2 = newly enqueued,
//          -ETIMEDOUT = urgent ring stayed full past deadline_ns, -1 = stopped/quiesced.
int gfxBgPsoPromote(GfxDevice *dev, GfxPso *p, int is_rect, int to_front, uint64_t deadline_ns) {
  if (!dev || !p || p->dropped) return 0;
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) return -1;
  if (!deadline_ns) {
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    deadline_ns = now_ns + (uint64_t)gfxDevicePsoWaitTimeoutMs(dev) * 1000000ull;
  }
  if (p->compute) {
    if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) return 0;
    if (atomic_load_explicit(&p->bg_compiling, memory_order_acquire))
      return bgPromoteCompiling(0, &p->bg_urgent, &p->bg_compiling);
    if (atomic_load_explicit(&p->bg_urgent, memory_order_acquire)) return 0;
    pthread_mutex_lock(&g_bg_mu);
    if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_bg_stop) {
      pthread_mutex_unlock(&g_bg_mu);
      return -1;
    }
    bgPsoStartLocked();
    while (!g_bg_stop &&
           !atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) &&
           atomic_load_explicit(&p->lazy_pending, memory_order_acquire) &&
           !atomic_load_explicit(&p->bg_compiling, memory_order_acquire) &&
           !atomic_load_explicit(&p->bg_urgent, memory_order_acquire) &&
           g_bg_urg_tail - g_bg_urg_head >= BG_PSO_CAP) {
      uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      if (now_ns >= deadline_ns) {
        pthread_mutex_unlock(&g_bg_mu);
        return -ETIMEDOUT;
      }
      uint64_t rem_ns = deadline_ns - now_ns;
      struct timespec rel = { (time_t)(rem_ns / 1000000000ull), (long)(rem_ns % 1000000000ull) };
      (void)pthread_cond_timedwait_relative_np(&g_bg_cv, &g_bg_mu, &rel);
    }
    if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire) ||
        atomic_load_explicit(&p->bg_compiling, memory_order_acquire) ||
        atomic_load_explicit(&p->bg_urgent, memory_order_acquire)) {
      pthread_mutex_unlock(&g_bg_mu);
      if (atomic_load_explicit(&p->lazy_pending, memory_order_acquire) &&
          atomic_load_explicit(&p->bg_compiling, memory_order_acquire))
        return bgPromoteCompiling(0, &p->bg_urgent, &p->bg_compiling);
      return 0;
    }
    if (g_bg_stop || atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) {
      pthread_mutex_unlock(&g_bg_mu);
      return -1;
    }
    atomic_store_explicit(&p->bg_urgent, 1, memory_order_release);
    int rc = 0;
    int moved = 0;
    if (atomic_load_explicit(&p->bg_queued, memory_order_acquire)) {
      uint32_t wr = g_bg_head;
      for (uint32_t rd = g_bg_head; rd != g_bg_tail; rd++) {
        BgPsoItem cur = g_bg_q[rd & BG_PSO_MASK];
        if (!moved && cur.pso == p) { moved = 1; continue; }
        g_bg_q[wr++ & BG_PSO_MASK] = cur;
      }
      g_bg_tail = wr;
    }
    if (moved) {
      if (to_front) g_bg_urg_q[--g_bg_urg_head & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
      else          g_bg_urg_q[g_bg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
      pthread_cond_broadcast(&g_bg_cv);
      rc = 1;
    } else if (!atomic_exchange_explicit(&p->bg_queued, 1, memory_order_acq_rel)) {
      gfxLifeAdd(&p->o);
      gfxPsoJobQueued(dev);
      atomic_fetch_add_explicit(&g_demand_active, 1, memory_order_acq_rel);
      if (to_front) g_bg_urg_q[--g_bg_urg_head & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
      else          g_bg_urg_q[g_bg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, 0};
      pthread_cond_broadcast(&g_bg_cv);
      rc = 2;
    }
    pthread_mutex_unlock(&g_bg_mu);
    return rc;
  }
  int use_rect_slot = is_rect && !p->rect;
  _Atomic int *qflag = use_rect_slot ? &p->bg_rect_queued : &p->bg_queued;
  _Atomic int *uflag = use_rect_slot ? &p->bg_rect_urgent : &p->bg_urgent;
  _Atomic int *cflag = use_rect_slot ? &p->bg_rect_compiling : &p->bg_compiling;
  int still_needed = use_rect_slot ? !atomic_load_explicit(&p->rect_done, memory_order_acquire)
                                   : atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
  if (!still_needed) return 0;
  if (atomic_load_explicit(cflag, memory_order_acquire)) return bgPromoteCompiling(1, uflag, cflag);
  if (atomic_load_explicit(uflag, memory_order_acquire)) return 0;
  pthread_mutex_lock(&g_bgg_mu);
  if (atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || g_bgg_stop) {
    pthread_mutex_unlock(&g_bgg_mu);
    return -1;
  }
  bgGfxStartLocked();
  for (;;) {
    still_needed = use_rect_slot ? !atomic_load_explicit(&p->rect_done, memory_order_acquire)
                                 : atomic_load_explicit(&p->lazy_pending, memory_order_acquire);
    if (g_bgg_stop || atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire) || !still_needed ||
        atomic_load_explicit(cflag, memory_order_acquire) ||
        atomic_load_explicit(uflag, memory_order_acquire) ||
        g_bgg_urg_tail - g_bgg_urg_head < BG_PSO_CAP) break;
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now_ns >= deadline_ns) {
      pthread_mutex_unlock(&g_bgg_mu);
      return -ETIMEDOUT;
    }
    uint64_t rem_ns = deadline_ns - now_ns;
    struct timespec rel = { (time_t)(rem_ns / 1000000000ull), (long)(rem_ns % 1000000000ull) };
    (void)pthread_cond_timedwait_relative_np(&g_bgg_cv, &g_bgg_mu, &rel);
  }
  if (!still_needed ||
      atomic_load_explicit(cflag, memory_order_acquire) ||
      atomic_load_explicit(uflag, memory_order_acquire)) {
    pthread_mutex_unlock(&g_bgg_mu);
    if (still_needed && atomic_load_explicit(cflag, memory_order_acquire)) return bgPromoteCompiling(1, uflag, cflag);
    return 0;
  }
  if (g_bgg_stop || atomic_load_explicit(&dev->pso_quiesced, memory_order_acquire)) {
    pthread_mutex_unlock(&g_bgg_mu);
    return -1;
  }
  atomic_store_explicit(uflag, 1, memory_order_release);
  int rc = 0;
  int moved = 0;
  if (atomic_load_explicit(qflag, memory_order_acquire)) {
    uint32_t wr = g_bgg_head;
    for (uint32_t rd = g_bgg_head; rd != g_bgg_tail; rd++) {
      BgPsoItem cur = g_bgg_q[rd & BG_PSO_MASK];
      int cur_rect = cur.is_rect && !cur.pso->rect;
      if (!moved && cur.pso == p && cur_rect == use_rect_slot) { moved = 1; continue; }
      g_bgg_q[wr++ & BG_PSO_MASK] = cur;
    }
    g_bgg_tail = wr;
  }
  if (moved) {
    if (to_front) g_bgg_urg_q[--g_bgg_urg_head & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    else          g_bgg_urg_q[g_bgg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    pthread_cond_broadcast(&g_bgg_cv);
    rc = 1;
  } else if (!atomic_exchange_explicit(qflag, 1, memory_order_acq_rel)) {
    gfxLifeAdd(&p->o);
    gfxPsoJobQueued(dev);
    atomic_fetch_add_explicit(&g_demand_active, 1, memory_order_acq_rel);
    if (to_front) g_bgg_urg_q[--g_bgg_urg_head & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    else          g_bgg_urg_q[g_bgg_urg_tail++ & BG_PSO_MASK] = (BgPsoItem){dev, p, is_rect};
    pthread_cond_broadcast(&g_bgg_cv);
    rc = 2;
  }
  pthread_mutex_unlock(&g_bgg_mu);
  return rc;
}

void gfxBgPsoStop(GfxDevice *d) {
  pthread_t me = pthread_self();
  // Drain both utility queues first WITHOUT clearing lazy_pending (prewarm is opportunistic).
  for (;;) {
    UtilityItem drop[64]; uint8_t drop_idle[64]; uint32_t ndrop = 0;
    pthread_mutex_lock(&g_pw_mu);
    if (g_pw_class_dev && (!d || g_pw_class_dev == d)) {   // nothing is loaded any more; psoDestroy frees what is parked
      GfxDevice *cd = g_pw_class_dev;
      g_pw_class_dev = NULL;
      pthread_mutex_unlock(&g_pw_mu);
      gfxLifeDrop(&cd->o);
      continue;
    }
    if (g_pw_started) {
      UtilityQueue *queues[] = {&g_pw_live_q, &g_pw_prewarm_q, &g_pw_idle_cs_q, &g_pw_spare_q};
      for (unsigned k = 0; k < 4; ++k) {
        UtilityQueue *q = queues[k];
        uint32_t wr = q->head;
        for (uint32_t rd = q->head; rd != q->tail; rd++) {
          UtilityItem it = q->items[rd % BG_PW_CAP];
          if ((!d || it.dev == d) && ndrop < 64u) {
            if (q == &g_pw_prewarm_q)
              atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, ~PW_SPECULATIVE, memory_order_release);
            else if (q == &g_pw_idle_cs_q) {
              atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, (it.variant & PW_RECT_ITEM) ? ~PW_RECT_ITEM : ~PW_IDLE_CS, memory_order_release);
              if (it.variant & PW_STRICT_ITEM) atomic_fetch_sub_explicit(&g_pw_strict_n, 1, memory_order_relaxed);
            }
            drop_idle[ndrop] = (uint8_t)(q == &g_pw_idle_cs_q);
            drop[ndrop++] = it;
          } else {
            q->items[wr++ % BG_PW_CAP] = it;
          }
        }
        q->tail = wr;
      }
      // The parked idle boot CS, same as the idle queue (pins, job counts and PW_IDLE_CS released below).
      {
        uint32_t wr = g_pw_idle_ovf_head;
        for (uint32_t rd = g_pw_idle_ovf_head; rd != g_pw_idle_ovf_n; rd++) {
          UtilityItem it = g_pw_idle_ovf[rd];
          if ((!d || it.dev == d) && ndrop < 64u) {
            atomic_fetch_and_explicit(&it.pso->lazy->utility_pending, (it.variant & PW_RECT_ITEM) ? ~PW_RECT_ITEM : ~PW_IDLE_CS, memory_order_release);
            if (it.variant & PW_STRICT_ITEM) atomic_fetch_sub_explicit(&g_pw_strict_n, 1, memory_order_relaxed);
            drop_idle[ndrop] = 1;
            drop[ndrop++] = it;
          } else {
            g_pw_idle_ovf[wr++] = it;
          }
        }
        g_pw_idle_ovf_n = wr;
        if (g_pw_idle_ovf_head == g_pw_idle_ovf_n) g_pw_idle_ovf_head = g_pw_idle_ovf_n = 0;
        pwIdleRefillLocked();
      }
      if (ndrop) pthread_cond_broadcast(&g_pw_cv);
      if (!ndrop) {
        int busy = 0;
        for (int i = 0; i < BG_PW_WORKERS; i++) {
          if (g_pw_cur_dev[i] && (!d || g_pw_cur_dev[i] == d) && !pthread_equal(me, g_pw_thr[i])) { busy = 1; break; }
        }
        if (!busy) {
          if (!d) atomic_store_explicit(&g_pw_idle_woken, 0, memory_order_relaxed);
          // Forget the dedup keys (a later device must warm its own); with nothing parked, free the arrays.
          if (g_pw_idle_keys_cap) memset(g_pw_idle_keys, 0, (size_t)g_pw_idle_keys_cap * sizeof *g_pw_idle_keys);
          g_pw_idle_keys_n = 0;
          if (!d && g_pw_idle_ovf_head == g_pw_idle_ovf_n) {
            free(g_pw_idle_ovf); g_pw_idle_ovf = NULL; g_pw_idle_ovf_head = g_pw_idle_ovf_n = g_pw_idle_ovf_cap = 0;
            free(g_pw_idle_keys); g_pw_idle_keys = NULL; g_pw_idle_keys_cap = 0;
          }
          pwIdleMirrorLocked();
          pthread_mutex_unlock(&g_pw_mu);
          break;
        }
        pthread_cond_wait(&g_pw_cv, &g_pw_mu);
      }
    } else {
      pthread_mutex_unlock(&g_pw_mu);
      break;
    }
    pthread_mutex_unlock(&g_pw_mu);
    for (uint32_t i = 0; i < ndrop; i++) {
      if (!drop_idle[i])
        atomic_fetch_and_explicit(&drop[i].pso->lazy->utility_pending, ~(1u << drop[i].variant), memory_order_release);
      if (drop_idle[i]) gfxPsoIdleJobFinished(drop[i].dev, 0);   // the bucket it was queued in
      else gfxPsoJobFinished(drop[i].dev, 0);
      gfxLifeDrop(&drop[i].pso->o);
    }
  }
  // Allocation-free chunked compaction: remove matching queued items (both urgent & bg) in 64-item stack batches,
  // drop refs outside the lock, then wait only for workers currently running on device `d`.
  for (;;) {
    BgPsoItem drop[64]; uint32_t ndrop = 0;
    pthread_mutex_lock(&g_bg_mu);
    if (g_bg_started) {
      uint32_t uwr = g_bg_urg_head;
      for (uint32_t rd = g_bg_urg_head; rd != g_bg_urg_tail; rd++) {
        BgPsoItem it = g_bg_urg_q[rd & BG_PSO_MASK];
        if ((!d || it.dev == d) && ndrop < 64u) {
          drop[ndrop++] = it;
        } else {
          g_bg_urg_q[uwr++ & BG_PSO_MASK] = it;
        }
      }
      g_bg_urg_tail = uwr;
      uint32_t wr = g_bg_head;
      for (uint32_t rd = g_bg_head; rd != g_bg_tail; rd++) {
        BgPsoItem it = g_bg_q[rd & BG_PSO_MASK];
        if ((!d || it.dev == d) && ndrop < 64u) {
          drop[ndrop++] = it;
        } else {
          g_bg_q[wr++ & BG_PSO_MASK] = it;
        }
      }
      g_bg_tail = wr;
      if (ndrop) pthread_cond_broadcast(&g_bg_cv);
      if (!ndrop) {
        int busy = 0;
        for (int i = 0; i < BG_PSO_WORKERS; i++) {
          if (g_bg_cur_dev[i] && (!d || g_bg_cur_dev[i] == d) && !pthread_equal(me, g_bg_thr[i])) { busy = 1; break; }
        }
        if (!busy) { pthread_mutex_unlock(&g_bg_mu); break; }
        pthread_cond_wait(&g_bg_cv, &g_bg_mu);
      }
    } else {
      pthread_mutex_unlock(&g_bg_mu);
      break;
    }
    pthread_mutex_unlock(&g_bg_mu);
    demandDone(ndrop);
    for (uint32_t i = 0; i < ndrop; i++) {
      gfxPsoMarkQuiesced(drop[i].dev, drop[i].pso, 0);
      gfxPsoJobFinished(drop[i].dev, 0);
      gfxLifeDrop(&drop[i].pso->o);
    }
  }
  for (;;) {
    BgPsoItem drop[64]; uint32_t ndrop = 0;
    pthread_mutex_lock(&g_bgg_mu);
    if (g_bgg_started) {
      uint32_t uwr = g_bgg_urg_head;
      for (uint32_t rd = g_bgg_urg_head; rd != g_bgg_urg_tail; rd++) {
        BgPsoItem it = g_bgg_urg_q[rd & BG_PSO_MASK];
        if ((!d || it.dev == d) && ndrop < 64u) {
          drop[ndrop++] = it;
        } else {
          g_bgg_urg_q[uwr++ & BG_PSO_MASK] = it;
        }
      }
      g_bgg_urg_tail = uwr;
      uint32_t wr = g_bgg_head;
      for (uint32_t rd = g_bgg_head; rd != g_bgg_tail; rd++) {
        BgPsoItem it = g_bgg_q[rd & BG_PSO_MASK];
        if ((!d || it.dev == d) && ndrop < 64u) {
          drop[ndrop++] = it;
        } else {
          g_bgg_q[wr++ & BG_PSO_MASK] = it;
        }
      }
      g_bgg_tail = wr;
      if (ndrop) pthread_cond_broadcast(&g_bgg_cv);
      if (!ndrop) {
        int busy = 0;
        for (int i = 0; i < BG_GFX_WORKERS; i++) {
          if (g_bgg_cur_dev[i] && (!d || g_bgg_cur_dev[i] == d) && !pthread_equal(me, g_bgg_thr[i])) { busy = 1; break; }
        }
        if (!busy) { pthread_mutex_unlock(&g_bgg_mu); break; }
        pthread_cond_wait(&g_bgg_cv, &g_bgg_mu);
      }
    } else {
      pthread_mutex_unlock(&g_bgg_mu);
      break;
    }
    pthread_mutex_unlock(&g_bgg_mu);
    demandDone(ndrop);
    for (uint32_t i = 0; i < ndrop; i++) {
      gfxPsoMarkQuiesced(drop[i].dev, drop[i].pso, drop[i].is_rect);
      gfxPsoJobFinished(drop[i].dev, 0);
      gfxLifeDrop(&drop[i].pso->o);
    }
  }
  if (d) gfxPsoNotifyReady(d);
}

// lazy PSO resolution on Close()
static void resolvePendOps(GfxList *l) {
  if (!l->pend_ops.n) return;
  // Ensure every still-pending PSO is enqueued on its BG pool so compilation overlaps with recording.
  // If ANY op is still compiling OR failed to compile (ph == 0), keep pend_ops on the blob so
  // ExecuteCommandLists waits for it and fails loudly on a compile failure instead of dropping the op.
  int all_ready_ok = 1;
  for (uint32_t i = 0; i < l->pend_ops.n; i++) {
    GfxPendOp *po = &l->pend_ops.v[i];
    if (!gfxVariantReady(po->pso, gfxPendVariant(po))) {
      all_ready_ok = 0;
      if (po->kind & (GFX_PENDING_LIVE | GFX_PENDING_STIPPLE))
        (void)gfxQueueLiveVariant(l->o.dev, po->pso, gfxPendVariant(po));
      else if (po->kind & GFX_PENDING_DISPATCH) (void)bgPsoEnqueue(l->o.dev, &po->pso, 1);
      else bgGfxEnqueue(l->o.dev, po->pso, (int)po->is_rect);
    } else if (!gfxVariantHandle(po->pso, gfxPendVariant(po))) {
      all_ready_ok = 0;
    }
  }
  if (!all_ready_ok) return;
  // Fast path: every referenced PSO is already READY with a valid handle — patch directly into the list.
  for (uint32_t i = 0; i < l->pend_ops.n; i++) {
    GfxPendOp *po = &l->pend_ops.v[i];
    ExecHandle ph = gfxVariantHandle(po->pso, gfxPendVariant(po));
    if (atomic_load_explicit(&po->pso->stores_image, memory_order_acquire)) l->uav_image_work = 1;
    if (po->kind & GFX_PENDING_DISPATCH) l->disp.v[po->idx].pipeline = ph;
    else l->draws.v[po->idx].pipeline = ph;
  }
  releasePendOps(l);
}

// close
static HRESULT listClose(void *t) {
  static const char W[] = LIST("Close");
  GfxList *l = t; GfxDevice *d = l->o.dev;
  if (!l->open) return lerr(l, E_FAIL, W, "command list is already closed");
  if (l->err == S_OK && !guardOpen(l, W)) l->err = E_FAIL;
  if (l->err == S_OK) { resolvePendOps(l); settle(l); }
  else releasePendOps(l);
  GfxBlob *b = l->err == S_OK ? calloc(1, sizeof *b) : NULL;
  if (b) {
    size_t at = 0, off[17];
#define SIZE(i, vec) off[i] = at; at = up(at + (size_t)l->vec.n * sizeof *l->vec.v, 16)
    SIZE(0, ops); SIZE(1, passes); SIZE(2, draws); SIZE(3, disp); SIZE(4, copies); SIZE(5, clears); SIZE(6, rects); SIZE(7, barriers); SIZE(8, labels);
    SIZE(9, rasters); SIZE(10, binds); SIZE(11, upload); SIZE(12, build_as); SIZE(13, copy_as); SIZE(14, rt_geoms); SIZE(15, bar_ranges); SIZE(16, resolves);
    int guard = d->inline_guard;
    b->bytes = guard ? (size_t)up(at, (uint64_t)getpagesize()) : at;
    if (b->bytes) {
      if (guard) {
        b->region = mmap(NULL, b->bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (b->region == MAP_FAILED) { free(b); b = NULL; lerr(l, E_OUTOFMEMORY, W, "stream memory"); }
        else { b->is_mmap = 1; b->cap = b->bytes; }
      } else {
        b->region = blobPoolTake(l->a, b->bytes, &b->cap);
        if (!b->region) { free(b); b = NULL; lerr(l, E_OUTOFMEMORY, W, "stream memory"); }
        else { b->is_mmap = 0; }
      }
    }
    if (b) {
      uint8_t *m = b->region; ExecStream *s = &b->s;
      s->version = EXEC_VERSION;
#define PUT(i, vec, ptr, count) s->count = l->vec.n; if (l->vec.n) { memcpy(m + off[i], l->vec.v, l->vec.n * sizeof *l->vec.v); s->ptr = (void *)(m + off[i]); }
      PUT(0, ops, ops, nops) PUT(1, passes, passes, npasses) PUT(2, draws, draws, ndraws) PUT(3, disp, dispatches, ndispatches) PUT(4, copies, copies, ncopies)
      PUT(5, clears, clears, nclears) PUT(6, rects, rects, nrects) PUT(7, barriers, barriers, nbarriers) PUT(8, labels, labels, nlabels)
      PUT(9, rasters, rasters, nrasters) PUT(10, binds, binds, nbinds)
      PUT(12, build_as, build_as, nbuild_as) PUT(13, copy_as, copy_as, ncopy_as) PUT(14, rt_geoms, rt_geoms, nrt_geoms) PUT(15, bar_ranges, bar_ranges, nbar_ranges) PUT(16, resolves, resolves, nresolves)
      if (xnrecOn()) xnrecListClose(l, s);   // the list's root notes now belong to its stream
      if (l->upload.n) { memcpy(m + off[11], l->upload.v, l->upload.n * 4); s->upload = m + off[11]; s->upload_bytes = l->upload.n * 4; }
      if (guard && b->bytes) {
        b->hash = gfxHash(m, b->bytes);
        mprotect(m, b->bytes, PROT_READ);
      }
      b->shader_work = l->draws.n || l->disp.n;
      b->uav_image_work = l->uav_image_work;
      b->has_indirect_va = l->has_indirect_va;
      coalesceVaSpans(l);
#define COPY(field, n_, vec) if (l->vec.n) { b->field = malloc(l->vec.n * sizeof *l->vec.v); if (!b->field) abort(); memcpy(b->field, l->vec.v, l->vec.n * sizeof *l->vec.v); b->n_ = l->vec.n; }
      COPY(written, nwritten, written) COPY(drawn, ndrawn, drawn) COPY(activate, nactivate, activate) COPY(sync_tex, nsync_tex, sync_tex) COPY(tm_use, ntm_use, tm_use) COPY(tm_into, ntm_into, tm_into) COPY(tm_act, ntm_act, tm_act) COPY(tm_over, ntm_over, tm_over) COPY(waits, nwaits, waits) COPY(va_spans, nva_spans, va_spans) COPY(uav_moves, nuav_moves, uav_moves)
      b->stored = l->stored;
      if (l->uav_moves.n && l->written.n) {
        if (!(b->written_uav = malloc(l->written.n))) abort();
        memcpy(b->written_uav, l->written_uav.v, l->written.n);
      }
      if (s->ncopies || s->nclears || s->nresolves || s->nlabels) {
        uint32_t n = 0;
        TexRawWrite w;
        for (uint32_t k = 0; k < s->nops; k++) n += gfxRawWriteOf(s, k, &w);
        if (n && !(b->raw_ops = malloc(n * sizeof *b->raw_ops))) abort();
        for (uint32_t k = 0; b->nraw_ops < n; k++) if (gfxRawWriteOf(s, k, &w)) b->raw_ops[b->nraw_ops++] = k;
      }
      if (l->tm_over.n) {
        if (!(b->written_over = malloc(l->written.n))) abort();
        for (uint32_t i = 0; i < l->written.n; i++) b->written_over[i] = l->written_told.v[i] == l->written_seq.v[i];
      }
      if (guard) { COPY(ranges, nranges, ranges) }
      if (l->pend_ops.n) {
        b->pend_ops = malloc(l->pend_ops.n * sizeof *b->pend_ops);
        if (!b->pend_ops) abort();
        memcpy(b->pend_ops, l->pend_ops.v, l->pend_ops.n * sizeof *b->pend_ops);
        b->npend_ops = l->pend_ops.n;
        l->pend_ops.n = 0; // ownership of gfxLifeAdd refs transferred to blob
      }
      if (l->used_psos.n) {
        b->used_psos = malloc(l->used_psos.n * sizeof *b->used_psos);
        if (!b->used_psos) abort();
        memcpy(b->used_psos, l->used_psos.v, l->used_psos.n * sizeof *b->used_psos);
        b->nused_psos = l->used_psos.n;
        l->used_psos.n = 0; // ownership of gfxLifeAdd refs transferred to blob
        l->last_used_pso = NULL;
        l->last_used_rect = 0u;
      }
    }
  } else if (l->err == S_OK) l->err = E_OUTOFMEMORY;
  if (!b) { releasePendOps(l); releaseUsedPsos(l); }
  for (uint32_t i = 0; i < l->ranges.n; i++) {
    GfxChunk *c = l->ranges.v[i].chunk;
    if (!d->inline_guard) { c->used = up(c->used, 256); continue; }
    // read-only seal, whole host pages (prevents sub-page PROT_READ traps on next list's inlineAlloc)
    c->used = up(c->used, sealAlign());
    if (!b) continue;
    GfxRange *r = &b->ranges[i];
    r->bytes = c->used - r->at; r->hash = gfxHash((void *)(uintptr_t)(c->va + r->at), r->bytes);
    MemErr e = memProtect(d->mem, c->va + r->at, r->bytes, MEM_R | MEM_COHERENT | MEM_GPU_R, NULL);
    if (e != MEM_OK) { gfxFault(d, "mem", W, "seal: %s", memText(e)); l->err = E_FAIL; }
    gfxLock(d);
    if (!c->sealed) { c->snext = d->sealed_chunks; __atomic_store_n(&d->sealed_chunks, c, __ATOMIC_RELEASE); }
    c->sealed = c->used;
    gfxUnlock(d);
  }
  gfxLock(d);
  uint64_t lseq = l->open_cons.active ? l->open_cons.seq : 0;
  gfxConsumerUnregisterLocked(d, &l->open_cons);
  if (b) {
    int has_tex_copy = 0;
    for (uint32_t i = 0; i < b->s.ncopies; i++) {
      if (b->s.copies[i].kind != EXEC_COPY_MEMORY) { has_tex_copy = 1; break; }
    }
    if (b->shader_work || b->nactivate > 0 || b->s.npasses > 0 || b->s.nclears > 0 ||
        b->s.nbuild_as > 0 || b->s.ncopy_as > 0 || b->npend_ops > 0 || has_tex_copy) {
      uint64_t bseq = lseq ? lseq : ++d->consumer_seq;
      gfxConsumerRegisterLocked(d, &b->blob_cons, bseq);
    }
    b->next = l->a->blobs; l->a->blobs = b;
  }
  l->a->open = NULL;
  gfxConsumerSyncLocked(d);
  gfxUnlock(d);
  l->blob = b; l->open = 0; l->cons_registered = 0;
  return l->err;
}
GfxBlob *gfxListBlobPeek(void *list, uint32_t qtype) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l || l->open || l->err != S_OK || !l->blob || !l->a || l->epoch != l->a->epoch || l->type != qtype) return NULL;
  return l->blob;
}
GfxBlob *gfxListBlob(void *list, uint32_t qtype, const char *where, GfxAlloc **a) {
  GfxList *l = gfxAs(list, K_LIST);
  if (!l) return NULL;
  GfxDevice *d = l->o.dev;
  if (l->open) { gfxFault(d, "open-list", where, "command list is still open"); return NULL; }
  if (l->err != S_OK || !l->blob) { gfxFault(d, "bad-list", where, "command list recorded an error (0x%08x)", (unsigned)l->err); return NULL; }
  if (l->epoch != l->a->epoch) { gfxFault(d, "inline-write", where, "allocator was reset after this list was closed"); return NULL; }
  if (l->type != qtype) { gfxFault(d, "invalid", where, "list type %u on queue type %u", l->type, qtype); return NULL; }
  if (!guardBlob(d, l->blob, where)) return NULL;
  *a = l->a;
  return l->blob;
}

static const ID3D12GraphicsCommandList6Vtbl vt = {
  GFX_VT_CHILD, getType, listClose, listReset, clearState, drawInstanced, drawIndexed, dispatchCS, copyBuffer, copyTexture, copyResource, noCopyTiles, noResolve,
  topology, viewports, scissors, blendFactor, stencilRef, pipeline, barrier, noBundle, heaps, cRS, gRS, cT, gT, c1, g1, cN, gN, cCbv, gCbv, cSrv, gSrv, cUav, gUav,
  setIB, setVB, noSO, setTargets, clearDSV, clearRTV, clearUint, clearFloat, discardResource, beginQuery, endQuery, resolveQuery, predication, marker, marker, endEvent, executeIndirect,
  noAtomic, noAtomic64, depthBounds, noSamplePos, noResolveR, noInstMask, writeImmediate, protectedSession, noBeginRP, noEndRP, noInitMeta, noExecMeta, buildAS, emitAS,
  copyAS, noPso1, noRays, shadingRate, noRateImg, dispatchMesh};

HRESULT gfxCreateList(void *This, UINT node, UINT type, void *alloc, void *pso, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateCommandList";
  GfxDevice *d = This;
  if (!out) return S_FALSE;
  *out = NULL;
  if (node > 1) return gfxRefuse(d, E_INVALIDARG, W, "node mask");
  if (type != 0 && type != 2 && type != 3) return gfxRefuse(d, E_NOTIMPL, W, "type %u", type);
  GfxList *l = calloc(1, sizeof *l);
  if (!l) return E_OUTOFMEMORY;
  l->type = type;
  gfxObjInit(&l->o, d, K_LIST, &vt, listDestroy);
  HRESULT hr = start(l, alloc, pso, W);
  if (hr != S_OK) { gfxRelease(l); return hr; }
  return gfxObjOut(&l->o, id, out);
}

static void probeOneDescriptor(GfxDevice *d, const char *tag, const char *loc, uint64_t desc_va) {
  uint32_t w[8] = {0};
  if (!gfxGuestRead(d, desc_va, w, sizeof w)) {
    fprintf(stderr, "[1DRAW %s] %s @0x%llx UNREADABLE\n", tag, loc, (unsigned long long)desc_va);
    return;
  }
  uint32_t any_nz = w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7];
  if (!any_nz) {
    fprintf(stderr, "[1DRAW %s] %s @0x%llx WORDS=ALL_ZERO\n", tag, loc, (unsigned long long)desc_va);
    return;
  }
  int is_img = (w[0] == XN_DESC_IMAGE_W0 && w[7] == XN_DESC_IMAGE_W7 && w[6] == ~w[4]);
  if (!is_img) {
    fprintf(stderr, "[1DRAW %s] %s @0x%llx NON_IMG w=[%08x %08x %08x %08x | %08x %08x %08x %08x]\n",
            tag, loc, (unsigned long long)desc_va, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    return;
  }
  uint32_t row = w[4], gen = w[5];
  GfxResource *res = NULL;
  uint32_t r_live = 0, r_gen = 0;
  gfxLock(d);
  if (row > 0 && row < d->cfg.view_rows) {
    r_live = xn_ra_row_is_live(d->ra, row, gen, NULL) ? 1u : 0u;
    r_gen = r_live ? gen : 0u;
    res = d->row_res[row];
    if (res) gfxAddRef(res);
  }
  gfxUnlock(d);
  uint64_t va = res ? res->va : 0;
  uint32_t pg_cpu = va ? memPageAt(d->mem, va) : MEM_NONE;
  uint32_t pg_gpu = va ? memGpuPageAt(d->mem, va) : MEM_NONE;
  TexProbeInfo tp = {0};
  if (va) texProbeVa(d->tex, va, &tp);
  uint8_t cpu16[16] = {0};
  uint32_t cpu_nz4k = 0;
  if (pg_cpu != MEM_NONE) {
    const uint8_t *pb = (const uint8_t *)memPagePin(d->mem, pg_cpu);
    if (pb) {
      size_t off = (size_t)(va % MEM_PAGE);
      size_t n16 = (MEM_PAGE - off < 16) ? (MEM_PAGE - off) : 16;
      memcpy(cpu16, pb + off, n16);
      size_t n4k = (MEM_PAGE - off < 4096) ? (MEM_PAGE - off) : 4096;
      for (size_t i = 0; i < n4k; i++) if (pb[off + i]) cpu_nz4k++;
      memPageUnpin(d->mem, pg_cpu);
    }
  }
  uint8_t twin[64] = {0};
  int twin_ok = 0;
  uint32_t twin_nz = 0;
  if (res && res->tex && res->tf.bytes && res->tf.bytes <= 16 && res->tf.block_w <= 4 && res->tf.block_h <= 4 && !res->tf.depth) {
    uint32_t rw = res->tf.block_w ? res->tf.block_w : 1u;
    uint32_t rh = res->tf.block_h ? res->tf.block_h : 1u;
    if (rw <= res->desc.Width && rh <= res->desc.Height) {
      uint32_t reg[6] = {0, 0, 0, rw, rh, 1};
      size_t rbytes = res->tf.bytes;
      if (rbytes <= sizeof twin && execReadTexture(d->exec, res->tex, 0, 0, reg, twin, rbytes)) {
        twin_ok = 1;
        for (size_t i = 0; i < rbytes; i++) if (twin[i]) twin_nz++;
      }
    }
  }
  fprintf(stderr,
          "[1DRAW %s] %s row=%u(live=%u g=%u/%u) res_va=0x%llx %llux%u fmt=%u lay=0x%x pg(cpu=%u,gpu=%u) "
          "tex(found=%d h=%u wr=%u m=%u C=%u G=%u B=%u S=%u) "
          "cpu16=[%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x](nz4k=%u) "
          "twin(ok=%d nz=%u [%02x%02x%02x%02x %02x%02x%02x%02x])\n",
          tag, loc, row, r_live, gen, r_gen, (unsigned long long)va,
          res ? (unsigned long long)res->desc.Width : 0ull, res ? res->desc.Height : 0u,
          res ? res->desc.Format : 0u, res ? res->desc.Layout : 0u,
          pg_cpu, pg_gpu,
          tp.found, tp.handle, tp.writable, tp.mode, tp.n_cpu, tp.n_gpu, tp.n_both, tp.n_stale,
          cpu16[0], cpu16[1], cpu16[2], cpu16[3], cpu16[4], cpu16[5], cpu16[6], cpu16[7],
          cpu16[8], cpu16[9], cpu16[10], cpu16[11], cpu16[12], cpu16[13], cpu16[14], cpu16[15], cpu_nz4k,
          twin_ok, twin_nz, twin[0], twin[1], twin[2], twin[3], twin[4], twin[5], twin[6], twin[7]);
  if (res) gfxRelease(res);
}

void gfxProbeListSrvs(void *list, const char *tag) {
  GfxList *l = list;
  if (!l || !l->o.dev) return;
  GfxDevice *d = l->o.dev;
  Root *rt = &l->root[0];
  fprintf(stderr, "[1DRAW %s] pso=%p(h=%u) nrt=%u rs=%p(nparams=%u) views_va=0x%llx(n=%u) samp_va=0x%llx\n",
          tag, (void *)l->pso, l->pso ? l->pso->h : 0u, l->nrt,
          (void *)rt->rs, rt->rs ? rt->rs->nparams : 0u,
          l->views ? (unsigned long long)l->views->va : 0ull,
          l->views ? l->views->desc.NumDescriptors : 0u,
          l->samplers ? (unsigned long long)l->samplers->va : 0ull);
  int probed = 0;
  if (l->pso && l->pso->map[1].n) {
    uint32_t pw[GFX_MAX_USER] = {0};
    evalBindWords(l, &l->pso->map[1], rt, pw);
    fprintf(stderr, "[1DRAW %s] ps_user(n=%u):", tag, l->pso->map[1].n);
    for (uint32_t i = 0; i < l->pso->map[1].n && i < 16; i++) fprintf(stderr, " s%u=%08x(src=%u,p=%u)", i, pw[i], l->pso->map[1].w[i].src, l->pso->map[1].w[i].param);
    fputc('\n', stderr);
  }
  if (rt->rs) {
    for (uint32_t p = 0; p < rt->rs->nparams && p < GFX_MAX_PARAMS; p++) {
      uint8_t pt = rt->rs->p[p].type;
      if (pt == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && rt->va[p]) {
        uint64_t base = rt->va[p];
        int any_table_nz = 0;
        for (uint32_t s = 0; s < 16; s++) {
          uint32_t w[8] = {0};
          if (gfxGuestRead(d, base + (uint64_t)s * 32ull, w, sizeof w)) {
            if (w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7]) {
              char loc[48]; snprintf(loc, sizeof loc, "tbl[p=%u s=%u]", p, s);
              probeOneDescriptor(d, tag, loc, base + (uint64_t)s * 32ull);
              any_table_nz = 1;
              probed++;
            }
          }
        }
        if (!any_table_nz) {
          char loc[48]; snprintf(loc, sizeof loc, "tbl[p=%u s=0..15]", p);
          probeOneDescriptor(d, tag, loc, base);
          probed++;
        }
      } else if (pt == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && rt->rs->p[p].consts) {
        fprintf(stderr, "[1DRAW %s] root_consts[p=%u n=%u]:", tag, p, rt->rs->p[p].consts);
        for (uint32_t k = 0; k < rt->rs->p[p].consts && k < 12; k++) fprintf(stderr, " %08x", rt->consts[p][k]);
        fputc('\n', stderr);
      } else if (rt->va[p]) {
        uint32_t cw[16] = {0};
        gfxGuestRead(d, rt->va[p], cw, sizeof cw);
        fprintf(stderr, "[1DRAW %s] root_desc[p=%u t=%u] va=0x%llx d0..7=[%08x %08x %08x %08x | %08x %08x %08x %08x]\n",
                tag, p, pt, (unsigned long long)rt->va[p], cw[0], cw[1], cw[2], cw[3], cw[4], cw[5], cw[6], cw[7]);
      }
    }
  }
  // If bound via heap indices / CBV rather than descriptor tables, inspect up to the last 256 slots in guest memory.
  if (!probed && l->views) {
    uint32_t found = 0;
    int64_t end_idx = (int64_t)l->views->desc.NumDescriptors - 1;
    int64_t lo_idx = end_idx >= 255 ? (end_idx - 255) : 0;
    for (int64_t idx = end_idx; idx >= lo_idx && found < 6; idx--) {
      uint64_t slot_va = l->views->va + (uint64_t)idx * 32ull;
      uint32_t w[8] = {0};
      if (gfxGuestRead(d, slot_va, w, sizeof w) &&
          w[0] == XN_DESC_IMAGE_W0 && w[7] == XN_DESC_IMAGE_W7 && w[6] == ~w[4] && w[4] != 0) {
        char loc[48]; snprintf(loc, sizeof loc, "heap[%lld]", (long long)idx);
        probeOneDescriptor(d, tag, loc, slot_va);
        found++;
      }
    }
    fprintf(stderr, "[1DRAW %s] heap_img_fallback=%u\n", tag, found);
  }
  fflush(stderr);
}

// ignored-console-state counters & split-barrier tracker

void gfxConsoleNoteResetX(GfxConsoleStateCounters *c, uint32_t flags) {
  if (!c) return;
  atomic_fetch_add_explicit(&c->resetx_calls, 1u, memory_order_relaxed);
  if (__builtin_expect(flags == 0u, 1)) return;
  atomic_fetch_add_explicit(&c->resetx_nonzero_flags, 1u, memory_order_relaxed);
  atomic_fetch_or_explicit(&c->resetx_flags_or, flags, memory_order_relaxed);
  if (flags & GFX_RESETX_FLAG_MINIMAL_STATE) {
    atomic_fetch_add_explicit(&c->resetx_flag_minimal, 1u, memory_order_relaxed);
  }
  if (flags & GFX_RESETX_FLAG_DONT_SYNC_ON_CLEAR) {
    atomic_fetch_add_explicit(&c->resetx_flag_dont_sync_clear, 1u, memory_order_relaxed);
  }
  if (flags & GFX_RESETX_FLAG_DONT_SYNC_ON_COPY) {
    atomic_fetch_add_explicit(&c->resetx_flag_dont_sync_copy, 1u, memory_order_relaxed);
  }
  if (flags & GFX_RESETX_FLAG_HIGH_PREC_GUARDBAND) {
    atomic_fetch_add_explicit(&c->resetx_flag_guardband, 1u, memory_order_relaxed);
  }
  if (flags & ~GFX_RESETX_KNOWN_MASK) {
    atomic_fetch_add_explicit(&c->resetx_unknown_flags, 1u, memory_order_relaxed);
  }
}

void gfxConsoleNoteDriverHint(GfxConsoleStateCounters *c, int is_dev, uint64_t feature, uint64_t value) {
  if (!c) return;
  if (is_dev) {
    atomic_fetch_add_explicit(&c->driver_hint_dev_calls, 1u, memory_order_relaxed);
  } else {
    atomic_fetch_add_explicit(&c->driver_hint_list_calls, 1u, memory_order_relaxed);
  }
  atomic_store_explicit(&c->driver_hint_last_feature, feature, memory_order_relaxed);
  atomic_store_explicit(&c->driver_hint_last_value, value, memory_order_relaxed);
}

void gfxSetSampleMaskX(void *list, uint64_t mask) {
  GfxList *l = list;
  if (rec(l, LIST("OMSetSampleMaskX"))) l->quad_coverage = (uint8_t)gfxQuadCoverage(mask);
}

void gfxConsoleNoteSampleMaskX(GfxConsoleStateCounters *c, uint64_t quad_sample_mask) {
  if (!c) return;
  atomic_fetch_add_explicit(&c->om_sample_mask_calls, 1u, memory_order_relaxed);
  if (__builtin_expect(quad_sample_mask == UINT64_MAX, 1)) return;
  atomic_fetch_add_explicit(&c->om_sample_mask_non_all_ones, 1u, memory_order_relaxed);
  // ~0 is counted separately, so the complement is a nonzero key.
  unsigned i = 0;
  for (; i < 64; i++) {
    uint64_t key = atomic_load_explicit(&c->mask_key[i], memory_order_relaxed);
    if (!key && atomic_compare_exchange_strong_explicit(&c->mask_key[i], &key, ~quad_sample_mask,
                                                        memory_order_relaxed, memory_order_relaxed)) key = ~quad_sample_mask;
    if (key == ~quad_sample_mask) {
      atomic_fetch_add_explicit(&c->mask_calls[i], 1, memory_order_relaxed);
      break;
    }
  }
  if (i == 64) atomic_fetch_add_explicit(&c->mask_overflow, 1, memory_order_relaxed);
  if ((uint32_t)quad_sample_mask == UINT32_MAX) {
    atomic_fetch_add_explicit(&c->om_sample_mask_low32_all_ones, 1u, memory_order_relaxed);
  }
  atomic_store_explicit(&c->om_sample_mask_last_non_all, quad_sample_mask, memory_order_relaxed);
}

void gfxConsoleNoteShadingRate(GfxConsoleStateCounters *c, uint32_t base_rate,
                               uint32_t combiner0, uint32_t combiner1) {
  if (!c) return;
  atomic_fetch_add_explicit(&c->rs_shading_rate_calls, 1u, memory_order_relaxed);
  if (__builtin_expect(base_rate == 0u && combiner0 == 0u && combiner1 == 0u, 1)) return;
  atomic_fetch_add_explicit(&c->rs_shading_rate_non_1x1, 1u, memory_order_relaxed);
  atomic_fetch_or_explicit(&c->rs_shading_rate_or, base_rate | (combiner0 << 8) | (combiner1 << 16),
                           memory_order_relaxed);
}

void gfxConsoleNoteShadingRateImage(GfxConsoleStateCounters *c, uint64_t image_va) {
  if (!c) return;
  atomic_fetch_add_explicit(&c->rs_shading_rate_image_calls, 1u, memory_order_relaxed);
  if (image_va != 0ull) {
    atomic_fetch_add_explicit(&c->rs_shading_rate_image_non_null, 1u, memory_order_relaxed);
  }
}

void gfxConsoleNoteClearRtvNumRects(GfxConsoleStateCounters *c, uint32_t raw_num_rects) {
  if (!c) return;
  if (__builtin_expect(raw_num_rects == 0xFFFFFFFFu, 0)) {
    atomic_fetch_add_explicit(&c->clear_rtv_numrects_all_ones, 1u, memory_order_relaxed);
  }
}

void gfxConsoleNoteQueueFlags(GfxConsoleStateCounters *c, uint32_t queue_type, uint32_t flags) {
  if (!c) return;
  if (queue_type == 3u) { // D3D12_COMMAND_LIST_TYPE_COPY
    atomic_fetch_add_explicit(&c->copy_queue_creates, 1u, memory_order_relaxed);
    if (flags != 0u) {
      atomic_fetch_add_explicit(&c->copy_queue_nonzero_flags, 1u, memory_order_relaxed);
      atomic_fetch_or_explicit(&c->copy_queue_flags_or, flags, memory_order_relaxed);
    }
  }
  if (flags != 0u) {
    atomic_fetch_add_explicit(&c->any_queue_nonzero_flags, 1u, memory_order_relaxed);
    atomic_fetch_or_explicit(&c->any_queue_flags_or, flags, memory_order_relaxed);
  }
}

void gfxConsoleNoteCopyCmdFlags(GfxConsoleStateCounters *c, uint32_t flags) {
  if (!c) return;
  if (__builtin_expect(flags == 0u, 1)) return;
  atomic_fetch_add_explicit(&c->copy_cmd_nonzero_flags, 1u, memory_order_relaxed);
  atomic_fetch_or_explicit(&c->copy_cmd_flags_or, flags, memory_order_relaxed);
}

static void splitLock(GfxSplitBarrierTracker *tr) {
  while (atomic_exchange_explicit(&tr->lock, 1u, memory_order_acquire) != 0u) {
    sched_yield();
  }
}

static void splitUnlock(GfxSplitBarrierTracker *tr) {
  atomic_store_explicit(&tr->lock, 0u, memory_order_release);
}

static GfxSplitListSlot *splitFindLocked(GfxSplitBarrierTracker *tr, uint64_t list_key, int create) {
  int first_free = -1;
  for (int i = 0; i < (int)GFX_SPLIT_TRACKER_SLOTS; i++) {
    uint64_t k = tr->slots[i].list_key;
    if (k == list_key) return &tr->slots[i];
    if (k == 0ull && first_free < 0) first_free = i;
  }
  if (create && first_free >= 0) {
    tr->slots[first_free].list_key = list_key;
    tr->slots[first_free].legacy_pending = 0u;
    tr->slots[first_free].enhanced_pending = 0u;
    atomic_fetch_add_explicit(&tr->active_entries, 1u, memory_order_relaxed);
    return &tr->slots[first_free];
  }
  return NULL;
}

static void splitMaybeFreeSlotLocked(GfxSplitBarrierTracker *tr, GfxSplitListSlot *s) {
  if (s && s->legacy_pending == 0u && s->enhanced_pending == 0u) {
    s->list_key = 0ull;
    atomic_fetch_sub_explicit(&tr->active_entries, 1u, memory_order_relaxed);
  }
}

void gfxSplitBarrierBegin(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                          uint64_t list_key, int is_enhanced) {
  if (!c) return;
  if (is_enhanced) {
    atomic_fetch_add_explicit(&c->split_enhanced_begin, 1u, memory_order_relaxed);
  } else {
    atomic_fetch_add_explicit(&c->split_legacy_begin, 1u, memory_order_relaxed);
  }
  if (!tr || !list_key) return;
  splitLock(tr);
  GfxSplitListSlot *s = splitFindLocked(tr, list_key, 1);
  if (s) {
    if (is_enhanced) s->enhanced_pending++;
    else s->legacy_pending++;
  } else {
    atomic_fetch_add_explicit(&tr->overflow_events, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->split_tracker_overflow, 1u, memory_order_relaxed);
  }
  atomic_store_explicit(&c->split_tracker_active,
                        atomic_load_explicit(&tr->active_entries, memory_order_relaxed),
                        memory_order_relaxed);
  splitUnlock(tr);
}

void gfxSplitBarrierEnd(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                        uint64_t list_key, int is_enhanced) {
  if (!c) return;
  if (is_enhanced) {
    atomic_fetch_add_explicit(&c->split_enhanced_end, 1u, memory_order_relaxed);
  } else {
    atomic_fetch_add_explicit(&c->split_legacy_end, 1u, memory_order_relaxed);
  }
  if (!tr || !list_key) return;
  int same_list = 0;
  splitLock(tr);
  GfxSplitListSlot *s = splitFindLocked(tr, list_key, 0);
  if (s) {
    if (is_enhanced && s->enhanced_pending > 0u) {
      s->enhanced_pending--;
      same_list = 1;
    } else if (!is_enhanced && s->legacy_pending > 0u) {
      s->legacy_pending--;
      same_list = 1;
    }
    splitMaybeFreeSlotLocked(tr, s);
  }
  atomic_store_explicit(&c->split_tracker_active,
                        atomic_load_explicit(&tr->active_entries, memory_order_relaxed),
                        memory_order_relaxed);
  splitUnlock(tr);
  if (is_enhanced) {
    if (same_list) atomic_fetch_add_explicit(&c->split_enhanced_same_list_pairs, 1u, memory_order_relaxed);
    else atomic_fetch_add_explicit(&c->split_enhanced_cross_list_ends, 1u, memory_order_relaxed);
  } else {
    if (same_list) atomic_fetch_add_explicit(&c->split_legacy_same_list_pairs, 1u, memory_order_relaxed);
    else atomic_fetch_add_explicit(&c->split_legacy_cross_list_ends, 1u, memory_order_relaxed);
  }
}

void gfxSplitBarrierCloseList(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                              uint64_t list_key) {
  if (!tr || !c || !list_key) return;
  if (__builtin_expect(atomic_load_explicit(&tr->active_entries, memory_order_relaxed) == 0u, 1)) return;
  uint32_t leg = 0u, enh = 0u;
  splitLock(tr);
  GfxSplitListSlot *s = splitFindLocked(tr, list_key, 0);
  if (s) {
    leg = s->legacy_pending;
    enh = s->enhanced_pending;
    s->legacy_pending = 0u;
    s->enhanced_pending = 0u;
    splitMaybeFreeSlotLocked(tr, s);
  }
  atomic_store_explicit(&c->split_tracker_active,
                        atomic_load_explicit(&tr->active_entries, memory_order_relaxed),
                        memory_order_relaxed);
  splitUnlock(tr);
  if (leg > 0u) atomic_fetch_add_explicit(&c->split_legacy_cross_list_begins, leg, memory_order_relaxed);
  if (enh > 0u) atomic_fetch_add_explicit(&c->split_enhanced_cross_list_begins, enh, memory_order_relaxed);
}
