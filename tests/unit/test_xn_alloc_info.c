// GetResourceAllocationInfo's room: every description of a question is taken, or none. PLANT 1 cuts them at 16.
#include "xn_alloc_info.h"
#include <stdio.h>
#include <string.h>

#ifndef PLANT
#define PLANT 0
#endif
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)

typedef struct { uint64_t size, more[6]; } Item;   // 56 bytes, as a description

// The bridge's way: take the room, copy the title's items in, add them up. ~0: refused.
static uint64_t sumOf(const Item *title, uint32_t n) {
#if PLANT == 1
  if (n > 16) n = 16;
#endif
  Item few[XN_ALLOC_FEW], *room = xnAllocRoom(few, n, sizeof *few);
  if (!room) return ~0ull;
  memcpy(room, title, n * sizeof *room);
  uint64_t sum = 0;
  for (uint32_t i = 0; i < n; i++) sum += room[i].size;
  xnAllocRoomDone(few, room);
  return sum;
}

int main(void) {
  Item *title = calloc(XN_ALLOC_MAX + 1u, sizeof *title);
  CHECK(title);
  for (uint32_t i = 0; i <= XN_ALLOC_MAX; i++) title[i].size = i + 1u;
  static const uint32_t ask[] = {1, 15, 16, 17, 40, 1000, XN_ALLOC_MAX};
  for (size_t k = 0; k < sizeof ask / sizeof *ask; k++) CHECK(sumOf(title, ask[k]) == (uint64_t)ask[k] * (ask[k] + 1u) / 2u);
  CHECK(sumOf(title, XN_ALLOC_MAX + 1u) == ~0ull);   // refused, not cut
  Item few[XN_ALLOC_FEW];
  CHECK(xnAllocRoom(few, 0, sizeof *few) == few && xnAllocRoom(few, 16, sizeof *few) == few);
  CHECK(!xnAllocRoom(few, UINT32_MAX, sizeof *few));
  free(title);
  puts("allocation info room passed");
  return 0;
}
