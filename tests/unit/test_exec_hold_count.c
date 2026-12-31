// [MAPS_EARLY] (exec_maps_hold.h) counts what a conflict flush sent early: random guests that unmap ranges, map
// them again and free pages, over a page table and an epoch of this file, next to a record kept page by page. CPU only, no exec: the
// calls of it that the hold makes are below. test_exec_hold_count [SEEDS]: exit 1 at the first sum that differs.
// `make exec_hold_count` also plants faults in copies of the header; each must be seen.
#include "exec_maps_hold.h"
#include <stdio.h>

enum { VAS = 96, PHYS = 4096, REQS = 400, STEPS = 600 };
static uint32_t g_gpt[VAS], g_along, g_kind;
static uint64_t g_arrived, g_met;   // everything that arrived up to g_met is done
uint64_t execArrivals(Exec *e) { (void)e; return g_arrived; }
int execIsDead(Exec *e) { (void)e; return 0; }
int execMapsLiveNarrowOn(Exec *e) { (void)e; return 1; }
int execMapsEpochReady(Exec *e, uint64_t A, uint64_t *E) { (void)e; *E = A; return A <= g_met; }
int execMapsEpochEnded(Exec *e, uint64_t E) { (void)e; return E <= g_met; }
void execMapsEpochNote(Exec *e, int why, uint64_t ns) { (void)e; (void)why; (void)ns; }
void execMapsEpochBound(Exec *e, const ExecMap *maps, uint64_t A) { (void)e; (void)maps; (void)A; }
void execMapsEpochEarly(uint32_t along, uint8_t kind) { g_along = along; g_kind = kind; }

// The record. A request is held (1), sent early with ranges not hit (2), or settled (0).
typedef struct { int state, why, spoiled, counted; uint32_t along, n, va[24], len[24], pg[24][3], going[24], lo, hi; uint64_t A, pres; } Req;
static Req g_req[REQS];
static uint32_t g_nreq, g_bad;
static XnMapsHoldEarly g_want[XN_EARLY_N];
static uint64_t g_rng;
static uint32_t rnd(uint32_t n) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)((g_rng >> 11) % n); }
static uint32_t page_at(void *self, uint64_t va) { (void)self; return g_gpt[va / MEM_PAGE]; }
static int send_cb(void *host, XnMapsHoldItem *it, int proven) {
  (void)host;
  const Req *r = it->ctx;
  const uint32_t kind = proven || !r->counted ? 0u : r->why == XN_EARLY_BETWEEN ? 2u : 1u;   // what exec is told with this send
  if (g_kind != kind || (kind && g_along != r->along)) g_bad = 1;
  for (uint32_t i = 0; i < it->nmaps; i++)
    for (uint32_t k = 0; k < it->maps[i].pages; k++) g_gpt[it->maps[i].va / MEM_PAGE + k] = MEM_NONE;
  xnMapsHoldItemFini(it); free(it);
  return 1;
}
static int hits(const Req *r, uint32_t i, int pages, uint32_t first, uint32_t last) {
  for (uint32_t k = 0; k < r->len[i]; k++) {
    const uint32_t x = pages ? r->pg[i][k] : r->va[i] + k;
    if (x >= first && x <= last) return 1;
  }
  return 0;
}
static void settle(int pump, uint64_t pres) {   // what is met, or (a pump) too old
  for (uint32_t q = 0; q < g_nreq; q++) {
    Req *r = &g_req[q];
    if (!r->state) continue;
    const int met = r->A <= g_met, old = pump && pres - r->pres >= XN_MAPS_HOLD_PATIENCE;
    if (!met && !old) continue;
    if (r->state == 2) {
      for (uint32_t i = 0; i < r->n; i++) if (r->going[i]) g_want[r->why].fate[met ? XN_FATE_KEPT : XN_FATE_OLD]++;
      g_want[r->why].saved += met && r->why == XN_EARLY_BETWEEN && !r->spoiled;
    }
    if (r->state == 2 || pump) r->state = 0;
  }
}
static void conflict(int pages, uint32_t first, uint32_t last) {
  settle(0, 0);
  for (uint32_t q = 0; q < g_nreq; q++) {   // ranges that went along before
    Req *r = &g_req[q];
    if (r->state != 2) continue;
    uint32_t left = 0;
    for (uint32_t i = 0; i < r->n; i++) {
      if (r->going[i] && hits(r, i, pages, first, last)) { r->going[i] = 0; r->spoiled = 1; g_want[r->why].fate[XN_FATE_LATER]++; }
      left += r->going[i];
    }
    if (!left) r->state = 0;
  }
  for (uint32_t q = 0; q < g_nreq; q++) {   // held ones
    Req *r = &g_req[q];
    if (r->state != 1) continue;
    uint32_t hit = 0, hp = 0, ap = 0;
    for (uint32_t i = 0; i < r->n; i++) {
      r->going[i] = !hits(r, i, pages, first, last);
      if (r->going[i]) ap += r->len[i]; else { hit++; hp += r->len[i]; }
    }
    if (pages ? !(first <= r->hi && r->lo <= last) : !hit) continue;
    if (r->A <= g_met) { r->state = 0; continue; }   // proven
    r->why = pages ? hit ? XN_EARLY_PAGE : XN_EARLY_BETWEEN : XN_EARLY_VA;
    XnMapsHoldEarly *w = &g_want[r->why];
    w->reqs++; w->hit += hit; w->hit_pages += hp; w->along += r->n - hit; w->along_pages += ap;
    r->state = r->n > hit ? 2 : 0;
    r->along = r->n - hit; r->counted = 1;
  }
}
static int run(uint64_t seed) {
  g_rng = seed * 0x9E3779B97F4A7C15ull + 1u; g_nreq = 0; g_bad = 0; g_arrived = 100; g_met = 100; g_kind = 0;
  memset(g_want, 0, sizeof g_want);
  XnMapsHold h;
  xnMapsHoldInit(&h, NULL, send_cb, NULL);
  h.page_at = page_at;
  uint64_t pres = 0;
  for (uint32_t v = 0; v < VAS; v++) g_gpt[v] = rnd(PHYS);
  for (uint32_t s = 0; s < STEPS && !g_bad; s++) {
    const uint32_t what = rnd(16);
    if (what < 4 && g_nreq < REQS && h.n < XN_MAPS_HOLD_MAX && h.nrest < XN_MAPS_HOLD_MAX / 2) {   // unmap some mapped ranges
      Req *r = &g_req[g_nreq];
      memset(r, 0, sizeof *r);
      r->lo = UINT32_MAX;
      uint8_t held[VAS] = {0};
      for (XnMapsHoldItem *it = h.head; it; it = it->next)
        for (uint32_t i = 0; i < it->nmaps; i++) memset(held + it->maps[i].va / MEM_PAGE, 1, it->maps[i].pages);
      ExecMap m[24];
      const uint32_t want = 1 + rnd(24);
      for (uint32_t v = rnd(8); v + 3 < VAS && r->n < want; v += 4 + rnd(6)) {
        const uint32_t len = 1 + rnd(3);
        int ok = 1;
        for (uint32_t k = 0; k < len; k++) ok &= g_gpt[v + k] != MEM_NONE && !held[v + k];
        if (!ok) continue;
        for (uint32_t k = 0; k < len; k++) {
          const uint32_t p = r->pg[r->n][k] = g_gpt[v + k];
          if (p < r->lo) r->lo = p;
          if (p > r->hi) r->hi = p;
        }
        r->va[r->n] = v; r->len[r->n] = len;
        m[r->n++] = (ExecMap){(uint64_t)v * MEM_PAGE, 0, len};
      }
      if (!r->n) continue;
      XnMapsHoldItem *it = calloc(1, sizeof *it);
      if (!it || !xnMapsHoldItemInit(it, m, r->n, 0, r)) return 0;
      it->has_pg = 1; it->pg_min = r->lo; it->pg_max = r->hi;
      r->A = g_arrived; r->pres = pres; r->state = 1; g_nreq++;
      xnMapsHoldLock(&h);
      (void)xnMapsHoldAppendLocked(&h, it, pres);
      xnMapsHoldUnlock(&h);
    } else if (what < 9) {   // the guest maps a range
      const uint32_t v = rnd(VAS - 4), n = 1 + rnd(4);
      const uint64_t lo = (uint64_t)v * MEM_PAGE, hi = lo + (uint64_t)n * MEM_PAGE;
      conflict(0, v, v + n - 1u);
      xnMapsHoldSeen(&h, lo, hi, 0, 0);
      (void)xnMapsHoldFlushVa(&h, &lo, &hi, 1);
      for (uint32_t k = 0; k < n; k++) g_gpt[v + k] = rnd(PHYS);
    } else if (what < 11) {   // the guest frees pages: some of the table's, or any
      const uint32_t x = g_gpt[rnd(VAS)], p = rnd(2) && x != MEM_NONE ? x : rnd(PHYS), n = 1 + rnd(8);
      conflict(1, p, p + n - 1u);
      xnMapsHoldSeen(&h, 0, 0, p, n);
      (void)xnMapsHoldFlushPages(&h, p, n);
    } else if (what < 14) g_arrived += 1 + rnd(3);
    else if (what < 15) g_met += rnd((uint32_t)(g_arrived - g_met) + 1u);
    else {
      pres++;
      settle(1, pres);
      (void)xnMapsHoldPump(&h, pres, -1);
    }
    if (!g_bad && memcmp(h.early, g_want, sizeof g_want)) g_bad = 2;
  }
  uint32_t left = 0;
  for (uint32_t q = 0; q < g_nreq; q++) left += g_req[q].state == 2;
  if (!g_bad && left != h.nrest) g_bad = 3;
  const uint32_t bad = g_bad;
  h.page_at = NULL;
  for (uint32_t q = 0; q < g_nreq; q++) g_req[q].counted = 0;
  (void)xnMapsHoldFlushAll(&h, EXEC_MEP_WHY_EXIT);
  xnMapsHoldDestroy(&h);
  g_bad = bad;
  return !bad;
}
int main(int argc, char **argv) {
  const uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 10) : 2000;
  XnMapsHoldEarly sum[XN_EARLY_N] = {0};
  for (uint64_t s = 1; s <= n; s++) {
    if (!run(s)) { printf("exec hold count: seed %llu differs (%u)\n", (unsigned long long)s, g_bad); return 1; }
    for (uint32_t k = 0; k < sizeof sum / (sizeof(uint64_t)); k++) ((uint64_t *)sum)[k] += ((uint64_t *)g_want)[k];
  }
  int ok = 1;   // every case came up
  for (int k = 0; k < XN_EARLY_N; k++) {
    const XnMapsHoldEarly *w = &sum[k];
    printf("  why %d: reqs %llu hit %llu along %llu kept %llu later %llu old %llu saved %llu\n", k, (unsigned long long)w->reqs, (unsigned long long)w->hit,
           (unsigned long long)w->along, (unsigned long long)w->fate[0], (unsigned long long)w->fate[1], (unsigned long long)w->fate[2], (unsigned long long)w->saved);
    ok &= w->reqs && w->along && w->fate[0] && w->fate[1] && w->fate[2] && (k == XN_EARLY_BETWEEN ? w->saved && !w->hit : w->hit != 0);
  }
  printf("exec hold count: %llu seeds, %s\n", (unsigned long long)n, ok ? "PASS" : "FAIL (a case never came up)");
  return !ok;
}
