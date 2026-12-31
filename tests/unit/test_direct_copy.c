// xn_direct_copy.h: every size and offset against memcpy / memset / memcmp, faults at every place, and pages that open and
// close while eight threads copy. The handler does what fault_core does: move the thread to xnDirectLanding.
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include "xn_direct_copy.h"
enum { P = 16384 };
static _Atomic uint64_t g_faults;
static _Atomic int g_stop;
static void on(int sig, siginfo_t *si, void *u) {
  (void)si;
  ucontext_t *uc = u;
  uint64_t out = xnDirectLanding((uint64_t)uc->uc_mcontext->__ss.__pc);
  if (!out) { signal(sig, SIG_DFL); return; }
  atomic_fetch_add(&g_faults, 1);
  uc->uc_mcontext->__ss.__pc = out;
}
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc(10, stderr); exit(1); } } while (0)
static uint8_t *pages(size_t n) { uint8_t *p = mmap(NULL, n * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); if (p == MAP_FAILED) exit(2); return p; }
static uint8_t *g_src, *g_dst;
static _Atomic uint64_t g_done, g_shut;
static void *copier(void *arg) {
  uint32_t x = (uint32_t)(uintptr_t)arg * 7919u + 1u, id = (uint32_t)(uintptr_t)arg;
  uint8_t *d = g_dst + id * 2048, want[2048];
  memcpy(want, g_src + id, sizeof want);
  while (!atomic_load(&g_stop)) {
    x = x * 1664525u + 1013904223u;
    uint64_t n = 1 + (x >> 8) % 2047;
    if (!xnDirectMove((uint64_t)d, (uint64_t)(g_src + id), n)) { atomic_fetch_add(&g_shut, 1); continue; }
    atomic_fetch_add(&g_done, 1);
    if (xnDirectCmp((uint64_t)d, (uint64_t)want, n) == 1 || xnDirectCmp((uint64_t)d, (uint64_t)want, n) == -1) CHECK(0, "a copy that said done was not");
  }
  return NULL;
}
int main(void) {
  struct sigaction sa = {0};
  sa.sa_sigaction = on; sa.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
  uint8_t *a = pages(3), *b = pages(3), *r = malloc(3 * P);
  for (int i = 0; i < 3 * P; i++) a[i] = (uint8_t)(i * 31 + (i >> 8) * 7);
  for (unsigned n = 0; n <= 700; n++)
    for (unsigned o = 0; o < 24; o++) {
      const unsigned q = (o * 5) % 17;
      memset(b, 0xee, 1024); memset(r, 0xee, 1024); memcpy(r + 64 + q, a + o, n);
      CHECK(xnDirectMove((uint64_t)(b + 64 + q), (uint64_t)(a + o), n) == 1 && !memcmp(b, r, 1024), "move n=%u o=%u", n, o);
      memset(b, 0xee, 1024);
      CHECK(xnDirectRead((uint64_t)(b + 64 + q), (uint64_t)(a + o), n) == 1 && !memcmp(b, r, 1024), "read n=%u o=%u", n, o);
      memset(r + 64 + q, (int)(n + o), n);
      CHECK(xnDirectFill((uint64_t)(b + 64 + q), (uint8_t)(n + o), n) == 1 && !memcmp(b, r, 1024), "fill n=%u o=%u", n, o);
      memcpy(b + q, a + o, n);
      CHECK(xnDirectCmp((uint64_t)(b + q), (uint64_t)(a + o), n) == 0, "cmp n=%u o=%u", n, o);
      for (unsigned k = n > 40 ? n - 40 : 0; k < n; k++) {
        const uint8_t was = b[q + k];
        b[q + k] = (uint8_t)(was + 1 + (k % 250));
        const int m = memcmp(b + q, a + o, n), d = xnDirectCmp((uint64_t)(b + q), (uint64_t)(a + o), n);
        CHECK(d == (m > 0) - (m < 0), "cmp sign n=%u k=%u", n, k);
        b[q + k] = was;
      }
    }
  // The page behind the first one is closed: a piece that reaches into it by 1..200 bytes must say so, one that ends at it must not.
  CHECK(!mprotect(b + P, P, PROT_NONE) && !mprotect(a + P, P, PROT_NONE), "mprotect");
  for (unsigned n = 1; n <= 200; n++)
    for (unsigned over = 0; over <= n; over++) {
      const int ok = over == 0;
      const uint64_t bd = (uint64_t)(b + P - n + over), as = (uint64_t)(a + P - n + over);
      CHECK(xnDirectMove(bd, (uint64_t)a, n) == ok, "move into a closed page n=%u over=%u", n, over);
      CHECK(xnDirectMove((uint64_t)b, as, n) == ok, "move from a closed page n=%u over=%u", n, over);
      CHECK(xnDirectRead((uint64_t)b, as, n) == ok, "read from a closed page n=%u over=%u", n, over);
      CHECK(xnDirectFill(bd, 1, n) == ok, "fill n=%u over=%u", n, over);
      memcpy(b, a + P - n + over, n - over);   // equal up to the closed page, so the compare must reach it
      CHECK(xnDirectCmp((uint64_t)b, as, n) == (ok ? 0 : 2), "cmp n=%u over=%u", n, over);
    }
  CHECK(xnDirectLanding((uint64_t)&main) == 0 && xnDirectLanding((uint64_t)&memcpy) == 0, "landing outside");
  g_src = pages(1); g_dst = pages(1);
  for (int i = 0; i < P; i++) g_src[i] = (uint8_t)(i * 13 + (i >> 7));
  pthread_t t[8];
  for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], NULL, copier, (void *)i);
  for (int i = 0; i < 40000; i++) { mprotect(g_dst, P, i & 1 ? PROT_READ | PROT_WRITE : i & 2 ? PROT_READ : PROT_NONE); if (i & 1) usleep(20); }
  atomic_store(&g_stop, 1);
  for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
  CHECK(g_done > 10000 && g_shut > 1000, "too little happened: %llu done, %llu shut", (unsigned long long)g_done, (unsigned long long)g_shut);
  printf("PASS test_direct_copy: %llu copies, %llu met a closed page\n", (unsigned long long)g_done, (unsigned long long)g_shut);
  return 0;
}
