#include <stdio.h>
#include "xn_no_storage.h"
static int bad;
#define IS(a, b) do { const unsigned long long x_ = (unsigned long long)(a), y_ = (unsigned long long)(b); if (x_ != y_) { bad = 1; printf("FAIL line %d: %s is %llu, not %llu\n", __LINE__, #a, x_, y_); } } while (0)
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
  printf(bad ? "FAILED\n" : "PASS\n");
  return bad;
}
