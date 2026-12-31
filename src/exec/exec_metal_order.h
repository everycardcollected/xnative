// exec_metal_order.h: the recovery queue never executes guest work or waits on a guest event. Metal 4 signals are queue commands, so no
// allocator, encoder or callback is needed, which could itself be blocked on the failed producer.
#pragma once
#import <Metal/Metal.h>

static inline unsigned execRecoverWait(id<MTL4CommandQueue> recovery, id<MTLEvent> event, uint64_t value) {
  if (!recovery || !event || !value) return 0;
  [recovery signalEvent:event value:value];
  return 1;
}
