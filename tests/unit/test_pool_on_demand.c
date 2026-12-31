// The short page queue (src/app/xn_pool.h) on a model of the game's queue, and the listing order
// (src/mem/mem_list.h) on the real ledger with a slow stand-in for Metal. CPU only, no game.
// tests/unit/pool_on_demand.sh runs it as it is and with each planted fault (XN_POOL_PLANT), which must be found.
// exit 0: pass. 1: "FAULT FOUND:...". 2: a run in which too little happened.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "mem_list.h"
#include "xn_ledger.h"
#include "xn_pool.h"
#include "xn_pool_view.h"

#define EP 64u            // pages per extent (1024 in the program)
#define EXTS 48u
#define N (EP * EXTS - 40u)
static void fault(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  fprintf(stderr, "FAULT FOUND: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
  va_end(ap); _exit(1);
}
#define NEED(c, ...) do { if (!(c)) fault(__VA_ARGS__); } while (0)

// Metal and the memory side: an extent may be mapped once a request covers its heap.
typedef struct { XnLedger *l; _Atomic uint32_t listed[EXTS], committed[EXTS], covered[EXTS]; pthread_mutex_t mu; uint8_t resident[EXTS];
                 MemLate late; _Atomic uint64_t under_lock; _Atomic int slow; void (*in_request)(void); } Side;
static Side S = {.mu = PTHREAD_MUTEX_INITIALIZER};
static char heap_of[EXTS];
static uint32_t extOf(const void *a) { return (uint32_t)((const char *)a - heap_of); }
static void bAdd(void *c, uint32_t b, const void *a) { (void)c; (void)b; S.listed[extOf(a)] = 1; }
static void bRemove(void *c, uint32_t b, const void *a) { (void)c; (void)b; S.listed[extOf(a)] = S.committed[extOf(a)] = S.covered[extOf(a)] = 0; }
static void bCommit(void *c, uint32_t b) { (void)c; if (b == XN_LEDGER_BUCKET_STATIC) for (uint32_t e = 0; e < EXTS; e++) S.committed[e] = S.listed[e]; }
static void *bRetain(void *c, uint32_t b) { (void)c; return b == XN_LEDGER_BUCKET_STATIC ? &S : NULL; }
static void bRequest(void *h) {
  (void)h;
  uint32_t was[EXTS];
  for (uint32_t e = 0; e < EXTS; e++) was[e] = S.committed[e];
  if (S.in_request) S.in_request();
  if (S.slow) usleep(200);
  for (uint32_t e = 0; e < EXTS; e++) if (was[e]) S.covered[e] = 1;
}
static uint32_t g_pins[EXTS];   // S.mu
static int sWanted(void *c, uint32_t e) {
  (void)c; pthread_mutex_lock(&S.mu);
  const int y = !S.resident[e];
#if XN_POOL_PLANT != 6   // planted: nothing holds the extent while it is being listed
  if (y) g_pins[e]++;
#endif
  pthread_mutex_unlock(&S.mu); return y;
}
static void sList(void *c, uint32_t e) { (void)c; xnLedgerSetResident(S.l, &heap_of[e], 1); xnLedgerCommit(S.l, XN_LEDGER_COMMIT_BEFORE_MAP); }
static void sMark(void *c, uint32_t e) { (void)c; pthread_mutex_lock(&S.mu); S.resident[e] = 1; if (g_pins[e]) g_pins[e]--; pthread_mutex_unlock(&S.mu); }
// reap and make in mem.m in short: an extent without pages goes, unless it is pinned, and a new heap takes its number.
static int sReapAndMake(uint32_t e) {
  pthread_mutex_lock(&S.mu);
  const int go = !g_pins[e];
  if (go) { S.resident[e] = 0; S.listed[e] = S.committed[e] = S.covered[e] = 0; }
  pthread_mutex_unlock(&S.mu);
  return go;
}
static const MemListOps ops = {NULL, sWanted, sList, sMark};
static void sideReset(void) {
  if (S.l) xnLedgerDestroy(S.l);
  memset(S.listed, 0, sizeof S.listed); memset(S.committed, 0, sizeof S.committed); memset(S.covered, 0, sizeof S.covered);
  memset(S.resident, 0, sizeof S.resident); memset(&S.late, 0, sizeof S.late);
  S.under_lock = 0; S.slow = 0; S.in_request = NULL;
  const XnLedgerBackend be = {.add = bAdd, .remove = bRemove, .commit = bCommit};
  S.l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  const XnLedgerResidencyOps r = {bRetain, bRequest, 1};
  xnLedgerSetResidencyOps(S.l, &r);
  for (uint32_t e = 0; e < EXTS; e++) xnLedgerTrack(S.l, &heap_of[e], XN_LEDGER_GUEST_EXTENT, 64u << 20, 1);
}
// memGpuSubmitEx in short: the late ones first, then the lock, then a listing under it for whatever carries no mark.
static pthread_mutex_t g_submitter = PTHREAD_MUTEX_INITIALIZER;   // one thread submits in the program
static void submit(const uint32_t *exts, uint32_t n) {
  pthread_mutex_lock(&g_submitter);
  if (atomic_load_explicit(&S.late.n, memory_order_acquire)) memLateDrain(&S.late, &ops);
  pthread_mutex_lock(&S.mu);
  int grew = 0;
  for (uint32_t i = 0; i < n; i++)
    if (!S.resident[exts[i]]) { S.resident[exts[i]] = 1; xnLedgerSetResident(S.l, &heap_of[exts[i]], 1); S.under_lock++; grew = 1; }
  if (grew) xnLedgerCommit(S.l, XN_LEDGER_COMMIT_BEFORE_MAP);
  for (uint32_t i = 0; i < n; i++) NEED(S.covered[exts[i]], "a page of extent %u was mapped before its heap was on the committed list", exts[i]);
  pthread_mutex_unlock(&S.mu);
  pthread_mutex_unlock(&g_submitter);
}

// the game: its start, its take from the front, its return to the back; links packed three to a word
typedef struct { uint64_t links[N / 3 + 1]; XnPoolQ q; pthread_mutex_t mu; uint8_t out[N]; XnPool p; uint32_t pages[N]; int stop; } Game;
static Game G = {.mu = PTHREAD_MUTEX_INITIALIZER};
static uint32_t next(uint32_t i) { return (uint32_t)(G.links[i / 3] >> i % 3 * 21) & XN_POOL_END; }
static void setNext(void *c, uint32_t i, uint32_t v) {
  (void)c; NEED(i < N, "a link outside the pool was written (%u)", i);
  const uint32_t sh = i % 3 * 21; G.links[i / 3] = (G.links[i / 3] & ~((uint64_t)XN_POOL_END << sh)) | (uint64_t)v << sh;
}
static const XnPoolLinks links = {NULL, setNext};
static void late(void *c, uint32_t ext) { (void)c; memLateAdd(&S.late, ext); }
static void gameStart(void) {
  sideReset();
  free(G.p.block); memset(&G.p, 0, sizeof G.p); memset(G.out, 0, sizeof G.out);
  for (uint32_t i = 0; i < N; i++) { setNext(NULL, i, i + 1 < N ? i + 1 : XN_POOL_END); G.pages[i] = i + 17; }   // not cut at an extent's start
  G.q = (XnPoolQ){0, N - 1, N};
  NEED(xnPoolInit(&G.p, G.pages, N, EP), "no layout");
  NEED(xnPoolStart(&G.p, &G.q) && !G.q.free, "the full queue was not accepted");
  XnPoolQ odd = {1, N - 1, N - 1};
  NEED(!xnPoolStart(&G.p, &odd) && odd.front == 1, "a used queue was accepted");
}
static uint32_t addedEnd(void) { const uint32_t a = G.p.added; return a ? G.p.block[a - 1].first + G.p.block[a - 1].n : 0; }
static uint32_t takeOne(void) {   // (pool lock)
  const uint32_t i = G.q.front;
  NEED(i != XN_POOL_END && G.q.free, "the game took from an empty queue");
  NEED(i < addedEnd(), "page %u was handed out before its block was added", i);
  NEED(!G.out[i], "page %u was handed out twice", i);
  G.out[i] = 1; G.q.front = next(i); G.q.free--;
  if (!G.q.free) NEED(G.q.front == XN_POOL_END, "the emptied queue still has a front (%u)", G.q.front);
  return i;
}
static void giveOne(uint32_t i) {   // (pool lock)
  NEED(G.out[i], "a page came back twice");
  G.out[i] = 0;
  if (G.q.front == XN_POOL_END) G.q.front = i; else setNext(NULL, G.q.back, i);
  setNext(NULL, i, XN_POOL_END); G.q.back = i; G.q.free++;
}
static void reserve(uint32_t need) { pthread_mutex_lock(&G.mu); xnPoolReserve(&G.p, &G.q, &links, need, late, NULL); pthread_mutex_unlock(&G.mu); }
static void walk(void) {   // the whole queue: `free` pages, each once, all added, then the end
  uint32_t n = 0, last = XN_POOL_END;
  for (uint32_t i = G.q.front; i != XN_POOL_END; i = next(i)) {
    NEED(i < addedEnd() && !G.out[i], "the queue runs into page %u, which it does not own", i);
    NEED(++n <= G.q.free, "the queue is longer than its count"); last = i;
  }
  NEED(n == G.q.free && (!n || last == G.q.back), "the queue holds %u pages, its count says %u", n, G.q.free);
}

typedef struct { uint32_t held[N], n; unsigned seed; uint32_t taken_total; } Player;
static uint32_t rnd(Player *p, uint32_t n) { return (uint32_t)rand_r(&p->seed) % n; }
// One batch as the game makes it: commands of up to 256 pages, takes and returns mixed; the takes may come first.
static void batch(Player *p, uint32_t want, uint32_t give) {
  uint32_t cmd[256], c = 0, kind[256], cnt[256];
  if (give > p->n) give = p->n;
  const uint32_t want0 = want, before = p->n;
  while (want || give) {
    const int t = want && (!give || rnd(p, 3));
    uint32_t *left = t ? &want : &give, k = 1 + rnd(p, 256);
    if (k > *left) k = *left;
    *left -= k; kind[c] = t ? rnd(p, 3) : 3 + rnd(p, 3); cnt[c] = k;
    cmd[c] = (k - 1) | rnd(p, 1u << 21) << 8 | kind[c] << 29;
    if (++c == 256) fault("test: batch too long");
  }
  const uint32_t need = (uint32_t)xnPoolTakes(cmd, c);
  NEED(need == want0, "the batch takes %u pages, counted %u", want0, need);
  reserve(need);
  uint32_t exts[N], ne = 0, gone = 0;
  pthread_mutex_lock(&G.mu);
  for (uint32_t i = 0; i < c; i++)
    for (uint32_t j = 0; j < cnt[i]; j++) {
      if (kind[i] <= 2) { const uint32_t g = takeOne(); p->held[p->n++] = g; exts[ne++] = G.pages[g] / EP; }
      else giveOne(p->held[gone++]);
    }
  pthread_mutex_unlock(&G.mu);
  NEED(gone <= before, "test: gave back a page of this batch");
  memmove(p->held, p->held + gone, (p->n - gone) * sizeof *p->held); p->n -= gone;
  p->taken_total += need;
  if (need) xnPoolTaken(&G.p, need);
  submit(exts, ne);
}
static void prepareAll(void) {
  for (uint32_t i; (i = xnPoolToPrepare(&G.p)) != XN_POOL_NONE;) { memListOne(&ops, G.p.block[i].ext); G.p.block[i].listed = 1; }
}

static void testLayout(void) {
  gameStart();
  uint32_t at = 0;
  for (uint32_t b = 0; b < G.p.blocks; b++) {
    NEED(G.p.block[b].first == at && G.p.block[b].n && G.p.block[b].n <= EP, "block %u is cut wrongly", b);
    for (uint32_t i = 0; i < G.p.block[b].n; i++) NEED(G.pages[at + i] / EP == G.p.block[b].ext, "block %u crosses an extent", b);
    at += G.p.block[b].n;
  }
  NEED(at == N && G.p.block[0].n == EP - 17, "the blocks do not cover the pool");
}
static void testQueue(void) {
  static Player a;
  gameStart(); a = (Player){.seed = 5};
  prepareAll();
  NEED(xnPoolPrepared(&G.p) == 1, "at least one block is prepared before the first batch");
  batch(&a, EP - 17, 0);                 // exactly the first block: the queue is empty again
  NEED(!G.q.free && G.p.added == 1, "one block should do");
  batch(&a, 0, 5); walk();               // a return into the empty queue
  batch(&a, 5, 0); walk();
  batch(&a, EP * 3 + 1, 0); walk();      // larger than a block
  NEED(G.p.largest == EP * 3 + 1, "largest");
  prepareAll();
  uint32_t ready = 0;
  for (uint32_t i = G.p.added; i < G.p.blocks; i++) ready += G.p.block[i].listed ? G.p.block[i].n : 0;
  NEED(ready >= G.p.largest, "the worker keeps enough for the largest batch");
  const uint32_t l0 = G.p.late;
  batch(&a, EP * 3 + 1, 0); NEED(G.p.late == l0, "prepared blocks were late");
  for (int i = 0; i < 6000; i++) {
    const uint32_t room = N - a.n;
    uint32_t w = rnd(&a, 40) ? rnd(&a, 60) : rnd(&a, 500), g = rnd(&a, 40) ? rnd(&a, 60) : rnd(&a, 500);
    if (w > room) w = room;
    batch(&a, w, g);
    if (rnd(&a, 2)) prepareAll();
    if (i % 16 == 0) walk();
    NEED(!G.p.promised, "a promise was left over");
    NEED(a.n + G.q.free == G.p.added_pages, "pages were lost");
  }
  NEED(G.p.added_pages < G.p.peak + EP, "%u pages added for a peak of %u", G.p.added_pages, G.p.peak);
  batch(&a, N - a.n, 0);                 // everything
  NEED(G.p.added == G.p.blocks && !G.q.free, "all blocks in, all pages out");
  for (int i = 0; i < 50; i++) { batch(&a, 0, 300); batch(&a, N - a.n, 0); }   // and on as the game's own queue
  batch(&a, 0, N); walk();
  NEED(G.q.free == N && !S.under_lock, "%llu extents were listed under the lock", (unsigned long long)S.under_lock);
}
// Two batches between check and take, in the worst order.
static void testPromise(void) {
  gameStart(); prepareAll();
  const uint32_t need = EP - 17;
  reserve(need); reserve(need);
  pthread_mutex_lock(&G.mu);
  for (uint32_t i = 0; i < 2 * need; i++) takeOne();
  pthread_mutex_unlock(&G.mu);
  xnPoolTaken(&G.p, need); xnPoolTaken(&G.p, need);
}
// While the request for an extent is under way: the memory lock is free, and the extent carries no mark.
static int g_seen;
static void duringRequest(void) {
  NEED(pthread_mutex_trylock(&S.mu) == 0, "the memory lock was held during a listing");
  NEED(!S.resident[7], "extent 7 was marked resident before its request came back");
  pthread_mutex_unlock(&S.mu); g_seen++;
}
static void testOrder(void) {
  sideReset();
  S.in_request = duringRequest;
  NEED(memListOne(&ops, 7) == 1 && S.resident[7] && S.covered[7], "not listed");
  NEED(memListOne(&ops, 7) == 0, "listed twice");
  S.in_request = NULL;
  memLateAdd(&S.late, 3); memLateAdd(&S.late, 3); memLateAdd(&S.late, 9);
  const uint32_t e[3] = {3, 7, 9};
  submit(e, 3);
  NEED(!S.late.n && !S.under_lock && g_seen, "a late extent was listed under the lock");
  const uint32_t f[1] = {11};
  submit(f, 1);
  NEED(S.under_lock == 1, "the check inside is the net, and counts");
}
static void *workerMain(void *u) {
  (void)u;
  for (;;) {
    pthread_mutex_lock(&G.mu); const int stop = G.stop; pthread_mutex_unlock(&G.mu);
    if (stop) return NULL;
    prepareAll(); usleep(50);
  }
}
static void *playerMain(void *u) {
  Player *p = u;
  for (int i = 0; i < 4000; i++) {
    uint32_t w = rnd(p, 90), room = N / 2 - p->n;
    batch(p, w > room ? room : w, rnd(p, 90));
    if (i % 64 == 0) { pthread_mutex_lock(&G.mu); walk(); pthread_mutex_unlock(&G.mu); }
  }
  return NULL;
}
static void testThreads(void) {
  static Player a, b;
  gameStart(); S.slow = 1; G.stop = 0;
  a = (Player){.seed = 11}; b = (Player){.seed = 12};
  pthread_t w, x, y;
  pthread_create(&w, NULL, workerMain, NULL);
  pthread_create(&x, NULL, playerMain, &a); pthread_create(&y, NULL, playerMain, &b);
  pthread_join(x, NULL); pthread_join(y, NULL);
  pthread_mutex_lock(&G.mu); G.stop = 1; pthread_mutex_unlock(&G.mu);
  pthread_join(w, NULL);
  walk();
  NEED(!G.p.promised && a.n + b.n + G.q.free == G.p.added_pages, "pages were lost");
  NEED(!S.under_lock, "%llu extents were listed under the lock", (unsigned long long)S.under_lock);
  if (a.taken_total < 50000 || b.taken_total < 50000) { fprintf(stderr, "too little happened\n"); _exit(2); }
  printf("two threads: %u pages taken, %u of %u blocks added, %u late, peak %u, listed under the lock %llu\n", a.taken_total + b.taken_total,
         G.p.added, G.p.blocks, G.p.late, G.p.peak, (unsigned long long)S.under_lock);
}
// What the GPU can reach. Its table has two addresses per page, the pool view's and the texture's. Any address may be
// used at any time: a shader works one out, a conversion of the texture memory was queued long before it runs. A mapped one
// must lie in a listed extent; one without a mapping reads zeros and reaches no memory.
static uint8_t g_view[N], g_tile[N];
static void gpuUse(const uint8_t *table, uint32_t i, const char *who) {
  if (table[i]) NEED(S.covered[G.pages[i] / EP], "%s reached page %u, whose heap is on no list", who, i);
}
static void mapView(uint32_t first, uint32_t n) {
  for (uint32_t i = first; i < first + n; i++) { submit(&(uint32_t){G.pages[i] / EP}, 1); g_view[i] = 1; }
}
static void testAnyAddress(void) {
  enum { CONV = 64 };
  static uint32_t held[N], conv[CONV];
  uint32_t n = 0, mapped = 0, empty = 0, pages = 0;
  Player r = {.seed = 21};
  gameStart(); memset(g_view, 0, sizeof g_view); memset(g_tile, 0, sizeof g_tile); memset(conv, 0, sizeof conv);
  for (int step = 0; step < 3000; step++) {
    if (rnd(&r, 3) == 0) prepareAll();
    uint32_t want = rnd(&r, 80), first = 0;
    if (want > N * 2 / 3 - n) want = N * 2 / 3 - n;
    const uint32_t more = xnPoolReserveView(&G.p, &G.q, &links, want, late, NULL, &first);
    mapView(first, more);
    for (uint32_t k = 0; k < want; k++) {   // the batch's own mappings, then a conversion is queued that reads the page
      const uint32_t i = held[n++] = takeOne();
      submit(&(uint32_t){G.pages[i] / EP}, 1);
      g_tile[i] = 1; pages++;
      NEED(g_view[i], "page %u is in use and has no address in the view: a shader that works one out reads zeros", i);
      conv[rnd(&r, CONV)] = i;
    }
    xnPoolTaken(&G.p, want);
    for (uint32_t k = rnd(&r, 80); k && n; k--) {   // given back while conversions that read it still wait
      const uint32_t at = rnd(&r, n), i = held[at];
      held[at] = held[--n]; giveOne(i);
      if (rnd(&r, 2)) g_tile[i] = 0;
    }
    for (int k = 0; k < 40; k++) {
      const uint32_t i = rnd(&r, N);
      gpuUse(g_view, i, "a shader's own address");
      if (g_view[i]) mapped++; else empty++;
    }
    for (int k = 0; k < 8; k++) { const uint32_t i = conv[rnd(&r, CONV)]; gpuUse(g_tile, i, "a queued conversion"); gpuUse(g_view, i, "a queued conversion"); }
  }
  if (pages < 20000 || mapped < 1000 || empty < 1000) { fprintf(stderr, "too little happened\n"); _exit(2); }
  NEED(xnPoolListedPages(&G.p) < N, "all of the pool is listed though a third was never used");
  for (uint32_t i = 0; i < N; i++) if (i >= addedEnd()) NEED(!g_view[i] && !g_tile[i], "page %u was never handed out and is mapped", i);
  printf("any address: %u in use, %u of %u pages listed, %u uses mapped, %u without a mapping\n", n, xnPoolListedPages(&G.p), N, mapped, empty);
}
// The extent loses its last page while the worker is listing it: it may go only afterwards, else a new heap gets the old one's mark.
static int g_swapped;
static void swapDuringRequest(void) { g_swapped += sReapAndMake(5); }
static void testListedHeapStays(void) {
  sideReset();
  S.in_request = swapDuringRequest;
  NEED(memListOne(&ops, 5) == 1, "not listed");
  S.in_request = NULL;
  submit(&(uint32_t){5}, 1);   // sees the mark and commits nothing
  NEED(!g_swapped && !g_pins[5], "the extent went while it was being listed");
  NEED(sReapAndMake(5), "the pin was left over");
}
// Which pages are in the queue, and what counts as a use of the view.
static void testUses(void) {
  uint64_t l[4] = {0};
  const uint32_t next[7] = {2, 9, 5, 9, 9, XN_POOL_END, 9};   // the queue 0, 2, 5
  for (uint32_t i = 0; i < 7; i++) l[i / 3] |= (uint64_t)next[i] << i % 3 * 21;
  const XnPoolQ q = {0, 5, 3}, torn = {0, 5, 2}, none = {XN_POOL_END, XN_POOL_END, 0};
  for (uint32_t i = 0; i < 7; i++) NEED(xnPoolQueued(&q, l, 7, i) == (i == 0 || i == 2 || i == 5), "page %u: in the queue or not", i);
  NEED(xnPoolQueued(&torn, l, 7, 6) == -1 && xnPoolQueued(&none, l, 7, 6) == 0, "a torn queue, an empty one");
  xnPoolViewUse(0x1000);
  NEED(!g_xn_pool_view_uses, "counted while the switch is off");
  g_xn_pool_view_lo = 0x100000; g_xn_pool_view_hi = 0x200000; g_xn_pool_view_added = 3;
  xnPoolViewUse(0xfffff); xnPoolViewUse(0x200000);
  g_xn_pool_view_mapping = 1; xnPoolViewUse(0x100000); g_xn_pool_view_mapping = 0;
  NEED(!g_xn_pool_view_uses && g_xn_pool_view_maps == 1, "our own mapping counted as a use");
  xnPoolViewUse(0x100000); xnPoolViewUseOf(XN_PV_DESC, 0x1fffff, 64);
  const XnPoolViewNote *n = &g_xn_pool_view_note[1];
  NEED(g_xn_pool_view_uses == 2 && g_xn_pool_view_kind[XN_PV_DESC] == 1 && n->ready && n->va == 0x1fffff && n->bytes == 64 && n->added == 3 && n->caller, "the note of a use");
  for (int i = 0; i < 40; i++) xnPoolViewUse(0x100000);
  NEED(g_xn_pool_view_uses == 42, "uses past the last note");
}
int main(void) {
  testUses(); testLayout(); testOrder(); testListedHeapStays(); testQueue(); testPromise(); testAnyAddress(); testThreads();
  puts("PASS test_pool_on_demand");
  return 0;
}
