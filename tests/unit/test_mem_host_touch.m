// mem's brackets for host access and the texture tracker, with one extent and the least of mapping tables. CPU only, no Metal device, no guest
// address space.
#include "../../src/mem/mem.m"
#include "tex.h"
#include "xn_ra.h"
#include <assert.h>

static uint64_t readback(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  Mem *m = ctx;
  for (unsigned i = 0; i < n; i++) {
    assert(jobs[i].to_title && jobs[i].va >= MEM_LO);
    assert(jobs[i].va + jobs[i].bytes <= MEM_LO + 3 * MEM_PAGE);
    memset(m->ext->base + (jobs[i].va - MEM_LO), 0x75, jobs[i].bytes);
  }
  return 1;
}

typedef struct { Mem *m; int hits[2], change; } Race;
static int changeMark(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  Race *r = ctx;
  assert(page == 0 && part < 2 && access == MEM_W);
  r->hits[part]++;
  if (part == 1 && r->change) {
    assert(memMark(r->m, &page, 1, 1, 0) == MEM_OK);
    r->change = 0;
  }
  return 2;
}

static void test_packed_rt(void) {
  TexFormat tf;
  char why[96];
  assert(texFormat(115, &tf, why) == TEX_OK && tf.bytes == 2);
  assert(texMetalBacking(tf.metal, 0) == MTLPixelFormatABGR4Unorm);
  assert(texMetalBacking(tf.metal, 1) == MTLPixelFormatRGBA8Unorm);
  for (unsigned v = 0; v < 65536; ++v) {
    float rgba[] = {((v >> 8) & 15) / 15.f, ((v >> 4) & 15) / 15.f, (v & 15) / 15.f, (v >> 12) / 15.f};
    uint32_t src[4], words[4];
    memcpy(src, rgba, sizeof src);
    assert(texClearWords(115, src, words, why) == TEX_OK && words[0] == v);
  }
}

typedef struct { Mem *m; unsigned id; } CopyWorker;

static void *copyWorker(void *ctx) {
  CopyWorker *w = ctx;
  uint64_t addr = MEM_LO + w->id * MEM_UNIT;
  uint8_t data[64], check[64];
  for (unsigned i = 0; i < 10000; i++) {
    memset(data, (int)(w->id + i), sizeof data);
    assert(memHostWrite(w->m, addr, data, sizeof data, NULL));
    assert(memTryMove(w->m, addr + 64, addr, sizeof data));
    assert(memHostRead(w->m, addr + 64, check, sizeof check, NULL));
    assert(!memcmp(data, check, sizeof data));
    int cmp_r = 99;
    assert(memTryCmp(w->m, addr, addr + 64, sizeof data, &cmp_r) && cmp_r == 0);
    assert(memTryFill(w->m, addr + 128, (uint8_t)(w->id + i + 1), sizeof data));
    assert(memTryCmp(w->m, addr, addr + 128, sizeof data, &cmp_r) && cmp_r != 0);
    assert(memHostRead(w->m, addr + 128, check, sizeof check, NULL));
    for (unsigned j = 0; j < sizeof check; ++j) assert(check[j] == (uint8_t)(w->id + i + 1));
    // Two logical pages alias the same physical bytes. No torn snapshot.
    uint64_t alias = MEM_LO + (1 + (w->id & 1)) * MEM_PAGE;
    if (i & 1) alias += MEM_UNIT - 32;
    assert(memHostWrite(w->m, alias, data, sizeof data, NULL));
    if (i & 1) {
      uint64_t other = alias + MEM_UNIT * 3;
      assert((w->id & 1) ? memTryMove(w->m, other, alias, sizeof data)
                         : memTryMove(w->m, alias, other, sizeof data));
    }
    assert(memHostRead(w->m, alias, check, sizeof check, NULL));
    for (unsigned j = 1; j < sizeof check; ++j) assert(check[j] == check[0]);
  }
  return NULL;
}

static void watchCopy(void *ctx, uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src) {
  assert(va == MEM_LO && bytes == 4 && parts == 1 && access == MEM_W && src == MEM_SRC_HOST);
  ++*(int *)ctx;
}

static void testCopies(Mem *m) {
  pthread_t threads[6];
  CopyWorker workers[6];
  m->cpu[2] = 2;
  for (unsigned i = 0; i < 6; ++i) {
    workers[i] = (CopyWorker){m, i};
    assert(!pthread_create(&threads[i], NULL, copyWorker, &workers[i]));
  }
  for (unsigned i = 0; i < 10000; ++i) {
    // Exercise table mutation and the exclusive fallback while readers admit.
    lock(m);
    assert(!(atomic_load(&m->copies) & ~(COPY_WRITER | COPY_PARKED | COPY_QUEUED)));   // no reader left; copies may wait at the gate
    m->unit[15] ^= MEM_W;
    unlock(m);
  }
  for (unsigned i = 0; i < 6; ++i) assert(!pthread_join(threads[i], NULL));
  assert(!atomic_load(&m->copies));
  m->cpu[2] = 3;
  uint32_t x = 0;
  assert(!copyTry(m, MEM_LO - 1, &x, 1, MEM_R) && !copyTry(m, MEM_HI - 1, &x, 2, MEM_R));
  m->cap_quiesce = 1;
  assert(!copyTry(m, MEM_LO, &x, sizeof x, MEM_W));
  assert(!memTryFill(m, MEM_LO, 0xAA, 64));
  assert(!memTryMove(m, MEM_LO, MEM_LO + 64, 64));
  int cmpr = 0;
  assert(memTryCmp(m, MEM_LO, MEM_LO + 64, 64, &cmpr)); // read-only: allowed during write quiesce
  m->cap_quiesce = 0;
  m->flags[0] = F_BUSY;
  assert(!copyTry(m, MEM_LO, &x, sizeof x, MEM_R));
  assert(!memTryFill(m, MEM_LO, 0xBB, 64));
  assert(!memTryCmp(m, MEM_LO, MEM_LO + 64, 64, &cmpr));
  m->flags[0] = 0;
  Bracket b = {.who = pthread_self()};
  m->brackets = &b;
  ownAdd(m, b.who);   // copies ask brackets_by[], not the list
  assert(!copyTry(m, MEM_LO, &x, sizeof x, MEM_R));
  assert(!memTryFill(m, MEM_LO, 0xCC, 64));
  assert(!memTryCmp(m, MEM_LO, MEM_LO + 64, 64, &cmpr));
  m->brackets = NULL;
  ownDrop(m, b.who);
  m->lacks[0] = MEM_W;
  assert(!memTryFill(m, MEM_LO, 0xDD, 64)); // write-tracked / guarded page must refuse memTryFill.
  assert(memTryCmp(m, MEM_LO, MEM_LO + 64, 64, &cmpr)); // read still allowed
  m->lacks[0] = MEM_R;
  assert(!copyTry(m, MEM_LO, &x, sizeof x, MEM_R));
  assert(!memTryCmp(m, MEM_LO, MEM_LO + 64, 64, &cmpr)); // read-tracked / guarded page must refuse memTryCmp.
  m->lacks[0] = 0;
  // Unaligned & edge-size checks for memTryFill / memTryCmp (0, >MEM_UNIT, page-crossing must refuse cleanly).
  assert(!memTryFill(m, MEM_LO, 0x55, 0) && !memTryFill(m, MEM_LO, 0x55, MEM_UNIT + 1));
  assert(!memTryFill(m, MEM_LO + MEM_PAGE - 8, 0x55, 16));
  assert(!memTryCmp(m, MEM_LO, MEM_LO, 0, &cmpr) && !memTryCmp(m, MEM_LO, MEM_LO, MEM_UNIT + 1, &cmpr));
  assert(!memTryCmp(m, MEM_LO + MEM_PAGE - 8, MEM_LO, 16, &cmpr));
  assert(memTryFill(m, MEM_LO + 3, 0x5A, 15) && memTryFill(m, MEM_LO + 64 + 3, 0x5A, 15));
  assert(memTryCmp(m, MEM_LO + 3, MEM_LO + 64 + 3, 15, &cmpr) && cmpr == 0);
  assert(memTryFill(m, MEM_LO + 64 + 17, 0x5B, 1));
  assert(memTryCmp(m, MEM_LO + 3, MEM_LO + 64 + 3, 15, &cmpr) && cmpr < 0);
  assert(memTryCmp(m, MEM_LO + 64 + 3, MEM_LO + 3, 15, &cmpr) && cmpr > 0);
  uint8_t watched[12] = {1};
  int hits = 0;
  m->watch = watched;
  m->watch_fn = watchCopy;
  m->watch_ctx = &hits;
  assert(copyTry(m, MEM_LO, &x, sizeof x, MEM_W));
  assert(copyTry(m, MEM_LO, &x, sizeof x, MEM_W));
  assert(hits == 1 && !watched[0]);
  m->watch = NULL;
  m->watch_fn = NULL;
  m->watch_ctx = NULL;
  memset(m->ext->base, 0, 3 * MEM_PAGE);
  puts("test_mem_host_touch: concurrent copies, moves, aliases and writer exclusion passed");
}

// A table on the heap stands in for the shared Metal buffer. A second address of a page changes the translation without a new window.
@interface TestWindowTable : NSObject {
@public
  uint64_t entries[1024];
}
@end
@implementation TestWindowTable
- (void *)contents { return entries; }
@end
static void testWindowGeneration(void) {
  Mem *m = calloc(1, sizeof *m);
  TestWindowTable *table = [TestWindowTable new];
  m->steer = (id<MTLBuffer>)table;
  m->own = 4;
  uint32_t index = slot(m, MEM_LO);
  m->window[index] = m->steer;
  table->entries[512] = 0x4000;
  uint64_t gen = memGpuWindowGeneration(m);
  assert(opened(m, MEM_LO, MEM_PAGE));
  assert(memGpuWindowGeneration(m) == gen);
  memAliasGpuBand(m, 7, 512, 1);
  assert(memGpuWindowGeneration(m) != gen);
  assert(memGpuWindowTableHost(m)[7] == (505ull << 30) + 0x4000);
  [table release];
  free(m);
}

typedef struct {
  Mem *m;
  int return_mode; // 1 = grant, 2 = by-hand
  uint32_t touches;
  uint32_t part_hits[4];
} HpCheck;

static int checkHpTouch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  HpCheck *c = ctx;
  assert(page == 0 && part < 4 && (access == MEM_W || access == MEM_R));
  uint32_t tbytes = 0;
  int allow_by_hand = 0;
  uint64_t tva = memLastTouchRange(&tbytes, &allow_by_hand);
  assert(allow_by_hand == 1);
  assert(tbytes > 0 && tbytes <= HP);
  assert(tva / HP == (tva + tbytes - 1) / HP);
  lock(c->m);
  assert(c->m->askers != NULL && c->m->askers->page == page);
  assert(c->m->askers->parts == (uint8_t)(1u << part));
  unlock(c->m);
  c->touches++;
  c->part_hits[part]++;
  return c->return_mode;
}

static void testHpChunkingNoStraddle(Mem *m) {
  uint32_t page = 0;
  uint8_t *buf = malloc(MEM_PAGE);
  uint8_t *rd = malloc(MEM_PAGE);
  assert(buf && rd);
  for (size_t i = 0; i < MEM_PAGE; i++) buf[i] = (uint8_t)((i * 37u + 11u) & 0xffu);

  // 1a. memHostWrite over parts 0 and 1 (va=+0x1000, n=0x5200), over all 4 parts (0 to 64 KiB) and over 3 parts unaligned (+0x3F00, 0x9000): every
  // memHostBegin must stay inside one 16 KiB part with allow_by_hand == 1.
  for (int mode = 1; mode <= 2; mode++) {
    HpCheck hc = {.m = m, .return_mode = mode};
    memSetTouch(m, checkHpTouch, &hc);

    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(m->ext->base, 0, MEM_PAGE);
    assert(memHostWrite(m, MEM_LO + 0x1000, buf, 0x5200, NULL));
    assert(hc.touches == 2 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1 && !hc.part_hits[2] && !hc.part_hits[3]);
    assert(!memcmp(m->ext->base + 0x1000, buf, 0x5200));

    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(&hc.touches, 0, sizeof hc.touches + sizeof hc.part_hits);
    assert(memHostRead(m, MEM_LO + 0x1000, rd, 0x5200, NULL));
    assert(hc.touches == 2 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1);
    assert(!memcmp(rd, buf, 0x5200));

    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(&hc.touches, 0, sizeof hc.touches + sizeof hc.part_hits);
    assert(memHostWrite(m, MEM_LO, buf, MEM_PAGE, NULL));
    assert(hc.touches == 4 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1 && hc.part_hits[2] == 1 && hc.part_hits[3] == 1);
    assert(!memcmp(m->ext->base, buf, MEM_PAGE));

    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(&hc.touches, 0, sizeof hc.touches + sizeof hc.part_hits);
    assert(memHostWrite(m, MEM_LO + 0x3F00, buf, 0x5000, NULL));
    assert(hc.touches == 3 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1 && hc.part_hits[2] == 1 && !hc.part_hits[3]);
    assert(!memcmp(m->ext->base + 0x3F00, buf, 0x5000));

    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(&hc.touches, 0, sizeof hc.touches + sizeof hc.part_hits);
    assert(memHostWrite(m, MEM_LO + 0x3F00, buf, 0x9000, NULL));
    assert(hc.touches == 4 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1 && hc.part_hits[2] == 1 && hc.part_hits[3] == 1);
    assert(!memcmp(m->ext->base + 0x3F00, buf, 0x9000));

    // 1b. Exact mirror of xnative_run.m fast_v_memset fallback loop clipped to HP (16 KiB).
    assert(memMark(m, &page, 1, 0xF, 0) == MEM_OK);
    memset(&hc.touches, 0, sizeof hc.touches + sizeof hc.part_hits);
    const uint64_t dst = MEM_LO + 0x1000, n = 0x5200;
    for (uint64_t at = 0, k; at < n; at += k) {
      uint64_t va = dst + at;
      uint64_t page_rem = MEM_PAGE - (va & (MEM_PAGE - 1));
      k = n - at;
      if (k > page_rem) k = page_rem;
      if (k > MEM_UNIT) k = MEM_UNIT;
      if (memTryFill(m, va, 0xCC, k)) continue;
      uint64_t part_rem = HP - (va & (HP - 1));
      uint64_t big = n - at;
      if (big > part_rem) big = part_rem;
      void *p = memHostBegin(m, va, big, MEM_W, NULL);
      assert(p != NULL);
      memset(p, 0xCC, (size_t)big);
      memHostEnd(m, va, big);
      k = big;
    }
    assert(hc.touches == 2 && hc.part_hits[0] == 1 && hc.part_hits[1] == 1 && !hc.part_hits[2] && !hc.part_hits[3]);
    for (size_t i = 0; i < 0x5200; i++) assert((uint8_t)m->ext->base[0x1000 + i] == 0xCC);
  }

  assert(memMark(m, &page, 1, 0xF, MEM_R | MEM_W) == MEM_OK);
  memSetTouch(m, NULL, NULL);
  free(rd);
  free(buf);
  puts("test_mem_host_touch: HP 16KiB chunking (zero multi-part straddles, allow_by_hand=1) passed");
}

typedef struct {
  Mem *m;
  _Atomic int stop;
  _Atomic int neg_simulate_old;   // 1 = an Asker that names one part only and keeps rounds=0
  _Atomic uint32_t touches;
  _Atomic uint32_t marks;
  _Atomic uint32_t max_rounds;
  _Atomic uint32_t seen_ov_part0; // overtaken(page=0, part=0) observed while asking part=1
  _Atomic uint32_t req_part;      // lock-step: 0=none, 1=revoke part0, 2=revoke part1
  _Atomic uint32_t req_seq;
  _Atomic uint32_t ack_seq;
  uint32_t max_touches;           // abort touch (return 0) once touches > max_touches
  uint32_t touch_us;
  uint32_t expect_mask;
} LivelockCtx;

static int livelockTouch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  LivelockCtx *c = ctx;
  assert(page == 0 && part < 4 && access == MEM_W);
  uint32_t n = atomic_fetch_add(&c->touches, 1) + 1;
  if (c->max_touches && n > c->max_touches) return 0;

  lock(c->m);
  Asker *a = c->m->askers;
  assert(a != NULL && a->page == page);
  if (atomic_load(&c->neg_simulate_old)) {
    // That Asker remembers only the current `part` and does not raise `rounds` when another part is taken away.
    a->parts = (uint8_t)(1u << part);
    a->rounds = 0;
  } else {
    assert((a->parts & c->expect_mask) == c->expect_mask);
  }
  uint32_t r = a->rounds;
  uint32_t prev_max = atomic_load(&c->max_rounds);
  if (r > prev_max) atomic_store(&c->max_rounds, r);
  if (part == 1) {
    uint32_t ov0 = overtaken(c->m, page, 1u);
    if (ov0 > 0) atomic_fetch_add(&c->seen_ov_part0, 1);
  }
  unlock(c->m);

  // Lock-step mode: ask marker thread to revoke the OTHER part while we are waiting inside this touch.
  if (atomic_load(&c->req_part) != 0) {
    uint32_t other_bit = (part == 0) ? 2u : 1u;
    atomic_store(&c->req_part, other_bit);
    uint32_t seq = atomic_fetch_add(&c->req_seq, 1) + 1;
    // Wait up to 2ms for marker to attempt memMark (if memMark backs off due to overtaken(), it won't ack until after we finish!).
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (atomic_load(&c->ack_seq) < seq) {
      if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 > 2000000ull) break;
      usleep(20);
    }
  } else if (c->touch_us) {
    usleep(c->touch_us);
  }
  return 1;
}

static void *hammerMarkWorker(void *arg) {
  LivelockCtx *c = arg;
  uint32_t page = 0;
  while (!atomic_load(&c->stop)) {
    assert(memMark(c->m, &page, 1, 1u, MEM_R) == MEM_OK);
    assert(memMark(c->m, &page, 1, 2u, MEM_R) == MEM_OK);
    if (c->expect_mask & 4u) assert(memMark(c->m, &page, 1, 4u, MEM_R) == MEM_OK);
    atomic_fetch_add(&c->marks, 1);
  }
  return NULL;
}

static void *lockstepMarkWorker(void *arg) {
  LivelockCtx *c = arg;
  uint32_t page = 0, last = 0;
  while (!atomic_load(&c->stop)) {
    uint32_t seq = atomic_load(&c->req_seq);
    if (seq == last) { usleep(10); continue; }
    last = seq;
    uint32_t bit = atomic_load(&c->req_part);
    assert(memMark(c->m, &page, 1, bit, MEM_R) == MEM_OK);
    atomic_fetch_add(&c->marks, 1);
    atomic_store(&c->ack_seq, seq);
  }
  return NULL;
}

static void testMultipartOvertakenBackoff(Mem *m) {
  uint32_t page = 0;

  // 2a. In lock step: part 0 is taken away while part 1 waits. After round 1, Asker.parts == 0x3 and rounds >= 1, so overtaken(page=0, bit 0) > 0
  // makes memMark wait longer each time until memHostBegin succeeds.
  {
    LivelockCtx c = { .m = m, .max_touches = 40, .expect_mask = 0x3 };
    atomic_store(&c.req_part, 1);
    memSetTouch(m, livelockTouch, &c);
    assert(memMark(m, &page, 1, 0x3, MEM_R) == MEM_OK);
    pthread_t th;
    assert(!pthread_create(&th, NULL, lockstepMarkWorker, &c));
    uint64_t bad = 0;
    void *p = memHostBegin(m, MEM_LO + 0x1000, 0x5200, MEM_W, &bad);
    assert(p != NULL);
    memset(p, 0xA5, 0x5200);
    memHostEnd(m, MEM_LO + 0x1000, 0x5200);
    atomic_store(&c.stop, 1);
    assert(!pthread_join(th, NULL));
    assert(atomic_load(&c.max_rounds) >= 1);
    assert(atomic_load(&c.seen_ov_part0) >= 1);
    assert(atomic_load(&c.touches) <= 32);
    for (size_t i = 0; i < 0x5200; i++) assert((uint8_t)m->ext->base[0x1000 + i] == 0xA5);
  }

  // 2b. memMark on parts 0 and 1 without pause, against askHost over 2 parts, ask() over 3 (end > mid + HP) and memPageHostBegin over several: all
  // must finish.
  {
    LivelockCtx c = { .m = m, .touch_us = 250, .expect_mask = 0x3 };
    memSetTouch(m, livelockTouch, &c);
    assert(memMark(m, &page, 1, 0x3, MEM_R) == MEM_OK);
    pthread_t th;
    assert(!pthread_create(&th, NULL, hammerMarkWorker, &c));
    while (atomic_load(&c.marks) < 2) usleep(10);
    void *p = memHostBegin(m, MEM_LO + 0x1000, 0x5200, MEM_W, NULL);
    assert(p != NULL);
    memset(p, 0x5A, 0x5200);
    memHostEnd(m, MEM_LO + 0x1000, 0x5200);
    atomic_store(&c.stop, 1);
    assert(!pthread_join(th, NULL));
    assert(atomic_load(&c.touches) < 64);

    // 3-part range via direct ask() path (end > mid + HP)
    LivelockCtx c3 = { .m = m, .touch_us = 200, .expect_mask = 0x7 };
    memSetTouch(m, livelockTouch, &c3);
    assert(memMark(m, &page, 1, 0x7, MEM_R) == MEM_OK);
    assert(!pthread_create(&th, NULL, hammerMarkWorker, &c3));
    while (atomic_load(&c3.marks) < 2) usleep(10);
    p = memHostBegin(m, MEM_LO + 0x1000, 0x9000, MEM_W, NULL);
    assert(p != NULL);
    memset(p, 0x3C, 0x9000);
    memHostEnd(m, MEM_LO + 0x1000, 0x9000);
    atomic_store(&c3.stop, 1);
    assert(!pthread_join(th, NULL));
    assert(atomic_load(&c3.touches) < 64);

    // Multi-part memPageHostBegin (Parts 0 + 1)
    LivelockCtx cp = { .m = m, .touch_us = 200, .expect_mask = 0x3 };
    memSetTouch(m, livelockTouch, &cp);
    assert(memMark(m, &page, 1, 0x3, MEM_R) == MEM_OK);
    assert(!pthread_create(&th, NULL, hammerMarkWorker, &cp));
    while (atomic_load(&cp.marks) < 2) usleep(10);
    p = memPageHostBegin(m, page, 0x1000, 0x5200);
    assert(p != NULL);
    memset(p, 0xC3, 0x5200);
    memPageHostEnd(m, page);
    atomic_store(&cp.stop, 1);
    assert(!pthread_join(th, NULL));
    assert(atomic_load(&cp.touches) < 64);
  }

  assert(memMark(m, &page, 1, 0xF, MEM_R | MEM_W) == MEM_OK);
  memSetTouch(m, NULL, NULL);
  puts("test_mem_host_touch: multi-part Asker.parts + rounds overtaken backoff passed");
}

static void testLivelockNegControl(Mem *m) {
  uint32_t page = 0;

  // A: an Asker for one part hides part 0 while part 1 waits; parts = 0x3 covers both.
  Asker a = { .next = NULL, .page = 0, .rounds = 5, .parts = 0x3 };
  lock(m);
  m->askers = &a;
  assert(overtaken(m, 0, 1u) == 5 && overtaken(m, 0, 2u) == 5 && overtaken(m, 0, 4u) == 0);
  // With one part (a.part = 1 -> mask 0x2) part 0 would not match.
  a.parts = 0x2;
  assert(overtaken(m, 0, 1u) == 0 && overtaken(m, 0, 2u) == 5);
  m->askers = NULL;
  unlock(m);

  // B: the same in lock step with rounds held at 0: overtaken() never answers, and it goes on until the limit (16 touches -> NULL).
  LivelockCtx neg = { .m = m, .max_touches = 16, .expect_mask = 0x3 };
  atomic_store(&neg.neg_simulate_old, 1);
  atomic_store(&neg.req_part, 1);
  memSetTouch(m, livelockTouch, &neg);
  assert(memMark(m, &page, 1, 0x3, MEM_R) == MEM_OK);
  pthread_t th;
  assert(!pthread_create(&th, NULL, lockstepMarkWorker, &neg));
  uint64_t bad = 0;
  void *p = memHostBegin(m, MEM_LO + 0x1000, 0x5200, MEM_W, &bad);
  atomic_store(&neg.stop, 1);
  assert(!pthread_join(th, NULL));
  assert(p == NULL);
  assert(atomic_load(&neg.touches) == 17);
  assert(atomic_load(&neg.seen_ov_part0) == 0);

  assert(memMark(m, &page, 1, 0xF, MEM_R | MEM_W) == MEM_OK);
  memSetTouch(m, NULL, NULL);
  puts("test_mem_host_touch: PASS NEG (confirmed pre-fix single-part Asker livelocks Part 0 <-> Part 1)");
}

typedef struct {
  Mem *m;
  uint32_t touches;
  uint32_t hits[12]; // page * 4 + part
  int invalidate_once;
  uint32_t inv_trigger_page, inv_trigger_part;
  uint32_t inv_target_page, inv_target_mask;
  int check_cross_asker;
} O3bTouchCtx;

static int o3bByHandTouch(void *ctx, uint32_t page, uint32_t part, uint32_t access) {
  O3bTouchCtx *c = ctx;
  assert(page < 3 && part < 4 && (access == MEM_W || access == MEM_R));
  uint32_t tbytes = 0;
  int allow_by_hand = 0;
  uint64_t tva = memLastTouchRange(&tbytes, &allow_by_hand);
  assert(allow_by_hand == 1);
  assert(tbytes > 0 && tbytes <= HP);
  assert(tva / HP == (tva + tbytes - 1) / HP);
  if (c->check_cross_asker) {
    lock(c->m);
    Asker *a = c->m->askers;
    assert(a != NULL);
    // Both page 0 part 3 (0x8) and page 1 part 0 (0x1) must be tracked on Asker.
    uint32_t saved_rounds = a->rounds;
    a->rounds = saved_rounds ? saved_rounds : 1;
    assert(overtaken(c->m, 0, 8u) >= 1 && overtaken(c->m, 1, 1u) >= 1);
    a->rounds = saved_rounds;
    unlock(c->m);
  }
  c->touches++;
  c->hits[page * 4u + part]++;
  if (c->invalidate_once && page == c->inv_trigger_page && part == c->inv_trigger_part) {
    c->invalidate_once = 0;
    uint32_t pg = c->inv_target_page;
    assert(memMark(c->m, &pg, 1, c->inv_target_mask, MEM_R) == MEM_OK);
  }
  return 2;
}

static void testO3bMultiPartAndStraddleByHand(Mem *m) {
  uint32_t pages[3] = {0, 1, 2};
  uint8_t prot_buf[3] = {0};
  DeferOp *defer_buf[3] = {0};
  uint8_t *orig_prot = m->prot;
  DeferOp **orig_defer = m->deferAt;
  m->prot = prot_buf; // memFault inspects protAt() -> m->prot[grain]
  m->deferAt = defer_buf;

  // 1. memHostBegin(..., MEM_W) by hand over more than 2 parts and a 64 KiB border: [MEM_LO + 0x3000, MEM_LO + 0x18000) covers 6 parts, page 0 (0..3)
  // and page 1 (0..1).
  {
    O3bTouchCtx c = {.m = m};
    memSetTouch(m, o3bByHandTouch, &c);
    assert(memMark(m, pages, 2, 0xF, MEM_R) == MEM_OK);
    const uint64_t va = MEM_LO + 0x3000, len = 0x15000;
    void *p = memHostBegin(m, va, len, MEM_W, NULL);
    assert(p != NULL);
    memset(p, 0x6D, (size_t)len);
    memHostEnd(m, va, len);
    assert(c.touches == 6);
    for (uint32_t k = 0; k < 6; k++) {
      assert(c.hits[k] == 1);
      assert((m->lacks[k] & MEM_W) != 0); // 0 full PTE lifts.
    }
    for (size_t i = 0; i < (size_t)len; i++) assert((uint8_t)m->ext->base[0x3000 + i] == 0x6D);
  }

  // 2. Cross-granule multi-part memHostBegin retries cleanly if page 0 part 0's rev changes while asking page 1 part 1.
  {
    O3bTouchCtx c = {
        .m = m,
        .invalidate_once = 1,
        .inv_trigger_page = 1,
        .inv_trigger_part = 1,
        .inv_target_page = 0,
        .inv_target_mask = 1u,
    };
    memSetTouch(m, o3bByHandTouch, &c);
    assert(memMark(m, pages, 2, 0xF, MEM_R) == MEM_OK);
    const uint64_t va = MEM_LO + 0x3000, len = 0x15000;
    void *p = memHostBegin(m, va, len, MEM_W, NULL);
    assert(p != NULL);
    memset(p, 0x7E, (size_t)len);
    memHostEnd(m, va, len);
    assert(c.touches == 12); // full retry after rev mismatch on page 0 part 0
    for (uint32_t k = 0; k < 6; k++) {
      assert(c.hits[k] == 2);
      assert((m->lacks[k] & MEM_W) != 0);
    }
    for (size_t i = 0; i < (size_t)len; i++) assert((uint8_t)m->ext->base[0x3000 + i] == 0x7E);
  }

  // 3. 2-part straddling faultAt (intra-granule: page 0 part 0 -> part 1).
  {
    O3bTouchCtx c = {.m = m};
    memSetTouch(m, o3bByHandTouch, &c);
    assert(memMark(m, &pages[0], 1, 0x3, MEM_R) == MEM_OK);
    const uint64_t addr = MEM_LO + HP - 8;
    MemVerdict v = memFault(m, addr, 16, MEM_W);
    assert(v.what == MEM_FAULT_BY_HAND && v.hand != NULL);
    memset(v.hand, 0x8F, 16);
    memFaultDone(m, addr, 16);
    assert(c.touches == 2 && c.hits[0] == 1 && c.hits[1] == 1);
    assert((m->lacks[0] & MEM_W) != 0 && (m->lacks[1] & MEM_W) != 0);
    for (size_t i = 0; i < 16; i++) assert((uint8_t)m->ext->base[HP - 8 + i] == 0x8F);
  }

  // 4. A faultAt over 2 parts and a 64 KiB border (page 0 part 3 -> page 1 part 0), taken away in the middle, and overtaken() across the border.
  {
    O3bTouchCtx c = {
        .m = m,
        .invalidate_once = 1,
        .inv_trigger_page = 1,
        .inv_trigger_part = 0,
        .inv_target_page = 0,
        .inv_target_mask = 8u,
        .check_cross_asker = 1,
    };
    memSetTouch(m, o3bByHandTouch, &c);
    assert(memMark(m, &pages[0], 1, 0x8, MEM_R) == MEM_OK);
    assert(memMark(m, &pages[1], 1, 0x1, MEM_R) == MEM_OK);
    const uint64_t addr = MEM_LO + MEM_PAGE - 16;
    MemVerdict v = memFault(m, addr, 32, MEM_W);
    assert(v.what == MEM_FAULT_BY_HAND && v.hand != NULL);
    memset(v.hand, 0x9A, 32);
    memFaultDone(m, addr, 32);
    assert(c.touches == 4 && c.hits[3] == 2 && c.hits[4] == 2);
    assert((m->lacks[3] & MEM_W) != 0 && (m->lacks[4] & MEM_W) != 0);
    for (size_t i = 0; i < 32; i++) assert((uint8_t)m->ext->base[MEM_PAGE - 16 + i] == 0x9A);
  }

  // 5. Tex and Mem together: texture A and another texture B, on the GPU, in the same 16 KiB part, written through memHostBegin over several parts
  // and through a memFault over 2 parts -> B is never read back.
  {
    assert(memMark(m, pages, 3, 0xF, MEM_R | MEM_W) == MEM_OK);
    Tex *tex = texCreate(m);
    // Readback fills 0x75; if B is ever exported its guest bytes become 0x75.
    texSetRun(tex, readback, m);
    texSetExplicitWrite(tex, 1);
    // format 54 = 2 bpp: 256x80 = 40 KiB (parts 0..2, ends at +8 KiB in part 2);
    //                    128x80 = 20 KiB at +44 KiB (starts at +12 KiB in part 2, disjoint from A).
    TexDesc da = {.format = 54, .dimension = 2, .width = 256, .height = 80,
                  .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
    TexDesc db = {.format = 54, .dimension = 2, .width = 128, .height = 80,
                  .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 0};
    TexId ida = 0, idb = 0;
    // writable=2: writable PrivateTwin starting Cpu -> texSync settles A to Both; B starts Gpu (writable=1).
    assert(texAdd(tex, &da, MEM_LO, 10, 0, 2, &ida) == TEX_OK);
    assert(texAdd(tex, &db, MEM_LO + 44 * 1024, 11, 0, 1, &idb) == TEX_OK);
    TexJob jbuf[16];
    (void)texSync(tex, jbuf, 16);
    texHanded(tex);
    texGpuWroteArea(tex, idb, NULL, 1, 0); // B is on the GPU in part 2 (and part 3)
    assert(m->lacks[2] == (MEM_R | MEM_W));

    // Write A across parts 0, 1, 2 (3-part memHostBegin, stopping at +36 KiB, disjoint from B at +44 KiB)
    void *hp = memHostBegin(m, MEM_LO, 36 * 1024, MEM_W, NULL);
    assert(hp != NULL);
    memset(hp, 0x33, 36 * 1024);
    memHostEnd(m, MEM_LO, 36 * 1024);
    // B must still be protected (0 readbacks) and untouched.
    assert(m->lacks[2] == (MEM_R | MEM_W));
    uint64_t tx_sl[TEX_SL_NSTATS], co_sl[TEX_SL_COH_NSTATS];
    texSharedLinStats(tex, tx_sl, co_sl);
    assert(co_sl[XN_COH_SL_NBR_PT_WRITE_SKIPPED] >= 1);

    // Sync A -> Both again, then hit part 1 -> part 2 with a 2-part straddling memFault into A.
    (void)texSync(tex, jbuf, 16);
    texHanded(tex);
    assert(m->lacks[2] == (MEM_R | MEM_W));
    MemVerdict fv = memFault(m, MEM_LO + 2 * HP - 8, 16, MEM_W);
    assert(fv.what == MEM_FAULT_BY_HAND && fv.hand != NULL);
    memset(fv.hand, 0x44, 16);
    memFaultDone(m, MEM_LO + 2 * HP - 8, 16);
    assert(m->lacks[2] == (MEM_R | MEM_W));
    texSharedLinStats(tex, tx_sl, co_sl);
    assert(co_sl[XN_COH_SL_NBR_PT_WRITE_SKIPPED] >= 2);
    // Verify B's bytes were never readback-filled (readback fills 0x75).
    assert((uint8_t)m->ext->base[44 * 1024] != 0x75);
    texDestroy(tex);
  }

  assert(memMark(m, pages, 3, 0xF, MEM_R | MEM_W) == MEM_OK);
  memSetTouch(m, NULL, NULL);
  m->prot = orig_prot;
  m->deferAt = orig_defer;
  puts("test_mem_host_touch: O3b multi-part/cross-granule askHost & 2-part straddling faultAt ByHand passed");
}

int main(int argc, char **argv) {
  int only_neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  Mem *m = calloc(1, sizeof *m);
  m->test_no_host_vm = 1;   // nothing is reserved at MEM_LO: rights go into the tables only, no mprotect
  uint32_t cpu[] = {1,2,3}, gpu[] = {1,2,3}, head[3] = {0}, rev[12] = {0};
  uint8_t taken[] = {1,1,1}, flags[3] = {0}, lacks[12] = {0}, units[48];
  memset(units, U_ON | MEM_R | MEM_W, sizeof units);
  Extent ext = {.base = calloc(3, MEM_PAGE)};
  m->ext = &ext; m->unit = units; m->cpu = cpu; m->gpu = gpu; m->head = head;
  m->rev = rev; m->taken = taken; m->flags = flags; m->lacks = lacks;

  if (only_neg) {
    testLivelockNegControl(m);
    assert(!m->brackets && !m->askers && !m->touch_busy && !ext.pins);
    free(ext.base);
    free(m);
    return 0;
  }

  testWindowGeneration();
  test_packed_rt();
  testCopies(m);
  Tex *tex = texCreate(m);
  texSetRun(tex, readback, m);
  texSetExplicitWrite(tex, 1);
  TexDesc d = {.format=54, .dimension=2, .width=256, .height=256,
               .depth=1, .levels=1, .slices=1, .samples=1, .mode=0};
  TexId id = 0;
  const uint64_t offset = 1024, start = MEM_LO + offset, end = start + 2 * MEM_PAGE;
  assert(texAdd(tex, &d, start, 1, 0, 1, &id) == TEX_OK);
  texGpuWroteArea(tex, id, NULL, 1, 0);
  uint8_t data[HP];
  memset(data, 0x42, sizeof data);
  assert(memHostWrite(m, end, data, sizeof data, NULL));
  // The bytes beside it that are on the GPU must stay protected and untouched. A real overlap must still run the conversion before it returns the
  // data.
  assert(lacks[8] == (MEM_R | MEM_W) && ext.base[end - MEM_LO - 1] == 0);
  uint8_t value = 0;
  assert(memHostRead(m, end - 1, &value, 1, NULL) && value == 0x75);
  assert(!memcmp(ext.base + (end - MEM_LO), data, sizeof data));
  texDestroy(tex);

  // memHostWrite is split at 16 KiB, so part 1 never takes part 0 away in the middle of a write.
  Race r = {.m=m, .change=1};
  memSetTouch(m, changeMark, &r);
  uint32_t page = 0;
  assert(memMark(m, &page, 1, 3, 0) == MEM_OK);
  assert(memHostWrite(m, start, data, sizeof data, NULL));
  assert(r.hits[0] == 1 && r.hits[1] == 1 && lacks[0] && lacks[1]);

  // Direct multi-part memHostBegin still retries cleanly if Part 0 is invalidated while Part 1 asks.
  r = (Race){.m=m, .change=1};
  assert(memMark(m, &page, 1, 3, 0) == MEM_OK);
  void *direct = memHostBegin(m, start, sizeof data, MEM_W, NULL);
  assert(direct != NULL);
  memcpy(direct, data, sizeof data);
  memHostEnd(m, start, sizeof data);
  assert(r.hits[0] == 2 && r.hits[1] == 2 && lacks[0] && lacks[1]);

  testHpChunkingNoStraddle(m);
  testMultipartOvertakenBackoff(m);
  testO3bMultiPartAndStraddleByHand(m);
  testLivelockNegControl(m);

  // memGpuPhysRunsSl asks memLinPagePinned for each page before runs are merged, so physical runs on both sides of a pinned page (also when
  // >XN_BD_PHYS_MAXRUN merges across it) give has_sl == 0, and a range that maps the pinned page gives 1.
  {
    Mem *msl = calloc(1, sizeof *msl);
    const uint32_t ng = 24u, nphys = 256u;
    uint32_t *gmap = calloc(ng, sizeof *gmap);
    uint32_t *lpin = calloc(nphys, sizeof *lpin);
    assert(msl && gmap && lpin);
    msl->gpu = gmap;
    msl->lin.pin = lpin;
    msl->lin.phys_pages = nphys;
    // 20 guest pages on the even physical pages 2, 4, ..., 40 (20 runs, over the limit of 16, so runs merge across 3, 5, 7, 9). Physical page 3 is
    // pinned.
    for (uint32_t i = 0; i < 20u; i++) gmap[i] = (2u * i + 2u) + 1u;
    lpin[3] = 1u; // strictly inside merged gap between phys 2 and phys 4.
    uint64_t runs[XN_BD_PHYS_MAXRUN][2];
    uint32_t nr = 0u;
    int has_sl = -1;
    assert(memGpuPhysRunsSl(msl, MEM_LO, 20ull * MEM_PAGE, runs, XN_BD_PHYS_MAXRUN, &nr, &has_sl) == XN_BD_PHYS_OK);
    assert(nr == XN_BD_PHYS_MAXRUN && has_sl == 0);
    // The merged runs do go across physical page 3, so a test on the merged runs would hit:
    int merged_covers_3 = 0;
    for (uint32_t ri = 0; ri < nr; ri++) {
      uint32_t p0 = (uint32_t)(runs[ri][0] >> XN_BD_PG_SHIFT);
      uint32_t p1 = (uint32_t)((runs[ri][1] - 1ull) >> XN_BD_PG_SHIFT);
      if (p0 <= 3u && 3u <= p1 && memGpuPhysRangeHasSharedLinear(msl, p0, p1)) merged_covers_3 = 1;
    }
    assert(merged_covers_3 == 1);
    // Guest page 19 on the pinned physical page 3 -> has_sl == 1.
    gmap[19] = 3u + 1u;
    has_sl = -1;
    assert(memGpuPhysRunsSl(msl, MEM_LO, 20ull * MEM_PAGE, runs, XN_BD_PHYS_MAXRUN, &nr, &has_sl) == XN_BD_PHYS_OK);
    assert(has_sl == 1);
    free(lpin);
    free(gmap);
    free(msl);
    puts("test_mem_host_touch: memGpuPhysRunsSl (straddled merged-gap SL=0, real SL=1) passed");
  }

  memSetTouch(m, changeMark, &r);
  assert(memMark(m, &page, 1, 3, 0) == MEM_OK);
  units[4] = U_ON | MEM_R;
  uint64_t bad = 0;
  assert(!memHostWrite(m, start, data, sizeof data, &bad) && bad == MEM_LO + HP);
  assert(!m->brackets && !m->askers && !m->touch_busy && !ext.pins);
  free(ext.base);
  free(m);
  puts("test_mem_host_touch: disjoint copy, overlapping read, re-mark, HP chunking, livelock backoff and permissions passed");
}
