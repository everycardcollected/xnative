// test_rt_over.c: exec_rt_over.h against the plain rule, every pair looked at, over made-up lists; and a planted fault that must be seen.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "exec/exec_rt_over.h"
static uint64_t rnd(void) { static uint64_t s = 0x9e3779b97f4a7c15ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
static int round_ok(uint32_t n, uint64_t room, uint64_t len, int plant, uint32_t *found) {
  static XnRtRange a[12288], t[12288];
  static uint8_t dead[12288], want[12288];
  for (uint32_t i = 0; i < n; i++) {
    uint32_t again;
    do {   // one address, one structure, as in blasMap
      a[i].va = 0x200000000ull + (rnd() % room) * 256ull;
      again = 0u;
      for (uint32_t j = 0; j < i; j++) again |= a[j].va == a[i].va;
    } while (again);
    a[i].span = rnd() % 16u ? (rnd() % len) * 256ull : 0ull;
    a[i].gen = i * 7919ull % 12289ull; a[i].id = i; a[i].pad = 0u;
  }
  static XnRtRange o[12288];
  memcpy(o, a, n * sizeof *a);
  memset(want, 0, n);
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t j = 0; j < n; j++)
      if (o[j].va > o[i].va && o[j].va < o[i].va + o[i].span) want[o[i].gen < o[j].gen ? i : j] = 1u;
  XnRtRange *v = xnRtRangeSort(a, t, n);
  for (uint32_t i = 1; i < n; i++) if (v[i - 1].va >= v[i].va) return 0;
  uint32_t k = xnRtRangeDead(v, n, dead), w = 0u;
  if (plant) dead[n / 2u] ^= 1u;
  for (uint32_t i = 0; i < n; i++) { if (dead[i] != want[v[i].id] || memcmp(&v[i], &o[v[i].id], sizeof *v)) return 0; w += want[i]; }
  *found += w;
  return k == w;
}
int main(void) {
  uint32_t found = 0u, dummy = 0u, r = 0u;
  for (; r < 3000u; r++) assert(round_ok(1u + (uint32_t)(rnd() % 300u), 400u + rnd() % 100000u, 1u + rnd() % 64u, 0, &found));
  for (uint32_t i = 0; i < 20u; i++, r++) assert(round_ok(4096u, 1u << 22, 64u, 0, &found));
  for (uint32_t i = 0; i < 3u; i++, r++) assert(round_ok(12288u, 1u << 22, 64u, 0, &found));   // as many as the game keeps at most (kRtMaxCachedBlas)
  assert(found > 1000u);
  assert(!round_ok(200u, 1000u, 8u, 1, &dummy));
  uint8_t none[1]; assert(xnRtRangeDead(NULL, 0u, none) == 0u);
  printf("test_rt_over: OK %u lists, %u overwritten ones, planted fault seen\n", r, found);
  return 0;
}
