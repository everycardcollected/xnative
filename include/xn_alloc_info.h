// GetResourceAllocationInfo: room for the descriptions of one question. Few of them lie on the caller's stack, more on the
// heap; the answer always speaks of all of them, or it is the API's error value, never of the first few.
#ifndef XN_ALLOC_INFO_H
#define XN_ALLOC_INFO_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

enum { XN_ALLOC_FEW = 16, XN_ALLOC_MAX = 65536 };   // above the maximum the count is taken for rubbish

// few: XN_ALLOC_FEW items of `each` bytes on the caller's stack. NULL: too many, or no memory; the caller must refuse.
static inline void *xnAllocRoom(void *few, uint32_t n, size_t each) {
  if (n <= XN_ALLOC_FEW) return few;
  return n <= XN_ALLOC_MAX ? calloc(n, each) : NULL;
}
static inline void xnAllocRoomDone(void *few, void *room) {
  if (room != few) free(room);
}
#endif
