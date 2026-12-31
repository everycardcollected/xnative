// See xn_tm_free.h.
#include "xn_tm_free.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include "gpu_abi.h"

enum { PAGE = 65536, DESC = 32, SAW = 256 };   // SAW: descriptors per xnTmScanSaw, which the fault handler may wait for

struct XnTmFree {
  XnTm *tm;
  XnTmFreeHost h;
  pthread_t thread;
  pthread_mutex_t mu;    // the fields up to `st`; never held over a call to the host or the owner
  pthread_cond_t wake;
  uint64_t presents, started;   // presents so far; ... at the start of the last scan
  int poke;
  XnTmFreeStats st;
  _Atomic int quit;
  // The worker's own.
  uint64_t odd_seen;     // in this scan
  int have_last;         // a complete scan has been done; `last` = the queue position at its end
  uint64_t last;
  XnTmFreeHeap *heap;
  uint32_t cap;
  uint8_t *copy;         // one page, for heaps that can only be read
  XnTmFreeDesc d[SAW];
  uint32_t n;
  uint64_t slots, found, unread;
};

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void at_least(uint64_t *v, uint64_t x) { if (x > *v) *v = x; }

static void flush(XnTmFree *f) {
  uint32_t id[SAW], mips[SAW], k = 0;
  if (!f->n) return;
  f->h.resolve(f->h.ctx, f->d, f->n, id, mips);
  for (uint32_t i = 0; i < f->n; i++)
    if (id[i]) { id[k] = id[i]; mips[k++] = mips[i]; }
  if (k) xnTmScanSaw(f->tm, id, mips, k);
  f->found += k;
  f->n = 0;
}

static void odd(XnTmFree *f, uint64_t va, const uint32_t *w) {
  uint32_t a[8];
  for (uint32_t i = 0; i < 8; i++) a[i] = __atomic_load_n(&w[i], __ATOMIC_RELAXED);
  if (f->odd_seen++ < 1024) sched_yield();   // time for its writer; not with a heap full of leftovers
  for (uint32_t i = 0; i < 8; i++) if (__atomic_load_n(&w[i], __ATOMIC_RELAXED) != a[i]) return;
  f->h.odd(f->h.ctx, va, a);
}
// Whole descriptors only. The game may write them meanwhile: a torn one fails the check, and it was named after the scan
// began.
static void scan_bytes(XnTmFree *f, uint64_t va, const uint8_t *p, uint32_t bytes) {
  for (uint32_t at = 0; at + DESC <= bytes; at += DESC) {
    const uint32_t *w = (const uint32_t *)(const void *)(p + at);
    f->slots++;
    if (__builtin_expect(__atomic_load_n(&w[0], __ATOMIC_RELAXED) != XN_DESC_IMAGE_W0, 1)) {
      if (f->h.odd && __atomic_load_n(&w[3], __ATOMIC_RELAXED) >> 31) odd(f, va + at, w);   // the types of images: 8 and up
      continue;
    }
    const uint32_t row = __atomic_load_n(&w[4], __ATOMIC_RELAXED), gen = __atomic_load_n(&w[5], __ATOMIC_RELAXED);
    if (__atomic_load_n(&w[6], __ATOMIC_RELAXED) != ~row || !(row & 0xffffffu) || !gen) {
      if (f->h.odd && (row || gen)) odd(f, va + at, w);   // both 0: a null descriptor
      continue;
    }
    f->d[f->n++] = (XnTmFreeDesc){row & 0xffffffu, gen, __atomic_load_n(&w[3], __ATOMIC_RELAXED), va + at};
    if (f->n == SAW) flush(f);
  }
}

static void scan_piece(XnTmFree *f, uint64_t va, uint32_t bytes) {
  uint32_t token = 0;
  const void *p = f->h.pin(f->h.ctx, va, bytes, &token);
  if (p && !((uintptr_t)p & 3)) {
    scan_bytes(f, va, p, bytes);
    f->h.unpin(f->h.ctx, token);
    return;
  }
  if (p) f->h.unpin(f->h.ctx, token);
  if (!f->copy) f->copy = malloc(PAGE);
  if (f->copy && f->h.read(f->h.ctx, va, f->copy, bytes)) scan_bytes(f, va, f->copy, bytes);
  else f->unread++;
}

// Begins the scan and lists the heaps under one hold of the lock, so a heap or descriptor made later has been named since.
// Returns the number of heaps, or -1 when there is no room for the list; then no scan has begun.
static int64_t begin(XnTmFree *f) {
  for (;;) {
    f->h.lock(f->h.ctx);
    const uint32_t n = f->h.heaps(f->h.ctx, f->heap, f->cap);
    if (n <= f->cap) xnTmScanBegin(f->tm);
    f->h.unlock(f->h.ctx);
    if (n <= f->cap) return n;
    XnTmFreeHeap *more = realloc(f->heap, (size_t)n * 2 * sizeof *more);
    if (!more) return -1;
    f->heap = more;
    f->cap = n * 2;
  }
}

static void scan_and_collect(XnTmFree *f) {
  const uint64_t t0 = now_ns();
  f->slots = f->found = f->unread = 0;
  f->n = 0;
  const int64_t heaps = begin(f);
  int complete = heaps >= 0;
  f->odd_seen = 0;
  if (f->h.odd) f->h.odd(f->h.ctx, 0, NULL);
  for (int64_t i = 0; i < heaps && complete; i++) {
    uint64_t at = f->heap[i].va;
    const uint64_t end = at + f->heap[i].bytes;
    if (at % DESC) { f->unread++; break; }   // a descriptor could lie across two pages
    while (at < end) {
      if (atomic_load(&f->quit)) { complete = 0; break; }
      const uint64_t page_end = (at & ~(uint64_t)(PAGE - 1)) + PAGE, to = page_end < end ? page_end : end;
      scan_piece(f, at, (uint32_t)(to - at));
      at = to;
    }
  }
  flush(f);
  if (f->unread) complete = 0;
  // Read after the heaps: work queued before a descriptor was overwritten is at or before this position.
  const uint64_t queued = f->h.queued(f->h.ctx), t1 = now_ns();
  if (heaps >= 0) xnTmScanEnd(f->tm, complete, queued);
  const uint64_t t2 = now_ns();

  uint64_t looked = 0, batch_max = 0;
  if (complete && f->have_last) {
    // What this scan is the second to miss may be used by work up to `queued`: it goes back after the next scan. f->last
    // covers everything that two scans before this one missed.
    for (uint32_t n = 1; n && !atomic_load(&f->quit); looked += n) {
      const uint64_t b0 = now_ns();
      n = xnTmCollect(f->tm, XN_TM_FREE_BATCH, f->last);
      at_least(&batch_max, now_ns() - b0);
      sched_yield();   // a submit may be waiting for the owner
    }
  }
  const uint64_t t3 = now_ns();
  if (complete) { f->last = queued; f->have_last = 1; }
  if (complete && f->h.after && !atomic_load(&f->quit)) f->h.after(f->h.ctx);

  pthread_mutex_lock(&f->mu);
  XnTmFreeStats *s = &f->st;
  if (complete) s->scans++; else s->incomplete++;
  s->no_memory += heaps < 0;
  s->unread += f->unread;
  s->heaps = heaps < 0 ? 0 : (uint64_t)heaps;
  s->slots = f->slots;
  s->found = f->found;
  s->looked += looked;
  s->scan_ns += t2 - t0;
  at_least(&s->scan_ns_max, t2 - t0);
  at_least(&s->end_ns_max, t2 - t1);
  s->collect_ns += t3 - t2;
  at_least(&s->collect_ns_max, t3 - t2);
  at_least(&s->batch_ns_max, batch_max);
  pthread_mutex_unlock(&f->mu);
}

static void *worker(void *arg) {
  XnTmFree *f = arg;
#ifdef __APPLE__
  pthread_setname_np("xnative.tm_free");
  // Below the game's and the present thread, but not bound to the slow cores: they may wait for a lock it holds.
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -8);
#endif
  pthread_mutex_lock(&f->mu);
  for (;;) {
    while (!f->poke && !atomic_load(&f->quit)) pthread_cond_wait(&f->wake, &f->mu);
    if (atomic_load(&f->quit)) break;
    f->poke = 0;
    pthread_mutex_unlock(&f->mu);
    const int ready = !f->have_last || f->h.executed(f->h.ctx, f->last);
    pthread_mutex_lock(&f->mu);
    if (!ready) { f->st.behind++; continue; }
    f->started = f->presents;
    pthread_mutex_unlock(&f->mu);
    scan_and_collect(f);
    pthread_mutex_lock(&f->mu);
    f->poke = 0;   // the next present looks again whether a scan is due
  }
  pthread_mutex_unlock(&f->mu);
  return NULL;
}

XnTmFree *xnTmFreeStart(XnTm *tm, const XnTmFreeHost *h) {
  XnTmFree *f = calloc(1, sizeof *f);
  if (!f) return NULL;
  f->tm = tm;
  f->h = *h;
  pthread_mutex_init(&f->mu, NULL);
  pthread_cond_init(&f->wake, NULL);
  if (!pthread_create(&f->thread, NULL, worker, f)) return f;
  pthread_cond_destroy(&f->wake);
  pthread_mutex_destroy(&f->mu);
  free(f);
  return NULL;
}

void xnTmFreePresent(XnTmFree *f) {
  if (!f) return;
  pthread_mutex_lock(&f->mu);
  if (++f->presents - f->started >= XN_TM_FREE_EVERY) {
    f->poke = 1;
    pthread_cond_signal(&f->wake);
  }
  pthread_mutex_unlock(&f->mu);
}

void xnTmFreeQuit(XnTmFree *f) {
  if (!f) return;
  pthread_mutex_lock(&f->mu);
  atomic_store(&f->quit, 1);
  pthread_cond_signal(&f->wake);
  pthread_mutex_unlock(&f->mu);
}

void xnTmFreeStop(XnTmFree *f) {
  if (!f) return;
  xnTmFreeQuit(f);
  pthread_join(f->thread, NULL);
  pthread_cond_destroy(&f->wake);
  pthread_mutex_destroy(&f->mu);
  free(f->heap);
  free(f->copy);
  free(f);
}

void xnTmFreeStatsGet(XnTmFree *f, XnTmFreeStats *out) {
  pthread_mutex_lock(&f->mu);
  *out = f->st;
  pthread_mutex_unlock(&f->mu);
}

void xnTmFreeReport(XnTmFree *f, const char *why) {
  if (!f) return;
  XnTmFreeStats s;
  xnTmFreeStatsGet(f, &s);
#define N(x) ((unsigned long long)s.x)
#define MS(x) ((double)s.x / 1e6)
  fprintf(stderr,
          "[TM_FREE] %s: scans=%llu incomplete=%llu no_memory=%llu unread=%llu behind=%llu heaps=%llu slots=%llu found=%llu looked=%llu "
          "scan_ms=%.1f scan_ms_max=%.2f end_ms_max=%.2f collect_ms=%.1f collect_ms_max=%.2f batch_ms_max=%.2f\n",
          why, N(scans), N(incomplete), N(no_memory), N(unread), N(behind), N(heaps), N(slots), N(found), N(looked), MS(scan_ns),
          MS(scan_ns_max), MS(end_ns_max), MS(collect_ns), MS(collect_ns_max), MS(batch_ns_max));
#undef N
#undef MS
}

// the game's host
#ifndef XN_TM_FREE_TEST
#include "gfx_internal.h"
#include "../exec/exec_dev.h"

typedef struct {
  GfxDevice *d;
  void (*resolve)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *);
  void (*after)(void *);
  void (*odd)(void *, uint64_t, const uint32_t *);
  void *rctx;
  // The worker's own: the position it asks about, and the last ticket that can hold work up to there.
  uint64_t at, ticket;
} Game;
static Game g_game;   // there is one device, and it is never destroyed

static void g_lock(void *c) { gfxLock(((Game *)c)->d); }
static void g_unlock(void *c) { gfxUnlock(((Game *)c)->d); }
static uint32_t g_heaps(void *c, XnTmFreeHeap *out, uint32_t cap) {
  uint32_t n = 0;
  for (GfxDHeap *h = ((Game *)c)->d->dheaps; h; h = h->dh_next) {
    if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || h->bytes < DESC) continue;
    if (n < cap) out[n] = (XnTmFreeHeap){h->va, h->bytes};
    n++;
  }
  return n;
}
static const void *g_pin(void *c, uint64_t va, uint32_t bytes, uint32_t *token) {
  Mem *m = ((Game *)c)->d->mem;
  *token = memPageAt(m, va);
  const uint8_t *p = *token == MEM_NONE ? NULL : memPagePinRead(m, *token, (uint32_t)(va & (MEM_PAGE - 1)), bytes);
  return p ? p + (va & (MEM_PAGE - 1)) : NULL;
}
static void g_unpin(void *c, uint32_t token) { memPageUnpin(((Game *)c)->d->mem, token); }
static int g_read(void *c, uint64_t va, void *dst, uint32_t bytes) { return gfxGuestRead(((Game *)c)->d, va, dst, bytes); }
static void g_resolve(void *c, const XnTmFreeDesc *d, uint32_t n, uint32_t *id, uint32_t *mips) {
  const Game *g = c;
  g->resolve(g->rctx, d, n, id, mips);
}
static uint64_t g_queued(void *c) { return execArrivalEpoch(((Game *)c)->d->exec); }
_Atomic int g_xn_tm_free_early_for_test;
static int g_executed(void *c, uint64_t at) {
  Game *g = c;
  if (__builtin_expect(atomic_load_explicit(&g_xn_tm_free_early_for_test, memory_order_relaxed), 0)) return 1;
  // The ticket is taken once: asked again later, it would be a newer one, and in a busy game never ended.
  if (g->at != at || !g->ticket) {
    if (!execMapsEpochReady(g->d->exec, at, &g->ticket)) { g->ticket = 0; return 0; }
    g->at = at;
    if (!g->ticket) return 1;   // nothing has been committed at all
  }
  return execMapsEpochEnded(g->d->exec, g->ticket);
}
static void g_after(void *c) { ((Game *)c)->after(((Game *)c)->rctx); }
static void g_odd(void *c, uint64_t va, const uint32_t w[8]) { ((Game *)c)->odd(((Game *)c)->rctx, va, w); }

XnTmFree *xnTmFreeStartGame(struct GfxDevice *d, XnTm *tm,
                            void (*resolve)(void *, const XnTmFreeDesc *, uint32_t, uint32_t *, uint32_t *),
                            void (*after)(void *), void (*odd)(void *, uint64_t, const uint32_t *), void *rctx) {
  g_game = (Game){.d = d, .resolve = resolve, .after = after, .odd = odd, .rctx = rctx};
  const XnTmFreeHost h = {&g_game, g_lock, g_unlock, g_heaps, g_pin, g_unpin, g_read, g_resolve, g_queued, g_executed, g_after, odd ? g_odd : NULL};
  return xnTmFreeStart(tm, &h);
}
#endif
