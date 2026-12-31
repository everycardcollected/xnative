// The executor's list of read-through views to retire (exec_metal.m rt_free_ended_locked), in Foundation only so a CPU test
// (tests/unit/test_rt_retire.m) drives the code the executor runs. Each element is @[view, @(stamp)]. Every view whose stamp <= ended goes to drop()
// and leaves the list; the others keep their order. The list is compacted by index: writing to an NSMutableArray inside fast enumeration of it
// throws.
#ifndef XN_RT_RETIRE_H
#define XN_RT_RETIRE_H
#import <Foundation/Foundation.h>
static inline NSUInteger xnRtRetireSweep(NSMutableArray *list, uint64_t ended, void (^drop)(id view)) {
  const NSUInteger n = list.count;
  NSUInteger m = 0;
  for (NSUInteger i = 0; i < n; i++) {
    NSArray *r = list[i];
    if ([(NSNumber *)r[1] unsignedLongLongValue] <= ended) drop(r[0]);
    else list[m++] = r;
  }
  if (m < n) [list removeObjectsInRange:NSMakeRange(m, n - m)];
  return n - m;
}
#endif
