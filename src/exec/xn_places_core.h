// xn_places_core.h: src/core_rs/places from C. The rules are in its core.rs. One lock over every call.
#ifndef XN_PLACES_CORE_H
#define XN_PLACES_CORE_H
#include <stdint.h>
enum { XN_PLACES_LINES = 4 };   // three queues and the async present
typedef struct XnPlacesCore XnPlacesCore;
typedef struct { uint64_t lease, bytes; uint32_t tag, pad; } XnPlaceMove;
typedef struct { uint32_t heap, pad; uint64_t at, bytes; } XnPlace;
typedef struct { uint64_t heaps, heap_bytes, free_bytes, empty_bytes, places, place_bytes, waiting, waiting_bytes, made, made_late, returned, returned_bytes, most_heap_bytes, leaving, stuck, emptied, fill[4], sizes[4], holes; } XnPlacesCoreStats;
XnPlacesCore *xnPlacesCoreNew(uint64_t heap_bytes);
void     xnPlacesCoreFree(XnPlacesCore *);
int      xnPlacesCoreHeapWanted(XnPlacesCore *);
void     xnPlacesCoreHeapFailed(XnPlacesCore *);
uint32_t xnPlacesCoreHeapAdd(XnPlacesCore *, int late);
uint32_t xnPlacesCoreHeapReturn(XnPlacesCore *);
uint64_t xnPlacesCoreTake(XnPlacesCore *, uint64_t bytes, uint64_t align, uint32_t tag, XnPlace *out);
uint32_t xnPlacesCoreMovable(XnPlacesCore *, uint64_t now, uint32_t max, uint64_t bytes, XnPlaceMove *out);
void     xnPlacesCoreLetGo(XnPlacesCore *, uint64_t lease, const uint64_t handed[XN_PLACES_LINES]);
void     xnPlacesCoreAdvance(XnPlacesCore *, const uint64_t ended[XN_PLACES_LINES]);
void     xnPlacesCoreStats(const XnPlacesCore *, XnPlacesCoreStats *out);
#endif
