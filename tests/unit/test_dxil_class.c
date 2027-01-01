// Check the range tests used by compute and pixel shaders against the rules in dxCmpClassF32.
#include "../../src/gpuc/backend/dxil_class.h"
#include <stdio.h>
static unsigned classOf(uint32_t x) {
  const uint32_t e = (x >> 23) & 255u, m = x & 0x7fffffu, s = x >> 31;
  if (e == 255u) return m ? ((m >> 22) & 1u) : s ? 2u : 9u;
  if (!e) return m ? (s ? 4u : 7u) : s ? 5u : 6u;
  return s ? 3u : 8u;
}
static ClassPlan plan(uint32_t mask) {
  ClassPlan p = classPlan(mask);
#if FAULT == 1
  if (p.n) p.r[0].len++;              // one number too many
#elif FAULT == 2
  if (p.n > 1u) p.n--;                // a range forgotten
#elif FAULT == 3
  p.invert = 0;                       // the ranges of the rest taken for the set
#elif FAULT == 4
  if (!p.strip) for (uint32_t i = 0; i < p.n; i++) p.r[i].lo &= 0x7fffffffu;   // signs mixed up
#endif
  return p;
}
int main(void) {
  // Include mantissas on both sides of the quiet NaN bit.
  static const uint32_t mantissas[] = {0u, 1u, 2u, 0x200000u, 0x3fffffu, 0x400000u, 0x400001u, 0x7fffffu};
#ifdef WHOLE
  static const uint32_t whole[] = {0x003u, 0x1f8u, 0x204u, 0x207u, 0x060u, 0x090u, 0x0f0u, 0x3fcu, 0x2abu};
#else
  static const uint32_t whole[] = {0x1f8u};
#endif
  unsigned long long tests = 0, wrong = 0;
  unsigned most = 0;
  for (uint32_t mask = 0; mask < 1024u; mask++) {
    const ClassPlan p = plan(mask);
    const unsigned ops = p.strip + p.n * 2u + (p.n ? p.n - 1u : 0u) + p.invert;
    if (ops > most) most = ops;
    for (uint32_t sign = 0; sign < 2u; sign++)
      for (uint32_t exp = 0; exp < 256u; exp++)
        for (unsigned i = 0; i < sizeof mantissas / sizeof *mantissas; i++) {
          const uint32_t x = sign << 31 | exp << 23 | mantissas[i];
          tests++; wrong += (unsigned)classPlanTest(&p, x) != ((mask >> classOf(x)) & 1u);
        }
  }
#if !FAULT
  for (unsigned k = 0; k < sizeof whole / sizeof *whole; k++) {
    const ClassPlan p = plan(whole[k]);
    for (uint64_t x = 0; x < 1ull << 32; x++) wrong += (unsigned)classPlanTest(&p, (uint32_t)x) != ((whole[k] >> classOf((uint32_t)x)) & 1u);
    tests += 1ull << 32;
  }
#endif
  printf("test_dxil_class: %llu tests, %llu wrong, at most %u steps\n", tests, wrong, most);
  return wrong ? 1 : 0;
}
