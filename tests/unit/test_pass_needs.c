// src/exec/xn_pass_needs.h. Simpler rules stand here and have to be found wrong.
#include <stdio.h>
#include "xn_pass_needs.h"
static int bad;
#define IS(a, b) do { const unsigned long long x_ = (a), y_ = (b); if (x_ != y_) { bad = 1; printf("FAIL line %d: %s is %llu, not %llu\n", __LINE__, #a, x_, y_); } } while (0)
static uint32_t old_needs(int test, int write, int ro, int bounds) { (void)bounds; return write && !ro ? XN_DEPTH_LOAD | XN_DEPTH_KEEP : test ? XN_DEPTH_LOAD : 0u; }
static int old_reads(const ExecCopy *c, ExecHandle base, ExecHandle (*canon)(ExecHandle)) {
  return c->kind != EXEC_COPY_MEMORY && c->kind != EXEC_COPY_FILL && c->from_texture && canon(c->from_texture) == base;
}
static ExecHandle canon(ExecHandle h) { return h >= 100u ? h - 100u : h; }   // 100 + n: a view of n
int main(void) {
  enum { L = XN_DEPTH_LOAD, K = XN_DEPTH_KEEP };
  ExecRaster r = {.depth_bounds = {0, 1}};
  IS(xnBoundsTest(&r), 0);
  r.depth_bounds[0] = 0.25f; IS(xnBoundsTest(&r), 1);
  r.depth_bounds[0] = 0; r.depth_bounds[1] = 0.5f; IS(xnBoundsTest(&r), 1);
  // The bounds test alone: loaded, and stored unless a shader may be sampling it.
  IS(xnDepthNeeds(0, 0, 0, 1), L | K);
  IS(xnDepthNeeds(0, 0, 1, 1), L);
  IS(old_needs(0, 0, 0, 1), 0);   // the fault
  // Every pass without one: as before.
  for (int i = 0; i < 8; i++) {
    const int test = i & 1, write = i >> 1 & 1, ro = i >> 2 & 1;
    if (write && !test) continue;   // a write needs DepthEnable
    IS(xnDepthNeeds(test, write, ro, 0), old_needs(test, write, ro, 0));
    if (test) IS(xnDepthNeeds(test, write, ro, 1), old_needs(test, write, ro, 1));   // with a depth test besides, too
  }
  // The upscaler: colour 1, output 2, depth 3, motion 4, reactive 5, and a time in the upper half of to_va.
  ExecCopy c = {.kind = EXEC_COPY_SCALE, .from_texture = 1, .to_texture = 2, .from_va = 103ull | 4ull << 32, .to_va = 5ull | 0x41855555ull << 32};
  for (ExecHandle h = 1; h <= 6; h++) IS(xnCopyReads(&c, h, canon), h != 2 && h != 6);
  IS(xnCopyReads(&c, 0x41855555u, canon), 0);
  for (ExecHandle h = 3; h <= 5; h++) IS(old_reads(&c, h, canon), 0);   // the fault
  c.to_va = 0x41855555ull << 32; IS(xnCopyReads(&c, 5, canon), 0);      // no reactive picture
  // In every other copy these fields are addresses, not pictures.
  for (uint32_t k = EXEC_COPY_MEMORY; k < EXEC_COPY_SCALE; k++) {
    c.kind = k;
    for (ExecHandle h = 1; h <= 6; h++) IS(xnCopyReads(&c, h, canon), old_reads(&c, h, canon));
  }
  puts(bad ? "FAILED" : "PASS pass_needs");
  return bad;
}
