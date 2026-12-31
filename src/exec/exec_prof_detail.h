// exec_prof_detail.h: [MSC_PS_MISS] bookkeeping. Pure C11, tested by tests/unit/test_prof_detail.c. Diagnostic only: nothing here feeds a
// binding, barrier, residency or scheduling decision, and it runs only for an MSC PS fallback, the slow path.
#ifndef XN_EXEC_PROF_DETAIL_H
#define XN_EXEC_PROF_DETAIL_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// (key32, pipe, reason) counts of MSC PS fallbacks, fixed size, no allocation.
enum { XN_PSMISS_CAP = 256u, XN_PSMISS_TOP = 32u };
_Static_assert((XN_PSMISS_CAP & (XN_PSMISS_CAP - 1u)) == 0u, "XN_PSMISS_CAP must be a power of two");
typedef struct { uint32_t key32, pipe, reason, pad; uint64_t n; } XnPsMissEnt;
typedef struct { XnPsMissEnt e[XN_PSMISS_CAP]; uint64_t total, dropped; uint32_t used, pad; } XnPsMissTab;

static inline void xn_psmiss_note(XnPsMissTab *t, uint32_t key32, uint32_t pipe, uint32_t reason) {
  t->total++;
  const uint32_t h = (key32 * 2654435761u) ^ (pipe * 40503u) ^ (reason * 0x9E3779B9u);
  for (uint32_t i = 0; i < XN_PSMISS_CAP; i++) {
    XnPsMissEnt *e = &t->e[(h + i) & (XN_PSMISS_CAP - 1u)];
    if (!e->n) {
      e->key32 = key32; e->pipe = pipe; e->reason = reason; e->n = 1u; t->used++;
      return;
    }
    if (e->key32 == key32 && e->pipe == pipe && e->reason == reason) { e->n++; return; }
  }
  t->dropped++;   // table full: counted in total, not attributed
}
// a ranks before b: n desc, then key32, pipe, reason asc (deterministic output).
static inline int xn_psmiss_before(const XnPsMissEnt *a, const XnPsMissEnt *b) {
  if (a->n != b->n) return a->n > b->n;
  if (a->key32 != b->key32) return a->key32 < b->key32;
  if (a->pipe != b->pipe) return a->pipe < b->pipe;
  return a->reason < b->reason;
}
// Writes the indices of the top `max` used entries (in rank order) to idx; returns how many.
static inline uint32_t xn_psmiss_top(const XnPsMissTab *t, uint32_t *idx, uint32_t max) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < XN_PSMISS_CAP; i++) {
    if (!t->e[i].n) continue;
    uint32_t pos = n < max ? n : max;   // insertion into the sorted prefix [0, min(n, max))
    while (pos > 0u && xn_psmiss_before(&t->e[i], &t->e[idx[pos - 1u]])) {
      if (pos < max) idx[pos] = idx[pos - 1u];
      pos--;
    }
    if (pos < max) idx[pos] = i;
    if (n < max) n++;
  }
  return n;
}
#endif
