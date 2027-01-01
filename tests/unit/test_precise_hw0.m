// What a live remap waits for on HW0 (memGpuSubmitEx): with precise_hw0, hw0_wait_ev == 0 or already signalled -> MEM_HW0_DRAIN_SKIP; still in flight
// -> MEM_HW0_DRAIN_WAIT, a waitForEvent before updateBufferMappings, m->turn untouched; precise_hw0 == 0 or no hw0_event -> MEM_HW0_DRAIN_FULL
// (m->turn); a fresh map -> MEM_HW0_DRAIN_NONE; memGpuReplayUnlanded after a failed queue; the counters in xnProfSnapshotFrame; and
// XnHw0ContigTracker (exec_hw_contig.h). CPU only, for the sanitizers.
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "xn_prof.h"
#include "../src/exec/exec_exit_drain.h"
#include "../src/exec/exec_hw_contig.h"

#if __has_feature(objc_arc)
#error "test_precise_hw0.m is built without ARC"
#endif

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, fmt, ...) do { \
  if (cond) { g_pass++; } \
  else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); } \
} while (0)

typedef enum { REC_MAP = 1, REC_UNMAP = 2, REC_SIGNAL = 3, REC_WAIT = 4 } RecKind;
typedef struct {
  RecKind kind;
  const void *event;
  uint64_t value;
} RecOp;

@interface MockPreciseQueue : NSObject {
@public
  BOOL banned;
  RecOp *ops;
  uint32_t nops, cap;
}
- (void)resetLog;
@end

@implementation MockPreciseQueue
- (void)dealloc {
  free(self->ops);
  [super dealloc];
}
- (void)resetLog {
  self->nops = 0;
}
- (void)pushOp:(RecOp)op {
  if (self->nops == self->cap) {
    uint32_t nc = self->cap ? self->cap * 2u : 128u;
    RecOp *more = (RecOp *)realloc(self->ops, (size_t)nc * sizeof *more);
    if (!more) abort();
    self->ops = more;
    self->cap = nc;
  }
  self->ops[self->nops++] = op;
}
- (void)updateBufferMappings:(id<MTLBuffer>)buffer
                        heap:(id<MTLHeap>)heap
                  operations:(const MTL4UpdateSparseBufferMappingOperation *)operations
                       count:(NSUInteger)count {
  (void)buffer; (void)heap;
  if (self->banned) return;
  const uint64_t flipLoc = (2ull << 30) / MEM_PAGE - 1u;
  for (NSUInteger i = 0; i < count; i++) {
    const MTL4UpdateSparseBufferMappingOperation *op = &operations[i];
    if (op->mode == MTLSparseTextureMappingModeMap && op->bufferRange.length == 1 && op->heapOffset == 2) continue;
    if (op->mode == MTLSparseTextureMappingModeMap && op->bufferRange.location == flipLoc && op->bufferRange.length == 1) continue;
    RecOp r = { op->mode == MTLSparseTextureMappingModeUnmap ? REC_UNMAP : REC_MAP, NULL, 0 };
    [self pushOp:r];
  }
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (self->banned) return;
  if ([event conformsToProtocol:@protocol(MTLSharedEvent)]) {
    id<MTLSharedEvent> sev = (id<MTLSharedEvent>)event;
    if (sev.signaledValue < value) sev.signaledValue = value;
  }
  RecOp r = { REC_SIGNAL, (const void *)event, value };
  [self pushOp:r];
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (self->banned) return;
  RecOp r = { REC_WAIT, (const void *)event, value };
  [self pushOp:r];
}
@end

static void note_wait_cb(void *ctx, uint64_t val) {
  _Atomic uint64_t *mx = (_Atomic uint64_t *)ctx;
  uint64_t cur = atomic_load_explicit(mx, memory_order_relaxed);
  while (val > cur && !atomic_compare_exchange_weak_explicit(mx, &cur, val, memory_order_release, memory_order_relaxed)) {}
}

// XnHw0ContigTracker: the newest HW0 ticket up to which all ended without a failure, whatever order they end in.
static void test_contig(void) {
  {
    XnHw0ContigTracker *tr = (XnHw0ContigTracker *)calloc(1, sizeof *tr);
    CHECK(tr != NULL, "alloc XnHw0ContigTracker");
    xnHw0ContigPush(tr, 10);
    xnHw0ContigPush(tr, 13);
    xnHw0ContigPush(tr, 17);
    xnHw0ContigPush(tr, 20);
    // Out-of-order SubmissionsIgnored failure on t=20 must not advance contig_ok.
    CHECK(xnHw0ContigComplete(tr, 20, 1) == 0, "neg: failed t=20 leaves contig_ok=0");
    // Out-of-order ok completion on t=17 must not advance past pending t=10/13.
    CHECK(xnHw0ContigComplete(tr, 17, 0) == 0, "neg: ooo ok t=17 leaves contig_ok=0");
    // In-order ok t=10 advances to 10; ok t=13 advances across 13 AND 17 -> 17, stopping before failed t=20.
    CHECK(xnHw0ContigComplete(tr, 10, 0) == 10, "ok t=10 advances contig_ok to 10");
    CHECK(xnHw0ContigComplete(tr, 13, 0) == 17, "ok t=13 advances contig_ok to 17, stops before failed t=20");
    // Even a newer ok t=25 cannot advance past failed t=20.
    xnHw0ContigPush(tr, 25);
    CHECK(xnHw0ContigComplete(tr, 25, 0) == 17, "neg: ok t=25 stays stuck at 17 behind failed t=20");
    // After the failed queue has been drained, a reset clears its failed slots without raising contig_ok.
    xnHw0ContigResetAfterRecovery(tr);
    CHECK(tr->contig_ok == 17, "recovery reset preserves conservative contig_ok=17");
    xnHw0ContigPush(tr, 30);
    CHECK(xnHw0ContigComplete(tr, 30, 0) == 30, "post-recovery ok t=30 advances contig_ok to 30");
    free(tr);
  }
}

int main(void) { @autoreleasepool {
  test_contig();

  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4] || !dev.supportsPlacementSparse) {
    fprintf(stderr, "SKIP Metal part: Metal 4 placement sparse unavailable\n");
    printf("test_precise_hw0: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
  }

  MemErr merr = MEM_OK;
  Mem *m = memCreate((void *)dev, &merr);
  CHECK(m != NULL && merr == MEM_OK, "memCreate err=%d", (int)merr);
  if (!m) return 1;

  uint64_t va = 0;
  CHECK(memReserve(m, 0, 8ull * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK, "memReserve");
  uint32_t p0 = 0;
  CHECK(memPages(m, 8, 1, &p0) == MEM_OK, "memPages(8)");

  MockPreciseQueue *q = [[MockPreciseQueue alloc] init];
  MockPreciseQueue *q_rec = [[MockPreciseQueue alloc] init];
  id<MTLSharedEvent> hw0Ev = [dev newSharedEvent];
  CHECK(hw0Ev != nil, "newSharedEvent hw0Ev");

  _Atomic uint64_t waitMax = 0;
  uint64_t tk = 0;
  int barrier = 0, dmode = -1;
  MemExitGate pk = {0};
  XnFrameProf fp;
  xnProfSnapshotFrame(&fp); // clear

  // 1. Ticket 1: fresh map (need_drain == 0) with precise_hw0=1 -> MEM_HW0_DRAIN_NONE
  uint32_t pg = p0 + 0;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t1 fresh map");
  MemSubmitHw0 cfg = { .precise_hw0 = 1, .hw0_event = (void *)hw0Ev, .hw0_wait_ev = 0,
                       .note_hw0_wait = note_wait_cb, .note_hw0_wait_ctx = &waitMax, .out_mode = &dmode };
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t1 submit");
  CHECK(barrier == 1 && dmode == MEM_HW0_DRAIN_NONE, "t1 fresh map dmode=%d (want NONE)", dmode);
  memGpuProgressPeek(m, &pk);
  id<MTLSharedEvent> mev = (id<MTLSharedEvent>)pk.event;
  id<MTLSharedEvent> mturn = (id<MTLSharedEvent>)pk.turn;
  CHECK(pk.turn_want == 0 && mturn.signaledValue == 0, "t1 turn untouched");
  memGpuWaitEdits(m, (void *)q, tk);   // as exec does in front of every ticket's buffer: else the next list waits for this one first
  memGpuEnded(m, tk, 0);

  // 2. Ticket 2: live remap with precise_hw0=1, hw0_wait_ev=0 -> MEM_HW0_DRAIN_SKIP
  [q resetLog];
  pg = p0 + 1;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t2 remap");
  cfg.hw0_wait_ev = 0;
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t2 submit");
  CHECK(dmode == MEM_HW0_DRAIN_SKIP, "t2 dmode=%d (want SKIP)", dmode);
  int saw_wait = 0, saw_turn = 0, saw_ev = 0;
  for (uint32_t i = 0; i < q->nops; i++) {
    if (q->ops[i].kind == REC_WAIT) saw_wait++;
    if (q->ops[i].event == (const void *)mturn) saw_turn++;
    if (q->ops[i].kind == REC_SIGNAL && q->ops[i].event == (const void *)mev && q->ops[i].value == tk) saw_ev++;
  }
  CHECK(saw_wait == 0 && saw_turn == 0 && saw_ev == 1, "t2 skip: waits=%d turn=%d ev=%d", saw_wait, saw_turn, saw_ev);
  memGpuProgressPeek(m, &pk);
  CHECK(pk.turn_want == 0, "t2 turnWaitMax stays 0");
  memGpuWaitEdits(m, (void *)q, tk);
  memGpuEnded(m, tk, 0);

  // 3. Ticket 3: live remap with precise_hw0=1, hw0_wait_ev=10 already signaled (hw0Ev=10) -> MEM_HW0_DRAIN_SKIP
  [q resetLog];
  hw0Ev.signaledValue = 10;
  pg = p0 + 2;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t3 remap");
  cfg.hw0_wait_ev = 10;
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t3 submit");
  CHECK(dmode == MEM_HW0_DRAIN_SKIP, "t3 already-signaled dmode=%d (want SKIP)", dmode);
  saw_wait = 0;
  for (uint32_t i = 0; i < q->nops; i++) if (q->ops[i].kind == REC_WAIT) saw_wait++;
  CHECK(saw_wait == 0 && atomic_load(&waitMax) == 0, "t3 zero waits emitted");
  memGpuEnded(m, tk, 0);

  // 4. Ticket 4: live remap with precise_hw0=1, hw0_wait_ev=25 > hw0Ev(10) -> MEM_HW0_DRAIN_WAIT
  [q resetLog];
  pg = p0 + 3;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t4 remap");
  cfg.hw0_wait_ev = 25;
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t4 submit");
  CHECK(dmode == MEM_HW0_DRAIN_WAIT, "t4 in-flight dmode=%d (want WAIT)", dmode);
  CHECK(atomic_load(&waitMax) == 25, "t4 note_hw0_wait recorded 25 (got %llu)", (unsigned long long)atomic_load(&waitMax));
  int wait_idx = -1, map_idx = -1; saw_turn = 0;
  for (uint32_t i = 0; i < q->nops; i++) {
    if (q->ops[i].kind == REC_WAIT && q->ops[i].event == (const void *)hw0Ev && q->ops[i].value == 25) wait_idx = (int)i;
    if (q->ops[i].kind == REC_MAP && map_idx < 0) map_idx = (int)i;
    if (q->ops[i].event == (const void *)mturn) saw_turn++;
  }
  CHECK(wait_idx >= 0 && map_idx > wait_idx && saw_turn == 0,
        "t4 precise wait(%d) strictly before map(%d), turn=%d", wait_idx, map_idx, saw_turn);
  memGpuProgressPeek(m, &pk);
  CHECK(pk.turn_want == 0, "t4 turnWaitMax still 0");
  memGpuEnded(m, tk, 0);

  // 5. Ticket 5: live remap with precise_hw0=0 (fallback) -> MEM_HW0_DRAIN_FULL
  [q resetLog];
  pg = p0 + 4;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t5 remap");
  cfg.precise_hw0 = 0;
  cfg.hw0_wait_ev = 0;
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t5 submit");
  CHECK(dmode == MEM_HW0_DRAIN_FULL, "t5 fallback dmode=%d (want FULL)", dmode);
  int turn_sig = 0, turn_wait = 0;
  for (uint32_t i = 0; i < q->nops; i++) {
    if (q->ops[i].kind == REC_SIGNAL && q->ops[i].event == (const void *)mturn && q->ops[i].value == tk) turn_sig++;
    if (q->ops[i].kind == REC_WAIT && q->ops[i].event == (const void *)mturn && q->ops[i].value == tk) turn_wait++;
  }
  CHECK(turn_sig == 1 && turn_wait == 1, "t5 full turn drain sig=%d wait=%d", turn_sig, turn_wait);
  memGpuProgressPeek(m, &pk);
  CHECK(pk.turn_want == tk, "t5 turnWaitMax=%llu want=%llu", (unsigned long long)pk.turn_want, (unsigned long long)tk);
  memGpuEnded(m, tk, 0);

  // 7. Ticket 7: defensive fallback when precise_hw0=1, hw0_wait_ev>0, hw0_event==NULL -> MEM_HW0_DRAIN_FULL
  [q resetLog];
  pg = p0 + 6;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t7 remap");
  MemSubmitHw0 cfg_null = { .precise_hw0 = 1, .hw0_event = NULL, .hw0_wait_ev = 25, .out_mode = &dmode };
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg_null) == MEM_OK, "t7 submit");
  CHECK(dmode == MEM_HW0_DRAIN_FULL, "t7 NULL hw0_event dmode=%d (want FULL)", dmode);
  memGpuEnded(m, tk, 0);

  // The counters over t1..t7: t1: fresh (0), t2: skip, t3: skip, t4: wait, t5: full, t7: full => edit=6, drain=2, skip=2, wait=1.
  xnProfSnapshotFrame(&fp);
  CHECK(fp.mem_edit_cnt == 6 && fp.mem_drain_cnt == 2 &&
        fp.mem_precise_hw0_skip == 2 && fp.mem_precise_hw0_wait == 1,
        "xnProf mem counters edit=%llu drain=%llu skip=%llu wait=%llu",
        (unsigned long long)fp.mem_edit_cnt, (unsigned long long)fp.mem_drain_cnt,
        (unsigned long long)fp.mem_precise_hw0_skip, (unsigned long long)fp.mem_precise_hw0_wait);

  // 8. A failed queue loses a narrowed live remap that did not raise m->turn: memGpuReplayUnlanded replays it on q_rec and brings m->event up,
  // leaving m->turn alone.
  q->banned = YES;
  [q resetLog];
  const uint64_t turn_before = mturn.signaledValue;
  pg = p0 + 7;
  CHECK(memGpuMap(m, va, &pg, 1, ++tk) == MEM_OK, "t8 banned narrowed remap");
  cfg.precise_hw0 = 1;
  cfg.hw0_wait_ev = 0;
  CHECK(memGpuSubmitEx(m, (void *)q, tk, &barrier, &cfg) == MEM_OK, "t8 submit on banned q");
  CHECK(dmode == MEM_HW0_DRAIN_SKIP, "t8 dmode=%d (want SKIP)", dmode);
  memGpuProgressPeek(m, &pk);
  CHECK(pk.last_event_ticket == tk && mev.signaledValue == tk - 1,
        "t8 unlanded: ev=%llu want=%llu", (unsigned long long)mev.signaledValue, (unsigned long long)tk);
  CHECK(pk.turn_want == turn_before, "t8 did not bump turn_want");

  const int rep = memGpuReplayUnlanded(m, (void *)q_rec);
  CHECK(rep == 1, "t8 replay replayed 1 narrowed edit (got %d)", rep);
  CHECK(mev.signaledValue == tk, "t8 replay caught up mem.event to %llu (got %llu)",
        (unsigned long long)tk, (unsigned long long)mev.signaledValue);
  CHECK(memGpuPageAt(m, va) == p0 + 7, "t8 CPU mapping intact");
  memGpuEnded(m, tk, 0);

  // Unmap cleanly before destroy.
  uint32_t none = MEM_NONE;
  CHECK(memGpuMap(m, va, &none, 1, ++tk) == MEM_OK, "cleanup unmap");
  CHECK(memGpuSubmitEx(m, (void *)q_rec, tk, &barrier, &cfg) == MEM_OK, "cleanup submit");
  memGpuEnded(m, tk, 0);

  [hw0Ev release];
  [q release];
  [q_rec release];
  memDestroy(m);

  printf("test_precise_hw0: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
} }
