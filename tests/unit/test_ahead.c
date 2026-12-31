// The two counters of [AHEAD_F] (src/exec/xn_ahead.h, src/exec/xn_fill_whole.h). test_ahead.py plants faults.
//
// Levels: random textures and jobs, against a map with one entry for each block of a level, which is filled job by job. Whatever the counter
// calls filled must be filled in the map, and what it calls missing must not be. Then named cases: sizes that end inside a block, levels
// smaller than a block, several levels of one tail, depth, slices; each one also with a single piece taken away.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_ahead.h"
#include "xn_fill_whole.h"
static int bad;
#define CHECK(x, ...) do { if (!(x) && bad++ < 8) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, ": %s\n", #x); } } while (0)
static uint64_t seed;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 11) % n); }
static uint32_t at(uint32_t n, uint32_t m) { return n >> m ? n >> m : 1; }
static uint32_t in_blocks(const XnFillTex *t, uint32_t n, uint32_t m) { return (at(n, m) + t->block - 1) / t->block; }

static int map_full(const XnFillTex *t, uint32_t m, const XnFillRect *r, uint32_t n) {   // by the jobs that write all of their rectangle
  const uint32_t w = in_blocks(t, t->width, m), h = in_blocks(t, t->height, m), layers = t->slices * at(t->depth, m);
  const size_t all = (size_t)w * h * layers;
  uint8_t *map = calloc(all, 1);
  if (!map) abort();
  for (uint32_t i = 0; i < n; i++) {
    if (r[i].level != m || r[i].keeps || r[i].kind || r[i].slice >= layers) continue;
    for (uint32_t y = r[i].y; y < (uint32_t)r[i].y + r[i].h && y < h; y++)
      for (uint32_t x = r[i].x; x < (uint32_t)r[i].x + r[i].w && x < w; x++) map[((size_t)r[i].slice * h + y) * w + x] = 1;
  }
  const int full = !memchr(map, 0, all);
  free(map);
  return full;
}
// One level cut into tiles of tw x th blocks, in any order.
static uint32_t cut(const XnFillTex *t, uint32_t m, uint32_t tw, uint32_t th, XnFillRect *r) {
  const uint32_t w = in_blocks(t, t->width, m), h = in_blocks(t, t->height, m), layers = t->slices * at(t->depth, m);
  uint32_t n = 0;
  for (uint32_t s = 0; s < layers; s++)
    for (uint32_t y = 0; y < h; y += th)
      for (uint32_t x = 0; x < w; x += tw)
        r[n++] = (XnFillRect){.level = (uint16_t)m, .slice = (uint16_t)s, .x = (uint16_t)x, .y = (uint16_t)y, .w = (uint16_t)(w - x < tw ? w - x : tw), .h = (uint16_t)(h - y < th ? h - y : th)};
  for (uint32_t i = n; i > 1; i--) { const uint32_t k = rnd(i); const XnFillRect a = r[i - 1]; r[i - 1] = r[k]; r[k] = a; }
  return n;
}
static void random_levels(void) {
  static XnFillRect r[8192];
  uint32_t whole = 0, missing = 0;
  for (uint32_t round = 0; round < 20000; round++) {
    const int bc = rnd(3) != 0, d3 = rnd(6) == 0;
    XnFillTex t = {.width = 1 + rnd(200), .height = 1 + rnd(200), .depth = d3 ? 1 + rnd(6) : 1, .slices = d3 ? 1 : 1 + rnd(4), .levels = 1,
                   .block = bc ? 4 : 1, .bytes = bc ? 8u << rnd(2) : 1u << rnd(5)};
    if (!bc) { t.width = 1 + t.width % 24; t.height = 1 + t.height % 24; }
    while (at(t.width, t.levels - 1) > 1 || at(t.height, t.levels - 1) > 1) t.levels++;
    uint32_t n = 0;
    for (uint32_t m = 0; m < t.levels; m++) {
      if (rnd(8) == 0) continue;
      const uint32_t w = in_blocks(&t, t.width, m), h = in_blocks(&t, t.height, m);
      const uint32_t tw = rnd(2) ? w : 1 + rnd(w), th = rnd(2) ? h : 1 + rnd(h);
      if ((uint64_t)((w + tw - 1) / tw) * ((h + th - 1) / th) * t.slices * at(t.depth, m) > 400) continue;
      n += cut(&t, m, tw, th, r + n);
    }
    if (n && rnd(3) == 0) { const uint32_t k = rnd(n); n--; r[k] = r[n]; }   // one is missing
    if (n && rnd(4) == 0) { XnFillRect *q = &r[rnd(n)]; if (q->w > 1 && rnd(2)) q->w--; else if (q->h > 1) q->h--; }
    if (n && rnd(4) == 0) { XnFillRect *q = &r[rnd(n)]; if (q->x) { q->x--; q->w += (uint16_t)rnd(2); } }
    if (n && rnd(8) == 0) r[rnd(n)].keeps = 1;
    if (n && rnd(12) == 0) r[rnd(n)].kind = 1;
    for (uint32_t m = 0; m < t.levels; m++) {
      const uint32_t got = xnFillLevel(&t, m, r, n, 0);
      const int full = map_full(&t, m, r, n);
      if (got < XN_FILL_STAYS) { whole++; CHECK(full, "round %u level %u: called filled, and is not", round, m); }
      if (got == XN_FILL_BLOCKS || got == XN_FILL_SLICES || got == XN_FILL_NO_JOB) { missing++; CHECK(!full, "round %u level %u: called %u, and is full", round, m, got); }
      CHECK(xnFillLevel(&t, m, r, n, 1) >= XN_FILL_STAYS, "round %u level %u: an export reads it", round, m);
      CHECK(xnFillBytes(&t, m) == (uint64_t)in_blocks(&t, t.width, m) * in_blocks(&t, t.height, m) * t.bytes * t.slices * at(t.depth, m), "round %u level %u: bytes", round, m);
    }
  }
  CHECK(whole > 10000 && missing > 10000, "the random cases are one-sided: %u filled, %u not", whole, missing);
}
// Filled as given. With any one piece away, or any one that keeps what is there, it is not.
static void all_or_nothing(const char *what, const XnFillTex *t, uint32_t tw, uint32_t th, uint32_t want) {
  static XnFillRect r[1024], q[1024];
  for (uint32_t m = 0; m < t->levels; m++) {
    const uint32_t n = cut(t, m, tw, th, r), pieces = n > t->slices * at(t->depth, m);
    CHECK(xnFillLevel(t, m, r, n, 0) == (pieces ? want : (uint32_t)XN_FILL_ONE), "%s, level %u", what, m);
    for (uint32_t i = 0; i < n; i++) {
      memcpy(q, r, n * sizeof *r);
      q[i] = q[n - 1];
      const uint32_t less = xnFillLevel(t, m, q, n - 1, 0);
      CHECK(less == XN_FILL_NO_JOB || less == XN_FILL_SLICES || less == XN_FILL_BLOCKS, "%s, level %u without piece %u: %u", what, m, i, less);
      memcpy(q, r, n * sizeof *r);
      q[i].keeps = 1;
      CHECK(xnFillLevel(t, m, q, n, 0) == XN_FILL_KEEPS, "%s, level %u, piece %u keeps", what, m, i);
      q[i].keeps = 0; q[i].kind = 1;
      CHECK(xnFillLevel(t, m, q, n, 0) == XN_FILL_KIND, "%s, level %u, piece %u of another kind", what, m, i);
      q[i].kind = 0; q[i].level = 31;   // it goes to another level
      CHECK(xnFillLevel(t, m, q, n, 0) >= XN_FILL_STAYS, "%s, level %u, piece %u elsewhere", what, m, i);
    }
  }
}
static void named_levels(void) {
  all_or_nothing("whole tiles", &(XnFillTex){512, 512, 1, 1, 1, 4, 16}, 64, 64, XN_FILL_PIECES);
  all_or_nothing("ends inside a tile", &(XnFillTex){520, 300, 1, 1, 1, 4, 16}, 64, 64, XN_FILL_PIECES);
  all_or_nothing("ends inside a block, down to 1 x 1", &(XnFillTex){130, 67, 1, 1, 8, 4, 8}, 16, 8, XN_FILL_PIECES);
  all_or_nothing("slices", &(XnFillTex){64, 64, 1, 6, 7, 4, 8}, 8, 8, XN_FILL_PIECES);
  all_or_nothing("depth", &(XnFillTex){32, 32, 8, 1, 6, 4, 8}, 4, 4, XN_FILL_PIECES);
  all_or_nothing("not block-compressed, one job", &(XnFillTex){33, 17, 1, 2, 6, 1, 4}, 64, 64, XN_FILL_ONE);
  all_or_nothing("not block-compressed, pieces", &(XnFillTex){33, 17, 1, 1, 1, 1, 4}, 16, 16, XN_FILL_PLAIN);
  // Levels of one tail come from the same guest bytes, one job each. One that is left out stays empty, whatever the others bring.
  const XnFillTex tail = {64, 64, 1, 1, 7, 4, 16};
  XnFillRect r[7];
  for (uint32_t m = 0; m < 7; m++) (void)cut(&tail, m, 64, 64, &r[m]);
  for (uint32_t gone = 0; gone < 7; gone++) {
    XnFillRect q[7];
    memcpy(q, r, sizeof q);
    q[gone] = q[6];
    for (uint32_t m = 0; m < 7; m++) CHECK((xnFillLevel(&tail, m, q, 6, 0) == XN_FILL_ONE) == (m != gone), "tail without level %u, level %u", gone, m);
  }
  static XnFillRect many[XN_FILL_RECTS + 1];
  const XnFillTex big = {4 * (XN_FILL_RECTS + 1), 4, 1, 1, 1, 4, 8};
  CHECK(cut(&big, 0, 1, 1, many) == XN_FILL_RECTS + 1 && xnFillLevel(&big, 0, many, XN_FILL_RECTS + 1, 0) == XN_FILL_MANY, "too many");
}
static void ahead(void) {
  XnAheadHelper h = {0};
  XnAheadPlan a = {0}, b = {0}, c = {0}, never = {0};
  xnAheadQueued(&h, &a, 1, 1000, 3, 5);
  xnAheadQueued(&h, &a, 1, 1000, 2, 5);        // same call: finer
  xnAheadQueued(&h, &b, 1, 1000, 0, 5);
  xnAheadQueued(&h, &a, 2, 9000, 0, 5);        // a later one: too late for the helper
  CHECK(a.level == 2 && a.ready == 1000 + XN_AHEAD_NS, "first request");
  CHECK(b.ready == 1000 + 2 * XN_AHEAD_NS, "one after another");
  xnAheadQueued(&h, &c, 3, 1000000, 0, 5);
  CHECK(c.ready == 1000000 + XN_AHEAD_NS, "an idle helper starts at once");
  const int asked = xnAheadTake(&a);
  CHECK(asked == 1 && xnAheadTake(&a) == 0, "once");
  CHECK(xnAheadMade(&a, 1, a.ready, 2, 2, 5, 100) == XN_AHEAD_READY, "just in time");
  CHECK(xnAheadMade(&a, 1, a.ready - 1, 2, 2, 5, 100) == XN_AHEAD_LATE, "just too late");
  CHECK(xnAheadMade(&a, 1, a.ready, 2, 0, 5, 100) == XN_AHEAD_OTHER_SHAPE, "other levels");
  CHECK(xnAheadMade(&a, 1, a.ready, 2, 2, 7, 100) == XN_AHEAD_OTHER_SHAPE, "other usage");
  CHECK(xnAheadMade(&a, 1, a.ready, 2, 2, 5, XN_AHEAD_MOST + 1ull) == XN_AHEAD_LEFT_OUT, "too large");
  const int nobody = xnAheadTake(&never);
  CHECK(xnAheadMade(&never, nobody, 1u << 30, 0, 0, 0, 100) == XN_AHEAD_LEFT_OUT, "nobody asked");
  const uint64_t free_at = h.free_at;
  xnAheadQueued(&h, &a, 9, 2000000, 0, 5);     // it has storage by now
  CHECK(h.free_at == free_at, "made is made");
  CHECK(xnAheadBytes(130, 67, 1, 2, 0, 2, 4, 8) == (33 * 17 + 17 * 9) * 8 * 2, "bytes");
  CHECK(xnAheadBytes(130, 67, 1, 2, 1, 2, 4, 8) == 17 * 9 * 8 * 2, "bytes from level 1 on");
}
int main(void) {
  seed = 0x9e3779b97f4a7c15ull;
  random_levels();
  named_levels();
  ahead();
  if (bad) { fprintf(stderr, "test_ahead: %d wrong\n", bad); return 1; }
  puts("test_ahead: right");
  return 0;
}
