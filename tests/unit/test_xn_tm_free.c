// The free driver (src/gfx/xn_tm_free.c) on the real owner (src/core_rs/texmem) with a fake game: heaps in
// plain memory, an executor that is only a counter, storage that is a flag. CPU only. `make xn_tm_free`.
#include "xn_tm_free.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gpu_abi.h"

enum { PAGE = 65536, TEX = 256, HEAPS = 100, PER_HEAP = 4096, SLOTS = HEAPS * PER_HEAP };   // a heap is two pages
#define HEAP_VA 0x8000010000ull
#define TEX_VA 0x9000000000ull
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static _Atomic int fails;
static XnTm *tm;
static XnTmFree *fr;
static uint32_t *mem;                         // all heaps, back to back
static pthread_mutex_t gfx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int gfx_held;                  // by the driver
static uint32_t nheaps, nread;                // nread: this many heaps can only be read, not pinned
static uint64_t skew;                         // added to the address of the first heap
static _Atomic int unreadable;                // reads fail
static _Atomic uint64_t queued, executed;     // the executor
static _Atomic uint64_t last_use[TEX + 1];    // position of the last work that samples it
static _Atomic int storage[TEX + 1];
static _Atomic uint32_t releases, in_batch, most_in_batch;
static void (*on_slot)(void);                 // runs once, in the first resolve of a scan

// the owner's host
static uint32_t t_page(void *c, uint64_t va) { (void)c; return (uint32_t)((va - TEX_VA) / PAGE); }
static void t_protect(void *c, const XnTmArm *a, uint32_t n) { (void)c; (void)a; (void)n; }
static void t_export(void *c, const XnTmSpan *s, uint32_t n) { (void)c; (void)s; (void)n; }
static void t_convert(void *c, const XnTmRange *r, uint32_t n, uint32_t why, void *u) {
  (void)c; (void)why; (void)u;
  for (uint32_t i = 0; i < n; i++) storage[r[i].handle] = 1;
}
static int t_release(void *c, uint32_t id, uint32_t handle) {
  (void)c; (void)id;
  CHECK(!gfx_held, "a release under the game's lock");
  CHECK(last_use[handle] <= executed, "handle %u released at %llu, used by work at %llu", handle, (unsigned long long)executed, (unsigned long long)last_use[handle]);
  storage[handle] = 0;
  releases++;
  const uint32_t b = ++in_batch;
  if (b > most_in_batch) most_in_batch = b;
  return 1;
}

// Every descriptor here names the only mip, so none of its texture's mips may ever be given up on its own.
static void t_drop(void *c, const XnTmRange *r, uint32_t n) { (void)c; CHECK(!n, "mips of handle %u dropped", r[0].handle); }

// the driver's host
static void h_lock(void *c) { (void)c; pthread_mutex_lock(&gfx); gfx_held = 1; }
static void h_unlock(void *c) { (void)c; gfx_held = 0; pthread_mutex_unlock(&gfx); }
static uint32_t h_heaps(void *c, XnTmFreeHeap *out, uint32_t cap) {
  (void)c;
  for (uint32_t i = 0; i < nheaps && i < cap; i++) out[i] = (XnTmFreeHeap){HEAP_VA + (uint64_t)i * PER_HEAP * 32 + (i ? 0 : skew), PER_HEAP * 32 - (i ? 0 : skew)};
  return nheaps;
}
static uint32_t *at_va(uint64_t va) { return mem + (va - HEAP_VA) / 4; }
static _Atomic int pins;
static const void *h_pin(void *c, uint64_t va, uint32_t bytes, uint32_t *token) {
  (void)c;
  CHECK(bytes && (va & 65535) + bytes <= 65536, "a pin over two pages");
  *token = 7;
  if ((va - HEAP_VA) / (PER_HEAP * 32) < nread) return NULL;
  pins++;
  return at_va(va);
}
static void h_unpin(void *c, uint32_t t) { (void)c; CHECK(t == 7, "token"); pins--; }
static int h_read(void *c, uint64_t va, void *dst, uint32_t n) {
  (void)c;
  if (unreadable) return 0;
  memcpy(dst, at_va(va), n);
  return 1;
}
static void h_resolve(void *c, const XnTmFreeDesc *d, uint32_t n, uint32_t *id, uint32_t *mips) {
  (void)c;
  CHECK(!gfx_held, "resolve under the lock");
  for (uint32_t i = 0; i < n; i++) { id[i] = d[i].gen == 5 ? d[i].row : 0; mips[i] = d[i].w3; }
  if (on_slot) { void (*f)(void) = on_slot; on_slot = NULL; f(); }
}
static uint64_t h_queued(void *c) { (void)c; in_batch = 0; return queued; }
static int h_executed(void *c, uint64_t at) { (void)c; return executed >= at; }
static uint32_t odds; static uint64_t odd_at[8];   // the worker writes them, the test reads them after a round
static void h_odd(void *c, uint64_t va, const uint32_t w[8]) { (void)c; if (!w) { odds = 0; return; } CHECK(!memcmp(at_va(va), w, 32), "other words than lie there"); if (odds < 8) odd_at[odds] = va; odds++; }
static _Atomic uint32_t afters;
static void h_after(void *c) { (void)c; CHECK(!gfx_held, "after under the lock"); afters++; }

// the game
static void put(uint32_t slot, uint32_t tex) {   // tex 0: a null descriptor
  uint32_t w[8] = {0};
  pthread_mutex_lock(&gfx);
  if (tex) {
    xnTmName(tm, tex, 1);
    w[0] = XN_DESC_IMAGE_W0; w[3] = 1; w[4] = tex; w[5] = 5; w[6] = ~tex; w[7] = XN_DESC_IMAGE_W7;
  }
  for (int i = 0; i < 8; i++) __atomic_store_n(&mem[slot * 8 + i], w[i], __ATOMIC_RELAXED);
  pthread_mutex_unlock(&gfx);
}
static void submit(uint32_t tex) {
  xnTmSync(tm, XN_TM_SUBMIT, 0, NULL);
  if (!tex) { queued++; return; }
  CHECK(storage[tex], "texture %u sampled without storage", tex);
  last_use[tex] = queued + 1;   // before the position moves, so a release that comes too early is seen
  queued++;
}
static uint64_t rounds(void) {
  XnTmFreeStats s;
  xnTmFreeStatsGet(fr, &s);
  return s.scans + s.incomplete + s.behind;
}
// Presents until the driver has done something: a scan, or found the executor behind.
static void round_(void) {
  const uint64_t was = rounds();
  for (int i = 0; i < XN_TM_FREE_EVERY; i++) xnTmFreePresent(fr);
  for (int i = 0; i < 20000 && rounds() == was; i++) usleep(100);
  CHECK(rounds() != was, "the driver did nothing");
}
static XnTmFreeStats stats(void) { XnTmFreeStats s; xnTmFreeStatsGet(fr, &s); return s; }

static void start(uint32_t heaps, uint32_t read_only) {
  static const XnTmHost th = {NULL, t_page, t_protect, t_export, t_convert, t_release, t_drop};
  static const XnTmFreeHost fh = {NULL, h_lock, h_unlock, h_heaps, h_pin, h_unpin, h_read, h_resolve, h_queued, h_executed, h_after, h_odd};
  memset(mem, 0, (size_t)SLOTS * 32);
  memset((void *)storage, 0, sizeof storage);
  memset((void *)last_use, 0, sizeof last_use);
  nheaps = heaps; nread = read_only; skew = 0; unreadable = 0;
  queued = executed = 0; afters = 0; releases = in_batch = most_in_batch = 0;
  tm = xnTmCreate(&th);
  for (uint32_t i = 1; i <= TEX; i++) {
    const uint64_t key[4] = {1, 2, 3, i};
    const XnTmMip m = {0, PAGE, 0, 0};
    int made = 0;
    CHECK(xnTmAdd(tm, TEX_VA + (uint64_t)i * PAGE, PAGE, key, &m, 1, i, &made, NULL) == i && made, "id");
  }
  fr = xnTmFreeStart(tm, &fh);
  CHECK(fr, "start");
}
static void stop(void) {
  xnTmFreeStop(fr);
  CHECK(!pins, "%d pages left pinned", pins);
  xnTmDestroy(tm);
}

static void t_two_scans(void) {
  start(HEAPS, 1);   // more heaps than the first list holds; the first one cannot be pinned
  put(3, 1); put(PER_HEAP - 1, 2); put(SLOTS - 1, 3); put(PER_HEAP + 2048, 4); put(9, 5);
  submit(5); executed = (uint64_t)queued;
  round_();
  CHECK(stats().scans == 1 && stats().found == 5 && stats().slots == SLOTS && stats().heaps == HEAPS, "first scan: found %llu of %llu", (unsigned long long)stats().found, (unsigned long long)stats().slots);
  put(9, 0);
  round_(); CHECK(storage[5] && !releases, "freed after one scan");
  round_(); CHECK(!storage[5] && releases == 1, "not freed after two scans");
  for (int i = 0; i < 3; i++) round_();
  for (uint32_t t = 1; t <= 4; t++) CHECK(storage[t], "texture %u is in a heap and was freed", t);
  put(9, 5); submit(5);   // it comes back
  CHECK(storage[5], "not converted again");
  XnTmStats s; xnTmStatsGet(tm, &s);
  CHECK(!s.bad_use && !s.dead_bytes, "bad_use %llu", (unsigned long long)s.bad_use);
  stop();
}

static void t_cadence(void) {
  start(1, 0);
  for (int i = 0; i < XN_TM_FREE_EVERY - 1; i++) xnTmFreePresent(fr);
  usleep(20000);
  CHECK(!rounds(), "a scan before its turn");
  xnTmFreePresent(fr);
  for (int i = 0; i < 20000 && !rounds(); i++) usleep(100);
  CHECK(stats().scans == 1, "no scan at its turn");
  stop();
}

static void t_executor_behind(void) {
  start(2, 0);
  put(0, 1); submit(1); put(0, 0);
  round_();   // first missed at position 1, which has not been executed
  CHECK(stats().scans == 1, "scan");
  for (int i = 0; i < 5; i++) round_();
  CHECK(stats().scans == 1 && stats().behind >= 5 && storage[1], "scans %llu behind %llu", (unsigned long long)stats().scans, (unsigned long long)stats().behind);
  executed = 1;
  xnTmFreePresent(fr);                       // still due: the very next present is enough
  for (int i = 0; i < 20000 && stats().scans < 2; i++) usleep(100);
  CHECK(stats().scans == 2 && !storage[1], "not freed when the executor caught up");
  stop();
}

static void t_incomplete(void) {
  start(3, 1);
  put(PER_HEAP + 1, 1); submit(1); executed = 1; put(PER_HEAP + 1, 0);
  round_();
  unreadable = 1;
  for (int i = 0; i < 4; i++) round_();
  CHECK(stats().incomplete == 4 && stats().unread == 8 && storage[1], "an incomplete scan counted: incomplete %llu unread %llu", (unsigned long long)stats().incomplete, (unsigned long long)stats().unread);
  unreadable = 0;
  round_();
  CHECK(!storage[1], "not freed after the second complete scan");
  skew = 16;
  round_();
  CHECK(afters == 2 && stats().scans == 2, "after ran %u times for %llu complete scans", afters, (unsigned long long)stats().scans);
  CHECK(stats().incomplete == 5, "a heap whose descriptors lie across pages counted as read");
  stop();
}

// While the scan is past slot 0, texture 1 moves there from a slot not read yet.
static void move_behind(void) { put(0, 1); put(PER_HEAP * 2 - 1, 0); }
static void t_moved_during_scan(void) {
  start(2, 0);
  put(1, 2); put(PER_HEAP * 2 - 1, 1); submit(1); executed = 1;
  for (int i = 0; i < 4; i++) {
    on_slot = move_behind;
    // 256 other descriptors, so that resolve runs before the second heap is read.
    for (uint32_t s = 0; s < 256; s++) put(16 + s, 2);
    round_();
    CHECK(!on_slot && storage[1], "lost a texture that moved during the scan");
    put(PER_HEAP * 2 - 1, 1); put(0, 0);
  }
  CHECK(storage[1], "freed");
  stop();
}

// Words that say image but do not fit are handed out with their place; fitting ones, null descriptors and buffers are not.
static void t_odd(void) {
  start(2, 1);   // the first heap is read through `read`, the second one pinned
  put(1, 1);
  const uint32_t w[5][8] = {{XN_DESC_IMAGE_W0, 0, 0, 9u << 28, 1, 5, ~2u, 0}, {0x1234, 0, 0, 9u << 28}, {XN_DESC_IMAGE_W0, 0, 0, 0, 0, 0, ~0u, 0}, {0x1234, 0, 64, 3u << 28}, {XN_DESC_IMAGE_W0, 0, 0, 0, 3, 0, ~3u, 0}};
  for (uint32_t h = 0; h < 2; h++) for (uint32_t i = 0; i < 5; i++) memcpy(&mem[(h * PER_HEAP + 10 + i) * 8], w[i], 32);
  round_(); round_();
  CHECK(odds == 6 && stats().found == 1, "%u odd ones, %llu found", odds, (unsigned long long)stats().found);
  for (uint32_t h = 0, k = 0; h < 2; h++) for (uint32_t i = 0; i < 5; i++) if (i < 2 || i == 4) { CHECK(odd_at[k] == HEAP_VA + (uint64_t)(h * PER_HEAP + 10 + i) * 32, "place %u", k); k++; }
  stop();
}

static void t_batches(void) {
  start(1, 0);
  for (uint32_t t = 1; t <= 200; t++) put(t, t);
  submit(1); executed = 1;
  for (uint32_t t = 1; t <= 200; t++) put(t, 0);
  round_(); round_();
  CHECK(releases == 200 && stats().looked == 200, "released %u", releases);
  stop();
}

// A game thread that names, submits and overwrites; an executor that lags; the driver in between.
static _Atomic int done;
static void *executor(void *a) {
  unsigned r = 1;
  (void)a;
  while (!done || executed < queued) {
    if (executed < queued) executed++;
    r = r * 1103515245u + 12345u;
    if (r >> 16 & 1) usleep(r >> 16 & 63);
  }
  return NULL;
}
static void t_threads(void) {
  start(4, 1);
  done = 0;
  pthread_t ex;
  pthread_create(&ex, NULL, executor, NULL);
  uint32_t in[64] = {0};
  unsigned r = 7;
#define R(n) ((r = r * 1103515245u + 12345u, r >> 16) % (n))
  for (int i = 0; i < 60000; i++) {
    const uint32_t s = R(64), t = 1 + R(TEX);
    put(s * 200, in[s] = R(3) ? t : 0);
    const uint32_t u = in[R(64)];
    submit(u);
    if (i % 4 == 0) xnTmFreePresent(fr);
    while (queued - executed > 200) sched_yield();
  }
  done = 1;
  pthread_join(ex, NULL);
  for (int i = 0; i < 4; i++) round_();
  uint32_t live = 0, held = 0;
  uint8_t seen[TEX + 1] = {0};
  for (int s = 0; s < 64; s++) if (in[s] && !seen[in[s]]) { seen[in[s]] = 1; live++; }
  for (uint32_t t = 1; t <= TEX; t++) held += (uint32_t)storage[t];
  XnTmStats s; xnTmStatsGet(tm, &s);
  CHECK(!s.bad_use, "bad_use %llu", (unsigned long long)s.bad_use);
  CHECK(held <= live, "%u copies held, %u in heaps", held, live);
  CHECK(releases > 1000 && stats().scans > 50, "too little happened: %u releases, %llu scans", releases, (unsigned long long)stats().scans);
  printf("threads: %u releases, %llu scans, %llu times behind\n", releases, (unsigned long long)stats().scans, (unsigned long long)stats().behind);
  xnTmFreeReport(fr, "test");
  stop();
}

int main(void) {
  mem = calloc(SLOTS, 32);
  if (!mem) return 1;
  t_two_scans(); t_cadence(); t_executor_behind(); t_incomplete(); t_moved_during_scan(); t_batches(); t_odd(); t_threads();
  xnTmFreePresent(NULL); xnTmFreeStop(NULL); xnTmFreeReport(NULL, "");
  free(mem);
  printf("test_xn_tm_free: %s (%d failures)\n", fails ? "FAIL" : "pass", fails);
  return fails != 0;
}
