// Pages taken out of the GPU's page table and filled again within one present (src/app/xn_refill.h).
#include "xn_refill.h"
#include <stdio.h>
static int bad;
static XnRefill r;
#define P 65536ull
#define IS(a, b) do { const unsigned long long a_ = (a), b_ = (b); if (a_ != b_) { bad++; fprintf(stderr, "FAIL line %d: %s is %llu, not %llu\n", __LINE__, #a, a_, b_); } } while (0)
static void out(uint64_t at, uint64_t n, uint64_t present) { xnRefillOut(&r, at * P, (at + n) * P, n, present); }
static void in(uint64_t at, uint64_t n, uint64_t present) { xnRefillIn(&r, at * P, (at + n) * P, n, 0, present); }
int main(void) {
  r.page = P;
  in(0, 8, 1); IS(r.back, 0); IS(r.in, 8);              // nothing was taken out
  out(0, 8, 1); IS(r.out, 8);
  in(4, 8, 2); IS(r.back, 4);                           // half of it, one present later
  in(8, 4, 2); IS(r.back, 4);                           // beside it
  in(0, 4, 2); IS(r.back, 8);                           // the other half
  in(0, 8, 2); IS(r.back, 8);                           // nothing is left
  out(100, 8, 5); in(100, 8, 7); IS(r.back, 8);         // two presents later: too late
  in(100, 8, 6); IS(r.back, 8);
  out(200, 4, 9); out(200, 4, 9); in(200, 4, 9); IS(r.back, 12);   // taken out twice, filled once
  xnRefillOut(&r, 300 * P, 310 * P, 2, 9); in(300, 10, 9); IS(r.back, 14);   // only two of the ten places had a page
  out(400, 4, 9); xnRefillIn(&r, 400 * P, 404 * P, 4, 3, 9); IS(r.back, 15); IS(r.swapped, 3);
  IS(r.lost, 0);
  for (uint32_t i = 0; i < XN_REFILL_RUNS; i++) out(1000 + i, 1, 20);
  IS(r.lost, 0);                                        // those pushed out are old
  out(5000, 1, 20); IS(r.lost, 1);
  in(1000, 1, 20); IS(r.back, 15);                      // forgotten
  in(1001, 1, 20); IS(r.back, 16);
  printf("xn_refill: %s\n", bad ? "WRONG" : "right");
  return bad != 0;
}
