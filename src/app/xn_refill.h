// xn_refill.h: [MAPS_REFILL], XNATIVE_MEMGATE=1. How many pages the game takes out of the GPU's page table, and how many of their places are
// filled again within one present: for those, one edit could replace two. Only the newest XN_REFILL_RUNS runs taken out are remembered;
// lost counts the pages of runs that were pushed out while they still could have been filled in time. Under the caller's lock.
#ifndef XN_REFILL_H
#define XN_REFILL_H
#include <stdint.h>
enum { XN_REFILL_RUNS = 256 };
typedef struct { uint64_t lo, hi, present, left; } XnRefillRun;   // places, in bytes; left: pages taken out and not filled again
typedef struct { XnRefillRun run[XN_REFILL_RUNS]; uint32_t next; uint64_t page, out, back, lost, swapped, in; } XnRefill;
// `pages` of the run [lo, hi) had a page and lose it.
static inline void xnRefillOut(XnRefill *r, uint64_t lo, uint64_t hi, uint64_t pages, uint64_t present) {
  XnRefillRun *x = &r->run[r->next++ % XN_REFILL_RUNS];
  if (x->left && present - x->present <= 1) r->lost += x->left;
  *x = (XnRefillRun){lo, hi, present, pages};
  r->out += pages;
}
// The run [lo, hi) gets pages: `pages` of them, `swapped` of these in the place of another page. Newest first, and a page fills one place only.
static inline void xnRefillIn(XnRefill *r, uint64_t lo, uint64_t hi, uint64_t pages, uint64_t swapped, uint64_t present) {
  r->in += pages; r->swapped += swapped;
  uint64_t can = pages - swapped;
  for (uint32_t k = 1; k <= XN_REFILL_RUNS && can; k++) {
    XnRefillRun *x = &r->run[(r->next - k) % XN_REFILL_RUNS];
    if (!x->left || x->hi <= lo || x->lo >= hi) continue;
    if (present - x->present > 1) { x->left = 0; continue; }
    uint64_t n = ((x->hi < hi ? x->hi : hi) - (x->lo > lo ? x->lo : lo)) / r->page;
    if (n > x->left) n = x->left;
    if (n > can) n = can;
    x->left -= n; can -= n; r->back += n;
  }
}
#endif
