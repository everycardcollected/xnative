// The five locks that the game's threads share with our encoding thread when textures are made and described.
// set LOCK_SPIN <us>    a thread that finds one of them taken tries again for so long before it sleeps in the kernel. Default 50, 0: off
// set LOCK_METER 1      counts who waited for whom and how long, and how long each holder kept it. Prints when it is set back to 0
// Both 0: the plain lock behind one branch on a cached word.
// Most holds are shorter than the time it takes to put a thread to sleep and wake it again.
// Needs no object file. The names of holders are only read for the report: a wait is booked on the holder that was seen when it began.
#ifndef XN_LOCKMETER_H
#define XN_LOCKMETER_H
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum { XN_LK_EXEC, XN_LK_METAL, XN_LK_TMGAME, XN_LK_TMTURN, XN_LK_TMSTATE, XN_LK_N } XnLockId;
enum { XN_LK_ROWS = 4096, XN_LK_BUCKETS = 8 };

typedef struct {
  _Atomic uintptr_t key;                    // 0: free. A mix of the three below
  uint32_t id;                              // XnLockId; | 0x100: a hold, not a wait
  uintptr_t who, holder;                    // XnLockSite
  _Atomic uint64_t n, slept, ns, most, hist[XN_LK_BUCKETS], hist_ns[XN_LK_BUCKETS];   // slept: of the waits, those that went to the kernel
} XnLockRow;
typedef struct { _Atomic uintptr_t site; uint64_t t0; } __attribute__((aligned(128))) XnLockNow;   // both written by the holder; t0 0: not timed

extern __attribute__((weak)) uint32_t g_xn_lock_spin, g_xn_lock_meter;
extern __attribute__((weak)) XnLockNow g_xn_lock_now[XN_LK_N];
extern __attribute__((weak)) XnLockRow g_xn_lock_rows[XN_LK_ROWS];
extern __attribute__((weak)) _Atomic uint64_t g_xn_lock_full;
extern __attribute__((weak)) const void *_Atomic g_xn_lock_exec;   // which mutex of exec.c is Exec.lock: the newest Exec's
__attribute__((weak)) uint32_t g_xn_lock_spin = 50, g_xn_lock_meter = 0;
__attribute__((weak)) XnLockNow g_xn_lock_now[XN_LK_N] = {{0}};
__attribute__((weak)) XnLockRow g_xn_lock_rows[XN_LK_ROWS] = {{0}};
__attribute__((weak)) _Atomic uint64_t g_xn_lock_full = 0;
__attribute__((weak)) const void *_Atomic g_xn_lock_exec = NULL;

static inline bool xnLockWatched(void) {
  return __builtin_expect((__atomic_load_n(&g_xn_lock_spin, __ATOMIC_RELAXED) | __atomic_load_n(&g_xn_lock_meter, __ATOMIC_RELAXED)) != 0, 0);
}
static inline uint64_t xnLockClock(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline int xnLockBucket(uint64_t ns) {
  static const uint32_t top[XN_LK_BUCKETS - 1] = {2000, 5000, 10000, 20000, 50000, 100000, 500000};
  int b = 0;
  while (b < XN_LK_BUCKETS - 1 && ns >= top[b]) b++;
  return b;
}
static __attribute__((noinline, unused)) void xnLockBook(uint32_t id, uintptr_t who, uintptr_t holder, uint64_t ns, bool slept) {
  uintptr_t key = ((who * 0x9e3779b97f4a7c15ull) ^ (holder * 0xc2b2ae3d27d4eb4full) ^ ((uint64_t)id * 0x165667b19e3779f9ull)) | 1u;
  key ^= key >> 29; key |= 1u;
  for (uint32_t i = 0, at = (uint32_t)(key >> 7); i < 64; i++, at++) {
    XnLockRow *r = &g_xn_lock_rows[at % XN_LK_ROWS];
    uintptr_t k = atomic_load_explicit(&r->key, memory_order_acquire);
    if (!k && atomic_compare_exchange_strong(&r->key, &k, key)) { r->id = id; r->who = who; r->holder = holder; k = key; }   // the names may lag the counts; the report comes much later
    if (k != key) continue;
    const int b = xnLockBucket(ns);
    atomic_fetch_add_explicit(&r->n, 1, memory_order_relaxed);
    if (slept) atomic_fetch_add_explicit(&r->slept, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->hist[b], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->hist_ns[b], ns, memory_order_relaxed);
    uint64_t m = atomic_load_explicit(&r->most, memory_order_relaxed);
    while (ns > m && !atomic_compare_exchange_weak_explicit(&r->most, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
    return;
  }
  atomic_fetch_add_explicit(&g_xn_lock_full, 1, memory_order_relaxed);
}
// The lock was just taken / is about to be let go.
static inline void xnLockMine(XnLockId id, uintptr_t site) {
  atomic_store_explicit(&g_xn_lock_now[id].site, site, memory_order_relaxed);
  g_xn_lock_now[id].t0 = __atomic_load_n(&g_xn_lock_meter, __ATOMIC_RELAXED) ? xnLockClock() : 0;
}
static inline void xnLockDone(XnLockId id) {
  XnLockNow *w = &g_xn_lock_now[id];
  const uint64_t t0 = w->t0;
  if (__builtin_expect(t0 == 0, 1)) return;
  w->t0 = 0;
  if (__atomic_load_n(&g_xn_lock_meter, __ATOMIC_RELAXED)) xnLockBook((uint32_t)id | 0x100u, atomic_load_explicit(&w->site, memory_order_relaxed), 0, xnLockClock() - t0, false);
}
static __attribute__((noinline, unused)) int xnLockSlow(pthread_mutex_t *m, XnLockId id, uintptr_t site) {
  if (pthread_mutex_trylock(m)) {
    const uintptr_t holder = atomic_load_explicit(&g_xn_lock_now[id].site, memory_order_relaxed);
    const uint64_t t = xnLockClock(), end = t + 1000ull * __atomic_load_n(&g_xn_lock_spin, __ATOMIC_RELAXED);
    bool slept = true;
    while (xnLockClock() < end) {
      for (int i = 0; i < 8; i++) __builtin_arm_isb(15);
      if (!pthread_mutex_trylock(m)) { slept = false; break; }
    }
    if (slept) pthread_mutex_lock(m);
    if (__atomic_load_n(&g_xn_lock_meter, __ATOMIC_RELAXED)) xnLockBook((uint32_t)id, site, holder, xnLockClock() - t, slept);
  }
  xnLockMine(id, site);
  return 0;
}
static inline int xnLockTake(pthread_mutex_t *m, XnLockId id, uintptr_t site) { return xnLockWatched() ? xnLockSlow(m, id, site) : pthread_mutex_lock(m); }
static inline int xnLockDrop(pthread_mutex_t *m, XnLockId id) { xnLockDone(id); return pthread_mutex_unlock(m); }

// Under a file's own functions only: exec.c has other mutexes too.
static inline bool xnLockIsExec(const pthread_mutex_t *m) { return m == atomic_load_explicit(&g_xn_lock_exec, memory_order_relaxed); }
static inline int xnLockExecTake(pthread_mutex_t *m, const char *f) { return xnLockWatched() && xnLockIsExec(m) ? xnLockSlow(m, XN_LK_EXEC, (uintptr_t)f) : pthread_mutex_lock(m); }
static inline int xnLockExecTry(pthread_mutex_t *m, const char *f) {
  const int r = pthread_mutex_trylock(m);
  if (!r && xnLockWatched() && xnLockIsExec(m)) xnLockMine(XN_LK_EXEC, (uintptr_t)f);
  return r;
}
static inline int xnLockExecDrop(pthread_mutex_t *m) { if (xnLockIsExec(m)) xnLockDone(XN_LK_EXEC); return pthread_mutex_unlock(m); }
// Around a wait on a condition with that mutex: it is free meanwhile.
static inline void xnLockExecPause(const pthread_mutex_t *m) { if (xnLockIsExec(m)) xnLockDone(XN_LK_EXEC); }
static inline void xnLockExecBack(const pthread_mutex_t *m, const char *f) { if (xnLockWatched() && xnLockIsExec(m)) xnLockMine(XN_LK_EXEC, (uintptr_t)f); }

// What the Rust side reports through (src/core_rs/texmem/shared.rs, lock_hooks): lines of ffi.rs are 1000000 and up, those of shared.rs below.
static __attribute__((unused)) void xnLockRustWait(uint32_t id, uint32_t who, uint32_t holder, uint64_t ns, int slept) { xnLockBook(id, who, holder, ns, slept != 0); }
static __attribute__((unused)) void xnLockRustHold(uint32_t id, uint32_t who, uint64_t ns) { xnLockBook(id | 0x100u, who, 0, ns, false); }

static __attribute__((unused)) void xnLockName(uint32_t id, uintptr_t s, char *out, size_t cap) {
  id &= 0xff;
  Dl_info d;
  if (!s) snprintf(out, cap, "?");
  else if (id >= XN_LK_TMTURN) snprintf(out, cap, "%s:%u", s >= 1000000 ? "ffi.rs" : "shared.rs", (unsigned)(s % 1000000));
  else if (id == XN_LK_METAL) snprintf(out, cap, "%s", dladdr((void *)(s - 4), &d) && d.dli_sname ? d.dli_sname : "?");
  else snprintf(out, cap, "%s", (const char *)s);
}
static __attribute__((unused)) int xnLockCmp(const void *a, const void *b) {
  const uint64_t x = atomic_load(&(*(XnLockRow *const *)a)->ns), y = atomic_load(&(*(XnLockRow *const *)b)->ns);
  return x < y ? 1 : x > y ? -1 : 0;
}
// All rows, the largest first, then empties the table. Not beside another report. Counts booked meanwhile may be lost.
static __attribute__((unused)) void xnLockReport(FILE *f, const char *what) {
  static const char *const name[XN_LK_N] = {"exec", "metal", "tmgame", "tmturn", "tmstate"};
  XnLockRow **v = malloc(sizeof *v * XN_LK_ROWS);
  if (!v) return;
  uint32_t n = 0;
  for (uint32_t i = 0; i < XN_LK_ROWS; i++) if (atomic_load(&g_xn_lock_rows[i].key)) v[n++] = &g_xn_lock_rows[i];
  qsort(v, n, sizeof *v, xnLockCmp);
  fprintf(f, "[LOCK_METER] %s: %u rows, %llu left out. n/slept us most_us | by length: <2 <5 <10 <20 <50 <100 <500 more us: count/us\n", what, n, (unsigned long long)atomic_exchange(&g_xn_lock_full, 0));
  for (uint32_t i = 0; i < n; i++) {
    XnLockRow *r = v[i];
    char a[96], b[96];
    xnLockName(r->id, r->who, a, sizeof a);
    xnLockName(r->id, r->holder, b, sizeof b);
    fprintf(f, "[LOCK_%s] %s\t%s\t%s\t%llu/%llu\t%.1f\t%.1f\t", r->id & 0x100 ? "HOLD" : "WAIT", (r->id & 0xff) < XN_LK_N ? name[r->id & 0xff] : "?", a, r->id & 0x100 ? "-" : b,
            (unsigned long long)atomic_load(&r->n), (unsigned long long)atomic_load(&r->slept), (double)atomic_load(&r->ns) / 1e3, (double)atomic_load(&r->most) / 1e3);
    for (int k = 0; k < XN_LK_BUCKETS; k++) fprintf(f, "%s%llu/%.0f", k ? " " : "", (unsigned long long)atomic_load(&r->hist[k]), (double)atomic_load(&r->hist_ns[k]) / 1e3);
    fputc('\n', f);
  }
  free(v);
  for (uint32_t i = 0; i < XN_LK_ROWS; i++) {
    XnLockRow *r = &g_xn_lock_rows[i];
    if (!atomic_load(&r->key)) continue;
    atomic_store(&r->n, 0); atomic_store(&r->slept, 0); atomic_store(&r->ns, 0); atomic_store(&r->most, 0);
    for (int k = 0; k < XN_LK_BUCKETS; k++) { atomic_store(&r->hist[k], 0); atomic_store(&r->hist_ns[k], 0); }
  }
}
// Every present: prints when the meter was switched off.
static __attribute__((unused)) void xnLockTick(uint64_t f3d) {
  static uint32_t was; static uint64_t from;
  const uint32_t on = __atomic_load_n(&g_xn_lock_meter, __ATOMIC_RELAXED);
  if (__builtin_expect(on == was, 1)) return;
  if (on) from = f3d;
  else {
    char w[96];
    snprintf(w, sizeof w, "f3d %llu to %llu, spin %u us", (unsigned long long)from, (unsigned long long)f3d, __atomic_load_n(&g_xn_lock_spin, __ATOMIC_RELAXED));
    xnLockReport(stderr, w);
  }
  was = on;
}
#ifdef __cplusplus
}
#endif
#endif
