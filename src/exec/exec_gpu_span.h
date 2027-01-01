#ifndef XN_EXEC_GPU_SPAN_H
#define XN_EXEC_GPU_SPAN_H
#include <stdint.h>
#include <stdlib.h>

typedef struct { double s, e; } GpuSpan;

// Count overlaps once in a nonempty list sorted by start time.
static inline double gpu_span_union(const GpuSpan *sp, uint32_t n, double *span) {
  double min_s = sp[0].s, max_e = sp[0].e;
  double cs = sp[0].s, ce = sp[0].e, u = 0.0;
  for (uint32_t i = 1; i < n; i++) {
    if (sp[i].e > max_e) max_e = sp[i].e;
    if (sp[i].s <= ce) {
      if (sp[i].e > ce) ce = sp[i].e;
    } else {
      u += (ce - cs);
      cs = sp[i].s;
      ce = sp[i].e;
    }
  }
  u += (ce - cs);
  *span = max_e - min_s;
  return u;
}

static inline int pp_span_cmp(const void *a, const void *b) {
  double sa = ((const GpuSpan *)a)->s, sb = ((const GpuSpan *)b)->s;
  return (sa < sb) ? -1 : (sa > sb) ? 1 : 0;
}
static inline void pp_union_ms(GpuSpan *sp, uint32_t n, double *out_union_ms, double *out_span_ms) {
  *out_union_ms = 0.0; *out_span_ms = 0.0;
  if (!n || !sp) return;
  qsort(sp, n, sizeof *sp, pp_span_cmp);
  double span;
  *out_union_ms = gpu_span_union(sp, n, &span) * 1e3;
  *out_span_ms = span * 1e3;
}

#endif
