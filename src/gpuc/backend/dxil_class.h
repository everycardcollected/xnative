// v_cmp_class_f32 with a mask known at translation time, as few range tests on the number's bits.
// Read as whole numbers the ten classes are ranges next to each other: zero, denormal, normal, infinity, signalling NaN, quiet NaN, and the same again with the sign bit.
// A set of classes is then a few ranges on a circle of 2^32, each one subtraction and one unsigned compare; a set that is the same for both signs is one on the bits without the sign.
#pragma once
#include <stdint.h>

typedef struct { uint32_t lo, len; } ClassRange;          // x - lo <= len, unsigned; len is the last offset that belongs to the range
typedef struct { uint32_t strip, invert, n; ClassRange r[6]; } ClassPlan;   // strip: drop the sign first. invert: the ranges name what is NOT in the set. n 0: nothing (invert: everything)

// mask bits: 0 signalling NaN, 1 quiet NaN, 2 -inf, 3 -normal, 4 -denormal, 5 -0, 6 +0, 7 +denormal, 8 +normal, 9 +inf
static inline ClassPlan classPlan(uint32_t mask) {
  static const uint32_t start[7] = {0u, 1u, 0x800000u, 0x7f800000u, 0x7f800001u, 0x7fc00000u, 0x80000000u};
  static const uint8_t bit[2][6] = {{6, 7, 8, 9, 0, 1}, {5, 4, 3, 2, 0, 1}};
  uint8_t in[12];
  uint32_t first[12];
  ClassPlan p = {0};
  p.strip = 1u;
  for (unsigned i = 0; i < 12u; i++) {
    in[i] = (uint8_t)((mask >> bit[i / 6u][i % 6u]) & 1u);
    first[i] = start[i % 6u] + (i / 6u) * 0x80000000u;
    if (i >= 6u && in[i] != in[i - 6u]) p.strip = 0u;
  }
  const unsigned n = p.strip ? 6u : 12u;
  unsigned edges = 0, runs[2] = {0, 0};
  for (unsigned i = 0; i < n; i++) {
    const unsigned before = i ? in[i - 1u] : p.strip ? 2u : in[n - 1u];   // without the sign the line has two ends, with it the circle is closed
    if (in[i] != before) { edges++; runs[in[i]]++; }
  }
  if (!edges) { p.invert = in[0]; return p; }
  if (p.strip && edges == 1u) { p.invert = in[0]; return p; }
  p.invert = runs[0] < runs[1];
  const uint8_t want = p.invert ? 0u : 1u;
  for (unsigned i = 0; i < n; i++) {
    const unsigned before = i ? in[i - 1u] : p.strip ? 2u : in[n - 1u];
    if (in[i] != want || before == want) continue;
    unsigned k = 1u;
    while (k < n && in[(i + k) % n] == want && !(p.strip && i + k >= n)) k++;
    const uint32_t end = p.strip && i + k >= n ? 0x80000000u : first[(i + k) % n];
    p.r[p.n].lo = first[i];
    p.r[p.n++].len = end - 1u - first[i];
  }
  return p;
}

static inline int classPlanTest(const ClassPlan *p, uint32_t x) {
  if (p->strip) x &= 0x7fffffffu;
  uint32_t hit = 0;
  for (uint32_t i = 0; i < p->n; i++) hit |= x - p->r[i].lo <= p->r[i].len;
  return (int)(hit ^ p->invert);
}
