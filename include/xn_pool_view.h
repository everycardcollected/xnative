// The game's "pool view" is one address range over its whole streaming pool. The game uses it only to name pages. On the consoles where the pool
// grows on demand (src/app/xnative_pool.inc) the part whose blocks are not added yet has no GPU mapping, so a GPU use of an address there would read
// zeros. These count and note such uses; the count should stay 0. lo == hi == 0 (nothing counted) while it does not grow. Our own mapping of the view
// passes the same address check in exec.c and is counted apart (g_xn_pool_view_maps).
#ifndef XN_POOL_VIEW_H
#define XN_POOL_VIEW_H
#include <stdatomic.h>
#include <stdint.h>

enum { XN_PV_COMMAND, XN_PV_PLACED, XN_PV_DESC, XN_PV_ROOT, XN_PV_KINDS, XN_PV_NOTES = 16 };
typedef struct {
  uint64_t va, bytes;     // bytes 0: not known
  const void *caller;     // return address in our program, or in the game's translated code
  uint32_t kind, added;   // added: pages of the view, from its start, that had been added (and so are mapped) at that moment
  _Atomic uint32_t ready;
} XnPoolViewNote;

__attribute__((weak)) _Atomic uint64_t g_xn_pool_view_lo, g_xn_pool_view_hi, g_xn_pool_view_uses, g_xn_pool_view_maps, g_xn_pool_view_kind[XN_PV_KINDS];
__attribute__((weak)) _Atomic uint32_t g_xn_pool_view_added;
__attribute__((weak)) XnPoolViewNote g_xn_pool_view_note[XN_PV_NOTES];
__attribute__((weak)) _Thread_local int g_xn_pool_view_mapping;   // exec.c is checking a map command's addresses

static inline int xnPoolViewHas(uint64_t va) {
  return __builtin_expect(va < atomic_load_explicit(&g_xn_pool_view_hi, memory_order_relaxed), 0) &&
         va >= atomic_load_explicit(&g_xn_pool_view_lo, memory_order_relaxed);
}
__attribute__((noinline, unused)) static void xnPoolViewNote(uint32_t kind, uint64_t va, uint64_t bytes, const void *caller) {
  if (g_xn_pool_view_mapping) { atomic_fetch_add_explicit(&g_xn_pool_view_maps, 1, memory_order_relaxed); return; }
  const uint32_t added = atomic_load_explicit(&g_xn_pool_view_added, memory_order_acquire);
  const uint64_t i = atomic_fetch_add_explicit(&g_xn_pool_view_uses, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_xn_pool_view_kind[kind], 1, memory_order_relaxed);
  if (i >= XN_PV_NOTES) return;
  XnPoolViewNote *n = &g_xn_pool_view_note[i];
  n->va = va; n->bytes = bytes; n->caller = caller; n->kind = kind; n->added = added;
  atomic_store_explicit(&n->ready, 1, memory_order_release);
}
#define xnPoolViewUseOf(kind, va, bytes) do { if (xnPoolViewHas(va)) xnPoolViewNote(kind, va, bytes, __builtin_return_address(0)); } while (0)
#define xnPoolViewUse(va) xnPoolViewUseOf(XN_PV_COMMAND, va, 0)   // memGpuAddr: copies, index and argument buffers, fills, conversions
#endif
