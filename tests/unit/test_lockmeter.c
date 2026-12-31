// include/xn_lockmeter.h: is a wait booked on the right pair, are holds right, is the time a condition waits no hold, does trying help, are plain locks plain?
#include "xn_lockmeter.h"
#include <unistd.h>
static int bad;
#define CHECK(c) do { const int ok_ = (c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", #c); bad += !ok_; } while (0)
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER, other = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_go, g_stop;
static uint64_t count; static uint32_t g_hold_us;
static void busy(uint32_t us) { const uint64_t t = xnLockClock(); while (xnLockClock() - t < us * 1000ull) {} }
static void *keeper(void *a) { (void)a; xnLockExecTake(&mu, "keeper"); g_go = 1; usleep(20000); xnLockExecDrop(&mu); return NULL; }
static void *sleeper(void *a) { (void)a; xnLockExecTake(&mu, "sleeper"); g_go = 1; xnLockExecPause(&mu); pthread_cond_wait(&cv, &mu); xnLockExecBack(&mu, "sleeper"); xnLockExecDrop(&mu); return NULL; }
static void *many(void *name) {
  while (!g_stop) { xnLockExecTake(&mu, name); count++; busy(g_hold_us); xnLockExecDrop(&mu); busy(3); }
  return NULL;
}
static XnLockRow *row(uint32_t id, const char *who, const char *holder) {
  for (int i = 0; i < XN_LK_ROWS; i++) { XnLockRow *r = &g_xn_lock_rows[i]; if (r->key && r->n && r->id == id && !strcmp((char *)r->who, who) && (holder ? r->holder && !strcmp((char *)r->holder, holder) : !r->holder)) return r; }
  return NULL;
}
static double ms(XnLockRow *r) { return r ? (double)r->ns / 1e6 : -1; }
static uint64_t rows_used(void) { uint64_t n = 0; for (int i = 0; i < XN_LK_ROWS; i++) n += g_xn_lock_rows[i].n; return n; }
static double sleeps(uint32_t spin, uint32_t hold) {   // share of the waits that went to the kernel
  pthread_t t[3]; char *n[3] = {"a", "b", "c"};
  g_xn_lock_spin = spin; g_hold_us = hold; g_stop = 0; count = 0; xnLockReport(stdout, "before");
  for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, many, n[i]);
  usleep(300000); g_stop = 1; for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
  uint64_t w = 0, s = 0, h = 0; for (int i = 0; i < XN_LK_ROWS; i++) { XnLockRow *r = &g_xn_lock_rows[i]; if (r->id & 0x100) h += r->n; else { w += r->n; s += r->slept; } }
  printf("trying %u us, held %u us: %llu turns, %llu waits, %llu slept, holds counted %llu\n", spin, hold, count, w, s, h);
  CHECK(h == count);
  return w ? (double)s / (double)w : 0;
}
int main(void) {
  CHECK(g_xn_lock_spin == 50 && !g_xn_lock_meter); g_xn_lock_spin = 0;
  g_xn_lock_exec = &mu; pthread_t t;
  xnLockExecTake(&mu, "off"); xnLockExecDrop(&mu); CHECK(rows_used() == 0);
  g_xn_lock_meter = 1;
  pthread_create(&t, NULL, keeper, NULL); while (!g_go) {}
  xnLockExecTake(&mu, "main"); xnLockExecDrop(&mu); pthread_join(t, NULL);
  CHECK(ms(row(XN_LK_EXEC, "main", "keeper")) > 10 && row(XN_LK_EXEC, "main", "keeper")->slept == 1);
  CHECK(ms(row(XN_LK_EXEC | 0x100, "keeper", NULL)) >= 19);
  // a condition's wait is no hold
  g_go = 0; pthread_create(&t, NULL, sleeper, NULL); while (!g_go) {} usleep(30000);
  xnLockExecTake(&mu, "main"); pthread_cond_signal(&cv); xnLockExecDrop(&mu); pthread_join(t, NULL);
  CHECK(ms(row(XN_LK_EXEC | 0x100, "sleeper", NULL)) < 5 && row(XN_LK_EXEC | 0x100, "sleeper", NULL)->n == 2);
  // other mutexes are not booked
  const uint64_t before = rows_used(); xnLockExecTake(&other, "other"); xnLockExecDrop(&other); CHECK(rows_used() == before);
  // switched on or off while the lock is held
  g_xn_lock_meter = 0; xnLockExecTake(&mu, "late"); g_xn_lock_meter = 1; xnLockExecDrop(&mu); CHECK(!row(XN_LK_EXEC | 0x100, "late", NULL));
  xnLockExecTake(&mu, "early"); g_xn_lock_meter = 0; xnLockExecDrop(&mu); g_xn_lock_meter = 1; CHECK(!row(XN_LK_EXEC | 0x100, "early", NULL));
  xnLockTick(1); g_xn_lock_meter = 0; xnLockTick(2); CHECK(rows_used() == 0); g_xn_lock_meter = 1;
  const double none = sleeps(0, 2), some = sleeps(50, 2), lost = sleeps(20, 400);
  printf("share of waits that slept: no trying %.2f, short holds %.2f, long holds %.2f\n", none, some, lost);
  CHECK(none == 1); CHECK(some < .3); CHECK(lost > .5);
  printf("%s\n", bad ? "FAILED" : "PASS test_lockmeter"); return bad != 0;
}
