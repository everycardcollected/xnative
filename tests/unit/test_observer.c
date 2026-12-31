// The interface for observers of the executor (`include/xn_observer.h`) and its hub (`src/exec/xn_observer_hub.h`, `src/exec/xn_observer.c`,
// `execObserverHub` in `exec.c`), CPU only, also for the sanitizers.
#include "xn_observer.h"
#include "xn_observer_hub.h"
#include "xn_plan_digest.h"
#include "xn_pass_prof_obs.h"
#include "exec_dev.h"
#include "mem.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Minimal deterministic CPU stubs for real exec.c ownership test
struct Mem { uint8_t page_buf[64]; };
static Mem g_stub_mem;
const void *memPagePin(Mem *m, uint32_t page) { (void)page; return m->page_buf; }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  (void)m; (void)va; (void)pages; (void)n; (void)before; return MEM_OK;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return 0u; }
int memZeroClean(Mem *m) { (void)m; return 1; }
MemErr memGpuSubmit(Mem *m, void *q, uint64_t ticket, int *barrier) {
  (void)m; (void)q; (void)ticket; if (barrier) *barrier = 0; return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *q, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)hw0; return memGpuSubmit(m, q, ticket, barrier);
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }
const char *memText(MemErr e) { (void)e; return "ok"; }

static void stub_begin(void *s, uint32_t hw, uint64_t t, int b, const uint64_t *w) {
  (void)s; (void)hw; (void)t; (void)b; (void)w;
}
static void stub_ops(void *s, const ExecStream *st, const ExecEncoder *enc, uint32_t f, uint32_t to, uint32_t q, uint32_t sub, uint64_t a) {
  (void)s; (void)st; (void)enc; (void)f; (void)to; (void)q; (void)sub; (void)a;
}
static void stub_commit(void *s) { (void)s; }
static void stub_drop(void *s, ExecObject *o) { (void)s; (void)o; }
static void stub_row(void *s, uint32_t r) { (void)s; (void)r; }
static void stub_faults(void *s) { (void)s; }
static void stub_destroy(void *s) { (void)s; }

// Test 1: Frozen ABI layouts & strided xnObsPassTimeAt()
typedef struct {
  XnObsPassTime base;
  uint64_t future_v2_field;
} ExtendedPassTime48;

static void test_abi_layouts_and_strided_pass_times(void) {
  assert(sizeof(XnObsTicketBegin) == 56u);
  assert(sizeof(XnObsPassBegin)   == 96u);
  assert(sizeof(XnObsPassEnd)     == 184u);
  assert(sizeof(XnObsTicketEnd)   == 80u);
  assert(sizeof(XnObsPassTime)    == 40u);
  assert(sizeof(XnObsTicketDone)  == 112u);
  assert(sizeof(XnObserver)       == 72u);
  assert(XN_OBSERVER_V1_SIZE      == 72u);
  assert(XN_OBS_PASS_TIME_V1_SIZE == 40u);
  assert(sizeof(ExtendedPassTime48) == 48u);

  // Valid 40-byte stride
  XnObsPassTime arr40[2];
  memset(arr40, 0, sizeof arr40);
  arr40[0] = (XnObsPassTime){ .struct_size = sizeof(XnObsPassTime), .pass_index = 0u, .flags = XN_OBS_TIME_VALID, .start_s = 1.25, .end_s = 1.50, .gpu_ns = 250000000ull };
  arr40[1] = (XnObsPassTime){ .struct_size = sizeof(XnObsPassTime), .pass_index = 1u, .flags = XN_OBS_TIME_DROPPED, .start_s = 0.0, .end_s = 0.0, .gpu_ns = UINT64_MAX };
  XnObsTicketDone d;
  memset(&d, 0, sizeof d);
  d.struct_size = sizeof d;
  d.pass_times = arr40;
  d.npass_times = 2u;
  d.pass_time_stride = sizeof(XnObsPassTime);
  const XnObsPassTime *p0 = xnObsPassTimeAt(&d, 0u);
  const XnObsPassTime *p1 = xnObsPassTimeAt(&d, 1u);
  assert(p0 && p0->pass_index == 0u && p0->gpu_ns == 250000000ull);
  assert(p1 && p1->pass_index == 1u && (p1->flags & XN_OBS_TIME_DROPPED) && p1->gpu_ns == UINT64_MAX);
  assert(xnObsPassTimeAt(&d, 2u) == NULL);

  // Valid extended 48-byte stride (forward-compatible v2 producer read by v1 consumer)
  ExtendedPassTime48 arr48[2];
  memset(arr48, 0, sizeof arr48);
  arr48[0].base = arr40[0]; arr48[0].base.struct_size = sizeof(ExtendedPassTime48); arr48[0].future_v2_field = 0x1111u;
  arr48[1].base = arr40[1]; arr48[1].base.struct_size = sizeof(ExtendedPassTime48); arr48[1].base.pass_index = 7u; arr48[1].future_v2_field = 0x2222u;
  d.pass_times = arr48;
  d.npass_times = 2u;
  d.pass_time_stride = sizeof(ExtendedPassTime48);
  const XnObsPassTime *q0 = xnObsPassTimeAt(&d, 0u);
  const XnObsPassTime *q1 = xnObsPassTimeAt(&d, 1u);
  assert(q0 && q0->pass_index == 0u && q0->struct_size == 48u);
  assert(q1 && q1->pass_index == 7u && q1->struct_size == 48u);

  // Malformed cases must return NULL
  d.pass_time_stride = 44u; // non-8-byte-aligned stride
  assert(xnObsPassTimeAt(&d, 0u) == NULL);
  d.pass_time_stride = 32u; // < XN_OBS_PASS_TIME_V1_SIZE
  assert(xnObsPassTimeAt(&d, 0u) == NULL);
  d.pass_time_stride = 40u; // struct_size (48) > stride (40)
  assert(xnObsPassTimeAt(&d, 0u) == NULL);
  d.pass_time_stride = 48u;
  d.pass_times = (const uint8_t *)arr48 + 4u; // misaligned base pointer
  assert(xnObsPassTimeAt(&d, 0u) == NULL);
  d.pass_times = NULL; d.npass_times = 0u; d.pass_time_stride = 0u;
  assert(xnObsPassTimeAt(&d, 0u) == NULL);
  assert(xnObsPassTimeAt(NULL, 0u) == NULL);
  printf("PASS test_abi_layouts_and_strided_pass_times\n");
}

// Test 2: Registration validation, size negotiation, hints, full-hub rejects, 56-bit stale gen
typedef struct {
  XnObserver base;
  uint64_t future_tail;
} ExtendedObserver;

static void test_add_remove_validation_and_hints(void) {
  XnObserverHub *h = xnObserverHubCreate();
  assert(h != NULL);
  assert(xnObserverHubActive(h) == 0u);

  int err = 0;
  XnObserver bad;
  memset(&bad, 0, sizeof bad);
  // Missing size/abi/name
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);
  bad.struct_size = XN_OBSERVER_V1_SIZE - 8u;
  bad.abi_version = XN_OBSERVER_ABI_VERSION;
  bad.name = "short";
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);

  // Bad ABI version
  bad.struct_size = sizeof(XnObserver);
  bad.abi_version = 2u;
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);
  bad.abi_version = XN_OBSERVER_ABI_VERSION;

  // Non-zero reserved flags
  bad.flags = 1u;
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);
  bad.flags = 0u;

  // Unknown capability bit
  bad.caps = (1u << 7);
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);
  bad.caps = XN_OBS_CAP_PASSIVE;

  // Empty name
  bad.name = "";
  assert(xnObserverHubAdd(h, &bad, &err) == 0u && err == -EINVAL);

  // Larger future observer with NON-ZERO unknown tail -> rejected -EINVAL
  ExtendedObserver ext;
  memset(&ext, 0, sizeof ext);
  ext.base.struct_size = sizeof(ExtendedObserver);
  ext.base.abi_version = XN_OBSERVER_ABI_VERSION;
  ext.base.name = "ext_nz";
  ext.future_tail = 0x1u;
  assert(xnObserverHubAdd(h, &ext.base, &err) == 0u && err == -EINVAL);

  // Larger future observer with zero unknown tail -> accepted.
  ext.future_tail = 0u;
  ext.base.name = "ext_ok";
  XnObserverId id_ext = xnObserverHubAdd(h, &ext.base, &err);
  assert(id_ext != 0u && err == 0);
  // Pure PASSIVE==0 registration must still raise Active > 0.
  assert(xnObserverHubActive(h) == 1u);

  // Duplicate active name -> -EEXIST
  assert(xnObserverHubAdd(h, &ext.base, &err) == 0u && err == -EEXIST);

  // Add TIMESTAMPS observer -> Active == 2
  XnObserver ts_obs;
  memset(&ts_obs, 0, sizeof ts_obs);
  ts_obs.struct_size = XN_OBSERVER_V1_SIZE;
  ts_obs.abi_version = XN_OBSERVER_ABI_VERSION;
  ts_obs.caps = XN_OBS_CAP_TIMESTAMPS;
  ts_obs.name = "ts_obs";
  XnObserverId id_ts = xnObserverHubAdd(h, &ts_obs, &err);
  assert(id_ts != 0u && err == 0);
  assert(xnObserverHubActive(h) == 2u);

  // Fill remaining slots up to XN_OBSERVER_MAX, then verify -ENOSPC.
  XnObserverId fill_ids[XN_OBSERVER_MAX];
  uint32_t nfill = 0u;
  char nbuf[32];
  for (uint32_t i = 2u; i < XN_OBSERVER_MAX; i++) {
    snprintf(nbuf, sizeof nbuf, "obs_%u", i);
    ts_obs.name = nbuf;
    ts_obs.caps = XN_OBS_CAP_PASSIVE;
    fill_ids[nfill] = xnObserverHubAdd(h, &ts_obs, &err);
    assert(fill_ids[nfill] != 0u && err == 0);
    nfill++;
  }
  assert(xnObserverHubActive(h) == XN_OBSERVER_MAX);
  ts_obs.name = "overflow_17";
  assert(xnObserverHubAdd(h, &ts_obs, &err) == 0u && err == -ENOSPC);

  // Remove id_ext, verify stale ID returns -ENOENT even after slot is reused with a fresh generation.
  assert(xnObserverHubRemove(h, id_ext) == 0);
  assert(xnObserverHubRemove(h, id_ext) == -ENOENT);
  ts_obs.name = "reused_slot";
  XnObserverId id_reuse = xnObserverHubAdd(h, &ts_obs, &err);
  assert(id_reuse != 0u && id_reuse != id_ext && (id_reuse & 0xFFu) == (id_ext & 0xFFu));
  assert(xnObserverHubRemove(h, id_ext) == -ENOENT); // stale gen rejected.
  assert(xnObserverHubRemove(h, 0u) == -EINVAL);
  assert(xnObserverHubRemove(NULL, id_reuse) == -EINVAL);

  assert(xnObserverHubRemove(h, id_ts) == 0);
  assert(xnObserverHubRemove(h, id_reuse) == 0);
  for (uint32_t i = 0u; i < nfill; i++) assert(xnObserverHubRemove(h, fill_ids[i]) == 0);
  assert(xnObserverHubActive(h) == 0u);
  xnObserverHubDestroy(h);
  printf("PASS test_add_remove_validation_and_hints\n");
}

// Test 3: Per-ticket admission snapshot, Abort FAILED|ABORTED guarantee, & TLS -EDEADLK
typedef struct {
  Exec *exec;
  XnObserverHub *hub;
  XnObserverId self_id;
  XnObserverId peer_id;
  int try_remove_self;
  int try_remove_peer;
  int remove_rc;
  _Atomic uint32_t begins, pass_begins, pass_ends, ends, completes, aborts;
  _Atomic uint32_t last_caps, last_done_flags, last_fault_op;
} RecObs;

static void rec_tb(void *c, const XnObsTicketBegin *b) {
  RecObs *r = (RecObs *)c;
  atomic_fetch_add(&r->begins, 1u);
  atomic_store(&r->last_caps, b->active_caps);
  if (r->try_remove_self) r->remove_rc = xnObserverHubRemove(r->hub, r->self_id);
  if (r->try_remove_peer) r->remove_rc = xnObserverHubRemove(r->hub, r->peer_id);
}
static void rec_pb(void *c, const XnObsPassBegin *p) { (void)p; atomic_fetch_add(&((RecObs *)c)->pass_begins, 1u); }
static void rec_pe(void *c, const XnObsPassEnd *p)   { (void)p; atomic_fetch_add(&((RecObs *)c)->pass_ends, 1u); }
static void rec_te(void *c, const XnObsTicketEnd *e) { (void)e; atomic_fetch_add(&((RecObs *)c)->ends, 1u); }
static void rec_tc(void *c, const XnObsTicketDone *d) {
  RecObs *r = (RecObs *)c;
  atomic_fetch_add(&r->completes, 1u);
  atomic_store(&r->last_done_flags, d->flags);
  atomic_store(&r->last_fault_op, d->fault_op);
  if ((d->flags & (XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED)) == (XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED)) {
    atomic_fetch_add(&r->aborts, 1u);
  }
}

static XnObserver make_rec_obs(const char *name, uint32_t caps, RecObs *ctx) {
  XnObserver o;
  memset(&o, 0, sizeof o);
  o.struct_size = sizeof o;
  o.abi_version = XN_OBSERVER_ABI_VERSION;
  o.caps = caps;
  o.name = name;
  o.ctx = ctx;
  o.ticket_begin = rec_tb;
  o.pass_begin = rec_pb;
  o.pass_end = rec_pe;
  o.ticket_end = rec_te;
  o.ticket_completed = rec_tc;
  return o;
}

static void test_ticket_snapshot_abort_and_deadlock_guard(void) {
  XnObserverHub *h = xnObserverHubCreate();
  RecObs rA = { .hub = h }, rB = { .hub = h };
  int err = 0;
  XnObserver oA = make_rec_obs("obsA", XN_OBS_CAP_PASSIVE, &rA);
  rA.self_id = xnObserverHubAdd(h, &oA, &err);
  assert(rA.self_id != 0u);

  // Ticket 1: admitted with only obsA (caps==0). Add obsB (TIMESTAMPS) MID-TICKET -> obsB must not get unpaired pass/end/complete.
  XnObsTicketBegin tb = { .struct_size = sizeof tb, .ticket = 1u, .frame_3d = 10u, .hw_queue = 0u };
  XnObsTicketToken tok;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  assert(tb.active_caps == 0u && tok.active_caps == 0u);

  XnObserver oB = make_rec_obs("obsB", XN_OBS_CAP_TIMESTAMPS, &rB);
  rB.self_id = xnObserverHubAdd(h, &oB, &err);
  assert(rB.self_id != 0u);
  rA.peer_id = rB.self_id;

  XnObsPassBegin pb = { .struct_size = sizeof pb, .ticket = 1u, .pass_index = 0u, .kind = XN_OBS_PASS_KIND_COMPUTE };
  XnObsPassEnd   pe = { .struct_size = sizeof pe, .ticket = 1u, .pass_index = 0u, .kind = XN_OBS_PASS_KIND_COMPUTE };
  XnObsTicketEnd te = { .struct_size = sizeof te, .ticket = 1u, .npasses = 1u, .flags = XN_OBS_TICKET_HAS_PLAN_HASH, .plan_hash_version = 1u, .plan_hash = 0x1234ull };
  XnObsTicketDone td = { .struct_size = sizeof td, .ticket = 1u, .npasses = 1u, .fault_op = UINT32_MAX };
  xnObserverHubPassBegin(h, &tok, &pb);
  xnObserverHubPassEnd(h, &tok, &pe);
  xnObserverHubTicketEnd(h, &tok, &te);
  // NULL completion payload must preserve *tok without dropping terminal delivery.
  xnObserverHubTicketComplete(h, &tok, NULL);
  assert(tok.slot_mask != 0ull && atomic_load(&rA.completes) == 0u);
  xnObserverHubTicketComplete(h, &tok, &td);
  assert(tok.slot_mask == 0ull); // zeroed after Complete
  assert(atomic_load(&rA.begins) == 1u && atomic_load(&rA.pass_begins) == 1u && atomic_load(&rA.pass_ends) == 1u && atomic_load(&rA.ends) == 1u && atomic_load(&rA.completes) == 1u);
  assert(atomic_load(&rB.begins) == 0u && atomic_load(&rB.pass_begins) == 0u && atomic_load(&rB.pass_ends) == 0u && atomic_load(&rB.ends) == 0u && atomic_load(&rB.completes) == 0u);

  // Ticket 2: open ticket and pass_begin, then TicketAbort -> A and B both get a FAILED|ABORTED ticket_completed; a second Abort does nothing.
  tb.ticket = 2u;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  assert(tb.active_caps == XN_OBS_CAP_TIMESTAMPS);
  xnObserverHubPassBegin(h, &tok, &pb);
  xnObserverHubTicketAbort(h, &tok, 2u, 10u, 0u, 1u, "simulated abort");
  assert(tok.slot_mask == 0ull);
  xnObserverHubTicketAbort(h, &tok, 2u, 10u, 0u, 1u, "duplicate abort"); // Must be no-op.
  assert(atomic_load(&rA.aborts) == 1u && atomic_load(&rB.aborts) == 1u);
  assert(atomic_load(&rA.completes) == 2u && atomic_load(&rB.completes) == 1u);
  assert(atomic_load(&rA.last_fault_op) == UINT32_MAX && atomic_load(&rB.last_fault_op) == UINT32_MAX);

  // Ticket 3: removing itself, or A removing B, inside a callback must fail with -EDEADLK and change nothing.
  rA.try_remove_self = 1;
  tb.ticket = 3u;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  assert(rA.remove_rc == -EDEADLK);
  assert(xnObserverHubActive(h) == 2u); // Not mutated.
  xnObserverHubTicketComplete(h, &tok, &td);
  rA.try_remove_self = 0;

  rA.try_remove_peer = 1;
  tb.ticket = 4u;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  assert(rA.remove_rc == -EDEADLK);
  assert(xnObserverHubActive(h) == 2u); // peer B not mutated.
  xnObserverHubTicketComplete(h, &tok, &td);
  rA.try_remove_peer = 0;

  assert(xnObserverHubRemove(h, rA.self_id) == 0);
  assert(xnObserverHubRemove(h, rB.self_id) == 0);
  xnObserverHubDestroy(h);
  printf("PASS test_ticket_snapshot_abort_and_deadlock_guard\n");
}

// Test 4: Concurrent async ticket-ref drain, double-Remove join, & Close -> Drain -> Destroy (TSan)
typedef struct {
  Exec *exec;
  XnObserverHub *hub;
  XnObserverId id;
  _Atomic int started;
  _Atomic int done;
  int rc;
} RemoveArg;

static void *remove_thread(void *raw) {
  RemoveArg *a = (RemoveArg *)raw;
  atomic_store(&a->started, 1);
  a->rc = xnObserverHubRemove(a->hub, a->id);
  atomic_store(&a->done, 1);
  return NULL;
}

typedef struct {
  Exec *exec;
  XnObserverHub *hub;
  int destroy_after;
  _Atomic int started;
  _Atomic int done;
} DrainArg;

static void *drain_thread(void *raw) {
  DrainArg *a = (DrainArg *)raw;
  atomic_store(&a->started, 1);
  xnObserverHubDrain(a->hub);
  if (a->destroy_after) xnObserverHubDestroy(a->hub);
  atomic_store(&a->done, 1);
  return NULL;
}

static void test_concurrent_async_drain_double_remove_and_close_sequence(void) {
  XnObserverHub *h = xnObserverHubCreate();
  RecObs r1 = { .hub = h };
  int err = 0;
  XnObserver o1 = make_rec_obs("async_obs", XN_OBS_CAP_TIMESTAMPS, &r1);
  XnObserverId id1 = xnObserverHubAdd(h, &o1, &err);
  assert(id1 != 0u);

  // Admit ticket before spawning two concurrent removers (simulates async window between ticket_end and Metal feedback!).
  XnObsTicketBegin tb = { .struct_size = sizeof tb, .ticket = 42u };
  XnObsTicketToken tok;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  XnObsTicketEnd te = { .struct_size = sizeof te, .ticket = 42u };
  xnObserverHubTicketEnd(h, &tok, &te);

  RemoveArg ra1 = { .hub = h, .id = id1 }, ra2 = { .hub = h, .id = id1 };
  pthread_t t1, t2;
  assert(pthread_create(&t1, NULL, remove_thread, &ra1) == 0);
  assert(pthread_create(&t2, NULL, remove_thread, &ra2) == 0);
  // Wait until at least one remover acquired hub->mu and moved slot to SLOT_RETIRING (active_count == 0).
  while (!atomic_load(&ra1.started) || !atomic_load(&ra2.started) || xnObserverHubActive(h) != 0u) sched_yield();
  usleep(15000);
  // Both removers must still be blocked until ticket 42 completes, AND retiring name must stay reserved (-EEXIST).
  assert(atomic_load(&ra1.done) == 0 && atomic_load(&ra2.done) == 0);
  assert(xnObserverHubActive(h) == 0u);
  assert(xnObserverHubAdd(h, &o1, &err) == 0u && err == -EEXIST);

  XnObsTicketDone td = { .struct_size = sizeof td, .ticket = 42u, .fault_op = UINT32_MAX };
  xnObserverHubTicketComplete(h, &tok, &td);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);
  assert(ra1.rc == 0 && ra2.rc == 0);
  assert(atomic_load(&r1.completes) == 1u);

  // Split Close -> open ticket finishes -> Drain -> Destroy sequence.
  XnObserverId id2 = xnObserverHubAdd(h, &o1, &err);
  assert(id2 != 0u);
  tb.ticket = 43u;
  assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
  xnObserverHubClose(h); // NON-BLOCKING even though ticket 43 is still open.
  assert(xnObserverHubActive(h) == 0u);
  assert(xnObserverHubAdd(h, &o1, &err) == 0u && err == -ESHUTDOWN);
  XnObsTicketToken tok_rejected;
  assert(xnObserverHubTicketBegin(h, &tb, &tok_rejected) == 0);
  // Finish open ticket 43 after Close -> delivers ticket_completed cleanly without deadlock.
  xnObserverHubTicketComplete(h, &tok, &td);
  assert(atomic_load(&r1.completes) == 2u);
  xnObserverHubDrain(h);
  assert(xnObserverHubRemove(h, id2) == -ESHUTDOWN);
  xnObserverHubDestroy(h);

  // Drain against removers at work: (A) Drain must wait until active_removers == 0. 5 observers, 1 ticket for all of them, then 4 threads each remove
  // one (rid[0..3]). Active == 1 shows, under hub->mu, that all 4 have moved their slots to RETIRING and raised active_removers before they sleep.
  // Then dt drains and destroys at once; Active == 0 shows that Drain has moved rid[4] and sleeps with active_removers == 4. When TicketComplete
  // wakes hub->cv, dt's Destroy right after Drain is only legal if Drain waited for active_removers == 0; without that the address sanitizer reports
  // a use after free.
  for (uint32_t iter = 0u; iter < 16u; iter++) {
    XnObserverHub *hr = xnObserverHubCreate();
    RecObs rr[5];
    XnObserver obs[5];
    XnObserverId rid[5];
    char name_buf[5][32];
    memset(rr, 0, sizeof rr);
    for (int k = 0; k < 5; k++) {
      rr[k].hub = hr;
      snprintf(name_buf[k], sizeof name_buf[k], "drain_rem_obs_%d", k);
      obs[k] = make_rec_obs(name_buf[k], XN_OBS_CAP_PASSIVE, &rr[k]);
      rid[k] = xnObserverHubAdd(hr, &obs[k], &err);
      assert(rid[k] != 0u);
    }
    assert(xnObserverHubActive(hr) == 5u);
    XnObsTicketBegin rtb = { .struct_size = sizeof rtb, .ticket = 100u + iter };
    XnObsTicketToken rtok;
    assert(xnObserverHubTicketBegin(hr, &rtb, &rtok) == 1);

    // Park 4 removers on distinct active IDs (Active: 5 -> 1 proves all 4 hold active_removers++).
    RemoveArg rra[4];
    pthread_t rt[4], dt;
    memset(rra, 0, sizeof rra);
    for (int k = 0; k < 4; k++) {
      rra[k] = (RemoveArg){ .hub = hr, .id = rid[k] };
      assert(pthread_create(&rt[k], NULL, remove_thread, &rra[k]) == 0);
    }
    while (xnObserverHubActive(hr) != 1u) sched_yield();
    for (int k = 0; k < 4; k++) assert(atomic_load(&rra[k].done) == 0);

    // Park Drain + immediate 0ns Destroy (Active: 1 -> 0 proves Drain retired rid[4] & parked).
    DrainArg da = { .hub = hr, .destroy_after = 1 };
    assert(pthread_create(&dt, NULL, drain_thread, &da) == 0);
    while (xnObserverHubActive(hr) != 0u) sched_yield();
    assert(atomic_load(&da.done) == 0);

    XnObsTicketDone rtd = { .struct_size = sizeof rtd, .ticket = 100u + iter, .fault_op = UINT32_MAX };
    xnObserverHubTicketComplete(hr, &rtok, &rtd);
    // dt calls Destroy right after Drain returns: safe only if Drain waited for active_removers == 0.
    pthread_join(dt, NULL);
    assert(atomic_load(&da.done) == 1);
    for (int k = 0; k < 4; k++) {
      pthread_join(rt[k], NULL);
      assert(rra[k].rc == 0);
    }
    for (int k = 0; k < 5; k++) assert(atomic_load(&rr[k].completes) == 1u);
  }
  // (B) Remove sleeps first (Active==0 shows that the slot is RETIRING and its name still taken: -EEXIST), then Close and Drain wait behind it; both
  // wake at TicketComplete and are joined before Destroy.
  for (uint32_t iter = 0u; iter < 8u; iter++) {
    XnObserverHub *hr = xnObserverHubCreate();
    RecObs rr = { .hub = hr };
    XnObserver or1 = make_rec_obs("remove_first_obs", XN_OBS_CAP_PASSIVE, &rr);
    XnObserverId rid = xnObserverHubAdd(hr, &or1, &err);
    assert(rid != 0u);
    XnObsTicketBegin rtb = { .struct_size = sizeof rtb, .ticket = 200u + iter };
    XnObsTicketToken rtok;
    assert(xnObserverHubTicketBegin(hr, &rtb, &rtok) == 1);

    RemoveArg rra = { .hub = hr, .id = rid };
    pthread_t rt, dt;
    assert(pthread_create(&rt, NULL, remove_thread, &rra) == 0);
    while (xnObserverHubActive(hr) != 0u) sched_yield();
    assert(atomic_load(&rra.done) == 0);
    assert(xnObserverHubAdd(hr, &or1, &err) == 0u && err == -EEXIST);

    xnObserverHubClose(hr);
    DrainArg da = { .hub = hr };
    assert(pthread_create(&dt, NULL, drain_thread, &da) == 0);
    while (!atomic_load(&da.started)) sched_yield();
    usleep(2000);
    assert(atomic_load(&da.done) == 0);

    XnObsTicketDone rtd = { .struct_size = sizeof rtd, .ticket = 200u + iter, .fault_op = UINT32_MAX };
    xnObserverHubTicketComplete(hr, &rtok, &rtd);
    pthread_join(dt, NULL);
    pthread_join(rt, NULL);
    assert(atomic_load(&da.done) == 1 && rra.rc == 0 && atomic_load(&rr.completes) == 1u);
    xnObserverHubDestroy(hr);
  }
  printf("PASS test_concurrent_async_drain_double_remove_and_close_sequence\n");
}

// Test 4b: Multi-thread TSan stress (concurrent emitters + async complete/abort + add/remove churn)
typedef struct {
  Exec *exec;
  XnObserverHub *hub;
  uint32_t tid;
  _Atomic int *stop;
} EmitStressArg;

static void *emit_stress_thread(void *raw) {
  EmitStressArg *a = (EmitStressArg *)raw;
  for (uint32_t it = 0u; it < 120u; it++) {
    XnObsTicketBegin tb;
    memset(&tb, 0, sizeof tb);
    tb.struct_size = sizeof tb;
    tb.ticket = ((uint64_t)a->tid << 32) | (uint64_t)(it + 1u);
    tb.hw_queue = a->tid & 1u;
    XnObsTicketToken tok;
    if (!xnObserverHubTicketBegin(a->hub, &tb, &tok)) continue;
    XnObsPassBegin pb = { .struct_size = sizeof pb, .ticket = tb.ticket, .pass_index = 0u, .kind = XN_OBS_PASS_KIND_COMPUTE };
    XnObsPassEnd   pe = { .struct_size = sizeof pe, .ticket = tb.ticket, .pass_index = 0u, .kind = XN_OBS_PASS_KIND_COMPUTE };
    XnObsTicketEnd te = { .struct_size = sizeof te, .ticket = tb.ticket, .npasses = 1u };
    xnObserverHubPassBegin(a->hub, &tok, &pb);
    if ((it & 7u) == 0u) {
      xnObserverHubTicketAbort(a->hub, &tok, tb.ticket, 0u, tb.hw_queue, 1u, "stress_abort");
    } else {
      xnObserverHubPassEnd(a->hub, &tok, &pe);
      xnObserverHubTicketEnd(a->hub, &tok, &te);
      XnObsTicketDone td = { .struct_size = sizeof td, .ticket = tb.ticket, .npasses = 1u, .fault_op = UINT32_MAX };
      xnObserverHubTicketComplete(a->hub, &tok, &td);
    }
  }
  (void)a->stop;
  return NULL;
}

static void test_tsan_multithread_emit_and_remove_stress(void) {
  XnObserverHub *h = xnObserverHubCreate();
  _Atomic int stop = 0;
  RecObs steady = { .hub = h };
  XnObserver os = make_rec_obs("steady", XN_OBS_CAP_PASSIVE, &steady);
  int err = 0;
  XnObserverId sid = xnObserverHubAdd(h, &os, &err);
  assert(sid != 0u);

  pthread_t et[2];
  EmitStressArg ea[2] = { { .hub = h, .tid = 1u, .stop = &stop }, { .hub = h, .tid = 2u, .stop = &stop } };
  assert(pthread_create(&et[0], NULL, emit_stress_thread, &ea[0]) == 0);
  assert(pthread_create(&et[1], NULL, emit_stress_thread, &ea[1]) == 0);

  for (uint32_t r = 0u; r < 40u; r++) {
    RecObs churn = { .hub = h };
    char nm[32];
    snprintf(nm, sizeof nm, "churn_%u", r);
    XnObserver oc = make_rec_obs(nm, (r & 1u) ? XN_OBS_CAP_TIMESTAMPS : XN_OBS_CAP_PASSIVE, &churn);
    XnObserverId cid = xnObserverHubAdd(h, &oc, &err);
    assert(cid != 0u);
    sched_yield();
    assert(xnObserverHubRemove(h, cid) == 0);
    // Once Remove returns 0, every admitted begin on `churn` must have received its matching complete/abort.
    assert(atomic_load(&churn.begins) == atomic_load(&churn.completes));
  }

  pthread_join(et[0], NULL);
  pthread_join(et[1], NULL);
  assert(xnObserverHubRemove(h, sid) == 0);
  assert(atomic_load(&steady.begins) == 240u && atomic_load(&steady.completes) == 240u && atomic_load(&steady.aborts) == 30u);
  xnObserverHubDestroy(h);
  printf("PASS test_tsan_multithread_emit_and_remove_stress\n");
}

// Test 5: Real execMake / execObserverHub / execDestroy ownership
static void test_exec_owned_hub_lifecycle(void) {
  ExecDev dev;
  memset(&dev, 0, sizeof dev);
  dev.hw_queues = 1u;
  dev.begin = stub_begin;
  dev.ops = stub_ops;
  dev.commit = stub_commit;
  dev.drop = stub_drop;
  dev.row = stub_row;
  dev.faults = stub_faults;
  dev.destroy = stub_destroy;

  ExecConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.queues = 2u;
  cfg.view_rows = 64u;
  cfg.sampler_rows = 16u;
  ExecErr why = EXEC_OK;
  Exec *e = execMake(&dev, &g_stub_mem, &cfg, &why);
  assert(e != NULL && why == EXEC_OK);
  assert(execObserverHub(NULL) == NULL);

  XnObserverHub *hub = execObserverHub(e);
  assert(hub != NULL && xnObserverHubActive(hub) == 0u);
  RecObs r = { .hub = hub };
  XnObserver o = make_rec_obs("exec_owned", XN_OBS_CAP_PASSIVE, &r);
  int err = 0;
  XnObserverId id = xnObserverHubAdd(hub, &o, &err);
  assert(id != 0u && err == 0 && xnObserverHubActive(hub) == 1u);
  // Deliberately leave registered across execDestroy to verify ordered Close -> Drain -> Destroy frees cleanly.
  execDestroy(e);
  printf("PASS test_exec_owned_hub_lifecycle\n");
}

// 7: the digest of the plan, XnPassProfObs, and the life of execSetPassProf(ENC)
typedef struct {
  Exec *exec;
  XnObserverHub *hub;
  pthread_mutex_t mu;
  uint64_t plan_hash;
  uint64_t plan_tickets;
  uint64_t frame_3d;
  int inject_drop_ts;
  int inject_abort;
  // Current in-flight ticket state (single-threaded exec worker)
  uint64_t cur_ticket;
  uint32_t cur_hw;
  XnPlanDigest cur_pd;
  XnObsTicketToken cur_tok;
  int cur_admitted;
  int cur_want_ts;
  uint32_t cur_npasses;
  uint32_t cur_nops;
} K12MockDev;

static void k12_begin(void *s, uint32_t hw, uint64_t t, int b, const uint64_t *w) {
  (void)b; (void)w;
  K12MockDev *m = (K12MockDev *)s;
  m->cur_ticket = t;
  m->cur_hw = hw;
  m->cur_npasses = 0u;
  m->cur_nops = 0u;
  xnPlanDigestInit(&m->cur_pd, hw, 0u);
  m->cur_admitted = 0;
  m->cur_want_ts = 0;
  if (m->exec) execEnvPassProfSync(m->exec, m->frame_3d);
  if (m->hub) {
    XnObsTicketBegin tb;
    memset(&tb, 0, sizeof tb);
    tb.struct_size = sizeof tb;
    tb.ticket = t;
    tb.frame_3d = m->frame_3d;
    tb.hw_queue = hw;
    tb.flags = 0u;
    if (xnObserverHubTicketBegin(m->hub, &tb, &m->cur_tok)) {
      m->cur_admitted = 1;
      m->cur_want_ts = (m->cur_tok.active_caps & XN_OBS_CAP_TIMESTAMPS) ? 1 : 0;
    }
  }
}

static void k12_ops(void *s, const ExecStream *st, const ExecEncoder *enc,
                    uint32_t encoders, uint32_t from, uint32_t to, uint32_t q, uint64_t sub) {
  (void)st; (void)enc; (void)encoders; (void)q; (void)sub;
  K12MockDev *m = (K12MockDev *)s;
  uint32_t nops = (to > from) ? (to - from) : 1u;
  m->cur_nops += nops;

  // Pass 0: Compute work pass with 10 distinct pipelines (exercises 9+ pipe saturation in XnPassProfObs) + barrier
  {
    uint32_t pi = m->cur_npasses++;
    xnPlanDigestWorkOpen(&m->cur_pd);
    xnPlanDigestBarrier(&m->cur_pd, XN_PD_BARRIER_ENCODER, 0x10ull, 0x10ull, 0x1ull);
    for (uint32_t p = 0u; p < 10u; p++) {
      xnPlanDigestDispatch(&m->cur_pd, (p == 9u) ? 1u : 0u, 0x1000u + p, 8u, 4u, 1u);
    }
    xnPlanDigestWorkClose(&m->cur_pd);
    if (m->cur_admitted) {
      XnObsPassBegin pb;
      memset(&pb, 0, sizeof pb);
      pb.struct_size = sizeof pb;
      pb.flags = XN_OBS_PASS_HAS_SOURCE;
      pb.ticket = m->cur_ticket;
      pb.queue = q;
      pb.submission = sub;
      pb.pass_index = pi;
      pb.kind = XN_OBS_PASS_KIND_COMPUTE;
      pb.first_op = from;
      xnObserverHubPassBegin(m->hub, &m->cur_tok, &pb);

      XnObsPassEnd pe;
      memset(&pe, 0, sizeof pe);
      pe.struct_size = sizeof pe;
      pe.flags = XN_OBS_PASS_HAS_SOURCE | XN_OBS_PASS_BAR_PRE | XN_OBS_PASS_PIPES_SATURATED;
      pe.ticket = m->cur_ticket;
      pe.queue = q;
      pe.submission = sub;
      pe.pass_index = pi;
      pe.kind = XN_OBS_PASS_KIND_COMPUTE;
      pe.kind_mask = 1u << XN_OBS_PASS_KIND_COMPUTE;
      pe.first_op = from;
      pe.op_count = 10u;
      pe.draws_or_disps = 10u;
      pe.indirect_count = 1u;
      pe.barriers = 1u;
      pe.tg_total = 320u;
      pe.max_grid[0] = 8u; pe.max_grid[1] = 4u; pe.max_grid[2] = 1u;
      pe.pipeline = 101u;
      pe.pipe_key32 = 0x1000u;
      pe.alt_pipe_key32 = 0x1001u;
      pe.distinct_pipes = 9u;
      pe.start_ts_index = UINT64_MAX;
      pe.end_ts_index = UINT64_MAX;
      xnObserverHubPassEnd(m->hub, &m->cur_tok, &pe);
    }
  }

  // Pass 1: Render pass with 2 attachments + draw
  {
    uint32_t pi = m->cur_npasses++;
    xnPlanDigestRenderBegin(&m->cur_pd, 1920u, 1080u, 1u, 1u, 0u);
    xnPlanDigestRenderAttach(&m->cur_pd, 0u, 115u, 0u, 0u, 2u, 1u, 0ull, 0ull, 0ull, 0ull);
    xnPlanDigestRenderAttach(&m->cur_pd, 8u, 252u, 0u, 0u, 2u, 1u, 0x3f800000ull, 0ull, 0ull, 0ull);
    xnPlanDigestDraw(&m->cur_pd, 0u, 3u, 0x2001u, 36u, 0u, 0u, 1u, 0u, 0u, 0u);
    xnPlanDigestRenderEnd(&m->cur_pd);
    if (m->cur_admitted) {
      XnObsPassBegin pb;
      memset(&pb, 0, sizeof pb);
      pb.struct_size = sizeof pb;
      pb.flags = XN_OBS_PASS_HAS_SOURCE | XN_OBS_PASS_HAS_DSV;
      pb.ticket = m->cur_ticket;
      pb.queue = q;
      pb.submission = sub;
      pb.pass_index = pi;
      pb.kind = XN_OBS_PASS_KIND_RENDER;
      pb.first_op = from + 1u;
      pb.width = 1920u; pb.height = 1080u;
      pb.rt_count = 1u; pb.rt_fmt[0] = 115u; pb.ds_fmt = 252u;
      xnObserverHubPassBegin(m->hub, &m->cur_tok, &pb);

      XnObsPassEnd pe;
      memset(&pe, 0, sizeof pe);
      pe.struct_size = sizeof pe;
      pe.flags = XN_OBS_PASS_HAS_SOURCE | XN_OBS_PASS_HAS_DSV;
      pe.ticket = m->cur_ticket;
      pe.queue = q;
      pe.submission = sub;
      pe.pass_index = pi;
      pe.kind = XN_OBS_PASS_KIND_RENDER;
      pe.kind_mask = 1u << XN_OBS_PASS_KIND_RENDER;
      pe.first_op = from + 1u;
      pe.op_count = 1u;
      pe.draws_or_disps = 1u;
      pe.pipeline = 201u;
      pe.pipe_key32 = 0x2001u;
      pe.distinct_pipes = 1u;
      pe.width = 1920u; pe.height = 1080u;
      pe.rt_count = 1u; pe.rt_fmt[0] = 115u; pe.ds_fmt = 252u;
      pe.start_ts_index = UINT64_MAX;
      pe.end_ts_index = UINT64_MAX;
      xnObserverHubPassEnd(m->hub, &m->cur_tok, &pe);
    }
  }

  // Pass 2: Blit2D render pass
  {
    uint32_t pi = m->cur_npasses++;
    xnPlanDigestBlitRender(&m->cur_pd, 1920u, 1080u, 1920u, 1080u, 80u, 0u, 1u);
    if (m->cur_admitted) {
      XnObsPassBegin pb;
      memset(&pb, 0, sizeof pb);
      pb.struct_size = sizeof pb;
      pb.flags = XN_OBS_PASS_BACKEND_GENERATED;
      pb.ticket = m->cur_ticket;
      pb.queue = UINT32_MAX;
      pb.pass_index = pi;
      pb.kind = XN_OBS_PASS_KIND_BLIT;
      pb.first_op = UINT32_MAX;
      pb.width = 1920u; pb.height = 1080u;
      xnObserverHubPassBegin(m->hub, &m->cur_tok, &pb);

      XnObsPassEnd pe;
      memset(&pe, 0, sizeof pe);
      pe.struct_size = sizeof pe;
      pe.flags = XN_OBS_PASS_BACKEND_GENERATED;
      pe.ticket = m->cur_ticket;
      pe.queue = UINT32_MAX;
      pe.pass_index = pi;
      pe.kind = XN_OBS_PASS_KIND_BLIT;
      pe.kind_mask = 1u << XN_OBS_PASS_KIND_BLIT;
      pe.first_op = UINT32_MAX;
      pe.op_count = 1u; pe.draws_or_disps = 1u;
      pe.width = 1920u; pe.height = 1080u;
      pe.start_ts_index = UINT64_MAX;
      pe.end_ts_index = UINT64_MAX;
      xnObserverHubPassEnd(m->hub, &m->cur_tok, &pe);
    }
  }

  // Pass 3: MetalFX spatial/temporal pass
  {
    uint32_t pi = m->cur_npasses++;
    xnPlanDigestMfx(&m->cur_pd, 1u, 1280u, 720u, 1920u, 1080u, 0u);
    if (m->cur_admitted) {
      XnObsPassBegin pb;
      memset(&pb, 0, sizeof pb);
      pb.struct_size = sizeof pb;
      pb.flags = XN_OBS_PASS_HAS_SOURCE;
      pb.ticket = m->cur_ticket;
      pb.queue = q;
      pb.submission = sub;
      pb.pass_index = pi;
      pb.kind = XN_OBS_PASS_KIND_MFX;
      pb.first_op = from;
      pb.width = 1920u; pb.height = 1080u;
      xnObserverHubPassBegin(m->hub, &m->cur_tok, &pb);

      XnObsPassEnd pe;
      memset(&pe, 0, sizeof pe);
      pe.struct_size = sizeof pe;
      pe.flags = XN_OBS_PASS_HAS_SOURCE;
      pe.ticket = m->cur_ticket;
      pe.queue = q;
      pe.submission = sub;
      pe.pass_index = pi;
      pe.kind = XN_OBS_PASS_KIND_MFX;
      pe.kind_mask = 1u << XN_OBS_PASS_KIND_MFX;
      pe.first_op = from;
      pe.op_count = 1u; pe.draws_or_disps = 1u;
      pe.width = 1920u; pe.height = 1080u;
      pe.start_ts_index = UINT64_MAX;
      pe.end_ts_index = UINT64_MAX;
      xnObserverHubPassEnd(m->hub, &m->cur_tok, &pe);
    }
  }
}

static void k12_post(void *s) {
  K12MockDev *m = (K12MockDev *)s;
  if (m->exec) execFinish(m->exec);
}

static void k12_commit(void *s) {
  K12MockDev *m = (K12MockDev *)s;
  uint64_t t_end = m->cur_ticket;
  if (m->inject_abort) {
    if (m->cur_admitted) {
      xnObserverHubTicketAbort(m->hub, &m->cur_tok, m->cur_ticket, m->frame_3d,
                               m->cur_hw, m->cur_npasses, "k12_injected_abort");
      m->cur_admitted = 0;
    }
    if (m->exec) execTicketEnded(m->exec, t_end, 0, NULL, 0u, 0u);
    return;
  }
  uint64_t thash = xnPlanDigestFinish(&m->cur_pd, m->cur_nops, m->cur_npasses);
  pthread_mutex_lock(&m->mu);
  m->plan_hash = xnPlanDigestCombine(m->plan_hash, thash);
  m->plan_tickets++;
  pthread_mutex_unlock(&m->mu);

  if (m->cur_admitted) {
    XnObsTicketEnd te;
    memset(&te, 0, sizeof te);
    te.struct_size = sizeof te;
    te.flags = XN_OBS_TICKET_HAS_PLAN_HASH | (m->inject_drop_ts ? XN_OBS_TICKET_TS_OVERFLOW : 0u);
    te.ticket = m->cur_ticket;
    te.frame_3d = m->frame_3d;
    te.hw_queue = m->cur_hw;
    te.nops = m->cur_nops;
    te.npasses = m->cur_npasses;
    te.plan_hash_version = XN_PLAN_DIGEST_VERSION;
    te.plan_hash = thash;
    te.dropped_ts_passes = m->inject_drop_ts ? 1u : 0u;
    xnObserverHubTicketEnd(m->hub, &m->cur_tok, &te);

    XnObsPassTime pts[4];
    memset(pts, 0, sizeof pts);
    double base = 10.0 + (double)m->cur_ticket * 0.010;
    uint32_t npt = (m->cur_want_ts && m->cur_npasses <= 4u) ? m->cur_npasses : 0u;
    for (uint32_t i = 0u; i < npt; i++) {
      pts[i].struct_size = sizeof(XnObsPassTime);
      pts[i].pass_index = i;
      if (m->inject_drop_ts && i == 1u) {
        pts[i].flags = XN_OBS_TIME_DROPPED;
        pts[i].gpu_ns = UINT64_MAX;
      } else {
        pts[i].flags = XN_OBS_TIME_VALID;
        pts[i].start_s = base + (double)i * 0.001;
        pts[i].end_s   = base + (double)i * 0.001 + 0.0005;
        pts[i].gpu_ns  = 500000ull;
      }
    }
    XnObsTicketDone td;
    memset(&td, 0, sizeof td);
    td.struct_size = sizeof td;
    td.flags = XN_OBS_DONE_GPU_SPAN_VALID | (m->inject_drop_ts ? XN_OBS_DONE_TS_OVERFLOW : 0u);
    td.ticket = m->cur_ticket;
    td.frame_3d = m->frame_3d;
    td.hw_queue = m->cur_hw;
    td.npasses = m->cur_npasses;
    td.dropped_ts_passes = m->inject_drop_ts ? 1u : 0u;
    td.gpu_start_s = base;
    td.gpu_end_s = base + 0.004;
    td.pass_times = npt ? pts : NULL;
    td.npass_times = npt;
    td.pass_time_stride = npt ? (uint32_t)sizeof(XnObsPassTime) : 0u;
    td.fault_op = UINT32_MAX;
    xnObserverHubTicketComplete(m->hub, &m->cur_tok, &td);
    m->cur_admitted = 0;
  }
  if (m->exec) execTicketEnded(m->exec, t_end, 0, NULL, 0u, 0u);
}

static uint64_t k12_plan_digest(void *s, uint64_t *out_tickets) {
  K12MockDev *m = (K12MockDev *)s;
  pthread_mutex_lock(&m->mu);
  uint64_t h = m->plan_hash;
  uint64_t tk = m->plan_tickets;
  pthread_mutex_unlock(&m->mu);
  if (out_tickets) *out_tickets = tk;
  return h;
}

typedef struct {
  _Atomic uint32_t begins;
  _Atomic uint32_t pass_begins;
  _Atomic uint32_t pass_ends;
  _Atomic uint32_t ends;
  _Atomic uint32_t completes;
  _Atomic uint32_t valid_times;
  pthread_mutex_t mu;
  uint64_t combined_hash;
} K12VerifyObs;

static void k12_obs_tb(void *ctx, const XnObsTicketBegin *e) {
  (void)e; atomic_fetch_add(&((K12VerifyObs *)ctx)->begins, 1u);
}
static void k12_obs_pb(void *ctx, const XnObsPassBegin *e) {
  (void)e; atomic_fetch_add(&((K12VerifyObs *)ctx)->pass_begins, 1u);
}
static void k12_obs_pe(void *ctx, const XnObsPassEnd *e) {
  (void)e; atomic_fetch_add(&((K12VerifyObs *)ctx)->pass_ends, 1u);
}
static void k12_obs_te(void *ctx, const XnObsTicketEnd *e) {
  K12VerifyObs *o = (K12VerifyObs *)ctx;
  atomic_fetch_add(&o->ends, 1u);
  pthread_mutex_lock(&o->mu);
  o->combined_hash = xnPlanDigestCombine(o->combined_hash, e->plan_hash);
  pthread_mutex_unlock(&o->mu);
}
static void k12_obs_tc(void *ctx, const XnObsTicketDone *e) {
  K12VerifyObs *o = (K12VerifyObs *)ctx;
  atomic_fetch_add(&o->completes, 1u);
  for (uint32_t i = 0u; i < e->npass_times; i++) {
    const XnObsPassTime *pt = xnObsPassTimeAt(e, i);
    if (pt && (pt->flags & XN_OBS_TIME_VALID) && pt->end_s > pt->start_s && pt->gpu_ns != UINT64_MAX) {
      atomic_fetch_add(&o->valid_times, 1u);
    }
  }
}

static uint64_t run_k12_scenario(int mode, K12VerifyObs *out_obs, ExecPassProfSnapshot *out_snap) {
  K12MockDev m;
  memset(&m, 0, sizeof m);
  pthread_mutex_init(&m.mu, NULL);
  m.frame_3d = 1u;

  ExecDev dev;
  memset(&dev, 0, sizeof dev);
  dev.self = &m;
  dev.hw_queues = 1u;
  dev.begin = k12_begin;
  dev.ops = k12_ops;
  dev.commit = k12_commit;
  dev.post = k12_post;
  dev.drop = stub_drop;
  dev.row = stub_row;
  dev.faults = stub_faults;
  dev.destroy = stub_destroy;
  dev.plan_digest = k12_plan_digest;

  ExecConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.queues = 2u;
  cfg.view_rows = 64u;
  cfg.sampler_rows = 16u;
  ExecErr why = EXEC_OK;
  Exec *e = execMake(&dev, &g_stub_mem, &cfg, &why);
  assert(e != NULL && why == EXEC_OK);
  m.exec = e;
  m.hub = execObserverHub(e);

  XnObserverId oid = 0u;
  int err = 0;
  if (mode == 1 || mode == 2) {
    memset(out_obs, 0, sizeof *out_obs);
    pthread_mutex_init(&out_obs->mu, NULL);
    XnObserver o;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o;
    o.abi_version = XN_OBSERVER_ABI_VERSION;
    o.caps = (mode == 2) ? XN_OBS_CAP_TIMESTAMPS : XN_OBS_CAP_PASSIVE;
    o.name = (mode == 2) ? "k12_ts" : "k12_passive";
    o.ctx = out_obs;
    o.ticket_begin = k12_obs_tb;
    o.pass_begin = k12_obs_pb;
    o.pass_end = k12_obs_pe;
    o.ticket_end = k12_obs_te;
    o.ticket_completed = k12_obs_tc;
    oid = xnObserverHubAdd(m.hub, &o, &err);
    assert(oid != 0u && err == 0);
  } else if (mode == 3) {
    execSetPassProf(e, EXEC_PASS_PROF_ENC);
  }

  // Submit 2 identical compute streams through real exec.c worker thread.
  ExecOp op = { EXEC_OP_BARRIER, 0u };
  ExecBarrier bar = { .after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE };
  ExecStream st;
  memset(&st, 0, sizeof st);
  st.version = EXEC_VERSION;
  st.nops = 1u;
  st.ops = &op;
  st.nbarriers = 1u;
  st.barriers = &bar;
  assert(execSubmit(e, 0u, &st) != 0u);
  execDrain(e);
  assert(execSubmit(e, 0u, &st) != 0u);
  execDrain(e);

  uint64_t tickets = 0u;
  uint64_t ph = execPlanDigest(e, &tickets);
  assert(tickets == 2u && ph != 0ull);

  if (mode == 1 || mode == 2) {
    assert(xnObserverHubRemove(m.hub, oid) == 0);
    assert(atomic_load(&out_obs->begins) == 2u);
    assert(atomic_load(&out_obs->pass_begins) == 8u);
    assert(atomic_load(&out_obs->pass_ends) == 8u);
    assert(atomic_load(&out_obs->ends) == 2u);
    assert(atomic_load(&out_obs->completes) == 2u);
    assert(out_obs->combined_hash == ph);
    if (mode == 2) assert(atomic_load(&out_obs->valid_times) == 8u);
    else assert(atomic_load(&out_obs->valid_times) == 0u);
    pthread_mutex_destroy(&out_obs->mu);
  } else if (mode == 3) {
    memset(out_snap, 0, sizeof *out_snap);
    int got = execTakePassProf(e, out_snap);
    assert(got == 1);
  }

  execDestroy(e);
  pthread_mutex_destroy(&m.mu);
  return ph;
}

static void test_plan_digest_k12_and_pass_prof_obs(void) {
  K12VerifyObs obs_p, obs_t;
  ExecPassProfSnapshot snap;
  memset(&snap, 0, sizeof snap);

  uint64_t h0 = run_k12_scenario(0, NULL, NULL);
  uint64_t h1 = run_k12_scenario(1, &obs_p, NULL);
  uint64_t h2 = run_k12_scenario(2, &obs_t, NULL);
  uint64_t h3 = run_k12_scenario(3, NULL, &snap);

  // plan_hash must be bit for bit the same with no observer, a passive one, timestamps, and XnPassProfObs(enc).
  assert(h0 != 0ull && h0 == h1 && h0 == h2 && h0 == h3);
  assert(snap.mode == EXEC_PASS_PROF_ENC);
  assert(snap.tickets == 2u && snap.segs == 8u);
  assert(snap.drop_segs == 0u && snap.drop_splits == 0u && snap.drop_buckets == 0u &&
         snap.drop_spans == 0u && snap.drop_seg_records == 0u && snap.alloc_failed == 0u);
  assert(snap.ugpu_ms > 0.0 && snap.span_ms > 0.0 && snap.sum_ticket_ms > 0.0 &&
         snap.sum_seg_ms > 0.0 && snap.seg_ugpu_ms > 0.0);
  assert(snap.nseg_list == 8u && snap.nbuckets >= 4u);
  // Verify 9+ pipe saturation on the 10-pipe compute pass (seg 0 & seg 4) + mixed encoder bucket.
  int saw_sat_seg = 0, saw_mixed_bucket = 0;
  for (uint32_t i = 0u; i < snap.nseg_list; i++) {
    if (snap.seg_list[i].kind == XN_OBS_PASS_KIND_COMPUTE &&
        snap.seg_list[i].npipes == 9u && snap.seg_list[i].npipes_sat == 1u) {
      saw_sat_seg++;
    }
  }
  for (uint32_t i = 0u; i < snap.nbuckets; i++) {
    if (snap.buckets[i].is_mixed && snap.buckets[i].kind == XN_OBS_PASS_KIND_COMPUTE) {
      saw_mixed_bucket++;
    }
  }
  assert(saw_sat_seg == 2 && saw_mixed_bucket >= 1);
  execFreePassProf(&snap);

  // Edge cases: dropped timestamp, aborted ticket, env single-frame mode, and repeated ENC->OFF->ENC toggles.
  {
    K12MockDev m;
    memset(&m, 0, sizeof m);
    pthread_mutex_init(&m.mu, NULL);
    ExecDev dev;
    memset(&dev, 0, sizeof dev);
    dev.self = &m; dev.hw_queues = 1u;
    dev.begin = k12_begin; dev.ops = k12_ops; dev.commit = k12_commit; dev.post = k12_post;
    dev.drop = stub_drop; dev.row = stub_row; dev.faults = stub_faults;
    dev.destroy = stub_destroy; dev.plan_digest = k12_plan_digest;
    ExecConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.queues = 2u; cfg.view_rows = 64u; cfg.sampler_rows = 16u;
    ExecErr why = EXEC_OK;
    Exec *e = execMake(&dev, &g_stub_mem, &cfg, &why);
    assert(e != NULL && why == EXEC_OK);
    m.exec = e;
    m.hub = execObserverHub(e);

    // Toggle ENC -> OFF -> ENC cleanly (no EEXIST or leaked slots)
    execSetPassProf(e, EXEC_PASS_PROF_ENC);
    assert(xnObserverHubActive(m.hub) == 1u);
    execSetPassProf(e, EXEC_PASS_PROF_OFF);
    assert(xnObserverHubActive(m.hub) == 0u);
    execSetPassProf(e, EXEC_PASS_PROF_ENC);
    assert(xnObserverHubActive(m.hub) == 1u);

    ExecOp op = { EXEC_OP_BARRIER, 0u };
    ExecBarrier bar = { .after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE };
    ExecStream st;
    memset(&st, 0, sizeof st);
    st.version = EXEC_VERSION; st.nops = 1u; st.ops = &op; st.nbarriers = 1u; st.barriers = &bar;

    // Ticket 1: dropped timestamp on pass 1 -> snap.drop_segs == 1
    m.frame_3d = 1u; m.inject_drop_ts = 1; m.inject_abort = 0;
    assert(execSubmit(e, 0u, &st) != 0u);
    execDrain(e);
    // Ticket 2: aborted -> no segments and no entries left
    m.inject_drop_ts = 0; m.inject_abort = 1;
    assert(execSubmit(e, 0u, &st) != 0u);
    execDrain(e);

    ExecPassProfSnapshot s2;
    memset(&s2, 0, sizeof s2);
    assert(execTakePassProf(e, &s2) == 1);
    assert(s2.tickets == 1u && s2.segs == 4u && s2.drop_segs == 1u && s2.nseg_list == 4u);
    assert(s2.seg_list[1].valid == 0u && s2.seg_list[0].valid == 1u);
    execFreePassProf(&s2);

    // One frame only (target_frame = 2): the observer is registered at that frame, costs nothing before it and is taken off after the summary.
    execRegisterEnvPassProfEnc(e, 2u);
    assert(xnObserverHubActive(m.hub) == 0u);
    m.inject_drop_ts = 0; m.inject_abort = 0;
    m.frame_3d = 1u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    assert(xnObserverHubActive(m.hub) == 0u); // still unregistered on frame < target_frame.
    m.frame_3d = 2u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    assert(xnObserverHubActive(m.hub) == 1u); // lazily registered on target_frame.
    m.frame_3d = 3u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    // Frame 3 triggers summary emission; next frame sync auto-detaches env observer.
    m.frame_3d = 4u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    assert(xnObserverHubActive(m.hub) == 0u);

    // Runtime execSetPassProf takes strict precedence over armed env target_frame.
    execRegisterEnvPassProfEnc(e, 10u);
    assert(xnObserverHubActive(m.hub) == 0u);
    execSetPassProf(e, EXEC_PASS_PROF_ENC);
    assert(xnObserverHubActive(m.hub) == 1u);
    m.frame_3d = 10u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    ExecPassProfSnapshot s3;
    memset(&s3, 0, sizeof s3);
    assert(execTakePassProf(e, &s3) == 1);
    assert(s3.tickets == 1u && s3.segs == 4u);
    execFreePassProf(&s3);
    assert(xnObserverHubActive(m.hub) == 0u);
    // Env mode remains disarmed after runtime took precedence.
    m.frame_3d = 10u; assert(execSubmit(e, 0u, &st) != 0u); execDrain(e);
    assert(xnObserverHubActive(m.hub) == 0u);

    // xnObserverHubTryRemove while a ticket is in flight: Active goes to 0 without blocking, it returns 0 until the ticket completes, then 1.
    {
      RecObs tr = { .hub = m.hub };
      XnObserver to = make_rec_obs("try_remove_obs", XN_OBS_CAP_TIMESTAMPS, &tr);
      int terr = 0;
      XnObserverId tid = xnObserverHubAdd(m.hub, &to, &terr);
      assert(tid != 0u && terr == 0 && xnObserverHubActive(m.hub) == 1u);
      XnObsTicketBegin tb = { .struct_size = sizeof tb, .ticket = 999u };
      XnObsTicketToken tok;
      assert(xnObserverHubTicketBegin(m.hub, &tb, &tok) == 1);
      assert(xnObserverHubTryRemove(m.hub, tid) == 0);
      assert(xnObserverHubActive(m.hub) == 0u); // future tickets immediately see 0 active observers.
      XnObsTicketDone td = { .struct_size = sizeof td, .ticket = 999u, .fault_op = UINT32_MAX };
      xnObserverHubTicketComplete(m.hub, &tok, &td);
      assert(xnObserverHubTryRemove(m.hub, tid) == 1);
      assert(atomic_load(&tr.begins) == 1u && atomic_load(&tr.completes) == 1u);
    }

    execDestroy(e);
    pthread_mutex_destroy(&m.mu);
  }
  printf("PASS test_plan_digest_k12_and_pass_prof_obs\n");
}

// Negative Controls (--neg: all 8/8 caught -> rc=1)
static uint64_t neg_build_plan_hash_ext(uint64_t bar_after, uint64_t bar_before, uint64_t bar_vis,
                                        uint32_t rt_store_action, int split_work_encoder,
                                        uint32_t draw_first, uint64_t clear_lo,
                                        uint32_t kern_kind, uint32_t fence_op) {
  XnPlanDigest d;
  xnPlanDigestInit(&d, 0u, 0u);
  xnPlanDigestWorkOpen(&d);
  xnPlanDigestDispatch(&d, 0u, 0x1111u, 4u, 1u, 1u);
  if (kern_kind) xnPlanDigestKernel(&d, kern_kind, 64u, 1u, 1u);
  xnPlanDigestBarrier(&d, XN_PD_BARRIER_ENCODER, bar_after, bar_before, bar_vis);
  if (split_work_encoder) {
    xnPlanDigestWorkClose(&d);
    xnPlanDigestWorkOpen(&d);
  }
  xnPlanDigestDispatch(&d, 0u, 0x2222u, 4u, 1u, 1u);
  if (fence_op) xnPlanDigestFence(&d, fence_op, 1ull);
  xnPlanDigestWorkClose(&d);
  xnPlanDigestClearPass(&d, 1920u, 1080u, 1u, 0u);
  xnPlanDigestClearAttach(&d, 0u, 115u, 0u, 0u, 2u, 1u, clear_lo, 0ull, 0ull, 0ull);
  xnPlanDigestRenderBegin(&d, 1920u, 1080u, 1u, 1u, 0u);
  xnPlanDigestRenderAttach(&d, 0u, 115u, 0u, 0u, 2u, rt_store_action, 0ull, 0ull, 0ull, 0ull);
  xnPlanDigestDraw(&d, 0u, 3u, 0x3333u, 3u, 0u, 0u, 1u, 0u, 0u, draw_first);
  xnPlanDigestRenderEnd(&d);
  return xnPlanDigestFinish(&d, 4u, split_work_encoder ? 4u : 3u);
}

static uint64_t neg_build_plan_hash(uint64_t bar_after, uint64_t bar_before, uint64_t bar_vis,
                                    uint32_t rt_store_action, int split_work_encoder) {
  return neg_build_plan_hash_ext(bar_after, bar_before, bar_vis, rt_store_action,
                                 split_work_encoder, 0u, 0x3f800000ull, 1u, 1u);
}

static int run_neg_controls(void) {
  int caught = 0;
  XnObserverHub *h = xnObserverHubCreate();
  int err = 0;

  // Fault 1: an unknown capability bit must be refused with -EINVAL
  {
    XnObserver o;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o;
    o.abi_version = XN_OBSERVER_ABI_VERSION;
    o.caps = 1u << 1; // a bit that has no meaning
    o.name = "neg_cap";
    if (xnObserverHubAdd(h, &o, &err) == 0u && err == -EINVAL) {
      fprintf(stderr, "OBS_NEG_CAUGHT[1/8]: unknown_cap_bit_rejected (-EINVAL)\n");
      caught++;
    }
  }
  // Fault 2: unknown nonzero bytes at the end of a longer XnObserver must be refused with -EINVAL
  {
    ExtendedObserver eo;
    memset(&eo, 0, sizeof eo);
    eo.base.struct_size = sizeof eo;
    eo.base.abi_version = XN_OBSERVER_ABI_VERSION;
    eo.base.name = "neg_tail";
    eo.future_tail = 0xdeadbeefull;
    if (xnObserverHubAdd(h, &eo.base, &err) == 0u && err == -EINVAL) {
      fprintf(stderr, "OBS_NEG_CAUGHT[2/8]: nonzero_unknown_tail_rejected (-EINVAL)\n");
      caught++;
    }
  }
  // Fault 3: Remove of another observer from inside a callback must fail with -EDEADLK before anything changes
  {
    RecObs rA = { .hub = h }, rB = { .hub = h };
    XnObserver oA = make_rec_obs("negA", 0u, &rA);
    XnObserver oB = make_rec_obs("negB", 0u, &rB);
    rA.self_id = xnObserverHubAdd(h, &oA, &err);
    rB.self_id = xnObserverHubAdd(h, &oB, &err);
    rA.peer_id = rB.self_id;
    rA.try_remove_peer = 1;
    XnObsTicketBegin tb = { .struct_size = sizeof tb, .ticket = 1u };
    XnObsTicketToken tok;
    assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
    if (rA.remove_rc == -EDEADLK && xnObserverHubActive(h) == 2u) {
      fprintf(stderr, "OBS_NEG_CAUGHT[3/8]: cross_observer_remove_in_cb_rejected (-EDEADLK)\n");
      caught++;
    }
    XnObsTicketDone td = { .struct_size = sizeof td, .ticket = 1u, .fault_op = UINT32_MAX };
    xnObserverHubTicketComplete(h, &tok, &td);
    assert(xnObserverHubRemove(h, rA.self_id) == 0);
    assert(xnObserverHubRemove(h, rB.self_id) == 0);
  }
  // Fault 4: xnObsPassTimeAt must refuse struct_size > stride, an unaligned stride (with a valid 40 B record), and a short TicketDone.
  {
    ExtendedPassTime48 pt48;
    memset(&pt48, 0, sizeof pt48);
    pt48.base.struct_size = sizeof pt48;
    XnObsTicketDone d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.pass_times = &pt48;
    d.npass_times = 1u;
    d.pass_time_stride = 40u; // smaller than pt48.struct_size (48)
    const XnObsPassTime *bad1 = xnObsPassTimeAt(&d, 0u);

    // A valid V1 record of 40 bytes with a stride of 44, which is not aligned -> (stride & 7u) != 0u.
    XnObsPassTime pt40;
    memset(&pt40, 0, sizeof pt40);
    pt40.struct_size = XN_OBS_PASS_TIME_V1_SIZE;
    d.pass_times = &pt40;
    d.pass_time_stride = 44u; // >= 40 and >= pt40.struct_size, only misaligned.
    const XnObsPassTime *bad2 = xnObsPassTimeAt(&d, 0u);

    // An aligned TicketDone buffer cut at 8 bytes (a read of pass_times beyond struct_size ends the run), and a whole XnObsTicketDone that announces
    // a short struct_size.
    _Alignas(XnObsTicketDone) struct { uint32_t struct_size; uint32_t flags; } short_done = { 8u, 0u };
    const XnObsPassTime *bad3 = xnObsPassTimeAt((const XnObsTicketDone *)&short_done, 0u);
    d.pass_time_stride = XN_OBS_PASS_TIME_V1_SIZE;
    d.struct_size = (uint32_t)offsetof(XnObsTicketDone, pass_times); // omits pass_times field
    const XnObsPassTime *bad4 = xnObsPassTimeAt(&d, 0u);

    if (bad1 == NULL && bad2 == NULL && bad3 == NULL && bad4 == NULL) {
      fprintf(stderr, "OBS_NEG_CAUGHT[4/8]: malformed_pass_time_stride_and_short_done_rejected\n");
      caught++;
    }
  }
  // Fault 5: an aborted ticket must end in a ticket_completed with FAILED|ABORTED, never silently
  {
    RecObs r = { .hub = h };
    XnObserver o = make_rec_obs("neg_abort", 0u, &r);
    XnObserverId id = xnObserverHubAdd(h, &o, &err);
    XnObsTicketBegin tb = { .struct_size = sizeof tb, .ticket = 9u };
    XnObsTicketToken tok;
    assert(xnObserverHubTicketBegin(h, &tb, &tok) == 1);
    xnObserverHubTicketAbort(h, &tok, 9u, 0u, 0u, 0u, "neg abort");
    if (atomic_load(&r.aborts) == 1u && atomic_load(&r.completes) == 1u && tok.slot_mask == 0ull) {
      fprintf(stderr, "OBS_NEG_CAUGHT[5/8]: abort_delivers_terminal_failed_aborted_completion\n");
      caught++;
    }
    assert(xnObserverHubRemove(h, id) == 0);
  }
  // 6: another barrier visibility or stage must change XnPlanDigest
  {
    uint64_t base  = neg_build_plan_hash(0x2ull, 0x4ull, 0x1ull, 1u, 0);
    uint64_t m_vis = neg_build_plan_hash(0x2ull, 0x4ull, 0x3ull, 1u, 0);
    uint64_t m_stg = neg_build_plan_hash(0x2ull, 0x6ull, 0x1ull, 1u, 0);
    if (base != 0ull && m_vis != base && m_stg != base && m_vis != m_stg) {
      fprintf(stderr, "OBS_NEG_CAUGHT[6/8]: barrier_visibility_and_stage_mutation_diverges_plan_hash\n");
      caught++;
    }
  }
  // Fault 7: another store_action of a render attachment, or a split work encoder, must change XnPlanDigest
  {
    uint64_t base  = neg_build_plan_hash(0x2ull, 0x4ull, 0x1ull, 1u, 0);
    uint64_t m_sto = neg_build_plan_hash(0x2ull, 0x4ull, 0x1ull, 0u, 0);
    uint64_t m_spl = neg_build_plan_hash(0x2ull, 0x4ull, 0x1ull, 1u, 1);
    if (base != 0ull && m_sto != base && m_spl != base && m_sto != m_spl) {
      fprintf(stderr, "OBS_NEG_CAUGHT[7/8]: render_store_action_and_encoder_split_mutation_diverges_plan_hash\n");
      caught++;
    }
  }
  // 8: vertexStart/first, a double clear value at full width (16777216 and 16777217), an internal kernel and fences must change XnPlanDigest
  {
    double d_16m0 = 16777216.0, d_16m1 = 16777217.0;
    uint64_t u_16m0 = 0ull, u_16m1 = 0ull;
    memcpy(&u_16m0, &d_16m0, 8);
    memcpy(&u_16m1, &d_16m1, 8);
    uint64_t base  = neg_build_plan_hash_ext(0x2ull, 0x4ull, 0x1ull, 1u, 0, 0u, u_16m0, 1u, 1u);
    uint64_t m_fst = neg_build_plan_hash_ext(0x2ull, 0x4ull, 0x1ull, 1u, 0, 12u, u_16m0, 1u, 1u);
    uint64_t m_clr = neg_build_plan_hash_ext(0x2ull, 0x4ull, 0x1ull, 1u, 0, 0u, u_16m1, 1u, 1u);
    uint64_t m_krn = neg_build_plan_hash_ext(0x2ull, 0x4ull, 0x1ull, 1u, 0, 0u, u_16m0, 200u, 1u);
    uint64_t m_fnc = neg_build_plan_hash_ext(0x2ull, 0x4ull, 0x1ull, 1u, 0, 0u, u_16m0, 1u, 2u);
    if (base != 0ull && m_fst != base && m_clr != base && m_krn != base && m_fnc != base &&
        m_fst != m_clr && m_krn != m_fnc) {
      fprintf(stderr, "OBS_NEG_CAUGHT[8/8]: draw_first_clear_val_kernel_and_fence_mutations_diverge_plan_hash\n");
      caught++;
    }
  }

  xnObserverHubDestroy(h);
  if (caught == 8) {
    fprintf(stderr, "test_observer --neg: ALL 8/8 negative controls caught\n");
    return 1;
  }
  fprintf(stderr, "ERROR: test_observer --neg caught only %d/8!\n", caught);
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) return run_neg_controls();
  test_abi_layouts_and_strided_pass_times();
  test_add_remove_validation_and_hints();
  test_ticket_snapshot_abort_and_deadlock_guard();
  test_concurrent_async_drain_double_remove_and_close_sequence();
  test_tsan_multithread_emit_and_remove_stress();
  test_exec_owned_hub_lifecycle();
  test_plan_digest_k12_and_pass_prof_obs();
  printf("ALL test_observer checks PASSED!\n");
  return 0;
}
