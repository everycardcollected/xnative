// The counts of src/exec/xn_tm_cost.c. CPU only, with a frame number the test sets.
#include "xn_tm_cost.h"
#include "xn_tm.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const XnTmCost *_Atomic g_xn_tm_cost;
static _Atomic uint64_t g_frame = 100;
uint64_t xnProf3dFrame(void) { return g_frame; }

static char out[4096];
static uint64_t f3d = 100;
static const XnTmTimes *times;
static const char *lines(uint64_t frames) {
  const int n = xnTmCostFormat(out, sizeof out, f3d += frames, times);
  if (n <= 0 || (size_t)n >= sizeof out) { fprintf(stderr, "FAIL: %d characters\n", n); exit(1); }
  return out;
}
#define HAS(s) do { if (!strstr(out, " " s)) { fprintf(stderr, "FAIL line %d: no '%s' in\n%s\n", __LINE__, s, out); exit(1); } } while (0)
enum { P = 16384 };

static void *hammer(void *arg) {
  const XnTmCost *c = xnTmCost();
  const uint32_t me = (uint32_t)(uintptr_t)arg;
  for (uint32_t i = 0; i < 20000; i++) {
    c->open(i & 1 ? XN_COST_MARK : XN_COST_GUARD);
    for (uint32_t k = 0; k < 3; k++) c->call((uint64_t)(i + k * 2) * P, 1, 1, 10);
    c->close();
    c->open(XN_COST_GRANT); c->call(0, 1, 3, 10); c->close();
    c->armed(XN_COST_GUARD, i % 64, 1u << (me & 3)); c->wrote(XN_COST_GUARD, i % 64, 15);
    c->step(XN_COST_HOLD, me);
    if (!me && i % 100 == 0) g_frame++;
  }
  return NULL;
}

int main(void) {
  if (xnTmCost()) return 1;
  xnTmCostOn();
  const XnTmCost *c = xnTmCost();
  if (!c) return 1;
  lines(1);
  if (strstr(out, "submits=")) { fprintf(stderr, "FAIL: the owner's times without an owner\n"); return 1; }

  // One operation, two frames: [0,2) [2,3) touch; [5,6) is near [2,3); [6,7) touches but wants other rights; [100,101) is far. Any order.
  c->open(XN_COST_GUARD);
  c->call(100 * P, 1, 1, 1000000); c->call(2 * P, 1, 1, 1000000); c->call(6 * P, 1, 0, 1000000); c->call(0, 2, 1, 5000000); c->call(5 * P, 1, 1, 0);
  c->close();
  c->open(XN_COST_GUARD); c->call(3 * P, 1, 1, 0); c->close();   // another operation: joins nothing of the first
  c->call(4 * P, 7, 1, 0);                                       // outside of all: a map edit
  c->open(XN_COST_MARK);                                         // a sync with two marks, and a fault in between
  c->open(XN_COST_MARK); c->call(20 * P, 1, 1, 0); c->close();
  c->open(XN_COST_GRANT); c->call(21 * P, 1, 1, 0); c->close();
  c->open(XN_COST_MARK); c->call(21 * P, 1, 1, 0); c->close();
  c->close();
  lines(2);
  HAS("guard=3.0/3.5/4.0000/5.000"); HAS("guard_touching=0.5"); HAS("guard_near=0.5");
  HAS("mark=1.0/1.0/"); HAS("mark_touching=0.5"); HAS("mark_near=0.0"); HAS("grant=0.5/0.5/"); HAS("other=0.5/3.5/"); HAS("not_looked_at=0.0");

  // Part 1 of page 7 in ten frames in a row, twice in each: once in the same frame, and protected again for the next one.
  c->armed(XN_COST_GUARD, 7, 2);
  for (int i = 0; i < 10; i++) {
    g_frame++;
    c->wrote(XN_COST_GUARD, 7, 15);
    c->armed(XN_COST_GUARD, 7, 2); c->wrote(XN_COST_GUARD, 7, 2);
    c->wrote(XN_COST_GUARD, 7, 2);   // not protected: nothing
    c->armed(XN_COST_GUARD, 7, 2);
  }
  lines(1);
  HAS("guard_armed=21.0"); HAS("guard_again=10.0/10.0/0.0"); HAS("guard_of8=1.0/1.0/1.0/1.0/1.0/1.0/1.0/3.0"); HAS("mark_again=0.0/0.0/0.0");
  g_frame += 2; c->wrote(XN_COST_GUARD, 7, 2);           // two frames later: not one that an open page would have saved
  g_frame += 3; c->armed(XN_COST_GUARD, 7, 2); c->wrote(XN_COST_GUARD, 7, 2);   // three of the last eight, by the one five frames ago
  lines(1);
  HAS("guard_again=1.0/0.0/1.0"); HAS("guard_of8=0.0/0.0/0.0/1.0/0.0/0.0/0.0/0.0");
  g_frame += 8; c->armed(XN_COST_MARK, 7, 2); c->armed(XN_COST_GUARD, 7, 2); c->wrote(XN_COST_GUARD, 7, 2); // the old ones have gone
  c->armed(XN_COST_GUARD, 1u << 22, 15); c->wrote(XN_COST_GUARD, 0xffffffffu, 15);  // no such page
  lines(1);
  HAS("guard_of8=1.0/0.0/0.0/0.0/0.0/0.0/0.0/0.0"); HAS("mark_armed=1.0"); HAS("mark_again=0.0/0.0/0.0");

  // More calls than a list holds: all are looked at but the pair where it was cut.
  c->open(XN_COST_GUARD); for (uint32_t i = 0; i < 4096; i++) c->call((uint64_t)i * P, 1, 1, 0); c->close();
  lines(1); HAS("guard=4096.0/4096.0/"); HAS("guard_touching=4094.0");

  // The owner's times: the difference per frame, and the longest as it is.
  XnTmTimes t = {.n = {24, 6}}; times = &t;
  t.ns[0][XN_TM_T_PROTECT] = 4000000; t.max_ns[0][XN_TM_T_PROTECT] = 1500000; t.ns[1][XN_TM_T_EARLIER] = 1000000;
  lines(2); HAS("submits=12.00"); HAS("protect=2.0000/1.500"); HAS("other_syncs=3.00"); HAS("o_earlier=0.5000/0.000");
  t.max_ns[0][XN_TM_T_PROTECT] = 0; lines(2); HAS("submits=0.00"); HAS("protect=0.0000/0.000");
  c->step(XN_COST_REPORT, 3000000); c->step(XN_COST_REPORT, 1000000); lines(2); HAS("report=1.00/2.0000/3.000"); lines(2); HAS("report=0.00/0.0000/0.000");

  // The longest lines the game can print fit into its 2560 characters.
  memset(&t, 0, sizeof t);
  for (int k = 0; k < 2; k++) { t.n[k] = 30000000; for (int i = 0; i < XN_TM_T_STEPS; i++) t.ns[k][i] = 30000000000000ull, t.max_ns[k][i] = 1000000000000ull; }
  for (int i = 0; i < XN_COST_STEPS; i++) c->step(i, 1000000000000ull);
  if (strlen(lines(1)) > 2000) { fprintf(stderr, "FAIL: %zu characters\n", strlen(out)); return 1; }

  pthread_t th[4];
  lines(1);
  for (uintptr_t i = 0; i < 4; i++) pthread_create(&th[i], NULL, hammer, (void *)i);
  for (int i = 0; i < 200; i++) xnTmCostFormat(out, sizeof out, ++f3d, times);
  for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
  puts("test_xn_tm_cost: all passed");
  return 0;
}
