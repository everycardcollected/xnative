// xn_tk_pages.h: the physical pages that a committed ticket writes by raw GPU writes, translated once. Only exec's thread, under
// Exec.lock.
// An upload whose bytes are mapped at more than one address must know which unfinished ticket writes one of its pages through another
// address. A ticket's ranges are translated at the second question about it and kept until the GPU's page table changes (gen,
// xnTkpTable). Each page remembers which ranges it belongs to, so the upload looks up its own few pages and gets the ranges it meets.
// The caller's page budget is spent range by range. A range that did not fit in here (ranges in their order, UP_XLATE_CAP pages in all)
// has no bit in in_lbl or in_rw: the caller translates it itself.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { XN_TKP_TICKETS = 64, XN_TKP_RANGES = 64 };
typedef struct { uint32_t page; uint64_t lbl, rw; } XnTkPage;   // page: 1 + the physical page, 0: empty
typedef struct {
  uint64_t ticket, gen; uint32_t asked;                         // asked once: noted only
  uint32_t n, cap, mask;                                        // n pages; a table of mask + 1 places
  uint64_t in_lbl, in_rw;
  XnTkPage *at;
} XnTkEntry;
typedef struct { XnTkEntry e[XN_TKP_TICKETS]; uint64_t built, used; } XnTkPages;

// After each memGpuSubmitEx, the only one who changes the table, on this same thread: said is the table's own version. UINT64_MAX: it did not
// say, so it may have changed. Most tickets change nothing, and what was translated stays.
typedef struct { uint64_t gen, said; } XnTkTable;
static inline void xnTkpTable(XnTkTable *t, uint64_t said) {
  if (said == UINT64_MAX || said != t->said) t->gen++;
  t->said = said;
}
static inline uint32_t xnTkpSlot_(const XnTkEntry *x, uint32_t page) {   // page: 1 + the physical one
  uint32_t s = (page * 2654435761u) >> 7 & x->mask;
  while (x->at[s].page && x->at[s].page != page) s = (s + 1u) & x->mask;
  return s;
}
// Pages a range covers; 0 for an empty one. Its end stops at the end of the address space.
static inline uint64_t xnTkpSpan(uint64_t va, uint64_t bytes, uint32_t page_bytes, uint64_t *first) {
  *first = va / page_bytes;
  if (!bytes) return 0;
  const uint64_t end = bytes > UINT64_MAX - va ? UINT64_MAX : va + bytes;
  return (end - 1u) / page_bytes - *first + 1u;
}
// The ticket's entry, or NULL at the first question about it.
static inline XnTkEntry *xnTkpGet(XnTkPages *p, uint64_t ticket, uint64_t gen, int *build) {
  XnTkEntry *x = &p->e[ticket % XN_TKP_TICKETS];
  *build = 0;
  if (x->ticket != ticket || x->gen != gen) { x->ticket = ticket; x->gen = gen; x->asked = 1; return NULL; }
  if (x->asked == 1) { x->asked = 2; *build = 1; }
  return x;
}
static inline void xnTkpBegin(XnTkEntry *x, uint32_t most) {   // most: pages to come
  uint32_t cap = 16;
  while (cap < most * 2u) cap *= 2u;
  if (cap > x->cap) {
    free(x->at);
    x->at = malloc((size_t)cap * sizeof *x->at);
    if (!x->at) abort();
    x->cap = cap;
  }
  memset(x->at, 0, (size_t)cap * sizeof *x->at);
  x->mask = cap - 1u; x->n = 0; x->in_lbl = x->in_rw = 0;
}
static inline void xnTkpAdd(XnTkEntry *x, uint32_t page, uint64_t lbl, uint64_t rw) {
  XnTkPage *t = &x->at[xnTkpSlot_(x, page + 1u)];
  if (!t->page) { t->page = page + 1u; x->n++; }
  t->lbl |= lbl; t->rw |= rw;
}
static inline void xnTkpMeets(const XnTkEntry *x, const uint32_t *pg, uint32_t n, uint64_t *lbl, uint64_t *rw) {
  *lbl = *rw = 0;
  for (uint32_t k = 0; k < n; k++) {
    const XnTkPage *t = &x->at[xnTkpSlot_(x, pg[k] + 1u)];
    if (t->page) { *lbl |= t->lbl; *rw |= t->rw; }
  }
}
static inline void xnTkpFree(XnTkPages *p) {
  if (!p) return;
  for (uint32_t k = 0; k < XN_TKP_TICKETS; k++) free(p->e[k].at);
  free(p);
}
