// exec_bind_memo.h (expiry by ticket, LRU, keys, plans, the seqlock's refusals, epochs, the ring's lap, the replay log, the [BIND_MEMO] line, the
// descriptor decode cache) and exec_native_bind.c (which ranges are dirty, pins of guest pages across page borders and on every early exit, the CPU
// slot tables, which view rows a bind depends on). The memo tests run with the miss census off and on (XNATIVE_BIND_MEMO_DIAG=1). Built with the
// address and thread sanitizers; no Metal.
#define _DARWIN_C_SOURCE 1
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "exec_bind_memo.h"
#include "exec_native_bind.h"
#include "mem.h"

static uint32_t g_checks = 0u, g_fail = 0u;
#define CHECK(c, ...) do { \
  g_checks++; \
  if (!(c)) { \
    g_fail++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Mock Mem with pin accounting
enum { MOCK_PAGES = 8u };
struct Mem {
  uint8_t pages[MOCK_PAGES][MEM_PAGE];
  uint64_t win[1024];
  int32_t pins[MOCK_PAGES];       // live pins per page
  uint32_t pin_calls, unpin_calls;
  uint32_t fail_pin_page;         // memPagePin(page) returns NULL for this page (MEM_NONE: never)
};
static Mem g_mem;

uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  (void)m;
  if (va < MEM_LO) return MEM_NONE;
  uint64_t p = (va - MEM_LO) / MEM_PAGE;
  // Pages 0..5 mapped, page 6 deliberately unmapped (a hole), page 7 mapped.
  if (p >= MOCK_PAGES || p == 6u) return MEM_NONE;
  return (uint32_t)p;
}
const void *memPagePin(Mem *m, uint32_t page) {
  m->pin_calls++;
  if (page >= MOCK_PAGES || page == m->fail_pin_page) return NULL;
  m->pins[page]++;
  return m->pages[page];
}
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) {
  m->unpin_calls++;
  if (page < MOCK_PAGES) m->pins[page]--;
}
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }

static void mock_reset(void) {
  memset(&g_mem, 0, sizeof g_mem);
  for (uint32_t b = 0; b < 1024u; b++) g_mem.win[b] = 0x10000000000ull;
  g_mem.fail_pin_page = MEM_NONE;
}
static void mock_reset_counts(void) {
  memset(g_mem.pins, 0, sizeof g_mem.pins);
  g_mem.pin_calls = g_mem.unpin_calls = 0u;
}
static int pins_balanced(void) {
  for (uint32_t p = 0; p < MOCK_PAGES; p++) if (g_mem.pins[p] != 0) return 0;
  return 1;
}
static void write_guest(uint64_t va, const uint32_t *w, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    uint64_t a = va + 4ull * k;
    uint32_t p = (uint32_t)((a - MEM_LO) / MEM_PAGE);
    memcpy(&g_mem.pages[p][a & (MEM_PAGE - 1ull)], &w[k], 4u);
  }
}

static uint8_t g_up[1u << 16];
static uint32_t g_up_off = 0u;
static void *test_alloc(void *ud, uint64_t bytes, uint64_t align, uint64_t *out_gpu) {
  (void)ud;
  uint32_t off = (uint32_t)((g_up_off + align - 1u) & ~(align - 1u));
  if (off + bytes > sizeof g_up) return NULL;
  g_up_off = off + (uint32_t)bytes;
  *out_gpu = 0x5000000000ull + off;
  return g_up + off;
}

static void fill_key(MscMemoKey *k, const void *o, uint8_t stage, uint32_t kw0) {
  memset(k, 0, sizeof *k);
  k->o = o; k->abi = (const void *)0x1000; k->slots = (const void *)0x2000;
  k->view_heap = 0x8000000000ull; k->sampler_heap = 0;
  k->key32 = 0xabcd1234u; k->nuser = 8u; k->nu = 8u; k->stage = stage; k->hw = 0u; k->flags = MSC_MEMO_KF_CE;
  k->nkw = 2u; k->kw[0] = kw0; k->kw[1] = 0x40u;
}

// Forces the census gate for the tables created next (the env var is read once per process: test_diag_gate covers it).
static void diag_set(int on) { atomic_store_explicit(mscMemoDiagSlot(), on, memory_order_relaxed); }

static MscMemoEnt *store(MscMemoTab *t, const MscMemoKey *k, int *evict) {
  const uint32_t h = mscMemoKeyHash(k);
  MscMemoEnt *e = mscMemoVictim(t, k, h, evict);
  memset(e, 0, sizeof *e);
  e->key = *k;
  e->serial = t->serial;
  e->stamp = ++t->stamp;
  return e;
}

static void test_ticket_tag_and_lru(void) {
  MscMemoTab *t = mscMemoTabNew(4096u);
  CHECK(t != NULL, "tab");
  MscMemoKey k1;
  fill_key(&k1, (void *)0x10, 1u, 0x100u);
  int ev = 0;
  MscMemoEnt *e1 = store(t, &k1, &ev);
  CHECK(!ev, "first store must not evict");
  CHECK(mscMemoFind(t, &k1, mscMemoKeyHash(&k1)) == e1, "find after store");
  void *a = mscMemoArenaAlloc(t, 100u);
  CHECK(a != NULL && t->arena_off == 100u, "arena alloc");
  // Ticket-tag expiry: the next ticket sees nothing; the arena restarts; the slot is reusable without an eviction.
  mscMemoBeginTicket(t);
  CHECK(t->arena_off == 0u, "arena reset at ticket begin");
  CHECK(mscMemoFind(t, &k1, mscMemoKeyHash(&k1)) == NULL, "entry from a previous ticket must expire");
  MscMemoEnt *e1b = store(t, &k1, &ev);
  CHECK(!ev && e1b == e1, "expired way is reused without an eviction");
  CHECK(mscMemoFind(t, &k1, mscMemoKeyHash(&k1)) == e1b, "re-stored entry found");
  // Same key re-store targets the same way.
  MscMemoEnt *e1c = store(t, &k1, &ev);
  CHECK(e1c == e1b && !ev, "same-key store reuses its way");
  // LRU with MSC_MEMO_WAYS ways: k1 + WAYS-1 colliding keys fill the set without an eviction; the next colliding key evicts the least recently used
  // one.
  CHECK(MSC_MEMO_SETS == 256u && MSC_MEMO_WAYS == 4u, "A3-2 geometry 256 x 4");
  const uint32_t set = mscMemoKeyHash(&k1) & (MSC_MEMO_SETS - 1u);
  MscMemoKey ks[MSC_MEMO_WAYS];
  uint32_t found = 0u, kw = 0x200u;
  while (found < MSC_MEMO_WAYS && kw < 0x2000000u) {
    MscMemoKey kk;
    fill_key(&kk, (void *)0x10, 1u, kw++);
    if ((mscMemoKeyHash(&kk) & (MSC_MEMO_SETS - 1u)) == set) ks[found++] = kk;
  }
  CHECK(found == MSC_MEMO_WAYS, "colliding keys found (%u)", found);
  MscMemoEnt *ways[MSC_MEMO_WAYS] = {e1c};
  for (uint32_t i = 0; i + 1u < MSC_MEMO_WAYS; i++) {
    ways[i + 1u] = store(t, &ks[i], &ev);
    CHECK(!ev, "way %u free", i + 1u);
    for (uint32_t j = 0; j <= i; j++) CHECK(ways[i + 1u] != ways[j], "way %u distinct from %u", i + 1u, j);
  }
  // Touch every way but ks[0]'s (k1 and ks[1..WAYS-2] become more recent).
  (void)mscMemoFind(t, &k1, mscMemoKeyHash(&k1));
  for (uint32_t i = 1; i + 1u < MSC_MEMO_WAYS; i++) (void)mscMemoFind(t, &ks[i], mscMemoKeyHash(&ks[i]));
  MscMemoEnt *ex = store(t, &ks[MSC_MEMO_WAYS - 1u], &ev);
  CHECK(ev && ex == ways[1], "LRU evicts the least recently used way (ks[0])");
  CHECK(mscMemoFind(t, &ks[0], mscMemoKeyHash(&ks[0])) == NULL, "evicted key gone");
  CHECK(mscMemoFind(t, &k1, mscMemoKeyHash(&k1)) != NULL, "k1 survives");
  for (uint32_t i = 1; i < MSC_MEMO_WAYS; i++)
    CHECK(mscMemoFind(t, &ks[i], mscMemoKeyHash(&ks[i])) != NULL, "ks[%u] survives", i);
  // Stage separates tables.
  MscMemoKey kc = k1; kc.stage = 2u;
  CHECK(mscMemoFind(t, &kc, mscMemoKeyHash(&kc)) == NULL, "other stage misses");
  // Arena exhaustion.
  mscMemoBeginTicket(t);
  CHECK(mscMemoArenaAlloc(t, 4096u) != NULL, "arena fill");
  CHECK(mscMemoArenaAlloc(t, 1u) == NULL, "arena full -> NULL");
  mscMemoTabFree(t);
}

static void test_keys_and_plan(void) {
  MscMemoKey a, b;
  fill_key(&a, (void *)0x10, 0u, 7u);
  fill_key(&b, (void *)0x10, 0u, 7u);
  CHECK(mscMemoKeyEq(&a, &b) && mscMemoKeyHash(&a) == mscMemoKeyHash(&b), "equal keys");
  b.kw[1] ^= 1u; CHECK(!mscMemoKeyEq(&a, &b), "kw differs");
  b = a; b.nkw = 1u; CHECK(!mscMemoKeyEq(&a, &b), "nkw differs");
  b = a; b.hw = 1u; CHECK(!mscMemoKeyEq(&a, &b), "hw differs");
  b = a; b.flags |= MSC_MEMO_KF_BDC; CHECK(!mscMemoKeyEq(&a, &b), "flags differ");
  b = a; b.sampler_heap = 1u; CHECK(!mscMemoKeyEq(&a, &b), "heap differs");
  b = a; b.kw[5] = 99u; CHECK(mscMemoKeyEq(&a, &b), "words past nkw are ignored");

  const uint16_t uw[6] = {5u, 2u, 5u, 9u, 2u, 0u};
  const uint32_t fb[6] = {0u, 16u, 32u, 0u, 64u, 8u};
  const uint8_t nb[6] = {16u, 32u, 16u, 16u, 16u, 32u};
  MscBindPlan *p = mscMemoPlanBuild(uw, fb, nb, 6u);
  CHECK(p && !p->bypass && p->nkw == 4u, "plan dedup: nkw=%u", p ? p->nkw : 0u);
  CHECK(p && p->kw_uw[0] == 0u && p->kw_uw[1] == 2u && p->kw_uw[2] == 5u && p->kw_uw[3] == 9u, "plan sorted");
  for (uint32_t i = 0; p && i < 6u; i++)
    CHECK(p->kw_uw[p->ref[i].kwi] == uw[i] && p->ref[i].first_byte == fb[i] && p->ref[i].nbytes == nb[i], "ref %u", i);
  free(p);
  uint16_t many[30];
  uint32_t mfb[30];
  uint8_t mnb[30];
  for (uint32_t i = 0; i < 30u; i++) { many[i] = (uint16_t)i; mfb[i] = 0u; mnb[i] = 16u; }
  p = mscMemoPlanBuild(many, mfb, mnb, 30u);
  CHECK(p && p->bypass && p->nref == 0u, "> 24 words -> bypass plan");
  free(p);
}

// Seqlock row versions
static void test_seqlock_single(void) {
  _Atomic uint32_t rv[4];
  for (int i = 0; i < 4; i++) atomic_init(&rv[i], 0u);
  uint32_t s0 = execNbRowVerRead(&rv[1]);
  CHECK(!execNbRowVerBusy(s0), "idle version not busy");
  execNbRowVerBegin(&rv[1]);
  uint32_t sb = execNbRowVerRead(&rv[1]);
  CHECK(execNbRowVerBusy(sb), "in-progress write is busy (odd-abort)");
  MscMemoDep busy = {1u, sb};
  CHECK(!mscMemoDepsStable(&busy, 1u, rv, 4u), "busy snapshot aborts the store");
  // Nested writer (outside-lock t_row_body racing a locked publisher): still busy until both end.
  execNbRowVerBegin(&rv[1]);
  execNbRowVerEnd(&rv[1]);
  CHECK(execNbRowVerBusy(execNbRowVerRead(&rv[1])), "nested writer still busy");
  execNbRowVerEnd(&rv[1]);
  uint32_t s1 = execNbRowVerRead(&rv[1]);
  CHECK(!execNbRowVerBusy(s1) && s1 != s0, "completed writes change the version");
  // Version mismatch: snapshot then a write -> store abort and hit-time row miss.
  MscMemoDep dep = {1u, s1};
  CHECK(mscMemoDepsStable(&dep, 1u, rv, 4u), "unchanged snapshot is stable");
  CHECK(mscMemoCheckRows(&dep, 1u, rv, 4u) == MSC_MEMO_OK, "unchanged row hits");
  execNbRowVerBegin(&rv[1]); execNbRowVerEnd(&rv[1]);
  CHECK(!mscMemoDepsStable(&dep, 1u, rv, 4u), "changed version aborts the store");
  CHECK(mscMemoCheckRows(&dep, 1u, rv, 4u) == MSC_MEMO_MISS_ROW, "changed version misses (row)");
  MscMemoDep oob = {9u, 0u};
  CHECK(mscMemoCheckRows(&oob, 1u, rv, 4u) == MSC_MEMO_MISS_ROW && !mscMemoDepsStable(&oob, 1u, rv, 4u), "row out of range");
  CHECK(mscMemoCheckRows(&dep, 1u, NULL, 4u) == MSC_MEMO_MISS_ROW, "no rowVer table -> miss");
  execNbRowVerBegin(NULL); execNbRowVerEnd(NULL);   // tolerated
}

// Threaded seqlock: a writer keeps (a == b) under begin/end; every reader snapshot accepted by the store-time
// recheck must have observed a consistent pair. Data fields are relaxed atomics so TSan models the protocol.
typedef struct {
  _Atomic uint32_t ver;
  _Atomic uint64_t a, b;
  _Atomic int stop;
} SeqShared;
static void *seq_writer(void *arg) {
  SeqShared *s = (SeqShared *)arg;
  for (uint64_t i = 1; i <= 200000u; i++) {
    execNbRowVerBegin(&s->ver);
    atomic_store_explicit(&s->a, i, memory_order_relaxed);
    atomic_store_explicit(&s->b, i, memory_order_relaxed);
    execNbRowVerEnd(&s->ver);
  }
  atomic_store_explicit(&s->stop, 1, memory_order_release);
  return NULL;
}
static void test_seqlock_threaded(void) {
  SeqShared s;
  atomic_init(&s.ver, 0u); atomic_init(&s.a, 0u); atomic_init(&s.b, 0u); atomic_init(&s.stop, 0);
  pthread_t th;
  pthread_create(&th, NULL, seq_writer, &s);
  uint64_t accepted = 0u, torn_accepted = 0u, aborted = 0u;
  while (!atomic_load_explicit(&s.stop, memory_order_acquire)) {
    MscMemoDep d = {0u, execNbRowVerRead(&s.ver)};
    uint64_t a = atomic_load_explicit(&s.a, memory_order_relaxed);
    uint64_t b = atomic_load_explicit(&s.b, memory_order_relaxed);
    if (mscMemoDepsStable(&d, 1u, &s.ver, 1u)) {
      accepted++;
      if (a != b) torn_accepted++;
    } else {
      aborted++;
    }
  }
  pthread_join(th, NULL);
  CHECK(torn_accepted == 0u, "seqlock accepted %llu torn reads", (unsigned long long)torn_accepted);
  CHECK(accepted + aborted > 0u, "reader ran");
}

static void test_epochs_and_ring(void) {
  MscMemoEnt e;
  memset(&e, 0, sizeof e);
  e.ep = (MscMemoEpochs){ .win_gen = 1, .tbl_gen = 2, .nb_gen = 3, .ring_lap = 4, .samp_ep = 5, .use_ep = 6,
                          .guard_gen = 7, .pipe_ep = 8, .view_rows = 100, .samp_rows = 50 };
  MscMemoEpochs c = e.ep;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_OK, "equal epochs");
  c.ring_lap++; c.samp_ep++; c.use_ep++; c.guard_gen++;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_OK, "unflagged epochs are ignored");
  e.ep_flags = MSC_MEMO_EF_SAMP;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_SAMP, "samp");
  e.ep_flags = MSC_MEMO_EF_RING;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_RING, "ring");
  e.ep_flags = MSC_MEMO_EF_USE;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_USE, "use");
  e.ep_flags = MSC_MEMO_EF_GUARD;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_GUARD, "guard");
  e.ep_flags = 0u;
  c = e.ep; c.win_gen++; CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_WIN, "win");
  c = e.ep; c.tbl_gen++; CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_TBL, "tbl");
  c = e.ep; c.pipe_ep++; CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_KEY, "pipeline drop -> key");
  c = e.ep; c.view_rows++; CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_ROW, "view rows layout");

  // mscRingLap: allocations bump only on a wrap; an entry over a lapped ring misses.
  uint32_t cur = 0u;
  uint64_t lap = 0u;
  CHECK(mscMemoRingTake(&cur, 6u, 10u, &lap) == 0u && cur == 6u && lap == 0u, "ring take 1");
  CHECK(mscMemoRingTake(&cur, 4u, 10u, &lap) == 6u && cur == 10u && lap == 0u, "ring exact fill");
  CHECK(mscMemoRingTake(&cur, 1u, 10u, &lap) == 0u && cur == 1u && lap == 1u, "ring wrap bumps lap");
  e.ep_flags = MSC_MEMO_EF_RING; e.ep.ring_lap = 0u; c = e.ep; c.ring_lap = lap;
  CHECK(mscMemoCheckEpochs(&e, &c) == MSC_MEMO_MISS_RING, "lapped ring slice misses");
  CHECK(mscMemoRingTake(&cur, 10u, 10u, &lap) == 0u && lap == 2u, "full-size take after partial wraps");
}

static void test_nb_dirty_gen(void) {
  static ExecNbDirtyTracker dt;
  memset(&dt, 0, sizeof dt);
  const uint64_t base = MEM_LO + 0x10000ull;
  CHECK(dt.gen == 0u, "gen starts at 0");
  execNbNoteGpuWrite(&dt, base, 0u, 5u, 0u);
  CHECK(dt.gen == 0u, "zero-byte write is not recorded");
  execNbNoteGpuWrite(&dt, base, 64u, 5u, 0u);
  CHECK(dt.gen == 1u, "write bumps gen");
  CHECK(execNbRangeDirty(&dt, 4u, base + 32u, 16u), "overlap while in flight");
  CHECK(!execNbRangeDirty(&dt, 4u, base + 64u, 16u), "adjacent is clean");
  CHECK(!execNbRangeDirty(&dt, 5u, base + 32u, 16u), "retired write is clean");
  execNbNoteGpuWrite(&dt, base + 64u, 64u, 6u, 0u);   // coalesces into the first range: early-return path
  CHECK(dt.gen == 2u, "coalesced write bumps gen");
  CHECK(execNbRangeDirty(&dt, 5u, base + 100u, 4u), "coalesced tail dirty until 6 retires");
  // Wide write (> 128 pages): only the wide watermark is indexed; the exact scan still finds it.
  execNbNoteGpuWrite(&dt, MEM_LO + 0x1000000ull, 200ull * MEM_PAGE, 9u, 0u);
  CHECK(dt.gen == 3u && dt.wide_ticket == 9u, "wide write bumps gen and wide watermark");
  CHECK(execNbRangeDirty(&dt, 8u, MEM_LO + 0x1000000ull + 150ull * MEM_PAGE, 32u), "inside wide write");
  CHECK(!execNbRangeDirty(&dt, 9u, MEM_LO + 0x1000000ull + 150ull * MEM_PAGE, 32u), "wide write retired");
  // Overflow: fill every ring slot with disjoint in-flight writes, then one more.
  memset(&dt, 0, sizeof dt);
  for (uint32_t i = 0; i < EXEC_NB_DIRTY_RING; i++)
    execNbNoteGpuWrite(&dt, MEM_LO + (uint64_t)i * 4096ull, 16u, 100u, 0u);
  CHECK(dt.gen == EXEC_NB_DIRTY_RING && dt.overflow_ticket == 0u, "ring full, no overflow yet");
  execNbNoteGpuWrite(&dt, MEM_LO + 0x40000000ull, 16u, 101u, 0u);
  CHECK(dt.gen == EXEC_NB_DIRTY_RING + 1u && dt.overflow_ticket == 101u, "overflow bumps gen + overflow ticket");
  CHECK(execNbRangeDirty(&dt, 100u, MEM_HI - 0x100000ull, 16u), "overflow: everything dirty until drained");
  CHECK(!execNbRangeDirty(&dt, 101u, MEM_HI - 0x100000ull, 16u), "drained overflow is clean");
  CHECK(!execNbRangeDirty(NULL, 0u, base, 16u) && !execNbRangeDirty(&dt, 0u, base, 0u), "null tracker / empty range");

  // mscMemoNbClean: an entry's plan refs (key words -> desc VA) against the tracker.
  memset(&dt, 0, sizeof dt);
  const uint16_t uw[2] = {0u, 1u};
  const uint32_t fb[2] = {0x40u, 0x0u};
  const uint8_t nb[2] = {16u, 32u};
  MscBindPlan *p = mscMemoPlanBuild(uw, fb, nb, 2u);
  MscMemoKey k;
  memset(&k, 0, sizeof k);
  k.view_heap = (uint64_t)(uint32_t)(base >> 32) << 32;
  k.nkw = 2u; k.kw[0] = (uint32_t)base; k.kw[1] = (uint32_t)base + 0x1000u;
  CHECK(mscMemoNbClean(p, k.kw, k.view_heap, k.sampler_heap, 0u, &dt, 0u), "no writes: clean");
  execNbNoteGpuWrite(&dt, base + 0x1010u, 8u, 3u, 0u);   // inside ref 1 (32 bytes at +0x1000)
  CHECK(!mscMemoNbClean(p, k.kw, k.view_heap, k.sampler_heap, 0u, &dt, 2u), "write into a referenced descriptor: dirty");
  CHECK(mscMemoNbClean(p, k.kw, k.view_heap, k.sampler_heap, 0u, &dt, 3u), "retired: clean again");
  free(p);
}

static void test_log_roundtrip(void) {
  uint8_t buf[256];
  MscMemoLog l;
  mscMemoLogInit(&l, buf, sizeof buf);
  const uint32_t w[4] = {1u, 2u, 3u, 4u};
  const uint32_t rows[3] = {7u, 8u, 9u};
  mscMemoLogRow(&l, 42u);
  mscMemoLogBdv(&l, w, 0x123456789ull, 1, 2);
  mscMemoLogBdv(&l, NULL, 77u, 0, 0);
  mscMemoLogBdt(&l, 5u, 1, 2u);
  mscMemoLogSlw(&l, 0xdeadu);
  mscMemoLogSlv(&l, w, 99u);
  mscMemoLogStat(&l, MSC_ST_TV_HITS, 0u);   // zero delta: dropped
  mscMemoLogStat(&l, MSC_ST_FV_HITS, 3u);
  mscMemoLogUavRows(&l, rows, 3u);
  CHECK(!l.ovf, "no overflow");
  const uint8_t *p = buf, *end = buf + mscMemoLogLen(&l);
  MscMemoOp op;
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_ROW && op.u32 == 42u, "row");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_BDV && op.has_w && op.a == 1u && op.b == 2u &&
        op.u64 == 0x123456789ull && op.w[3] == 4u, "bdv w");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_BDV && !op.has_w && op.a == 0u && op.u64 == 77u, "bdv null");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_BDT && op.u32 == 5u && op.a == 1u && op.b == 2u, "bdt");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_SLW && op.u32 == 0xdeadu, "slw");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_SLV && op.has_w && op.u64 == 99u && op.w[0] == 1u, "slv");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_STAT && op.a == MSC_ST_FV_HITS && op.u32 == 3u, "stat");
  CHECK(mscMemoLogNext(&p, end, &op) && op.op == MSC_OP_UAVROWS && op.u32 == 3u, "uavrows");
  uint32_t r2;
  memcpy(&r2, op.rows + 8, 4u);
  CHECK(r2 == 9u, "uavrows payload");
  CHECK(!mscMemoLogNext(&p, end, &op), "end");
  // Truncated stream refuses; overflow is sticky.
  p = buf;
  CHECK(!mscMemoLogNext(&p, buf + 3, &op), "truncated op refused");
  mscMemoLogInit(&l, buf, 8u);
  mscMemoLogRow(&l, 1u);
  mscMemoLogBdv(&l, w, 1u, 0, 0);
  CHECK(l.ovf && mscMemoLogLen(&l) == 5u, "overflow sticky, partial op never written");
  mscMemoLogInit(&l, NULL, 0u);
  CHECK(l.ovf, "no buffer -> overflow");
}

// A hit gives the collector the CBs it resolved, exactly what a fresh bind would log.
static void test_log_vol(void) {
  uint8_t old[256], fresh[256];
  MscMemoLog l, f;
  const uint32_t w[4] = {1u, 2u, 3u, 4u}, n[4] = {5u, 6u, 7u, 8u}, z[4] = {0u, 0u, 0u, 0u}, rows[2] = {7u, 8u};
  mscMemoLogInit(&l, old, sizeof old);
  mscMemoLogBdc(&l, 3u, w, 64u);
  mscMemoLogBdc(&l, 4u, w, 64u);
  mscMemoLogBdc(&l, 5u, NULL, 64u);
  mscMemoLogBdv(&l, w, 9u, 0, 1);
  mscMemoLogUavRows(&l, rows, 2u);
  mscMemoLogInit(&f, fresh, sizeof fresh);
  mscMemoLogBdc(&f, 3u, n, 128u);
  mscMemoLogBdc(&f, 4u, z, 0u);   // a null CB now
  mscMemoLogBdc(&f, 5u, NULL, 64u);
  mscMemoLogBdv(&f, w, 9u, 0, 1);
  mscMemoLogUavRows(&f, rows, 2u);
  MscMemoVolOut vo[2];
  memset(vo, 0, sizeof vo);
  vo[0].res = 3u; vo[0].bytes = 128u; memcpy(vo[0].w, n, sizeof n);
  vo[1].res = 4u;
  const uint32_t ln = mscMemoLogLen(&l), fn = mscMemoLogLen(&f);
  CHECK(!l.ovf && !f.ovf && ln == fn, "same length");
  CHECK(mscMemoLogSame(old, ln, fresh, fn, vo, 2u), "with the resolved CBs: the fresh log");
  CHECK(!mscMemoLogSame(old, ln, fresh, fn, vo, 1u), "one of them missing: not the same");
  CHECK(!mscMemoLogSame(old, ln, fresh, fn, NULL, 0u) && mscMemoLogSame(old, ln, old, ln, NULL, 0u), "none resolved: the bytes");
  CHECK(!mscMemoLogSame(old, ln - 13u, fresh, fn, vo, 2u), "a shorter log: not the same");
  fresh[fn - 1u] ^= 1u;
  CHECK(!mscMemoLogSame(old, ln, fresh, fn, vo, 2u), "another UAV row: not the same");
  const uint8_t *p = old;
  MscMemoOp op;
  CHECK(mscMemoLogNext(&p, old + ln, &op) && op.op == MSC_OP_BDC && op.u32 == 3u && op.u64 == 64u && op.has_w && op.w[3] == 4u, "bdc");
  mscMemoOpVol(&op, vo, 2u);
  CHECK(op.u64 == 128u && op.w[0] == 5u, "bdc resolved");
}

static void test_stats_line(void) {
  diag_set(0);
  static MscMemoStats s;
  memset(&s, 0, sizeof s);
  mscMemoStatAdd(&s.lookups, 10u);
  mscMemoStatAdd(&s.hit_pure, 3u);
  mscMemoStatAdd(&s.hit_patch, 2u);
  mscMemoStatAdd(&s.miss[MSC_MEMO_MISS_KEY], 4u);
  mscMemoStatAdd(&s.miss[MSC_MEMO_MISS_ROW], 1u);
  mscMemoStatAdd(&s.byp[MSC_MEMO_BYP_CAP], 1u);
  mscMemoStatAdd(&s.hit_ns, 400u); mscMemoStatAdd(&s.hit_n, 2u);
  char line[2048];
  int n = mscMemoFormat(&s, 1, 0, 1, 0u, line, sizeof line);
  CHECK(n > 0 && (size_t)n < sizeof line, "format fits");
  CHECK(strstr(line, "[BIND_MEMO] mode=1 verify=0 vol=1 lookups=10 hit=50.0% pure=30.0% patch=20.0% hit_vol=0 "
                     "vol_slots=0 vol_abort=0 kin=0(none=0 other=0 abort=0) miss_key=40.0%(census=off) miss_ep=10.0%(") != NULL,
        "line head: %s", line);
  diag_set(1);
  (void)mscMemoFormat(&s, 1, 0, 1, 0u, line, sizeof line);
  diag_set(0);
  CHECK(strstr(line, " miss_key=40.0%(cold=0 evict=0 xticket=0 fam=0[cb=0 buf=0 view=0 samp=0 mixed=0 excl=0]) "
                     "miss_ep=10.0%(") != NULL, "census on: the full split: %s", line);
  CHECK(strstr(line, "miss_ep=10.0%(row=1 ") != NULL && strstr(line, "cap=1 ") != NULL &&
        strstr(line, "ns/bind(miss=0 hit=200 byp=0) bind_ms_pf=0.000 ") != NULL && strstr(line, "vcmp=0 vbad=not-measured") != NULL,
        "line body: %s", line);
  CHECK(mscMemoParseMode(NULL) == 1 && mscMemoParseMode("0") == 0 && mscMemoParseMode("2") == 2 &&
        mscMemoParseMode("7") == 1, "mode parse");
}

// execNbResolveEx: page-pin coalescing parity, CPU slot tables, dependency capture, early-exit unpins
typedef struct {
  ExecStream s;
  ExecBind b;
  uint32_t user[4];
  GpuViewRow vshadow[4];
  GpuSamplerRow srows[4];
} ResolveFx;

static const uint64_t kDescBase = MEM_LO + 0x10000ull;   // page 1
static void fx_init(ResolveFx *f) {
  mock_reset();
  memset(f, 0, sizeof *f);
  const uint32_t heap_hi = (uint32_t)(kDescBase >> 32), base_lo = (uint32_t)kDescBase;
  const uint32_t w_cb[4] = {0x12340000u, 0x00000080u, 0x00000400u, 0x00020000u};
  const uint32_t w_buf0[4] = {0x20000000u, (16u << 16) | 0x0080u, 256u, 0u};
  const uint32_t w_buf1[4] = {0x30000000u, (1u << 31) | 0x0080u, 128u, (2u << 28)};
  const uint32_t w_buf3[4] = {0x40001234u, 0x00000081u, 1024u, (3u << 28)};
  const uint32_t w_view[8] = {0x54230001u, 0x11111111u, 0x22222222u, 0x33333333u, 1u, 7u, ~1u, 0x77777777u};
  const uint32_t w_view2[8] = {0x54230001u, 0u, 0u, 0u, 2u, 9u, ~2u, 0u};   // ours, row 2, stale gen -> null + dep
  const uint32_t w_samp[4] = {0x5e000001u, ~0x5e000001u, 0u, 0u};
  write_guest(kDescBase + 0x00u, w_cb, 4u);
  write_guest(kDescBase + 0x40u, w_buf0, 4u);
  write_guest(kDescBase + 0x80u, w_buf1, 4u);
  write_guest(kDescBase + MEM_PAGE - 8u, w_buf3, 4u);   // straddles page 1 -> page 2
  write_guest(kDescBase + 0x100u, w_view, 8u);
  write_guest(kDescBase + 0x180u, w_view2, 8u);
  write_guest(kDescBase + 0x140u, w_samp, 4u);
  f->vshadow[1] = (GpuViewRow){ .read = 0xaaaa1111ull, .write = 0xbbbb2222ull, .word1 = 5u << 20, .generation = 7u };
  f->vshadow[2] = (GpuViewRow){ .read = 0xcafeull, .generation = 3u };
  f->srows[1] = (GpuSamplerRow){ .sampler = 0xcccc3333ull, .compare = 0xdddd4444ull, .generation = 1u };
  f->user[0] = base_lo;
  f->user[1] = base_lo + MEM_PAGE - 8u;
  f->user[2] = (uint32_t)(MEM_LO + 6ull * MEM_PAGE);   // page 6: unmapped -> zero descriptors
  f->s.upload = (const uint8_t *)f->user;
  f->s.upload_bytes = sizeof f->user;
  f->b.view_heap = (uint64_t)heap_hi << 32;
  f->b.compute.user_at = 0u;
  f->b.compute.user_words = 4u;
}

static const ExecBindSlot kSlots[9] = {
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB, .first_byte = 0x00u},
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER, .first_byte = 0x40u},
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER, .first_byte = 0x80u},
  {.user_word = 1u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER, .first_byte = 0x00u},
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_VIEW, .first_byte = 0x100u},
  {.user_word = 2u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER, .first_byte = 0x10u},  // unmapped
  {.user_word = 0u, .space = BIND_SPACE_SAMPLER, .opcode_class = BIND_OP_SAMPLER, .first_byte = 0x140u},
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_VIEW, .first_byte = 0x180u},
  {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB, .first_byte = 0x00u},
};

static ExecNbCtx fx_ctx(ResolveFx *f) {
  return (ExecNbCtx){ .mem = &g_mem, .view_shadow = f->vshadow, .view_rows = 4u, .samplers = f->srows,
                      .sampler_rows = 4u, .alloc_upload = test_alloc };
}

static uint32_t g_empty[8], g_emptyRow;
static void on_empty(uint32_t pipe, uint32_t slot, int why, const uint32_t *w) { (void)pipe; (void)slot; g_empty[why & 7]++; g_emptyRow = w[4] & 0xffffffu; }
static int g_plants;
static int plant_once(void) { return g_plants-- > 0; }
static void test_resolve_pin_coalescing(void) {
  ResolveFx f;
  fx_init(&f);
  ExecNbCtx ctx = fx_ctx(&f);
  const uint32_t n = 9u;
  NativeSlot *up_slots = NULL;
  uint64_t root = 0ull;
  uint32_t raw_v[16][4];
  uint8_t raw_ok[16];
  ctx.out_raw_v = raw_v; ctx.out_raw_ok = raw_ok; ctx.raw_v_cap = 16u;
  mock_reset_counts();
  memset(g_empty, 0, sizeof g_empty);
  g_execNbEmpty = on_empty;
  ExecBindResult r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, kSlots, n, &root, &up_slots, NULL);
  g_execNbEmpty = NULL;
  CHECK(g_empty[EXEC_NB_EMPTY_STALE] == 1u && g_emptyRow == 2u && !g_empty[EXEC_NB_EMPTY_FOREIGN] && !g_empty[EXEC_NB_EMPTY_ROW], "only the stale view is reported empty");
  CHECK(execNbEmptyWhy((const uint32_t[8]){0}, 4u) == 0 && execNbEmptyWhy((const uint32_t[8]){0x1234u}, 4u) == EXEC_NB_EMPTY_FOREIGN &&
        execNbEmptyWhy((const uint32_t[8]){0x54230001u, 0, 0, 0, 9u, 1u, ~9u, 0}, 4u) == EXEC_NB_EMPTY_FOREIGN, "zero words are the game's empty slot; other words are not");
  const uint32_t w_null[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 0, 0, ~0u, XN_DESC_IMAGE_W7}, w_failed[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, 0, 0, ~0u, XN_DESC_IMAGE_W7_FAILED};
  CHECK(execNbEmptyWhy(w_null, 4u) == 0, "a view the game made empty on purpose is not reported");
  CHECK(execNbEmptyWhy(w_failed, 4u) == EXEC_NB_EMPTY_FAILED, "a view we could not make is reported as that");
  CHECK(execNbEmptyWhy((const uint32_t[8]){XN_DESC_IMAGE_W0, 0, 0, 0, 0, 7u, ~0u, XN_DESC_IMAGE_W7}, 4u) == EXEC_NB_EMPTY_FOREIGN, "row 0 with a version is no empty view of ours");
  // The planted fault: one good view comes out empty, is reported once, and nothing else is.
  {
    ResolveFx p;
    fx_init(&p);
    ExecNbCtx pc = fx_ctx(&p);
    pc.out_raw_v = raw_v; pc.out_raw_ok = raw_ok; pc.raw_v_cap = 16u;
    NativeSlot *ps = NULL;
    uint64_t proot = 0ull;
    memset(g_empty, 0, sizeof g_empty);
    g_execNbEmpty = on_empty; g_execNbPlant = plant_once; g_plants = 1;
    CHECK(execNbResolveEx(&pc, &p.b, &p.b.compute, &p.s, kSlots, n, &proot, &ps, NULL) == EXEC_BIND_OK && ps, "planted resolve");
    g_execNbEmpty = NULL; g_execNbPlant = NULL;
    CHECK(ps && (ps[4].flags & NATIVE_SLOT_F_NULL) && !ps[4].address_or_read_id, "the planted view is really empty");
    CHECK(g_empty[EXEC_NB_EMPTY_STALE] == 2u && !g_empty[EXEC_NB_EMPTY_FOREIGN] && !g_empty[EXEC_NB_EMPTY_FAILED], "one more than without the plant");
  }
  CHECK(r == EXEC_BIND_OK && up_slots && root != 0ull, "upload-mode resolve ok");
  CHECK(pins_balanced() && g_mem.pin_calls == g_mem.unpin_calls, "pins balanced (pin=%u unpin=%u)",
        g_mem.pin_calls, g_mem.unpin_calls);
  // 9 slots, 8 mapped descriptor reads: page 1 x6 + the straddler (page 1 then page 2) + back to page 1 (2 views,
  // sampler, CB) -> page changes only 1->2->1: 3 pins (uncoalesced: 1 per read, 2 for the straddler = 10).
  CHECK(g_mem.pin_calls == 3u, "coalesced pin calls=%u (want 3)", g_mem.pin_calls);
  // Parity with the uncoalesced single-descriptor reader for every buffer / CB slot.
  for (uint32_t i = 0; i < n; i++) {
    if (kSlots[i].opcode_class != BIND_OP_CB && kSlots[i].opcode_class != BIND_OP_BUFFER) continue;
    uint32_t w[4] = {9, 9, 9, 9};
    mock_reset_counts();
    int ok = execNbReadGuestDesc(&ctx, &f.b, &f.b.compute, &f.s, kSlots[i].user_word, kSlots[i].first_byte, w, 4u);
    CHECK(ok && raw_ok[i] && memcmp(w, raw_v[i], 16u) == 0, "slot %u raw V# parity", i);
    CHECK(pins_balanced(), "single reader balanced");
  }
  CHECK(raw_v[5][0] == 0u && raw_v[5][1] == 0u && raw_v[5][2] == 0u && raw_v[5][3] == 0u, "unmapped page reads zeros");
  CHECK(up_slots[5].flags & NATIVE_SLOT_F_NULL, "unmapped descriptor -> null buffer");
  CHECK(up_slots[4].generation == 1u && up_slots[4].address_or_read_id == 0xaaaa1111ull, "view row 1");
  CHECK((up_slots[7].flags & NATIVE_SLOT_F_NULL) && up_slots[7].generation == 0u, "stale-gen view -> null");
  CHECK(up_slots[6].address_or_read_id == 0xcccc3333ull, "sampler");
  CHECK(up_slots[3].write_or_compare_id != 0ull, "upload mode: BUFFER slot names its raw V# tail");
  CHECK(up_slots[0].address_or_read_id == up_slots[8].address_or_read_id, "duplicate CB identical");
  NativeSlot ref[9];
  memcpy(ref, up_slots, sizeof ref);

  // CPU slot table: no upload, no root, identical slots except BUFFER write_or_compare_id (0).
  NativeSlot cpu[16];
  uint32_t dep_row[16], dep_ver[16];
  _Atomic uint32_t rowver[4];
  for (int i = 0; i < 4; i++) atomic_init(&rowver[i], 0u);
  execNbRowVerBegin(&rowver[2]); execNbRowVerEnd(&rowver[2]);   // row 2 version 0x100
  ExecNbCtx c2 = fx_ctx(&f);
  c2.alloc_upload = NULL;
  c2.slots_buf = cpu; c2.slots_buf_cap = 16u;
  c2.row_ver = rowver; c2.dep_row = dep_row; c2.dep_ver = dep_ver; c2.dep_cap = 16u;
  const uint32_t up_before = g_up_off;
  NativeSlot *cs = NULL;
  root = 77ull;
  mock_reset_counts();
  r = execNbResolveEx(&c2, &f.b, &f.b.compute, &f.s, kSlots, n, &root, &cs, NULL);
  CHECK(r == EXEC_BIND_OK && cs == cpu && root == 0ull && g_up_off == up_before, "cpu-slot mode: no upload, no root");
  CHECK(pins_balanced() && g_mem.pin_calls == 3u, "cpu-slot mode coalesced + balanced");
  for (uint32_t i = 0; i < n; i++) {
    NativeSlot a = ref[i], b = cpu[i];
    if (kSlots[i].opcode_class == BIND_OP_BUFFER) {
      CHECK(b.write_or_compare_id == 0ull, "cpu-slot BUFFER %u has no raw tail", i);
      a.write_or_compare_id = b.write_or_compare_id = 0ull;
    }
    CHECK(memcmp(&a, &b, sizeof a) == 0, "slot %u parity cpu vs upload", i);
  }
  // Dependency capture: VIEW slots with our magic record (row, version-before-read); everything else UINT32_MAX.
  for (uint32_t i = 0; i < n; i++) {
    if (i == 4u) CHECK(dep_row[i] == 1u && dep_ver[i] == 0u, "dep row 1");
    else if (i == 7u) CHECK(dep_row[i] == 2u && dep_ver[i] == 0x100u, "dep row 2 (stale gen still a dependency)");
    else CHECK(dep_row[i] == UINT32_MAX, "slot %u no dep", i);
  }
  // Too many slots for the CPU table: falls back to the upload ring (alloc_upload required).
  c2.slots_buf_cap = 4u;
  r = execNbResolveEx(&c2, &f.b, &f.b.compute, &f.s, kSlots, n, &root, &cs, NULL);
  CHECK(r == EXEC_BIND_FALLBACK_LEGACY, "cap exceeded without an allocator: fail closed");
  c2.alloc_upload = test_alloc;
  r = execNbResolveEx(&c2, &f.b, &f.b.compute, &f.s, kSlots, n, &root, &cs, NULL);
  CHECK(r == EXEC_BIND_OK && cs != cpu && root != 0ull, "cap exceeded: upload ring");

  // Early exits must release the coalesced pin.
  // (1) Raw non-interned sampler after several pinned reads.
  {
    ExecBindSlot bad[3] = {kSlots[0], kSlots[1], kSlots[6]};
    const uint32_t raw_s[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    write_guest(kDescBase + 0x200u, raw_s, 4u);
    bad[2].first_byte = 0x200u;
    mock_reset_counts();
    r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, bad, 3u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && cs == NULL, "raw sampler fails closed");
    CHECK(pins_balanced() && g_mem.pin_calls == 1u && g_mem.unpin_calls == 1u, "raw-sampler exit unpins (%u/%u)",
          g_mem.pin_calls, g_mem.unpin_calls);
  }
  // (2) Bad space after pinned reads.
  {
    ExecBindSlot bad[3] = {kSlots[0], kSlots[1], kSlots[1]};
    bad[2].space = 7u;
    mock_reset_counts();
    r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, bad, 3u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() && g_mem.unpin_calls == 1u, "bad-space exit unpins");
  }
  // (3) Unknown opcode class after pinned reads.
  {
    ExecBindSlot bad[2] = {kSlots[0], kSlots[1]};
    bad[1].opcode_class = 9u;
    mock_reset_counts();
    r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, bad, 2u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() && g_mem.unpin_calls == 1u, "bad-class exit unpins");
  }
  // (4) Dirty overlap on a later descriptor.
  {
    static ExecNbDirtyTracker dt;
    memset(&dt, 0, sizeof dt);
    execNbNoteGpuWrite(&dt, kDescBase + 0x80u, 16u, 10u, 0u);
    ExecNbCtx c3 = ctx;
    c3.dirty = &dt; c3.ended_ticket = 9u;
    mock_reset_counts();
    r = execNbResolveEx(&c3, &f.b, &f.b.compute, &f.s, kSlots, 4u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() && g_mem.pin_calls == 1u && g_mem.unpin_calls == 1u,
          "dirty-overlap exit unpins");
    c3.ended_ticket = 10u;
    mock_reset_counts();
    r = execNbResolveEx(&c3, &f.b, &f.b.compute, &f.s, kSlots, 4u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_OK && pins_balanced(), "retired write: ok");
  }
  // (5) Pin failure on the straddler's second page while page 1 is held.
  {
    g_mem.fail_pin_page = 2u;
    mock_reset_counts();
    r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, kSlots, 4u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && g_mem.pins[1] == 0 && g_mem.pins[2] == 0 && g_mem.unpin_calls == 1u,
          "pin failure mid-descriptor releases the held page (unpin=%u)", g_mem.unpin_calls);
    g_mem.fail_pin_page = MEM_NONE;
  }
  // (6) Out-of-window descriptor VA (refused before any pin of its own) while page 1 is held: the second slot's
  // word falls in the sampler-heap window whose high word (0xff) puts the VA past MEM_HI.
  {
    ExecBindSlot two[2] = {kSlots[0], kSlots[0]};
    two[1].user_word = 3u;
    f.user[3] = 0x00100000u;
    f.b.sampler_heap = (0xffull << 32) | 0x00100000ull;
    mock_reset_counts();
    r = execNbResolveEx(&ctx, &f.b, &f.b.compute, &f.s, two, 2u, &root, &cs, NULL);
    CHECK(r == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() && g_mem.pin_calls == 1u && g_mem.unpin_calls == 1u,
          "out-of-window exit unpins (%u/%u)", g_mem.pin_calls, g_mem.unpin_calls);
    f.b.sampler_heap = 0u;
  }
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint64_t rnd64(void) {
  uint64_t x = g_rng;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  g_rng = x;
  return x * 0x2545f4914f6cdd1dull;
}
static uint32_t rnd32(void) { return (uint32_t)(rnd64() >> 32); }

#define USE(uw_, cls_, cb_, res_, slot_, fb_, min_)                                                              \
  ((MscMemoUse){ (uint16_t)(uw_), (uint8_t)(cls_), (uint8_t)(cb_), (uint16_t)(res_), (uint16_t)(slot_),         \
                 (uint32_t)(fb_), (uint32_t)(min_) })

static MscBindPlan *plan_of(const uint16_t *uw, const uint32_t *fb, uint32_t n) {
  uint32_t f0[64];
  uint8_t nb[64];
  for (uint32_t i = 0; i < n && i < 64u; i++) {
    f0[i] = fb ? fb[i] : 0u;
    nb[i] = 16u;
  }
  return mscMemoPlanBuild(uw, f0, nb, n);
}

// (1) mscMemoPlanVol: which referenced root words are CB-only.
static void test_plan_vol_classify(void) {
  const uint16_t uw[3] = {3u, 5u, 7u};
  MscBindPlan *p = plan_of(uw, NULL, 3u);
  CHECK(p && !p->bypass && p->nkw == 3u && p->static_byp == 0xffu && p->cbn_mask == 0u, "plan");
  if (!p) return;
  {   // a CB-only word next to a buffer word and a view word
    const MscMemoUse u[3] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0x10, 64), USE(5, MSC_KWC_BUF, 0, 1, 1, 0, 0),
                             USE(7, MSC_KWC_VIEW, 0, 2, 2, 0, 0)};
    mscMemoPlanVol(p, u, 3u);
    CHECK(p->cbn_mask == 1u && p->nvcb == 1u, "CB-only word: mask=%x nvcb=%u", p->cbn_mask, p->nvcb);
    CHECK(p->kw_cls[0] == MSC_KWC_CB && p->kw_cls[1] == MSC_KWC_BUF && p->kw_cls[2] == MSC_KWC_VIEW, "kw_cls");
    CHECK(p->vcb[0].res == 0u && p->vcb[0].slot == 0u && p->vcb[0].kwi == 0u && p->vcb[0].first_byte == 0x10u &&
          p->vcb[0].min_bytes == 64u, "vcb copied from its reader");
  }
  {   // a word shared with a VIEW slot (a mixed descriptor table)
    const MscMemoUse u[2] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(3, MSC_KWC_VIEW, 0, 1, 1, 0x20, 0)};
    mscMemoPlanVol(p, u, 2u);
    CHECK(p->cbn_mask == 0u && p->nvcb == 0u && p->kw_cls[0] == (MSC_KWC_CB | MSC_KWC_VIEW), "CB + VIEW: not CB-only");
  }
  {   // a CB slot also read as RAW_SRV (a buffer-kind res entry on the same slot)
    const MscMemoUse u[2] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(3, MSC_KWC_BUF, 0, 1, 0, 0, 0)};
    mscMemoPlanVol(p, u, 2u);
    CHECK(p->cbn_mask == 0u && p->kw_cls[0] == (MSC_KWC_CB | MSC_KWC_BUF), "CB + RAW_SRV on one slot: not CB-only");
  }
  {   // a DX_SBIND_SLOT sampler entry pointing at a CB slot
    const MscMemoUse u[2] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(3, MSC_KWC_SAMP, 0, 0xffff, 0, 0, 0)};
    mscMemoPlanVol(p, u, 2u);
    CHECK(p->cbn_mask == 0u && p->kw_cls[0] == (MSC_KWC_CB | MSC_KWC_SAMP), "sampler on a CB slot: not CB-only");
  }
  {   // a heap-direct CB
    const MscMemoUse u[1] = {USE(5, MSC_KWC_CB, 1, 4, 0xfffe, 0x40, 0)};
    mscMemoPlanVol(p, u, 1u);
    CHECK(p->cbn_mask == 2u && p->nvcb == 1u && p->vcb[0].slot == 0xfffeu && p->vcb[0].res == 4u &&
          p->vcb[0].kwi == 1u && p->vcb[0].first_byte == 0x40u, "heap-direct CB");
    CHECK(p->kw_cls[0] == 0u && p->kw_cls[2] == 0u, "a re-run clears the earlier classification");
  }
  {   // a reader-less CB slot (read + checked only)
    const MscMemoUse u[1] = {USE(7, MSC_KWC_CB, 1, 0xffff, 3, 0, 0)};
    mscMemoPlanVol(p, u, 1u);
    CHECK(p->cbn_mask == 4u && p->nvcb == 1u && p->vcb[0].res == 0xffffu && p->vcb[0].slot == 3u,
          "reader-less CB slot");
  }
  {   // two CB-only words; readers kept in use order (two readers of one slot)
    const MscMemoUse u[4] = {USE(5, MSC_KWC_CB, 1, 1, 1, 0, 0), USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0),
                             USE(5, MSC_KWC_CB, 1, 2, 1, 0, 0), USE(7, MSC_KWC_BUF, 0, 3, 2, 0, 0)};
    mscMemoPlanVol(p, u, 4u);
    CHECK(p->cbn_mask == 3u && p->nvcb == 3u, "two CB-only words: mask=%x nvcb=%u", p->cbn_mask, p->nvcb);
    CHECK(p->vcb[0].res == 1u && p->vcb[0].kwi == 1u && p->vcb[1].res == 0u && p->vcb[1].kwi == 0u &&
          p->vcb[2].res == 2u && p->vcb[2].kwi == 1u, "vcb in reader order");
  }
  {   // MAX_VCB re-resolvable readers fit; one more: no CB-only words at all
    MscMemoUse u[MSC_MEMO_MAX_VCB + 1u];
    for (uint32_t i = 0; i <= MSC_MEMO_MAX_VCB; i++) u[i] = USE(3, MSC_KWC_CB, 1, i, i, 0, 0);
    mscMemoPlanVol(p, u, MSC_MEMO_MAX_VCB);
    CHECK(p->cbn_mask == 1u && p->nvcb == MSC_MEMO_MAX_VCB, "MAX_VCB readers fit");
    mscMemoPlanVol(p, u, MSC_MEMO_MAX_VCB + 1u);
    CHECK(p->cbn_mask == 0u && p->nvcb == 0u, "> MAX_VCB readers: cbn_mask 0");
  }
  {   // a reader of a word the plan does not reference: nothing normalized
    const MscMemoUse u[2] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(9, MSC_KWC_CB, 1, 1, 1, 0, 0)};
    mscMemoPlanVol(p, u, 2u);
    CHECK(p->cbn_mask == 0u && p->nvcb == 0u, "unknown word: no CB-only words");
  }
  free(p);
  uint16_t many[30];
  for (uint32_t i = 0; i < 30u; i++) many[i] = (uint16_t)i;
  p = plan_of(many, NULL, 30u);
  if (p) {
    const MscMemoUse u[1] = {USE(3, MSC_KWC_CB, 1, 0, 0, 0, 0)};
    mscMemoPlanVol(p, u, 1u);
    CHECK(p->bypass && p->cbn_mask == 0u && p->nvcb == 0u, "bypass plan: nothing normalized");
  }
  free(p);
}

// (2) Normalized keys.
static void test_norm_keys(void) {
  const uint16_t uw[3] = {2u, 4u, 6u};
  MscBindPlan *p = plan_of(uw, NULL, 3u);
  if (!p) { CHECK(0, "plan"); return; }
  const MscMemoUse u[3] = {USE(2, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(4, MSC_KWC_BUF, 0, 1, 1, 0, 0),
                           USE(6, MSC_KWC_CB, 1, 2, 2, 0, 0)};
  mscMemoPlanVol(p, u, 3u);
  CHECK(p->cbn_mask == 5u, "words 0 and 2 CB-only");
  MscMemoKey base;
  fill_key(&base, (void *)0x10, 1u, 0u);
  base.nkw = 3u;
  const uint32_t act_a[3] = {0x1000u, 0x2000u, 0x3000u}, act_b[3] = {0x1100u, 0x2000u, 0x3300u};
  const uint32_t act_c[3] = {0x1000u, 0x2001u, 0x3000u}, act_z[3] = {0u, 0x2000u, 0u};
  MscMemoKey ka = base, kb = base, kc = base, kd = base, ke = base, kf = base;
  CHECK(mscMemoKeyWords(&ka, p, act_a, 1) == 1 && (ka.flags & MSC_MEMO_KF_CBN) && ka.kw[0] == 0u &&
        ka.kw[1] == 0x2000u && ka.kw[2] == 0u, "normalized: CB-only words zeroed + KF_CBN");
  (void)mscMemoKeyWords(&kb, p, act_b, 1);
  CHECK(mscMemoKeyEq(&ka, &kb) && mscMemoKeyHash(&ka) == mscMemoKeyHash(&kb), "only CB-only words differ: one key");
  (void)mscMemoKeyWords(&kc, p, act_c, 1);
  CHECK(!mscMemoKeyEq(&ka, &kc), "a buffer word differs: different key");
  CHECK(mscMemoKeyWords(&kd, p, act_z, 0) == 0 && !(kd.flags & MSC_MEMO_KF_CBN), "vol off: not normalized");
  CHECK(memcmp(kd.kw, ka.kw, 3u * 4u) == 0 && !mscMemoKeyEq(&ka, &kd), "identical words, KF_CBN differs: unequal");
  ke.flags |= MSC_MEMO_KF_BDC;
  CHECK(mscMemoKeyWords(&ke, p, act_a, 1) == 0 && !(ke.flags & MSC_MEMO_KF_CBN) && ke.kw[0] == 0x1000u &&
        ke.kw[2] == 0x3000u, "BAR_DEFER collector: never normalized");
  kf.flags |= MSC_MEMO_KF_PACK;
  CHECK(mscMemoKeyWords(&kf, p, act_a, 1) == 0 && !(kf.flags & MSC_MEMO_KF_CBN), "pack shape: never normalized");
  {   // vol 2: dispatches too, unless the pack's contract names a buffer size
    MscMemoKey k1 = base, k2 = base;
    int row;
    k1.flags |= MSC_MEMO_KF_BDC | MSC_MEMO_KF_PACK;
    k1.pack = &row;
    k2 = k1;
    CHECK(mscMemoKeyWords(&k1, p, act_a, 2) == 1 && mscMemoKeyWords(&k2, p, act_b, 2) == 1 && mscMemoKeyEq(&k1, &k2), "vol 2: one key for a dispatch");
    k1 = base;
    k1.flags |= MSC_MEMO_KF_PACK;
    k1.pack = &row;
    p->pack_bytes = 1u;
    CHECK(mscMemoKeyWords(&k1, p, act_a, 2) == 0 && k1.kw[0] == 0x1000u, "vol 2: the contract names a buffer size: every word counts");
    k1 = base;
    CHECK(mscMemoKeyWords(&k1, p, act_a, 2) == 1, "vol 2: no pack row, no contract");
    p->pack_bytes = 0u;
  }
  {   // vol 3: which refs a kin hit looks up again, and which must hold the same bytes
    const uint16_t uw[5] = { 2u, 2u, 2u, 4u, 4u };
    const uint32_t fb[5] = { 0u, 16u, 32u, 0u, 32u };
    const uint8_t nb[5] = { 16u, 16u, 16u, 32u, 16u };
    MscBindPlan *q = mscMemoPlanBuild(uw, fb, nb, 5u);
    const MscMemoKinUse u[] = {
      { 0u, 0xffffu, MSC_KIN_CB, 0u, 0u, 0u, 0u }, { 0u, 3u, MSC_KIN_CB, 0u, 0u, 0u, 64u },
      { 1u, 1u, MSC_KIN_SLOT, 0u, 0u, 0u, 0u }, { 1u, 5u, MSC_KIN_RAW, 0u, 0u, 0u, 0u }, { 1u, 6u, 0u, 0u, 0u, 0u, 0u },   // also read some other way
      { 2u, 2u, MSC_KIN_SLOT, 0u, 0u, 0u, 0u }, { 2u, 7u, MSC_KIN_TYPED, 0u, 2u, 1u, 0u },
      { 3u, 8u, MSC_KIN_RAW, 1u, 0u, 0u, 0u } };   // 32 bytes: a texture
    CHECK(q && (mscMemoPlanKin(q, u, 8u), q->kin_ok) && q->nkin == 4u && q->nsame == 3u, "kin plan: counts");
    CHECK(!q->ref[0].same && q->ref[1].same == 1u && !q->ref[2].same && q->ref[3].same == 1u && q->ref[4].same == 1u, "kin plan: a ref nobody lists is compared");
    CHECK(q->kin[1].res == 3u && q->kin[1].min_bytes == 64u && q->kin[3].kind == MSC_KIN_TYPED && q->kin[3].dim == 2u && q->kin[3].atomic_u32 == 1u, "kin plan: ops");
    const MscMemoKinUse far = { 5u, 0u, MSC_KIN_CB, 0u, 0u, 0u, 0u };
    mscMemoPlanKin(q, &far, 1u);
    CHECK(!q->kin_ok, "kin plan: a ref out of range");
    MscMemoTab *T = mscMemoTabNew(4096u);
    static const uint32_t none = 0u;
    MscMemoKey a = { 0 }, b, c;
    a.o = q; a.nkw = 2u; a.kw[0] = 0x1000u; a.kw[1] = 0x2000u;
    b = a; b.kw[0] = 0x3000u;
    c = a; c.view_heap = 1u;
    int ev;
    MscMemoEnt *e = mscMemoVictim(T, &a, mscMemoKeyHash(&a), &ev);
    e->serial = T->serial; e->key = a; memcpy(e->kw_act, a.kw, 8u);
    mscMemoKinNote(T, e);
    CHECK(!mscMemoKinFind(T, &b), "kin: an entry without its words is none");
    e->same_w = &none;
    mscMemoKinNote(T, e);
    CHECK(mscMemoKinFind(T, &b) == e && !mscMemoKinFind(T, &c), "kin: same pipeline and heaps, other tables");
    CHECK(mscMemoKinDiff(e, b.kw) == 1u && mscMemoKinDiff(e, a.kw) == 0u, "kin: which words differ");
    const size_t at = (size_t)(e - &T->ent[0][0][0]);
    mscMemoTouch(T, e);
    CHECK(T->set[0][at / MSC_MEMO_WAYS].use[at % MSC_MEMO_WAYS] == T->stamp, "kin: a hit counts as a use");
    mscMemoBeginTicket(T);
    CHECK(!mscMemoKinFind(T, &b), "kin: only this ticket");
    mscMemoTabFree(T);
    free(q);
  }
  CHECK(mscMemoVolDiff(p, &ka, act_b, act_a) == 5u && mscMemoVolDiff(p, &ka, act_a, act_a) == 0u, "vol diff");
  const uint32_t act_d[3] = {0x1000u, 0x2000u, 0x3004u};
  CHECK(mscMemoVolDiff(p, &ka, act_d, act_a) == 4u, "vol diff: word 2 only");
  CHECK(mscMemoVolDiff(p, &kd, act_b, act_a) == 0u, "un-normalized key: no diff");
  CHECK(mscMemoKeyStableHash(&ka) == mscMemoKeyStableHash(&kc), "family = the stable key part");
  MscMemoKey kg = ka;
  kg.stage = 2u;
  CHECK(mscMemoKeyStableHash(&kg) != mscMemoKeyStableHash(&ka), "another stage: another family");
  free(p);
  p = plan_of(uw, NULL, 3u);
  if (p) {
    const MscMemoUse v[1] = {USE(2, MSC_KWC_BUF, 0, 0, 0, 0, 0)};
    mscMemoPlanVol(p, v, 1u);
    MscMemoKey kh = base;
    CHECK(mscMemoKeyWords(&kh, p, act_a, 1) == 0 && kh.kw[0] == 0x1000u && !(kh.flags & MSC_MEMO_KF_CBN),
          "no CB-only words: not normalized");
  }
  free(p);
}

// (3) The shared CB decode against the formula written out here.
static void ref_cb_decode(const uint32_t w[4], uint32_t hi0, uint32_t hi1, uint32_t pad1, const uint64_t *win,
                          uint64_t *host_out, uint32_t *lim_out, uint64_t *t_out, uint64_t *sz_out) {
  uint64_t va = ((uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32)) & ~3ull;
  uint32_t stride = (w[1] >> 16) & 0x3fffu;
  uint64_t sz = stride ? ((uint64_t)w[2] * (uint64_t)stride) : (uint64_t)w[2];
  uint32_t lim_dw = (uint32_t)((sz >> 2) < 0x40000004ull ? (sz >> 2) : 0x40000004ull);
  uint64_t t = va & 0xffffffffffull;
  uint32_t tlo = (uint32_t)t;
  int tis_samp = (hi1 != 0u) && (pad1 != 0u) && (tlo >= pad1) && ((tlo - pad1) < 0x10000u);
  uint32_t thi = tis_samp ? hi1 : hi0;
  if (((uint32_t)(t >> 30) < 4u) && (t >= 0x1000ull)) t |= ((uint64_t)thi << 32);
  uint64_t host_gpu = (t + win[(uint32_t)(t >> 30)]) & ~3ull;
  *host_out = host_gpu;
  *lim_out = lim_dw;
  *t_out = t;
  *sz_out = sz;
}

static void test_cb_decode_parity(void) {
  static uint64_t win[1024];
  for (uint32_t b = 0; b < 1024u; b++) win[b] = rnd64();
  uint32_t bad = 0u, n_samp = 0u, n_low = 0u, n_heap = 0u, n_high = 0u;
  for (uint32_t it = 0; it < 1000000u; it++) {
    uint32_t w[4] = {rnd32(), rnd32(), rnd32(), rnd32()};
    const uint32_t mode = it & 7u;
    if (mode <= 4u) w[1] &= 0xffffff00u;              // t < 4 GiB (band < 4): the heap high word applies
    if (mode == 1u) w[0] &= 0xfffu;                   // t < 0x1000: no high word
    if (mode == 5u) w[1] &= 0xc000ffffu;              // stride 0: num_records bytes
    const uint32_t hi0 = rnd32() & 0xffu;             // 40-bit guest VAs: window index (t >> 30) stays < 1024
    const uint32_t hi1 = (it & 8u) ? 0u : (rnd32() & 0xffu);
    uint32_t pad1 = rnd32();
    if (mode == 2u || mode == 3u) pad1 = (w[0] & ~3u) - (rnd32() & 0xffffu);   // low word in the sampler window
    if (mode == 4u) pad1 = 0u;
    const uint64_t vh = ((uint64_t)hi0 << 32) | rnd32(), sh = ((uint64_t)hi1 << 32) | pad1;
    uint64_t rh, rt, rs, h;
    uint32_t rl, l;
    ref_cb_decode(w, hi0, hi1, pad1, win, &rh, &rl, &rt, &rs);
    execNbCbDecode(w, vh, sh, win, &h, &l);
    const uint64_t t = execNbCbGuestVa(w, vh, sh), s = execNbCbBytes(w);
    if (h != rh || l != rl || t != rt || s != rs) {
      if (bad++ < 4u)
        fprintf(stderr, "cb decode mismatch: w=%08x %08x %08x %08x vh=%llx sh=%llx\n", w[0], w[1], w[2], w[3],
                (unsigned long long)vh, (unsigned long long)sh);
    }
    const uint64_t t40 = (((uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32)) & ~3ull) & 0xffffffffffull;
    if (t40 < 0x1000ull) {
      n_low++;
    } else if ((t40 >> 30) < 4u) {
      n_heap++;
      const uint32_t tlo = (uint32_t)t40;
      if (hi1 && pad1 && tlo >= pad1 && tlo - pad1 < 0x10000u && hi1 != hi0) n_samp++;
    } else {
      n_high++;
    }
  }
  CHECK(bad == 0u, "execNbCbDecode == old inline formula (%u mismatches / 1M)", bad);
  CHECK(n_samp > 10000u && n_low > 10000u && n_heap > 100000u && n_high > 100000u,
        "coverage samp=%u low=%u heap=%u high=%u", n_samp, n_low, n_heap, n_high);
}

// (4) mscMemoVolResolve against the mock Mem.
typedef struct {
  const ExecNbDirtyTracker *dt;
  uint64_t ended;
  uint32_t calls;
} VolRd;
static int vol_rd(void *ud, uint64_t va, uint32_t w[4]) {
  VolRd *r = (VolRd *)ud;
  r->calls++;
  return execNbReadDescChecked(&g_mem, r->dt, r->ended, va, w, 4u);
}

static void test_vol_resolve(void) {
  mock_reset();
  static ExecNbDirtyTracker dt;
  memset(&dt, 0, sizeof dt);
  const uint32_t lo = (uint32_t)kDescBase, hi0 = (uint32_t)(kDescBase >> 32);
  const uint64_t vh = (uint64_t)hi0 << 32;
  const uint32_t cb_a[4] = {0x12340000u, 0x00000080u, 0x400u, 0u};            // 1 KiB, stride 0
  const uint32_t cb_b[4] = {0x00002000u, (4u << 16) | 0x0081u, 0x100u, 0u};   // stride 4 x 256 = 1 KiB
  const uint32_t cb_r[4] = {0xdeadbeefu, 0u, 0u, 0u};                          // the reader-less slot's V#
  write_guest(kDescBase + 0x00u, cb_a, 4u);
  write_guest(kDescBase + 0x40u, cb_r, 4u);
  write_guest(kDescBase + 0x80u, cb_b, 4u);
  // Refs: slot 0 (word 0, +0x00), slot 1 (word 0, +0x40), a heap-direct entry (word 1, +0x80).
  const uint16_t puw[3] = {0u, 0u, 1u};
  const uint32_t pfb[3] = {0x00u, 0x40u, 0x80u};
  MscBindPlan *p = plan_of(puw, pfb, 3u);
  if (!p) { CHECK(0, "plan"); return; }
  const MscMemoUse u[4] = {USE(0, MSC_KWC_CB, 1, 0, 0, 0x00, 0), USE(0, MSC_KWC_CB, 1, 1, 0, 0x00, 0),
                           USE(0, MSC_KWC_CB, 1, 0xffff, 1, 0x40, 0), USE(1, MSC_KWC_CB, 1, 2, 0xfffe, 0x80, 256)};
  mscMemoPlanVol(p, u, 4u);
  CHECK(p->cbn_mask == 3u && p->nvcb == 4u, "vol plan: mask=%x nvcb=%u", p->cbn_mask, p->nvcb);
  const uint32_t act[2] = {lo, lo};
  uint64_t ha, hb, ta, tb, sz;
  uint32_t la, lb;
  ref_cb_decode(cb_a, hi0, 0u, 0u, g_mem.win, &ha, &la, &ta, &sz);
  ref_cb_decode(cb_b, hi0, 0u, 0u, g_mem.win, &hb, &lb, &tb, &sz);
  CHECK(la == 0x100u && lb == 0x100u && ha != 0u && hb != 0u, "fixture");
  VolRd rd = {&dt, 0u, 0u};
  MscMemoVolOut out[8];
  uint32_t n = 99u;
#define VR(a_, diff_) mscMemoVolResolve(p, (a_), (diff_), vh, 0u, g_mem.win, vol_rd, &rd, out, &n)
  int ok = VR(act, 3u);
  CHECK(ok && n == 3u && rd.calls == 4u, "both words: ok=%d n=%u reads=%u", ok, n, rd.calls);
  CHECK(out[0].res == 0u && out[1].res == 1u && out[0].ent.gpuVA == ha && out[0].ent.textureViewID == 0u &&
        out[0].ent.metadata == 0x400u && out[0].bytes == 0x400u && out[1].bytes == 0x400u &&
        memcmp(&out[0].ent, &out[1].ent, sizeof out[0].ent) == 0, "two readers of one slot: both patched");
  CHECK(out[2].res == 2u && out[2].ent.gpuVA == hb && out[2].ent.metadata == 0x400u && out[2].bytes == 0x400u,
        "heap-direct reader");
  rd.calls = 0u;
  ok = VR(act, 1u);
  CHECK(ok && n == 2u && rd.calls == 3u && out[0].res == 0u && out[1].res == 1u,
        "word 0 only: the reader-less slot is read, never emitted (n=%u reads=%u)", n, rd.calls);
  rd.calls = 0u;
  ok = VR(act, 2u);
  CHECK(ok && n == 1u && rd.calls == 1u && out[0].res == 2u, "diff bit clear: word 0's readers untouched");
  rd.calls = 0u;
  ok = VR(act, 0u);
  CHECK(ok && n == 0u && rd.calls == 0u, "no diff: nothing read");
  // A dirty reader-less descriptor still aborts (read + checked).
  execNbNoteGpuWrite(&dt, kDescBase + 0x40u, 16u, 10u, 0u);
  rd.ended = 9u;
  CHECK(!VR(act, 1u), "dirty reader-less slot: abort");
  CHECK(VR(act, 2u) && n == 1u, "the other word is not re-read");
  rd.ended = 10u;
  CHECK(VR(act, 1u), "retired: ok");
  // A dirty reader descriptor.
  execNbNoteGpuWrite(&dt, kDescBase + 0x84u, 4u, 20u, 0u);
  rd.ended = 19u;
  CHECK(!VR(act, 2u), "dirty CB descriptor: abort");
  rd.ended = 20u;
  CHECK(VR(act, 2u), "retired: ok");
  // min_bytes: too few bytes / exactly enough.
  const uint32_t cb_small[4] = {0x00002000u, 0x81u, 0x40u, 0u};   // 64 B
  write_guest(kDescBase + 0x80u, cb_small, 4u);
  CHECK(!VR(act, 2u), "below min_bytes: abort");
  p->vcb[3].min_bytes = 0x40u;
  CHECK(VR(act, 2u) && n == 1u && out[0].bytes == 0x40u && out[0].ent.metadata == 0x40u, "== min_bytes: ok");
  // Null CB (all-zero V#): with min_bytes aborts; else the zero-page entry.
  const uint32_t zero[4] = {0u, 0u, 0u, 0u};
  write_guest(kDescBase + 0x80u, zero, 4u);
  CHECK(!VR(act, 2u), "null CB with min_bytes: abort");
  p->vcb[3].min_bytes = 0u;
  ok = VR(act, 2u);
  CHECK(ok && n == 1u && out[0].ent.gpuVA == g_mem.win[0] && out[0].ent.textureViewID == 0u &&
        out[0].ent.metadata == 0x3fffff00ull && out[0].bytes == 0u, "null CB: {win[0], 0, 0x3fffff00}");
  const uint64_t w0 = g_mem.win[0];
  g_mem.win[0] = 0u;
  CHECK(!VR(act, 2u), "null CB without a zero page: abort (the fresh bind fails)");
  g_mem.win[0] = w0;
  // Host 0 with bytes > 0.
  write_guest(kDescBase + 0x80u, cb_b, 4u);
  const uint32_t band = (uint32_t)(tb >> 30);
  const uint64_t wb = g_mem.win[band];
  g_mem.win[band] = (uint64_t)0 - tb;
  p->vcb[3].min_bytes = 256u;
  CHECK(!VR(act, 2u), "host 0 with min_bytes: abort");
  p->vcb[3].min_bytes = 0u;
  ok = VR(act, 2u);
  CHECK(ok && n == 1u && out[0].ent.gpuVA == g_mem.win[0] && out[0].bytes == 0u, "host 0: null entry");
  g_mem.win[band] = wb;
  // An unmapped page reads as zeros: a null CB.
  const uint32_t act6[2] = {lo, (uint32_t)(MEM_LO + 6ull * MEM_PAGE)};
  ok = VR(act6, 2u);
  CHECK(ok && n == 1u && out[0].ent.gpuVA == g_mem.win[0] && out[0].ent.metadata == 0x3fffff00ull,
        "unmapped page: zeros -> null CB");
  p->vcb[3].min_bytes = 256u;
  CHECK(!VR(act6, 2u), "unmapped page with min_bytes: abort");
  // An unreadable descriptor VA (below MEM_LO with no heap high word).
  const uint32_t actu[2] = {0x2000u, lo};
  CHECK(!mscMemoVolResolve(p, actu, 1u, 0u, 0u, g_mem.win, vol_rd, &rd, out, &n), "unreadable descriptor VA: abort");
  CHECK(!mscMemoVolResolve(p, act, 3u, vh, 0u, NULL, vol_rd, &rd, out, &n), "no window table: abort");
#undef VR
  uint32_t w9[9];
  CHECK(!execNbReadDescChecked(&g_mem, NULL, 0u, kDescBase, w9, 9u) &&
        !execNbReadDescChecked(&g_mem, NULL, 0u, kDescBase, w9, 0u) &&
        !execNbReadDescChecked(NULL, NULL, 0u, kDescBase, w9, 4u), "read checked: argument checks");
  dt.overflow_ticket = 50u;
  CHECK(!execNbReadDescChecked(&g_mem, &dt, 49u, kDescBase + 0x400u, w9, 4u) &&
        execNbReadDescChecked(&g_mem, &dt, 50u, kDescBase + 0x400u, w9, 4u), "read checked: overflow");
  CHECK(pins_balanced(), "vol resolve pins balanced");
  free(p);
}

// (5) The nb skip mask, and nb_gen advancing only when diff == 0.
static void test_nb_skip_and_gen(void) {
  static ExecNbDirtyTracker dt;
  memset(&dt, 0, sizeof dt);
  const uint64_t base = MEM_LO + 0x10000ull;
  const uint16_t uw[2] = {0u, 1u};
  const uint32_t fb[2] = {0x40u, 0x0u};
  MscBindPlan *p = plan_of(uw, fb, 2u);
  if (!p) { CHECK(0, "plan"); return; }
  const uint32_t kw[2] = {(uint32_t)base, (uint32_t)base + 0x1000u};
  const uint64_t vh = (uint64_t)(uint32_t)(base >> 32) << 32;
  execNbNoteGpuWrite(&dt, base + 0x1004u, 4u, 3u, 0u);   // inside word 1's descriptor (16 bytes at +0x1000)
  CHECK(!mscMemoNbClean(p, kw, vh, 0u, 0u, &dt, 2u), "dirty without a skip");
  CHECK(mscMemoNbClean(p, kw, vh, 0u, 2u, &dt, 2u), "word 1 skipped (its CB re-resolve re-reads it)");
  CHECK(!mscMemoNbClean(p, kw, vh, 0u, 1u, &dt, 2u), "skipping word 0 does not hide word 1");
  CHECK(mscMemoNbClean(p, kw, vh, 0u, 0u, NULL, 2u), "no tracker: clean");
  static MscMemoEnt e;
  memset(&e, 0, sizeof e);
  e.plan = p;
  e.key.view_heap = vh;
  e.key.nkw = 2u;
  e.key.flags = MSC_MEMO_KF_CBN;   // normalized: key.kw are zeros
  memcpy(e.kw_act, kw, sizeof kw);
  CHECK(mscMemoNbClean(p, e.key.kw, vh, 0u, 0u, &dt, 2u), "zeroed key words name no descriptor (why kw_act)");
  const uint64_t g = dt.gen;
  CHECK(mscMemoCheckNb(&e, g, 0u, &dt, 2u) == MSC_MEMO_MISS_NB && e.ep.nb_gen == 0u, "kw_act: dirty word 1 misses");
  CHECK(mscMemoCheckNb(&e, g, 2u, &dt, 2u) == MSC_MEMO_OK && e.ep.nb_gen == 0u,
        "diff word skipped: ok, nb_gen does not advance");
  CHECK(mscMemoCheckNb(&e, g, 0u, &dt, 3u) == MSC_MEMO_OK && e.ep.nb_gen == g, "retired + diff 0: nb_gen advances");
  execNbNoteGpuWrite(&dt, base + 0x1008u, 4u, 5u, 0u);
  const uint64_t g2 = dt.gen;
  CHECK(mscMemoCheckNb(&e, g2, 2u, &dt, 4u) == MSC_MEMO_OK && e.ep.nb_gen == g, "diff hit: nb_gen stays");
  CHECK(mscMemoCheckNb(&e, g2, 0u, &dt, 4u) == MSC_MEMO_MISS_NB, "then a no-diff lookup still sees the write");
  CHECK(mscMemoCheckNb(&e, g2, 0u, &dt, 5u) == MSC_MEMO_OK && e.ep.nb_gen == g2, "retired: advances");
  CHECK(mscMemoCheckNb(&e, g2, 0u, &dt, 0u) == MSC_MEMO_OK, "unchanged gen: fast path");
  dt.overflow_ticket = 9u;
  CHECK(mscMemoCheckNb(&e, g2 + 1u, 2u, &dt, 8u) == MSC_MEMO_MISS_NB, "overflow misses even with a diff");
  free(p);
}

// (6) Ghost / family census and the report lines.
static void test_census_and_report(void) {
  diag_set(1);
  MscMemoTab *t = mscMemoTabNew(4096u);
  const uint16_t uw[2] = {2u, 4u};
  MscBindPlan *p = plan_of(uw, NULL, 2u);
  if (!t || !p) { CHECK(0, "tab/plan"); mscMemoTabFree(t); free(p); return; }
  CHECK(t->diag != NULL, "census on: tables allocated");
  const MscMemoUse u[2] = {USE(2, MSC_KWC_CB, 1, 0, 0, 0, 0), USE(4, MSC_KWC_BUF, 0, 1, 1, 0, 0)};
  mscMemoPlanVol(p, u, 2u);
  MscMemoKey k1, k2, k3, k4, k5;
  fill_key(&k1, (void *)0x10, 1u, 0x100u);
  k1.kw[1] = 0x200u;
  k2 = k1; k2.kw[0] = 0x111u;
  k3 = k1; k3.kw[1] = 0x222u;
  k4 = k1; k4.kw[0] = 0x111u; k4.kw[1] = 0x222u;
  fill_key(&k5, (void *)0x20, 1u, 0x100u);
  MscMemoCensus c;
#define CLS(k_) mscMemoCensusClassify(t, &(k_), mscMemoKeyHash(&(k_)), p, &c)
  CLS(k1);
  CHECK(c.kind == MSC_MEMO_CEN_COLD, "first sight: cold");
  int ev = 0;
  MscMemoEnt *e1 = store(t, &k1, &ev);
  mscMemoFamNote(t, e1);
  CLS(k2);
  CHECK(c.kind == MSC_MEMO_CEN_FAM && c.diff == 1u && c.cls == MSC_KWC_CB && c.fam == MSC_MEMO_FAM_CB && c.old == e1,
        "fam[cb] (kind=%u diff=%x)", c.kind, c.diff);
  CHECK(!mscMemoCensusExcl(&c, &k2, p), "excl: only for binds excluded from normalization");
  CLS(k3);
  CHECK(c.kind == MSC_MEMO_CEN_FAM && c.diff == 2u && c.fam == MSC_MEMO_FAM_BUF, "fam[buf]");
  CLS(k4);
  CHECK(c.kind == MSC_MEMO_CEN_FAM && c.diff == 3u && c.cls == (MSC_KWC_CB | MSC_KWC_BUF) &&
        c.fam == MSC_MEMO_FAM_MIXED, "fam[mixed]");
  CHECK(mscMemoFamClass(MSC_KWC_VIEW) == MSC_MEMO_FAM_VIEW && mscMemoFamClass(MSC_KWC_SAMP) == MSC_MEMO_FAM_SAMP &&
        mscMemoFamClass(0u) == MSC_MEMO_FAM_MIXED, "fam classes");
  CLS(k5);
  CHECK(c.kind == MSC_MEMO_CEN_COLD, "another family: cold");
  {   // A BAR_DEFER family: a CB-only difference is what normalization would have hit (excl); a buffer one is not.
    MscMemoKey b1 = k1, b2 = k2, b4 = k4;
    b1.flags |= MSC_MEMO_KF_BDC; b2.flags |= MSC_MEMO_KF_BDC; b4.flags |= MSC_MEMO_KF_BDC;
    MscMemoEnt *eb = store(t, &b1, &ev);
    mscMemoFamNote(t, eb);
    CLS(b2);
    CHECK(c.kind == MSC_MEMO_CEN_FAM && c.old == eb && mscMemoCensusExcl(&c, &b2, p), "excl: BDC + CB-only diff");
    CLS(b4);
    CHECK(c.kind == MSC_MEMO_CEN_FAM && !mscMemoCensusExcl(&c, &b4, p), "excl: not with a buffer word diff");
  }
  mscMemoGhostNote(t, mscMemoKeyHash(&k5));
  CLS(k5);
  CHECK(c.kind == MSC_MEMO_CEN_EVICT, "ghost: evicted this ticket");
  mscMemoBeginTicket(t);
  CLS(k2);
  CHECK(c.kind == MSC_MEMO_CEN_XTICKET, "next ticket: cross-ticket family");
  CLS(k5);
  CHECK(c.kind == MSC_MEMO_CEN_COLD, "next ticket: ghosts expire");
  mscMemoBeginTicket(t);
  CLS(k1);
  CHECK(c.kind == MSC_MEMO_CEN_COLD, "two tickets later: nothing");
  {   // A family slot whose entry was since reused by another key never reports a family miss.
    MscMemoEnt *e = store(t, &k1, &ev);
    mscMemoFamNote(t, e);
    e->key = k5;
    CLS(k2);
    CHECK(c.kind != MSC_MEMO_CEN_FAM, "reused family entry: no fam");
  }
#undef CLS
  free(p);
  mscMemoTabFree(t);

  static MscMemoStats s;
  memset(&s, 0, sizeof s);
  mscMemoStatAdd(&s.lookups, 100u);
  mscMemoStatAdd(&s.hit_pure, 20u);
  mscMemoStatAdd(&s.hit_patch, 30u);
  mscMemoStatAdd(&s.hit_vol, 10u);
  mscMemoStatAdd(&s.vol_slots, 25u);
  mscMemoStatAdd(&s.vol_abort, 2u);
  mscMemoStatAdd(&s.miss[MSC_MEMO_MISS_KEY], 40u);
  mscMemoStatAdd(&s.miss_cold, 5u);
  mscMemoStatAdd(&s.miss_evict, 6u);
  mscMemoStatAdd(&s.miss_xticket, 7u);
  mscMemoStatAdd(&s.fam[MSC_MEMO_FAM_CB], 12u);
  mscMemoStatAdd(&s.fam[MSC_MEMO_FAM_BUF], 3u);
  mscMemoStatAdd(&s.fam[MSC_MEMO_FAM_VIEW], 2u);
  mscMemoStatAdd(&s.fam[MSC_MEMO_FAM_SAMP], 1u);
  mscMemoStatAdd(&s.fam[MSC_MEMO_FAM_MIXED], 4u);
  mscMemoStatAdd(&s.fam_excl, 9u);
  mscMemoStatAdd(&s.miss[MSC_MEMO_MISS_VOL], 2u);
  mscMemoStatAdd(&s.byp[MSC_MEMO_BYP_1D], 8u);
  mscMemoStatAdd(&s.byp_ns, 900u);
  mscMemoStatAdd(&s.byp_n, 3u);
  mscMemoStatAdd(&s.lock_calls, 11u);
  mscMemoStatAdd(&s.ns3d, 5000000u);
  char line[2048];
  int n = mscMemoFormat(&s, 1, 1, 1, 2u, line, sizeof line);
  CHECK(n > 0 && (size_t)n < sizeof line, "format fits");
  CHECK(strstr(line, "[BIND_MEMO] mode=1 verify=1 vol=1 lookups=100 hit=50.0% pure=20.0% patch=30.0% hit_vol=10 "
                     "vol_slots=25 vol_abort=2 kin=0(none=0 other=0 abort=0) miss_key=40.0%(cold=5 evict=6 xticket=7 fam=22[cb=12 buf=3 view=2 "
                     "samp=1 mixed=4 excl=9]) miss_ep=2.0%(row=0 ") != NULL, "A3 head: %s", line);
  CHECK(strstr(line, "strict=0 vol=2) ") != NULL && strstr(line, " 1d=8 ") != NULL &&
        strstr(line, " lock_calls=11 ") != NULL && strstr(line, "byp=300) bind_ms_pf=2.500 vcmp=0 vbad=not-measured") != NULL,
        "A3 body: %s", line);
  mscMemoStatAdd(&s.vcmp, 9u);
  (void)mscMemoFormat(&s, 1, 1, 1, 2u, line, sizeof line);
  CHECK(strstr(line, "vcmp=9 vbad=0") != NULL, "compared and clean: %s", line);
  mscMemoStatAdd(&s.vbad, 2u);
  (void)mscMemoFormat(&s, 1, 1, 1, 2u, line, sizeof line);
  CHECK(strstr(line, "vcmp=9 vbad=2") != NULL, "compared and bad: %s", line);
  (void)mscMemoFormat(&s, 1, 0, 0, 0u, line, sizeof line);
  CHECK(strstr(line, " vol=0 ") != NULL && strstr(line, "bind_ms_pf=0.000") != NULL, "vol off, no 3D frames: %s", line);
  diag_set(0);

  static ExecNbDcStats ds;
  memset(&ds, 0, sizeof ds);
  execNbDcStat(&ds.lookups, 10u);
  execNbDcStat(&ds.hit[EXEC_NB_DC_HIT_VIEW], 2u);
  execNbDcStat(&ds.hit[EXEC_NB_DC_HIT_CB], 3u);
  execNbDcStat(&ds.hit[EXEC_NB_DC_HIT_BUF], 1u);
  execNbDcStat(&ds.hit[EXEC_NB_DC_HIT_SAMP], 1u);
  execNbDcStat(&ds.fills, 3u);
  execNbDcStat(&ds.nofill_busy, 1u);
  execNbDcStat(&ds.flush[EXEC_NB_DC_FLUSH_TICKET], 4u);
  execNbDcStat(&ds.flush[EXEC_NB_DC_FLUSH_ROWS], 2u);
  n = execNbDcFormat(&ds, 1, line, sizeof line);
  CHECK(n > 0 && strcmp(line, "[DESC_CACHE] on=1 verify=0 lookups=10 hit=70.0%(view=2 cb=3 buf=1 samp=1) fills=3 "
                              "nofill_busy=1 flush(ticket=4 tbl=0 win=0 samp=0 rows=2) vcmp=0 vbad=not-measured vrace=not-measured") == 0,
        "[DESC_CACHE] line: %s", line);
}

// (7)..(10) The descriptor decode cache
typedef struct {
  uint32_t rows[64];
  uint32_t n;
} RowRec;
static void rec_row(void *ud, uint32_t row) {
  RowRec *r = (RowRec *)ud;
  if (r->n < 64u) r->rows[r->n] = row;
  r->n++;
}
enum { DC_MAX = 16u };
typedef struct {
  ExecBindResult r;
  NativeSlot slots[DC_MAX];
  uint32_t raw_v[DC_MAX][4];
  uint8_t raw_ok[DC_MAX];
  uint32_t dep_row[DC_MAX], dep_ver[DC_MAX];
  RowRec rec;
} ResOut;
typedef struct {
  ExecNbDescCache *dc;
  const _Atomic uint32_t *rv;
  const ExecNbDirtyTracker *dirty;
  uint64_t ended;
  VariantProof *facts;
} RunOpt;

// One CPU-slot resolve (the MSC path): raw V#s, dependency capture and on_view_row recording.
static ExecBindResult run_resolve(ResolveFx *f, const RunOpt *o, const ExecBindSlot *sl, uint32_t n, ResOut *out) {
  memset(out, 0, sizeof *out);
  ExecNbCtx c = fx_ctx(f);
  c.alloc_upload = NULL;
  c.alloc_ud = &out->rec;
  c.on_view_row = rec_row;
  c.slots_buf = out->slots;
  c.slots_buf_cap = DC_MAX;
  c.out_raw_v = out->raw_v;
  c.out_raw_ok = out->raw_ok;
  c.raw_v_cap = DC_MAX;
  c.row_ver = o->rv;
  c.dep_row = out->dep_row;
  c.dep_ver = out->dep_ver;
  c.dep_cap = o->rv ? DC_MAX : 0u;
  c.dcache = o->dc;
  c.dc_row_ver = o->dc ? o->rv : NULL;
  c.dirty = o->dirty;
  c.ended_ticket = o->ended;
  uint64_t root = 1u;
  NativeSlot *cs = NULL;
  out->r = execNbResolveEx(&c, &f->b, &f->b.compute, &f->s, sl, n, &root, &cs, o->facts);
  if (out->r == EXEC_BIND_OK && (cs != out->slots || root != 0ull)) CHECK(0, "cpu slot table not used");
  return out->r;
}
// Everything a resolve emits: slots, raw V#s + raw_ok, dependency rows / versions and the on_view_row sequence.
static int res_same(const ResOut *a, const ResOut *b, uint32_t n) {
  if (a->r != b->r || a->rec.n != b->rec.n) return 0;
  if (memcmp(a->rec.rows, b->rec.rows, (size_t)(a->rec.n < 64u ? a->rec.n : 64u) * 4u) != 0) return 0;
  if (memcmp(a->slots, b->slots, (size_t)n * sizeof(NativeSlot)) != 0 || memcmp(a->raw_ok, b->raw_ok, n) != 0) return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (a->raw_ok[i] && memcmp(a->raw_v[i], b->raw_v[i], 16u) != 0) return 0;
    if (a->dep_row[i] != b->dep_row[i]) return 0;
    if (a->dep_row[i] != UINT32_MAX && a->dep_ver[i] != b->dep_ver[i]) return 0;
  }
  return 1;
}
#define DCS(dc_, f_) ((unsigned long long)execNbDcStatGet(&(dc_)->st->f_))
static unsigned long long dc_hits(const ExecNbDescCache *dc) {
  unsigned long long h = 0u;
  for (uint32_t i = 0; i < EXEC_NB_DC_HIT_N; i++) h += execNbDcStatGet(&dc->st->hit[i]);
  return h;
}
static void dc_begin(ExecNbDescCache *dc, ResolveFx *f, const _Atomic uint32_t *rv, uint64_t serial) {
  execNbDcBegin(dc, serial, 1u, 1u, 1u, 4u, 4u, f->vshadow, f->srows, rv);
}
// kSlots + a resolved view of row 3 (slot 9) + row 1's view again (slot 10): on_view_row order 1, 3, 1.
static void dc_fx_init(ResolveFx *f, ExecBindSlot sl[11]) {
  fx_init(f);
  const uint32_t w_view3[8] = {0x54230001u, 0u, 0u, 0u, 3u, 11u, ~3u, 0u};
  write_guest(kDescBase + 0x1c0u, w_view3, 8u);
  f->vshadow[3] = (GpuViewRow){ .read = 0x33330000ull, .word1 = 1u << 20, .generation = 11u };
  memcpy(sl, kSlots, sizeof kSlots);
  sl[9] = (ExecBindSlot){.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_VIEW,
                         .first_byte = 0x1c0u};
  sl[10] = kSlots[4];
}
static void rv_reset(_Atomic uint32_t *rv) {
  for (int i = 0; i < 4; i++) atomic_store_explicit(&rv[i], 0u, memory_order_relaxed);
}

// (7) Parity: a cached resolve emits exactly what an uncached one does; the second costs zero pins.
static void test_dc_parity(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  execNbRowVerBegin(&rv[2]);
  execNbRowVerEnd(&rv[2]);
  static ResOut ref, a, b;
  const RunOpt plain = {NULL, rv, NULL, 0u, NULL};
  mock_reset_counts();
  run_resolve(&f, &plain, sl, 11u, &ref);
  CHECK(ref.r == EXEC_BIND_OK && pins_balanced() && g_mem.pin_calls == 3u, "uncached reference (pins %u)",
        g_mem.pin_calls);
  CHECK(ref.rec.n == 3u && ref.rec.rows[0] == 1u && ref.rec.rows[1] == 3u && ref.rec.rows[2] == 1u,
        "on_view_row order 1,3,1 (n=%u)", ref.rec.n);
  CHECK(ref.dep_row[4] == 1u && ref.dep_row[7] == 2u && ref.dep_ver[7] == 0x100u && ref.dep_row[9] == 3u &&
        ref.dep_row[10] == 1u && ref.dep_row[0] == UINT32_MAX && ref.dep_row[6] == UINT32_MAX, "reference deps");
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  dc_begin(dc, &f, rv, 1u);
  CHECK(DCS(dc, flush[EXEC_NB_DC_FLUSH_TICKET]) == 1u && dc->gen == 2u, "first begin flushes (ticket)");
  const RunOpt cached = {dc, rv, NULL, 0u, NULL};
  mock_reset_counts();
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(res_same(&ref, &a, 11u) && pins_balanced() && g_mem.pin_calls == 3u, "first cached resolve == uncached (pins %u)",
        g_mem.pin_calls);
  CHECK(DCS(dc, lookups) == 11u && DCS(dc, fills) == 9u && DCS(dc, hit[EXEC_NB_DC_HIT_CB]) == 1u &&
        DCS(dc, hit[EXEC_NB_DC_HIT_VIEW]) == 1u && dc_hits(dc) == 2u,
        "first: lookups=%llu fills=%llu hits=%llu (in-resolve duplicates hit)", DCS(dc, lookups), DCS(dc, fills),
        dc_hits(dc));
  mock_reset_counts();
  run_resolve(&f, &cached, sl, 11u, &b);
  CHECK(res_same(&ref, &b, 11u), "all-hit resolve == uncached (slots, raw, raw_ok, deps, on_view_row order)");
  CHECK(g_mem.pin_calls == 0u && g_mem.unpin_calls == 0u, "all hits: zero new pins (%u)", g_mem.pin_calls);
  CHECK(DCS(dc, lookups) == 22u && DCS(dc, fills) == 9u && DCS(dc, hit[EXEC_NB_DC_HIT_CB]) == 3u &&
        DCS(dc, hit[EXEC_NB_DC_HIT_BUF]) == 4u && DCS(dc, hit[EXEC_NB_DC_HIT_VIEW]) == 5u &&
        DCS(dc, hit[EXEC_NB_DC_HIT_SAMP]) == 1u, "hit split cb=%llu buf=%llu view=%llu samp=%llu",
        DCS(dc, hit[EXEC_NB_DC_HIT_CB]), DCS(dc, hit[EXEC_NB_DC_HIT_BUF]), DCS(dc, hit[EXEC_NB_DC_HIT_VIEW]),
        DCS(dc, hit[EXEC_NB_DC_HIT_SAMP]));
  {   // The upload-ring path (no CPU slot table) never uses the cache.
    ExecNbCtx c = fx_ctx(&f);
    c.dcache = dc;
    c.dc_row_ver = rv;
    uint64_t root = 0u;
    NativeSlot *cs = NULL;
    const unsigned long long lk = DCS(dc, lookups);
    CHECK(execNbResolveEx(&c, &f.b, &f.b.compute, &f.s, sl, 11u, &root, &cs, NULL) == EXEC_BIND_OK &&
          DCS(dc, lookups) == lk, "upload ring: no lookups");
  }
  {   // A cache begun for another rowVer table, or a ctx whose row_ver != dc_row_ver: uncached.
    static _Atomic uint32_t rv2[4];
    rv_reset(rv2);
    const RunOpt other = {dc, rv2, NULL, 0u, NULL};
    const unsigned long long lk = DCS(dc, lookups);
    CHECK(run_resolve(&f, &other, sl, 11u, &b) == EXEC_BIND_OK && DCS(dc, lookups) == lk,
          "cache begun for another rowVer table: unused");
    ExecNbCtx c = fx_ctx(&f);
    NativeSlot cpu[DC_MAX];
    uint32_t drow[DC_MAX], dver[DC_MAX];
    c.alloc_upload = NULL;
    c.slots_buf = cpu;
    c.slots_buf_cap = DC_MAX;
    c.row_ver = rv2;
    c.dep_row = drow;
    c.dep_ver = dver;
    c.dep_cap = DC_MAX;
    c.dcache = dc;
    c.dc_row_ver = rv;
    uint64_t root = 0u;
    NativeSlot *cs = NULL;
    CHECK(execNbResolveEx(&c, &f.b, &f.b.compute, &f.s, sl, 11u, &root, &cs, NULL) == EXEC_BIND_OK &&
          DCS(dc, lookups) == lk, "row_ver != dc_row_ver: unused");
  }
  execNbDcFree(dc);
}

// (8) Invalidation.
static void test_dc_invalidation(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  static ResOut ref, a;
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  dc_begin(dc, &f, rv, 1u);
  const RunOpt plain = {NULL, rv, NULL, 0u, NULL}, cached = {dc, rv, NULL, 0u, NULL};
  run_resolve(&f, &cached, sl, 11u, &a);
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(dc_hits(dc) == 2u + 11u, "warm");
  unsigned long long h0, f0, nb0;
  // (a) A rowVer bump invalidates only that row's VIEW entries; the re-decode sees the new shadow bytes.
  execNbRowVerBegin(&rv[1]);
  f.vshadow[1].read = 0xaaaa9999ull;
  execNbRowVerEnd(&rv[1]);
  h0 = dc_hits(dc); f0 = DCS(dc, fills);
  mock_reset_counts();
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(g_mem.pin_calls == 1u && pins_balanced(), "row bump: one re-read (pins %u)", g_mem.pin_calls);
  run_resolve(&f, &plain, sl, 11u, &ref);
  CHECK(res_same(&ref, &a, 11u) && a.slots[4].address_or_read_id == 0xaaaa9999ull &&
        a.slots[10].address_or_read_id == 0xaaaa9999ull, "row bump: new shadow bytes, parity");
  CHECK(dc_hits(dc) - h0 == 10u && DCS(dc, fills) - f0 == 1u,
        "row bump: only row 1's entry re-decoded, replaced in place (hits %llu fills %llu)", dc_hits(dc) - h0,
        DCS(dc, fills) - f0);
  // (b) A busy row at fill time is not filled.
  execNbRowVerBegin(&rv[3]);
  h0 = dc_hits(dc); f0 = DCS(dc, fills); nb0 = DCS(dc, nofill_busy);
  run_resolve(&f, &cached, sl, 11u, &a);
  run_resolve(&f, &plain, sl, 11u, &ref);
  CHECK(res_same(&ref, &a, 11u) && execNbRowVerBusy(a.dep_ver[9]), "busy row: parity (busy version captured)");
  CHECK(DCS(dc, nofill_busy) - nb0 == 1u && DCS(dc, fills) == f0 && dc_hits(dc) - h0 == 10u,
        "busy row: not filled (nofill_busy %llu)", DCS(dc, nofill_busy) - nb0);
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(DCS(dc, nofill_busy) - nb0 == 2u && DCS(dc, fills) == f0, "still busy: still not filled");
  execNbRowVerEnd(&rv[3]);
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(DCS(dc, fills) - f0 == 1u, "quiescent: filled");
  h0 = dc_hits(dc);
  run_resolve(&f, &cached, sl, 11u, &a);
  CHECK(dc_hits(dc) - h0 == 11u, "then hit");
  // (c) Every flush reason is counted (the first changed input wins); the next resolve re-fills everything.
  // The first 8 slots have unique descriptors (no in-resolve duplicate hits).
  const struct { uint64_t serial, win, tbl, samp; int why; } steps[] = {
    {2u, 1u, 1u, 1u, EXEC_NB_DC_FLUSH_TICKET}, {2u, 1u, 2u, 1u, EXEC_NB_DC_FLUSH_TBL},
    {2u, 2u, 2u, 1u, EXEC_NB_DC_FLUSH_WIN},    {2u, 2u, 2u, 2u, EXEC_NB_DC_FLUSH_SAMP},
    {3u, 2u, 3u, 2u, EXEC_NB_DC_FLUSH_TICKET},
  };
  for (uint32_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
    unsigned long long before[EXEC_NB_DC_FLUSH_N];
    for (int k = 0; k < EXEC_NB_DC_FLUSH_N; k++) before[k] = DCS(dc, flush[k]);
    execNbDcBegin(dc, steps[i].serial, steps[i].win, steps[i].tbl, steps[i].samp, 4u, 4u, f.vshadow, f.srows, rv);
    for (int k = 0; k < EXEC_NB_DC_FLUSH_N; k++)
      CHECK(DCS(dc, flush[k]) - before[k] == (k == steps[i].why ? 1u : 0u), "step %u: flush[%d]", i, k);
    h0 = dc_hits(dc); f0 = DCS(dc, fills);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) == h0 && DCS(dc, fills) - f0 == 8u, "step %u: no hit after the flush", i);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) - h0 == 8u, "step %u: re-filled entries hit", i);
  }
  {   // Unchanged inputs: no flush, entries survive.
    const uint32_t g = dc->gen;
    execNbDcBegin(dc, 3u, 2u, 3u, 2u, 4u, 4u, f.vshadow, f.srows, rv);
    h0 = dc_hits(dc);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc->gen == g && dc_hits(dc) - h0 == 8u, "unchanged begin: no flush");
  }
  {   // Row tables: another shadow table or row count flushes (rows) and leaves the cache unusable for this ctx.
    static GpuViewRow other_shadow[4];
    const unsigned long long r0 = DCS(dc, flush[EXEC_NB_DC_FLUSH_ROWS]);
    execNbDcBegin(dc, 3u, 2u, 3u, 2u, 4u, 4u, other_shadow, f.srows, rv);
    unsigned long long lk = DCS(dc, lookups);
    CHECK(run_resolve(&f, &cached, sl, 8u, &a) == EXEC_BIND_OK && DCS(dc, lookups) == lk, "other shadow: unused");
    execNbDcBegin(dc, 3u, 2u, 3u, 2u, 3u, 4u, f.vshadow, f.srows, rv);
    lk = DCS(dc, lookups);
    CHECK(run_resolve(&f, &cached, sl, 8u, &a) == EXEC_BIND_OK && DCS(dc, lookups) == lk, "other row count: unused");
    execNbDcBegin(dc, 3u, 2u, 3u, 2u, 4u, 4u, f.vshadow, f.srows, rv);
    CHECK(DCS(dc, flush[EXEC_NB_DC_FLUSH_ROWS]) - r0 == 3u, "rows flushes counted");
    h0 = dc_hits(dc); f0 = DCS(dc, fills);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) == h0 && DCS(dc, fills) - f0 == 8u, "back: re-filled");
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) - h0 == 8u, "back: hits");
  }
  {   // (d) The same desc_va under another sampler heap never hits; the original (MRU) entries survive its fills.
    uint32_t sets[8], distinct = 1u;
    for (uint32_t i = 0; i < 8u; i++) {
      const uint64_t va = sl[i].user_word == 2u ? MEM_LO + 6ull * MEM_PAGE + sl[i].first_byte
                        : (sl[i].user_word == 1u ? kDescBase + MEM_PAGE - 8u : kDescBase) + sl[i].first_byte;
      sets[i] = execNbDcSet(va);
      for (uint32_t j = 0; j < i; j++) if (sets[j] == sets[i]) distinct = 0u;
    }
    f.b.sampler_heap = (1ull << 32) | ((uint32_t)kDescBase + 0x200000u);   // window far from every descriptor
    h0 = dc_hits(dc); f0 = DCS(dc, fills);
    run_resolve(&f, &cached, sl, 8u, &a);
    run_resolve(&f, &plain, sl, 8u, &ref);
    CHECK(res_same(&ref, &a, 8u) && dc_hits(dc) == h0 && DCS(dc, fills) - f0 == 8u,
          "another sampler heap: no hit (fills %llu)", DCS(dc, fills) - f0);
    f.b.sampler_heap = 0u;
    h0 = dc_hits(dc);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(distinct, "fixture: the 8 descriptors use 8 distinct sets");
    CHECK(dc_hits(dc) - h0 == 8u, "original entries survive (MRU) (hits %llu)", dc_hits(dc) - h0);
  }
  {   // (e) The dirty check comes first: a recorded GPU write over a cached descriptor still fails the bind.
    static ExecNbDirtyTracker dt;
    memset(&dt, 0, sizeof dt);
    execNbNoteGpuWrite(&dt, kDescBase + 0x80u, 16u, 10u, 0u);
    const RunOpt d9 = {dc, rv, &dt, 9u, NULL}, d10 = {dc, rv, &dt, 10u, NULL};
    const unsigned long long lk = DCS(dc, lookups);
    mock_reset_counts();
    CHECK(run_resolve(&f, &d9, sl, 8u, &a) == EXEC_BIND_FALLBACK_LEGACY && DCS(dc, lookups) - lk == 2u &&
          pins_balanced(), "dirty cached descriptor: fails before its lookup (lookups %llu)", DCS(dc, lookups) - lk);
    h0 = dc_hits(dc);
    CHECK(run_resolve(&f, &d10, sl, 8u, &a) == EXEC_BIND_OK && dc_hits(dc) - h0 == 8u, "retired: hits");
    dt.overflow_ticket = 12u;
    const RunOpt d11 = {dc, rv, &dt, 11u, NULL};
    const unsigned long long lk2 = DCS(dc, lookups);
    CHECK(run_resolve(&f, &d11, sl, 8u, &a) == EXEC_BIND_FALLBACK_LEGACY && DCS(dc, lookups) == lk2,
          "tracker overflow: fails before any lookup");
  }
  execNbDcFree(dc);
}

// (9) Fail paths, facts mode, MRU retention, generation wrap.
static void test_dc_failpaths_mru_wrap(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  static ResOut a;
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  uint64_t serial = 1u;
  dc_begin(dc, &f, rv, serial);
  const RunOpt cached = {dc, rv, NULL, 0u, NULL};
  unsigned long long h0, f0, lk;
  {   // A raw non-interned sampler: fails closed, balanced, never cached.
    ExecBindSlot bad[3] = {kSlots[0], kSlots[1], kSlots[6]};
    const uint32_t raw_s[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    write_guest(kDescBase + 0x200u, raw_s, 4u);
    bad[2].first_byte = 0x200u;
    mock_reset_counts();
    CHECK(run_resolve(&f, &cached, bad, 3u, &a) == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() &&
          g_mem.pin_calls == g_mem.unpin_calls, "raw sampler (cold): balanced");
    f0 = DCS(dc, fills); h0 = dc_hits(dc);
    mock_reset_counts();
    CHECK(run_resolve(&f, &cached, bad, 3u, &a) == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() &&
          g_mem.pin_calls == 1u && DCS(dc, fills) == f0 && dc_hits(dc) - h0 == 2u,
          "raw sampler (warm): two hits, the sampler re-read (1 pin) and never cached");
  }
  {   // A pin failure on the straddler (page 1 -> 2): the slots before it are cached, the failed one is not.
    dc_begin(dc, &f, rv, ++serial);
    g_mem.fail_pin_page = 2u;
    mock_reset_counts();
    CHECK(run_resolve(&f, &cached, kSlots, 4u, &a) == EXEC_BIND_FALLBACK_LEGACY && g_mem.pins[1] == 0 &&
          g_mem.pins[2] == 0, "pin failure: balanced");
    g_mem.fail_pin_page = MEM_NONE;
    f0 = DCS(dc, fills); h0 = dc_hits(dc);
    CHECK(run_resolve(&f, &cached, kSlots, 4u, &a) == EXEC_BIND_OK && dc_hits(dc) - h0 == 3u &&
          DCS(dc, fills) - f0 == 1u, "the failed slot was never cached");
  }
  {   // An unknown opcode class / a bad space: fail closed without a lookup of the bad slot.
    ExecBindSlot bad[2] = {kSlots[0], kSlots[1]};
    bad[1].opcode_class = 9u;
    lk = DCS(dc, lookups);
    mock_reset_counts();
    CHECK(run_resolve(&f, &cached, bad, 2u, &a) == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() &&
          DCS(dc, lookups) - lk == 1u, "bad class: no lookup, balanced");
    bad[1] = kSlots[1];
    bad[1].space = 7u;
    lk = DCS(dc, lookups);
    CHECK(run_resolve(&f, &cached, bad, 2u, &a) == EXEC_BIND_FALLBACK_LEGACY && pins_balanced() &&
          DCS(dc, lookups) - lk == 1u, "bad space: no lookup, balanced");
  }
  {   // Facts: the cache is bypassed entirely (zero lookups).
    VariantProof vp;
    memset(&vp, 0, sizeof vp);
    const RunOpt fo = {dc, rv, NULL, 0u, &vp};
    lk = DCS(dc, lookups);
    CHECK(run_resolve(&f, &fo, sl, 11u, &a) == EXEC_BIND_OK && DCS(dc, lookups) == lk && vp.enabled == 1u,
          "facts: zero lookups");
  }
  {   // MRU: a reused descriptor D survives a stream of unique descriptors U_i filling the same set.
    dc_begin(dc, &f, rv, ++serial);
    const uint32_t sx = execNbDcSet(kDescBase);
    uint32_t offs[9], nfound = 0u;
    for (uint64_t off = 0x1000u; off < 6ull * MEM_PAGE && nfound < 9u; off += 16u) {
      const uint64_t va = MEM_LO + off;
      if (va != kDescBase && execNbDcSet(va) == sx) offs[nfound++] = (uint32_t)va;
    }
    CHECK(nfound == 9u, "colliding descriptors (%u)", nfound);
    const ExecBindSlot du[2] = {
      {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB, .first_byte = 0u},
      {.user_word = 1u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB, .first_byte = 0u},
    };
    const uint32_t keep = f.user[1];
    for (uint32_t i = 0; i < nfound; i++) {
      f.user[1] = offs[i];
      h0 = dc_hits(dc); f0 = DCS(dc, fills);
      CHECK(run_resolve(&f, &cached, du, 2u, &a) == EXEC_BIND_OK, "mru round %u", i);
      if (i == 0u) CHECK(dc_hits(dc) == h0 && DCS(dc, fills) - f0 == 2u, "round 0: both filled");
      else CHECK(dc_hits(dc) - h0 == 1u && DCS(dc, fills) - f0 == 1u, "round %u: D hits, U_%u fills", i, i);
    }
    f.user[1] = offs[0];
    h0 = dc_hits(dc); f0 = DCS(dc, fills);
    run_resolve(&f, &cached, du, 2u, &a);
    CHECK(dc_hits(dc) - h0 == 1u && DCS(dc, fills) - f0 == 1u, "U_0 long evicted, D still cached");
    f.user[1] = keep;
  }
  {   // Generation wrap: the table is cleared, so no entry of an older epoch matches a reused generation.
    dc_begin(dc, &f, rv, ++serial);
    run_resolve(&f, &cached, sl, 8u, &a);
    h0 = dc_hits(dc);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) - h0 == 8u, "warm before the wrap");
    const uint32_t g_old = dc->gen;
    dc->gen = UINT32_MAX;
    dc_begin(dc, &f, rv, ++serial);
    uint32_t live = 0u;
    for (uint32_t s = 0; s < EXEC_NB_DC_SETS; s++)
      for (uint32_t w = 0; w < EXEC_NB_DC_WAYS; w++) live += dc->ent[s][w].gen != 0u;
    CHECK(dc->gen == 1u && live == 0u, "wrap: gen restarts at 1 over an empty table (live %u)", live);
    while (dc->gen != g_old) dc_begin(dc, &f, rv, ++serial);
    h0 = dc_hits(dc); f0 = DCS(dc, fills);
    run_resolve(&f, &cached, sl, 8u, &a);
    CHECK(dc_hits(dc) == h0 && DCS(dc, fills) - f0 == 8u, "reused generation %u: no stale hit", g_old);
  }
  execNbDcFree(dc);
}

// (10) TSan: a writer brackets rowVer[1] (version churn + row rewrites) while the reader resolves through the cache.
// Every result must be entirely one row value (read and write written together) and never older than the last value
// published before the resolve began (no stale hit). The resolver copies a shadow row with plain loads, so the bytes
// change only while the reader is parked between resolves (that hand-off is the happens-before edge); the rowVer
// protocol (busy samples, moved versions, fills, hits) runs fully concurrently.
// Hand-off by monotonic sequence numbers (req -> ack -> done), so a fast writer can never re-raise a request the reader
// has not yet seen cleared.
typedef struct {
  _Atomic uint32_t *rv;
  GpuViewRow *row;
  _Atomic uint64_t req, ack, done, published;
  _Atomic int stop;
  uint64_t rounds;
} DcRace;
static void *dc_race_writer(void *arg) {
  DcRace *r = (DcRace *)arg;
  for (uint64_t i = 2u; i <= r->rounds; i++) {
    for (int k = 0; k < 3; k++) {
      execNbRowVerBegin(&r->rv[1]);
      sched_yield();
      execNbRowVerEnd(&r->rv[1]);
    }
    execNbRowVerBegin(&r->rv[1]);   // opens while the reader may be mid-resolve
    atomic_store_explicit(&r->req, i, memory_order_release);
    while (atomic_load_explicit(&r->ack, memory_order_acquire) != i) sched_yield();
    r->row->read = i;
    r->row->write = i << 8;
    execNbRowVerEnd(&r->rv[1]);
    atomic_store_explicit(&r->published, i, memory_order_release);
    atomic_store_explicit(&r->done, i, memory_order_release);
  }
  atomic_store_explicit(&r->stop, 1, memory_order_release);
  return NULL;
}
static void test_dc_rowver_race(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  f.vshadow[1].read = 1u;
  f.vshadow[1].write = 1u << 8;
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  dc_begin(dc, &f, rv, 1u);
  static DcRace r;
  r.rv = rv;
  r.row = &f.vshadow[1];
  atomic_store_explicit(&r.req, 0u, memory_order_relaxed);
  atomic_store_explicit(&r.ack, 0u, memory_order_relaxed);
  atomic_store_explicit(&r.done, 0u, memory_order_relaxed);
  atomic_store_explicit(&r.stop, 0, memory_order_relaxed);
  atomic_store_explicit(&r.published, 1u, memory_order_relaxed);
  r.rounds = 1000u;
  const ExecBindSlot rs[3] = {kSlots[4], kSlots[0], kSlots[4]};   // row 1's view, a CB, row 1's view again
  const RunOpt cached = {dc, rv, NULL, 0u, NULL};
  static ResOut a;
  uint64_t n = 0u, stale = 0u, mixed = 0u, fails = 0u, acked = 0u;
  pthread_t th;
  if (pthread_create(&th, NULL, dc_race_writer, &r) != 0) { CHECK(0, "pthread_create"); execNbDcFree(dc); return; }
  for (;;) {
    const uint64_t q = atomic_load_explicit(&r.req, memory_order_acquire);
    if (q != acked) {   // park between resolves: ack, then wait until the writer is done with the row bytes
      atomic_store_explicit(&r.ack, q, memory_order_release);
      while (atomic_load_explicit(&r.done, memory_order_acquire) != q) sched_yield();
      acked = q;
      continue;
    }
    if (atomic_load_explicit(&r.stop, memory_order_acquire)) break;
    const uint64_t pub = atomic_load_explicit(&r.published, memory_order_acquire);
    if (run_resolve(&f, &cached, rs, 3u, &a) != EXEC_BIND_OK) { fails++; continue; }
    for (uint32_t k = 0; k < 3u; k += 2u) {
      const uint64_t rd = a.slots[k].address_or_read_id, wr = a.slots[k].write_or_compare_id;
      if (wr != rd << 8) mixed++;
      if (rd < pub) stale++;
    }
    n++;
  }
  pthread_join(th, NULL);
  run_resolve(&f, &cached, rs, 3u, &a);
  CHECK(fails == 0u && mixed == 0u && stale == 0u && n > 0u, "race: resolves=%llu fails=%llu mixed=%llu stale=%llu",
        (unsigned long long)n, (unsigned long long)fails, (unsigned long long)mixed, (unsigned long long)stale);
  CHECK(a.slots[0].address_or_read_id == r.rounds && a.slots[2].address_or_read_id == r.rounds,
        "final resolve sees the last row value");
  CHECK(dc_hits(dc) > 0u, "race exercised the cache (lookups=%llu hits=%llu fills=%llu nofill_busy=%llu)",
        DCS(dc, lookups), dc_hits(dc), DCS(dc, fills), DCS(dc, nofill_busy));
  printf("test_bind_memo: rowVer race resolves=%llu lookups=%llu hits=%llu fills=%llu nofill_busy=%llu\n",
         (unsigned long long)n, DCS(dc, lookups), dc_hits(dc), DCS(dc, fills), DCS(dc, nofill_busy));
  execNbDcFree(dc);
}

// Census gate, tag probe line, key hash / compare, heap ids, page-clean shortcut, reporter thread
static uint32_t g_hash_evals = 0u;
static uint32_t counted_hash(const MscMemoKey *k) {
  g_hash_evals++;
  return mscMemoKeyHash(k);
}
// Off (default): no tables, no hashing, every classified miss is cold. On: tables, ghosts, families.
static void test_diag_gate(void) {
  const struct { const char *v; int on; } env[] = {{NULL, 0}, {"", 0}, {"0", 0}, {"-1", 0}, {"1", 1}, {"2", 1}};
  for (uint32_t i = 0; i < sizeof env / sizeof env[0]; i++) {
    if (env[i].v) setenv("XNATIVE_BIND_MEMO_DIAG", env[i].v, 1);
    else unsetenv("XNATIVE_BIND_MEMO_DIAG");
    diag_set(-1);
    CHECK(mscMemoDiagOn() == env[i].on, "XNATIVE_BIND_MEMO_DIAG=%s -> %d", env[i].v ? env[i].v : "(unset)", env[i].on);
    setenv("XNATIVE_BIND_MEMO_DIAG", env[i].on ? "0" : "1", 1);
    CHECK(mscMemoDiagOn() == env[i].on, "read once");
  }
  unsetenv("XNATIVE_BIND_MEMO_DIAG");
  for (int on = 0; on < 2; on++) {
    diag_set(on);
    MscMemoTab *t = mscMemoTabNew(4096u);
    if (!t) { CHECK(0, "tab"); return; }
    CHECK((t->diag != NULL) == (on != 0), "diag=%d: census tables %s", on, on ? "allocated" : "absent");
    MscMemoKey k1, k2;
    fill_key(&k1, (void *)0x10, 1u, 0x100u);
    k2 = k1;
    k2.kw[0] = 0x111u;
    int ev = 0;
    MscMemoEnt *e = store(t, &k1, &ev);
    mscMemoFamNote(t, e);
    MscMemoCensus c;
    memset(&c, 0xff, sizeof c);
    mscMemoCensusClassify(t, &k2, mscMemoKeyHash(&k2), NULL, &c);
    CHECK(c.kind == (on ? (uint32_t)MSC_MEMO_CEN_FAM : (uint32_t)MSC_MEMO_CEN_COLD) && (on || (!c.old && !c.diff)),
          "diag=%d: same-family miss kind=%u", on, c.kind);
    g_hash_evals = 0u;
    mscMemoGhostNote(t, counted_hash(&k2));
    CHECK(g_hash_evals == (uint32_t)on, "diag=%d: evicted key hashed %u times", on, g_hash_evals);
    mscMemoCensusClassify(t, &k2, mscMemoKeyHash(&k2), NULL, &c);
    CHECK(c.kind == (on ? (uint32_t)MSC_MEMO_CEN_EVICT : (uint32_t)MSC_MEMO_CEN_COLD), "diag=%d: ghost kind=%u", on,
          c.kind);
    // The memo itself behaves the same either way.
    CHECK(mscMemoFind(t, &k1, mscMemoKeyHash(&k1)) == e && !mscMemoFind(t, &k2, mscMemoKeyHash(&k2)),
          "diag=%d: find", on);
    mscMemoTabFree(t);
  }
  diag_set(0);
}

// The hash and the compare cover exactly the keyed bytes [0, mscMemoKeyBytes), for every word count.
static void test_key_hash_cover(void) {
  uint32_t same_h = 0u, eq = 0u, tail = 0u;
  for (uint32_t nkw = 0u; nkw <= MSC_MEMO_MAX_KW; nkw++) {
    MscMemoKey k;
    uint8_t *b = (uint8_t *)&k;
    for (uint32_t i = 0; i < sizeof k; i++) b[i] = (uint8_t)rnd32();
    k.nkw = (uint8_t)nkw;
    const uint32_t h = mscMemoKeyHash(&k), n = mscMemoKeyBytes(&k);
    const MscMemoKey ref = k;
    for (uint32_t i = 0; i < sizeof k; i++) {
      if (i == offsetof(MscMemoKey, nkw)) continue;
      for (uint32_t bit = 0; bit < 8u; bit++) {
        b[i] ^= (uint8_t)(1u << bit);
        if (i < n) {
          same_h += mscMemoKeyHash(&k) == h;
          eq += mscMemoKeyEq(&k, &ref) != 0;
        } else {
          tail += mscMemoKeyHash(&k) != h || !mscMemoKeyEq(&k, &ref);
        }
        b[i] ^= (uint8_t)(1u << bit);
      }
    }
    MscMemoKey o = ref;
    o.nkw = (uint8_t)(nkw ? nkw - 1u : 1u);
    eq += mscMemoKeyEq(&o, &ref) != 0;
  }
  CHECK(same_h == 0u && eq == 0u, "every keyed bit matters (hash same %u, equal %u)", same_h, eq);
  CHECK(tail == 0u, "words past nkw are ignored (%u)", tail);
  // Descriptor-table offsets (the usual root words) spread over the sets.
  static uint32_t load[MSC_MEMO_SETS];
  memset(load, 0, sizeof load);
  for (uint32_t i = 0; i < 65536u; i++) {
    MscMemoKey k;
    fill_key(&k, (void *)0x10, 1u, 0x1000u + i * 0x20u);
    load[mscMemoKeyHash(&k) & (MSC_MEMO_SETS - 1u)]++;
  }
  uint32_t lo = UINT32_MAX, hi = 0u;
  for (uint32_t i = 0; i < MSC_MEMO_SETS; i++) {
    if (load[i] < lo) lo = load[i];
    if (load[i] > hi) hi = load[i];
  }
  CHECK(lo > 128u && hi < 512u, "sets evenly loaded (256 expected, %u..%u)", lo, hi);
}

// The tag probe makes the same decisions as a plain table with serial, key and LRU stamp per way.
typedef struct { uint64_t serial, stamp; uint32_t kw0; } RefWay;
static void test_tag_table_vs_ref(void) {
  static RefWay ref[MSC_MEMO_STAGES][MSC_MEMO_SETS][MSC_MEMO_WAYS];
  memset(ref, 0, sizeof ref);
  MscMemoTab *t = mscMemoTabNew(4096u);
  if (!t) { CHECK(0, "tab"); return; }
  t->serial = 0xfffffffcull;   // the 32-bit serial in a tag wraps during the run
  uint64_t stamp = 0u;
  uint32_t bad = 0u, hits = 0u, evicts = 0u, wraps = 0u;
  for (uint32_t op = 0; op < 60000u; op++) {
    if (op % 5000u == 4999u) {
      const uint32_t before = (uint32_t)t->serial;
      mscMemoBeginTicket(t);
      bad += (uint32_t)t->serial == 0u;
      wraps += (uint32_t)t->serial < before;
    }
    const uint32_t kw0 = rnd32() % 1500u;
    const uint8_t st = (uint8_t)(rnd32() % MSC_MEMO_STAGES);
    MscMemoKey k;
    fill_key(&k, (void *)0x10, st, kw0);
    const uint32_t h = mscMemoKeyHash(&k);
    RefWay *r = ref[st][h & (MSC_MEMO_SETS - 1u)];
    MscMemoEnt *base = t->ent[st][h & (MSC_MEMO_SETS - 1u)];
    int rw = -1;
    for (int w = 0; w < (int)MSC_MEMO_WAYS && rw < 0; w++)
      if (r[w].serial == t->serial && r[w].kw0 == kw0) rw = w;
    if (rw >= 0) r[rw].stamp = ++stamp;
    const MscMemoEnt *e = mscMemoFind(t, &k, h);
    bad += e != (rw >= 0 ? &base[rw] : NULL);
    hits += rw >= 0;
    if (rw >= 0 && rnd32() % 8u) continue;
    int v = rw, rev = 0, ev = 0;                       // a store (also of a present key: same way)
    for (int w = 0; w < (int)MSC_MEMO_WAYS && v < 0; w++) if (r[w].serial != t->serial) v = w;
    if (v < 0) {
      v = 0;
      rev = 1;
      for (int w = 1; w < (int)MSC_MEMO_WAYS; w++) if (r[w].stamp < r[v].stamp) v = w;
    }
    r[v] = (RefWay){ t->serial, ++stamp, kw0 };
    bad += store(t, &k, &ev) != &base[v] || ev != rev;
    evicts += (uint32_t)rev;
  }
  CHECK(bad == 0u && hits > 1000u && evicts > 1000u && wraps == 1u,
        "tag table == stamp LRU (bad %u hits %u evicts %u wraps %u)", bad, hits, evicts, wraps);
  {   // Equal tags with different keys (a 32-bit hash collision): both live, each found by its key.
    mscMemoBeginTicket(t);
    MscMemoKey a, b;
    fill_key(&a, (void *)0x10, 1u, 1u);
    fill_key(&b, (void *)0x10, 1u, 2u);
    int ev = 0;
    MscMemoEnt *ea = mscMemoVictim(t, &a, 77u, &ev);
    ea->key = a; ea->serial = t->serial;
    CHECK(!mscMemoFind(t, &b, 77u), "a colliding hash alone is no hit");
    MscMemoEnt *eb = mscMemoVictim(t, &b, 77u, &ev);
    eb->key = b; eb->serial = t->serial;
    CHECK(ea != eb && !ev && mscMemoFind(t, &a, 77u) == ea && mscMemoFind(t, &b, 77u) == eb, "colliding keys coexist");
    ea->serial = 0u;   // a store the caller abandoned
    CHECK(!mscMemoFind(t, &a, 77u) && mscMemoFind(t, &b, 77u) == eb, "an invalidated entry never hits");
  }
  mscMemoTabFree(t);
}

// Heap words are interned to a small id per generation; running out of ids starts a new generation.
static void test_dc_heap_ids(void) {
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  CHECK(((uintptr_t)dc->ent & 127u) == 0u && sizeof dc->ent[0] == 128u, "a set is one cache line");
  const uint32_t g0 = dc->gen;
  uint32_t bad = 0u;
  for (uint32_t i = 0; i < EXEC_NB_DC_HEAPS; i++) bad += execNbDcHeapId(dc, 1u + i, i & 1u, 7u) != i;
  for (uint32_t i = 0; i < EXEC_NB_DC_HEAPS; i++) bad += execNbDcHeapId(dc, 1u + i, i & 1u, 7u) != i;
  CHECK(bad == 0u && dc->gen == g0 && dc->nheap == EXEC_NB_DC_HEAPS, "ids are stable (%u)", bad);
  CHECK(execNbDcHeapId(dc, 1u, 0u, 8u) == 0u && dc->gen == g0 + 1u && dc->nheap == 1u, "17th tuple: new generation");
  CHECK(execNbDcHeapId(dc, 1u, 0u, 7u) == 1u && execNbDcHeapId(dc, 1u, 1u, 8u) == 2u &&
        execNbDcHeapId(dc, 2u, 0u, 8u) == 3u, "every heap word is part of the tuple");
  execNbDcFree(dc);
  // Through the resolver: 40 heap tuples alternate over the same descriptors; every result equals an uncached one.
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  dc_begin(dc, &f, rv, 1u);
  static ResOut ref, a;
  const RunOpt plain = {NULL, rv, NULL, 0u, NULL}, cached = {dc, rv, NULL, 0u, NULL};
  uint32_t diff = 0u;
  unsigned long long h0 = 0u;
  for (uint32_t i = 0; i < 400u; i++) {
    const uint32_t q = i < 200u ? i % 40u : (i & 1u);
    if (i == 200u) {   // a new ticket, then two tuples only: one way of a set each
      dc_begin(dc, &f, rv, 2u);
      h0 = dc_hits(dc);
    }
    f.b.sampler_heap = q ? ((1ull << 32) | ((uint32_t)kDescBase + 0x200000u + q * 0x10000u)) : 0ull;
    run_resolve(&f, &plain, sl, 11u, &ref);
    run_resolve(&f, &cached, sl, 11u, &a);
    diff += ref.r != EXEC_BIND_OK || !res_same(&ref, &a, 11u);
  }
  CHECK(diff == 0u, "alternating heaps: parity (%u differ)", diff);
  CHECK(dc_hits(dc) - h0 == 198u * 11u + 4u, "two alternating heaps hit (%llu)", dc_hits(dc) - h0);
  execNbDcFree(dc);
}

// The page-clean shortcut fails a resolve exactly when some slot's own range is dirty (the exact per-slot test).
static void test_dirty_page_shortcut(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  static ExecNbDirtyTracker dt;
  static ResOut a;
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc) { CHECK(0, "dc"); return; }
  dc_begin(dc, &f, rv, 1u);
  {   // Slots 0 and 1 are clean, slot 2's range (same page) is dirty: a page is only skipped once the PAGE is clean.
    memset(&dt, 0, sizeof dt);
    execNbNoteGpuWrite(&dt, kDescBase + 0x80u, 16u, 10u, 0u);
    const RunOpt o = {dc, rv, &dt, 9u, NULL};
    CHECK(run_resolve(&f, &o, sl, 2u, &a) == EXEC_BIND_OK &&
          run_resolve(&f, &o, sl, 3u, &a) == EXEC_BIND_FALLBACK_LEGACY, "a dirty range later in the page fails");
    // The straddler (slot 3) over a clean first page and a dirty second one.
    memset(&dt, 0, sizeof dt);
    execNbNoteGpuWrite(&dt, kDescBase + MEM_PAGE, 4u, 10u, 0u);
    CHECK(run_resolve(&f, &o, sl, 3u, &a) == EXEC_BIND_OK &&
          run_resolve(&f, &o, sl, 4u, &a) == EXEC_BIND_FALLBACK_LEGACY, "a straddler checks both pages");
    // A wide write (no page watermark) over the page.
    memset(&dt, 0, sizeof dt);
    execNbNoteGpuWrite(&dt, MEM_LO, 200ull * MEM_PAGE, 10u, 0u);
    const RunOpt o10 = {dc, rv, &dt, 10u, NULL};
    CHECK(dt.wide_ticket == 10u && run_resolve(&f, &o, sl, 1u, &a) == EXEC_BIND_FALLBACK_LEGACY &&
          run_resolve(&f, &o10, sl, 11u, &a) == EXEC_BIND_OK, "a wide write fails until it retires");
  }
  uint32_t wrong = 0u, missed = 0u, nok = 0u, nfail = 0u, unbal = 0u;
  for (uint32_t it = 0; it < 1500u; it++) {
    memset(&dt, 0, sizeof dt);
    ExecNbDirtyWrite wr[6];
    const uint32_t nw = 1u + rnd32() % 6u;
    for (uint32_t k = 0; k < nw; k++) {
      const uint32_t kind = rnd32() % 16u;
      const uint64_t bytes = kind == 0u ? 140ull * MEM_PAGE
                                        : 1ull + rnd32() % (kind < 4u ? 2u * (uint32_t)MEM_PAGE : 256u);
      wr[k] = (ExecNbDirtyWrite){ MEM_LO + rnd32() % (6u * MEM_PAGE), bytes, 1u + rnd32() % 20u, 0u, 0u };
      execNbNoteGpuWrite(&dt, wr[k].va, wr[k].bytes, wr[k].ticket, 0u);
    }
    for (uint32_t rep = 0; rep < 6u; rep++) {
      const uint64_t ended = rnd32() % 22u;
      ExecBindSlot rs[10];
      for (uint32_t j = 0; j < 4u; j++) f.user[j] = (uint32_t)MEM_LO + (rnd32() % (5u * MEM_PAGE) & ~15u);
      f.user[1] = (f.user[1] & ~(uint32_t)(MEM_PAGE - 1u)) + (uint32_t)MEM_PAGE - 24u;   // some slots straddle a page
      int dirty = 0, hazard = 0;
      for (uint32_t i = 0; i < 10u; i++) {
        rs[i] = (ExecBindSlot){.user_word = (uint16_t)(rnd32() % 4u), .space = BIND_SPACE_RESOURCE,
                               .opcode_class = (rnd32() & 1u) ? BIND_OP_CB : BIND_OP_BUFFER,
                               .first_byte = (rnd32() % 32u) * 16u};
        const uint64_t va = execNbDescVa(f.b.view_heap, 0u, f.user[rs[i].user_word], rs[i].first_byte);
        dirty |= execNbRangeDirty(&dt, ended, va, 16u);
        for (uint32_t k = 0; k < nw; k++)
          hazard |= wr[k].ticket > ended && va < wr[k].va + wr[k].bytes && wr[k].va < va + 16u;
      }
      const RunOpt o = {(rep & 1u) ? dc : NULL, rv, &dt, ended, NULL};
      const int ok = run_resolve(&f, &o, rs, 10u, &a) == EXEC_BIND_OK;
      wrong += ok == dirty;
      missed += ok && hazard;
      nok += (uint32_t)ok;
      nfail += (uint32_t)!ok;
      unbal += !pins_balanced();
    }
  }
  CHECK(wrong == 0u && missed == 0u && unbal == 0u && nok > 500u && nfail > 500u,
        "shortcut == per-slot test (wrong %u missed %u unbalanced %u ok %u fail %u)", wrong, missed, unbal, nok, nfail);
  execNbDcFree(dc);
}

// A reporting thread formats both lines while the exec thread counts: no race (TSan), no torn / lost count.
typedef struct {
  const MscMemoStats *ms;
  const ExecNbDcStats *ds;
  _Atomic int stop;
  _Atomic uint32_t reports;
  uint32_t backwards;
} Reporter;
static void *reporter_main(void *arg) {
  Reporter *r = (Reporter *)arg;
  uint64_t last_m = 0u, last_d = 0u;
  do {
    char line[2048];
    if (mscMemoFormat(r->ms, 1, 0, 1, 3u, line, sizeof line) <= 0) r->backwards++;
    if (execNbDcFormat(r->ds, 1, line, sizeof line) <= 0) r->backwards++;
    const uint64_t m = mscMemoStatGet(&r->ms->lookups), d = execNbDcStatGet(&r->ds->lookups);
    if (m < last_m || d < last_d) r->backwards++;
    last_m = m;
    last_d = d;
    atomic_fetch_add_explicit(&r->reports, 1u, memory_order_relaxed);
  } while (!atomic_load_explicit(&r->stop, memory_order_acquire));
  return NULL;
}
static void test_reporter_thread(void) {
  static ResolveFx f;
  ExecBindSlot sl[11];
  dc_fx_init(&f, sl);
  static _Atomic uint32_t rv[4];
  rv_reset(rv);
  MscMemoTab *t = mscMemoTabNew(4096u);
  ExecNbDescCache *dc = execNbDcNew();
  if (!dc || !t) { CHECK(0, "dc/tab"); execNbDcFree(dc); mscMemoTabFree(t); return; }
  static MscMemoStats ms;
  memset(&ms, 0, sizeof ms);
  static Reporter r;
  memset(&r, 0, sizeof r);
  r.ms = &ms;
  r.ds = dc->st;
  pthread_t th;
  if (pthread_create(&th, NULL, reporter_main, &r) != 0) {
    CHECK(0, "pthread_create");
    execNbDcFree(dc);
    mscMemoTabFree(t);
    return;
  }
  const RunOpt cached = {dc, rv, NULL, 0u, NULL};
  static ResOut a;
  uint64_t n = 0u, hits = 0u;
  while (n < 3000u || (atomic_load_explicit(&r.reports, memory_order_relaxed) < 20u && n < 2000000u)) {
    if (n % 64u == 0u) {
      dc_begin(dc, &f, rv, 1u + n / 64u);
      mscMemoBeginTicket(t);
    }
    MscMemoKey k;
    fill_key(&k, (void *)0x10, 1u, (uint32_t)(n % 24u));
    const uint32_t h = mscMemoKeyHash(&k);
    mscMemoStatAdd(&ms.lookups, 1u);
    if (mscMemoFind(t, &k, h)) {
      mscMemoStatAdd(&ms.hit_pure, 1u);
      hits++;
    } else {
      MscMemoCensus c;
      mscMemoCensusClassify(t, &k, h, NULL, &c);
      mscMemoStatAdd(&ms.miss[MSC_MEMO_MISS_KEY], 1u);
      if (c.kind == MSC_MEMO_CEN_FAM) mscMemoStatAdd(&ms.fam[c.fam], 1u);
      else mscMemoStatAdd(c.kind == MSC_MEMO_CEN_XTICKET ? &ms.miss_xticket : &ms.miss_cold, 1u);
      int ev = 0;
      mscMemoFamNote(t, store(t, &k, &ev));
      if (run_resolve(&f, &cached, sl, 11u, &a) != EXEC_BIND_OK) break;
      mscMemoStatAdd(&ms.stores, 1u);
    }
    n++;
  }
  atomic_store_explicit(&r.stop, 1, memory_order_release);
  pthread_join(th, NULL);
  uint64_t fam = 0u;
  for (int i = 0; i < MSC_MEMO_FAM_N; i++) fam += mscMemoStatGet(&ms.fam[i]);
  const uint64_t miss = mscMemoStatGet(&ms.miss[MSC_MEMO_MISS_KEY]);
  CHECK(r.backwards == 0u && atomic_load(&r.reports) > 0u && mscMemoStatGet(&ms.lookups) == n &&
        mscMemoStatGet(&ms.hit_pure) == hits && miss == n - hits && mscMemoStatGet(&ms.stores) == miss &&
        mscMemoStatGet(&ms.miss_cold) + mscMemoStatGet(&ms.miss_xticket) + fam == miss &&
        (mscMemoDiagOn() ? fam > 0u : !fam),
        "exact counts beside a reporter (n %llu reports %u backwards %u)", (unsigned long long)n,
        atomic_load(&r.reports), r.backwards);
  CHECK(DCS(dc, lookups) == miss * 11u && dc_hits(dc) + DCS(dc, fills) == miss * 11u,
        "one flush per resolve adds up (lookups %llu)", DCS(dc, lookups));
  execNbDcFree(dc);
  mscMemoTabFree(t);
}

static void test_row_ids(void) {
  XnRowId *t = calloc(XN_ROW_IDS, sizeof *t);
  CHECK(t && !xnRowIdFind(t, 5u, 2u, 0x100u, 7u, 0x55ull, 3ull), "empty: nothing known");
  xnRowIdKeep(t, 5u, 2u, 0x100u, 7u, 0x55ull, 3ull, 0x99ull, 1);
  const XnRowId *e = xnRowIdFind(t, 5u, 2u, 0x100u, 7u, 0x55ull, 3ull);
  CHECK(e && e->id == 0x99ull && e->dummy == 1u, "kept");
  CHECK(!xnRowIdFind(t, 5u, 2u, 0x200u, 7u, 0x55ull, 3ull), "the row was written");
  CHECK(!xnRowIdFind(t, 5u, 2u, 0x101u, 7u, 0x55ull, 3ull), "a writer is in the row");
  CHECK(!xnRowIdFind(t, 5u, 2u, 0x100u, 8u, 0x55ull, 3ull), "another object");
  CHECK(!xnRowIdFind(t, 5u, 2u, 0x100u, 7u, 0x56ull, 3ull), "another texture bound");
  CHECK(!xnRowIdFind(t, 5u, 2u, 0x100u, 7u, 0x55ull, 4ull), "a texture's storage or usage changed");
  CHECK(!xnRowIdFind(t, 5u, 3u, 0x100u, 7u, 0x55ull, 3ull), "another type");
  xnRowIdKeep(t, 6u, 2u, 0x101u, 7u, 0x55ull, 3ull, 0x99ull, 0);
  CHECK(!xnRowIdFind(t, 6u, 2u, 0x101u, 7u, 0x55ull, 3ull), "nothing is kept while a writer is in the row");
  xnRowIdKeep(t, 7u, 2u, 0x100u, 7u, 0x55ull, 3ull, 0ull, 0);
  CHECK(!xnRowIdFind(t, 7u, 2u, 0x100u, 7u, 0x55ull, 3ull), "a failed look-up isn't kept");
  uint32_t lost = 0u;
  for (uint32_t r = 1u; r < 60000u; r++) {   // whatever shares a place never answers for another row
    xnRowIdKeep(t, r, r % 9u, r << 8, r, r, r, r + 1ull, 0);
    const XnRowId *a = xnRowIdFind(t, r, r % 9u, r << 8, r, r, r);
    if (!a || a->id != r + 1ull) lost++;
  }
  for (uint32_t r = 1u; r < 60000u; r++) {
    const XnRowId *a = xnRowIdFind(t, r, r % 9u, r << 8, r, r, r);
    if (a && a->id != r + 1ull) lost++;
  }
  CHECK(!lost, "%u wrong answers", lost);
  free(t);
}
int main(void) {
  test_diag_gate();
  test_key_hash_cover();
  for (int diag = 0; diag < 2; diag++) {   // the memo and its report with the census off (the default) and on
    diag_set(diag);
    test_ticket_tag_and_lru();
    test_keys_and_plan();
    test_norm_keys();
    test_epochs_and_ring();
    test_tag_table_vs_ref();
    test_reporter_thread();
    printf("test_bind_memo: XNATIVE_BIND_MEMO_DIAG=%d pass done (%u checks, %u failed)\n", diag, g_checks, g_fail);
  }
  diag_set(0);
  test_seqlock_single();
  test_seqlock_threaded();
  test_nb_dirty_gen();
  test_log_roundtrip();
  test_log_vol();
  test_stats_line();
  test_resolve_pin_coalescing();
  test_plan_vol_classify();
  test_cb_decode_parity();
  test_vol_resolve();
  test_nb_skip_and_gen();
  test_census_and_report();
  test_dc_parity();
  test_dc_invalidation();
  test_dc_failpaths_mru_wrap();
  test_dc_rowver_race();
  test_dc_heap_ids();
  test_dirty_page_shortcut();
  test_row_ids();
  if (g_fail) {
    fprintf(stderr, "test_bind_memo: %u/%u checks FAILED\n", g_fail, g_checks);
    return 1;
  }
  printf("test_bind_memo: all %u checks passed\n", g_checks);
  return 0;
}
