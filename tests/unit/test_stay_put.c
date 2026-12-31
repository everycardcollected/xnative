// Pages that keep their address (src/app/xn_stay.h) on a model of the game's pager: its table, its queue of
// free pages, its function for a batch, what is really mapped on both sides, and a GPU that ends its work late. CPU only.
// tests/unit/stay_put.sh runs it as it is and with each planted fault (XN_STAY_PLANT), which must be found.
// exit 0: pass. 1: "FAULT FOUND: ...". 2: a run in which too little happened.
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include "xn_stay.h"

enum { NV = 700, NP = 420, NONE = -1 };
static void fault(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  fprintf(stderr, "FAULT FOUND: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
  va_end(ap); _exit(1);
}
#define NEED(c, ...) do { if (!(c)) fault(__VA_ARGS__); } while (0)
static uint64_t g_rng;
static uint32_t rnd(uint32_t n) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 20) % n; }

static struct {
  int table[NV], real[2][NV];           // the page the game's table has; the page really mapped on side A and B
  uint8_t want[NV];                     // the sides the game mapped, 0: not mapped, as the game sees it
  int queue[NP * 2]; uint32_t qh, qn;
  uint64_t used[NP];                    // arrival of the last GPU work on the page
  uint64_t arrival, ended;
  int holds[NV];                        // the game may choose the address only when nobody holds it
  uint64_t body_maps, body_unmaps;
} G;
static int mapped_anywhere(int p) { for (int v = 0; v < NV; v++) if (G.real[0][v] == p || G.real[1][v] == p) return v; return -1; }
static void q_put(int p) { G.queue[(G.qh + G.qn++) % (NP * 2)] = p; }
static uint32_t g_unmap(void *c, uint32_t v) { (void)c; const int p = G.table[v]; NEED(p != NONE, "address %u unmapped twice in the game's table", v); G.table[v] = NONE; return (uint32_t)p; }
static void g_drop(void *c, uint32_t v) { (void)c; NEED(G.holds[v] > 0, "a hold on %u is dropped twice", v); G.holds[v]--; }
static void g_set(void *c, uint32_t v, uint32_t p) {
  (void)c;
  NEED(G.used[p] <= G.ended, "page %u is used again while the GPU still works with it (%llu of %llu ended)", p, (unsigned long long)G.ended, (unsigned long long)G.used[p]);
  G.table[v] = (int)p;
}
static uint32_t g_get(void *c, uint32_t v) { (void)c; return G.table[v] == NONE ? XN_STAY_NONE : (uint32_t)G.table[v]; }

static void body(const uint32_t *cmd, uint32_t n) {   // +0xf2c470: the queue and the table first, then the mappings
  uint32_t c[3], got[3] = {0};
  xnStayCounts(cmd, n, c);
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t kind = cmd[i] >> 29, v0 = cmd[i] >> 8 & 0x1fffff, k = (cmd[i] & 0xff) + 1, side = xnStaySides(kind);
    if (side & 1) got[0] += k;
    if (side & 2) { got[1] += kind <= 2 ? k : 1; got[2]++; }
    for (uint32_t v = v0; v < v0 + k; v++) {
      int p;
      if (kind <= 2) {
        NEED(G.qn, "the queue ran empty");
        p = G.queue[G.qh]; G.qh = (G.qh + 1) % (NP * 2); G.qn--;
        G.table[v] = p; G.body_maps++;
      } else { q_put((int)g_unmap(NULL, v)); g_drop(NULL, v); p = NONE; G.body_unmaps++; }
      for (int s = 0; s < 2; s++) if (side & 1u << s) G.real[s][v] = p;
    }
  }
  NEED(!memcmp(c, got, sizeof c), "the counts are wrong");
}

static XnStay S;
static XnStayClock C;
static int ready(void *c, uint64_t a, uint64_t *t) { (void)c; if (a > G.arrival) return 0; *t = a; return rnd(4) != 0; }
static int ended(void *c, uint64_t t) { (void)c; return G.ended >= t; }
static int proven(void *c, uint32_t e) { (void)c; return xnStayProven(&C, e); }
static void edits(const XnStayList *l, int map) {
  for (uint32_t i = 0; i < l->n; i++) for (int s = 0; s < 2; s++) if (l->at[i].side & 1u << s) {
    NEED((G.real[s][l->at[i].v] == NONE) == map /* also catches an address edited twice */, "an edit that changes nothing at %u", l->at[i].v);
    G.real[s][l->at[i].v] = map ? (int)l->at[i].phys : NONE;
  }
}
static void batch(const uint32_t *cmd, uint32_t n, int keep) {
  const XnStayIo io = {NULL, g_unmap, g_drop, g_set, g_get, proven};
  xnStayPump(&C, &(XnStayGpu){NULL, ready, ended});
  const uint32_t epoch = keep ? xnStayEpochOpen(&C, G.arrival) : C.next - 1;
  NEED(xnStayBatch(&S, &io, cmd, n, keep, epoch), "batch refused");
  if (!keep) xnStayReclaim(&S, S.nkept);
  else if (G.qn + S.out.n < S.need) xnStayReclaim(&S, S.need - G.qn - S.out.n + rnd(20));
  edits(&S.out, 0);
  for (uint32_t i = 0; i < S.out.n; i++) {
    q_put((int)S.out.at[i].phys);
  }
  edits(&S.add, 1);
  for (uint32_t at = 0; at < S.ncmd; at += n) body(S.cmd + at, S.ncmd - at < n ? S.ncmd - at : n);
  xnStayRan(&S, &io);
}
static void check(void) {
  static uint8_t seen[NP];
  memset(seen, 0, sizeof seen);
  uint32_t live = 0;
  for (int v = 0; v < NV; v++) {
    NEED(!G.want[v] == (G.table[v] == NONE), "address %d: the game's table is wrong", v);
    if (!G.want[v]) {
      if (!(S.v[v].side & XN_STAY_KEPT)) NEED(G.real[0][v] == NONE && G.real[1][v] == NONE, "address %d is still mapped", v);
      continue;
    }
    const int p = G.table[v];
    NEED(!seen[p]++, "page %d is at two addresses", p);
    live++;
    for (int s = 0; s < 2; s++) {
      if (G.want[v] & 1 << s) NEED(G.real[s][v] == p, "address %d side %d shows page %d, not %d", v, s, G.real[s][v], p);
      else NEED(G.real[s][v] == NONE || G.real[s][v] == p, "address %d side %d shows a strange page", v, s);
    }
  }
  for (uint32_t i = 0; i < G.qn; i++) {
    const int p = G.queue[(G.qh + i) % (NP * 2)], at = mapped_anywhere(p);
    NEED(!seen[p]++, "page %d is in the queue and in use", p);
    NEED(at < 0, "page %d is in the queue and mapped at %d", p, at);
  }
  for (int v = 0; v < NV; v++) NEED(!G.want[v] || G.holds[v], "address %d is in use and nobody holds it", v);
  NEED(live + G.qn + S.nkept == NP, "%u pages lost", NP - live - G.qn - S.nkept);
}

static uint32_t emit(uint32_t *cmd, uint32_t *n, uint32_t kind, uint32_t v, uint32_t k) { cmd[(*n)++] = kind << 29 | v << 8 | (k - 1); return k; }
int main(void) {
  XnStayStats sum = {0};
  uint64_t together = 0;
  for (uint32_t run = 1; run <= 40; run++) {
    g_rng = run * 0x9e3779b97f4a7c15ull;
    memset(&G, 0, sizeof G); memset(&C, 0, sizeof C);
    for (int v = 0; v < NV; v++) G.table[v] = G.real[0][v] = G.real[1][v] = NONE;
    for (int p = 0; p < NP; p++) q_put(p);
    if (!xnStayInit(&S, NV, NP)) return 2;
    uint32_t live = 0;
    int keep = 1;
    for (int step = 0; step < 1500; step++) {
      if (!rnd(200)) keep = !keep;
      // the GPU: work on pages the game has mapped, ended some time later
      for (int i = 0; i < 6; i++) { const uint32_t v = rnd(NV); if (G.want[v]) G.used[G.table[v]] = ++G.arrival; }
      if (G.arrival > 60 && G.ended < G.arrival - 60) G.ended = G.arrival - 60;
      G.ended += rnd((uint32_t)(G.arrival - G.ended) + 1) / (1 + rnd(4));
      uint32_t cmd[16], n = 0, taken = 0;
      const uint32_t want = 1 + rnd(12);
      for (uint32_t i = 0; i < want; i++) {
        const uint32_t v = rnd(8) ? rnd(120) * 5 : rnd(NV), max = 1 + rnd(12);
        uint32_t k = 0;
        if (!G.want[v]) {
          if (G.holds[v] && rnd(3)) continue;   // the other third: someone else held the address and asks for it again
          while (k < max && v + k < NV && !G.want[v + k] && live + taken + k < NP - 60) k++;
          if (!k) continue;
          const uint32_t kind = rnd(3);
          emit(cmd, &n, kind, v, k);
          for (uint32_t j = v; j < v + k; j++) { G.want[j] = xnStaySides(kind); G.holds[j]++; }
          taken += k;   // returns in the same batch are not counted on, as in the game
          if (n < 15 && !rnd(12)) { emit(cmd, &n, kind + 3, v, k); memset(G.want + v, 0, k); together++; }
        } else {
          while (k < max && v + k < NV && G.want[v + k] == G.want[v]) k++;
          const uint8_t side = G.want[v];
          emit(cmd, &n, side == 3 ? 3 : side == 1 ? 4 : 5, v, k);
          memset(G.want + v, 0, k);
        }
      }
      if (n) batch(cmd, n, keep);
      live = 0;
      for (int v = 0; v < NV; v++) live += G.want[v] != 0;
      check();
    }
    NEED(!S.failed, "out of memory");
#define ADD(f) sum.f += S.s.f
    ADD(maps); ADD(hits); ADD(unproven); ADD(fresh); ADD(kept); ADD(passed); ADD(reclaimed); ADD(sides_added); ADD(odd); ADD(refused); ADD(empty);
    xnStayFree(&S);
  }
  // an address unmapped twice: the second time does nothing, and the page is still there for the next map
  memset(&G, 0, sizeof G); memset(&C, 0, sizeof C);
  g_rng = 7;
  for (int v = 0; v < NV; v++) G.table[v] = G.real[0][v] = G.real[1][v] = NONE;
  for (int p = 0; p < NP; p++) q_put(p);
  if (!xnStayInit(&S, NV, NP)) return 2;
  const uint32_t map5 = 5u << 8, unmap5 = 3u << 29 | 5u << 8;
  batch(&map5, 1, 1); G.want[5] = XN_STAY_AB; G.holds[5]++; check();
  const uint32_t kept = (uint32_t)G.table[5];
  batch(&unmap5, 1, 1); G.want[5] = 0; check();
  NEED(S.nkept == 1 && S.v[5].phys == kept, "the page of an unmapped address is not kept");
  const XnStayIo io = {NULL, g_unmap, g_drop, g_set, g_get, proven};
  NEED(xnStayBatch(&S, &io, &unmap5, 1, 1, xnStayEpochOpen(&C, G.arrival)), "batch refused");
  NEED(S.nkept == 1 && S.v[5].phys == kept, "unmapped twice, address 5 counts as kept with page %u, not %u", S.v[5].phys, kept);
  NEED(!S.ncmd && !S.out.n && S.s.refused == 1, "a second unmap is not refused");
  batch(&map5, 1, 1); G.want[5] = XN_STAY_AB; G.holds[5]++; check();
  xnStayFree(&S);
  // the epochs, filled up: the newest one waits for the last batch it stands for
  memset(&C, 0, sizeof C); memset(&G, 0, sizeof G);
  uint32_t e = 0;
  for (uint64_t a = 1; a <= XN_STAY_EPOCHS + 50; a++) e = xnStayEpochOpen(&C, a);
  G.arrival = XN_STAY_EPOCHS + 50; G.ended = XN_STAY_EPOCHS + 49; g_rng = 5;
  for (int i = 0; i < 9000; i++) xnStayPump(&C, &(XnStayGpu){NULL, ready, ended});
  NEED(!xnStayProven(&C, e) && xnStayProven(&C, e - 1), "a full list of epochs lets a page go early");
  G.ended++; xnStayPump(&C, &(XnStayGpu){NULL, ready, ended});
  NEED(xnStayProven(&C, e), "a full list of epochs never ends");
  printf("maps %llu: hits %llu, gpu not done %llu, fresh %llu; kept %llu passed %llu taken back %llu sides added %llu odd %llu refused %llu empty batches %llu, map and unmap together %llu\n",
         (unsigned long long)sum.maps, (unsigned long long)sum.hits, (unsigned long long)sum.unproven, (unsigned long long)sum.fresh, (unsigned long long)sum.kept,
         (unsigned long long)sum.passed, (unsigned long long)sum.reclaimed, (unsigned long long)sum.sides_added, (unsigned long long)sum.odd, (unsigned long long)sum.refused,
         (unsigned long long)sum.empty, (unsigned long long)together);
  if (sum.hits < 1000 || sum.unproven < 1000 || sum.reclaimed < 1000 || sum.sides_added < 1000 || !sum.empty || together < 100 || sum.odd || sum.refused) { puts("TOO LITTLE HAPPENED"); return 2; }
  // what keeping pages may cost: the game's need goes up and down, the pool grows in blocks and never gives any back
  uint32_t lumps = 0, held = 0;
  for (uint32_t seed = 1; seed <= 200; seed++) {
    enum { CAP = 16384, BLOCK = 1024, MOST = 99776, BATCH = 700 };
    g_rng = seed * 2654435761u | 1;
    uint32_t used = 0, kept = 0, free_ = 0, added = 0, peak = 0, at_tight = 0;
    for (int i = 0; i < 4000; i++) {
      const int tight = i >= 2000 && i < 3000;
      if (i == 2000) at_tight = added;
      const uint32_t wave = 20000 + (uint32_t)(i / 500 % 3) * 15000, need = 1 + rnd(BATCH);
      if (used + need < MOST && (used < wave || rnd(3) == 0)) {
        if (used + need > peak) peak = used + need;
        if (free_ < need) {
          uint32_t back = xnStayTakeBack(kept, CAP, tight, need - free_, MOST - added);
          if (back > kept) back = kept;
          lumps += back != 0; kept -= back; free_ += back;
          while (free_ < need && added < MOST) { const uint32_t b = MOST - added < BLOCK ? MOST - added : BLOCK; added += b; free_ += b; }
        }
        NEED(free_ >= need, "a batch runs out of pages although some are kept");
        free_ -= need; used += need;
      }
      const uint32_t gone = rnd(BATCH);
      if (gone <= used && (used > wave || rnd(3))) { used -= gone; kept += gone; }
      NEED(added <= peak + CAP + BATCH + BLOCK, "the pool grew past the game's own most and the limit");
      if (tight) { held++; NEED(added <= (at_tight > peak + BLOCK ? at_tight : peak + BLOCK), "the pool grew for kept pages while the Mac was short of memory"); }
    }
  }
  NEED(!xnStayTakeBack(5, 100, 0, 0, 9) && !xnStayTakeBack(5, 100, 1, 0, 9), "pages are taken back although nothing is missing");
  printf("limit: %u lumps taken back, %u batches while short of memory\n", lumps, held);
  if (lumps < 1000) { puts("TOO LITTLE HAPPENED"); return 2; }
  puts("PASS test_stay_put");
  return 0;
}
