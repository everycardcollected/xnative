// See gfx_prio_lock.h.
#include "gfx_prio_lock.h"
#include <time.h>

struct GfxPrioWaiter {
  GfxPrioWaiter *next;
  pthread_cond_t cv;
  uint64_t ticket;
  int prio, granted, granted_prio;
  GfxPrioBoostFn boost;
  const void *ctx;
};

static inline uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static inline void maxU64(_Atomic uint64_t *a, uint64_t v) {
  uint64_t cur = atomic_load_explicit(a, memory_order_relaxed);
  while (v > cur && !atomic_compare_exchange_weak_explicit(a, &cur, v, memory_order_relaxed, memory_order_relaxed)) {}
}

static inline int clampPrio(int p) { return p < GFX_PRIO_SPEC ? GFX_PRIO_SPEC : p > GFX_PRIO_URGENT ? GFX_PRIO_URGENT : p; }

// l->mu held.
static int effPrio(const GfxPrioWaiter *w) {
  if (w->prio < GFX_PRIO_URGENT && w->boost && w->boost(w->ctx)) return GFX_PRIO_URGENT;
  return w->prio;
}

int gfxPrioLockAcquire(GfxPrioLock *l, int prio, GfxPrioBoostFn boost, const void *ctx) {
  prio = clampPrio(prio);
  pthread_mutex_lock(&l->mu);
  if (!l->held) {   // waiters exist only while the lock is held, so a free lock has none
    l->held = 1;
    pthread_mutex_unlock(&l->mu);
    atomic_fetch_add_explicit(&l->acq[prio], 1, memory_order_relaxed);
    return prio;
  }
  GfxPrioWaiter w = {.ticket = l->next_ticket++, .prio = prio, .boost = boost, .ctx = ctx};
  pthread_cond_init(&w.cv, NULL);
  GfxPrioWaiter **tail = &l->head;
  while (*tail) tail = &(*tail)->next;
  *tail = &w;
  atomic_fetch_add_explicit(&l->nwait, 1, memory_order_relaxed);
  const uint64_t t0 = nowNs();
  while (!w.granted) pthread_cond_wait(&w.cv, &l->mu);
  const int got = w.granted_prio;
  pthread_mutex_unlock(&l->mu);
  pthread_cond_destroy(&w.cv);
  const uint64_t dt = nowNs() - t0;
  atomic_fetch_add_explicit(&l->acq[got], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&l->contended[got], 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&l->wait_ns[got], dt, memory_order_relaxed);
  maxU64(&l->max_wait_ns[got], dt);
  if (got > prio) atomic_fetch_add_explicit(&l->boosted, 1, memory_order_relaxed);
  return got;
}

void gfxPrioLockRelease(GfxPrioLock *l) {
  pthread_mutex_lock(&l->mu);
  GfxPrioWaiter **best = NULL;
  int best_p = -1;
  for (GfxPrioWaiter **pp = &l->head; *pp; pp = &(*pp)->next) {
    const int p = l->fifo ? 0 : effPrio(*pp);
    if (p > best_p) { best_p = p; best = pp; }   // strict >: the earliest arrival wins a tie (list is arrival order)
  }
  if (best) {   // hand-off: the lock stays held, ownership moves to the chosen waiter
    GfxPrioWaiter *w = *best;
    *best = w->next;
    w->next = NULL;
    w->granted = 1;
    w->granted_prio = l->fifo ? w->prio : best_p;
    atomic_fetch_sub_explicit(&l->nwait, 1, memory_order_relaxed);
    pthread_cond_signal(&w->cv);
  } else {
    l->held = 0;
  }
  pthread_mutex_unlock(&l->mu);
}

// The holder lets in the best waiter of a strictly higher effective priority and gets the lock back ahead of its own class.
int gfxPrioLockGiveWay(GfxPrioLock *l, int prio, GfxPrioBoostFn boost, const void *ctx) {
  if (!atomic_load_explicit(&l->nwait, memory_order_relaxed)) return -1;   // the usual case: nobody waits
  prio = clampPrio(prio);
  pthread_mutex_lock(&l->mu);
  // The holder's own class, raised like a waiter's: a translation that a strict wait has promoted gives way to nobody.
  const int mine = (prio < GFX_PRIO_URGENT && boost && boost(ctx)) ? GFX_PRIO_URGENT : prio;
  GfxPrioWaiter **best = NULL;
  int best_p = mine;
  if (!l->fifo) {
    for (GfxPrioWaiter **pp = &l->head; *pp; pp = &(*pp)->next) {
      const int p = effPrio(*pp);
      if (p > best_p) { best_p = p; best = pp; }   // strict >: the earliest arrival wins a tie (list is arrival order)
    }
  }
  if (!best) {
    pthread_mutex_unlock(&l->mu);
    return -1;
  }
  // Hand-off as in gfxPrioLockRelease: the lock stays held, ownership moves to the chosen waiter.
  GfxPrioWaiter *w = *best;
  *best = w->next;
  w->next = NULL;
  w->granted = 1;
  w->granted_prio = best_p;
  atomic_fetch_sub_explicit(&l->nwait, 1, memory_order_relaxed);
  pthread_cond_signal(&w->cv);
  GfxPrioWaiter me = {.ticket = l->next_ticket++, .prio = prio, .boost = boost, .ctx = ctx};
  pthread_cond_init(&me.cv, NULL);
  // At the FRONT: the list is arrival order and a tie goes to the first in it, so the holder gets the lock back
  // before every waiter of its own class, and after every waiter of a higher one.
  me.next = l->head;
  l->head = &me;
  atomic_fetch_add_explicit(&l->nwait, 1, memory_order_relaxed);
  const uint64_t t0 = nowNs();
  while (!me.granted) pthread_cond_wait(&me.cv, &l->mu);
  const int got = me.granted_prio;
  pthread_mutex_unlock(&l->mu);
  pthread_cond_destroy(&me.cv);
  atomic_fetch_add_explicit(&l->gave_way, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&l->gave_ns, nowNs() - t0, memory_order_relaxed);
  return got;
}

uint32_t gfxPrioLockWaiters(GfxPrioLock *l) { return atomic_load_explicit(&l->nwait, memory_order_relaxed); }

void gfxPrioLockSetFifo(GfxPrioLock *l, int fifo) {
  pthread_mutex_lock(&l->mu);
  l->fifo = fifo != 0;
  pthread_mutex_unlock(&l->mu);
}

void gfxPrioLockStats(GfxPrioLock *l, GfxPrioLockStats *out) {
  for (int i = 0; i < GFX_PRIO_N; i++) {
    out->acq[i] = atomic_load_explicit(&l->acq[i], memory_order_relaxed);
    out->contended[i] = atomic_load_explicit(&l->contended[i], memory_order_relaxed);
    out->wait_ns[i] = atomic_load_explicit(&l->wait_ns[i], memory_order_relaxed);
    out->max_wait_ns[i] = atomic_load_explicit(&l->max_wait_ns[i], memory_order_relaxed);
  }
  out->boosted = atomic_load_explicit(&l->boosted, memory_order_relaxed);
  out->gave_way = atomic_load_explicit(&l->gave_way, memory_order_relaxed);
  out->gave_ns = atomic_load_explicit(&l->gave_ns, memory_order_relaxed);
  pthread_mutex_lock(&l->mu);
  out->fifo = l->fifo;
  pthread_mutex_unlock(&l->mu);
}
