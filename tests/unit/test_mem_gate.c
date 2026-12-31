// The gate for short copies in mem.m, CPU only, no Metal device: many threads copy while one changes what the
// addresses mean. Run for each mode 0..3. Built once more per planted fault (XN_GATE_FAULT=1..9), where it must fail.
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>
#include "mem.h"
#include "xn_direct_copy.h"

enum { COPIERS = 12, PAGES = 4, UNIT = 4096 };
#define BASE (MEM_LO + (64ull << 20))
#define VA (BASE)                                       // the address whose page changes
#define SIDE(p) (BASE + (uint64_t)((p) + 1) * MEM_PAGE) // each page also has an address of its own
#define SCALAR (BASE + 32ull * MEM_PAGE)
static Mem *g_m;
static _Atomic int g_stop, g_bad;
static _Atomic uint64_t g_did, g_refused, g_progress;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void bad(const char *what) {
  if (!atomic_exchange(&g_bad, 1)) fprintf(stderr, "FAULT FOUND: %s\n", what);
}

// Copies at the title's own address, without the gate (memDirectThread, xn_direct_copy.h): the fault goes to the way out, as in fault_core.
static _Atomic uint64_t g_reads, g_writes;
static void on_fault(int sig, siginfo_t *si, void *u) {
  ucontext_t *uc = u;
  const uint64_t out = xnDirectLanding((uint64_t)uc->uc_mcontext->__ss.__pc);
  (void)si;
  if (!out) { signal(sig, SIG_DFL); return; }
  uc->uc_mcontext->__ss.__pc = out;
}
static int count_read(uint64_t d, uint64_t s, uint64_t n) { atomic_fetch_add(&g_reads, 1); return xnDirectRead(d, s, n); }
static int count_write(uint64_t d, uint64_t s, uint64_t n) { atomic_fetch_add(&g_writes, 1); return xnDirectMove(d, s, n); }
static void *wiring(void *title) {   // three host pages at once, by a thread of the title's and by another one. What a page that closes does: test_direct_copy
  char out[40000], in[40000];
  uint64_t where, r0 = atomic_load(&g_reads), w0 = atomic_load(&g_writes);
  for (uint32_t i = 0; i < sizeof out; i++) out[i] = (char)(i * 7 + (i >> 8) + (title ? 1 : 0));
  if (title) memDirectThread();
  const int ok = memHostWrite(g_m, SIDE(22) + 100, out, sizeof out, &where) && memHostRead(g_m, SIDE(22) + 100, in, sizeof in, &where);
  if (!ok || memcmp(in, out, sizeof out)) bad("what was written is not what was read");
  const uint64_t want = title && g_xn_host_direct ? 3 : 0;
  if (atomic_load(&g_reads) - r0 != want || atomic_load(&g_writes) - w0 != want) bad(want ? "the title's thread did not go the direct way" : "a thread went the direct way that must not");
  return NULL;
}

static void *copier(void *arg) {
  uint32_t id = (uint32_t)(uintptr_t)arg, x = id * 7919u + 1u;
  char buf[UNIT];
  memset(buf, 0x5a, sizeof buf);
  uint64_t where;
  while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
    x = x * 1664525u + 1013904223u;
    uint64_t off = (x >> 8) % 15u * UNIT;
    int ok;
    switch (x >> 28) {
      case 0: case 1: case 2: case 3: ok = memTryFill(g_m, VA + off, 0x5a, UNIT); break;
      case 4: case 5: case 6: case 7: ok = memTryMove(g_m, VA + off, VA + off + 64, 1024); break;
      case 8: ok = memTryFill(g_m, SCALAR, (uint8_t)x, 64); break;
      case 9: { int r; ok = memTryCmp(g_m, VA + off, VA, 256, &r); break; }
      case 10: ok = memPageAt(g_m, VA) != MEM_NONE; break;
      case 11: {   // inside a bracket of its own a thread's short copies are refused
        uint64_t mine = BASE + (40ull + id) * MEM_PAGE;
        if (!memHostBegin(g_m, mine, 64, MEM_W, &where)) { bad("no bracket"); ok = 0; break; }
        if (memTryFill(g_m, mine + 4096, 1, 64)) bad("a copy went on inside a bracket of its own thread");
        memHostEnd(g_m, mine, 64);
        if (!memTryFill(g_m, mine + 4096, 1, 64)) atomic_fetch_add(&g_refused, 1);   // allowed: another thread may share the slot
        ok = 1;
        break;
      }
      default: ok = memHostWrite(g_m, SIDE(PAGES) + off, buf, 512, &where); break;
    }
    atomic_fetch_add_explicit(ok ? &g_did : &g_refused, 1, memory_order_relaxed);
  }
  return NULL;
}
static void steady(void *arg, void *p) {    // one access: nothing may write its bytes while it lasts
  (void)arg;
  uint64_t a = __atomic_load_n((uint64_t *)p, __ATOMIC_ACQUIRE);
  for (int i = 0; i < 300; i++)
    if (__atomic_load_n((uint64_t *)p, __ATOMIC_ACQUIRE) != a) { bad("a copy wrote bytes in the middle of a single access"); return; }
}
static void *scalars(void *arg) {
  (void)arg;
  while (!atomic_load(&g_stop)) (void)memTryScalar(g_m, SCALAR, 8, MEM_R, steady, NULL);
  return NULL;
}
static void *readers(void *arg) {
  (void)arg;
  MemInfo i;
  while (!atomic_load(&g_stop)) { memQuery(g_m, SIDE(0), &i); (void)memCount(g_m); (void)memPageGpuMaps(g_m, 100); }
  return NULL;
}
static void *watchdog(void *arg) {
  (void)arg;
  uint64_t last = ~0ull;
  for (int still = 0;;) {
    usleep(500000);
    uint64_t p = atomic_load(&g_progress) + atomic_load(&g_did);
    still = p == last ? still + 1 : 0;
    last = p;
    if (still == 6) { fprintf(stderr, "FAULT FOUND: everybody waits\n"); _exit(1); }
  }
  return NULL;
}
// Bytes of a page that nobody may write any more must stay as they are.
static int stays(const volatile char *p, char v) {
  for (int r = 0; r < 3; r++)
    for (uint32_t i = 0; i < MEM_PAGE; i += 64) if (p[i] != v) return 0;
  return 1;
}

// Host protection is set without the lock (applyOut): whatever order the calls come in, at rest it is what the tables say. Three
// threads take W from a page and three give it back, while the address moves between two pages; then all stop and both are compared.
enum { RIVALS = 6 };
#define MOVE (BASE + 60ull * MEM_PAGE)
static _Atomic uint32_t g_round, g_left;
static int touchYes(void *c, uint32_t p, uint32_t part, uint32_t access) { (void)c; (void)p; (void)part; (void)access; return 1; }
static uint32_t allowWrite(void *c, uint32_t page, uint32_t part) { (void)c; (void)page; (void)part; return 15; }
static void protect(uint32_t page) {
  const uint32_t arm[1][2] = {{page, 15}};
  if (memGuardProtect(g_m, arm, 1) != MEM_OK) bad("arm refused");
}
static void rivalOnce(uint32_t id, uint32_t r) {
  uint32_t pg[2] = {150, 151};
  for (uint32_t i = 0; i < 6; i++) {
    if (id == 0 && i == 3) memDecoupleTestSetupMap(g_m, MOVE, 150 + r % 2, 2, 0, 0xff);   // the page keeps its marks
    else if (id % 2 && (i + r) % 2) { protect(pg[0]); protect(pg[1]); }
    else if (id % 2) memMark(g_m, pg, 2, 15, MEM_R);
    else for (uint32_t k = 0; k < 2; k++) if (memPageHostBegin(g_m, pg[k], 0, 64)) memPageHostEnd(g_m, pg[k]);
  }
}
static void *rival(void *arg) {
  for (uint32_t r = 1;; r++) {
    while (atomic_load(&g_round) < r) sched_yield();
    if (atomic_load(&g_stop)) return NULL;
    rivalOnce((uint32_t)(uintptr_t)arg, r);
    atomic_fetch_sub(&g_left, 1);
  }
}
static uint32_t rivals(double secs) {
  pthread_t t[RIVALS];
  memSetTouch(g_m, touchYes, NULL);
  memDecoupleTestSetupMap(g_m, SIDE(20), 150, 2, 0, 0);
  memDecoupleTestSetupMap(g_m, SIDE(21), 151, 2, 0, 0);
  memDecoupleTestSetupMap(g_m, MOVE, 150, 2, 0, 0);
  for (uint32_t i = 0; i < RIVALS; i++) pthread_create(&t[i], NULL, rival, (void *)(uintptr_t)i);
  uint32_t r = 0;
  for (uint64_t end = now() + (uint64_t)(secs * 1e9); now() < end && !atomic_load(&g_bad);) {
    atomic_store(&g_left, RIVALS);
    atomic_store(&g_round, ++r);
    while (atomic_load(&g_left)) sched_yield();
    const uint64_t at[3] = {SIDE(20), SIDE(21), MOVE};
    for (uint32_t i = 0; i < 3; i++) {
      // Asked first: a copy never changes protection. A copy may write exactly where the host may.
      const int host = memDirect(g_m, at[i], 64, MEM_W), copy = memTryFill(g_m, at[i], 1, 64);
      if (host != copy) bad(host ? "a page stayed open that the tables say is protected" : "a page stayed protected that the tables say is open");
    }
    atomic_fetch_add(&g_progress, 1);
  }
  atomic_store(&g_stop, 1);
  atomic_store(&g_round, r + 1);
  for (uint32_t i = 0; i < RIVALS; i++) pthread_join(t[i], NULL);
  return r;
}

int main(int argc, char **argv) {
  double secs = argc > 1 ? atof(argv[1]) : 2;
  pthread_t t[COPIERS + 2], dog;
  uint64_t where;
  g_m = memDecoupleTestCreate(1024, 1024);
  if (!g_m) { fprintf(stderr, "no Mem\n"); return 2; }
  if (!memDecoupleTestCommitFresh(g_m, 100, 128)) { fprintf(stderr, "no pages\n"); return 2; }
  for (uint32_t p = 0; p <= PAGES; p++) memDecoupleTestSetupMap(g_m, SIDE(p), 100u + p, 1, 0, 0);
  memDecoupleTestSetupMap(g_m, SCALAR, 120, 1, 0, 0);
  for (uint32_t i = 0; i < COPIERS; i++) memDecoupleTestSetupMap(g_m, BASE + (40ull + i) * MEM_PAGE, 130u + i, 1, 0, 0);
  volatile char *host[PAGES];   // where each page's bytes are; the pages do not move in this test
  for (uint32_t p = 0; p < PAGES; p++) {
    host[p] = memHostBegin(g_m, SIDE(p), MEM_PAGE, MEM_W, &where);
    if (!host[p]) { fprintf(stderr, "no page %u\n", p); return 2; }
    memHostEnd(g_m, SIDE(p), MEM_PAGE);
  }
  struct sigaction sa = {0};
  sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
  memSetTitleCopy(count_read, count_write);
  memDecoupleTestSetupMap(g_m, SIDE(22), 160, 2, 0, 0);   // with its host protection, which says where the direct way is open
  g_xn_host_direct = 1;
  for (uintptr_t i = 0; i < 4; i++) { pthread_create(&t[0], NULL, wiring, (void *)(i & 1)); pthread_join(t[0], NULL); }
  g_xn_host_direct = 0;
  pthread_create(&t[0], NULL, wiring, (void *)1); pthread_join(t[0], NULL);
  memDecoupleTestSetupMap(g_m, VA, 100, 1, 0, 0);
  memSetGuard(g_m, allowWrite, NULL, NULL);
  pthread_create(&dog, NULL, watchdog, NULL);
  for (uint32_t i = 0; i < COPIERS; i++) pthread_create(&t[i], NULL, copier, (void *)(uintptr_t)i);
  pthread_create(&t[COPIERS], NULL, scalars, NULL);
  pthread_create(&t[COPIERS + 1], NULL, readers, NULL);
  uint64_t end = now() + (uint64_t)(secs * 1e9), rounds = 0;
  uint32_t at = 0;
  while (now() < end && !atomic_load(&g_bad)) {
    const char v = (char)rounds;
    if (rounds & 1) {                       // the address goes to another page: no copy may reach the old one
      uint32_t old = at;
      at = (at + 1) % PAGES;
      memDecoupleTestSetupMap(g_m, VA, 100 + at, 1, 0, 0);
      memset((void *)host[old], v, MEM_PAGE);
      if (!stays(host[old], v)) bad("a copy wrote to a page after its address had moved on");
    } else if (rounds & 2) {                // the texture guard takes write access
      protect(100 + at);
      memset((void *)host[at], v, MEM_PAGE);
      if (!stays(host[at], v)) bad("a copy wrote to a page after the guard protected it");
      memSetGuard(g_m, NULL, NULL, NULL);
      memSetGuard(g_m, allowWrite, NULL, NULL);
      usleep(20);
    } else {                                // the page is marked read-only: no copy may write to it
      uint32_t pg = 100 + at;
      if (memMark(g_m, &pg, 1, 15, MEM_R) != MEM_OK) bad("mark refused");
      memset((void *)host[at], v, MEM_PAGE);
      if (!stays(host[at], v)) bad("a copy wrote to a page after it was marked");
      memMark(g_m, &pg, 1, 15, MEM_R | MEM_W);
      usleep(20);
    }
    rounds++;
    atomic_fetch_add(&g_progress, 1);
  }
  atomic_store(&g_stop, 1);
  for (int i = 0; i < COPIERS + 2; i++) pthread_join(t[i], NULL);
  uint32_t met = 0;
  if (!atomic_load(&g_bad)) { atomic_store(&g_stop, 0); met = rivals(secs); }
  if (!atomic_load(&g_bad) && met < 100) { fprintf(stderr, "too few rounds of the rivals\n"); return 2; }
  printf("%llu changes, %llu copies, %llu refused: %s\n",  (unsigned long long)rounds + met,
         (unsigned long long)atomic_load(&g_did), (unsigned long long)atomic_load(&g_refused), atomic_load(&g_bad) ? "FAIL" : "ok");
  if (!atomic_load(&g_bad) && (rounds < 100 || atomic_load(&g_did) < 10000)) { fprintf(stderr, "too little happened\n"); return 2; }
  return atomic_load(&g_bad);
}
