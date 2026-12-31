// test_rt_keep.c: what of a ray object may be let go, and when. A small model of exec_rt.m without a GPU; the decisions are the real ones from
// exec_rt_prebuild.h and exec_rt_over.h. Every case also runs with the rule as it was before, and that one has to fail.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "exec_rt_prebuild.h"
#include "exec_rt_over.h"

enum { BEFORE = 0, NOW = 1 };

// 1. Making room for a copy must not throw out the object that is being copied.
typedef struct { uint64_t va, span, gen; uint32_t used, built; int copying, gone; } Obj;

static int goes(int wanted, const Obj *o, int rule) { return rule == NOW ? execRtLetGo(wanted, o->copying) : wanted; }

// As evictBlasIfNeededLocked: longest unused first, three rounds, until `most` have gone.
static uint32_t roomByAge(Obj *o, uint32_t n, uint32_t seq, uint32_t most, int rule) {
  const ExecRtEvictPlan plan = execRtPlanEvictionLess(3072ull << 20, 0ull);
  uint32_t went = 0u;
  for (int pass = 0; pass < 3; pass++)
    for (uint32_t age = seq + 1u; age-- > 0u && went < most;)
      for (uint32_t i = 0; i < n && went < most; i++) {
        if (o[i].gone || seq - execRtBlasEffectiveSeq(o[i].used, 0u, o[i].built) != age) continue;
        if (!goes(!execRtEvictSkipCandidate(pass, 0, 1, 0, seq, o[i].used, 0u, o[i].built, &plan), &o[i], rule)) continue;
        o[i].gone = 1; went++;
      }
  return went;
}
// As dropOverwrittenFastLocked.
static uint32_t roomByOverlap(Obj *o, uint32_t n, int rule) {
  XnRtRange a[8], t[8]; uint8_t dead[8]; uint32_t went = 0u;
  assert(n <= 8u);
  for (uint32_t i = 0; i < n; i++) a[i] = (XnRtRange){ o[i].va, o[i].span, o[i].gen, i, 0u };
  const XnRtRange *v = xnRtRangeSort(a, t, n);
  (void)xnRtRangeDead(v, n, dead);
  for (uint32_t i = 0; i < n; i++) if (goes(dead[i], &o[v[i].id], rule)) { o[v[i].id].gone = 1; went++; }
  return went;
}
static void copySource(void) {
  for (int rule = BEFORE; rule <= NOW; rule++) {
    // number 1 is copied and has not been used for the longest time
    Obj o[4] = {{.va = 0x1000, .used = 900u, .built = 100u}, {.va = 0x2000, .used = 10u, .built = 5u, .copying = 1}, {.va = 0x3000, .used = 20u, .built = 6u}, {.va = 0x4000, .used = 4990u, .built = 4980u}};
    assert(roomByAge(o, 4u, 5000u, 2u, rule) == 2u);   // room is made either way
    assert(o[1].gone == (rule == BEFORE) && o[2].gone && !o[3].gone);
    // when everything has to go, in the last round too
    assert(roomByAge(o, 4u, 5000u, 4u, rule) == (rule == BEFORE ? 2u : 1u));
    assert(o[0].gone && o[3].gone && o[1].gone == (rule == BEFORE));
    // a younger neighbour starts inside its memory
    Obj w[3] = {{.va = 0x1000, .span = 0x1000, .gen = 1, .copying = 1}, {.va = 0x1800, .span = 0x100, .gen = 2}, {.va = 0x9000, .span = 0x100, .gen = 3}};
    assert(roomByOverlap(w, 3u, rule) == (rule == BEFORE ? 1u : 0u) && w[0].gone == (rule == BEFORE) && !w[1].gone && !w[2].gone);
    w[0].copying = 0; w[0].gone = 0;   // after the copy it is an object like any other
    assert(roomByOverlap(w, 3u, rule) == 1u && w[0].gone);
  }
}

// 2. A scene that ends on the GPU while we ask must not pass for one that never named the object.
typedef struct { uint64_t ended; uint32_t completed, stamp; } Gpu;
// Scene 7 (ticket 70) ends: it stamps the object if it names it.
static void sceneEnds(Gpu *g, int names) { g->ended = 70u; if (names) g->stamp = 7u; }
static void askEnded(Gpu *g) { if (g->ended >= 70u) g->completed = 7u; }   // as endedTicketLocked
// May scene 7 use the object? The scene ends before step `at` of the asking.
static int mayUse(int at, int names, int rule) {
  Gpu g = { .ended = 60u, .completed = 6u, .stamp = 3u };
  uint32_t usesAt = 0u;
  if (at == 0) sceneEnds(&g, names);
  if (rule == NOW) { askEnded(&g); usesAt = g.completed + 1u; }
  if (at == 1) sceneEnds(&g, names);
  const uint32_t lu = g.stamp;
  if (at == 2) sceneEnds(&g, names);
  askEnded(&g);
  return execRtTlasAffectedByBlas(7u, 7u, execRtTlasEnded(7u, 70u, g.ended, g.completed, usesAt), 1u, lu);
}
static void endsMeanwhile(void) {
  for (int at = 0; at <= 3; at++) assert(mayUse(at, 1, NOW));   // 3: not ended at all
  assert(mayUse(0, 1, BEFORE) && mayUse(1, 1, BEFORE) && mayUse(3, 1, BEFORE));
  assert(!mayUse(2, 1, BEFORE));   // the fault: the object's old part would go while scene 7 still has it
  assert(!mayUse(0, 0, NOW));      // a scene known to be without it holds nothing
  assert(execRtTlasEnded(5u, 70u, 60u, 6u, 0u) && !execRtTlasEnded(0u, 0u, 60u, 6u, 0u) && !execRtTlasEnded(7u, 70u, 69u, 6u, 0u) && execRtTlasEnded(6u, 60u, 60u, 6u, 7u));
}

// 3. An object that gets a new tree and keeps its triangle map or corners is as old as those.
static void bornAgain(uint32_t seq, int keepsTree, int keepsOther, uint32_t *birth, uint32_t *luFloor, int rule) {
  if (rule == NOW) execRtPartsBorn(seq, keepsTree || keepsOther, birth, luFloor);
  else if (!keepsTree) { *birth = seq; *luFloor = 0u; }
  else if (seq > *luFloor) *luFloor = seq;
}
// The object came at scene build 2 and is written again at 9, which empties its stamp. Later its map goes: may the scene built at `scene`, long ended, have it?
static int mapHeld(uint32_t scene, int keepsTree, int keepsMap, int rule) {
  uint32_t birth = 2u, luFloor = 0u;
  bornAgain(9u, keepsTree, keepsMap, &birth, &luFloor, rule);
  return execRtTlasAffectedByBlas(scene, scene, 1, birth, luFloor);
}
static void keptMap(void) {
  assert(!mapHeld(5u, 0, 1, BEFORE) && !mapHeld(9u, 0, 1, BEFORE));   // the fault: let go under both
  assert(mapHeld(5u, 0, 1, NOW));
  assert(mapHeld(9u, 0, 1, NOW));                                     // was in flight then: only a floor at 9 knows of it, its stamp is gone
  assert(execRtTlasAffectedByBlas(9u, 9u, 1, 2u, 5u) == 0);           // the last stamp read, 5, would not have been enough
  assert(!mapHeld(10u, 0, 1, NOW));                                   // built after it and without it
  for (int rule = BEFORE; rule <= NOW; rule++) {
    assert(!mapHeld(5u, 0, 0, rule) && !mapHeld(9u, 0, 0, rule));     // all parts new: nobody from before can have them
    assert(mapHeld(5u, 1, 1, rule) && mapHeld(9u, 1, 0, rule));       // the tree goes on: as ever
  }
}

// 4. The size we remember for an object is the one the title was told, whatever wish it is built with.
static uint64_t madeUpSize(uint32_t usage, uint32_t tris, uint32_t quickPart) { return (uint64_t)tris * (usage == EXEC_RT_USAGE_PREFER_FAST_BUILD ? quickPart : 100u); }
static uint32_t neighbourGone(uint32_t quickPart, int rule) {   // two objects back to back, as the title lays them by the sizes it was told
  const uint32_t told = execRtBlasUsageBits(0u, 0, 1), built = execRtQuickUsage(told, 0u, 2u, 0);
  assert(told == EXEC_RT_USAGE_PREFER_FAST_INTERSECTION && built == EXEC_RT_USAGE_PREFER_FAST_BUILD);
  const uint64_t span = madeUpSize(rule == NOW ? told : built, 64u, quickPart), room = madeUpSize(told, 64u, quickPart);
  Obj o[2] = {{.va = 0x10000, .span = span, .gen = 1}, {.va = 0x10000 + room, .span = span, .gen = 2}};
  return roomByOverlap(o, 2u, NOW);
}
static uint32_t overwrittenSeen(uint32_t quickPart, int rule) {   // the second one starts in the last tenth of the first
  const uint32_t told = execRtBlasUsageBits(0u, 0, 1), built = execRtQuickUsage(told, 0u, 2u, 0);
  Obj o[2] = {{.va = 0x10000, .span = madeUpSize(rule == NOW ? told : built, 64u, quickPart), .gen = 1}, {.va = 0x10000 + 64u * 95u, .gen = 2}};
  return roomByOverlap(o, 2u, NOW);
}
static void toldSize(void) {
  assert(neighbourGone(120u, BEFORE) == 1u && neighbourGone(120u, NOW) == 0u);       // the quick tree larger: a living neighbour counted as overwritten
  assert(overwrittenSeen(80u, BEFORE) == 0u && overwrittenSeen(80u, NOW) == 1u);     // smaller: an overwritten one was not seen
  const uint32_t fi = EXEC_RT_USAGE_PREFER_FAST_INTERSECTION, fb = EXEC_RT_USAGE_PREFER_FAST_BUILD;
  assert(execRtQuickUsage(fi, 0u, 0u, 1) == fi && execRtQuickUsage(fi, 0u, 1u, 0) == fi && execRtQuickUsage(fi, 0u, 1u, 1) == fb && execRtQuickUsage(fi, 0u, 3u, 0) == EXEC_RT_USAGE_NONE);
  assert(execRtQuickUsage(fi, EXEC_RT_BUILD_ALLOW_UPDATE, 2u, 0) == fi && execRtQuickUsage(fi, EXEC_RT_BUILD_PERFORM_UPDATE, 2u, 0) == fi && execRtQuickUsage(EXEC_RT_USAGE_REFIT, 0u, 2u, 0) == EXEC_RT_USAGE_REFIT);
}

int main(void) {
  copySource();
  endsMeanwhile();
  keptMap();
  toldSize();
  printf("test_rt_keep: OK, and the rules before fail in every case\n");
  return 0;
}
