// Win32 threads with guest TEB/TLS, synchronization objects, waits for several objects without polling, waitable timers, and the Win32 threadpool.

#define _DARWIN_C_SOURCE 1
#include "os_win32_internal.h"
#include "xn_gap_diag.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static _Atomic uint32_t g_tid_counter = 1;
static _Thread_local uint32_t tls_tid = 0;
static _Thread_local OsTlsThreadState *tls_guest_state = NULL;
static _Thread_local OsThreadObj *tls_thread_obj = NULL;
static _Thread_local int tls_own_priority = OS_THREAD_PRIORITY_NORMAL;   // of a thread without an object: the main thread, the pool's

uint64_t osNowMonotonicNs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t ensure_current_tid(void) {
  if (tls_tid == 0) {
    tls_tid = atomic_fetch_add(&g_tid_counter, 1u) + 1u;
  }
  return tls_tid;
}

OsTlsThreadState *osWin32CurrentThreadTls(void) {
  return tls_guest_state;
}

// Events and semaphores without a lock. A wait for one event or semaphore and the call that ends it meet in the object's own state word: no lock, so
// a thread that wakes up never waits for a lock its waker still holds. The game's main loop hands over from thread to thread about 100 times a turn,
// nearly always by an event that one thread sleeps for.
// Low half, which a sleeping thread watches: the value, and bit 31, ST_LOCKED. High half: how many threads sleep for it, or are about to.
// - semaphore, auto-reset event: the value counts what may be taken. What is given while threads sleep belongs to them, as on Windows: two sets in a
// row release two sleeping threads, a reset takes nothing back from them, and a thread that comes later gets only what they leave. So the value of an
// event passes 1 by as many threads as sleep.
// - manual-reset event: bit 0: it is set. The bits above count the sets, so a thread that slept while it was set and reset again has been released
// all the same.
// ST_LOCKED: a wait for several objects has used it. From then on its value changes only under rt->wait_lock, with the waiters in a list, as for all
// other kinds of objects. The rules stay the same: whoever sets it takes it for the threads in the list at once, the longest waiting first
// (serve_locked). Threads that slept for the state when the mark came count as sleepers until they have the lock, so what they were given is still
// theirs.
#define ST_LOCKED 0x80000000ull
#define ST_VALUE 0x7fffffffull
#define ST_SLEEPER (1ull << 32)
#ifdef OS_WAIT_PLANT   // tests/unit/test_os_waits.c, from 8 on test_os_pool.c: faults their checks have to catch
extern int os_wait_plant;
#define PLANT(n) (os_wait_plant == (n))
#else
#define PLANT(n) false
#endif
static bool has_state(const OsKernelObj *o) { return o->type == OS_HT_EVENT || o->type == OS_HT_SEMAPHORE; }
static bool is_manual(const OsKernelObj *o) { return o->type == OS_HT_EVENT && ((const OsEventObj *)o)->manual_reset; }
static uint64_t st_value(uint64_t s) { return s & ST_VALUE; }
static uint64_t st_sleepers(uint64_t s) { return s >> 32; }
static bool st_free(uint64_t s, bool manual) { return manual ? (s & 1) != 0 : st_value(s) > st_sleepers(s); }   // a thread that comes now need not wait

// Wait coordinator helpers
static void wait_link_add_locked(OsKernelObj *obj, OsWaitLink *link, OsWaiter *w) {
  link->waiter = w;
  link->prev = NULL;
  link->next = obj->waiters;
  if (obj->waiters) obj->waiters->prev = link;
  obj->waiters = link;
}

static void wait_link_remove_locked(OsKernelObj *obj, OsWaitLink *link) {
  if (link->prev) link->prev->next = link->next;
  else obj->waiters = link->next;
  if (link->next) link->next->prev = link->prev;
  link->prev = link->next = NULL;
}

void osWaitWakeAllLocked(OsKernelObj *obj) {
  for (OsWaitLink *l = obj->waiters; l; l = l->next) pthread_cond_signal(&l->waiter->cond);
}

static int obj_is_signaled_locked(const OsKernelObj *obj, uint32_t cur_tid) {
  switch (obj->type) {
    case OS_HT_EVENT:
    case OS_HT_SEMAPHORE: {
      const uint64_t s = atomic_load(&obj->st);
      return PLANT(7) && !is_manual(obj) ? st_value(s) != 0 : st_free(s, is_manual(obj));
    }
    case OS_HT_MUTEX: {
      const OsMutexObj *m = (const OsMutexObj *)obj;
      return m->recursion == 0 || m->owner_tid == cur_tid;
    }
    case OS_HT_THREAD:    return ((const OsThreadObj *)obj)->exited != 0;
    case OS_HT_TIMER:     return ((const OsTimerObj *)obj)->signaled != 0;
    case OS_HT_FILE:      return ((const OsFileObj *)obj)->io_signaled != 0;
    default:              return 0;
  }
}

static uint32_t wt_kind(const OsKernelObj *obj) {
  switch (obj->type) {
    case OS_HT_SEMAPHORE: return XN_WT_SEM;
    case OS_HT_MUTEX:     return XN_WT_MUTEX;
    case OS_HT_THREAD:    return XN_WT_THREAD;
    case OS_HT_TIMER:     return XN_WT_TIMER;
    case OS_HT_FILE:      return XN_WT_FILE;
    default:              return XN_WT_EVENT;
  }
}
// Setting what is already set wakes nobody, so the first stamp stands.
void osWaitStampLocked(OsKernelObj *obj) {
  if (xnWtOn() && obj->waiters && !obj_is_signaled_locked(obj, 0)) xnWtSignal(wt_kind(obj), (uint64_t)(uintptr_t)obj, &obj->wk);
}

static void obj_consume_locked(OsKernelObj *obj, uint32_t cur_tid, int *abandoned) {
  switch (obj->type) {
    case OS_HT_EVENT:
    case OS_HT_SEMAPHORE:   // it is signaled, and ST_LOCKED: nobody else changes the value
      if (!is_manual(obj)) atomic_fetch_sub(&obj->st, 1);
      break;
    case OS_HT_MUTEX: {
      OsMutexObj *m = (OsMutexObj *)obj;
      if (m->recursion == 0) {
        m->owner_tid = cur_tid;
        m->recursion = 1;
        if (m->abandoned) {
          if (abandoned) *abandoned = 1;
          m->abandoned = 0;
        }
      } else {
        m->recursion++;
      }
      break;
    }
    case OS_HT_TIMER: {
      OsTimerObj *t = (OsTimerObj *)obj;
      if (!t->manual_reset) t->signaled = 0;
      break;
    }
    case OS_HT_THREAD:
    case OS_HT_FILE:
    default:
      break;
  }
}

// Takes what w waits for, if it is there: for the calling thread, or for the sleeping one by the thread that made it ready.
static bool waiter_take_locked(OsWaiter *w) {
  if (w->served) return true;
  int abandoned = 0;
  uint32_t found = 0;
  if (w->all) {
    for (uint32_t i = 0; i < w->count; i++) if (!obj_is_signaled_locked(w->objs[i], w->tid)) return false;
    for (uint32_t i = 0; i < w->count; i++) obj_consume_locked(w->objs[i], w->tid, &abandoned);
  } else {
    while (found < w->count && !obj_is_signaled_locked(w->objs[found], w->tid)) found++;
    if (found == w->count) return false;
    obj_consume_locked(w->objs[found], w->tid, &abandoned);
  }
  w->result = (abandoned ? OS_WAIT_ABANDONED_0 : OS_WAIT_OBJECT_0) + found;
  w->served = 1;
  return true;
}
// After a set or a release: hands it to the waiters in the order in which they came (new ones go in at the head), until it is used up. Were the value
// left for the woken thread to look at once it has the lock, a second set until then would be lost, and so would a set of a manual-reset event that
// is reset.
static void serve_locked(OsKernelObj *o) {
  if (PLANT(6)) { osWaitWakeAllLocked(o); return; }
  OsWaitLink *l = o->waiters;
  while (l && l->next) l = l->next;
  for (; l && obj_is_signaled_locked(o, 0); l = l->prev)
    if (!l->waiter->served && waiter_take_locked(l->waiter)) pthread_cond_signal(&l->waiter->cond);
}

// [EV_LOCK], for the heartbeat. Only calls that take the lock anyway count.
static _Atomic uint64_t g_ev_multi, g_ev_events, g_ev_merged, g_ev_cut;
OsEventLockCounts osEventLockCounts(void) {
  return (OsEventLockCounts){atomic_load_explicit(&g_ev_multi, memory_order_relaxed), atomic_load_explicit(&g_ev_events, memory_order_relaxed),
                             atomic_load_explicit(&g_ev_merged, memory_order_relaxed), atomic_load_explicit(&g_ev_cut, memory_order_relaxed)};
}
// A thread was given this event and has not come back yet.
static bool given_on_the_way_locked(const OsKernelObj *o) {
  for (const OsWaitLink *l = o->waiters; l; l = l->next) {
    const OsWaiter *w = l->waiter;
    if (w->served && (w->all || (w->result - OS_WAIT_OBJECT_0 < w->count && w->objs[w->result - OS_WAIT_OBJECT_0] == o))) return true;
  }
  return false;
}

// The state after a set, a reset, a release of n; the same state: the call changes nothing.
typedef uint64_t (*StNext)(const OsKernelObj *o, uint64_t s, uint32_t n);
static uint64_t next_set(const OsKernelObj *o, uint64_t s, uint32_t n) {
  (void)n;
  const uint64_t v = st_value(s);
  if (is_manual(o)) return v & 1 ? s : (s & ~ST_VALUE) | ((v + 3) & ST_VALUE);
  if (PLANT(2)) return v ? s : s + 1;
  return v <= st_sleepers(s) ? s + 1 : s;
}
static uint64_t next_reset(const OsKernelObj *o, uint64_t s, uint32_t n) {
  (void)n;
  const uint64_t v = st_value(s), w = st_sleepers(s);
  return is_manual(o) ? s & ~1ull : v > w ? s - (v - w) : s;
}
static uint64_t next_release(const OsKernelObj *o, uint64_t s, uint32_t n) {   // the limit counts what no sleeping thread owns yet
  const uint64_t v = st_value(s), w = st_sleepers(s), max = (uint64_t)((const OsSemObj *)o)->max_count;
  return (v > w ? v - w : 0) + n > max || v + n > ST_VALUE ? s : s + n;
}
// Makes the change and wakes the threads it releases. Returns the state before.
static uint64_t st_change(OsWin32Runtime *rt, OsKernelObj *o, StNext next, uint32_t arg, bool gives) {
  uint64_t s = atomic_load(&o->st);
  if (__builtin_expect(gives && xnWtOn() && !(s & ST_LOCKED) && next(o, s, arg) != s, 0)) {   // also when nobody sleeps: a thread may be looking, just before it does
    XnWtWaker w = {0, 0};
    xnWtSignal(wt_kind(o), (uint64_t)(uintptr_t)o, &w);
    __atomic_store_n(&o->wk.ns, w.ns, __ATOMIC_RELAXED);
    __atomic_store_n(&o->wk.who, w.who, __ATOMIC_RELAXED);
  }
  while (!(s & ST_LOCKED)) {
    const uint64_t n = next(o, s, arg);
    if (!atomic_compare_exchange_weak(&o->st, &s, n)) continue;
    const uint64_t w = st_sleepers(s), v0 = st_value(s), v1 = st_value(n);
    if (!gives || !w || n == s || PLANT(1)) return s;
    const uint64_t release = is_manual(o) ? w : (v1 < w ? v1 : w) - (v0 < w ? v0 : w);
    if (release == w && w > 1) os_sync_wake_by_address_all((void *)&o->st, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    else for (uint64_t i = 0; i < release; i++) os_sync_wake_by_address_any((void *)&o->st, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    return s;
  }
  pthread_mutex_lock(&rt->wait_lock);
  if (gives) osWaitStampLocked(o);
  if (o->type == OS_HT_EVENT && o->waiters && (gives ? !is_manual(o) : is_manual(o)) && given_on_the_way_locked(o)) atomic_fetch_add_explicit(gives ? &g_ev_merged : &g_ev_cut, 1, memory_order_relaxed);
  s = atomic_load(&o->st);   // the lock keeps the value; sleepers of a manual-reset event may still leave
  while (!atomic_compare_exchange_weak(&o->st, &s, next(o, s, arg))) {}
  if (gives) serve_locked(o);
  pthread_mutex_unlock(&rt->wait_lock);
  return s;
}
// Under rt->wait_lock, before the object goes into a list: threads that sleep for its state come over to the lock.
static void st_to_lock(OsKernelObj *o) {
  const uint64_t s = atomic_fetch_or(&o->st, ST_LOCKED);
  if (!(s & ST_LOCKED) && o->type == OS_HT_EVENT) atomic_fetch_add_explicit(&g_ev_events, 1, memory_order_relaxed);
  if (!(s & ST_LOCKED) && st_sleepers(s) && !PLANT(4)) os_sync_wake_by_address_all((void *)&o->st, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

// Before it goes to sleep a thread watches the state for a moment. If the signal comes meanwhile, neither side needs the kernel: the hand-over takes a fraction of a microsecond instead of
// about 20. WFE: the core rests until the line is written or, at the latest, the next tick of the timer's event stream.
enum { LOOK_NS = 50000 };
static uint64_t st_look(_Atomic uint64_t *st, bool manual) {
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  const uint64_t end = mach_absolute_time() + (uint64_t)LOOK_NS * tb.denom / tb.numer;
  uint64_t s;
  do {
    __asm__ volatile("ldaxr %0, [%1]" : "=&r"(s) : "r"(st) : "memory");
    if ((s & ST_LOCKED) || st_free(s, manual)) { __asm__ volatile("clrex" ::: "memory"); return s; }
    __asm__ volatile("wfe" ::: "memory");
  } while (mach_absolute_time() < end);
  return atomic_load(st);
}

// A wait for one event or semaphore: OS_WAIT_OBJECT_0, OS_WAIT_TIMEOUT, or the object belongs to the lock, and nothing has been taken: USE_LOCK, or USE_LOCK_ASLEEP if this thread was one of
// the sleepers. It still counts as one then, until it has the lock (st_leave_locked), and *was is the value it fell asleep with.
enum { USE_LOCK = 0xfffffffeu, USE_LOCK_ASLEEP = 0xfffffffdu };
static OS_DWORD st_wait(OsKernelObj *o, OS_DWORD ms, uint64_t *was) {
  const bool manual = is_manual(o);
  _Atomic uint64_t *st = &o->st;
  uint64_t s = atomic_load(st), t0 = 0, deadline = UINT64_MAX;
  OS_DWORD r;
  for (;;) {   // awake: take it, or become one of the sleepers
    if (s & ST_LOCKED) { r = USE_LOCK; goto out; }
    if (st_free(s, manual)) {
      if (PLANT(3)) { atomic_store(st, s - (manual ? 0 : 1)); r = OS_WAIT_OBJECT_0; goto out; }
      if (manual || atomic_compare_exchange_weak(st, &s, s - 1)) { r = OS_WAIT_OBJECT_0; goto out; }
      continue;
    }
    if (!ms) { r = OS_WAIT_TIMEOUT; goto out; }
    if (!t0) {
      t0 = xnWtBegin(wt_kind(o), (uint64_t)(uintptr_t)o);
      if (ms != OS_INFINITE) deadline = osNowMonotonicNs() + (uint64_t)ms * 1000000ull;
      s = st_look(st, manual);
      continue;
    }
    if (atomic_compare_exchange_weak(st, &s, s + ST_SLEEPER)) { s += ST_SLEEPER; break; }
  }
  for (const uint64_t seen = st_value(s);;) {   // one of the sleepers, until it leaves them again in the same step in which it takes what it was given
    const bool mine = manual ? st_value(s) != seen : st_value(s) != 0;
    if (mine && (manual || !(s & ST_LOCKED))) {
      if (atomic_compare_exchange_weak(st, &s, s - ST_SLEEPER - (manual ? 0 : 1))) { r = OS_WAIT_OBJECT_0; goto out; }
      continue;
    }
    if (s & ST_LOCKED) { *was = seen; r = USE_LOCK_ASLEEP; goto out; }
    if (deadline == UINT64_MAX) os_sync_wait_on_address((void *)st, (uint32_t)s, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
    else {
      const uint64_t now = osNowMonotonicNs();
      if (now >= deadline) {
        if (atomic_compare_exchange_weak(st, &s, s - ST_SLEEPER)) { r = OS_WAIT_TIMEOUT; goto out; }
        continue;
      }
      os_sync_wait_on_address_with_timeout((void *)st, (uint32_t)s, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, deadline - now);
    }
    s = atomic_load(st);   // woken, timed out, interrupted or never asleep: the state says which
  }
out:
  if (__builtin_expect(t0 != 0 && xnWtOn(), 0)) {
    const XnWtWaker w = {__atomic_load_n(&o->wk.ns, __ATOMIC_RELAXED), __atomic_load_n(&o->wk.who, __ATOMIC_RELAXED)};
    xnWtEnd(t0, wt_kind(o), (uint64_t)(uintptr_t)o, r == OS_WAIT_OBJECT_0 ? &w : NULL, r == OS_WAIT_TIMEOUT);
  }
  return r;
}
// The sleeper has the lock: it stops being one, and what it was given is now free for it. True: a manual-reset event was set meanwhile, even if it is reset again.
static bool st_leave_locked(OsKernelObj *o, uint64_t was) {
  const uint64_t s = atomic_fetch_sub(&o->st, ST_SLEEPER);
  return is_manual(o) && st_value(s & ~1ull) != (was & ~1ull);
}

// Waitable Timer Coordinator Thread
static void *timer_coordinator_main(void *arg) {
  OsWin32Runtime *rt = (OsWin32Runtime *)arg;
  pthread_mutex_lock(&rt->wait_lock);
  while (!rt->timer_shutdown) {
    uint64_t now = osNowMonotonicNs();
    uint64_t earliest = UINT64_MAX;
    for (OsTimerObj *t = rt->timer_list; t; t = t->t_next) {
      if (!t->armed) continue;
      if (t->due_ns <= now) {
        osWaitStampLocked(&t->base);
        t->signaled = 1;
        osWaitWakeAllLocked(&t->base);
        if (t->period_ms > 0) {
          t->due_ns = now + (uint64_t)t->period_ms * 1000000ull;
          if (t->due_ns < earliest) earliest = t->due_ns;
        } else {
          t->armed = 0;
        }
      } else if (t->due_ns < earliest) {
        earliest = t->due_ns;
      }
    }

    if (earliest == UINT64_MAX) {
      pthread_cond_wait(&rt->timer_cond, &rt->wait_lock);
    } else {
      uint64_t now2 = osNowMonotonicNs();
      if (earliest > now2) {
        uint64_t rem = earliest - now2;
        struct timespec rel;
        rel.tv_sec = (time_t)(rem / 1000000000ull);
        rel.tv_nsec = (long)(rem % 1000000000ull);
        (void)pthread_cond_timedwait_relative_np(&rt->timer_cond, &rt->wait_lock, &rel);
      }
    }
  }
  pthread_mutex_unlock(&rt->wait_lock);
  return NULL;
}

void osWin32ThreadSubsystemInit(OsWin32Runtime *rt) {
  if (!rt) return;
  rt->timer_shutdown = 0;
  if (pthread_create(&rt->timer_thread, NULL, timer_coordinator_main, rt) == 0) {
    rt->timer_started = 1;
  }
  rt->default_pool = osCreateThreadpool(rt, NULL);
}

void osWin32ThreadSubsystemShutdown(OsWin32Runtime *rt) {
  if (!rt) return;
  if (rt->default_pool) {
    osCloseThreadpool(rt->default_pool);
    rt->default_pool = NULL;
  }
  if (rt->timer_started) {
    pthread_mutex_lock(&rt->wait_lock);
    rt->timer_shutdown = 1;
    pthread_cond_broadcast(&rt->timer_cond);
    pthread_mutex_unlock(&rt->wait_lock);
    pthread_join(rt->timer_thread, NULL);
    rt->timer_started = 0;
  }
}

// Event, Mutex, Semaphore, WaitableTimer
static void simple_obj_destroy(OsWin32Runtime *rt, OsKernelObj *obj) {
  (void)rt;
  free(obj);
}

OS_HANDLE osCreateEventW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset,
                         OS_BOOL initial_state, const OS_WCHAR *name) {
  (void)sec_attr; (void)name;
  if (!rt) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsEventObj *ev = (OsEventObj *)calloc(1, sizeof(*ev));
  if (!ev) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return 0; }
  ev->base.type = OS_HT_EVENT;
  ev->base.refcount = 1;
  ev->base.destroy = simple_obj_destroy;
  ev->manual_reset = manual_reset ? 1 : 0;
  atomic_init(&ev->base.st, (initial_state ? 1u : 0u) | (xnGapDiagMinNs() ? ST_LOCKED : 0u));   // [GUEST_WAIT] is written by the waits under the lock
  OS_HANDLE h = osHandleAlloc(rt, &ev->base);
  if (h == OS_INVALID_HANDLE_VALUE) { free(ev); return 0; }
  osSetLastError(OS_ERROR_SUCCESS);
  return h;
}

OS_HANDLE osCreateEventA(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset,
                         OS_BOOL initial_state, const char *name) {
  (void)name;
  return osCreateEventW(rt, sec_attr, manual_reset, initial_state, NULL);
}

__attribute__((noinline)) OS_BOOL osSetEvent(OsWin32Runtime *rt, OS_HANDLE hEvent) {
  void *ra = __builtin_return_address(0);
  OsEventObj *ev = (OsEventObj *)osHandleAcquire(rt, hEvent, OS_HT_EVENT);
  if (!ev) return 0;
  atomic_fetch_add_explicit(&ev->set_n, 1, memory_order_relaxed);
  atomic_store_explicit(&ev->set_ns, osNowMonotonicNs(), memory_order_relaxed);
  atomic_store_explicit(&ev->set_ra, ra, memory_order_relaxed);
  if (__builtin_expect(xnGapDiagMinNs() != 0u, 0)) ev->set_up_ns = xnGapNowNs();   // [GUEST_WAIT] set_s
  st_change(rt, &ev->base, next_set, 1, true);
  osObjRelease(rt, &ev->base);
  return 1;
}

int osDescribeHandle(OsWin32Runtime *rt, OS_HANDLE h, char *buf, size_t cap) {
  if (!buf || !cap) return 0;
  buf[0] = 0;
  if (!rt || !h || h == OS_INVALID_HANDLE_VALUE) return snprintf(buf, cap, "h=0x%llx:none", (unsigned long long)(uintptr_t)h);
  OsKernelObj *obj = osHandleAcquire(rt, h, OS_HT_NONE);
  if (!obj) return snprintf(buf, cap, "h=0x%llx:unknown", (unsigned long long)(uintptr_t)h);
  int locked = pthread_mutex_trylock(&rt->wait_lock) == 0;
  int n = 0, waiters = 0;
  for (const OsWaitLink *l = obj->waiters; l && waiters < 1000; l = l->next) waiters++;
  const uint64_t st = has_state(obj) ? atomic_load(&obj->st) : 0;
  waiters += (int)st_sleepers(st);
  switch (obj->type) {
    case OS_HT_EVENT: {
      const OsEventObj *ev = (const OsEventObj *)obj;
      uint64_t set_n = ev->set_n, set_ns = ev->set_ns;
      void *set_ra = ev->set_ra;
      int man = ev->manual_reset, sig = man ? (int)(st & 1) : st_value(st) != 0;
      uint64_t now = osNowMonotonicNs();
      Dl_info dl = {0};
      const char *who = "-";
      unsigned long long off = 0;
      if (set_ra && dladdr(set_ra, &dl) && dl.dli_sname) {
        who = dl.dli_sname;
        off = (unsigned long long)((uintptr_t)set_ra - (uintptr_t)dl.dli_saddr);
      }
      n = snprintf(buf, cap, "h=0x%llx:event sig=%d manual=%d waiters=%d set_n=%llu set_age_ms=%.0f set_by=%s+0x%llx%s",
                   (unsigned long long)(uintptr_t)h, sig, man, waiters, (unsigned long long)set_n,
                   set_n && now >= set_ns ? (double)(now - set_ns) / 1e6 : -1.0, who, off, locked ? "" : " (busy)");
      break;
    }
    case OS_HT_MUTEX: {
      const OsMutexObj *m = (const OsMutexObj *)obj;
      n = snprintf(buf, cap, "h=0x%llx:mutex owner_tid=%u rec=%u abandoned=%d waiters=%d%s", (unsigned long long)(uintptr_t)h,
                   m->owner_tid, m->recursion, m->abandoned, waiters, locked ? "" : " (busy)");
      break;
    }
    case OS_HT_SEMAPHORE: {
      const OsSemObj *sm = (const OsSemObj *)obj;
      n = snprintf(buf, cap, "h=0x%llx:sem count=%d/%d waiters=%d%s", (unsigned long long)(uintptr_t)h, (int)st_value(st),
                   sm->max_count, waiters, locked ? "" : " (busy)");
      break;
    }
    default:
      n = snprintf(buf, cap, "h=0x%llx:type=%d waiters=%d%s", (unsigned long long)(uintptr_t)h, (int)obj->type, waiters,
                   locked ? "" : " (busy)");
      break;
  }
  if (locked) pthread_mutex_unlock(&rt->wait_lock);
  osObjRelease(rt, obj);
  if (n < 0) n = 0;
  return (size_t)n >= cap ? (int)cap - 1 : n;
}

OS_BOOL osResetEvent(OsWin32Runtime *rt, OS_HANDLE hEvent) {
  OsEventObj *ev = (OsEventObj *)osHandleAcquire(rt, hEvent, OS_HT_EVENT);
  if (!ev) return 0;
  st_change(rt, &ev->base, next_reset, 0, false);
  osObjRelease(rt, &ev->base);
  return 1;
}

OS_HANDLE osCreateMutexW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL initial_owner, const OS_WCHAR *name) {
  (void)sec_attr; (void)name;
  if (!rt) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsMutexObj *m = (OsMutexObj *)calloc(1, sizeof(*m));
  if (!m) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return 0; }
  m->base.type = OS_HT_MUTEX;
  m->base.refcount = 1;
  m->base.destroy = simple_obj_destroy;
  if (initial_owner) {
    m->owner_tid = ensure_current_tid();
    m->recursion = 1;
  }
  OS_HANDLE h = osHandleAlloc(rt, &m->base);
  if (h == OS_INVALID_HANDLE_VALUE) { free(m); return 0; }
  osSetLastError(OS_ERROR_SUCCESS);
  return h;
}

OS_HANDLE osCreateMutexA(OsWin32Runtime *rt, void *sec_attr, OS_BOOL initial_owner, const char *name) {
  (void)name;
  return osCreateMutexW(rt, sec_attr, initial_owner, NULL);
}

OS_BOOL osReleaseMutex(OsWin32Runtime *rt, OS_HANDLE hMutex) {
  OsMutexObj *m = (OsMutexObj *)osHandleAcquire(rt, hMutex, OS_HT_MUTEX);
  if (!m) return 0;
  uint32_t cur = ensure_current_tid();
  OS_BOOL ok = 0;
  pthread_mutex_lock(&rt->wait_lock);
  if (m->recursion > 0 && m->owner_tid == cur) {
    if (m->recursion == 1) osWaitStampLocked(&m->base);
    m->recursion--;
    if (m->recursion == 0) {
      m->owner_tid = 0;
      osWaitWakeAllLocked(&m->base);
    }
    ok = 1;
  } else {
    osSetLastError(OS_ERROR_NOT_OWNER);
  }
  pthread_mutex_unlock(&rt->wait_lock);
  osObjRelease(rt, &m->base);
  return ok;
}

OS_HANDLE osCreateSemaphoreW(OsWin32Runtime *rt, void *sec_attr, int32_t initial_count,
                             int32_t max_count, const OS_WCHAR *name) {
  return osCreateSemaphoreExW(rt, sec_attr, initial_count, max_count, name, 0, 0);
}

OS_HANDLE osCreateSemaphoreExW(OsWin32Runtime *rt, void *sec_attr, int32_t initial_count,
                               int32_t max_count, const OS_WCHAR *name, OS_DWORD flags, OS_DWORD access) {
  (void)sec_attr; (void)name; (void)flags; (void)access;
  if (!rt || max_count <= 0 || initial_count < 0 || initial_count > max_count) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }
  OsSemObj *s = (OsSemObj *)calloc(1, sizeof(*s));
  if (!s) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return 0; }
  s->base.type = OS_HT_SEMAPHORE;
  s->base.refcount = 1;
  s->base.destroy = simple_obj_destroy;
  atomic_init(&s->base.st, (uint64_t)initial_count | (xnGapDiagMinNs() ? ST_LOCKED : 0u));
  s->max_count = max_count;
  OS_HANDLE h = osHandleAlloc(rt, &s->base);
  if (h == OS_INVALID_HANDLE_VALUE) { free(s); return 0; }
  osSetLastError(OS_ERROR_SUCCESS);
  return h;
}

OS_BOOL osReleaseSemaphore(OsWin32Runtime *rt, OS_HANDLE hSem, int32_t release_count, int32_t *prev_count) {
  if (release_count <= 0) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsSemObj *s = (OsSemObj *)osHandleAcquire(rt, hSem, OS_HT_SEMAPHORE);
  if (!s) return 0;
  const uint64_t was = st_change(rt, &s->base, next_release, (uint32_t)release_count, true);
  const OS_BOOL ok = next_release(&s->base, was, (uint32_t)release_count) != was;
  if (!ok) osSetLastError(OS_ERROR_TOO_MANY_POSTS);
  else if (prev_count) *prev_count = st_value(was) > st_sleepers(was) ? (int32_t)(st_value(was) - st_sleepers(was)) : 0;
  osObjRelease(rt, &s->base);
  return ok;
}

static void timer_destroy(OsWin32Runtime *rt, OsKernelObj *obj) {
  OsTimerObj *t = (OsTimerObj *)obj;
  pthread_mutex_lock(&rt->wait_lock);
  OsTimerObj **pp = &rt->timer_list;
  while (*pp) {
    if (*pp == t) { *pp = t->t_next; break; }
    pp = &(*pp)->t_next;
  }
  pthread_mutex_unlock(&rt->wait_lock);
  free(t);
}

OS_HANDLE osCreateWaitableTimerW(OsWin32Runtime *rt, void *sec_attr, OS_BOOL manual_reset, const OS_WCHAR *name) {
  (void)sec_attr; (void)name;
  if (!rt) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsTimerObj *t = (OsTimerObj *)calloc(1, sizeof(*t));
  if (!t) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return 0; }
  t->base.type = OS_HT_TIMER;
  t->base.refcount = 1;
  t->base.destroy = timer_destroy;
  t->manual_reset = manual_reset ? 1 : 0;

  pthread_mutex_lock(&rt->wait_lock);
  t->t_next = rt->timer_list;
  rt->timer_list = t;
  pthread_mutex_unlock(&rt->wait_lock);

  OS_HANDLE h = osHandleAlloc(rt, &t->base);
  if (h == OS_INVALID_HANDLE_VALUE) { timer_destroy(rt, &t->base); return 0; }
  return h;
}

OS_BOOL osSetWaitableTimer(OsWin32Runtime *rt, OS_HANDLE hTimer, int64_t due_time_100ns, int32_t period_ms) {
  OsTimerObj *t = (OsTimerObj *)osHandleAcquire(rt, hTimer, OS_HT_TIMER);
  if (!t) return 0;
  uint64_t now = osNowMonotonicNs();
  uint64_t due = now;
  if (due_time_100ns < 0) {
    // Negative => relative duration in 100ns intervals
    due = now + (uint64_t)(-due_time_100ns) * 100ull;
  } else if (due_time_100ns > 0) {
    // Positive => absolute FILETIME; convert relative to current system FILETIME
    OsFileTime cur_ft;
    osGetSystemTimeAsFileTime(&cur_ft);
    uint64_t cur_100ns = ((uint64_t)cur_ft.dwHighDateTime << 32) | cur_ft.dwLowDateTime;
    if ((uint64_t)due_time_100ns > cur_100ns) {
      due = now + ((uint64_t)due_time_100ns - cur_100ns) * 100ull;
    }
  }
  pthread_mutex_lock(&rt->wait_lock);
  t->signaled = 0;
  t->armed = 1;
  t->due_ns = due;
  t->period_ms = period_ms > 0 ? (uint32_t)period_ms : 0u;
  pthread_cond_broadcast(&rt->timer_cond);
  pthread_mutex_unlock(&rt->wait_lock);
  osObjRelease(rt, &t->base);
  return 1;
}

// Wait for several objects of any kind, without polling
struct OsTpWait {
  OsWin32Runtime *rt;
  OsTpPool *pool;
  OsTpWaitCallback cb;
  void *ctx;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  pthread_cond_t done_cond;
  OS_HANDLE handle;
  OS_DWORD timeout_ms;
  int armed;
  int running;
  int shutdown;
  uint64_t generation;
  OsWaiter *blocked; // Protected by rt->wait_lock while the watcher sleeps.
  pthread_t watcher;
  int watcher_started;
};

static OS_DWORD wait_objects(OsWin32Runtime *rt, OS_DWORD count, const OS_HANDLE *handles,
                             OS_BOOL wait_all, OS_DWORD ms, OsTpWait *watch) {
  if (!rt || !handles || count == 0 || count > OS_MAXIMUM_WAIT_OBJECTS) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return OS_WAIT_FAILED;
  }

  OsKernelObj *objs[OS_MAXIMUM_WAIT_OBJECTS];
  for (OS_DWORD i = 0; i < count; i++) {
    objs[i] = osHandleAcquire(rt, handles[i], OS_HT_NONE);
    if (!objs[i] || objs[i]->type == OS_HT_FIND) {
      if (objs[i]) osObjRelease(rt, objs[i]);
      for (OS_DWORD j = 0; j < i; j++) osObjRelease(rt, objs[j]);
      osSetLastError(OS_ERROR_INVALID_HANDLE);
      return OS_WAIT_FAILED;
    }
    if (wait_all) {
      for (OS_DWORD j = 0; j < i; j++) {
        if (objs[j] == objs[i]) {
          for (OS_DWORD k = 0; k <= i; k++) osObjRelease(rt, objs[k]);
          osSetLastError(OS_ERROR_INVALID_PARAMETER);
          return OS_WAIT_FAILED;
        }
      }
    }
  }

  uint32_t cur_tid = ensure_current_tid();
  uint64_t deadline = (ms == OS_INFINITE) ? UINT64_MAX : (osNowMonotonicNs() + (uint64_t)ms * 1000000ull);
  bool asleep = false;
  uint64_t was = 0;
  if (count == 1 && has_state(objs[0])) {
    // A watcher can take a ready object here but must sleep where close can wake it.
    const OS_DWORD r = st_wait(objs[0], watch ? 0 : ms, &was);
    if (r != USE_LOCK && r != USE_LOCK_ASLEEP && !(watch && r == OS_WAIT_TIMEOUT && ms)) {
      osObjRelease(rt, objs[0]);
      return r;
    }
    asleep = r == USE_LOCK_ASLEEP;
  }
  if (count > 1) atomic_fetch_add_explicit(&g_ev_multi, 1, memory_order_relaxed);

  OsWaiter waiter = {.objs = objs, .count = count, .tid = cur_tid, .all = wait_all != 0};
  pthread_cond_init(&waiter.cond, NULL);
  OsWaitLink links[OS_MAXIMUM_WAIT_OBJECTS];

  OS_DWORD result = OS_WAIT_TIMEOUT;
  // [GUEST_WAIT] (XNATIVE_GAP_DIAG only): when this call first blocked, and the waking event's setter.
  const uint64_t gap_min_ns = xnGapDiagMinNs();
  uint64_t gap_blk_ns = 0u, gap_set_ns = 0u;
  void *gap_set_ra = NULL;
  uint64_t wt = 0u;   // xn_waketrace.h
  pthread_mutex_lock(&rt->wait_lock);

  for (OS_DWORD i = 0; i < count; i++) {
    if (has_state(objs[i])) st_to_lock(objs[i]);
    wait_link_add_locked(objs[i], &links[i], &waiter);
  }
  if (watch) watch->blocked = &waiter;
  if (asleep && st_leave_locked(objs[0], was)) { waiter.served = 1; waiter.result = OS_WAIT_OBJECT_0; }

  while (!watch || !watch->shutdown) {
    if (waiter_take_locked(&waiter)) { result = waiter.result; break; }

    if (ms == 0) {
      result = OS_WAIT_TIMEOUT;
      break;
    }

    if (!wt) wt = xnWtBegin(wt_kind(objs[0]), (uint64_t)(uintptr_t)objs[0]);
    if (__builtin_expect(gap_min_ns != 0u, 0) && gap_blk_ns == 0u) gap_blk_ns = xnGapNowNs();
    if (ms == OS_INFINITE) {
      pthread_cond_wait(&waiter.cond, &rt->wait_lock);
    } else {
      uint64_t now = osNowMonotonicNs();
      if (now >= deadline) {
        result = OS_WAIT_TIMEOUT;
        break;
      }
      uint64_t rem = deadline - now;
      struct timespec rel;
      rel.tv_sec = (time_t)(rem / 1000000000ull);
      rel.tv_nsec = (long)(rem % 1000000000ull);
      int rc = pthread_cond_timedwait_relative_np(&waiter.cond, &rt->wait_lock, &rel);
      if (rc == ETIMEDOUT) {
        // One final look before returning timeout: also at what was given while this thread was waking up.
        result = waiter_take_locked(&waiter) ? waiter.result : OS_WAIT_TIMEOUT;
        break;
      }
    }
  }

  if (watch) watch->blocked = NULL;
  for (OS_DWORD i = 0; i < count; i++) {
    wait_link_remove_locked(objs[i], &links[i]);
  }
  OS_DWORD gap_idx = (result - OS_WAIT_OBJECT_0 < count) ? result - OS_WAIT_OBJECT_0
                   : (result >= OS_WAIT_ABANDONED_0 && result < OS_WAIT_ABANDONED_0 + count) ? result - OS_WAIT_ABANDONED_0
                   : count;
  if (__builtin_expect(wt != 0u, 0) && xnWtOn()) {   // the waker: of the object that was taken, or of the last one of all of them
    const OsKernelObj *by = gap_idx < count ? objs[gap_idx] : objs[0];
    if (wait_all) for (OS_DWORD i = 0; i < count; i++) if (objs[i]->wk.ns > by->wk.ns) by = objs[i];
    xnWtEnd(wt, wt_kind(by), (uint64_t)(uintptr_t)by, &by->wk, result == OS_WAIT_TIMEOUT);
  }
  if (gap_blk_ns && gap_idx < count && objs[gap_idx]->type == OS_HT_EVENT) {
    const OsEventObj *gev = (const OsEventObj *)objs[gap_idx];
    gap_set_ns = gev->set_up_ns;
    gap_set_ra = gev->set_ra;
  }
  pthread_mutex_unlock(&rt->wait_lock);
  if (__builtin_expect(gap_blk_ns != 0u, 0)) {
    const uint64_t gap_end_ns = xnGapNowNs();
    if (gap_end_ns - gap_blk_ns >= gap_min_ns) {
      Dl_info dl = {0};
      const char *who = "-";
      unsigned long long off = 0;
      if (gap_set_ra && dladdr(gap_set_ra, &dl) && dl.dli_sname) {
        who = dl.dli_sname;
        off = (unsigned long long)((uintptr_t)gap_set_ra - (uintptr_t)dl.dli_saddr);
      }
      fprintf(stderr, "[GUEST_WAIT tid=%u n=%u all=%d ms_arg=%u] res=0x%x obj=%s blk_s=%.6f end_s=%.6f ms=%.3f set_s=%.6f "
              "set_to_wake_ms=%.3f set_by=%s+0x%llx\n", cur_tid, (unsigned)count, wait_all ? 1 : 0, (unsigned)ms,
              (unsigned)result, gap_idx < count ? (objs[gap_idx]->type == OS_HT_EVENT ? "event" : "other") : "-",
              xnGapSec(gap_blk_ns), xnGapSec(gap_end_ns), (double)(gap_end_ns - gap_blk_ns) * 1e-6,
              gap_set_ns ? xnGapSec(gap_set_ns) : 0.0,
              (gap_set_ns && gap_end_ns >= gap_set_ns) ? (double)(gap_end_ns - gap_set_ns) * 1e-6 : -1.0, who, off);
    }
  }

  pthread_cond_destroy(&waiter.cond);
  for (OS_DWORD i = 0; i < count; i++) {
    osObjRelease(rt, objs[i]);
  }
  return result;
}

OS_DWORD osWaitForMultipleObjectsEx(OsWin32Runtime *rt, OS_DWORD count, const OS_HANDLE *handles,
                                    OS_BOOL wait_all, OS_DWORD ms, OS_BOOL alertable) {
  (void)alertable;
  return wait_objects(rt, count, handles, wait_all, ms, NULL);
}

OS_DWORD osWaitForMultipleObjects(OsWin32Runtime *rt, OS_DWORD count, const OS_HANDLE *handles,
                                  OS_BOOL wait_all, OS_DWORD ms) {
  return osWaitForMultipleObjectsEx(rt, count, handles, wait_all, ms, 0);
}

OS_DWORD osWaitForSingleObjectEx(OsWin32Runtime *rt, OS_HANDLE handle, OS_DWORD ms, OS_BOOL alertable) {
  return osWaitForMultipleObjectsEx(rt, 1, &handle, 0, ms, alertable);
}

OS_DWORD osWaitForSingleObject(OsWin32Runtime *rt, OS_HANDLE handle, OS_DWORD ms) {
  return osWaitForMultipleObjectsEx(rt, 1, &handle, 0, ms, 0);
}

// Win32 threads (CreateThread with guest TEB/TLS + osTlsGrowThread)
static void thread_cleanup_guest_resources(OsWin32Runtime *rt, OsThreadObj *t) {
  if (!rt || !rt->space) return;
  pthread_mutex_lock(&rt->space_lock);
  if (t->tls_state) {
    OsDiag diag = {0};
    if (rt->tls_reg) {
      (void)osTlsThreadUnregister(rt->tls_reg, rt->space, t->tls_state, 1, &diag);
    }
    t->tls_state = NULL;
  }
  if (t->guest_stack_va && t->guest_stack_bytes) {
    rt->space->mem.release(rt->space->mem.ctx, t->guest_stack_va, t->guest_stack_bytes);
    t->guest_stack_va = 0;
    t->guest_stack_bytes = 0;
  }
  pthread_mutex_unlock(&rt->space_lock);
}

static void thread_destroy(OsWin32Runtime *rt, OsKernelObj *obj) {
  OsThreadObj *t = (OsThreadObj *)obj;
  if (t->pt_valid && !t->joined) {
    if (pthread_equal(pthread_self(), t->pt)) {
      pthread_detach(t->pt);
    } else {
      pthread_join(t->pt, NULL);
    }
    t->joined = 1;
  }
  pthread_mutex_lock(&rt->thread_list_lock);
  OsThreadObj **pp = &rt->thread_list;
  while (*pp) {
    if (*pp == t) { *pp = t->all_next; break; }
    pp = &(*pp)->all_next;
  }
  pthread_mutex_unlock(&rt->thread_list_lock);

  thread_cleanup_guest_resources(rt, t);
  pthread_cond_destroy(&t->susp_cond);
  pthread_mutex_destroy(&t->susp_mtx);
  free(t);
}

static void thread_mark_exited(OsThreadObj *t) {
  OsWin32Runtime *rt = t->rt;
  // Clean up before marking the thread as exited: once WaitForSingleObject(hThread) returns, all guest TEB/TLS memory is gone.
  tls_guest_state = NULL;
  thread_cleanup_guest_resources(rt, t);

  pthread_mutex_lock(&rt->wait_lock);
  osWaitStampLocked(&t->base);
  t->exited = 1;
  osWaitWakeAllLocked(&t->base);
  pthread_mutex_unlock(&rt->wait_lock);
}

static void thread_note_exited(OsWin32Runtime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->thread_list_lock);
  if (rt->live_guest_threads > 0u) rt->live_guest_threads--;
  if (rt->live_guest_threads == 0u) pthread_cond_broadcast(&rt->live_threads_cv);
  pthread_mutex_unlock(&rt->thread_list_lock);
}

void osWin32CloseThreads(OsWin32Runtime *rt) {
  if (!rt) return;
  pthread_mutex_lock(&rt->thread_list_lock);
  rt->threads_closed = 1;
  pthread_mutex_unlock(&rt->thread_list_lock);
}

int osWin32DrainThreads(OsWin32Runtime *rt, uint64_t timeout_ms) {
  if (!rt) return 1;
  uint64_t dl_ns = osNowMonotonicNs() + timeout_ms * 1000000ull;
  pthread_mutex_lock(&rt->thread_list_lock);
  rt->threads_closed = 1;
  while (rt->live_guest_threads > 0u) {
    uint64_t now_ns = osNowMonotonicNs();
    if (now_ns >= dl_ns) break;
    uint64_t rem_ns = dl_ns - now_ns;
    struct timespec rel = { (time_t)(rem_ns / 1000000000ull), (long)(rem_ns % 1000000000ull) };
    (void)pthread_cond_timedwait_relative_np(&rt->live_threads_cv, &rt->thread_list_lock, &rel);
  }
  int drained = (rt->live_guest_threads == 0u) ? 1 : 0;
  pthread_mutex_unlock(&rt->thread_list_lock);
  return drained;
}

// A thread's stack as Windows makes it: the size asked for is only the part that is there from the start (a new program's 1 MiB is held for it), unless the
// flag says that it is all. Below comes the rest and a gap that ends a thread which goes deeper, instead of letting it write into its neighbour's memory.
// The rest starts behind the gap, so it is no whole number of pages of 64 KiB and the app keeps it out of the GPU's memory: it costs nothing until it is used.
enum { STACK_HELD = 1024 * 1024, STACK_GAP = 16 * 1024 };
static int stack_make(OsWin32Runtime *rt, OsThreadObj *t) {
  const OsMemOps *m = &rt->space->mem;
  const uint64_t page = OS_MEM_PAGE - 1ull, first = ((t->guest_stack_bytes ? t->guest_stack_bytes : 1ull) + page) & ~page;
  uint64_t all = t->stack_is_all || first > STACK_HELD ? first : STACK_HELD, va = 0;
  if (all == first) all += OS_MEM_PAGE;
  if (m->reserve(m->ctx, 0, all, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &va)) return -1;
  const bool more = all - first > OS_MEM_PAGE;
  if (m->commit(m->ctx, va + all - first, first, OS_R | OS_W) || (more && m->commit(m->ctx, va + STACK_GAP, all - first - STACK_GAP, OS_R | OS_W))) {
    m->release(m->ctx, va, all);
    return -1;
  }
  t->guest_stack_va = va;
  t->guest_stack_bytes = all;
  t->guest_stack_low = more ? va + STACK_GAP : va + all - first;
  return 0;
}

static void *win32_thread_trampoline(void *arg) {
  OsThreadObj *t = (OsThreadObj *)arg;
  OsWin32Runtime *rt = t->rt;
  tls_tid = t->tid;
  tls_thread_obj = t;
  osSetLastError(OS_ERROR_SUCCESS);

  // Guest TEB + TLS + osTlsGrowThread, if an OsSpace is attached.
  if (rt->space && rt->space->peb) {
    pthread_mutex_lock(&rt->space_lock);
    if (stack_make(rt, t) == 0) {
      OsThreadParams tp = {
        .stack_base = t->guest_stack_va + t->guest_stack_bytes,
        .stack_limit = t->guest_stack_low,
        .pid = (uint64_t)getpid(),
        .tid = (uint64_t)t->tid
      };
      OsThread base_thr;
      OsDiag diag = {0};
      if (osThreadCreate(rt->space, &tp, &base_thr, &diag) == OS_OK) {
        if (rt->tls_reg) {
          OsTlsThreadState *ts = NULL;
          if (osTlsThreadRegister(rt->tls_reg, rt->space, &base_thr, t->tid, &ts, &diag) == OS_OK) {
            (void)osTlsGrowThread(rt->tls_reg, rt->space, ts, 0, &diag);
            t->tls_state = ts;
            tls_guest_state = ts;
          }
        }
      }
    }
    pthread_mutex_unlock(&rt->space_lock);
  }

  // Wait if created with CREATE_SUSPENDED.
  pthread_mutex_lock(&t->susp_mtx);
  t->started = 1;
  pthread_cond_broadcast(&t->susp_cond);
  while (t->suspend_count > 0) {
    pthread_cond_wait(&t->susp_cond, &t->susp_mtx);
  }
  pthread_mutex_unlock(&t->susp_mtx);

  if (t->start_fn) {
    t->start_fn(t->start_param);
  }

  thread_mark_exited(t);
  tls_thread_obj = NULL;
  osObjRelease(rt, &t->base); // Drop thread's own self-ref
  thread_note_exited(rt);
  return NULL;
}

OS_HANDLE osWin32CreateThread(OsWin32Runtime *rt, void *sec_attr, size_t stack_size,
                              OsThreadStartFn start_fn, void *param,
                              OS_DWORD creation_flags, OS_DWORD *tid_out) {
  (void)sec_attr;
  if (!rt || !start_fn) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }

  OsThreadObj *t = (OsThreadObj *)calloc(1, sizeof(*t));
  if (!t) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return 0; }

  t->base.type = OS_HT_THREAD;
  t->base.refcount = 2; // 1 for handle table + 1 for running thread trampoline
  t->base.destroy = thread_destroy;
  t->rt = rt;
  t->tid = atomic_fetch_add(&g_tid_counter, 1u) + 1u;
  t->guest_stack_bytes = stack_size;
  t->stack_is_all = (creation_flags & OS_STACK_SIZE_IS_ALL) != 0;
  t->start_fn = start_fn;
  t->start_param = param;
  t->suspend_count = (creation_flags & OS_CREATE_SUSPENDED) ? 1 : 0;
  t->priority = OS_THREAD_PRIORITY_NORMAL;
  t->affinity_mask = 0xFFull;
  t->group_affinity.Mask = 0xFFull;
  pthread_mutex_init(&t->susp_mtx, NULL);
  pthread_cond_init(&t->susp_cond, NULL);

  pthread_mutex_lock(&rt->thread_list_lock);
  if (rt->threads_closed) {
    pthread_mutex_unlock(&rt->thread_list_lock);
    pthread_cond_destroy(&t->susp_cond);
    pthread_mutex_destroy(&t->susp_mtx);
    free(t);
    osSetLastError(OS_ERROR_ACCESS_DENIED);
    return 0;
  }
  t->all_next = rt->thread_list;
  rt->thread_list = t;
  rt->live_guest_threads++;
  pthread_mutex_unlock(&rt->thread_list_lock);

  OS_HANDLE h = osHandleAlloc(rt, &t->base);
  if (h == OS_INVALID_HANDLE_VALUE) {
    t->base.refcount = 0;
    thread_destroy(rt, &t->base);
    thread_note_exited(rt);
    return 0;
  }

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  size_t host_stack = 8u * 1024u * 1024u;
  if (stack_size > host_stack) host_stack = stack_size;
  pthread_attr_setstacksize(&attr, host_stack);
  int rc = pthread_create(&t->pt, &attr, win32_thread_trampoline, t);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    (void)osCloseHandle(rt, h);
    osObjRelease(rt, &t->base); // Drop thread's self-ref
    thread_note_exited(rt);
    osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY);
    return 0;
  }
  t->pt_valid = 1;

  // Wait briefly until the thread has its guest TEB/TLS before returning the handle, so that callers see live TLS in osTlsGrowAllThreads.
  pthread_mutex_lock(&t->susp_mtx);
  while (!t->started) {
    pthread_cond_wait(&t->susp_cond, &t->susp_mtx);
  }
  pthread_mutex_unlock(&t->susp_mtx);

  if (tid_out) *tid_out = t->tid;
  osSetLastError(OS_ERROR_SUCCESS);
  return h;
}

OS_HANDLE osOpenThread(OsWin32Runtime *rt, OS_DWORD access, OS_BOOL inherit, OS_DWORD tid) {
  (void)access; (void)inherit;
  if (!rt) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  OsThreadObj *found = NULL;
  pthread_mutex_lock(&rt->thread_list_lock);
  for (OsThreadObj *t = rt->thread_list; t; t = t->all_next) {
    if (t->tid == tid) {
      // A thread stays in the list until thread_destroy has joined it. By then nobody holds it any more, and a reference taken now would not stop the free.
      if (osObjTryRetain(rt, &t->base) || PLANT(12)) found = t;
      break;
    }
  }
  pthread_mutex_unlock(&rt->thread_list_lock);
  if (!found) {
    osSetLastError(OS_ERROR_INVALID_PARAMETER);
    return 0;
  }
  OS_HANDLE h = osHandleAlloc(rt, &found->base);
  if (h == OS_INVALID_HANDLE_VALUE) {
    osObjRelease(rt, &found->base);
    return 0;
  }
  return h;
}

OS_DWORD osSuspendThread(OsWin32Runtime *rt, OS_HANDLE hThread) {
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0xFFFFFFFFu;
  pthread_mutex_lock(&t->susp_mtx);
  OS_DWORD prev = (OS_DWORD)t->suspend_count;
  t->suspend_count++;
  pthread_mutex_unlock(&t->susp_mtx);
  osObjRelease(rt, &t->base);
  return prev;
}

OS_DWORD osResumeThread(OsWin32Runtime *rt, OS_HANDLE hThread) {
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0xFFFFFFFFu;
  pthread_mutex_lock(&t->susp_mtx);
  OS_DWORD prev = (OS_DWORD)t->suspend_count;
  if (t->suspend_count > 0) {
    t->suspend_count--;
    if (t->suspend_count == 0) pthread_cond_broadcast(&t->susp_cond);
  }
  pthread_mutex_unlock(&t->susp_mtx);
  osObjRelease(rt, &t->base);
  return prev;
}

OS_DWORD osGetCurrentThreadId(void) { return ensure_current_tid(); }

void osGetCurrentThreadStackLimits(uint64_t *low_limit, uint64_t *high_limit) {
  if (tls_guest_state) {
    if (high_limit) *high_limit = tls_thread_obj ? (tls_thread_obj->guest_stack_va + tls_thread_obj->guest_stack_bytes) : 0;
    if (low_limit) *low_limit = tls_thread_obj ? tls_thread_obj->guest_stack_low : 0;
    return;
  }
  pthread_t self = pthread_self();
  void *base = pthread_get_stackaddr_np(self);
  size_t sz = pthread_get_stacksize_np(self);
  if (high_limit) *high_limit = (uint64_t)(uintptr_t)base;
  if (low_limit) *low_limit = (uint64_t)(uintptr_t)base - (uint64_t)sz;
}

#ifdef __APPLE__
static qos_class_t qos_of_prio(int priority) {
  return priority >= 1 ? QOS_CLASS_USER_INTERACTIVE : priority <= -15 ? QOS_CLASS_BACKGROUND : priority < 0 ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INITIATED;
}
static void os_apply_self_qos_for_prio(int priority) {
  pthread_set_qos_class_self_np(qos_of_prio(priority), 0);
}
#endif

OS_BOOL osSetThreadPriority(OsWin32Runtime *rt, OS_HANDLE hThread, int priority) {
  if (hThread == OS_CURRENT_THREAD_HANDLE) {
    if (tls_thread_obj) tls_thread_obj->priority = priority;
    else tls_own_priority = priority;
#ifdef __APPLE__
    os_apply_self_qos_for_prio(priority);
#endif
    return 1;
  }
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0;
  t->priority = priority;
#ifdef __APPLE__
  if (t == tls_thread_obj || (t->pt && pthread_equal(t->pt, pthread_self()))) {
    os_apply_self_qos_for_prio(priority);
  }
#endif
  osObjRelease(rt, &t->base);
  return 1;
}

int osGetThreadPriority(OsWin32Runtime *rt, OS_HANDLE hThread) {
  if (hThread == OS_CURRENT_THREAD_HANDLE) return tls_thread_obj ? tls_thread_obj->priority : tls_own_priority;
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0x7FFFFFFF; // THREAD_PRIORITY_ERROR_RETURN
  int p = t->priority;
  osObjRelease(rt, &t->base);
  return p;
}

uint64_t osSetThreadAffinityMask(OsWin32Runtime *rt, OS_HANDLE hThread, uint64_t mask) {
  if (mask == 0) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  if (hThread == OS_CURRENT_THREAD_HANDLE) return 0xFFull;
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0;
  uint64_t prev = t->affinity_mask;
  t->affinity_mask = mask;
  t->group_affinity.Mask = mask;
  osObjRelease(rt, &t->base);
  return prev;
}

OS_BOOL osGetThreadGroupAffinity(OsWin32Runtime *rt, OS_HANDLE hThread, OsGroupAffinity *affinity) {
  if (!affinity) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  if (hThread == OS_CURRENT_THREAD_HANDLE) {
    memset(affinity, 0, sizeof(*affinity));
    affinity->Mask = 0xFFull;
    return 1;
  }
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0;
  *affinity = t->group_affinity;
  osObjRelease(rt, &t->base);
  return 1;
}

OS_BOOL osSetThreadGroupAffinity(OsWin32Runtime *rt, OS_HANDLE hThread,
                                 const OsGroupAffinity *affinity, OsGroupAffinity *prev) {
  if (!affinity || affinity->Mask == 0) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  if (hThread == OS_CURRENT_THREAD_HANDLE) {
    if (prev) { memset(prev, 0, sizeof(*prev)); prev->Mask = 0xFFull; }
    return 1;
  }
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0;
  if (prev) *prev = t->group_affinity;
  t->group_affinity = *affinity;
  t->affinity_mask = affinity->Mask;
  osObjRelease(rt, &t->base);
  return 1;
}

OS_BOOL osSetThreadIdealProcessorEx(OsWin32Runtime *rt, OS_HANDLE hThread,
                                    const OsProcessorNumber *ideal, OsProcessorNumber *prev) {
  if (!ideal) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return 0; }
  if (hThread == OS_CURRENT_THREAD_HANDLE) {
    if (prev) memset(prev, 0, sizeof(*prev));
    return 1;
  }
  OsThreadObj *t = (OsThreadObj *)osHandleAcquire(rt, hThread, OS_HT_THREAD);
  if (!t) return 0;
  if (prev) *prev = t->ideal_proc;
  t->ideal_proc = *ideal;
  osObjRelease(rt, &t->base);
  return 1;
}

OS_BOOL osSetProcessPriorityBoost(OS_HANDLE hProc, OS_BOOL disable_boost) {
  (void)hProc; (void)disable_boost;
  return 1;
}

// Win32 Threadpool (Work, Wait, Timer)
typedef enum {
  OS_TP_ITEM_WORK = 1,
  OS_TP_ITEM_WAIT = 3,
  OS_TP_ITEM_TIMER = 4
} OsTpItemKind;

typedef struct OsTpJob {
  OsTpItemKind kind;
  void *owner; // OsTpWork*, OsTpWait*, OsTpTimer*
  void *ctx;
  OsTpWorkCallback work_cb;
  OsTpWaitCallback wait_cb;
  OsTpTimerCallback timer_cb;
  OS_DWORD wait_result;
  uint64_t queued_ns;
  struct OsTpJob *next;
} OsTpJob;

struct OsTpCallbackInstance {
  OsTpJob *job;
  int disassociated;
};

struct OsTpPool {
  pthread_mutex_t lock;
  pthread_cond_t cond;
  OsTpJob *head;
  OsTpJob *tail;
  pthread_t *workers;
  uint32_t nworkers;
  int shutdown;
  // The grower adds a worker when jobs wait and none has been taken for TP_STUCK_NS: every worker then stands in a callback, perhaps waiting for the very job that waits here.
  pthread_t grower;
  int grower_started;
  pthread_cond_t grow_cond;
  uint32_t queued, idle;   // jobs in the list, workers that sleep for one
  uint64_t taken_ns;       // when a job was last taken, or a worker added
};
#define TP_STUCK_NS 50000000ull

static _Atomic uint64_t g_tp_made, g_tp_run, g_tp_self_close, g_tp_grown, g_tp_all_busy_ns;
OsTpCounts osThreadpoolCounts(void) {
  return (OsTpCounts){atomic_load(&g_tp_made), atomic_load(&g_tp_run), atomic_load(&g_tp_self_close), atomic_load(&g_tp_grown), atomic_load(&g_tp_all_busy_ns) / 1000000ull};
}
static _Thread_local const OsTpJob *tls_tp_job;   // the callback this worker is in, until it returns or lets go of its object

struct OsTpWork {
  OsTpPool *pool;
  OsTpWorkCallback cb;
  void *ctx;
  pthread_mutex_t lock;
  pthread_cond_t done_cond;
  uint32_t pending;
  uint32_t running;
  int closed;
  void (*free_ctx)(void *ctx);
};

struct OsTpTimer {
  OsTpPool *pool;
  OsTpTimerCallback cb;
  void *ctx;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  pthread_cond_t done_cond;
  uint64_t due_ns;
  uint32_t period_ms;
  int armed;
  int running;
  int shutdown;
  int closed;
  void (*free_ctx)(void *ctx);
  pthread_t ticker;
  int ticker_started;
};

static void tp_enqueue(OsTpPool *pool, OsTpJob *job) {
  pthread_mutex_lock(&pool->lock);
  job->next = NULL;
  job->queued_ns = osNowMonotonicNs();
  if (pool->tail) pool->tail->next = job;
  else pool->head = job;
  pool->tail = job;
  pthread_cond_signal(&pool->cond);
  if (++pool->queued > pool->idle) pthread_cond_signal(&pool->grow_cond);
  pthread_mutex_unlock(&pool->lock);
}

static void tp_work_free(OsTpWork *w) {
  if (w->free_ctx) w->free_ctx(w->ctx);
  pthread_cond_destroy(&w->done_cond);
  pthread_mutex_destroy(&w->lock);
  free(w);
}

static void tp_timer_free(OsTpTimer *ti) {
  if (ti->free_ctx) ti->free_ctx(ti->ctx);
  pthread_cond_destroy(&ti->done_cond);
  pthread_cond_destroy(&ti->cond);
  pthread_mutex_destroy(&ti->lock);
  free(ti);
}

// The job's object no longer counts this callback as running. The object may be gone afterwards.
static void tp_job_done(OsTpJob *job) {
  bool gone = false;
  if (job->kind == OS_TP_ITEM_WORK) {
    OsTpWork *w = (OsTpWork *)job->owner;
    pthread_mutex_lock(&w->lock);
    if (w->running > 0) w->running--;
    if (w->pending == 0 && w->running == 0) {
      pthread_cond_broadcast(&w->done_cond);
      gone = w->closed;
    }
    pthread_mutex_unlock(&w->lock);
    if (gone) tp_work_free(w);
  } else if (job->kind == OS_TP_ITEM_WAIT) {
    OsTpWait *wa = (OsTpWait *)job->owner;
    pthread_mutex_lock(&wa->lock);
    if (wa->running > 0) wa->running--;
    if (wa->running == 0) pthread_cond_broadcast(&wa->done_cond);
    pthread_mutex_unlock(&wa->lock);
  } else if (job->kind == OS_TP_ITEM_TIMER) {
    OsTpTimer *ti = (OsTpTimer *)job->owner;
    pthread_mutex_lock(&ti->lock);
    if (ti->running > 0) ti->running--;
    if (ti->running == 0) {
      pthread_cond_broadcast(&ti->done_cond);
      gone = ti->closed;
    }
    pthread_mutex_unlock(&ti->lock);
    if (gone) tp_timer_free(ti);
  }
}

static void *tp_worker_main(void *arg) {
  OsTpPool *pool = (OsTpPool *)arg;
  ensure_current_tid();

  for (;;) {
    pthread_mutex_lock(&pool->lock);
    while (!pool->head && !pool->shutdown) {
      pool->idle++;
      pthread_cond_wait(&pool->cond, &pool->lock);
      pool->idle--;
    }
    if (!pool->head && pool->shutdown) {
      pthread_mutex_unlock(&pool->lock);
      break;
    }
    OsTpJob *job = pool->head;
    pool->head = job->next;
    if (!pool->head) pool->tail = NULL;
    pool->queued--;
    pool->taken_ns = osNowMonotonicNs();
    pthread_mutex_unlock(&pool->lock);

    OsTpCallbackInstance inst = { job, 0 };
    if (job->kind != OS_TP_ITEM_WAIT) atomic_fetch_add_explicit(&g_tp_run, 1, memory_order_relaxed);
    tls_tp_job = job;

    if (job->kind == OS_TP_ITEM_WORK) {
      OsTpWork *w = (OsTpWork *)job->owner;
      pthread_mutex_lock(&w->lock);
      if (w->pending > 0) w->pending--;
      w->running++;
      pthread_mutex_unlock(&w->lock);

      if (job->work_cb) job->work_cb(&inst, job->ctx, w);
    } else if (job->kind == OS_TP_ITEM_WAIT) {
      OsTpWait *wa = (OsTpWait *)job->owner;
      if (job->wait_cb) job->wait_cb(&inst, job->ctx, wa, job->wait_result);
    } else if (job->kind == OS_TP_ITEM_TIMER) {
      OsTpTimer *ti = (OsTpTimer *)job->owner;
      if (job->timer_cb) job->timer_cb(&inst, job->ctx, ti);
    }

    tls_tp_job = NULL;
    if (!inst.disassociated) tp_job_done(job);   // else its object may be gone already
    free(job);

    // Keep the synchronization with the pool after each callback.
    pthread_mutex_lock(&pool->lock);
    pthread_mutex_unlock(&pool->lock);
  }
  return NULL;
}

static void *tp_grower_main(void *arg) {
  OsTpPool *pool = (OsTpPool *)arg;
  pthread_mutex_lock(&pool->lock);
  while (pool->head || !pool->shutdown) {
    if (!pool->head) {
      pthread_cond_wait(&pool->grow_cond, &pool->lock);
      continue;
    }
    const uint64_t now = osNowMonotonicNs();
    const uint64_t since = pool->taken_ns > pool->head->queued_ns ? pool->taken_ns : pool->head->queued_ns;
    const uint64_t stood = now > since ? now - since : 0;
    if (stood < TP_STUCK_NS) {
      const struct timespec rel = { 0, (long)(TP_STUCK_NS - stood) };
      (void)pthread_cond_timedwait_relative_np(&pool->grow_cond, &pool->lock, &rel);
      continue;
    }
    atomic_fetch_add_explicit(&g_tp_all_busy_ns, stood, memory_order_relaxed);
    pool->taken_ns = now;   // the new worker gets as long before the next one comes
    if (pool->nworkers >= 64 || PLANT(11)) continue;
    pthread_t *more = (pthread_t *)realloc(pool->workers, (pool->nworkers + 1u) * sizeof(pthread_t));
    if (!more) continue;
    pool->workers = more;
    if (pthread_create(&more[pool->nworkers], NULL, tp_worker_main, pool) == 0) {
      pool->nworkers++;
      atomic_fetch_add_explicit(&g_tp_grown, 1, memory_order_relaxed);
    }
  }
  pthread_mutex_unlock(&pool->lock);
  return NULL;
}

OsTpPool *osCreateThreadpool(OsWin32Runtime *rt, void *reserved) {
  (void)reserved;
  OsTpPool *pool = (OsTpPool *)calloc(1, sizeof(*pool));
  if (!pool) return NULL;
  pool->nworkers = (rt && rt->default_tp_workers) ? rt->default_tp_workers : 4u;
  pthread_mutex_init(&pool->lock, NULL);
  pthread_cond_init(&pool->cond, NULL);
  pthread_cond_init(&pool->grow_cond, NULL);
  pool->workers = (pthread_t *)calloc(pool->nworkers, sizeof(pthread_t));
  for (uint32_t i = 0; i < pool->nworkers; i++) {
    pthread_create(&pool->workers[i], NULL, tp_worker_main, pool);
  }
  pool->grower_started = pthread_create(&pool->grower, NULL, tp_grower_main, pool) == 0;
  return pool;
}

void osCloseThreadpool(OsTpPool *pool) {
  if (!pool) return;
  pthread_mutex_lock(&pool->lock);
  pool->shutdown = 1;
  pthread_cond_broadcast(&pool->cond);
  pthread_cond_broadcast(&pool->grow_cond);
  pthread_mutex_unlock(&pool->lock);

  if (pool->grower_started) pthread_join(pool->grower, NULL);   // it stays until the list is empty; the number of workers is final then
  for (uint32_t i = 0; i < pool->nworkers; i++) {
    pthread_join(pool->workers[i], NULL);
  }
  free(pool->workers);
  while (pool->head) {
    OsTpJob *j = pool->head;
    pool->head = j->next;
    free(j);
  }
  pthread_cond_destroy(&pool->grow_cond);
  pthread_cond_destroy(&pool->cond);
  pthread_mutex_destroy(&pool->lock);
  free(pool);
}

static OsTpPool *resolve_pool(OsWin32Runtime *rt) {
  return rt ? rt->default_pool : NULL;
}

OsTpWork *osCreateThreadpoolWork(OsWin32Runtime *rt, OsTpWorkCallback cb, void *ctx) {
  OsTpPool *pool = resolve_pool(rt);
  if (!pool || !cb) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return NULL; }
  OsTpWork *w = (OsTpWork *)calloc(1, sizeof(*w));
  if (!w) { osSetLastError(OS_ERROR_NOT_ENOUGH_MEMORY); return NULL; }
  w->pool = pool;
  w->cb = cb;
  w->ctx = ctx;
  pthread_mutex_init(&w->lock, NULL);
  pthread_cond_init(&w->done_cond, NULL);
  atomic_fetch_add_explicit(&g_tp_made, 1, memory_order_relaxed);
  return w;
}

void osSubmitThreadpoolWork(OsTpWork *work) {
  if (!work) return;
  OsTpJob *job = (OsTpJob *)calloc(1, sizeof(*job));
  if (!job) return;
  job->kind = OS_TP_ITEM_WORK;
  job->owner = work;
  job->ctx = work->ctx;
  job->work_cb = work->cb;

  pthread_mutex_lock(&work->lock);
  work->pending++;
  pthread_mutex_unlock(&work->lock);

  tp_enqueue(work->pool, job);
}

void osWaitForThreadpoolWorkCallbacks(OsTpWork *work, OS_BOOL cancel_pending) {
  if (!work) return;
  if (cancel_pending) {
    OsTpPool *pool = work->pool;
    uint32_t cancelled = 0;
    pthread_mutex_lock(&pool->lock);
    OsTpJob **pp = &pool->head;
    OsTpJob *prev = NULL;
    while (*pp) {
      OsTpJob *j = *pp;
      if (j->kind == OS_TP_ITEM_WORK && j->owner == work) {
        *pp = j->next;
        if (pool->tail == j) pool->tail = prev;
        free(j);
        pool->queued--;
        cancelled++;
      } else {
        prev = j;
        pp = &j->next;
      }
    }
    pthread_mutex_unlock(&pool->lock);
    if (cancelled > 0) {
      pthread_mutex_lock(&work->lock);
      work->pending = (work->pending > cancelled) ? (work->pending - cancelled) : 0;
      if (work->pending == 0 && work->running == 0) pthread_cond_broadcast(&work->done_cond);
      pthread_mutex_unlock(&work->lock);
    }
  }

  pthread_mutex_lock(&work->lock);
  while (work->pending > 0 || work->running > 0) {
    pthread_cond_wait(&work->done_cond, &work->lock);
  }
  pthread_mutex_unlock(&work->lock);
}

void osCloseThreadpoolWorkCtx(OsTpWork *work, void (*free_ctx)(void *ctx)) {
  if (!work) return;
  if (tls_tp_job && tls_tp_job->owner == work) atomic_fetch_add_explicit(&g_tp_self_close, 1, memory_order_relaxed);
  if (PLANT(8)) osWaitForThreadpoolWorkCallbacks(work, 0);
  pthread_mutex_lock(&work->lock);
  work->free_ctx = free_ctx;
  work->closed = 1;
  const bool gone = work->pending == 0 && work->running == 0;
  pthread_mutex_unlock(&work->lock);
  if (gone) tp_work_free(work);   // else the last callback does it (tp_job_done)
}

// Threadpool Wait
static void *tp_wait_watcher_main(void *arg) {
  OsTpWait *wa = (OsTpWait *)arg;
  for (;;) {
    pthread_mutex_lock(&wa->lock);
    while (!wa->armed && !wa->shutdown) {
      pthread_cond_wait(&wa->cond, &wa->lock);
    }
    if (wa->shutdown) {
      pthread_mutex_unlock(&wa->lock);
      break;
    }
    OS_HANDLE h = wa->handle;
    OS_DWORD tmo = wa->timeout_ms;
    uint64_t gen = wa->generation;
    wa->armed = 0; // One-shot per SetThreadpoolWait call
    pthread_mutex_unlock(&wa->lock);

    OS_DWORD res = wait_objects(wa->rt, 1, &h, 0, tmo, wa);

    pthread_mutex_lock(&wa->lock);
    if (!wa->shutdown && wa->generation == gen) {
      wa->running++;
      OsTpJob *job = (OsTpJob *)calloc(1, sizeof(*job));
      if (job) {
        job->kind = OS_TP_ITEM_WAIT;
        job->owner = wa;
        job->ctx = wa->ctx;
        job->wait_cb = wa->cb;
        job->wait_result = res;
        pthread_mutex_unlock(&wa->lock);
        tp_enqueue(wa->pool, job);
        continue;
      }
      wa->running--;
      if (wa->running == 0) pthread_cond_broadcast(&wa->done_cond);
    }
    pthread_mutex_unlock(&wa->lock);
  }
  return NULL;
}

OsTpWait *osCreateThreadpoolWait(OsWin32Runtime *rt, OsTpWaitCallback cb, void *ctx) {
  OsTpPool *pool = resolve_pool(rt);
  if (!rt || !pool || !cb) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return NULL; }
  OsTpWait *wa = (OsTpWait *)calloc(1, sizeof(*wa));
  if (!wa) return NULL;
  wa->rt = rt;
  wa->pool = pool;
  wa->cb = cb;
  wa->ctx = ctx;
  pthread_mutex_init(&wa->lock, NULL);
  pthread_cond_init(&wa->cond, NULL);
  pthread_cond_init(&wa->done_cond, NULL);
  if (pthread_create(&wa->watcher, NULL, tp_wait_watcher_main, wa) == 0) {
    wa->watcher_started = 1;
  }
  return wa;
}

void osSetThreadpoolWait(OsTpWait *wait, OS_HANDLE handle, const OsFileTime *timeout) {
  if (!wait) return;
  OS_DWORD tmo = OS_INFINITE;
  if (timeout) {
    int64_t val = (int64_t)(((uint64_t)timeout->dwHighDateTime << 32) | timeout->dwLowDateTime);
    if (val < 0) {
      tmo = (OS_DWORD)((uint64_t)(-val) / 10000ull);
    } else if (val == 0) {
      tmo = 0;
    } else {
      OsFileTime now_ft;
      osGetSystemTimeAsFileTime(&now_ft);
      uint64_t now_100ns = ((uint64_t)now_ft.dwHighDateTime << 32) | now_ft.dwLowDateTime;
      tmo = ((uint64_t)val > now_100ns) ? (OS_DWORD)(((uint64_t)val - now_100ns) / 10000ull) : 0;
    }
  }
  pthread_mutex_lock(&wait->lock);
  wait->generation++;
  if (handle != 0 && handle != OS_INVALID_HANDLE_VALUE) {
    wait->handle = handle;
    wait->timeout_ms = tmo;
    wait->armed = 1;
    pthread_cond_signal(&wait->cond);
  } else {
    wait->armed = 0;
  }
  pthread_mutex_unlock(&wait->lock);
}

void osWaitForThreadpoolWaitCallbacks(OsTpWait *wait, OS_BOOL cancel_pending) {
  if (!wait) return;
  pthread_mutex_lock(&wait->lock);
  if (cancel_pending) {
    wait->armed = 0;
    wait->generation++;
  }
  while (wait->running > 0) {
    pthread_cond_wait(&wait->done_cond, &wait->lock);
  }
  pthread_mutex_unlock(&wait->lock);
}

void osCloseThreadpoolWait(OsTpWait *wait) {
  if (!wait) return;
  pthread_mutex_lock(&wait->lock);
  // Hold both locks so the watcher sees shutdown even if it has yet to register.
  pthread_mutex_lock(&wait->rt->wait_lock);
  wait->shutdown = 1;
  if (wait->blocked) {
    wait->blocked->served = 1;
    wait->blocked->result = OS_WAIT_TIMEOUT;
    pthread_cond_signal(&wait->blocked->cond);
  }
  pthread_mutex_unlock(&wait->rt->wait_lock);
  wait->armed = 0;
  wait->generation++;
  pthread_cond_broadcast(&wait->cond);
  pthread_mutex_unlock(&wait->lock);
  if (wait->watcher_started) {
    pthread_join(wait->watcher, NULL);
    wait->watcher_started = 0;
  }
  osWaitForThreadpoolWaitCallbacks(wait, 1);
  pthread_cond_destroy(&wait->done_cond);
  pthread_cond_destroy(&wait->cond);
  pthread_mutex_destroy(&wait->lock);
  free(wait);
}

// Threadpool Timer
static void *tp_timer_ticker_main(void *arg) {
  OsTpTimer *ti = (OsTpTimer *)arg;
  pthread_mutex_lock(&ti->lock);
  while (!ti->shutdown) {
    if (!ti->armed) {
      pthread_cond_wait(&ti->cond, &ti->lock);
      continue;
    }
    uint64_t now = osNowMonotonicNs();
    if (ti->due_ns > now) {
      uint64_t rem = ti->due_ns - now;
      struct timespec rel;
      rel.tv_sec = (time_t)(rem / 1000000000ull);
      rel.tv_nsec = (long)(rem % 1000000000ull);
      (void)pthread_cond_timedwait_relative_np(&ti->cond, &ti->lock, &rel);
      continue;
    }
    // Timer fired
    if (ti->period_ms > 0) {
      ti->due_ns = now + (uint64_t)ti->period_ms * 1000000ull;
    } else {
      ti->armed = 0;
    }
    ti->running++;
    OsTpJob *job = (OsTpJob *)calloc(1, sizeof(*job));
    if (job) {
      job->kind = OS_TP_ITEM_TIMER;
      job->owner = ti;
      job->ctx = ti->ctx;
      job->timer_cb = ti->cb;
      pthread_mutex_unlock(&ti->lock);
      tp_enqueue(ti->pool, job);
      pthread_mutex_lock(&ti->lock);
    } else {
      ti->running--;
      if (ti->running == 0) pthread_cond_broadcast(&ti->done_cond);
    }
  }
  pthread_mutex_unlock(&ti->lock);
  return NULL;
}

OsTpTimer *osCreateThreadpoolTimer(OsWin32Runtime *rt, OsTpTimerCallback cb, void *ctx) {
  OsTpPool *pool = resolve_pool(rt);
  if (!rt || !pool || !cb) { osSetLastError(OS_ERROR_INVALID_PARAMETER); return NULL; }
  OsTpTimer *ti = (OsTpTimer *)calloc(1, sizeof(*ti));
  if (!ti) return NULL;
  ti->pool = pool;
  ti->cb = cb;
  ti->ctx = ctx;
  pthread_mutex_init(&ti->lock, NULL);
  pthread_cond_init(&ti->cond, NULL);
  pthread_cond_init(&ti->done_cond, NULL);
  if (pthread_create(&ti->ticker, NULL, tp_timer_ticker_main, ti) == 0) {
    ti->ticker_started = 1;
  }
  atomic_fetch_add_explicit(&g_tp_made, 1, memory_order_relaxed);
  return ti;
}

void osSetThreadpoolTimer(OsTpTimer *timer, const OsFileTime *due_time, OS_DWORD period_ms,
                          OS_DWORD window_ms) {
  (void)window_ms;
  if (!timer) return;
  pthread_mutex_lock(&timer->lock);
  if (!due_time) {
    timer->armed = 0;
  } else {
    int64_t val = (int64_t)(((uint64_t)due_time->dwHighDateTime << 32) | due_time->dwLowDateTime);
    uint64_t now = osNowMonotonicNs();
    if (val < 0) {
      timer->due_ns = now + (uint64_t)(-val) * 100ull;
    } else if (val == 0) {
      timer->due_ns = now;
    } else {
      OsFileTime now_ft;
      osGetSystemTimeAsFileTime(&now_ft);
      uint64_t now_100ns = ((uint64_t)now_ft.dwHighDateTime << 32) | now_ft.dwLowDateTime;
      timer->due_ns = ((uint64_t)val > now_100ns)
                          ? (now + ((uint64_t)val - now_100ns) * 100ull)
                          : now;
    }
    timer->period_ms = period_ms;
    timer->armed = 1;
  }
  pthread_cond_broadcast(&timer->cond);
  pthread_mutex_unlock(&timer->lock);
}

void osWaitForThreadpoolTimerCallbacks(OsTpTimer *timer, OS_BOOL cancel_pending) {
  if (!timer) return;
  pthread_mutex_lock(&timer->lock);
  if (cancel_pending) timer->armed = 0;
  while (timer->running > 0) {
    pthread_cond_wait(&timer->done_cond, &timer->lock);
  }
  pthread_mutex_unlock(&timer->lock);
}

void osCloseThreadpoolTimerCtx(OsTpTimer *timer, void (*free_ctx)(void *ctx)) {
  if (!timer) return;
  if (tls_tp_job && tls_tp_job->owner == timer) atomic_fetch_add_explicit(&g_tp_self_close, 1, memory_order_relaxed);
  pthread_mutex_lock(&timer->lock);
  timer->shutdown = 1;
  timer->armed = 0;
  pthread_cond_broadcast(&timer->cond);
  pthread_mutex_unlock(&timer->lock);
  if (timer->ticker_started) {   // it never waits for a callback, so this is short on a worker too
    pthread_join(timer->ticker, NULL);
    timer->ticker_started = 0;
  }
  if (PLANT(9)) osWaitForThreadpoolTimerCallbacks(timer, 1);
  pthread_mutex_lock(&timer->lock);
  timer->free_ctx = free_ctx;
  timer->closed = 1;
  const bool gone = timer->running == 0;
  pthread_mutex_unlock(&timer->lock);
  if (gone) tp_timer_free(timer);
}


OS_BOOL osCallbackMayRunLong(OsTpCallbackInstance *inst) {
  return inst != NULL;
}

void osDisassociateCurrentThreadFromCallback(OsTpCallbackInstance *inst) {
  if (!inst || inst->disassociated || PLANT(10)) return;
  inst->disassociated = 1;
  tls_tp_job = NULL;
  tp_job_done(inst->job);
}

// Profile / Time Helpers
void osGetSystemTimeAsFileTime(OsFileTime *ft) {
  if (!ft) return;
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  *ft = timespec_to_filetime(ts);
}

