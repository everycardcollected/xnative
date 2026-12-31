// For these pixel shaders, selecting each 16-bit half separately can reduce register use with XNATIVE_PROVEN.
#pragma once
#include <stdint.h>
#include <stddef.h>
static const struct { uint64_t hash; int on; } kXnHalfPairs[] = {   // in order
  {0x2360e365506741c9ull, 1},
  {0x4722e1d8144c9dd8ull, 0},
  {0x86aed3b59c5cabe0ull, 1},
  {0x8d865fbe5389586cull, 1},
  {0xb5796eb79d53f437ull, 1},
};
static inline int xnHalfPairs(uint64_t hash) {
  for (size_t i = 0; i < sizeof kXnHalfPairs / sizeof *kXnHalfPairs; i++) if (kXnHalfPairs[i].hash == hash) return kXnHalfPairs[i].on;
  return 0;
}
