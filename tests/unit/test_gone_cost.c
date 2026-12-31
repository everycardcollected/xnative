// What the record of taken pages (xn_gone_order.h) costs exec for each page that an edit unmaps or maps, how big it gets,
// and the slowest single edit. Real optimisation, no sanitizer. The page table is a flat array read as memGpuPageAt reads it. Times are only
// printed, since another program can disturb them; the test fails if the record is wrong.
// test_gone_cost [PAGES_PER_FRAME] also says what so many pages unmapped a frame would cost; the budget is 0.02 ms
#include "xn_gone_order.h"
#include <stdio.h>
#include <time.h>

enum { PAGES = 200000, ROUNDS = 20, NONE = 0xffffffffu };   // tm-pictures-x1 had 191,117 pages in use
static uint32_t *table;
static uint32_t at(void *self, uint64_t va) { (void)self; return __atomic_load_n(&table[va >> 16], __ATOMIC_ACQUIRE); }
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)((rng >> 11) % n); }

static int run(const char *what, uint32_t len, double *per) {   // edits of len pages, in random order over 16 areas of the guest's addresses
  XnGone g = {0};
  const uint32_t edits = PAGES / len;
  uint64_t *va = malloc(edits * sizeof *va), ns[3] = {0}, most = 0, by = 0;
  uint32_t (*volatile page_at)(void *, uint64_t) = at;
  if (!va) abort();
  for (uint32_t k = 0; k < edits; k++) va[k] = 0x800000ull + (uint64_t)(k % 16) * 0x70000ull + (uint64_t)(k / 16) * len;
  for (uint32_t k = edits; k-- > 1;) { const uint32_t o = rnd(k + 1); const uint64_t t = va[k]; va[k] = va[o]; va[o] = t; }
  for (uint32_t r = 0; r < ROUNDS; r++) {
    for (int unmaps = 1; unmaps >= 0; unmaps--) {
      const uint64_t t0 = now();
      for (uint32_t k = 0; k < edits; k++) {
        const uint64_t t = unmaps && !r ? now() : 0;
        by++;
        for (uint32_t p = 0; p < len; p++) xnGoneEdit(&g, va[k] + p, unmaps, unmaps && page_at(NULL, (va[k] + p) << 16) != NONE, by, by, by);
        if (t) { const uint64_t d = now() - t; if (d > most) most = d; }
      }
      ns[unmaps ? r != 0 : 2] += now() - t0;
      for (uint32_t k = 0; k < edits; k++) for (uint32_t p = 0; p < len; p++) table[va[k] + p] = unmaps ? NONE : k;
    }
  }
  const uint64_t n = (uint64_t)edits * len;
  int bad = g.taken != n * ROUNDS;
  for (uint32_t k = 0; k < edits; k++) for (uint32_t p = 0; p < len; p++) {
    const XnGonePage *x = xnGoneFind(&g, va[k] + p);
    bad |= !x || x->by != (uint32_t)(by - 2u * edits + k + 1u);
  }
  per[0] = (double)ns[0] / (double)n; per[1] = (double)ns[1] / (double)(n * (ROUNDS - 1));
  printf("%-22s unmap %5.1f ns a page the first time, %5.1f after; map %5.1f; slowest first edit %6.1f us; table %llu KiB for %llu pages%s\n", what, per[0], per[1],
         (double)ns[2] / (double)(n * ROUNDS), (double)most / 1e3, (unsigned long long)(g.chunks * XN_GONE_CHUNK * sizeof(XnGonePage) >> 10), (unsigned long long)n, bad ? "  FAIL: the record is wrong" : "");
  xnGoneFree(&g); free(va);
  return bad;
}
int main(int argc, char **argv) {
  if (!(table = calloc(1u << 24, sizeof *table))) return 2;   // only what is written takes memory
  double per[2], worst = 0;
  int bad = 0;
  const struct { const char *what; uint32_t len; } how[] = {{"edits of 1 page:", 1}, {"edits of 16 pages:", 16}, {"edits of 256 pages:", 256}};
  for (uint32_t k = 0; k < 3; k++) { bad |= run(how[k].what, how[k].len, per); if (per[0] > worst) worst = per[0]; if (per[1] > worst) worst = per[1]; }
  printf("at %.1f ns a page 0.02 ms is %.0f pages unmapped in every frame\n", worst, 20000.0 / worst);
  if (argc == 2) { const double n = atof(argv[1]); printf("%.1f pages a frame: %.5f ms\n", n, n * worst / 1e6); }
  printf("test_gone_cost: %s\n", bad ? "FAILED" : "right");
  return bad;
}
