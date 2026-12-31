// Which levels a texture holds, and where a level of the game lies in it (src/exec/xn_tex_levels.h). Pure arithmetic: a wrong
// answer does not crash, it shows the wrong level. XN_FAULT=1..3 plants a fault, which has to be found.
#include <stdio.h>
#include <stdlib.h>
#include "../../src/exec/xn_tex_levels.h"
static int fault, bad;
static uint32_t start(uint32_t w, uint32_t h, uint32_t n, uint32_t named) { return xnLevelsStart(w, h, n, named) + (fault == 1 && named && named < n); }   // one level too late
static uint32_t shift(uint32_t held, uint32_t base) { return fault == 2 ? held : xnLevelsShift(held, base); }                                              // the view's own first level forgotten
static int range(uint32_t held, uint32_t base, uint32_t level, uint32_t n, uint32_t *at, uint32_t *k) { return xnLevelsRange(held, base, level, n, at, k) || fault == 3; }   // says a missing level is there
#define CHECK(x, ...) do { if (!(x) && bad++ < 5) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, ": %s\n", #x); } } while (0)
int main(void) {
  const char *f = getenv("XN_FAULT");
  fault = f ? atoi(f) : 0;
  for (uint32_t w = 4; w <= 16384; w += w < 256 ? 4 : w / 8)
    for (uint32_t h = 4; h <= 16384; h += h < 256 ? 4 : h / 8) {
      uint32_t levels = 1;
      while ((w | h) >> levels) levels++;
      for (uint32_t n = 1; n <= levels; n++)
        for (uint32_t named = 0; named <= XN_LEVELS_NONE; named = named == levels ? XN_LEVELS_NONE : named + 1) {
          const uint32_t s = start(w, h, n, named);
          CHECK(s <= named && s < n, "%ux%u/%u named %u start %u", w, h, n, named, s);
          CHECK((w >> s) && (h >> s) && (!s || (!((w >> s) % 4) && !((h >> s) % 4))), "%ux%u start %u: no size for a block format", w, h, s);
          if (w == h && !(w & (w - 1)) && named < n && w >> named >= 128) CHECK(s == named, "%ux%u named %u start %u: too much is held", w, h, named, s);
          if (named == XN_LEVELS_NONE) break;
        }
    }
  // Every view of every texture of up to 9 levels, against the levels themselves.
  for (uint32_t n = 1; n <= 9; n++)
    for (uint32_t held = 0; held < n; held++)
      for (uint32_t base = 0; base < n; base++) {
        const uint32_t s = shift(held, base);
        for (uint32_t lv = base; lv < n; lv++) if (lv >= held) CHECK(lv - base - s + (base > held ? base : held) == lv, "held %u base %u level %u", held, base, lv);
        for (uint32_t level = 0; base + level < n; level++)
          for (uint32_t c = 1; base + level + c <= n; c++) {
            uint32_t at = 99, k = 99;
            const int all = range(held, base, level, c, &at, &k);
            const uint32_t from = base > held ? base : held, first = from + at, last = first + k - 1;   // what Metal shows
            CHECK(k && last < n, "held %u base %u level %u+%u: outside", held, base, level, c);
            CHECK(all == (base + level >= held), "held %u base %u level %u+%u: says all are there: %d", held, base, level, c, all);
            if (base + level + c > held) CHECK(first == (base + level > held ? base + level : held) && last == base + level + c - 1, "held %u base %u level %u+%u: shows %u..%u", held, base, level, c, first, last);
          }
      }
  printf("test_tex_levels: %s\n", bad ? "FAIL" : "PASS");
  return bad != 0;
}
