// Slot metadata outlives guest Release while an admitted COM call still uses it.
// This is separate from both the guest's reference count and host COM ownership.
#ifndef XNATIVE_COM_SLOT_H
#define XNATIVE_COM_SLOT_H
#include <stdatomic.h>
#include <stdint.h>

typedef struct {
  _Atomic uint32_t pins;
  uint32_t kind;
  void *host_ptr;
  uint64_t obj_va;
  uint32_t refs, next_free;  // registry lock only
} XnComEntry;

// The runtime admits COM calls until destructive teardown. Keep the two
// hot counters private to each guest thread instead of contending on the
// same cache lines. Padding also works when the runtime is calloc'd.
enum { XN_COM_THREADS = 128 };
typedef struct {
  _Atomic uint64_t admissions, thunks;
  uint8_t pad[128];
} XnComLane;

#define XN_COM_CLOSED (UINT64_C(1) << 63)

static inline void xnComInitLanes(XnComLane *lanes) {
  for (unsigned i = 0; i <= XN_COM_THREADS; ++i) {
    atomic_init(&lanes[i].admissions, 0);
    atomic_init(&lanes[i].thunks, 0);
  }
}

static inline int xnComEnter(XnComLane *lane) {
  uint64_t state = atomic_load_explicit(&lane->admissions, memory_order_relaxed);
  while (state < XN_COM_CLOSED - 1) {
    if (atomic_compare_exchange_weak_explicit(&lane->admissions, &state, state + 1,
                                               memory_order_acquire, memory_order_relaxed)) return 1;
  }
  return 0;
}

// A racing close changes the same word as the count. If it wins, the
// caller still owns its reference and must release under the drain lock.
static inline int xnComLeaveOpen(XnComLane *lane) {
  uint64_t state = atomic_load_explicit(&lane->admissions, memory_order_relaxed);
  while (!(state & XN_COM_CLOSED)) {
    if (atomic_compare_exchange_weak_explicit(&lane->admissions, &state, state - 1,
                                               memory_order_release, memory_order_relaxed)) return 1;
  }
  return 0;
}

static inline int xnComLeaveClosed(XnComLane *lane) {
  return atomic_fetch_sub_explicit(&lane->admissions, 1, memory_order_release) == XN_COM_CLOSED + 1;
}

// Close every lane before polling any count. From then on each count
// can only decrease, even when a guest thread slot is recycled.
static inline void xnComCloseLanes(XnComLane *lanes) {
  for (unsigned i = 0; i <= XN_COM_THREADS; ++i)
    atomic_fetch_or_explicit(&lanes[i].admissions, XN_COM_CLOSED, memory_order_acq_rel);
}

static inline int xnComBusy(const XnComLane *lanes) {
  for (unsigned i = 0; i <= XN_COM_THREADS; ++i)
    if (atomic_load_explicit(&lanes[i].admissions, memory_order_acquire) & ~XN_COM_CLOSED) return 1;
  return 0;
}

#define XN_COM_OPEN (UINT32_C(1) << 31)

// The registry owns one pin from publication through clearing the guest
// object. No field used by a caller can change until the last pin drops.
static inline void xnComPublish(XnComEntry *e, uint32_t kind, void *host_ptr, uint64_t va) {
  e->kind = kind;
  e->host_ptr = host_ptr;
  e->obj_va = va;
  e->refs = 1;
  e->next_free = UINT32_MAX;
  atomic_store_explicit(&e->pins, XN_COM_OPEN | 1u, memory_order_release);
}

static inline int xnComIsOpen(const XnComEntry *e) {
  return (atomic_load_explicit(&e->pins, memory_order_relaxed) & XN_COM_OPEN) != 0;
}

static inline int xnComTryPin(XnComEntry *e) {
  uint32_t state = atomic_load_explicit(&e->pins, memory_order_relaxed);
  while ((state & XN_COM_OPEN) && state != UINT32_MAX) {
    if (atomic_compare_exchange_weak_explicit(&e->pins, &state, state + 1u,
                                               memory_order_acquire, memory_order_relaxed)) return 1;
  }
  return 0;
}

// Called once under the registry lock. Only the last drop may recycle.
static inline void xnComClose(XnComEntry *e) {
  atomic_fetch_and_explicit(&e->pins, ~XN_COM_OPEN, memory_order_relaxed);
  e->refs = 0;
}

static inline int xnComDrop(XnComEntry *e) {
  return atomic_fetch_sub_explicit(&e->pins, 1u, memory_order_acq_rel) == 1u;
}

// A command list takes a block of places in a row: the title writes inline state behind the object. Released blocks wait
// in a queue of their own and are used again in order of age, and only while XN_COM_LIST_WAIT of them wait (or the table
// is full), so that a stale pointer of the title does not meet a new list at once. All under the registry lock.
enum { XN_COM_LIST_SLOTS = 64, XN_COM_LIST_WAIT = 64 };
typedef struct {
  uint32_t head, tail, waiting;  // blocks, by their first place
  uint64_t made, released;
} XnComLists;

static inline void xnComListsInit(XnComLists *l) {
  *l = (XnComLists){.head = UINT32_MAX, .tail = UINT32_MAX};
}

// The last pin on the list's entry has dropped.
static inline void xnComListGive(XnComEntry *entries, XnComLists *l, uint32_t idx) {
  entries[idx].next_free = UINT32_MAX;
  if (l->tail != UINT32_MAX) entries[l->tail].next_free = idx;
  else l->head = idx;
  l->tail = idx;
  l->waiting++;
  l->released++;
}

// First place of a block, UINT32_MAX: the table is full. *used: places taken so far, of max.
static inline uint32_t xnComListTake(XnComEntry *entries, XnComLists *l, uint32_t *used, uint32_t max) {
  const int room = max - *used >= XN_COM_LIST_SLOTS;
  uint32_t idx;
  if (l->head != UINT32_MAX && (l->waiting >= XN_COM_LIST_WAIT || !room)) {
    idx = l->head;
    l->head = entries[idx].next_free;
    if (l->head == UINT32_MAX) l->tail = UINT32_MAX;
    l->waiting--;
  } else if (room) {
    idx = *used;
    *used += XN_COM_LIST_SLOTS;
  } else {
    return UINT32_MAX;
  }
  l->made++;
  return idx;
}
#endif
