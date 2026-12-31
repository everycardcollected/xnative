// Does the memory of thrown-out ring chunks come back? Part 1, plain Metal: what each suspect looks like. Buffers of 4 MiB that
// the GPU filled are let go while one thing still stands in the way; then that thing goes too. Part 2: the real executor, ring and ledger. Tickets
// need more chunks than the pool keeps, eight rounds, once private (texture copies) and once shared (clears of a rectangle). "live" counts the buffer
// objects themselves by weak references: alive = somebody still holds them; gone, but Metal's size stays = the driver. After the rounds one step at a
// time, each with its own numbers, so the step that brings memory back names the holder: 10 s of small tickets without a pause; 5 s of them that also
// make and drop a texture each, as the game does all the time (the ledger commits its set with every ticket that adds something, and otherwise from
// 256 MiB on or after a second of quiet); 2 s of quiet; the ledger's set committed and its release queue empty; 200 small tickets (every frame
// reused, every pool on the way drained); a prompt (a small buffer made and released, as xn_places.m does); 2 s and a second prompt; the executor
// destroyed. `keep shared` or `keep private`: the pools may keep 192 MiB of each kind, 384 together, and one ticket needs 320 of one kind, so all of
// it is in use at once, for 45 s, with small tickets that make and drop a texture in between, as the game does. No chunk may be thrown out and their
// number must not grow. Then the other kind needs 160 MiB: it gets them from idle chunks of the first. Exit code 0: nothing stays; 1: more than 32
// MiB stay after the small tickets; 98: over 1 GiB. Needs XN_GPU_LEASE_HELD=1 (xn_lock.py gpu).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "tex.h"
#include "exec.h"
#include "xn_ledger.h"

enum { CHUNK = 4 << 20, MANY = 32, ROUNDS = 8, SIDE = 1024, COPIES = 40, CLEARS = 160, SEEN = 8192 };
static id<MTLDevice> dev;
static Mem *mem;
static Exec *ex;
static _Atomic uint32_t engine_faults;
static char engine_said[256];
static double mib(int64_t b) { return (double)b / 1048576.0; }
static _Noreturn void stop(const char *what) {
  fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said);
  if (ex) execDrain(ex);
  _exit(MEM_LIMIT_BROKEN);
}
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }

// every buffer of 4 MiB and more that anybody makes
static pthread_mutex_t seen_mu = PTHREAD_MUTEX_INITIALIZER;
static __weak id seen[SEEN];
static uint64_t seen_bytes[SEEN];
static uint32_t nseen;
static void watch_buffers(void) {
  const SEL sel = @selector(newBufferWithLength:options:);
  Method m = class_getInstanceMethod(object_getClass(dev), sel);
  if (!m) stop("no method to watch");
  const IMP was = method_getImplementation(m);
  id with = ^void *(void *d, unsigned long n, unsigned long o) {
    void *b = ((void *(*)(void *, SEL, unsigned long, unsigned long))was)(d, sel, n, o);
    if (b && n >= CHUNK) {
      pthread_mutex_lock(&seen_mu);
      if (nseen == SEEN) stop("too many buffers to watch");
      @autoreleasepool { seen[nseen] = (__bridge id)b; }
      seen_bytes[nseen++] = n;
      pthread_mutex_unlock(&seen_mu);
    }
    return b;
  };
  method_setImplementation(m, imp_implementationWithBlock(with));
}
typedef struct { int64_t live, metal, foot, ledger, ring, pool, evicted, waiting, commands, frames; uint32_t nlive; } Now;
static uint32_t from;   // buffers made before this one do not count
static Now now(void) {
  Now n = {0};
  pthread_mutex_lock(&seen_mu);
  for (uint32_t i = from; i < nseen; i++) @autoreleasepool { if (seen[i]) { n.live += (int64_t)seen_bytes[i]; n.nlive++; } }
  pthread_mutex_unlock(&seen_mu);
  n.metal = (int64_t)dev.currentAllocatedSize;
  task_vm_info_data_t v;
  mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &c) == KERN_SUCCESS) n.foot = (int64_t)v.phys_footprint;
  if (ex) {
    XnLedgerStats s;
    ExecBreakdown b;
    xnLedgerSnapshot(memLedger(mem), &s);
    execMemStats(ex, &b);
    n.ledger = (int64_t)s.live_bytes;
    n.ring = (int64_t)s.cls_bytes[XN_LEDGER_UPLOAD_RING];
    n.pool = (int64_t)(b.ring_shared_pool_bytes + b.ring_private_pool_bytes + b.ring_shared_flight_bytes + b.ring_private_flight_bytes);
    n.evicted = (int64_t)b.chunks_evicted;
    n.waiting = (int64_t)s.waiting_bytes;
    n.commands = (int64_t)b.frame_command_bytes;
    n.frames = (int64_t)b.frames;
  }
  return n;
}
static void prompt(void) { @autoreleasepool { (void)[dev newBufferWithLength:16384 options:MTLResourceStorageModePrivate]; } }

// part 1
static id<MTL4CommandQueue> queue;
static id<MTLSharedEvent> done, gate;
static uint64_t ndone;
static void open_gate(void) { gate.signaledValue = UINT64_MAX; }
// Metal 4 command buffers hold nothing they use. The older kind does (exec uses it for the neural work), so that one is held back here.
static void fill_older(NSArray<id<MTLBuffer>> *b) { @autoreleasepool {
  static id<MTLCommandQueue> older;
  if (!older && !(older = [dev newCommandQueue])) stop("no older queue");
  id<MTLCommandBuffer> c = [older commandBuffer];
  [c encodeWaitForEvent:gate value:1];
  id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
  for (id<MTLBuffer> x in b) [e fillBuffer:x range:NSMakeRange(0, x.length) value:7];
  [e endEncoding];
  [c encodeSignalEvent:done value:++ndone];
  [c commit];
} }
static void fill(NSArray<id<MTLBuffer>> *b, id<MTLResidencySet> set) { @autoreleasepool {
  id<MTL4CommandAllocator> a = [dev newCommandAllocator];
  id<MTL4CommandBuffer> c = [dev newCommandBuffer];
  [c beginCommandBufferWithAllocator:a];
  [c useResidencySet:set];
  id<MTL4ComputeCommandEncoder> e = [c computeCommandEncoder];
  for (id<MTLBuffer> x in b) [e fillBuffer:x range:NSMakeRange(0, x.length) value:7];
  [e endEncoding];
  [c endCommandBuffer];
  id<MTL4CommandBuffer> list[1] = {c};
  [queue commit:list count:1];
  [queue signalEvent:done value:++ndone];
  while (done.signaledValue < ndone) usleep(500);
} }
static void row(const char *what, Now b) {
  const Now n = now();
  printf("    %-44s live %3u; Metal %+7.1f MiB, footprint %+7.1f\n", what, n.nlive, mib(n.metal - b.metal), mib(n.foot - b.foot));
}
static void way(const char *name, int which) {
  memLimitCheck();
  printf("  %s\n", name);
  from = nseen;
  const Now before = now();
  __strong NSMutableArray *kept = nil;
  dispatch_semaphore_t in = dispatch_semaphore_create(0), out = dispatch_semaphore_create(0), over = dispatch_semaphore_create(0);
  id<MTLResidencySet> set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  if (!set) stop("no residency set");
  @autoreleasepool {
    NSMutableArray<id<MTLBuffer>> *b = [NSMutableArray new];
    for (int i = 0; i < MANY; i++) { id<MTLBuffer> x = [dev newBufferWithLength:CHUNK options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked]; if (!x) stop("no buffer"); [b addObject:x]; [set addAllocation:x]; }
    [set commit];
    if (which == 4) fill_older(b); else fill(b, set);
    row("used", before);
    if (which == 2) {   // another thread's pool holds them until it is drained
      const CFTypeRef given = CFBridgingRetain([b copy]);
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool { CFAutorelease(given); dispatch_semaphore_signal(in); dispatch_semaphore_wait(out, DISPATCH_TIME_FOREVER); }
        dispatch_semaphore_signal(over);
      });
      dispatch_semaphore_wait(in, DISPATCH_TIME_FOREVER);
    }
    if (which == 3) kept = [b mutableCopy];
    for (id<MTLBuffer> x in b) [set removeAllocation:x];
    if (which != 1) [set commit];
  }
  row("let go", before);
  usleep(2000000);
  row("2 s later", before);
  prompt();
  row("a prompt", before);
  if (which == 0) return;
  if (which == 1) { [set commit]; row("the set committed", before); }
  if (which == 2) { dispatch_semaphore_signal(out); dispatch_semaphore_wait(over, DISPATCH_TIME_FOREVER); row("the other thread's pool drained", before); }
  if (which == 3) { [kept removeAllObjects]; row("let go by the holder", before); }
  if (which == 4) { gate.signaledValue = 1; while (done.signaledValue < ndone) usleep(500); row("the command buffer ended", before); }
  usleep(2000000);
  row("2 s later", before);
  prompt();
  row("a prompt", before);
}
static void part1(void) {
  printf("PLAIN METAL: %d buffers of 4 MiB, filled by the GPU, then let go\n", MANY);
  MTL4CommandQueueDescriptor *qd = [MTL4CommandQueueDescriptor new];
  queue = [dev newMTL4CommandQueueWithDescriptor:qd error:NULL];
  done = [dev newSharedEvent];
  gate = [dev newSharedEvent];
  if (!queue || !done || !gate) stop("no queue");
  mem_limit_release = open_gate;
  way("nothing in the way", 0);
  way("taken out of a residency set, the set not committed", 1);
  way("in an autorelease pool that is not drained", 2);
  way("still held by us", 3);
  way("in a command buffer of the older kind that waits", 4);
  mem_limit_release = NULL;
}

// part 2
static ExecHandle tex;
// exec reads a stream until its ticket has ended, so each of the two that can be under way has its own memory. A drain after every second one.
static void submit(int shared, uint32_t n) {
  static struct { ExecStream s; ExecOp op[2 * CLEARS]; ExecCopy copy[2 * COPIES]; ExecClear clear[2 * CLEARS]; } mine[2];
  static uint32_t turn;
  static const ExecRect rect = {0, 0, 8, 8};
  memLimitCheck();
  ExecStream *s = &mine[turn & 1].s;
  ExecOp *op = mine[turn & 1].op;
  ExecCopy *copy = mine[turn & 1].copy;
  ExecClear *clear = mine[turn++ & 1].clear;
  *s = (ExecStream){.version = EXEC_VERSION, .nops = n, .ops = op};
  for (uint32_t i = 0; i < n; i++) {
    op[i] = (ExecOp){shared ? EXEC_OP_CLEAR : EXEC_OP_COPY, i};
    if (shared) clear[i] = (ExecClear){.texture = tex, .rects = 1, .words = {i, 2, 3, 4}};   // 1 MiB of the upload ring each
    else copy[i] = (ExecCopy){.kind = EXEC_COPY_TEXTURE, .from_texture = tex, .to_texture = tex, .from_slice = i & 1, .to_slice = !(i & 1), .size = {SIDE, SIDE, 1}};   // 4 MiB of scratch each
  }
  if (shared) { s->nclears = n; s->clears = clear; s->nrects = 1; s->rects = &rect; }
  else { s->ncopies = n; s->copies = copy; }
  if (!execSubmit(ex, 0, s)) stop("the work was refused");
}
static int64_t left_of(Now n, Now b) { return n.metal - b.metal - (n.pool - b.pool); }   // what Metal has more, without what the pool may keep
static int64_t line(const char *what, Now b) {
  const Now n = now();
  const int64_t left = left_of(n, b);
  printf("    %-36s thrown out %4lld; live %3u = %6.1f MiB, pool %6.1f; ledger ring %6.1f; Metal %+7.1f, ledger %+7.1f, footprint %+7.1f; waiting for a commit %6.1f, commands of %lld frames %5.1f; LEFT %+7.1f\n",
         what, (long long)(n.evicted - b.evicted), n.nlive, mib(n.live), mib(n.pool), mib(n.ring), mib(n.metal - b.metal), mib(n.ledger - b.ledger), mib(n.foot - b.foot), mib(n.waiting), (long long)n.frames, mib(n.commands), mib(left));
  return left;
}
static int ring(int shared) {
  printf("THE RING, %s chunks: %d rounds, the pool keeps 64 MiB\n", shared ? "shared" : "private", ROUNDS);
  submit(shared, 1);   // what is made once
  execDrain(ex);
  (void)xnLedgerFlushRemovals(memLedger(mem));
  memLedgerReleaseQuiesce();
  usleep(1500000);
  prompt();
  from = nseen;
  const Now before = now();
  char what[48];
  for (int r = 0; r < ROUNDS; r++) {
    submit(shared, shared ? CLEARS : COPIES);
    submit(shared, shared ? CLEARS : COPIES);
    line("  in flight", before);
    execDrain(ex);
    snprintf(what, sizeof what, "round %d ended", r + 1);
    if (line(what, before) > (400ll << 20)) { printf("    enough: the next rounds are left out\n"); break; }
  }
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  if (now().evicted - before.evicted < 2 * MANY) stop("too few chunks were thrown out: this shows nothing");
  for (int adds = 0; adds < 2; adds++) for (int part = 0; part < (adds ? 1 : 2); part++) {
    const uint64_t end = mem_limit_clock() + 5000000000ull;
    uint32_t tickets = 0;
    while (mem_limit_clock() < end) {
      ExecHandle h = 0;
      if (adds && !(h = execTexture(ex, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1}))) stop("no texture");
      submit(shared, 1); submit(shared, 1);
      if (h) execReleaseAfterQueued(ex, h);
      execDrain(ex);
      tickets += 2;
    }
    snprintf(what, sizeof what, adds ? "5 s, %u, a texture each" : part ? "10 s of small tickets, %u" : "5 s of small tickets, %u", tickets);
    line(what, before);
  }
  usleep(2000000);
  line("2 s of quiet", before);
  (void)xnLedgerFlushRemovals(memLedger(mem));
  memLedgerReleaseQuiesce();
  line("the ledger's set committed", before);
  for (int i = 0; i < 200; i++) { submit(shared, 1); execDrain(ex); }
  (void)xnLedgerFlushRemovals(memLedger(mem));
  memLedgerReleaseQuiesce();
  const int64_t left = line("200 small tickets", before);
  const Now n = now();
  if (n.live > n.pool) {   // who holds them is not known here, how often is
    pthread_mutex_lock(&seen_mu);
    uint32_t told = 0;
    for (uint32_t i = from; i < nseen && told < 60; i++) @autoreleasepool { id b = seen[i]; if (b) { printf("%s%ld", told++ ? " " : "    retain counts of the live ones (one is this look's): ", CFGetRetainCount((__bridge CFTypeRef)b)); } }
    pthread_mutex_unlock(&seen_mu);
    printf("\n");
  }
  prompt();
  line("a prompt", before);
  usleep(2000000);
  prompt();
  line("2 s and a second prompt", before);
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  printf("  %s: %.1f MiB stay after the small tickets\n", left > (32ll << 20) ? "STAYS" : "COMES BACK", mib(left));
  return left > (32ll << 20);
}
// What the tickets under way hold of each kind, looked at all the time: after a drain it is too late.
static _Atomic int watching;
static _Atomic uint64_t in_use[2];   // the most, private and shared
static void *watch_use(void *none) {
  while (atomic_load(&watching)) {
    ExecBreakdown b;
    execMemStats(ex, &b);
    const uint64_t is[2] = {b.ring_private_flight_bytes, b.ring_shared_flight_bytes};
    for (int k = 0; k < 2; k++) if (is[k] > atomic_load(&in_use[k])) atomic_store(&in_use[k], is[k]);
    usleep(200);
  }
  return none;
}
static int keep(int shared) {
  printf("KEPT UNDER LOAD, %s chunks: 45 s, 320 MiB at once, 192 MiB for each kind\n", shared ? "shared" : "private");
  submit(shared, 1);
  execDrain(ex);
  from = nseen;
  const Now before = now();
  Now first = before, n = before;
  int64_t most = 0;
  pthread_t watcher;
  atomic_store(&watching, 1);
  if (pthread_create(&watcher, NULL, watch_use, NULL)) stop("no thread");
  const uint64_t end = mem_limit_clock() + 45000000000ull;
  uint32_t r = 0;
  for (; mem_limit_clock() < end; r++) {
    submit(shared, 2 * (shared ? CLEARS : COPIES));
    execDrain(ex);
    for (int i = 0; i < 40; i++) {
      ExecHandle h = execTexture(ex, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 16, .height = 16, .depth = 1, .levels = 1, .slices = 1, .samples = 1});
      if (!h) stop("no texture");
      submit(shared, 1); submit(shared, 1);
      execReleaseAfterQueued(ex, h);
      execDrain(ex);
    }
    n = now();
    if (r == 4) first = n;
    if (n.live > most) most = n.live;
    if (n.evicted - before.evicted > 1000 || n.live > (700ll << 20)) { r++; break; }
  }
  atomic_store(&watching, 0);
  pthread_join(watcher, NULL);
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  line("the end", before);
  const int bad = r < 20 || n.evicted != before.evicted || n.live > first.live || nseen - from > 100;
  printf("  %u rounds; made %u, thrown out %lld, alive after 5 rounds %.0f MiB, at the end %.0f, at most %.0f; in use at once at most %.0f\n", r, nseen - from, (long long)(n.evicted - before.evicted), mib(first.live), mib(n.live), mib(most), mib((int64_t)atomic_load(&in_use[shared])));
  if (atomic_load(&in_use[shared]) < (300ull << 20)) stop("the load was too small: this shows nothing");
  if (bad) return 1;
  // The other kind needs 160 MiB now: idle chunks of the first go, 24 or so, once; the second time everything is there.
  int64_t gone[2];
  for (int i = 0; i < 2; i++) {
    const Now b = now();
    submit(!shared, shared ? COPIES : CLEARS);
    execDrain(ex);
    n = now();
    gone[i] = n.evicted - b.evicted;
    line(i ? "the other kind, again" : "the other kind", before);
  }
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  printf("  the other kind: %lld thrown out, then %lld; the pools hold %.0f of 384 MiB\n", (long long)gone[0], (long long)gone[1], mib(n.pool));
  return gone[0] < 8 || gone[0] > 40 || gone[1] || n.pool > (384ll << 20);
}
static int test_main(int only_ring, int kept) { @autoreleasepool {   // kept: 1 private, 2 shared
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "test_ring_gone_gpu REFUSED: XN_GPU_LEASE_HELD=1 required, through xn_lock.py gpu\n"); return 2; }
  setenv("XNATIVE_ASYNC_COMPUTE", "1", 1);   // the game's: three hardware queues
  setenv("XNATIVE_RING_POOL_MIB", kept ? "192" : "64", 1);  // a small pool: chunks are thrown out without filling the Mac
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  watch_buffers();
  if (!only_ring && !kept) part1();
  MemErr me = MEM_OK;
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = 64, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  execKernels(ex, texKernelSource());
  const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2DArray, .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1, .slices = 2, .samples = 1};
  if (!(tex = execTexture(ex, &td))) stop("no texture");
  const int a = kept ? kept == 1 && keep(0) : ring(0), b = kept ? kept == 2 && keep(1) : ring(1);
  const Now last = now();
  execReleaseAfterQueued(ex, tex);
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex);
  ex = NULL;
  memDestroy(mem);
  prompt();
  const Now end = now();
  printf("THE EXECUTOR DESTROYED: live %u (before %u); Metal %+.1f MiB, footprint %+.1f\n", end.nlive, last.nlive, mib(end.metal - last.metal), mib(end.foot - last.foot));
  memLimitReport();
  if (kept) printf("%s: chunks %s\n", a || b ? "FAILED" : "ALL RIGHT", a || b ? "are thrown out or grow in number" : "are kept and used again");
  else printf("%s: private %s, shared %s\n", a || b ? "FAILED" : "ALL RIGHT", a ? "stays" : "comes back", b ? "stays" : "comes back");
  return a || b;
} }
int main(int argc, char **argv) {   // ring: without part 1
  setvbuf(stdout, NULL, _IOLBF, 0);
  return memLimitRc(test_main(argc > 1 && !strcmp(argv[1], "ring"), argc > 2 && !strcmp(argv[1], "keep") ? strcmp(argv[2], "shared") ? 1 : 2 : 0));
}
