// The fence watch of the wake trace on the title's own code: its wait function (+0x4fb0a90, +0x4fb0ad0) runs translated by
// our CPU code, and its Sleep is the runtime's (win32_sync.c). So the registers by which the recorder knows the two loops
// are the title's, and every Sleep's real return address is checked against them. CPU only; reads data/game, writes <out.bin>.
#include "cpu_aot.h"
#include "os_pe.h"
#include "host_int.h"
#include "xn_waketrace.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define BASE 0x9100000000ull
enum { IMAGE = 0xc000000, WAIT_FN = 0x4fb0a90, SLEEP_SLOT = 0x6793b98 };
static HostRt g_rt;
static cpu_aot *g_aot;
static _Thread_local bool t_announce, t_event;
static _Thread_local uint32_t t_sleeps, t_wrong;
static _Atomic uint32_t g_tid = 1;

static bool load(void) {
  const int fd = open("data/game/game_scarlett_master.exe", O_RDONLY);
  if (fd < 0) return false;
  if (mmap((void *)BASE, IMAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != (void *)BASE) exit(2);
  uint8_t h[4096];
  if (pread(fd, h, sizeof h, 0) != sizeof h) exit(2);
  uint32_t pe;
  uint16_t n, opt;
  memcpy(&pe, h + 0x3c, 4); memcpy(&n, h + pe + 6, 2); memcpy(&opt, h + pe + 20, 2);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t s[4];                                 // virtual size, address, raw size, raw offset
    memcpy(s, h + pe + 24 + opt + i * 40 + 8, sizeof s);
    if (s[1] < IMAGE && s[2] <= IMAGE - s[1]) for (uint32_t at = 0; at < s[2];) {
      const ssize_t got = pread(fd, (void *)(BASE + s[1] + at), s[2] - at, s[3] + at);
      if (got <= 0) exit(2);
      at += (uint32_t)got;
    }
  }
  close(fd);
  *(uint8_t *)(BASE + 0x10a2a0) = 0xc3;            // the title's own profiling around the wait: not needed here
  *(uint8_t *)(BASE + 0x10a0c0) = 0xc3;
  return true;
}

static void th_sleep(cpu_ctx *cx, void *u) {       // what xnative_run.m's trampoline does
  (void)u;
  static _Thread_local HostThread t;
  if (!t.tid) t = (HostThread){.rt = &g_rt, .tid = atomic_fetch_add(&g_tid, 1)};
  uint64_t *g = cpu_ctx_gpr(cx);
  const uint64_t ret = *(uint64_t *)(uintptr_t)g[CPU_RSP] - BASE;
  HostRegs r = {0};
  memcpy(r.gpr, g, sizeof r.gpr);
  const uint32_t ms = (uint32_t)g[CPU_RCX];
  if (ret != (ms ? 0x4fb0d93u : 0x4fb0c27u)) t_wrong++;
  t_sleeps++;
  if (t_event && t_sleeps == 5) { XnWtWaker w; xnWtSignal(XN_WT_EVENT, 1, &w); }
  HostCall c = {.rt = &g_rt, .t = &t, .r = &r, .st = HOST_RET};
  for (const HostDef *f = host_sync_defs; f->name; f++) if (!strcmp(f->name, "Sleep")) { f->fn(&c); return; }
  exit(3);
}
static void plain_sleep(uint32_t ms) {
  static _Thread_local HostThread t;
  if (!t.tid) t = (HostThread){.rt = &g_rt, .tid = atomic_fetch_add(&g_tid, 1)};
  HostRegs r = {.gpr = {[1] = ms, [4] = 0x1000}};
  HostCall c = {.rt = &g_rt, .t = &t, .r = &r, .st = HOST_RET};
  for (const HostDef *f = host_sync_defs; f->name; f++) if (!strcmp(f->name, "Sleep")) { f->fn(&c); return; }
}
typedef struct { uint64_t *vtable; uint64_t slots[16]; _Atomic uint64_t cell; } Fence;   // the title sees the first two
static void th_address(cpu_ctx *cx, void *u) {
  (void)u;
  uint64_t *g = cpu_ctx_gpr(cx);
  Fence *f = (Fence *)(uintptr_t)g[CPU_RCX];
  if (t_announce) xnWtWatch(&f->cell);
  g[CPU_RAX] = (uint64_t)(uintptr_t)&f->cell;
}

typedef struct { const char *name; Fence *f; bool spin, announce, stale, event, other; uint32_t sleeps, wrong; } Waiter;
static uint64_t g_stacks;
static _Atomic int g_slot;
static void *waiter(void *p) {
  Waiter *w = p;
  pthread_setname_np(w->name);
  static Fence elsewhere;
  t_announce = w->announce;
  t_event = w->event;
  if (w->stale) xnWtWatch(&elsewhere.cell);        // an older fence's address is all the recorder has
  for (int go = 0; go < (w->other ? 2 : 1); go++) {
    cpu_ctx *c = cpu_ctx_create(g_aot);
    uint64_t *g = cpu_ctx_gpr(c);
    g[CPU_RSP] = g_stacks + (uint64_t)(atomic_fetch_add(&g_slot, 1) + 1) * 65536 - 256;
    g[CPU_RCX] = (uint64_t)(uintptr_t)w->f;
    g[CPU_RDX] = 7;
    g[CPU_R8] = w->spin;
    cpu_error e;
    if (cpu_call(c, BASE + WAIT_FN, &e)) { printf("FAIL: %s\n", e.msg); exit(1); }
    cpu_ctx_destroy(c);
    // The title's threads go on after a wait. One that ended here could leave a watch cut off when the release came after its last sleep.
    if (!strcmp(w->name, "spin") || !strcmp(w->name, "sleep")) { XnWtWaker k; xnWtSignal(XN_WT_EVENT, 2, &k); }
    if (w->other && !go) { atomic_store(&w->f->cell, 5); plain_sleep(0); }   // the fence is taken back; another Sleep(0) in between
  }
  w->sleeps = t_sleeps;
  w->wrong = t_wrong;
  return NULL;
}
static void *plain(void *p) {
  (void)p;
  pthread_setname_np("plain");
  for (int i = 0; i < 50; i++) { plain_sleep(0); plain_sleep(1); }
  return NULL;
}
static void release(Fence *f, uint64_t ticket, uint64_t v) { xnWtRelease(ticket, &f->cell, v); atomic_store(&f->cell, v); }

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  alarm(60);
  if (!load()) return 77;
  hostSyncInit(&g_rt);
  cpu_error e;
  g_aot = cpu_aot_create(&(cpu_config){.cache_size = 8 << 20}, &e);
  if (!g_aot) { printf("FAIL: %s\n", e.msg); return 1; }
  cpu_aot_add_code(g_aot, BASE + 0x1000, 0x5f40000 - 0x1000, 0, NULL, 0);
  CHECK(!cpu_aot_add_thunk2(g_aot, OS_MEM_HI, th_sleep, NULL) && !cpu_aot_add_thunk2(g_aot, OS_MEM_HI + 16, th_address, NULL));
  *(uint64_t *)(BASE + SLEEP_SLOT) = OS_MEM_HI;
  g_stacks = (uint64_t)(uintptr_t)mmap((void *)(BASE + IMAGE), 32 * 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);

  enum { SPIN, SLEEP, STALE, NEVER, ENDED, OTHER, CUT, N };
  static Fence f[N];
  for (int i = 0; i < N; i++) { f[i].vtable = f[i].slots; f[i].slots[12] = OS_MEM_HI + 16; atomic_store(&f[i].cell, 6); }
  Waiter w[N] = {  // name, fence, spins
    {.name = "spin", .f = &f[SPIN], .spin = true, .announce = true}, {.name = "sleep", .f = &f[SLEEP], .announce = true},
    {.name = "stale", .f = &f[STALE], .spin = true, .stale = true}, {.name = "never", .f = &f[NEVER]},
    {.name = "ended", .f = &f[ENDED], .spin = true, .announce = true, .event = true}, {.name = "other", .f = &f[OTHER], .spin = true, .announce = true, .other = true},
    {.name = "cut", .f = &f[CUT], .spin = true, .announce = true}};
  const XnWtHost host = {.title = BASE};
  CHECK(xnWtStart(&host));
  pthread_setname_np("release");
  pthread_t th[N], tp;
  for (int i = 0; i < N; i++) pthread_create(&th[i], NULL, waiter, &w[i]);
  pthread_create(&tp, NULL, plain, NULL);
  usleep(20000);
  xnWtMark(XN_WT_GPU, 11, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - 1000000, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  release(&f[SPIN], 11, 7);
  atomic_store(&f[OTHER].cell, 7);                 // released without a mark: the first watch must stay unmatched
  usleep(5000);
  release(&f[SLEEP], 12, 7);
  for (int i = STALE; i <= ENDED; i++) release(&f[i], 13, 7);
  usleep(5000);
  release(&f[OTHER], 14, 7);
  for (int i = 0; i < CUT; i++) pthread_join(th[i], NULL);
  pthread_join(tp, NULL);
  xnWtStop();
  XnWtTotals n;
  CHECK(xnWtWrite(argv[1], &n) && !n.lost && !n.dropped);
  release(&f[CUT], 15, 7);
  pthread_join(th[CUT], NULL);
  uint32_t sleeps = 0;
  for (int i = 0; i < N; i++) { CHECK(w[i].sleeps && !w[i].wrong); sleeps += w[i].sleeps; }
  printf("%s fence watch on the title's own wait function: %u sleeps, %llu events\n", fails ? "FAIL" : "PASS", sleeps, n.events);
  return fails != 0;
}
