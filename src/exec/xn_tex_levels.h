// xn_tex_levels.h: a texture whose Metal texture starts at a finer or coarser level as needed (execTextureLazyByLevel).
//
// Everybody outside talks of the game's levels. `held` is the first of them that the Metal texture has: Metal's level 0 is
// the game's level `held`. The one place for that subtraction is here.
#ifndef XN_TEX_LEVELS_H
#define XN_TEX_LEVELS_H
#include <stdint.h>
enum { XN_LEVELS_NONE = 255 };   // no level is named

// The level to start at so that level `named` is in it. Never later than `named`. Earlier where Metal could not have a block
// format of that size as its first level, or where the texture is so small that starting later saves nothing.
static inline uint32_t xnLevelsStart(uint32_t w, uint32_t h, uint32_t levels, uint32_t named) {
  uint32_t s = named < levels ? named : levels ? levels - 1u : 0u;
  while (s && ((w >> s | h >> s) < 128u || (w >> s) % 4u || (h >> s) % 4u || !(w >> s) || !(h >> s))) s--;
  return s;
}
// How many levels Metal's texture of [base, ...) starts later than that. 0: base is held.
static inline uint32_t xnLevelsShift(uint32_t held, uint32_t base) { return held > base ? held - base : 0u; }
// Where [level, level + n) of a texture or view lies in its Metal texture. `base`: the first level the texture or view is of (0:
// the texture itself). Levels that are not held are left out; if none is held, it is the first one that is, as a stand-in until
// the texture has been made anew. Returns 1 when all are held.
static inline int xnLevelsRange(uint32_t held, uint32_t base, uint32_t level, uint32_t n, uint32_t *at, uint32_t *count) {
  const uint32_t from = base + xnLevelsShift(held, base), a = base + level, end = a + n;
  if (end <= from) { *at = 0; *count = 1; return 0; }
  const uint32_t first = a > from ? a : from;
  *at = first - from; *count = end - first;
  return a >= from;
}
#endif
