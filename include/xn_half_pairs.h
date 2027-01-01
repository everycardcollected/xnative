// For these pixel shaders, selecting each 16-bit half separately can reduce register use with XNATIVE_PROVEN.
#pragma once
#include <stdint.h>
#include <stddef.h>
static const uint64_t kXnHalfPairs[] = {   // in order
  0x2360e365506741c9ull,
  0x86aed3b59c5cabe0ull,
  0x8d865fbe5389586cull,
  0xb5796eb79d53f437ull,
};
static inline int xnHalfPairs(uint64_t hash) {
  for (size_t i = 0; i < sizeof kXnHalfPairs / sizeof *kXnHalfPairs; i++) if (kXnHalfPairs[i] == hash) return 1;
  return 0;
}
