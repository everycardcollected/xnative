// Pages taken away from the GPU, through memGpuMap and memGpuSubmit on a real queue: later work must neither read nor write a page through an address it was taken from, and the
// same address handed out again at once must show its new page. A page that is only taken away stays visible until something is mapped; mem.m relies on the one mapping it flips behind
// every list of edits. Each round hands over four lists with a look at all addresses behind each, which waits for the edits as exec does (memGpuWaitEdits). Six rounds at the same
// addresses are queued before the GPU begins with the first: faults of the order only show when much is queued.
//   1 pages are mapped at scattered addresses, some on both sides of a border between two GPU windows, where a page lies in both
//   2 all are taken away, in single pages and short runs: reads zero, and a write through the address reaches no page
//   3 other pages at the same addresses: reads and writes reach those
//   4 one list with everything: taken away; taken away and mapped again; mapped and taken away again
//   5 no list, the same look again: is what was wrong in look 4 only late, or does it stay so
// It also prints how long the GPU stands between look 1 and look 2.
//
// usage: test_away_gpu [--neg] [BATCHES]. --neg: linked with a mem.m with a planted fault (tests/unit/away_mutant.py); the test passes if the fault shows.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"   // memGpuResidencyDynamic
#if __has_feature(objc_arc)
#error "test_away_gpu.m is built without ARC, as mem.m is"
#endif

enum { MOST = 600, PAGES = 2 * MOST, WORDS = MEM_PAGE / 4, LOOKS = 5, SEEN = 1 << 16, DEEP = 6, BATCHES = 2000, WORD = 5, near_border = 8192 };   // near_border: pages around the border within which all addresses lie
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
typedef struct { uint64_t at[2 * MOST]; } Addr;   // the GPU addresses of a round: one a page, and a second one for a page that lies in two windows
static Mem *M;
static id<MTLDevice> D;
static id<MTL4CommandQueue> Q;
static id<MTLSharedEvent> done, gate, empty;
static id<MTLComputePipelineState> LOOK, POKE;
static id<MTLBuffer> OUT, ADDR, ARG;
static id<MTL4CommandAllocator> al[DEEP * LOOKS];   // look k of round g of a batch: number g * LOOKS + k
static id<MTL4CommandBuffer> cb[DEEP * LOOKS];
static id<MTL4ArgumentTable> tab[DEEP * LOOKS];
static double began[DEEP * LOOKS], ended[DEEP * LOOKS];
typedef struct { uint32_t n, old, fresh, addrs, runs, of[2 * MOST], run[MOST]; uint64_t va[MOST]; } Round;
static Round rd[DEEP];
static _Atomic int gpu_errors;
static uint64_t cpu, border, ticket, looks, rounds;
static uint32_t phys, page_no[PAGES];
static long bad[LOOKS], landed[LOOKS], said[LOOKS];

static uint32_t content(uint32_t p) { return 0x10000u + p; }   // every word of page p of ours
static void fill(uint32_t p) {
  uint32_t *w = memHostBegin(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE, MEM_W, NULL);
  if (!w) DIE("no host write");
  for (uint32_t i = 0; i < WORDS; i++) w[i] = content(p);
  memHostEnd(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE);
}
// What the GPU left in the poked word of page p; puts it right again.
static uint32_t poked(uint32_t p) {
  uint32_t v = 0;
  const uint32_t want = content(p);
  const uint64_t va = cpu + (uint64_t)p * MEM_PAGE + WORD * 4;
  if (!memHostRead(M, va, &v, 4, NULL)) DIE("no host read");
  if (v != want && !memHostWrite(M, va, &want, 4, NULL)) DIE("no host write");
  return v;
}
static void map(uint64_t va, uint32_t p, uint32_t n) {   // n pages from page p of ours on, or PAGES: taken away
  uint32_t l[8];
  for (uint32_t i = 0; i < n; i++) l[i] = p == PAGES ? MEM_NONE : page_no[p + i];
  const MemErr e = memGpuMap(M, va, l, n, ticket + 1);
  if (e != MEM_OK) DIE("memGpuMap: %s", memText(e));
}
static int lone;   // LONE, bits: 1 a signal in front of each list, 2 one behind it, 4 a wait for a value that is long there behind it
static id<MTLSharedEvent> alone;
static void submit(void) {
  int barrier = 0;
  static uint64_t n = 1;
  if (lone & 1) [Q signalEvent:alone value:++n];
  const MemErr e = memGpuSubmit(M, (void *)Q, ++ticket, &barrier);
  if (e != MEM_OK) DIE("memGpuSubmit: %s", memText(e));
  if (lone & 2) [Q signalEvent:alone value:++n];
  if (lone & 4) [Q waitForEvent:alone value:1];
  memGpuWaitEdits(M, (void *)Q, ticket);
}
static void look(int k, uint32_t n, uint32_t poke) {
  uint32_t *g = (uint32_t *)((char *)ARG.contents + k * 256);
  g[0] = n; g[1] = poke;
  [al[k] reset];
  [cb[k] beginCommandBufferWithAllocator:al[k]];
  id<MTL4ComputeCommandEncoder> e = [cb[k] computeCommandEncoder];
  [e barrierAfterQueueStages:MTLStageAll | MTLStageResourceState beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  [tab[k] setAddress:ADDR.gpuAddress + (uint64_t)(k / LOOKS) * sizeof(Addr) atIndex:0];
  [tab[k] setAddress:OUT.gpuAddress + (uint64_t)k * SEEN * 4 atIndex:1];
  [tab[k] setAddress:ARG.gpuAddress + (uint64_t)k * 256 atIndex:2];
  [e setArgumentTable:tab[k]];
  [e setComputePipelineState:LOOK];
  [e dispatchThreadgroups:MTLSizeMake(SEEN / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
  if (poke) {
    [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [e setComputePipelineState:POKE];
    [e dispatchThreadgroups:MTLSizeMake((2 * MOST + 63) / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  [e endEncoding];
  [cb[k] endCommandBuffer];
  MTL4CommitOptions *o = [[MTL4CommitOptions new] autorelease];
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    began[k] = f.GPUStartTime;
    ended[k] = f.GPUEndTime;
    if (f.error) { atomic_fetch_add(&gpu_errors, 1); NSLog(@"look %d: %@", k + 1, f.error); }
  }];
  const id<MTL4CommandBuffer> c[1] = {cb[k]};
  [Q commit:c count:1 options:o];
  [Q signalEvent:done value:++looks];
}
static uint32_t run_of(const Round *x, uint32_t address) {
  uint32_t y = 0;
  while (y + 1 < x->runs && x->run[y + 1] <= x->of[address]) y++;
  return y;
}
// How many of a look's words are not what their page should show. want: the page of ours for address i, or PAGES: nothing.
static long wrong(int k, uint32_t n, const uint32_t *want) {
  const uint32_t *o = (const uint32_t *)OUT.contents + (uint64_t)k * SEEN;
  long w = 0, zero = 0, page = 0, mark = 0;
  uint32_t first = 0;
  for (uint32_t i = 0; i < SEEN; i++) {
    const uint32_t v = o[i];
    if ((i * 97 & (WORDS - 1)) == WORD) continue;   // the word that looks write: a mark stays until the batch is over (batch checks those)
    if (v == (want[i % n] == PAGES ? 0 : content(want[i % n]))) continue;
    if (!w++) first = i;
    if (!v) zero++; else if (v >= content(0) && v < content(PAGES)) page++; else if (v >> 16 == 0xDEADu || v >> 16 == 0xBEEFu) mark++;
  }
  if (w && said[k % LOOKS]++ < 8)
    fprintf(stderr, "round %llu, look %d at %u addresses: %ld words wrong (%ld zero, %ld of another page, %ld written by a look), about %.1f addresses; first: address %u, run %u of %u, word %u, %#x instead of %#x\n",
            (unsigned long long)rounds, k % LOOKS + 1, n, w, zero, page, mark, (double)w * n / SEEN, first % n, run_of(&rd[k / LOOKS], first % n), rd[k / LOOKS].runs, first * 97 & (WORDS - 1), o[first],
            want[first % n] == PAGES ? 0 : content(want[first % n]));
  return w;
}
static void let_go(void) { gate.signaledValue = UINT32_MAX; }
static int by_size(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void queue_round(uint32_t r, uint32_t g) {
  Round *x = &rd[g];
  const uint32_t n = x->n = r % DEEP == 0 ? MOST : 1 + r * 97 % MOST, L = g * LOOKS;
  x->old = r & 1 ? MOST : 0; x->fresh = MOST - x->old; x->addrs = x->runs = 0;   // the pages of look 1 and of look 3
  uint64_t *va = x->va;
  // Runs of 1 to 5 pages, holes between them; the places move by one page with every second round, and the middle of them lies on the border.
  uint64_t at = border - (uint64_t)(n / 2) * 3 * MEM_PAGE + (uint64_t)(r / 2 % 7) * MEM_PAGE;
  for (uint32_t i = 0; i < n;) {
    const uint32_t c = 1 + (i + r) % 5 < n - i ? 1 + (i + r) % 5 : n - i;
    for (uint32_t j = 0; j < c; j++) va[i + j] = at + (uint64_t)j * MEM_PAGE;
    x->run[x->runs++] = i;
    i += c;
    at += (uint64_t)(c + 2 + i % 4) * MEM_PAGE;
  }
  uint64_t *a = ((Addr *)ADDR.contents)[g].at;
  for (uint32_t i = 0; i < n; i++) {
    a[x->addrs] = memGpuAddr(M, va[i], MEM_PAGE);
    x->of[x->addrs++] = i;
    if (va[i] >= border) {   // also through the window before it, as an access goes that begins in front of the border
      const uint64_t from = border - MEM_PAGE, to = memGpuAddr(M, from, va[i] + MEM_PAGE - from);
      if (!to) DIE("no address across the border");
      a[x->addrs] = to + (va[i] - from);
      x->of[x->addrs++] = i;
    }
  }
#define EACH_RUN(y, c) for (uint32_t y = 0, c; y < x->runs && (c = (y + 1 < x->runs ? x->run[y + 1] : x->n) - x->run[y], 1); y++)
  EACH_RUN(y, c) map(va[x->run[y]], x->old + x->run[y], c);
  submit(); look((int)L, x->addrs, 0);
  EACH_RUN(y, c) map(va[x->run[y]], PAGES, c);
  submit(); look((int)L + 1, x->addrs, 0xDEAD0000u);
  // mem.m lets pages come to an empty address while earlier work still runs, which has no business there. Look 2 has: it is here to see that the address is empty.
  [Q signalEvent:empty value:2 * (uint64_t)r + 1];
  [Q waitForEvent:empty value:2 * (uint64_t)r + 1];
  EACH_RUN(y, c) map(va[x->run[y]], x->fresh + x->run[y], c);
  submit(); look((int)L + 2, x->addrs, 0xBEEF0000u);
  EACH_RUN(y, c) {
    if (y % 4 == 3) { map(va[x->run[y]], x->old + x->run[y], c); map(va[x->run[y]], PAGES, c); }
    else map(va[x->run[y]], PAGES, c);
    if (y % 4 == 1) map(va[x->run[y]], x->old + x->run[y], c);
  }
  submit(); look((int)L + 3, x->addrs, 0);
  [Q signalEvent:empty value:2 * (uint64_t)r + 2];
  [Q waitForEvent:empty value:2 * (uint64_t)r + 2];
  look((int)L + 4, x->addrs, 0);
  EACH_RUN(y, c) map(va[x->run[y]], PAGES, c);   // empty again for the next round
  submit();
}
static void check_round(uint32_t g) {
  static uint32_t want[2 * MOST];
  const Round *x = &rd[g];
  const uint32_t n = x->addrs;
  const int L = (int)g * LOOKS;
  for (uint32_t i = 0; i < n; i++) want[i] = x->old + x->of[i];
  bad[0] += wrong(L, n, want) != 0;
  for (uint32_t i = 0; i < n; i++) want[i] = PAGES;
  bad[1] += wrong(L + 1, n, want) != 0;
  for (uint32_t i = 0; i < n; i++) want[i] = x->fresh + x->of[i];
  bad[2] += wrong(L + 2, n, want) != 0;
  EACH_RUN(y, c) for (uint32_t j = 0; j < c; j++) for (uint32_t i = 0; i < n; i++) if (x->of[i] == x->run[y] + j) want[i] = y % 4 == 1 ? x->old + x->of[i] : PAGES;
  bad[3] += wrong(L + 3, n, want) != 0;
  bad[4] += wrong(L + 4, n, want) != 0;
  rounds++;
}
static double batch(uint32_t first) {
  const uint64_t before = ticket;
  [Q waitForEvent:gate value:first + 1];
  for (uint32_t g = 0; g < DEEP; g++) queue_round(first + g, g);
  gate.signaledValue = first + 1;
  [Q signalEvent:done value:++looks];
  if (![done waitUntilSignaledValue:looks timeoutMS:20000]) DIE("the GPU did not end");
  for (uint64_t t = before + 1; t <= ticket; t++) memGpuEnded(M, t, 0);
  for (uint32_t g = 0; g < DEEP; g++) check_round(g);
  long l1 = 0, l2 = 0;
  static uint8_t reached[PAGES];   // look 3 of one of the rounds wrote here
  memset(reached, 0, sizeof reached);
  for (uint32_t g = 0; g < DEEP; g++) for (uint32_t i = 0; i < rd[g].n; i++) reached[rd[g].fresh + i] = 1;
  for (uint32_t p = 0; p < PAGES; p++) {
    const uint32_t v = poked(p);
    l1 += v >> 16 == 0xDEADu;                                     // look 2 wrote through an address that had lost this page
    l2 += reached[p] ? v >> 16 != 0xBEEFu : v != content(p);
  }
  landed[1] += l1 != 0;
  landed[2] += l2 != 0;
  for (int spin = 0; spin < 2000 && !(began[1] > 0 && ended[0] > 0); spin++) usleep(100);   // the times come from the handlers, which may run a little later
  const double stop = (began[1] - ended[0]) * 1e6;
  began[1] = ended[0] = 0;
  return stop;
}

static int test_main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (getenv("LONE")) lone = atoi(getenv("LONE"));
  if (getenv("ROW")) g_xn_page_row = (uint32_t)atoi(getenv("ROW"));     // after how many calls the queue waits for itself
  if (getenv("CALL")) g_xn_page_call = (uint32_t)atoi(getenv("CALL"));  // the most pieces in a call: with 1 a batch of 600 pages is a row of 600 calls
  const uint32_t batches = argc > 1 + neg && atoi(argv[1 + neg]) > 0 && atoi(argv[1 + neg]) <= BATCHES ? (uint32_t)atoi(argv[1 + neg]) : 16;
  @autoreleasepool {
    D = MTLCreateSystemDefaultDevice();
    if (!D || ![D supportsFamily:MTLGPUFamilyMetal4] || !D.supportsPlacementSparse) DIE("Metal 4 is needed");
    memLimitStart(D, 3072);
    MemErr me;
    NSError *er = nil;
    if (!(M = memCreate((void *)D, &me))) DIE("memCreate: %s", memText(me));
    Q = [D newMTL4CommandQueue];
    done = [D newSharedEvent];
    alone = [D newSharedEvent];
    alone.signaledValue = 1;
    gate = [D newSharedEvent];
    empty = [D newSharedEvent];
    mem_limit_release = let_go;
    OUT = [D newBufferWithLength:(NSUInteger)DEEP * LOOKS * SEEN * 4 options:MTLResourceStorageModeShared];
    ADDR = [D newBufferWithLength:DEEP * sizeof(Addr) options:MTLResourceStorageModeShared];
    ARG = [D newBufferWithLength:DEEP * LOOKS * 256 options:MTLResourceStorageModeShared];
    id<MTLResidencySet> own = [D newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&er];
    for (id<MTLAllocation> x in @[OUT, ADDR, ARG]) [own addAllocation:x];
    [own commit];
    [own requestResidency];
    [Q addResidencySet:own];
    [Q addResidencySet:(id<MTLResidencySet>)memGpuResidency(M)];
    [Q addResidencySet:(id<MTLResidencySet>)memGpuResidencyDynamic(M)];
    id<MTLLibrary> lib = [D newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct Page { device uint *p; };\n"
      "kernel void look(constant Page *a [[buffer(0)]], device uint *o [[buffer(1)]], constant uint2 &n [[buffer(2)]], uint i [[thread_position_in_grid]]) { o[i] = a[i % n.x].p[(i * 97u) & 16383u]; }\n"
      "kernel void poke(constant Page *a [[buffer(0)]], constant uint2 &n [[buffer(2)]], uint i [[thread_position_in_grid]]) { if (i < n.x) a[i].p[5] = n.y + i; }" options:nil error:&er];
    if (!lib) DIE("%s", er.localizedDescription.UTF8String);
    LOOK = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"look"] error:&er];
    POKE = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"poke"] error:&er];
    MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
    td.maxBufferBindCount = 3;
    for (int k = 0; k < DEEP * LOOKS; k++) {
      al[k] = [D newCommandAllocator];
      cb[k] = [D newCommandBuffer];
      tab[k] = [D newArgumentTableWithDescriptor:td error:&er];
    }
    if (!LOOK || !POKE || !tab[DEEP * LOOKS - 1]) DIE("no pipeline");

    if (memReserve(M, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &cpu) != MEM_OK || memPages(M, PAGES, 1, &phys) != MEM_OK) DIE("memory");
    for (uint32_t i = 0; i < PAGES; i++) page_no[i] = phys + (i * 7 + 3) % PAGES;   // 7 and 1200 share no factor: no two beside each other
    if (memMap(M, cpu, page_no, PAGES, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
    for (uint32_t i = 0; i < PAGES; i++) fill(i);
    uint64_t range = 0;
    const uint64_t bytes = 96ull << 30, two = 2ull << 30;
    if (memReserve(M, 0, bytes, two, MEM_LO, MEM_HI, &range) != MEM_OK) DIE("no range");
    for (uint64_t at = range + two; at < range + bytes - two && !border; at += two) {
      uint64_t o1 = 0, o2 = 0;
      if (memGpuBuffer(M, at, MEM_PAGE, &o1) != memGpuBuffer(M, at - two, MEM_PAGE, &o2)) border = at;
    }
    if (!border) DIE("no border between two windows in 96 GiB");

    static double stop[BATCHES];
    for (uint32_t b = 0; b < batches; b++) @autoreleasepool {
      memLimitCheck();
      stop[b] = batch(b * DEEP);
    }
    qsort(stop, batches, sizeof(double), by_size);
    const int g = atomic_load(&gpu_errors);
    memLimitReport();
    int shows = 0;
    for (int k = 0; k < LOOKS; k++) shows |= bad[k] || landed[k];
    printf("away_gpu: %u rounds. Wrong: %ld mapped, %ld taken away, %ld handed out again, %ld in one list, %ld still so in a second look; batches with writes astray: %ld through a lost address, %ld through a new one; %d GPU errors\n",
           batches * DEEP, bad[0], bad[1], bad[2], bad[3], bad[4], landed[1], landed[2], g);
    printf("away_gpu: %d pages taken away hold the GPU up for %.0f us\n", MOST, stop[batches / 2]);
    for (uint64_t at = 0; at < near_border; at += 1024) {
      static uint32_t none[1024];
      for (uint32_t i = 0; i < 1024; i++) none[i] = MEM_NONE;
      if (memGpuMap(M, border - near_border * MEM_PAGE / 2 + at * MEM_PAGE, none, 1024, ticket + 1) != MEM_OK) DIE("memGpuMap at the end");
    }
    submit();
    [Q signalEvent:done value:++looks];
    if (![done waitUntilSignaledValue:looks timeoutMS:20000]) DIE("the GPU did not end");
    memGpuEnded(M, ticket, 0);
    memDestroy(M);
    if (neg) { puts(shows && !g ? "caught" : "NOT caught"); return !shows || g; }
    return shows || g;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
