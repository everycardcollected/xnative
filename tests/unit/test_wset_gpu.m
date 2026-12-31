// The written rows of two tickets that overlap, on the GPU. A and B, each with a slot of its own for written pages (env word 12, as the executor
// writes it), mark disjoint view rows through the translator's helper (gpucRawpages g_rp_row, which every UAV store of that form runs) and one global
// bitset for both (g_mark_uav's target). Each ticket is two Metal 4 command buffers, for its first and second half of the rows; events fix the order,
// so nothing depends on timing. Arm 1, one queue: q: A1 A2 | signal 1 | B1 | signal 2 | wait 3 | B2 | signal 4. The CPU waits for 2 (A complete, B1's
// marks in), drains A as gfxEnded(A) would while B2 is held, then signals 3. A drain of the global bitset at A's end takes B1's rows, and B loses
// them. Arm 2, two queues (XNATIVE_ASYNC_COMPUTE=1): q1: A1 | signal eA=1 | wait eB=1 | A2 | signal eA=2; q2: wait eA=1 | B1 | signal eB=1 | B2 |
// signal eB=2. B1 runs inside A's span; A2 and B2 are released together, and their GPU times show whether the two queues' kernels run at the same
// time (reported only). After each ticket its slot is drained on the CPU (xnRpRows, the executor's drain): each set must be exactly its ticket's
// rows, and the drain must clear exactly the touched words. test_wset_gpu: needs XN_GPU_LEASE_HELD=1, else rc 2. --neg: both tickets share ONE slot:
// each set must be found inexact in both arms ("A-WRITESET --neg: caught", rc 1). --emit-msl F: writes the MSL to F and exits (CPU only). A watchdog
// (5 s per wait) signals a stuck event, so that a queue that never runs cannot hang the GPU; that is a failure. Exit: 0 pass, 1 fail (or --neg
// caught), 2 no lease / no Metal 4, 3 setup.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xn_rawpages.h"

extern const char gpucPrelude[], gpucApprox[], gpucRawpages[];

enum { NROWS = 6000, HALF = NROWS / 2, REPS = 32, GROUPS = 512, TG = 256, WAIT_MS = 5000 };

static NSString *fixture_msl(void) {
  NSMutableString *s = [NSMutableString string];
  [s appendFormat:@"%s%s#define RP_HP false\n%s", gpucApprox, gpucPrelude, gpucRawpages];
  // Global bitset mark (images.metal g_mark_uav's body, its target passed directly) and the slot row (g_rp_row).
  [s appendString:@"kernel void wset_k(constant gpuEnv &env [[buffer(0)]], device const uint *rows [[buffer(1)]],\n"
                  @"                   constant uint &n [[buffer(2)]], device atomic_uint *global_bits [[buffer(3)]],\n"
                  @"                   uint tid [[thread_position_in_grid]], uint nthreads [[threads_per_grid]]) {\n"
                  @"  for (uint k = tid; k < n * 64u; k += nthreads) {\n"
                  @"    uint row = rows[k % n];\n"
                  @"    uint bit = 1u << (row & 31u);\n"
                  @"    if ((atomic_load_explicit(&global_bits[row >> 5], memory_order_relaxed) & bit) == 0u)\n"
                  @"      atomic_fetch_or_explicit(&global_bits[row >> 5], bit, memory_order_relaxed);\n"
                  @"    g_rp_row(row, env);\n"
                  @"  }\n"
                  @"}\n"];
  return s;
}

typedef struct {
  id<MTLDevice> dev;
  id<MTLComputePipelineState> pso;
  id<MTLBuffer> n, global;
} Ctx;
typedef struct { double t0, t1; int err, done; } Fb;  // one commit's GPU times (seconds, host time base)

// one half of a ticket: REPS dispatches of the mark kernel over `half` of its rows
static id<MTL4CommandBuffer> half_cb(Ctx *c, id<MTLBuffer> env, id<MTLBuffer> rows, uint32_t half) {
  NSError *err = nil;
  MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
  td.maxBufferBindCount = 4;
  id<MTL4ArgumentTable> at = [c->dev newArgumentTableWithDescriptor:td error:&err];
  id<MTL4CommandAllocator> al = [c->dev newCommandAllocator];
  id<MTL4CommandBuffer> cb = [c->dev newCommandBuffer];
  if (!at || !al || !cb) return nil;
  [cb beginCommandBufferWithAllocator:al];
  id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
  [at setAddress:env.gpuAddress atIndex:0];
  [at setAddress:rows.gpuAddress + (uint64_t)half * HALF * 4u atIndex:1];
  [at setAddress:c->n.gpuAddress atIndex:2];
  [at setAddress:c->global.gpuAddress atIndex:3];
  [e setComputePipelineState:c->pso];
  [e setArgumentTable:at];
  for (int r = 0; r < REPS; r++) [e dispatchThreadgroups:MTLSizeMake(GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG, 1, 1)];
  [e endEncoding];
  [cb endCommandBuffer];
  return cb;
}
static void commit(id<MTL4CommandQueue> q, id<MTL4CommandBuffer> cb, Fb *fb) {
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    fb->t0 = f.GPUStartTime;
    fb->t1 = f.GPUEndTime;
    fb->err = f.error != nil;
    if (f.error) fprintf(stderr, "GPU error: %s\n", f.error.localizedDescription.UTF8String);
    __atomic_store_n(&fb->done, 1, __ATOMIC_RELEASE);
  }];
  const id<MTL4CommandBuffer> l[] = {cb};
  [q commit:l count:1 options:o];
}
static int g_watchdog;
static id<MTLResidencySet> g_rs;  // every buffer; attached to each queue an arm creates
static void wait_ev(id<MTLSharedEvent> ev, uint64_t v, const char *what) {
  if ([ev waitUntilSignaledValue:v timeoutMS:WAIT_MS]) return;
  g_watchdog++;
  fprintf(stderr, "WATCHDOG: %s: event value %llu not reached in %d ms (at %llu); forcing it so the queue drains\n", what,
          (unsigned long long)v, WAIT_MS, (unsigned long long)ev.signaledValue);
  ev.signaledValue = v;
}
static void wait_fb(Fb *fb, const char *what) {
  for (int i = 0; i < WAIT_MS && !__atomic_load_n(&fb->done, __ATOMIC_ACQUIRE); i++) usleep(1000);
  if (!__atomic_load_n(&fb->done, __ATOMIC_ACQUIRE)) { g_watchdog++; fprintf(stderr, "WATCHDOG: %s: no completion feedback in %d ms\n", what, WAIT_MS); }
}

// the drain of the global bitset (atomic_exchange of every word): rows per class (cls: 0 none, 1 A, 2 B1, 3 B2; 4 = B1 rows in a word with no B2
// row), rows in all
enum { C_A = 1, C_B1 = 2, C_B2 = 3, C_B1_ALONE = 4, NCLS = 5 };
static uint32_t global_drain(Ctx *c, const uint8_t *cls, const uint8_t *b2word, uint32_t cnt[NCLS]) {
  _Atomic uint32_t *g = (_Atomic uint32_t *)c->global.contents;
  uint32_t n = 0;
  memset(cnt, 0, NCLS * sizeof *cnt);
  for (uint32_t w = 0; w < XN_RP_ROW_WORDS; w++) {
    uint32_t x = atomic_exchange_explicit(&g[w], 0u, memory_order_relaxed);
    n += (uint32_t)__builtin_popcount(x);
    while (x) {
      const uint32_t r = w * 32u + (uint32_t)__builtin_ctz(x);
      x &= x - 1u;
      cnt[cls[r]]++;
      if (cls[r] == C_B1 && !b2word[w]) cnt[C_B1_ALONE]++;
    }
  }
  return n;
}

static int check_set(const char *name, uint32_t *slot, const uint8_t *want, uint32_t nwant, uint32_t *got) {
  uint64_t touched = 0, cleared = 0;
  for (uint32_t k = 0; k < XN_RP_ROW_WORDS + XN_RP_ROW_SUM; k++) touched += slot[XN_RP_ROW_AT + k] != 0;
  uint32_t trunc = 0, n = xnRpRows(slot, got, XN_RP_ROWS, 1, &trunc, &cleared), bad = 0;
  for (uint32_t i = 0; i < n; i++) bad += !want[got[i]];
  int clean = 1;
  for (size_t k = 0; k < XN_RP_SLOT_WORDS && clean; k++) clean = slot[k] == 0;
  int ok = n == nwant && !bad && !trunc && cleared == touched && clean;
  printf("    %s: %u rows (want %u), %u not its own, cleared %llu of %llu touched words, slot %s: %s\n", name, n, nwant, bad,
         (unsigned long long)cleared, (unsigned long long)touched, clean ? "clean" : "DIRTY", ok ? "exact" : "INEXACT");
  return ok;
}

typedef struct {
  id<MTLBuffer> slotA, slotB, envA, envB, rA, rB;
  uint8_t *wantA, *wantB;
  uint8_t *cls, *b2word;   // row -> class (C_A, C_B1, C_B2); row word -> holds a B2 row
  uint32_t b1_shared;      // B1 rows in a word that also holds a B2 row
} Tk;

static void zero(id<MTLBuffer> b) { memset(b.contents, 0, b.length); }
#define MS(t) (((t) - base) * 1e3)

// arm 1: one queue; returns 1 when both sets are exact and the window was exercised
static int arm_same_queue(Ctx *c, Tk *t, int neg, uint32_t *got, int *exact_out) {
  zero(t->slotA); zero(t->slotB); zero(c->global);
  id<MTL4CommandQueue> q = [c->dev newMTL4CommandQueue];
  [q addResidencySet:g_rs];
  id<MTLSharedEvent> ev = [c->dev newSharedEvent];
  Fb fa1 = {0}, fa2 = {0}, fb1 = {0}, fb2 = {0};
  commit(q, half_cb(c, t->envA, t->rA, 0), &fa1);
  commit(q, half_cb(c, t->envA, t->rA, 1), &fa2);
  [q signalEvent:ev value:1];
  commit(q, half_cb(c, t->envB, t->rB, 0), &fb1);
  [q signalEvent:ev value:2];
  [q waitForEvent:ev value:3];
  commit(q, half_cb(c, t->envB, t->rB, 1), &fb2);
  [q signalEvent:ev value:4];
  // Value 2 = A and B1 complete (queue order). The completion feedback can come seconds later; only the printed GPU times need it, so it is collected
  // at the end.
  const double w0 = CACurrentMediaTime();
  wait_ev(ev, 2, "same queue: A and B1");
  // gfxEnded(A): B is in flight (B2 held behind value 3, which the CPU signals only after this drain)
  const double d0 = CACurrentMediaTime();
  uint32_t ga[NCLS], gb[NCLS];
  const uint32_t g_all = global_drain(c, t->cls, t->b2word, ga);
  const int okA = check_set("ticket A (drained at A's end, B in flight)", (uint32_t *)t->slotA.contents, t->wantA, NROWS, got);
  const double d1 = CACurrentMediaTime();
  ev.signaledValue = 3;
  wait_ev(ev, 4, "same queue: B2");
  const uint32_t g_all_b = global_drain(c, t->cls, t->b2word, gb);
  const int okB = check_set("ticket B", (uint32_t *)(neg ? t->slotA : t->slotB).contents, t->wantB, NROWS, got);
  wait_fb(&fa1, "A1"); wait_fb(&fa2, "A2"); wait_fb(&fb1, "B1"); wait_fb(&fb2, "B2");
  const double base = fa1.t0;
  printf("  arm 1 same queue: GPU A1 %.2f-%.2f A2 %.2f-%.2f B1 %.2f-%.2f B2 %.2f-%.2f ms; the CPU waited %.2f ms for A+B1, then"
         " drained A in %.2f ms before releasing B2 (order by events; the GPU and host clocks are not compared)\n",
         MS(fa1.t0), MS(fa1.t1), MS(fa2.t0), MS(fa2.t1), MS(fb1.t0), MS(fb1.t1), MS(fb2.t0), MS(fb2.t1), (d0 - w0) * 1e3,
         (d1 - d0) * 1e3);
  printf("    old global drain at A's end: %u rows = A %u + B1 %u + B2 %u: B1's rows attributed to A\n", g_all, ga[C_A],
         ga[C_B1], ga[C_B2]);
  printf("    old global drain at B's end: %u rows = B2 %u + B1 %u again (%u of them in a word with no B2 row; %u B1 rows share"
         " a word with a B2 row) + A %u\n", g_all_b, gb[C_B2], gb[C_B1], gb[C_B1_ALONE], t->b1_shared, gb[C_A]);
  // From the data: every B1 row was marked before A's drain (all taken by it, no B2 row yet) and every B2 row after it (all in B's drain). B1 rows
  // seen again at B's end are reported, not judged.
  const int window = ga[C_A] == NROWS && ga[C_B1] == HALF && ga[C_B2] == 0 && gb[C_B2] == HALF;
  printf("    window exercised (all B1 rows before A's drain, all B2 rows after it): %s\n", window ? "yes" : "NO");
  *exact_out = (okA ? 1 : 0) + (okB ? 1 : 0);
  return okA && okB && window && !fa1.err && !fa2.err && !fb1.err && !fb2.err;
}

// arm 2: two queues; returns 1 when both sets are exact and B1 ran inside A's span
static int arm_two_queues(Ctx *c, Tk *t, int neg, uint32_t *got, int *exact_out) {
  zero(t->slotA); zero(t->slotB); zero(c->global);
  id<MTL4CommandQueue> q1 = [c->dev newMTL4CommandQueue], q2 = [c->dev newMTL4CommandQueue];
  [q1 addResidencySet:g_rs];
  [q2 addResidencySet:g_rs];
  id<MTLSharedEvent> eA = [c->dev newSharedEvent], eB = [c->dev newSharedEvent];
  Fb fa1 = {0}, fa2 = {0}, fb1 = {0}, fb2 = {0};
  id<MTL4CommandBuffer> a1 = half_cb(c, t->envA, t->rA, 0), a2 = half_cb(c, t->envA, t->rA, 1);
  id<MTL4CommandBuffer> b1 = half_cb(c, t->envB, t->rB, 0), b2 = half_cb(c, t->envB, t->rB, 1);
  [q2 waitForEvent:eA value:1];
  commit(q2, b1, &fb1);
  [q2 signalEvent:eB value:1];
  commit(q2, b2, &fb2);
  [q2 signalEvent:eB value:2];
  commit(q1, a1, &fa1);
  [q1 signalEvent:eA value:1];
  [q1 waitForEvent:eB value:1];
  commit(q1, a2, &fa2);
  [q1 signalEvent:eA value:2];
  wait_ev(eA, 2, "two queues: A");
  const double d0 = CACurrentMediaTime();  // gfxEnded(A); B2 may still run
  uint32_t ga[NCLS];
  const uint32_t g_all = global_drain(c, t->cls, t->b2word, ga), stolen = ga[C_B1] + ga[C_B2];
  const int okA = check_set("ticket A", (uint32_t *)t->slotA.contents, t->wantA, NROWS, got);
  wait_ev(eB, 2, "two queues: B");
  wait_fb(&fa1, "A1"); wait_fb(&fa2, "A2"); wait_fb(&fb1, "B1"); wait_fb(&fb2, "B2");
  const int okB = check_set("ticket B", (uint32_t *)(neg ? t->slotA : t->slotB).contents, t->wantB, NROWS, got);
  const double base = fa1.t0;
  const double kov = (fa2.t1 < fb2.t1 ? fa2.t1 : fb2.t1) - (fa2.t0 > fb2.t0 ? fa2.t0 : fb2.t0);
  const double sov = (fa2.t1 < fb2.t1 ? fa2.t1 : fb2.t1) - (fa1.t0 > fb1.t0 ? fa1.t0 : fb1.t0);
  const int b1_inside = fb1.t0 >= fa1.t1 && fb1.t1 <= fa2.t0;
  printf("  arm 2 two queues: GPU A1 %.2f-%.2f A2 %.2f-%.2f | B1 %.2f-%.2f B2 %.2f-%.2f ms; ticket spans overlap %.2f ms"
         " (B1 inside A's span: %s); A2/B2 kernels at the same time: %.2f ms (%s); A's drain at %.2f ms (host clock)\n",
         MS(fa1.t0), MS(fa1.t1), MS(fa2.t0), MS(fa2.t1), MS(fb1.t0), MS(fb1.t1), MS(fb2.t0), MS(fb2.t1), sov * 1e3,
         b1_inside ? "yes" : "NO", kov * 1e3, kov > 0 ? "concurrent" : "SERIALISED by AGX: A2 and B2 were both released", (d0 - base) * 1e3);
  printf("    old global drain at A's end: %u rows, %u of them B's\n", g_all, stolen);
  *exact_out = (okA ? 1 : 0) + (okB ? 1 : 0);
  return okA && okB && b1_inside && stolen >= HALF && !fa1.err && !fa2.err && !fb1.err && !fb2.err;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    int neg = argc > 1 && !strcmp(argv[1], "--neg");
    if (argc > 2 && !strcmp(argv[1], "--emit-msl")) {
      NSString *m = fixture_msl();
      return [m writeToFile:[NSString stringWithUTF8String:argv[2]] atomically:YES encoding:NSUTF8StringEncoding error:nil] ? 0 : 3;
    }
    const char *lease = getenv("XN_GPU_LEASE_HELD");
    if (!lease || strcmp(lease, "1")) { fprintf(stderr, "test_wset_gpu: refusing to open Metal without the GPU lease (XN_GPU_LEASE_HELD=1)\n"); return 2; }
    Ctx c = {0};
    c.dev = MTLCreateSystemDefaultDevice();
    if (!c.dev || ![c.dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "no Metal 4 device\n"); return 2; }
    NSError *err = nil;
    MTLCompileOptions *co = [MTLCompileOptions new];
    co.languageVersion = MTLLanguageVersion4_0;
    id<MTLLibrary> lib = [c.dev newLibraryWithSource:fixture_msl() options:co error:&err];
    if (!lib) { fprintf(stderr, "compile: %s\n", err.localizedDescription.UTF8String); return 3; }
    c.pso = [c.dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"wset_k"] error:&err];
    if (!c.pso) { fprintf(stderr, "pso: %s\n", err.localizedDescription.UTF8String); return 3; }
    // rows: A takes even candidates, B odd ones (disjoint; many share 32-row words of the global bitset)
    Tk t = {0};
    t.wantA = calloc(XN_RP_ROWS, 1);
    t.wantB = calloc(XN_RP_ROWS, 1);
    static uint32_t rowsA[NROWS], rowsB[NROWS];
    uint32_t na = 0, nb = 0;
    uint64_t x = 0x9e3779b97f4a7c15ull;
    while (na < NROWS || nb < NROWS) {
      x ^= x << 13; x ^= x >> 7; x ^= x << 17;
      uint32_t r = (uint32_t)(x >> 20) % XN_RP_ROWS;
      if (t.wantA[r] || t.wantB[r]) continue;
      if ((r & 1u) == 0 && na < NROWS) { rowsA[na++] = r; t.wantA[r] = 1; }
      else if ((r & 1u) == 1 && nb < NROWS) { rowsB[nb++] = r; t.wantB[r] = 1; }
    }
    t.cls = calloc(XN_RP_ROWS, 1);
    t.b2word = calloc(XN_RP_ROW_WORDS, 1);
    for (uint32_t k = 0; k < NROWS; k++) {
      t.cls[rowsA[k]] = C_A;
      t.cls[rowsB[k]] = k < HALF ? C_B1 : C_B2;
      if (k >= HALF) t.b2word[rowsB[k] >> 5] = 1;
    }
    for (uint32_t k = 0; k < HALF; k++) t.b1_shared += t.b2word[rowsB[k] >> 5];
    const MTLResourceOptions sh = MTLResourceStorageModeShared;
    t.slotA = [c.dev newBufferWithLength:XN_RP_SLOT_BYTES options:sh];
    t.slotB = [c.dev newBufferWithLength:XN_RP_SLOT_BYTES options:sh];
    c.global = [c.dev newBufferWithLength:XN_RP_ROW_WORDS * 4u options:sh];
    t.envA = [c.dev newBufferWithLength:112 options:sh];
    t.envB = [c.dev newBufferWithLength:112 options:sh];
    zero(t.envA); zero(t.envB);
    ((uint64_t *)t.envA.contents)[12] = t.slotA.gpuAddress;  // rawpages.c g_rp_slot: the ulong at byte 96
    ((uint64_t *)t.envB.contents)[12] = (neg ? t.slotA : t.slotB).gpuAddress;
    t.rA = [c.dev newBufferWithBytes:rowsA length:sizeof rowsA options:sh];
    t.rB = [c.dev newBufferWithBytes:rowsB length:sizeof rowsB options:sh];
    const uint32_t half = HALF;
    c.n = [c.dev newBufferWithBytes:&half length:4 options:sh];
    id<MTLResidencySet> rs = [c.dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
    if (!rs) { fprintf(stderr, "residency set: %s\n", err.localizedDescription.UTF8String); return 3; }
    for (id<MTLBuffer> b in @[ t.slotA, t.slotB, c.global, t.envA, t.envB, t.rA, t.rB, c.n ]) [rs addAllocation:b];
    [rs commit];
    [rs requestResidency];
    uint32_t *got = malloc(XN_RP_ROWS * 4);
    printf("A-WRITESET%s: %u rows per ticket, disjoint; %s\n", neg ? " --neg" : "", NROWS,
           neg ? "both tickets share ONE slot (the old global model)" : "each ticket its own slot");
    int ex1 = 0, ex2 = 0;
    g_rs = rs;
    const int p1 = arm_same_queue(&c, &t, neg, got, &ex1);
    const int p2 = arm_two_queues(&c, &t, neg, got, &ex2);
    if (neg) {
      const int caught = ex1 == 0 && ex2 == 0;
      printf("A-WRITESET --neg: %s\n", caught ? "caught (a shared slot gives inexact sets in both arms)" : "MISSED");
      return caught ? 1 : 0;
    }
    const int pass = p1 && p2 && !g_watchdog;
    printf("A-WRITESET: %s (arm 1 %s, arm 2 %s, watchdog %d)\n", pass ? "PASS" : "FAIL", p1 ? "pass" : "FAIL", p2 ? "pass" : "FAIL", g_watchdog);
    return pass ? 0 : 1;
  }
}
