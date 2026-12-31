// Exec_dark_watch.h (XNATIVE_DARK_WATCH): finds a large area that is black for one to three pictures (the road or its side going black
// for a moment). Each picture is reduced to 120x67 cells with their brightness and depth. A cell counts when it was bright right before
// and right after, black in between, the depth before and after agree, and nothing nearer stood there meanwhile: a car or post that
// passes is nearer than the road, a road that loses its colour is not (one that loses its depth as well is farther, and counts). Only the
// lower 60% of the picture. Pure C, tested by tests/unit/test_dark_watch.c.
#ifndef EXEC_DARK_WATCH_H
#define EXEC_DARK_WATCH_H
#include <stdint.h>
#include <string.h>
enum { kDwW = 120, kDwH = 67, kDwTop = 27, kDwHold = 5, kDwDark = 18, kDwBright = 45 };
typedef struct { uint64_t f3d; float luma[kDwH][kDwW], z[kDwH][kDwW]; } DwGrid;   // luma 0 to 255; depth reversed, near = large, far = 0
static inline int dw_z_same(float a, float b) { const float m = a > b ? a : b, d = a > b ? a - b : b - a; return d <= 0.08f * m; }
// g[0..n): the last pictures, oldest first; the newest is the first bright one again. Returns the cells of the best run and its length.
static inline uint32_t dw_judge(const DwGrid *const *g, uint32_t n, uint32_t *len) {
  uint32_t best = 0; *len = 0;
  for (uint32_t L = 1; L <= 3 && L + 2 <= n; L++) {
    const DwGrid *const b = g[n - 1], *const a = g[n - 2 - L];
    if (b->f3d - a->f3d != L + 1) continue;   // a picture is missing in between
    uint32_t c = 0;
    for (int y = kDwTop; y < kDwH; y++) for (int x = 0; x < kDwW; x++) {
      if (!(a->luma[y][x] > kDwBright && b->luma[y][x] > kDwBright) || !dw_z_same(a->z[y][x], b->z[y][x])) continue;
      int ok = 1;
      for (uint32_t q = 1; q <= L && ok; q++) { const DwGrid *const i = g[n - 1 - q]; ok = i->luma[y][x] < kDwDark && i->z[y][x] <= 1.08f * a->z[y][x]; }
      c += (uint32_t)ok;
    }
    if (c > best) { best = c; *len = L; }
  }
  return best;
}
#endif
