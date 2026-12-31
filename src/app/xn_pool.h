// The game's queue of free pool pages, started short and lengthened only when a batch needs more pages than it holds (xnative_pool.inc). Pure code:
// no Metal, no game. Tested by tests/unit/test_pool_on_demand.c (XN_POOL_PLANT: its planted faults).
// The game takes pages from the front of a linked queue and puts freed ones at the back. Pages not yet added were never handed out, so nothing can
// name them, and their memory need not be on the residency list. One BLOCK is a run of queue entries whose pages lie in one of our extents, because a
// heap is listed whole or not at all.
// Everything marked (L) runs under the game's own pool lock.
#ifndef XN_POOL_H
#define XN_POOL_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

#define XN_POOL_END 0x1fffffu   // the game's "no next page"
#define XN_POOL_NONE UINT32_MAX

typedef struct { uint32_t front, back, free; } XnPoolQ;   // the game's three values, in its order
typedef struct { void *ctx; void (*set_next)(void *ctx, uint32_t page, uint32_t next); } XnPoolLinks;
typedef struct { uint32_t first, n, ext; _Atomic uint32_t listed; } XnPoolBlock;
typedef struct {
  XnPoolBlock *block;
  uint32_t blocks, pages;
  _Atomic uint32_t added, added_pages;   // written (L)
  // Pages promised to batches between their check here and the end of the game's own take. The game's function locks for
  // itself, so check and take are two lock holds; without the promise two batches could count the same free pages.
  _Atomic uint32_t promised;
  _Atomic uint32_t largest, peak, late;
} XnPool;

// A batch is a list of commands: page count - 1 in bits 0-7, start in 8-28, kind in 29-31. Kinds 0-2 take pages from the
// queue, 3-5 give them back. Returns are not subtracted: a take may come first.
static inline uint64_t xnPoolTakes(const uint32_t *cmd, uint64_t n) {
  uint64_t t = 0;
  for (uint64_t i = 0; i < n; i++) if (cmd[i] >> 29 <= 2) t += (cmd[i] & 0xff) + 1;
  return t;
}

// pages[i]: our page number behind queue entry i. 0: no memory, or not a pool this can handle.
static inline int xnPoolInit(XnPool *p, const uint32_t *pages, uint32_t n, uint32_t ext_pages) {
  if (!n || n >= XN_POOL_END || !ext_pages) return 0;
  uint32_t k = 1;
  for (uint32_t i = 1; i < n; i++) k += pages[i] / ext_pages != pages[i - 1] / ext_pages;
  XnPoolBlock *b = calloc(k, sizeof *b);
  if (!b) return 0;
  uint32_t at = 0;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t e = pages[i] / ext_pages;
    if (i && e != b[at].ext) at++;
    if (!b[at].n) { b[at].first = i; b[at].ext = e; }
    b[at].n++;
  }
  *p = (XnPool){.block = b, .blocks = k, .pages = n};
  return 1;
}

// (L) Before the first take: the queue as the game's start left it (every page, in order) becomes empty. 0: it is not
// in that state and stays as it is.
static inline int xnPoolStart(const XnPool *p, XnPoolQ *q) {
  if (q->front != 0 || q->back != p->pages - 1 || q->free != p->pages) return 0;
  *q = (XnPoolQ){XN_POOL_END, XN_POOL_END, 0};
  return 1;
}

// (L) The next block goes to the back of the queue. The links inside it still stand from the game's start.
static inline void xnPoolAddBlock(XnPool *p, XnPoolQ *q, const XnPoolLinks *io) {
  const uint32_t at = atomic_load_explicit(&p->added, memory_order_relaxed);
  const XnPoolBlock *b = &p->block[at];
  const uint32_t last = b->first + b->n - 1;
#if XN_POOL_PLANT != 2   // planted: no end mark, so the queue runs on into pages that were not added
  io->set_next(io->ctx, last, XN_POOL_END);
#endif
  if (q->front == XN_POOL_END) q->front = b->first;
  else io->set_next(io->ctx, q->back, b->first);
  q->back = last;
  q->free += b->n;
  atomic_fetch_add_explicit(&p->added_pages, b->n, memory_order_relaxed);
  atomic_store_explicit(&p->added, at + 1, memory_order_release);
}

// (L) Makes sure `need` pages are free for this batch beyond those promised to others, and promises them. late() is
// called for every block added before it was listed, still under the lock: before any page of it can be handed out.
// If all blocks are in and it still does not suffice, the game meets its own empty queue, as it would without this.
static inline void xnPoolReserve(XnPool *p, XnPoolQ *q, const XnPoolLinks *io, uint32_t need, void (*late)(void *, uint32_t ext), void *ctx) {
#if XN_POOL_PLANT == 3   // planted: check and take in two lock holds, with nothing promised
  const uint64_t want = need;
#else
  const uint64_t want = (uint64_t)atomic_fetch_add_explicit(&p->promised, need, memory_order_relaxed) + need;
#endif
  if (need > atomic_load_explicit(&p->largest, memory_order_relaxed)) atomic_store_explicit(&p->largest, need, memory_order_relaxed);
  const uint64_t taken = atomic_load_explicit(&p->added_pages, memory_order_relaxed) - (uint64_t)q->free + want;
  if (taken > atomic_load_explicit(&p->peak, memory_order_relaxed)) atomic_store_explicit(&p->peak, (uint32_t)taken, memory_order_relaxed);
  for (uint32_t i; q->free < want && (i = atomic_load_explicit(&p->added, memory_order_relaxed)) < p->blocks;) {
    if (!atomic_load_explicit(&p->block[i].listed, memory_order_acquire)) {
      atomic_fetch_add_explicit(&p->late, 1, memory_order_relaxed);
#if XN_POOL_PLANT != 4   // planted: a late block nobody lists in time
      late(ctx, p->block[i].ext);
#else
      (void)late; (void)ctx;
#endif
    }
    xnPoolAddBlock(p, q, io);
  }
}
// (L) xnPoolReserve, and the queue entries it added: [*first, *first + n) are to get their address in the pool view before
// the batch's own mappings. So every page that was ever handed out can be reached through the view, also by an address that
// a shader works out itself; a page that never was has no GPU mapping there and reads as zeros, which is what it holds.
static inline uint32_t xnPoolReserveView(XnPool *p, XnPoolQ *q, const XnPoolLinks *io, uint32_t need, void (*late)(void *, uint32_t ext), void *ctx, uint32_t *first) {
  *first = atomic_load_explicit(&p->added_pages, memory_order_relaxed);
  xnPoolReserve(p, q, io, need, late, ctx);
  const uint32_t n = atomic_load_explicit(&p->added_pages, memory_order_relaxed) - *first;
#if XN_POOL_PLANT == 5   // planted: the last page of what was added gets no address in the view
  return n ? n - 1 : 0;
#else
  return n;
#endif
}
// Is `page` in the queue? links: a copy of the game's, 21 bits per page and three to a word. -1: the queue does not hold together.
static inline int xnPoolQueued(const XnPoolQ *q, const uint64_t *links, uint32_t pages, uint32_t page) {
  uint32_t at = q->front;
  for (uint32_t n = 0; n < q->free; n++) {
    if (at >= pages) return -1;
    if (at == page) return 1;
    at = (uint32_t)(links[at / 3] >> at % 3 * 21) & XN_POOL_END;
  }
  return at == XN_POOL_END ? 0 : -1;
}
// After the game's own take has returned.
static inline void xnPoolTaken(XnPool *p, uint32_t need) {
#if XN_POOL_PLANT != 3
  atomic_fetch_sub_explicit(&p->promised, need, memory_order_relaxed);
#else
  (void)p; (void)need;
#endif
}

// The worker's next block to list: enough beyond the added ones for the largest batch so far, at least one.
static inline uint32_t xnPoolToPrepare(const XnPool *p) {
  const uint32_t largest = atomic_load_explicit(&p->largest, memory_order_relaxed);
  uint32_t have = 0;
  for (uint32_t i = atomic_load_explicit(&p->added, memory_order_acquire); i < p->blocks; i++) {
    if (!atomic_load_explicit(&p->block[i].listed, memory_order_relaxed)) return i;
    have += p->block[i].n;
    if (have >= largest) break;
  }
  return XN_POOL_NONE;
}
// Pages of the blocks that are listed, or that the next submit lists: all added ones, and those prepared.
static inline uint32_t xnPoolListedPages(const XnPool *p) {
  uint32_t n = 0;
  const uint32_t a = atomic_load_explicit(&p->added, memory_order_acquire);
  for (uint32_t i = 0; i < p->blocks; i++) if (i < a || atomic_load_explicit(&p->block[i].listed, memory_order_relaxed)) n += p->block[i].n;
  return n;
}
static inline uint32_t xnPoolPrepared(const XnPool *p) {
  uint32_t n = 0;
  for (uint32_t i = atomic_load_explicit(&p->added, memory_order_acquire); i < p->blocks; i++) n += atomic_load_explicit(&p->block[i].listed, memory_order_relaxed);
  return n;
}
#endif
