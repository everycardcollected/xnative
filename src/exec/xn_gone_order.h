// xn_gone_order.h: was a conversion left out (EXEC_CONV_P5_LEAVE) although it was put before the edit that unmapped its page? An alarm
// fires by it, in every run.
// Such a loss must never happen: the bytes were there when the conversion was put, and nobody puts it again. All others are ordinary: the
// page had gone, or was about to go, when the conversion was put. "Before" is by the order of being put (Item.arrival), not by time or
// ticket.
// The last edit that took each page is kept, in a table by guest page, written only when an edit really unmaps a mapped page. Only exec's
// thread, which alone changes the GPU's page table, uses it; the sums are read by others.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { XN_GONE_OLDER,     // put before the edit that took one of its pages: lost
       XN_GONE_WAITING,   // put behind that edit, which had not run yet
       XN_GONE_AFTER,     // put when the page had gone
       XN_GONE_OWN,       // made by an edit when it ran (arrival 0): there is no order to keep
       XN_GONE_NEVER,     // no edit is known that took a page of it
       XN_GONE_KINDS };
// by, ticket: the edit that took the page (by 0: none known). ran: the newest item put when that edit ran. left: the newest conversion
// left out for it since.
typedef struct { uint32_t by, ticket, ran, left; } XnGonePage;
enum { XN_GONE_CHUNK = 1024, XN_GONE_CHUNKS = 1 << 14 };   // together 1 TiB of addresses, all that a guest has
typedef struct {
  XnGonePage **chunk;             // each made when a page of it is first taken; nothing is ever moved, so no edit pays for growing
  uint64_t chunks, taken;         // chunks made; mapped pages that edits took
  uint64_t left[XN_GONE_KINDS];   // conversions left out whole
  uint64_t half[XN_GONE_KINDS];   // that ran without a part
  uint64_t before_map;            // pages that an older edit mapped after a newer conversion had been left out for them: its queue was held
  uint32_t told;
} XnGone;

// Lost, or nobody knows why: for these the alarm fires. The other kinds are ordinary and only counted.
static inline int xnGoneLost(int kind) { return kind == XN_GONE_OLDER || kind == XN_GONE_NEVER; }

static inline XnGonePage *xnGoneFind(const XnGone *g, uint64_t va_page) {   // NULL: nothing is known of it
  const uint64_t c = va_page / XN_GONE_CHUNK;
  return g->chunk && c < XN_GONE_CHUNKS && g->chunk[c] ? &g->chunk[c][va_page % XN_GONE_CHUNK] : NULL;
}
static inline XnGonePage *xnGoneAdd(XnGone *g, uint64_t va_page) {   // NULL: no guest address
  const uint64_t c = va_page / XN_GONE_CHUNK;
  if (c >= XN_GONE_CHUNKS) return NULL;
  if (!g->chunk && !(g->chunk = calloc(XN_GONE_CHUNKS, sizeof *g->chunk))) abort();
  if (!g->chunk[c]) {
    if (!(g->chunk[c] = calloc(XN_GONE_CHUNK, sizeof **g->chunk))) abort();
    __atomic_add_fetch(&g->chunks, 1u, __ATOMIC_RELAXED);
  }
  return &g->chunk[c][va_page % XN_GONE_CHUNK];
}
static inline void xnGoneFree(XnGone *g) {
  for (uint32_t c = 0; g->chunk && c < XN_GONE_CHUNKS; c++) free(g->chunk[c]);
  free(g->chunk); g->chunk = NULL;
}
// An edit of one page is about to run. by: its place in the order; newest: that of the newest item put. mapped: the page is mapped now.
static inline void xnGoneEdit(XnGone *g, uint64_t va_page, int unmaps, int mapped, uint64_t by, uint64_t ticket, uint64_t newest) {
  if (unmaps) {
    if (!mapped) return;   // it takes nothing: the page stays with the edit that did
    XnGonePage *p = xnGoneAdd(g, va_page);
    if (!p) return;
    __atomic_add_fetch(&g->taken, 1u, __ATOMIC_RELAXED);
    p->by = (uint32_t)by; p->ticket = (uint32_t)ticket; p->ran = (uint32_t)newest; p->left = 0;
    return;
  }
  XnGonePage *p = xnGoneFind(g, va_page);
  if (!p || !p->left) return;
  if (p->left > by) __atomic_add_fetch(&g->before_map, 1u, __ATOMIC_RELAXED);
  p->left = 0;
}
// The conversion put as number `arrival` (0: made by an edit) lacks bytes of [va, va + bytes), all of them if whole: which kind? *who: the edit that says so, *at: its page.
static inline int xnGoneWhy(XnGone *g, uint64_t va, uint64_t bytes, uint32_t page_bytes, uint64_t arrival, int whole,
                            uint32_t (*page_at)(void *, uint64_t), void *ctx, uint32_t none, XnGonePage *who, uint64_t *at) {
  int kind = arrival ? XN_GONE_NEVER : XN_GONE_OWN;
  memset(who, 0, sizeof *who); *at = 0;
  for (uint64_t p = va / page_bytes; bytes && p <= (va + bytes - 1u) / page_bytes; p++) {
    if (page_at(ctx, p * page_bytes) != none) continue;
    XnGonePage *x = whole ? xnGoneAdd(g, p) : xnGoneFind(g, p);
    if (!x) continue;
    if (whole && arrival > x->left) x->left = (uint32_t)arrival;
    if (!x->by || !arrival) continue;
    const int k = x->by > arrival ? XN_GONE_OLDER : arrival > x->ran ? XN_GONE_AFTER : XN_GONE_WAITING;
    if (k < kind) { kind = k; *who = *x; *at = p; }   // the first of the list wins
  }
  __atomic_add_fetch(whole ? &g->left[kind] : &g->half[kind], 1u, __ATOMIC_RELAXED);
  return kind;
}
