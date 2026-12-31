// The rule that lowers the title's own settings while pictures take too long (include/xn_load_looks.h). Built once per planted fault too
// (XN_LOAD_LOOKS_PLANT 1 to 7): each of those builds must fail.
#include "xn_load_looks.h"
#include <stdio.h>
static int bad, checks;
#define CHECK(x, ...) do { checks++; if (!(x)) { if (!bad++) { printf("line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
enum { SAVE = 2500 };
// n pictures of us (without lowering), the rule's own effect taken off; returns how often it changed
static uint32_t feed(XnLoadLooks *s, uint32_t n, uint32_t us) {
  const uint32_t a = s->downs + s->ups;
  for (uint32_t i = 0; i < n; i++) { const uint32_t t = us - (s->low ? SAVE : 0); xnLoadLooksFeed(s, t, t); }
  return s->downs + s->ups - a;
}
static uint32_t until(XnLoadLooks *s, uint32_t low, uint32_t us) {   // pictures until the level is `low`, at most 100,000
  uint32_t n = 0;
  while (s->low != low && n < 100000) { feed(s, 1, us); n++; }
  return n;
}
static uint32_t rnd(uint32_t *x) { *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5; return *x; }

int main(void) {
  XnLoadLooks s;
  xnLoadLooksInit(&s, 0);
  CHECK(!feed(&s, 5000, 50000) && !s.low, "no saving: never lowers");
  xnLoadLooksInit(&s, SAVE);
  CHECK(!feed(&s, 5000, 40000), "40 ms is not too long");
  CHECK(until(&s, 1, 40001) == XN_LOAD_LOOKS_DOWN, "lowers with the thirtieth long picture");
  // 29 long ones in every 60 are not enough
  xnLoadLooksInit(&s, SAVE);
  for (int i = 0; i < 6000; i++) feed(&s, 1, i % 60 < 29 ? 45000 : 30000);
  CHECK(!s.downs, "29 in 60");
  for (int i = 0; i < 60; i++) feed(&s, 1, i % 60 < 30 ? 45000 : 30000);
  CHECK(s.downs == 1, "30 in 60");
  // stays lowered while raising would bring the long pictures back
  xnLoadLooksInit(&s, SAVE); until(&s, 1, 44000);
  CHECK(!feed(&s, 20000, 37500) && s.low, "37.5 ms without lowering is no room: margin");
  // raises after 8 s of room, not before
  { const uint32_t n = until(&s, 0, 28000), us = n * (28000 - SAVE); CHECK(us >= 8000000 && us < 8000000 + 40000, "raised after %u us", us); }
  // one picture without room in fifty puts it off, but not for ever; one in ten does
  xnLoadLooksInit(&s, SAVE); until(&s, 1, 44000);
  { uint32_t n = 0; for (; s.low && n < 100000; n++) feed(&s, 1, n % 50 ? 28000 : 46000); CHECK(n > 400 && n < 1200, "one in fifty: %u pictures", n); }
  xnLoadLooksInit(&s, SAVE); until(&s, 1, 44000);
  for (int i = 0; i < 20000; i++) feed(&s, 1, i % 10 ? 28000 : 46000);
  CHECK(s.low, "one in ten: stays lowered");
  // raised too early: the next raises wait 16, 32, 64, then 120 s, and no longer; a raise that lasts ends that
  xnLoadLooksInit(&s, SAVE);
  { static const uint32_t want[] = {8, 16, 32, 64, 120, 120};
    for (int k = 0; k < 6; k++) { until(&s, 1, 46000); const uint32_t t = until(&s, 0, 28000) * (28000 - SAVE) / 1000; CHECK(t >= want[k] * 1000 && t < want[k] * 1000 + 400, "raise %d after %u ms", k, t); }
    feed(&s, 4000, 28000); until(&s, 1, 46000);
    const uint32_t t = until(&s, 0, 28000) * (28000 - SAVE) / 1000; CHECK(t >= 8000 && t < 8400, "after a raise that lasted: %u ms", t); }
  // raising, then load at once: 4 s until it lowers again
  xnLoadLooksInit(&s, SAVE); until(&s, 1, 46000); until(&s, 0, 28000);
  { const uint32_t ms = until(&s, 1, 46000) * 46; CHECK(ms >= 4000 && ms < 4100, "lowered again after %u ms", ms); }
  // stops are not load, neither are pictures without a GPU time
  xnLoadLooksInit(&s, SAVE);
  for (int i = 0; i < 1000; i++) { xnLoadLooksFeed(&s, 400000, 400000); xnLoadLooksFeed(&s, 300000, 300000); xnLoadLooksFeed(&s, 20000, 300000); xnLoadLooksFeed(&s, 0, 50000); }
  CHECK(!s.downs, "stops");
  // with a limit of 30 a second the time between pictures is 33.4 ms and says nothing
  xnLoadLooksInit(&s, SAVE);
  for (int i = 0; i < 1000; i++) xnLoadLooksFeed(&s, 24000, 33400);
  CHECK(!s.downs, "30 a second limit");
  // after a jump the first 12 pictures don't count, and what was before neither; the level stays
  xnLoadLooksInit(&s, SAVE); feed(&s, 29, 50000); xnLoadLooksForget(&s); feed(&s, XN_LOAD_LOOKS_SETTLE, 90000); feed(&s, 29, 50000);
  CHECK(!s.low, "pictures around a jump"); feed(&s, 1, 50000); CHECK(s.low, "the thirtieth after it");
  xnLoadLooksForget(&s); CHECK(s.low, "a jump leaves the level alone");
  // any load at all: never two changes closer than 4 s, lowering and raising alternate, and it ends where it belongs
  for (uint32_t seed = 1; seed <= 300; seed++) {
    uint32_t x = seed * 2654435761u, base = 36000, was = 0; uint64_t t = 0, at = 0; int first = 1;
    xnLoadLooksInit(&s, SAVE);
    for (int i = 0; i < 20000; i++) {
      if (rnd(&x) % 200 == 0) base = 28000 + rnd(&x) % 22000;
      const uint32_t us = base + rnd(&x) % 3000 + (rnd(&x) % 40 == 0 ? rnd(&x) % 150000 : 0), g = us - (s.low ? SAVE : 0);
      t += g; const uint32_t l = xnLoadLooksFeed(&s, g, g);
      CHECK(l <= 1 && l == s.low, "level");
      if (l != was) { CHECK(first || t - at >= XN_LOAD_LOOKS_HOLD_US, "seed %u: changes %llu us apart", seed, (unsigned long long)(t - at)); first = 0; at = t; was = l; }
    }
    CHECK(s.downs - s.ups == s.low, "alternate");
    feed(&s, 3000, 46000); CHECK(s.low, "ends lowered"); feed(&s, 7000, 25000); CHECK(!s.low, "ends raised");
  }
  printf("test_xn_load_looks plant %d: %s, %d checks, %d failed\n", XN_LOAD_LOOKS_PLANT, bad ? "FAILED" : "OK", checks, bad);
  return bad != 0;
}
