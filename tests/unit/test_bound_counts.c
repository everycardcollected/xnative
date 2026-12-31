// The records of src/exec/xn_no_storage.h and src/gfx/xn_tm_behind.h. test_bound_counts.py plants a fault at a time.
#include <string.h>
#include "xn_no_storage.h"
#include "xn_tm_behind.h"
static int bad;
#define IS(a, b) do { const unsigned long long x_ = (unsigned long long)(a), y_ = (unsigned long long)(b); if (x_ != y_) { bad = 1; printf("FAIL line %d: %s is %llu, not %llu\n", __LINE__, #a, x_, y_); } } while (0)
static int yes(void *c, uint64_t va, uint64_t n) { *(uint64_t *)c += n; return va == 0x5000; }
static XnNoStorages s;
int main(void) {
  // Stand-ins, by their IDs.
  IS(xnNoStorageIs(&s, 0), 0); IS(xnNoStorageIs(&s, 7), 0);
  xnNoStorageId(&s, 9); xnNoStorageId(&s, 5); xnNoStorageId(&s, 0);
  IS(xnNoStorageIs(&s, 5), 1); IS(xnNoStorageIs(&s, 9), 1); IS(xnNoStorageIs(&s, 7), 0); IS(xnNoStorageIs(&s, 10), 0); IS(xnNoStorageIs(&s, 0), 0);
  const XnNoStorage w = {.width = 64, .shader = 3, .stage = 1, .queued = 2}, later = {.width = 64, .shader = 4};
  IS(xnNoStorageBound(&s, 21, &w, XN_NOST_NONE, 10), 1); IS(xnNoStorageBound(&s, 21, &later, XN_NOST_HELD, 12), 0);
  const XnNoStorage *x = xnNoStorageOf(&s, 21, 0);
  IS(x->binds[0], 1); IS(x->binds[1], 1); IS(x->first, 10); IS(x->last, 12); IS(x->shader, 3); IS(x->width, 64); IS(x->queued, 2); IS(x->shown, 0);
  xnNoStorageShown(&s, 22, 13); IS(x->shown, 0);
  xnNoStorageShown(&s, 21, 13); xnNoStorageShown(&s, 21, 15); IS(x->shown, 14);
  xnNoStorageBound(&s, 21, &w, XN_NOST_NONE, 20); IS(x->shown, 0); IS(x->first, 10);
  for (uint32_t h = 100; h < 100 + XN_NOST_MAX; h++) xnNoStorageBound(&s, h, &w, XN_NOST_NONE, 1);
  IS(s.n, XN_NOST_MAX); IS(s.more, 1); IS(s.binds, 3 + XN_NOST_MAX);
  // Draws somebody asks about.
  IS(xnWatchedOf(0), 0); IS(xnWatchedOf(0xeb0cf300563e8bd7ull), 1); IS(xnWatchedOf(0x2b41c17a5eb7d958ull), 2);
  XnWatched d = {0};
  xnWatchedDraw(&d, 0, 0, 5); xnWatchedDraw(&d, 0, 1, 9); xnWatchedDraw(&d, 3, 0, 1);
  IS(d.encoded, 3); IS(d.instances, 6); IS(d.indirect, 1); IS(d.frames, 2); IS(d.first, 0); IS(d.last, 3);
  // Parts and surfaces. Part 6 of memory; the texture's bytes 0x4000 on lie in it; level 0 is bytes 0 to 0x5000, level 1 the rest.
  XnBehind *b = xnBehindMake(4, 8);
  const XnTmMip m[] = {{0, 0x5000, 0, 0}, {0x5000, 0x3000, 1, 0}};
  uint32_t surf = 0, under = 0, from = 0, to = 0;
#define PART(lo, hi, view, work) xnBehindPart(b, 6, lo, hi, 0x4000, m, 2, view, work, &surf, &under, &from, &to)
  IS(PART(0, 0x4000, 3, 100), XN_BH_NONE);
  xnBehindWrote(b, 6, 0, 0x1000, 44, 50);
  IS(PART(0, 0x4000, 3, 100), XN_BH_SAME); IS(surf, 44); IS(under, 1); IS(from, 0); IS(to, 0x1000);
  IS(PART(0, 0x4000, 1, 100), XN_BH_SAME); IS(PART(0, 0x4000, 2, 100), XN_BH_LEVEL);
  IS(PART(0x1000, 0x4000, 3, 100), XN_BH_NEIGHBOUR); IS(under, 0);
  IS(PART(0, 0x4000, 3, 50), XN_BH_NONE); IS(PART(0, 0x4000, 3, 51), XN_BH_SAME);   // the same work, and the next
  IS(xnBehindPart(b, 7, 0, 0x4000, 0x4000, m, 2, 3, 100, &surf, &under, &from, &to), XN_BH_NONE);
  xnBehindWrote(b, 6, 0x3000, 0x4000, 45, 60);
  IS(PART(0, 0x4000, 1, 100), XN_BH_LEVEL); IS(under, 2); IS(surf, 45); IS(from, 0x3000); IS(to, 0x4000);
  xnBehindOver(b, 6); IS(PART(0, 0x4000, 3, 100), XN_BH_NONE);
  xnBehindWrote(b, 6, 8, 8, 45, 60); IS(PART(0, 0x4000, 3, 100), XN_BH_NONE);
  IS(xnBehindFirst(b, 3, 7), 1); IS(xnBehindFirst(b, 3, 7), 0); IS(xnBehindFirst(b, 3, 8), 1); IS(xnBehindFirst(b, 8, 8), 0);
  XnBhTex t = {.id = 5, .shader = 70, .levels = 1};
  xnBehindBound(b, &t, XN_BH_SAME, 9, 0x5000, 16); t.levels = 2; t.shader = 71; xnBehindBound(b, &t, XN_BH_NEIGHBOUR, 9, 0x6000, 16); xnBehindBound(b, &t, XN_BH_SAME, 11, 0x7000, 16);
  IS(b->n, 1); IS(b->tex[0].binds[0], 2); IS(b->tex[0].binds[2], 1); IS(b->tex[0].frames, 2); IS(b->tex[0].first, 9); IS(b->tex[0].last, 11); IS(b->tex[0].shader, 70); IS(b->tex[0].levels, 3);
  uint64_t asked = 0;
  xnBehindPresent(b, yes, &asked); IS(asked, 32); IS(b->tex[0].newer, 1); IS(b->tex[0].not_newer, 1);
  xnBehindPresent(b, yes, &asked); IS(asked, 32);
  char said[4096] = "";
  FILE *f = fmemopen(said, sizeof said, "w");
  xnBehindSay(b, f, 12, 4); fclose(f);
  IS(strstr(said, "same_bytes=2 textures=1 other_level=0 textures=0 neighbour=1 textures=1 newer=1 not_newer=1") != NULL, 1); IS(strstr(said, "id=5") != NULL, 1);
  xnBehindFree(b);
  printf(bad ? "FAILED\n" : "PASS\n");
  return bad;
}
