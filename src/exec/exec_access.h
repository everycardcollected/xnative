#ifndef XN_EXEC_ACCESS_H
#define XN_EXEC_ACCESS_H
#include <stdint.h>
#include <string.h>

typedef struct { uint64_t lo, hi; } XnAccessRange;

// The caller provides one extra slot for the new range before merging overlaps.
static inline int xn_access_add(XnAccessRange *t, XnAccessRange *v, uint8_t *n, uint32_t cap, uint64_t lo, uint64_t hi, int drop) {
  if (lo >= hi || cap == 0u) return 0;
  uint32_t k = 0u, m = *n;
  if (m > cap) m = cap;
  uint32_t i = 0u;
  while (i < m && v[i].lo < lo) t[k++] = v[i++];
  t[k++] = (XnAccessRange){lo, hi};
  while (i < m) t[k++] = v[i++];
  uint32_t w = 0u;
  for (uint32_t j = 0; j < k; j++) {
    if (w > 0u && t[j].lo <= t[w - 1u].hi) {
      if (t[j].hi > t[w - 1u].hi) t[w - 1u].hi = t[j].hi;
    } else {
      t[w++] = t[j];
    }
  }
  const int over = w > cap;
  if (over) {
    if (drop) {
      // The negative test drops the new range to leave a gap.
      uint32_t d = 0u;
      for (uint32_t j = 0; j < w; j++) if (t[j].lo == lo && t[j].hi == hi) { d = j; break; }
      for (uint32_t j = d; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    } else {
      uint32_t best = 0u;
      uint64_t gap = UINT64_MAX;
      for (uint32_t j = 0; j + 1u < w; j++) {
        uint64_t g = t[j + 1u].lo - t[j].hi;
        if (g < gap) { gap = g; best = j; }
      }
      t[best].hi = t[best + 1u].hi;
      for (uint32_t j = best + 1u; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    }
  }
  memcpy(v, t, (size_t)w * sizeof *t);
  *n = (uint8_t)w;
  return over;
}

static inline int xn_access_global_may_write(int is_global, int abi_may_write,
                                         int pack_runs, int pack_ro_proven, int split_on) {
  if (!is_global) return 0;
  if (pack_runs && !pack_ro_proven) return 1;
  return split_on ? abi_may_write : 1;
}
static inline int xn_access_keys_hit(const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb) {
  for (uint32_t i = 0; i < na; i++)
    for (uint32_t j = 0; j < nb; j++)
      if (a[i] == b[j]) return 1;
  return 0;
}

#endif
