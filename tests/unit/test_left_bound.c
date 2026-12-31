// src/exec/xn_left_bound.h. test_left_bound.py plants a fault at a time.
#include <stdio.h>
#include "xn_left_bound.h"
static int bad;
#define IS(a, b) do { const unsigned long long x_ = (a), y_ = (b); if (x_ != y_) { bad = 1; printf("FAIL line %d: %s is %llu, not %llu\n", __LINE__, #a, x_, y_); } } while (0)
int main(void) {
  XnLeft l = {0};
  IS(xnLeftBound(&l, 0xffff, 1, 7, 2), XN_LEFT_NONE);
  xnLeftAdd(&l, 1, 0, 0x10000, 0x4000);
  IS(xnLeftBound(&l, xnLeftShows(0, 10, 0, 10), 5, 70, 1), XN_LEFT_SHOWN);    // at once, not from the next one on
  IS(xnLeftBound(&l, xnLeftShows(0, 10, 2, 10), 5, 71, 2), XN_LEFT_HIDDEN);   // by level: the rows show coarser ones
  IS(xnLeftBound(&l, xnLeftShows(0, 1, 0, 10), 6, 72, 2), XN_LEFT_HIDDEN);    // a view of level 0 alone
  IS(xnLeftBound(&l, xnLeftShows(1, 1, 0, 10), 6, 73, 2), XN_LEFT_SHOWN);
  IS(xnLeftBound(&l, xnLeftShows(1, 1, 0, 10), 6, 73, 2), XN_LEFT_SHOWN);
  IS(l.tickets[1], 3); IS(l.frames[1], 2); IS(l.first[1], 5); IS(l.last[1], 6); IS(l.shader[1], 70); IS(l.stage[1], 1); IS(l.seen[1], 2);
  IS(l.tickets[2], 2); IS(l.frames[2], 2); IS(l.shader[2], 71); IS(l.seen[2], 2);
  xnLeftAdd(&l, 1, 0, 0x10000, 0x4000); IS(l.n, 1);    // left out again
  xnLeftAdd(&l, 1, 1, 0x20000, 0x4000); xnLeftAdd(&l, 0, 0, 0x0, 0x4000); IS(l.levels, 3);
  xnLeftFilled(&l, 1, 0, 0x14000, 0x4000); IS(l.n, 3);   // its neighbour
  xnLeftFilled(&l, 2, 0, 0x10000, 0x4000); IS(l.n, 3);   // another level of the same bytes
  xnLeftFilled(&l, 1, 1, 0x10000, 0x4000); IS(l.n, 3);   // another slice
  xnLeftFilled(&l, 1, 0, 0x10000, 0x10000); IS(l.n, 2); IS(l.levels, 3);
  xnLeftFilled(&l, 1, 0, 0, 0); IS(l.n, 1); IS(l.levels, 1);   // a copy into the level
  IS(xnLeftBound(&l, xnLeftShows(1, 9, 0, 10), 7, 1, 1), XN_LEFT_HIDDEN);
  xnLeftFilled(&l, 0, 0, 0, 0x4000); IS(l.levels, 0);
  IS(xnLeftBound(&l, 0xffff, 8, 1, 1), XN_LEFT_NONE);
  IS(xnLeftShows(0, 4, 2, 8), 0xc); IS(xnLeftShows(0, 2, 4, 8), 0x10); IS(xnLeftShows(9, 2, 4, 8), 0x80); IS(xnLeftShows(0, 4, 0, 0), 0); IS(xnLeftShows(0, 16, 0, 16), 0xffff);
  free(l.part);
  printf(bad ? "FAILED\n" : "PASS\n");
  return bad;
}
