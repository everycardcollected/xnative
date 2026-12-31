// xn_places.m: Metal textures placed in shared heaps (xn_places.h).
#include "xn_places.h"
#import <objc/runtime.h>
#include <pthread.h>
#include <time.h>

enum { HEAP = 32 << 20 };   // 64 MiB costs a larger spare heap, 16 comes late too often; smaller ones do not empty by themselves either
static const char kLease;
static BOOL direct_on;
uint32_t g_xn_places_quiet = 1;
#ifndef PLACES_LAP   // a bench can stop the time here
#define PLACES_LAP(k) ((void)0)
#endif
void xnPlacesDirectOn(void) { direct_on = YES; }

@interface XnBigGone : NSObject { @public id<MTLHeap> _heap; uint64_t _bytes, _at[XN_PLACES_LINES]; } @end
@implementation XnBigGone @end
@interface XnPlaces () { @public
  id<MTLDevice> _dev; XnLedger *_ledger; XnPlacesHost _host;
  pthread_mutex_t _mu;              // taken last: no other lock is taken with it held
  pthread_cond_t _wake;
  XnPlacesCore *_core;
  NSMutableDictionary<NSNumber *, id<MTLHeap>> *_heaps;
  NSMapTable<id<MTLHeap>, id<MTLBuffer>> *_over;   // the buffer over a heap; it goes with the heap
  pthread_t _worker; BOOL _running, _quit, _poked, _make;   // _make: a spare heap was asked for on behalf of the worker
  uint64_t _lateMax, _own, _triggers, _triggerNs, _triggerMax, _triggerFreed, _since, _sinceMost;
  NSMapTable<id<MTLHeap>, id<MTLBuffer>> *_big;    // heaps with one large texture, and the buffer over each
  NSMutableArray<XnBigGone *> *_bigGone;           // of these: the texture is gone, the GPU may still work with it
  uint64_t _bigBytes, _bigWaiting, _bigMade, _bigMax, _bigReturned, _bigReturnedBytes;
} @end
@interface XnPlaceLease : NSObject { @public XnPlaces *_p; uint64_t _lease, _size, _one, _at, _heapBytes; id<MTLHeap> _big; id<MTLBuffer> _over; XnPlaceDirect *_direct; NSMutableIndexSet *_past; BOOL _before; } @end
@implementation XnPlaceLease
- (void)dealloc {
  XnPlaces *p = _p;
  free(_direct);
  _over = nil;               // before the place is free: the heap may go right after
  uint64_t at[XN_PLACES_LINES] = {0};
  pthread_mutex_lock(&p->_mu);
  if (_past && _size) [_past addIndexesInRange:NSMakeRange(_at / 256, (_size + 255) / 256)];
  if (p->_host.handed) p->_host.handed(p->_host.ctx, at);
  if (_big) {
    XnBigGone *g = [XnBigGone new];
    g->_heap = _big; g->_bytes = _heapBytes; memcpy(g->_at, at, sizeof at);
    [p->_bigGone addObject:g];
    p->_bigWaiting += _heapBytes;
    p->_poked = YES;
    pthread_cond_signal(&p->_wake);
  } else xnPlacesCoreLetGo(p->_core, _lease, at);
  pthread_mutex_unlock(&p->_mu);
}
@end
void xnPlacesDescribe(id<MTLTexture> t, uint32_t bytes, uint32_t px) {
  XnPlaceLease *l = objc_getAssociatedObject(t, &kLease);
  if (!l || !l->_over || l->_direct) return;
  XnPlaceDirect *d = calloc(1, sizeof *d);
  if (!d) return;
  *d = (XnPlaceDirect){.heap_gpu = l->_over.gpuAddress, .heap_bytes = l->_heapBytes, .at = l->_at};
  // Looked at on the GPU: usage read, and read with views. Without views Metal may compress what is no block format.
  const MTLTextureUsage u = t.usage, view = MTLTextureUsagePixelFormatView;
  const uint32_t plain = px == 4 ? !(u & ~(MTLTextureUsageShaderRead | view)) : u == (MTLTextureUsageShaderRead | view) && t.pixelFormat < MTLPixelFormatDepth16Unorm;
  const uint32_t flat = (t.textureType == MTLTextureType2D || t.textureType == MTLTextureType2DArray) && t.sampleCount == 1;
  d->why = px == 4 && !plain ? XN_TMD_KIND
         : xnTmDirectMap(&(XnTmDirectShape){bytes, px, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.mipmapLevelCount, (uint32_t)t.arrayLength, flat, !plain, l->_one}, l->_size, &d->map);
  d->shape = xnTmDirectShapeId(d->why, (uint32_t)t.pixelFormat, (uint32_t)u, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.mipmapLevelCount, (uint32_t)t.arrayLength);
  l->_direct = d;
}
const XnPlaceDirect *xnPlacesDirect(id<MTLTexture> t) {
  XnPlaceLease *l = objc_getAssociatedObject(t, &kLease);
  return l ? l->_direct : NULL;
}
uint32_t g_xn_places_move = 1;
uint32_t g_xn_levels_check;
BOOL xnPlacesBefore(id<MTLTexture> t) {
  XnPlaceLease *l = objc_getAssociatedObject(t, &kLease);
  return l && l->_before;
}
uint64_t xnPlacesLease(id<MTLTexture> t) {
  XnPlaceLease *l = objc_getAssociatedObject(t, &kLease);
  return l ? l->_lease : 0;
}
BOOL xnPlacesHolds(id<MTLTexture> tex) {
  for (; tex; tex = tex.parentTexture) if (objc_getAssociatedObject(tex, &kLease)) return YES;
  return NO;
}

@implementation XnPlaces
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
// Listed, committed and requested when it returns: only then may a place in it exist.
static id<MTLHeap> make_heap(XnPlaces *p, uint64_t bytes) {
  MTLHeapDescriptor *d = [MTLHeapDescriptor new];
  d.type = MTLHeapTypePlacement; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked; d.size = bytes;
  id<MTLHeap> h = [p->_dev newHeapWithDescriptor:d];
  if (!h) return nil;
  h.label = @"xnative-places";
  if (!xnLedgerAddMtl(p->_ledger, h, XN_LEDGER_TEX_SPARSE_HEAP, XN_LEDGER_AUTO_BYTES, (uintptr_t)p)) return nil;
  (void)xnLedgerEnsureCommittedMtl(p->_ledger, h, nil, nil, nil, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
  if (xnLedgerIsCommitted(p->_ledger, xnLedgerPtrMtl(h))) return h;
  xnLedgerRemoveMtl(p->_ledger, h);
  return nil;
}
static BOOL ended(XnPlaces *p, uint64_t at[XN_PLACES_LINES]) {
  if (!p->_host.ended) return NO;
  p->_host.ended(p->_host.ctx, at);
  return YES;
}
static void look_locked(XnPlaces *p) {
  uint64_t at[XN_PLACES_LINES] = {0};
  if (!ended(p, at)) return;
  xnPlacesCoreAdvance(p->_core, at);
}
// A large texture's heap whose GPU work has ended, taken off the books; nil: none.
static id<MTLHeap> big_done_locked(XnPlaces *p) {
  uint64_t at[XN_PLACES_LINES] = {0};
  if (!p->_bigGone.count || !ended(p, at)) return nil;
  for (NSUInteger i = 0; i < p->_bigGone.count; i++) {
    XnBigGone *g = p->_bigGone[i];
    int done = 1;
    for (int l = 0; l < XN_PLACES_LINES; l++) done &= g->_at[l] <= at[l];
    if (!done) continue;
    [p->_bigGone removeObjectAtIndex:i];
    [p->_big removeObjectForKey:g->_heap];
    p->_bigWaiting -= g->_bytes; p->_bigBytes -= g->_bytes;
    p->_bigReturned++; p->_bigReturnedBytes += g->_bytes;
    return g->_heap;
  }
  return nil;
}
static void *worker(void *arg) {
  XnPlaces *p = (__bridge XnPlaces *)arg;   // `stop` joins, so p lives
  pthread_setname_np("xnative.places");
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -4);
  // trigger: when a small buffer is to be released, so that the driver gives released heaps to macOS. It keeps each for about a second:
  // 1.5 s after the first, and then again for those that came since. A later release never puts it off.
  uint64_t trigger = 0, last = 0;
  pthread_mutex_lock(&p->_mu);
  while (!p->_quit) @autoreleasepool {
    id<MTLHeap> h = big_done_locked(p);
    const uint32_t back = h ? UINT32_MAX : xnPlacesCoreHeapReturn(p->_core);
    if (back != UINT32_MAX) {
      h = p->_heaps[@(back)];
      [p->_heaps removeObjectForKey:@(back)];
      [p->_over removeObjectForKey:h];
    }
    if (h) {
      p->_since += h.allocatedSize; if (p->_since > p->_sinceMost) p->_sinceMost = p->_since;
      pthread_mutex_unlock(&p->_mu);
      xnLedgerRemoveMtl(p->_ledger, h);
      (void)xnLedgerCommit(p->_ledger, XN_LEDGER_COMMIT_BEFORE_MAP);   // off the list now, not with the next page edit
      h = nil;
      last = now_ns() + 1500000000ull;
      if (!trigger) trigger = last;
      pthread_mutex_lock(&p->_mu);
      continue;
    }
    if (p->_make || xnPlacesCoreHeapWanted(p->_core)) {
      p->_make = NO;
      pthread_mutex_unlock(&p->_mu);
      h = make_heap(p, HEAP);
      pthread_mutex_lock(&p->_mu);
      if (h) { p->_heaps[@(xnPlacesCoreHeapAdd(p->_core, 0))] = h; continue; }
      xnPlacesCoreHeapFailed(p->_core);   // no memory: asked again at the next look
    }
    if (trigger && now_ns() >= trigger) {
      trigger = last > trigger ? last : 0;
      p->_triggers++;
      p->_since = 0;
      pthread_mutex_unlock(&p->_mu);
      const uint64_t had = p->_dev.currentAllocatedSize, t0 = now_ns();
      @autoreleasepool { (void)[p->_dev newBufferWithLength:16384 options:MTLResourceStorageModePrivate]; }
      const uint64_t took = now_ns() - t0, has = p->_dev.currentAllocatedSize;
      pthread_mutex_lock(&p->_mu);
      p->_triggerNs += took; if (took > p->_triggerMax) p->_triggerMax = took;
      if (has < had) p->_triggerFreed += had - has;
      continue;
    }
    if (p->_poked) { p->_poked = NO; continue; }   // something changed while the lock was open
    if (trigger) {
      const struct timespec half = {0, 500000000};
      pthread_cond_timedwait_relative_np(&p->_wake, &p->_mu, &half);
    } else pthread_cond_wait(&p->_wake, &p->_mu);
  }
  pthread_mutex_unlock(&p->_mu);
  return NULL;
}
- (instancetype)initWithDevice:(id<MTLDevice>)dev ledger:(XnLedger *)ledger host:(XnPlacesHost)host {
  if (!(self = [super init])) return nil;
  _dev = dev; _ledger = ledger; _host = host;
  pthread_mutex_init(&_mu, NULL);
  pthread_cond_init(&_wake, NULL);
  _core = xnPlacesCoreNew(HEAP);
  _heaps = [NSMutableDictionary new];
  _over = [NSMapTable strongToStrongObjectsMapTable];
  _big = [NSMapTable strongToStrongObjectsMapTable];
  _bigGone = [NSMutableArray new];
  _running = pthread_create(&_worker, NULL, worker, (__bridge void *)self) == 0;
  if (!_running) return nil;
  return self;
}
- (void)dealloc {   // every lease holds self, so no place is left
  xnPlacesCoreFree(_core);
  pthread_cond_destroy(&_wake);
  pthread_mutex_destroy(&_mu);
}
static id<MTLTexture> finish(XnPlaces *p, XnPlaceLease *lease, id<MTLHeap> heap, MTLTextureDescriptor *desc) {
  if (lease->_over && desc.arrayLength > 1) {
    MTLTextureDescriptor *one = [desc copy];
    one.arrayLength = 1;
    if (one.textureType == MTLTextureType2DArray) one.textureType = MTLTextureType2D;   // an array of one slice would be rounded up as well
    lease->_one = [p->_dev heapTextureSizeAndAlignWithDescriptor:one].size;
  }
  PLACES_LAP(4);
  id<MTLTexture> t = [heap newTextureWithDescriptor:desc offset:lease->_at];
  PLACES_LAP(5);
  if (!t) return nil;   // the lease goes, and the place with it
  if (g_xn_levels_check) {   // what lay in the heap before, in units of 256 bytes
    static char kPast;
    pthread_mutex_lock(&p->_mu);
    NSMutableIndexSet *past = objc_getAssociatedObject(heap, &kPast);
    if (!past) objc_setAssociatedObject(heap, &kPast, past = [NSMutableIndexSet new], OBJC_ASSOCIATION_RETAIN);
    lease->_past = past;
    lease->_before = [past intersectsIndexesInRange:NSMakeRange(lease->_at / 256, (lease->_size + 255) / 256)];
    pthread_mutex_unlock(&p->_mu);
  }
  objc_setAssociatedObject(t, &kLease, lease, OBJC_ASSOCIATION_RETAIN);
  PLACES_LAP(6);
  return t;
}
static id<MTLTexture> big_texture(XnPlaces *p, MTLTextureDescriptor *desc, MTLSizeAndAlign sa) {
  const uint64_t t0 = now_ns(), bytes = (sa.size + 16383) / 16384 * 16384;
  id<MTLHeap> h = make_heap(p, bytes);
  if (!h) return nil;
  id<MTLBuffer> over = [h newBufferWithLength:bytes options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
  XnPlaceLease *lease = [XnPlaceLease new];
  lease->_p = p; lease->_size = sa.size; lease->_heapBytes = bytes; lease->_big = h; lease->_over = over;
  pthread_mutex_lock(&p->_mu);
  [p->_big setObject:over ?: (id)NSNull.null forKey:h];
  p->_bigBytes += bytes; p->_bigMade++;
  const uint64_t ns = now_ns() - t0;
  if (ns > p->_bigMax) p->_bigMax = ns;
  pthread_mutex_unlock(&p->_mu);
  return finish(p, lease, h, desc);
}
- (uint32_t)movable:(XnPlaceMove *)out max:(uint32_t)max bytes:(uint64_t)bytes now:(uint64_t)now {
  pthread_mutex_lock(&_mu);
  const uint32_t n = xnPlacesCoreMovable(_core, now, max, bytes, out);
  pthread_mutex_unlock(&_mu);
  return n;
}
- (id<MTLTexture>)texture:(MTLTextureDescriptor *)desc tag:(uint32_t)tag {
  PLACES_LAP(0);
  const MTLSizeAndAlign sa = [_dev heapTextureSizeAndAlignWithDescriptor:desc];
  PLACES_LAP(1);
  if (!sa.size || sa.size > HEAP / 4) {
    id<MTLTexture> t = sa.size && direct_on ? big_texture(self, desc, sa) : nil;
    if (!t) { pthread_mutex_lock(&_mu); _own++; pthread_mutex_unlock(&_mu); }
    return t;
  }
  XnPlace at = {0};
  id<MTLHeap> heap = nil;
  pthread_mutex_lock(&_mu);
  uint64_t l = xnPlacesCoreTake(_core, sa.size, sa.align, tag, &at);
  if (!l) { look_locked(self); l = xnPlacesCoreTake(_core, sa.size, sa.align, tag, &at); }
  while (!l) {   // the worker is late
    const uint64_t t0 = now_ns();
    pthread_mutex_unlock(&_mu);
    id<MTLHeap> h = make_heap(self, HEAP);
    pthread_mutex_lock(&_mu);
    if (!h) { _own++; pthread_mutex_unlock(&_mu); return nil; }
    _heaps[@(xnPlacesCoreHeapAdd(_core, 1))] = h;
    const uint64_t ns = now_ns() - t0;
    if (ns > _lateMax) _lateMax = ns;
    l = xnPlacesCoreTake(_core, sa.size, sa.align, tag, &at);
  }
  heap = _heaps[@(at.heap)];
  id<MTLBuffer> over = [_over objectForKey:heap];
  if (!over && direct_on) {
    over = [heap newBufferWithLength:HEAP options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
    if (over) [_over setObject:over forKey:heap];
  }
  PLACES_LAP(2);
  const uint32_t quiet = __atomic_load_n(&g_xn_places_quiet, __ATOMIC_RELAXED);
  if (quiet) {   // the worker has something to do only when the spare was taken
    if (xnPlacesCoreHeapWanted(_core)) { _make = _poked = YES; pthread_cond_signal(&_wake); }
  } else {
    _poked = YES;
    pthread_cond_signal(&_wake);   // the spare may just have been taken
  }
  pthread_mutex_unlock(&_mu);
  PLACES_LAP(3);
  XnPlaceLease *lease = [XnPlaceLease new];
  lease->_p = self; lease->_lease = l; lease->_size = sa.size; lease->_at = at.at; lease->_over = over; lease->_heapBytes = HEAP;
  return finish(self, lease, heap, desc);
}
- (void)look {
  pthread_mutex_lock(&_mu);
  look_locked(self);
  _poked = YES;
  pthread_cond_signal(&_wake);
  pthread_mutex_unlock(&_mu);
}
- (void)stats:(XnPlacesStats *)out {
  pthread_mutex_lock(&_mu);
  xnPlacesCoreStats(_core, &out->core);
  out->late_max_ns = _lateMax; out->own = _own; out->triggers = _triggers;
  out->trigger_ns = _triggerNs; out->trigger_max_ns = _triggerMax; out->trigger_freed = _triggerFreed; out->since_bytes = _since; out->since_most = _sinceMost;
  out->big = _big.count; out->big_bytes = _bigBytes; out->big_waiting_bytes = _bigWaiting; out->big_made = _bigMade; out->big_max_ns = _bigMax;
  out->big_returned = _bigReturned; out->big_returned_bytes = _bigReturnedBytes;
  pthread_mutex_unlock(&_mu);
}
- (void)stop {
  pthread_mutex_lock(&_mu);
  _quit = YES;
  _host = (XnPlacesHost){0};
  pthread_cond_signal(&_wake);
  pthread_mutex_unlock(&_mu);
  if (_running) pthread_join(_worker, NULL);
  _running = NO;
  [_over removeAllObjects];
  for (id<MTLHeap> h in _heaps.allValues) xnLedgerRemoveMtl(_ledger, h);
  for (id<MTLHeap> h in _big) xnLedgerRemoveMtl(_ledger, h);
}
@end
