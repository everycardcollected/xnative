// Putting one extent on the committed residency list without holding the memory lock meanwhile. The page
// fault path takes that lock, and a list commit can take 80 ms, so a listing under it can stop a game thread.
//
// The order is the point: `mark` (Extent.resident = 1) comes last. A submit that sees the mark does no commit of its
// own, so a mark set earlier would let it map pages of a heap that is on no committed list. A submit that does not see
// it lists the extent again, which adds nothing and waits for the request already under way.
#ifndef XN_MEM_LIST_H
#define XN_MEM_LIST_H
#include <stdatomic.h>
#include <stdint.h>

typedef struct {
  void *ctx;
  int (*wanted)(void *ctx, uint32_t e);   // under the memory lock: the extent exists and carries no mark. 1: it is pinned
  void (*list)(void *ctx, uint32_t e);    // no memory lock: add, commit, and the request has returned
  void (*mark)(void *ctx, uint32_t e);    // under the memory lock; ends the pin. Without it the extent could be given back and
                                          // made anew during `list`, and the mark would stand on a heap that is on no list
} MemListOps;

static inline int memListOne(const MemListOps *o, uint32_t e) {
  if (!o->wanted(o->ctx, e)) return 0;
#if XN_POOL_PLANT == 1   // tests/unit/test_pool_on_demand.c: marked before the commit
  o->mark(o->ctx, e);
  o->list(o->ctx, e);
#else
  o->list(o->ctx, e);
  o->mark(o->ctx, e);
#endif
  return 1;
}

// Extents to list before the next submit takes the memory lock. Any thread adds; the submitting thread empties it.
enum { MEM_LATE_EXTENTS = 1 << 14 };
typedef struct { _Atomic uint32_t n; _Atomic uint64_t bits[MEM_LATE_EXTENTS / 64]; } MemLate;
static inline void memLateAdd(MemLate *l, uint32_t e) {
  if (e >= MEM_LATE_EXTENTS) return;
  if (!(atomic_fetch_or_explicit(&l->bits[e / 64], 1ull << e % 64, memory_order_relaxed) >> e % 64 & 1))
    atomic_fetch_add_explicit(&l->n, 1, memory_order_release);
}
static inline uint32_t memLateDrain(MemLate *l, const MemListOps *o) {
  uint32_t left = atomic_load_explicit(&l->n, memory_order_acquire), did = 0;
  for (uint32_t w = 0; left && w < MEM_LATE_EXTENTS / 64; w++) {
    for (uint64_t b = atomic_exchange_explicit(&l->bits[w], 0, memory_order_acquire); b; b &= b - 1) {
      atomic_fetch_sub_explicit(&l->n, 1, memory_order_relaxed);
      if (left) left--;
      did += (uint32_t)memListOne(o, w * 64 + (uint32_t)__builtin_ctzll(b));
    }
  }
  return did;
}
#endif
