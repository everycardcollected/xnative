// The rule of gfx_read_hold.h against a small model of the way it works: a hold shows in the jobs' waits four turns later.
#include <assert.h>
#include <stdio.h>
#include "gfx_read_hold.h"
typedef struct { double held, empty; unsigned most; } Out;
static Out run(const unsigned *wait, unsigned n, unsigned slack, unsigned reserve) {
  GfxReadHold s = {0}; unsigned h[4] = {0}; Out o = {0};
  for (unsigned i = 0; i < n; i++) {
    const unsigned acts = h[i & 3] > slack ? h[i & 3] - slack : 0u, w = wait[i];
    if (acts > w) o.empty += acts - w;
    o.held += h[i & 3];
    h[i & 3] = gfxReadHoldTurn(&s, w > acts ? w - acts : 0u, reserve);
    if (h[i & 3] > o.most) o.most = h[i & 3];
  }
  o.held /= n; o.empty /= n; return o;
}
int main(void) {
  static unsigned w[2000];
  for (unsigned i = 0; i < 2000; i++) w[i] = 17000 + (i * 7919u) % 3000u;          // a steady heavy scene
  Out o = run(w, 2000, 0, 4000); printf("steady: held %.0f us, empty %.1f\n", o.held, o.empty); assert(o.held > 10000 && o.held < 14500 && o.empty < 1);
  o = run(w, 2000, 10000, 4000); printf("waiting inside the game first: held %.0f us, empty %.1f\n", o.held, o.empty); assert(o.held > 18000 && o.most <= GFX_RH_MOST_US && o.empty < 1);
  for (unsigned i = 0; i < 2000; i++) w[i] = i % 500 < 250 ? 18000 : 3000;         // heavy and light stretches: it gives way soon
  o = run(w, 2000, 0, 4000); printf("in turns: held %.0f us, empty %.1f\n", o.held, o.empty); assert(o.held > 4000 && o.empty < 400);
  for (unsigned i = 0; i < 2000; i++) w[i] = i % 100 ? 18000 : 0;                  // single stumbles: not thrown away
  o = run(w, 2000, 0, 4000); printf("stumbles: held %.0f us, empty %.1f\n", o.held, o.empty); assert(o.held > 7000 && o.empty < 250);
  for (unsigned i = 0; i < 2000; i++) w[i] = i % 11 ? 18000 : 5000;                // room, but never for long enough
  o = run(w, 2000, 0, 4000); printf("never calm: held %.0f us\n", o.held); assert(o.held < 1);
  for (unsigned i = 0; i < 2000; i++) w[i] = 0;                                    // the game itself is the limit
  o = run(w, 2000, 0, 4000); assert(o.held < 1 && !o.most);
  GfxReadHold s = {.hold_us = 5000, .calm = 9}; assert(gfxReadHoldTurn(&s, UINT32_MAX, 4000) == 5000 && !s.calm);
  s = (GfxReadHold){.hold_us = 12000};                                             // one shortage is answered once, until the shorter hold can show
  for (int i = 0; i < GFX_RH_DELAY; i++) assert(gfxReadHoldTurn(&s, 0, 4000) == 8000);
  assert(gfxReadHoldTurn(&s, 0, 4000) == 4000);
  gfxReadHoldJob(1., 1.02); gfxReadHoldJob(1., 1.01); gfxReadHoldJob(1., 1.03);
  assert(atomic_load(&g_xn_read_hold_least) > 9990 && atomic_load(&g_xn_read_hold_least) < 10010);
  gfxReadHoldJob(2., 1.); assert(!atomic_load(&g_xn_read_hold_least));
  puts("PASS test_read_hold"); return 0;
}
