// exec_rt_over.h: which cached ray structures were overwritten by a later one (dropOverwrittenBlasesLocked). Pure C, caller holds rt->mu.
// Of two whose guest ranges overlap the one built first is gone. The list comes in any order and leaves sorted by address; dead[i] belongs to v[i].
#ifndef XNATIVE_EXEC_RT_OVER_H
#define XNATIVE_EXEC_RT_OVER_H
#include <stdint.h>
#include <string.h>
typedef struct { uint64_t va, span, gen; uint32_t id, pad; } XnRtRange;
// Sorted by va, bytes that are the same everywhere left out. Returns the sorted one of the two arrays.
static inline XnRtRange *xnRtRangeSort(XnRtRange *v, XnRtRange *t, uint32_t n) {
  uint64_t any = 0ull, all = ~0ull;
  for (uint32_t i = 0; i < n; i++) { any |= v[i].va; all &= v[i].va; }
  for (uint32_t s = 0; s < 64u; s += 8u) {
    if (!(((any ^ all) >> s) & 0xffull)) continue;
    uint32_t at[256] = { 0 }, sum = 0u;
    for (uint32_t i = 0; i < n; i++) at[(v[i].va >> s) & 0xffu]++;
    for (uint32_t b = 0; b < 256u; b++) { const uint32_t c = at[b]; at[b] = sum; sum += c; }
    for (uint32_t i = 0; i < n; i++) t[at[(v[i].va >> s) & 0xffu]++] = v[i];
    XnRtRange *x = v; v = t; t = x;
  }
  return v;
}
// v sorted by va. Returns how many are dead.
static inline uint32_t xnRtRangeDead(const XnRtRange *v, uint32_t n, uint8_t *dead) {
  uint32_t k = 0u;
  memset(dead, 0, n);
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t j = i + 1u; j < n && v[j].va - v[i].va < v[i].span; j++) {
      const uint32_t d = v[i].gen < v[j].gen ? i : j;
      k += !dead[d];
      dead[d] = 1u;
    }
  return k;
}
#endif
