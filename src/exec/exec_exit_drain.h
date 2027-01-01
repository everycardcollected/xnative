// exec_exit_drain.h: never let the process exit with an MTL4 queue blocked on an event while a sparse mapping edit waits behind it: the
// driver then never frees the placement heap behind that edit, up to 16 GiB, until a reboot.
// - execUnblockAndDrain (exec_metal.m): close the gate, log what is blocked, raise every event a queue may wait on to
// the largest value any wait asked for, wait (bounded) for every queue to drain, log the result.
// - XnExitOnce: the drain runs once; later and concurrent callers wait for its result as long as it runs.
// - XnExitClock: the bound. It runs out only when no queue finished anything for the whole timeout, so a slow GPU is waited
// for and a stuck one is not.
// - XnExitDrainThread: the crash path. A thread spawned at exec start parks on a Mach semaphore; the signal handler
// only does semaphore_signal, atomic loads and nanosleep (all async-signal-safe), never ObjC.
// Header-only below the prototypes so tests/unit/test_exit_drain.c checks the same code the game runs.
#ifndef XN_EXEC_EXIT_DRAIN_H
#define XN_EXEC_EXIT_DRAIN_H

#include <mach/mach.h>
#include <mach/semaphore.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

typedef struct Exec Exec;
typedef struct Mem Mem;

// exec_metal.m. Idempotent and thread-safe; returns 1 when every queue drained, 0 when one is still stuck (logged).
// timeout_ns: how long to wait while no queue finishes anything.
int execUnblockAndDrain(Exec *e, uint64_t timeout_ns);
// exec.c: publish submit_halted under submit_gate_mu then e->lock (as a failed ticket does); each lock is waited
// for at most timeout_ns and the flag is published anyway. Returns 1 when both locks were taken.
int execHaltSubmitsForExit(Exec *e, uint64_t timeout_ns);

// mem.m: after this no memGpuSubmit queues a mapping edit (it keeps the books only). Reports mem's two events
// (id<MTLSharedEvent>, unretained) and the largest value any queue was told to wait for on each.
// page_event: the event of the page queue (id<MTLEvent>, private to the GPU; NULL without one), which the drawing queue waits for up to page_want; page_done has the same values for the processor.
typedef struct {
  void *event, *turn, *page_event, *page_done;
  uint64_t event_want, turn_want, last_event_ticket, page_want;
  int locked; // the mem lock was taken (0: a holder kept it past the timeout; the gate is published anyway)
} MemExitGate;
void memGpuExitGate(Mem *m, MemExitGate *out, uint64_t timeout_ns);
// The same fields, read without the lock and without closing the gate (diagnostics: execQueueProgress). locked is always 0;
// last_event_ticket is a racy read.
void memGpuProgressPeek(Mem *m, MemExitGate *out);
static inline uint64_t xnExitNowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// One atomic max per encoded wait: the value the exit drain must raise the event to.
static inline void xnAtomicMaxU64(_Atomic uint64_t *p, uint64_t v) {
  uint64_t cur = atomic_load_explicit(p, memory_order_relaxed);
  while (v > cur && !atomic_compare_exchange_weak_explicit(p, &cur, v, memory_order_release, memory_order_relaxed)) {}
}

static inline int xnExitTrylockUntil(pthread_mutex_t *mu, uint64_t deadline_ns) {
  for (;;) {
    if (pthread_mutex_trylock(mu) == 0) return 1;
    if (xnExitNowNs() >= deadline_ns) return 0;
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
}

typedef struct { _Atomic int state, result; } XnExitOnce; // state 0 open, 1 running, 2 done

// 1: the caller runs the drain and must call xnExitOnceFinish. 0: another caller runs or ran it.
static inline int xnExitOnceClaim(XnExitOnce *o) {
  int open = 0;
  return atomic_compare_exchange_strong_explicit(&o->state, &open, 1, memory_order_acq_rel, memory_order_acquire);
}
static inline void xnExitOnceFinish(XnExitOnce *o, int result) {
  atomic_store_explicit(&o->result, result, memory_order_relaxed);
  atomic_store_explicit(&o->state, 2, memory_order_release);
}
typedef struct { uint64_t seen, quiet_ns; _Atomic uint64_t until; } XnExitClock; // zero-initialized; until: 0 = not started
// The drain's thread. `done` changes whenever a queue finished something. 1: nothing did for quiet_ns, give up.
// last: when a queue last finished something (0 = unknown). The bound counts from there, so a stall that began before the
// exit does not get the whole time again; a drain still gets at least 5 s (or quiet_ns, if that is less).
static inline void xnExitClockStart(XnExitClock *c, uint64_t now, uint64_t last, uint64_t quiet_ns, uint64_t done) {
  c->seen = done;
  c->quiet_ns = quiet_ns;
  uint64_t until = now + (quiet_ns < 5000000000ull ? quiet_ns : 5000000000ull);
  if (!last || last > now) last = now;
  if (last + quiet_ns > until) until = last + quiet_ns;
  atomic_store_explicit(&c->until, until, memory_order_release);
}
static inline int xnExitClockStep(XnExitClock *c, uint64_t now, uint64_t done) {
  if (done != c->seen) {
    c->seen = done;
    atomic_store_explicit(&c->until, now + c->quiet_ns, memory_order_release);
  }
  return now >= atomic_load_explicit(&c->until, memory_order_relaxed);
}
// Another caller: the claimer's result, or -1 when its clock ran out more than grace_ns ago without one (its thread hangs).
static inline int xnExitOnceFollow(XnExitOnce *o, XnExitClock *c, uint64_t grace_ns) {
  const uint64_t t0 = xnExitNowNs();
  while (atomic_load_explicit(&o->state, memory_order_acquire) != 2) {
    const uint64_t until = atomic_load_explicit(&c->until, memory_order_acquire);
    if (xnExitNowNs() >= (until ? until : t0) + grace_ns) return -1;
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
  return atomic_load_explicit(&o->result, memory_order_relaxed);
}
// The claimer's result, or -1 when it has not finished within timeout_ns.
static inline int xnExitOnceWait(XnExitOnce *o, uint64_t timeout_ns) {
  uint64_t deadline = xnExitNowNs() + timeout_ns;
  while (atomic_load_explicit(&o->state, memory_order_acquire) != 2) {
    if (xnExitNowNs() >= deadline) return -1;
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
  return atomic_load_explicit(&o->result, memory_order_relaxed);
}

typedef struct XnExitDrainThread {
  semaphore_t sem;
  _Atomic int armed;  // the thread exists and parks on sem
  _Atomic int kicked; // a crash asked for the drain (set once)
  _Atomic int done;   // fn returned
  int (*fn)(void *ctx);
  void *ctx;
} XnExitDrainThread;

static inline void *xnExitDrainThreadMain(void *p) {
  XnExitDrainThread *t = (XnExitDrainThread *)p;
  pthread_setname_np("exit-drain");
  for (;;) {
    kern_return_t kr = semaphore_wait(t->sem);
    if (kr == KERN_ABORTED) continue;
    if (kr != KERN_SUCCESS) return NULL;
    if (!atomic_load_explicit(&t->kicked, memory_order_acquire) || atomic_load_explicit(&t->done, memory_order_acquire)) continue;
    (void)t->fn(t->ctx);
    atomic_store_explicit(&t->done, 1, memory_order_release);
  }
}

// Spawns the parked thread. 0 on success, -1 when the semaphore or the thread could not be made (then a kick is a no-op).
static inline int xnExitDrainThreadStart(XnExitDrainThread *t, int (*fn)(void *ctx), void *ctx) {
  memset(t, 0, sizeof *t);
  t->fn = fn;
  t->ctx = ctx;
  if (semaphore_create(mach_task_self(), &t->sem, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) return -1;
  pthread_attr_t a;
  pthread_t thr;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  int rc = pthread_create(&thr, &a, xnExitDrainThreadMain, t);
  pthread_attr_destroy(&a);
  if (rc != 0) { semaphore_destroy(mach_task_self(), t->sem); return -1; }
  atomic_store_explicit(&t->armed, 1, memory_order_release);
  return 0;
}

// Async-signal-safe (atomics, the semaphore_signal Mach trap, nanosleep): wake the thread once and poll its done flag
// for up to timeout_ms. 1 the drain finished, 0 it did not in time, -1 there is no thread.
static inline int xnExitDrainKick(XnExitDrainThread *t, uint32_t timeout_ms) {
  if (!t || !atomic_load_explicit(&t->armed, memory_order_acquire)) return -1;
  if (!atomic_exchange_explicit(&t->kicked, 1, memory_order_acq_rel)) (void)semaphore_signal(t->sem);
  for (uint32_t i = 0; i < timeout_ms; i++) {
    if (atomic_load_explicit(&t->done, memory_order_acquire)) return 1;
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
  return atomic_load_explicit(&t->done, memory_order_acquire) ? 1 : 0;
}

#endif
