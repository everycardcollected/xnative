// src/exec/xn_places.m with a GPU that is only pretended: the test says which work was handed over and which has ended.
//   test_xn_places          a pretended Metal device as well
//   test_xn_places_gpu      the same cases with real heaps and textures (-DREAL_DEVICE); no command is sent
// Planted faults: tests/places/glue_mutants.py.
#ifdef REAL_DEVICE
#include "mem_limit.h"
#else
#define memLimitStart(d, m) ((void)0)
#define memLimitRc(rc) (rc)
#define memLimitCheck() ((void)0)
#endif
#include "xn_places.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifndef REAL_DEVICE
// What xn_places.m and the ledger ask of Metal. As Metal does it: a view holds its texture, a texture its heap.
@interface FakeTexture : NSObject
@property(strong) id heap; @property(strong) id parentTexture; @property NSUInteger heapOffset, allocatedSize;
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)f;
@end
@implementation FakeTexture
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)f { (void)f; FakeTexture *v = [FakeTexture new]; v.parentTexture = self; return v; }
@end
@interface FakeHeap : NSObject
@property NSUInteger allocatedSize; @property(copy) NSString *label;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)at;
- (id)newBufferWithLength:(NSUInteger)n options:(MTLResourceOptions)o offset:(NSUInteger)at;
@end
@implementation FakeHeap
- (id)newBufferWithLength:(NSUInteger)n options:(MTLResourceOptions)o offset:(NSUInteger)at { (void)n; (void)o; (void)at; return [NSObject new]; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)at {
  FakeTexture *t = [FakeTexture new]; t.heap = self; t.heapOffset = at; t.allocatedSize = d.width * d.height * 4; return t;
}
@end
@interface FakeDevice : NSObject
@end
@implementation FakeDevice
- (NSUInteger)currentAllocatedSize { return 0; }
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d { return (MTLSizeAndAlign){d.width * d.height * 4, 128}; }
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)d { FakeHeap *h = [FakeHeap new]; h.allocatedSize = d.size; return h; }
- (id)newBufferWithLength:(NSUInteger)n options:(MTLResourceOptions)o { (void)n; (void)o; return [NSObject new]; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d { (void)d; return [FakeTexture new]; }
@end
#endif

static id<MTLDevice> dev;
static _Atomic uint64_t handed_t, handed_p, ended_t, ended_p;
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void h_handed(void *c, uint64_t at[XN_PLACES_LINES]) { (void)c; at[0] = handed_t; at[3] = handed_p; }
static void h_ended(void *c, uint64_t at[XN_PLACES_LINES]) { (void)c; at[0] = ended_t; at[3] = ended_p; }

// The residency list: what is added, and what of it is committed.
static pthread_mutex_t list_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableSet *added, *committed;
static void l_add(void *c, uint32_t b, const void *a) { (void)c; (void)b; pthread_mutex_lock(&list_mu); [added addObject:(__bridge id)a]; pthread_mutex_unlock(&list_mu); }
static void l_remove(void *c, uint32_t b, const void *a) { (void)c; (void)b; pthread_mutex_lock(&list_mu); [added removeObject:(__bridge id)a]; pthread_mutex_unlock(&list_mu); }
static void l_commit(void *c, uint32_t b) { (void)c; (void)b; pthread_mutex_lock(&list_mu); committed = [added mutableCopy]; pthread_mutex_unlock(&list_mu); }
static void l_nothing(void *c) { (void)c; }
static int listed(id a) { pthread_mutex_lock(&list_mu); const int y = [committed containsObject:a]; pthread_mutex_unlock(&list_mu); return y; }
static NSUInteger on_list(void) { pthread_mutex_lock(&list_mu); const NSUInteger n = committed.count; pthread_mutex_unlock(&list_mu); return n; }

static XnLedger *ledger;
static XnPlaces *start(void) {
  handed_t = 1; handed_p = 0; ended_t = 0; ended_p = 0;
  added = [NSMutableSet new]; committed = [NSMutableSet new];
  const XnLedgerBackend be = {NULL, l_add, l_remove, l_commit, l_nothing, l_nothing, NULL, NULL};
  ledger = xnLedgerCreate(&be, 0);
  return [[XnPlaces alloc] initWithDevice:dev ledger:ledger host:(XnPlacesHost){NULL, h_handed, h_ended}];
}
static MTLTextureDescriptor *desc(uint32_t w) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:w mipmapped:NO];
  d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  return d;
}
static XnPlacesStats stats(XnPlaces *p) { XnPlacesStats s; [p stats:&s]; return s; }
static int same(id<MTLTexture> t, id<MTLHeap> h, NSUInteger at) { return t.heap == h && t.heapOffset == at; }

// A place is not handed out again before all work that existed when its last holder went has ended.
static void case_wait(int line) { @autoreleasepool {
  XnPlaces *p = start();
  id<MTLHeap> h; NSUInteger at;
  if (line) handed_p = 1;
  @autoreleasepool {
    id<MTLTexture> t = [p texture:desc(128) tag:1];
    CHECK(t && t.heap && listed(t.heap), "no texture in a listed heap");
    h = t.heap; at = t.heapOffset;
  }
  if (line) ended_t = 1;
  [p look];
  CHECK(stats(p).core.waiting == 1, "the place does not wait");
  @autoreleasepool { CHECK(!same([p texture:desc(128) tag:1], h, at), "handed out while the GPU works"); }
  ended_t = 1; ended_p = 1;
  [p look];
  CHECK(stats(p).core.places == 0, "the place does not come back");
  @autoreleasepool { CHECK(same([p texture:desc(128) tag:1], h, at), "not used again"); }
  [p stop];
} }
// A view alone keeps the place.
static void case_view(void) { @autoreleasepool {
  XnPlaces *p = start();
  id<MTLTexture> v, vv;
  @autoreleasepool {
    id<MTLTexture> t = [p texture:desc(128) tag:1];
    v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
    vv = [v newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
    CHECK(xnPlacesHolds(t) && xnPlacesHolds(v) && xnPlacesHolds(vv), "a view of a placed texture is not known as one");
  }
  ended_t = 1;
  [p look];
  CHECK(stats(p).core.places == 1 && stats(p).core.waiting == 0, "the view does not hold the place");
  @autoreleasepool { v = nil; }
  CHECK(stats(p).core.waiting == 0, "the view of the view does not hold the place");
  @autoreleasepool { vv = nil; }
  [p look];
  CHECK(stats(p).core.places == 0, "the place does not come back after the views");
  CHECK(!xnPlacesHolds([dev newTextureWithDescriptor:desc(128)]), "a texture of its own is taken for a placed one");
  [p stop];
} }
// More at once than the spare heap holds; then all go, and the heaps leave the list and are released.
static void case_burst(void) { @autoreleasepool {
  XnPlaces *p = start();
  NSUInteger one = 0;
  @autoreleasepool {
    NSMutableArray<id<MTLTexture>> *all = [NSMutableArray new];
    NSMutableSet *seen = [NSMutableSet new];
    for (uint32_t i = 0; i < 3000; i++) {
      id<MTLTexture> t = [p texture:desc(i % 3 ? 128 : 64) tag:1];
      CHECK(t && listed(t.heap), "texture %u is in no listed heap", i);
      if (!t) break;
      NSString *k = [NSString stringWithFormat:@"%p %lu", t.heap, (unsigned long)t.heapOffset];
      CHECK(![seen containsObject:k], "two textures at %s", k.UTF8String);
      [seen addObject:k];
      [all addObject:t];
      if (!(i & 255)) memLimitCheck();
    }
    const XnPlacesStats s = stats(p);
    printf("  3,000 at once: heaps %llu, late %llu, slowest %.2f ms, free in heaps %.1f MiB\n", s.core.heaps, s.core.made_late, s.late_max_ns / 1e6, s.core.free_bytes / 1048576.0);
    one = on_list();
    CHECK(s.core.places == 3000 && one >= s.core.heaps, "%llu places, %lu on the list, %llu heaps", s.core.places, (unsigned long)one, s.core.heaps);
  }
  ended_t = 1;
  XnPlacesStats s = stats(p);
  for (int i = 0; i < 80 && (s.core.heaps != 1 || on_list() != 1 || !s.triggers); i++) { [p look]; usleep(50000); s = stats(p); }
  CHECK(s.core.places == 0 && s.core.heaps == 1 && on_list() == 1, "left: %llu places, %llu heaps, %lu on the list", s.core.places, s.core.heaps, (unsigned long)on_list());
  CHECK(s.core.returned == s.core.made - 1 && s.triggers, "returned %llu of %llu, %llu small buffers", s.core.returned, s.core.made, s.triggers);
  [p stop];
} }
typedef struct { __unsafe_unretained XnPlaces *p; uint32_t seed; _Atomic uint32_t *owner; int clash; } Arg;
static void *maker(void *v) {
  Arg *a = v;
  uint32_t r = a->seed;
  NSMutableArray<id<MTLTexture>> *mine = [NSMutableArray new];
  for (int i = 0; i < 4000; i++) @autoreleasepool {
    r = r * 1664525u + 1013904223u;
    if (mine.count > 100 || (mine.count && r >> 30 == 0)) [mine removeObjectAtIndex:(r >> 8) % mine.count];
    else { id<MTLTexture> t = [a->p texture:desc(32 << (r >> 12 & 1)) tag:1]; if (t) [mine addObject:t]; else a->clash++; }
    if (!(i & 15)) { atomic_fetch_add(&handed_t, 1); [a->p look]; }
  }
  return NULL;
}
static void case_threads(void) { @autoreleasepool {
  XnPlaces *p = start();
  Arg a[4]; pthread_t t[4];
  for (uint32_t i = 0; i < 4; i++) { a[i] = (Arg){p, i + 1, NULL, 0}; pthread_create(&t[i], NULL, maker, &a[i]); }
  for (int i = 0; i < 200; i++) { usleep(1000); const uint64_t h = handed_t; ended_t = h > 2 ? h - 2 : 0; }
  int clash = 0;
  for (uint32_t i = 0; i < 4; i++) { pthread_join(t[i], NULL); clash += a[i].clash; }
  ended_t = handed_t;
  [p look];
  CHECK(!clash, "%d textures got no place", clash);
  CHECK(stats(p).core.places == 0, "%llu places left", stats(p).core.places);
  [p stop];
} }
// Textures may outlive the end.
static void case_stop(void) { @autoreleasepool {
  id<MTLTexture> t;
  @autoreleasepool { XnPlaces *p = start(); t = [p texture:desc(128) tag:1]; [p stop]; }
  CHECK(t.heap, "the texture lost its heap");
  // `stop` takes every heap off; the list shows it with the next commit, which at the end of the game never comes.
  const NSUInteger before = on_list();
  (void)xnLedgerCommit(ledger, XN_LEDGER_COMMIT_SHUTDOWN);
  CHECK(on_list() == 0, "%lu heaps left on the list, %lu before the commit", (unsigned long)on_list(), (unsigned long)before);
  printf("  stop: %lu heaps on the list, %lu after the commit\n", (unsigned long)before, (unsigned long)on_list());
  t = nil;
} }

// Large textures. Without direct writing they get no place. With it each has a heap that leaves the list once the last view is gone and
// all work has ended, and a small buffer comes after it.
static void case_big(void) { @autoreleasepool {
  XnPlaces *p = start();
  CHECK(![p texture:desc(2048) tag:1] && stats(p).own == 1, "a large texture in a shared heap");
  xnPlacesDirectOn();
  id<MTLTexture> v, stays;
  __weak id<MTLHeap> gone;
  @autoreleasepool {
    id<MTLTexture> t = [p texture:desc(2048) tag:1];
    stays = [p texture:desc(2048) tag:1];
    CHECK(t && stays && t.heap != stays.heap && listed(t.heap) && listed(stays.heap) && xnPlacesHolds(t), "no heap of its own on the list");
    gone = t.heap;
    v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
  }
  ended_t = 1;
  for (int i = 0; i < 4; i++) { [p look]; usleep(20000); }
  CHECK(stats(p).big == 2 && !stats(p).big_waiting_bytes, "the view does not hold the heap");
  CHECK(xnPlacesHolds(v), "the view is not known as placed");
  handed_t = 2; handed_p = 1;
  @autoreleasepool { v = nil; }
  ended_t = 2;
  for (int i = 0; i < 4; i++) { [p look]; usleep(20000); }
  CHECK(stats(p).big == 2 && stats(p).big_waiting_bytes, "released while the GPU works");
  @autoreleasepool { CHECK(gone && listed(gone), "off the list while the GPU works"); }
  ended_p = 1;
  const uint64_t before = stats(p).triggers;
  for (int i = 0; i < 100 && (stats(p).big != 1 || stats(p).triggers == before); i++) { [p look]; usleep(30000); }
  const XnPlacesStats s = stats(p);
  CHECK(s.big == 1 && !s.big_waiting_bytes && s.big_made == 2 && s.big_returned == 1 && s.big_returned_bytes == s.big_bytes, "%llu heaps, %llu made, %llu returned", s.big, s.big_made, s.big_returned);
  CHECK(!gone, "the heap lives on");
  CHECK(s.triggers > before, "no small buffer");
  @autoreleasepool { CHECK(listed(stays.heap), "the other heap is off the list"); }
  [p stop];
  (void)xnLedgerCommit(ledger, XN_LEDGER_COMMIT_SHUTDOWN);
  CHECK(on_list() == 0, "%lu left on the list at the end", (unsigned long)on_list());
  stays = nil;
} }

// Heaps go back all the time: the small buffer comes all the same, and once more for the last ones.
static void case_steady(void) { @autoreleasepool {
  XnPlaces *p = start();
  xnPlacesDirectOn();
  uint32_t went = 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 2600000000ull) {
    @autoreleasepool { CHECK([p texture:desc(2048) tag:1] != nil, "no large texture"); }
    ended_t = handed_t; ended_p = handed_p;
    went++;
    for (int i = 0; i < 5; i++) { [p look]; usleep(20000); }
  }
  XnPlacesStats s = stats(p);
  CHECK(s.triggers == 1 && s.since_most > s.big_bytes, "%llu small buffers in 2.6 s with a heap released every 100 ms", s.triggers);
  for (int i = 0; i < 100 && stats(p).triggers < 2; i++) { [p look]; usleep(30000); }
  s = stats(p);
  CHECK(s.triggers == 2 && !s.since_bytes && s.big_returned == went, "%llu small buffers after the last heap, %llu bytes since, %llu of %u returned", s.triggers, s.since_bytes, s.big_returned, went);
  // One heap, and another a second later, too young for the small buffer that the first one brings: it gets its own, and nothing else comes.
  for (int k = 0; k < 2; k++) {
    @autoreleasepool { CHECK([p texture:desc(2048) tag:1] != nil, "no large texture"); }
    ended_t = handed_t; ended_p = handed_p;
    [p look];
    went++;
    if (!k) usleep(1000000);
  }
  for (int i = 0; i < 120 && stats(p).triggers < 4; i++) { [p look]; usleep(30000); }
  s = stats(p);
  CHECK(s.triggers == 4 && !s.since_bytes && s.big_returned == went, "%llu small buffers, not 4, after a heap that came a second after another; %llu of %u returned", s.triggers, s.big_returned, went);
  printf("  steady: %u heaps released, %llu small buffers\n", went, s.triggers);
  [p stop];
} }

// The spare heap is taken: the worker makes the next one without another texture or a look.
static void case_spare(void) { @autoreleasepool {
  XnPlaces *p = start();
  for (int i = 0; i < 100 && stats(p).core.heaps != 1; i++) usleep(10000);
  CHECK(stats(p).core.heaps == 1, "%llu heaps at the start, not one spare", stats(p).core.heaps);
  id<MTLTexture> t = [p texture:desc(128) tag:1];
  for (int i = 0; i < 100 && stats(p).core.heaps != 2; i++) usleep(10000);
  CHECK(t && stats(p).core.heaps == 2 && !stats(p).core.made_late, "%llu heaps after the spare was taken, not 2", stats(p).core.heaps);
  [p stop];
} }

int main(void) { @autoreleasepool {
#ifdef REAL_DEVICE
  dev = MTLCreateSystemDefaultDevice();
#else
  dev = (id<MTLDevice>)[FakeDevice new];
#endif
  if (!dev) { printf("no Metal device\n"); return 1; }
  memLimitStart(dev, 1024);
  for (uint32_t q = 0; q < 2; q++) { g_xn_places_quiet = q; case_spare(); if (!q) { case_burst(); case_threads(); } }   // the rest as in the game
  case_wait(0); case_wait(1); case_view(); case_burst(); case_threads(); case_stop(); case_big(); case_steady();
  printf("%s\n", bad ? "FAILED" : "PASS");
  return memLimitRc(bad != 0);
} }
