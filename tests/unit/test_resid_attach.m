// XNATIVE_RESID_ATTACH=1: both residency lists on the hardware queues, and detached mode's requests as before.
// Uses the game's own mem and ledger. First the switch itself in all its states, then GPU work: two queues hold the lists
// while entries come and go, commits request, and a second thread requests like the 250 ms timer, only faster.
// An entry is listed and committed before the GPU reads it, and leaves only after the GPU is done with it.
//   test_resid_attach         must pass (exit 0)
//   test_resid_attach --neg   expects one wrong value: must find exactly that one (exit 1; anything else: exit 128)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"

enum { ROUNDS = 800, FLIGHT = 8, COPY = 4096, SRC = 262144, HEAP = 1 << 20, QUEUES = 2 };
typedef struct {
  id<MTL4CommandAllocator> al;
  id<MTL4CommandBuffer> cb;
  id<MTLBuffer> src;
  id<MTLHeap> heap;            // src lies in it; the heap is what is listed (static list)
  dispatch_semaphore_t done;
  int busy;
} Slot;
static _Atomic uint32_t g_errors, g_stop, g_timer_requests;
static _Atomic int g_under_way;   // command buffers committed and not ended
static int limit_idle(uint64_t ns) {   // for the memory limit
  atomic_store(&g_stop, 1);   // the timer thread asks for nothing more
  for (const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); atomic_load(&g_under_way); usleep(1000))
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 > ns) return 0;
  return 1;
}
static uint32_t value(uint32_t round) { return 0x9e3779b9u * (round + 1u); }
static int fail(const char *why) { fprintf(stderr, "FAIL: %s\n", why); return 0; }

static int state(id<MTLDevice> dev, int detached, const char *env, int want) {
  memLimitCheck();
  if (env) setenv("XNATIVE_RESID_ATTACH", env, 1); else unsetenv("XNATIVE_RESID_ATTACH");
  MemErr me = MEM_OK;
  Mem *m = memCreateWithResidency((__bridge void *)dev, &me, detached);
  if (!m) return fail("memCreate");
  const int got = memGpuResidencyOnQueues(m), d = memGpuResidencyDetached(m);
  memDestroy(m);
  printf("  detached=%d XNATIVE_RESID_ATTACH=%s: lists on the queues %d (want %d)\n", detached, env ? env : "unset", got, want);
  return got == want && d == detached;
}
static void *timer(void *l) {   // the keep-resident timer, every 2 ms instead of 250
  while (!atomic_load(&g_stop)) {
    @autoreleasepool { if (xnLedgerTryRequestResidency((XnLedger *)l)) atomic_fetch_add(&g_timer_requests, 1); }
    usleep(2000);
  }
  return NULL;
}
static int finish(XnLedger *l, Slot *s) {
  if (!s->busy) return 1;
  if (dispatch_semaphore_wait(s->done, dispatch_time(DISPATCH_TIME_NOW, 10ll * NSEC_PER_SEC))) return fail("a command buffer did not finish in 10 s");
  const int ok = xnLedgerRemoveMtl(l, s->heap ? (id<MTLAllocation>)s->heap : (id<MTLAllocation>)s->src);
  s->src = nil; s->heap = nil; s->busy = 0;
  return ok ? 1 : fail("the ledger did not know an entry");
}

static int gpu(id<MTLDevice> dev, int neg) {
  int ok = 1;
  setenv("XNATIVE_RESID_ATTACH", "1", 1);
  MemErr me = MEM_OK;
  Mem *m = memCreateWithResidency((__bridge void *)dev, &me, 1);
  if (!m || !memGpuResidencyOnQueues(m)) return fail("memCreate with the switch on") - 1;
  XnLedger *l = memLedger(m);
  id<MTLResidencySet> set[2] = {(__bridge id<MTLResidencySet>)memGpuResidency(m), (__bridge id<MTLResidencySet>)memGpuResidencyDynamic(m)};
  dispatch_queue_t fbq = dispatch_queue_create("resid_attach.feedback", DISPATCH_QUEUE_SERIAL);
  id<MTL4CommandQueue> q[QUEUES];
  for (int i = 0; i < QUEUES; i++) {
    q[i] = [dev newMTL4CommandQueue];
    if (!q[i] || !set[0] || !set[1]) return fail("queue or list") - 1;
    [q[i] addResidencySet:set[0]];
    [q[i] addResidencySet:set[1]];
  }
  id<MTLBuffer> out = [dev newBufferWithLength:(ROUNDS + 1) * COPY options:MTLResourceStorageModeShared];
  id<MTLBuffer> old = [dev newBufferWithLength:SRC options:MTLResourceStorageModeShared];   // listed all the time, read once after the pause
  Slot slot[FLIGHT];
  for (int i = 0; i < FLIGHT; i++)
    slot[i] = (Slot){.al = [dev newCommandAllocator], .cb = [dev newCommandBuffer], .done = dispatch_semaphore_create(0)};
  if (!out || !old) return fail("buffers") - 1;
  for (uint32_t i = 0; i < COPY / 4; i++) ((uint32_t *)old.contents)[i] = value(ROUNDS);
  xnLedgerAddMtl(l, out, XN_LEDGER_UPLOAD_RING, XN_LEDGER_AUTO_BYTES, 1);
  xnLedgerAddMtl(l, old, XN_LEDGER_UPLOAD_RING, XN_LEDGER_AUTO_BYTES, 1);
  xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
  xnLedgerRequestResidency(l);
  pthread_t th;
  if (pthread_create(&th, NULL, timer, l)) return fail("thread") - 1;
  for (uint32_t r = 0; r <= ROUNDS && ok; r++) { @autoreleasepool {
    memLimitCheck();
    Slot *s = &slot[r % FLIGHT];
    if (!(ok = finish(l, s))) break;
    if (r % 5 == 0) (void)xnLedgerFlushRemovals(l);
    if (r == ROUNDS / 2) usleep(1300000);   // idle for longer than a second, with the requests running
    if (r == ROUNDS) {
      s->src = old;   // finish() takes it out of the list like any other
    } else {
      if (r % 4 == 0) {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement; hd.storageMode = MTLStorageModeShared; hd.size = HEAP; hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
        s->heap = [dev newHeapWithDescriptor:hd];
        s->src = [s->heap newBufferWithLength:SRC options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked offset:0];
      } else {
        s->src = [dev newBufferWithLength:SRC options:MTLResourceStorageModeShared];
      }
      if (!s->src) { ok = fail("a source buffer"); break; }
      for (uint32_t i = 0; i < COPY / 4; i++) ((uint32_t *)s->src.contents)[i] = value(r);
      if (s->heap) xnLedgerAddMtl(l, s->heap, XN_LEDGER_TEX_SPARSE_HEAP, XN_LEDGER_AUTO_BYTES, 1);
      else xnLedgerAddMtl(l, s->src, XN_LEDGER_UPLOAD_RING, XN_LEDGER_AUTO_BYTES, 1);
      if (!xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH)) { ok = fail("a commit with a new entry did nothing"); break; }
    }
    [s->al reset];
    [s->cb beginCommandBufferWithAllocator:s->al];
    id<MTL4ComputeCommandEncoder> e = [s->cb computeCommandEncoder];
    [e copyFromBuffer:s->src sourceOffset:0 toBuffer:out destinationOffset:(NSUInteger)r * COPY size:COPY];
    [e endEncoding];
    [s->cb endCommandBuffer];
    MTL4CommitOptions *o = [MTL4CommitOptions new];
    dispatch_semaphore_t done = s->done;
    [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
      if (f.error) { atomic_fetch_add(&g_errors, 1); fprintf(stderr, "command buffer error: %s\n", f.error.description.UTF8String); }
      atomic_fetch_sub(&g_under_way, 1);
      dispatch_async(fbq, ^{ dispatch_semaphore_signal(done); });
    }];
    const id<MTL4CommandBuffer> cbs[1] = {s->cb};
    atomic_fetch_add(&g_under_way, 1);
    [q[r % QUEUES] commit:cbs count:1 options:o];
    s->busy = 1;
  } }
  for (int i = 0; i < FLIGHT && ok; i++) ok = finish(l, &slot[i]);
  atomic_store(&g_stop, 1);
  pthread_join(th, NULL);
  if (!ok) return -1;   // work may still be running: nothing is torn down
  uint32_t wrong = 0;
  for (uint32_t r = 0; r <= ROUNDS; r++) {
    const uint32_t want = value(r) ^ (neg && r == 137u ? 1u : 0u), *p = (const uint32_t *)((const char *)out.contents + (size_t)r * COPY);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < COPY / 4; i++) bad += p[i] != want;
    if (bad && wrong++ < 4) fprintf(stderr, "round %u: %u of %u values wrong, first %08x, expected %08x\n", r, bad, COPY / 4, p[0], want);
  }
  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  xnLedgerRemoveMtl(l, out);
  xnLedgerFlushRemovals(l);
  const int whole = xnLedgerVerify(l);
  printf("  %u copies on %u queues: %u wrong, %u command buffer errors; requests: %llu by commits, %u by the timer thread; ledger %s\n",
         ROUNDS + 1, QUEUES, wrong, atomic_load(&g_errors), (unsigned long long)st.resid_path_cnt[XN_LEDGER_REQ_COMMIT],
         atomic_load(&g_timer_requests), whole ? "whole" : "BROKEN");
  for (int i = 0; i < QUEUES; i++) q[i] = nil;   // as at exit: the queues go first, then mem with the lists
  set[0] = set[1] = nil;
  memDestroy(m);
  if (atomic_load(&g_errors) || !whole || st.resid_path_cnt[XN_LEDGER_REQ_COMMIT] < ROUNDS || !atomic_load(&g_timer_requests)) return -1;
  return (int)wrong;
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "REFUSED: needs the GPU lock (XN_GPU_LEASE_HELD=1)\n"); return neg ? 128 : 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "needs Metal 4\n"); return neg ? 128 : 2; }
  memLimitStart(dev, 2048);
  mem_limit_idle = limit_idle;
  const int states = state(dev, 0, NULL, 1) & state(dev, 1, NULL, 0) & state(dev, 1, "0", 0) & state(dev, 1, "1", 1);
  const int wrong = states ? gpu(dev, neg) : -1;
  memLimitReport();
  if (neg) {
    printf("%s\n", wrong == 1 ? "planted wrong value found" : "PLANTED WRONG VALUE NOT FOUND CLEANLY");
    return wrong == 1 ? 1 : 128;
  }
  printf("%s test_resid_attach\n", wrong == 0 ? "PASS" : "FAIL");
  return wrong == 0 ? 0 : 1;
} }
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
