// The helpers for the drain at exit (src/exec/exec_exit_drain.h), CPU only: - xnAtomicMaxU64: the highest wanted value of an event, with 8 writers at
// once; - XnExitOnce: the drain runs once, callers at the same time get its result, and they time out if it is slow; - XnExitDrainThread, from a real
// signal handler (SIGUSR1 raised on this thread): the handler only signals the semaphore and polls, the drain runs on its own thread, a second signal
// does not run it again, a slow drain times the handler out, and an unarmed slot does nothing. --neg: wrong expectations; each must fail.
#include "../../src/exec/exec_exit_drain.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

// atomic max
static _Atomic uint64_t g_max;
static void *max_writer(void *arg) {
  uint64_t base = (uint64_t)(uintptr_t)arg;
  for (uint64_t i = 0; i < 200000; i++) xnAtomicMaxU64(&g_max, (i * 7919u + base) % 1000003u);
  xnAtomicMaxU64(&g_max, 1000000u + base); // each thread's last write is its largest
  return NULL;
}
static uint64_t test_atomic_max(void) {
  atomic_store(&g_max, 0);
  xnAtomicMaxU64(&g_max, 5);
  xnAtomicMaxU64(&g_max, 3);
  CHECK(atomic_load(&g_max) == 5, "max keeps the larger value");
  xnAtomicMaxU64(&g_max, 0);
  CHECK(atomic_load(&g_max) == 5, "0 never lowers it");
  atomic_store(&g_max, 0);
  pthread_t t[8];
  for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], NULL, max_writer, (void *)i);
  for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
  return atomic_load(&g_max);
}

// once
typedef struct { XnExitOnce once; _Atomic int runs; int result; uint32_t hold_ms; } OnceCtx;
static int fake_drain(OnceCtx *c, uint64_t timeout_ns) { // the shape of execUnblockAndDrain's entry and exit
  if (!xnExitOnceClaim(&c->once)) return xnExitOnceWait(&c->once, timeout_ns);
  atomic_fetch_add(&c->runs, 1);
  usleep(c->hold_ms * 1000u);
  xnExitOnceFinish(&c->once, c->result);
  return c->result;
}
typedef struct { OnceCtx *c; uint64_t timeout_ns; int got; } OnceArg;
static void *once_caller(void *p) { OnceArg *a = p; a->got = fake_drain(a->c, a->timeout_ns); return NULL; }
static int test_once(int result, uint32_t hold_ms, uint64_t timeout_ns, int *got, int n) {
  OnceCtx c;
  memset(&c, 0, sizeof c);
  c.result = result;
  c.hold_ms = hold_ms;
  pthread_t t[16];
  OnceArg a[16];
  for (int i = 0; i < n; i++) { a[i] = (OnceArg){&c, timeout_ns, -7}; pthread_create(&t[i], NULL, once_caller, &a[i]); }
  for (int i = 0; i < n; i++) { pthread_join(t[i], NULL); got[i] = a[i].got; }
  return atomic_load(&c.runs);
}

// crash handshake
typedef struct { _Atomic int runs; pthread_t ran_on; uint32_t hold_ms; } DrainCtx;
static int fake_crash_drain(void *p) {
  DrainCtx *c = p;
  c->ran_on = pthread_self();
  usleep(c->hold_ms * 1000u);
  atomic_fetch_add(&c->runs, 1);
  return 1;
}
static XnExitDrainThread g_slot;
static uint32_t g_kick_ms;
static volatile sig_atomic_t g_kick_rc = -9;
static void on_sig(int sig) { // async-signal-safe: the kick only
  (void)sig;
  g_kick_rc = xnExitDrainKick(&g_slot, g_kick_ms);
}
static int kick_from_handler(uint32_t ms) {
  g_kick_ms = ms;
  g_kick_rc = -9;
  raise(SIGUSR1); // delivered synchronously to this thread before raise returns
  return g_kick_rc;
}

static void run_checks(int neg) {
  uint64_t m = test_atomic_max();
  CHECK(m == (neg ? 1000000u : 1000007u), neg ? "neg: claims the max is thread 0's" : "8 racing writers: the max is the largest written");

  int got[16];
  int runs = test_once(1, 50, 2000000000ull, got, 16);
  CHECK(runs == (neg ? 16 : 1), neg ? "neg: claims every caller drains" : "16 concurrent callers: the drain runs once");
  int all = 1;
  for (int i = 0; i < 16; i++) if (got[i] != 1) all = 0;
  CHECK(all, "every caller gets the claimer's result");
  runs = test_once(0, 0, 1000000000ull, got, 4);
  all = 1;
  for (int i = 0; i < 4; i++) if (got[i] != 0) all = 0;
  CHECK(runs == 1 && all, "a still-stuck result (0) reaches every caller");
  uint64_t t0 = xnExitNowNs();
  runs = test_once(1, 600, 50000000ull, got, 4);
  uint64_t dt = xnExitNowNs() - t0;
  int timed_out = 0;
  for (int i = 0; i < 4; i++) timed_out += got[i] == -1;
  CHECK(runs == 1 && timed_out == 3, "a slow claimer: the other callers time out with -1");
  CHECK(dt < 2000000000ull, "a slow claimer: bounded");

  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sig;
  sigaction(SIGUSR1, &sa, NULL);

  memset(&g_slot, 0, sizeof g_slot);
  CHECK(kick_from_handler(100) == -1, "an unarmed slot: the kick is a no-op (-1)");

  DrainCtx c = {0};
  c.hold_ms = 50;
  CHECK(xnExitDrainThreadStart(&g_slot, fake_crash_drain, &c) == 0, "the exit-drain thread starts");
  usleep(20000);
  CHECK(atomic_load(&c.runs) == 0, "the thread parks until a kick");
  int rc = kick_from_handler(3000);
  CHECK(rc == (neg ? 0 : 1), neg ? "neg: claims the handler timed out" : "kick from a signal handler: the drain finished (1)");
  CHECK(atomic_load(&c.runs) == 1, "the drain ran once");
  CHECK(!pthread_equal(c.ran_on, pthread_self()), "the drain ran on the exit-drain thread, not in the handler");
  CHECK(kick_from_handler(3000) == 1 && atomic_load(&c.runs) == 1, "a second kick: done at once, no rerun");

  DrainCtx slow = {0};
  slow.hold_ms = 1500;
  CHECK(xnExitDrainThreadStart(&g_slot, fake_crash_drain, &slow) == 0, "a second exit-drain thread starts");
  t0 = xnExitNowNs();
  rc = kick_from_handler(100);
  dt = xnExitNowNs() - t0;
  CHECK(rc == 0, "a slow drain: the handler gives up (0)");
  CHECK(dt < 1000000000ull, "a slow drain: the handler is bounded by its timeout");
  usleep(1700000);
  CHECK(atomic_load(&slow.runs) == 1, "the slow drain still finishes on its thread");
}

// the bound: a drain that keeps finishing work outlives any timeout, one that finishes nothing does not
typedef struct { XnExitOnce once; XnExitClock clock; uint32_t busy_ms, step_ms; uint64_t quiet_ns; int result; } SlowDrain;
static void *slow_drain(void *p) {
  SlowDrain *s = p;
  if (!xnExitOnceClaim(&s->once)) return NULL;
  uint64_t done = 1, t0 = xnExitNowNs(), next = t0;
  xnExitClockStart(&s->clock, t0, t0, s->quiet_ns, done);
  for (;;) {
    uint64_t now = xnExitNowNs();
    if (now >= t0 + s->busy_ms * 1000000ull) { if (s->result) break; }        // busy_ms of progress, then done (or stuck)
    else if (now >= next) { done++; next = now + s->step_ms * 1000000ull; }
    if (xnExitClockStep(&s->clock, now, done)) break;
    usleep(1000);
  }
  xnExitOnceFinish(&s->once, s->result);
  return NULL;
}
static int follow_slow(SlowDrain *s, uint64_t *ms) {
  pthread_t t;
  pthread_create(&t, NULL, slow_drain, s);
  while (!atomic_load(&s->clock.until)) usleep(100);
  uint64_t t0 = xnExitNowNs();
  int r = xnExitOnceFollow(&s->once, &s->clock, 200000000ull);
  *ms = (xnExitNowNs() - t0) / 1000000ull;
  pthread_join(t, NULL);
  return r;
}
static void run_clock_checks(void) {
  XnExitClock c = {0};
  xnExitClockStart(&c, 1000, 0, 100, 7);
  CHECK(!xnExitClockStep(&c, 1099, 7), "not before the bound");
  CHECK(xnExitClockStep(&c, 1100, 7), "nothing finished for the whole bound: give up");
  CHECK(!xnExitClockStep(&c, 1100, 8) && !xnExitClockStep(&c, 1199, 8), "something finished: the bound starts again");
  CHECK(xnExitClockStep(&c, 1200, 8), "and still ends");
  const uint64_t S = 1000000000ull;
  xnExitClockStart(&c, 100 * S, 90 * S, 25 * S, 1);
  CHECK(!xnExitClockStep(&c, 115 * S - 1, 1) && xnExitClockStep(&c, 115 * S, 1), "a stall that began before the exit counts");
  xnExitClockStart(&c, 100 * S, 10 * S, 25 * S, 1);
  CHECK(!xnExitClockStep(&c, 105 * S - 1, 1) && xnExitClockStep(&c, 105 * S, 1), "at least 5 s, however long ago");
  xnExitClockStart(&c, 100 * S, 10 * S, S, 1);
  CHECK(xnExitClockStep(&c, 101 * S, 1), "the guard's short bound stays short");
  uint64_t ms = 0;
  SlowDrain slow = {.busy_ms = 900, .step_ms = 50, .quiet_ns = 200000000ull, .result = 1};
  CHECK(follow_slow(&slow, &ms) == 1 && ms >= 700, "a slow drain that makes progress: others wait past its bound for the result");
  SlowDrain stuck = {.busy_ms = 0, .step_ms = 50, .quiet_ns = 200000000ull, .result = 0};
  CHECK(follow_slow(&stuck, &ms) == 0 && ms < 1000, "a stuck drain: ends after its bound, and others get 0");
  SlowDrain hung = {0};
  CHECK(xnExitOnceClaim(&hung.once), "claim");
  uint64_t t0 = xnExitNowNs();
  CHECK(xnExitOnceFollow(&hung.once, &hung.clock, 200000000ull) == -1 && xnExitNowNs() - t0 < 1000000000ull,
        "a drain whose thread hangs: others give up");
}

int main(int argc, char **argv) {
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  run_checks(neg);
  if (!neg) run_clock_checks();
  if (neg) {
    fprintf(stderr, "test_exit_drain --neg: %d of 3 wrong expectations failed\n", g_fail);
    return g_fail == 3 ? 1 : 0;
  }
  fprintf(stderr, "test_exit_drain: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
