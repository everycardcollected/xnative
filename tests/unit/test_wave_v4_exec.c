// Two parts of exec, CPU only: 1. exec_batch_idle.h and exec.c's early flush of an open ticket batch when hardware queue 0 is idle
// (ExecDev.hw_outstanding): idle flushes, busy collects, CONVERT+SUBMIT never splits, env=0 turns it off. 2. the words that execNbResolveEx() hands
// out (out_raw_v / out_raw_ok) equal those of execNbReadGuestDesc() for BIND_OP_CB, BIND_OP_BUFFER (linear, non-linear, null, across pages),
// BIND_OP_VIEW and BIND_OP_SAMPLER, and stay in bounds when raw_v_cap < nslots.
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "exec_dev.h"
#include "exec_exit_drain.h"
#include "exec_batch_idle.h"
#include "exec_native_bind.h"
#include "mem.h"
#include "xn_ra.h"

static uint32_t g_checks = 0u, g_fail = 0u;
#define CHECK(c, ...) do { \
  g_checks++; \
  if (!(c)) { \
    g_fail++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Minimal CPU-only mock Mem
enum { MOCK_PAGES = 16u };
struct Mem {
  uint8_t pages[MOCK_PAGES][MEM_PAGE];
  uint64_t win[1024];
};
static Mem g_mem;

static void mock_mem_init(void) {
  memset(&g_mem, 0, sizeof g_mem);
  for (uint32_t b = 0; b < 1024u; b++) g_mem.win[b] = 0x10000000000ull;
}

MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  (void)m; (void)va; (void)pages; (void)n; (void)before; return MEM_OK;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  (void)m;
  if (va < MEM_LO) return MEM_NONE;
  uint64_t p = (va - MEM_LO) / MEM_PAGE;
  return p < MOCK_PAGES ? (uint32_t)p : MEM_NONE;
}
const void *memPagePin(Mem *m, uint32_t page) {
  return page < MOCK_PAGES ? (const void *)m->pages[page] : NULL;
}
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }
static _Atomic uint32_t g_mock_ops_sleep_us = 0u;
static void *g_last_submit_q = NULL;
static int g_mock_submit_barrier = 0;

MemErr memGpuSubmit(Mem *m, void *q, uint64_t ticket, int *barrier) {
  (void)m; (void)ticket; g_last_submit_q = q;
  if (barrier) *barrier = g_mock_submit_barrier;
  return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *q, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)m; (void)ticket; (void)hw0; g_last_submit_q = q;
  if (barrier) *barrier = g_mock_submit_barrier;
  return MEM_OK;
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }
void memGpuCancelMaps(Mem *m, uint64_t before_ticket) { (void)m; (void)before_ticket; }
int memGpuFailed(Mem *m) { (void)m; return 0; }

// Mock ExecDev for live exec.c TicketBatch tests
typedef struct {
  Exec *e;
  _Atomic uint32_t fake_hw_out[EXEC_HW_QUEUES];
  _Atomic uint32_t tickets_committed;
  _Atomic uint32_t ops_calls;
  _Atomic uint32_t jobs_calls;
  _Atomic uint32_t last_ticket_had_jobs_and_ops;
  uint64_t cur_ticket;
  uint32_t cur_has_jobs, cur_has_ops;
  uint64_t begin_waits[8][EXEC_HW_QUEUES];
  uint32_t begin_hw[8];
  uint32_t n_begins;
  // counters of the hooks for fresh maps
  _Atomic uint32_t fm_begin_fresh;
  _Atomic uint32_t fm_begin_nonfresh;
  _Atomic uint32_t fm_end_used;
  _Atomic uint32_t fm_end_hw0;
  void *fake_map_q;
  pthread_mutex_t mu;
  uint32_t ndone;
  // Captured hw0 ticket timestamps from execTakeTicketTimesEx at md_commit (guarded by mu)
  struct { uint64_t ticket, submit_ns, enc_start_ns, open_idle_ns, commit_ns; int took; } tk_times[16];
  uint32_t n_tk_times;
  // Optional encode_failed / commit_checked veto / manual completion hooks for fault & order tests
  _Atomic int fail_next_encode;
  _Atomic int veto_next_commit;
  _Atomic int manual_complete;
  _Atomic int allow_fault;
} MockDev;

static void *md_fm_begin(void *ctx, int fresh_map) {
  MockDev *d = (MockDev *)ctx;
  if (fresh_map) {
    atomic_fetch_add_explicit(&d->fm_begin_fresh, 1u, memory_order_relaxed);
    return d->fake_map_q;
  }
  atomic_fetch_add_explicit(&d->fm_begin_nonfresh, 1u, memory_order_relaxed);
  return NULL;
}
static void md_fm_end(void *ctx, uint64_t ticket, int barrier, int used_map_q) {
  (void)ticket; (void)barrier;
  MockDev *d = (MockDev *)ctx;
  if (used_map_q) atomic_fetch_add_explicit(&d->fm_end_used, 1u, memory_order_relaxed);
  else atomic_fetch_add_explicit(&d->fm_end_hw0, 1u, memory_order_relaxed);
}

static void md_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  (void)barrier;
  MockDev *d = (MockDev *)self;
  d->cur_ticket = ticket;
  d->cur_has_jobs = 0u;
  d->cur_has_ops = 0u;
  if (d->n_begins < 8u && wait_ev) {
    memcpy(d->begin_waits[d->n_begins], wait_ev, sizeof d->begin_waits[0]);
    d->begin_hw[d->n_begins] = hw;
  }
  d->n_begins++;
}
static int md_jobs(void *self, const ExecConvert *jobs, uint32_t n) {
  (void)jobs; (void)n;
  MockDev *d = (MockDev *)self;
  d->cur_has_jobs = 1u;
  atomic_fetch_add_explicit(&d->jobs_calls, 1u, memory_order_relaxed);
  return 1;
}
static void md_ops(void *self, const ExecStream *s, const ExecEncoder *plan, uint32_t encoders,
                   uint32_t from, uint32_t to, uint32_t queue, uint64_t submission) {
  (void)s; (void)plan; (void)encoders; (void)from; (void)to; (void)queue; (void)submission;
  MockDev *d = (MockDev *)self;
  d->cur_has_ops = 1u;
  uint32_t slp = atomic_load_explicit(&g_mock_ops_sleep_us, memory_order_relaxed);
  if (slp > 0u) usleep(slp);
  atomic_fetch_add_explicit(&d->ops_calls, 1u, memory_order_relaxed);
}
static void md_commit(void *self);
static int md_encode_failed(void *self) {
  MockDev *d = (MockDev *)self;
  return atomic_exchange_explicit(&d->fail_next_encode, 0, memory_order_acq_rel) ? 1 : 0;
}
static int md_commit_checked(void *self) {
  MockDev *d = (MockDev *)self;
  if (atomic_exchange_explicit(&d->veto_next_commit, 0, memory_order_acq_rel)) {
    const uint64_t t = d->cur_ticket;
    execTicketEnded(d->e, t, 1, "mock commit veto", 0u, 0u);
    return 0;
  }
  md_commit(self);
  return 1;
}
static void md_commit(void *self) {
  MockDev *d = (MockDev *)self;
  const uint64_t t = d->cur_ticket;
  uint64_t sub_ns = 0ull, enc_ns = 0ull, open_idle_ns = 0ull;
  const int took = execTakeTicketTimesEx(d->e, t, &sub_ns, &enc_ns, &open_idle_ns);
  const uint64_t com_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&d->mu);
  if (d->n_tk_times < 16u) {
    d->tk_times[d->n_tk_times].ticket = t;
    d->tk_times[d->n_tk_times].submit_ns = sub_ns;
    d->tk_times[d->n_tk_times].enc_start_ns = enc_ns;
    d->tk_times[d->n_tk_times].open_idle_ns = open_idle_ns;
    d->tk_times[d->n_tk_times].commit_ns = com_ns;
    d->tk_times[d->n_tk_times].took = took;
    d->n_tk_times++;
  }
  pthread_mutex_unlock(&d->mu);
  if (d->cur_has_jobs && d->cur_has_ops) {
    atomic_store_explicit(&d->last_ticket_had_jobs_and_ops, 1u, memory_order_release);
  }
  atomic_fetch_add_explicit(&d->tickets_committed, 1u, memory_order_release);
  if (!atomic_load_explicit(&d->manual_complete, memory_order_acquire)) {
    // Complete synchronously so execDrain finishes cleanly without Metal threads.
    execTicketEnded(d->e, t, 0, NULL, 0u, 0u);
  }
}
static void md_post(void *self) {
  MockDev *d = (MockDev *)self;
  if (d->e) execFinish(d->e);
}
static void md_drop(void *self, ExecObject *o) { (void)self; (void)o; }
static void md_row(void *self, uint32_t row) { (void)self; (void)row; }
static void md_faults(void *self) { (void)self; }
static void md_destroy(void *self) { (void)self; }
static uint32_t md_hw_out(void *self, uint32_t hw) {
  MockDev *d = (MockDev *)self;
  return hw < EXEC_HW_QUEUES ? atomic_load_explicit(&d->fake_hw_out[hw], memory_order_seq_cst) : 0u;
}

static void md_on_ended(void *ctx, uint64_t ticket, int flags) { (void)ctx; (void)ticket; (void)flags; }
static void md_on_fault(void *ctx, const char *kind, const char *detail) {
  MockDev *d = (MockDev *)ctx;
  if (d && atomic_load_explicit(&d->allow_fault, memory_order_acquire)) return;
  fprintf(stderr, "UNEXPECTED EXEC FAULT: %s: %s\n", kind ? kind : "?", detail ? detail : "?");
  g_fail++;
}

static Exec *make_mock_exec(MockDev *md) {
  memset(md, 0, sizeof *md);
  pthread_mutex_init(&md->mu, NULL);
  ExecDev dev;
  memset(&dev, 0, sizeof dev);
  dev.self = md;
  dev.hw_queues = 3u;
  dev.begin = md_begin;
  dev.jobs = md_jobs;
  dev.ops = md_ops;
  dev.commit = md_commit;
  dev.post = md_post;
  dev.drop = md_drop;
  dev.row = md_row;
  dev.faults = md_faults;
  dev.destroy = md_destroy;
  dev.hw_outstanding = md_hw_out;
  dev.encode_failed = md_encode_failed;
  dev.commit_checked = md_commit_checked;
  ExecConfig cfg;
  memset(&cfg, 0, sizeof cfg);
  cfg.queues = 4u;
  cfg.view_rows = 64u;
  cfg.sampler_rows = 16u;
  cfg.ended = md_on_ended;
  cfg.fault = md_on_fault;
  cfg.ctx = md;
  ExecErr err = EXEC_OK;
  Exec *e = execMake(&dev, &g_mem, &cfg, &err);
  CHECK(e != NULL && err == EXEC_OK, "execMake succeeded (err=%d)", (int)err);
  md->e = e;
  execSetQueueType(e, 0u, EXEC_QUEUE_DIRECT);
  return e;
}

// Build a valid ExecStream containing `nops` EXEC_OP_BARRIER ops (no pipelines/buffers needed, passes execCheckAll).
static ExecStream make_nop_stream(uint32_t nops, ExecOp **out_ops, ExecBarrier **out_bar) {
  ExecOp *ops = calloc(nops, sizeof *ops);
  ExecBarrier *bar = calloc(1, sizeof *bar);
  assert(ops && bar);
  bar[0] = (ExecBarrier){.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
  for (uint32_t i = 0; i < nops; i++) ops[i] = (ExecOp){EXEC_OP_BARRIER, 0u};
  *out_ops = ops;
  *out_bar = bar;
  ExecStream s;
  memset(&s, 0, sizeof s);
  s.version = EXEC_VERSION;
  s.nops = nops;
  s.ops = ops;
  s.nbarriers = 1u;
  s.barriers = bar;
  return s;
}

// Test 1: Pure predicates in exec_batch_idle.h
static void test_batch_idle_predicates(void) {
  // Eligibility gate: every single negative condition blocks.
  CHECK(xnBatchIdleEligible(1, 0u, 1u, 0, 0) == 1, "all conditions satisfied -> eligible");
  CHECK(xnBatchIdleEligible(0, 0u, 1u, 0, 0) == 0, "closed batch blocks");
  CHECK(xnBatchIdleEligible(1, 1u, 1u, 0, 0) == 0, "hw1 blocks");
  CHECK(xnBatchIdleEligible(1, 2u, 1u, 0, 0) == 0, "hw2 blocks");
  CHECK(xnBatchIdleEligible(1, 0u, 0u, 0, 0) == 0, "nsubs==0 blocks (never splits CONVERT from SUBMIT)");
  CHECK(xnBatchIdleEligible(1, 0u, 1u, 1, 0) == 0, "up_maint blocks");
  CHECK(xnBatchIdleEligible(1, 0u, 1u, 0, 1) == 0, "rec_on blocks");

}

// Test 2: Live exec.c TicketBatch idle-flush behavior with mock ExecDev
static void test_live_batch_idle_flush(void) {
  // (a) hw0 idle: two 80-op SUBMITs queued in execBatchBegin..End -> pre-flush splits into 2 tickets.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store(&md.fake_hw_out[0], 0u);
    ExecOp *ops1 = NULL, *ops2 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL;
    ExecStream s1 = make_nop_stream(80u, &ops1, &b1);
    ExecStream s2 = make_nop_stream(80u, &ops2, &b2);
    execBatchBegin(e);
    execSubmit(e, 0u, &s1);
    execSubmit(e, 0u, &s2);
    execBatchEnd(e);
    execDrain(e);
    uint64_t pre = 0, post = 0;
    uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
    const uint32_t tk = atomic_load(&md.tickets_committed);
    CHECK(tk == 2u && tot >= 1u && pre >= 1u,
          "idle hw0 2x80-op submits flush early (tickets=%u tot=%llu pre=%llu post=%llu)",
          tk, (unsigned long long)tot, (unsigned long long)pre, (unsigned long long)post);
    execDestroy(e);
    free(ops1); free(b1); free(ops2); free(b2);
  }
  // (b) hw0 busy (hw_out == 1): two 80-op SUBMITs queued in execBatchBegin..End -> coalesced into 1 ticket.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store(&md.fake_hw_out[0], 1u);
    ExecOp *ops1 = NULL, *ops2 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL;
    ExecStream s1 = make_nop_stream(80u, &ops1, &b1);
    ExecStream s2 = make_nop_stream(80u, &ops2, &b2);
    execBatchBegin(e);
    execSubmit(e, 0u, &s1);
    execSubmit(e, 0u, &s2);
    execBatchEnd(e);
    execDrain(e);
    uint64_t pre = 0, post = 0;
    uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
    const uint32_t tk = atomic_load(&md.tickets_committed);
    CHECK(tk == 1u && tot == 0u,
          "busy hw0 2x80-op submits coalesce into 1 ticket (tickets=%u tot=%llu)", tk, (unsigned long long)tot);
    execDestroy(e);
    free(ops1); free(b1); free(ops2); free(b2);
  }
  // (c) hw0 idle, heavy 150-op SUBMIT + 10-op SUBMIT -> post-SUBMIT flush fires on first stream.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store(&md.fake_hw_out[0], 0u);
    ExecOp *ops1 = NULL, *ops2 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL;
    ExecStream s1 = make_nop_stream(150u, &ops1, &b1);
    ExecStream s2 = make_nop_stream(10u, &ops2, &b2);
    execBatchBegin(e);
    execSubmit(e, 0u, &s1);
    execSubmit(e, 0u, &s2);
    execBatchEnd(e);
    execDrain(e);
    uint64_t pre = 0, post = 0;
    uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
    const uint32_t tk = atomic_load(&md.tickets_committed);
    CHECK(tk == 2u && post >= 1u && tot >= 1u,
          "idle hw0 150-op + 10-op submits fire post-flush (tickets=%u tot=%llu pre=%llu post=%llu)",
          tk, (unsigned long long)tot, (unsigned long long)pre, (unsigned long long)post);
    execDestroy(e);
    free(ops1); free(b1); free(ops2); free(b2);
  }
  // (d) CONVERT followed by SUBMIT on idle hw0: nsubs==0 when SUBMIT arrives -> never splits CONVERT from SUBMIT.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store(&md.fake_hw_out[0], 0u);
    ExecObject tex_obj;
    memset(&tex_obj, 0, sizeof tex_obj);
    tex_obj.kind = EXEC_TEXTURE;
    tex_obj.width = 64u; tex_obj.height = 64u; tex_obj.levels = 1u; tex_obj.slices = 1u;
    ExecHandle th = execAdd(e, &tex_obj);
    CHECK(th != 0u, "execAdd texture handle");
    ExecConvert jobs[2];
    memset(jobs, 0, sizeof jobs);
    jobs[0].texture = th; jobs[0].va = MEM_LO; jobs[0].bytes = 4096u;
    jobs[1].texture = th; jobs[1].va = MEM_LO + 4096u; jobs[1].bytes = 4096u;
    ExecOp *ops1 = NULL; ExecBarrier *b1 = NULL;
    ExecStream s1 = make_nop_stream(80u, &ops1, &b1);
    execBatchBegin(e);
    execConvert(e, jobs, 2u);
    execSubmit(e, 0u, &s1);
    execBatchEnd(e);
    execDrain(e);
    uint64_t pre = 0, post = 0;
    uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
    const uint32_t tk = atomic_load(&md.tickets_committed);
    const uint32_t both = atomic_load(&md.last_ticket_had_jobs_and_ops);
    CHECK(tk == 1u && both == 1u && tot == 0u,
          "CONVERT + SUBMIT on idle hw0 stays in 1 ticket (tickets=%u both=%u tot=%llu)",
          tk, both, (unsigned long long)tot);
    execDestroy(e);
    free(ops1); free(b1);
  }
  // (g) a SUBMIT with several encoders stays 1 ticket.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store(&md.fake_hw_out[0], 0u);
    ExecObject cs_obj, rt_obj;
    memset(&cs_obj, 0, sizeof cs_obj);
    cs_obj.kind = EXEC_PIPE_COMPUTE;
    cs_obj.group[0] = 64u; cs_obj.group[1] = 1u; cs_obj.group[2] = 1u;
    ExecHandle cs_h = execAdd(e, &cs_obj);
    memset(&rt_obj, 0, sizeof rt_obj);
    rt_obj.kind = EXEC_TEXTURE;
    rt_obj.usage = 4u;
    rt_obj.width = 64u; rt_obj.height = 64u; rt_obj.levels = 1u; rt_obj.slices = 1u;
    ExecHandle rt_h = execAdd(e, &rt_obj);
    const uint32_t nops = 500u;
    ExecOp *ops = calloc(nops, sizeof *ops);
    ExecDispatch *disps = calloc(1, sizeof *disps);
    ExecBind *binds = calloc(1, sizeof *binds);
    ExecPass *passes = calloc(1, sizeof *passes);
    assert(ops && disps && binds && passes);
    disps[0].pipeline = cs_h; disps[0].bind = 0u;
    disps[0].count[0] = 1u; disps[0].count[1] = 1u; disps[0].count[2] = 1u;
    passes[0].color[0].texture = rt_h;
    passes[0].color[0].load = EXEC_LOAD;
    passes[0].width = 64u; passes[0].height = 64u;
    for (uint32_t k = 0; k < nops; k++) ops[k] = (ExecOp){EXEC_OP_DISPATCH, 0u};
    ops[260u] = (ExecOp){EXEC_OP_PASS, 0u};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION;
    s.nops = nops; s.ops = ops;
    s.ndispatches = 1u; s.dispatches = disps;
    s.nbinds = 1u; s.binds = binds;
    s.npasses = 1u; s.passes = passes;
    execSubmit(e, 0u, &s);
    execDrain(e);
    const uint32_t tk = atomic_load(&md.tickets_committed);
    CHECK(tk == 1u, "a multi-encoder SUBMIT stays in 1 ticket (tickets=%u)", tk);
    execDestroy(e);
    free(ops); free(disps); free(binds); free(passes);
  }
  // (i) execSetFreshMapHooks sends pure MAP_NARROW_FRESH edits to fake_map_q without raising edit_sync_ticket (so compute on hardware queue 1 does
  // not wait for queue 0), while live unmaps go to queue 0 and DO raise it.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
    int fake_map_sentinel = 0x51a7;
    md.fake_map_q = &fake_map_sentinel;
    execSetFreshMapHooks(e, md_fm_begin, md_fm_end, &md);
    // Warm up committed > 0 so map_run_narrow is eligible (e->committed == 0 always falls back to hw0).
    ExecOp *wops = NULL; ExecBarrier *wbar = NULL;
    ExecStream ws = make_nop_stream(4u, &wops, &wbar);
    execSubmit(e, 0u, &ws);
    execDrain(e);
    // 1. Fresh map at VA >= MEM_LO + MOCK_PAGES*MEM_PAGE (memGpuPageAt == MEM_NONE -> MAP_NARROW_FRESH!).
    g_mock_submit_barrier = 1;
    g_last_submit_q = NULL;
    ExecMap fm = {.va = MEM_LO + (uint64_t)MOCK_PAGES * MEM_PAGE, .first_page = 0u, .pages = 1u};
    uint32_t fp = 0u;
    CHECK(execMapAsync(e, &fm, 1u, &fp, 1u, NULL, NULL) == 1, "execMapAsync fresh succeeded");
    execDrain(e);
    CHECK(atomic_load(&md.fm_begin_fresh) == 1u && atomic_load(&md.fm_end_used) == 1u &&
          g_last_submit_q == &fake_map_sentinel,
          "fresh map routed to mapQ (begin_fresh=%u end_used=%u q_match=%d)",
          atomic_load(&md.fm_begin_fresh), atomic_load(&md.fm_end_used), g_last_submit_q == &fake_map_sentinel);
    // Subsequent HW1 compute submit must not see hw0 edit_sync_ticket bumped by the fresh mapQ ticket.
    g_mock_submit_barrier = 0;
    uint32_t idx_before_hw1 = md.n_begins;
    ExecOp *cops = NULL; ExecBarrier *cbar = NULL;
    ExecStream cs = make_nop_stream(4u, &cops, &cbar);
    execSubmit(e, 1u, &cs);
    execDrain(e);
    CHECK(idx_before_hw1 < 8u && md.begin_hw[idx_before_hw1] == 1u && md.begin_waits[idx_before_hw1][0] == 0ull,
          "HW1 compute after mapQ fresh map does NOT serialize behind hw0 (hw=%u wait_hw0=%llu)",
          idx_before_hw1 < 8u ? md.begin_hw[idx_before_hw1] : 99u,
          idx_before_hw1 < 8u ? (unsigned long long)md.begin_waits[idx_before_hw1][0] : 999ull);
    // 2. Live unmap (pages[0] == MEM_NONE -> not fresh!) must route to hw0 and bump edit_sync_ticket.
    g_mock_submit_barrier = 1;
    g_last_submit_q = (void *)0xdead;
    ExecMap um = {.va = MEM_LO, .first_page = 0u, .pages = 1u};
    uint32_t up = MEM_NONE;
    CHECK(execMapAsync(e, &um, 1u, &up, 1u, NULL, NULL) == 1, "execMapAsync unmap succeeded");
    execDrain(e);
    CHECK(atomic_load(&md.fm_begin_nonfresh) == 1u && atomic_load(&md.fm_end_hw0) == 1u &&
          g_last_submit_q == NULL,
          "non-fresh unmap routed to hw0 (begin_nonfresh=%u end_hw0=%u q_hw0=%d)",
          atomic_load(&md.fm_begin_nonfresh), atomic_load(&md.fm_end_hw0), g_last_submit_q == NULL);
    // Subsequent HW1 compute submit must wait on hw0's edit_sync_ticket from the live unmap.
    g_mock_submit_barrier = 0;
    uint32_t idx_after_unmap = md.n_begins;
    execSubmit(e, 1u, &cs);
    execDrain(e);
    CHECK(idx_after_unmap < 8u && md.begin_hw[idx_after_unmap] == 1u && md.begin_waits[idx_after_unmap][0] > 0ull,
          "HW1 compute after hw0 unmap waits on hw0 edit_sync_ticket (hw=%u wait_hw0=%llu)",
          idx_after_unmap < 8u ? md.begin_hw[idx_after_unmap] : 99u,
          idx_after_unmap < 8u ? (unsigned long long)md.begin_waits[idx_after_unmap][0] : 0ull);
    execDestroy(e);
    free(wops); free(wbar); free(cops); free(cbar);
  }
}

// Test 3: execNbResolveEx out_raw_v / out_raw_ok bit-for-bit parity with execNbReadGuestDesc
static uint8_t g_nb_upload[16384];
static uint64_t g_nb_up_off = 0u;
static void *nb_test_alloc(void *ud, uint64_t bytes, uint64_t align, uint64_t *out_gpu) {
  (void)ud;
  if (!align) align = 16u;
  uint64_t off = (g_nb_up_off + align - 1ull) & ~(align - 1ull);
  if (off + bytes > sizeof g_nb_upload) return NULL;
  g_nb_up_off = off + bytes;
  *out_gpu = 0x200000000ull + off;
  return g_nb_upload + off;
}

static void write_guest_dwords(uint64_t va, const uint32_t *w, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    uint64_t a = va + (uint64_t)k * 4ull;
    uint32_t p = memGpuPageAt(&g_mem, a);
    assert(p != MEM_NONE);
    memcpy(g_mem.pages[p] + (a & (MEM_PAGE - 1ull)), &w[k], 4u);
  }
}

static void test_nb_raw_v_cache(void) {
  mock_mem_init();
  g_nb_up_off = 0u;

  const uint64_t desc_base = MEM_LO + 0x10000ull; // page 1
  const uint32_t heap_hi = (uint32_t)(desc_base >> 32);
  const uint32_t base_lo = (uint32_t)(desc_base & 0xffffffffu);

  // Place descriptors at distinct offsets (including one straddling the page 1 -> page 2 boundary!).
  const uint32_t w_cb[4]    = {0x12340000u, 0x00000080u, 0x00000400u, 0x00020000u};
  const uint32_t w_buf0[4]  = {0x20000000u, (16u << 16) | 0x0080u, 256u, 0x00000000u}; // linear structured
  const uint32_t w_buf1[4]  = {0x30000000u, (1u << 31) | 0x0080u, 128u, (2u << 28)};   // swizzled non-linear
  const uint32_t w_buf2[4]  = {0u, 0u, 0u, 0u};                                         // null buffer
  const uint32_t w_buf3[4]  = {0x40001234u, 0x00000081u, 1024u, (3u << 28)};            // cross-page raw V#
  const uint32_t w_view[8]  = {0x54230001u, 0x11111111u, 0x22222222u, 0x33333333u,
                               1u, 7u, ~1u, 0x77777777u};                               // T# view row 1 gen 7
  const uint32_t w_samp[4]  = {0x5e000001u, ~0x5e000001u, 0u, 0u};                      // S# sampler row 1

  write_guest_dwords(desc_base + 0x00u, w_cb, 4u);
  write_guest_dwords(desc_base + 0x40u, w_buf0, 4u);
  write_guest_dwords(desc_base + 0x80u, w_buf1, 4u);
  write_guest_dwords(desc_base + 0xc0u, w_buf2, 4u);
  // Cross-page V# straddling end of page 1 (MEM_PAGE - 8) into page 2.
  const uint32_t xpage_off = MEM_PAGE - 8u;
  write_guest_dwords(desc_base + xpage_off, w_buf3, 4u);
  write_guest_dwords(desc_base + 0x100u, w_view, 8u);
  write_guest_dwords(desc_base + 0x140u, w_samp, 4u);

  GpuViewRow vshadow[4];
  memset(vshadow, 0, sizeof vshadow);
  vshadow[1].generation = 7u;
  vshadow[1].read = 0xaaaa1111ull;
  vshadow[1].write = 0xbbbb2222ull;
  GpuSamplerRow srows[4];
  memset(srows, 0, sizeof srows);
  srows[1].generation = 1u;
  srows[1].sampler = 0xcccc3333ull;
  srows[1].compare = 0xdddd4444ull;

  uint32_t user_words[4] = {base_lo, base_lo + xpage_off, 0u, 0u};
  ExecStream s;
  memset(&s, 0, sizeof s);
  s.upload = (const uint8_t *)user_words;
  s.upload_bytes = sizeof user_words;
  ExecBind b;
  memset(&b, 0, sizeof b);
  b.view_heap = ((uint64_t)heap_hi << 32);
  b.compute.user_at = 0u;
  b.compute.user_words = 4u;

  ExecBindSlot slots[7] = {
    {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_CB,      .first_byte = 0x00u},
    {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER,  .first_byte = 0x40u},
    {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER,  .first_byte = 0x80u},
    {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER,  .first_byte = 0xc0u},
    {.user_word = 1u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_BUFFER,  .first_byte = 0x00u},
    {.user_word = 0u, .space = BIND_SPACE_RESOURCE, .opcode_class = BIND_OP_VIEW,    .first_byte = 0x100u},
    {.user_word = 0u, .space = BIND_SPACE_SAMPLER,  .opcode_class = BIND_OP_SAMPLER, .first_byte = 0x140u},
  };

  // (a) Full capacity: all CB / BUFFER slots cached bit-for-bit identically to execNbReadGuestDesc; VIEW/SAMPLER ok==0.
  uint32_t raw_v[16][4];
  uint8_t raw_ok[16];
  memset(raw_v, 0xaa, sizeof raw_v);
  memset(raw_ok, 0x55, sizeof raw_ok);
  ExecNbCtx ctx = {
    .mem = &g_mem,
    .view_shadow = vshadow,
    .view_rows = 4u,
    .samplers = srows,
    .sampler_rows = 4u,
    .alloc_upload = nb_test_alloc,
    .out_raw_v = raw_v,
    .out_raw_ok = raw_ok,
    .raw_v_cap = 16u,
  };
  uint64_t root_gpu = 0ull;
  NativeSlot *slots_cpu = NULL;
  ExecBindResult r = execNbResolveEx(&ctx, &b, &b.compute, &s, slots, 7u, &root_gpu, &slots_cpu, NULL);
  CHECK(r == EXEC_BIND_OK && slots_cpu != NULL, "execNbResolveEx succeeded");
  for (uint32_t i = 0; i < 7u; i++) {
    const int expect_ok = (slots[i].opcode_class == BIND_OP_CB || slots[i].opcode_class == BIND_OP_BUFFER) ? 1 : 0;
    CHECK(raw_ok[i] == (uint8_t)expect_ok, "slot %u raw_ok=%u expected=%d", i, raw_ok[i], expect_ok);
    if (expect_ok) {
      uint32_t ref[4] = {0, 0, 0, 0};
      int rok = execNbReadGuestDesc(&ctx, &b, &b.compute, &s, slots[i].user_word, slots[i].first_byte, ref, 4u);
      CHECK(rok == 1 && memcmp(raw_v[i], ref, 16u) == 0,
            "slot %u cached V# matches execNbReadGuestDesc bit-for-bit", i);
    }
  }

  // (b) Truncated capacity (raw_v_cap = 3 < nslots = 7): only slots 0..2 written, canary beyond cap untouched.
  uint32_t small_v[4][4];
  uint8_t small_ok[4] = {0xeeu, 0xeeu, 0xeeu, 0x77u};
  memset(small_v, 0x5au, sizeof small_v);
  ctx.out_raw_v = small_v;
  ctx.out_raw_ok = small_ok;
  ctx.raw_v_cap = 3u;
  r = execNbResolveEx(&ctx, &b, &b.compute, &s, slots, 7u, &root_gpu, &slots_cpu, NULL);
  CHECK(r == EXEC_BIND_OK, "execNbResolveEx with raw_v_cap=3 succeeded");
  CHECK(small_ok[0] == 1u && small_ok[1] == 1u && small_ok[2] == 1u && small_ok[3] == 0x77u,
        "raw_v_cap=3 populates 0..2 and leaves sentinel byte [3] untouched");
  CHECK(memcmp(small_v[0], w_cb, 16u) == 0 && memcmp(small_v[1], w_buf0, 16u) == 0 &&
        memcmp(small_v[2], w_buf1, 16u) == 0 && small_v[3][0] == 0x5a5a5a5au,
        "raw_v_cap=3 values exact and sentinel slot [3] untouched");
}

static void test_starve_attribution_tsan(void) {
  const uint64_t MS = 1000000ull;
  // Pure arithmetic cases (guest-late, encode-late, mixed queue-wait+encode-late, zero-starve).
  {
    const ExecStarveAttr g = execStarveAttributeEx(10 * MS, 14 * MS, 14100000ull, 15 * MS, 15100000ull, 0ull);
    CHECK(g.guest_late_ns == 4 * MS && g.queue_wait_ns == 100000ull &&
          g.encode_late_ns == 900000ull && g.metal_sched_ns == 100000ull,
          "pure guest-late attribution exact");
    const ExecStarveAttr e = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 13 * MS, 13100000ull, 0ull);
    CHECK(e.guest_late_ns == 0ull && e.queue_wait_ns == 0ull &&
          e.encode_late_ns == 3 * MS && e.metal_sched_ns == 100000ull,
          "pure encode-late attribution exact");
    const ExecStarveAttr m = execStarveAttributeEx(10 * MS, 9 * MS, 11500000ull, 13 * MS, 13200000ull, 0ull);
    CHECK(m.guest_late_ns == 0ull && m.queue_wait_ns == 1500000ull &&
          m.encode_late_ns == 1500000ull && m.metal_sched_ns == 200000ull,
          "mixed queue-wait + encode-late attribution exact");
    const ExecStarveAttr z = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 9 * MS, 10 * MS, 0ull);
    CHECK(z.total_gap_ns == 0ull && z.cpu_starve_ns == 0ull && z.guest_late_ns == 0ull &&
          z.queue_wait_ns == 0ull && z.encode_late_ns == 0ull && z.metal_sched_ns == 0ull,
          "zero-starve attribution all zero");
    // Gaps under 50 us still add up over the kinds of idle time.
    const ExecStarveAttr s = execStarveAttributeEx(10 * MS, 10010000ull, 10025000ull, 10040000ull, 10045000ull, 0ull);
    CHECK(s.cpu_starve_ns == 40000ull && s.total_gap_ns == 45000ull &&
          s.guest_late_ns + s.queue_wait_ns + s.encode_late_ns == s.cpu_starve_ns &&
          s.cpu_starve_ns + s.metal_sched_ns == s.total_gap_ns,
          "sub-50us gap attribution sums exactly");
  }
  // Real threads in exec.c: ticket 1 sleeps 5 ms in md_ops; s2 is submitted while ticket 1 is encoded -> ticket 2 must see submit_ns < enc_start_ns
  // with queue_wait >= 1 ms when prev_end == submit_ns.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    ExecOp op = {.op = EXEC_OP_BARRIER, .at = 0u};
    ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
    ExecStream s1 = {.version = EXEC_VERSION, .nops = 1u, .ops = &op, .nbarriers = 1u, .barriers = &bar};
    ExecStream s2 = s1;
    atomic_store_explicit(&g_mock_ops_sleep_us, 5000u, memory_order_release);
    assert(execSubmit(e, 0u, &s1) != 0);
    usleep(1000); // let exec thread begin encoding ticket 1
    // Submit s2 with EXEC_TIMES so it cannot coalesce into ticket 1 and must wait in queue until ticket 1 commits.
    s2.flags = EXEC_TIMES;
    assert(execSubmit(e, 0u, &s2) != 0);
    execDrain(e);
    atomic_store_explicit(&g_mock_ops_sleep_us, 0u, memory_order_release);
    pthread_mutex_lock(&md.mu);
    const uint32_t nt = md.n_tk_times;
    const uint64_t t1_sub = nt > 0u ? md.tk_times[0].submit_ns : 0ull;
    const uint64_t t1_enc = nt > 0u ? md.tk_times[0].enc_start_ns : 0ull;
    const uint64_t t1_com = nt > 0u ? md.tk_times[0].commit_ns : 0ull;
    const int t1_took     = nt > 0u ? md.tk_times[0].took : 0;
    const uint64_t t2_sub = nt > 1u ? md.tk_times[1].submit_ns : 0ull;
    const uint64_t t2_enc = nt > 1u ? md.tk_times[1].enc_start_ns : 0ull;
    const uint64_t t2_com = nt > 1u ? md.tk_times[1].commit_ns : 0ull;
    const int t2_took     = nt > 1u ? md.tk_times[1].took : 0;
    pthread_mutex_unlock(&md.mu);
    CHECK(nt == 2u && t1_took == 1 && t2_took == 1, "live TSan captured 2 hw0 tickets (nt=%u)", nt);
    CHECK(t1_sub > 0ull && t1_sub <= t1_enc && t1_enc <= t1_com, "ticket 1 timestamps monotonic");
    CHECK(t2_sub > 0ull && t2_sub <= t2_enc && t2_enc <= t2_com, "ticket 2 timestamps monotonic");
    CHECK(t2_enc > t2_sub && (t2_enc - t2_sub) >= 1000000ull,
          "ticket 2 sat in exec queue behind ticket 1 (qwait=%llu ns)",
          (unsigned long long)(t2_enc > t2_sub ? t2_enc - t2_sub : 0ull));
    const ExecStarveAttr q = execStarveAttributeEx(t2_sub, t2_sub, t2_enc, t2_com, t2_com + 200000ull, 0ull);
    CHECK(q.guest_late_ns == 0ull && q.queue_wait_ns == (t2_enc - t2_sub) &&
          q.encode_late_ns == (t2_com - t2_enc) && q.metal_sched_ns == 200000ull,
          "live queue-wait + encode-late attribution exact");
    execDestroy(e);
    pthread_mutex_destroy(&md.mu);
  }
}

static void test_poke_and_starve_tsan(void) {
  // (1) execPokeHw0Idle(e) wakes a sleeping open SUBMIT batch of hardware queue 0 as soon as hw0_out drops from 1 to 0, and flushes it before
  // execBatchEnd.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store_explicit(&md.fake_hw_out[0], 1u, memory_order_seq_cst);
    ExecOp *ops = NULL; ExecBarrier *bar = NULL;
    // 80 ops: above hw0_out==0 pre-flush threshold (64), below hw0_out==1 runway threshold (256).
    ExecStream s1 = make_nop_stream(80u, &ops, &bar);
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s1) != 0);
    execPoke(e);
    // Wait until exec thread has encoded s1 into the open hw0 batch and entered open-batch sleep.
    uint64_t wait_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (atomic_load_explicit(&md.ops_calls, memory_order_acquire) < 1u &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - wait_t0 < 200000000ull) {
      usleep(20);
    }
    CHECK(atomic_load_explicit(&md.ops_calls, memory_order_acquire) == 1u,
          "exec encoded s1 into open hw0 batch");
    // Give exec thread a brief moment to enter pthread_cond_timedwait_relative_np (well below 800us runway).
    usleep(80);
    CHECK(atomic_load_explicit(&md.tickets_committed, memory_order_acquire) == 0u,
          "open hw0 batch still held while hw0_out==1 and <0.8ms");
    // Simulate hw0 draining 1 -> 0 and poking execPokeHw0Idle(e) from Metal completion handler.
    const uint64_t poke_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    atomic_store_explicit(&md.fake_hw_out[0], 0u, memory_order_seq_cst);
    execPokeHw0Idle(e);
    while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 1u &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - poke_t0 < 50000000ull) {
      // spin tightly to measure exact wake->flush latency
    }
    const uint64_t poke_lat_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - poke_t0;
    CHECK(atomic_load_explicit(&md.tickets_committed, memory_order_acquire) == 1u,
          "execPokeHw0Idle flushed open hw0 batch BEFORE execBatchEnd (lat=%llu ns, wakes=%llu)",
          (unsigned long long)poke_lat_ns, (unsigned long long)execHw0PokeWakes(e));
    // From wake to flush must take well below the safety time-out of 200 us (1500 us are allowed under TSan; poke_wakes >= 1, or a flush under 200 us
    // that needed no wake).
    CHECK(execHw0PokeWakes(e) >= 1ull || poke_lat_ns < 200000ull,
          "poke woke sleeping exec thread directly or closed race immediately (wakes=%llu lat=%llu ns)",
          (unsigned long long)execHw0PokeWakes(e), (unsigned long long)poke_lat_ns);
    execBatchEnd(e);
    execDrain(e);
    pthread_mutex_lock(&md.mu);
    const uint64_t open_idle = md.n_tk_times > 0u ? md.tk_times[0].open_idle_ns : 0ull;
    pthread_mutex_unlock(&md.mu);
    CHECK(open_idle > 0ull, "open_idle_ns recorded non-zero open-batch sleep (%llu ns)",
          (unsigned long long)open_idle);
    execDestroy(e);
    pthread_mutex_destroy(&md.mu);
    free(ops); free(bar);
  }
  // (3) starve_note keeps its chain across empty tickets (ge == 0.0), and the open_idle kind is exact.
  {
    ExecStarveChain ch;
    memset(&ch, 0, sizeof ch);
    uint64_t prev_end_ns = 0ull;
    // seq 1: real GPU ticket [10.0s, 11.0s] -> seeds last_end=11.0 (first ticket untimed)
    CHECK(execStarveChainStep(&ch, 1u, 10000000000ull, 10.0, 11.0, &prev_end_ns) == 0,
          "chain seq1 seeds last_end");
    CHECK(ch.last_seq == 1u && ch.last_end == 11.0 && ch.untimed == 1u, "chain after seq1");
    // seq 2 & seq 3: in-order empty tickets (ge == 0.0) -> must preserve last_end == 11.0.
    CHECK(execStarveChainStep(&ch, 2u, 11100000000ull, 0.0, 0.0, &prev_end_ns) == 0,
          "chain seq2 empty");
    CHECK(ch.last_seq == 2u && ch.last_end == 11.0 && ch.untimed == 2u,
          "chain preserves last_end across empty ticket seq2");
    CHECK(execStarveChainStep(&ch, 3u, 11200000000ull, 0.0, 0.0, &prev_end_ns) == 0,
          "chain seq3 empty");
    CHECK(ch.last_seq == 3u && ch.last_end == 11.0 && ch.untimed == 3u,
          "chain preserves last_end across consecutive empty ticket seq3");
    // seq 4: real GPU ticket [11.5s, 12.0s] -> must link to 11.0s (not dropped)
    CHECK(execStarveChainStep(&ch, 4u, 11400000000ull, 11.5, 12.0, &prev_end_ns) == 1,
          "chain seq4 links across empty tickets!");
    CHECK(prev_end_ns == 11000000000ull && ch.tickets == 1u && ch.last_end == 12.0,
          "chain seq4 prev_end exact (11.0s)");
    // seq 6 (unordered jump over missing seq 5) with ge == 0.0 -> must zero last_end so seq 7 never fabricates a gap.
    CHECK(execStarveChainStep(&ch, 6u, 12100000000ull, 0.0, 0.0, &prev_end_ns) == 0,
          "chain seq6 unordered empty");
    CHECK(ch.unordered == 1u && ch.last_seq == 6u && ch.last_end == 0.0,
          "chain zeroes last_end on unordered empty jump");
    CHECK(execStarveChainStep(&ch, 7u, 13000000000ull, 13.0, 14.0, &prev_end_ns) == 0,
          "chain seq7 re-seeds after unordered empty");
    CHECK(execStarveChainStep(&ch, 8u, 14300000000ull, 14.5, 15.0, &prev_end_ns) == 1 &&
          prev_end_ns == 14000000000ull && ch.tickets == 2u,
          "chain seq8 links onto seq7");

    // 5-way attribution with open_idle_ns (normal + clamped):
    const uint64_t MS = 1000000ull;
    const ExecStarveAttr a = execStarveAttributeEx(10 * MS, 11 * MS, 11500000ull, 14 * MS, 14200000ull, 1800000ull);
    CHECK(a.guest_late_ns == 1000000ull && a.queue_wait_ns == 500000ull &&
          a.open_idle_ns == 1800000ull && a.encode_late_ns == 700000ull && a.metal_sched_ns == 200000ull,
          "5-way open_idle attribution exact");
    CHECK(a.guest_late_ns + a.queue_wait_ns + a.open_idle_ns + a.encode_late_ns == a.cpu_starve_ns &&
          a.cpu_starve_ns + a.metal_sched_ns == a.total_gap_ns,
          "5-way partition sums exactly to cpu_starve_ns and total_gap_ns");
    // Clamped: open_idle_ns (3ms) > raw encode span (1ms) -> open_idle clamps to 1ms, encode_late == 0 (no underflow)
    const ExecStarveAttr c = execStarveAttributeEx(10 * MS, 6 * MS, 6500000ull, 11 * MS, 11100000ull, 3 * MS);
    CHECK(c.guest_late_ns == 0ull && c.queue_wait_ns == 0ull &&
          c.open_idle_ns == 1000000ull && c.encode_late_ns == 0ull && c.metal_sched_ns == 100000ull &&
          c.guest_late_ns + c.queue_wait_ns + c.open_idle_ns + c.encode_late_ns == c.cpu_starve_ns,
          "open_idle clamps cleanly without underflow");
  }
}

typedef struct {
  _Atomic int fired;
  _Atomic int err;
  _Atomic uint32_t seq;
  _Atomic uint32_t *order_ctr;
} W21FenceCbRec;

static void w21_fence_cb_ex(void *ctx, int err) {
  W21FenceCbRec *r = (W21FenceCbRec *)ctx;
  if (r->order_ctr) atomic_store_explicit(&r->seq, atomic_fetch_add_explicit(r->order_ctr, 1u, memory_order_acq_rel) + 1u, memory_order_release);
  atomic_store_explicit(&r->err, err, memory_order_release);
  atomic_store_explicit(&r->fired, 1, memory_order_release);
}
static void w21_fence_cb_legacy(void *ctx) {
  W21FenceCbRec *r = (W21FenceCbRec *)ctx;
  if (r->order_ctr) atomic_store_explicit(&r->seq, atomic_fetch_add_explicit(r->order_ctr, 1u, memory_order_acq_rel) + 1u, memory_order_release);
  atomic_store_explicit(&r->fired, 1, memory_order_release);
}

static void test_signal_coalesce_tsan(void) {
  // (1) Coalescing SUBMIT -> SIGNAL -> SUBMIT -> SIGNAL into 1 batch & FIFO completion order.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
    uint64_t c1 = 0, c2 = 0;
    ExecFence *f1 = execFence(e, &c1);
    ExecFence *f2 = execFence(e, &c2);
    ExecOp *o1 = NULL, *o2 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL;
    ExecStream s1 = make_nop_stream(4u, &o1, &b1);
    ExecStream s2 = make_nop_stream(4u, &o2, &b2);
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s1) != 0);
    execSignal(e, 0u, f1, 10ull);
    assert(execSubmit(e, 0u, &s2) != 0);
    execSignal(e, 0u, f2, 20ull);
    execSignal(e, 0u, f1, 30ull);
    execBatchEnd(e);
    execDrain(e);
    ExecBatchSplitStats st;
    execBatchSplitStats(e, &st);
    const uint32_t tk = atomic_load_explicit(&md.tickets_committed, memory_order_acquire);
    CHECK(tk == 1u && st.sig_coal == 3ull && st.hw0_fence == 0ull,
          "1: SUBMIT->SIG->SUBMIT->SIG->SIG coalesced into 1 ticket (tk=%u coal=%llu fence=%llu)",
          tk, (unsigned long long)st.sig_coal, (unsigned long long)st.hw0_fence);
    CHECK(__atomic_load_n(&c1, __ATOMIC_ACQUIRE) == 30ull && __atomic_load_n(&c2, __ATOMIC_ACQUIRE) == 20ull,
          "1: both fences completed in FIFO order (c1=%llu c2=%llu)",
          (unsigned long long)c1, (unsigned long long)c2);
    execDestroy(e);
    pthread_mutex_destroy(&md.mu);
    free(o1); free(b1); free(o2); free(b2);
  }
  // (3) Queue 0: SUBMIT -> SIGNAL(f,1), held while the batch is open; queue 1: WAIT(f,1) -> SUBMIT: flushes on demand, no deadlock, and queue 1 waits
  // exactly for queue 0 (wait_ev[0]).
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
    atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
    // Warmup ticket 1 so HW1 routes to hw=1 (e->committed > 0).
    ExecOp *ow = NULL, *o0 = NULL, *o1 = NULL; ExecBarrier *bw = NULL, *b0 = NULL, *b1 = NULL;
    ExecStream sw = make_nop_stream(4u, &ow, &bw);
    ExecStream s0 = make_nop_stream(4u, &o0, &b0);
    ExecStream s1 = make_nop_stream(4u, &o1, &b1);
    assert(execSubmit(e, 0u, &sw) != 0);
    execDrain(e);
    uint64_t cf = 0;
    ExecFence *f = execFence(e, &cf);
    // Hold batch open via execBatchBegin, submit s0 + SIGNAL(f, 1) and wait until exec coalesces it.
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s0) != 0);
    execSignal(e, 0u, f, 1ull);
    execPoke(e);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
      ExecBatchSplitStats st; execBatchSplitStats(e, &st);
      if (st.sig_coal >= 1ull) break;
      usleep(20);
    }
    ExecBatchSplitStats st_mid; execBatchSplitStats(e, &st_mid);
    CHECK(st_mid.sig_coal == 1ull && atomic_load_explicit(&md.tickets_committed, memory_order_acquire) == 1u,
          "3: SIGNAL(f,1) coalesced while batch open (coal=%llu tk=%u)",
          (unsigned long long)st_mid.sig_coal, atomic_load_explicit(&md.tickets_committed, memory_order_acquire));
    // WAIT(f, 1) + SUBMIT on queue 1 while execBatchBegin is still OPEN: must flush queue 0 at once, release WAIT(f, 1) and encode queue 1's s1
    // (ops_calls == 3) before execBatchEnd.
    execWait(e, 1u, f, 1ull);
    assert(execSubmit(e, 1u, &s1) != 0);
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while ((atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 2u ||
            atomic_load_explicit(&md.ops_calls, memory_order_acquire) < 3u) &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) {
      usleep(50);
    }
    const uint32_t tk_before_end = atomic_load_explicit(&md.tickets_committed, memory_order_acquire);
    const uint32_t ops_before_end = atomic_load_explicit(&md.ops_calls, memory_order_acquire);
    execBatchEnd(e);
    execDrain(e);
    const uint32_t tk_after_end = atomic_load_explicit(&md.tickets_committed, memory_order_acquire);
    ExecBatchSplitStats st; execBatchSplitStats(e, &st);
    CHECK(tk_before_end >= 2u && ops_before_end == 3u && tk_after_end == 3u && st.sig_flush_wait >= 1ull,
          "3: cross-queue HW1 WAIT flushed coalesced HW0 SIGNAL & unblocked HW1 before execBatchEnd (tk_pre=%u ops_pre=%u tk_post=%u wait_flushes=%llu)",
          tk_before_end, ops_before_end, tk_after_end, (unsigned long long)st.sig_flush_wait);
    CHECK(md.n_begins >= 3u && md.begin_hw[1] == 0u && md.begin_hw[2] == 1u && md.begin_waits[2][0] >= 2ull,
          "3: HW1 ticket carries exact wait_ev[0]>=2 (hw=%u wait0=%llu)",
          md.n_begins >= 3u ? md.begin_hw[2] : 99u,
          md.n_begins >= 3u ? (unsigned long long)md.begin_waits[2][0] : 0ull);
    execDestroy(e);
    pthread_mutex_destroy(&md.mu);
    free(ow); free(bw); free(o0); free(b0); free(o1); free(b1);
  }
  // (4) CPU execFenceNotifyEx, execFenceNotify, AND execFenceHasFailure poll waking coalesced SIGNAL immediately.
  {
    MockDev md;
    Exec *e = make_mock_exec(&md);
    atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
    ExecOp *o1 = NULL, *o2 = NULL, *o3 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL, *b3 = NULL;
    ExecStream s1 = make_nop_stream(4u, &o1, &b1);
    ExecStream s2 = make_nop_stream(4u, &o2, &b2);
    ExecStream s3 = make_nop_stream(4u, &o3, &b3);
    // (4a) execFenceNotifyEx wakes coalesced SIGNAL before execBatchEnd
    uint64_t c1 = 0; ExecFence *f1 = execFence(e, &c1);
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s1) != 0);
    execSignal(e, 0u, f1, 1ull);
    execPoke(e);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
      ExecBatchSplitStats st; execBatchSplitStats(e, &st);
      if (st.sig_coal >= 1ull) break;
      usleep(20);
    }
    W21FenceCbRec rec1 = {0};
    int rc = execFenceNotifyEx(f1, 1ull, w21_fence_cb_ex, &rec1);
    CHECK(rc == 0, "4a: execFenceNotifyEx registered pending waiter (rc=%d)", rc);
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (!atomic_load_explicit(&rec1.fired, memory_order_acquire) &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) {
      usleep(50);
    }
    CHECK(atomic_load_explicit(&rec1.fired, memory_order_acquire) == 1 &&
          atomic_load_explicit(&rec1.err, memory_order_acquire) == 0 &&
          __atomic_load_n(&c1, __ATOMIC_ACQUIRE) == 1ull,
          "4a: execFenceNotifyEx flushed coalesced SIGNAL before execBatchEnd");
    execBatchEnd(e);
    execDrain(e);

    // (4b) execFenceNotify wakes a held SIGNAL before execBatchEnd
    uint64_t c2 = 0; ExecFence *f2 = execFence(e, &c2);
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s2) != 0);
    execSignal(e, 0u, f2, 2ull);
    execPoke(e);
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
      ExecBatchSplitStats st; execBatchSplitStats(e, &st);
      if (st.sig_coal >= 2ull) break;
      usleep(20);
    }
    W21FenceCbRec rec2 = {0};
    execFenceNotify(f2, 2ull, w21_fence_cb_legacy, &rec2);
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (!atomic_load_explicit(&rec2.fired, memory_order_acquire) &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) {
      usleep(50);
    }
    CHECK(atomic_load_explicit(&rec2.fired, memory_order_acquire) == 1 &&
          __atomic_load_n(&c2, __ATOMIC_ACQUIRE) == 2ull,
          "4b: legacy execFenceNotify flushed coalesced SIGNAL before execBatchEnd");
    execBatchEnd(e);
    execDrain(e);

    // (4c) execFenceHasFailure poll (ID3D12Fence::GetCompletedValue path) flushes coalesced SIGNAL before execBatchEnd.
    uint64_t c3 = 0; ExecFence *f3 = execFence(e, &c3);
    execBatchBegin(e);
    assert(execSubmit(e, 0u, &s3) != 0);
    execSignal(e, 0u, f3, 3ull);
    execPoke(e);
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
      ExecBatchSplitStats st; execBatchSplitStats(e, &st);
      if (st.sig_coal >= 3ull) break;
      usleep(20);
    }
    CHECK(execFenceHasFailure(f3) == 0, "4c: execFenceHasFailure reports healthy");
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (__atomic_load_n(&c3, __ATOMIC_ACQUIRE) < 3ull &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) {
      (void)execFenceHasFailure(f3);
      usleep(50);
    }
    ExecBatchSplitStats st; execBatchSplitStats(e, &st);
    CHECK(__atomic_load_n(&c3, __ATOMIC_ACQUIRE) == 3ull && st.sig_flush_cpu >= 3ull,
          "4c: execFenceHasFailure poll flushed coalesced SIGNAL before execBatchEnd (c3=%llu cpu_flushes=%llu)",
          (unsigned long long)c3, (unsigned long long)st.sig_flush_cpu);
    execBatchEnd(e);
    execDrain(e);
    execDestroy(e);
    pthread_mutex_destroy(&md.mu);
    free(o1); free(b1); free(o2); free(b2); free(o3); free(b3);
  }
  // (5) Failure & abort paths with coalesced signals: producer_failed, encode_failed, submit_halted veto, execFenceSet supersede.
  {
    // (5a) SUBMIT(ok) -> SIGNAL(f, 1) [held] -> FAIL_PRODUCER -> SIGNAL(f, 2):
    // f=1 must succeed, f=2 must fail with exact span (1, 2].
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      ExecOp *o1 = NULL; ExecBarrier *b1 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull);
      execQueueFailProducer(e, 0u);
      execSignal(e, 0u, f, 2ull);
      execBatchEnd(e);
      execDrain(e);
      CHECK(__atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 1ull &&
            execFenceFailed(f, 1ull) == 0 && execFenceFailed(f, 2ull) == 1,
            "5a: coalesced SIGNAL(1) succeeded and post-FAIL_PRODUCER SIGNAL(2) failed cleanly (cf=%llu f1=%d f2=%d)",
            (unsigned long long)cf, execFenceFailed(f, 1ull), execFenceFailed(f, 2ull));
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1);
    }
    // (5b) encode_failed == 1 on batch containing coalesced SIGNAL(f, 1) -> f=1 must fail cleanly.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
      atomic_store_explicit(&md.fail_next_encode, 1, memory_order_release);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      ExecOp *o1 = NULL; ExecBarrier *b1 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull);
      execBatchEnd(e);
      execDrain(e);
      W21FenceCbRec rec = {0};
      int rc = execFenceNotifyEx(f, 1ull, w21_fence_cb_ex, &rec);
      CHECK(rc == -1 && atomic_load_explicit(&rec.err, memory_order_acquire) == 1 &&
            execFenceFailed(f, 1ull) == 1 && __atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 0ull,
            "5b: encode_failed fails coalesced SIGNAL(1) cleanly (rc=%d cf=%llu)", rc, (unsigned long long)cf);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1);
    }
    // (5c) submit_halted / commit_checked veto with coalesced SIGNAL(f, 1) -> drains cleanly without hang.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.allow_fault, 1, memory_order_release);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
      atomic_store_explicit(&md.veto_next_commit, 1, memory_order_release);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      ExecOp *o1 = NULL; ExecBarrier *b1 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull);
      execBatchEnd(e);
      execDrain(e);
      CHECK(execFenceFailed(f, 1ull) == 1, "5c: commit veto/device-lost fails coalesced SIGNAL(1) and drains cleanly");
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1);
    }
    // (5d) CPU execFenceSet(f, 2) supersedes coalesced SIGNAL(f, 1) while batch is open -> no stale sync or cell clobber.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_release);
      ExecOp *ow = NULL, *o0 = NULL, *o1 = NULL; ExecBarrier *bw = NULL, *b0 = NULL, *b1 = NULL;
      ExecStream sw = make_nop_stream(4u, &ow, &bw);
      ExecStream s0 = make_nop_stream(4u, &o0, &b0);
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      assert(execSubmit(e, 0u, &sw) != 0);
      execDrain(e);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s0) != 0);
      execSignal(e, 0u, f, 1ull);
      execPoke(e);
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
        ExecBatchSplitStats st; execBatchSplitStats(e, &st);
        if (st.sig_coal >= 1ull) break;
        usleep(20);
      }
      execFenceSet(f, 2ull);
      execBatchEnd(e);
      execDrain(e);
      CHECK(__atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 2ull, "5d: coalesced SIGNAL(1) did not clobber CPU execFenceSet(2)");
      execWait(e, 1u, f, 2ull);
      assert(execSubmit(e, 1u, &s1) != 0);
      execDrain(e);
      CHECK(md.n_begins >= 3u && md.begin_hw[2] == 1u && md.begin_waits[2][0] < 2ull,
            "5d: superseded coalesced SIGNAL(1) did not pollute f->sync with HW0 ticket 2 (wait0=%llu)",
            md.n_begins >= 3u ? (unsigned long long)md.begin_waits[2][0] : 999ull);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(ow); free(bw); free(o0); free(b0); free(o1); free(b1);
    }
  }
  {
    // (7) A SIGNAL of the same fence on another queue must not overtake an earlier one that is held.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_seq_cst);
      atomic_store_explicit(&md.manual_complete, 1, memory_order_release);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      ExecOp *o1 = NULL; ExecBarrier *b1 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull); // deferred in b->signals[]
      execSignal(e, 1u, f, 2ull); // Queue B on same fence f: must flush Q0 batch first.
      execBatchEnd(e);
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 1u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
        usleep(50);
      }
      usleep(2000);
      // Ticket 1 has not completed yet: Queue B's SIGNAL(2) must not have overtaken Q0's SIGNAL(1).
      CHECK(__atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 0ull,
            "7: Q1 SIGNAL(2) did not overtake in-flight Q0 SIGNAL(1) (cf=%llu)", (unsigned long long)cf);
      execTicketEnded(e, 1ull, 0, NULL, 0u, 0u);
      execDrain(e);
      CHECK(__atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 2ull,
            "7: final cell == 2 after ordered completion (cf=%llu)", (unsigned long long)cf);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1);
    }
    // (8) A tiny submit + SIGNAL + a bounded execWaitIdleNoFault() before execBatchEnd(), on hardware queues 0 and 1.
    for (uint32_t qid = 0u; qid < 2u; qid++) {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
      atomic_store_explicit(&md.fake_hw_out[0], 0u, memory_order_seq_cst);
      ExecOp *ow = NULL, *o1 = NULL; ExecBarrier *bw = NULL, *b1 = NULL;
      ExecStream sw = make_nop_stream(4u, &ow, &bw);
      ExecStream s1 = make_nop_stream(2u, &o1, &b1);
      if (qid == 1u) { assert(execSubmit(e, 0u, &sw) != 0); execDrain(e); }
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      execBatchBegin(e);
      assert(execSubmit(e, qid, &s1) != 0);
      execSignal(e, qid, f, 1ull);
      const int ok = execWaitIdleNoFault(e, 500000000ull);
      execBatchEnd(e);
      execDrain(e);
      CHECK(ok == 1 && __atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 1ull,
            "8: execWaitIdleNoFault before execBatchEnd succeeded on hw%u (ok=%d cf=%llu)",
            qid, ok, (unsigned long long)cf);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(ow); free(bw); free(o1); free(b1);
    }
    // (9) Dependencies in both directions: queue 1 (B) SUBMIT->SIG(f,1) with queue 0 (A) SUBMIT(A1)->SIG(f,2)->SUBMIT(A2); and in reverse queue 0 (A)
    // SUBMIT(A1)->SIG(f,1)[held]->WAIT(g,1), where g came from queue 1.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_seq_cst);
      atomic_store_explicit(&md.manual_complete, 1, memory_order_release);
      ExecOp *ow = NULL, *ob1 = NULL, *oa1 = NULL, *oa2 = NULL;
      ExecBarrier *bw = NULL, *bb1 = NULL, *ba1 = NULL, *ba2 = NULL;
      ExecStream sw = make_nop_stream(4u, &ow, &bw);
      ExecStream sb1 = make_nop_stream(4u, &ob1, &bb1);
      ExecStream sa1 = make_nop_stream(4u, &oa1, &ba1);
      ExecStream sa2 = make_nop_stream(4u, &oa2, &ba2);
      // Warmup ticket 1 so HW1 routes to hw=1.
      assert(execSubmit(e, 0u, &sw) != 0);
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 1u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) usleep(50);
      execTicketEnded(e, 1ull, 0, NULL, 0u, 0u);
      execDrain(e);
      // HW1/B submits B1 (ticket 2, stays in flight!) + SIGNAL(f, 1) -> f->sync.ev[1] == 2.
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      assert(execSubmit(e, 1u, &sb1) != 0);
      execSignal(e, 1u, f, 1ull);
      t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 2u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) usleep(50);
      // Now HW0/A submits A1 -> SIGNAL(f, 2) -> A2 inside execBatchBegin..End.
      // Because f->sync.ev[1] == 2 > b->wait_sync.ev[1] == 0, SIGNAL(f, 2) must not be held,
      // flush A1 (ticket 3), import f->sync.ev[1]==2 into queue[0].sync, and A2 (ticket 4) must carry wait_ev[1]==2.
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &sa1) != 0);
      execSignal(e, 0u, f, 2ull);
      assert(execSubmit(e, 0u, &sa2) != 0);
      execBatchEnd(e);
      t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 4u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) usleep(50);
      CHECK(md.n_begins >= 4u && md.begin_hw[1] == 1u && md.begin_hw[2] == 0u &&
            md.begin_hw[3] == 0u && md.begin_waits[3][1] == 2ull,
            "9a: A2 carries exact HW1 watermark wait_ev[1]==2 after SIGNAL(f,2) (n=%u hw3=%u wait1=%llu)",
            md.n_begins, md.n_begins >= 4u ? md.begin_hw[3] : 99u,
            md.n_begins >= 4u ? (unsigned long long)md.begin_waits[3][1] : 0ull);
      execTicketEnded(e, 2ull, 0, NULL, 0u, 0u);
      execTicketEnded(e, 3ull, 0, NULL, 0u, 0u);
      execTicketEnded(e, 4ull, 0, NULL, 0u, 0u);
      execDrain(e);
      // (9b) In reverse: queue 1 (B) submits B2 (ticket 5) -> SIG(g, 1). Then queue 0 (A) submits A1 -> SIG(h, 1) [held] -> WAIT(g, 1). h must flush
      // before WAIT(g, 1), so that a waiter on h does not inherit g's ticket 5 of queue 1.
      uint64_t cg = 0, ch = 0; ExecFence *fg = execFence(e, &cg), *fh = execFence(e, &ch);
      assert(execSubmit(e, 1u, &sb1) != 0);
      execSignal(e, 1u, fg, 1ull);
      t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 5u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) usleep(50);
      execGate(e, 1);
      assert(execSubmit(e, 0u, &sa1) != 0);
      execSignal(e, 0u, fh, 1ull);
      execWait(e, 0u, fg, 1ull);
      assert(execSubmit(e, 0u, &sa2) != 0);
      execGate(e, 0);
      t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (atomic_load_explicit(&md.tickets_committed, memory_order_acquire) < 7u &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) usleep(50);
      // Ticket 6 = A1 (flushed before WAIT(g,1)), Ticket 7 = A2 (waits on HW1 ticket 5 via WAIT(g,1)).
      CHECK(md.n_begins >= 7u && md.begin_hw[5] == 0u && md.begin_waits[5][1] < 5ull &&
            md.begin_hw[6] == 0u && md.begin_waits[6][1] == 5ull,
            "9b: reverse: A1+SIG(h,1) flushed before WAIT(g,1) (t6_w1=%llu t7_w1=%llu)",
            md.n_begins >= 7u ? (unsigned long long)md.begin_waits[5][1] : 999ull,
            md.n_begins >= 7u ? (unsigned long long)md.begin_waits[6][1] : 999ull);
      execTicketEnded(e, 5ull, 0, NULL, 0u, 0u);
      execTicketEnded(e, 6ull, 0, NULL, 0u, 0u);
      execTicketEnded(e, 7ull, 0, NULL, 0u, 0u);
      execDrain(e);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(ow); free(bw); free(ob1); free(bb1); free(oa1); free(ba1); free(oa2); free(ba2);
    }
    // (10) execHaltSubmitsForExit() with a held SIGNAL.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_seq_cst);
      ExecOp *ow = NULL, *o1 = NULL; ExecBarrier *bw = NULL, *b1 = NULL;
      ExecStream sw = make_nop_stream(4u, &ow, &bw);
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      assert(execSubmit(e, 0u, &sw) != 0);
      execDrain(e);
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull);
      execPoke(e);
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 200000000ull) {
        ExecBatchSplitStats st; execBatchSplitStats(e, &st);
        if (st.sig_coal >= 1ull) break;
        usleep(20);
      }
      // Close exit gate while s1 + deferred SIGNAL(f, 1) sits in the open batch.
      CHECK(execHaltSubmitsForExit(e, 500000000ull) == 1, "10: execHaltSubmitsForExit succeeded");
      execBatchEnd(e);
      const int idle_ok = execWaitIdleNoFault(e, 500000000ull);
      CHECK(idle_ok == 1 && !execIsDead(e) && __atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 0ull &&
            execFenceFailed(f, 1ull) == 1,
            "10: exit-gate abort drained cleanly without false success (idle=%d dead=%d cf=%llu fail=%d)",
            idle_ok, execIsDead(e), (unsigned long long)cf, execFenceFailed(f, 1ull));
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(ow); free(bw); free(o1); free(b1);
    }
    // (11) An encode_failed that is not fatal, on a shared ticket, fails both the held f1 AND the direct f2.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_seq_cst);
      atomic_store_explicit(&md.fail_next_encode, 1, memory_order_release);
      uint64_t c1 = 0, c2 = 0; ExecFence *f1 = execFence(e, &c1), *f2 = execFence(e, &c2);
      W21FenceCbRec rec2 = {0};
      assert(execFenceNotifyEx(f2, 2ull, w21_fence_cb_ex, &rec2) == 0); // f2 has waiter -> eager flush.
      ExecOp *o1 = NULL, *o2 = NULL; ExecBarrier *b1 = NULL, *b2 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      ExecStream s2 = make_nop_stream(4u, &o2, &b2);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f1, 1ull); // deferred
      assert(execSubmit(e, 0u, &s2) != 0);
      execSignal(e, 0u, f2, 2ull); // eager because f2->notes != NULL
      execBatchEnd(e);
      execDrain(e);
      CHECK(execFenceFailed(f1, 1ull) == 1 && execFenceFailed(f2, 2ull) == 1 &&
            atomic_load_explicit(&rec2.fired, memory_order_acquire) == 1 &&
            atomic_load_explicit(&rec2.err, memory_order_acquire) == 1 &&
            __atomic_load_n(&c1, __ATOMIC_ACQUIRE) == 0ull && __atomic_load_n(&c2, __ATOMIC_ACQUIRE) == 0ull,
            "11: nonfatal encode_failed fails BOTH deferred f1 and eager f2 consistently");
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1); free(o2); free(b2);
    }
    // (12) The worker asleep with batch_depth > 0 -> SUBMIT + SIGNAL + execFenceNotifyEx wakes it and fires before execBatchEnd.
    {
      MockDev md;
      Exec *e = make_mock_exec(&md);
      atomic_store_explicit(&md.fake_hw_out[0], 2u, memory_order_seq_cst);
      usleep(1000); // let worker sleep
      uint64_t cf = 0; ExecFence *f = execFence(e, &cf);
      ExecOp *o1 = NULL; ExecBarrier *b1 = NULL;
      ExecStream s1 = make_nop_stream(4u, &o1, &b1);
      execBatchBegin(e);
      assert(execSubmit(e, 0u, &s1) != 0);
      execSignal(e, 0u, f, 1ull);
      W21FenceCbRec rec = {0};
      int rc = execFenceNotifyEx(f, 1ull, w21_fence_cb_ex, &rec);
      CHECK(rc == 0, "12: execFenceNotifyEx registered (rc=%d)", rc);
      uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      while (!atomic_load_explicit(&rec.fired, memory_order_acquire) &&
             clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < 500000000ull) usleep(50);
      CHECK(atomic_load_explicit(&rec.fired, memory_order_acquire) == 1 &&
            atomic_load_explicit(&rec.err, memory_order_acquire) == 0 &&
            __atomic_load_n(&cf, __ATOMIC_ACQUIRE) == 1ull,
            "12: sleeping worker woke under batch_depth>0 and fired callback BEFORE execBatchEnd!");
      execBatchEnd(e);
      execDrain(e);
      execDestroy(e);
      pthread_mutex_destroy(&md.mu);
      free(o1); free(b1);
    }
  }
}

// [START_SPLIT]: a slow model written apart from exec_dev.h, 200,000 random ticket chains, and one planted fault per part.
enum { SS_OK, SS_NO_TEX, SS_NO_BUF, SS_BOTH_AS_BUF, SS_NO_EMPTY, SS_DROP_CARRY, SS_NO_PEER, SS_KEEP_CARRY, SS_FAULTS };
typedef struct { uint64_t commit, start, end, peer[EXEC_HW_QUEUES]; uint8_t edits, real; } SsTicket;
static uint32_t ss_rng = 12345u;
static uint32_t ss_rand(uint32_t n) { ss_rng ^= ss_rng << 13; ss_rng ^= ss_rng >> 17; ss_rng ^= ss_rng << 5; return ss_rng % n; }
// The way starve_note drives the real functions; `fault` breaks one rule of it.
static void ss_real(const SsTicket *t, uint32_t n, int fault, uint64_t out[EXEC_START_N], uint64_t *pure) {
  ExecStarveChain ch = {0};
  ExecStartCarry c = {0};
  for (uint32_t i = 0; i < n; i++) {
    uint8_t ed = t[i].edits;
    if (fault == SS_NO_TEX) ed &= (uint8_t)~EXEC_EDIT_TEX;
    if (fault == SS_NO_BUF) ed &= (uint8_t)~EXEC_EDIT_BUF;
    if (fault == SS_BOTH_AS_BUF && ed == (EXEC_EDIT_TEX | EXEC_EDIT_BUF)) ed = EXEC_EDIT_BUF;
    const uint64_t none[EXEC_HW_QUEUES] = {0};
    const double gs = t[i].real ? (double)t[i].start * 1e-9 : 0.0, ge = t[i].real ? (double)t[i].end * 1e-9 : 0.0;
    uint64_t prev = 0;
    execStartCarryAdd(&c, i + 1u == ch.last_seq + 1u, ed, fault == SS_NO_PEER ? none : t[i].peer);
    if (execStarveChainStep(&ch, i + 1u, t[i].commit, gs, ge, &prev)) {
      const ExecStarveAttr a = execStarveAttributeEx(prev, t[i].commit, t[i].commit, t[i].commit, (uint64_t)(gs * 1e9 + 0.5), 0);
      if (a.total_gap_ns) {
        const uint64_t from = t[i].commit > prev ? t[i].commit : prev;
        uint64_t blocked = 0;
        for (uint32_t k = 1; k < EXEC_HW_QUEUES; k++)
          if (t[i].peer[k] != UINT64_MAX && t[i].peer[k] > from && t[i].peer[k] - from > blocked) blocked = t[i].peer[k] - from;
        if (blocked > a.metal_sched_ns) blocked = a.metal_sched_ns;
        const ExecStartSplit s = execStartSplit(&c, fault == SS_NO_EMPTY ? 0 : t[i].commit, prev, a.metal_sched_ns, blocked);
        for (uint32_t k = 0; k < EXEC_START_N; k++) out[k] += s.ns[k];
        *pure += a.metal_sched_ns - blocked;
      }
    }
    if (fault != SS_KEEP_CARRY && (ge > 0.0 || fault == SS_DROP_CARRY)) c = (ExecStartCarry){0};
  }
}
// Looks back over the tickets for each real start instead of carrying anything.
static void ss_model(const SsTicket *t, uint32_t n, uint64_t out[EXEC_START_N]) {
  for (uint32_t i = 1; i < n; i++) {
    if (!t[i].real) continue;
    uint32_t p = i;
    while (p && !t[p - 1].real) p--;
    if (!p) continue;
    const uint64_t prev = t[p - 1].end, from = t[i].commit > prev ? t[i].commit : prev;
    int tex = 0, buf = 0;
    uint64_t own = from, any = from;   // until when this ticket's own waits, and all waits since p, held it
    for (uint32_t j = p; j <= i; j++) {
      tex |= (t[j].edits & EXEC_EDIT_TEX) != 0; buf |= (t[j].edits & EXEC_EDIT_BUF) != 0;
      for (uint32_t k = 1; k < EXEC_HW_QUEUES; k++) {
        if (t[j].peer[k] == UINT64_MAX) continue;
        const uint64_t at = t[j].peer[k] < t[i].start ? t[j].peer[k] : t[i].start;
        if (at > any) any = at;
        if (j == i && at > own) own = at;
      }
    }
    if (t[i].start <= from) continue;
    out[EXEC_START_REST] += any - own;
    const int part = tex && buf ? EXEC_START_BOTH : tex ? EXEC_START_TEX : buf ? EXEC_START_BUF
                   : t[i].commit > prev ? EXEC_START_EMPTY : EXEC_START_REST;
    out[part] += t[i].start - any;
  }
}
static void test_start_split(void) {
  uint64_t caught[SS_FAULTS] = {0};
  int same = 1, sums = 1;
  for (uint32_t it = 0; it < 200000u; it++) {
    SsTicket t[12];
    const uint32_t n = 2u + ss_rand(11u);
    uint64_t end = 1000000u, com = 1000000u;
    for (uint32_t i = 0; i < n; i++) {
      memset(&t[i], 0, sizeof t[i]);
      com += ss_rand(3u) ? ss_rand(300u) : ss_rand(3000u);
      t[i].commit = com;
      t[i].real = i == 0u || ss_rand(3u) != 0u;
      t[i].edits = ss_rand(2u) ? (uint8_t)ss_rand(4u) : 0u;
      const uint64_t from = com > end ? com : end;
      for (uint32_t k = 1; k < EXEC_HW_QUEUES; k++)
        if (!ss_rand(4u)) t[i].peer[k] = ss_rand(6u) ? from - 500u + ss_rand(1500u) : UINT64_MAX;
      if (t[i].real) { t[i].start = from + ss_rand(900u); end = t[i].end = t[i].start + 1u + ss_rand(2000u); }
    }
    uint64_t want[EXEC_START_N] = {0};
    ss_model(t, n, want);
    for (int f = 0; f < SS_FAULTS; f++) {
      uint64_t got[EXEC_START_N] = {0}, pure = 0, sum = 0;
      ss_real(t, n, f, got, &pure);
      for (uint32_t k = 0; k < EXEC_START_N; k++) sum += got[k];
      if (sum != pure) sums = 0;
      if (memcmp(got, want, sizeof got)) { if (f == SS_OK) same = 0; else caught[f]++; }
    }
  }
  CHECK(sums, "start split: the parts add up to metal_sched_pure to the nanosecond, planted faults included");
  CHECK(same, "start split equals the slow model on 200,000 random chains");
  for (int f = 1; f < SS_FAULTS; f++) CHECK(caught[f] > 1000u, "start split: planted fault %d caught (%llu chains)", f, (unsigned long long)caught[f]);
  // Tickets missing in between: what they left is unknown, so nothing older is carried either.
  const uint64_t none[EXEC_HW_QUEUES] = {0};
  ExecStartCarry c = {.peer_done_ns = 9u, .edits = EXEC_EDIT_TEX, .peer_unknown = 1u};
  execStartCarryAdd(&c, 0, EXEC_EDIT_BUF, none);
  CHECK(c.edits == EXEC_EDIT_BUF && !c.peer_done_ns && !c.peer_unknown, "start split: a hole in the order voids the carry");
  // The parts inside the parts: edits on a dry queue, with a peer whose end is not on record.
  c.peer_unknown = 1u;
  const ExecStartSplit s = execStartSplit(&c, 200u, 100u, 50u, 0u);
  CHECK(s.ns[EXEC_START_BUF] == 50u && s.edits_empty_ns == 50u && s.edits_unknown_ns == 50u, "start split: edits win over empty");
  c.edits |= EXEC_EDIT_EARLY_HIT | EXEC_EDIT_EARLY_NONE;   // [MAPS_EARLY]'s marks move nothing
  const ExecStartSplit s2 = execStartSplit(&c, 200u, 100u, 50u, 0u);
  CHECK(!memcmp(&s, &s2, sizeof s), "start split: the marks of early edits change no part");
}

int main(void) {
  mock_mem_init();
  test_start_split();
  test_batch_idle_predicates();
  test_live_batch_idle_flush();
  test_nb_raw_v_cache();
  test_starve_attribution_tsan();
  test_poke_and_starve_tsan();
  test_signal_coalesce_tsan();
  if (g_fail) {
    fprintf(stderr, "test_wave_v4_exec: FAILED %u / %u checks\n", g_fail, g_checks);
    return 1;
  }
  printf("PASS test_wave_v4_exec (%u checks: batch_idle predicates, live exec.c idle-hw0 flush & busy coalesce & CONVERT+SUBMIT safety, execNbResolveEx raw V# parity)\n",
         g_checks);
  return 0;
}
