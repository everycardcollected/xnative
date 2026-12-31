// xn_places.h: Metal textures in shared heaps that are on the residency list. The rules: src/core_rs/places/core.rs.
//
// A place is held by the Metal texture. Metal keeps a texture for as long as one of its views, so a view holds it too. When the
// texture is gone, the place waits until all work that exists at that moment has ended on the GPU, then somebody else gets it.
#ifndef XN_PLACES_H
#define XN_PLACES_H
#import <Metal/Metal.h>
#include "xn_ledger.h"
#include "xn_places_core.h"
#include "xn_tm_direct.h"

typedef struct { XnPlacesCoreStats core; uint64_t late_max_ns, own, triggers;   // own: textures that got storage of their own after all
  // Large textures, each in a heap of its own (direct writing only). waiting: the texture is gone, the GPU works. Their heaps are not in `core`.
  uint64_t big, big_bytes, big_waiting_bytes, big_made, big_max_ns, big_returned, big_returned_bytes;
  // The small buffer that makes the driver give released heaps back (`triggers` times): how long it took, by how much Metal's memory was
  // smaller right after, and what was released since the last one, now and at most.
  uint64_t trigger_ns, trigger_max_ns, trigger_freed, since_bytes, since_most; } XnPlacesStats;
// `handed`: the last ticket and the last async present that exist now, the one that is being written included. `ended`: up to
// which all have ended. Both may be called with any lock held and must take none.
typedef struct { void *ctx; void (*handed)(void *ctx, uint64_t at[XN_PLACES_LINES]); void (*ended)(void *ctx, uint64_t at[XN_PLACES_LINES]); } XnPlacesHost;

@interface XnPlaces : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)dev ledger:(XnLedger *)ledger host:(XnPlacesHost)host;
// With direct writing on, a texture too large for the shared heaps gets a heap of its own, which goes back to macOS with it.
// nil: too large for a heap without that, or there is no memory. The heap is listed and requested when this returns.
// tag: whose it is, see `movable`.
- (id<MTLTexture>)texture:(MTLTextureDescriptor *)desc tag:(uint32_t)tag;
// Textures in heaps that are to become empty: make them anew and let the old ones go. Nothing while the heaps are well filled.
// now: a frame number from 1 on.
- (uint32_t)movable:(XnPlaceMove *)out max:(uint32_t)max bytes:(uint64_t)bytes now:(uint64_t)now;
// Gives places back whose work has ended, and wakes the worker. Any thread; waits for nothing.
- (void)look;
- (void)stats:(XnPlacesStats *)out;
// No GPU work is left and `host` ends. Textures may live on.
- (void)stop;
@end
extern uint32_t g_xn_places_quiet;   // 1 (default): a new texture wakes the worker only when the spare heap was taken; 0: each time (test_xn_places.m)
// Direct writing (xn_tm_direct.h). On: every heap made from now on has a buffer over it. Before the first XnPlaces only.
void xnPlacesDirectOn(void);
// The texture's place for writing into it, valid as long as the texture. why: XN_TMD_OK, or why it has to be filled by copies.
typedef struct { uint64_t heap_gpu, heap_bytes, at; uint32_t why; XnTmDirectMap map; uint64_t shape; } XnPlaceDirect;   // shape: xnTmDirectShapeId, for the log
// Works the layout out. Once, before anybody else has the texture. A block has `bytes` bytes and `px` texels on each side.
void xnPlacesDescribe(id<MTLTexture> tex, uint32_t bytes, uint32_t px);
const XnPlaceDirect *xnPlacesDirect(id<MTLTexture> tex);   // NULL: not in a shared heap, a view, or not described
BOOL xnPlacesBefore(id<MTLTexture>);   // another texture lay there before, in whole or in part. Known under g_xn_levels_check only
uint64_t xnPlacesLease(id<MTLTexture> tex);   // its lease in a shared heap, 0: none, or a view
BOOL xnPlacesHolds(id<MTLTexture> tex);   // tex, or the texture it is a view of, lies in a shared heap
#endif
