// The rule of "Automatic: 30 FPS" (include/xn_load_30.h). Built once per planted fault too (XN_LOAD_30_PLANT 1 to 7): each of those builds must fail.
#include "xn_load_30.h"
#include <stdio.h>
static int bad, checks;
#define CHECK(x, ...) do { checks++; if (!(x)) { if (!bad++) { printf("line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } } while (0)
enum { SAVE = 2300, WALK = 100, DRIVE = 2000 };
// n pictures that would take us at full quality; returns the number of changes
static uint32_t feed(XnLoad30 *s, uint32_t n, uint32_t us, uint32_t cms) {
  const uint32_t a = s->downs + s->ups;
  for (uint32_t i = 0; i < n; i++) { const uint32_t t = us - (s->low ? SAVE : 0); xnLoad30Feed(s, t, t, cms); }
  return s->downs + s->ups - a;
}
static uint32_t until(XnLoad30 *s, uint32_t low, uint32_t us, uint32_t cms) {   // milliseconds until the level is `low`
  uint64_t t = 0;
  for (int n = 0; s->low != low && n < 100000; n++) { t += us - (s->low ? SAVE : 0); feed(s, 1, us, cms); }
  return (uint32_t)(t / 1000);
}
static uint32_t rnd(uint32_t *x) { *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5; return *x; }
int main(void) {
  XnLoad30 s;
  const uint32_t T = XN_L30_TARGET_US, N = XN_L30_NEAR_US, UP = XN_L30_UP_US / 1000, HOLD = XN_L30_HOLD_US / 1000;
  xnLoad30Init(&s, 0); CHECK(!feed(&s, 5000, 50000, DRIVE) && !s.low, "no saving: never lowers");
  // on foot the target decides, moving fast the nearer line
  xnLoad30Init(&s, SAVE); CHECK(!feed(&s, 5000, T - 100, WALK), "on foot below the target");
  CHECK(until(&s, 1, T + 1500, WALK) < 1500, "lowers soon above it");
  xnLoad30Init(&s, SAVE); CHECK(!feed(&s, 5000, N - 100, DRIVE), "driving below the near line");
  xnLoad30Init(&s, SAVE); CHECK(until(&s, 1, N + 100, DRIVE) < 1500 && N < T, "driving lowers ahead of the target");
  // the trend: load that climbs while driving is met before it is there
  xnLoad30Init(&s, SAVE); feed(&s, 600, N - 4000, DRIVE);
  { uint32_t us = N - 4000; while (!s.low && us < 50000) { us += 60; feed(&s, 1, us, DRIVE); } CHECK(us < T, "climbing load: lowered at %u us", us); }
  // speed: from 8 m/s on, until below 5
  xnLoad30Init(&s, SAVE); feed(&s, 1, 20000, 799); CHECK(!s.fast, "7.99 m/s"); feed(&s, 1, 20000, 800); CHECK(s.fast, "8 m/s"); feed(&s, 1, 20000, 500); CHECK(s.fast, "5 m/s"); feed(&s, 1, 20000, 499); CHECK(!s.fast, "below 5");
  // lowering must not look like room: a load that only fits lowered keeps it lowered
  xnLoad30Init(&s, SAVE); until(&s, 1, T + 1000, WALK); CHECK(!feed(&s, 20000, T + 1000, WALK) && s.low, "its own effect is no room");
  CHECK(!feed(&s, 20000, T - XN_L30_MARGIN_US + 200, WALK) && s.low, "the margin");
  { const uint32_t ms = until(&s, 0, T - XN_L30_MARGIN_US - 1500, WALK); CHECK(ms >= UP && ms < UP + 8000, "raised after %u ms", ms); }
  xnLoad30Init(&s, SAVE); until(&s, 1, T + 1000, DRIVE); CHECK(!feed(&s, 20000, T - XN_L30_MARGIN_US - 500, DRIVE) && s.low, "moving fast wants more room");
  // raised too early: the next wait is longer, up to 8 times, and a raise that lasts ends that
  xnLoad30Init(&s, SAVE); until(&s, 1, T + 6000, WALK);
  { uint32_t was = 0; for (int k = 0; k < 6; k++) { const uint32_t ms = until(&s, 0, 24000, WALK); CHECK(k == 0 || (k < 4 ? ms > was * 3 / 2 : ms + 500 > was), "raise %d after %u ms, before %u", k, ms, was); CHECK(ms < 8 * UP + 8000, "never longer than 8 times"); was = ms; until(&s, 1, T + 6000, WALK); }
    until(&s, 0, 24000, WALK); feed(&s, 3 * XN_L30_BACK_US / 24000, 24000, WALK); until(&s, 1, T + 6000, WALK); const uint32_t ms = until(&s, 0, 24000, WALK); CHECK(ms < UP + 8000, "after a raise that lasted: %u ms", ms); }
  // stops, pictures without a GPU time: no load. After a jump 12 pictures say nothing and the level stays
  xnLoad30Init(&s, SAVE);
  for (int i = 0; i < 1000; i++) { xnLoad30Feed(&s, 400000, 400000, DRIVE); xnLoad30Feed(&s, 20000, 300000, DRIVE); xnLoad30Feed(&s, 0, 50000, DRIVE); }
  CHECK(!s.downs, "stops");
  xnLoad30Init(&s, SAVE); xnLoad30Forget(&s); feed(&s, XN_L30_SETTLE, 90000, DRIVE); feed(&s, 100, 20000, DRIVE); CHECK(!s.downs, "pictures around a jump");
  xnLoad30Init(&s, SAVE); until(&s, 1, T + 3000, DRIVE); xnLoad30Forget(&s); CHECK(s.low, "a jump leaves the level alone");
  // any load at all: changes at least hold apart, and it ends where it belongs
  for (uint32_t seed = 1; seed <= 300; seed++) {
    uint32_t x = seed * 2654435761u, base = 30000, was = 0, cms = 0; uint64_t t = 0, at = 0; int first = 1;
    xnLoad30Init(&s, SAVE);
    for (int i = 0; i < 20000; i++) {
      if (rnd(&x) % 200 == 0) { base = 22000 + rnd(&x) % 18000; cms = rnd(&x) % 3000; }
      const uint32_t us = base + rnd(&x) % 3000 + (rnd(&x) % 40 == 0 ? rnd(&x) % 150000 : 0), g = us - (s.low ? SAVE : 0);
      t += g; const uint32_t l = xnLoad30Feed(&s, g, g, cms);
      if (l != was) { CHECK(first || t - at >= HOLD * 1000ull, "seed %u: changes %llu us apart", seed, (unsigned long long)(t - at)); first = 0; at = t; was = l; }
    }
    CHECK(s.downs - s.ups == s.low, "alternate");
    feed(&s, 3000, 40000, WALK); CHECK(s.low, "ends lowered"); feed(&s, 9000, 22000, WALK); CHECK(!s.low, "ends raised");
  }
  printf("test_xn_load_30 plant %d: %s, %d checks, %d failed\n", XN_LOAD_30_PLANT, bad ? "FAILED" : "OK", checks, bad);
  return bad != 0;
}
