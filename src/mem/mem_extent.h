// The record of one memory block (extent) of mem.m, and how it is emptied when the block is given back.
#ifndef XN_MEM_EXTENT_H
#define XN_MEM_EXTENT_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __OBJC__
#import <Metal/Metal.h>
typedef id<MTLHeap> ExtentHeap;
typedef id<MTLBuffer> ExtentBuffer;
#else
typedef void *ExtentHeap, *ExtentBuffer;
#endif

typedef struct { ExtentHeap heap; ExtentBuffer dense; char *base; uint32_t used; _Atomic uint32_t pins; int resident; uint64_t edit; } Extent; // edit: the last ticket that brought or took a mapping of it

// All but pins. memPagePin takes no lock: it adds its pin, sees that the page is gone and takes the pin back. A block may be
// given back between the two. With the count cleared here it would go below zero, and the block could never be given back again.
static inline void extentClear(Extent *x) {
  x->heap = NULL; x->dense = NULL; x->used = 0; x->resident = 0; x->edit = 0;
  __atomic_store_n(&x->base, NULL, __ATOMIC_RELEASE);
}
#endif
