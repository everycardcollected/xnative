// Stand-in views must be released exactly once when their ticket ends, with the remaining views still in order.
// The negative test changes the list during enumeration and must raise NSGenericException.
#import "xn_rt_retire.h"
#include <stdio.h>
#include <string.h>

@interface View : NSObject
@property uint64_t stamp, id_;
@end
@implementation View
@end

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }

static NSUInteger old_sweep(NSMutableArray *list, uint64_t ended, void (^drop)(id)) {
  NSUInteger m = 0, n = list.count;
  for (NSArray *r in list) {
    if ([(NSNumber *)r[1] unsignedLongLongValue] <= ended) drop(r[0]);
    else list[m++] = r;
  }
  if (m < list.count) [list removeObjectsInRange:NSMakeRange(m, list.count - m)];
  return n - m;
}

int main(int argc, char **argv) { @autoreleasepool {
  setvbuf(stdout, NULL, _IONBF, 0);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (neg) {
    int caught = 0;
    for (int trial = 0; trial < 8 && !caught; trial++) {
      NSMutableArray *list = [NSMutableArray new];
      for (uint64_t i = 0; i < 16; i++) { View *v = [View new]; v.stamp = i % 3 ? 100 : 1; [list addObject:@[v, @(v.stamp)]]; }
      @try { old_sweep(list, 1, ^(id v) { (void)v; }); }
      @catch (NSException *x) { caught = [x.name isEqualToString:NSGenericException]; printf("old sweep threw %s: %s\n", x.name.UTF8String, x.reason.UTF8String); }
    }
    printf(caught ? "rt_retire --neg: caught\n" : "rt_retire --neg: NOT caught\n");
    return caught ? 1 : 0;
  }
  NSMutableArray *list = [NSMutableArray new];
  NSPointerArray *weak = [NSPointerArray weakObjectsPointerArray];
  uint64_t ended = 0, next = 0, dropped = 0, sweeps = 0;
  __block uint64_t fails = 0;
  NSMutableSet *gone = [NSMutableSet new];
  for (uint32_t step = 0; step < 200000; step++) {
    const uint32_t r = rnd() % 10;
    if (r < 5) {  // a view retires with a stamp at or after the last ended ticket
      @autoreleasepool {
        View *v = [View new];
        v.id_ = next++, v.stamp = ended + rnd() % 64;
        [list addObject:@[v, @(v.stamp)]];
        if (v.id_ % 97 == 0) [weak addPointer:(__bridge void *)v];
      }
    } else if (r < 8) {
      ended += rnd() % 8;
    } else {
      sweeps++;
      __block uint64_t last = 0;
      NSMutableArray *before = [list copy];
      NSUInteger n = 0;
      @autoreleasepool {
        n = xnRtRetireSweep(list, ended, ^(id x) {
          View *v = x;
          if (v.stamp > ended || [gone containsObject:@(v.id_)]) fails++;
          [gone addObject:@(v.id_)];
          last++;
        });
      }
      dropped += n;
      if (n != last) fails++;
      NSUInteger k = 0;  // the kept ones: every stamp > ended, in their old order
      for (NSArray *e in before) {
        View *v = e[0];
        if (v.stamp <= ended) continue;
        if (k >= list.count || list[k][0] != v) { fails++; break; }
        k++;
      }
      if (k != list.count) fails++;
    }
  }
  uint64_t left = 0;  // released once dropped: the weakly tracked views still alive are exactly those still listed
  [weak compact];
  for (NSUInteger i = 0; i < weak.count; i++) {
    View *v = (__bridge View *)[weak pointerAtIndex:i];
    if (!v) continue;
    left++;
    if ([gone containsObject:@(v.id_)]) fails++;
  }
  printf("retire sweep: %llu views, %llu sweeps, %llu dropped, %lu listed, %llu tracked views alive; wrong %llu\n", (unsigned long long)next,
         (unsigned long long)sweeps, (unsigned long long)dropped, (unsigned long)list.count, (unsigned long long)left, (unsigned long long)fails);
  printf(fails ? "rt_retire: FAIL\n" : "rt_retire: PASS\n");
  return fails != 0;
} }
