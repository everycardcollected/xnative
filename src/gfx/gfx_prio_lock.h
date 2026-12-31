// Priority mutex for the process-global shader converter (gfx_pso.c compileStage).
// With a plain mutex an urgent strict wait queues behind every speculative / async compile already waiting, for seconds.
// Here waiters are granted the lock by effective priority, FIFO within a priority. A waiter's effective priority
// is raised to GFX_PRIO_URGENT when its boost callback says its work became urgently awaited while it waited (a strict
// wait promoted that PSO). Standalone (pthread + C11 atomics only) so the unit test can build it under TSAN alone.
#ifndef XNATIVE_GFX_PRIO_LOCK_H
#define XNATIVE_GFX_PRIO_LOCK_H
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

enum { GFX_PRIO_SPEC = 0, GFX_PRIO_NORMAL = 1, GFX_PRIO_URGENT = 2, GFX_PRIO_N = 3 };

// Called with the lock's internal mutex held: must be lock-free (atomic loads only) and must not block.
typedef int (*GfxPrioBoostFn)(const void *ctx);

typedef struct GfxPrioWaiter GfxPrioWaiter;
typedef struct GfxPrioLock {
  pthread_mutex_t mu;
  int held;
  int fifo;                       // 1: pure arrival order (tests' negative control)
  GfxPrioWaiter *head;            // waiters, arrival order
  uint64_t next_ticket;
  _Atomic uint32_t nwait;
  _Atomic uint64_t acq[GFX_PRIO_N], contended[GFX_PRIO_N], wait_ns[GFX_PRIO_N], max_wait_ns[GFX_PRIO_N], boosted;
  _Atomic uint64_t gave_way, gave_ns;   // gfxPrioLockGiveWay: times the holder let a higher class in, and its time away
} GfxPrioLock;
#define GFX_PRIO_LOCK_INIT {.mu = PTHREAD_MUTEX_INITIALIZER}

// Blocks until granted. prio: GFX_PRIO_*; boost/ctx optional. Returns the effective priority it was granted at.
int gfxPrioLockAcquire(GfxPrioLock *l, int prio, GfxPrioBoostFn boost, const void *ctx);
void gfxPrioLockRelease(GfxPrioLock *l);
// For the holder, at a point where it can be interrupted (xn_between.h): if a waiter of a higher effective priority
// than the holder's own (prio, raised by its boost like a waiter's) is queued, the lock goes to the best waiter and
// the holder waits to get it back, ahead of every waiter of its own class (it is in the middle of its work; they have
// not begun). Returns the priority it holds the lock at afterwards, or -1 if nobody was let in (the lock was never
// given up). Costs one atomic load when nobody waits. In arrival-order mode (fifo) it never gives way. The time away
// is counted in gave_ns, not in the wait figures of its class.
int gfxPrioLockGiveWay(GfxPrioLock *l, int prio, GfxPrioBoostFn boost, const void *ctx);
uint32_t gfxPrioLockWaiters(GfxPrioLock *l);
void gfxPrioLockSetFifo(GfxPrioLock *l, int fifo);

typedef struct {
  uint64_t acq[GFX_PRIO_N], contended[GFX_PRIO_N], wait_ns[GFX_PRIO_N], max_wait_ns[GFX_PRIO_N], boosted;
  int fifo;
  uint64_t gave_way, gave_ns;
} GfxPrioLockStats;
void gfxPrioLockStats(GfxPrioLock *l, GfxPrioLockStats *out);

#endif
