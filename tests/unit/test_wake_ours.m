// The wake trace in our own locks: the real memory lock and copy gate (mem.m), texture store lock (tex_store.c) and page
// fault threads (aot_fault.c), and CPU time. CPU only: no Metal device. test_wake_report.py knows the answers.
//   test_wake_ours <out.bin>      one frame per case, each 20 ms long because of what its case holds up
#include "../../src/mem/mem.m"
#include "cpu_aot.h"
#include <assert.h>

typedef struct Tex Tex;
Tex *wakeTex(void);
void wakeTexLock(Tex *t);
void wakeTexUnlock(Tex *t);
void wakeTexEnter(Tex *t);
void wakeTexLeave(Tex *t);

static Mem *m;
static Tex *tex;
static _Atomic int step;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void spin(double ms) { const uint64_t t = now(); while (now() - t < (uint64_t)(ms * 1e6)) {} }

// Like the runtime's: both read title memory, and so go through the copy gate. With the memory lock held that would never end.
static _Atomic int reads;
static void host_sites(uint32_t *out, uint32_t n) {
  assert(n >= 1 && n <= XN_WT_SITES);
  if (copyEnter(m)) copyLeave(m);
  atomic_fetch_add(&reads, 1);
  for (uint32_t i = 0; i < n; i++) out[i] = 0x1000 + i;
}
static void host_describe(XnWtThreadInfo *t) { (void)t; if (copyEnter(m)) copyLeave(m); atomic_fetch_add(&reads, 1); }

enum { LOCK, GATE, CHANGE, READER, TEX, WINDOW, FAULT, HIDDEN, WORK, CASES };
static void *holder(void *p) {
  const int c = (int)(intptr_t)p;
  char name[16];
  snprintf(name, sizeof name, "holder %d", c);
  pthread_setname_np(name);
  switch (c) {
    case LOCK: case GATE: case FAULT: lock(m); step = 1; spin(20); unlock(m); break;
    case CHANGE: step = 1; spin(20); lock(m); woken(m); unlock(m); break;
    case READER: assert(copyEnter(m)); step = 1; spin(20); copyLeave(m); break;
    case TEX: wakeTexLock(tex); step = 1; spin(20); wakeTexUnlock(tex); break;
    case WINDOW: wakeTexEnter(tex); step = 1; spin(20); wakeTexLeave(tex); break;
  }
  return NULL;
}
static uint8_t *fpage;
static cpu_fault_action on_fault(void *u, cpu_fault *f) {
  (void)u;
  if ((f->addr & ~16383ull) != (uint64_t)fpage) return CPU_FAULT_NOT_OURS;
  lock(m);
  unlock(m);
  mprotect(fpage, 16384, PROT_READ | PROT_WRITE);
  return CPU_FAULT_RETRY;
}
// A thread whose first event of all comes with the memory lock held: the recorder must not read title memory then.
static void *first_event(void *p) {
  (void)p;
  pthread_setname_np("first event");
  lock(m);
  step = 1;
  waitMoved(m);
  unlock(m);
  return NULL;
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  alarm(60);                                       // a deadlock is a failure
  pthread_setname_np("main");
  m = calloc(1, sizeof *m);
  m->lock = OS_UNFAIR_LOCK_INIT;
  tex = wakeTex();
  uint8_t *area = mmap((void *)0x9000000000ull, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  assert(area == (uint8_t *)0x9000000000ull);
  fpage = area + (1 << 20);
  memcpy(area, "\x48\x8B\x01\xC3", 4);             // mov rax, [rcx]; ret
  cpu_error e;
  cpu_aot *a = cpu_aot_create(&(cpu_config){.cache_size = 8 << 20, .fault_mode = CPU_FAULT_MACH}, &e);
  assert(a && cpu_aot_fault_mode_active() == CPU_FAULT_MACH);
  cpu_aot_add_code(a, (uint64_t)area, 64, 0, NULL, 0);
  cpu_aot_set_fault_cb(a, on_fault, NULL);
  cpu_ctx *c = cpu_ctx_create(a);
  const XnWtHost host = {.sites = host_sites, .describe = host_describe};

  lock(m); unlock(m);                              // off: records nothing
  assert(xnWtStart(&host));
  for (int i = 0; i < 1000; i++) { lock(m); unlock(m); assert(copyEnter(m)); copyLeave(m); }   // nobody waits: no event
  pthread_t th;
  step = 0;
  pthread_create(&th, NULL, first_event, NULL);
  while (!step) {}
  usleep(5000);
  lock(m); woken(m); unlock(m);
  pthread_join(th, NULL);
  assert(!reads);
  for (int i = 0; i < 100; i++) xnWtEnd(xnWtBegin(XN_WT_MEM_LOCK, 0), XN_WT_MEM_LOCK, 0, NULL, false);   // brief: counted only
  xnWtMark(XN_WT_PRESENT, 0, 0, 0, 0);
  assert(reads == 1);                              // a title thread's own mark may name it
  for (int k = 0; k < CASES; k++) {
    step = 0;
    if (k < HIDDEN) {
      pthread_create(&th, NULL, holder, (void *)(intptr_t)k);
      while (!step) {}
    }
    switch (k) {
      case LOCK: lock(m); unlock(m); break;
      case GATE: assert(copyEnter(m)); copyLeave(m); break;
      case CHANGE: lock(m); waitMoved(m); unlock(m); break;
      case READER: lock(m); unlock(m); break;
      case TEX: wakeTexLock(tex); wakeTexUnlock(tex); break;
      case WINDOW: wakeTexEnter(tex); wakeTexLeave(tex); break;
      case FAULT: {
        mprotect(fpage, 16384, PROT_NONE);
        uint64_t *g = cpu_ctx_gpr(c);
        g[CPU_RCX] = (uint64_t)fpage + 8;
        g[CPU_RSP] = (uint64_t)area + (3 << 20);
        assert(!cpu_call(c, (uint64_t)area, &e));
        break;
      }
      case HIDDEN: usleep(20000); break;           // a wait that nothing marks
      case WORK: spin(20); break;
    }
    if (k < HIDDEN) pthread_join(th, NULL);
    xnWtMark(XN_WT_PRESENT, (uint64_t)k + 1, (uint32_t)k + 1, 0, 0);
  }
  assert(reads == 1);                              // none of ours read title memory
  xnWtStop();
  XnWtTotals n;
  assert(xnWtWrite(argv[1], &n));
  printf("%s wake trace in our own locks: %llu events, %llu brief\n", !n.lost && !n.dropped ? "PASS" : "FAIL", n.events, n.brief);
  return n.lost || n.dropped;
}
