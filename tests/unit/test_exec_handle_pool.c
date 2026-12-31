// The pool of handle storage (src/exec/exec.c): ids are unique and only grow; a dropped id's slot is used again after execReclaimHandle and a
// quarantine, so the slots stay bounded by the most live handles plus the quarantine. No Exec is made (execAdd only stores it in o->owner);
// test_exec_async_compute covers execFinish's call of execReclaimHandle.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/exec/exec_dev.h"
#include "mem.h"

// exec.c links against Mem; nothing here reaches it.
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) { (void)m; (void)va; (void)pages; (void)n; (void)before; return MEM_OK; }
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return MEM_NONE; }
const void *memPagePin(Mem *m, uint32_t page) { (void)m; (void)page; return NULL; }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) { (void)m; (void)queue; (void)ticket; if (barrier) *barrier = 0; return MEM_OK; }
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) { (void)hw0; return memGpuSubmit(m, queue, ticket, barrier); }
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); abort(); } } while (0)

static uint32_t rng_next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 11); }

static ExecObject mk(uint32_t h, uint32_t tag) {
  ExecObject o; memset(&o, 0, sizeof o);
  o.kind = EXEC_TEXTURE; o.format = 70 + (h & 7u); o.width = h; o.height = h ^ 0x5a5a5a5au; o.depth = tag;
  o.levels = 1; o.slices = 1; o.samples = 1; o.usage = h * 2654435761u;
  return o;
}
static int same(const ExecObject *o, uint32_t h, uint32_t tag) {
  return o && o->kind == EXEC_TEXTURE && o->width == h && o->height == (h ^ 0x5a5a5a5au) && o->depth == tag &&
         o->format == 70 + (h & 7u) && o->usage == h * 2654435761u && o->self_handle == h &&
         atomic_load_explicit(&o->alive, memory_order_acquire) == 1u && !o->head_view && !o->head_row;
}
// What execFinish does before execReclaimHandle: the drop (alive -> 0) and dev.drop's unlinks.
static void drop(ExecHandle h) {
  ExecObject *o = execObjectRaw(h);
  CHECK(o && execObject(h) == o);
  atomic_store_explicit(&o->alive, 0u, memory_order_release);
  CHECK(execObject(h) == NULL && execObjectRaw(h) == o);   // dead but not reclaimed: Raw still has the slot
  CHECK(execReclaimHandle(h) == 1);
  CHECK(execObject(h) == NULL && execObjectRaw(h) == NULL);
  CHECK(execReclaimHandle(h) == 0);                        // twice: refused
}

enum { TOTAL = 1000000, LIVE_LONG = 400, LIVE_PEAK = 2000, PER_FRAME = 50 };

// Single thread: 1,000,000 handles in mixed waves (a long-lived set, transient waves to LIVE_PEAK, a tick every
// PER_FRAME handles as a frame's ended ticket). Ids are 1..TOTAL; slots stay bounded; reclaimed ids are NULL.
static void test_million_waves(void) {
  ExecPoolStats s0; execPoolStats(&s0);
  CHECK(s0.handles == 0 && s0.slots == 0);   // first test of the process: ids start at 1
  ExecHandle *live = calloc(LIVE_PEAK, sizeof *live);
  ExecHandle longl[LIVE_LONG];
  ExecHandle *recl = calloc(TOTAL, sizeof *recl);
  CHECK(live && recl);
  uint32_t nlive = 0, nlong = 0, nrecl = 0;
  uint64_t rs = 0x9e3779b97f4a7c15ull;
  uint64_t peak_slots = 0;
  ExecHandle prev = 0;
  for (uint32_t i = 0; i < TOTAL; i++) {
    ExecHandle want = prev + 1u;
    ExecObject o = mk(want, 0);
    o.self_handle = want;   // exec_metal's add() sets it after execAdd; here the expected id goes in up front
    ExecHandle h = execAdd(NULL, &o);
    CHECK(h == want && h == i + 1u);
    prev = h;
    CHECK(same(execObject(h), h, 0));
    if (nlong < LIVE_LONG && (rng_next(&rs) % 64u) == 0u) longl[nlong++] = h;
    else {
      if (nlive == LIVE_PEAK - LIVE_LONG) {   // a wave ends: drop a random half of the transients
        for (uint32_t k = 0; k < nlive;) {
          if (rng_next(&rs) & 1u) {
            CHECK(same(execObject(live[k]), live[k], 0));
            drop(live[k]); recl[nrecl++] = live[k];
            live[k] = live[--nlive];
          } else k++;
        }
      }
      live[nlive++] = h;
    }
    if ((i + 1u) % PER_FRAME == 0u) execPoolTick();
    if ((i + 1u) % 65536u == 0u) {   // every live object still holds exactly what it was given
      for (uint32_t k = 0; k < nlive; k++) CHECK(same(execObject(live[k]), live[k], 0));
      for (uint32_t k = 0; k < nlong; k++) CHECK(same(execObject(longl[k]), longl[k], 0));
      for (uint32_t k = 0; k < nrecl; k += 97u) CHECK(execObject(recl[k]) == NULL && execObjectRaw(recl[k]) == NULL);
    }
    ExecPoolStats s; execPoolStats(&s);
    if (s.slots > peak_slots) peak_slots = s.slots;
  }
  ExecPoolStats s; execPoolStats(&s);
  CHECK(execHandles() == TOTAL && s.handles == TOTAL);
  for (uint32_t k = 0; k < nrecl; k++) CHECK(execObject(recl[k]) == NULL && execObjectRaw(recl[k]) == NULL);
  for (uint32_t k = 0; k < nlive; k++) CHECK(same(execObject(live[k]), live[k], 0));
  for (uint32_t k = 0; k < nlong; k++) CHECK(same(execObject(longl[k]), longl[k], 0));
  CHECK(s.reclaimed == nrecl && s.live == nlive + nlong);
  CHECK(s.live + s.free + s.quarantined == s.slots);
  CHECK(peak_slots < 16384u);
  CHECK(s.reused > TOTAL - 16384u);
  CHECK(execObject(0) == NULL && execObjectRaw(0) == NULL && execObject(TOTAL + 1u) == NULL && execObjectRaw(1u << 28) == NULL);
  printf("PASS test_million_waves: handles=%llu slots=%llu (peak %llu) live=%llu free=%llu q=%llu reclaimed=%llu reused=%llu\n",
         (unsigned long long)s.handles, (unsigned long long)s.slots, (unsigned long long)peak_slots, (unsigned long long)s.live,
         (unsigned long long)s.free, (unsigned long long)s.quarantined, (unsigned long long)s.reclaimed, (unsigned long long)s.reused);
  // Leave nothing live for the next test's accounting.
  for (uint32_t k = 0; k < nlive; k++) drop(live[k]);
  for (uint32_t k = 0; k < nlong; k++) drop(longl[k]);
  free(live); free(recl);
}

// Quarantine: a reclaimed slot is not reused before POOL_Q_MIN (1024) later reclaims and 2 ticks.
static void test_quarantine(void) {
  ExecPoolStats a; execPoolStats(&a);
  // Drain the quarantine so the free list is used first, then watch that a fresh reclaim's slot stays out.
  for (int t = 0; t < 4; t++) execPoolTick();
  ExecObject o0 = mk(0, 9);
  ExecHandle first = execAdd(NULL, &o0);
  ExecObject *slot_first = execObjectRaw(first);
  CHECK(slot_first);
  atomic_store(&slot_first->alive, 0u);
  CHECK(execReclaimHandle(first) == 1);
  // 1000 more create+reclaim with ticks: fewer than 1024 later reclaims, so first's slot must not come back.
  for (uint32_t i = 0; i < 1000u; i++) {
    ExecObject o = mk(0, 9);
    ExecHandle h = execAdd(NULL, &o);
    ExecObject *p = execObjectRaw(h);
    CHECK(p && p != slot_first);
    atomic_store(&p->alive, 0u);
    CHECK(execReclaimHandle(h) == 1);
    execPoolTick();
  }
  ExecPoolStats b; execPoolStats(&b);
  CHECK(b.handles == a.handles + 1001u);
  printf("PASS test_quarantine: slots=%llu q=%llu\n", (unsigned long long)b.slots, (unsigned long long)b.quarantined);
}

// Threads: concurrent execAdd / execObject / execReclaimHandle on private handle sets, a ticker, and a prober that
// looks up arbitrary (possibly reclaimed or recycled) ids. Ids are unique across threads; each thread's live objects
// keep their exact fields; reclaimed ids are NULL to everyone.
enum { THREADS = 4, PER_THREAD = 60000, T_LIVE = 256 };
static _Atomic int g_stop;
static ExecHandle *g_seen[THREADS];
typedef struct { uint32_t id; } TArg;
static void *worker(void *raw) {
  uint32_t id = ((TArg *)raw)->id;
  ExecHandle live[T_LIVE]; uint32_t n = 0;
  uint64_t rs = 0x1234567ull + id * 0x9e3779b97f4a7c15ull;
  ExecHandle last = 0;
  for (uint32_t i = 0; i < PER_THREAD; i++) {
    ExecObject o = mk(0, id + 1u);
    ExecHandle h = execAdd(NULL, &o);
    CHECK(h > last); last = h;
    g_seen[id][i] = h;
    ExecObject *p = execObject(h);
    CHECK(p && p->depth == id + 1u && p->width == 0u);
    p->width = h; p->height = h ^ 0x5a5a5a5au; p->format = 70 + (h & 7u); p->usage = h * 2654435761u; p->self_handle = h;
    if (n == T_LIVE) {
      uint32_t k = rng_next(&rs) % n;
      CHECK(same(execObject(live[k]), live[k], id + 1u));
      drop(live[k]);
      live[k] = h;
    } else live[n++] = h;
    if ((i & 1023u) == 0u)
      for (uint32_t k = 0; k < n; k++) CHECK(same(execObject(live[k]), live[k], id + 1u));
  }
  for (uint32_t k = 0; k < n; k++) { CHECK(same(execObject(live[k]), live[k], id + 1u)); drop(live[k]); }
  return NULL;
}
static void *ticker(void *raw) {
  (void)raw;
  while (!atomic_load(&g_stop)) { execPoolTick(); sched_yield(); }
  return NULL;
}
static void *prober(void *raw) {
  (void)raw;
  uint64_t rs = 77, hits = 0;
  while (!atomic_load(&g_stop)) {
    uint32_t nh = execHandles();
    if (!nh) continue;
    ExecHandle h = 1u + rng_next(&rs) % nh;
    if (execObject(h)) hits++;           // alive or NULL; never a slot owned by another id
    (void)execObjectRaw(h);
    ExecPoolStats s; if ((rng_next(&rs) & 255u) == 0u) execPoolStats(&s);
  }
  return (void *)(uintptr_t)hits;
}
static void test_threads(void) {
  ExecPoolStats a; execPoolStats(&a);
  pthread_t w[THREADS], tk, pr; TArg args[THREADS];
  for (uint32_t t = 0; t < THREADS; t++) { g_seen[t] = calloc(PER_THREAD, sizeof(ExecHandle)); CHECK(g_seen[t]); }
  atomic_store(&g_stop, 0);
  CHECK(pthread_create(&tk, NULL, ticker, NULL) == 0);
  CHECK(pthread_create(&pr, NULL, prober, NULL) == 0);
  for (uint32_t t = 0; t < THREADS; t++) { args[t].id = t; CHECK(pthread_create(&w[t], NULL, worker, &args[t]) == 0); }
  for (uint32_t t = 0; t < THREADS; t++) pthread_join(w[t], NULL);
  atomic_store(&g_stop, 1);
  pthread_join(tk, NULL); pthread_join(pr, NULL);
  ExecPoolStats b; execPoolStats(&b);
  CHECK(b.handles == a.handles + (uint64_t)THREADS * PER_THREAD);
  // Every id handed out exactly once, all in (a.handles, b.handles].
  uint8_t *mark = calloc((size_t)b.handles + 1u, 1);
  CHECK(mark);
  for (uint32_t t = 0; t < THREADS; t++)
    for (uint32_t i = 0; i < PER_THREAD; i++) {
      ExecHandle h = g_seen[t][i];
      CHECK(h > a.handles && h <= b.handles && !mark[h]);
      mark[h] = 1;
      CHECK(execObject(h) == NULL && execObjectRaw(h) == NULL);   // all dropped and reclaimed
    }
  CHECK(b.reclaimed == a.reclaimed + (uint64_t)THREADS * PER_THREAD);
  CHECK(b.live == a.live);
  CHECK(b.slots < a.slots + 16384u);   // THREADS*T_LIVE live + quarantine, not THREADS*PER_THREAD
  printf("PASS test_threads: handles=%llu slots=%llu (+%llu) reclaimed=%llu q=%llu\n", (unsigned long long)b.handles,
         (unsigned long long)b.slots, (unsigned long long)(b.slots - a.slots), (unsigned long long)b.reclaimed,
         (unsigned long long)b.quarantined);
  free(mark);
  for (uint32_t t = 0; t < THREADS; t++) free(g_seen[t]);
}

int main(void) {
  test_million_waves();
  test_quarantine();
  test_threads();
  printf("PASS test_exec_handle_pool\n");
  return 0;
}
