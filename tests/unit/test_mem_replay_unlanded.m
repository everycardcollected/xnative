// Page edits that a failed queue never ran are kept in mem.m and run again on a new one (memGpuReplayUnlanded). CPU only, with a mock MTL4 queue, for
// the address and thread sanitizers. 1. A first zeroAt and a map edit lost on the failed queue: the zero-page maps, the map ops, the flip and the
// event signal come on the new queue. 2. Several tickets: those that ran are dropped, the others (a map, a remap with need_drain/turn, an unmap with
// dead+nil, a page memFree'd before the replay) run in their order, mem.turn and mem.event catch up, and the CPU's books
// (refs/queued/aliased/gpu/gpu_edits) are not changed twice. 3. Only mem.turn is behind: no edits run; a second replay does nothing. 4. The next
// memGpuSubmit drops what has run; exitGate blocks a replay (-1); NULL arguments return -1; memDestroy frees everything once.
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "../src/exec/exec_exit_drain.h"

#if __has_feature(objc_arc)
#error "test_mem_replay_unlanded.m is built without ARC"
#endif

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, fmt, ...) do { \
  if (cond) { g_pass++; } \
  else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); } \
} while (0)

typedef enum { REC_MAP = 1, REC_UNMAP = 2, REC_SIGNAL = 3, REC_WAIT = 4 } RecKind;
typedef struct {
  RecKind kind;
  const void *buffer;
  const void *heap;
  const void *event;
  uint64_t loc, len, heapOffset, value;
} RecOp;

@interface MockMtl4Queue : NSObject {
@public
  BOOL banned;
  id<MTLSharedEvent> dropSignalEvent; // if set, drop signalEvent only for this event
  RecOp *ops;
  uint32_t nops, cap;
  uint32_t dropped;
  uint32_t zeroPageOps;   // ops mapping tile index 2 (zero) into nowhere
  uint32_t nowhereFlips;  // ops mapping the last tile of 2 GiB nowhere buffer
}
- (void)resetLog;
@end

@implementation MockMtl4Queue
- (void)dealloc {
  free(self->ops);
  [super dealloc];
}
- (void)resetLog {
  self->nops = 0;
  self->dropped = 0;
  self->zeroPageOps = 0;
  self->nowhereFlips = 0;
}
- (void)pushOp:(RecOp)op {
  if (self->nops == self->cap) {
    uint32_t nc = self->cap ? self->cap * 2u : 256u;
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
  if (self->banned) {
    self->dropped += (uint32_t)count;
    return;
  }
  const uint64_t flipLoc = (2ull << 30) / MEM_PAGE - 1u;
  for (NSUInteger i = 0; i < count; i++) {
    const MTL4UpdateSparseBufferMappingOperation *op = &operations[i];
    if (op->mode == MTLSparseTextureMappingModeMap && op->bufferRange.length == 1 && op->heapOffset == 2) {
      self->zeroPageOps++;
      continue; // bulk NOWHERE zero-page init (16385 tiles): count rather than bloat log
    }
    if (op->mode == MTLSparseTextureMappingModeMap && op->bufferRange.location == flipLoc &&
        op->bufferRange.length == 1 && op->heapOffset <= 1) {
      self->nowhereFlips++;
    }
    RecOp r = {
      op->mode == MTLSparseTextureMappingModeUnmap ? REC_UNMAP : REC_MAP,
      (const void *)buffer,
      (const void *)heap,
      NULL,
      (uint64_t)op->bufferRange.location,
      (uint64_t)op->bufferRange.length,
      (uint64_t)op->heapOffset,
      0
    };
    [self pushOp:r];
  }
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (self->banned || (self->dropSignalEvent && event == self->dropSignalEvent)) {
    self->dropped++;
    return;
  }
  id<MTLSharedEvent> sev = (id<MTLSharedEvent>)event;
  if (sev && sev.signaledValue < value) sev.signaledValue = value;
  RecOp r = { REC_SIGNAL, NULL, NULL, (const void *)event, 0, 0, 0, value };
  [self pushOp:r];
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (self->banned) {
    self->dropped++;
    return;
  }
  RecOp r = { REC_WAIT, NULL, NULL, (const void *)event, 0, 0, 0, value };
  [self pushOp:r];
}
@end

typedef struct {
  Mem *m;
  uint32_t page;
  _Atomic int started;
  _Atomic int done;
  MemErr err;
} FreeWaiter;

static void *free_waiter_thread(void *arg) {
  FreeWaiter *fw = (FreeWaiter *)arg;
  atomic_store_explicit(&fw->started, 1, memory_order_release);
  fw->err = memFree(fw->m, fw->page, 1);
  atomic_store_explicit(&fw->done, 1, memory_order_release);
  return NULL;
}

typedef struct {
  id<MTLSharedEvent> wait_ev;
  uint64_t wait_val;
  id<MTLSharedEvent> sig_ev;
  uint64_t sig_val;
  _Atomic int started;
  _Atomic int done;
} PeerHwWaiter;

static void *peer_hw_waiter_thread(void *arg) {
  PeerHwWaiter *pw = (PeerHwWaiter *)arg;
  atomic_store_explicit(&pw->started, 1, memory_order_release);
  while (pw->wait_ev.signaledValue < pw->wait_val) usleep(1000);
  pw->sig_ev.signaledValue = pw->sig_val;
  atomic_store_explicit(&pw->done, 1, memory_order_release);
  return NULL;
}

// The place of q's first operation of this kind from `from` on; q->nops: there is none.
static uint32_t first_of(MockMtl4Queue *q, int kind, uint32_t from) {
  while (from < q->nops && (int)q->ops[from].kind != kind) from++;
  return from;
}

int main(void) { @autoreleasepool {
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4] || !dev.supportsPlacementSparse) {
    fprintf(stderr, "SKIP: Metal 4 placement sparse unavailable on this host\n");
    return 0;
  }

  MemErr merr = MEM_OK;
  Mem *m = memCreate((void *)dev, &merr);
  CHECK(m != NULL && merr == MEM_OK, "memCreate err=%d", (int)merr);
  if (!m) return 1;

  // Error handling on NULL args.
  CHECK(memGpuReplayUnlanded(NULL, NULL) < 0, "NULL mem & queue -> < 0");
  CHECK(memGpuReplayUnlanded(m, NULL) < 0, "NULL queue -> < 0");

  // Reserve 16 pages of guest VA and allocate 8 physical pages.
  uint64_t va = 0;
  CHECK(memReserve(m, 0, 16ull * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) == MEM_OK, "memReserve");
  uint32_t p0 = 0;
  CHECK(memPages(m, 8, 1, &p0) == MEM_OK, "memPages(8)");

  MockMtl4Queue *q0 = [[MockMtl4Queue alloc] init];
  MockMtl4Queue *q1 = [[MockMtl4Queue alloc] init];
  MockMtl4Queue *q2 = [[MockMtl4Queue alloc] init];
  MockMtl4Queue *q3 = [[MockMtl4Queue alloc] init];

  uint64_t ticket = 0;
  int barrier = 0;
  MemExitGate pk = {0};

  // Test 1: Ticket 1 (initial zeroAt + pure map) dropped on banned q0 -> replayed onto fresh q1
  q0->banned = YES;
  uint32_t map1[2] = { p0 + 0, p0 + 1 };
  CHECK(memGpuMap(m, va, map1, 2, ++ticket) == MEM_OK, "t1 memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q0, ticket, &barrier) == MEM_OK, "t1 memGpuSubmit");
  CHECK(barrier == 1 && q0->dropped > 0, "t1 submitted to banned q0 and dropped");

  memGpuProgressPeek(m, &pk);
  id<MTLSharedEvent> mev = (id<MTLSharedEvent>)pk.event;
  id<MTLSharedEvent> mturn = (id<MTLSharedEvent>)pk.turn;
  CHECK(mev != nil && mturn != nil, "mem events exist");
  CHECK(pk.last_event_ticket == 1 && mev.signaledValue == 0, "t1 unlanded (ev=%llu want=1)",
        (unsigned long long)mev.signaledValue);

  const MemCounts cnt_before_r1 = memCount(m);
  const int rep1 = memGpuReplayUnlanded(m, (void *)q1);
  CHECK(rep1 == 1, "t1 replayed 1 edit (got %d)", rep1);
  CHECK(q1->zeroPageOps == (1u << 30) / 65536u + 1u, "t1 replayed NOWHERE zero-page map (got %u)", q1->zeroPageOps);
  CHECK(q1->nowhereFlips == 1, "t1 replayed trailing nowhere flip (got %u)", q1->nowhereFlips);
  CHECK(mev.signaledValue == 1, "t1 replay signaled mem.event to 1 (got %llu)", (unsigned long long)mev.signaledValue);
  // Check at least one real window map op with non-nil heap + final signalEvent(mev, 1) after maps.
  int saw_map1 = 0, saw_sig1 = 0;
  for (uint32_t i = 0; i < q1->nops; i++) {
    if (q1->ops[i].kind == REC_MAP && q1->ops[i].heap != NULL && q1->ops[i].len == 2) saw_map1 = 1;
    if (q1->ops[i].kind == REC_SIGNAL && q1->ops[i].event == (const void *)mev && q1->ops[i].value == 1) {
      CHECK(saw_map1 == 1, "t1 signalEvent came strictly after map ops");
      saw_sig1 = 1;
    }
  }
  CHECK(saw_map1 && saw_sig1, "t1 map + signal observed on q1");
  // CPU books must not be double-mutated by replay.
  const MemCounts cnt_after_r1 = memCount(m);
  CHECK(cnt_after_r1.gpu_edits == cnt_before_r1.gpu_edits, "replay did not double-count gpu_edits");
  CHECK(memGpuPageAt(m, va) == p0 + 0 && memGpuPageAt(m, va + MEM_PAGE) == p0 + 1, "t1 CPU books intact");
  CHECK(memPageGpuMaps(m, p0 + 0) == 1 && memPageGpuMaps(m, p0 + 1) == 1, "t1 page refcounts intact");
  memGpuEnded(m, 1, 0);

  // 2: tickets 2 and 3 run on the healthy q1 (ticket 1 is dropped then); tickets 4..6 (map, remap with turn, unmap and memFree) are lost and replayed
  // as one list: each address once, with its last word (mem.m lastWords).
  uint32_t map2[1] = { p0 + 2 };
  CHECK(memGpuMap(m, va + 2 * MEM_PAGE, map2, 1, ++ticket) == MEM_OK, "t2 memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q1, ticket, &barrier) == MEM_OK, "t2 memGpuSubmit");
  memGpuEnded(m, 2, 0);

  uint32_t map3[1] = { p0 + 3 };
  CHECK(memGpuMap(m, va + 3 * MEM_PAGE, map3, 1, ++ticket) == MEM_OK, "t3 memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q1, ticket, &barrier) == MEM_OK, "t3 memGpuSubmit");
  memGpuEnded(m, 3, 0);
  CHECK(mev.signaledValue == 3, "t2..3 landed (ev=%llu)", (unsigned long long)mev.signaledValue);

  // q1 fails (SubmissionsIgnored): tickets 4, 5, 6 never run.
  q1->banned = YES;
  [q1 resetLog];

  // Ticket 4: pure map of p0+4, p0+5 at va+4..5 (unlanded).
  uint32_t map4[2] = { p0 + 4, p0 + 5 };
  CHECK(memGpuMap(m, va + 4 * MEM_PAGE, map4, 2, ++ticket) == MEM_OK, "t4 memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q1, ticket, &barrier) == MEM_OK, "t4 memGpuSubmit (banned)");

  // Ticket 5: remap va+4 from p0+4 -> p0+6 (triggers need_drain -> turnWaitMax=5, m->turn stays behind!).
  uint32_t map5[1] = { p0 + 6 };
  CHECK(memGpuMap(m, va + 4 * MEM_PAGE, map5, 1, ++ticket) == MEM_OK, "t5 remap memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q1, ticket, &barrier) == MEM_OK, "t5 memGpuSubmit (banned)");

  // Ticket 6: unmap va+5 (p0+5 -> MEM_NONE; triggers dead map + nil unmap + turnWaitMax=6).
  uint32_t unmap6[1] = { MEM_NONE };
  CHECK(memGpuMap(m, va + 5 * MEM_PAGE, unmap6, 1, ++ticket) == MEM_OK, "t6 unmap memGpuMap");
  CHECK(memGpuSubmit(m, (void *)q1, ticket, &barrier) == MEM_OK, "t6 memGpuSubmit (banned)");

  // Recovered tickets end with failed=0 before swap.
  memGpuEnded(m, 4, 0);
  memGpuEnded(m, 5, 0);
  memGpuEnded(m, 6, 0);

  // Another thread calls memFree(p0+5) before the replay: settle() must wait for m->event >= 6 (no page or extent that a lost edit names may be freed
  // before the replay) and go on when memGpuReplayUnlanded brings m->event to 6.
  FreeWaiter fw = { m, p0 + 5, 0, 0, MEM_BUSY };
  pthread_t fthr;
  CHECK(pthread_create(&fthr, NULL, free_waiter_thread, &fw) == 0, "spawn memFree waiter thread");
  while (!atomic_load_explicit(&fw.started, memory_order_acquire)) usleep(1000);
  usleep(20000); // give memFree time to enter settle() and park on m->event >= 6
  CHECK(atomic_load_explicit(&fw.done, memory_order_acquire) == 0,
        "memFree(p0+5) stays parked in settle() while edit t6 is unlanded");

  memGpuProgressPeek(m, &pk);
  CHECK(pk.last_event_ticket == 6 && mev.signaledValue == 3, "t4..6 unlanded: ev=%llu want=6",
        (unsigned long long)mev.signaledValue);
  CHECK(pk.turn_want == 6 && mturn.signaledValue < 6, "m->turn behind: cur=%llu want=6",
        (unsigned long long)mturn.signaledValue);

  const MemCounts cnt_before_r2 = memCount(m);
  const int rep2 = memGpuReplayUnlanded(m, (void *)q2);
  CHECK(rep2 == 3, "t4..6 replayed strictly 3 edits (tickets 1..3 pruned), got %d", rep2);
  CHECK(q2->zeroPageOps == 0, "zeroAt(1) <= landed(3): zero-page init NOT re-emitted (got %u)", q2->zeroPageOps);
  CHECK(q2->nowhereFlips == 1, "t4..6 replay emitted 1 trailing nowhere flip (got %u)", q2->nowhereFlips);
  CHECK(mev.signaledValue == 6, "t4..6 replay signaled mem.event -> 6 (got %llu)", (unsigned long long)mev.signaledValue);
  CHECK(mturn.signaledValue == 6, "t4..6 replay caught up mem.turn -> 6 (got %llu)", (unsigned long long)mturn.signaledValue);

  // m->event == 6: that memFree(p0+5) must go on and succeed.
  CHECK(pthread_join(fthr, NULL) == 0, "join memFree waiter thread after replay");
  CHECK(atomic_load_explicit(&fw.done, memory_order_acquire) == 1 && fw.err == MEM_OK,
        "memFree(p0+5) unblocked after replay and returned MEM_OK (err=%d)", (int)fw.err);

  // On q2: the map of t5 at va+4, one page long (so not the one of t4), and the unmap of t6 at va+5, in any order; nothing else for these two addresses,
  // because the GPU may carry out two changes of one address in one list the wrong way round. Then signalEvent(mturn, 6), then signalEvent(mev, 6).
  uint64_t off4 = 0, off5 = 0;
  const void *win4 = memGpuBuffer(m, va + 4 * MEM_PAGE, MEM_PAGE, &off4);
  const void *win5 = memGpuBuffer(m, va + 5 * MEM_PAGE, MEM_PAGE, &off5);
  CHECK(win4 != NULL && win5 != NULL, "memGpuBuffer returned window buffers");
  uint64_t va4_page = off4 / MEM_PAGE;
  uint64_t va5_page = off5 / MEM_PAGE;
  int idx_t5 = -1, idx_t6_unmap = -1, idx_sig_turn = -1, idx_sig_ev = -1, changes4 = 0, changes5 = 0;
  for (uint32_t i = 0; i < q2->nops; i++) {
    const RecOp *op = &q2->ops[i];
    if (op->kind == REC_MAP || op->kind == REC_UNMAP) {
      changes4 += op->buffer == win4 && op->loc <= va4_page && va4_page < op->loc + op->len;
      changes5 += op->buffer == win5 && op->loc <= va5_page && va5_page < op->loc + op->len;
    }
    if (op->kind == REC_MAP && op->buffer == win4 && op->heap != NULL && op->len == 1 && op->loc == va4_page) idx_t5 = (int)i;
    if (op->kind == REC_UNMAP && op->buffer == win5 && op->heap == NULL && op->len == 1 && op->loc == va5_page) idx_t6_unmap = (int)i;
    if (op->kind == REC_SIGNAL && op->event == (const void *)mturn && op->value == 6) idx_sig_turn = (int)i;
    if (op->kind == REC_SIGNAL && op->event == (const void *)mev && op->value == 6) idx_sig_ev = (int)i;
  }
  CHECK(idx_t5 >= 0 && idx_t6_unmap >= 0 && changes4 == 1 && changes5 == 1 && idx_sig_turn > idx_t5 && idx_sig_turn > idx_t6_unmap && idx_sig_ev > idx_sig_turn,
        "replay: each address once, then the signals: t5=%d t6_unmap=%d changes=%d,%d sig_turn=%d sig_ev=%d",
        idx_t5, idx_t6_unmap, changes4, changes5, idx_sig_turn, idx_sig_ev);

  const MemCounts cnt_after_r2 = memCount(m);
  CHECK(cnt_after_r2.gpu_edits == cnt_before_r2.gpu_edits, "t4..6 replay did not double-count gpu_edits");
  CHECK(memGpuPageAt(m, va + 4 * MEM_PAGE) == p0 + 6, "va+4 maps p0+6");
  CHECK(memGpuPageAt(m, va + 5 * MEM_PAGE) == MEM_NONE, "va+5 unmapped");
  CHECK(memPageGpuMaps(m, p0 + 4) == 0 && memPageGpuMaps(m, p0 + 6) == 1, "refcounts intact after replay");

  // Test 3: Idempotent replay + turn-only catchup
  [q2 resetLog];
  CHECK(memGpuReplayUnlanded(m, (void *)q2) == 0 && q2->nops == 0, "idempotent replay after landing emits 0 ops");

  // Simulate event landed at ticket 7, but m->turn signal dropped at 7.
  q3->dropSignalEvent = mturn;
  uint32_t remap7[1] = { p0 + 7 };
  CHECK(memGpuMap(m, va + 4 * MEM_PAGE, remap7, 1, ++ticket) == MEM_OK, "t7 remap");
  CHECK(memGpuSubmit(m, (void *)q3, ticket, &barrier) == MEM_OK, "t7 submit (drops turn only)");
  memGpuEnded(m, 7, 0);
  CHECK(mev.signaledValue == 7 && mturn.signaledValue == 6, "t7: event landed(7) while turn behind(6)");

  [q2 resetLog];
  const int rep3 = memGpuReplayUnlanded(m, (void *)q2);
  CHECK(rep3 == 0, "turn-only catchup replays 0 edits (got %d)", rep3);
  CHECK(mturn.signaledValue == 7, "turn-only catchup advanced m->turn -> 7 (got %llu)", (unsigned long long)mturn.signaledValue);
  CHECK(q2->nops == 1 && q2->ops[0].kind == REC_SIGNAL && q2->ops[0].event == (const void *)mturn && q2->ops[0].value == 7,
        "turn-only catchup emitted solely signalEvent(mturn, 7)");

  // Test 4: Unmap all, prune on submit, verify exitGate refuses replay, clean memDestroy
  uint32_t clear5[5] = { MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE, MEM_NONE };
  CHECK(memGpuMap(m, va, clear5, 5, ++ticket) == MEM_OK, "t8 unmap all");
  CHECK(memGpuSubmit(m, (void *)q2, ticket, &barrier) == MEM_OK, "t8 submit (prunes landed & unmaps)");
  memGpuEnded(m, 8, 0);
  CHECK(mev.signaledValue == 8 && mturn.signaledValue == 8, "t8 landed cleanly");

  // 5: an hw1 ticket waits for mem.event >= 9 behind the lost edit t9 of hw0. The replay must have no REC_WAIT before it signals mem.event -> 9, so
  // that hw1 goes on and peerEv reaches 1.
  {
    q0->banned = YES;
    [q0 resetLog];
    uint32_t map9[1] = { p0 + 0 };
    CHECK(memGpuMap(m, va, map9, 1, ++ticket) == MEM_OK, "t9 memGpuMap");
    CHECK(memGpuSubmit(m, (void *)q0, ticket, &barrier) == MEM_OK, "t9 submit to banned q0");
    memGpuEnded(m, 9, 0);
    CHECK(mev.signaledValue == 8, "t9 unlanded (ev=%llu want=9)", (unsigned long long)mev.signaledValue);

    id<MTLSharedEvent> peerEv = [dev newSharedEvent];
    CHECK(peerEv != nil, "create peer hw1 event");
    // Simulate hw1 recording memGpuWaitEdits(m, hw1, 9) -> waiting on mev >= 9 before signaling peerEv = 1.
    MockMtl4Queue *q_peer = [[MockMtl4Queue alloc] init];
    memGpuWaitEdits(m, (void *)q_peer, ticket);
    CHECK(q_peer->nops == 1 && q_peer->ops[0].kind == REC_WAIT &&
          q_peer->ops[0].event == (const void *)mev && q_peer->ops[0].value == 9,
          "peer hw1 encoded waitForEvent(mem.event, 9)");

    PeerHwWaiter pw = { mev, 9, peerEv, 1, 0, 0 };
    pthread_t pthr;
    CHECK(pthread_create(&pthr, NULL, peer_hw_waiter_thread, &pw) == 0, "spawn peer hw1 waiter");
    while (!atomic_load_explicit(&pw.started, memory_order_acquire)) usleep(1000);
    usleep(10000);
    CHECK(atomic_load_explicit(&pw.done, memory_order_acquire) == 0 && peerEv.signaledValue == 0,
          "peer hw1 blocked waiting on unlanded mem.event >= 9");

    // Replay on fresh replacement queue nq (no peer waits before mem.event signal!).
    MockMtl4Queue *nq = [[MockMtl4Queue alloc] init];
    const int rep9 = memGpuReplayUnlanded(m, (void *)nq);
    CHECK(rep9 == 1, "t9 replayed 1 edit (got %d)", rep9);
    int n_waits_on_nq = 0;
    for (uint32_t i = 0; i < nq->nops; i++) {
      if (nq->ops[i].kind == REC_WAIT) n_waits_on_nq++;
    }
    CHECK(n_waits_on_nq == 0, "replay emitted 0 peer waits before mem.event signal (got %d)", n_waits_on_nq);
    CHECK(mev.signaledValue == 9, "t9 replay signaled mem.event -> 9 (got %llu)", (unsigned long long)mev.signaledValue);

    // Peer hw1 must unblock promptly (no circular deadlock!).
    CHECK(pthread_join(pthr, NULL) == 0, "join peer hw1 waiter without deadlock");
    CHECK(atomic_load_explicit(&pw.done, memory_order_acquire) == 1 && peerEv.signaledValue == 1,
          "peer hw1 unblocked and signaled peerEv -> 1");

    // Unmap va[0] cleanly before exitGate test.
    uint32_t unmap10[1] = { MEM_NONE };
    CHECK(memGpuMap(m, va, unmap10, 1, ++ticket) == MEM_OK, "t10 unmap va[0]");
    CHECK(memGpuSubmit(m, (void *)nq, ticket, &barrier) == MEM_OK, "t10 submit");
    memGpuEnded(m, 10, 0);
    CHECK(mev.signaledValue == 10 && mturn.signaledValue == 10, "t10 landed cleanly");

    // 6: memGpuRangeHasSharedLinear and memGpuPhysRangeHasSharedLinear: 0 for pages without memory and for ordinary pages with several addresses, 1
    // for pinned ones until their lease ends.
    CHECK(memGpuRangeHasSharedLinear(m, va, MEM_PAGE) == 0, "unmapped page: HasSharedLinear == 0");
    CHECK(memGpuRangeAliased(m, va, MEM_PAGE) == 1, "unmapped page: RangeAliased == 1");
    // Map p0+0 at TWO VAs (multi-VA non-SL alias: refs == 2).
    uint32_t mva[2] = { p0 + 0, p0 + 0 };
    CHECK(memMap(m, va, mva, 2, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "t11 cpu map multi-VA");
    CHECK(memGpuMap(m, va, mva, 2, ++ticket) == MEM_OK, "t11 gpu map multi-VA");
    CHECK(memGpuSubmit(m, (void *)nq, ticket, &barrier) == MEM_OK, "t11 submit");
    memGpuEnded(m, ticket, 0);
    CHECK(memGpuRangeAliased(m, va, 2 * MEM_PAGE) == 1, "multi-VA non-SL: RangeAliased == 1");
    CHECK(memGpuRangeHasSharedLinear(m, va, 2 * MEM_PAGE) == 0, "multi-VA non-SL: HasSharedLinear == 0");
    CHECK(memGpuPhysRangeHasSharedLinear(m, p0 + 0, p0 + 0) == 0, "multi-VA non-SL: PhysRangeHasSharedLinear == 0");

    // Map p0+1 uniquely at va+2*MEM_PAGE and acquire a SharedLinear lease on it.
    uint32_t sl_pg[1] = { p0 + 1 };
    CHECK(memMap(m, va + 2 * MEM_PAGE, sl_pg, 1, MEM_R | MEM_W | MEM_GPU_RW) == MEM_OK, "t12 cpu map SL page");
    CHECK(memGpuMap(m, va + 2 * MEM_PAGE, sl_pg, 1, ++ticket) == MEM_OK, "t12 gpu map SL page");
    CHECK(memGpuSubmit(m, (void *)nq, ticket, &barrier) == MEM_OK, "t12 submit");
    memGpuEnded(m, ticket, 0);
    MemLinearBinding lb = {0};
    uint32_t lreason = 0;
    CHECK(memAcquireLinearBinding(m, va + 2 * MEM_PAGE, MEM_PAGE, &lb, &lreason) == 1 && lreason == MEM_LIN_OK,
          "acquire SL lease (reason=%u)", lreason);
    CHECK(memGpuRangeHasSharedLinear(m, va + 2 * MEM_PAGE, MEM_PAGE) == 1, "SL-pinned page: HasSharedLinear == 1");
    CHECK(memGpuRangeHasSharedLinear(m, va, 3 * MEM_PAGE) == 1, "range containing SL page: HasSharedLinear == 1");
    CHECK(memGpuPhysRangeHasSharedLinear(m, p0 + 1, p0 + 1) == 1, "SL-pinned page: PhysRangeHasSharedLinear == 1");
    CHECK(memGpuRangeAliased(m, va + 2 * MEM_PAGE, MEM_PAGE) == 1, "SL-pinned page: RangeAliased == 1");
    // Unpinned multi-VA range excluding SL page still reports 0 for HasSharedLinear.
    CHECK(memGpuRangeHasSharedLinear(m, va, 2 * MEM_PAGE) == 0, "disjoint multi-VA range: HasSharedLinear == 0");
    // Release and retire SL lease -> HasSharedLinear returns to 0.
    memReleaseLinearBindingAfter(m, &lb, ticket);
    // Cleanly unmap va[0..2] on next ticket so frontier advances past `lb`'s done ticket and retires the lease.
    uint32_t unmap3[3] = { MEM_NONE, MEM_NONE, MEM_NONE };
    CHECK(memGpuMap(m, va, unmap3, 3, ++ticket) == MEM_OK, "t13 gpu unmap");
    CHECK(memGpuSubmit(m, (void *)nq, ticket, &barrier) == MEM_OK, "t13 submit");
    memGpuEnded(m, ticket, 0);
    CHECK(memGpuRangeHasSharedLinear(m, va + 2 * MEM_PAGE, MEM_PAGE) == 0, "after SL retire: HasSharedLinear == 0");
    CHECK(memGpuPhysRangeHasSharedLinear(m, p0 + 1, p0 + 1) == 0, "after SL retire: PhysRangeHasSharedLinear == 0");
    CHECK(memMap(m, va, unmap3, 3, 0) == MEM_OK, "t13 cpu unmap");

    [q_peer release];
    [nq release];
    [peerEv release];
  }

  // 7: two lists that get lost with their queue, one takes a page away and the next brings another to the same address: on the new queue they are one list, and the address changes once.
  {
    MockMtl4Queue *q = [[MockMtl4Queue alloc] init], *after = [[MockMtl4Queue alloc] init];
    const uint64_t at = va + 8 * MEM_PAGE;
    const uint32_t a = p0 + 2, b = p0 + 3, none = MEM_NONE;
    CHECK(memGpuMap(m, at, &a, 1, ++ticket) == MEM_OK && memGpuSubmit(m, (void *)q, ticket, &barrier) == MEM_OK, "t7: a page");
    memGpuEnded(m, ticket, 0);
    q->banned = YES;
    const uint64_t gone = ++ticket;
    CHECK(memGpuMap(m, at, &none, 1, gone) == MEM_OK && memGpuSubmit(m, (void *)q, gone, &barrier) == MEM_OK, "t7: away");
    CHECK(memGpuMap(m, at, &b, 1, ++ticket) == MEM_OK && memGpuSubmit(m, (void *)q, ticket, &barrier) == MEM_OK, "t7: another");
    memGpuEnded(m, gone, 0);
    CHECK(memGpuReplayUnlanded(m, (void *)after) == 2, "t7: both lists again");
    CHECK(first_of(after, REC_UNMAP, 0) == after->nops && first_of(after, REC_MAP, 0) < after->nops, "t7: only the page that is there in the end");
    memGpuEnded(m, ticket, 0);
    CHECK(memGpuMap(m, at, &none, 1, ++ticket) == MEM_OK && memGpuSubmit(m, (void *)after, ticket, &barrier) == MEM_OK, "t7: all away");
    memGpuEnded(m, ticket, 0);
    [q release];
    [after release];
  }

  // Verify exitGate causes memGpuReplayUnlanded to refuse cleanly (-1).
  MemExitGate eg = {0};
  memGpuExitGate(m, &eg, 100000000ull);
  CHECK(memGpuReplayUnlanded(m, (void *)q2) < 0, "exitGate refuses memGpuReplayUnlanded");

  // Free remaining physical pages and release VA, then memDestroy (ASan verifies 0 leaks / 0 UAF).
  CHECK(memFree(m, p0 + 0, 5) == MEM_OK, "memFree(p0..p0+4)");
  CHECK(memFree(m, p0 + 6, 2) == MEM_OK, "memFree(p0+6..p0+7)");
  CHECK(memRelease(m, va, 16ull * MEM_PAGE) == MEM_OK, "memRelease");
  memDestroy(m);

  [q0 release];
  [q1 release];
  [q2 release];
  [q3 release];

  printf("test_mem_replay_unlanded: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
} }
