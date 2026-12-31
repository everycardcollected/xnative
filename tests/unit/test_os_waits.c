// Events and semaphores of the title (src/os/os_win32_thread.c, "Events and semaphores without a lock"): the rules Windows has for them, and under load nothing lost, nothing taken twice,
// everything written before a set seen after the wait. In both forms: with the object's own state, and under the lock once a wait for several objects has used it.
//   test_os_waits              every check
//   test_os_waits_plant N      the same with fault N in the code (OS_WAIT_PLANT): it has to fail, or the checks are worth nothing
#define _DARWIN_C_SOURCE 1
#include "../../src/os/os_win32_internal.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef OS_WAIT_PLANT
int os_wait_plant;
#endif
static OsWin32Runtime *rt;
static _Atomic uint64_t progress;
static const char *_Atomic stage = "start";
static uint32_t n_ok, n_bad;
#define CHECK(c, ...) do { if (c) n_ok++; else { n_bad++; printf("  FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); fflush(stdout); } } while (0)
static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void *watchdog(void *p) {
  (void)p;
  uint64_t last = 0, since = ns();
  for (;;) {
    usleep(50000);
    const uint64_t v = atomic_load(&progress);
    if (v != last) { last = v; since = ns(); }
    if (ns() - since > 4000000000ull) { printf("  FAIL %s: nothing moved for 4 s, a wake-up was lost\nos_waits: hung\n", atomic_load(&stage)); fflush(stdout); _exit(1); }
  }
}
static uint32_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 32); }
static void busy(uint32_t nsec) { const uint64_t e = ns() + nsec; while (ns() < e) {} }
#define WAIT(h, ms) osWaitForSingleObject(rt, h, ms)
static OS_HANDLE ev(bool manual, bool set) { return osCreateEventW(rt, NULL, manual, set, NULL); }
static OS_HANDLE sem(int32_t n, int32_t max) { return osCreateSemaphoreW(rt, NULL, n, max, NULL); }
static void to_lock(OS_HANDLE h) { OS_HANDLE two[2] = {h, ev(true, true)}; if (osWaitForMultipleObjects(rt, 2, two, 1, 0) == OS_WAIT_OBJECT_0) puts("  to_lock: the object was set"); osCloseHandle(rt, two[1]); }
static int in_list(OS_HANDLE h) {   // under the lock: how many threads wait in the object's list; -1 while one still counts as a sleeper of the state, or is on its way from there to the list
  OsKernelObj *o = osHandleAcquire(rt, h, OS_HT_NONE); int n = 0;
  pthread_mutex_lock(&rt->wait_lock);
  for (const OsWaitLink *l = o->waiters; l; l = l->next) n++;
  if (atomic_load(&o->st) >> 32) n = -1;
  pthread_mutex_unlock(&rt->wait_lock); osObjRelease(rt, o); return n;
}
static int asleep(OS_HANDLE h) { char b[256]; osDescribeHandle(rt, h, b, sizeof b); const char *w = strstr(b, "waiters="); return w ? atoi(w + 8) : -1; }

// Rules, with a few threads that sleep
typedef struct { pthread_t th; OS_HANDLE h; OS_DWORD ms, r; _Atomic bool done; } Sleeper;
static void *sleeper(void *p) { Sleeper *s = p; s->r = WAIT(s->h, s->ms); atomic_store(&s->done, true); atomic_fetch_add(&progress, 1); return NULL; }
static void lay_down(Sleeper *s, int n, OS_HANDLE h) {
  for (int i = 0; i < n; i++) { s[i].h = h; s[i].ms = OS_INFINITE; atomic_store(&s[i].done, false); pthread_create(&s[i].th, NULL, sleeper, &s[i]); }
  for (int k = 0; k < 20000 && asleep(h) < n; k++) usleep(100);
  CHECK(asleep(h) == n, "%d of %d threads sleep", asleep(h), n);
}
static int woken(Sleeper *s, int n, int want) {   // how many came back: waits until it is want, then a moment longer for one too many
  int c = 0;
  for (int k = 0; k < 20000; k++) { c = 0; for (int i = 0; i < n; i++) c += atomic_load(&s[i].done); if (c >= want) break; usleep(100); }
  usleep(3000); c = 0; for (int i = 0; i < n; i++) c += atomic_load(&s[i].done);
  return c;
}
static void get_up(Sleeper *s, int n, OS_HANDLE h, bool semaphore) {
  for (int k = 0; k < 4000; k++) { int c = 0; for (int i = 0; i < n; i++) c += atomic_load(&s[i].done); if (c == n) break; if (semaphore) osReleaseSemaphore(rt, h, 1, NULL); else osSetEvent(rt, h); usleep(500); }
  for (int i = 0; i < n; i++) { pthread_join(s[i].th, NULL); CHECK(s[i].r == OS_WAIT_OBJECT_0, "sleeper %d came back with %u", i, s[i].r); }
}
// Waits for several objects: what completes one belongs to it at that moment, whatever happens to the objects before its thread runs again
typedef struct { pthread_t th; OS_HANDLE h[2]; bool all; OS_DWORD r; _Atomic bool done; } Pair;
static void *pair_sleeper(void *p) { Pair *s = p; s->r = osWaitForMultipleObjects(rt, 2, s->h, s->all, 2000); atomic_store(&s->done, true); atomic_fetch_add(&progress, 1); return NULL; }
static void lay_pair(Pair *s, OS_HANDLE a, OS_HANDLE b, bool all, int nth) {   // nth: so many wait for b then
  s->h[0] = a; s->h[1] = b; s->all = all; atomic_store(&s->done, false); pthread_create(&s->th, NULL, pair_sleeper, s);
  for (int k = 0; k < 20000 && asleep(b) < nth; k++) usleep(100);
  CHECK(asleep(b) == nth, "%d of %d wait for several objects", asleep(b), nth);
}
static void several_rules(void) {
  for (int turn = 0; turn < 20; turn++) {
    OS_HANDLE x = ev(false, false), y = ev(false, false), m = ev(true, false); Pair p[2];
    // any of two: two sets for two threads, in the order in which they came, and nothing is left
    lay_pair(&p[0], x, y, false, 1); lay_pair(&p[1], x, y, false, 2); osSetEvent(rt, y); osSetEvent(rt, y);
    for (int i = 0; i < 2; i++) { pthread_join(p[i].th, NULL); CHECK(p[i].r == OS_WAIT_OBJECT_0 + 1, "any of two, thread %d: %u", i, p[i].r); }
    CHECK(WAIT(y, 0) == OS_WAIT_TIMEOUT && WAIT(x, 0) == OS_WAIT_TIMEOUT, "any of two: nothing left over");
    // one thread, a set of each: it takes the first, the second stays
    lay_pair(&p[0], x, y, false, 1); osSetEvent(rt, y); osSetEvent(rt, x); pthread_join(p[0].th, NULL);
    CHECK(p[0].r == OS_WAIT_OBJECT_0 + 1 && WAIT(x, 0) == OS_WAIT_OBJECT_0 && WAIT(y, 0) == OS_WAIT_TIMEOUT, "the first set wakes it (%u), the second stays", p[0].r);
    // all of two: complete with the set of m, so the reset takes nothing back, and a second set of x is a new one
    lay_pair(&p[0], x, m, true, 1); osSetEvent(rt, x); CHECK(!atomic_load(&p[0].done), "all of two came back after one"); osSetEvent(rt, m); osResetEvent(rt, m); osSetEvent(rt, x); pthread_join(p[0].th, NULL);
    CHECK(p[0].r == OS_WAIT_OBJECT_0 && WAIT(x, 0) == OS_WAIT_OBJECT_0 && WAIT(m, 0) == OS_WAIT_TIMEOUT, "all of two: %u", p[0].r);
    osCloseHandle(rt, x); osCloseHandle(rt, y); osCloseHandle(rt, m);
    // the change-over: a sleeping thread was given the set, then a wait for several objects comes along. It must not take it away
    OS_HANDLE a = ev(false, false), never_set = ev(true, false), two[2] = {never_set, a}; Sleeper s[1];
    lay_down(s, 1, a); osSetEvent(rt, a); const OS_DWORD r = osWaitForMultipleObjects(rt, 2, two, 0, 0);
    CHECK(r == OS_WAIT_TIMEOUT && woken(s, 1, 1) == 1, "the change-over took a sleeper's set (%u)", r); get_up(s, 1, a, false);
    osCloseHandle(rt, a); osCloseHandle(rt, never_set);
  }
  const OsEventLockCounts n = osEventLockCounts();
  CHECK(n.multi && n.events && n.merged && n.cut, "counted: %llu waits, %llu events, %llu merged, %llu cut", n.multi, n.events, n.merged, n.cut);
}
static void rules(bool lock) {
  atomic_store(&stage, lock ? "rules, under the lock" : "rules");
  OS_HANDLE a = ev(false, false), m = ev(true, false);
  if (lock) { to_lock(a); to_lock(m); }
  CHECK(WAIT(a, 0) == OS_WAIT_TIMEOUT, "fresh event is not set");
  osSetEvent(rt, a); osSetEvent(rt, a);
  CHECK(WAIT(a, 0) == OS_WAIT_OBJECT_0, "set event"); CHECK(WAIT(a, 0) == OS_WAIT_TIMEOUT, "two sets with nobody asleep are one");
  osSetEvent(rt, a); osResetEvent(rt, a); CHECK(WAIT(a, 0) == OS_WAIT_TIMEOUT, "reset");
  osSetEvent(rt, m); CHECK(WAIT(m, 0) == OS_WAIT_OBJECT_0 && WAIT(m, OS_INFINITE) == OS_WAIT_OBJECT_0, "manual event stays set");
  osResetEvent(rt, m); CHECK(WAIT(m, 0) == OS_WAIT_TIMEOUT, "manual event reset");
  for (int i = 0; i < 5; i++) { osSetEvent(rt, m); osResetEvent(rt, m); } CHECK(WAIT(m, 1) == OS_WAIT_TIMEOUT, "sets of the past release nobody");
  OS_HANDLE b = ev(false, true), c = ev(true, true); if (lock) { WAIT(b, 0); to_lock(b); osSetEvent(rt, b); }
  CHECK(WAIT(b, 0) == OS_WAIT_OBJECT_0 && WAIT(b, 0) == OS_WAIT_TIMEOUT, "born set"); CHECK(WAIT(c, 0) == OS_WAIT_OBJECT_0 && WAIT(c, 0) == OS_WAIT_OBJECT_0, "born set, manual");
  const uint64_t t0 = ns(); CHECK(WAIT(a, 20) == OS_WAIT_TIMEOUT, "times out"); const double took = (double)(ns() - t0) / 1e6; CHECK(took >= 19.5 && took < 250, "20 ms took %.2f", took);
  OS_HANDLE q = sem(2, 3); if (lock) { WAIT(q, 0); WAIT(q, 0); to_lock(q); osReleaseSemaphore(rt, q, 2, NULL); }
  int32_t was = -1;
  CHECK(osReleaseSemaphore(rt, q, 2, &was) == 0 && osGetLastError() == OS_ERROR_TOO_MANY_POSTS && was == -1, "past the limit");
  CHECK(osReleaseSemaphore(rt, q, 1, &was) == 1 && was == 2, "previous count %d", was);
  CHECK(WAIT(q, 0) == 0 && WAIT(q, 5) == 0 && WAIT(q, OS_INFINITE) == 0 && WAIT(q, 0) == OS_WAIT_TIMEOUT, "three to take");
  Sleeper s[6];
  lay_down(s, 5, a); osSetEvent(rt, a); CHECK(woken(s, 5, 1) == 1, "one set, %d of 5 threads came back", woken(s, 5, 1)); get_up(s, 5, a, false); WAIT(a, 0);
  lay_down(s, 5, m); osSetEvent(rt, m); CHECK(woken(s, 5, 5) == 5, "a manual event releases all, %d of 5", woken(s, 5, 5)); get_up(s, 5, m, false); osResetEvent(rt, m);
  lay_down(s, 4, q); osReleaseSemaphore(rt, q, 3, NULL); CHECK(woken(s, 4, 3) == 3, "three released, %d came back", woken(s, 4, 3)); get_up(s, 4, q, true); while (WAIT(q, 0) == 0) {}
  for (int turn = 0; turn < (lock ? 20 : 1); turn++) {   // what is given while threads sleep is theirs. Under the lock a woken thread could slip in between two sets: several times
    lay_down(s, 5, a); osSetEvent(rt, a); osSetEvent(rt, a); osSetEvent(rt, a); CHECK(woken(s, 5, 3) == 3, "three sets in a row, %d of 5 came back", woken(s, 5, 3));
    CHECK(WAIT(a, 0) == OS_WAIT_TIMEOUT, "nothing left over"); get_up(s, 5, a, false); WAIT(a, 0);
    lay_down(s, 2, a); osSetEvent(rt, a); osSetEvent(rt, a); osSetEvent(rt, a); CHECK(woken(s, 2, 2) == 2, "both"); CHECK(WAIT(a, 0) == 0 && WAIT(a, 0) == OS_WAIT_TIMEOUT, "the third set stays"); get_up(s, 2, a, false); WAIT(a, 0);
    lay_down(s, 2, a); osSetEvent(rt, a); osResetEvent(rt, a); CHECK(woken(s, 2, 1) == 1, "set and reset release one, %d came back", woken(s, 2, 1)); get_up(s, 2, a, false); WAIT(a, 0);
    lay_down(s, 6, m); osSetEvent(rt, m); osResetEvent(rt, m); CHECK(woken(s, 6, 6) == 6, "manual, set and reset release all, %d of 6", woken(s, 6, 6)); CHECK(WAIT(m, 0) == OS_WAIT_TIMEOUT, "and it is reset"); get_up(s, 6, m, false); osResetEvent(rt, m);
    OS_HANDLE o = sem(0, 1); int32_t w1 = -1, w2 = -1;
    lay_down(s, 1, o); CHECK(osReleaseSemaphore(rt, o, 1, &w1) && osReleaseSemaphore(rt, o, 1, &w2) && w1 == 0 && w2 == 0, "limit 1, a sleeper: two releases fit (%d %d)", w1, w2);
    CHECK(woken(s, 1, 1) == 1 && osReleaseSemaphore(rt, o, 1, NULL) == 0, "and a third does not"); get_up(s, 1, o, true); osCloseHandle(rt, o);
  }
  if (lock) several_rules();
  else {
    // threads that sleep for the object's state when a wait for several objects comes along
    lay_down(s, 3, a); to_lock(a); for (int k = 0; k < 20000 && in_list(a) != 3; k++) usleep(100); CHECK(in_list(a) == 3, "%d of 3 still wait", in_list(a));
    osSetEvent(rt, a); CHECK(woken(s, 3, 1) == 1, "one set after the change, %d came back", woken(s, 3, 1)); get_up(s, 3, a, false);
  }
  osCloseHandle(rt, a); osCloseHandle(rt, m); osCloseHandle(rt, b); osCloseHandle(rt, c); osCloseHandle(rt, q);
}

// Hand-overs from thread to thread, as the title's workers do it: every thread has an event of its own. The token carries plain data
enum { CH = 13 };
typedef struct { uint64_t n, sum, a[6]; } Token;
static struct { _Alignas(128) OS_HANDLE h; Token *in; } box[CH];
static _Atomic uint32_t idle; static _Atomic uint64_t handed, torn; static uint64_t chain_end;
static void give(uint32_t to, Token *t) { box[to].in = t; osSetEvent(rt, box[to].h); }
static void *chain_thread(void *p) {
  const uint32_t me = (uint32_t)(uintptr_t)p; uint64_t r = 0x9e3779b97f4a7c15ull * (me + 1);
  for (;;) {
    if (WAIT(box[me].h, OS_INFINITE) != OS_WAIT_OBJECT_0) atomic_fetch_add(&torn, 1);
    Token *t = box[me].in; if (!t) return NULL;
    box[me].in = NULL;
    uint64_t sum = 0; for (int i = 0; i < 6; i++) sum += t->a[i];
    if (sum != t->sum || t->a[0] != t->n) atomic_fetch_add(&torn, 1);
    const uint32_t k = rnd(&r); if ((k & 7) == 0) busy(k >> 8 & 0xffff); else if ((k & 7) < 4) busy(k >> 8 & 0x7ff);
    t->n++; t->sum = 0; for (int i = 0; i < 6; i++) { t->a[i] = i ? rnd(&r) : t->n; t->sum += t->a[i]; }
    atomic_fetch_add(&handed, 1); atomic_fetch_add_explicit(&progress, 1, memory_order_relaxed);
    if (ns() > chain_end) { atomic_fetch_or(&idle, 1u << me); continue; }
    atomic_fetch_or(&idle, 1u << me);
    uint32_t to = rnd(&r) % CH; for (;;) { if (atomic_load(&idle) >> to & 1 && atomic_fetch_and(&idle, ~(1u << to)) >> to & 1) break; to = (to + 1) % CH; }
    give(to, t);
  }
}
static void chain(uint32_t tokens, bool lock, double secs) {
  static char nm[2][60]; char *s = nm[lock]; snprintf(s, 60, "hand-overs%s", lock ? ", under the lock" : ""); atomic_store(&stage, s);
  static Token t[8]; pthread_t th[CH]; atomic_store(&idle, 0); atomic_store(&handed, 0); atomic_store(&torn, 0); chain_end = ns() + (uint64_t)(secs * 1e9);
  for (int i = 0; i < CH; i++) { box[i].h = ev(false, false); box[i].in = NULL; if (lock) to_lock(box[i].h); }
  for (uint32_t i = tokens; i < CH; i++) atomic_fetch_or(&idle, 1u << i);
  for (int i = 0; i < CH; i++) pthread_create(&th[i], NULL, chain_thread, (void *)(uintptr_t)i);
  for (uint32_t i = 0; i < tokens; i++) { memset(&t[i], 0, sizeof t[i]); give(i, &t[i]); }
  while (atomic_load(&idle) != (1u << CH) - 1) usleep(200);
  for (uint32_t i = 0; i < CH; i++) give(i, NULL);
  for (int i = 0; i < CH; i++) { pthread_join(th[i], NULL); osCloseHandle(rt, box[i].h); }
  uint64_t sum = 0; for (uint32_t i = 0; i < tokens; i++) sum += t[i].n;
  CHECK(!atomic_load(&torn) && sum == atomic_load(&handed), "%llu hand-overs, tokens count %llu, %llu wrong", handed, sum, torn);
  printf("%s: %u at once, %llu hand-overs right\n", s, tokens, atomic_load(&handed));
}

// An event as a lock, taken in three ways: a single wait, one with a time limit, a wait for several objects (kind 2 threads only when several is set)
static OS_HANDLE gate, never; static uint64_t inside, took_n; static _Atomic uint64_t lock_bad; static uint32_t turns; static bool several;
static void *lock_thread(void *p) {
  const uint32_t me = (uint32_t)(uintptr_t)p; uint64_t r = 0xd1342543de82ef95ull * (me + 3 + atomic_load(&progress));
  for (uint32_t i = 0; i < turns; i++) {
    for (;;) {
      OS_DWORD w; const uint32_t k = rnd(&r) & 3;
      if (several && (me & 1)) { OS_HANDLE two[2] = {never, gate}; w = osWaitForMultipleObjects(rt, 2, two, 0, k ? OS_INFINITE : 1); if (w == OS_WAIT_OBJECT_0 + 1) break; }
      else { w = WAIT(gate, k ? OS_INFINITE : rnd(&r) & 1); if (w == OS_WAIT_OBJECT_0) break; }
      if (w != OS_WAIT_TIMEOUT) atomic_fetch_add(&lock_bad, 1);
    }
    if (__atomic_exchange_n(&inside, me + 1, __ATOMIC_RELAXED)) atomic_fetch_add(&lock_bad, 1);
    took_n++; if ((rnd(&r) & 15) == 0) busy(rnd(&r) & 0x3fff);
    __atomic_store_n(&inside, 0, __ATOMIC_RELAXED);
    atomic_fetch_add_explicit(&progress, 1, memory_order_relaxed);
    osSetEvent(rt, gate);
  }
  return NULL;
}
static void as_lock(uint32_t threads, uint32_t each, bool sev, uint32_t rounds) {
  atomic_store(&stage, sev ? "an event as a lock, changing over to the lock" : "an event as a lock"); several = sev; turns = each; atomic_store(&lock_bad, 0); uint64_t all = 0, bad = 0;
  for (uint32_t k = 0; k < rounds; k++) {
    gate = ev(false, true); never = ev(true, false); inside = took_n = 0; pthread_t th[12];
    for (uint32_t i = 0; i < threads; i++) pthread_create(&th[i], NULL, lock_thread, (void *)(uintptr_t)i);
    for (uint32_t i = 0; i < threads; i++) pthread_join(th[i], NULL);
    all += took_n; if (took_n != (uint64_t)threads * each || WAIT(gate, 0) != OS_WAIT_OBJECT_0 || WAIT(gate, 0) != OS_WAIT_TIMEOUT) bad++;
    osCloseHandle(rt, gate); osCloseHandle(rt, never);
  }
  CHECK(!bad && !atomic_load(&lock_bad), "%llu rounds wrong, %llu times two threads were inside", bad, atomic_load(&lock_bad));
  printf("%s: %llu times taken, one thread at a time\n", atomic_load(&stage), all);
}

// Semaphores: what is released is taken once or left
static OS_HANDLE pool; static _Atomic uint64_t given, taken; static _Atomic bool pool_stop; static _Atomic uint32_t makers;
static void *maker(void *p) {
  uint64_t r = 0xaf251af3b0f025b5ull * ((uintptr_t)p + 1);
  while (!atomic_load(&pool_stop)) { const int32_t n = 1 + (int32_t)(rnd(&r) % 3); if (osReleaseSemaphore(rt, pool, n, NULL)) atomic_fetch_add(&given, (uint64_t)n); if (rnd(&r) & 1) busy(rnd(&r) & 0x3fff); }
  atomic_fetch_sub(&makers, 1); return NULL;
}
static void *eater(void *p) {
  const uint32_t me = (uint32_t)(uintptr_t)p; uint64_t r = 0x2545f4914f6cdd1dull * (me + 1);
  for (;;) {
    OS_DWORD w; const uint32_t k = rnd(&r) % 5, ms = k == 0 ? 0 : k == 1 ? 1 : 20;
    if (several && me % 3 == 0 && atomic_load(&given) > 20000) { OS_HANDLE two[2] = {pool, never}; w = osWaitForMultipleObjects(rt, 2, two, 0, ms); } else w = WAIT(pool, ms);
    if (w == OS_WAIT_OBJECT_0) { atomic_fetch_add(&taken, 1); atomic_fetch_add_explicit(&progress, 1, memory_order_relaxed); if (!(rnd(&r) & 7)) busy(rnd(&r) & 0x3fff); }
    else if (w != OS_WAIT_TIMEOUT) atomic_fetch_add(&lock_bad, 1);
    else if (ms == 20 && !atomic_load(&makers)) return NULL;
  }
}
static void semaphores(int32_t max, bool sev, double secs) {
  atomic_store(&stage, sev ? "semaphore, changing over to the lock" : "semaphore"); several = sev; pool = sem(0, max); never = ev(true, false);
  atomic_store(&given, 0); atomic_store(&taken, 0); atomic_store(&pool_stop, false); atomic_store(&makers, 4); atomic_store(&lock_bad, 0); pthread_t a[4], b[8];
  for (uintptr_t i = 0; i < 8; i++) pthread_create(&b[i], NULL, eater, (void *)i);
  for (uintptr_t i = 0; i < 4; i++) pthread_create(&a[i], NULL, maker, (void *)i);
  usleep((useconds_t)(secs * 1e6)); atomic_store(&pool_stop, true);
  for (int i = 0; i < 4; i++) pthread_join(a[i], NULL);
  for (int i = 0; i < 8; i++) pthread_join(b[i], NULL);
  uint64_t rest = 0; while (WAIT(pool, 0) == OS_WAIT_OBJECT_0) rest++;
  CHECK(atomic_load(&given) == atomic_load(&taken) + rest && !rest && !atomic_load(&lock_bad), "given %llu, taken %llu, left %llu, %llu odd answers", given, taken, rest, lock_bad);
  printf("%s, at most %d: %llu given and taken\n", atomic_load(&stage), max, atomic_load(&given));
  osCloseHandle(rt, pool); osCloseHandle(rt, never);
}

// osOpenThread: a thread that is there opens; one whose last reference is gone, and which is only still in the list because its end is being waited for, does not
static OS_DWORD waits_for(void *p) { WAIT(*(OS_HANDLE *)p, OS_INFINITE); return 7; }
static void open_thread(void) {
  atomic_store(&stage, "OpenThread");
  OS_HANDLE go = ev(true, false); OS_DWORD tid = 0;
  OS_HANDLE h = osWin32CreateThread(rt, NULL, 0, waits_for, &go, 0, &tid);
  OS_HANDLE o = osOpenThread(rt, 0, 0, tid);
  CHECK(o && o != h, "a running thread does not open");
  osSetEvent(rt, go);
  CHECK(WAIT(o, OS_INFINITE) == OS_WAIT_OBJECT_0, "the opened handle did not signal");
  osCloseHandle(rt, h);
  OsKernelObj *t = osHandleAcquire(rt, o, OS_HT_THREAD);
  osObjRelease(rt, t);
  // the last osCloseHandle by hand, stopped between the count and thread_destroy
  for (bool last = false; !last; usleep(50)) {   // the thread itself lets go a moment after its end
    pthread_mutex_lock(&rt->handle_lock);
    if ((last = t->refcount == 1)) { t->refcount = 0; rt->handles[(o & 0xFFFFu) - 1u].obj = NULL; }
    pthread_mutex_unlock(&rt->handle_lock);
  }
  osSetLastError(0);
  o = osOpenThread(rt, 0, 0, tid);
  CHECK(!o && osGetLastError() == OS_ERROR_INVALID_PARAMETER, "a thread that is about to be freed opened: %#llx, error %u", (unsigned long long)o, osGetLastError());
  CHECK(t->refcount == 0, "it has %u references again", t->refcount);
  t->destroy(rt, t);
  CHECK(!osOpenThread(rt, 0, 0, tid), "a thread that is gone opened");
  osCloseHandle(rt, go);
  atomic_fetch_add(&progress, 1);
}

// GetThreadPriority(GetCurrentThread()): what was set last, on a thread with an object and on one without. A title that saves, raises and restores must get its own value back
static void own_priority(const char *who) {
  const int before = osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE);
  CHECK(osSetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE, 2) && osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE) == 2, "%s: priority 2 reads as %d", who, osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE));
  osSetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE, before);
  CHECK(osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE) == before, "%s: put back to %d", who, before);
}
static OS_DWORD priority_thread(void *p) {   // created suspended, and its creator has set 1 through the handle
  (void)p; CHECK(osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE) == 1, "set from outside: %d", osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE)); own_priority("a created thread"); return 0;
}
static void *bare_thread(void *p) { (void)p; CHECK(osGetThreadPriority(rt, OS_CURRENT_THREAD_HANDLE) == 0, "a fresh thread is normal"); own_priority("a thread without an object"); return NULL; }
static void priorities(void) {
  pthread_t t; pthread_create(&t, NULL, bare_thread, NULL); pthread_join(t, NULL);
  OS_HANDLE h = osWin32CreateThread(rt, NULL, 0, priority_thread, NULL, OS_CREATE_SUSPENDED, NULL);
  CHECK(h && osSetThreadPriority(rt, h, 1), "a suspended thread"); osResumeThread(rt, h); CHECK(WAIT(h, 4000) == OS_WAIT_OBJECT_0, "it ends"); osCloseHandle(rt, h);
}

int main(int argc, char **argv) {
#ifdef OS_WAIT_PLANT
  os_wait_plant = argc > 1 ? atoi(argv[1]) : 1; printf("with fault %d in the code\n", os_wait_plant);
#else
  (void)argc; (void)argv;
#endif
  setvbuf(stdout, NULL, _IOLBF, 0);
  rt = osWin32Create(NULL);
  pthread_t w; pthread_create(&w, NULL, watchdog, NULL);
  priorities(); open_thread();
  rules(false); rules(true);
  for (uint32_t k = 1; k <= 7; k += 3) chain(k, false, .6);
  chain(4, true, .3);
  as_lock(2, 40000, false, 1); as_lock(8, 8000, false, 1); as_lock(6, 60, true, 300);
  semaphores(1, false, .4); semaphores(100000, false, .4); semaphores(6, true, .4); semaphores(100000, true, .4);
  OS_HANDLE a = ev(false, false); const uint64_t t0 = ns(); for (int i = 0; i < 1000000; i++) { osSetEvent(rt, a); WAIT(a, OS_INFINITE); if (!(i & 0xffff)) atomic_fetch_add(&progress, 1); }
  printf("a set and a wait that need not sleep: %.0f ns together\n", (double)(ns() - t0) / 1e6);
  printf("os_waits: %u ok, %u fail\n", n_ok, n_bad);
  return n_bad != 0;
}
