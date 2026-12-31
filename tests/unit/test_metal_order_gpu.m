// A producer is lost, without a GPU fault or reset: a marker behind two waits that nobody satisfies must stay blocked until the separate recovery
// queue has released both.
#import "exec_metal_order.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) { @autoreleasepool {
  if (!getenv("XN_GPU_LEASE_HELD")) return 2;
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
  id<MTL4CommandQueue> recovery = [device newMTL4CommandQueue];
  id<MTLEvent> ticket = [device newEvent], sparse = [device newEvent];
  id<MTLSharedEvent> marker = [device newSharedEvent];
  assert(queue && recovery && ticket && sparse && marker);
  assert(!execRecoverWait(nil, ticket, 1) && !execRecoverWait(recovery, sparse, 0));
  [queue waitForEvent:ticket value:42];
  [queue waitForEvent:sparse value:17];
  [queue signalEvent:marker value:1];
  BOOL early = [marker waitUntilSignaledValue:1 timeoutMS:10];
  unsigned sent = execRecoverWait(recovery, ticket, 42);
  BOOL partial = [marker waitUntilSignaledValue:1 timeoutMS:10];
  sent += execRecoverWait(recovery, sparse, 17);
  BOOL drained = [marker waitUntilSignaledValue:1 timeoutMS:2000];
  assert(!early && !partial && sent == 2 && drained);
  puts("PASS missing producer, partial release, bounded MTLEvent recovery");
  return 0;
} }
