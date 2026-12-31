// src/exec/exec.c on a mock device and a mock mem, CPU only: several hardware queues, their order by vector clocks and shared events, drains before
// page edits, retirement out of order.
#include <assert.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../src/exec/exec_dev.h"
#include "exec_progressive.h"
#include "exec_upload.h"
#include "exec_batch_idle.h"
#include "../src/exec/exec_exit_drain.h"
#include "xn_mc2rec.h"
#include "mem.h"
#include "xn_ra.h"
#include "exec_bar_vis.h"
#include "exec_rb_slots.h"   // the device's slot allocator, shared with the mock
#include "exec_maps_hold.h"  // Xnative_run.m's epoch hold, shared with the tests

// Minimal deterministic mock Mem (CPU-only)
#define MOCK_UNRESERVED_VA (MEM_LO + 0x70000000ull)
#define MOCK_FRESH_BASE    (MEM_LO + 0x63000000ull)
#define MOCK_BAD_PAGE      0xdeadbeefu

typedef struct {
  uint64_t ticket;
  uint64_t va;
  uint32_t pages;
} MockPendingMap;

// An optional model of the GPU page table over [GPT_BASE, GPT_BASE + GPT_PAGES pages) (g_mem.gpt, set after make_exec;
// NULL: the static table below). Edits are staged per ticket and applied by that ticket's memGpuSubmit, in stage order.
// twice: a ticket edited one VA page more than once (what a ticket's own mappings are then is not defined).
enum { GPT_PAGES = 2560, GPT_STAGE = 8192 };
#define GPT_BASE (MEM_LO + 0x64000000ull)
typedef struct {
  _Atomic uint32_t cur[GPT_PAGES];            // physical page or MEM_NONE
  uint64_t last[GPT_PAGES];                   // the last ticket that edited it
  struct { uint64_t ticket; uint32_t at, page; } st[GPT_STAGE];
  uint32_t nst, twice, max_pages, max_runs;   // max_*: the largest edit ticket
  // want_premap: a mapped page replaced without ExecConfig.premap having seen it since its last edit is unexported++.
  _Atomic uint8_t seen[GPT_PAGES]; int want_premap; uint32_t unexported;
  // Per edit ticket: what mem was asked for, and the HW1 / HW2 values HW0 had waited on when the edit was applied.
  struct { uint64_t ticket, hw0_wait, waited[EXEC_HW_QUEUES]; int mode; } ed[2048];
  uint32_t ned;
} MockGpt;

struct Mem {
  pthread_mutex_t mu;
  MockGpt *gpt;
  uint64_t committed;
  uint64_t low;
  uint8_t ended_ring[EXEC_FLIGHT];
  int pending_map;
  _Atomic int pending_promote; // Mock memHasPendingPromote negative control
  int force_noop_map_barrier; // for the global sync test: barrier=0 although pending_map==1
  Exec *gate_on_pair; // Close the gate between speculative staging and dequeue.
  MockPendingMap edits[512];
  uint32_t nedits;
  uint64_t applied_edits;
  uint64_t canceled_edits;
  uint64_t map_submit_calls;
  uint64_t rec_produced_at_map_submit;   // XnrecCounts().produced when memGpuSubmit applied map edits
  uint64_t map_sync_hw_before_submit;
  uint64_t ended_calls;
  uint64_t last_ended_ticket;
  uint64_t last_map_submit_ticket;   // The ticket whose memGpuSubmit applied staged page edits
  // Capture precise_hw0 parameters passed by exec.c -> memGpuSubmitEx on map edits.
  int last_map_precise_hw0;
  uint64_t last_map_hw0_wait_ev;
  uint64_t last_map_hw0_done_ev;
  uint64_t map_precise_calls, map_full_calls;
  uint8_t page_buf[MEM_PAGE];
};

static Mem g_mem;

static int gpt_at(const Mem *m, uint64_t va, uint32_t *at) {
  if (!m->gpt || va < GPT_BASE || va >= GPT_BASE + (uint64_t)GPT_PAGES * MEM_PAGE) return 0;
  *at = (uint32_t)((va - GPT_BASE) / MEM_PAGE);
  return 1;
}
static void gpt_stage_locked(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t ticket) {
  MockGpt *g = m->gpt;
  for (uint32_t i = 0, at; i < n; i++) {
    if (!gpt_at(m, va + (uint64_t)i * MEM_PAGE, &at)) continue;
    assert(g->nst < GPT_STAGE);
    g->st[g->nst].ticket = ticket; g->st[g->nst].at = at; g->st[g->nst++].page = pages ? pages[i] : MEM_NONE;
  }
}
static void gpt_cancel_locked(Mem *m, uint64_t ticket) {
  MockGpt *g = m->gpt;
  if (!g) return;
  uint32_t keep = 0;
  for (uint32_t i = 0; i < g->nst; i++) if (g->st[i].ticket != ticket) g->st[keep++] = g->st[i];
  g->nst = keep;
}
// 1: every staged page of `ticket` maps an unmapped VA page (mem.m's "nothing live").
static int gpt_fresh_locked(const Mem *m, uint64_t ticket) {
  const MockGpt *g = m->gpt;
  for (uint32_t i = 0; i < g->nst; i++)
    if (g->st[i].ticket <= ticket && (g->st[i].page == MEM_NONE || atomic_load(&g->cur[g->st[i].at]) != MEM_NONE)) return 0;
  return 1;
}
static void gpt_apply_locked(Mem *m, uint64_t ticket) {
  MockGpt *g = m->gpt;
  uint32_t keep = 0, pages = 0;
  for (uint32_t i = 0; i < g->nst; i++) {
    if (g->st[i].ticket > ticket) { g->st[keep++] = g->st[i]; continue; }
    const uint32_t at = g->st[i].at;
    if (g->last[at] == ticket) g->twice++;
    if (g->want_premap && atomic_load(&g->cur[at]) != MEM_NONE && !atomic_load(&g->seen[at])) g->unexported++;
    atomic_store(&g->seen[at], 0);
    g->last[at] = ticket;
    atomic_store(&g->cur[at], g->st[i].page);
    pages++;
  }
  g->nst = keep;
  if (pages > g->max_pages) g->max_pages = pages;
}

MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  if (!n || va % MEM_PAGE) return MEM_ALIGN;
  if (va == MOCK_UNRESERVED_VA) return MEM_RANGE;
  for (uint32_t i = 0; i < n; i++) {
    if (pages && pages[i] == MOCK_BAD_PAGE) return MEM_PAGES;
  }
  pthread_mutex_lock(&m->mu);
  m->pending_map = 1;
  if (m->nedits < 512u) m->edits[m->nedits++] = (MockPendingMap){before, va, n};
  if (m->gpt) gpt_stage_locked(m, va, pages, n, before);
  Exec *gate = m->nedits == 2 ? m->gate_on_pair : NULL;
  pthread_mutex_unlock(&m->mu);
  if (gate) execGate(gate, 1);
  return MEM_OK;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  (void)m; (void)bytes;
  if (!va || va == MOCK_UNRESERVED_VA) return 0;
  return va;
}
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  uint32_t at;
  if (gpt_at(m, va, &at)) return atomic_load(&m->gpt->cur[at]);
  return va >= MOCK_FRESH_BASE && va < MOCK_FRESH_BASE + 64 * MEM_PAGE ? MEM_NONE : 0;
}
const void *memPagePin(Mem *m, uint32_t page) {
  (void)page;
  return m->page_buf;
}
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
int memHasPendingPromote(const Mem *m) { return m ? atomic_load_explicit(&m->pending_promote, memory_order_acquire) : 0; }
const char *memText(MemErr e) { (void)e; return "ok"; }

typedef struct {
  uint64_t ticket;
  uint32_t hw;
  int barrier;
  uint64_t wait_ev[EXEC_HW_QUEUES];
  uint64_t emitted_waits[EXEC_HW_QUEUES];
} TicketRec;

typedef struct MockDev {
  Exec *e;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint32_t n_hw;
  int manual_complete; // when 1, tickets stay in flight until mock_complete(ticket) is called
  uint64_t signaled_ev[EXEC_HW_QUEUES];
  uint64_t waited_ev[EXEC_HW_QUEUES][EXEC_HW_QUEUES];
  uint64_t cur_ticket;
  uint32_t cur_hw;
  uint64_t cur_wait_ev[EXEC_HW_QUEUES];
  int cur_barrier;
  TicketRec log[2048];
  uint32_t nlog;
  uint64_t total_commits;
  uint64_t sync_hw_calls;
  uint64_t last_sync_dst;
  uint64_t last_sync_wait[EXEC_HW_QUEUES];
  uint32_t dropped_handles[64];
  uint32_t ndropped;
  uint32_t freed_rows[64];
  uint32_t nfreed_rows;
  uint64_t ops_seen;
  uint64_t alloc_young_violations;
  void (*on_ops_hook)(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to);
  void *on_ops_ctx;
  _Atomic int serial_only_flag;
  _Atomic int pending_global_sync_flag;
  _Atomic int mid_ticket_global_sync_flag;
  _Atomic int max_barriers_flag;
  _Atomic uint32_t max_barriers_calls;
  _Atomic int pass_prof_mode;
  _Atomic uint64_t pass_prof_gen;
  _Atomic uint32_t pass_prof_calls;
  _Atomic uint32_t detach_pass_prof_calls;
  _Atomic uint32_t finish_pass_prof_calls;
  _Atomic int timed_can_opt_flag;
  _Atomic uint32_t timed_can_opt_calls;
  _Atomic int quiesced_flag;
  uint32_t queue_barrier_calls;
  uint32_t queue_barrier_before_ops_q[16];
  uint32_t queue_barrier_armed;
  uint32_t p2_calls;
  uint32_t p2_wait_calls;
  uint32_t p2_wait_saw_committed;
  uint32_t p2_last_flags;
  uint32_t p2_busy_slots;
  int p2_waits;   // presents put their waits on queue 0, and tickets note whom they mark (xnBarPeerMarks), as exec_metal.m does
  uint64_t marked_ev[EXEC_HW_QUEUES][EXEC_HW_QUEUES]; uint32_t marks_of[256], missed_of[256];   // by ticket
  uint32_t last_ops_encoders;
  _Atomic uint64_t p2_dropped;
  _Atomic int shutting_down;
  int did_global_sync_cur;
  ExecHandle mapped_job_tex, mapped_job_tex2;
  uint32_t mapped_jobs_emitted;
  uint32_t (*on_mapped_hook)(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max);
  void *on_mapped_ctx;
  // ExecConfig.premap (g_premap): premap_left export jobs of premap_job_tex are handed out (chunked as
  // `mapped`); every call records the staged page edits (g_mem.nedits) and the device log length it saw.
  ExecHandle premap_job_tex;
  uint32_t premap_left, premap_calls, premap_nedits_seen, premap_nlog_seen;
  int dag_violation;
  int monotonic_violation;
  int sparse_sync_violation;
  int active_finish;
  int expect_fault;
  _Atomic uint32_t fault_count;
  // The order of the device's calls (B begin, J jobs, O ops, C commit) when log_calls is set
  int log_calls; char calls[256]; uint32_t ncalls;
  ExecHandle job_tex_log[16]; uint32_t njob_tex_log;
  _Atomic uint32_t labels_encoded;   // EXEC_OP_LABEL ops handed to dev.ops
  _Atomic uint32_t stage_calls;
  _Atomic uint64_t row_ticket;   // m_row_changed
  ExecStageSaid stage_says;   // why != 0: m_stage_view_row refuses with it
  void (*stage_does)(struct MockDev *);   // what another thread does meanwhile
  _Atomic uint32_t stage_ready;
  _Atomic uint32_t stage_flushes;
  uint64_t stage_last_flush_ticket;
  uint32_t stage_last_flush_hw;
  ExecHandle stage_wait_tex;
  char fault_msg[256];
  uint64_t ended_tickets[16];
  int ended_failed[16];
  uint32_t nended;
  _Atomic uint32_t abort_ticket_calls;
  void (*before_commit_try_hook)(void *, uint64_t);
  void *before_commit_try_ctx;
  _Atomic int fail_next_jobs;
  _Atomic int fail_next_present;
  _Atomic uint32_t present_calls;
  _Atomic uint32_t show_calls;
  uint64_t present_tokens[EXEC_PRESENTS];
  int use_layer;
  // For tests of the finish thread:
  int      p2_async_mode;      // 0 = fallback (-1), 1 = async (>=0), 2 = drop (-2)
  uint32_t p2_async_calls;
  _Atomic uint32_t p2_async_inflight;
  // range_alias answer (MEM_RB_* bits); jobs_multi calls / items / largest call; a 1-based item of
  // the next jobs_multi call to refuse (0: none); m_jobs calls (single-item path).
  _Atomic uint32_t range_alias_ret;
  _Atomic uint32_t multi_calls, multi_items, multi_max_jobs, single_job_calls;
  _Atomic uint32_t multi_fail_item;
  // A mock GPU page table (gpu_page_at, lock-free: exec calls it under its lock): page p of va maps to physical
  // page p, except page(pg_alias_va[0]) -> the physical page of page(pg_alias_va[1]) (a second guest VA of it) and
  // page(pg_unmapped_va) -> MEM_NONE. 0: unused.
  _Atomic uint64_t pg_alias_va[2], pg_unmapped_va;
  // Mock reclaim_why: handle busy_h[k] answers busy_bit[k] to its first busy_looks[k] looks (a device link that
  // outlives the drop's retire by many tickets), then 0. looks[k] counts every look at it.
  ExecHandle busy_h[2];
  uint32_t busy_looks[2], busy_bit[2];
  _Atomic uint32_t looks[2];
  int use_hw0_done_override;
  uint64_t hw0_done_override;
  // Mock slots for unordered writes (exec_rb_slots.h, as exec_metal has them): rbs_on turns drain_uav_dirty_ticket on. On the heap (rbs_case): 64
  // slots inside would make every MockDev on the stack too large for the address sanitizer.
  int rbs_on; ExecRbSlots *rbs; _Atomic uint64_t *rbs_words, *rbs_global;
  // Counts materialize_upload_targets if set
  _Atomic uint32_t mat_lazy_calls;
  // Optional mock hw_outstanding counter
  _Atomic uint32_t fake_hw_out[EXEC_HW_QUEUES];
  // Optional ticket timestamp capture in m_commit (heap-owned by test)
  struct { uint64_t ticket, submit_ns, enc_start_ns, open_idle_ns, commit_ns; int took; } *tk_times;
  uint32_t tk_times_n, tk_times_cap;
  // What row_retiring was told, and a lowest patch ticket to answer
  _Atomic uint32_t row_retiring_calls;
  _Atomic uint32_t row_retiring_last_row;
  _Atomic uint32_t row_retiring_last_gen;
  _Atomic uint64_t row_retiring_return_ticket;
  // The device blocks inside the upload of park_tex until it is cleared (parked: it is there now). w25: a log on the heap, if wanted, of every upload
  // job and op run with its ticket and device call.
  _Atomic uint32_t park_tex, parked;
  struct W25Log *w25;
} MockDev;
typedef struct W25Log { struct { ExecHandle tex; uint64_t ticket; uint32_t call; } it[64]; uint32_t n, calls; } W25Log;
static void w25_note_locked(MockDev *d, ExecHandle tex) {   // d->mu held; the caller bumps calls once per device call
  if (d->w25 && d->w25->n < 64u) { d->w25->it[d->w25->n].tex = tex; d->w25->it[d->w25->n].ticket = d->cur_ticket; d->w25->it[d->w25->n++].call = d->w25->calls; }
}
static void w25_park(MockDev *d, ExecHandle tex) {
  if (!tex || atomic_load(&d->park_tex) != tex) return;
  atomic_store(&d->parked, 1u);
  while (atomic_load(&d->park_tex) == tex) usleep(100);
  atomic_store(&d->parked, 0u);
}

static MockDev *g_cur_dev = NULL;

static _Atomic uint64_t g_mock_table_gen;   // the page table's version that a ticket hands out; 0: none
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)queue;
  pthread_mutex_lock(&m->mu);
  assert(ticket == m->committed + 1);
  int had_map = (ticket == 1) || (m->pending_map && !m->force_noop_map_barrier);
  int dmode = MEM_HW0_DRAIN_NONE;
  if (m->pending_map || m->nedits > 0) {
    m->map_submit_calls++;
    int all_fresh = (m->nedits > 0);
    for (uint32_t k = 0; k < m->nedits; k++) {
      uint32_t at;
      if (gpt_at(m, m->edits[k].va, &at)) continue;   // The model knows (below)
      if (!(m->edits[k].va >= MOCK_FRESH_BASE && m->edits[k].va < MOCK_FRESH_BASE + 64 * MEM_PAGE)) {
        all_fresh = 0;
        break;
      }
    }
    if (m->gpt && !gpt_fresh_locked(m, ticket)) all_fresh = 0;
    if (hw0) m->last_map_hw0_done_ev = hw0->hw0_done_ev;
    if (all_fresh) {
      m->last_map_precise_hw0 = hw0 ? hw0->precise_hw0 : 0;
      m->last_map_hw0_wait_ev = hw0 ? hw0->hw0_wait_ev : 0ull;
      dmode = MEM_HW0_DRAIN_NONE;
    } else if (hw0 && hw0->precise_hw0) {
      m->last_map_precise_hw0 = 1;
      m->last_map_hw0_wait_ev = hw0->hw0_wait_ev;
      m->map_precise_calls++;
      dmode = (hw0->hw0_wait_ev == 0ull || hw0->hw0_done_ev >= hw0->hw0_wait_ev) ? MEM_HW0_DRAIN_SKIP : MEM_HW0_DRAIN_WAIT;
    } else {
      m->last_map_precise_hw0 = 0;
      m->last_map_hw0_wait_ev = hw0 ? hw0->hw0_wait_ev : 0ull;
      m->map_full_calls++;
      dmode = MEM_HW0_DRAIN_FULL;
    }
    if (xnrecOn()) m->rec_produced_at_map_submit = xnrecCounts().produced;
    if (g_cur_dev) {
      pthread_mutex_lock(&g_cur_dev->mu);
      m->map_sync_hw_before_submit = g_cur_dev->sync_hw_calls;
      if (m->gpt) {
        assert(m->gpt->ned < 2048u);
        m->gpt->ed[m->gpt->ned].ticket = ticket; m->gpt->ed[m->gpt->ned].mode = dmode;
        m->gpt->ed[m->gpt->ned].hw0_wait = m->last_map_hw0_wait_ev;
        memcpy(m->gpt->ed[m->gpt->ned++].waited, g_cur_dev->waited_ev[0], sizeof g_cur_dev->waited_ev[0]);
      }
      pthread_mutex_unlock(&g_cur_dev->mu);
    }
    if (m->gpt) { gpt_apply_locked(m, ticket); if (m->nedits > m->gpt->max_runs) m->gpt->max_runs = m->nedits; }
    uint32_t keep = 0;
    for (uint32_t i = 0; i < m->nedits; i++) {
      if (m->edits[i].ticket <= ticket) { m->applied_edits++; m->last_map_submit_ticket = ticket; }
      else m->edits[keep++] = m->edits[i];
    }
    m->nedits = keep;
    m->pending_map = (keep > 0) ? 1 : 0;
  }
  if (hw0 && hw0->out_mode) *hw0->out_mode = dmode;
  if (hw0 && hw0->out_table_gen && g_mock_table_gen) *hw0->out_table_gen = g_mock_table_gen;
  if (barrier) *barrier = had_map ? 1 : 0;
  m->committed = ticket;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  return memGpuSubmitEx(m, queue, ticket, barrier, NULL);
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) {
  (void)failed;
  pthread_mutex_lock(&m->mu);
  assert(ticket == m->last_ended_ticket + 1);
  m->last_ended_ticket = ticket;
  m->ended_calls++;
  m->ended_ring[ticket % EXEC_FLIGHT] = 1;
  while (m->low <= m->committed && m->ended_ring[m->low % EXEC_FLIGHT]) {
    m->ended_ring[m->low % EXEC_FLIGHT] = 0;
    m->low++;
  }
  pthread_mutex_unlock(&m->mu);
}

// Mock ExecDev
static void m_emit_waits_locked(MockDev *d, uint32_t dst_hw, const uint64_t wait_ev[EXEC_HW_QUEUES], uint64_t out_emitted[EXEC_HW_QUEUES]) {
  if (out_emitted) memset(out_emitted, 0, sizeof(uint64_t) * EXEC_HW_QUEUES);
  if (d->n_hw <= 1 || dst_hw >= d->n_hw) return;
  for (uint32_t src = 0; src < d->n_hw; src++) {
    if (src == dst_hw) continue;
    uint64_t want = wait_ev[src];
    if (want > d->waited_ev[dst_hw][src]) {
      // Strict DAG INVARIANT: never wait for an event value that src has not already signaled.
      if (want > d->signaled_ev[src]) {
        d->dag_violation = 1;
        fprintf(stderr, "DAG VIOLATION: dst_hw=%u waiting on src_hw=%u val=%llu > signaled=%llu\n",
                dst_hw, src, (unsigned long long)want, (unsigned long long)d->signaled_ev[src]);
      }
      d->waited_ev[dst_hw][src] = want;
      if (out_emitted) out_emitted[src] = want;
    }
  }
}

static void m_sync_hw(void *self, uint32_t dst_hw, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->sync_hw_calls++;
  d->last_sync_dst = dst_hw;
  memcpy(d->last_sync_wait, wait_ev, sizeof d->last_sync_wait);
  m_emit_waits_locked(d, dst_hw, wait_ev, NULL);
  pthread_mutex_unlock(&d->mu);
}
static int m_serial_only(void *self) {
  MockDev *d = (MockDev *)self;
  return atomic_load_explicit(&d->serial_only_flag, memory_order_acquire);
}
static int m_pending_global_sync(void *self) {
  MockDev *d = (MockDev *)self;
  return atomic_load_explicit(&d->pending_global_sync_flag, memory_order_acquire);
}
static int m_take_global_sync(void *self) {
  MockDev *d = (MockDev *)self;
  int v = d->did_global_sync_cur;
  d->did_global_sync_cur = 0;
  return v;
}
static void m_set_max_barriers(void *self, int enable) {
  MockDev *d = (MockDev *)self;
  atomic_store_explicit(&d->max_barriers_flag, enable ? 1 : 0, memory_order_release);
  atomic_fetch_add_explicit(&d->max_barriers_calls, 1u, memory_order_relaxed);
}
static void m_set_pass_prof(void *self, int mode, uint64_t gen) {
  MockDev *d = (MockDev *)self;
  atomic_store_explicit(&d->pass_prof_gen, gen, memory_order_release);
  atomic_store_explicit(&d->pass_prof_mode, mode, memory_order_release);
  atomic_fetch_add_explicit(&d->pass_prof_calls, 1u, memory_order_relaxed);
}
static int m_detach_pass_prof(void *self, uint64_t disarm_gen, void **out_state) {
  MockDev *d = (MockDev *)self;
  if (out_state) *out_state = NULL;
  int prev = atomic_exchange_explicit(&d->pass_prof_mode, EXEC_PASS_PROF_OFF, memory_order_acq_rel);
  atomic_store_explicit(&d->pass_prof_gen, disarm_gen, memory_order_release);
  atomic_fetch_add_explicit(&d->detach_pass_prof_calls, 1u, memory_order_relaxed);
  if (prev <= 0) return 0;
  int *st = malloc(sizeof *st);
  if (!st) return 0;
  *st = prev;
  if (out_state) *out_state = st;
  else free(st);
  return 1;
}
static int m_finish_pass_prof(void *self, void *raw_state, void *raw_out) {
  MockDev *d = (MockDev *)self;
  int *st = (int *)raw_state;
  ExecPassProfSnapshot *out = (ExecPassProfSnapshot *)raw_out;
  atomic_fetch_add_explicit(&d->finish_pass_prof_calls, 1u, memory_order_relaxed);
  if (!st || !out) { free(st); return 0; }
  memset(out, 0, sizeof *out);
  out->mode = *st;
  out->tickets = 1u;
  out->segs = 1u;
  out->nbuckets = 1u;
  out->buckets = calloc(1, sizeof *out->buckets);
  out->nseg_list = 1u;
  out->seg_list = calloc(1, sizeof *out->seg_list);
  free(st);
  return 1;
}
static void m_set_timed_can_opt(void *self, int enable) {
  MockDev *d = (MockDev *)self;
  atomic_store_explicit(&d->timed_can_opt_flag, enable ? 1 : 0, memory_order_release);
  atomic_fetch_add_explicit(&d->timed_can_opt_calls, 1u, memory_order_relaxed);
}
static int m_wait_present2(void *self, uint32_t flags) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->p2_wait_calls++;
  d->p2_wait_saw_committed = (uint32_t)d->total_commits;
  while (d->p2_busy_slots >= EXEC_PRESENTS2) {
    if (atomic_load_explicit(&d->shutting_down, memory_order_acquire) || execIsDead(d->e)) {
      atomic_fetch_add_explicit(&d->p2_dropped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&d->mu);
      return 0;
    }
    if (flags & EXEC_PRESENT2_DO_NOT_WAIT) {
      atomic_fetch_add_explicit(&d->p2_dropped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&d->mu);
      return 0;
    }
    struct timespec ts = {0, 20000000};
    pthread_cond_timedwait_relative_np(&d->cv, &d->mu, &ts);
  }
  pthread_mutex_unlock(&d->mu);
  return 1;
}
static void m_wake_shutdown(void *self) {
  MockDev *d = (MockDev *)self;
  atomic_store_explicit(&d->shutting_down, 1, memory_order_release);
  pthread_mutex_lock(&d->mu);
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}
static void m_quiesce(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
  atomic_store_explicit(&d->quiesced_flag, 1, memory_order_release);
}
static void m_queue_barrier(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->queue_barrier_calls++;
  d->queue_barrier_armed++;
  pthread_mutex_unlock(&d->mu);
}
static int m_present2(void *self, ExecHandle p0, ExecHandle p1, uint64_t fno, uint32_t flags) {
  (void)p0; (void)p1; (void)fno;
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->p2_calls++;
  d->p2_last_flags = flags;
  int slot = -1;
  while (d->p2_busy_slots >= EXEC_PRESENTS2) {
    if (atomic_load_explicit(&d->shutting_down, memory_order_acquire) || execIsDead(d->e)) {
      atomic_fetch_add_explicit(&d->p2_dropped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&d->mu);
      return -1;
    }
    if (flags & EXEC_PRESENT2_DO_NOT_WAIT) {
      atomic_fetch_add_explicit(&d->p2_dropped, 1, memory_order_relaxed);
      pthread_mutex_unlock(&d->mu);
      return -1;
    }
    struct timespec ts = {0, 20000000};
    pthread_cond_timedwait_relative_np(&d->cv, &d->mu, &ts);
  }
  slot = (int)d->p2_busy_slots++;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return slot;
}
static void m_show2(void *self, uint32_t slot) {
  (void)slot;
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  if (d->p2_busy_slots > 0) d->p2_busy_slots--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}
static uint64_t m_present2_dropped(void *self) {
  MockDev *d = (MockDev *)self;
  return atomic_load_explicit(&d->p2_dropped, memory_order_acquire);
}
static uint32_t on_mapped_cb(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  MockDev *d = (MockDev *)ctx;
  pthread_mutex_lock(&d->mu);
  uint32_t (*hook)(void *, uint64_t, const uint32_t *, uint32_t, GpuConvertJob *, uint32_t) = d->on_mapped_hook;
  void *hctx = d->on_mapped_ctx;
  pthread_mutex_unlock(&d->mu);
  if (hook) return hook(hctx, va, pages, n, jobs, max);
  (void)pages; (void)n;
  if (!d->mapped_job_tex || !max) return 0;
  const ExecHandle tex = (d->mapped_jobs_emitted > 0u && d->mapped_job_tex2) ? d->mapped_job_tex2 : d->mapped_job_tex;
  jobs[0] = (GpuConvertJob){.texture = tex, .va = va, .bytes = 4096};
  d->mapped_jobs_emitted++;
  return 1;
}
static uint32_t on_premap_cb(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  (void)pages;
  MockDev *d = (MockDev *)ctx;
  d->premap_calls++;
  for (uint32_t k = 0, at; k < n; k++) if (gpt_at(&g_mem, va + (uint64_t)k * MEM_PAGE, &at)) atomic_store(&g_mem.gpt->seen[at], 1);
  pthread_mutex_lock(&g_mem.mu);
  d->premap_nedits_seen = g_mem.nedits;
  pthread_mutex_unlock(&g_mem.mu);
  pthread_mutex_lock(&d->mu);
  d->premap_nlog_seen = d->nlog;
  pthread_mutex_unlock(&d->mu);
  const uint32_t left = d->premap_left;
  if (!d->premap_job_tex || !left || !max) return 0;
  const uint32_t w = left < max ? left : max;
  for (uint32_t k = 0; k < w; k++)
    jobs[k] = (GpuConvertJob){.texture = d->premap_job_tex, .va = va + (uint64_t)k * 64u, .bytes = 64, .to_title = 1};
  d->premap_left = left - w;
  return left;   // > max: exec calls again for the rest
}
static void m_call_locked(MockDev *d, char c) { if (d->log_calls && d->ncalls + 1 < sizeof d->calls) d->calls[d->ncalls++] = c; }
static void m_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  m_call_locked(d, 'B');
  d->cur_hw = hw;
  d->cur_ticket = ticket;
  d->cur_barrier = barrier;
  d->did_global_sync_cur = 0;
  if (d->rbs_on) (void)exec_rb_slot_acquire(d->rbs, d->rbs_words, d->rbs_global, ticket);
  memcpy(d->cur_wait_ev, wait_ev, sizeof d->cur_wait_ev);
  if (d->p2_waits && hw < d->n_hw) {
    const uint32_t m = xnBarPeerMarks(hw, d->n_hw, wait_ev, d->waited_ev[hw], d->marked_ev[hw], 1, &d->missed_of[ticket & 255u]);
    d->marks_of[ticket & 255u] = m;
    for (uint32_t p = 0; p < d->n_hw; p++) if ((m & 1u << p) && wait_ev[p] > d->marked_ev[hw][p]) d->marked_ev[hw][p] = wait_ev[p];
  }
  if (atomic_exchange_explicit(&d->pending_global_sync_flag, 0, memory_order_acq_rel)) {
    // Simulate flush_pending_tex_upgrades draining in t_begin.
    for (uint32_t k = 0; k < d->n_hw; k++) {
      if (k != hw && d->signaled_ev[k] > d->cur_wait_ev[k]) d->cur_wait_ev[k] = d->signaled_ev[k];
    }
    d->did_global_sync_cur = 1;
  }
  pthread_mutex_unlock(&d->mu);
}
static void (*g_mock_jobs_hook)(const ExecConvert *, uint32_t);   // every job that is encoded, in order
static int m_jobs(void *self, const ExecConvert *j, uint32_t n) {
  MockDev *d = (MockDev *)self;
  if (g_mock_jobs_hook) g_mock_jobs_hook(j, n);
  atomic_fetch_add(&d->single_job_calls, 1u);
  pthread_mutex_lock(&d->mu);
  m_call_locked(d, 'J');
  if (d->log_calls && n > 0 && d->njob_tex_log < 16) d->job_tex_log[d->njob_tex_log++] = j[0].texture;
  if (d->w25 && n > 0) { d->w25->calls++; for (uint32_t k = 0; k < n; k++) w25_note_locked(d, j[k].texture); }
  pthread_mutex_unlock(&d->mu);
  if (n > 0) w25_park(d, j[0].texture);
  int f = atomic_load_explicit(&d->fail_next_jobs, memory_order_acquire);
  if (f > 0 && atomic_compare_exchange_strong_explicit(&d->fail_next_jobs, &f, f - 1, memory_order_acq_rel, memory_order_relaxed)) {
    execFault(d->e, "dead-conv-job", "mock refused conversion job");
    return 0;
  }
  if (atomic_exchange_explicit(&d->mid_ticket_global_sync_flag, 0, memory_order_acq_rel)) {
    pthread_mutex_lock(&d->mu);
    d->did_global_sync_cur = 1;
    pthread_mutex_unlock(&d->mu);
  }
  return 1;
}
// The device side of a coalesced upload call. Logged per item as m_jobs would be (call strings stay item-wise);
// fail_next_jobs refuses whole items, as each item's own t_jobs call would have been refused.
static uint32_t m_range_alias(void *self, uint64_t va, uint64_t bytes) {
  (void)va; (void)bytes;
  return atomic_load(&((MockDev *)self)->range_alias_ret);
}
static int g_mock_page_at_gpt;   // the executor's own look at the page table sees the model, too
static uint32_t m_gpu_page_at(void *self, uint64_t va) {
  MockDev *d = (MockDev *)self;
  uint32_t at;
  if (g_mock_page_at_gpt && gpt_at(&g_mem, va, &at)) return atomic_load(&g_mem.gpt->cur[at]);
  uint64_t p = va / MEM_PAGE;
  const uint64_t un = atomic_load(&d->pg_unmapped_va), a0 = atomic_load(&d->pg_alias_va[0]);
  if (un && p == un / MEM_PAGE) return MEM_NONE;
  if (a0 && p == a0 / MEM_PAGE) p = atomic_load(&d->pg_alias_va[1]) / MEM_PAGE;
  return (uint32_t)(p & 0x3fffffu);
}
static int m_jobs_multi(void *self, const ExecConvert *j, uint32_t n, const uint32_t *ends, uint32_t nitems, uint8_t *item_failed) {
  MockDev *d = (MockDev *)self;
  assert(n > 0 && nitems > 0 && ends[nitems - 1u] == n);
  if (g_mock_jobs_hook) g_mock_jobs_hook(j, n);
  atomic_fetch_add(&d->multi_calls, 1u);
  atomic_fetch_add(&d->multi_items, nitems);
  uint32_t mx = atomic_load(&d->multi_max_jobs);
  while (n > mx && !atomic_compare_exchange_weak(&d->multi_max_jobs, &mx, n)) {}
  const uint32_t fail_at = atomic_exchange(&d->multi_fail_item, 0u);
  for (uint32_t k = 0, a = 0; k < nitems; a = ends[k], k++) {
    assert(ends[k] > a);
    for (uint32_t x = a; x < ends[k]; x++) assert(!j[x].to_title && j[x].src_kind == GPU_CONV_SRC_GUEST);
    pthread_mutex_lock(&d->mu);
    m_call_locked(d, 'J');
    if (d->log_calls && d->njob_tex_log < 16) d->job_tex_log[d->njob_tex_log++] = j[a].texture;
    if (d->w25) { d->w25->calls += k == 0; for (uint32_t x = a; x < ends[k]; x++) w25_note_locked(d, j[x].texture); }
    pthread_mutex_unlock(&d->mu);
    w25_park(d, j[a].texture);
    int f = atomic_load_explicit(&d->fail_next_jobs, memory_order_acquire);
    const int refuse = fail_at == k + 1u ||
        (f > 0 && atomic_compare_exchange_strong_explicit(&d->fail_next_jobs, &f, f - 1, memory_order_acq_rel, memory_order_relaxed));
    if (refuse) { item_failed[k] = 1; execFault(d->e, "dead-conv-job", "mock refused conversion job"); }
  }
  return 1;
}
static void m_ops(void *self, const ExecStream *s, const ExecEncoder *plan, uint32_t enc, uint32_t from, uint32_t to, uint32_t q, uint64_t sub) {
  (void)plan;
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  m_call_locked(d, 'O');
  if (d->w25) { d->w25->calls++; w25_note_locked(d, 0u); }
  d->last_ops_encoders = enc;
  if (d->queue_barrier_armed && q < 16u) {
    d->queue_barrier_before_ops_q[q] += d->queue_barrier_armed;
    d->queue_barrier_armed = 0;
  }
  uint64_t cur_t = d->cur_ticket;
  void (*hook)(void *, uint64_t, uint32_t, uint64_t, uint32_t, uint32_t) = d->on_ops_hook;
  void *hook_ctx = d->on_ops_ctx;
  pthread_mutex_unlock(&d->mu);
  for (uint32_t k = from; k < to; k++) {
    if (s->ops[k].op == EXEC_OP_LABEL) atomic_fetch_add_explicit(&d->labels_encoded, 1u, memory_order_relaxed);
    if (s->ops[k].op == EXEC_OP_COPY) {
      const ExecCopy *cp = &s->copies[s->ops[k].at];
      ExecHandle hs[2] = {cp->from_texture, cp->to_texture};
      for (int j = 0; j < 2; j++) {
        if (!hs[j]) continue;
        ExecObject *mo = execObject(hs[j]);
        if (mo) {
          uint64_t cur = atomic_load_explicit(&mo->last_used_ticket, memory_order_relaxed);
          while (cur_t > cur && !atomic_compare_exchange_weak_explicit(&mo->last_used_ticket, &cur, cur_t, memory_order_release, memory_order_relaxed)) {}
        } else {
          pthread_mutex_lock(&d->mu);
          d->alloc_young_violations++;
          pthread_mutex_unlock(&d->mu);
        }
      }
    }
  }
  if (atomic_exchange_explicit(&d->mid_ticket_global_sync_flag, 0, memory_order_acq_rel)) {
    // Simulate a guest thread queueing a PFV tex upgrade mid-ticket that flushes inside works()/render().
    pthread_mutex_lock(&d->mu);
    for (uint32_t k = 0; k < d->n_hw; k++) {
      if (k != d->cur_hw && d->signaled_ev[k] > d->cur_wait_ev[k]) d->cur_wait_ev[k] = d->signaled_ev[k];
    }
    d->did_global_sync_cur = 1;
    pthread_mutex_unlock(&d->mu);
  }
  if (hook) hook(hook_ctx, cur_t, q, sub, from, to);
  pthread_mutex_lock(&d->mu);
  d->ops_seen++;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}
static int m_present(void *self, ExecHandle h, const int32_t src[4], uint32_t iv, uint64_t tok, uint32_t slot) {
  MockDev *d = (MockDev *)self;
  (void)h; (void)src; (void)iv;
  atomic_fetch_add_explicit(&d->present_calls, 1u, memory_order_acq_rel);
  int f = atomic_load_explicit(&d->fail_next_present, memory_order_acquire);
  if (f > 0 && atomic_compare_exchange_strong_explicit(&d->fail_next_present, &f, f - 1, memory_order_acq_rel, memory_order_relaxed)) {
    execFault(d->e, "refused-stream", "mock refused present rect");
    return 0;
  }
  if (slot < EXEC_PRESENTS) d->present_tokens[slot] = tok;
  return 1;
}
static void m_cancel_maps(void *self, uint64_t before) {
  (void)self;
  pthread_mutex_lock(&g_mem.mu);
  uint32_t keep = 0;
  for (uint32_t i = 0; i < g_mem.nedits; i++) {
    if (g_mem.edits[i].ticket == before) g_mem.canceled_edits++;
    else g_mem.edits[keep++] = g_mem.edits[i];
  }
  g_mem.nedits = keep;
  g_mem.pending_map = (keep > 0) ? 1 : 0;
  gpt_cancel_locked(&g_mem, before);
  pthread_mutex_unlock(&g_mem.mu);
}
static int m_present2_async(void *self, ExecHandle p0, ExecHandle p1, uint64_t frame_no,
                            uint32_t flags, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  MockDev *d = (MockDev *)self;
  (void)p0; (void)p1; (void)frame_no;
  pthread_mutex_lock(&d->mu);
  d->p2_last_flags = flags;
  int mode = d->p2_async_mode;
  if (d->p2_waits && mode == 1) m_emit_waits_locked(d, 0u, wait_ev, NULL);
  if (mode == 0) {
    pthread_mutex_unlock(&d->mu);
    return -1; // fall back to synchronous m_present2
  }
  d->p2_async_calls++;
  if (mode == 2) {
    atomic_fetch_add_explicit(&d->p2_dropped, 1ull, memory_order_relaxed);
    pthread_mutex_unlock(&d->mu);
    return -2;
  }
  uint32_t slot = (d->p2_async_calls - 1u) % EXEC_PRESENTS2;
  pthread_mutex_unlock(&d->mu);
  return (int)slot;
}
static int m_present2_inflight(void *self) {
  MockDev *d = (MockDev *)self;
  return (int)atomic_load_explicit(&d->p2_async_inflight, memory_order_acquire);
}
static uint64_t m_hw0_done(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  const uint64_t v = d->use_hw0_done_override ? d->hw0_done_override : execEnded(d->e);
  pthread_mutex_unlock(&d->mu);
  return v;
}
static uint64_t m_row_retiring(void *self, uint32_t row, uint32_t generation) {
  MockDev *d = (MockDev *)self;
  atomic_store_explicit(&d->row_retiring_last_row, row, memory_order_release);
  atomic_store_explicit(&d->row_retiring_last_gen, generation, memory_order_release);
  atomic_fetch_add_explicit(&d->row_retiring_calls, 1u, memory_order_acq_rel);
  return atomic_load_explicit(&d->row_retiring_return_ticket, memory_order_acquire);
}
// The device hook, as exec_metal's t_drain_uav_dirty_ticket, over the mock's slots.
static uint32_t m_drain_uav_dirty_ticket(void *self, uint64_t t, uint32_t *rows, uint32_t max, int *noslot) {
  MockDev *d = (MockDev *)self;
  if (noslot) *noslot = 1;
  if (!d->rbs_on) return 0;
  pthread_mutex_lock(&d->mu);
  const uint32_t n = exec_rb_slot_drain(d->rbs, d->rbs_words, d->rbs_global, t, rows, max, 64u, noslot);
  pthread_mutex_unlock(&d->mu);
  return n;
}
static int (*g_mock_levels_seen)(void *self, const ExecConvert *jobs, uint32_t n);   // test_wait_count.c
static void m_commit(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  m_call_locked(d, 'C');
  uint64_t t = d->cur_ticket;
  uint32_t hw = d->cur_hw;
  uint64_t emitted[EXEC_HW_QUEUES] = {0};
  m_emit_waits_locked(d, hw, d->cur_wait_ev, emitted);
  if (d->n_hw > 1) {
    if (t <= d->signaled_ev[hw]) d->monotonic_violation = 1;
    assert(t > d->signaled_ev[hw]); // strict monotonic signalEvent values per HW queue
    for (uint32_t k = 0; k < d->n_hw; k++) {
      if (k != hw && d->cur_wait_ev[k] >= t) d->dag_violation = 1;
    }
    d->signaled_ev[hw] = t;
  }
  d->total_commits++;
  if (d->nlog < 2048) {
    TicketRec *r = &d->log[d->nlog++];
    r->ticket = t; r->hw = hw; r->barrier = d->cur_barrier;
    memcpy(r->wait_ev, d->cur_wait_ev, sizeof r->wait_ev);
    memcpy(r->emitted_waits, emitted, sizeof r->emitted_waits);
  }
  if (d->tk_times && d->tk_times_n < d->tk_times_cap) {
    uint64_t sub_ns = 0ull, enc_ns = 0ull, open_idle_ns = 0ull;
    int took = execTakeTicketTimesEx(d->e, t, &sub_ns, &enc_ns, &open_idle_ns);
    d->tk_times[d->tk_times_n].ticket = t;
    d->tk_times[d->tk_times_n].submit_ns = sub_ns;
    d->tk_times[d->tk_times_n].enc_start_ns = enc_ns;
    d->tk_times[d->tk_times_n].open_idle_ns = open_idle_ns;
    d->tk_times[d->tk_times_n].commit_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    d->tk_times[d->tk_times_n].took = took;
    d->tk_times_n++;
  }
  int manual = d->manual_complete;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  if (!manual) {
    execTicketEnded(d->e, t, 0, NULL, 0, 0);
  }
}
static void *finish_thread_fn(void *ctx) {
  MockDev *d = (MockDev *)ctx;
  execFinish(d->e);
  pthread_mutex_lock(&d->mu);
  d->active_finish--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return NULL;
}
static void m_abort_ticket(void *self, const char *why) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  pthread_mutex_unlock(&d->mu);
  atomic_fetch_add_explicit(&d->abort_ticket_calls, 1u, memory_order_release);
  execTicketEnded(d->e, t, 1, why ? why : "submission halted", 0, 0);
}
static int m_commit_checked(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  m_call_locked(d, 'C');
  uint64_t t = d->cur_ticket;
  void (*pre_hook)(void *, uint64_t) = d->before_commit_try_hook;
  void *pre_ctx = d->before_commit_try_ctx;
  pthread_mutex_unlock(&d->mu);
  if (pre_hook) pre_hook(pre_ctx, t);
  if (!execCommitTryBegin(d->e, t)) {
    m_abort_ticket(self, "submission halted");
    return 0;
  }
  pthread_mutex_lock(&d->mu);
  uint32_t hw = d->cur_hw;
  uint64_t emitted[EXEC_HW_QUEUES] = {0};
  m_emit_waits_locked(d, hw, d->cur_wait_ev, emitted);
  if (d->n_hw > 1) {
    if (t <= d->signaled_ev[hw]) d->monotonic_violation = 1;
    assert(t > d->signaled_ev[hw]);
    for (uint32_t k = 0; k < d->n_hw; k++) {
      if (k != hw && d->cur_wait_ev[k] >= t) d->dag_violation = 1;
    }
    d->signaled_ev[hw] = t;
  }
  d->total_commits++;
  if (d->nlog < 2048) {
    TicketRec *r = &d->log[d->nlog++];
    r->ticket = t; r->hw = hw; r->barrier = d->cur_barrier;
    memcpy(r->wait_ev, d->cur_wait_ev, sizeof r->wait_ev);
    memcpy(r->emitted_waits, emitted, sizeof r->emitted_waits);
  }
  if (d->tk_times && d->tk_times_n < d->tk_times_cap) {
    uint64_t sub_ns = 0ull, enc_ns = 0ull, open_idle_ns = 0ull;
    int took = execTakeTicketTimesEx(d->e, t, &sub_ns, &enc_ns, &open_idle_ns);
    d->tk_times[d->tk_times_n].ticket = t;
    d->tk_times[d->tk_times_n].submit_ns = sub_ns;
    d->tk_times[d->tk_times_n].enc_start_ns = enc_ns;
    d->tk_times[d->tk_times_n].open_idle_ns = open_idle_ns;
    d->tk_times[d->tk_times_n].commit_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    d->tk_times[d->tk_times_n].took = took;
    d->tk_times_n++;
  }
  int manual = d->manual_complete;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  execCommitEnd(d->e);
  if (!manual) {
    execTicketEnded(d->e, t, 0, NULL, 0, 0);
  }
  return 1;
}
static void m_post(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->active_finish++;
  pthread_mutex_unlock(&d->mu);
  pthread_t th;
  if (pthread_create(&th, NULL, finish_thread_fn, d) == 0) {
    pthread_detach(th);
  } else {
    pthread_mutex_lock(&d->mu);
    d->active_finish--;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
  }
}
static void m_show(void *self, uint32_t slot) {
  MockDev *d = (MockDev *)self;
  atomic_fetch_add_explicit(&d->show_calls, 1u, memory_order_acq_rel);
  if (d->use_layer && slot < EXEC_PRESENTS) execShown(d->e, slot, d->present_tokens[slot], 1ull);
}
static void m_drop(void *self, ExecObject *o) {
  MockDev *d = (MockDev *)self;
  uint64_t lu = atomic_load_explicit(&o->last_used_ticket, memory_order_acquire);
  uint64_t ended = execEnded(d->e);
  pthread_mutex_lock(&d->mu);
  if (lu > ended) d->alloc_young_violations++;
  if (d->ndropped < 64) d->dropped_handles[d->ndropped++] = o->self_handle;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}
// ndropped as m_drop (a finish thread) writes it: loops that poll read it under d->mu.
static uint32_t mock_ndropped(MockDev *d) {
  pthread_mutex_lock(&d->mu);
  const uint32_t n = d->ndropped;
  pthread_mutex_unlock(&d->mu);
  return n;
}
static uint32_t m_reclaim_why(void *self, const ExecObject *o) {
  MockDev *d = (MockDev *)self;
  for (uint32_t k = 0; k < 2; k++) {
    if (!d->busy_h[k] || o->self_handle != d->busy_h[k]) continue;
    uint32_t n = atomic_fetch_add_explicit(&d->looks[k], 1u, memory_order_acq_rel);
    return n < d->busy_looks[k] ? d->busy_bit[k] : 0u;
  }
  return 0u;
}
static void m_row(void *self, uint32_t row) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  if (d->nfreed_rows < 64) d->freed_rows[d->nfreed_rows++] = row;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}
static int m_read(void *self, ExecHandle h, uint32_t l, uint32_t s, const uint32_t r[6], size_t b) {
  (void)self; (void)h; (void)l; (void)s; (void)r; (void)b; return 1;
}
static void m_read_out(void *self, void *out, size_t b) { (void)self; memset(out, 0, b); }
static void m_faults(void *self) { (void)self; }
static void m_destroy(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
}

static void on_fault(void *ctx, const char *name, const char *detail) {
  MockDev *d = (MockDev *)ctx;
  snprintf(d->fault_msg, sizeof d->fault_msg, "%s: %s", name, detail);
  atomic_fetch_add_explicit(&d->fault_count, 1u, memory_order_release);
  if (!d->expect_fault) fprintf(stderr, "UNEXPECTED EXEC FAULT: %s: %s\n", name, detail);
}
static void on_ended(void *ctx, uint64_t ticket, int failed) {
  MockDev *d = (MockDev *)ctx;
  pthread_mutex_lock(&d->mu);
  if (d->nended < 16u) {
    d->ended_tickets[d->nended] = ticket;
    d->ended_failed[d->nended] = failed;
    d->nended++;
  }
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}

static uint32_t g_rt_only;   // ExecDev.rt_only for the next make_exec* (0: the conservative AS span)
static uint32_t g_premap;    // ExecConfig.premap = on_premap_cb for the next make_exec*
static uint64_t m_row_changed(void *self, uint32_t row, uint32_t gen) { (void)row; (void)gen; return atomic_load(&((MockDev *)self)->row_ticket); }
static void m_row_pair(void *self, uint32_t old_row, uint32_t old_gen, uint32_t new_row, uint32_t new_gen) { (void)old_row; (void)old_gen; (void)new_row; (void)new_gen; t_exec_stage.pair = ((MockDev *)self)->stage_says.shared; }
static int m_stage_view_row(void *self, ExecHandle upload, uint32_t new_row, uint32_t new_gen, uint32_t old_row, uint32_t old_gen) {
  MockDev *d = (MockDev *)self;
  (void)new_row; (void)new_gen; (void)old_row; (void)old_gen;
  pthread_mutex_lock(&d->mu);
  d->stage_wait_tex = upload;
  atomic_fetch_add_explicit(&d->stage_calls, 1u, memory_order_relaxed);
  t_exec_stage.why = d->stage_says.why; t_exec_stage.again = d->stage_says.again; t_exec_stage.old_at = d->stage_says.old_at; t_exec_stage.old_tex = d->stage_says.old_tex; t_exec_stage.new_tex = d->stage_says.new_tex;
  t_exec_stage.now = d->stage_says.now; t_exec_stage.pair = d->stage_says.pair; t_exec_stage.to_first = d->stage_says.to_first; t_exec_stage.new_first = d->stage_says.new_first;
  if (!d->stage_says.why) atomic_store_explicit(&d->stage_ready, 1u, memory_order_release);
  pthread_mutex_unlock(&d->mu);
  if (d->stage_does) d->stage_does(d);
  return !d->stage_says.why;
}
static int m_has_ready_staged_views(void *self) {
  MockDev *d = (MockDev *)self;
  if (!atomic_load_explicit(&d->stage_ready, memory_order_acquire)) return 0;
  pthread_mutex_lock(&d->mu);
  ExecHandle h = d->stage_wait_tex;
  pthread_mutex_unlock(&d->mu);
  ExecObject *o = h ? execObject(h) : NULL;
  return (!o || atomic_load_explicit(&o->queued_uploads, memory_order_acquire) == 0u) ? 1 : 0;
}
static void m_flush_staged_views(void *self) {
  MockDev *d = (MockDev *)self;
  if (!m_has_ready_staged_views(self)) return;
  pthread_mutex_lock(&d->mu);
  atomic_store_explicit(&d->stage_ready, 0u, memory_order_release);
  atomic_fetch_add_explicit(&d->stage_flushes, 1u, memory_order_relaxed);
  d->stage_last_flush_ticket = d->cur_ticket;
  d->stage_last_flush_hw = d->cur_hw;
  d->did_global_sync_cur = 1;
  pthread_mutex_unlock(&d->mu);
}
static int g_mock_mat_lazy = 0;   // m_materialize_upload_targets is set when non-zero
static int g_mock_hw_out_on = 0;  // Wire m_hw_outstanding when non-zero
static uint32_t m_hw_outstanding(void *self, uint32_t hw) {
  MockDev *d = (MockDev *)self;
  return hw < EXEC_HW_QUEUES ? atomic_load_explicit(&d->fake_hw_out[hw], memory_order_acquire) : 0u;
}
static int m_materialize_upload_targets(void *self, const ExecConvert *jobs, uint32_t n) {
  MockDev *d = (MockDev *)self;
  atomic_fetch_add_explicit(&d->mat_lazy_calls, 1u, memory_order_relaxed);
  for (uint32_t k = 0; k < n; k++) {
    if (jobs[k].to_title || !jobs[k].texture) continue;
    ExecObject *o = execObject(jobs[k].texture);
    if (!o || o->kind != EXEC_TEXTURE) continue;
    ExecObject *r = (o->view && o->parent) ? execObject(o->parent) : o;
    if (!r || r->kind != EXEC_TEXTURE) continue;
    if (o->was_demat || r->was_demat) continue;
    if (o->lazy || !o->object) { o->object = (void *)0x1; __atomic_store_n(&o->lazy, 0, __ATOMIC_RELEASE); }
    if (r->lazy || !r->object) { r->object = (void *)0x1; __atomic_store_n(&r->lazy, 0, __ATOMIC_RELEASE); }
  }
  return 1;
}
static Exec *make_exec_flags_q(MockDev *d, uint32_t queues, uint32_t n_hw, int manual, uint32_t flags) {
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  g_mem.low = 1;

  memset(d, 0, sizeof *d);
  pthread_mutex_init(&d->mu, NULL);
  pthread_cond_init(&d->cv, NULL);
  d->n_hw = n_hw;
  d->manual_complete = manual;
  g_cur_dev = d;

  ExecDev dev = {
    .self = d, .queue = (void *)0x1, .hw_queues = n_hw,
    .begin = m_begin, .sync_hw = m_sync_hw, .serial_only = m_serial_only,
    .pending_global_sync = m_pending_global_sync, .take_global_sync = m_take_global_sync,
    .jobs = m_jobs, .ops = m_ops, .present = m_present, .commit = m_commit,
    .post = m_post, .show = m_show, .present2 = m_present2, .show2 = m_show2, .drop = m_drop, .row = m_row,
    .read = m_read, .read_out = m_read_out, .faults = m_faults, .destroy = m_destroy,
    .set_max_barriers = m_set_max_barriers, .present2_dropped = m_present2_dropped,
    .wait_present2 = m_wait_present2, .wake_shutdown = m_wake_shutdown, .quiesce = m_quiesce,
    .queue_barrier = m_queue_barrier,
    .set_pass_prof = m_set_pass_prof, .detach_pass_prof = m_detach_pass_prof,
    .finish_pass_prof = m_finish_pass_prof,
    .set_timed_can_opt = m_set_timed_can_opt,
    .cancel_maps = m_cancel_maps,
    .abort_ticket = m_abort_ticket,
    .commit_checked = m_commit_checked,
    .present2_async = m_present2_async,
    .present2_inflight = m_present2_inflight,
    .stage_view_row = m_stage_view_row, .row_changed = m_row_changed, .row_pair = m_row_pair,
    .has_ready_staged_views = m_has_ready_staged_views,
    .flush_staged_views = m_flush_staged_views,
    .range_alias = m_range_alias, .jobs_multi = m_jobs_multi, .gpu_page_at = m_gpu_page_at,
    .reclaim_why = m_reclaim_why,
    .drain_uav_dirty_ticket = m_drain_uav_dirty_ticket,
    .rt_only = g_rt_only,
    .hw0_done = m_hw0_done,
    .hw_outstanding = g_mock_hw_out_on ? m_hw_outstanding : NULL,
    .materialize_upload_targets = g_mock_mat_lazy ? m_materialize_upload_targets : NULL,
    .levels_seen = g_mock_levels_seen,
    .row_retiring = m_row_retiring,
  };
  ExecConfig cfg = {.flags = flags, .queues = queues, .view_rows = 64, .sampler_rows = 64, .ended = on_ended, .fault = on_fault, .mapped = on_mapped_cb, .premap = g_premap ? on_premap_cb : NULL, .ctx = d};
  ExecErr why = EXEC_OK;
  d->e = execMake(&dev, &g_mem, &cfg, &why);
  assert(d->e && why == EXEC_OK);
  if (queues >= 1u) execSetQueueType(d->e, 0, EXEC_QUEUE_DIRECT);
  if (queues >= 2u) execSetQueueType(d->e, 1, EXEC_QUEUE_COMPUTE);
  if (queues >= 3u) execSetQueueType(d->e, 2, EXEC_QUEUE_COPY);
  return d->e;
}

static Exec *make_exec_flags(MockDev *d, uint32_t n_hw, int manual, uint32_t flags) {
  return make_exec_flags_q(d, 4u, n_hw, manual, flags);
}

static Exec *make_exec(MockDev *d, uint32_t n_hw, int manual) {
  return make_exec_flags(d, n_hw, manual, EXEC_CHECK_FATAL);
}

// The mock logs a ticket inside the commit. What exec writes down after it (stamps, counters, callbacks) follows a moment
// later, on a loaded machine much later. running_arrival goes back to 0 at the very end. The wait has a limit because
// some tests hold exec's thread on purpose.
static void mock_settled(MockDev *d) {
  for (int k = 0; k < 1000 && execRunningArrival(d->e); k++) usleep(100);
}
static void wait_log_count(MockDev *d, uint32_t want) {
  pthread_mutex_lock(&d->mu);
  while (d->nlog < want) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
  mock_settled(d);
}
static int wait_log_count_timeout(MockDev *d, uint32_t want, uint64_t timeout_ms) {
  uint64_t waited = 0;
  pthread_mutex_lock(&d->mu);
  while (d->nlog < want && waited < timeout_ms) {
    struct timespec ts = {0, 10000000};
    pthread_cond_timedwait_relative_np(&d->cv, &d->mu, &ts);
    waited += 10;
  }
  int ok = d->nlog >= want;
  pthread_mutex_unlock(&d->mu);
  if (ok) mock_settled(d);
  return ok;
}
static int wait_ops_seen_timeout(MockDev *d, uint64_t want, uint64_t timeout_ms) {
  uint64_t waited = 0;
  pthread_mutex_lock(&d->mu);
  while (d->ops_seen < want && waited < timeout_ms) {
    struct timespec ts = {0, 10000000};
    pthread_cond_timedwait_relative_np(&d->cv, &d->mu, &ts);
    waited += 10;
  }
  int ok = d->ops_seen >= want;
  pthread_mutex_unlock(&d->mu);
  return ok;
}
static void wait_active_finish_idle(MockDev *d) {
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
}

static ExecHandle make_compute_pipe(Exec *e) {
  ExecObject o = {.kind = EXEC_PIPE_COMPUTE, .group = {64, 1, 1}, .guest_group = {64, 1, 1}};
  ExecHandle h = execAdd(e, &o);
  execObject(h)->self_handle = h;
  return h;
}
static ExecHandle make_tex(Exec *e) {
  ExecObject o = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 7};
  ExecHandle h = execAdd(e, &o);
  execObject(h)->self_handle = h;
  return h;
}

typedef struct {
  ExecOp ops[2];
  ExecDispatch disp;
  ExecBind bind;
  ExecCopy copy;
  ExecLabel label;
  ExecStream s;
} SimpleStream;

static void init_disp_stream(SimpleStream *st, ExecHandle pipe) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_DISPATCH, 0};
  st->disp = (ExecDispatch){.pipeline = pipe, .count = {1, 1, 1}};
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ndispatches = 1, .nbinds = 1,
                       .ops = st->ops, .dispatches = &st->disp, .binds = &st->bind};
}

static void init_copy_stream(SimpleStream *st, ExecHandle src, ExecHandle dst, uint32_t kind) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_COPY, 0};
  st->copy = (ExecCopy){.kind = kind, .from_texture = src, .to_texture = dst,
                        .from_va = (uint64_t)src | ((uint64_t)dst << 32),
                        .size = {64, 64, 1}};
  if (kind == EXEC_COPY_SCALE) { st->copy.to_origin[0] = 64; st->copy.to_origin[1] = 64; st->copy.to_origin[2] = 1; }
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ncopies = 1,
                       .ops = st->ops, .copies = &st->copy};
}

static void init_label_stream(SimpleStream *st, uint64_t va, uint64_t val) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_LABEL, 0};
  st->label = (ExecLabel){.va = va, .value = val, .bytes = 8, .clock = 0};
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .nlabels = 1,
                       .ops = st->ops, .labels = &st->label};
}

static void test_concurrent_overlap_and_routing(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s_init, s_dir, s_cmp, s_cpy;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s_dir, pipe);
  init_disp_stream(&s_cmp, pipe);
  init_copy_stream(&s_cpy, t0, t1, EXEC_COPY_TEXTURE);

  // Ticket 1 initializes m->zeroAt on hw=0
  assert(execSubmit(e, 0, &s_init.s) != 0);
  execDrain(e);
  assert(d.nlog == 1 && d.log[0].hw == 0 && d.log[0].barrier == 1);

  // Submit independent work to Direct (q=0), Compute (q=1), Copy (q=2)
  assert(execSubmit(e, 0, &s_dir.s) != 0);
  assert(execSubmit(e, 1, &s_cmp.s) != 0);
  assert(execSubmit(e, 2, &s_cpy.s) != 0);
  execDrain(e);

  assert(d.nlog == 4);
  assert(d.log[1].hw == 0); // Direct
  assert(d.log[2].hw == 1); // Async Compute
  assert(d.log[3].hw == 2); // Async Copy
  // Compute & Copy must only wait for ticket 1 (zeroAt init), not ticket 2 (Direct).
  assert(d.log[2].wait_ev[0] == 1 && d.log[2].wait_ev[2] == 0);
  assert(d.log[3].wait_ev[0] == 1 && d.log[3].wait_ev[1] == 0);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_concurrent_overlap_and_routing\n");
}

static void test_fence_cross_queue_and_transitive(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s_a, s_b, s_c, s_d;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_a, pipe);
  init_disp_stream(&s_b, pipe);
  init_disp_stream(&s_c, pipe);
  init_disp_stream(&s_d, pipe);

  uint64_t cell1 = 0, cell2 = 0, cell3 = 0;
  ExecFence *f1 = execFence(e, &cell1);
  ExecFence *f2 = execFence(e, &cell2);
  ExecFence *f3 = execFence(e, &cell3);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  // Direct submits Shadow (s_a), signals f1, then submits GBuffer (s_b) at once; Compute waits on f1 and submits SSAO (s_c). A gate has WAIT(f1, 1)
  // queued before s_a runs; s_c must wait on s_a (ticket 2) and not on s_b (ticket 3).
  execGate(e, 1);
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s_a.s) != 0);
  execSignal(e, 0, f1, 1);
  assert(execSubmit(e, 0, &s_b.s) != 0);
  execWait(e, 1, f1, 1);
  assert(execSubmit(e, 1, &s_c.s) != 0);
  execSignal(e, 1, f2, 1);
  // Transitive hop through Copy queue (q=2) with no submit on q=2.
  execWait(e, 2, f2, 1);
  execSignal(e, 2, f3, 1);
  execWait(e, 0, f3, 1);
  assert(execSubmit(e, 0, &s_d.s) != 0);
  execBatchEnd(e);
  execGate(e, 0);
  execDrain(e);

  // Verify s_a and s_b were split by SIGNAL into tickets 2 and 3, s_c is ticket 4 on hw=1 waiting only for ticket 2,
  // and s_d is ticket 5 on hw=0 waiting transitively for ticket 4 on hw=1.
  assert(d.nlog == 5);
  assert(d.log[1].hw == 0 && d.log[1].ticket == 2); // s_a
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3); // s_b
  assert(d.log[3].hw == 1 && d.log[3].ticket == 4); // s_c
  assert(d.log[3].wait_ev[0] == 2);                 // waits for s_a (2), overlaps s_b (3).
  assert(d.log[4].hw == 0 && d.log[4].ticket == 5); // s_d
  assert(d.log[4].wait_ev[1] == 4);                 // transitive wait on s_c (4) via f2 -> q2 -> f3.
  assert(cell1 == 1 && cell2 == 1 && cell3 == 1);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);

  // The wait that comes late: when s_a -> SIGNAL(f1,1) -> s_b are one ticket before WAIT(f1,1) arrives, s_c waits on that HW0 ticket and s_d keeps
  // the indirect HW1 wait.
  {
    MockDev d2;
    Exec *e2 = make_exec(&d2, EXEC_HW_QUEUES, 0);
    ExecHandle pipe2 = make_compute_pipe(e2);
    SimpleStream m0, ma, mb, mc, md;
    init_disp_stream(&m0, pipe2);
    init_disp_stream(&ma, pipe2);
    init_disp_stream(&mb, pipe2);
    init_disp_stream(&mc, pipe2);
    init_disp_stream(&md, pipe2);
    uint64_t mc1 = 0, mc2 = 0, mc3 = 0;
    ExecFence *mf1 = execFence(e2, &mc1), *mf2 = execFence(e2, &mc2), *mf3 = execFence(e2, &mc3);
    assert(execSubmit(e2, 0, &m0.s) != 0);
    execDrain(e2);
    // Enqueue s_a -> SIGNAL(mf1, 1) -> s_b while batch is open and let exec encode both into ticket 2.
    execBatchBegin(e2);
    assert(execSubmit(e2, 0, &ma.s) != 0);
    execSignal(e2, 0, mf1, 1);
    assert(execSubmit(e2, 0, &mb.s) != 0);
    execPoke(e2);
    for (int tries = 0; tries < 500; tries++) {
      pthread_mutex_lock(&d2.mu); uint64_t seen = d2.ops_seen; pthread_mutex_unlock(&d2.mu);
      if (seen >= 3ull) break; // m0 + ma + mb all encoded
      usleep(100);
    }
    // Now enqueue late WAIT(mf1, 1) + HW1 s_c + transitive hop mf2 -> q2 -> mf3 -> HW0 s_d.
    execWait(e2, 1, mf1, 1);
    assert(execSubmit(e2, 1, &mc.s) != 0);
    execSignal(e2, 1, mf2, 1);
    execWait(e2, 2, mf2, 1);
    execSignal(e2, 2, mf3, 1);
    execWait(e2, 0, mf3, 1);
    assert(execSubmit(e2, 0, &md.s) != 0);
    execBatchEnd(e2);
    execDrain(e2);
    assert(d2.nlog == 4); // ticket 1=m0, ticket 2=(ma+mb merged), ticket 3=mc(hw=1), ticket 4=md(hw=0)
    assert(d2.log[1].hw == 0 && d2.log[1].ticket == 2);
    assert(d2.log[2].hw == 1 && d2.log[2].ticket == 3 && d2.log[2].wait_ev[0] == 2);
    assert(d2.log[3].hw == 0 && d2.log[3].ticket == 4 && d2.log[3].wait_ev[1] == 3);
    assert(mc1 == 1 && mc2 == 1 && mc3 == 1);
    assert(!d2.dag_violation && d2.fault_msg[0] == 0);
    execDestroy(e2);
  }
  printf("PASS test_fence_cross_queue_and_transitive\n");
}

static void test_label_wait_cross_queue(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s_lbl, s_cons;
  init_disp_stream(&s0, pipe);
  init_label_stream(&s_lbl, 0x8000001000ull, 42);
  init_disp_stream(&s_cons, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  // Direct (q=0) waits on label; Compute (q=1) writes label on hw=1.
  execWaitLabel(e, 0, 0x8000001000ull, 8, 42);
  assert(execSubmit(e, 0, &s_cons.s) != 0);
  assert(execSubmit(e, 1, &s_lbl.s) != 0);
  execDrain(e);

  assert(d.nlog == 3);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2); // label written on hw=1
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3); // consumer on hw=0
  assert(d.log[2].wait_ev[1] == 2);                 // hw=0 waited for hw=1 ticket 2.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_label_wait_cross_queue\n");
}

static void test_convert_lane_coherence(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e);
  SimpleStream s0, s_c1, s_c2;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_c1, pipe);
  init_disp_stream(&s_c2, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  // Compute (hw=1) writes, then CONVERT (LANE, hw=0) runs, then Compute (hw=1) reads.
  assert(execSubmit(e, 1, &s_c1.s) != 0);
  GpuConvertJob job = {.texture = tex, .va = 0x8000000000ull, .bytes = 4096};
  execConvert(e, &job, 1);
  assert(execSubmit(e, 1, &s_c2.s) != 0);
  execDrain(e);

  assert(d.nlog == 4);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2); // s_c1 on hw=1
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3); // CONVERT on hw=0
  assert(d.log[2].wait_ev[1] == 2);                 // CONVERT waited for hw=1 ticket 2.
  assert(d.log[3].hw == 1 && d.log[3].ticket == 4); // s_c2 on hw=1
  assert(d.log[3].wait_ev[0] == 3);                 // s_c2 waited for CONVERT ticket 3.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_convert_lane_coherence\n");
}

static void test_map_sync_drains_and_syncs_back(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s_c1, s_c2;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_c1, pipe);
  init_disp_stream(&s_c2, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  assert(execSubmit(e, 1, &s_c1.s) != 0);
  wait_log_count(&d, 2);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2);

  ExecMap m = {.va = 0x8000010000ull, .first_page = 0, .pages = 1};
  uint32_t pg = 0;
  assert(execMapSync(e, &m, 1, &pg, 1) == 1);
  assert(g_mem.map_submit_calls == 1);
  assert(g_mem.map_sync_hw_before_submit >= 1); // sync_hw ran strictly before memGpuSubmit.
  assert(d.last_sync_dst == 0 && d.last_sync_wait[1] >= 2);

  assert(execSubmit(e, 1, &s_c2.s) != 0);
  execDrain(e);
  assert(d.nlog == 4);
  assert(d.log[2].hw == 0 && d.log[2].barrier == 1 && d.log[2].ticket == 3);
  assert(d.log[3].hw == 1 && d.log[3].ticket == 4);
  assert(d.log[3].wait_ev[0] >= 3); // Compute waited for page map ticket 3.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_map_sync_drains_and_syncs_back\n");
}

static _Atomic int g_defer_ran = 0;
static void defer_cb(void *ctx) {
  if (ctx) {
    MockDev *d = (MockDev *)ctx;
    assert(atomic_load_explicit(&d->quiesced_flag, memory_order_acquire) == 1);
  }
  atomic_store_explicit(&g_defer_ran, 1, memory_order_release);
}

// Use the real tracker on two disjoint 64 KiB pages. Hold the older
// completion callback even though the GPU has finished the later export.
typedef struct {
  Exec *e;
  XnRa *ra;
  XnCohTouchItem holder;
  _Atomic uint64_t published;
} SyncReadback;

static void *sync_readback(void *ctx) {
  SyncReadback *r = ctx;
  XnCohConvertJob buf[4];
  XnCohJobList jobs = {0};
  xn_coh_touch_readback_jobs(r->ra, 0, NULL, &r->holder, 1, 0, buf, 4, &jobs);
  assert(jobs.count == 1 && jobs.items[0].to_title && jobs.items[0].bytes == 16384);
  uint64_t t = execConvertSync(r->e, (const GpuConvertJob *)jobs.items, jobs.count);
  xn_coh_jobs_free(&jobs);
  xn_coh_touch_readback_done(r->ra, 0, t, &r->holder, 1);
  atomic_store(&r->published, t);
  return NULL;
}

static void test_sync_readback_out_of_order(void) {
  MockDev d;
  Exec *e = make_exec(&d, 2, 1);
  XnRa *ra = xn_ra_create(64);
  assert(ra);
  ExecHandle tex[2] = {make_tex(e), make_tex(e)};
  uint64_t va = 0x8000000000ull;
  XnCohTexAll all = {.planes = 1, .bytes = 65536};
  all.plane[0] = (XnCohTexPlane){.bytes = 65536, .slab = 65536, .e = 2, .block = 1, .levels = 1, .slabs = 1,
      .level = {{.bytes = 65536, .pitch = 256, .w = 256, .h = 64, .d = 1, .row = 1024}}};
  for (uint32_t k = 0; k < 2; k++) {
    XnCohLayout l = {.va = va + k * 65536, .bytes = 65536, .plane_bytes = {65536}, .dim = 2, .width = 256,
                     .height = 64, .depth = 1, .levels = 1, .slices = 1, .format = 87, .planes = 1,
                     .family = 1, .plane0_e = 2, .plane0_block = 1};
    uint32_t page = 100 + k, tid, sid;
    uint8_t fresh, dead;
    assert(!xn_coh_add_ex(ra, &l, &all, tex[k], 0, 1, &page, 1, 0, &tid, &sid, &fresh) && fresh);
    XnCohMark marks[4];
    XnCohMarkList ml = {0};
    XnCohOldItemList old = {0};
    assert(xn_coh_current_begin(ra, sid, 1, marks, 4, &ml, NULL, 0, &old) && !old.count);
    xn_coh_marks_free(&ml);
    xn_coh_old_items_free(&old);
    xn_coh_current_finish(ra, sid, 3 /* Gpu */, NULL, 0, marks, 4, &ml, &dead);
    xn_coh_marks_free(&ml);
    xn_coh_unpin_stor(ra, sid);
  }
  GpuConvertJob unrelated = {.texture = tex[0], .va = va, .bytes = 16384, .to_title = 1};
  execConvert(e, &unrelated, 1);
  wait_log_count(&d, 1);
  uint64_t cell = 0, ticket;
  execSignalMaint(e, execFence(e, &cell), 1);
  SyncReadback r = {.e = e, .ra = ra};
  XnCohTouchItemList items = {0};
  uint8_t dead, grant;
  assert(xn_coh_touch_begin_ex(ra, 101, 0, 0, 1, 0, va + 65536, 4, 0, 1, 0, NULL, &ticket, &dead, &grant,
                            &r.holder, 1, &items, 0) == XN_COH_TOUCH_READBACK);
  assert(items.count == 1 && items.items == &r.holder);
  pthread_t th;
  assert(!pthread_create(&th, NULL, sync_readback, &r));
  wait_log_count(&d, 2);
  assert(!atomic_load(&r.published));
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  for (int k = 0; k < 1000 && !atomic_load(&r.published); k++) usleep(1000);
  assert(atomic_load(&r.published) == 2);
  pthread_join(th, NULL);
  xn_coh_touch_items_free(&items);
  assert(!execEnded(e) && !g_mem.ended_calls && !d.nended && !__atomic_load_n(&cell, __ATOMIC_ACQUIRE));
  XnCohHPart part[4];
  int32_t found;
  assert(!xn_coh_h_parts(ra, tex[0], 0, part, 4, &found) && found);
  assert(xn_coh_h_parts(ra, tex[1], 0, part, 4, &found) == 1 && part[0].page == 101 && !part[0].part);
  xn_coh_assert_invariants(ra);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(execEnded(e) == 2 && g_mem.ended_calls == 2 && d.nended == 2 && cell == 1);
  assert(!d.dag_violation && !d.fault_msg[0]);
  execDestroy(e);
  xn_ra_destroy(ra);
  printf("PASS test_sync_readback_out_of_order\n");
}

static void test_out_of_order_retirement_safety(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e);
  SimpleStream s_init, s_slow, s_fast;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s_slow, pipe);
  init_disp_stream(&s_fast, pipe);

  // Ticket 1 (init)
  assert(execSubmit(e, 0, &s_init.s) != 0);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execWaitTicket(e, 1);

  // Submit slow Direct (ticket 2, hw=0) and fast Async Compute (ticket 3, hw=1)
  assert(execSubmit(e, 0, &s_slow.s) != 0);
  assert(execSubmit(e, 1, &s_fast.s) != 0);
  wait_log_count(&d, 3);
  assert(d.log[1].hw == 0 && d.log[1].ticket == 2);
  assert(d.log[2].hw == 1 && d.log[2].ticket == 3);

  // Queue deferred texture release & demat callback after both tickets
  atomic_store(&g_defer_ran, 0);
  execReleaseAfterQueued(e, tex);
  execDeferAfterQueued(e, defer_cb, NULL);

  // Complete ticket 3 (hw=1) first while ticket 2 (hw=0) is still IN FLIGHT.
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  usleep(20000);
  assert(execEnded(e) == 1);          // contiguous frontier must not jump to 3.
  assert(g_mem.last_ended_ticket == 1);
  assert(d.ndropped == 0);            // texture must not be dropped while hw=0 ticket 2 is in flight.
  assert(atomic_load(&g_defer_ran) == 0);

  // Now complete ticket 2 (hw=0): frontier advances contiguously 2 -> 3 and retires both.
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execDrain(e);
  assert(execEnded(e) == 3);
  assert(g_mem.last_ended_ticket == 3);
  assert(d.ndropped == 1 && d.dropped_handles[0] == tex);
  assert(atomic_load(&g_defer_ran) == 1);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_out_of_order_retirement_safety\n");
}

// A released handle's storage is reclaimed by execFinish only after its drop retired AND every item queued
// before the drop retired; until then execObjectRaw still has the (dead) slot.
static void test_r86_handle_pool_reclaim(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e), tex2 = make_tex(e);
  ExecPoolStats p0; execPoolStats(&p0);
  SimpleStream s1, s2, s3;
  init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe); init_disp_stream(&s3, pipe);
  // 1. Release after ticket 1: dropped and (nothing else queued) reclaimed when ticket 1 ends.
  assert(execSubmit(e, 0, &s1.s) != 0);
  wait_log_count(&d, 1);
  execReleaseAfterQueued(e, tex);
  usleep(5000);
  assert(d.ndropped == 0 && execObject(tex) != NULL);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execWaitTicket(e, 1);
  for (int i = 0; i < 400 && mock_ndropped(&d) < 1; i++) usleep(5000);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 1 && d.dropped_handles[0] == tex);
  assert(execObject(tex) == NULL);
  ExecPoolStats p1; execPoolStats(&p1);
  assert(execObjectRaw(tex) == NULL && p1.reclaimed == p0.reclaimed + 1u && p1.quarantined >= 1u);
  // 2. Release after ticket 2 while ticket 3 (queued before the drop runs) is still in flight: dropped at ticket 2's
  //    end, but the slot stays (Raw non-NULL, alive 0) until ticket 3 ends too.
  assert(execSubmit(e, 0, &s2.s) != 0);
  wait_log_count(&d, 2);
  execReleaseAfterQueued(e, tex2);
  assert(execSubmit(e, 0, &s3.s) != 0);
  wait_log_count(&d, 3);
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execWaitTicket(e, 2);
  for (int i = 0; i < 400 && mock_ndropped(&d) < 2; i++) usleep(5000);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 2 && d.dropped_handles[1] == tex2);
  ExecObject *raw2 = execObjectRaw(tex2);
  assert(execObject(tex2) == NULL && raw2 != NULL && atomic_load(&raw2->alive) == 0u);
  ExecPoolStats p2; execPoolStats(&p2);
  assert(p2.reclaimed == p1.reclaimed);
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execWaitTicket(e, 3);
  usleep(20000);
  wait_active_finish_idle(&d);
  ExecPoolStats p3; execPoolStats(&p3);
  assert(execObjectRaw(tex2) == NULL && p3.reclaimed == p1.reclaimed + 1u);
  // Ids stay unique and increasing: a new handle never takes a reclaimed id.
  ExecHandle tex3 = make_tex(e);
  assert(tex3 > tex2 && tex2 > tex && execObject(tex3) != NULL && execObject(tex3)->width == 64u);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_r86_handle_pool_reclaim\n");
}

// A dropped handle that a device link keeps for many tickets after its drop has retired. One that is busy for 10 looks is reclaimed on the fast
// schedule; one busy for 30 looks (the fast ones are 24, 2 to 256 tickets apart) is counted stuck once with its EXEC_RW reason, parked, looked at
// again by park_pass and reclaimed when the link goes. None may leak.
__attribute__((noinline)) static void test_r86_reclaim_outlives_fast_schedule(void) {   // own frame: ASan main is near 8 MiB
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle shortt = make_tex(e), longt = make_tex(e);
  d.busy_h[0] = shortt; d.busy_looks[0] = 10; d.busy_bit[0] = EXEC_RW_DEV_VIEWS;
  d.busy_h[1] = longt;  d.busy_looks[1] = 30; d.busy_bit[1] = EXEC_RW_DEV_ROW;
  ExecPoolStats p0; execPoolStats(&p0);
  SimpleStream s;
  init_disp_stream(&s, pipe);
  assert(execSubmit(e, 0, &s.s) != 0);
  execReleaseAfterQueued(e, shortt);
  execReleaseAfterQueued(e, longt);
  execDrain(e);
  // Phase 1: tickets until the long one exhausts the fast schedule; the short one is reclaimed on the way.
  ExecPoolStats p;
  uint32_t n1 = 0;
  for (;; n1++) {
    assert(n1 < 8000u);
    assert(execSubmit(e, 0, &s.s) != 0);
    execDrain(e);
    wait_active_finish_idle(&d);
    execPoolStats(&p);
    if (p.stuck > p0.stuck) break;
  }
  assert(atomic_load(&d.looks[0]) == 11u && execObjectRaw(shortt) == NULL);   // 10 busy + the one that reclaimed it
  assert(atomic_load(&d.looks[1]) == 24u);
  assert(p.stuck == p0.stuck + 1u && p.parked == p0.parked + 1u && p.late == p0.late);
  assert(p.why[5] == p0.why[5] + 1u && p.why[6] == p0.why[6]);   // EXEC_RW_DEV_ROW (bit 5) held it, not VIEWS
  assert(execObject(longt) == NULL && execObjectRaw(longt) != NULL);   // dead, slot still held (not leaked: parked)
  assert(n1 > 4000u);   // ~4.6k tickets of fast looks
  // Phase 2: park_pass re-looks it every PARK_EVERY tickets; looks 25..30 are busy, the 31st reclaims it.
  uint32_t n2 = 0;
  for (;; n2++) {
    assert(n2 < 2000u);
    assert(execSubmit(e, 0, &s.s) != 0);
    execDrain(e);
    wait_active_finish_idle(&d);
    execPoolStats(&p);
    if (p.late > p0.late) break;
  }
  assert(atomic_load(&d.looks[1]) == 31u);
  assert(execObjectRaw(longt) == NULL);
  assert(p.parked == p0.parked && p.late == p0.late + 1u && p.stuck == p0.stuck + 1u);
  assert(p.reclaimed >= p0.reclaimed + 2u);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_r86_reclaim_outlives_fast_schedule (fast=%u tickets, parked=%u tickets)\n", n1, n2);
}

// execAdd starts every handle's counts at 0. A view is made by copying the source texture's ExecObject, whose counts of pending and queued uploads no
// upload would ever take back from the view. (A) Views made while the parent's upload on MAINT is queued or in flight start clean, and parent and
// views dropped then are all reclaimed. (B) When exec dies, the drain gives back the pending count of an upload that never ran.
static uint32_t pend_up(ExecHandle h) { return atomic_load(&execObjectRaw(h)->pending_uploads); }
static uint32_t queued_up(ExecHandle h) { return atomic_load(&execObjectRaw(h)->queued_uploads); }
static ExecHandle make_view_copy(Exec *e, ExecHandle parent) {   // as exec_metal's lazy view: a copy of the parent
  ExecObject v = *execObjectRaw(parent);
  v.alive = 0; v.view = 1; v.lazy = 1; v.parent = parent; v.object = NULL;
  v.head_row = 0; v.head_view = 0; v.prev_view = 0; v.next_view = 0;
  ExecHandle h = execAdd(e, &v);
  execObject(h)->self_handle = h;
  return h;
}
// A copy back to guest memory holds the storage of its texture from the moment it is queued, on every lane, also through a
// view, until its ticket has ended (execTextureDematerializeEx with EXEC_DEMAT_REQUIRE_IDLE asks execExportHoldsStorage).
__attribute__((noinline)) static void test_queued_export_holds_storage(void) {
  for (int way = 0; way < 6; way++) {   // 0 lane 0, 1 MAINT, 2 lane 1 through a view, 3 no bytes, 4 the exec dies, 5 as 0 without the count
    if (way < 5) setenv("XNATIVE_MEMGATE", "1", 1); else unsetenv("XNATIVE_MEMGATE");
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, 1, 1 /* manual_complete */);
    ExecHandle pipe = make_compute_pipe(e), tex = make_tex(e), other = make_tex(e), view = make_view_copy(e, tex);
    if (way == 4) {
      d->expect_fault = 1;
      SimpleStream s1; init_disp_stream(&s1, pipe);
      assert(execSubmit(e, 0, &s1.s) != 0);
      assert(wait_log_count_timeout(d, 1, 2000));
    }
    ExecConvert j = {.texture = way == 2 ? view : tex, .va = 0x8012000000ull, .bytes = way == 3 ? 0u : 4096u, .to_title = 1};
    execGate(e, 1);
    if (way == 1) execConvertMaintUpload(e, &j, 1);   // whatever the name says, it takes both directions
    else execConvertAsyncOnQueue(e, way == 2 ? 1u : 0u, &j, 1, NULL, NULL);
    assert(execTexExportPending(tex));   // queued, not encoded
    if (way == 2) assert(execTexExportPending(view));
    assert(!execTexExportPending(other) && !execTexUploadPending(tex));
    uint64_t asks, textures;
    assert(!execExportHoldsStorage(e, other));
    assert(execExportHoldsStorage(e, tex) && execExportHoldsStorage(e, tex));
    execExportHoldStats(e, &asks, &textures);
    assert(asks == (way == 5 ? 0u : 2u) && textures == (way == 5 ? 0u : 1u));
    if (way == 4) execTicketEnded(e, 1, 1, "injected gpu err on ticket 1", 0, 0);
    execGate(e, 0);
    if (way != 4) {
      assert(wait_log_count_timeout(d, 1, 2000));
      if (way < 3 || way == 5) assert(execTexExportPending(tex));   // encoded, in flight
      execTicketEnded(e, 1, 0, NULL, 0, 0);
      execWaitTicket(e, 1);
    }
    for (int i = 0; i < 400 && (execTexExportPending(tex) || execTexExportPending(view)); i++) usleep(5000);
    assert(!execTexExportPending(tex) && !execTexExportPending(view));
    assert(!execExportHoldsStorage(e, tex));
    execDestroy(e);
    free(d);
  }
  printf("PASS test_queued_export_holds_storage\n");
}
__attribute__((noinline)) static void test_r86_upload_counts_not_inherited(void) {
  {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
    ExecHandle tex = make_tex(e);
    ExecPoolStats p0; execPoolStats(&p0);
    GpuConvertJob j = {.texture = tex, .va = 0x8010000000ull, .bytes = 4096};
    execGate(e, 1);
    execConvertMaintUpload(e, &j, 1);
    assert(pend_up(tex) == 1u && queued_up(tex) == 1u);
    // A view made while the parent's upload is queued, dropped while it is still queued.
    ExecHandle vq = make_view_copy(e, tex);
    assert(pend_up(vq) == 0u && queued_up(vq) == 0u && atomic_load(&execObjectRaw(vq)->rt_live) == 0u);
    execReleaseAfterQueued(e, vq);
    execGate(e, 0);
    assert(wait_log_count_timeout(d, 1, 2000));   // the upload is encoded into ticket 1, in flight
    for (int i = 0; i < 400 && queued_up(tex) != 0u; i++) usleep(5000);
    assert(pend_up(tex) == 1u && queued_up(tex) == 0u);
    // A view made while the parent's upload is in flight; it and the parent are dropped while it is still in flight.
    ExecHandle vf = make_view_copy(e, tex);
    assert(pend_up(vf) == 0u && queued_up(vf) == 0u);
    execReleaseAfterQueued(e, vf);
    execReleaseAfterQueued(e, tex);
    usleep(5000);
    assert(execObjectRaw(tex) != NULL && pend_up(tex) == 1u);   // ticket 1 not ended: nothing reclaimed under it
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execWaitTicket(e, 1);
    for (int i = 0; i < 400 && mock_ndropped(d) < 3; i++) usleep(5000);
    wait_active_finish_idle(d);
    assert(d->ndropped == 3);
    ExecPoolStats p1; execPoolStats(&p1);
    for (int i = 0; i < 400 && p1.reclaimed < p0.reclaimed + 3u; i++) { usleep(5000); execPoolStats(&p1); }
    assert(execObjectRaw(tex) == NULL && execObjectRaw(vq) == NULL && execObjectRaw(vf) == NULL);
    assert(p1.reclaimed == p0.reclaimed + 3u);
    assert(p1.stuck == p0.stuck && p1.parked == p0.parked);
    assert(!d->dag_violation && d->fault_msg[0] == 0);
    execDestroy(e);
    free(d);
  }
  {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, 1, 1 /* manual_complete */);
    d->expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e), tex = make_tex(e);
    SimpleStream s1;
    init_disp_stream(&s1, pipe);
    assert(execSubmit(e, 0, &s1.s) != 0);
    assert(wait_log_count_timeout(d, 1, 2000));
    execGate(e, 1);
    GpuConvertJob j = {.texture = tex, .va = 0x8011000000ull, .bytes = 4096};
    execConvertMaintUpload(e, &j, 1);
    assert(pend_up(tex) == 1u && queued_up(tex) == 1u);
    execTicketEnded(e, 1, 1, "injected gpu err on ticket 1", 0, 0);   // the exec dies with the upload still queued
    execGate(e, 0);
    execDrain(e);
    for (int i = 0; i < 400 && (pend_up(tex) || queued_up(tex)); i++) usleep(5000);
    assert(execIsDead(e) != 0);
    assert(pend_up(tex) == 0u && queued_up(tex) == 0u && !execTexUploadPending(tex));
    execDestroy(e);
    free(d);
  }
  printf("PASS test_r86_upload_counts_not_inherited\n");
}

static void test_scale_migration_and_serial_fallback(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s0, s1, s_scale, s3;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s1, pipe);
  init_copy_stream(&s_scale, t0, t1, EXEC_COPY_SCALE);
  init_disp_stream(&s3, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);
  assert(execSubmit(e, 1, &s1.s) != 0);
  assert(execSubmit(e, 1, &s_scale.s) != 0);
  assert(execSubmit(e, 1, &s3.s) != 0);
  execDrain(e);

  assert(d.nlog == 4);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2); // s1 on hw=1
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3); // EXEC_COPY_SCALE migrated to hw=0
  assert(d.log[2].wait_ev[1] == 2);                 // hw=0 waited for q=1's prior hw=1 work.
  assert(d.log[3].hw == 1 && d.log[3].ticket == 4); // s3 back on hw=1
  assert(d.log[3].wait_ev[0] == 3);                 // hw=1 waited for q=1's migrated hw=0 work.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);

  // Serial fallback mode (hw_queues = 1, matching XNATIVE_ASYNC_COMPUTE=0)
  Exec *es = make_exec(&d, 1, 0);
  ExecHandle p2 = make_compute_pipe(es);
  SimpleStream a, b;
  init_disp_stream(&a, p2);
  init_disp_stream(&b, p2);
  assert(execSubmit(es, 0, &a.s) != 0);
  assert(execSubmit(es, 1, &b.s) != 0);
  execDrain(es);
  assert(d.nlog >= 1);
  for (uint32_t i = 0; i < d.nlog; i++) {
    assert(d.log[i].hw == 0);
    assert(d.log[i].emitted_waits[0] == 0 && d.log[i].emitted_waits[1] == 0 && d.log[i].emitted_waits[2] == 0);
  }
  execDestroy(es);
  printf("PASS test_scale_migration_and_serial_fallback\n");
}

static void test_allowlist_primary_and_all_sync(void) {
  // 1. The list of allowed ops: an unknown op (EXEC_OP_BUILD_AS=99 as an example) forces the primary queue and all_sync.
  ExecOp unk_op = {99u, 0};
  ExecStream s_unk = {.version = EXEC_VERSION, .nops = 1, .ops = &unk_op};
  int need_all = 0;
  assert(execStreamNeedsPrimaryHw(&s_unk, &need_all) == 1 && need_all == 1);

  ExecOp clr_op = {EXEC_OP_CLEAR, 0};
  ExecClear clr_buf = {.texture = 0, .to_va = 0x8000001000ull, .bytes = 256};
  ExecClear clr_tex = {.texture = 1, .level = 0, .slice = 0};
  ExecStream s_clr_buf = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &clr_buf};
  ExecStream s_clr_tex = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &clr_tex};
  assert(execStreamNeedsPrimaryHw(&s_clr_buf, &need_all) == 0 && need_all == 0);
  assert(execStreamNeedsPrimaryHw(&s_clr_tex, &need_all) == 1 && need_all == 0);

  // 2. From end to end: a buffer UAV clear stays on hw=1; a clear of a texture target forces hw=0; EXEC_ORDER_TOTAL forces hw=0, drains hw=1 and
  // hw=2, and goes into lane_sync.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex0 = make_tex(e), tex1 = make_tex(e);
  SimpleStream s0, s_cpy, s_tot, s_cpy2;
  init_disp_stream(&s0, pipe);
  init_copy_stream(&s_cpy, tex0, tex1, EXEC_COPY_TEXTURE);
  init_disp_stream(&s_tot, pipe);
  s_tot.s.flags = EXEC_ORDER_TOTAL;
  init_copy_stream(&s_cpy2, tex0, tex1, EXEC_COPY_TEXTURE);

  ExecHandle tex_rt = make_tex(e);
  execObject(tex_rt)->usage = 1u | 4u; // RT-only (no ShaderWrite) -> forced to primary HW0
  ExecClear clr_tex_live = {.texture = tex_rt, .level = 0, .slice = 0};
  ExecStream s_clr_tex_live = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &clr_tex_live};

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  assert(execSubmit(e, 1, &s_clr_buf) != 0);      // ticket 2: UAV buffer clear stays on hw=1.
  assert(execSubmit(e, 1, &s_clr_tex_live) != 0); // ticket 3: RT/DS texture clear forced to hw=0.
  assert(execSubmit(e, 2, &s_cpy.s) != 0);        // ticket 4: copy runs on hw=2
  assert(execSubmit(e, 1, &s_tot.s) != 0);        // ticket 5: EXEC_ORDER_TOTAL forces hw=0, drains hw=1 & hw=2, publishes lane_sync
  assert(execSubmit(e, 2, &s_cpy2.s) != 0);       // ticket 6: hw=2 must wait on hw=0 ticket 5 via lane_sync.
  execDrain(e);

  assert(d.nlog == 6);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2); // buffer clear on hw=1
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3 && d.log[2].wait_ev[1] == 2); // texture clear forced to hw=0
  assert(d.log[3].hw == 2 && d.log[3].ticket == 4); // copy on hw=2
  assert(d.log[4].hw == 0 && d.log[4].ticket == 5 && d.log[4].wait_ev[2] == 4); // all-hw sync drained hw=2.
  assert(d.log[5].hw == 2 && d.log[5].ticket == 6 && d.log[5].wait_ev[0] == 5); // published to lane_sync.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_allowlist_primary_and_all_sync\n");
}

static void test_label_merge_preserves_earlier_hw(void) {
  // hw=1 writes label va=1, then hw=0 writes va=2 without waiting for hw=1: a consumer on hw=2 that waits for va>=2 must wait on both.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete so both labels remain in-flight */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s0, s_l1, s_l2, s_cons;
  init_disp_stream(&s0, pipe);
  init_label_stream(&s_l1, 0x8000002000ull, 1);
  init_label_stream(&s_l2, 0x8000002000ull, 2);
  init_copy_stream(&s_cons, t0, t1, EXEC_COPY_TEXTURE);

  assert(execSubmit(e, 0, &s0.s) != 0);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execWaitTicket(e, 1);

  // q=2 waits for va >= 2; q=1 writes va=1 (ticket 2, hw=1), then q=0 writes va=2 (ticket 3, hw=0)
  execWaitLabel(e, 2, 0x8000002000ull, 8, 2);
  assert(execSubmit(e, 2, &s_cons.s) != 0);
  assert(execSubmit(e, 1, &s_l1.s) != 0);
  wait_log_count(&d, 2);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2);

  assert(execSubmit(e, 0, &s_l2.s) != 0);
  wait_log_count(&d, 4);
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3);
  assert(d.log[3].hw == 2 && d.log[3].ticket == 4);
  // The consumer on hw=2 waited on hw=0 (3) and on the earlier hw=1 (2).
  assert(d.log[3].wait_ev[0] == 3);
  assert(d.log[3].wait_ev[1] == 2);

  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execTicketEnded(e, 4, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_label_merge_preserves_earlier_hw\n");
}

static void test_map_noop_jobs_publish_to_lane_sync(void) {
  // A map_run with barrier==0 (all EDIT_NOOP) that still makes conversion jobs must go into lane_sync, so that hw=1 waits on hw=0 before it samples
  // the converted texture.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e);
  SimpleStream s0, s_c;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_c, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  g_mem.force_noop_map_barrier = 1;
  d.mapped_job_tex = tex;
  ExecMap m = {.va = 0x8000020000ull, .first_page = 0, .pages = 1};
  uint32_t pg = 0;
  assert(execMapSync(e, &m, 1, &pg, 1) == 1);
  assert(d.mapped_jobs_emitted == 1);
  assert(d.nlog == 2 && d.log[1].hw == 0 && d.log[1].barrier == 0 && d.log[1].ticket == 2);

  assert(execSubmit(e, 1, &s_c.s) != 0);
  execDrain(e);
  assert(d.nlog == 3 && d.log[2].hw == 1 && d.log[2].ticket == 3);
  assert(d.log[2].wait_ev[0] >= 2); // hw=1 waited for map_run's conversion ticket 2 despite barrier==0.
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_map_noop_jobs_publish_to_lane_sync\n");
}

static void test_serial_only_transition_drains_async_queues(void) {
  // When serial_only goes from 0 to 1 in the middle of a run (a pass dump is asked for), hw=0 must drain all earlier work of hw=1 and hw=2 through
  // sync_hw.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s_c1, s_d2;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_c1, pipe);
  init_disp_stream(&s_d2, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);
  assert(execSubmit(e, 1, &s_c1.s) != 0);
  wait_log_count(&d, 2);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2);
  uint64_t sync_before = d.sync_hw_calls;

  atomic_store_explicit(&d.serial_only_flag, 1, memory_order_release);
  assert(execSubmit(e, 0, &s_d2.s) != 0);
  execDrain(e);

  assert(d.nlog == 3 && d.log[2].hw == 0 && d.log[2].ticket == 3);
  assert(d.sync_hw_calls == sync_before + 1);
  assert(d.last_sync_dst == 0 && d.last_sync_wait[1] == 2);
  assert(d.log[2].wait_ev[1] == 2);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_serial_only_transition_drains_async_queues\n");
}

static void test_pending_global_sync_and_mid_ticket_publish(void) {
  // (a) pending_global_sync (a queued texture upgrade) forces hw=0, drains all queues and goes into lane_sync. (b) take_global_sync in the middle of
  // a ticket on hw=1 puts hw=1's ticket into lane_sync, so that hw=0 and hw=2 both wait.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s0, s_c1, s_c2, s_d1, s_cpy, s_c3, s_d2, s_cpy2;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s_c1, pipe);
  init_disp_stream(&s_c2, pipe);
  init_disp_stream(&s_d1, pipe);
  init_copy_stream(&s_cpy, t0, t1, EXEC_COPY_TEXTURE);
  init_disp_stream(&s_c3, pipe);
  init_disp_stream(&s_d2, pipe);
  init_copy_stream(&s_cpy2, t0, t1, EXEC_COPY_TEXTURE);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  // Part (a): hw=1 runs ticket 2, then pending_global_sync is armed before q=1 submits s_c2.
  assert(execSubmit(e, 1, &s_c1.s) != 0);
  wait_log_count(&d, 2);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2);

  atomic_store_explicit(&d.pending_global_sync_flag, 1, memory_order_release);
  assert(execSubmit(e, 1, &s_c2.s) != 0);   // ticket 3: must force hw=0 & drain hw=1 (ticket 2)
  wait_log_count(&d, 3);
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3 && d.log[2].wait_ev[1] == 2);

  assert(execSubmit(e, 2, &s_cpy.s) != 0);  // ticket 4 on hw=2: must wait on hw=0 ticket 3 via lane_sync.
  wait_log_count(&d, 4);
  assert(d.log[3].hw == 2 && d.log[3].ticket == 4 && d.log[3].wait_ev[0] >= 3);

  // Part (b): mid-ticket global sync fires during s_c3 on hw=1 (ticket 5).
  // Both subsequent hw=0 (s_d2) AND hw=2 (s_cpy2) must wait on hw=1 ticket 5.
  atomic_store_explicit(&d.mid_ticket_global_sync_flag, 1, memory_order_release);
  assert(execSubmit(e, 1, &s_c3.s) != 0);   // ticket 5 on hw=1
  wait_log_count(&d, 5);
  assert(d.log[4].hw == 1 && d.log[4].ticket == 5);
  assert(d.log[4].wait_ev[0] >= 3 && d.log[4].wait_ev[2] >= 4);

  assert(execSubmit(e, 0, &s_d2.s) != 0);   // ticket 6 on hw=0: must wait on hw=1 ticket 5.
  assert(execSubmit(e, 2, &s_cpy2.s) != 0); // ticket 7 on hw=2: must wait on hw=1 ticket 5.
  execDrain(e);

  assert(d.nlog == 7);
  assert(d.log[5].hw == 0 && d.log[5].ticket == 6 && d.log[5].wait_ev[1] >= 5);
  assert(d.log[6].hw == 2 && d.log[6].ticket == 7 && d.log[6].wait_ev[1] >= 5);
  assert(!d.dag_violation && !d.monotonic_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_pending_global_sync_and_mid_ticket_publish\n");
}

static void test_resolve_and_blit_forced_primary(void) {
  // EXEC_OP_RESOLVE and EXEC_COPY_BLIT must force the primary hw=0.
  ExecOp res_op = {EXEC_OP_RESOLVE, 0};
  ExecResolve res = {.first = 0, .count = 1, .to_va = 0x8000001000ull, .binary = 0};
  ExecStream s_res = {.version = EXEC_VERSION, .nops = 1, .nresolves = 1, .ops = &res_op, .resolves = &res};
  int need_all = 0;
  assert(execStreamNeedsPrimaryHw(&s_res, &need_all) == 1);

  ExecOp blit_op = {EXEC_OP_COPY, 0};
  ExecCopy blit = {.kind = EXEC_COPY_BLIT, .from_texture = 1, .to_texture = 2, .size = {64, 64, 1}, .to_origin = {64, 64, 1}};
  ExecStream s_blit = {.version = EXEC_VERSION, .nops = 1, .ncopies = 1, .ops = &blit_op, .copies = &blit};
  assert(execStreamNeedsPrimaryHw(&s_blit, &need_all) == 1);
  printf("PASS test_resolve_and_blit_forced_primary\n");
}

static void test_overlapping_32_64_label_flush(void) {
  // An 8-byte label at va in an open batch on hw=1 is flushed when q=0 waits on the overlapping 4 bytes at va+4.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s_lbl, s_cons;
  init_disp_stream(&s0, pipe);
  init_label_stream(&s_lbl, 0x8000003000ull, 0x0000000700000001ull); // 8-byte write covering [0x3000, 0x3008)
  init_disp_stream(&s_cons, pipe);

  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);

  // Pre-seed memory so look() will pass once batch flushes and ends.
  uint64_t val = 0x0000000700000001ull;
  memcpy(g_mem.page_buf + (0x8000003000ull % MEM_PAGE), &val, 8);

  execBatchBegin(e);
  assert(execSubmit(e, 1, &s_lbl.s) != 0);
  execWaitLabel(e, 0, 0x8000003004ull, 4, 7); // overlapping high 32-bit word.
  assert(execSubmit(e, 0, &s_cons.s) != 0);
  execBatchEnd(e);
  execDrain(e);

  assert(d.nlog == 3);
  assert(d.log[1].hw == 1 && d.log[1].ticket == 2);
  assert(d.log[2].hw == 0 && d.log[2].ticket == 3);
  assert(!d.dag_violation && !d.monotonic_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_overlapping_32_64_label_flush\n");
}

static void test_multiqueue_stress_monotonic_dag_and_sparse_edits(void) {
  // 300 rounds in turns of Direct (hw=0), Compute (hw=1) and Copy (hw=2) work, fences and labels between queues, page maps, conversions, global syncs
  // in the middle of tickets, and completions out of order. signalEvent grows on every queue, no waits in a circle, page edits are drained before and
  // synced after, and tickets retire without gaps.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete for out-of-order stress */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s_disp, s_copy, s_lbl[4];
  init_disp_stream(&s_disp, pipe);
  init_copy_stream(&s_copy, t0, t1, EXEC_COPY_TEXTURE);
  for (uint32_t j = 0; j < 4; j++) init_label_stream(&s_lbl[j], 0x8000004000ull, 1);

  uint64_t fcell[3] = {0, 0, 0};
  ExecFence *f[3] = {execFence(e, &fcell[0]), execFence(e, &fcell[1]), execFence(e, &fcell[2])};
  uint64_t fval[3] = {0, 0, 0};

  // Ticket 1 init
  assert(execSubmit(e, 0, &s_disp.s) != 0);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execWaitTicket(e, 1);

  uint32_t rng = 0x13579bdfu;
  uint64_t next_retire_base = 2;
  uint64_t map_count = 0;
  uint64_t label_seq = 0;

  for (uint32_t round = 0; round < 120; round++) {
    uint32_t batch_start_commits = (uint32_t)d.total_commits;
    // Enqueue 4 mixed ops across all 3 queues in a burst
    execBatchBegin(e);
    for (uint32_t j = 0; j < 4; j++) {
      rng = rng * 1664525u + 1013904223u;
      uint32_t op = (rng >> 16) % 10u;
      uint32_t q = (rng >> 8) % 3u;
      if (op <= 3u) {
        if (q == 2u) assert(execSubmit(e, 2, &s_copy.s) != 0);
        else assert(execSubmit(e, q, &s_disp.s) != 0);
      } else if (op <= 5u) {
        // Cross-queue fence signal + wait
        uint32_t fi = (rng >> 4) % 3u;
        uint32_t dst_q = (q + 1u) % 3u;
        uint64_t v = ++fval[fi];
        execSignal(e, q, f[fi], v);
        execWait(e, dst_q, f[fi], v);
        if (dst_q == 2u) assert(execSubmit(e, 2, &s_copy.s) != 0);
        else assert(execSubmit(e, dst_q, &s_disp.s) != 0);
      } else if (op == 6u) {
        // Texture conversion on LANE
        GpuConvertJob job = {.texture = t0, .va = 0x8000000000ull, .bytes = 4096};
        execConvert(e, &job, 1);
      } else if (op == 7u) {
        // Arm pending or mid-ticket global sync
        if (rng & 1u) atomic_store_explicit(&d.pending_global_sync_flag, 1, memory_order_release);
        else atomic_store_explicit(&d.mid_ticket_global_sync_flag, 1, memory_order_release);
        assert(execSubmit(e, 1, &s_disp.s) != 0);
      } else {
        // Cross-queue label write + wait
        uint64_t lv = ++label_seq;
        s_lbl[j].label.value = lv;
        uint32_t dst_q = (q + 1u) % 3u;
        assert(execSubmit(e, q, &s_lbl[j].s) != 0);
        execWaitLabel(e, dst_q, 0x8000004000ull, 8, lv);
        if (dst_q == 2u) assert(execSubmit(e, 2, &s_copy.s) != 0);
        else assert(execSubmit(e, dst_q, &s_disp.s) != 0);
      }
    }
    execBatchEnd(e);

    // Every 8 rounds, also inject a synchronous sparse page map (must drain all HW queues via sync_hw)
    if ((round % 8u) == 7u) {
      uint64_t sync_before = d.sync_hw_calls;
      ExecMap m = {.va = 0x8000010000ull + (uint64_t)(round & 15u) * 65536ull, .first_page = 0, .pages = 1};
      uint32_t pg = 0;
      assert(execMapSync(e, &m, 1, &pg, 1) == 1);
      assert(d.sync_hw_calls > sync_before);
      map_count++;
    }

    // Wait for exec thread to commit the burst, then retire newly committed tickets in REVERSE (out-of-order)
    usleep(500);
    pthread_mutex_lock(&d.mu);
    uint64_t cur_max = d.total_commits;
    pthread_mutex_unlock(&d.mu);
    if (cur_max >= next_retire_base) {
      // Complete in reverse order to stress out-of-order multi-queue completion.
      for (uint64_t tk = cur_max; tk >= next_retire_base; tk--) {
        execTicketEnded(e, tk, 0, NULL, 0, 0);
      }
      execWaitTicket(e, cur_max);
      next_retire_base = cur_max + 1;
    }
    (void)batch_start_commits;
  }

  // Drain any stragglers in reverse order
  for (int spin = 0; spin < 200; spin++) {
    pthread_mutex_lock(&d.mu);
    uint64_t cur_max = d.total_commits;
    pthread_mutex_unlock(&d.mu);
    if (cur_max >= next_retire_base) {
      for (uint64_t tk = cur_max; tk >= next_retire_base; tk--) {
        execTicketEnded(e, tk, 0, NULL, 0, 0);
      }
      execWaitTicket(e, cur_max);
      next_retire_base = cur_max + 1;
    }
    if (execWaitIdleNoFault(e, 5000000ull)) break;
  }

  execDrain(e);
  assert(d.total_commits > 200);
  assert(map_count == 15);
  assert(g_mem.last_ended_ticket == d.total_commits);
  assert(!d.dag_violation && !d.monotonic_violation && !d.sparse_sync_violation && d.fault_msg[0] == 0);
  uint64_t total_c = d.total_commits;
  execDestroy(e);
  printf("PASS test_multiqueue_stress_monotonic_dag_and_sparse_edits (%llu tickets, %llu maps, 0 DAG/monotonic violations)\n",
         (unsigned long long)total_c, (unsigned long long)map_count);
}

static void test_q2_unready_pipeline_fails_loud_no_hold(void) {
  // A handle without a pipeline (pipeline==0) that reaches exec.c must fail with execFault, without holding queue 0 or execDrain. ExecuteCommandLists
  // in gfx_queue.c keeps such draws back.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s_pre, s_bad;
  init_disp_stream(&s_pre, pipe);
  init_disp_stream(&s_bad, 0 /* unready/null pipeline */);

  assert(execSubmit(e, 1, &s_pre.s) != 0);
  wait_log_count(&d, 1);

  d.expect_fault = 1;
  assert(execSubmit(e, 0, &s_bad.s) != 0);
  execDrain(e);

  assert(execIsDead(e) == 0); // the refused stream alone fails; exec stays alive
  ExecFaultCounts fc = execFaultCounts(e);
  assert(fc.refused_stream == 1 && fc.total == 1 && fc.device_lost == 0);
  assert(strstr(d.fault_msg, "refused-stream") != NULL);
  assert(strstr(d.fault_msg, "no pipeline") != NULL);
  pthread_mutex_lock(&d.mu);
  uint32_t commits = d.total_commits;
  pthread_mutex_unlock(&d.mu);
  assert(commits == 1); // Only s_pre ran; s_bad faulted loudly without executing or holding queue 0.
  // Unrelated healthy work on queue 1 still runs cleanly after the scoped fault.
  assert(execSubmit(e, 1, &s_pre.s) != 0);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  commits = d.total_commits;
  pthread_mutex_unlock(&d.mu);
  assert(commits == 2);
  execDestroy(e);
  printf("PASS test_q2_unready_pipeline_fails_loud_no_hold\n");
}

static void fence_note_cb(void *ctx) {
  atomic_store_explicit((_Atomic int *)ctx, 1, memory_order_release);
}

static void test_f11_held_cpu_signal_while_gpu_pending(void) {
  // held() must read max(f->committed, *f->cell) while f->pending > 0: a CPU execFenceSet(f, 2) opens WAIT(f, 2) at once although an earlier GPU
  // execSignal(f, 1) is pending; WAIT(2) must not take over HW0's unrelated pending work; and the late GPU signal must not bring *f->cell below 2.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s_init, s0, s1, s2, s3, s4, s5;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s1, pipe);
  init_disp_stream(&s2, pipe);
  init_disp_stream(&s3, pipe);
  init_disp_stream(&s4, pipe);
  init_disp_stream(&s5, pipe);

  // Ticket 1 (init sparse barrier): commit and complete so edit_sync_ticket == 1 is out of the way.
  assert(execSubmit(e, 0, &s_init.s) != 0);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  uint64_t cell = 0;
  ExecFence *f = execFence(e, &cell);
  assert(f != NULL);

  // Queue 0 submits ticket 2 (stays in flight!) + GPU signal(f, 1) -> pending=1, committed=1, *cell=0.
  assert(execSubmit(e, 0, &s0.s) != 0);
  execSignal(e, 0, f, 1);
  wait_log_count(&d, 2);
  assert(execQueueDrainWaits(e, 0, 1000000000ull, NULL));

  // Queue 1 waits for f >= 2: must stay held while *cell == 0 and committed == 1.
  execWait(e, 1, f, 2);
  assert(execSubmit(e, 1, &s1.s) != 0);
  assert(!wait_log_count_timeout(&d, 3, 40));

  // CPU signals f = 2 while GPU signal 1 is still pending (ticket 2 not ended).
  execFenceSet(f, 2);
  if (!wait_log_count_timeout(&d, 3, 400)) {
    fprintf(stderr, "FAIL F11: held() kept queue 1 blocked on WAIT(2) after CPU execFenceSet(2) while GPU signal(1) was pending\n");
    abort();
  }
  // CPU-satisfied WAIT(2) must not import HW0's unrelated pending GPU signal(1) ticket 2 sync vector.
  pthread_mutex_lock(&d.mu);
  uint32_t hw1 = d.log[2].hw;
  uint64_t wait_hw0 = d.log[2].wait_ev[0];
  pthread_mutex_unlock(&d.mu);
  if (hw1 != 1 || wait_hw0 >= 2) {
    fprintf(stderr, "FAIL F11: CPU-satisfied WAIT(2) imported stale HW0 ticket 2 GPU sync (hw=%u wait_ev[0]=%llu)\n",
            hw1, (unsigned long long)wait_hw0);
    abort();
  }

  // Complete stale GPU ticket 2 (signal value 1 < CPU-set 2) and ticket 3.
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execDrain(e);

  uint64_t after_stale = __atomic_load_n(&cell, __ATOMIC_ACQUIRE);
  if (after_stale != 2) {
    fprintf(stderr, "FAIL F11: stale GPU signal(1) regressed fence cell from 2 to %llu\n", (unsigned long long)after_stale);
    abort();
  }

  // A subsequent wait for 2 must not stall after stale GPU completion.
  execWait(e, 2, f, 2);
  assert(execSubmit(e, 2, &s2.s) != 0);
  assert(wait_log_count_timeout(&d, 4, 400));
  execTicketEnded(e, 4, 0, NULL, 0, 0);
  execDrain(e);

  // The other way round: a pending GPU signal(5) and a CPU execFenceSet(2): max(2, 5) == 5 opens WAIT(5) at once and takes over HW0 ticket 5, and its
  // completion brings *cell to 5 and calls execFenceNotify(5).
  assert(execSubmit(e, 0, &s3.s) != 0);
  execSignal(e, 0, f, 5);
  wait_log_count(&d, 5);
  assert(execQueueDrainWaits(e, 0, 1000000000ull, NULL));
  _Atomic int notified = 0;
  execFenceNotify(f, 5, fence_note_cb, &notified);
  assert(atomic_load(&notified) == 0);
  execFenceSet(f, 2);
  execWait(e, 1, f, 5);
  assert(execSubmit(e, 1, &s4.s) != 0);
  assert(wait_log_count_timeout(&d, 6, 400));
  pthread_mutex_lock(&d.mu);
  assert(d.log[5].hw == 1 && d.log[5].wait_ev[0] >= 5 && d.log[5].emitted_waits[0] >= 5);
  pthread_mutex_unlock(&d.mu);
  execTicketEnded(e, 5, 0, NULL, 0, 0);
  execTicketEnded(e, 6, 0, NULL, 0, 0);
  execDrain(e);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 5);
  assert(atomic_load(&notified) == 1);

  // Idle recycle to 0 (gfx_fence.c cellGet): pending==0, execFenceSet(0) must hold WAIT(1) until signalled.
  execFenceSet(f, 0);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 0);
  execWait(e, 1, f, 1);
  assert(execSubmit(e, 1, &s5.s) != 0);
  assert(!wait_log_count_timeout(&d, 7, 40));
  execFenceSet(f, 1);
  assert(wait_log_count_timeout(&d, 7, 400));
  execTicketEnded(e, 7, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_held_cpu_signal_while_gpu_pending\n");
}

static void test_f11_held_recycle_while_gpu_pending(void) {
  // A fence cell that is used again: execFenceSet(2) satisfies the idle check cell>=hi of gfx_fence.c while an older GPU signal(1) is pending, then
  // execFenceSet(0) starts it anew. Neither the old f->committed nor the late completion may reach the new fence.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s_init, s0, s1, s2, s3;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s1, pipe);
  init_disp_stream(&s2, pipe);
  init_disp_stream(&s3, pipe);

  // Ticket 1 (init sparse barrier): commit and complete first.
  assert(execSubmit(e, 0, &s_init.s) != 0);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  uint64_t cell = 0;
  ExecFence *f = execFence(e, &cell);
  assert(f != NULL);

  // Case A, SIGNAL already in e->due: s0 -> SIGNAL(1), wait until ticket 2 has committed, then s_probe on q=0. Queue 0 runs in order and flush_batch
  // moves joined SIGNALs into e->due before the next item, so once s_probe has committed (ticket 3) SIGNAL(1) is in e->due (f->pending==1,
  // f->committed==1), with COALESCE 0 and 1.
  SimpleStream s_probe;
  init_disp_stream(&s_probe, pipe);
  assert(execSubmit(e, 0, &s0.s) != 0);
  execSignal(e, 0, f, 1);
  wait_log_count(&d, 2);
  assert(execSubmit(e, 0, &s_probe.s) != 0);
  wait_log_count(&d, 3);
  execFenceSet(f, 2);
  execFenceSet(f, 0);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 0);

  // New recycled owner waits for 1: must stay held while stale GPU signal(1) is pending.
  execWait(e, 1, f, 1);
  assert(execSubmit(e, 1, &s1.s) != 0);
  if (wait_log_count_timeout(&d, 4, 40)) {
    fprintf(stderr, "FAIL F11(recycle): stale f->committed leaked into held() after recycle execFenceSet(0)\n");
    abort();
  }

  // Completing stale GPU ticket 2 (and s_probe ticket 3) must not overwrite recycled *cell from 0 to 1.
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execWaitTicket(e, 3);
  wait_active_finish_idle(&d);
  execFinish(e);
  if (__atomic_load_n(&cell, __ATOMIC_ACQUIRE) != 0) {
    fprintf(stderr, "FAIL F11(recycle): stale GPU signal(1) clobbered recycled cell from 0 to %llu\n",
            (unsigned long long)__atomic_load_n(&cell, __ATOMIC_ACQUIRE));
    abort();
  }
  assert(!wait_log_count_timeout(&d, 4, 40));

  // Real signal for the recycled owner unblocks WAIT(1) cleanly without stale HW0 ticket 2/3 sync.
  execFenceSet(f, 1);
  assert(wait_log_count_timeout(&d, 4, 400));
  pthread_mutex_lock(&d.mu);
  assert(d.log[3].hw == 1 && d.log[3].wait_ev[0] < 2);
  pthread_mutex_unlock(&d.mu);
  execTicketEnded(e, 4, 0, NULL, 0, 0);
  execDrain(e);

  // Subcase B: recycle to non-zero lower value (1 < 5) while GPU signal(3) is pending on ticket 5.
  assert(execSubmit(e, 0, &s2.s) != 0);
  execSignal(e, 0, f, 3);
  wait_log_count(&d, 5);
  execFenceSet(f, 5);
  execFenceSet(f, 1);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 1);
  execWait(e, 1, f, 2);
  assert(execSubmit(e, 1, &s3.s) != 0);
  assert(!wait_log_count_timeout(&d, 6, 40));
  execTicketEnded(e, 5, 0, NULL, 0, 0);
  execWaitTicket(e, 5);
  wait_active_finish_idle(&d);
  execFinish(e);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 1); // Not clobbered to 3.
  assert(!wait_log_count_timeout(&d, 6, 40));
  execFenceSet(f, 2);
  assert(wait_log_count_timeout(&d, 6, 400));
  execTicketEnded(e, 6, 0, NULL, 0, 0);
  execDrain(e);

  // Case C: same-value (2 -> 2) and upward (2 -> 5) reuse while GPU signal(1) is pending on
  // ticket 7 — both must clear stale HW0 ticket 7 sync and reject stale GPU signal(1) completion.
  SimpleStream s4, s5, s6;
  init_disp_stream(&s4, pipe);
  init_disp_stream(&s5, pipe);
  init_disp_stream(&s6, pipe);
  execFenceSet(f, 0);
  assert(execSubmit(e, 0, &s4.s) != 0);
  execSignal(e, 0, f, 1);
  wait_log_count(&d, 7);
  assert(execSubmit(e, 0, &s5.s) != 0);
  wait_log_count(&d, 8); // ticket 7 = s4 (with pending SIGNAL(1)), ticket 8 = s5
  execFenceSet(f, 2);    // old owner CPU-signals 2
  execFenceSet(f, 2);    // same-value reuse (2 -> 2): clears f->ticket/f->sync without bumping reset_seq
  execTicketEnded(e, 7, 0, NULL, 0, 0);
  execTicketEnded(e, 8, 0, NULL, 0, 0);
  execWaitTicket(e, 8);
  wait_active_finish_idle(&d);
  execFinish(e);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 2); // stale GPU signal(1) did not clobber 2
  execWait(e, 1, f, 2);
  assert(execSubmit(e, 1, &s6.s) != 0);
  assert(wait_log_count_timeout(&d, 9, 400));
  pthread_mutex_lock(&d.mu);
  assert(d.log[8].hw == 1 && d.log[8].wait_ev[0] < 7); // zero stale HW0 ticket 7 sync imported.
  pthread_mutex_unlock(&d.mu);
  execTicketEnded(e, 9, 0, NULL, 0, 0);
  execDrain(e);

  // Case D: the fence is reset while SIGNAL(f, 1) is still in b->signals[] of an open batch: execFenceSet(f, 0) must throw that signal away at the
  // flush, without touching the cell or f->sync.
  {
    SimpleStream s7, s8;
    init_disp_stream(&s7, pipe);
    init_disp_stream(&s8, pipe);
    execFenceSet(f, 0);
    execBatchBegin(e);
    assert(execSubmit(e, 0, &s7.s) != 0);
    execSignal(e, 0, f, 1);
    execPoke(e);
    for (int tries = 0; tries < 500; tries++) {
      ExecBatchSplitStats st; execBatchSplitStats(e, &st);
      if (st.sig_coal >= 1ull) break;
      usleep(100);
    }
    execFenceSet(f, 0); // bumps reset_seq while SIGNAL(f, 1) sits in b->signals[].
    execBatchEnd(e);
    wait_log_count(&d, 10);
    execTicketEnded(e, 10, 0, NULL, 0, 0);
    execDrain(e);
    assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 0); // stale deferred signal discarded.
    execFenceSet(f, 1);
    execWait(e, 1, f, 1);
    assert(execSubmit(e, 1, &s8.s) != 0);
    assert(wait_log_count_timeout(&d, 11, 400));
    pthread_mutex_lock(&d.mu);
    assert(d.log[10].hw == 1 && d.log[10].wait_ev[0] < 10); // zero stale HW0 ticket 10 sync.
    pthread_mutex_unlock(&d.mu);
    execTicketEnded(e, 11, 0, NULL, 0, 0);
    execDrain(e);
  }
  assert(!d.dag_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_held_recycle_while_gpu_pending\n");
}

typedef struct {
  Exec *e;
  ExecHandle tex;
  int ok;
} ReadThreadArg;

static void *read_tex_thread(void *raw) {
  ReadThreadArg *a = (ReadThreadArg *)raw;
  uint32_t region[6] = {0, 0, 0, 2, 2, 1};
  uint8_t buf[16] = {0};
  a->ok = execReadTexture(a->e, a->tex, 0, 0, region, buf, sizeof buf);
  return NULL;
}

typedef struct {
  ExecOp ops[2];
  ExecCopy copies[2];
  ExecStream s;
} TwoCopyStream;

static void init_two_copy_stream(TwoCopyStream *st, ExecHandle src, ExecHandle dst) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_COPY, 0};
  st->ops[1] = (ExecOp){EXEC_OP_COPY, 1};
  for (int k = 0; k < 2; k++) {
    st->copies[k] = (ExecCopy){.kind = EXEC_COPY_TEXTURE, .from_texture = src, .to_texture = dst,
                               .size = {4, 4, 1}};
  }
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = 2, .ncopies = 2,
                       .ops = st->ops, .copies = st->copies};
}

typedef struct {
  MockDev *d;
  Exec *e;
  ExecHandle tex;
  int before_called, after_called, read_ok;
  int alive_after_before_read;
  uint32_t dropped_after_before_read;
  int defer_after_before_read;
} CapHoldTestCtx;

static int32_t cap_pick_op1(void *ctx, uint32_t queue, uint64_t sub, const ExecStream *s) {
  (void)ctx; (void)queue; (void)sub;
  return s->nops >= 2 ? 1 : -1;
}
static void cap_on_hold_read(void *raw, int before, uint32_t queue, uint64_t sub, uint32_t op, const ExecStream *s) {
  (void)queue; (void)sub; (void)op; (void)s;
  CapHoldTestCtx *c = (CapHoldTestCtx *)raw;
  if (before) {
    c->before_called++;
    uint32_t region[6] = {0, 0, 0, 2, 2, 1};
    uint8_t buf[16] = {0};
    c->read_ok = execReadTexture(c->e, c->tex, 0, 0, region, buf, sizeof buf);
    wait_active_finish_idle(c->d);
    execFinish(c->e);
    c->alive_after_before_read = (execObject(c->tex) != NULL);
    pthread_mutex_lock(&c->d->mu);
    c->dropped_after_before_read = c->d->ndropped;
    pthread_mutex_unlock(&c->d->mu);
    c->defer_after_before_read = atomic_load_explicit(&g_defer_ran, memory_order_acquire);
  } else {
    c->after_called++;
  }
}

static _Atomic int g_defer2_ran = 0;
static void defer_cb2(void *ctx) {
  (void)ctx;
  atomic_store_explicit(&g_defer2_ran, 1, memory_order_release);
}
static void hold_op1_mid_ops_hook(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  (void)ticket; (void)q; (void)sub; (void)to;
  Exec *e = (Exec *)ctx;
  if (from == 1) {
    execDeferAfterQueued(e, defer_cb2, NULL);
    execFinish(e);
  }
}

static void test_f11_k2_release_during_hold(void) {
  // execStopAt / hold() with a READ: a nested READ inside hold() must not clear running_arrival, or releases of handles, rows and callbacks would go
  // through before the rest [op, s->nops) of the paused submission has been encoded and has ended.
  MockDev d;
  Exec *e = make_exec(&d, 1, 1 /* manual_complete */);
  ExecHandle src = make_tex(e), dst = make_tex(e);
  assert(execRowTake(e, 7) == 1);
  TwoCopyStream st;
  init_two_copy_stream(&st, src, dst);

  execStopAt(e, 0, 1, 1);
  atomic_store(&g_defer_ran, 0);
  assert(execSubmit(e, 0, &st.s) == 1);
  execReleaseAfterQueued(e, src);
  execRowReleaseAfterQueuedGen(e, 7, 1);
  execDeferAfterQueued(e, defer_cb, NULL);

  // Ticket 1 (op 0) commits -> complete it -> exec enters hold() before op 1.
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e); // idle() returns true while stop.held && !due && ended == committed
  wait_active_finish_idle(&d);
  assert(d.ndropped == 0 && d.nfreed_rows == 0 && atomic_load(&g_defer_ran) == 0);
  assert(execObject(src) != NULL);

  // Run a READ while stopped in hold().
  ReadThreadArg ra = {.e = e, .tex = src, .ok = 0};
  pthread_t rth;
  assert(pthread_create(&rth, NULL, read_tex_thread, &ra) == 0);
  wait_log_count(&d, 2);
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  pthread_join(rth, NULL);
  assert(ra.ok == 1);
  wait_active_finish_idle(&d);
  execFinish(e);

  if (d.ndropped != 0 || d.nfreed_rows != 0 || atomic_load(&g_defer_ran) != 0 || execObject(src) == NULL) {
    fprintf(stderr, "FAIL F11/K2(hold): premature retire during hold()+READ before op 1! dropped=%u rows=%u defer=%d alive=%d\n",
            d.ndropped, d.nfreed_rows, atomic_load(&g_defer_ran), execObject(src) != NULL);
    abort();
  }

  // Resume -> op 1 encodes into ticket 3 (hook also queues execDeferAfterQueued while ticket 3 is open).
  atomic_store(&g_defer2_ran, 0);
  pthread_mutex_lock(&d.mu);
  d.on_ops_hook = hold_op1_mid_ops_hook;
  d.on_ops_ctx = e;
  pthread_mutex_unlock(&d.mu);
  execResume(e);
  wait_log_count(&d, 3);
  wait_active_finish_idle(&d);
  execFinish(e);
  assert(d.ndropped == 0 && d.nfreed_rows == 0 && atomic_load(&g_defer_ran) == 0 && atomic_load(&g_defer2_ran) == 0);
  assert(execObject(src) != NULL);

  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execDrain(e);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 1 && d.dropped_handles[0] == src);
  assert(d.nfreed_rows == 1 && d.freed_rows[0] == 7);
  assert(atomic_load(&g_defer_ran) == 1 && atomic_load(&g_defer2_ran) == 1);
  assert(d.alloc_young_violations == 0 && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_k2_release_during_hold\n");
}

static void test_f11_k2_release_during_cap_hold(void) {
  // execCaptureSet / cap_hold() with a READ: the READ before the captured op (before=1) must not drop handles or callbacks before that op runs.
  MockDev d;
  Exec *e = make_exec(&d, 1, 0 /* auto_complete */);
  ExecHandle src = make_tex(e), dst = make_tex(e);
  TwoCopyStream st;
  init_two_copy_stream(&st, src, dst);
  CapHoldTestCtx ctx = {.d = &d, .e = e, .tex = src};
  execCaptureSet(e, cap_pick_op1, cap_on_hold_read, &ctx);

  atomic_store(&g_defer_ran, 0);
  assert(execSubmit(e, 0, &st.s) == 1);
  execReleaseAfterQueued(e, src);
  execDeferAfterQueued(e, defer_cb, NULL);
  execDrain(e);
  wait_active_finish_idle(&d);
  execCaptureSet(e, NULL, NULL, NULL);

  if (!ctx.alive_after_before_read || ctx.dropped_after_before_read != 0 || ctx.defer_after_before_read != 0) {
    fprintf(stderr, "FAIL F11/K2(cap_hold): premature retire during cap_hold()+READ! alive=%d dropped=%u defer=%d young=%llu\n",
            ctx.alive_after_before_read, ctx.dropped_after_before_read, ctx.defer_after_before_read,
            (unsigned long long)d.alloc_young_violations);
    abort();
  }
  assert(ctx.before_called == 1 && ctx.after_called == 1 && ctx.read_ok == 1);
  assert(d.ndropped == 1 && d.dropped_handles[0] == src);
  assert(atomic_load(&g_defer_ran) == 1);
  assert(d.alloc_young_violations == 0 && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_k2_release_during_cap_hold\n");
}

static void open_batch_mid_ops_hook(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  (void)ticket; (void)q; (void)from; (void)to;
  Exec *e = (Exec *)ctx;
  if (sub == 3) {
    // Models exec_metal.m flush_pending_upgrades calling execDeferAfterQueued while TicketBatch is open.
    execDeferAfterQueued(e, defer_cb2, NULL);
    execFinish(e);
  }
}

static void test_f11_k2_release_during_open_ticket_batch(void) {
  // Releases that are queued while a TicketBatch is open (by execBatchBegin, or from inside m_ops of a joined submission) must not count as committed
  // or fire while that ticket is not committed or still in flight.
  MockDev d;
  Exec *e = make_exec(&d, 1, 1 /* manual_complete */);
  ExecHandle src = make_tex(e), dst = make_tex(e);
  assert(execRowTake(e, 9) == 1);
  SimpleStream s0, s1, s2;
  init_copy_stream(&s0, src, dst, EXEC_COPY_TEXTURE);
  init_copy_stream(&s1, src, dst, EXEC_COPY_TEXTURE);
  init_copy_stream(&s2, src, dst, EXEC_COPY_TEXTURE);

  // Ticket 1: commit and complete so committed == ended == 1.
  assert(execSubmit(e, 0, &s0.s) == 1);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(execCommitted(e) == 1 && execEnded(e) == 1);

  // Hold TicketBatch open via execBatchBegin while encoding s1 (ticket 2, uncommitted!).
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s1.s) == 2);
  execPoke(e);
  assert(wait_ops_seen_timeout(&d, 2, 500));
  assert(execCommitted(e) == 1 && execEnded(e) == 1); // TicketBatch is genuinely OPEN at ticket 2.

  // Release texture, row, and deferred callback while TicketBatch is open, then force execFinish.
  atomic_store(&g_defer_ran, 0);
  atomic_store(&g_defer2_ran, 0);
  execReleaseAfterQueued(e, src);
  execRowReleaseAfterQueuedGen(e, 9, 1);
  execDeferAfterQueued(e, defer_cb, NULL);
  execFinish(e);
  wait_active_finish_idle(&d);
  assert(execCommitted(e) == 1);
  assert(d.ndropped == 0 && d.nfreed_rows == 0 && atomic_load(&g_defer_ran) == 0);
  assert(execObject(src) != NULL);

  // Coalesce s2 into the same open TicketBatch and call execDeferAfterQueued + execFinish inside m_ops.
  pthread_mutex_lock(&d.mu);
  d.on_ops_hook = open_batch_mid_ops_hook;
  d.on_ops_ctx = e;
  pthread_mutex_unlock(&d.mu);
  assert(execSubmit(e, 0, &s2.s) == 3);
  execPoke(e);
  assert(wait_ops_seen_timeout(&d, 3, 500));
  assert(execCommitted(e) == 1); // still coalesced into uncommitted ticket 2.
  wait_active_finish_idle(&d);
  assert(d.ndropped == 0 && d.nfreed_rows == 0 && atomic_load(&g_defer_ran) == 0 && atomic_load(&g_defer2_ran) == 0);

  // Close batch -> commits ticket 2 (still in flight, ended == 1). Nothing may retire yet.
  execBatchEnd(e);
  wait_log_count(&d, 2);
  assert(execCommitted(e) == 2 && execEnded(e) == 1);
  execFinish(e);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 0 && d.nfreed_rows == 0 && atomic_load(&g_defer_ran) == 0 && atomic_load(&g_defer2_ran) == 0);

  // Complete ticket 2 -> everything retires cleanly with 0 [ALLOC_YOUNG] violations.
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execDrain(e);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 1 && d.dropped_handles[0] == src);
  assert(d.nfreed_rows == 1 && d.freed_rows[0] == 9);
  assert(atomic_load(&g_defer_ran) == 1 && atomic_load(&g_defer2_ran) == 1);
  assert(d.alloc_young_violations == 0 && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_k2_release_during_open_ticket_batch\n");
}

static void test_replay_hooks_handles_qtype_and_max_barriers(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  uint32_t h0 = execHandles();
  ExecHandle p = make_compute_pipe(e);
  uint32_t h1 = execHandles();
  ExecHandle t = make_tex(e);
  uint32_t h2 = execHandles();
  assert(p == h0 + 1 && h1 == p);
  assert(t == h1 + 1 && h2 == t);

  assert(execQueueType(NULL, 0) == EXEC_QUEUE_DIRECT);
  assert(execQueueType(e, 0) == EXEC_QUEUE_DIRECT);
  assert(execQueueType(e, 1) == EXEC_QUEUE_COMPUTE);
  assert(execQueueType(e, 2) == EXEC_QUEUE_COPY);
  assert(execQueueType(e, 3) == EXEC_QUEUE_DIRECT);
  assert(execQueueType(e, 99) == EXEC_QUEUE_DIRECT);
  execSetQueueType(e, 3, EXEC_QUEUE_COMPUTE);
  assert(execQueueType(e, 3) == EXEC_QUEUE_COMPUTE);

  execSetMaxBarriers(NULL, 1);
  assert(atomic_load_explicit(&d.max_barriers_flag, memory_order_acquire) == 0);
  execSetMaxBarriers(e, 1);
  assert(atomic_load_explicit(&d.max_barriers_flag, memory_order_acquire) == 1);
  execSetMaxBarriers(e, 0);
  assert(atomic_load_explicit(&d.max_barriers_flag, memory_order_acquire) == 0);
  uint32_t mb_calls = atomic_load_explicit(&d.max_barriers_calls, memory_order_acquire);
  assert(mb_calls == 2);
  assert(EXEC_FLAG_SHADER_VALIDATION == (1u << 16));
  execDestroy(e);
  printf("PASS test_replay_hooks_handles_qtype_and_max_barriers\n");
}

typedef struct {
  Exec *e;
  ExecQueued items[32];
  uint32_t count;
  uint32_t handles_seen;
  ExecQueueType qtype_q1;
} QueuedRec;

static void record_queued_cb(void *ctx, const ExecQueued *q) {
  QueuedRec *r = (QueuedRec *)ctx;
  assert(r->count < 32u);
  // Prove lock-free queries are safe to invoke from inside execQueued callback without deadlocking e->lock.
  r->handles_seen = execHandles();
  r->qtype_q1 = execQueueType(r->e, 1);
  r->items[r->count++] = *q;
}

static void test_replay_hooks_gate_ahead_and_queued_order(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e), t_retire = make_tex(e);
  SimpleStream s_disp, s_maponly;
  init_disp_stream(&s_disp, pipe);
  memset(&s_maponly, 0, sizeof s_maponly);
  static uint32_t map_pg = 0;
  static ExecMap map_entry = {.va = 0x8000020000ull, .first_page = 0, .pages = 1};
  s_maponly.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  s_maponly.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = s_maponly.ops,
                             .nmaps = 1, .maps = &map_entry, .npage_list = 1, .page_list = &map_pg};

  uint64_t fcell = 42;
  ExecFence *f = execFence(e, &fcell);
  assert(f != NULL);

  // The gate is shut before work for several queues is queued, with map_only and LANE items.
  execGate(e, 1);
  assert(execSubmit(e, 0, &s_disp.s) == 1);
  execSignal(e, 0, f, 43);
  execWait(e, 1, f, 43);
  execWaitLabelPred(e, 1, 0x8000004000ull, 8, 0xffffull, EXEC_CMP_EQ, 7);
  int32_t psrc[4] = {10, 20, 1920, 1080};
  execPresent(e, 0, t0, psrc, 16667, 77);
  execPresentPlanesEx(e, 0, t0, t1, 88, EXEC_PRESENT2_DO_NOT_WAIT);
  assert(execSubmit(e, 2, &s_maponly.s) == 1); // map_only on q2 must remain gated too.
  GpuConvertJob cjob = {.texture = t0, .va = 0x8000000000ull, .bytes = 4096};
  execConvert(e, &cjob, 1);
  assert(execMapAsync(e, &map_entry, 1, &map_pg, 1, NULL, NULL) == 1);

  // Queue a deferred release of t_retire after the gated items; ahead work must not release it prematurely.
  execReleaseAfterQueued(e, t_retire);

  // execDrain must return cleanly while gated without executing any non-ahead items.
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  uint64_t commits_before_ahead = d.total_commits;
  pthread_mutex_unlock(&d.mu);
  assert(commits_before_ahead == 0);
  assert(d.ndropped == 0 && execObject(t_retire) != NULL);

  // Synchronous ahead ops (execMapSync, execConvertSync, execReadTexture) must bypass the gate and
  // jump ahead of gated MAPS/LANE items without deadlocking or letting t_retire go.
  ExecMap ms = {.va = 0x8000030000ull, .first_page = 0, .pages = 1};
  uint32_t mpg = 0;
  assert(execMapSync(e, &ms, 1, &mpg, 1) == 1);
  uint64_t ct = execConvertSync(e, &cjob, 1);
  assert(ct > 0);
  uint32_t reg[6] = {0, 0, 0, 1, 1, 1};
  uint8_t px[4] = {0};
  assert(execReadTexture(e, t0, 0, 0, reg, px, sizeof px) == 1);
  execFinish(e);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 0 && execObject(t_retire) != NULL); // queued_before must still see gated items.

  // Inspect all gated items via execQueued: strictly ascending arrival, exact fields, READ skipped.
  QueuedRec rec;
  memset(&rec, 0, sizeof rec);
  rec.e = e;
  execQueued(e, record_queued_cb, &rec);
  assert(rec.handles_seen >= t_retire);
  assert(rec.qtype_q1 == EXEC_QUEUE_COMPUTE);
  assert(rec.count == 9);
  for (uint32_t k = 1; k < rec.count; k++) assert(rec.items[k - 1].arrival < rec.items[k].arrival);
  assert(rec.items[0].kind == EXEC_Q_SUBMIT && rec.items[0].queue == 0 && rec.items[0].number == 1 && rec.items[0].stream == &s_disp.s);
  assert(rec.items[1].kind == EXEC_Q_SIGNAL && rec.items[1].queue == 0 && rec.items[1].fence == f && rec.items[1].value == 43 && rec.items[1].cell == 42);
  assert(rec.items[2].kind == EXEC_Q_WAIT && rec.items[2].queue == 1 && rec.items[2].fence == f && rec.items[2].value == 43 && rec.items[2].cell == 42);
  assert(rec.items[3].kind == EXEC_Q_WAIT_LABEL && rec.items[3].queue == 1 && rec.items[3].va == 0x8000004000ull &&
         rec.items[3].mask == 0xffffull && rec.items[3].word == 8 && rec.items[3].cmp == EXEC_CMP_EQ && rec.items[3].value == 7);
  assert(rec.items[4].kind == EXEC_Q_PRESENT && rec.items[4].queue == 0 && rec.items[4].image == t0 &&
         rec.items[4].src[0] == 10 && rec.items[4].src[1] == 20 && rec.items[4].src[2] == 1920 && rec.items[4].src[3] == 1080 &&
         rec.items[4].interval_us == 16667 && rec.items[4].token == 77);
  assert(rec.items[5].kind == EXEC_Q_PRESENT2 && rec.items[5].queue == 0 && rec.items[5].plane0 == t0 && rec.items[5].plane1 == t1 && rec.items[5].frame_no == 88 && rec.items[5].p2_flags == EXEC_PRESENT2_DO_NOT_WAIT);
  assert(rec.items[6].kind == EXEC_Q_SUBMIT && rec.items[6].queue == 2 && rec.items[6].number == 1 && rec.items[6].stream == &s_maponly.s);
  assert(rec.items[7].kind == EXEC_Q_CONVERT && rec.items[7].queue == 16 && rec.items[7].njobs == 1 && rec.items[7].jobs != NULL);
  assert(rec.items[8].kind == EXEC_Q_SUBMIT && rec.items[8].queue == 15 && rec.items[8].stream != NULL);

  // Satisfy label memory and open the gate -> all 9 gated items drain and t_retire drops cleanly.
  uint64_t lbl_val = 7;
  memcpy(g_mem.page_buf + (0x8000004000ull % MEM_PAGE), &lbl_val, sizeof lbl_val);
  execGate(e, 0);
  execDrain(e);
  execFinish(e);
  wait_active_finish_idle(&d);
  assert(d.ndropped == 1 && d.dropped_handles[0] == t_retire);
  assert(!d.dag_violation && !d.monotonic_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_replay_hooks_gate_ahead_and_queued_order\n");
}

static void test_replay_hooks_gate_open_batch_and_destroy_while_gated(void) {
  MockDev d;
  Exec *e = make_exec(&d, 1, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s1, s2;
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s1, pipe);
  init_disp_stream(&s2, pipe);

  // Ticket 1 completes normally.
  assert(execSubmit(e, 0, &s0.s) == 1);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  // Hold TicketBatch open via execBatchBegin while s1 is encoded into uncommitted ticket 2.
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s1.s) == 2);
  execPoke(e);
  assert(wait_ops_seen_timeout(&d, 2, 500));
  assert(execCommitted(e) == 1);

  // Shutting gate must flush open TicketBatch immediately (even while batch_depth > 0), while gating s2.
  execGate(e, 1);
  assert(execSubmit(e, 0, &s2.s) == 3);
  assert(wait_log_count_timeout(&d, 2, 500));
  assert(execCommitted(e) == 2);
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execBatchEnd(e);
  execDrain(e);

  QueuedRec rec;
  memset(&rec, 0, sizeof rec);
  rec.e = e;
  execQueued(e, record_queued_cb, &rec);
  assert(rec.count == 1 && rec.items[0].kind == EXEC_Q_SUBMIT && rec.items[0].number == 3);

  // A callback is queued behind the gate, then execDestroy: it must stop the finish workers first, end without hanging, and call the callback before
  // the device goes.
  atomic_store(&g_defer_ran, 0);
  execDeferAfterQueued(e, defer_cb, &d);
  execDestroy(e);
  assert(atomic_load_explicit(&d.quiesced_flag, memory_order_acquire) == 1);
  assert(atomic_load(&g_defer_ran) == 1);
  printf("PASS test_replay_hooks_gate_open_batch_and_destroy_while_gated\n");
}

static void test_f12b_present2_flags_and_dropped_counter(void) {
  MockDev d;
  Exec *e = make_exec(&d, 1, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream s_draw;
  init_disp_stream(&s_draw, pipe);
  assert(execPresent2Dropped(NULL) == 0);
  assert(execPresent2Dropped(e) == 0);

  // All presenter slots are full: DO_NOT_WAIT drops and is counted in wait_present2, and no empty GPU ticket is opened.
  pthread_mutex_lock(&d.mu);
  d.p2_busy_slots = EXEC_PRESENTS2;
  pthread_mutex_unlock(&d.mu);
  execPresentPlanesEx(e, 0, t0, t1, 10, EXEC_PRESENT2_DO_NOT_WAIT);
  execDrain(e);
  assert(execPresent2Dropped(e) == 1);
  pthread_mutex_lock(&d.mu);
  assert(d.p2_wait_calls == 1 && d.p2_calls == 0 && d.total_commits == 0);
  pthread_mutex_unlock(&d.mu);

  // A draw and then a present2 with flags=0 while the slots are full: exec must flush the open batch, so that the draw commits, before it waits in
  // wait_present2.
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s_draw.s) == 1);
  execPresentPlanes(e, 0, t0, t1, 11);
  execBatchEnd(e);
  assert(wait_log_count_timeout(&d, 1, 400)); // draw committed even though presenter slots are full.
  usleep(20000);
  assert(execPresent2Dropped(e) == 1);
  pthread_mutex_lock(&d.mu);
  assert(d.p2_wait_calls >= 2 && d.p2_wait_saw_committed >= 1);
  d.p2_busy_slots = 0;
  pthread_cond_broadcast(&d.cv);
  pthread_mutex_unlock(&d.mu);
  execDrain(e);
  assert(execPresent2Dropped(e) == 1);
  pthread_mutex_lock(&d.mu);
  assert(d.p2_calls == 1 && d.p2_last_flags == 0u);
  pthread_mutex_unlock(&d.mu);

  // Teardown while all presenter slots remain held by sink must wake via wake_shutdown, count the drop, and never deadlock.
  pthread_mutex_lock(&d.mu);
  d.p2_busy_slots = EXEC_PRESENTS2;
  pthread_mutex_unlock(&d.mu);
  execPresentPlanes(e, 0, t0, t1, 12);
  usleep(20000);
  execDestroy(e);
  assert(atomic_load_explicit(&d.p2_dropped, memory_order_acquire) == 2);

  // Unknown flag bits in execPresentPlanesEx must fail loudly with scoped refused-stream even when both planes are 0.
  MockDev d2;
  Exec *e2 = make_exec(&d2, 1, 0);
  d2.expect_fault = 1;
  execPresentPlanesEx(e2, 0, 0, 0, 1, 1u << 7);
  execDrain(e2);
  ExecFaultCounts fc2 = execFaultCounts(e2);
  assert(execIsDead(e2) == 0 && fc2.refused_stream == 1 && fc2.device_lost == 0 &&
         strstr(d2.fault_msg, "refused-stream") != NULL && strstr(d2.fault_msg, "unknown flags") != NULL);
  execDestroy(e2);
  printf("PASS test_f12b_present2_flags_and_dropped_counter\n");
}

static void test_f11_same_value_cpu_resignal_preserves_queued_gpu_signal(void) {
  // A GPU SIGNAL(f, 5) is still in queue[0] while *cell == 2 and f->committed == 2: a CPU execFenceSet(f, 2) of the same value must not raise
  // f->reset_seq or drop that signal.
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s_init, s0, s1;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s0, pipe);
  init_disp_stream(&s1, pipe);

  uint64_t cell = 0;
  ExecFence *f = execFence(e, &cell);
  assert(f != NULL);

  // First commit a real GPU SIGNAL(f, 2) so both *cell == 2 AND f->committed == 2.
  assert(execSubmit(e, 0, &s_init.s) == 1);
  execSignal(e, 0, f, 2);
  wait_log_count(&d, 1);
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 2);

  // Gate exec so SIGNAL(f, 5) deterministically sits UNPOPPED in queue[0] when execFenceSet(f, 2) runs.
  execGate(e, 1);
  assert(execSubmit(e, 0, &s0.s) == 2);
  execSignal(e, 0, f, 5);
  execFenceSet(f, 2); // Same-value monotonic CPU re-signal (value == f->committed == 2) must not bump reset_seq.
  execWait(e, 1, f, 5);
  assert(execSubmit(e, 1, &s1.s) == 1);
  execGate(e, 0);

  // s0 (ticket 2) + SIGNAL(5) -> s1 (ticket 3) must unblock and commit cleanly.
  if (!wait_log_count_timeout(&d, 3, 500)) {
    fprintf(stderr, "FAIL F11(reset_seq): same-value execFenceSet(2) dropped queued GPU SIGNAL(5)\n");
    abort();
  }
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  execDrain(e);
  assert(__atomic_load_n(&cell, __ATOMIC_ACQUIRE) == 5);
  assert(!d.dag_violation && !d.monotonic_violation && d.fault_msg[0] == 0);
  execDestroy(e);
  printf("PASS test_f11_same_value_cpu_resignal_preserves_queued_gpu_signal\n");
}

static void test_max_barriers_splits_mergeable_render_passes_and_serializes(void) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle gpipe = 0;
  {
    ExecObject o = {.kind = EXEC_PIPE_GRAPHICS, .targets = 1, .color = {70}};
    gpipe = execAdd(e, &o);
    execObject(gpipe)->self_handle = gpipe;
  }
  ExecHandle rt = make_tex(e);
  ExecOp ops[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
  ExecPass passes[2];
  memset(passes, 0, sizeof passes);
  for (int k = 0; k < 2; k++) {
    passes[k].color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD, .discard_after = 0};
    passes[k].width = 64; passes[k].height = 64; passes[k].layers = 1;
    passes[k].first_draw = (uint32_t)k; passes[k].draws = 1;
  }
  ExecDraw draws[2];
  memset(draws, 0, sizeof draws);
  draws[0].pipeline = gpipe; draws[0].count[0] = 3; draws[0].instances = 1;
  draws[1].pipeline = gpipe; draws[1].count[0] = 3; draws[1].instances = 1;
  ExecRaster raster;
  memset(&raster, 0, sizeof raster);
  raster.shading_rate[0] = 1;
  raster.shading_rate[1] = 1;
  raster.topology = 4; // triangle list
  ExecBind bind = {0};
  ExecStream s = {.version = EXEC_VERSION, .nops = 2, .ops = ops,
                  .npasses = 2, .passes = passes, .ndraws = 2, .draws = draws,
                  .nrasters = 1, .rasters = &raster, .nbinds = 1, .binds = &bind};

  // Normal mode: two compatible passes merge into 1 encoder.
  ExecEncoder encs[4];
  assert(execSubmit(e, 0, &s) == 1);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  assert(d.last_ops_encoders == 1);
  pthread_mutex_unlock(&d.mu);

  // Max-barriers mode: execPlanWithFlags(..., 1) splits them into 2 separate encoders AND forces hw=0 on queue 1.
  assert(execPlanWithFlags(&s, encs, 4, 1) == 2);
  execSetMaxBarriers(e, 1);
  assert(execSubmit(e, 0, &s) == 2);
  ExecHandle cpipe = make_compute_pipe(e);
  SimpleStream sc;
  init_disp_stream(&sc, cpipe);
  assert(execSubmit(e, 1, &sc.s) == 1);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  uint32_t enc_max = d.last_ops_encoders;
  uint32_t nlog = d.nlog;
  uint32_t hw_last = d.log[nlog - 1].hw;
  pthread_mutex_unlock(&d.mu);
  assert(enc_max >= 1);
  // Check pass stream's encoder count directly (re-submit pass stream last):
  assert(execSubmit(e, 0, &s) == 3);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  assert(d.last_ops_encoders == 2);
  pthread_mutex_unlock(&d.mu);
  assert(hw_last == 0); // async compute queue 1 serialized to primary hw=0 under max-barriers.

  execSetMaxBarriers(e, 0);
  // Prove async compute queue 1 returns to hw=1 once max-barriers is turned back off.
  assert(execSubmit(e, 1, &sc.s) == 2);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  uint32_t hw_after = d.log[d.nlog - 1].hw;
  pthread_mutex_unlock(&d.mu);
  assert(hw_after == 1);
  wait_active_finish_idle(&d);
  execDestroy(e);
  printf("PASS test_max_barriers_splits_mergeable_render_passes_and_serializes\n");
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
} MapTapSync;

typedef struct {
  Exec *e;
  MapTapSync *sync;
  uint32_t calls;
  uint32_t queues[8];
  uint64_t subs[8];
  uint32_t op_froms[8];
  uint32_t op_tos[8];
  uint32_t counts[8];
  uint64_t vas[8];
  ExecHandle texes[8];
  uint64_t qcount_in_cb;
  int hold_in_cb;
  int cb_entered;
  int cb_release;
  int cb_exited;
} MapTapRec;

static void map_tap_cb(void *ctx, uint32_t queue, uint64_t submission,
                       uint32_t op_from, uint32_t op_to,
                       const ExecConvert *jobs, uint32_t count) {
  MapTapRec *r = (MapTapRec *)ctx;
  // Calling execQueuedCount(r->e) inside tap proves e->lock is not held during callback.
  uint64_t qc = execQueuedCount(r->e);
  pthread_mutex_lock(&r->sync->mu);
  r->qcount_in_cb = qc;
  if (r->calls < 8u) {
    uint32_t idx = r->calls;
    r->queues[idx] = queue;
    r->subs[idx] = submission;
    r->op_froms[idx] = op_from;
    r->op_tos[idx] = op_to;
    r->counts[idx] = count;
    r->vas[idx] = (count > 0 && jobs) ? jobs[0].va : 0ull;
    r->texes[idx] = (count > 0 && jobs) ? jobs[0].texture : 0u;
  }
  r->calls++;
  pthread_cond_broadcast(&r->sync->cv);
  if (r->hold_in_cb) {
    r->cb_entered = 1;
    pthread_cond_broadcast(&r->sync->cv);
    while (!r->cb_release) pthread_cond_wait(&r->sync->cv, &r->sync->mu);
    r->cb_exited = 1;
    pthread_cond_broadcast(&r->sync->cv);
  }
  pthread_mutex_unlock(&r->sync->mu);
}

typedef struct {
  Exec *e;
  ExecMapConvertTapFn next_fn;
  void *next_ctx;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int started;
  int done;
  int saw_prev_exited_at_return;
  MapTapRec *prev_rec;
} SetTapThreadArg;

static void *set_tap_thread(void *arg) {
  SetTapThreadArg *a = (SetTapThreadArg *)arg;
  pthread_mutex_lock(&a->mu);
  a->started = 1;
  pthread_cond_broadcast(&a->cv);
  pthread_mutex_unlock(&a->mu);
  execSetMapConvertTap(a->e, a->next_fn, a->next_ctx);
  int exited = 0;
  if (a->prev_rec) {
    pthread_mutex_lock(&a->prev_rec->sync->mu);
    exited = a->prev_rec->cb_exited;
    pthread_mutex_unlock(&a->prev_rec->sync->mu);
  }
  pthread_mutex_lock(&a->mu);
  a->saw_prev_exited_at_return = exited;
  a->done = 1;
  pthread_cond_broadcast(&a->cv);
  pthread_mutex_unlock(&a->mu);
  return NULL;
}

static void test_map_convert_tap_and_queued_count(void) {
  // execSetMapConvertTap calls outside e->lock with the exact (queue, submission, op_from, op_to, jobs, count) and waits for a running call when it
  // is taken off; execQueuedCount(e) gives the exact number of queued items without READs.
  assert(execQueuedCount(NULL) == 0);
  assert(execMapConvertTapWaiters(NULL) == 0);
  execSetMapConvertTap(NULL, NULL, NULL);

  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  assert(execQueuedCount(e) == 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e);

  MapTapSync sync;
  pthread_mutex_init(&sync.mu, NULL);
  pthread_cond_init(&sync.cv, NULL);
  MapTapRec tap;
  memset(&tap, 0, sizeof tap);
  tap.e = e;
  tap.sync = &sync;
  execSetMapConvertTap(e, map_tap_cb, &tap);

  // 1. Stream on q=0 with [op 0: DISPATCH, op 1: MAP(0x8000010000), op 2: MAP(0x8000020000)].
  d.mapped_job_tex = tex;
  ExecOp ops[3] = {
    {.op = EXEC_OP_DISPATCH, .at = 0},
    {.op = EXEC_OP_MAP, .at = 0},
    {.op = EXEC_OP_MAP, .at = 1},
  };
  ExecDispatch disp = {.pipeline = pipe, .count = {1, 1, 1}};
  ExecMap maps[2] = {
    {.va = 0x8000010000ull, .first_page = 0, .pages = 1},
    {.va = 0x8000020000ull, .first_page = 1, .pages = 1},
  };
  uint32_t pages[2] = {0, 1};
  ExecBind bind = {0};
  ExecStream st = {0};
  st.version = EXEC_VERSION;
  st.ops = ops; st.nops = 3;
  st.dispatches = &disp; st.ndispatches = 1;
  st.binds = &bind; st.nbinds = 1;
  st.maps = maps; st.nmaps = 2;
  st.page_list = pages; st.npage_list = 2;
  assert(execSubmit(e, 0, &st) == 1);
  execDrain(e);
  pthread_mutex_lock(&sync.mu);
  assert(tap.calls == 2);
  assert(tap.queues[0] == 0 && tap.subs[0] == 1 && tap.op_froms[0] == 1 && tap.op_tos[0] == 3);
  assert(tap.counts[0] == 1 && tap.texes[0] == tex && tap.vas[0] == 0x8000010000ull);
  assert(tap.queues[1] == 0 && tap.subs[1] == 1 && tap.op_froms[1] == 1 && tap.op_tos[1] == 3);
  assert(tap.counts[1] == 1 && tap.texes[1] == tex && tap.vas[1] == 0x8000020000ull);
  pthread_mutex_unlock(&sync.mu);

  // 2. execMapSync on q=15 (MAPS).
  ExecMap m_sync = {.va = 0x8000030000ull, .first_page = 0, .pages = 1};
  uint32_t pg_sync = 2;
  assert(execMapSync(e, &m_sync, 1, &pg_sync, 1) == 1);
  pthread_mutex_lock(&sync.mu);
  assert(tap.calls == 3);
  assert(tap.queues[2] == 15 && tap.subs[2] == 1 && tap.op_froms[2] == 0 && tap.op_tos[2] == 1);
  assert(tap.counts[2] == 1 && tap.texes[2] == tex && tap.vas[2] == 0x8000030000ull);
  pthread_mutex_unlock(&sync.mu);

  // 3. When c.mapped returns 0 jobs, tap must not fire.
  d.mapped_job_tex = 0;
  assert(execMapSync(e, &m_sync, 1, &pg_sync, 1) == 1);
  pthread_mutex_lock(&sync.mu);
  assert(tap.calls == 3);
  pthread_mutex_unlock(&sync.mu);

  // 4. One tap replaced by another (fn1 -> fn2), then taken off (fn2 -> NULL). (a) fn1 is blocked on st2 with st3 behind it; repl sets fn2.
  // execMapConvertTapWaiters(e) == 1 shows that fn2 is in place and repl waits for fn1. fn1 goes on, fn2 enters on st3 (fn1 ran once), and repl is
  // joined while fn2 is still blocked (cb_exited == 0): it waited for fn1 and not for fn2. (b) fn2 is blocked on st3, st4 is queued behind it and dis
  // sets NULL. Once a waiter shows, fn2 goes on, dis is joined, and all 3 maps have made dev.jobs while fn2.calls == 1: st4 ran without a tap.
  d.mapped_job_tex = tex;
  uint32_t emitted_before_step4 = d.mapped_jobs_emitted;
  MapTapRec tap2;
  memset(&tap2, 0, sizeof tap2);
  tap2.e = e;
  tap2.sync = &sync;
  tap2.hold_in_cb = 1;

  pthread_mutex_lock(&sync.mu);
  uint32_t tap1_before = tap.calls;
  tap.hold_in_cb = 1;
  tap.cb_entered = 0;
  tap.cb_release = 0;
  tap.cb_exited = 0;
  pthread_mutex_unlock(&sync.mu);

  ExecOp map_op = {.op = EXEC_OP_MAP, .at = 0};
  ExecStream st2 = {0};
  st2.version = EXEC_VERSION;
  st2.ops = &map_op; st2.nops = 1;
  st2.maps = &m_sync; st2.nmaps = 1;
  st2.page_list = &pg_sync; st2.npage_list = 1;
  ExecStream st3 = st2;
  ExecStream st4 = st2;

  assert(execSubmit(e, 0, &st2) == 2); // triggers tap (fn1) and blocks inside fn1
  assert(execSubmit(e, 0, &st3) == 3); // queued right behind st2; triggers tap2 (fn2) on fn1 exit
  pthread_mutex_lock(&sync.mu);
  while (!tap.cb_entered) pthread_cond_wait(&sync.cv, &sync.mu);
  pthread_mutex_unlock(&sync.mu);

  SetTapThreadArg repl = {
    .e = e, .next_fn = map_tap_cb, .next_ctx = &tap2, .prev_rec = &tap,
  };
  pthread_mutex_init(&repl.mu, NULL);
  pthread_cond_init(&repl.cv, NULL);
  pthread_t rth;
  assert(pthread_create(&rth, NULL, set_tap_thread, &repl) == 0);
  while (execMapConvertTapWaiters(e) == 0u) sched_yield();
  pthread_mutex_lock(&repl.mu);
  assert(repl.done == 0);
  pthread_mutex_unlock(&repl.mu);

  // fn1 goes on and fn2 enters on st3 before repl is joined, so repl returns while fn2 is blocked.
  pthread_mutex_lock(&sync.mu);
  tap.cb_release = 1;
  pthread_cond_broadcast(&sync.cv);
  while (!tap2.cb_entered) pthread_cond_wait(&sync.cv, &sync.mu);
  assert(tap.calls == tap1_before + 1u);
  assert(tap2.cb_exited == 0);
  pthread_mutex_unlock(&sync.mu);

  pthread_join(rth, NULL);
  assert(repl.done == 1 && repl.saw_prev_exited_at_return == 1);
  assert(execMapConvertTapWaiters(e) == 0u);
  pthread_mutex_lock(&sync.mu);
  assert(tap2.cb_entered == 1 && tap2.cb_exited == 0);
  pthread_mutex_unlock(&sync.mu);
  pthread_mutex_destroy(&repl.mu);
  pthread_cond_destroy(&repl.cv);

  // (b) fn2 is still blocked on st3: st4 is queued behind it and the tap taken off.
  assert(execSubmit(e, 0, &st4) == 4);
  SetTapThreadArg dis = {
    .e = e, .next_fn = NULL, .next_ctx = NULL, .prev_rec = &tap2,
  };
  pthread_mutex_init(&dis.mu, NULL);
  pthread_cond_init(&dis.cv, NULL);
  pthread_t dth;
  assert(pthread_create(&dth, NULL, set_tap_thread, &dis) == 0);
  while (execMapConvertTapWaiters(e) == 0u) sched_yield();
  pthread_mutex_lock(&dis.mu);
  assert(dis.done == 0);
  pthread_mutex_unlock(&dis.mu);

  pthread_mutex_lock(&sync.mu);
  tap2.cb_release = 1;
  pthread_cond_broadcast(&sync.cv);
  pthread_mutex_unlock(&sync.mu);
  pthread_join(dth, NULL);
  assert(dis.done == 1 && dis.saw_prev_exited_at_return == 1);
  assert(execMapConvertTapWaiters(e) == 0u);
  pthread_mutex_destroy(&dis.mu);
  pthread_cond_destroy(&dis.cv);

  execDrain(e);
  assert(d.mapped_jobs_emitted == emitted_before_step4 + 3u);
  uint32_t tap1_calls_after_disarm = 0, tap2_calls_after_disarm = 0;
  pthread_mutex_lock(&sync.mu);
  tap1_calls_after_disarm = tap.calls;
  tap2_calls_after_disarm = tap2.calls;
  pthread_mutex_unlock(&sync.mu);
  assert(tap1_calls_after_disarm == tap1_before + 1u);
  assert(tap2_calls_after_disarm == 1u);

  // 5. After disarm, subsequent maps still emit jobs but neither tap1 nor tap2 fires.
  uint32_t emitted_before = d.mapped_jobs_emitted;
  assert(execMapSync(e, &m_sync, 1, &pg_sync, 1) == 1);
  assert(d.mapped_jobs_emitted == emitted_before + 1);
  pthread_mutex_lock(&sync.mu);
  assert(tap.calls == tap1_calls_after_disarm);
  assert(tap2.calls == tap2_calls_after_disarm);
  pthread_mutex_unlock(&sync.mu);

  // 6. execQueuedCount(e): exact non-READ queue depth under gate, READ bypass, held WAIT_LABEL, and fault cancel.
  assert(execQueuedCount(e) == 0);
  SimpleStream s_disp;
  init_disp_stream(&s_disp, pipe);
  uint64_t fcell = 0;
  ExecFence *f = execFence(e, &fcell);
  assert(f != NULL);
  execGate(e, 1);
  assert(execSubmit(e, 0, &s_disp.s) >= 4);
  execSignal(e, 0, f, 1);
  execPresentPlanesEx(e, 0, tex, 0, 1, 0);
  assert(execQueuedCount(e) == 3);
  QueuedRec qr;
  memset(&qr, 0, sizeof qr);
  qr.e = e;
  execQueued(e, record_queued_cb, &qr);
  assert(qr.count == 3);
  // Synchronous READ (ahead=1) must not affect non-READ execQueuedCount.
  uint32_t reg[6] = {0, 0, 0, 1, 1, 1};
  uint8_t rbuf[16] = {0};
  assert(execReadTexturePlane(e, tex, 0, 0, 0, reg, rbuf, 4) == 1);
  assert(execQueuedCount(e) == 3);
  execGate(e, 0);
  execDrain(e);
  assert(execQueuedCount(e) == 0);

  // Future-label held item on q=1 while q=0 runs 5 submissions: execQueuedCount stays 1 (no arrival drift!).
  uint64_t lva = 0x8000040000ull;
  execWaitLabel(e, 1, lva, 4, 999ull);
  for (int k = 0; k < 5; k++) {
    assert(execSubmit(e, 0, &s_disp.s) != 0);
  }
  // Wait for q=0's 5 submissions to finish while q=1 remains held at 1 item.
  for (int spin = 0; spin < 200 && execQueuedCount(e) != 1; spin++) usleep(5000);
  assert(execQueuedCount(e) == 1);

  // Real device-lost fault/cancel must reset execQueuedCount cleanly to 0 once exec's loop processes the cancel.
  d.expect_fault = 1;
  execFault(e, "device-lost", "test death-cancel resets execQueuedCount");
  execDrain(e);
  assert(execIsDead(e) != 0 && execFaultCounts(e).device_lost == 1);
  for (int spin = 0; spin < 200 && execQueuedCount(e) != 0; spin++) usleep(5000);
  assert(execQueuedCount(e) == 0);

  pthread_mutex_destroy(&sync.mu);
  pthread_cond_destroy(&sync.cv);
  wait_active_finish_idle(&d);
  execDestroy(e);
  printf("PASS test_map_convert_tap_and_queued_count\n");
}

// execHaltSubmitsForExit: it waits for a commit inside execCommitTryBegin/End to finish, no commit
// starts after it, and a holder that never lets go only delays it by its timeout (the flag is published anyway).
typedef struct { Exec *e; uint32_t hold_ms; _Atomic int in, out; } GateHolder;
static void *gate_holder(void *p) {
  GateHolder *h = (GateHolder *)p;
  int ok = execCommitTryBegin(h->e, 0);
  atomic_store(&h->in, ok ? 1 : -1);
  usleep(h->hold_ms * 1000u);
  if (ok) execCommitEnd(h->e);
  atomic_store(&h->out, 1);
  return NULL;
}
static void halt_before_enqueue(void *ctx, uint64_t ticket) {
  assert(ticket == 1);
  assert(execHaltSubmitsForExit(ctx, 1000000000ull));
}

// Distinguish an allocated ticket refused at the exit gate from a real
// completion error on an already enqueued ticket with the same number.
static void test_exit_drain_reserved_ticket(void) {
  for (int submitted = 0; submitted <= 1; ++submitted) {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    d.expect_fault = submitted;
    if (!submitted) {
      d.before_commit_try_hook = halt_before_enqueue;
      d.before_commit_try_ctx = e;
    }
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s;
    init_disp_stream(&s, pipe);
    assert(execSubmit(e, 0, &s.s) != 0);
    if (submitted) {
      wait_log_count(&d, 1);
      assert(execHaltSubmitsForExit(e, 1000000000ull));
      execTicketEnded(e, 1, 1, "in-flight GPU failure", 0, 0);
    }
    uint64_t deadline = xnExitNowNs() + 2000000000ull;
    while (execEnded(e) < 1 && xnExitNowNs() < deadline) sched_yield();
    assert(execEnded(e) == 1 && execHasFailure(e));
    assert(d.nlog == (unsigned)submitted);
    assert(atomic_load(&d.fault_count) == (unsigned)submitted);
    // Ended tells the two apart (a refused ticket is not a GPU-failed ticket; both are nonzero).
    pthread_mutex_lock(&d.mu);
    assert(d.nended >= 1 && d.ended_tickets[0] == 1);
    assert(d.ended_failed[0] == (submitted ? EXEC_ENDED_FAILED : EXEC_ENDED_EXIT_SKIPPED));
    pthread_mutex_unlock(&d.mu);
    execDestroy(e);
  }
  printf("PASS test_exit_drain_reserved_ticket\n");
}

static void seal_second(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub,
                        uint32_t from, uint32_t to) {
  (void)from; (void)to;
  if (sub != 2) return;
  assert(q == 0 && ticket == 1);
  assert(!execSealBatch(ctx, ticket + 1));
  assert(execSealBatch(ctx, ticket));
  assert(!execSealBatch(ctx, ticket));
}

static void test_upload_runs(void) {
  ExecUploadSet set = {0};
  GpuConvertJob job = {.kernel = 3, .texture = 100,
                       .param = {13u | (12u << 8) | (5u << 13) | (4u << 18),
                                 8, 0, 0, 0, 16, 16u << 16, 256u | (48u << 16)}};
  assert(!execUploadMayOverlap(&set, &job));
  assert(execUploadMayOverlap(&set, &job));
  job.texture += 1024; // A hash collision must fall back to the rectangle test.
  assert(execUploadMayOverlap(&set, &job));
  job.level = 1;
  assert(!execUploadMayOverlap(&set, &job));
  job.slice = 1;
  assert(!execUploadMayOverlap(&set, &job));
  job.slice = 0;
  assert(execUploadMayOverlap(&set, &job));
  assert(execUploadQuad(&job)); // partial, with preservation
  job.param[5] |= 1;
  assert(execUploadQuad(&job));
  for (unsigned i = 0; i < 3; i++) {
    uint32_t *v = &job.param[i == 0 ? 2 : i == 1 ? 6 : 7];
    for (unsigned bit = 0; bit < 32; bit += 16) {
      *v ^= 8u << bit;
      assert(!execUploadQuad(&job));
      *v ^= 8u << bit;
    }
  }
  job.kernel = 4;
  assert(execUploadQuad(&job));
  job.to_title = 1;
  job.texture = 99;
  assert(execUploadMayOverlap(&set, &job) && !execUploadQuad(&job));
  job.to_title = 0;
  job.src_kind = GPU_CONV_SRC_LANE_IMAGE;
  assert(!execUploadQuad(&job));
  job.src_kind = GPU_CONV_SRC_GUEST;
  job.param[0] -= 1u << 18; // a quadrant would cross a tile boundary
  assert(!execUploadQuad(&job));
  job.param[0] += 1u << 18;
  job.param[0] |= 255u;
  assert(!execUploadQuad(&job));
  puts("PASS test_upload_runs");
}

static void test_progressive_batch(void) {
  ExecPass pass = {.draws = 1000};
  ExecOp ops[] = {{EXEC_OP_LIST, 0}, {EXEC_OP_PASS, 0}};
  ExecStream s = {.nops = 2, .ops = ops, .passes = &pass};
  assert(execProgressivePass(&s, 1, 2, 1000, 1000, 0));
  assert(!execProgressivePass(&s, 1, 2, 999, 1000, 0));
  assert(!execProgressivePass(&s, 1, 2, 1500, 999, 0));
  assert(!execProgressivePass(&s, 1, 2, 1000, 1000, 1));
  assert(!execProgressivePass(&s, 0, 2, 1000, 1000, 0));
  assert(!execProgressivePass(&s, 0, 1, 1000, 1000, 0));
  s.flags = EXEC_TIMES;
  assert(!execProgressivePass(&s, 1, 2, 1000, 1000, 0));

  for (unsigned veto = 0; veto <= 1; ++veto) {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    d.on_ops_hook = seal_second;
    d.on_ops_ctx = e;
    if (veto) {
      d.before_commit_try_hook = halt_before_enqueue;
      d.before_commit_try_ctx = e;
    }
    const uint64_t va = 0x8000001000ull;
    SimpleStream a, b;
    init_label_stream(&a, va, 11);
    init_label_stream(&b, va, 22);
    execBatchBegin(e);
    assert(execSubmit(e, 0, &a.s) == 1);
    execPoke(e);
    assert(wait_ops_seen_timeout(&d, 1, 1000));
    uint64_t t = 0, v = 0;
    assert(!execCommitted(e) && !execDebugLabelInfo(e, va, &t, &v));
    assert(execSubmit(e, 0, &b.s) == 2);
    execPoke(e);
    if (!veto) {
      assert(wait_log_count_timeout(&d, 1, 1000));
      assert(!execEnded(e));
      execTicketEnded(e, 1, 0, NULL, 0, 0);
    }
    execBatchEnd(e);
    execDrain(e);
    wait_active_finish_idle(&d);
    assert(execCommitted(e) == 1 && execEnded(e) == 1);
    assert(d.nlog == 1 - veto && atomic_load(&d.abort_ticket_calls) == veto);
    if (veto) assert(!execDebugLabelInfo(e, va, &t, &v) || !t);
    else {
      assert(d.signaled_ev[0] == 1);
      assert(execDebugLabelInfo(e, va, &t, &v) && t == 1 && v == 22);
    }
    execDestroy(e);
  }
  puts("PASS test_progressive_batch");
}

static void test_exit_drain_gate(void) {
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_init;
    init_disp_stream(&s_init, pipe);
    assert(execSubmit(e, 0, &s_init.s) != 0);
    execDrain(e);
    assert(d.nlog == 1 && !execHasFailure(e));
    GateHolder h = {.e = e, .hold_ms = 150};
    pthread_t t;
    pthread_create(&t, NULL, gate_holder, &h);
    while (!atomic_load(&h.in)) sched_yield();
    assert(atomic_load(&h.in) == 1);
    uint64_t t0 = xnExitNowNs();
    assert(execHaltSubmitsForExit(e, 2000000000ull) == 1);
    uint64_t dt = xnExitNowNs() - t0;
    assert(atomic_load(&h.out) == 1);      // the commit in flight finished first
    assert(dt >= 100000000ull && dt < 2000000000ull);
    pthread_join(t, NULL);
    assert(execHasFailure(e));
    assert(execCommitTryBegin(e, 0) == 0);    // no commit starts after the gate
    assert(execHaltSubmitsForExit(e, 1000000ull) == 1); // idempotent
    assert(d.nlog == 1);
    execDestroy(e);
  }
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
    GateHolder h = {.e = e, .hold_ms = 1500};
    pthread_t t;
    pthread_create(&t, NULL, gate_holder, &h);
    while (!atomic_load(&h.in)) sched_yield();
    uint64_t t0 = xnExitNowNs();
    assert(execHaltSubmitsForExit(e, 50000000ull) == 0); // the holder outlives the timeout: give up on the lock
    uint64_t dt = xnExitNowNs() - t0;
    assert(dt < 1000000000ull);
    assert(execHasFailure(e));                          // the flag is published anyway
    pthread_join(t, NULL);
    assert(execCommitTryBegin(e, 0) == 0);
    execDestroy(e);
  }
  printf("PASS test_exit_drain_gate\n");
}

// Uploads on MAINT that wait only for what they need, and XNATIVE_UPLOAD_BATCH, which joins upload calls. Each case returns the property it checks (1
// = held), so that --neg can run it with one of exec's checks taken out (execTestUploadNeg) and see it break. The tests set the switch themselves;
// the suite also runs with XNATIVE_UPLOAD_BATCH=0.
typedef struct { const char *name; char *old; } EnvPin;
static EnvPin env_pin(const char *name, const char *val) {
  const char *o = getenv(name);
  EnvPin p = {name, o ? strdup(o) : NULL};
  setenv(name, val, 1);
  return p;
}
static void env_unpin(EnvPin p) {
  if (p.old) { setenv(p.name, p.old, 1); free(p.old); } else unsetenv(p.name);
}
static ExecHandle rb_make_tex(Exec *e);
static uint64_t rb_last_ticket(MockDev *d, uint32_t at, uint32_t *hw, uint64_t wait[EXEC_HW_QUEUES]);
typedef struct {
  MockDev *d; Exec *e; ExecHandle pipe;
  SimpleStream s[8]; uint32_t ns;
  uint64_t t_hw1;   // an unrelated HW1 (compute queue) ticket, in flight for the whole scenario
  uint64_t ended_early;   // a ticket the scenario already ended (up_done skips it)
} UpEnv;
static ExecHandle up_tex(Exec *e) {   // a materialized, sampled-only (read) texture with no row yet
  ExecHandle h = rb_make_tex(e);
  execObject(h)->usage = 1u;
  return h;
}
static SimpleStream *up_stream(UpEnv *u) { assert(u->ns < 8u); return &u->s[u->ns++]; }
static uint32_t up_nlog(UpEnv *u) { pthread_mutex_lock(&u->d->mu); uint32_t n = u->d->nlog; pthread_mutex_unlock(&u->d->mu); return n; }
static void up_env(UpEnv *u, uint32_t neg) {
  memset(u, 0, sizeof *u);
  u->d = calloc(1, sizeof *u->d);
  assert(u->d);
  u->e = make_exec(u->d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  execTestUploadNeg(u->e, neg);
  u->pipe = make_compute_pipe(u->e);
  SimpleStream *s0 = up_stream(u), *s1 = up_stream(u);
  init_disp_stream(s0, u->pipe); init_disp_stream(s1, u->pipe);
  assert(execSubmit(u->e, 0, &s0->s) != 0);      // ticket 1, ended: committed > 0
  assert(wait_log_count_timeout(u->d, 1u, 2000));
  execTicketEnded(u->e, 1, 0, NULL, 0, 0);
  execDrain(u->e);
  assert(execSubmit(u->e, 1, &s1->s) != 0);      // the unrelated in-flight HW1 work
  assert(wait_log_count_timeout(u->d, 2u, 2000));
  uint32_t hw; u->t_hw1 = rb_last_ticket(u->d, 1, &hw, NULL);
  assert(hw == 1u);
}
// One MAINT upload of `tex` from guest [va, va + 4096); its ticket's HW queue and waits.
static uint64_t up_put(UpEnv *u, ExecHandle tex, uint64_t va, uint32_t *hw, uint64_t w[EXEC_HW_QUEUES]) {
  const uint32_t at = up_nlog(u);
  ExecConvert j = {.texture = tex, .va = va, .bytes = 4096};
  execConvertMaintUpload(u->e, &j, 1);
  assert(wait_log_count_timeout(u->d, at + 1u, 2000));
  return rb_last_ticket(u->d, at, hw, w);
}
static void up_done(UpEnv *u) {
  pthread_mutex_lock(&u->d->mu);
  const uint32_t n = u->d->nlog;
  uint64_t t[64]; uint32_t m = 0;
  for (uint32_t k = 1; k < n && m < 64u; k++) t[m++] = u->d->log[k].ticket;
  pthread_mutex_unlock(&u->d->mu);
  for (uint32_t k = 0; k < m; k++) if (t[k] != u->ended_early) execTicketEnded(u->e, t[k], 0, NULL, 0, 0);
  execDrain(u->e);
  assert(!u->d->dag_violation && !u->d->monotonic_violation);
  assert(u->d->expect_fault || u->d->fault_msg[0] == 0);
  execDestroy(u->e);
  free(u->d);
}
// (1) CPU-written, never-published texture: the upload waits on nothing on HW1;
// a later HW1 ticket waits on the upload (it joined MAINT.sync). Property: both.
static int up_case_scoped(uint32_t neg, ExecUpStats *st) {
  UpEnv u; up_env(&u, neg);
  ExecHandle tex = up_tex(u.e);
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  const uint64_t t_up = up_put(&u, tex, 0x8000700000ull, &hw, w);
  const int skipped = hw == 0u && w[1] == 0u && w[2] == 0u;
  SimpleStream *s = up_stream(&u); init_disp_stream(s, u.pipe);
  const uint32_t at = up_nlog(&u);
  assert(execSubmit(u.e, 1, &s->s) != 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint64_t w2[EXEC_HW_QUEUES]; (void)rb_last_ticket(u.d, at, &hw, w2);
  const int later_waits = hw == 1u && w2[0] >= t_up;
  if (st) execUpStats(u.e, st);
  up_done(&u);
  return skipped && later_waits;
}
// (2) Shader-visible destination: a view row naming the texture (or a view of it) was made before the upload was put,
//     or the texture is UAV/RT-writable. Property: the upload keeps the full all-HW wait (on the HW1 ticket).
static int up_case_vis(uint32_t neg, int how) {
  UpEnv u; up_env(&u, neg);
  ExecHandle tex = up_tex(u.e), target = tex;
  if (how == 0) execMarkRowPublished(u.e, tex);
  else if (how == 1) {   // a row of another view of the same storage: the storage root is marked
    ExecHandle v = up_tex(u.e);
    execObject(v)->view = 1; execObject(v)->parent = tex;
    ExecHandle v2 = up_tex(u.e);
    execObject(v2)->view = 1; execObject(v2)->parent = tex;
    execMarkRowPublished(u.e, v);
    target = v2;
  } else if (how == 2) execObject(tex)->ever_written = 1;
  else execObject(tex)->usage = 1u | 4u;
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, target, 0x8000700000ull, &hw, w);
  const int full = hw == 0u && w[1] >= u.t_hw1;
  ExecUpStats st; execUpStats(u.e, &st);
  up_done(&u);
  return full && (neg & EXEC_UP_NEG_VIS ? 1 : st.fallback_vis == 1);
}
// (3) A row made after the upload was put cannot be held by any SUBMIT older than it: still scoped (precision).
static int up_case_vis_after(void) {
  UpEnv u; up_env(&u, 0);
  ExecHandle tex = up_tex(u.e);
  execGate(u.e, 1);
  ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
  const uint32_t at = up_nlog(&u);
  execConvertMaintUpload(u.e, &j, 1);
  execMarkRowPublished(u.e, tex);   // after the put
  execGate(u.e, 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES]; (void)rb_last_ticket(u.d, at, &hw, w);
  up_done(&u);
  return hw == 0u && w[1] == 0u;
}
// (4) GPU writers of the source bytes still in flight on HW1. how 0: a raw label write inside the source range
//     (gfx flips the overlapping twin parts to Cpu at its put): the upload waits on exactly that ticket. how 1: a
//     queue-local writeback convert (to_title) over the bytes: the full all-HW wait (fallback_src_gpu).
static int up_case_src(uint32_t neg, int how) {
  UpEnv u; up_env(&u, neg);
  ExecHandle tex = up_tex(u.e), other = up_tex(u.e);
  uint64_t t_w = 0;
  const uint32_t at = up_nlog(&u);
  if (how == 0) {
    SimpleStream *s = up_stream(&u); init_label_stream(s, 0x8000700800ull, 7);
    assert(execSubmit(u.e, 1, &s->s) != 0);
  } else {
    ExecConvert wb = {.texture = other, .va = 0x8000700800ull, .bytes = 4096, .to_title = 1};
    execConvertAsyncOnQueue(u.e, 1, &wb, 1, NULL, NULL);
  }
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; t_w = rb_last_ticket(u.d, at, &hw, NULL);
  assert(hw == 1u);
  uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, 0x8000700000ull, &hw, w);
  ExecUpStats st; execUpStats(u.e, &st);
  up_done(&u);
  if (how == 0) return hw == 0u && w[1] >= t_w;
  return hw == 0u && w[1] >= t_w && (neg & EXEC_UP_NEG_SRC ? 1 : st.fallback_src_gpu == 1);
}
// (5) A raw write elsewhere (disjoint guest bytes) in flight on HW1 is not waited on (precision).
static int up_case_src_disjoint(void) {
  UpEnv u; up_env(&u, 0);
  ExecHandle tex = up_tex(u.e);
  SimpleStream *s = up_stream(&u); init_label_stream(s, 0x8000900000ull, 7);
  const uint32_t at = up_nlog(&u);
  assert(execSubmit(u.e, 1, &s->s) != 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, 0x8000700000ull, &hw, w);
  up_done(&u);
  return hw == 0u && w[1] == 0u;
}
// (6) A source range outside mem or naming host memory: the full wait ("alias"). bits: MEM_RB_* of the range.
static int up_case_alias(uint32_t neg, uint32_t bits) {
  UpEnv u; up_env(&u, neg);
  atomic_store(&u.d->range_alias_ret, bits);
  ExecHandle tex = up_tex(u.e);
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, 0x8000700000ull, &hw, w);
  ExecUpStats st; execUpStats(u.e, &st);
  up_done(&u);
  return hw == 0u && w[1] >= u.t_hw1 && (neg & EXEC_UP_NEG_ALIAS ? 1 : st.fallback_alias == 1);
}
// (7) MULTI_VA / UNMAPPED narrowing. The upload's source is [S, S + 4096); a GPU writer in flight on HW1 writes
// guest [W, W + n) with W's page VA-disjoint from S. how:
// 0: MULTI_VA, W's page is a second VA of S's physical page (a raw label write): the upload waits on exactly it;
// 1: MULTI_VA, W's page is its own physical page: not waited (alias_rw_disjoint), and the unrelated HW1 work skipped;
// 2: MULTI_VA, a writeback convert (to_title) through W onto S's physical page: the full wait (src_gpu, as a VA hit);
// 3: MEM_RB_UNMAPPED (S's page has no GPU mapping; W aliases it in the table, which an unmapped page cannot have):
// nothing to order against: scoped;
// 4: MULTI_VA and 17 8-byte fill writes far above S in one HW1 ticket (none on S's physical page, but the 16-span
// record (4 before) widens two of them into a span of 65536 pages, past UP_XLATE_CAP): counted as a hit,
// waited (alias_wait_rw, and alias_wait_rw_budget: a budget hit, not an exact one). Fills, not labels
// (labels are exact points now: see test_s1_rw_exact);
// 5: MULTI_VA and an AS build in flight (its span is "everything": the VA test of gate B already hits): waited.
// Property: the safe outcome (and its counter) for 0/2/4/5, the precise one for 1/3.
static int up_case_alias_phys(uint32_t neg, int how, ExecUpStats *out) {
  UpEnv u; up_env(&u, neg);
  const uint64_t S = 0x8000700000ull, W = 0x8000900800ull;
  atomic_store(&u.d->range_alias_ret, how == 3 ? (1u | 8u) /* UNBACKED | UNMAPPED */ : 2u /* MULTI_VA */);
  if (how != 1) { atomic_store(&u.d->pg_alias_va[0], W); atomic_store(&u.d->pg_alias_va[1], S); }
  if (how == 3) atomic_store(&u.d->pg_unmapped_va, S);
  ExecHandle tex = up_tex(u.e), other = up_tex(u.e);
  const uint32_t at = up_nlog(&u);
  if (how == 2) {
    ExecConvert wb = {.texture = other, .va = W, .bytes = 4096, .to_title = 1};
    execConvertAsyncOnQueue(u.e, 1, &wb, 1, NULL, NULL);
  } else if (how == 4) {
    SimpleStream *s = up_stream(&u);
    memset(s, 0, sizeof *s);
    static ExecCopy fl[65];
    static ExecOp fops[65];
    for (uint32_t k = 0; k < 65u; k++) {
      fl[k] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = 0x9000000000ull + (uint64_t)k * 0x100000000ull, .bytes = 8, .fill = 7};
      fops[k] = (ExecOp){EXEC_OP_COPY, k};
    }
    s->s = (ExecStream){.version = EXEC_VERSION, .nops = 65, .ncopies = 65, .ops = fops, .copies = fl};
    assert(execSubmit(u.e, 1, &s->s) != 0);
  } else if (how == 5) {
    SimpleStream *s = up_stream(&u);
    memset(s, 0, sizeof *s);
    static ExecBuildAS bas;
    bas = (ExecBuildAS){.type = EXEC_RT_TYPE_TLAS, .dst_va = 0x8000a00000ull, .instances_va = 0x8000a20000ull, .instance_count = 1};
    s->ops[0] = (ExecOp){EXEC_OP_BUILD_AS, 0};
    s->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .nbuild_as = 1, .ops = s->ops, .build_as = &bas};
    assert(execSubmit(u.e, 1, &s->s) != 0);
  } else {
    SimpleStream *s = up_stream(&u); init_label_stream(s, W, 7);
    assert(execSubmit(u.e, 1, &s->s) != 0);
  }
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; const uint64_t t_w = rb_last_ticket(u.d, at, &hw, NULL);
  assert(hw == 1u && t_w > u.t_hw1);
  uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, S, &hw, w);
  ExecUpStats st; execUpStats(u.e, &st);
  if (out) *out = st;
  up_done(&u);
  if (hw != 0u) return 0;
  switch (how) {
  case 0: return w[1] >= t_w && (neg ? 1 : st.scoped == 1 && st.alias_wait_rw == 1 && st.alias_multi_va == 1 &&
                                           st.alias_wait_rw_budget == 0);
  case 1: return w[1] == 0u && st.scoped == 1 && st.alias_rw_disjoint == 1 && st.alias_wait_rw == 0;
  case 2: return w[1] >= t_w && (neg ? 1 : st.fallback_src_gpu == 1);
  case 3: return w[1] == 0u && st.scoped == 1 && st.alias_unmapped == 1 && st.alias_scoped == 1;
  case 4: return w[1] >= t_w && (neg ? 1 : st.scoped == 1 && st.alias_wait_rw == 1 && st.alias_wait_rw_budget == 1);
  default: return w[1] >= t_w && st.scoped == 1;
  }
}
// (8) Isolation. Queue-0 SUBMIT a, the upload, queue-0 SUBMIT b (one execBatchBegin..End), then a queue-1
// SUBMIT c. mode 0: a scoped upload that bypasses the in-flight HW1 ticket; mode 1: a fallback (ever_written:
// vis) upload; mode 2: a scoped upload with nothing in flight on HW1 (the HW1 ticket ended first: nothing bypassed).
// Fills the ticket of a / upload / b / c, their HW and waits.
// Mode 3: as mode 0 plus a second scoped upload (another texture) queued after b, before c. before_c: the
// ticket records expected before c (0: the count of modes 0..2).
typedef struct { uint64_t t[4], w[4][EXEC_HW_QUEUES], t_hw1; uint32_t hw[4], ntickets; ExecUpStats st; } UpIso;
static void up_iso_run_ex(int mode, uint32_t before_c_in, UpIso *o) {
  UpEnv u; up_env(&u, 0);
  memset(o, 0, sizeof *o);
  if (mode == 2) {
    execTicketEnded(u.e, u.t_hw1, 0, NULL, 0, 0);
    u.ended_early = u.t_hw1;
    for (int k = 0; k < 2000 && execEnded(u.e) < u.t_hw1; k++) usleep(1000);
    assert(execEnded(u.e) >= u.t_hw1);
  }
  ExecHandle tex = up_tex(u.e);
  if (mode == 1) execObject(tex)->ever_written = 1;
  ExecHandle tex2 = mode == 3 ? up_tex(u.e) : 0;
  SimpleStream *a = up_stream(&u), *b = up_stream(&u), *c = up_stream(&u);
  init_disp_stream(a, u.pipe); init_disp_stream(b, u.pipe); init_disp_stream(c, u.pipe);
  const uint32_t at = up_nlog(&u);
  ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
  execBatchBegin(u.e);
  assert(execSubmit(u.e, 0, &a->s) != 0);
  execConvertMaintUpload(u.e, &j, 1);
  assert(execSubmit(u.e, 0, &b->s) != 0);
  if (mode == 3) {
    ExecConvert j2 = {.texture = tex2, .va = 0x8000800000ull, .bytes = 4096};
    execConvertMaintUpload(u.e, &j2, 1);
  }
  execBatchEnd(u.e);
  // Tickets never end here (manual completion): wait for the expected records, then for none more.
  const uint32_t before_c = before_c_in ? before_c_in : mode == 2 ? 1u : 2u;
  assert(wait_log_count_timeout(u.d, at + before_c, 2000));
  usleep(50000);
  assert(up_nlog(&u) == at + before_c);
  const uint32_t mid = up_nlog(&u);
  assert(execSubmit(u.e, 1, &c->s) != 0);
  assert(wait_log_count_timeout(u.d, mid + 1u, 2000));
  usleep(20000);
  pthread_mutex_lock(&u.d->mu);
  const uint32_t n = u.d->nlog;
  o->ntickets = n - at;
  // Which ticket holds each item: the log has one record per ticket; items go in order, c is the last ticket.
  pthread_mutex_unlock(&u.d->mu);
  assert(o->ntickets >= 2u && o->ntickets <= 4u);
  uint64_t tk[4], wk[4][EXEC_HW_QUEUES]; uint32_t hk[4];
  for (uint32_t k = 0; k < o->ntickets; k++) tk[k] = rb_last_ticket(u.d, at + k, &hk[k], wk[k]);
  // c is the last record; a is the first; the upload and b are placed by count (2 records before c: a | u+b or a+u | b;
  // 3: a | u | b; 1: a+u+b). mode 0/1/2 tests below pin which.
  for (uint32_t k = 0; k < o->ntickets; k++) { o->t[k] = tk[k]; o->hw[k] = hk[k]; memcpy(o->w[k], wk[k], sizeof wk[k]); }
  execUpStats(u.e, &o->st);
  o->t_hw1 = u.t_hw1;
  up_done(&u);
}
static void up_iso_run(int mode, UpIso *o) { up_iso_run_ex(mode, 0u, o); }
static void test_upload_scope(void) {
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");   // These pin the HW0 upload path
  // UP_ROWPUB, UP_VIS_SCOPE and UP_ISO=3 are on by default; these cases set the fallback for shader-visible textures and isolation mode 2
  // (test_wave_w1 covers the defaults).
  EnvPin pin_rp = env_pin("XNATIVE_UP_ROWPUB", "0");
  EnvPin pin_vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");
  EnvPin pin_iso = env_pin("XNATIVE_UP_ISO", "2");
  ExecUpStats st;
  assert(up_case_scoped(0, &st));
  assert(st.uploads == 1 && st.scoped == 1 && st.waits_saved == 1 && st.waited_tickets == 0);
  assert(st.fallback_vis == 0 && st.fallback_src_gpu == 0 && st.fallback_alias == 0 && st.fallback_other == 0);
  for (int how = 0; how < 4; how++) assert(up_case_vis(0, how));
  assert(up_case_vis_after());
  assert(up_case_src(0, 0));
  assert(up_case_src(0, 1));
  assert(up_case_src_disjoint());
  // Outside mem / host memory keep the full wait; MULTI_VA and UNMAPPED are narrowed (physical-page writers).
  assert(up_case_alias(0, 1u | 4u /* UNBACKED | outside */));
  assert(up_case_alias(0, 1u | 16u /* UNBACKED | HOSTPG */));
  for (int how = 0; how < 6; how++) assert(up_case_alias_phys(0, how, NULL));

  // (a) A scoped upload that bypasses in-flight HW1 work joins the open SUBMIT batch (nothing is
  // flushed before it: HW0 is FIFO) and keeps the later SUBMIT b out of its ticket; the later HW1 SUBMIT c waits on
  // the upload's ticket (MAINT.sync) and not on b's.
  {
    UpIso o; up_iso_run(0, &o);
    assert(o.ntickets == 3u);                               // a+upload | b | c
    assert(o.hw[0] == 0u && o.w[0][1] == 0u);               // the upload's ticket skips HW1
    assert(o.hw[1] == 0u && o.t[1] > o.t[0]);               // b: its own HW0 ticket
    assert(o.hw[2] == 1u && o.w[2][0] >= o.t[0] && o.w[2][0] < o.t[1]);   // c waits on the upload, not on b
    assert(o.st.scoped == 1 && o.st.isolated == 1 && o.st.iso_tickets == 1 && o.st.scoped_nosave == 0);
    assert(o.st.waits_saved == 1);
    assert(o.st.iso_skip_off == 0 && o.st.iso_skip_superseded == 0);   // mode 2: no later upload
  }
  // (b) A fallback upload is never isolated.
  {
    UpIso on; up_iso_run(1, &on);
    assert(on.st.fallback_vis == 1 && on.st.vis_ever_written == 1 && on.st.isolated == 0 && on.st.iso_tickets == 0);
    // b shares the upload's ticket (without the split a later SUBMIT joins it)
    assert(on.ntickets == 3u && on.hw[1] == 0u && on.w[1][1] >= on.t_hw1);   // a | upload+b (all-HW wait) | c
  }
  // (c) A scoped upload that bypasses nothing (HW1 idle) is not isolated either: a, the upload and b share one ticket.
  {
    UpIso o; up_iso_run(2, &o);
    assert(o.ntickets == 2u && o.hw[0] == 0u && o.hw[1] == 1u && o.w[1][0] >= o.t[0]);
    assert(o.st.scoped == 1 && o.st.scoped_nosave == 1 && o.st.isolated == 0 && o.st.iso_tickets == 0);
  }
  // Single HW queue: nothing to scope (no isolation either): the baseline path, uploads counted only.
  {
    MockDev *d = calloc(1, sizeof *d);
    Exec *e = make_exec(d, 1, 0);
    ExecHandle tex = up_tex(e);
    ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
    execConvertMaintUpload(e, &j, 1);
    execDrain(e);
    execUpStats(e, &st);
    assert(st.uploads == 1 && st.scoped == 0 && st.isolated == 0 && st.fallback_other == 0);
    execDestroy(e); free(d);
  }
  env_unpin(pin_iso); env_unpin(pin_vs); env_unpin(pin_rp); env_unpin(pin_hw2);
  printf("PASS test_upload_scope\n");
}
// XNATIVE_UP_ISO: up_mark's ticket isolation by mode.
static void test_up_iso(void) {
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");   // the HW0 upload path
  // ISO=0: a scoped upload that bypasses in-flight HW1 work is not isolated: a, the upload and b share one ticket,
  // and c waits on it (it holds b too).
  {
    EnvPin pi = env_pin("XNATIVE_UP_ISO", "0");
    UpIso o; up_iso_run_ex(0, 1u, &o);
    assert(o.ntickets == 2u && o.hw[0] == 0u && o.hw[1] == 1u && o.w[1][0] >= o.t[0]);   // a+upload+b | c
    assert(o.w[0][1] == 0u);                                  // still scoped: the shared ticket skips HW1
    assert(o.st.scoped == 1 && o.st.waits_saved == 1 && o.st.iso_skip_off == 1);
    assert(o.st.iso_tickets == 0 && o.st.isolated == 0 && o.st.iso_skip_superseded == 0);
    env_unpin(pi);
  }
  // ISO=2, case B (not superseded): upload U, HW0 SUBMIT b, then HW1 SUBMIT c with no HW0 upload between: U still
  // isolates (a+U | b | c, c waits on U's ticket, not on b's).
  {
    EnvPin pi = env_pin("XNATIVE_UP_ISO", "2");
    UpIso o; up_iso_run_ex(0, 2u, &o);
    assert(o.ntickets == 3u && o.hw[0] == 0u && o.hw[1] == 0u && o.hw[2] == 1u);
    assert(o.w[2][0] >= o.t[0] && o.w[2][0] < o.t[1]);
    assert(o.st.iso_tickets >= 1 && o.st.isolated == 1 && o.st.iso_skip_superseded == 0 && o.st.iso_skip_off == 0);
    env_unpin(pi);
  }
  // ISO=2, case A (superseded): U1, HW0 SUBMIT b, U2 (HW0), all queued before the HW1 SUBMIT c. U1 skips isolation
  // (c would wait on U2's later ticket anyway), so b joins U1's ticket; U2 (nothing after it) still isolates.
  UpIso a2, a1;
  {
    EnvPin pi = env_pin("XNATIVE_UP_ISO", "2");
    up_iso_run_ex(3, 1u, &a2);
    assert(a2.ntickets == 2u && a2.hw[0] == 0u && a2.hw[1] == 1u);   // a+U1+b+U2 | c
    assert(a2.w[0][1] == 0u && a2.w[1][0] >= a2.t[0]);
    assert(a2.st.scoped == 2 && a2.st.iso_skip_superseded >= 1 && a2.st.iso_tickets == 1 && a2.st.iso_skip_off == 0);
    env_unpin(pi);
  }
  // Same sequence with ISO=1: U1 isolates, b opens a new ticket (with U2): one ticket more.
  {
    EnvPin pi = env_pin("XNATIVE_UP_ISO", "1");
    up_iso_run_ex(3, 2u, &a1);
    assert(a1.ntickets == 3u && a1.hw[0] == 0u && a1.hw[1] == 0u && a1.hw[2] == 1u);   // a+U1 | b+U2 | c
    assert(a1.w[2][0] >= a1.t[1]);                                  // c waits on U2's ticket (max-merged MAINT.sync)
    assert(a1.st.iso_skip_superseded == 0 && a1.st.isolated >= 1 && a1.st.iso_tickets >= 1);
    env_unpin(pi);
  }
  env_unpin(pin_hw2);
  printf("PASS test_up_iso\n");
}

// Coalesced upload calls. Items are queued behind a shut gate, then released at once.
// tex: index into the run's 4 textures (with view_of_0, texture 1 is a view of texture 0: one storage, two handles);
// submit_after: a guest SUBMIT on queue 0 is put right after this item.
typedef struct { uint32_t tex, n; uint64_t va; int submit_after; } UbItem;
typedef struct { ExecUpBatchStats st; uint32_t multi_calls, multi_max, single_calls, tickets; } UbOut;
static void ub_run(uint32_t neg, const UbItem *items, uint32_t n, int view_of_0, uint32_t fail_item, UbOut *o) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d);
  Exec *e = make_exec(d, 1, 0);
  execTestUploadNeg(e, neg);
  if (fail_item) { d->expect_fault = 1; atomic_store(&d->multi_fail_item, fail_item); }
  ExecHandle pipe = make_compute_pipe(e), tex[4];
  for (int k = 0; k < 4; k++) tex[k] = up_tex(e);
  if (view_of_0) { execObject(tex[1])->view = 1; execObject(tex[1])->parent = tex[0]; }
  SimpleStream s0, sub[4]; init_disp_stream(&s0, pipe);
  assert(execSubmit(e, 0, &s0.s) != 0);
  execDrain(e);
  pthread_mutex_lock(&d->mu); const uint32_t at = d->nlog; pthread_mutex_unlock(&d->mu);
  uint32_t nsub = 0;
  execGate(e, 1);
  for (uint32_t k = 0; k < n; k++) {
    ExecConvert *j = calloc(items[k].n, sizeof *j);
    assert(j);
    for (uint32_t x = 0; x < items[k].n; x++)
      j[x] = (ExecConvert){.texture = tex[items[k].tex], .va = items[k].va + (uint64_t)x * 4096u, .bytes = 4096};
    execConvertMaintUpload(e, j, items[k].n);
    free(j);
    if (items[k].submit_after) { assert(nsub < 4u); init_disp_stream(&sub[nsub], pipe); assert(execSubmit(e, 0, &sub[nsub++].s) != 0); }
  }
  execGate(e, 0);
  execDrain(e);
  memset(o, 0, sizeof *o);
  execUpBatchStats(e, &o->st);
  o->multi_calls = atomic_load(&d->multi_calls);
  o->multi_max = atomic_load(&d->multi_max_jobs);
  o->single_calls = atomic_load(&d->single_job_calls);
  pthread_mutex_lock(&d->mu); o->tickets = d->nlog - at; pthread_mutex_unlock(&d->mu);
  assert(!d->dag_violation && !d->monotonic_violation);
  if (!fail_item) assert(d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}
// Cap: three 1000-job items: never one >2048-job call. Property: max_jobs <= EXEC_UPLOAD_BATCH_CAP, split counted.
static int ub_case_cap(uint32_t neg) {
  const UbItem it[3] = {{0, 1000, 0x8010000000ull, 0}, {2, 1000, 0x8020000000ull, 0}, {3, 1000, 0x8030000000ull, 0}};
  UbOut o; ub_run(neg, it, 3, 0, 0, &o);
  return o.multi_max <= EXEC_UPLOAD_BATCH_CAP && o.st.max_jobs <= EXEC_UPLOAD_BATCH_CAP && o.st.split_cap >= 1 &&
         o.st.calls_in == 3 && o.st.calls_out == 2 && o.multi_max == 2000;
}
// Hazard: an upload through a view and one through its storage's own handle never share a call (exec_metal splits
// same-handle overlaps itself, different-handle aliases only with XNATIVE_CONV_MERGE). Property: two calls.
static int ub_case_hazard(uint32_t neg) {
  const UbItem it[2] = {{1, 1, 0x8010000000ull, 0}, {0, 1, 0x8020000000ull, 0}};
  UbOut o; ub_run(neg, it, 2, 1, 0, &o);
  return o.st.calls_out == 2 && o.multi_calls == 2 && o.st.split_hazard == 1;
}
static void test_upload_batch(void) {
  EnvPin pin = env_pin("XNATIVE_UPLOAD_BATCH", "1");
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");   // These pin the HW0 upload path
  UbOut o;
  // Five back-to-back uploads (one texture twice: same handle, fine): one call, one ticket.
  const UbItem five[5] = {{0, 1, 0x8010000000ull, 0}, {1, 2, 0x8020000000ull, 0}, {2, 1, 0x8030000000ull, 0},
                          {3, 3, 0x8040000000ull, 0}, {0, 1, 0x8050000000ull, 0}};
  ub_run(0, five, 5, 0, 0, &o);
  assert(o.st.calls_in == 5 && o.st.calls_out == 1 && o.st.items_merged == 4 && o.st.jobs == 8 && o.st.max_jobs == 8);
  assert(o.multi_calls == 1 && o.multi_max == 8 && o.single_calls == 0 && o.tickets == 1);
  assert(o.st.split_cap == 0 && o.st.split_hazard == 0 && o.st.item_failures == 0);
  // The 2048 cap.
  assert(ub_case_cap(0));
  // A view and its storage: split.
  assert(ub_case_hazard(0));
  // A guest SUBMIT queued between two uploads ends the call (strict arrival order): two calls.
  const UbItem sub[2] = {{0, 1, 0x8010000000ull, 1}, {2, 1, 0x8020000000ull, 0}};
  ub_run(0, sub, 2, 0, 0, &o);
  assert(o.st.calls_in == 2 && o.st.calls_out == 2 && o.multi_calls == 2 && o.tickets == 1);   // one HW: no isolation
  // A refused job fails only its own item (and closes the ticket, as an item failure always did).
  const UbItem three[3] = {{0, 1, 0x8010000000ull, 0}, {2, 1, 0x8020000000ull, 0}, {3, 1, 0x8030000000ull, 0}};
  ub_run(0, three, 3, 0, 2, &o);
  assert(o.st.calls_out == 1 && o.st.item_failures == 1 && o.tickets == 1);
  // XNATIVE_UPLOAD_BATCH=0: the exact baseline (one t_jobs call per item, 512-job tickets).
  setenv("XNATIVE_UPLOAD_BATCH", "0", 1);
  ub_run(0, five, 5, 0, 0, &o);
  assert(o.st.calls_in == 0 && o.st.calls_out == 0 && o.multi_calls == 0 && o.single_calls == 5 && o.tickets == 1);
  ub_run(0, (const UbItem[3]){{0, 300, 0x8010000000ull, 0}, {2, 300, 0x8020000000ull, 0}, {3, 300, 0x8030000000ull, 0}}, 3, 0, 0, &o);
  assert(o.single_calls == 3 && o.tickets == 3);   // 512-job tickets: 300 + 300 > 512, twice
  setenv("XNATIVE_UPLOAD_BATCH", "1", 1);
  // With it on, those 900 jobs are one call and one ticket.
  ub_run(0, (const UbItem[3]){{0, 300, 0x8010000000ull, 0}, {2, 300, 0x8020000000ull, 0}, {3, 300, 0x8030000000ull, 0}}, 3, 0, 0, &o);
  assert(o.multi_calls == 1 && o.multi_max == 900 && o.tickets == 1);
  env_unpin(pin_hw2); env_unpin(pin);
  printf("PASS test_upload_batch\n");
}
// AS builds / copies as gfx's [dst_va, dst_va + 64 KiB) raw-write span (with rt_only),
// 16 raw-write spans per ticket, and the alias_wait_rw budget split.
// One AS op (kind 0: BUILD_AS, 1: COPY_AS) at dst in flight on HW1, then a scoped upload of tex from [S, S + 4096).
// Returns the HW1 wait of the upload's ticket (out: the AS ticket, the stats).
enum { R10_S = 0, R10_AS_DISJOINT = 1, R10_AS_OVERLAP = 2 };
static const uint64_t R10_SRC = 0x8000700000ull;
static int r10_as_case(uint32_t neg, uint32_t rt_only, int kind, int where, uint64_t *t_as_out, ExecUpStats *st_out) {
  g_rt_only = rt_only;
  UpEnv u; up_env(&u, neg);
  g_rt_only = 0;
  ExecHandle tex = up_tex(u.e);
  const uint64_t dst = where == R10_AS_OVERLAP ? R10_SRC - 0x8000ull : 0x8000a00000ull;   // [dst, +64K) holds S or not
  SimpleStream *s = up_stream(&u);
  memset(s, 0, sizeof *s);
  static ExecBuildAS bas;
  static ExecCopyAS cas;
  if (kind == 0) {
    bas = (ExecBuildAS){.type = EXEC_RT_TYPE_TLAS, .dst_va = dst, .instances_va = 0x8000b20000ull, .instance_count = 1};
    s->ops[0] = (ExecOp){EXEC_OP_BUILD_AS, 0};
    s->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .nbuild_as = 1, .ops = s->ops, .build_as = &bas};
  } else {
    cas = (ExecCopyAS){.dst_va = dst, .src_va = 0x8000c00000ull, .mode = EXEC_RT_COPY_CLONE};
    s->ops[0] = (ExecOp){EXEC_OP_COPY_AS, 0};
    s->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ncopy_as = 1, .ops = s->ops, .copy_as = &cas};
  }
  const uint32_t at = up_nlog(&u);
  assert(execSubmit(u.e, 1, &s->s) != 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; const uint64_t t_as = rb_last_ticket(u.d, at, &hw, NULL);
  assert(hw == 1u && t_as > u.t_hw1);
  uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, R10_SRC, &hw, w);
  assert(hw == 0u);
  if (st_out) execUpStats(u.e, st_out);
  if (t_as_out) *t_as_out = t_as;
  up_done(&u);
  return (int)(w[1] >= t_as ? 2 : w[1] >= u.t_hw1 ? 1 : 0);   // 2: waited on the AS ticket; 0: on no HW1 ticket
}
// Property of the overlapping case (for --neg): the upload waits on the AS ticket writing its source bytes.
static int r10_as_overlap_waits(uint32_t neg, int kind) { return r10_as_case(neg, 1u, kind, R10_AS_OVERLAP, NULL, NULL) == 2; }
// 12 raw label writes in one HW1 ticket, none on [S, S + 4096): one just below S first, three far ones (which would fill a record of 4 spans), then
// one just above S (with 4 spans it joined the one below: a span over S), then 7 more far ones. With EXEC_RW_SLOTS (16) every span stays exact: the
// upload waits on no HW1 ticket.
static int r10_rw_slots_case(void) {
  UpEnv u; up_env(&u, 0);
  ExecHandle tex = up_tex(u.e);
  SimpleStream *s = up_stream(&u);
  memset(s, 0, sizeof *s);
  static ExecLabel lb[12];
  static ExecOp lops[12];
  uint64_t va[12];
  va[0] = R10_SRC - 0x1000ull;
  for (uint32_t k = 1; k < 4u; k++) va[k] = 0x9000000000ull + (uint64_t)k * 0x100000000ull;
  va[4] = R10_SRC + 0x1000ull;
  for (uint32_t k = 5; k < 12u; k++) va[k] = 0x9000000000ull + (uint64_t)k * 0x100000000ull;
  for (uint32_t k = 0; k < 12u; k++) {
    lb[k] = (ExecLabel){.va = va[k], .value = 7, .bytes = 8, .clock = 0};
    lops[k] = (ExecOp){EXEC_OP_LABEL, k};
  }
  s->s = (ExecStream){.version = EXEC_VERSION, .nops = 12, .nlabels = 12, .ops = lops, .labels = lb};
  const uint32_t at = up_nlog(&u);
  assert(execSubmit(u.e, 1, &s->s) != 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; (void)rb_last_ticket(u.d, at, &hw, NULL);
  assert(hw == 1u);
  uint64_t w[EXEC_HW_QUEUES];
  (void)up_put(&u, tex, R10_SRC, &hw, w);
  ExecUpStats st; execUpStats(u.e, &st);
  up_done(&u);
  return hw == 0u && w[1] == 0u && st.scoped == 1 && st.waits_saved == 2;
}
static void test_rw_narrow(void) {
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");
  for (int kind = 0; kind < 2; kind++) {
    uint64_t t_as; ExecUpStats st;
    // rt_only: an AS op at a disjoint dst_va is not waited on (the unrelated HW1 work and the AS ticket are skipped).
    assert(r10_as_case(0, 1u, kind, R10_AS_DISJOINT, &t_as, &st) == 0);
    assert(st.scoped == 1 && st.waits_saved == 2 && st.waited_tickets == 0);
    // rt_only: [dst_va, dst_va + 64K) over the source bytes: waited on exactly.
    assert(r10_as_case(0, 1u, kind, R10_AS_OVERLAP, &t_as, &st) == 2);
    assert(st.scoped == 1 && st.waits_saved == 0);
    // not rt_only (a zero-initialized device): the conservative "anything" span: waited on.
    assert(r10_as_case(0, 0u, kind, R10_AS_DISJOINT, &t_as, &st) == 2);
    assert(st.scoped == 1);
  }
  assert(r10_rw_slots_case());
  // Budget split: an exact physical-page hit (case 0) vs one by an exhausted translation budget (case 4).
  ExecUpStats st;
  assert(up_case_alias_phys(0, 0, &st) && st.alias_wait_rw == 1 && st.alias_wait_rw_budget == 0);
  assert(up_case_alias_phys(0, 4, &st) && st.alias_wait_rw == 1 && st.alias_wait_rw_budget == 1);
  assert(up_case_alias_phys(0, 1, &st) && st.alias_wait_rw == 0 && st.alias_wait_rw_budget == 0 && st.alias_rw_disjoint == 1);
  env_unpin(pin_hw2);
  printf("PASS test_rw_narrow\n");
}
// Whether an upload must wait for earlier writers, with labels as exact points (tk_lbl_va), a translation budget that one too large span does not use
// up, and a scan from the newest that skips tickets on the upload's own queue and tickets the request already covers. The upload: tex from [S, S +
// 4096), MULTI_VA; page(W) is a second guest VA of S's physical page.
static const uint64_t R11_S = 0x8000700000ull, R11_W = 0x8000900800ull, R11_D = 0x8000b00000ull;   // D: own page
enum { R11_MAXW = 80u };
typedef struct { ExecCopy cp[R11_MAXW]; ExecLabel lb[R11_MAXW]; ExecOp op[2u * R11_MAXW]; ExecStream s; } R11Writes;
static R11Writes g_r11[4];
// One ticket on title queue q: nf 8-byte fills at fills[], then nl 8-byte labels at lbls[]. Returns it (and its HW).
static uint64_t r11_writes(UpEnv *u, uint32_t slot, uint32_t q, const uint64_t *fills, uint32_t nf,
                           const uint64_t *lbls, uint32_t nl, uint32_t *hw) {
  assert(slot < 4u && nf <= R11_MAXW && nl <= R11_MAXW);
  R11Writes *w = &g_r11[slot];
  memset(w, 0, sizeof *w);
  uint32_t n = 0;
  for (uint32_t k = 0; k < nf; k++) {
    w->cp[k] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = fills[k], .bytes = 8, .fill = 7};
    w->op[n++] = (ExecOp){EXEC_OP_COPY, k};
  }
  for (uint32_t k = 0; k < nl; k++) {
    w->lb[k] = (ExecLabel){.va = lbls[k], .value = 7, .bytes = 8, .clock = 0};
    w->op[n++] = (ExecOp){EXEC_OP_LABEL, k};
  }
  w->s = (ExecStream){.version = EXEC_VERSION, .nops = n, .ncopies = nf, .nlabels = nl, .ops = w->op,
                      .copies = nf ? w->cp : NULL, .labels = nl ? w->lb : NULL};
  const uint32_t at = up_nlog(u);
  assert(execSubmit(u->e, q, &w->s) != 0);
  assert(wait_log_count_timeout(u->d, at + 1u, 2000));
  return rb_last_ticket(u->d, at, hw, NULL);
}
static void r11_far(uint64_t *va, uint32_t n, uint64_t off) {   // n VAs on distinct pages, far above S / W / D
  for (uint32_t k = 0; k < n; k++) va[k] = 0x9000000000ull + (uint64_t)k * 0x10000000ull + off;
}
static void r11_env(UpEnv *u, uint32_t neg) {
  up_env(u, neg);
  atomic_store(&u->d->range_alias_ret, 2u /* MULTI_VA */);
  atomic_store(&u->d->pg_alias_va[0], R11_W); atomic_store(&u->d->pg_alias_va[1], R11_S);
}
typedef struct { uint32_t hw; uint64_t w[EXEC_HW_QUEUES], ta, tb; ExecUpStats st; } R11Out;
static void r11_upload(UpEnv *u, R11Out *o) {
  ExecHandle tex = up_tex(u->e);
  (void)up_put(u, tex, R11_S, &o->hw, o->w);
  execUpStats(u->e, &o->st);
  up_done(u);
}
// (1) No budget poisoning. hw2 0: an older HW0 ticket whose 17 VA-disjoint fills widen into a span past UP_XLATE_CAP, then a HW1 ticket with one
// disjoint fill (D); a HW0 upload skips both (HW0: FIFO). hw2 1 (the budget fix alone): the HW1 ticket first, then the HW0 one; the HW2 upload scans
// HW0 first (a budget hit: waited); that must not use up the budget for the HW1 ticket.
static void r11_poison_case(int hw2, R11Out *o) {
  memset(o, 0, sizeof *o);
  EnvPin p1 = env_pin("XNATIVE_UP_HW2", hw2 ? "1" : "0"), p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
  UpEnv u; r11_env(&u, 0);
  env_unpin(p2); env_unpin(p1);
  uint64_t far[65]; r11_far(far, 65, 0);
  uint32_t ha, hb;
  if (!hw2) {
    o->ta = r11_writes(&u, 0, 0, far, 65, NULL, 0, &ha);
    o->tb = r11_writes(&u, 1, 1, &R11_D, 1, NULL, 0, &hb);
  } else {
    o->tb = r11_writes(&u, 1, 1, &R11_D, 1, NULL, 0, &hb);
    o->ta = r11_writes(&u, 0, 0, far, 65, NULL, 0, &ha);
  }
  assert(ha == 0u && hb == 1u);
  r11_upload(&u, o);
}
// (2) Two HW1 tickets: A (17 VA-disjoint fills: a budget span), then B (one label). b_hit 0: B's label at D; the HW0
// upload waits on A (a budget hit) and not on B (scanned first, with the whole budget: disjoint). b_hit 1: B's label
// at W + 0x10 (S's physical page): B is an exact hit, scanned first, and A (covered by the wait on B) is skipped
// before any translation: no budget hit at all.
static void r11_cross_case(int b_hit, R11Out *o) {
  memset(o, 0, sizeof *o);
  UpEnv u; r11_env(&u, 0);
  uint64_t far[65]; r11_far(far, 65, 0);
  uint32_t ha, hb;
  o->ta = r11_writes(&u, 0, 1, far, 65, NULL, 0, &ha);
  const uint64_t lb = b_hit ? R11_W + 0x10u : R11_D;
  o->tb = r11_writes(&u, 1, 1, NULL, 0, &lb, 1, &hb);
  assert(ha == 1u && hb == 1u);
  r11_upload(&u, o);
}
// (3)/(4) One HW1 ticket of n scattered labels (distinct pages, far away), label `at` replaced by one on the
// upload's bytes: where 0 none, 1 [S + 0x100] (a VA hit), 2 [W + 0x10] (S's physical page through another VA).
static void r11_labels_case(uint32_t neg, uint32_t n, uint32_t at, int where, R11Out *o) {
  memset(o, 0, sizeof *o);
  UpEnv u; r11_env(&u, neg);
  uint64_t va[R11_MAXW]; r11_far(va, n, 0x40);
  if (where == 1) va[at] = R11_S + 0x100u;
  else if (where == 2) va[at] = R11_W + 0x10u;
  uint32_t h;
  o->ta = r11_writes(&u, 0, 1, NULL, 0, va, n, &h);
  assert(h == 1u);
  r11_upload(&u, o);
}
// Property (for --neg): the upload waits on the HW1 ticket whose label writes its bytes (directly / aliased).
static int r11_label_overlap_waits(uint32_t neg, int where) {
  R11Out o; r11_labels_case(neg, 40, 20, where, &o);
  return o.hw == 0u && o.w[1] >= o.ta;
}
static void test_s1_rw_exact(void) {
  R11Out o;
  // (1) no budget poisoning
  r11_poison_case(0, &o);
  assert(o.hw == 0u && o.w[1] == 0u && o.st.scoped == 1 && o.st.waits_saved >= 1 && o.st.alias_wait_rw_budget == 0);
  r11_poison_case(1, &o);
  assert(o.hw == 2u && o.w[0] >= o.ta && o.w[1] == 0u && o.st.scoped == 1);
  assert(o.st.alias_wait_rw == 1 && o.st.alias_wait_rw_budget == 1 && o.st.alias_rw_disjoint >= 1);
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");
  // (2) an oversized span does not make a newer ticket on its queue a hit
  r11_cross_case(0, &o);
  assert(o.hw == 0u && o.w[1] == o.ta && o.w[1] < o.tb && o.st.scoped == 1);
  assert(o.st.alias_wait_rw == 1 && o.st.alias_wait_rw_budget == 1 && o.st.alias_rw_disjoint == 1);
  r11_cross_case(1, &o);
  assert(o.hw == 0u && o.w[1] == o.tb && o.st.scoped == 1);
  assert(o.st.alias_wait_rw == 1 && o.st.alias_wait_rw_budget == 0 && o.st.alias_rw_disjoint == 0);
  // (3) 40 scattered labels: exact points (no 16-span overflow): a disjoint upload skips them; one on S (VA) or on
  // S's physical page through W is waited on exactly (never by budget).
  r11_labels_case(0, 40, 20, 0, &o);
  assert(o.hw == 0u && o.w[1] == 0u && o.st.scoped == 1 && o.st.alias_wait_rw == 0 && o.st.alias_wait_rw_budget == 0);
  assert(o.st.alias_rw_disjoint == 1 && o.st.waits_saved == 2);
  r11_labels_case(0, 40, 20, 1, &o);
  assert(o.hw == 0u && o.w[1] == o.ta && o.st.scoped == 1 && o.st.alias_wait_rw == 0);
  r11_labels_case(0, 40, 20, 2, &o);
  assert(o.hw == 0u && o.w[1] == o.ta && o.st.scoped == 1 && o.st.alias_wait_rw == 1 && o.st.alias_wait_rw_budget == 0);
  // (4) 70 labels: past EXEC_LBL_SLOTS (64) they fall back to rw_note spans, still exact enough here (6 single-page
  // spans): disjoint skipped; an overlapping one in the table (5) or past it (68) waited on, by VA and by page.
  r11_labels_case(0, 70, 0, 0, &o);
  assert(o.hw == 0u && o.w[1] == 0u && o.st.scoped == 1 && o.st.alias_wait_rw_budget == 0);
  for (int where = 1; where <= 2; where++)
    for (uint32_t at = 5; at <= 68; at += 63) {
      r11_labels_case(0, 70, at, where, &o);
      assert(o.hw == 0u && o.w[1] == o.ta && o.st.scoped == 1 && o.st.alias_wait_rw_budget == 0);
    }
  // Repeated label VAs (deduped) and a label crossing into S's MEM_PAGE from the page below ([S - 4, S + 4): not a
  // single-page point, so an rw_note span): still a VA hit.
  {
    UpEnv u; r11_env(&u, 0);
    uint64_t va[12]; r11_far(va, 10, 0x40);
    va[10] = va[3]; va[11] = R11_S - 4u;
    uint32_t h; o.ta = r11_writes(&u, 0, 1, NULL, 0, va, 12, &h);
    assert(h == 1u);
    r11_upload(&u, &o);
    assert(o.hw == 0u && o.w[1] == o.ta && o.st.alias_wait_rw_budget == 0);
  }
  assert(r11_label_overlap_waits(0, 1) && r11_label_overlap_waits(0, 2));
  env_unpin(pin_hw2);
  printf("PASS test_s1_rw_exact\n");
}
// --neg: gate B ignores label points (EXEC_UP_NEG_LBL): an upload races the label write of its bytes.
static int r86_11_neg_controls(void) {
  int caught = 0;
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");
  if (!r11_label_overlap_waits(EXEC_UP_NEG_LBL, 1)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/2]: label_points_ignored_upload_races_inflight_label_on_its_va\n"); caught++;
  }
  if (!r11_label_overlap_waits(EXEC_UP_NEG_LBL, 2)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/2]: label_points_ignored_upload_races_aliased_label_on_its_page\n"); caught++;
  }
  env_unpin(pin_hw2);
  return caught;
}
// XNATIVE_UP_ROWPUB: a published (row_pub) RO texture's upload. how: 0
// execConvertMaintUpload (CPU-authored), 1 execConvertMaintUploadGpuEnded, 2 execConvertMaintRevive. extra: 0 none,
// 1 ever_written, 2 UAV usage, 3 an in-flight HW1 explicit user (last_used_ticket: gate (a)), 4 an in-flight HW1 raw
// write over the source bytes (gate B). Out: the upload's HW1 wait, that HW1 ticket (t_hw1 or the extra's), stats.
typedef struct { uint64_t w1, t_dep, t_hw1; uint32_t hw; ExecUpStats st; } R10bOut;
static void r10b_case(const char *rowpub, uint32_t neg, int how, int extra, R10bOut *o) {
  memset(o, 0, sizeof *o);
  EnvPin pin_rp = env_pin("XNATIVE_UP_ROWPUB", rowpub);
  UpEnv u; up_env(&u, neg);
  env_unpin(pin_rp);
  ExecHandle tex = up_tex(u.e);
  execMarkRowPublished(u.e, tex);   // a view row of it exists before the upload is put
  o->t_hw1 = o->t_dep = u.t_hw1;
  if (extra == 1) execObject(tex)->ever_written = 1;
  else if (extra == 2) execObject(tex)->usage = 1u | 2u;
  else if (extra == 3 || extra == 4) {
    SimpleStream *s = up_stream(&u);
    if (extra == 3) init_disp_stream(s, u.pipe); else init_label_stream(s, R10_SRC + 0x800ull, 7);
    const uint32_t at = up_nlog(&u);
    assert(execSubmit(u.e, 1, &s->s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 1u && o->t_dep > u.t_hw1);
    if (extra == 3) atomic_store(&execObject(tex)->last_used_ticket, o->t_dep);   // the device bound it in t_dep
  }
  const uint32_t at = up_nlog(&u);
  ExecConvert j = {.texture = tex, .va = R10_SRC, .bytes = 4096};
  if (how == 0) execConvertMaintUpload(u.e, &j, 1);
  else if (how == 1) execConvertMaintUploadGpuEnded(u.e, &j, 1);
  else execConvertMaintRevive(u.e, &j, 1);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint64_t w[EXEC_HW_QUEUES];
  (void)rb_last_ticket(u.d, at, &o->hw, w);
  o->w1 = w[1];
  execUpStats(u.e, &o->st);
  up_done(&u);
}
// Properties (for --neg): a GPU-ended re-upload / a revive of a published texture keeps gate A (the all-HW wait).
static int r10b_kind_keeps_gate_a(uint32_t neg, int how) {
  R10bOut o; r10b_case("1", neg, how, 0, &o);
  return o.hw == 0u && o.w1 >= o.t_hw1 && o.st.vis_row_pub == 1 && o.st.vis_row_pub_contract == 0;
}
// ... and a contract-passed upload still waits on an in-flight raw writer of its source bytes (gate B).
static int r10b_contract_keeps_gate_b(uint32_t neg) {
  R10bOut o; r10b_case("1", neg, 0, 4, &o);
  return o.hw == 0u && o.w1 >= o.t_dep && o.st.vis_row_pub_contract == 1;
}
// Coalescing (P3): a CPU-authored upload (published texture A) and a GPU-ended one (published texture B) put back to
// back. With XNATIVE_UP_ROWPUB=1 A is scoped; B is evaluated on its own (up_group_run) and needs the all-HW wait its
// ticket does not have: it is carried into a ticket of its own that waits on HW1. Property: B waits on HW1.
static int r10b_group_no_piggyback(uint32_t neg) {
  EnvPin pin_rp = env_pin("XNATIVE_UP_ROWPUB", "1");
  UpEnv u; up_env(&u, neg);
  env_unpin(pin_rp);
  ExecHandle a = up_tex(u.e), b = up_tex(u.e);
  execMarkRowPublished(u.e, a); execMarkRowPublished(u.e, b);
  ExecConvert ja = {.texture = a, .va = R10_SRC, .bytes = 4096}, jb = {.texture = b, .va = R10_SRC + 0x100000ull, .bytes = 4096};
  const uint32_t at = up_nlog(&u);
  execGate(u.e, 1);
  execConvertMaintUpload(u.e, &ja, 1);
  execConvertMaintUploadGpuEnded(u.e, &jb, 1);
  execGate(u.e, 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  (void)wait_log_count_timeout(u.d, at + 2u, 500);   // B's own ticket (absent when it piggybacked on A's)
  uint32_t n = up_nlog(&u), hw0, hwb;
  uint64_t w0[EXEC_HW_QUEUES], wb[EXEC_HW_QUEUES];
  (void)rb_last_ticket(u.d, at, &hw0, w0);
  (void)rb_last_ticket(u.d, n - 1u, &hwb, wb);
  ExecUpStats st; execUpStats(u.e, &st);
  const uint64_t t_hw1 = u.t_hw1;
  up_done(&u);
  const int a_scoped = hw0 == 0u && w0[1] == 0u;
  return a_scoped && n == at + 2u && hwb == 0u && wb[1] >= t_hw1 && st.vis_row_pub_contract == 1 && st.vis_row_pub == 1;
}
static void test_rowpub_contract(void) {
  EnvPin pin_b = env_pin("XNATIVE_UPLOAD_BATCH", "1");
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");
  EnvPin pin_vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");   // Test pre-vis_scope gate-A fallback path
  R10bOut o;
  // XNATIVE_UP_ROWPUB=0 (explicit): a published RO texture's upload falls back (all-HW wait).
  r10b_case("0", 0, 0, 0, &o);
  assert(o.hw == 0u && o.w1 >= o.t_hw1 && o.st.fallback_vis == 1 && o.st.vis_row_pub == 1 && o.st.vis_row_pub_contract == 0);
  // Unset / empty = the default 1 (as the explicit =1 below).
  r10b_case("", 0, 0, 0, &o);
  assert(o.hw == 0u && o.w1 == 0u && o.st.scoped == 1 && o.st.vis_row_pub == 0 && o.st.fallback_vis == 0);
  assert(o.st.vis_row_pub_contract == 1 && o.st.row_pub_contract_saved == 1 && o.st.waits_saved == 1);
  // =1, CPU-authored: passes gate A by contract, skips the unrelated HW1 work.
  r10b_case("1", 0, 0, 0, &o);
  assert(o.hw == 0u && o.w1 == 0u && o.st.scoped == 1 && o.st.vis_row_pub == 0 && o.st.fallback_vis == 0);
  assert(o.st.vis_row_pub_contract == 1 && o.st.row_pub_contract_saved == 1 && o.st.waits_saved == 1);
  // ... still waits on an in-flight explicit user (gate a) and an in-flight raw writer of its bytes (gate B).
  r10b_case("1", 0, 0, 3, &o);
  assert(o.hw == 0u && o.w1 >= o.t_dep && o.st.scoped == 1 && o.st.vis_row_pub_contract == 1);
  assert(r10b_contract_keeps_gate_b(0));
  // =1, GPU-ended re-upload / revive: gate A kept.
  assert(r10b_kind_keeps_gate_a(0, 1));
  assert(r10b_kind_keeps_gate_a(0, 2));
  // =1 with ever_written / UAV usage: those gates still fall back.
  r10b_case("1", 0, 0, 1, &o);
  assert(o.w1 >= o.t_hw1 && o.st.vis_ever_written == 1 && o.st.vis_row_pub_contract == 0);
  r10b_case("1", 0, 0, 2, &o);
  assert(o.w1 >= o.t_hw1 && o.st.vis_uav_rt == 1 && o.st.vis_row_pub_contract == 0);
  // Coalesced uploads: a GPU-ended upload never shares a contract-passed upload's wait.
  assert(r10b_group_no_piggyback(0));
  env_unpin(pin_vs); env_unpin(pin_hw2); env_unpin(pin_b);
  printf("PASS test_rowpub_contract\n");
}
// --neg (5): each check taken out must break the property of its case.
static int r86_10_neg_controls(void) {
  EnvPin p2 = env_pin("XNATIVE_UPLOAD_BATCH", "1");
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");
  EnvPin pin_vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");
  int caught = 0;
  if (!r10_as_overlap_waits(EXEC_UP_NEG_SRC, 0) && !r10_as_overlap_waits(EXEC_UP_NEG_SRC, 1)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/5]: gate_B_removed_upload_races_narrowed_as_writer\n"); caught++;
  }
  if (!r10b_kind_keeps_gate_a(EXEC_UP_NEG_ROWPUB_KIND, 1)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/5]: rowpub_kind_removed_gpu_ended_upload_skips_hw1\n"); caught++;
  }
  if (!r10b_kind_keeps_gate_a(EXEC_UP_NEG_ROWPUB_KIND, 2)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/5]: rowpub_kind_removed_revive_upload_skips_hw1\n"); caught++;
  }
  if (!r10b_contract_keeps_gate_b(EXEC_UP_NEG_SRC)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[4/5]: gate_B_removed_contract_upload_races_raw_writer\n"); caught++;
  }
  if (!r10b_group_no_piggyback(EXEC_UP_NEG_ROWPUB_KIND)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[5/5]: rowpub_kind_removed_gpu_ended_upload_piggybacks\n"); caught++;
  }
  env_unpin(pin_vs); env_unpin(pin_hw2); env_unpin(p2);
  return caught;
}
static int r85_10_neg_controls(void);
static int r85_12a_neg_controls(void);
static int r86_49_neg_controls(void);
// --neg: each removed check must break its scenario's property.
static int r85_7_neg_controls(void) {
  EnvPin p2 = env_pin("XNATIVE_UPLOAD_BATCH", "1");
  EnvPin pin_hw2 = env_pin("XNATIVE_UP_HW2", "0");   // These pin the HW0 upload path
  EnvPin pin_vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");
  int caught = 0;
  if (!up_case_vis(EXEC_UP_NEG_VIS, 0) && !up_case_vis(EXEC_UP_NEG_VIS, 1)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/5]: gate_A_removed_published_upload_skips_hw1\n"); caught++;
  }
  if (!up_case_src(EXEC_UP_NEG_SRC, 0)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/5]: gate_B_removed_upload_races_inflight_raw_writer\n"); caught++;
  }
  if (!up_case_alias(EXEC_UP_NEG_ALIAS, 1u | 4u)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/5]: alias_check_removed_outside_mem_upload_skips_hw1\n"); caught++;
  }
  if (!ub_case_cap(EXEC_UP_NEG_CAP)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[4/5]: cap_removed_call_exceeds_2048_jobs\n"); caught++;
  }
  if (!ub_case_hazard(EXEC_UP_NEG_HAZARD)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[5/5]: hazard_split_removed_view_and_storage_share_a_call\n"); caught++;
  }
  // Without the check of physical pages for a MULTI_VA upload: a raw write, writeback or AS build that reaches the source's physical page through
  // another guest VA races the upload.
  if (!up_case_alias_phys(EXEC_UP_NEG_ALIAS_PHYS, 0, NULL)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/3]: phys_check_removed_upload_races_aliased_raw_writer\n"); caught++;
  }
  if (!up_case_alias_phys(EXEC_UP_NEG_ALIAS_PHYS, 2, NULL)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/3]: phys_check_removed_upload_races_aliased_writeback\n"); caught++;
  }
  if (!up_case_alias_phys(EXEC_UP_NEG_ALIAS_PHYS, 4, NULL)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/3]: phys_check_removed_upload_races_untranslatable_writer\n"); caught++;
  }
  env_unpin(pin_vs); env_unpin(pin_hw2); env_unpin(p2);
  return caught;
}

static int r86_2_neg_controls(void);
static int r86_6_neg_controls(void);
static int r16a3_waits_on_hw1_reader(uint32_t neg);
static int r86_19c_neg_controls(void);
static int r86_19d_neg_controls(void);
static int r86_19e1_neg_controls(void);
static int r86_63_neg_controls(void);
static int w22d_neg_controls(void);
static int w23_neg_controls(void);
static int w27_neg_controls(void);
static int w28_neg_controls(void);
static int run_neg_control(void) {
  // Returns 1 only if the case itself passes and all planted faults are caught; 2 on a failure of the case or a fault that is not caught.
  int caught = 0;

  // Step 0: execGate(e, 1) with execQueued() really holds one queued item.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s;
    init_disp_stream(&s, pipe);
    execGate(e, 1);
    if (execSubmit(e, 0, &s.s) != 1) { execDestroy(e); return 2; }
    execDrain(e);
    QueuedRec rec;
    memset(&rec, 0, sizeof rec);
    rec.e = e;
    execQueued(e, record_queued_cb, &rec);
    execDestroy(e);
    if (rec.count != 1 || rec.items[0].kind != EXEC_Q_SUBMIT) {
      fprintf(stderr, "INTERNAL_NEG_ERROR: gated precondition failed (queued=%u want 1)\n", rec.count);
      return 2;
    }
  }

  // Fault 1: without execGate(1) the work drains and nothing is queued.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s;
    init_disp_stream(&s, pipe);
    execSubmit(e, 0, &s.s);
    execDrain(e);
    QueuedRec rec;
    memset(&rec, 0, sizeof rec);
    rec.e = e;
    execQueued(e, record_queued_cb, &rec);
    execDestroy(e);
    if (rec.count == 0) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT[1/5]: ungated_drained_items (queued=0 vs gated=1)\n");
      caught++;
    }
  }

  // Fault 2: an unknown flag bit on execPresentPlanesEx must fault and refuse the stream.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle t0 = make_tex(e);
    d.expect_fault = 1;
    execPresentPlanesEx(e, 0, t0, 0, 1, 1u << 7);
    execDrain(e);
    ExecFaultCounts fc = execFaultCounts(e);
    int ok = execIsDead(e) == 0 && fc.refused_stream == 1 && fc.device_lost == 0 &&
             strstr(d.fault_msg, "refused-stream") != NULL && strstr(d.fault_msg, "unknown flags") != NULL;
    execDestroy(e);
    if (ok) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT[2/5]: present2_unknown_flags_refused\n");
      caught++;
    }
  }

  // Fault 3: a dead pipeline handle must fault as a dead handle.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    execRelease(e, pipe, 0);
    execFinish(e);
    wait_active_finish_idle(&d);
    SimpleStream s;
    init_disp_stream(&s, pipe);
    d.expect_fault = 1;
    execSubmit(e, 0, &s.s);
    execDrain(e);
    ExecFaultCounts fc = execFaultCounts(e);
    int ok = execIsDead(e) == 0 && fc.dead_handle == 1 && fc.device_lost == 0 &&
             strstr(d.fault_msg, "dead-handle") != NULL;
    wait_active_finish_idle(&d);
    execDestroy(e);
    if (ok) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT[3/5]: dead_pipeline_submit_refused\n");
      caught++;
    }
  }

  // Fault 4: with execSetMapConvertTap(e, NULL, NULL) the tap must not be called although .mapped conversion jobs run (with the tap on, it is).
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle tex = make_tex(e);
    d.mapped_job_tex = tex;
    MapTapSync sync;
    pthread_mutex_init(&sync.mu, NULL);
    pthread_cond_init(&sync.cv, NULL);
    MapTapRec tap;
    memset(&tap, 0, sizeof tap);
    tap.e = e;
    tap.sync = &sync;
    ExecMap m = {.va = 0x8000050000ull, .first_page = 0, .pages = 1};
    uint32_t pg = 0;
    execSetMapConvertTap(e, map_tap_cb, &tap);
    int rc_arm = execMapSync(e, &m, 1, &pg, 1);
    pthread_mutex_lock(&sync.mu);
    uint32_t calls_arm = tap.calls;
    pthread_mutex_unlock(&sync.mu);
    int ok_arm = rc_arm == 1 && calls_arm == 1 && d.mapped_jobs_emitted == 1;
    execSetMapConvertTap(e, NULL, NULL);
    int rc_dis = execMapSync(e, &m, 1, &pg, 1);
    pthread_mutex_lock(&sync.mu);
    uint32_t calls_dis = tap.calls;
    pthread_mutex_unlock(&sync.mu);
    int ok_disarm = rc_dis == 1 && calls_dis == 1 && d.mapped_jobs_emitted == 2;
    pthread_mutex_destroy(&sync.mu);
    pthread_cond_destroy(&sync.cv);
    wait_active_finish_idle(&d);
    execDestroy(e);
    if (!ok_arm) {
      fprintf(stderr, "INTERNAL_NEG_ERROR: armed map_convert_tap precondition failed\n");
      return 2;
    }
    if (ok_disarm) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT[4/5]: disarmed_map_convert_tap_suppressed\n");
      caught++;
    }
  }

  // Fault 5: a queue that doesn't wait, and a WAIT the CPU has satisfied, make no queue_barrier; a GPU WAIT_LABEL on queue 1 does.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    const uint64_t va = 0x8000060000ull;
    SimpleStream s_init, s_sig, s_q1, s_q2;
    init_disp_stream(&s_init, pipe);
    init_label_stream(&s_sig, va, 77);
    init_disp_stream(&s_q1, pipe);
    init_disp_stream(&s_q2, pipe);
    uint64_t fcell = 0;
    ExecFence *f = execFence(e, &fcell);
    execFenceSet(f, 3);
    int ok_sub = execSubmit(e, 0, &s_init.s) != 0;
    execWaitLabel(e, 1, va, 8, 77);
    ok_sub &= execSubmit(e, 1, &s_q1.s) != 0;
    execWait(e, 2, f, 3); // CPU-already-satisfied: must not fire queue_barrier
    ok_sub &= execSubmit(e, 2, &s_q2.s) != 0;
    ok_sub &= execSubmit(e, 0, &s_sig.s) != 0;
    execDrain(e);
    int ok_pre = ok_sub && d.queue_barrier_before_ops_q[1] == 1;
    int ok_neg = d.queue_barrier_before_ops_q[2] == 0 && d.queue_barrier_before_ops_q[0] == 0 && d.queue_barrier_calls == 1;
    wait_active_finish_idle(&d);
    execDestroy(e);
    if (!ok_pre) {
      fprintf(stderr, "INTERNAL_NEG_ERROR: WAIT_LABEL queue_barrier precondition failed\n");
      return 2;
    }
    if (ok_neg) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT[5/5]: cpu_satisfied_wait_and_nonwait_queue_no_spurious_barrier\n");
      caught++;
    }
  }

  // The scoped-upload gates and the coalescing cap / hazard split (5 more).
  caught += r85_7_neg_controls();
  // Lever R (tk_texw) check and stamp (2 more).
  caught += r85_10_neg_controls();
  // An HW2 upload that depends on the open batch, and writers of its bytes in flight (2 more).
  caught += r85_12a_neg_controls();
  // The title-queue map edges (narrowed edit ticket committed alone, live edits' conv_vas / tk_rw waits) (3 more).
  caught += r86_2_neg_controls();
  // Tickets that share a slot (1 more).
  caught += r86_6_neg_controls();
  // In-flight writers over an AS span, the kinds of upload for a published row (GPU-ended, revive, coalesced) and in-flight writers there (5 more).
  caught += r86_10_neg_controls();
  // Gate B without the exact label points (direct VA and aliased physical page) (2 more).
  caught += r86_11_neg_controls();

  // A map-jobs ticket that drops its HW1 waits overwrites a twin that an in-flight HW1 ticket reads (1 more).
  if (!r16a3_waits_on_hw1_reader(EXEC_UP_NEG_MAP_JOIN_DROP)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT: r86_16a3_map_jobs_dropped_hw1_reader_wait\n");
    caught++;
  }
  // The wait of map jobs on a visible twin leaves out an in-flight HW1 bindless reader or UAV writer (2 more).
  caught += r86_19c_neg_controls();
  // A MAPS live unmap narrowed without provenance / without its accessor joins (3 more).
  caught += r86_19d_neg_controls();
  // The epoch hold stamping early / ignoring fence-held items / skipping its conflict flush (3 more).
  caught += r86_19e1_neg_controls();
  // A below-floor HW2 group member joining without its own wait check (1 more).
  caught += r86_49_neg_controls();
  // The producer wait (before the commit, one maximum for all queues, failed, dynamic writer), the texw2 stamp, eager slots (6 more).
  caught += r86_63_neg_controls();
  // Who is late when hw0 is empty: (a) without submit_ns late encoding counts as the guest being late; (b) an unlimited (gpu_start - commit) gives
  // metal_sched > total_gap.
  {
    const uint64_t MS = 1000000ull;
    // Positive precondition: pure encode-late (prev=10, sub=8, enc=8.5, com=13, gs=13.1) -> guest=0, enc=3.0, sched=0.1.
    const ExecStarveAttr pos = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 13 * MS, 13100000ull, 0ull);
    const int ok_pos = (pos.guest_late_ns == 0ull && pos.queue_wait_ns == 0ull &&
                        pos.encode_late_ns == 3 * MS && pos.metal_sched_ns == 100000ull &&
                        pos.cpu_starve_ns == 3 * MS && pos.total_gap_ns == 3100000ull);
    // Mutant 1 (only the commit is known: submit_ns = enc_start_ns = commit_ns): misattributes 3.0ms to guest_late.
    const ExecStarveAttr mut_no_sub = execStarveAttributeEx(10 * MS, 13 * MS, 13 * MS, 13 * MS, 13100000ull, 0ull);
    // Mutant 2 (committed on time: prev=10, sub=7, enc=8, com=9, gs=12): exact gives sched=2ms==total_gap,
    // whereas naive (gpu_start - commit) = 3ms > 2ms total_gap.
    const ExecStarveAttr on_time = execStarveAttributeEx(10 * MS, 7 * MS, 8 * MS, 9 * MS, 12 * MS, 0ull);
    const uint64_t naive_sched = 12 * MS - 9 * MS;
    if (!ok_pos) {
      fprintf(stderr, "INTERNAL_NEG_ERROR: starve attribution positive precondition failed\n");
      return 2;
    }
    if (mut_no_sub.guest_late_ns == 3 * MS && mut_no_sub.encode_late_ns == 0ull &&
        on_time.metal_sched_ns == 2 * MS && naive_sched > on_time.total_gap_ns) {
      fprintf(stderr, "NEG_CONTROL_CAUGHT: w19b_starve_attr_missing_submit_and_unclamped_sched\n");
      caught++;
    }
  }

  // The first title-queue edit ticket, joined by the ops of an EXEC_ORDER_TOTAL stream, drops their HW1 wait (1 more).
  caught += w22d_neg_controls();

  // Min_maint without the unsorted flag (2), a stale UpScopePrep (gen / root: 2), bridged map spans (1).
  caught += w23_neg_controls();

  // An upload boost without its epoch bound, the hold without its flush at a conflict, C over overlapping and mapped requests (4 more).
  caught += w27_neg_controls();

  // A per-texture upload count that misses a decrement, a missed unblock, a kept range that misses new jobs.
  caught += w28_neg_controls();

  if (caught == 58) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT: all 58/58 behavioral negative controls passed\n");
    return 1;
  }
  fprintf(stderr, "INTERNAL_NEG_ERROR: only %d/58 negative controls caught\n", caught);
  return 2;
}

static void test_g05_queue_barrier_on_wait_and_wait_label(void) {
  // WAIT_LABEL triggers queue_barrier on the waiting queue (both batched and EXEC_TIMES unbatched)
  // with zero spurious queue_barriers on non-waiting queues; GPU WAIT triggers queue_barrier
  // while CPU-satisfied WAIT does not.
  MockDev d;
  Exec *e = make_exec(&d, 1, 0);
  ExecHandle pipe = make_compute_pipe(e);
  const uint64_t label_va = 0x8000008000ull;

  SimpleStream s_init, s_sig, s_after_wl, s_after_wl_timed, s_nonwait;
  init_disp_stream(&s_init, pipe);
  init_label_stream(&s_sig, label_va, 42);
  init_disp_stream(&s_after_wl, pipe);
  init_disp_stream(&s_after_wl_timed, pipe);
  s_after_wl_timed.s.flags |= EXEC_TIMES;
  init_disp_stream(&s_nonwait, pipe);

  assert(execSubmit(e, 0, &s_init.s) != 0);
  execDrain(e);
  assert(d.queue_barrier_calls == 0);

  // Queue 1 waits on label_va == 42 signaled by queue 0; queue 2 runs without waiting.
  execWaitLabel(e, 1, label_va, 8, 42);
  assert(execSubmit(e, 1, &s_after_wl.s) != 0);
  assert(execSubmit(e, 2, &s_nonwait.s) != 0);
  assert(execSubmit(e, 0, &s_sig.s) != 0);
  execDrain(e);
  assert(d.queue_barrier_calls == 1);
  assert(d.queue_barrier_before_ops_q[1] == 1);
  assert(d.queue_barrier_before_ops_q[0] == 0 && d.queue_barrier_before_ops_q[2] == 0);

  // Unbatched (EXEC_TIMES) WAIT_LABEL continuation also consumes queue_barrier before m_ops.
  SimpleStream s_sig2;
  init_label_stream(&s_sig2, label_va, 99);
  execWaitLabel(e, 1, label_va, 8, 99);
  assert(execSubmit(e, 1, &s_after_wl_timed.s) != 0);
  assert(execSubmit(e, 0, &s_sig2.s) != 0);
  execDrain(e);
  assert(d.queue_barrier_calls == 2);
  assert(d.queue_barrier_before_ops_q[1] == 2);

  // Cross-queue GPU fence WAIT (!cpu_sat) fires queue_barrier on waiting queue 2.
  uint64_t fcell = 0;
  ExecFence *f = execFence(e, &fcell);
  assert(f != NULL);
  SimpleStream s_q0, s_q2;
  init_disp_stream(&s_q0, pipe);
  init_disp_stream(&s_q2, pipe);
  assert(execSubmit(e, 0, &s_q0.s) != 0);
  execSignal(e, 0, f, 1);
  execWait(e, 2, f, 1);
  assert(execSubmit(e, 2, &s_q2.s) != 0);
  execDrain(e);
  assert(d.queue_barrier_calls == 3);
  assert(d.queue_barrier_before_ops_q[2] == 1);

  // CPU-already-satisfied WAIT (cpu_sat) does not fire a redundant queue_barrier.
  execFenceSet(f, 5);
  execWait(e, 2, f, 5);
  SimpleStream s_q2_cpu;
  init_disp_stream(&s_q2_cpu, pipe);
  assert(execSubmit(e, 2, &s_q2_cpu.s) != 0);
  execDrain(e);
  assert(d.queue_barrier_calls == 3);
  assert(d.queue_barrier_before_ops_q[2] == 1);
  assert(d.fault_msg[0] == 0);

  wait_active_finish_idle(&d);
  execDestroy(e);
  printf("PASS test_g05_queue_barrier_on_wait_and_wait_label\n");
}

// 30. execCpuNs(), batches joined under EXEC_TIMES with execSetTimedCanOpt(), and the life of execSetPassProf() / execTakePassProf() /
// execFreePassProf().
static void test_p1_prep_cpu_ns_can_opt_and_pass_prof(void) {
  assert(execCpuNs(NULL) == 0ull);
  MockDev d;
  Exec *e = make_exec(&d, 3, 0);
  ExecHandle pipe = make_compute_pipe(e);

  // 30a. PASS_PROF mode clamping, generation monotonicity, & detach/finish/free lifecycle.
  execSetPassProf(e, -1);
  uint64_t g1 = atomic_load(&d.pass_prof_gen);
  assert(atomic_load(&d.pass_prof_mode) == EXEC_PASS_PROF_OFF && g1 > 0u);
  execSetPassProf(e, 99);
  uint64_t g2 = atomic_load(&d.pass_prof_gen);
  assert(atomic_load(&d.pass_prof_mode) == EXEC_PASS_PROF_OFF && g2 > g1);
  ExecPassProfSnapshot snap;
  assert(execTakePassProf(e, &snap) == 0);
  uint64_t g3 = atomic_load(&d.pass_prof_gen);
  assert(g3 > g2 && atomic_load(&d.finish_pass_prof_calls) == 0u);
  execSetPassProf(e, EXEC_PASS_PROF_PIPE);
  uint64_t g4 = atomic_load(&d.pass_prof_gen);
  assert(atomic_load(&d.pass_prof_mode) == EXEC_PASS_PROF_PIPE && g4 > g3);
  assert(execTakePassProf(e, &snap) == 1);
  uint64_t g5 = atomic_load(&d.pass_prof_gen);
  assert(g5 > g4 && snap.mode == EXEC_PASS_PROF_PIPE && snap.nbuckets == 1u && snap.nseg_list == 1u);
  assert(atomic_load(&d.pass_prof_mode) == EXEC_PASS_PROF_OFF);
  assert(atomic_load(&d.finish_pass_prof_calls) == 1u);
  execFreePassProf(&snap);
  assert(snap.buckets == NULL && snap.seg_list == NULL && snap.nbuckets == 0u);

  // 30b. Negative control: timed_can_opt=0 (default) flushes EXEC_TIMES per submission (4 commits).
  SimpleStream st[4];
  for (int k = 0; k < 4; k++) { init_disp_stream(&st[k], pipe); st[k].s.flags |= EXEC_TIMES; }
  uint64_t c0 = d.total_commits;
  execBatchBegin(e);
  for (int k = 0; k < 4; k++) assert(execSubmit(e, 0, &st[k].s) != 0);
  execBatchEnd(e);
  execDrain(e);
  assert(d.total_commits - c0 == 4u);

  // 30c. timed_can_opt=1 joins 4 small EXEC_TIMES submissions into one TicketBatch commit, and flushes before the 512 timestamp slots are used up
  // (many small streams, and two of 300 clear+dispatch pairs that would need 2,400 Metal slots).
  execSetTimedCanOpt(e, 1);
  assert(atomic_load(&d.timed_can_opt_flag) == 1);
  uint64_t c1 = d.total_commits;
  execBatchBegin(e);
  for (int k = 0; k < 4; k++) assert(execSubmit(e, 0, &st[k].s) != 0);
  execBatchEnd(e);
  execDrain(e);
  assert(d.total_commits - c1 == 1u);

  SimpleStream many[70];
  for (int k = 0; k < 70; k++) { init_disp_stream(&many[k], pipe); many[k].s.flags |= EXEC_TIMES; }
  uint64_t c2 = d.total_commits;
  execBatchBegin(e);
  for (int k = 0; k < 70; k++) assert(execSubmit(e, 0, &many[k].s) != 0);
  execBatchEnd(e);
  execDrain(e);
  assert(d.total_commits - c2 >= 2u && d.total_commits - c2 < 70u);

  // Two 300-pair alternating texture-clear + dispatch EXEC_TIMES submissions (1 planned
  // work encoder each, 600 ops each) must not coalesce into 1 ticket (>2,048 ordinary slots).
  ExecHandle ctex = make_tex(e);
  enum { kAltPairs = 300 };
  ExecOp alt_ops[2][kAltPairs * 2];
  ExecClear alt_clears[2][kAltPairs];
  ExecDispatch alt_disps[2][kAltPairs];
  ExecBind alt_bind = {0};
  ExecStream alt_s[2];
  for (int sidx = 0; sidx < 2; sidx++) {
    memset(&alt_s[sidx], 0, sizeof alt_s[sidx]);
    memset(alt_clears[sidx], 0, sizeof alt_clears[sidx]);
    memset(alt_disps[sidx], 0, sizeof alt_disps[sidx]);
    for (int p = 0; p < kAltPairs; p++) {
      alt_clears[sidx][p].texture = ctex;
      alt_disps[sidx][p].pipeline = pipe;
      alt_disps[sidx][p].bind = 0;
      alt_disps[sidx][p].count[0] = 1;
      alt_disps[sidx][p].count[1] = 1;
      alt_disps[sidx][p].count[2] = 1;
      alt_ops[sidx][2 * p]     = (ExecOp){.op = EXEC_OP_CLEAR,    .at = (uint32_t)p};
      alt_ops[sidx][2 * p + 1] = (ExecOp){.op = EXEC_OP_DISPATCH, .at = (uint32_t)p};
    }
    alt_s[sidx].version = EXEC_VERSION;
    alt_s[sidx].flags = EXEC_TIMES;
    alt_s[sidx].ops = alt_ops[sidx];
    alt_s[sidx].nops = kAltPairs * 2;
    alt_s[sidx].clears = alt_clears[sidx];
    alt_s[sidx].nclears = kAltPairs;
    alt_s[sidx].dispatches = alt_disps[sidx];
    alt_s[sidx].ndispatches = kAltPairs;
    alt_s[sidx].binds = &alt_bind;
    alt_s[sidx].nbinds = 1;
  }
  uint64_t c3 = d.total_commits;
  execBatchBegin(e);
  assert(execSubmit(e, 0, &alt_s[0]) != 0);
  assert(execSubmit(e, 0, &alt_s[1]) != 0);
  execBatchEnd(e);
  execDrain(e);
  assert(d.total_commits - c3 == 2u);

  // 40 same-queue timed submissions each containing 1 clear + 1 dispatch + 24 clock
  // labels (each stream budgets 8 + 4 + 24*4 = 108 slots -> max 4 streams/ticket -> >=10 commits).
  enum { kLblSubs = 40, kClockLbls = 24 };
  ExecOp lbl_ops[kLblSubs][2 + kClockLbls];
  ExecClear lbl_clears[kLblSubs];
  ExecDispatch lbl_disps[kLblSubs];
  ExecLabel lbl_arr[kLblSubs][kClockLbls];
  ExecStream lbl_s[kLblSubs];
  for (int si = 0; si < kLblSubs; si++) {
    memset(&lbl_s[si], 0, sizeof lbl_s[si]);
    memset(&lbl_clears[si], 0, sizeof lbl_clears[si]);
    memset(&lbl_disps[si], 0, sizeof lbl_disps[si]);
    memset(lbl_arr[si], 0, sizeof lbl_arr[si]);
    lbl_clears[si].texture = ctex;
    lbl_disps[si].pipeline = pipe;
    lbl_disps[si].bind = 0;
    lbl_disps[si].count[0] = lbl_disps[si].count[1] = lbl_disps[si].count[2] = 1;
    lbl_ops[si][0] = (ExecOp){.op = EXEC_OP_CLEAR, .at = 0};
    lbl_ops[si][1] = (ExecOp){.op = EXEC_OP_DISPATCH, .at = 0};
    for (int li = 0; li < kClockLbls; li++) {
      lbl_arr[si][li] = (ExecLabel){.va = 0x8000010000ull + (uint64_t)li * 8ull, .bytes = 8, .clock = 1};
      lbl_ops[si][2 + li] = (ExecOp){.op = EXEC_OP_LABEL, .at = (uint32_t)li};
    }
    lbl_s[si].version = EXEC_VERSION;
    lbl_s[si].flags = EXEC_TIMES;
    lbl_s[si].ops = lbl_ops[si];
    lbl_s[si].nops = 2 + kClockLbls;
    lbl_s[si].clears = &lbl_clears[si];
    lbl_s[si].nclears = 1;
    lbl_s[si].dispatches = &lbl_disps[si];
    lbl_s[si].ndispatches = 1;
    lbl_s[si].labels = lbl_arr[si];
    lbl_s[si].nlabels = kClockLbls;
    lbl_s[si].binds = &alt_bind;
    lbl_s[si].nbinds = 1;
  }
  uint64_t c4 = d.total_commits;
  execBatchBegin(e);
  for (int si = 0; si < kLblSubs; si++) assert(execSubmit(e, 0, &lbl_s[si]) != 0);
  execBatchEnd(e);
  execDrain(e);
  assert(d.total_commits - c4 >= 10u && d.total_commits - c4 < kLblSubs);

  execSetTimedCanOpt(e, 0);
  assert(atomic_load(&d.timed_can_opt_flag) == 0);

  // 30d. XC: execCpuNs() measures real Mach THREAD_BASIC_INFO worker CPU time (> 0 across work).
  uint64_t cpu_before = execCpuNs(e);
  SimpleStream work_s;
  init_disp_stream(&work_s, pipe);
  for (int k = 0; k < 400; k++) assert(execSubmit(e, 0, &work_s.s) != 0);
  execDrain(e);
  uint64_t cpu_after = execCpuNs(e);
  assert(cpu_after > cpu_before);
  assert(d.fault_msg[0] == 0);

  wait_active_finish_idle(&d);
  execDestroy(e);
  printf("PASS test_p1_prep_cpu_ns_can_opt_and_pass_prof (cpu_delta_us=%.1f)\n",
         (double)(cpu_after - cpu_before) / 1e3);
}

typedef struct {
  _Atomic int calls;
  _Atomic int last_err;
} NotifyExRec;

static void notify_ex_cb(void *ctx, int err) {
  NotifyExRec *r = (NotifyExRec *)ctx;
  atomic_store_explicit(&r->last_err, err, memory_order_release);
  atomic_fetch_add_explicit(&r->calls, 1, memory_order_acq_rel);
}

static void test_d11_scoped_faults_and_failed_producer(void) {
  // (a) An invalid stream or an unreserved VA raises a scoped execFault even with EXEC_CHECK_FATAL == 0. (b) A dead handle on Q0, then SIGNAL(f0,1):
  // f0 fails (NotifyEx wakes with err=1, never as a success), Q1's WAIT(f0,1) -> SUBMIT -> SIGNAL(f1,1) invalidates the SUBMIT (dep_invalidated++)
  // and fails f1, Q2 goes on (f2==1), and Q0's next SIGNAL(f0,2) brings f0 back with err==0. (c) A failed stream with an EXEC_OP_LABEL wakes the
  // WAIT_LABEL on Q1 with a failure. (d) execQueueFailProducer(e, 0) keeps Q0's earlier signal and fails the next one. (e) A lost device sets
  // execIsDead(e)!=0, wakes waiters with err=1 and refuses further submits.
  MockDev d;
  Exec *e = make_exec_flags(&d, 1, 0, 0u /* EXEC_CHECK_FATAL == 0 */);
  d.expect_fault = 1;
  ExecHandle good_pipe = make_compute_pipe(e);
  ExecHandle dead_pipe = make_compute_pipe(e);
  execRelease(e, dead_pipe, 0);
  execFinish(e);
  wait_active_finish_idle(&d);

  // (a) flags == 0: a bad stream version (execCheckAll) and an unreserved label VA in range (addresses()).
  SimpleStream s_good, s_badver, s_badva, s_dead;
  init_disp_stream(&s_good, good_pipe);
  init_disp_stream(&s_badver, good_pipe);
  s_badver.s.version = 9999u;
  assert(execSubmit(e, 0, &s_badver.s) != 0);
  // MOCK_UNRESERVED_VA is inside [MEM_LO, MEM_HI) so execCheckAll PASSES and addresses must catch it.
  init_label_stream(&s_badva, MOCK_UNRESERVED_VA, 1);
  {
    ExecRefusal chk_bad[4]; int chk_dead = 0;
    assert(execCheckAll(&s_badva.s, chk_bad, 4, 1, &chk_dead) == 0);
  }
  assert(execSubmit(e, 0, &s_badva.s) != 0);
  execDrain(e);
  ExecFaultCounts fc = execFaultCounts(e);
  assert(execIsDead(e) == 0);
  assert(fc.refused_stream == 2 && fc.total == 2 && fc.device_lost == 0);

  // execQueueReset clears Q0's failure so that (b) starts clean (a SIGNAL alone does not clear producer_failed).
  uint64_t c_clr = 0;
  ExecFence *f_clr = execFence(e, &c_clr);
  execSignal(e, 0, f_clr, 1);
  execQueueReset(e, 0);
  execDrain(e);
  assert(c_clr == 0 && execFenceFailed(f_clr, 1) == 1);

  // (b) Scoped dead-handle + cross-queue fence failure propagation + recovery epoch.
  uint64_t c0 = 0, c1 = 0, c2 = 0;
  ExecFence *f0 = execFence(e, &c0);
  ExecFence *f1 = execFence(e, &c1);
  ExecFence *f2 = execFence(e, &c2);
  NotifyExRec r0 = {0}, r1 = {0}, r2 = {0}, r0_next = {0};
  _Atomic int legacy_f0_hit = 0;
  execFenceNotifyEx(f0, 1, notify_ex_cb, &r0);
  execFenceNotify(f0, 1, fence_note_cb, &legacy_f0_hit);
  execFenceNotifyEx(f1, 1, notify_ex_cb, &r1);
  execFenceNotifyEx(f2, 1, notify_ex_cb, &r2);

  init_disp_stream(&s_dead, dead_pipe);
  uint32_t commits_before = d.total_commits;
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s_dead.s) != 0);
  execSignal(e, 0, f0, 1);
  execWait(e, 1, f0, 1);
  assert(execSubmit(e, 1, &s_good.s) != 0); // dependent on Q0: must be invalidated.
  execSignal(e, 1, f1, 1);
  assert(execSubmit(e, 2, &s_good.s) != 0); // independent Q2: must execute.
  execSignal(e, 2, f2, 1);
  execBatchEnd(e);
  execDrain(e);

  fc = execFaultCounts(e);
  assert(execIsDead(e) == 0);
  assert(fc.dead_handle == 1 && fc.device_lost == 0 && fc.dep_invalidated == 1);
  assert(c0 == 0 && c1 == 0 && c2 == 1);
  assert(atomic_load(&legacy_f0_hit) == 0); // the callback without an error argument must not be called on an error
  assert(atomic_load(&r0.calls) == 1 && atomic_load(&r0.last_err) == 1);
  assert(atomic_load(&r1.calls) == 1 && atomic_load(&r1.last_err) == 1);
  assert(atomic_load(&r2.calls) == 1 && atomic_load(&r2.last_err) == 0);
  assert(execFenceFailed(f0, 1) == 1 && execFenceFailed(f1, 1) == 1 && execFenceFailed(f2, 1) == 0);
  assert(d.total_commits - commits_before == 1); // Only Q2 ran; Q0 dead & Q1 dependent skipped.

  // The next good epoch on Q0 completes value 2 with err == 0, while the failure for value 1 can still be seen through execFenceHasFailure()
  // (GetCompletedValue() == UINT64_MAX) until the CPU calls execFenceSet(). execFenceNotify(f0, 1), which has no error argument, is called once the
  // cell reaches 2 >= 1; r0 was already called once with err=1 and must not be called again.
  assert(execSubmit(e, 0, &s_good.s) != 0);
  execSignal(e, 0, f0, 2);
  execFenceNotifyEx(f0, 2, notify_ex_cb, &r0_next);
  execDrain(e);
  assert(c0 == 2 && execFenceFailed(f0, 2) == 0 && execFenceFailed(f0, 1) == 1 && execFenceHasFailure(f0) == 1);
  assert(atomic_load(&r0.calls) == 1 && atomic_load(&r0.last_err) == 1);
  assert(atomic_load(&legacy_f0_hit) == 1);
  assert(atomic_load(&r0_next.calls) == 1 && atomic_load(&r0_next.last_err) == 0);
  execFenceSet(f0, 2);
  assert(execFenceHasFailure(f0) == 0);

  // (c) Failed producer containing EXEC_OP_LABEL unblocks Q1's WAIT_LABEL with failure & invalidates Q1.
  uint64_t lva = 0x8000090000ull;
  uint64_t c_lbl = 0;
  ExecFence *f_lbl = execFence(e, &c_lbl);
  NotifyExRec r_lbl = {0};
  execFenceNotifyEx(f_lbl, 1, notify_ex_cb, &r_lbl);
  ExecOp bad_lbl_ops[2] = { {EXEC_OP_DISPATCH, 0}, {EXEC_OP_LABEL, 0} };
  ExecDispatch bad_lbl_disp = { .pipeline = dead_pipe, .count = {1, 1, 1} };
  ExecLabel bad_lbl = { .va = lva, .value = 7, .bytes = 4, .clock = 0 };
  ExecStream s_bad_lbl = {
    .version = EXEC_VERSION, .nops = 2, .ops = bad_lbl_ops,
    .ndispatches = 1, .dispatches = &bad_lbl_disp,
    .nlabels = 1, .labels = &bad_lbl,
  };
  uint32_t commits_c = d.total_commits;
  execBatchBegin(e);
  execWaitLabel(e, 1, lva, 4, 7);
  assert(execSubmit(e, 1, &s_good.s) != 0);
  execSignal(e, 1, f_lbl, 1);
  assert(execSubmit(e, 0, &s_bad_lbl) != 0);
  execSignal(e, 0, f_clr, 2);
  execBatchEnd(e);
  execDrain(e);
  fc = execFaultCounts(e);
  assert(execIsDead(e) == 0 && fc.dead_handle == 2 && fc.dep_invalidated == 2);
  assert(c_lbl == 0 && atomic_load(&r_lbl.calls) == 1 && atomic_load(&r_lbl.last_err) == 1);
  assert(d.total_commits == commits_c); // Q1's dependent submit never ran.

  // (d) execQueueFailProducer(e, 0): earlier healthy Q0 submit+SIGNAL succeeds, later Q0 SIGNAL fails.
  uint64_t c_pre = 0, c_post = 0;
  ExecFence *f_pre = execFence(e, &c_pre);
  ExecFence *f_post = execFence(e, &c_post);
  NotifyExRec r_post = {0};
  execFenceNotifyEx(f_post, 1, notify_ex_cb, &r_post);
  execBatchBegin(e);
  assert(execSubmit(e, 0, &s_good.s) != 0);
  execSignal(e, 0, f_pre, 1);
  execQueueFailProducer(e, 0);
  execSignal(e, 0, f_post, 1);
  execBatchEnd(e);
  execDrain(e);
  assert(execIsDead(e) == 0 && c_pre == 1 && c_post == 0);
  assert(atomic_load(&r_post.calls) == 1 && atomic_load(&r_post.last_err) == 1);

  // (e) Real device-lost kills executor, wakes pending waiter with err=1, refuses further submits.
  uint64_t c_dev = 0;
  ExecFence *f_dev = execFence(e, &c_dev);
  NotifyExRec r_dev = {0};
  execFenceNotifyEx(f_dev, 1, notify_ex_cb, &r_dev);
  execFault(e, "device-lost", "simulated GPU hang");
  execDrain(e);
  fc = execFaultCounts(e);
  assert(execIsDead(e) != 0 && fc.device_lost == 1);
  assert(atomic_load(&r_dev.calls) == 1 && atomic_load(&r_dev.last_err) == 1);
  assert(execSubmit(e, 0, &s_good.s) == 0);

  wait_active_finish_idle(&d);
  execDestroy(e);
  printf("PASS test_d11_scoped_faults_and_failed_producer\n");
}

typedef struct {
  _Atomic int calls;
  _Atomic uint64_t ticket;
} ConvCommitRec;

static void conv_commit_cb(void *ctx, uint64_t ticket) {
  ConvCommitRec *r = (ConvCommitRec *)ctx;
  atomic_store_explicit(&r->ticket, ticket, memory_order_release);
  atomic_fetch_add_explicit(&r->calls, 1, memory_order_acq_rel);
}

static void test_d11_r2_c1_to_c6_regressions(void) {
  // What failure may and may not reach: 1. map_run() takes everything back when memGpuMap fails in the middle (no edit left for the next ticket).
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 0, 0u);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    ExecOp mops[2] = { {EXEC_OP_MAP, 0}, {EXEC_OP_MAP, 1} };
    ExecMap maps[2] = {
      { .va = MEM_LO + 0x100000ull, .first_page = 0, .pages = 1 },
      { .va = MEM_LO + 0x200000ull, .first_page = 1, .pages = 1 },
    };
    uint32_t plist[2] = { 1u, MOCK_BAD_PAGE };
    ExecStream s_badmap = {
      .version = EXEC_VERSION, .nops = 2, .ops = mops,
      .nmaps = 2, .maps = maps, .npage_list = 2, .page_list = plist,
    };
    assert(execSubmit(e, 0, &s_badmap) != 0);
    execDrain(e);
    assert(execIsDead(e) == 0);
    assert(g_mem.nedits == 0 && g_mem.canceled_edits == 1 && g_mem.applied_edits == 0);
    assert(execFaultCounts(e).refused_stream == 1);

    // Next unrelated healthy submit must not apply the rolled-back map edit.
    SimpleStream s_ok; init_disp_stream(&s_ok, pipe);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execDrain(e);
    assert(g_mem.applied_edits == 0 && g_mem.nedits == 0);
    wait_active_finish_idle(&d);
    execDestroy(e);
  }

  // 2. Signal(F,1) in flight stays good when Signal(F,2) fails; a good Signal(F,3) does not clear the failure for a queued Wait(F,2); a late failed
  // Signal does not reach the fence after an execFenceSet(0).
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 1 /* manual_complete */, 0u);
    d.expect_fault = 1;
    ExecHandle good_pipe = make_compute_pipe(e);
    ExecHandle dead_pipe = make_compute_pipe(e);
    execRelease(e, dead_pipe, 0);
    execFinish(e);
    wait_active_finish_idle(&d);

    SimpleStream s_ok, s_dead;
    init_disp_stream(&s_ok, good_pipe);
    init_disp_stream(&s_dead, dead_pipe);

    uint64_t cf = 0, cdep2 = 0, cdep3 = 0;
    ExecFence *ff = execFence(e, &cf);
    ExecFence *fdep2 = execFence(e, &cdep2);
    ExecFence *fdep3 = execFence(e, &cdep3);
    NotifyExRec r1 = {0}, r2 = {0}, r3 = {0};
    assert(execFenceNotifyEx(ff, 1, notify_ex_cb, &r1) == 0);
    assert(execFenceNotifyEx(ff, 2, notify_ex_cb, &r2) == 0);
    assert(execFenceNotifyEx(ff, 3, notify_ex_cb, &r3) == 0);

    // Good work and Signal(ff, 1), which stays in flight (manual_complete=1).
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, ff, 1);
    wait_log_count(&d, 1);
    uint64_t tk1 = d.log[0].ticket;
    assert(cf == 0); // still in flight

    // Now Q0 fails + Signal(ff, 2) -> span is (1, 2]; r2 must fail immediately, r1 must stay pending.
    assert(execSubmit(e, 0, &s_dead.s) != 0);
    execSignal(e, 0, ff, 2);
    // Poll until r2 fails.
    for (int w = 0; w < 500 && atomic_load(&r2.calls) == 0; w++) usleep(1000);
    assert(atomic_load(&r2.calls) == 1 && atomic_load(&r2.last_err) == 1);
    assert(atomic_load(&r1.calls) == 0); // Signal(ff, 1) in flight stays good
    assert(execFenceFailed(ff, 1) == 0 && execFenceFailed(ff, 2) == 1 && execFenceHasFailure(ff) == 1);

    // Now Q0: good submit + Signal(ff, 3); Q1: Wait(ff, 2) -> submit -> Signal(fdep2, 1); Q2: Wait(ff, 3) -> submit -> Signal(fdep3, 1).
    execBatchBegin(e);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, ff, 3);
    execWait(e, 1, ff, 2);
    assert(execSubmit(e, 1, &s_ok.s) != 0); // still invalidated despite Signal(ff, 3)
    execSignal(e, 1, fdep2, 1);
    execWait(e, 2, ff, 3);
    assert(execSubmit(e, 2, &s_ok.s) != 0); // healthy Q2 waiting on 3 must SUCCEED.
    execSignal(e, 2, fdep3, 1);
    execBatchEnd(e);

    // Wait for Q0's healthy submit + Q2's healthy submit (may coalesce into 1 ticket on n_hw=1 -> ops_seen==3!).
    pthread_mutex_lock(&d.mu);
    while (d.ops_seen < 3 || d.nlog < 2) pthread_cond_wait(&d.cv, &d.mu);
    uint32_t logged_n = d.nlog;
    pthread_mutex_unlock(&d.mu);
    execTicketEnded(e, tk1, 0, NULL, 0, 0);
    for (int w = 0; w < 500 && atomic_load(&r1.calls) == 0; w++) usleep(1000);
    assert(atomic_load(&r1.calls) == 1 && atomic_load(&r1.last_err) == 0); // r1 succeeded

    for (uint32_t li = 1; li < logged_n; li++) {
      execTicketEnded(e, d.log[li].ticket, 0, NULL, 0, 0);
    }
    execDrain(e);
    assert(cf == 3 && atomic_load(&r3.calls) == 1 && atomic_load(&r3.last_err) == 0);
    assert(cdep2 == 0 && execFenceFailed(fdep2, 1) == 1); // Wait(ff, 2) stayed failed
    assert(cdep3 == 1 && execFenceFailed(fdep3, 1) == 0); // Wait(ff, 3) succeeded.
    assert(execFaultCounts(e).dep_invalidated == 1);

    // Stale queued failed Signal after execFenceSet(0) reset must not poison new reset epoch.
    uint64_t cr = 0;
    ExecFence *fr = execFence(e, &cr);
    execFenceSet(fr, 5);
    execGate(e, 1);
    execQueueFailProducer(e, 0);
    execSignal(e, 0, fr, 6); // stamped with the earlier reset_seq
    execFenceSet(fr, 0);     // raises reset_seq
    execGate(e, 0);
    d.manual_complete = 0;
    execDrain(e);
    assert(execFenceFailed(fr, 6) == 0 && execFenceHasFailure(fr) == 0);

    wait_active_finish_idle(&d);
    execDestroy(e);
  }

  // 3. A failure lasts over several signals (`bad_S -> Signal(A) -> Signal(B)` fails both), until execQueueReset.
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 0, 0u);
    d.expect_fault = 1;
    ExecHandle good_pipe = make_compute_pipe(e);
    ExecHandle dead_pipe = make_compute_pipe(e);
    execRelease(e, dead_pipe, 0);
    execFinish(e);
    wait_active_finish_idle(&d);

    SimpleStream s_ok, s_dead;
    init_disp_stream(&s_ok, good_pipe);
    init_disp_stream(&s_dead, dead_pipe);

    uint64_t ca = 0, cb = 0, cc = 0, cd = 0;
    ExecFence *fa = execFence(e, &ca), *fb = execFence(e, &cb), *fc = execFence(e, &cc), *fd = execFence(e, &cd);
    execBatchBegin(e);
    assert(execSubmit(e, 0, &s_dead.s) != 0);
    execSignal(e, 0, fa, 1);
    execSignal(e, 0, fb, 1); // a second signal without good work before it must fail too
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fc, 1); // after healthy producer -> succeeds.
    execQueueFailProducer(e, 0);
    execQueueReset(e, 0);    // the reset at the queue's reuse clears the failure before the next queue's signal
    execSignal(e, 0, fd, 1);
    execBatchEnd(e);
    execDrain(e);
    assert(ca == 0 && execFenceFailed(fa, 1) == 1);
    assert(cb == 0 && execFenceFailed(fb, 1) == 1);
    assert(cc == 1 && execFenceFailed(fc, 1) == 0);
    assert(cd == 1 && execFenceFailed(fd, 1) == 0);
    wait_active_finish_idle(&d);
    execDestroy(e);
  }

  // 4. Which waits a failed label reaches (`EQ 2` is not failed by a refused write of `1`), a WAIT_LABEL that comes late, and another good writer
  // that wins.
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 0, 0u);
    d.expect_fault = 1;
    ExecHandle good_pipe = make_compute_pipe(e);
    ExecHandle dead_pipe = make_compute_pipe(e);
    execRelease(e, dead_pipe, 0);
    execFinish(e);
    wait_active_finish_idle(&d);

    uint64_t lva = MEM_LO + 0x90000ull;
    SimpleStream s_ok; init_disp_stream(&s_ok, good_pipe);
    ExecOp bad_ops[2] = { {EXEC_OP_DISPATCH, 0}, {EXEC_OP_LABEL, 0} };
    ExecDispatch bad_disp = { .pipeline = dead_pipe, .count = {1, 1, 1} };
    ExecLabel bad_lbl = { .va = lva, .value = 1, .bytes = 4, .clock = 0 };
    ExecStream s_bad = {
      .version = EXEC_VERSION, .nops = 2, .ops = bad_ops,
      .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &bad_lbl,
    };
    SimpleStream s_good_lbl2; init_label_stream(&s_good_lbl2, lva, 2);

    // Q1 waits for `EQ 2` while Q0 fails writing `1`: Q1 stays valid; then Q2 writes `2`: Q1 succeeds.
    uint64_t c_q1 = 0, c_late = 0;
    ExecFence *f_q1 = execFence(e, &c_q1);
    ExecFence *f_late = execFence(e, &c_late);
    execBatchBegin(e);
    execWaitLabelPred(e, 1, lva, 4, 0xffffffffull, EXEC_CMP_EQ, 2);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, f_q1, 1);
    assert(execSubmit(e, 0, &s_bad) != 0);
    execBatchEnd(e);
    // Give exec a moment to process s_bad and keep Q1 held (not falsely failed!).
    usleep(20000);
    assert(c_q1 == 0 && execFenceFailed(f_q1, 1) == 0);
    // Independent healthy writer on Q2 writes 2 -> satisfies Q1.
    assert(execSubmit(e, 2, &s_good_lbl2.s) != 0);
    execDrain(e);
    assert(c_q1 == 1 && execFenceFailed(f_q1, 1) == 0);
    assert(execFaultCounts(e).dep_invalidated == 0);

    // Late dependent WAIT_LABEL enqueued after failed write at lva2 must still fail.
    uint64_t lva2 = MEM_LO + 0x90100ull;
    ExecLabel bad_lbl2 = { .va = lva2, .value = 5, .bytes = 4, .clock = 0 };
    ExecStream s_bad2 = {
      .version = EXEC_VERSION, .nops = 2, .ops = bad_ops,
      .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &bad_lbl2,
    };
    assert(execSubmit(e, 0, &s_bad2) != 0);
    execDrain(e);
    execWaitLabel(e, 1, lva2, 4, 5);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, f_late, 1);
    execDrain(e);
    assert(c_late == 0 && execFenceFailed(f_late, 1) == 1);
    assert(execFaultCounts(e).dep_invalidated == 1);
    wait_active_finish_idle(&d);
    execDestroy(e);
  }

  // 5. When execDrain() gives up on a missing signal it must wake the CPU waiters of that fence.
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 0, 0u);
    d.expect_fault = 1;
    uint64_t cs = 0;
    ExecFence *fs = execFence(e, &cs);
    NotifyExRec rs = {0};
    assert(execFenceNotifyEx(fs, 1, notify_ex_cb, &rs) == 0);
    execWait(e, 1, fs, 1); // nobody ever signals fs.
    execDrain(e);          // 2s missing-signal timeout fires
    assert(execIsDead(e) == 0);
    assert(execFaultCounts(e).missing_signal == 1);
    assert(atomic_load(&rs.calls) == 1 && atomic_load(&rs.last_err) == 1);
    assert(execFenceHasFailure(fs) == 1);
    wait_active_finish_idle(&d);
    execDestroy(e);
  }

  // 6. A refused PRESENT (layer!=NULL) gives shown_busy back, shows nothing and sets producer_failed; a PRESENT after producer_failed is invalidated;
  // a refused CONVERT gets on_commit(0) while its good neighbour gets its ticket.
  {
    MockDev d;
    memset(&g_mem, 0, sizeof g_mem);
    pthread_mutex_init(&g_mem.mu, NULL);
    g_mem.low = 1;
    memset(&d, 0, sizeof d);
    pthread_mutex_init(&d.mu, NULL);
    pthread_cond_init(&d.cv, NULL);
    d.n_hw = 1;
    d.use_layer = 1;
    d.expect_fault = 1;
    g_cur_dev = &d;
    ExecDev dev = {
      .self = &d, .queue = (void *)0x1, .hw_queues = 1,
      .begin = m_begin, .sync_hw = m_sync_hw, .serial_only = m_serial_only,
      .pending_global_sync = m_pending_global_sync, .take_global_sync = m_take_global_sync,
      .jobs = m_jobs, .ops = m_ops, .present = m_present, .commit = m_commit,
      .post = m_post, .show = m_show, .present2 = m_present2, .show2 = m_show2, .drop = m_drop, .row = m_row,
      .read = m_read, .read_out = m_read_out, .faults = m_faults, .destroy = m_destroy,
      .cancel_maps = m_cancel_maps,
    };
    ExecConfig cfg = {.flags = 0u, .queues = 4, .view_rows = 64, .sampler_rows = 64, .layer = (void *)0x1234, .fault = on_fault, .ctx = &d};
    ExecErr why = EXEC_OK;
    Exec *e = execMake(&dev, &g_mem, &cfg, &why);
    assert(e && why == EXEC_OK);
    d.e = e;

    ExecHandle tex = make_tex(e);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_ok; init_disp_stream(&s_ok, pipe);
    int32_t rect[4] = {0, 0, 64, 64};

    // 6a: t_present returns 0 -> m_show not called, shown_busy released, subsequent Signal fails.
    uint64_t cp = 0; ExecFence *fp = execFence(e, &cp);
    atomic_store(&d.fail_next_present, 1);
    execBatchBegin(e);
    execPresent(e, 0, tex, rect, 16667, 10);
    execSignal(e, 0, fp, 1);
    execBatchEnd(e);
    execDrain(e);
    assert(atomic_load(&d.present_calls) == 1 && atomic_load(&d.show_calls) == 0);
    assert(cp == 0 && execFenceFailed(fp, 1) == 1);

    // 6b: a PRESENT after producer_failed is invalidated (no m_present, no m_show); then a good SUBMIT and 4 PRESENTs in a row succeed, so shown_busy
    // was given back.
    execPresent(e, 0, tex, rect, 16667, 11);
    execDrain(e);
    assert(atomic_load(&d.present_calls) == 1 && atomic_load(&d.show_calls) == 0);
    assert(execFaultCounts(e).dep_invalidated == 1);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    for (uint64_t tok = 12; tok < 16; tok++) execPresent(e, 0, tex, rect, 16667, tok);
    execDrain(e);
    assert(atomic_load(&d.present_calls) == 5 && atomic_load(&d.show_calls) == 4);

    // 6c: Refused CONVERT coalesced with healthy CONVERT: failed gets on_commit(0), healthy gets ticket > 0.
    ConvCommitRec c_bad = {0}, c_ok = {0};
    ExecConvert job = {.texture = tex, .va = MEM_LO + 0x10000ull, .bytes = 64};
    atomic_store(&d.fail_next_jobs, 1);
    execBatchBegin(e);
    execConvertAsync(e, &job, 1, conv_commit_cb, &c_bad);
    execConvertAsync(e, &job, 1, conv_commit_cb, &c_ok);
    execBatchEnd(e);
    execDrain(e);
    assert(atomic_load(&c_bad.calls) == 1 && atomic_load(&c_bad.ticket) == 0);
    assert(atomic_load(&c_ok.calls) == 1 && atomic_load(&c_ok.ticket) > 0);
    assert(execFaultCounts(e).dead_conv_job == 1);

    wait_active_finish_idle(&d);
    execDestroy(e);
  }
  // 7a: f->committed only grows when good 10 and then 5 are pending before a failed 20 -> (10, 20]. 7b: execFenceHasFailure() stays 1 after a later
  // good GPU signal has brought *cell past the failed 1, until the CPU calls execFenceSet(). 7c: refused writes of 2 and then 1 to one label do not
  // overwrite 2; a refused 32-bit 1 does not fail a 64-bit WAIT_LABEL (v & 0xffffffff) >= 2.
  {
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 1 /* manual_complete */, 0u);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_ok; init_disp_stream(&s_ok, pipe);

    // 7a: healthy 10 then 5 both pending, then failed 20 -> neither 10 nor 5 fails, only 20 fails.
    uint64_t cm = 0; ExecFence *fm = execFence(e, &cm);
    NotifyExRec r10 = {0}, r5 = {0}, r20 = {0};
    assert(execFenceNotifyEx(fm, 10, notify_ex_cb, &r10) == 0);
    assert(execFenceNotifyEx(fm, 5, notify_ex_cb, &r5) == 0);
    assert(execFenceNotifyEx(fm, 20, notify_ex_cb, &r20) == 0);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fm, 10);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fm, 5);
    // Wait until ticket 1 is committed and both signals are in e->due (manual_complete keeps ticket 1 in flight).
    wait_log_count(&d, 1);
    for (int tries = 0; tries < 200; tries++) {
      pthread_mutex_lock(&d.mu); uint64_t seen = d.ops_seen; pthread_mutex_unlock(&d.mu);
      if (seen >= 2) break;
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    // Now queue a refused stream + signal 20 on queue 1: f->committed must still be 10, not 5.
    ExecOp bad_op = {EXEC_OP_DISPATCH, 0};
    ExecDispatch bad_d = {.pipeline = 0, .count = {1, 1, 1}};
    ExecStream s_bad = {.version = EXEC_VERSION, .nops = 1, .ops = &bad_op, .ndispatches = 1, .dispatches = &bad_d};
    assert(execSubmit(e, 1, &s_bad) != 0);
    execSignal(e, 1, fm, 20);
    // Wait for failed signal 20 notification to fire.
    for (int tries = 0; tries < 200 && atomic_load(&r20.calls) == 0; tries++) {
      struct timespec ts = {0, 5000000}; nanosleep(&ts, NULL);
    }
    assert(atomic_load(&r20.calls) == 1 && atomic_load(&r20.last_err) == 1);
    assert(atomic_load(&r10.calls) == 0 && atomic_load(&r5.calls) == 0);
    assert(execFenceFailed(fm, 10) == 0 && execFenceFailed(fm, 5) == 0 && execFenceFailed(fm, 20) == 1);
    // End all tickets so that 10 and 5 complete.
    pthread_mutex_lock(&d.mu); uint32_t nl = d.nlog; pthread_mutex_unlock(&d.mu);
    for (uint32_t k = 0; k < nl; k++) execTicketEnded(e, d.log[k].ticket, 0, NULL, 0, 0);
    execDrain(e);
    assert(atomic_load(&r10.calls) == 1 && atomic_load(&r10.last_err) == 0);
    assert(atomic_load(&r5.calls) == 1 && atomic_load(&r5.last_err) == 0);
    // 7b: value 1 fails on a new fence, then a good GPU signal brings *cell to 2: execFenceHasFailure() must still say 1 until the CPU calls
    // execFenceSet().
    uint64_t cl = 0; ExecFence *fl = execFence(e, &cl);
    assert(execSubmit(e, 1, &s_bad) != 0);
    execSignal(e, 1, fl, 1);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fl, 2);
    wait_log_count(&d, nl + 1);
    pthread_mutex_lock(&d.mu); uint32_t nl2 = d.nlog; pthread_mutex_unlock(&d.mu);
    for (uint32_t k = nl; k < nl2; k++) execTicketEnded(e, d.log[k].ticket, 0, NULL, 0, 0);
    execDrain(e);
    assert(cl == 2);
    assert(execFenceHasFailure(fl) == 1);
    execFenceSet(fl, 2); // explicit CPU advance clears <= 2 spans
    assert(execFenceHasFailure(fl) == 0);

    wait_active_finish_idle(&d);
    execDestroy(e);
  }
  {
    // 7c: Multiple refused writes on same Label (2 then 1) + mixed-width 32-bit write vs 64-bit masked GE wait.
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 0, 0u);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_ok; init_disp_stream(&s_ok, pipe);
    uint64_t lva = MEM_LO + 0x91000ull;
    ExecOp bad_ops[2] = {{EXEC_OP_DISPATCH, 0}, {EXEC_OP_LABEL, 0}};
    ExecDispatch bad_disp = {.pipeline = 0, .count = {1, 1, 1}};
    ExecLabel lbl_2 = {.va = lva, .value = 2, .bytes = 4, .clock = 0};
    ExecLabel lbl_1 = {.va = lva, .value = 1, .bytes = 4, .clock = 0};
    ExecStream s_bad2 = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_2};
    ExecStream s_bad1 = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_1};
    // Refuse write 2, then refuse write 1 to the same address: write 2 must not be overwritten.
    assert(execSubmit(e, 0, &s_bad2) != 0);
    assert(execSubmit(e, 0, &s_bad1) != 0);
    execDrain(e);
    uint64_t ceq = 0; ExecFence *feq = execFence(e, &ceq);
    execWaitLabelPred(e, 1, lva, 4, 0xffffffffull, EXEC_CMP_EQ, 2);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, feq, 1);
    execDrain(e);
    assert(ceq == 0 && execFenceFailed(feq, 1) == 1);

    // Mixed-width: refused 32-bit write 1 at lva_mw must not fail 64-bit wait (val & 0xffffffff) >= 2.
    uint64_t lva_mw = MEM_LO + 0x92000ull;
    ExecLabel lbl_mw1 = {.va = lva_mw, .value = 1, .bytes = 4, .clock = 0};
    ExecStream s_bad_mw1 = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_mw1};
    assert(execSubmit(e, 0, &s_bad_mw1) != 0);
    execDrain(e);
    uint64_t cmw = 0; ExecFence *fmw = execFence(e, &cmw);
    execWaitLabelPred(e, 2, lva_mw, 8, 0xffffffffull, EXEC_CMP_GE, 2);
    assert(execSubmit(e, 2, &s_ok.s) != 0);
    execSignal(e, 2, fmw, 1);
    // Healthy 64-bit write of 2 satisfies the waiter without failure.
    SimpleStream s_good_mw2; init_label_stream(&s_good_mw2, lva_mw, 2);
    assert(execSubmit(e, 0, &s_good_mw2.s) != 0);
    execDrain(e);
    assert(cmw == 1 && execFenceFailed(fmw, 1) == 0);

    // 7d: Healthy 64-bit write at A clears stale refused 32-bit write at A+4 so a later
    // 64-bit wait at A is not falsely failed.
    uint64_t lva_ov = MEM_LO + 0x93000ull;
    ExecLabel lbl_hi = {.va = lva_ov + 4u, .value = 7, .bytes = 4, .clock = 0};
    ExecStream s_bad_hi = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_hi};
    assert(execSubmit(e, 0, &s_bad_hi) != 0);
    execDrain(e);
    SimpleStream s_good_ov; init_label_stream(&s_good_ov, lva_ov, 1);
    assert(execSubmit(e, 0, &s_good_ov.s) != 0);
    execDrain(e);
    uint64_t cov = 0; ExecFence *fov = execFence(e, &cov);
    execWaitLabel(e, 1, lva_ov, 8, 99);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, fov, 1);
    SimpleStream s_good_ov99; init_label_stream(&s_good_ov99, lva_ov, 99);
    assert(execSubmit(e, 0, &s_good_ov99.s) != 0);
    execDrain(e);
    assert(cov == 1 && execFenceFailed(fov, 1) == 0);

    // 7f: a refused 64-bit write at A, partly overwritten by a good 32-bit one at A (or A+4), must keep the failure for the other half.
    uint64_t lva_p1 = MEM_LO + 0x94000ull;
    ExecLabel lbl_64_p1 = {.va = lva_p1, .value = (9ull << 32) | 3ull, .bytes = 8, .clock = 0};
    ExecStream s_bad_64_p1 = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_64_p1};
    assert(execSubmit(e, 0, &s_bad_64_p1) != 0);
    execDrain(e);
    // Healthy 32-bit write to low half A: untouched upper half A+4 (value 9) must still fail a 32-bit wait at A+4.
    ExecOp ok_lbl_op = {EXEC_OP_LABEL, 0};
    ExecLabel ok_lo32 = {.va = lva_p1, .value = 1, .bytes = 4, .clock = 0};
    ExecStream s_ok_lo32 = {.version = EXEC_VERSION, .nops = 1, .ops = &ok_lbl_op, .nlabels = 1, .labels = &ok_lo32};
    assert(execSubmit(e, 0, &s_ok_lo32) != 0);
    execDrain(e);
    uint64_t cp1 = 0; ExecFence *fp1 = execFence(e, &cp1);
    execWaitLabelPred(e, 1, lva_p1 + 4u, 4, 0xffffffffull, EXEC_CMP_EQ, 9);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, fp1, 1);
    execDrain(e);
    assert(cp1 == 0 && execFenceFailed(fp1, 1) == 1);

    uint64_t lva_p2 = MEM_LO + 0x95000ull;
    ExecLabel lbl_64_p2 = {.va = lva_p2, .value = (9ull << 32) | 3ull, .bytes = 8, .clock = 0};
    ExecStream s_bad_64_p2 = {.version = EXEC_VERSION, .nops = 2, .ops = bad_ops, .ndispatches = 1, .dispatches = &bad_disp, .nlabels = 1, .labels = &lbl_64_p2};
    assert(execSubmit(e, 0, &s_bad_64_p2) != 0);
    execDrain(e);
    // Healthy 32-bit write to high half A+4: untouched low half A (value 3) must still fail a 32-bit wait at A.
    ExecLabel ok_hi32 = {.va = lva_p2 + 4u, .value = 1, .bytes = 4, .clock = 0};
    ExecStream s_ok_hi32 = {.version = EXEC_VERSION, .nops = 1, .ops = &ok_lbl_op, .nlabels = 1, .labels = &ok_hi32};
    assert(execSubmit(e, 0, &s_ok_hi32) != 0);
    execDrain(e);
    uint64_t cp2 = 0; ExecFence *fp2 = execFence(e, &cp2);
    execWaitLabelPred(e, 2, lva_p2, 4, 0xffffffffull, EXEC_CMP_EQ, 3);
    assert(execSubmit(e, 2, &s_ok.s) != 0);
    execSignal(e, 2, fp2, 1);
    execDrain(e);
    assert(cp2 == 0 && execFenceFailed(fp2, 1) == 1);

    wait_active_finish_idle(&d);
    execDestroy(e);
  }
  {
    // 7e: a pending signal from before execFenceSet(f, 50) must not hold f->committed at 50 afterwards; when good 10 has ended and 5 is pending, WAIT
    // 20 stays held.
    MockDev d;
    Exec *e = make_exec_flags(&d, 1, 1 /* manual_complete */, 0u);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_ok; init_disp_stream(&s_ok, pipe);
    uint64_t cr = 100; ExecFence *fr = execFence(e, &cr);
    // Old epoch (reset_seq=0): queue signal 120 in e->due (stays pending under manual_complete).
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fr, 120);
    wait_log_count(&d, 1);
    // CPU reset to 50 (< 100) bumps reset_seq=1 and zeroes current-epoch f->pending.
    execFenceSet(fr, 50);
    // New epoch (reset_seq=1): healthy signal 10 on ticket 2, healthy signal 5 on ticket 3.
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fr, 10);
    wait_log_count(&d, 2);
    assert(execSubmit(e, 0, &s_ok.s) != 0);
    execSignal(e, 0, fr, 5);
    wait_log_count(&d, 3);
    // Retire ticket 1 (old epoch) and ticket 2 (new epoch signal 10) while ticket 3 (signal 5) stays pending.
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execWaitTicket(e, 2);
    for (int tries = 0; tries < 200 && __atomic_load_n(&cr, __ATOMIC_ACQUIRE) != 10; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(__atomic_load_n(&cr, __ATOMIC_ACQUIRE) == 10);
    // Queue WAIT 20 on queue 1: must STAY held (not falsely released by stale watermark 50).
    uint64_t cw = 0; ExecFence *fw = execFence(e, &cw);
    execWait(e, 1, fr, 20);
    assert(execSubmit(e, 1, &s_ok.s) != 0);
    execSignal(e, 1, fw, 1);
    usleep(20000);
    pthread_mutex_lock(&d.mu); uint32_t nlog_held = d.nlog; pthread_mutex_unlock(&d.mu);
    assert(nlog_held == 3 && __atomic_load_n(&cw, __ATOMIC_ACQUIRE) == 0);
    // Now ticket 3 ends and signal 20 comes: queue 1 goes on.
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execFenceSet(fr, 20);
    wait_log_count(&d, 4);
    pthread_mutex_lock(&d.mu); uint32_t nl = d.nlog; pthread_mutex_unlock(&d.mu);
    for (uint32_t k = 3; k < nl; k++) execTicketEnded(e, d.log[k].ticket, 0, NULL, 0, 0);
    execDrain(e);
    assert(cw == 1 && execFenceFailed(fw, 1) == 0);
    wait_active_finish_idle(&d);
    execDestroy(e);
  }
  printf("PASS test_d11_r2_c1_to_c6_regressions\n");
}

static void on_stream_done_inc(ExecStream *s, void *ctx) {
  (void)s;
  atomic_fetch_add_explicit((_Atomic uint32_t *)ctx, 1u, memory_order_release);
}

typedef struct {
  _Atomic uint32_t calls;
  _Atomic uint64_t ticket;
} R6ConvCommitRec;

static void on_r6_conv_commit_rec(void *ctx, uint64_t ticket) {
  R6ConvCommitRec *r = (R6ConvCommitRec *)ctx;
  atomic_store_explicit(&r->ticket, ticket, memory_order_release);
  atomic_fetch_add_explicit(&r->calls, 1u, memory_order_release);
}

typedef struct {
  Exec *e;
  uint64_t fail_ticket;
  uint64_t trigger_on_ticket;
  _Atomic int fired;
} OpsFailHookCtx;

static void on_before_commit_fail_prior_ticket(void *ctx, uint64_t ticket) {
  OpsFailHookCtx *h = (OpsFailHookCtx *)ctx;
  if (ticket == h->trigger_on_ticket && atomic_exchange_explicit(&h->fired, 1, memory_order_acq_rel) == 0) {
    // An earlier ticket fails after flush_batch() has let e->lock go and just before execCommitTryBegin() and the backend's enqueue.
    execTicketEnded(h->e, h->fail_ticket, 1, "late race before enqueue", 0, 0);
  }
}

static void on_ops_fail_prior_ticket(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  (void)q; (void)sub; (void)from; (void)to;
  OpsFailHookCtx *h = (OpsFailHookCtx *)ctx;
  if (ticket == h->trigger_on_ticket && atomic_exchange_explicit(&h->fired, 1, memory_order_acq_rel) == 0) {
    // Simulate async GPU completion of an earlier ticket failing while ticket `trigger_on_ticket` is open in b->open.
    execTicketEnded(h->e, h->fail_ticket, 1, "async fail with open batch", 0, 0);
  }
}

static void test_failed_ticket_halts_submission_preserving_ordered_retire(void) {
  // A ticket that fails out of order: (A) stops all later submissions and also SIGNALs of other queues (q=2, whose q->ticket == 0 <= e->ended), while
  // e->dead == 0 until the tickets before it have retired.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_init, s_slow, s_fail, s_after;
    init_disp_stream(&s_init, pipe);
    init_disp_stream(&s_slow, pipe);
    init_disp_stream(&s_fail, pipe);
    init_disp_stream(&s_after, pipe);
    _Atomic uint32_t after_done = 0;
    s_after.s.done = on_stream_done_inc;
    s_after.s.ctx = &after_done;

    // Ticket 1 (init) completes cleanly.
    assert(execSubmit(e, 0, &s_init.s) != 0);
    wait_log_count(&d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execWaitTicket(e, 1);

    // Ticket 2 (hw=0, slow) stays in flight; Ticket 3 (hw=1) fails out of order.
    assert(execSubmit(e, 0, &s_slow.s) != 0);
    assert(execSubmit(e, 1, &s_fail.s) != 0);
    wait_log_count(&d, 3);
    assert(d.log[1].hw == 0 && d.log[1].ticket == 2);
    assert(d.log[2].hw == 1 && d.log[2].ticket == 3);

    execTicketEnded(e, 3, 1, "mock nil encoder", 0, 0);

    // Enqueue subsequent work on q=1 AND an independent-queue SIGNAL on q=2 (whose q->ticket == 0 <= ended).
    uint64_t f_cell = 0, f_indep_cell = 0;
    ExecFence *f_after = execFence(e, &f_cell);
    ExecFence *f_indep = execFence(e, &f_indep_cell);
    assert(execSubmit(e, 1, &s_after.s) != 0);
    execSignal(e, 1, f_after, 1);
    execSignal(e, 2, f_indep, 1);
    usleep(20000);

    pthread_mutex_lock(&d.mu);
    uint32_t nlog_mid = d.nlog;
    uint32_t nended_mid = d.nended;
    pthread_mutex_unlock(&d.mu);
    assert(nlog_mid == 3);
    assert(nended_mid == 1 && execEnded(e) == 1);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0);
    assert(!execIsDead(e));
    assert(__atomic_load_n(&f_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) == 0);

    // Complete ticket 2: execFinish retires 2 (ok) then 3 (failed) -> device-lost fault + cancel queued work.
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execDrain(e);
    wait_active_finish_idle(&d);

    pthread_mutex_lock(&d.mu);
    uint32_t nlog_end = d.nlog;
    uint32_t nended_end = d.nended;
    uint64_t et0 = d.ended_tickets[0], et1 = d.ended_tickets[1], et2 = d.ended_tickets[2];
    int ef0 = d.ended_failed[0], ef1 = d.ended_failed[1], ef2 = d.ended_failed[2];
    pthread_mutex_unlock(&d.mu);
    assert(nlog_end == 3);
    assert(execEnded(e) == 3);
    assert(nended_end == 3);
    assert(et0 == 1 && ef0 == 0);
    assert(et1 == 2 && ef1 == 0);
    assert(et2 == 3 && ef2 == 1);
    assert(execIsDead(e) != 0);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 1u);
    assert(strstr(d.fault_msg, "device-lost") != NULL);
    assert(strstr(d.fault_msg, "ticket 3: mock nil encoder") != NULL);
    assert(__atomic_load_n(&f_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) == 0);
    assert(execFenceFailed(f_indep, 1) != 0);
    for (int tries = 0; tries < 200 && atomic_load_explicit(&after_done, memory_order_acquire) == 0u; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(atomic_load_explicit(&after_done, memory_order_acquire) == 1u);
    execDestroy(e);
  }

  // (B) A TicketBatch that is already open (ticket 4 with a CONVERT and a LABEL) must be refused in flush_batch() when ticket 3 fails while ticket 2
  // is in flight: no dev.commit() for ticket 4, abort_ticket() retires it, on_commit gets 0, and the SIGNAL on q=2 does not advance before the
  // device-lost fault comes in order, with ticket 3's text.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    SimpleStream s_init, s_slow, s_fail, s_open_lbl;
    init_label_stream(&s_init, 0x8000004000ull, 11);
    init_disp_stream(&s_slow, pipe);
    init_disp_stream(&s_fail, pipe);
    init_label_stream(&s_open_lbl, 0x8000004000ull, 99);
    _Atomic uint32_t open_lbl_done = 0;
    s_open_lbl.s.done = on_stream_done_inc;
    s_open_lbl.s.ctx = &open_lbl_done;

    assert(execSubmit(e, 0, &s_init.s) != 0);
    wait_log_count(&d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execWaitTicket(e, 1);
    uint64_t lt0 = 0, lv0 = 0;
    assert(execDebugLabelInfo(e, 0x8000004000ull, &lt0, &lv0) == 1 && lt0 == 1 && lv0 == 11);

    // Ticket 2 (hw=0, slow) & Ticket 3 (hw=1) both in flight.
    assert(execSubmit(e, 0, &s_slow.s) != 0);
    assert(execSubmit(e, 1, &s_fail.s) != 0);
    wait_log_count(&d, 3);

    // Arm on_ops_hook so ticket 3 fails synchronously while ticket 4 is open in b->open.
    OpsFailHookCtx hook = { .e = e, .fail_ticket = 3, .trigger_on_ticket = 4, .fired = 0 };
    pthread_mutex_lock(&d.mu);
    d.on_ops_hook = on_ops_fail_prior_ticket;
    d.on_ops_ctx = &hook;
    pthread_mutex_unlock(&d.mu);

    R6ConvCommitRec conv_rec = { .calls = 0, .ticket = 999ull };
    GpuConvertJob job = {.texture = tex, .va = 0x8000000000ull, .bytes = 4096};
    uint64_t f_lbl_cell = 0, f_indep_cell = 0;
    ExecFence *f_lbl = execFence(e, &f_lbl_cell);
    ExecFence *f_indep = execFence(e, &f_indep_cell);

    // Wait on label 0x8000004000=99 on q=2: a refused ticket 4 that published its label would open WAIT_LABEL. Also an independent SIGNAL on q=3
    // (q->ticket == 0 <= ended).
    execWaitLabel(e, 2, 0x8000004000ull, 8, 99);
    execSignal(e, 2, f_lbl, 1);

    // Hold batch open across CONVERT + LABEL on ticket 4 (both hw=0), plus independent q=3 SIGNAL.
    execBatchBegin(e);
    execConvertAsync(e, &job, 1, on_r6_conv_commit_rec, &conv_rec);
    assert(execSubmit(e, 0, &s_open_lbl.s) != 0);
    execSignal(e, 3, f_indep, 7);
    execBatchEnd(e);

    // Wait until abort_ticket and flush_batch's callbacks (on_commit, stream done) have run.
    for (int tries = 0; tries < 200 && (atomic_load_explicit(&d.abort_ticket_calls, memory_order_acquire) == 0u ||
                                        atomic_load_explicit(&open_lbl_done, memory_order_acquire) == 0u); tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(atomic_load_explicit(&hook.fired, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&d.abort_ticket_calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&conv_rec.calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&conv_rec.ticket, memory_order_acquire) == 0ull); // failure delivered, not ticket 4.
    assert(atomic_load_explicit(&open_lbl_done, memory_order_acquire) == 1u);

    usleep(20000);
    pthread_mutex_lock(&d.mu);
    uint32_t nlog_mid = d.nlog;
    pthread_mutex_unlock(&d.mu);
    assert(nlog_mid == 3); // Ticket 4 never called dev.commit().
    assert(execEnded(e) == 1 && !execIsDead(e));
    // Assert label state directly: must remain ticket 1 value 11 (vetoed ticket 4's 99 never published!).
    uint64_t lt_mid = 0, lv_mid = 0;
    assert(execDebugLabelInfo(e, 0x8000004000ull, &lt_mid, &lv_mid) == 1 && lt_mid == 1 && lv_mid == 11);
    assert(__atomic_load_n(&f_lbl_cell, __ATOMIC_ACQUIRE) == 0);   // Vetoed ticket 4's label never published.
    assert(__atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) == 0); // Independent q=3 signal never fired.

    // Now complete ticket 2: retires 2 (ok) -> 3 (failed, device-lost) -> 4 (aborted, no double fault).
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execDrain(e);
    wait_active_finish_idle(&d);

    pthread_mutex_lock(&d.mu);
    uint32_t nlog_end = d.nlog;
    uint32_t nended_end = d.nended;
    uint64_t et0 = d.ended_tickets[0], et1 = d.ended_tickets[1], et2 = d.ended_tickets[2];
    int ef0 = d.ended_failed[0], ef1 = d.ended_failed[1], ef2 = d.ended_failed[2];
    pthread_mutex_unlock(&d.mu);
    assert(nlog_end == 3);
    assert(execEnded(e) == 4); // Balanced bookkeeping across aborted ticket 4.
    assert(nended_end == 3);   // Only tickets 1, 2, 3 reported to e->c.ended before dead.
    assert(et0 == 1 && ef0 == 0);
    assert(et1 == 2 && ef1 == 0);
    assert(et2 == 3 && ef2 == 1);
    assert(execIsDead(e) != 0);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 1u);
    assert(strstr(d.fault_msg, "ticket 3: async fail with open batch") != NULL);
    uint64_t lt_end = 0, lv_end = 0;
    assert(execDebugLabelInfo(e, 0x8000004000ull, &lt_end, &lv_end) == 1 && lt_end == 1 && lv_end == 11);
    assert(__atomic_load_n(&f_lbl_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) == 0);
    assert(execFenceFailed(f_indep, 7) != 0);
    execDestroy(e);
  }

  // (C) A SIGNAL already taken from its queue (q=3, q->ticket == 0 <= e->ended) when submissions stop. run_batched() flushes the open batch (ticket
  // 4) just before it calls due(). In m_commit_checked(), with e->lock down, ticket 3 fails while ticket 2 is in flight. (1) execCommitTryBegin()
  // refuses ticket 4 (nlog stays 3, the label 22, on_commit=0); (2) run_batched() enters due() with submit_halted == 1, dead == 0 and q->ticket == 0
  // <= ended, and due()'s check of submit_halted keeps f_due_race == 0 until the device-lost fault fails it.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    SimpleStream s_init, s_slow, s_fail, s_late_lbl;
    init_label_stream(&s_init, 0x8000005000ull, 22);
    init_disp_stream(&s_slow, pipe);
    init_disp_stream(&s_fail, pipe);
    init_label_stream(&s_late_lbl, 0x8000005000ull, 88);
    _Atomic uint32_t late_lbl_done = 0;
    s_late_lbl.s.done = on_stream_done_inc;
    s_late_lbl.s.ctx = &late_lbl_done;

    assert(execSubmit(e, 0, &s_init.s) != 0);
    wait_log_count(&d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execWaitTicket(e, 1);
    uint64_t lt0 = 0, lv0 = 0;
    assert(execDebugLabelInfo(e, 0x8000005000ull, &lt0, &lv0) == 1 && lt0 == 1 && lv0 == 22);

    assert(execSubmit(e, 0, &s_slow.s) != 0);
    assert(execSubmit(e, 1, &s_fail.s) != 0);
    wait_log_count(&d, 3);

    OpsFailHookCtx late_hook = { .e = e, .fail_ticket = 3, .trigger_on_ticket = 4, .fired = 0 };
    pthread_mutex_lock(&d.mu);
    d.before_commit_try_hook = on_before_commit_fail_prior_ticket;
    d.before_commit_try_ctx = &late_hook;
    pthread_mutex_unlock(&d.mu);

    R6ConvCommitRec conv_rec = { .calls = 0, .ticket = 999ull };
    GpuConvertJob job = {.texture = tex, .va = 0x8000000000ull, .bytes = 4096};
    uint64_t f_due_cell = 0;
    ExecFence *f_due_race = execFence(e, &f_due_cell);

    // Enqueue MAINT CONVERT (opens ticket 4 with touched_maint=1), LABEL 88 (joins ticket 4),
    // and MAINT SIGNAL (queue[MAINT].ticket == 0 <= ended == 1).
    // When SIGNAL dequeues, run_batched flushes ticket 4 -> before_commit_try_hook fails ticket 3
    // -> execCommitTryBegin refuses ticket 4 -> run_batched immediately enters due with submit_halted==1.
    uint64_t due_before = execDebugDueCount(e);
    execBatchBegin(e);
    execConvertAsync(e, &job, 1, on_r6_conv_commit_rec, &conv_rec);
    assert(execSubmit(e, 0, &s_late_lbl.s) != 0);
    execSignalMaint(e, f_due_race, 42);
    execBatchEnd(e);

    // Wait until abort_ticket, the stream's done and due() have finished.
    for (int tries = 0; tries < 500 && (atomic_load_explicit(&d.abort_ticket_calls, memory_order_acquire) == 0u ||
                                        atomic_load_explicit(&late_lbl_done, memory_order_acquire) == 0u ||
                                        execDebugDueCount(e) <= due_before); tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(atomic_load_explicit(&late_hook.fired, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&d.abort_ticket_calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&conv_rec.calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&conv_rec.ticket, memory_order_acquire) == 0ull);
    assert(atomic_load_explicit(&late_lbl_done, memory_order_acquire) == 1u);
    assert(execDebugDueCount(e) == due_before + 1u); // Proves q=3 SIGNAL actually ran through due().

    // execFinish() is called here while ticket 2 is in flight: without due()'s check ready(e) would take f_due_race (ticket 0 <= ended 1) and set
    // f_due_cell = 42 right here.
    execFinish(e);
    wait_active_finish_idle(&d);
    pthread_mutex_lock(&d.mu);
    uint32_t nlog_mid = d.nlog;
    pthread_mutex_unlock(&d.mu);
    assert(nlog_mid == 3); // Ticket 4 vetoed atomically by execCommitTryBegin().
    assert(execEnded(e) == 1 && !execIsDead(e));
    uint64_t lt_mid = 0, lv_mid = 0;
    assert(execDebugLabelInfo(e, 0x8000005000ull, &lt_mid, &lv_mid) == 1 && lt_mid == 1 && lv_mid == 22);
    assert(__atomic_load_n(&f_due_cell, __ATOMIC_ACQUIRE) == 0);

    // Complete ticket 2 -> ordered retirement (2,0) -> (3,1) -> device-lost fails f_due_race.
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execDrain(e);
    wait_active_finish_idle(&d);

    pthread_mutex_lock(&d.mu);
    uint32_t nlog_end = d.nlog;
    uint32_t nended_end = d.nended;
    uint64_t et0 = d.ended_tickets[0], et1 = d.ended_tickets[1], et2 = d.ended_tickets[2];
    int ef0 = d.ended_failed[0], ef1 = d.ended_failed[1], ef2 = d.ended_failed[2];
    pthread_mutex_unlock(&d.mu);
    assert(nlog_end == 3);
    assert(execEnded(e) == 4);
    assert(nended_end == 3);
    assert(et0 == 1 && ef0 == 0);
    assert(et1 == 2 && ef1 == 0);
    assert(et2 == 3 && ef2 == 1);
    assert(execIsDead(e) != 0);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 1u);
    assert(strstr(d.fault_msg, "ticket 3: late race before enqueue") != NULL);
    assert(__atomic_load_n(&f_due_cell, __ATOMIC_ACQUIRE) == 0);
    assert(execFenceFailed(f_due_race, 42) != 0);
    execDestroy(e);
  }
  printf("PASS test_failed_ticket_halts_submission_preserving_ordered_retire\n");
}

// Test 34: where conversions run: on the title queue that causes them, DirectStorage's on MAINT with execSignalMaint, synchronous reads and
// conversions on MAINT while all title queues are held, and no unrelated MAINT work in due().
typedef struct {
  _Atomic uint32_t magic;
  _Atomic int ran;
} Step12CancelProbe;

static void on_step12_cancel_done(ExecStream *s, void *ctx) {
  (void)s;
  Step12CancelProbe *p = (Step12CancelProbe *)ctx;
  struct timespec ts = {0, 300000}; // 300 us window to expose premature execDrain() return
  nanosleep(&ts, NULL);
  atomic_store_explicit(&p->magic, 0xCAFEBABEu, memory_order_release);
  atomic_store_explicit(&p->ran, 1, memory_order_release);
}

static void on_step12_map_noop(void *ctx) {
  _Atomic int *done = (_Atomic int *)ctx;
  atomic_store_explicit(done, 1, memory_order_release);
}

static void test_step12_explicit_conversion_homes_and_maint_signal(void) {
  // 34a: Causing-queue FIFO conversion (execConvertOnQueue) on multi-HW exec.
  {
    MockDev d;
    Exec *e = make_exec(&d, 2, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    SimpleStream s_boot, s_q1;
    init_disp_stream(&s_boot, pipe);
    init_disp_stream(&s_q1, pipe);

    // Bootstrap ticket 1 so e->committed > 0 and q=1 routes compute to hw=1.
    assert(execSubmit(e, 0, &s_boot.s) != 0);
    execDrain(e);
    assert(d.nlog == 1);

    uint64_t f0_cell = 0, f1_cell = 0;
    ExecFence *f0 = execFence(e, &f0_cell);
    ExecFence *f1 = execFence(e, &f1_cell);
    GpuConvertJob j0 = {.texture = tex, .va = 0x8000000000ull, .bytes = 4096};
    GpuConvertJob j1 = {.texture = tex, .va = 0x8000001000ull, .bytes = 4096};

    // Hold q=0 on WAIT(f0, 1); queue a conversion onto q=0 behind that wait.
    // Concurrently queue a conversion + compute submission + signal onto q=1.
    execWait(e, 0, f0, 1);
    execConvertAsyncOnQueue(e, 0, &j0, 1, NULL, NULL);
    execConvertAsyncOnQueue(e, 1, &j1, 1, NULL, NULL);
    assert(execSubmit(e, 1, &s_q1.s) != 0);
    execSignal(e, 1, f1, 1);

    // Wait for q=1's signal to complete while q=0 stays held.
    for (int tries = 0; tries < 500 && __atomic_load_n(&f1_cell, __ATOMIC_ACQUIRE) < 1; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(__atomic_load_n(&f1_cell, __ATOMIC_ACQUIRE) == 1);
    assert(__atomic_load_n(&f0_cell, __ATOMIC_ACQUIRE) == 0);
    // Exactly q=1's conversion ran (q=0's conversion stayed FIFO behind q=0's WAIT!).
    assert(execCount(e).converts == 1u);
    pthread_mutex_lock(&d.mu);
    // Queue 1's own convert stays on hw=1 with its compute work and does not make hw=0 wait for hw=1.
    assert(d.nlog >= 2);
    for (uint32_t k = 1; k < d.nlog; k++) {
      assert(d.log[k].hw == 1);
    }
    pthread_mutex_unlock(&d.mu);

    // Unblock q=0 -> q=0's conversion now runs.
    execFenceSet(f0, 1);
    execDrain(e);
    assert(execCount(e).converts == 2u);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    execDestroy(e);
  }

  // 34b: DirectStorage MAINT conversion -> execSignalMaint + zero unrelated MAINT coupling in due().
  {
    MockDev d;
    Exec *e = make_exec(&d, 2, 1); // manual completions so we can verify ticket ordering precisely
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    SimpleStream s_boot, s_after_ds;
    init_disp_stream(&s_boot, pipe);
    init_disp_stream(&s_after_ds, pipe);

    assert(execSubmit(e, 0, &s_boot.s) != 0);
    wait_log_count(&d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);

    uint64_t f_ds_cell = 0, f_indep_cell = 0;
    ExecFence *f_ds = execFence(e, &f_ds_cell);
    ExecFence *f_indep = execFence(e, &f_indep_cell);
    GpuConvertJob j_ds = {.texture = tex, .va = 0x8000002000ull, .bytes = 4096};
    GpuConvertJob j_ds2 = {.texture = tex, .va = 0x8000003000ull, .bytes = 4096};

    // q=1 (COMPUTE hw=1) waits on DirectStorage fence f_ds >= 1, then runs s_after_ds.
    execWait(e, 1, f_ds, 1);
    assert(execSubmit(e, 1, &s_after_ds.s) != 0);
    // Queue DirectStorage conversion on MAINT followed by execSignalMaint(f_ds, 1).
    execBatchBegin(e);
    execConvert(e, &j_ds, 1);
    execSignalMaint(e, f_ds, 1);
    execBatchEnd(e);

    // Wait for both ticket 2 (MAINT convert on hw=0) and ticket 3 (q=1 compute on hw=1) to commit.
    wait_log_count(&d, 3);
    pthread_mutex_lock(&d.mu);
    assert(d.log[1].hw == 0 && d.log[1].ticket == 2);
    assert(d.log[2].hw == 1 && d.log[2].ticket == 3);
    // Explicit fence sync edge: q=1 waits on MAINT's conversion ticket 2 without need_lane/sync_arrival.
    assert(d.log[2].wait_ev[0] >= 2);
    pthread_mutex_unlock(&d.mu);

    // Unrelated title queue q=2 (idle, q2->ticket == 0 <= ended == 1) signals f_indep=7 while
    // MAINT's ticket 2 is still in flight: due() must not block q=2 behind unrelated MAINT.
    execSignal(e, 2, f_indep, 7);
    for (int tries = 0; tries < 500 && __atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) < 7; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(__atomic_load_n(&f_indep_cell, __ATOMIC_ACQUIRE) == 7);
    assert(__atomic_load_n(&f_ds_cell, __ATOMIC_ACQUIRE) == 0);

    // Now queue a second MAINT conversion + signal 2 + 0-job follow-up signal 3 on MAINT.
    execConvert(e, &j_ds2, 1);
    execSignalMaint(e, f_ds, 2);
    execSignalMaint(e, f_ds, 3);
    wait_log_count(&d, 4); // ticket 4 = j_ds2

    // Complete tickets 2 & 3 -> f_ds reaches 1, must not jump to 3 while ticket 4 (j_ds2) is in flight.
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    for (int tries = 0; tries < 500 && __atomic_load_n(&f_ds_cell, __ATOMIC_ACQUIRE) < 1; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    execFinish(e);
    wait_active_finish_idle(&d);
    assert(__atomic_load_n(&f_ds_cell, __ATOMIC_ACQUIRE) == 1);

    // Complete ticket 4 (j_ds2) -> f_ds now advances through 2 to 3.
    execTicketEnded(e, 4, 0, NULL, 0, 0);
    execDrain(e);
    assert(__atomic_load_n(&f_ds_cell, __ATOMIC_ACQUIRE) == 3);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    execDestroy(e);
  }

  // 34c: Sync MAINT convert (execConvertSync) + read (execReadTexture) with all title queues held
  // and zero new title submissions.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle tex = make_tex(e);
    uint64_t f_hold_cell = 0;
    ExecFence *f_hold = execFence(e, &f_hold_cell);
    for (uint32_t q = 0; q < 4; q++) execWait(e, q, f_hold, 1);

    GpuConvertJob j_sync = {.texture = tex, .va = 0x8000004000ull, .bytes = 4096};
    uint64_t t_sync = execConvertSync(e, &j_sync, 1);
    assert(t_sync >= 1 && execEnded(e) >= t_sync);

    uint32_t reg[6] = {0, 0, 0, 4, 4, 1};
    uint8_t out_px[64];
    memset(out_px, 0xAB, sizeof out_px);
    assert(execReadTexture(e, tex, 0, 0, reg, out_px, sizeof out_px) == 1);
    assert(out_px[0] == 0);

    execFenceSet(f_hold, 1);
    execDrain(e);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    execDestroy(e);
  }

  // 34d: execConvertAsyncOnQueue exact ticket + invalid queue refusal (MAPS/MAINT rejected).
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    d.expect_fault = 1;
    ExecHandle tex = make_tex(e);
    GpuConvertJob j = {.texture = tex, .va = 0x8000005000ull, .bytes = 4096};
    R6ConvCommitRec r_ok = {0}, r_bad1 = { .ticket = 999ull }, r_bad2 = { .ticket = 999ull };

    execConvertAsyncOnQueue(e, 1, &j, 1, on_r6_conv_commit_rec, &r_ok);
    execDrain(e);
    assert(atomic_load_explicit(&r_ok.calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&r_ok.ticket, memory_order_acquire) >= 1ull);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);

    execConvertAsyncOnQueue(e, EXEC_MAPS_QUEUE, &j, 1, on_r6_conv_commit_rec, &r_bad1);
    execConvertAsyncOnQueue(e, EXEC_MAINT_QUEUE, &j, 1, on_r6_conv_commit_rec, &r_bad2);
    assert(atomic_load_explicit(&r_bad1.calls, memory_order_acquire) == 1u &&
           atomic_load_explicit(&r_bad1.ticket, memory_order_acquire) == 0ull);
    assert(atomic_load_explicit(&r_bad2.calls, memory_order_acquire) == 1u &&
           atomic_load_explicit(&r_bad2.ticket, memory_order_acquire) == 0ull);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 2u);
    execDestroy(e);
  }

  printf("PASS test_step12_explicit_conversion_homes_and_maint_signal\n");
}

// Test 35: 16 queues each keep a MAPS slot, execEndedOk() only grows, and execDrain() must not return while cancel callbacks still run after a lost
// device (address and thread sanitizer).
static void test_step12a_maps_reservation_ended_ok_and_cancel_drain_race(void) {
  // 35a: 16-queue Exec reserves slot 15 (MAPS) from non-map title ops.
  {
    MockDev d;
    Exec *e = make_exec_flags_q(&d, 16u, 1u, 0, EXEC_CHECK_FATAL);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_disp;
    init_disp_stream(&s_disp, pipe);
    uint64_t f_cell = 0;
    ExecFence *f = execFence(e, &f_cell);

    // Slot 14 is the highest valid title queue; slot 15 is reserved for MAPS map-only streams.
    assert(execSubmit(e, 14, &s_disp.s) != 0);
    execDrain(e);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    uint32_t commits_before = d.nlog;

    assert(execSubmit(e, EXEC_MAPS_QUEUE, &s_disp.s) == 0);
    execWait(e, EXEC_MAPS_QUEUE, f, 1);
    execSignal(e, EXEC_MAPS_QUEUE, f, 1);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 3u);
    assert(d.nlog == commits_before);

    // execMapAsync on MAPS still works cleanly.
    _Atomic int map_done = 0;
    ExecMap m = {.va = 0x8000010000ull, .first_page = 0, .pages = 1};
    assert(execMapAsync(e, &m, 1, NULL, 1, on_step12_map_noop, &map_done) == 1);
    execDrain(e);
    assert(atomic_load_explicit(&map_done, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 3u);
    execDestroy(e);
  }

  // 35b: execEndedOk() never advances past the first failed GPU ticket.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 1);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s1, s2, s3;
    init_disp_stream(&s1, pipe); s1.s.flags = EXEC_ORDER_TOTAL;
    init_disp_stream(&s2, pipe); s2.s.flags = EXEC_ORDER_TOTAL;
    init_disp_stream(&s3, pipe); s3.s.flags = EXEC_ORDER_TOTAL;
    assert(execSubmit(e, 0, &s1.s) != 0);
    wait_log_count(&d, 1);
    assert(execSubmit(e, 0, &s2.s) != 0);
    wait_log_count(&d, 2);
    assert(execSubmit(e, 0, &s3.s) != 0);
    wait_log_count(&d, 3);

    execTicketEnded(e, 1, 0, NULL, 0, 0);
    for (int tries = 0; tries < 500 && execEnded(e) < 1; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(execEnded(e) == 1 && execEndedOk(e) == 1 && !execHasFailure(e));

    execTicketEnded(e, 2, 1, "injected gpu err on ticket 2", 0, 0);
    assert(execHasFailure(e) == 1);
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execDrain(e);
    assert(execEnded(e) == 3);
    assert(execEndedOk(e) == 1);
    assert(execIsDead(e) != 0);
    execDestroy(e);
  }

  // 35c: Cancel-loop busy/idle guard on device loss (ASan+TSan UAF/race proof).
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 1);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s_fail;
    init_disp_stream(&s_fail, pipe);
    assert(execSubmit(e, 0, &s_fail.s) != 0);
    wait_log_count(&d, 1);

    // Queue WAIT(f_block, 1) + 16 streams with heap-allocated probes that sleep 300 us in done().
    uint64_t f_block_cell = 0;
    ExecFence *f_block = execFence(e, &f_block_cell);
    execWait(e, 0, f_block, 1);
    enum { N_CANCEL = 16 };
    Step12CancelProbe *probes = calloc(N_CANCEL, sizeof *probes);
    SimpleStream *streams = calloc(N_CANCEL, sizeof *streams);
    assert(probes && streams);
    for (uint32_t k = 0; k < N_CANCEL; k++) {
      init_disp_stream(&streams[k], pipe);
      streams[k].s.done = on_step12_cancel_done;
      streams[k].s.ctx = &probes[k];
      assert(execSubmit(e, 0, &streams[k].s) != 0);
    }

    // Ticket 1 fails -> the device is lost -> the worker runs the cancel callbacks under e->busy=1. All 16 must have ended before execDrain()
    // returns; then their memory is poisoned and freed.
    execTicketEnded(e, 1, 1, "cancel drain race stress", 0, 0);
    execDrain(e);
    for (uint32_t k = 0; k < N_CANCEL; k++) {
      assert(atomic_load_explicit(&probes[k].ran, memory_order_acquire) == 1);
      assert(atomic_load_explicit(&probes[k].magic, memory_order_acquire) == 0xCAFEBABEu);
    }
    memset(probes, 0xDD, N_CANCEL * sizeof *probes);
    free(probes);
    free(streams);
    execDestroy(e);
  }

  printf("PASS test_step12a_maps_reservation_ended_ok_and_cancel_drain_race\n");
}

typedef struct {
  _Atomic int calls;
  _Atomic int ok;
  _Atomic uint64_t ticket;
} Step12MapExRec;
static void on_step12_map_ex(void *ctx, int ok, uint64_t ticket) {
  Step12MapExRec *r = (Step12MapExRec *)ctx;
  atomic_store_explicit(&r->ok, ok, memory_order_release);
  atomic_store_explicit(&r->ticket, ticket, memory_order_release);
  atomic_fetch_add_explicit(&r->calls, 1, memory_order_acq_rel);
}

typedef struct {
  Exec *exec;
  int *count, order;
  uint64_t ticket;
} PageDone;
static void page_done(void *ctx) {
  PageDone *p = ctx;
  assert((*p->count)++ == p->order);
  p->ticket = execCommitted(p->exec);
}

__attribute__((noinline)) static void test_async_fresh_map_prefix(void) {
  // Disjoint fresh pages retain both sides of the sparse synchronization edge.
  // Conflicting pages, remaps, unmaps and status-bearing edits stay separate.
  enum { FRESH, SAME_VA, SAME_PAGE, REMAP, UNMAP, REFUSE, EXACT_TICKET, TAPPED, CONVERSIONS, CLOSE_GATE };
  for (int mode = FRESH; mode <= CLOSE_GATE; mode++) {
    MockDev d;
    Exec *e = make_exec_flags(&d, EXEC_HW_QUEUES, 0, 0);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream before, after;
    init_disp_stream(&before, pipe);
    init_disp_stream(&after, pipe);
    assert(execSubmit(e, 0, &before.s));
    execDrain(e);
    assert(execSubmit(e, 1, &before.s));
    execDrain(e);
    assert(d.nlog == 2 && d.log[1].hw == 1);
    execGate(e, 1);
    int count = 0;
    PageDone done[2] = {{e, &count, 0, 0}, {e, &count, 1, 0}};
    ExecMap a = {MOCK_FRESH_BASE, 0, 1}, b = {MOCK_FRESH_BASE + MEM_PAGE, 0, 1};
    uint32_t pa = 1, pb = 2;
    if (mode == SAME_VA) b.va = a.va;
    if (mode == SAME_PAGE) pb = pa;
    if (mode == REMAP) b.va = MEM_LO + MEM_PAGE;
    if (mode == UNMAP) pb = MEM_NONE;
    if (mode == REFUSE) { pb = MOCK_BAD_PAGE; d.expect_fault = 1; }
    MapTapSync sync = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
    MapTapRec tap = {.e = e, .sync = &sync};
    if (mode == CLOSE_GATE) g_mem.gate_on_pair = e;
    if (mode == CONVERSIONS) {
      g_mem.force_noop_map_barrier = 1;
      d.mapped_job_tex = make_tex(e);
    }
    if (mode == TAPPED) {
      d.mapped_job_tex = make_tex(e);
      execSetMapConvertTap(e, map_tap_cb, &tap);
    }
    Step12MapExRec r = {0};
    assert(execMapAsync(e, &a, 1, &pa, 1, page_done, &done[0]));
    if (mode == EXACT_TICKET) assert(execMapAsyncEx(e, &b, 1, &pb, 1, on_step12_map_ex, &r));
    else assert(execMapAsync(e, &b, 1, &pb, 1, page_done, &done[1]));
    assert(execSubmit(e, 1, &after.s));
    execGate(e, 0);
    if (mode == CLOSE_GATE) {
      assert(wait_log_count_timeout(&d, 3, 3000));
      assert(execQueuedCount(e) == 2); // the second map and the consumer
      execGate(e, 0);
    }
    execDrain(e);
    if (mode == CONVERSIONS) assert(d.mapped_jobs_emitted == 2);
    // P2 narrowing splits a run that emits jobs: edit ticket, then an all-HW jobs ticket.
    const uint32_t split = mode == CONVERSIONS;
    assert(count == (mode == EXACT_TICKET ? 1 : 2) && done[0].ticket == 3 + split);
    if (mode == TAPPED) {
      execSetMapConvertTap(e, NULL, NULL);
      assert(tap.calls == 2 && tap.subs[0] == 1 && tap.subs[1] == 2);
      assert(tap.vas[0] == a.va && tap.vas[1] == b.va);
    }
    pthread_mutex_destroy(&sync.mu);
    pthread_cond_destroy(&sync.cv);
    const int one_ticket = mode == FRESH || mode == REFUSE || mode == CONVERSIONS;
    if (mode == EXACT_TICKET) assert(r.calls == 1 && r.ok && r.ticket == 4);
    else assert(done[1].ticket == (one_ticket ? 3u + split : 4u));
    assert(g_mem.applied_edits == (mode == REFUSE ? 1u : 2u));
    assert(g_mem.canceled_edits == (mode == CLOSE_GATE ? 2u : mode == REFUSE ? 1u : 0u));
    assert(g_mem.map_submit_calls == (one_ticket ? 1u : 2u));
    ExecP2Stats ps;
    execP2Stats(e, &ps);
    assert(ps.map_tickets == (one_ticket && mode != REFUSE ? 1u : 2u));
    if (mode == TAPPED) {
      // A tapped run: every MAPS edit ticket drains hw1/hw2 into hw0 before memGpuSubmit.
      assert(d.log[2].hw == 0 && d.log[2].barrier == (mode != CONVERSIONS) && g_mem.map_sync_hw_before_submit);
      assert(d.last_sync_wait[1] >= 2 && d.log[2].wait_ev[1] == 2);
      assert(ps.map_narrowed == 0 && ps.map_fallback_mode == ps.map_tickets);
    } else {
      // Fresh pages: the edit ticket does not join hw1; the hw1 consumer still
      // waits on the edit ticket (asserted below for every mode).
      const int live = mode == REMAP || mode == UNMAP; // second ticket falls back
      assert(d.log[2].hw == 0 && d.log[2].barrier == (mode != CONVERSIONS) && d.log[2].wait_ev[1] == 0);
      assert(ps.map_narrowed == ps.map_tickets - (uint64_t)live && ps.map_fallback_live == (uint64_t)live);
      assert(ps.map_fallback_mode == 0 && ps.map_jobs_split == split);
      if (live) assert(d.log[3].hw == 0 && d.log[3].wait_ev[1] == 2 && g_mem.map_sync_hw_before_submit);
      else assert(!g_mem.map_sync_hw_before_submit && d.last_sync_wait[1] == 0);
      // A split jobs ticket re-joins every HW queue before it converts.
      if (split) assert(d.log[3].hw == 0 && d.log[3].wait_ev[1] == 2 && d.log[3].barrier == 0);
    }
    assert(d.fault_count == (mode == REFUSE ? 1u : 0u));
    assert(d.nlog == g_mem.map_submit_calls + 3 + split);
    assert(d.log[d.nlog - 1].hw == 1 && d.log[d.nlog - 1].wait_ev[0] == d.nlog - 1);
    assert(!d.dag_violation);
    execDestroy(e);
  }
  // Fill the bounded prefix. A trailing single page with a backlog must make
  // progress on its own, even when the producer sends nothing else.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream work[4];
    for (uint32_t j = 0; j < 4; j++) {
      init_disp_stream(&work[j], pipe);
      assert(execSubmit(e, 0, &work[j].s));
      assert(wait_log_count_timeout(&d, j + 1, 3000));
    }
    execGate(e, 1);
    int count = 0;
    PageDone done[33];
    for (int j = 0; j < 33; j++) {
      ExecMap m = {MOCK_FRESH_BASE + j * MEM_PAGE, 0, 1};
      uint32_t page = 1u + j;
      done[j] = (PageDone){e, &count, j, 0};
      assert(execMapAsync(e, &m, 1, &page, 1, page_done, &done[j]));
    }
    assert(execQueuedCount(e) == 33);
    execGate(e, 0);
    assert(wait_log_count_timeout(&d, 6, 3000));
    for (uint32_t t = 1; t <= 6; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
    execDrain(e);
    assert(count == 33 && d.nlog == 6 && !execQueuedCount(e));
    assert(g_mem.applied_edits == 33 && g_mem.map_submit_calls == 2);
    for (int j = 0; j < 33; j++) assert(done[j].ticket == (j < 32 ? 5u : 6u));
    assert(!d.fault_count && !d.dag_violation);
    execDestroy(e);
  }
  // A title dispatch between two MAPS requests must still see just the first.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
    SimpleStream work;
    init_disp_stream(&work, make_compute_pipe(e));
    ExecMap a = {MOCK_FRESH_BASE, 0, 1}, b = {MOCK_FRESH_BASE + MEM_PAGE, 0, 1};
    uint32_t pa = 1, pb = 2;
    execGate(e, 1);
    assert(execMapAsync(e, &a, 1, &pa, 1, NULL, NULL));
    assert(execSubmit(e, 1, &work.s));
    assert(execMapAsync(e, &b, 1, &pb, 1, NULL, NULL));
    execGate(e, 0);
    execDrain(e);
    assert(d.nlog == 3 && d.log[1].hw == 1 && d.log[1].wait_ev[0] == 1);
    // The second fresh edit does not join the hw1 dispatch.
    assert(d.log[2].hw == 0 && d.log[2].wait_ev[1] == 0 && d.last_sync_wait[1] == 0);
    assert(!d.fault_count && !d.dag_violation);
    execDestroy(e);
  }
  printf("PASS test_async_fresh_map_prefix\n");
}

// Test 36: 36a: the SIGNAL of an idle title queue must not overtake a global publication whose batch is still open (ticketDidGlobalSync, set by
// take_global_sync). 36b: a failed CONVERT invalidates the next SUBMIT that uses it and fails the SIGNAL; a queue with dep_failed skips its CONVERT;
// a failed CONVERT on MAINT fails the next execSignalMaint and not the one after; execSignalMaint returns 0 on a dead exec. 36c: MAINT CONVERT ->
// title SUBMIT is ordered by need_maint_seq and never holds up a SIGNAL. 36d: execMapAsyncEx gives each request its own (ok, ticket).
__attribute__((noinline))
static void test_step12_r2_b1_b2_b3_b7_regressions(void) {
  // 36a: an open MAINT conversion batch sets mid_ticket_global_sync_flag (did_global_sync_cur=1);
  // idle title queue Q0 SIGNAL must flush the open batch and wait for that ticket.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 1); // manual completions
    ExecHandle tex = make_tex(e);
    uint64_t f_pub_cell = 0;
    ExecFence *f_pub = execFence(e, &f_pub_cell);
    GpuConvertJob j_upg = {.texture = tex, .va = 0x8000020000ull, .bytes = 4096};

    atomic_store_explicit(&d.mid_ticket_global_sync_flag, 1, memory_order_release);
    execBatchBegin(e);
    execConvert(e, &j_upg, 1); // encodes into open batch and sets did_global_sync_cur = 1
    // Enqueue idle Q0 SIGNAL while batch is open.
    execSignal(e, 0, f_pub, 1);
    execBatchEnd(e);

    // Wait for ticket 1 (the flushed MAINT conversion with global pub) to commit.
    wait_log_count(&d, 1);
    // Give exec's loop/finish a moment to deliver any spurious immediate signal.
    struct timespec ts = {0, 10000000};
    nanosleep(&ts, NULL);
    // f_pub must not fire while ticket 1, which carries the publication, is in flight.
    assert(__atomic_load_n(&f_pub_cell, __ATOMIC_ACQUIRE) == 0);
    // Complete ticket 1 -> f_pub now advances to 1.
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    assert(__atomic_load_n(&f_pub_cell, __ATOMIC_ACQUIRE) == 1);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    execDestroy(e);
  }

  // 36b: failed conversions on a title queue and on MAINT, and what execSignalMaint returns.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    d.expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    GpuConvertJob j_bad = {.texture = tex, .va = 0x8000021000ull, .bytes = 4096};
    GpuConvertJob j_dep = {.texture = tex, .va = 0x8000022000ull, .bytes = 4096};
    SimpleStream s_after_bad;
    init_disp_stream(&s_after_bad, pipe);

    uint64_t f_q1_cell = 0, f_ds1_cell = 0, f_ds2_cell = 0;
    ExecFence *f_q1 = execFence(e, &f_q1_cell);
    ExecFence *f_ds1 = execFence(e, &f_ds1_cell);
    ExecFence *f_ds2 = execFence(e, &f_ds2_cell);

    // 1. Failed CONVERT on Q1 invalidates following consuming SUBMIT on Q1 & fails Q1 SIGNAL.
    // 2. Q2 WAIT(f_q1, 1) becomes dep_failed -> Q2 CONVERT is invalidated without running dev.jobs.
    atomic_store_explicit(&d.fail_next_jobs, 1, memory_order_release);
    uint64_t ops_before = d.ops_seen;
    execConvertAsyncOnQueue(e, 1, &j_bad, 1, NULL, NULL);
    assert(execSubmit(e, 1, &s_after_bad.s) != 0);
    execSignal(e, 1, f_q1, 1);
    execWait(e, 2, f_q1, 1);
    execConvertAsyncOnQueue(e, 2, &j_dep, 1, NULL, NULL);
    execDrain(e);
    assert(d.ops_seen == ops_before); // s_after_bad was invalidated, never ran.
    assert(execFenceFailed(f_q1, 1) == 1);
    assert(execCount(e).converts == 0u); // j_dep was invalidated by dep_failed, never ran.
    assert(execFaultCounts(e).dep_invalidated >= 2u);

    // 3. Failed MAINT CONVERT fails following execSignalMaint(f_ds1, 1); next independent signal succeeds.
    atomic_store_explicit(&d.fail_next_jobs, 1, memory_order_release);
    execConvert(e, &j_bad, 1);
    assert(execSignalMaint(e, f_ds1, 1) == 1);
    assert(execSignalMaint(e, f_ds2, 1) == 1);
    execDrain(e);
    assert(execFenceFailed(f_ds1, 1) == 1);
    assert(execFenceFailed(f_ds2, 1) == 0);
    assert(__atomic_load_n(&f_ds2_cell, __ATOMIC_ACQUIRE) == 1);

    // 4. Dead executor -> execSignalMaint returns 0 (refused).
    execFault(e, "device-lost", "test dead execSignalMaint");
    assert(execSignalMaint(e, f_ds2, 2) == 0);
    execDestroy(e);
  }

  // 36c: MAINT CONVERT -> title SUBMIT is ordered by need_maint_seq while the SIGNAL is not held up.
  {
    MockDev d;
    Exec *e = make_exec(&d, 2, 1);
    ExecHandle pipe = make_compute_pipe(e);
    ExecHandle tex = make_tex(e);
    SimpleStream s_boot, s_read;
    init_disp_stream(&s_boot, pipe);
    init_disp_stream(&s_read, pipe);
    assert(execSubmit(e, 0, &s_boot.s) != 0);
    wait_log_count(&d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);

    GpuConvertJob j_m = {.texture = tex, .va = 0x8000023000ull, .bytes = 4096};
    uint64_t f_sig_cell = 0;
    ExecFence *f_sig = execFence(e, &f_sig_cell);
    execBatchBegin(e);
    execConvert(e, &j_m, 1);              // MAINT maint_seq = 1
    assert(execSubmit(e, 1, &s_read.s) != 0); // Q1 hw=1 need_maint_seq = 1 -> must wait for MAINT ticket 2.
    execSignal(e, 2, f_sig, 5);           // Idle Q2 SIGNAL -> must not wait for MAINT.
    execBatchEnd(e);

    wait_log_count(&d, 3);
    pthread_mutex_lock(&d.mu);
    assert(d.log[1].hw == 0 && d.log[1].ticket == 2); // MAINT convert ran first on hw=0
    assert(d.log[2].hw == 1 && d.log[2].ticket == 3); // Q1 compute ran second on hw=1
    assert(d.log[2].wait_ev[0] >= 2);                 // explicit sync on MAINT ticket 2
    pthread_mutex_unlock(&d.mu);
    for (int tries = 0; tries < 500 && __atomic_load_n(&f_sig_cell, __ATOMIC_ACQUIRE) < 5; tries++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(__atomic_load_n(&f_sig_cell, __ATOMIC_ACQUIRE) == 5);
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execDrain(e);
    assert(atomic_load_explicit(&d.fault_count, memory_order_acquire) == 0u);
    execDestroy(e);
  }

  // 36d: execMapAsyncEx gives each request (ok, ticket), on success and when refused.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    d.expect_fault = 1;
    Step12MapExRec r_ok = {0}, r_bad = {0};
    ExecMap m_ok = {.va = 0x8000030000ull, .first_page = 0, .pages = 1};
    assert(execMapAsyncEx(e, &m_ok, 1, NULL, 1, on_step12_map_ex, &r_ok) == 1);
    execDrain(e);
    assert(atomic_load_explicit(&r_ok.calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&r_ok.ok, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&r_ok.ticket, memory_order_acquire) == 1ull);

    // Refused before the commit (unaligned VA) -> (ok=0, ticket=0).
    ExecMap m_unalign = {.va = 0x8000030001ull, .first_page = 0, .pages = 1};
    Step12MapExRec r_pre = {0};
    assert(execMapAsyncEx(e, &m_unalign, 1, NULL, 1, on_step12_map_ex, &r_pre) == 1);
    execDrain(e);
    assert(atomic_load_explicit(&r_pre.calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&r_pre.ok, memory_order_acquire) == 0);
    assert(atomic_load_explicit(&r_pre.ticket, memory_order_acquire) == 0ull);

    // Failed after a commit: mapped_job_tex with fail_next_jobs: map_run commits ticket 2 for the page edit before it returns 0. The caller must get
    // (ok=0, ticket=2), so that it keeps the memory back and knows which ticket to wait for.
    d.mapped_job_tex = make_tex(e);
    atomic_store_explicit(&d.fail_next_jobs, 1, memory_order_release);
    assert(execMapAsyncEx(e, &m_ok, 1, NULL, 1, on_step12_map_ex, &r_bad) == 1);
    execDrain(e);
    assert(atomic_load_explicit(&r_bad.calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&r_bad.ok, memory_order_acquire) == 0);
    assert(atomic_load_explicit(&r_bad.ticket, memory_order_acquire) == 2ull);
    execDestroy(e);
  }

  printf("PASS test_step12_r2_b1_b2_b3_b7_regressions\n");
}

// Test 37: 37a: which fence a failure on MAINT reaches: (i) a failed execConvertMaintUpload without a signal never reaches an unrelated
// execSignalMaint of DirectStorage; (ii) two failed DirectStorage conversions in a row fail both their fences; (iii) a MAINT signal of an earlier
// reset_seq does not clear the failure for a live one; (iv) with submit_halted execSignalMaint returns 0. 37b: a failed upload on MAINT invalidates
// the title SUBMITs that need it (need_maint_seq) and not earlier ones. 37c: flushing the open batch T1 before a newly taken CONVERT (T2) is encoded
// must not stamp T2's conv_vas with T1 (the VA stays in use when T1 has ended and T2 has not), and a partly encoded one (!jok) stays in use until its
// batch ends. 37d: execMapAsyncEx with two maps, the first committed in T1 and the second failed, gives (ok=0, ticket=T1).
__attribute__((noinline))
static void test_step12_r3_b2_b3_b5_b7_regressions(void) {
  MockDev *dp = calloc(1, sizeof *dp);
  assert(dp != NULL);
  // 37a: exact MAINT failure attribution + submit_halted admission check.
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 1, 0);
    d->expect_fault = 1;
    ExecHandle tex = make_tex(e);
    GpuConvertJob j = {.texture = tex, .va = 0x8000040000ull, .bytes = 4096};

    // (i) Failed signalless execConvertMaintUpload does not poison unrelated DirectStorage execSignalMaint.
    uint64_t f_ds_cell = 0;
    ExecFence *f_ds = execFence(e, &f_ds_cell);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvertMaintUpload(e, &j, 1);
    execDrain(e);
    execConvert(e, &j, 1); // healthy DirectStorage convert
    assert(execSignalMaint(e, f_ds, 1) == 1);
    execDrain(e);
    assert(__atomic_load_n(&f_ds_cell, __ATOMIC_ACQUIRE) == 1);

    // (ii) Two consecutive failed DirectStorage converts before two MAINT signals -> both fail (no collapse).
    uint64_t f1_cell = 0, f2_cell = 0;
    ExecFence *f1 = execFence(e, &f1_cell), *f2 = execFence(e, &f2_cell);
    execBatchBegin(e);
    atomic_store_explicit(&d->fail_next_jobs, 2, memory_order_release);
    execConvert(e, &j, 1);
    assert(execSignalMaint(e, f1, 1) == 1);
    execConvert(e, &j, 1);
    assert(execSignalMaint(e, f2, 1) == 1);
    execBatchEnd(e);
    execDrain(e);
    assert(__atomic_load_n(&f1_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f2_cell, __ATOMIC_ACQUIRE) == 0);

    // (iii) Stale reset_seq MAINT signal must not clear failure for live MAINT signal.
    uint64_t f_stale_cell = 0, f_live_cell = 0;
    ExecFence *f_stale = execFence(e, &f_stale_cell), *f_live = execFence(e, &f_live_cell);
    execBatchBegin(e);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvert(e, &j, 1);
    assert(execSignalMaint(e, f_stale, 1) == 1);
    execFenceSet(f_stale, 0); // raises f_stale->reset_seq: the queued f_stale signal is out of date
    assert(execSignalMaint(e, f_live, 1) == 1);
    execBatchEnd(e);
    execDrain(e);
    assert(__atomic_load_n(&f_stale_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_live_cell, __ATOMIC_ACQUIRE) == 0);

    // Next healthy DirectStorage convert + signal still succeeds cleanly.
    uint64_t f_ok_cell = 0;
    ExecFence *f_ok = execFence(e, &f_ok_cell);
    execConvert(e, &j, 1);
    assert(execSignalMaint(e, f_ok, 1) == 1);
    execDrain(e);
    assert(__atomic_load_n(&f_ok_cell, __ATOMIC_ACQUIRE) == 1);

    // (v) "convert, convert, signal, signal", both conversions failed: each MAINT SIGNAL without an owner takes one failure, so f_cc1 and f_cc2 both
    // fail.
    uint64_t f_cc1_cell = 0, f_cc2_cell = 0;
    ExecFence *f_cc1 = execFence(e, &f_cc1_cell), *f_cc2 = execFence(e, &f_cc2_cell);
    execBatchBegin(e);
    atomic_store_explicit(&d->fail_next_jobs, 2, memory_order_release);
    execConvert(e, &j, 1);
    execConvert(e, &j, 1);
    assert(execSignalMaint(e, f_cc1, 1) == 1);
    assert(execSignalMaint(e, f_cc2, 1) == 1);
    execBatchEnd(e);
    execDrain(e);
    assert(__atomic_load_n(&f_cc1_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_cc2_cell, __ATOMIC_ACQUIRE) == 0);

    // (vi) DirectStorage pairs with owners (convertA fails, convertB is good, signalA, signalB): signalA fails from its own [sA, sA], signalB
    // succeeds from its own [sB, sB].
    uint64_t f_ownA_cell = 0, f_ownB_cell = 0;
    ExecFence *f_ownA = execFence(e, &f_ownA_cell), *f_ownB = execFence(e, &f_ownB_cell);
    execBatchBegin(e);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    uint64_t sA = execConvertMaintOwned(e, &j, 1);
    uint64_t sB = execConvertMaintOwned(e, &j, 1);
    assert(sA > 0 && sB > sA);
    assert(execSignalMaintOwned(e, f_ownA, 1, sA, sA) == 1);
    assert(execSignalMaintOwned(e, f_ownB, 1, sB, sB) == 1);
    execBatchEnd(e);
    execDrain(e);
    assert(__atomic_load_n(&f_ownA_cell, __ATOMIC_ACQUIRE) == 0);
    assert(__atomic_load_n(&f_ownB_cell, __ATOMIC_ACQUIRE) == 1);
    execDestroy(e);
  }
  // (vii) A failed eager writeback in the background, without a signal, reaches neither an unrelated DirectStorage fence nor a later title SUBMIT.
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 1, 0);
    d->expect_fault = 1;
    ExecHandle tex = make_tex(e);
    GpuConvertJob j = {.texture = tex, .va = 0x8000040000ull, .bytes = 4096};
    uint64_t f_bg_cell = 0;
    ExecFence *f_bg = execFence(e, &f_bg_cell);
    SimpleStream s_after_bg;
    init_disp_stream(&s_after_bg, make_compute_pipe(e));
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvertAsyncMaintBackground(e, &j, 1, NULL, NULL);
    execDrain(e);
    assert(execSignalMaint(e, f_bg, 1) == 1);
    assert(execSubmit(e, 0, &s_after_bg.s) != 0);
    execDrain(e);
    assert(__atomic_load_n(&f_bg_cell, __ATOMIC_ACQUIRE) == 1);
    assert(execFaultCounts(e).dep_invalidated == 0ull);
    execDestroy(e);
  }
  // 37a (iv): submit_halted -> execSignalMaint returns 0.
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 1, 1); // manual completions
    d->expect_fault = 1;
    SimpleStream s0; init_disp_stream(&s0, make_compute_pipe(e));
    uint64_t f_cell = 0;
    ExecFence *f = execFence(e, &f_cell);
    assert(execSubmit(e, 0, &s0.s) != 0);
    wait_log_count(d, 1);
    execTicketEnded(e, 1, 1, "forced GPU error -> submit_halted", 0, 0);
    for (int i = 0; i < 500 && !execHasFailure(e); i++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(execHasFailure(e) == 1);
    assert(execSignalMaint(e, f, 1) == 0);
    execDestroy(e);
  }

  // 37b: a failed upload on MAINT invalidates the title SUBMITs that need it (need_maint_seq) and leaves an earlier one (need_maint_seq < failed_seq)
  // alone.
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 1, 0);
    d->expect_fault = 1;
    ExecHandle pipe = make_compute_pipe(e), tex = make_tex(e);
    SimpleStream s_before, s_dep;
    init_disp_stream(&s_before, pipe);
    init_disp_stream(&s_dep, pipe);
    GpuConvertJob j = {.texture = tex, .va = 0x8000041000ull, .bytes = 4096};
    uint64_t f_before_cell = 0, f_dep_cell = 0;
    ExecFence *f_before = execFence(e, &f_before_cell), *f_dep = execFence(e, &f_dep_cell);

    execBatchBegin(e);
    assert(execSubmit(e, 1, &s_before.s) != 0); // Q1 queued before failed upload -> need_maint_seq=0
    execSignal(e, 1, f_before, 1);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvertMaintUpload(e, &j, 1);           // MAINT maint_seq=1 FAILS.
    assert(execSubmit(e, 0, &s_dep.s) != 0);    // Q0 depends on maint_seq=1 -> must be invalidated.
    execSignal(e, 0, f_dep, 1);
    execBatchEnd(e);
    execDrain(e);

    assert(__atomic_load_n(&f_before_cell, __ATOMIC_ACQUIRE) == 1); // independent Q1 succeeded.
    assert(__atomic_load_n(&f_dep_cell, __ATOMIC_ACQUIRE) == 0);    // dependent Q0 invalidated.
    assert(execFaultCounts(e).dep_invalidated >= 1ull);
    pthread_mutex_lock(&d->mu);
    uint64_t ops_encoded = d->ops_seen;
    pthread_mutex_unlock(&d->mu);
    assert(ops_encoded == 1ull); // Only s_before encoded.

    // A queue must not stay failed when no signal or reset follows. An upload for Q2 fails and Q2's dependent submit fails; then a good upload and a
    // submit on Q2, still without a signal or reset, must succeed.
    SimpleStream s_q2_fail, s_q2_recover;
    init_disp_stream(&s_q2_fail, pipe);
    init_disp_stream(&s_q2_recover, pipe);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvertMaintUpload(e, &j, 1);
    assert(execSubmit(e, 2, &s_q2_fail.s) != 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->ops_seen == 1ull); // s_q2_fail was invalidated
    pthread_mutex_unlock(&d->mu);

    // Healthy upload + Q2 submit with zero signal/reset on Q2 -> must run and encode.
    execConvertMaintUpload(e, &j, 1);
    assert(execSubmit(e, 2, &s_q2_recover.s) != 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->ops_seen == 2ull); // s_q2_recover SUCCEEDED without signal or reset.
    pthread_mutex_unlock(&d->mu);

    // One ExecuteCommandLists of several submits (execBatchBegin..execBatchEnd) that share a failed sync_tex_all upload: every submit of it must be
    // invalidated, not only the first.
    SimpleStream s_multi1, s_multi2;
    init_disp_stream(&s_multi1, pipe);
    init_disp_stream(&s_multi2, pipe);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvertMaintUpload(e, &j, 1);
    execBatchBegin(e);
    assert(execSubmit(e, 2, &s_multi1.s) != 0);
    assert(execSubmit(e, 2, &s_multi2.s) != 0);
    execBatchEnd(e);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->ops_seen == 2ull); // Both s_multi1 AND s_multi2 invalidated.
    pthread_mutex_unlock(&d->mu);

    // Immediately after multi-submit run, next healthy upload + Q2 submit recovers with zero signal/reset.
    execConvertMaintUpload(e, &j, 1);
    assert(execSubmit(e, 2, &s_q2_recover.s) != 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->ops_seen == 3ull);
    pthread_mutex_unlock(&d->mu);

    // A held Q0 submit whose window holds a failed upload stays invalidated while 50 failed upload windows of Q1 come and go and Q1 recovers; and a
    // wake-up while the batch is open must still invalidate s_multi1.
    {
      uint64_t f_hold_cell = 0, f_q1_cell = 0;
      ExecFence *f_hold = execFence(e, &f_hold_cell), *f_q1 = execFence(e, &f_q1_cell);
      SimpleStream s_q0_held;
      init_disp_stream(&s_q0_held, pipe);
      execWait(e, 0, f_hold, 1);
      atomic_store_explicit(&d->fail_next_jobs, 51, memory_order_release); // 1 for Q0 + 50 for Q1
      execConvertMaintUpload(e, &j, 1);
      assert(execSubmit(e, 0, &s_q0_held.s) != 0); // held on Q0 behind f_hold=1

      for (int k = 0; k < 50; k++) {
        execConvertMaintUpload(e, &j, 1);
        assert(execSubmit(e, 1, &s_multi1.s) != 0);
      }
      execConvertMaintUpload(e, &j, 1); // healthy
      assert(execSubmit(e, 1, &s_q2_recover.s) != 0);
      execSignal(e, 1, f_q1, 1);
      for (int tries = 0; tries < 500 && __atomic_load_n(&f_q1_cell, __ATOMIC_ACQUIRE) < 1; tries++) {
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
      }
      assert(__atomic_load_n(&f_q1_cell, __ATOMIC_ACQUIRE) == 1);
      pthread_mutex_lock(&d->mu);
      assert(d->ops_seen == 4ull); // Only the 1 healthy Q1 submit ran; all 50 failed Q1 submits invalidated.
      pthread_mutex_unlock(&d->mu);

      // Release held Q0 -> s_q0_held must still be invalidated (its failure was preserved across Q1 pruning).
      execFenceSet(f_hold, 1);
      execDrain(e);
      pthread_mutex_lock(&d->mu);
      assert(d->ops_seen == 4ull);
      pthread_mutex_unlock(&d->mu);

      // Lock-gap stress: wake exec while batch_depth > 0 right before execBatchEnd (20 rounds).
      for (int r = 0; r < 20; r++) {
        atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
        execConvertMaintUpload(e, &j, 1);
        execBatchBegin(e);
        assert(execSubmit(e, 2, &s_multi1.s) != 0);
        execSignal(e, 1, f_q1, (uint64_t)(r + 2)); // concurrent activity before execBatchEnd
        execBatchEnd(e);
        execDrain(e);
      }
      pthread_mutex_lock(&d->mu);
      assert(d->ops_seen == 4ull); // 0 misses across all 20 rounds.
      pthread_mutex_unlock(&d->mu);
    }

    // Bounded fail array under repeated signalless upload failures (100 failures, 0 submits, then clean recovery).
    atomic_store_explicit(&d->fail_next_jobs, 100, memory_order_release);
    for (int k = 0; k < 100; k++) execConvertMaintUpload(e, &j, 1);
    execDrain(e);
    assert(execSubmit(e, 2, &s_q2_fail.s) != 0); // consumes collapsed failure window
    execDrain(e);
    execConvertMaintUpload(e, &j, 1);            // healthy
    assert(execSubmit(e, 2, &s_q2_recover.s) != 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->ops_seen == 5ull);
    pthread_mutex_unlock(&d->mu);
    execDestroy(e);
  }

  // 37c: flushing the open TicketBatch T1 (hw=1) before a newly taken CONVERT (T2, hw=0) is encoded must not stamp T2's conv_vas with T1.
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 2, 1); // 2 HW queues, manual completions
    execSetQueueType(e, 1, EXEC_QUEUE_COMPUTE);
    ExecHandle pipe = make_compute_pipe(e), tex = make_tex(e);
    SimpleStream s0, s1;
    init_disp_stream(&s0, pipe);
    init_disp_stream(&s1, pipe);

    // Bootstrap committed > 0 so Q1 routes to hw=1.
    assert(execSubmit(e, 0, &s0.s) != 0);
    wait_log_count(d, 1);
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);

    // Q1 compute opens a TicketBatch on hw=1 (T2); a MAINT CONVERT(va_c) needs hw=0, so T2 is flushed before the CONVERT is encoded into T3.
    uint64_t va_c = 0x8000042000ull;
    GpuConvertJob j_c = {.texture = tex, .va = va_c, .bytes = 4096};
    execBatchBegin(e);
    assert(execSubmit(e, 1, &s1.s) != 0); // opens batch on hw=1 (ticket 2)
    execConvert(e, &j_c, 1);              // taken while the hw=1 batch is open: flushes T2, encodes into T3
    execBatchEnd(e);

    wait_log_count(d, 3); // T1 (bootstrap), T2 (hw=1 Q1), T3 (hw=0 CONVERT)
    // Only T2 ends while T3 is in flight: va_c must stay in use (execVaInUse == 1).
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    for (int i = 0; i < 500 && execEnded(e) < 2; i++) {
      struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    assert(execEnded(e) == 2);
    assert(execVaInUse(e, va_c, 4096) == 1);
    // T3 ends: va_c must be free (execVaInUse == 0).
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execDrain(e);
    assert(execVaInUse(e, va_c, 4096) == 0);

    // Also verify !jok partial-encode stays pinned until its ticket finishes.
    d->expect_fault = 1;
    uint64_t va_p = 0x8000043000ull;
    GpuConvertJob j_p = {.texture = tex, .va = va_p, .bytes = 4096};
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    execConvert(e, &j_p, 1);
    wait_log_count(d, 4); // T4 committed with !jok
    assert(execVaInUse(e, va_p, 4096) == 1);
    execTicketEnded(e, 4, 0, NULL, 0, 0);
    execDrain(e);
    assert(execVaInUse(e, va_p, 4096) == 0);
    execDestroy(e);
  }

  // 37d: execMapAsyncEx with overlapping maps, #1 committed in T1 and #2 failed, gives (ok=0, ticket=T1 > 0).
  {
    MockDev *d = dp;
    Exec *e = make_exec(d, 1, 0);
    d->expect_fault = 1;
    ExecMap maps[2] = {
      {.va = 0x8000040000ull, .first_page = 0, .pages = 1},
      {.va = 0x8000040000ull, .first_page = 1, .pages = 1},
    };
    uint32_t pages[2] = {MEM_NONE, MEM_NONE};
    d->mapped_job_tex = make_tex(e);
    atomic_store_explicit(&d->fail_next_jobs, 1, memory_order_release);
    Step12MapExRec rec = {0};
    assert(execMapAsyncEx(e, maps, 2, pages, 2, on_step12_map_ex, &rec) == 1);
    execDrain(e);
    assert(atomic_load_explicit(&rec.calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&rec.ok, memory_order_acquire) == 0);
    assert(atomic_load_explicit(&rec.ticket, memory_order_acquire) >= 1ull);
    execDestroy(e);
  }
  free(dp);

  printf("PASS test_step12_r3_b2_b3_b5_b7_regressions\n");
}

typedef struct { ExecOp ops[3]; ExecDispatch disp; ExecBind bind; ExecLabel lbl[2]; ExecStream s; } LblStream;
static void init_lbl_stream(LblStream *st, ExecHandle pipe, uint32_t nl, const ExecLabel *l) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_DISPATCH, 0};
  for (uint32_t k = 0; k < nl; k++) { st->ops[1 + k] = (ExecOp){EXEC_OP_LABEL, k}; st->lbl[k] = l[k]; }
  st->disp = (ExecDispatch){.pipeline = pipe, .count = {1, 1, 1}};
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = 1 + nl, .ndispatches = 1, .nbinds = 1, .nlabels = nl,
                       .ops = st->ops, .dispatches = &st->disp, .binds = &st->bind, .labels = st->lbl};
}
// ITEM_RUN is the first thing a SUBMIT's run does (the hook fires before the stream is encoded), and its labels stay in
// the stream.
typedef struct { MockDev *d; int fired; uint64_t ops_at; uint32_t lbl_at; } DefRun;
static void def_at_run(void *ctx, uint32_t q, uint64_t arrival) {
  (void)q; (void)arrival;
  DefRun *r = ctx;
  if (r->fired++) return;
  pthread_mutex_lock(&r->d->mu); r->ops_at = r->d->ops_seen; pthread_mutex_unlock(&r->d->mu);
  r->lbl_at = atomic_load(&r->d->labels_encoded);
}
__attribute__((noinline)) static void test_default_path_unchanged(void) {
  MockDev d;
  Exec *e = make_exec(&d, 1, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecLabel la = {MEM_LO + 0x10000 + 0x40, 0x1234, 4, 0};
  LblStream a; init_lbl_stream(&a, pipe, 1, &la);
  DefRun r = {&d, 0, 0, 0};
  execTestOnItemRun(e, def_at_run, &r, 0);
  assert(execSubmit(e, 0, &a.s) != 0);   // no release: without the gate it runs
  assert(wait_ops_seen_timeout(&d, 1, 5000));
  for (int w = 0; w < 2000 && atomic_load(&d.labels_encoded) == 0u; w++) usleep(1000);
  execTestOnItemRun(e, NULL, NULL, 0);
  assert(r.fired == 1 && r.ops_at == 0 && r.lbl_at == 0u);   // the tap came first
  assert(atomic_load(&d.labels_encoded) == 1u);               // in-stream
  execDestroy(e);
  printf("PASS test_default_path_unchanged\n");
}
// The MAP_EDIT record comes after memGpuSubmit's apply of the edit.
static uint64_t map_edit_rank(const char *path) {   // records before the first MAP_EDIT (writer-injected ones excluded)
  FILE *f = fopen(path, "rb"); assert(f);
  static uint8_t buf[1 << 20]; size_t n = fread(buf, 1, sizeof buf, f); fclose(f); unlink(path);
  uint32_t hb; memcpy(&hb, buf + 12, 4);
  uint64_t k = 0;
  for (size_t at = hb; at + 16 <= n;) {
    uint16_t t, len; memcpy(&t, buf + at, 2); memcpy(&len, buf + at + 2, 2);
    if (t == XNREC_MAP_EDIT) return k;
    if (t != XNREC_STATUS && t != XNREC_DROP && t != XNREC_FOOTER) k++;
    at += 16u + len;
  }
  return UINT64_MAX;
}
__attribute__((noinline)) static void test_wp7_map_edit_tap_order(void) {
  char path[256];
  const char *tmp = getenv("TMPDIR");
  snprintf(path, sizeof path, "%s/xn_wp7_map_%d.trace", tmp && *tmp ? tmp : "/tmp", (int)getpid());
  assert(xnrecStart(path, 10, XNREC_START_DESC_MANUAL) == 0);
  MockDev d;
  Exec *e = make_exec(&d, 1, 0);
  static uint32_t pg = 0;
  static ExecMap me = {.va = 0x8000020000ull, .first_page = 0, .pages = 1};
  SimpleStream s; memset(&s, 0, sizeof s);
  s.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  s.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = s.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &pg};
  assert(execSubmit(e, 0, &s.s) != 0);
  execDrain(e);
  const uint64_t at_submit = g_mem.rec_produced_at_map_submit;
  execDestroy(e);
  xnrecStop();
  const uint64_t rank = map_edit_rank(path);
  assert(rank != UINT64_MAX && at_submit > 0);
  assert(rank >= at_submit);
  printf("PASS test_wp7_map_edit_tap_order\n");
}

static __attribute__((noinline)) void test_maint_revive_prio_leapfrog(void) {
  // (a) An execConvertMaintRevive that overlaps nothing goes ahead of an older Q0 SUBMIT and an earlier MAINT CONVERT.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_bg = execAdd(e, &o_ro), t_rev = execAdd(e, &o_ro);
    execObject(t_bg)->self_handle = t_bg;
    execObject(t_rev)->self_handle = t_rev;
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob j_bg = {.texture = t_bg, .va = 0x8000100000ull, .bytes = 4096, .to_title = 1};
    GpuConvertJob j_rev = {.texture = t_rev, .va = 0x8000200000ull, .bytes = 4096, .to_title = 0};

    execGate(e, 1);
    pthread_mutex_lock(&d.mu); d.log_calls = 1; d.ncalls = 0; d.njob_tex_log = 0; pthread_mutex_unlock(&d.mu);
    assert(execSubmit(e, 0, &s0.s) == 1);                       // arr=1 (Q0 draw)
    execConvertAsyncMaintBackground(e, &j_bg, 1, NULL, NULL);   // arr=2 (disjoint MAINT WB)
    execConvertMaintRevive(e, &j_rev, 1);                       // arr=3 (revive upload -> must run first)
    execGate(e, 0);
    execDrain(e);

    pthread_mutex_lock(&d.mu);
    d.calls[d.ncalls] = 0;
    char *first_j = strchr(d.calls, 'J');
    char *first_o = strchr(d.calls, 'O');
    assert(first_j && first_o && first_j < first_o);
    assert(d.njob_tex_log == 2 && d.job_tex_log[0] == t_rev && d.job_tex_log[1] == t_bg);
    pthread_mutex_unlock(&d.mu);
    execDestroy(e);
  }
  // (b) An earlier MAINT CONVERT over the same bytes holds the revive back (writeback, then the revive's upload).
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_wb = execAdd(e, &o_ro), t_rev = execAdd(e, &o_ro);
    execObject(t_wb)->self_handle = t_wb;
    execObject(t_rev)->self_handle = t_rev;
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob j_wb = {.texture = t_wb, .va = 0x8000300000ull, .bytes = 4096, .to_title = 1};
    GpuConvertJob j_rev = {.texture = t_rev, .va = 0x8000300000ull, .bytes = 4096, .to_title = 0};

    execGate(e, 1);
    pthread_mutex_lock(&d.mu); d.log_calls = 1; d.ncalls = 0; d.njob_tex_log = 0; pthread_mutex_unlock(&d.mu);
    assert(execSubmit(e, 0, &s0.s) == 1);                       // arr=1 (Q0 draw)
    execConvertAsyncMaintBackground(e, &j_wb, 1, NULL, NULL);   // arr=2 (overlapping VA WB)
    execConvertMaintRevive(e, &j_rev, 1);                       // arr=3 (must not leapfrog arr=2)
    execGate(e, 0);
    execDrain(e);

    pthread_mutex_lock(&d.mu);
    d.calls[d.ncalls] = 0;
    char *first_j = strchr(d.calls, 'J');
    char *first_o = strchr(d.calls, 'O');
    assert(first_j && first_o && first_o < first_j);
    assert(d.njob_tex_log == 2 && d.job_tex_log[0] == t_wb && d.job_tex_log[1] == t_rev);
    pthread_mutex_unlock(&d.mu);
    execDestroy(e);
  }
  // (c) execBoostMaintUploadForTex promotes an already-queued RO CONV_SCOPE_UPLOAD ahead of Q0 SUBMIT.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_up = execAdd(e, &o_ro);
    execObject(t_up)->self_handle = t_up;
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob j_up = {.texture = t_up, .va = 0x8000400000ull, .bytes = 4096, .to_title = 0};

    execGate(e, 1);
    pthread_mutex_lock(&d.mu); d.log_calls = 1; d.ncalls = 0; d.njob_tex_log = 0; pthread_mutex_unlock(&d.mu);
    assert(execSubmit(e, 0, &s0.s) == 1);       // arr=1
    execConvertMaintUpload(e, &j_up, 1);        // arr=2 (normal upload)
    execBoostMaintUploadForTex(e, t_up);        // promote to revive_prio -> leapfrogs s0.
    execGate(e, 0);
    execDrain(e);

    pthread_mutex_lock(&d.mu);
    d.calls[d.ncalls] = 0;
    char *first_j = strchr(d.calls, 'J');
    char *first_o = strchr(d.calls, 'O');
    assert(first_j && first_o && first_j < first_o);
    assert(d.njob_tex_log == 1 && d.job_tex_log[0] == t_up);
    pthread_mutex_unlock(&d.mu);
    execDestroy(e);
  }
  // (d) Revive uploads coalesce across non-map SUBMITs; intervening MAINT/CONVERT splits them.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t1 = execAdd(e, &o_ro), t2 = execAdd(e, &o_ro), t3 = execAdd(e, &o_ro), t4 = execAdd(e, &o_ro);
    execObject(t1)->self_handle = t1;
    execObject(t2)->self_handle = t2;
    execObject(t3)->self_handle = t3;
    execObject(t4)->self_handle = t4;
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob j1 = {.texture = t1, .va = 0x8000500000ull, .bytes = 4096};
    GpuConvertJob j2 = {.texture = t2, .va = 0x8000600000ull, .bytes = 4096};
    GpuConvertJob j3 = {.texture = t3, .va = 0x8000700000ull, .bytes = 4096};
    GpuConvertJob j4 = {.texture = t4, .va = 0x8000800000ull, .bytes = 4096};

    execGate(e, 1);
    execConvertMaintRevive(e, &j1, 1);
    execConvertMaintRevive(e, &j2, 1);
    assert(execQueuedCount(e) == 1); // coalesced.
    assert(execSubmit(e, 0, &s0.s) == 1);
    execConvertMaintRevive(e, &j3, 1);
    assert(execQueuedCount(e) == 2); // still coalesced across non-map SUBMIT.
    execConvertMaintUpload(e, &j4, 1); // barrier on MAINT closes coalescing
    execConvertMaintRevive(e, &j1, 1);
    assert(execQueuedCount(e) == 4); // split by intervening MAINT CONVERT
    execGate(e, 0);
    execDrain(e);
    execDestroy(e);
  }
  // (e) Such a revive also goes ahead of a very large (>4096 product) older MAINT CONVERT.
  {
    MockDev *d = calloc(1, sizeof(*d));
    assert(d);
    Exec *e = make_exec(d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_big = execAdd(e, &o_ro), t_rev = execAdd(e, &o_ro);
    execObject(t_big)->self_handle = t_big;
    execObject(t_rev)->self_handle = t_rev;
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob *big = calloc(512, sizeof(GpuConvertJob));
    assert(big);
    for (uint32_t k = 0; k < 512; k++) big[k] = (GpuConvertJob){.texture = t_big, .va = 0x8001000000ull + (uint64_t)k * 4096ull, .bytes = 4096};
    GpuConvertJob rev[16];
    for (uint32_t k = 0; k < 16; k++) rev[k] = (GpuConvertJob){.texture = t_rev, .va = 0x8009000000ull + (uint64_t)k * 4096ull, .bytes = 4096};

    execGate(e, 1);
    pthread_mutex_lock(&d->mu); d->log_calls = 1; d->ncalls = 0; d->njob_tex_log = 0; pthread_mutex_unlock(&d->mu);
    assert(execSubmit(e, 0, &s0.s) == 1);     // arr=1
    execConvert(e, big, 512);                 // arr=2 (512 * 16 = 8192 > 4096, disjoint VA & handle)
    execConvertMaintRevive(e, rev, 16);       // arr=3 (must still leapfrog arr=1 & arr=2)
    execGate(e, 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    d->calls[d->ncalls] = 0;
    char *first_j = strchr(d->calls, 'J');
    char *first_o = strchr(d->calls, 'O');
    assert(first_j && first_o && first_j < first_o);
    assert(d->njob_tex_log == 2 && d->job_tex_log[0] == t_rev && d->job_tex_log[1] == t_big);
    pthread_mutex_unlock(&d->mu);
    free(big);
    execDestroy(e);
    free(d);
  }
  printf("PASS test_maint_revive_prio_leapfrog\n");
}

typedef struct {
  Exec *e;
  ExecHandle h;
  _Atomic int done;
  int rc, publish;
} WaitTexArg;

static void *wait_tex_upload_thread(void *arg) {
  WaitTexArg *a = (WaitTexArg *)arg;
  a->rc = a->publish ? execWaitTexPublication(a->e, a->h) : execWaitTexUpload(a->e, a->h);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void test_boost_extract_tex_upload(void) {
  // (a) Uploads of writable and read-only textures together: execBoostMaintUploadForTex takes only the read-only one into a revive_prio item ahead of
  // older queued SUBMITs and leaves the writable one.
  {
    MockDev *d = calloc(1, sizeof(*d));
    assert(d);
    Exec *e = make_exec(d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e);
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_ro = execAdd(e, &o_ro);
    execObject(t_ro)->self_handle = t_ro;
    ExecHandle t_rw = make_tex(e); // usage = 7 (writable)
    SimpleStream s0;
    init_disp_stream(&s0, pipe);
    GpuConvertJob mixed[2] = {
      {.texture = t_rw, .va = 0x8002000000ull, .bytes = 4096},
      {.texture = t_ro, .va = 0x8003000000ull, .bytes = 4096},
    };

    execGate(e, 1);
    pthread_mutex_lock(&d->mu); d->log_calls = 1; d->ncalls = 0; d->njob_tex_log = 0; pthread_mutex_unlock(&d->mu);
    assert(execSubmit(e, 0, &s0.s) == 1);      // arr=1
    execConvertMaintUpload(e, mixed, 2);       // arr=2 (mixed RW + RO)
    assert(execTexUploadPending(t_rw) && execTexUploadPending(t_ro));
    assert(execTexUploadNeedsWait(e, t_ro)); // earlier dispatch still queued
    assert(execBoostMaintUploadForTex(e, t_rw) == 0); // writable texture refused
    assert(execBoostMaintUploadForTex(e, t_ro) == 1); // extracts only t_ro ahead of s0
    execGate(e, 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    d->calls[d->ncalls] = 0;
    char *first_j = strchr(d->calls, 'J');
    char *first_o = strchr(d->calls, 'O');
    char *last_j = strrchr(d->calls, 'J');
    assert(first_j && first_o && last_j && first_j < first_o && first_o < last_j);
    assert(!execTexUploadPending(t_rw) && !execTexUploadPending(t_ro));
    assert(d->njob_tex_log == 2 && d->job_tex_log[0] == t_ro && d->job_tex_log[1] == t_rw);
    pthread_mutex_unlock(&d->mu);
    execDestroy(e);
    free(d);
  }
  // (b) execWaitTexUpload flushes open revive uploads at once instead of after 400 us, waits until the texture's upload ticket has ended on the GPU,
  // and returns 0 at once when there is nothing.
  {
    MockDev *d = calloc(1, sizeof(*d));
    assert(d);
    Exec *e = make_exec(d, 1, 1); // manual_complete = 1
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    ExecHandle t_ro = execAdd(e, &o_ro);
    execObject(t_ro)->self_handle = t_ro;
    assert(execWaitTexUpload(e, t_ro) == 0); // nothing pending -> fast return 0

    GpuConvertJob j1 = {.texture = t_ro, .va = 0x8004000000ull, .bytes = 4096};
    execConvertMaintRevive(e, &j1, 1);
    WaitTexArg arg = {.e = e, .h = t_ro, .done = 0, .rc = -1};
    pthread_t th;
    assert(pthread_create(&th, NULL, wait_tex_upload_thread, &arg) == 0);
    assert(wait_log_count_timeout(d, 1, 2000)); // flushed immediately via revive_waiters
    assert(execTexUploadPending(t_ro));
    assert(!execTexUploadNeedsWait(e, t_ro)); // no readers. A later submit inherits the upload.
    usleep(20000);
    assert(atomic_load_explicit(&arg.done, memory_order_acquire) == 0); // still waiting on ticket 1
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    assert(pthread_join(th, NULL) == 0);
    assert(arg.rc == 1);
    assert(!execTexUploadPending(t_ro));
    assert(execWaitTexUpload(e, t_ro) == 0);
    execDrain(e);
    execDestroy(e);
    free(d);
  }
  // (c) Publication races with an earlier reader until its ticket retires.
  // Without one, a future async reader waits for the upload on the GPU.
  {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e), tex = make_tex(e);
    SimpleStream older, later;
    init_disp_stream(&older, pipe);
    init_disp_stream(&later, pipe);
    GpuConvertJob job = {.texture = tex, .va = 0x8005000000ull, .bytes = 4096};
    assert(execSubmit(e, 0, &older.s));
    assert(wait_log_count_timeout(d, 1, 2000));
    execGate(e, 1);
    execConvertMaintUpload(e, &job, 1);
    assert(execTexUploadNeedsWait(e, tex));
    execGate(e, 0);
    assert(wait_log_count_timeout(d, 2, 2000));
    WaitTexArg arg = {.e = e, .h = tex, .publish = 1, .rc = -1};
    pthread_t th;
    assert(pthread_create(&th, NULL, wait_tex_upload_thread, &arg) == 0);
    usleep(20000);
    assert(!atomic_load_explicit(&arg.done, memory_order_acquire));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execWaitTicket(e, 1);
    for (int k = 0; k < 2000 && !atomic_load_explicit(&arg.done, memory_order_acquire); k++) usleep(1000);
    assert(atomic_load_explicit(&arg.done, memory_order_acquire));
    assert(pthread_join(th, NULL) == 0 && arg.rc == 1);
    assert(execTexUploadPending(tex) && !execTexUploadNeedsWait(e, tex));
    assert(execSubmit(e, 1, &later.s));
    assert(wait_log_count_timeout(d, 3, 2000));
    pthread_mutex_lock(&d->mu);
    assert(d->log[1].hw == 0 && d->log[2].hw == 1 && d->log[2].wait_ev[0] == 2);
    pthread_mutex_unlock(&d->mu);
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execDrain(e);
    assert(!execTexUploadPending(tex));
    execDestroy(e);
    free(d);
  }
  printf("PASS test_boost_extract_tex_upload\n");
}

// Uploads keep grouping while a thread waits for a texture, until one of it joins; then commit at once.
// The device is parked inside the upload of P while the case queues its items and the waiters block, so every case has
// one outcome. Letters are textures: upper case queued as plain MAINT uploads, lower case as revive uploads of the same
// texture; '.' is a SUBMIT. Outcome: jobs in device order, ',' = a new device call, '|' = a new ticket.
static int w25_wait_blocked(pthread_t th, const WaitTexArg *a) {   // the thread sleeps (inside wait_tex_upload), stably
  const mach_port_t port = pthread_mach_thread_np(th);
  for (int k = 0, still = 0; k < 5000; k++) {
    if (atomic_load_explicit(&a->done, memory_order_acquire)) return 0;
    thread_basic_info_data_t ti;
    mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
    if (thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&ti, &c) != KERN_SUCCESS) return 0;
    still = ti.run_state == TH_STATE_WAITING ? still + 1 : 0;
    if (still >= 10) return 1;
    usleep(1000);
  }
  return 0;
}
static int w25_wait_done(const WaitTexArg *a) {
  for (int k = 0; k < 5000 && !atomic_load_explicit(&a->done, memory_order_acquire); k++) usleep(1000);
  return atomic_load_explicit(&a->done, memory_order_acquire);
}
enum { W25_PUBLISH = 1, W25_BATCH = 2 };   // execWaitTexPublication behind an in-flight reader / inside execBatchBegin
static void w25_case(const char *put, const char *wait, uint32_t how, const char *want) {
  MockDev *d = calloc(1, sizeof *d);
  W25Log *lg = calloc(1, sizeof *lg);
  SimpleStream *ss = calloc(17, sizeof *ss);
  assert(d && lg && ss);
  Exec *e = make_exec(d, 1, 1 /* manual_complete */);
  const ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex[26];
  for (uint32_t k = 0; k < 26u; k++) tex[k] = up_tex(e);
  const uint32_t base = (how & W25_PUBLISH) ? 1u : 0u;
  uint32_t ns = 0;
  if (base) {   // a reader older than every upload, in flight: what a publication waits out
    init_disp_stream(&ss[ns], pipe);
    assert(execSubmit(e, 0, &ss[ns++].s) != 0 && wait_log_count_timeout(d, 1u, 5000));
  }
  pthread_mutex_lock(&d->mu); d->w25 = lg; pthread_mutex_unlock(&d->mu);
  const ExecHandle park = tex['P' - 'A'];
  atomic_store(&d->park_tex, park);
  ExecConvert j = {.texture = park, .va = 0x8010000000ull, .bytes = 4096};
  execConvertMaintUpload(e, &j, 1);
  for (int k = 0; k < 5000 && !atomic_load(&d->parked); k++) usleep(1000);
  assert(atomic_load(&d->parked));
  if (how & W25_BATCH) execBatchBegin(e);   // a put inside a batch does not wake a sleeping exec thread
  for (const char *c = put; *c; c++) {
    if (*c == '.') { assert(ns < 17u); init_disp_stream(&ss[ns], pipe); assert(execSubmit(e, 0, &ss[ns++].s) != 0); continue; }
    const uint32_t t = (uint32_t)((*c | 32) - 'a');
    j = (ExecConvert){.texture = tex[t], .va = 0x8010010000ull + (uint64_t)t * 0x10000ull, .bytes = 4096};
    if (*c >= 'a') execConvertMaintRevive(e, &j, 1); else execConvertMaintUpload(e, &j, 1);
  }
  WaitTexArg arg[4];
  pthread_t th[4];
  uint32_t nw = 0;
  for (const char *c = wait; *c; c++, nw++) {
    assert(nw < 4u);
    arg[nw] = (WaitTexArg){.e = e, .h = tex[*c - 'A'], .rc = -1, .publish = (how & W25_PUBLISH) != 0};
    assert(pthread_create(&th[nw], NULL, wait_tex_upload_thread, &arg[nw]) == 0);
    assert(w25_wait_blocked(th[nw], &arg[nw]));
  }
  atomic_store(&d->park_tex, 0u);

  uint32_t nt = 1;
  for (const char *c = want; *c; c++) nt += *c == '|';
  const int all = wait_log_count_timeout(d, base + nt, 5000);   // waited for: committed with no execBatchEnd
  usleep(5000);
  char got[160]; uint32_t m = 0;
  pthread_mutex_lock(&d->mu);
  for (uint32_t k = 0; k < lg->n && m + 3u < sizeof got; k++) {
    if (k && lg->it[k].ticket != lg->it[k - 1u].ticket) got[m++] = '|';
    else if (k && lg->it[k].call != lg->it[k - 1u].call) got[m++] = ',';
    char ch = lg->it[k].tex ? '?' : '.';
    for (uint32_t t = 0; t < 26u; t++) if (tex[t] == lg->it[k].tex) ch = (char)('A' + t);
    got[m++] = ch;
  }
  got[m] = 0;
  const uint32_t nlog = d->nlog;
  pthread_mutex_unlock(&d->mu);
  if (!all || strcmp(got, want) != 0 || nlog != base + nt) {
    fprintf(stderr, "W25 put=%s wait=%s how=%u: got %s (%u tickets), want %s (%u)\n", put, wait, how, got, nlog - base, want, nt);
    abort();
  }
  // Nothing ended yet: every waiter still blocks. It returns once the ticket of its own upload has ended, while the
  // later ones are in flight. (A publication is released by the reader's ticket already)
  for (uint32_t w = 0; w < nw; w++) assert(!atomic_load_explicit(&arg[w].done, memory_order_acquire));
  for (uint64_t t = 1; t <= base + nt; t++) {
    execTicketEnded(e, t, 0, NULL, 0, 0);
    for (uint32_t w = 0; w < nw; w++) {
      uint64_t mine = 0;
      for (uint32_t k = 0; k < lg->n; k++) if (lg->it[k].tex == arg[w].h) mine = lg->it[k].ticket;
      if (base || t == mine) assert(w25_wait_done(&arg[w]) && arg[w].rc == 1);
      else if (t < mine) assert(!atomic_load_explicit(&arg[w].done, memory_order_acquire));
    }
  }
  for (uint32_t w = 0; w < nw; w++) assert(pthread_join(th[w], NULL) == 0);
  if (how & W25_BATCH) execBatchEnd(e);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(ss); free(lg); free(d);
}
// A thread that waits for an upload put inside an open execBatchBegin gets it committed with no execBatchEnd, also
// while another thread still waits for one in flight.
static void w25_open_batch_case(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d);
  Exec *e = make_exec(d, 1, 1 /* manual_complete */);
  const ExecHandle t = up_tex(e), a = up_tex(e);
  execBatchBegin(e);
  ExecConvert j = {.texture = t, .va = 0x8010000000ull, .bytes = 4096};
  execConvertMaintUpload(e, &j, 1);
  assert(!wait_log_count_timeout(d, 1u, 40));   // held open
  WaitTexArg arg = {.e = e, .h = t, .rc = -1}, arg2 = {.e = e, .h = a, .rc = -1};
  pthread_t th, th2;
  assert(pthread_create(&th, NULL, wait_tex_upload_thread, &arg) == 0);
  assert(wait_log_count_timeout(d, 1u, 5000));
  assert(w25_wait_blocked(th, &arg));
  j = (ExecConvert){.texture = a, .va = 0x8010010000ull, .bytes = 4096};
  execConvertMaintUpload(e, &j, 1);
  assert(pthread_create(&th2, NULL, wait_tex_upload_thread, &arg2) == 0);
  assert(wait_log_count_timeout(d, 2u, 5000));
  assert(w25_wait_blocked(th2, &arg2) && !atomic_load_explicit(&arg.done, memory_order_acquire));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  assert(w25_wait_done(&arg) && arg.rc == 1 && pthread_join(th, NULL) == 0);
  assert(!atomic_load_explicit(&arg2.done, memory_order_acquire));
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  assert(w25_wait_done(&arg2) && arg2.rc == 1 && pthread_join(th2, NULL) == 0);
  execBatchEnd(e);
  execDrain(e);
  execDestroy(e);
  free(d);
}
// Uploaders, a submitter that opens batches, and waiters on random textures at once: no waiter is left behind.
enum { W25_TEX = 12, W25_UPS = 1500, W25_WAITS = 400 };
typedef struct { Exec *e; const ExecHandle *tex; ExecHandle pipe; uint32_t seed; _Atomic uint32_t *stop, *waits; } W25Stress;
static uint32_t w25_rand(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static void *w25_uploader(void *ctx) {
  W25Stress *a = ctx;
  for (uint32_t k = 0; k < W25_UPS; k++) {
    const uint32_t v = w25_rand(&a->seed), t = v % W25_TEX;
    ExecConvert j = {.texture = a->tex[t], .va = 0x8010000000ull + (uint64_t)t * 0x10000ull, .bytes = 4096};
    if (v & 0x1000u) execConvertMaintRevive(a->e, &j, 1); else execConvertMaintUpload(a->e, &j, 1);
    if ((v & 0x70000u) == 0u) usleep(200);
  }
  return NULL;
}
static void *w25_submitter(void *ctx) {
  W25Stress *a = ctx;
  SimpleStream *s = calloc(1, sizeof *s);
  assert(s);
  init_disp_stream(s, a->pipe);
  while (!atomic_load(a->stop)) {
    execBatchBegin(a->e);
    for (uint32_t k = w25_rand(&a->seed) % 4u; k-- > 0u;) assert(execSubmit(a->e, 0, &s->s) != 0);
    usleep(300);
    execBatchEnd(a->e);
    usleep(w25_rand(&a->seed) % 300u);
  }
  execDrain(a->e);   // the streams above are read until their tickets commit
  free(s);
  return NULL;
}
static void *w25_waiter(void *ctx) {
  W25Stress *a = ctx;
  for (uint32_t k = 0; k < W25_WAITS; k++) {
    const uint32_t v = w25_rand(&a->seed);
    if (v & 0x100u) (void)execWaitTexPublication(a->e, a->tex[v % W25_TEX]); else (void)execWaitTexUpload(a->e, a->tex[v % W25_TEX]);
    atomic_fetch_add(a->waits, 1u);
  }
  return NULL;
}
static void w25_stress(uint32_t n_hw) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d);
  Exec *e = make_exec(d, n_hw, 0 /* auto_complete */);
  ExecHandle tex[W25_TEX];
  for (uint32_t k = 0; k < W25_TEX; k++) tex[k] = up_tex(e);
  _Atomic uint32_t stop = 0, waits = 0;
  void *(*const fn[6])(void *) = {w25_uploader, w25_uploader, w25_waiter, w25_waiter, w25_waiter, w25_submitter};
  W25Stress a[6];
  pthread_t th[6];
  for (uint32_t k = 0; k < 6u; k++) {
    a[k] = (W25Stress){.e = e, .tex = tex, .pipe = make_compute_pipe(e), .seed = 0x9e3779b9u * (k + 1u), .stop = &stop, .waits = &waits};
    assert(pthread_create(&th[k], NULL, fn[k], &a[k]) == 0);
  }
  for (int k = 0; k < 60000 && atomic_load(&waits) < 3u * W25_WAITS; k++) usleep(1000);
  assert(atomic_load(&waits) == 3u * W25_WAITS);   // a stranded waiter hangs here
  for (uint32_t k = 0; k < 5u; k++) assert(pthread_join(th[k], NULL) == 0);
  atomic_store(&stop, 1u);
  assert(pthread_join(th[5], NULL) == 0);
  execDrain(e);
  for (uint32_t k = 0; k < W25_TEX; k++) assert(!execTexUploadPending(tex[k]));
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}
static void test_waiter_grouping(void) {
  EnvPin pin = env_pin("XNATIVE_UPLOAD_BATCH", "1");
  w25_case("ABCDE", "", 0, "P,ABCDE");                  // nobody waits: one ticket
  w25_case("ABCTDE", "T", 0, "P,ABCT|DE");              // up to T's upload in one call; D and E group while T is in flight
  w25_case("ABCTDE", "T", W25_PUBLISH, "P,ABCT|DE");    // the call gfx_desc makes
  w25_case("TAB", "T", 0, "P,T|AB");                    // T first: committed before anything else is taken
  w25_case("ASBTC", "TS", 0, "P,AS|BT|C");              // two waiters: each one's texture ends a group
  w25_case("abtde", "T", 0, "P,ABTDE");                 // revive uploads merge into one item as they are put
  EnvPin rev = env_pin("XNATIVE_REVIVE_COAL_CAP", "1");
  w25_case("abtde", "T", 0, "P,ABT|DE");                // ... and as items of their own they group the same way
  w25_case("aBtDe", "T", W25_PUBLISH, "P,ABT|DE");
  w25_case(".at", "T", 0, "P,AT|.");                    // revives go ahead of an older SUBMIT, and still group
  env_unpin(rev);
  w25_case("ABT", "P", 0, "P|ABT");                     // T is nobody's target; P's own upload is, and commits alone
  w25_case(".ABT", "T", 0, "P|.,A|BT");                 // a batch with a SUBMIT commits at its first upload, as before
  w25_case("AB.CT", "T", 0, "P,AB|.,C|T");              // a SUBMIT next: the uploads before it commit
  w25_case("ABCTDE", "T", W25_BATCH, "P,ABCT|DE");      // execBatchBegin does not hold a waiter's batch open
  w25_open_batch_case();
  w25_stress(1);
  w25_stress(EXEC_HW_QUEUES);
  env_unpin(pin);
  printf("PASS test_waiter_grouping\n");
}

typedef struct {
  Exec *e;
  _Atomic int done;
} DrainWaitArg;

static void *drain_wait_thread(void *ctx) {
  DrainWaitArg *a = (DrainWaitArg *)ctx;
  execDrain(a->e);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void test_r78_async_present2_and_batch_draw_split(void) {
  // 1) A PRESENT2 on its own thread: >=0 takes it off HW0 and execDrain waits on present2_inflight(); -1 falls back to the present in line; -2 drops
  // it.
  {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0 /* auto-complete */);
    ExecHandle t0 = make_tex(e), t1 = make_tex(e);

    // Async success path (>=0): hold p2_async_inflight = 1 and verify execDrain waits.
    d->p2_async_mode = 1;
    atomic_store_explicit(&d->p2_async_inflight, 1u, memory_order_release);
    execPresentPlanesEx(e, 0, t0, t1, 100ull, 0u);
    for (int k = 0; k < 2000; k++) {
      pthread_mutex_lock(&d->mu);
      uint32_t ac = d->p2_async_calls;
      pthread_mutex_unlock(&d->mu);
      if (ac >= 1u) break;
      usleep(1000);
    }
    pthread_mutex_lock(&d->mu);
    assert(d->p2_async_calls == 1u && d->p2_calls == 0u);
    pthread_mutex_unlock(&d->mu);

    DrainWaitArg darg = {.e = e};
    pthread_t dth;
    assert(pthread_create(&dth, NULL, drain_wait_thread, &darg) == 0);
    usleep(20000);
    assert(!atomic_load_explicit(&darg.done, memory_order_acquire));
    atomic_store_explicit(&d->p2_async_inflight, 0u, memory_order_release);
    execPoke(e);
    for (int k = 0; k < 2000 && !atomic_load_explicit(&darg.done, memory_order_acquire); k++) usleep(1000);
    assert(atomic_load_explicit(&darg.done, memory_order_acquire));
    assert(pthread_join(dth, NULL) == 0);

    // Fallback (-1) path -> calls synchronous m_present2.
    d->p2_async_mode = 0;
    execPresentPlanesEx(e, 0, t0, t1, 101ull, 0u);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->p2_calls == 1u);
    pthread_mutex_unlock(&d->mu);

    // Drop (-2) path -> does not call m_present2 and increments execPresent2Dropped.
    d->p2_async_mode = 2;
    uint64_t drops_before = execPresent2Dropped(e);
    execPresentPlanesEx(e, 0, t0, t1, 102ull, EXEC_PRESENT2_DO_NOT_WAIT);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->p2_calls == 1u && d->p2_async_calls == 2u);
    pthread_mutex_unlock(&d->mu);
    assert(execPresent2Dropped(e) == drops_before + 1ull);
    assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
    execDestroy(e);
    free(d);
  }

  // 2) Batches split by draws: in one execBatchBegin/End, a stream of 1000 draws and one of 200 give 2 tickets.
  {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    ExecObject po = {.kind = EXEC_PIPE_GRAPHICS, .targets = 1, .color = {70}};
    ExecHandle gpipe = execAdd(e, &po);
    execObject(gpipe)->self_handle = gpipe;
    ExecHandle rt = make_tex(e);

    const uint32_t N1 = 1000u, N2 = 200u;
    ExecOp op1 = {EXEC_OP_PASS, 0}, op2 = {EXEC_OP_PASS, 0};
    ExecDraw *dr1 = calloc(N1, sizeof *dr1);
    ExecDraw *dr2 = calloc(N2, sizeof *dr2);
    assert(dr1 && dr2);
    ExecPass pass1 = {0}, pass2 = {0};
    pass1.color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD};
    pass1.width = 64; pass1.height = 64; pass1.layers = 1; pass1.first_draw = 0; pass1.draws = N1;
    pass2.color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD};
    pass2.width = 64; pass2.height = 64; pass2.layers = 1; pass2.first_draw = 0; pass2.draws = N2;
    ExecRaster raster = {0};
    raster.shading_rate[0] = 1; raster.shading_rate[1] = 1; raster.topology = 4;
    ExecBind bind = {0};

    for (uint32_t i = 0; i < N1; i++) {
      dr1[i] = (ExecDraw){.pipeline = gpipe, .count = {3}, .instances = 1};
    }
    ExecStream st1 = {.version = EXEC_VERSION, .nops = 1, .npasses = 1, .ndraws = N1, .nrasters = 1, .nbinds = 1,
                      .ops = &op1, .passes = &pass1, .draws = dr1, .rasters = &raster, .binds = &bind};

    for (uint32_t i = 0; i < N2; i++) {
      dr2[i] = (ExecDraw){.pipeline = gpipe, .count = {3}, .instances = 1};
    }
    ExecStream st2 = {.version = EXEC_VERSION, .nops = 1, .npasses = 1, .ndraws = N2, .nrasters = 1, .nbinds = 1,
                      .ops = &op2, .passes = &pass2, .draws = dr2, .rasters = &raster, .binds = &bind};

    execBatchBegin(e);
    assert(execSubmit(e, 0, &st1) == 1);
    assert(execSubmit(e, 0, &st2) == 2);
    execBatchEnd(e);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    uint64_t commits = d->total_commits;
    pthread_mutex_unlock(&d->mu);
    assert(commits >= 2ull);
    assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);

    execDestroy(e);
    free(dr1); free(dr2);
    free(d);
  }
  printf("PASS test_r78_async_present2_and_batch_draw_split\n");
}

static void test_r78_staged_view_publication(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d);
  Exec *e = make_exec(d, 2u, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64,
                     .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1u};
  ExecHandle t_ro = execAdd(e, &o_ro);
  execObject(t_ro)->self_handle = t_ro;

  SimpleStream s_q0, s_q1;
  init_disp_stream(&s_q0, pipe);
  init_disp_stream(&s_q1, pipe);

  // 0) Retire ticket 1 so HW1 async compute is enabled.
  assert(execSubmit(e, 0, &s_q0.s) == 1);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, d->log[0].ticket, 0, NULL, 0, 0);
  execDrain(e);

  // 1) An upload is queued on MAINT (queued_uploads > 0): staging succeeds without blocking; then MAINT's CONVERT encodes the upload, queued_uploads
  // goes to 0, and the staged views are written in the same ticket.
  execGate(e, 1);
  GpuConvertJob j_ro = {.texture = t_ro, .va = 0x8004000000ull, .bytes = 4096};
  execConvertMaintRevive(e, &j_ro, 1);
  assert(atomic_load_explicit(&execObject(t_ro)->queued_uploads, memory_order_acquire) == 1u);
  assert(execStageViewRowForUpload(e, t_ro, 12u, 3u, 5u, 2u, 0) == 1);
  assert(atomic_load_explicit(&d->stage_calls, memory_order_acquire) == 1u);
  assert(!m_has_ready_staged_views(d)); // still queued in MAINT -> not ready yet.
  execGate(e, 0);
  assert(wait_log_count_timeout(d, 2u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_up = d->log[1].ticket;
  assert(d->log[1].hw == 0u);
  assert(atomic_load_explicit(&execObject(t_ro)->queued_uploads, memory_order_acquire) == 0u);
  assert(atomic_load_explicit(&d->stage_flushes, memory_order_acquire) == 1u);
  assert(d->stage_last_flush_ticket == t_up && d->stage_last_flush_hw == 0u);
  pthread_mutex_unlock(&d->mu);

  // 2) The upload is committed (t_up in flight on HW0, queued_uploads == 0): staging is ready at once; the next HW1 submit has the staged views
  // written in a small ticket of their own on HW0 and still runs on HW1.
  assert(execStageViewRowForUpload(e, t_ro, 13u, 4u, 5u, 2u, 0) == 1);
  assert(m_has_ready_staged_views(d) == 1);
  assert(execSubmit(e, 1, &s_q1.s) == 1);
  assert(wait_log_count_timeout(d, 4u, 2000)); // log[2] = HW0 micro-ticket flush, log[3] = HW1 async submit.
  pthread_mutex_lock(&d->mu);
  uint64_t t_micro = d->log[2].ticket;
  uint64_t t_hw1 = d->log[3].ticket;
  assert(d->log[2].hw == 0u);
  assert(d->stage_last_flush_ticket == t_micro && d->stage_last_flush_hw == 0u);
  assert(atomic_load_explicit(&d->stage_flushes, memory_order_acquire) == 2u);
  assert(d->log[3].hw == 1u && d->log[3].wait_ev[0] >= t_micro);
  pthread_mutex_unlock(&d->mu);

  execTicketEnded(e, t_up, 0, NULL, 0, 0);
  execTicketEnded(e, t_micro, 0, NULL, 0, 0);
  execTicketEnded(e, t_hw1, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r78_staged_view_publication\n");
}

static void test_r80_queue_local_convert_hw1(void) {
  // A title compute queue's own CONVERTs (exports, writebacks) stay on HW1, so HW0 does not wait for HW1; those of MAINT stay on HW0.
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = make_tex(e);
  SimpleStream s_init, s_q1, s_q0;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s_q1, pipe);
  init_disp_stream(&s_q0, pipe);

  // Ticket 1: initial commit on HW0 so e->committed > 0.
  assert(execSubmit(e, 0, &s_init.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  // 1) Queue 1 (HW1) submits compute and its own writeback CONVERT in one batch: both must stay on HW1, and no HW0 ticket waits on HW1.
  ExecConvert wb = {.texture = tex, .va = 0x500000ull, .bytes = 4096, .to_title = 1};
  execBatchBegin(e);
  assert(execSubmit(e, 1, &s_q1.s) != 0);
  execConvertAsyncOnQueue(e, 1, &wb, 1, NULL, NULL);
  execBatchEnd(e);
  assert(wait_log_count_timeout(d, 2u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_q1 = d->log[1].ticket;
  assert(d->log[1].hw == 1u); // compute + queue-local CONVERT coalesced onto HW1.
  pthread_mutex_unlock(&d->mu);

  // 2) Concurrent HW0 submit on queue 0 must run on HW0 without waiting on HW1's writeback ticket.
  assert(execSubmit(e, 0, &s_q0.s) != 0);
  assert(wait_log_count_timeout(d, 3u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_q0 = d->log[2].ticket;
  assert(d->log[2].hw == 0u && d->log[2].wait_ev[1] == 0u);
  pthread_mutex_unlock(&d->mu);

  // 3) MAINT CONVERT still runs strictly on HW0 and waits for HW1.
  ExecConvert up = {.texture = tex, .va = 0x600000ull, .bytes = 4096, .to_title = 0};
  execConvertMaintUpload(e, &up, 1);
  assert(wait_log_count_timeout(d, 4u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_maint = d->log[3].ticket;
  assert(d->log[3].hw == 0u && d->log[3].wait_ev[1] >= t_q1);
  pthread_mutex_unlock(&d->mu);

  execTicketEnded(e, t_q1, 0, NULL, 0, 0);
  execTicketEnded(e, t_q0, 0, NULL, 0, 0);
  execTicketEnded(e, t_maint, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r80_queue_local_convert_hw1\n");
}

static void test_r81_async_compute_rt_build_hw1(void) {
  // Compute streams with EXEC_OP_BUILD_AS / EXEC_OP_COPY_AS on a compute queue (hw_class=1) go to HW1 and not to HW0 with all_sync. Changes to ray
  // tracing structures on other queues are ordered through e->rt_sync; HW0 work without ray tracing does not wait.
  ExecBuildAS build_as = {.type = EXEC_RT_TYPE_TLAS, .dst_va = 0x8000010000ull, .instances_va = 0x8000020000ull, .instance_count = 1};
  ExecCopyAS copy_as = {.dst_va = 0x8000030000ull, .src_va = 0x8000010000ull, .mode = EXEC_RT_WRITE_COMPACT_SIZE};
  ExecOp rt_ops[2] = {{EXEC_OP_BUILD_AS, 0}, {EXEC_OP_COPY_AS, 0}};
  ExecStream s_rt_allow = {
    .version = EXEC_VERSION, .nops = 2, .nbuild_as = 1, .ncopy_as = 1,
    .ops = rt_ops, .build_as = &build_as, .copy_as = &copy_as,
  };
  int need_all = 1;
  assert(execStreamNeedsPrimaryHw(&s_rt_allow, &need_all) == 0 && need_all == 0);

  // Mixed BUILD_AS + PASS still forces primary HW0.
  ExecOp mix_ops[2] = {{EXEC_OP_BUILD_AS, 0}, {EXEC_OP_PASS, 0}};
  ExecPass pass_dummy = {0};
  ExecStream s_rt_mix = {
    .version = EXEC_VERSION, .nops = 2, .nbuild_as = 1, .npasses = 1,
    .ops = mix_ops, .build_as = &build_as, .passes = &pass_dummy,
  };
  assert(execStreamNeedsPrimaryHw(&s_rt_mix, &need_all) == 1 && need_all == 0);

  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s_init, s_q0_nonrt;
  init_disp_stream(&s_init, pipe);
  init_disp_stream(&s_q0_nonrt, pipe);

  // Ticket 1: initial commit on HW0 so e->committed > 0.
  assert(execSubmit(e, 0, &s_init.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  // 1) Queue 1 (HW1 async compute) submits BUILD_AS + COPY_AS -> must execute on HW1.
  assert(execSubmit(e, 1, &s_rt_allow) != 0);
  assert(wait_log_count_timeout(d, 2u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_rt_hw1 = d->log[1].ticket;
  assert(d->log[1].hw == 1u);
  pthread_mutex_unlock(&d->mu);

  // 2) Queue 0 (HW0) submits non-RT work -> must execute on HW0 without waiting on HW1 RT ticket.
  assert(execSubmit(e, 0, &s_q0_nonrt.s) != 0);
  assert(wait_log_count_timeout(d, 3u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_q0_nonrt = d->log[2].ticket;
  assert(d->log[2].hw == 0u && d->log[2].wait_ev[1] == 0u);
  pthread_mutex_unlock(&d->mu);

  // 3) Queue 0 (HW0) submits BUILD_AS -> must stay on HW0 AND wait on HW1's RT ticket via e->rt_sync.
  assert(execSubmit(e, 0, &s_rt_allow) != 0);
  assert(wait_log_count_timeout(d, 4u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_rt_hw0 = d->log[3].ticket;
  assert(d->log[3].hw == 0u && d->log[3].wait_ev[1] >= t_rt_hw1);
  pthread_mutex_unlock(&d->mu);

  // 4) Queue 1 (HW1) submits another BUILD_AS -> must run on HW1 AND wait on HW0's RT ticket via e->rt_sync.
  assert(execSubmit(e, 1, &s_rt_allow) != 0);
  assert(wait_log_count_timeout(d, 5u, 2000));
  pthread_mutex_lock(&d->mu);
  uint64_t t_rt_hw1_2 = d->log[4].ticket;
  assert(d->log[4].hw == 1u && d->log[4].wait_ev[0] >= t_rt_hw0);
  pthread_mutex_unlock(&d->mu);

  execTicketEnded(e, t_rt_hw1, 0, NULL, 0, 0);
  execTicketEnded(e, t_q0_nonrt, 0, NULL, 0, 0);
  execTicketEnded(e, t_rt_hw0, 0, NULL, 0, 0);
  execTicketEnded(e, t_rt_hw1_2, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r81_async_compute_rt_build_hw1\n");
}

// Readbacks after a fault run on HW2 and wait for the producer alone
typedef struct { Exec *e; ExecConvert job; ExecRbScope sc; int scoped; uint64_t t; _Atomic int done; } RbCall;
static void *rb_call_fn(void *raw) {
  RbCall *c = raw;
  c->t = execConvertSyncScoped(c->e, &c->job, 1, &c->sc, &c->scoped);
  atomic_store(&c->done, 1);
  return NULL;
}
static int rb_wait_done(RbCall *c, int ms) {
  for (int k = 0; k < ms && !atomic_load(&c->done); k++) usleep(1000);
  return atomic_load(&c->done);
}
static void rb_start(pthread_t *th, RbCall *c, Exec *e, ExecHandle tex, uint64_t va, uint64_t epoch, uint32_t flags) {
  memset(c, 0, sizeof *c);
  c->e = e; c->job = (ExecConvert){.texture = tex, .va = va, .bytes = 4096, .to_title = 1};
  c->sc = (ExecRbScope){.epoch = epoch, .flags = flags};
  assert(!pthread_create(th, NULL, rb_call_fn, c));
}
static ExecHandle rb_make_tex(Exec *e) {
  static int dummy_object;
  ExecHandle h = make_tex(e);
  execObject(h)->object = &dummy_object;   // a materialized twin (exec.c only tests it for NULL)
  return h;
}
static uint64_t rb_last_ticket(MockDev *d, uint32_t at, uint32_t *hw, uint64_t wait[EXEC_HW_QUEUES]) {
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->log[at].ticket;
  if (hw) *hw = d->log[at].hw;
  if (wait) memcpy(wait, d->log[at].wait_ev, sizeof d->log[at].wait_ev);
  pthread_mutex_unlock(&d->mu);
  return t;
}
static void test_r85_scoped_readback_hw2(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = rb_make_tex(e), other = rb_make_tex(e);
  SimpleStream s0, s1, s2, s3, s4;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
  init_disp_stream(&s3, pipe); init_disp_stream(&s4, pipe);
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  // Ticket 1 (ended): committed > 0, and any first-ticket edit barrier is behind us.
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);

  // T1: the producer on HW0. The coherence stamps its write with the arrival counter read after the put.
  assert(execSubmit(e, 0, &s1.s) != 0);
  const uint64_t epoch = execArrivalEpoch(e);
  assert(epoch >= 2);
  assert(wait_log_count_timeout(d, 2u, 2000));   // its own ticket (not coalesced with T2)
  // T2: unrelated later HW0 work; T3: unrelated HW1 (compute queue) work. Both stay in flight.
  assert(execSubmit(e, 0, &s2.s) != 0);
  assert(wait_log_count_timeout(d, 3u, 2000));
  assert(execSubmit(e, 1, &s3.s) != 0);
  assert(wait_log_count_timeout(d, 4u, 2000));
  const uint64_t t1 = rb_last_ticket(d, 1, &hw, NULL); assert(hw == 0u);
  const uint64_t t2 = rb_last_ticket(d, 2, &hw, NULL); assert(hw == 0u && t2 > t1);
  const uint64_t t3 = rb_last_ticket(d, 3, &hw, NULL); assert(hw == 1u);

  // 1) Known producer {HW0, T1}: the readback runs on HW2 and waits on T1 only (not T2, not T3).
  pthread_t th; RbCall c;
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 5u, 2000));
  const uint64_t t4 = rb_last_ticket(d, 4, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == 0u && w[2] == 0u);
  // WAR: later work orders after the HW2 readback (it joined MAINT.sync).
  assert(execSubmit(e, 0, &s4.s) != 0);
  assert(wait_log_count_timeout(d, 6u, 2000));
  const uint64_t t5 = rb_last_ticket(d, 5, &hw, w);
  assert(hw == 0u && w[2] >= t4);
  // The readback completes out of order while T1, T2, T3 and T5 are all still in flight.
  usleep(5000); assert(!atomic_load(&c.done));
  execTicketEnded(e, t4, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000));
  pthread_join(th, NULL);
  assert(c.scoped == 1 && c.t == t4);
  ExecRbStats st; execRbStats(e, &st);
  assert(st.requests == 1 && st.scoped == 1 && st.hw2 == 1 && st.waited_tickets == 1);
  assert(st.wait_saved_tickets == 2);   // T2 (HW0, later than T1) and T3 (HW1)

  // 2) Unknown producer: on HW0, waiting for all queues (HW1's T3 and HW2's T4).
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, EXEC_RB_UNKNOWN);
  assert(wait_log_count_timeout(d, 7u, 2000));
  const uint64_t t6 = rb_last_ticket(d, 6, &hw, w);
  assert(hw == 0u && w[1] >= t3 && w[2] >= t4);
  execTicketEnded(e, t6, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000));
  pthread_join(th, NULL);
  assert(c.scoped == 0 && c.t == t6);
  // Epoch 0 (never stamped) is unknown too; so is the ALIAS flag.
  rb_start(&th, &c, e, tex, 0x700000ull, 0, 0u);
  assert(wait_log_count_timeout(d, 8u, 2000));
  const uint64_t t7 = rb_last_ticket(d, 7, &hw, NULL); assert(hw == 0u);
  execTicketEnded(e, t7, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 0);
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, EXEC_RB_ALIAS);
  assert(wait_log_count_timeout(d, 9u, 2000));
  const uint64_t t8 = rb_last_ticket(d, 8, &hw, NULL); assert(hw == 0u);
  execTicketEnded(e, t8, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 0);

  // 3) A texture that bindless UAVs may write (ever_written): on HW2, waiting on every in-flight shader ticket (T1, T2, T5 on HW0; T3 on HW1), not
  // only the epoch's T1.
  execObject(other)->ever_written = 1;
  rb_start(&th, &c, e, other, 0x900000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 10u, 2000));
  const uint64_t t9 = rb_last_ticket(d, 9, &hw, w);
  assert(hw == 2u && w[0] == t5 && w[1] == t3);
  execTicketEnded(e, t9, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);
  execObject(other)->ever_written = 0;

  // 4) An in-flight convert on an overlapping VA (here a HW1 queue-local writeback, put after the epoch)
  //    is waited on even though its arrival is past the epoch.
  ExecConvert wb = {.texture = other, .va = 0x900800ull, .bytes = 4096, .to_title = 1};
  execConvertAsyncOnQueue(e, 1, &wb, 1, NULL, NULL);
  assert(wait_log_count_timeout(d, 11u, 2000));
  const uint64_t t10 = rb_last_ticket(d, 10, &hw, NULL); assert(hw == 1u);
  rb_start(&th, &c, e, tex, 0x900000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 12u, 2000));
  const uint64_t t11 = rb_last_ticket(d, 11, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == t10);
  execTicketEnded(e, t11, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);

  execRbStats(e, &st);
  assert(st.requests == 6 && st.scoped == 3 && st.hw2 == 3);
  assert(st.fallback_unknown == 2 && st.fallback_alias == 1);
  assert(st.uav_scoped == 1 && st.uav_scoped_obj == 1 && st.uav_scoped_parent == 0);
  assert(st.uav_waited_tickets == 3 && st.uav_saved_tickets == 0);   // T2, T3, T5 (T1 is the epoch's)
  assert(st.fallback_alias_coh == 1 && st.fallback_alias_mem == 0 && st.alias_va == 0);
  assert(st.fallback_lane == 0 && st.fallback_pending == 0);

  // 5) ALIAS_VA: the job's physical bytes also have another guest VA. An in-flight convert at a VA-disjoint
  // address (standing in for a convert through that other VA) is not waited without the flag (VA overlap and
  // texture identity both miss it), and is waited with it: every in-flight convert joins the wait.
  ExecConvert wb2 = {.texture = other, .va = 0xA00000ull, .bytes = 4096, .to_title = 1};
  execConvertAsyncOnQueue(e, 1, &wb2, 1, NULL, NULL);
  assert(wait_log_count_timeout(d, 13u, 2000));
  const uint64_t t12 = rb_last_ticket(d, 12, &hw, NULL); assert(hw == 1u && t12 > t10);
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 14u, 2000));
  const uint64_t t13 = rb_last_ticket(d, 13, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == 0u);
  execTicketEnded(e, t13, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, EXEC_RB_ALIAS_VA);
  assert(wait_log_count_timeout(d, 15u, 2000));
  const uint64_t t14 = rb_last_ticket(d, 14, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == t12);   // both HW1 converts (t10, t12): HW1 runs in order
  execTicketEnded(e, t14, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);

  // 6) ALIAS_MEM (unbacked guest page) falls back, counted as fallback_alias_mem; both sources count in both.
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, EXEC_RB_ALIAS_MEM);
  assert(wait_log_count_timeout(d, 16u, 2000));
  const uint64_t t15 = rb_last_ticket(d, 15, &hw, w); assert(hw == 0u && w[1] >= t12);
  execTicketEnded(e, t15, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 0);
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, EXEC_RB_ALIAS | EXEC_RB_ALIAS_MEM | EXEC_RB_ALIAS_VA);
  assert(wait_log_count_timeout(d, 17u, 2000));
  const uint64_t t16 = rb_last_ticket(d, 16, &hw, NULL); assert(hw == 0u);
  execTicketEnded(e, t16, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 0);

  execRbStats(e, &st);
  assert(st.requests == 10 && st.scoped == 5 && st.hw2 == 5);
  assert(st.fallback_alias == 3 && st.fallback_alias_coh == 2 && st.fallback_alias_mem == 2 && st.alias_va == 1);
  assert(st.fallback_lane == 0 && st.fallback_pending == 0);

  // Retire everything else, in order, and check no fault and no DAG / per-queue monotonic violation.
  const uint64_t rest[] = {t1, t2, t3, t5, t10, t12};
  for (uint32_t k = 0; k < sizeof rest / sizeof rest[0]; k++) execTicketEnded(e, rest[k], 0, NULL, 0, 0);
  execDrain(e);
  assert(execEnded(e) == t16);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r85_scoped_readback_hw2\n");
}

// A bindless-UAV-writable readback (ever_written on the texture or only its parent) waits on every in-flight
// ticket that ran a guest shader (PASS / DISPATCH / LIST) and on none that did not (convert-only tickets here).
static void test_r85c_uav_scoped_readback(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = rb_make_tex(e), par = rb_make_tex(e), cvt = rb_make_tex(e);
  SimpleStream s0, s1, s2;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  // T1: the tracked producer (HW0); then T2: a later shader ticket on HW1.
  assert(execSubmit(e, 0, &s1.s) != 0);
  const uint64_t epoch = execArrivalEpoch(e);
  assert(wait_log_count_timeout(d, 2u, 2000));
  assert(execSubmit(e, 1, &s2.s) != 0);
  assert(wait_log_count_timeout(d, 3u, 2000));
  // C1 (HW0) and C2 (HW1): convert-only tickets after them, on another texture and a disjoint VA: no shader.
  ExecConvert c1 = {.texture = cvt, .va = 0xB00000ull, .bytes = 4096, .to_title = 1};
  ExecConvert c2 = {.texture = cvt, .va = 0xC00000ull, .bytes = 4096, .to_title = 1};
  execConvertAsyncOnQueue(e, 0, &c1, 1, NULL, NULL);
  assert(wait_log_count_timeout(d, 4u, 2000));
  execConvertAsyncOnQueue(e, 1, &c2, 1, NULL, NULL);
  assert(wait_log_count_timeout(d, 5u, 2000));
  const uint64_t t1 = rb_last_ticket(d, 1, &hw, NULL); assert(hw == 0u);
  const uint64_t t2 = rb_last_ticket(d, 2, &hw, NULL); assert(hw == 1u);
  const uint64_t tc1 = rb_last_ticket(d, 3, &hw, NULL); assert(hw == 0u && tc1 > t1);
  const uint64_t tc2 = rb_last_ticket(d, 4, &hw, NULL); assert(hw == 1u && tc2 > t2);

  // a) ever_written on the texture itself.
  execObject(tex)->ever_written = 1;
  pthread_t th; RbCall c;
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 6u, 2000));
  const uint64_t r1 = rb_last_ticket(d, 5, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == t2 && w[2] == 0u);   // not C1 / C2
  execTicketEnded(e, r1, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);
  execObject(tex)->ever_written = 0;

  // b) ever_written only on the parent of a view.
  ExecObject *vo = execObject(tex);
  execObject(par)->ever_written = 1;
  vo->view = 1; vo->parent = par;
  rb_start(&th, &c, e, tex, 0x700000ull, epoch, 0u);
  assert(wait_log_count_timeout(d, 7u, 2000));
  const uint64_t r2 = rb_last_ticket(d, 6, &hw, w);
  assert(hw == 2u && w[0] == t1 && w[1] == t2);
  execTicketEnded(e, r2, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);
  vo->view = 0; vo->parent = 0;
  execObject(par)->ever_written = 0;

  ExecRbStats st; execRbStats(e, &st);
  assert(st.requests == 2);
  assert(st.scoped == 2 && st.hw2 == 2);
  assert(st.uav_scoped == 2 && st.uav_scoped_obj == 1 && st.uav_scoped_parent == 1);
  assert(st.uav_waited_tickets == 2);   // T2 in each (T1 is the epoch's)
  assert(st.uav_saved_tickets == 4);    // C1 and C2 in each
  const uint64_t rest[] = {t1, t2, tc1, tc2};
  for (uint32_t k = 0; k < sizeof rest / sizeof rest[0]; k++) execTicketEnded(e, rest[k], 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r85c_uav_scoped_readback\n");
}
// The UAV rule of a scoped readback keeps only in-flight shader tickets that
// may write a texture (a program with an image store / image atomic, or an unknown store summary). One scenario,
// run plain and per negative control (execTestUploadNeg). Each step puts ONE extra shader ticket in flight after
// the epoch's producer T1 (HW0), runs a readback of an ever_written texture, then retires both:
// a) HW1 dispatch, store summary KNOWN|MEM (buffer writes only) -> skipped (precision)
// b) HW1 dispatch, KNOWN|IMG -> waited (soundness)
// c) HW1 dispatch, unknown summary (stage_stores == 0) -> waited (soundness)
// d) HW0 pass whose only draw's pipeline is KNOWN (no IMG) -> skipped (precision)
// e) HW0 pass whose draw's pipeline is KNOWN|IMG (PS UAV store) -> waited (soundness)
typedef struct { int sound, precise; ExecRbStats st; } TexwOut;
static ExecHandle texw_pipe(Exec *e, uint32_t kind, uint32_t stores) {
  ExecObject o = {.kind = kind, .group = {64, 1, 1}, .guest_group = {64, 1, 1}, .targets = 1, .color = {70}};
  o.stage_stores = stores;
  ExecHandle h = execAdd(e, &o);
  execObject(h)->self_handle = h;
  return h;
}
typedef struct { ExecOp op; ExecPass pass; ExecDraw draw; ExecRaster raster; ExecBind bind; ExecStream s; } TexwPass;
static void texw_pass(TexwPass *p, ExecHandle rt, ExecHandle gpipe) {
  memset(p, 0, sizeof *p);
  p->op = (ExecOp){EXEC_OP_PASS, 0};
  p->pass.color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD};
  p->pass.width = 64; p->pass.height = 64; p->pass.layers = 1; p->pass.first_draw = 0; p->pass.draws = 1;
  p->raster.shading_rate[0] = 1; p->raster.shading_rate[1] = 1; p->raster.topology = 4;
  p->draw = (ExecDraw){.pipeline = gpipe, .count = {3}, .instances = 1};
  p->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .npasses = 1, .ndraws = 1, .nrasters = 1, .nbinds = 1,
                      .ops = &p->op, .passes = &p->pass, .draws = &p->draw, .rasters = &p->raster, .binds = &p->bind};
}
static void texw_case(uint32_t neg, TexwOut *out) {
  memset(out, 0, sizeof *out);
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  execTestUploadNeg(e, neg);
  ExecHandle p_unk = texw_pipe(e, EXEC_PIPE_COMPUTE, 0u);
  ExecHandle p_mem = texw_pipe(e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM);
  ExecHandle p_img = texw_pipe(e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG);
  ExecHandle g_none = texw_pipe(e, EXEC_PIPE_GRAPHICS, XN_STAGE_STORES_KNOWN);
  ExecHandle g_img = texw_pipe(e, EXEC_PIPE_GRAPHICS, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG);
  ExecHandle tex = rb_make_tex(e), rt = rb_make_tex(e);
  execObject(tex)->ever_written = 1;   // a bindless-UAV-writable readback: the UAV rule applies
  SimpleStream s0, s1, sa, sb, sc;
  init_disp_stream(&s0, p_unk); init_disp_stream(&s1, p_unk);
  init_disp_stream(&sa, p_mem); init_disp_stream(&sb, p_img); init_disp_stream(&sc, p_unk);
  TexwPass pd, pe;
  texw_pass(&pd, rt, g_none); texw_pass(&pe, rt, g_img);
  uint32_t hw, nlog = 0; uint64_t w[EXEC_HW_QUEUES];
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  execTicketEnded(e, rb_last_ticket(d, 0, NULL, NULL), 0, NULL, 0, 0);
  execDrain(e);
  // T1: the epoch's producer on HW0, in flight for the whole scenario.
  assert(execSubmit(e, 0, &s1.s) != 0);
  const uint64_t epoch = execArrivalEpoch(e);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  const uint64_t t1 = rb_last_ticket(d, nlog - 1u, &hw, NULL); assert(hw == 0u);
  struct { ExecStream *s; uint32_t q, want_hw; int must_wait, skip_ok; } steps[] = {
    {&sa.s, 1, 1, 0, 1},                         // a) buffer-only dispatch
    {&sb.s, 1, 1, 1, 0},                         // b) image-writing dispatch
    {&sc.s, 1, 1, 1, 0},                         // c) unknown store summary
    {&pd.s, 0, 0, 0, 1},        // d) pass, no IMG anywhere
    {&pe.s, 0, 0, 1, 0},                         // e) pass, PS image store
  };
  int sound = 1, precise = 1;
  for (uint32_t k = 0; k < sizeof steps / sizeof steps[0]; k++) {
    assert(execSubmit(e, steps[k].q, steps[k].s) != 0);
    assert(wait_log_count_timeout(d, ++nlog, 2000));
    const uint64_t tx = rb_last_ticket(d, nlog - 1u, &hw, NULL);
    assert(hw == steps[k].want_hw && tx > t1);
    pthread_t th; RbCall c;
    rb_start(&th, &c, e, tex, 0x700000ull, epoch, 0u);
    assert(wait_log_count_timeout(d, ++nlog, 2000));
    const uint64_t r = rb_last_ticket(d, nlog - 1u, &hw, w);
    assert(hw == 2u);   // scoped on HW2 in every control
    const int waited = w[steps[k].want_hw] == tx;
    if (steps[k].want_hw == 1u) assert(w[0] == t1);   // the epoch's producer, always
    else assert(w[0] == tx || w[0] == t1);
    if (steps[k].must_wait && !waited) sound = 0;
    if (steps[k].skip_ok && waited) precise = 0;
    execTicketEnded(e, r, 0, NULL, 0, 0);
    assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL); assert(c.scoped == 1);
    execTicketEnded(e, tx, 0, NULL, 0, 0);
  }
  execRbStats(e, &out->st);
  execTicketEnded(e, t1, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  out->sound = sound; out->precise = precise;
}
static void test_rb_texw(void) {
  TexwOut o;
  // a) and d) skipped, b) c) e) waited.
  texw_case(0u, &o);
  assert(o.sound && o.precise);
  assert(o.st.uav_scoped == 5 && o.st.uav_skipped_notexw == 2 && o.st.rb_add_uav == 3);
  assert(o.st.rb_add_epoch == 5);   // T1 in each request
  assert(o.st.fallback_pending == 0);
  printf("PASS test_rb_texw\n");
}
// --neg: removing the tk_texw check loses the skip; stamping no ticket as a texture writer loses soundness.
static int r85_10_neg_controls(void) {
  int caught = 0;
  TexwOut o;
  texw_case(EXEC_UP_NEG_TEXW_CHECK, &o);
  if (o.sound && !o.precise) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/2]: texw_check_removed_buffer_only_hw1_ticket_waited\n"); caught++;
  }
  texw_case(EXEC_UP_NEG_TEXW_STAMP, &o);
  if (!o.sound) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/2]: texw_stamp_removed_image_writing_ticket_not_waited\n"); caught++;
  }
  return caught;
}
// ExecTicketArrivalHi = tk_max, the highest arrival dequeued by the ticket's commit, not the arrival
// counter (which counts items only put = queued ahead). Scenario: producer P (2 dispatches on q0) is split across T1
// (op 0) and T2 (op 1) by execStopAt; while held, a label wait W and an unrelated buffer-only dispatch F are put on q1
// (queued, not dequeued, at T2's commit). Then W is released, F commits on HW1 and stays in flight, and a scoped
// readback of P's texture (execConvertSyncScoped) is issued with
// epoch = execTicketArrivalHi(T2): it runs on HW2 and does not wait on F.
typedef struct { uint64_t t1, t2, t_f, t_rb, hi1, hi2, hif, a_p, a_f, now; uint32_t hw; uint64_t w[EXEC_HW_QUEUES]; int scoped; ExecRbStats st; } Et2Out;
static void et2_case(Et2Out *o) {
  memset(o, 0, sizeof *o);
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  ExecHandle p_unk = texw_pipe(e, EXEC_PIPE_COMPUTE, 0u);
  ExecHandle p_mem = texw_pipe(e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM);
  ExecHandle tex = rb_make_tex(e);
  execObject(tex)->ever_written = 1;
  SimpleStream s0, sp, sf, slbl;
  init_disp_stream(&s0, p_unk); init_disp_stream(&sp, p_unk); init_disp_stream(&sf, p_mem);
  sp.ops[1] = sp.ops[0]; sp.s.nops = 2;   // two dispatch ops: split by execStopAt(op 1)
  const uint64_t LBL = 0x8000003000ull;
  init_label_stream(&slbl, LBL, 7);
  uint32_t hw, nlog = 0;
  assert(execSubmit(e, 0, &s0.s) == 1);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  execTicketEnded(e, rb_last_ticket(d, 0, NULL, NULL), 0, NULL, 0, 0);
  execDrain(e);
  // P: op 0 -> T1, then hold before op 1 (P dequeued, still running).
  execStopAt(e, 0, 2, 1);
  assert(execSubmit(e, 0, &sp.s) == 2);
  o->a_p = execArrivalEpoch(e);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  o->t1 = rb_last_ticket(d, nlog - 1u, &hw, NULL); assert(hw == 0u);
  execTicketEnded(e, o->t1, 0, NULL, 0, 0);
  execDrain(e);   // idle once held
  // Put ahead of T2's commit (queued on q1 behind an unmet label wait): arrivals > a_p.
  execWaitLabel(e, 1, LBL, 8, 7);
  assert(execSubmit(e, 1, &sf.s) != 0);
  o->a_f = execArrivalEpoch(e);
  assert(o->a_f >= o->a_p + 2u);
  execResume(e);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  o->t2 = rb_last_ticket(d, nlog - 1u, &hw, NULL); assert(hw == 0u && o->t2 == o->t1 + 1u);
  execTicketEnded(e, o->t2, 0, NULL, 0, 0);   // gfxEnded (tag 3) of the producer's last ticket
  o->hi1 = execTicketArrivalHi(e, o->t1);
  o->hi2 = execTicketArrivalHi(e, o->t2);
  assert(execTicketArrivalHi(e, 0) == 0 && execTicketArrivalHi(e, o->t2 + 1000u) == 0);   // unknown -> 0
  // Release W (label written by a HW0 ticket), then F commits on HW1 and stays in flight.
  assert(execSubmit(e, 0, &slbl.s) != 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  execTicketEnded(e, rb_last_ticket(d, nlog - 1u, NULL, NULL), 0, NULL, 0, 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  o->t_f = rb_last_ticket(d, nlog - 1u, &hw, NULL); assert(hw == 1u);
  o->hif = execTicketArrivalHi(e, o->t_f);   // F's own ticket (W and F dequeued into it)
  o->now = execArrivalEpoch(e);
  pthread_t th; RbCall c;
  rb_start(&th, &c, e, tex, 0x700000ull, o->hi2, 0u);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  o->t_rb = rb_last_ticket(d, nlog - 1u, &o->hw, o->w);
  execTicketEnded(e, o->t_rb, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000));
  pthread_join(th, NULL);
  o->scoped = c.scoped;
  execRbStats(e, &o->st);
  execTicketEnded(e, o->t_f, 0, NULL, 0, 0);
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}
static void test_rb1_tk_max(void) {
  Et2Out o;
  // Both of P's tickets (the split item) are bounded by P's own arrival, which they include; F (put ahead of T2's
  // commit, never dequeued by then) is excluded, so the scoped readback does not wait on it.
  et2_case(&o);
  assert(o.hi1 == o.a_p && o.hi2 == o.a_p);
  assert(o.hi2 < o.a_f && o.hi2 < o.now);
  assert(o.scoped == 1 && o.hw == 2u && o.w[0] == 0u && o.w[1] == 0u);
  assert(o.st.requests == 1 && o.st.scoped == 1 && o.st.rb_add_epoch == 0);
  assert(o.hif >= o.a_f);   // a ticket's bound still covers every item encoded into it
  printf("PASS test_rb1_tk_max\n");
}
// XNATIVE_UP_HW2: scoped MAINT uploads on HW2.
// U2_POS: a scoped upload runs on HW2 waiting on nothing (not the unrelated HW1 ticket); a later HW0 SUBMIT and a later
// HW1 SUBMIT both wait on HW2:T (MAINT.sync.ev[2]), the HW1 one not on that HW0 SUBMIT; a scoped readback of the
// texture waits on HW2:T (I4: conv_vas stamped T, tk_hw 3).
// U2_OPEN (I1): a writeback over the upload's source bytes sits in the open HW0 batch: the upload must stay in that
// HW0 ticket (FIFO) or, on HW2, wait on it.
// U2_RW (gate B on HW2): a raw label write over the source bytes in flight on HW1: the HW2 upload waits on it.
// U2_OFF: XNATIVE_UP_HW2=0: the HW0 path. U2_BATCH: two gated uploads share one HW2 ticket. U2_LAZY: a lazy
// destination (materialized by the ticket that uploads it) stays on HW0 (hw2_fb_other).
enum { U2_POS, U2_OPEN, U2_RW, U2_OFF, U2_BATCH, U2_LAZY };
typedef struct {
  int sound;
  uint32_t hw_up, nrec;
  uint64_t t_up, w_up[EXEC_HW_QUEUES], t_dep;
  uint32_t hw_q0, hw_q1, hw_rb; uint64_t t_q0, w_q0[EXEC_HW_QUEUES], w_q1[EXEC_HW_QUEUES], w_rb[EXEC_HW_QUEUES];
  ExecUpStats st;
} U2Out;
static void u2_case(int how, uint32_t neg, U2Out *o) {
  memset(o, 0, sizeof *o);
  EnvPin p1 = env_pin("XNATIVE_UP_HW2", how == U2_OFF ? "0" : "1"), p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
  UpEnv u; up_env(&u, neg);
  ExecHandle tex = up_tex(u.e), other = up_tex(u.e), tex2 = up_tex(u.e);
  const uint64_t S = 0x8000700000ull;
  pthread_t th; RbCall c; int rb = 0;
  if (how == U2_LAZY) execObject(tex)->lazy = 1;
  if (how == U2_POS || how == U2_OFF || how == U2_LAZY) {
    o->t_up = up_put(&u, tex, S, &o->hw_up, o->w_up);
    o->sound = 1;
    if (how == U2_POS) {
      SimpleStream *a = up_stream(&u), *b = up_stream(&u); init_disp_stream(a, u.pipe); init_disp_stream(b, u.pipe);
      uint32_t at = up_nlog(&u);
      assert(execSubmit(u.e, 0, &a->s) != 0);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      o->t_q0 = rb_last_ticket(u.d, at, &o->hw_q0, o->w_q0);
      at = up_nlog(&u);
      assert(execSubmit(u.e, 1, &b->s) != 0);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      (void)rb_last_ticket(u.d, at, &o->hw_q1, o->w_q1);
      at = up_nlog(&u);
      rb_start(&th, &c, u.e, tex, S, execArrivalEpoch(u.e), 0u); rb = 1;
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      (void)rb_last_ticket(u.d, at, &o->hw_rb, o->w_rb);
    }
  } else if (how == U2_OPEN) {
    const uint32_t at = up_nlog(&u);
    ExecConvert wb = {.texture = other, .va = S + 0x800ull, .bytes = 4096, .to_title = 1};
    ExecConvert j = {.texture = tex, .va = S, .bytes = 4096};
    execBatchBegin(u.e);
    execConvertAsyncOnQueue(u.e, 0, &wb, 1, NULL, NULL);
    execConvertMaintUpload(u.e, &j, 1);
    execBatchEnd(u.e);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    o->nrec = up_nlog(&u) - at;
    uint32_t hw; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 0u);   // the writeback (and maybe the upload) on HW0
    o->sound = 1; o->hw_up = 0u; o->t_up = o->t_dep;
    for (uint32_t k = 1; k < o->nrec; k++) {
      uint64_t w[EXEC_HW_QUEUES]; const uint64_t t = rb_last_ticket(u.d, at + k, &hw, w);
      if (hw == 2u) { o->hw_up = 2u; o->t_up = t; memcpy(o->w_up, w, sizeof w); if (w[0] < o->t_dep) o->sound = 0; }
    }
  } else if (how == U2_RW) {
    SimpleStream *ls = up_stream(&u); init_label_stream(ls, S + 0x800ull, 7);
    const uint32_t at = up_nlog(&u);
    assert(execSubmit(u.e, 1, &ls->s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 1u);
    o->t_up = up_put(&u, tex, S, &o->hw_up, o->w_up);
    o->sound = o->hw_up == 0u || o->w_up[1] >= o->t_dep;
  } else {   // U2_BATCH
    const uint32_t at = up_nlog(&u);
    ExecConvert j1 = {.texture = tex, .va = S, .bytes = 4096}, j2 = {.texture = tex2, .va = S + 0x10000ull, .bytes = 4096};
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    o->nrec = up_nlog(&u) - at;
    o->t_up = rb_last_ticket(u.d, at, &o->hw_up, o->w_up);
    o->sound = 1;
  }
  execUpStats(u.e, &o->st);
  if (rb) {
    // End every ticket (the readback returns when its own ends), then the usual teardown.
    pthread_mutex_lock(&u.d->mu);
    const uint32_t n = u.d->nlog; uint64_t t[64]; uint32_t m = 0;
    for (uint32_t k = 1; k < n && m < 64u; k++) t[m++] = u.d->log[k].ticket;
    pthread_mutex_unlock(&u.d->mu);
    for (uint32_t k = 0; k < m; k++) execTicketEnded(u.e, t[k], 0, NULL, 0, 0);
    assert(rb_wait_done(&c, 2000));
    pthread_join(th, NULL);
    execDrain(u.e);
    assert(!u.d->dag_violation && !u.d->monotonic_violation);
    execDestroy(u.e); free(u.d);
  } else {
    up_done(&u);
  }
  env_unpin(p2); env_unpin(p1); 
}
static void test_up_hw2(void) {
  U2Out o;
  u2_case(U2_POS, 0u, &o);
  assert(o.hw_up == 2u && o.w_up[0] == 0u && o.w_up[1] == 0u && o.w_up[2] == 0u);   // waits on nothing (HW1 skipped)
  assert(o.hw_q0 == 0u && o.w_q0[2] >= o.t_up && o.w_q0[1] == 0u);                    // HW0 waits HW2:T, not HW1
  assert(o.hw_q1 == 1u && o.w_q1[2] >= o.t_up && o.w_q1[0] < o.t_q0);                 // HW1 waits HW2:T, not that HW0
  assert(o.hw_rb == 2u && o.w_rb[2] >= o.t_up);                                        // a readback waits HW2:T
  assert(o.st.scoped == 1 && o.st.hw2_ok == 1 && o.st.hw2_jobs == 1 && o.st.hw2_bytes == 4096 &&
         o.st.hw2_fb_open == 0 && o.st.hw2_fb_other == 0);
  // Case 1: it depends on the open HW0 batch -> kept in it (FIFO), never an unordered HW2 upload.
  u2_case(U2_OPEN, 0u, &o);
  assert(o.sound && o.hw_up == 0u && o.nrec == 1u && o.st.hw2_fb_open == 1 && o.st.hw2_ok == 0);
  // Case 2: an in-flight HW1 raw writer of the source bytes is waited on by HW2.
  u2_case(U2_RW, 0u, &o);
  assert(o.sound && o.hw_up == 2u && o.w_up[1] >= o.t_dep && o.st.hw2_ok == 1);
  // Case 3: XNATIVE_UP_HW2=0 keeps the scoped upload on HW0.
  u2_case(U2_OFF, 0u, &o);
  assert(o.hw_up == 0u && o.w_up[1] == 0u && o.st.scoped == 1 && o.st.hw2_ok == 0 && o.st.hw2_fb_other == 0);
  // Uploads in a row on HW2 share one ticket.
  u2_case(U2_BATCH, 0u, &o);
  assert(o.nrec == 1u && o.hw_up == 2u && o.st.hw2_ok == 2 && o.st.hw2_jobs == 2);
  u2_case(U2_LAZY, 0u, &o);
  assert(o.hw_up == 0u && o.w_up[1] == 0u && o.st.scoped == 1 && o.st.hw2_ok == 0 && o.st.hw2_fb_other == 1);
  assert(o.st.hw2_why[EXEC_UP2_LAZY] == 1 && o.st.hw2_why[EXEC_UP2_SMALL] == 0);   // The reason
  printf("PASS test_up_hw2\n");
}
// An upload on queue 2, a present that waits for it on queue 0, then a ticket of queue 0. The ticket still asks for the upload but is not the first
// to wait: the upload's writes must be marked for its readers all the same. The one after it needs no second mark.
static void test_present_keeps_the_mark(void) {
  EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"), p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
  UpEnv u; up_env(&u, 0u);
  ExecHandle tex = up_tex(u.e), t0 = make_tex(u.e), t1 = make_tex(u.e);
  pthread_mutex_lock(&u.d->mu);
  u.d->p2_waits = 1; u.d->p2_async_mode = 1;
  pthread_mutex_unlock(&u.d->mu);
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  const uint64_t t_up = up_put(&u, tex, 0x8000700000ull, &hw, w);
  assert(hw == 2u);
  execPresentPlanesEx(u.e, 0, t0, t1, 100ull, 0u);
  uint32_t calls = 0; uint64_t waited = 0;
  for (int k = 0; k < 2000 && !calls; k++) {
    pthread_mutex_lock(&u.d->mu);
    calls = u.d->p2_async_calls; waited = u.d->waited_ev[0][2];
    pthread_mutex_unlock(&u.d->mu);
    if (!calls) usleep(1000);
  }
  assert(calls == 1u && waited >= t_up);   // the present has waited for the upload
  for (int second = 0; second < 2; second++) {
    SimpleStream *s = up_stream(&u); init_disp_stream(s, u.pipe);
    const uint32_t at = up_nlog(&u);
    assert(execSubmit(u.e, 0, &s->s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    const uint64_t t = rb_last_ticket(u.d, at, &hw, w);
    assert(hw == 0u && w[2] >= t_up);      // exec.c still names it
    pthread_mutex_lock(&u.d->mu);
    const uint32_t marks = u.d->marks_of[t & 255u], missed = u.d->missed_of[t & 255u];
    pthread_mutex_unlock(&u.d->mu);
    assert(((marks & 4u) != 0u) == !second);
    assert(((missed & 4u) != 0u) == !second);   // and only the new rule marks it
  }
  up_done(&u);
  env_unpin(p2); env_unpin(p1);
  printf("PASS test_present_keeps_the_mark\n");
}
// HW2 upload group members below the size floor (XNATIVE_UP_HW2_MIN_BYTES = 8192; jobs of 4096 / 16384 B).
// M_POS: a 16 KiB upload opens a HW2 ticket; a 4 KiB one queued behind it joins it (one ticket, member_small).
// M_STRICT: XNATIVE_UP_HW2=3 (the floor for members too): the 4 KiB one gets its own HW0 ticket (why small).
// M_RW: a HW1 raw label write over the member's source bytes is in flight: the member must not join the HW2 ticket
// that does not wait on it (its own ticket waits HW1 >= that writer), floor or not.
// M_HEAD: a lone 4 KiB upload stays on HW0 (why small, small_lt64k).
enum { M_POS, M_STRICT, M_RW, M_HEAD };
typedef struct { int sound; uint32_t nrec, hw[2]; uint64_t t_dep, w[2][EXEC_HW_QUEUES]; ExecUpStats st; } M49Out;
static void m49_case(int how, uint32_t neg, M49Out *o) {
  memset(o, 0, sizeof *o);
  EnvPin p1 = env_pin("XNATIVE_UP_HW2", how == M_STRICT ? "3" : "1"),
         p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
  UpEnv u; up_env(&u, neg);
  ExecHandle tex = up_tex(u.e), tex2 = up_tex(u.e);
  const uint64_t S = 0x8000700000ull, S2 = S + 0x10000ull;
  if (how == M_RW) {
    SimpleStream *ls = up_stream(&u); init_label_stream(ls, S2 + 0x800ull, 7);
    const uint32_t at = up_nlog(&u);
    assert(execSubmit(u.e, 1, &ls->s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 1u);
  }
  const uint32_t at = up_nlog(&u);
  ExecConvert j1 = {.texture = tex, .va = S, .bytes = 16384}, j2 = {.texture = tex2, .va = S2, .bytes = 4096};
  if (how == M_HEAD) {
    execConvertMaintUpload(u.e, &j2, 1);
  } else {
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    execGate(u.e, 0);
  }
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  usleep(50000);
  o->nrec = up_nlog(&u) - at;
  assert(o->nrec >= 1u && o->nrec <= 2u);
  for (uint32_t k = 0; k < o->nrec; k++) (void)rb_last_ticket(u.d, at + k, &o->hw[k], o->w[k]);
  // The member (j2) is in the last ticket: it must wait on the HW1 writer of its bytes (unless FIFO on HW1 itself).
  const uint32_t m = o->nrec - 1u;
  o->sound = how != M_RW || o->hw[m] == 1u || o->w[m][1] >= o->t_dep;
  execUpStats(u.e, &o->st);
  up_done(&u);
  env_unpin(p2); env_unpin(p1); 
}
static void test_up_hw2_member(void) {
  M49Out o;
  m49_case(M_POS, 0u, &o);
  assert(o.nrec == 1u && o.hw[0] == 2u && o.w[0][1] == 0u && o.st.hw2_ok == 2 && o.st.hw2_member_small == 1 &&
         o.st.hw2_fb_other == 0);
  m49_case(M_STRICT, 0u, &o);
  assert(o.nrec == 2u && o.hw[0] == 2u && o.hw[1] == 0u && o.st.hw2_ok == 1 && o.st.hw2_member_small == 0);
  assert(o.st.hw2_fb_other == 1 && o.st.hw2_why[EXEC_UP2_SMALL] == 1 && o.st.hw2_small_bytes == 4096 && o.st.hw2_small_lt64k == 1);
  m49_case(M_RW, 0u, &o);
  if (!(o.sound && o.nrec == 2u && o.hw[0] == 2u && o.w[0][1] < o.t_dep))
    fprintf(stderr, "M_RW: sound=%d nrec=%u hw=%u,%u w01=%llu w11=%llu t_dep=%llu\n", o.sound, o.nrec, o.hw[0], o.hw[1],
            (unsigned long long)o.w[0][1], (unsigned long long)o.w[1][1], (unsigned long long)o.t_dep);
  // The member is carried out of the HW2 ticket (its wait is not in it) and runs alone: below the floor, on HW0,
  // waiting the HW1 writer (gate B / tk_rw on HW0 is the same exact wait).
  assert(o.sound && o.nrec == 2u && o.hw[0] == 2u && o.w[0][1] < o.t_dep && o.hw[1] == 0u && o.w[1][1] >= o.t_dep);
  m49_case(M_HEAD, 0u, &o);
  assert(o.nrec == 1u && o.hw[0] == 0u && o.st.hw2_ok == 0 && o.st.hw2_why[EXEC_UP2_SMALL] == 1 && o.st.hw2_small_lt64k == 1);
  uint64_t sum = 0;
  for (int k = 0; k < EXEC_UP2_N; k++) sum += o.st.hw2_why[k];
  assert(sum == o.st.hw2_fb_other);   // exactly one reason per hw2_fb_other
  printf("PASS test_up_hw2_member\n");
}
// --neg: a below-floor member that joins the HW2 ticket without its own wait check races the HW1 writer.
static int r86_49_neg_controls(void) {
  M49Out o;
  m49_case(M_RW, EXEC_UP_NEG_HW2_MEMBER, &o);
  if (!o.sound) { fprintf(stderr, "NEG_CONTROL_CAUGHT[1/1]: member_wait_check_removed_hw2_member_races_hw1_writer\n"); return 1; }
  return 0;
}
// --neg: without I1 the upload leaves the open HW0 batch unordered; without gate B it races the HW1 writer.
static int r85_12a_neg_controls(void) {
  int caught = 0;
  U2Out o;
  u2_case(U2_OPEN, EXEC_UP_NEG_HW2_OPEN, &o);
  if (!o.sound) { fprintf(stderr, "NEG_CONTROL_CAUGHT[1/2]: open_dep_removed_hw2_upload_overtakes_open_hw0_writer\n"); caught++; }
  u2_case(U2_RW, EXEC_UP_NEG_SRC, &o);
  if (!o.sound) { fprintf(stderr, "NEG_CONTROL_CAUGHT[2/2]: gate_B_removed_hw2_upload_races_hw1_raw_writer\n"); caught++; }
  return caught;
}
// Edit tickets for fresh maps on MAPS do not join hw1/hw2 while a peer ticket is in flight. Remaps do. Every later hw1 ticket still waits on the edit
// ticket (edit_sync_ticket).
typedef enum { P2V_DEFAULT, P2V_REMAP, P2V_COUNT } P2Variant;
static void test_p2_map_narrow_inflight(void) {
  for (int v = 0; v < P2V_COUNT; v++) {
    MockDev *d = calloc(1, sizeof *d);
    assert(d != NULL);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    const int narrow = v == P2V_DEFAULT;
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0, s1, s2;
    init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    assert(execSubmit(e, 1, &s1.s) != 0); // ticket 2 stays in flight on hw1
    assert(wait_log_count_timeout(d, 2u, 2000));
    assert(d->log[1].hw == 1 && d->log[1].ticket == 2);
    const uint64_t sync_before = d->sync_hw_calls;
    ExecMap m = {v == P2V_REMAP ? MEM_LO + MEM_PAGE : MOCK_FRESH_BASE, 0, 1};
    uint32_t page = 7;
    assert(execMapAsync(e, &m, 1, &page, 1, NULL, NULL));
    assert(wait_log_count_timeout(d, 3u, 2000));
    assert(d->log[2].hw == 0 && d->log[2].ticket == 3 && d->log[2].barrier);
    ExecP2Stats ps;
    execP2Stats(e, &ps);
    assert(ps.map_tickets == 1);
    if (narrow) {
      // The edit does not wait for in-flight hw1 ticket 2.
      assert(d->log[2].wait_ev[1] == 0 && d->sync_hw_calls == sync_before);
      assert(ps.map_narrowed == 1 && ps.map_peer_skipped == 1 && ps.map_empty == 1);
    } else {
      // Live remap: hw0 drains hw1 ticket 2 before memGpuSubmit.
      assert(d->log[2].wait_ev[1] == 2 && d->sync_hw_calls == sync_before + 1);
      assert(g_mem.map_sync_hw_before_submit == sync_before + 1);
      assert(ps.map_narrowed == 0 && ps.map_peer_skipped == 0);
      assert(ps.map_fallback_live == 1 && ps.map_fallback_mode == 0);
    }
    // ORDERING: a later hw1 ticket must observe the page edit whatever the mode.
    assert(execSubmit(e, 1, &s2.s) != 0);
    assert(wait_log_count_timeout(d, 4u, 2000));
    assert(d->log[3].hw == 1 && d->log[3].ticket == 4 && d->log[3].wait_ev[0] >= 3);
    execP2Stats(e, &ps);
    assert(ps.edit_sync_req == 1 && ps.edit_sync_new == 1);
    // A second hw1 ticket carries the same in-flight edit but is not a new wait.
    SimpleStream s3; init_disp_stream(&s3, pipe);
    assert(execSubmit(e, 1, &s3.s) != 0);
    assert(wait_log_count_timeout(d, 5u, 2000));
    execP2Stats(e, &ps);
    assert(ps.edit_sync_req == 2 && ps.edit_sync_new == 1);
    // Out-of-order completion: the edit (hw0) finishes before hw1 ticket 2.
    execTicketEnded(e, 3, 0, NULL, 0, 0);
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    execTicketEnded(e, 4, 0, NULL, 0, 0);
    execTicketEnded(e, 5, 0, NULL, 0, 0);
    execDrain(e);
    assert(execEnded(e) == 5 && g_mem.applied_edits == 1);
    assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
    execDestroy(e);
    free(d);
  }
  printf("PASS test_p2_map_narrow_inflight\n");
}

// One map run that also emits conversion jobs is split while a peer
// is in flight. The edit ticket goes first (no join), then a jobs ticket that
// joins every HW queue before it converts. Completion callbacks report the
// jobs ticket.
static void test_p2_map_jobs_split_ordering(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s1, s2;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(execSubmit(e, 1, &s1.s) != 0); // ticket 2 in flight on hw1
  assert(wait_log_count_timeout(d, 2u, 2000));
  d->mapped_job_tex = make_tex(e);
  ExecMap m = {MOCK_FRESH_BASE + 3 * MEM_PAGE, 0, 1};
  uint32_t page = 9;
  Step12MapExRec r = {0};
  assert(execMapAsyncEx(e, &m, 1, &page, 1, on_step12_map_ex, &r));
  assert(wait_log_count_timeout(d, 4u, 2000));
  assert(d->log[2].hw == 0 && d->log[2].ticket == 3 && d->log[2].wait_ev[1] == 0 && d->log[2].barrier);
  assert(d->log[3].hw == 0 && d->log[3].ticket == 4 && d->log[3].wait_ev[1] == 2); // jobs join hw1
  assert(d->mapped_jobs_emitted == 1);
  ExecP2Stats ps;
  execP2Stats(e, &ps);
  assert(ps.map_narrowed == 1 && ps.map_jobs_split == 1 && ps.map_empty == 0);
  assert(execSubmit(e, 1, &s2.s) != 0);
  assert(wait_log_count_timeout(d, 5u, 2000));
  assert(d->log[4].hw == 1 && d->log[4].wait_ev[0] >= 4);
  for (uint64_t t = 2; t <= 5; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
  execDrain(e);
  assert(atomic_load(&r.calls) == 1 && atomic_load(&r.ok) && atomic_load(&r.ticket) == 4);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_p2_map_jobs_split_ordering\n");
}

// A fresh-map run's split conversion-jobs ticket (HW0) joins only the HW
// queues the jobs depend on. Scenario: ticket 2 a dispatch in flight on HW1,
// then a fresh map whose.mapped callback converts a materialized read-only twin (up_tex). hw1_user: the device bound
// that twin in ticket 2 (last_used_ticket). Out: the jobs ticket's HW1 wait and the P2 counters; a later HW1 submit
// still follows the jobs (MAINT.sync).
typedef struct { uint64_t w1, t_jobs, w_after0; uint32_t hw_jobs; ExecP2Stats ps; } R16a3Out;
static void r16a3_case(uint32_t neg, int hw1_user, R16a3Out *o) {
  memset(o, 0, sizeof *o);
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
  execTestUploadNeg(e, neg);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s1, s2;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(execSubmit(e, 1, &s1.s) != 0);   // ticket 2 in flight on hw1
  assert(wait_log_count_timeout(d, 2u, 2000));
  const ExecHandle tex = up_tex(e);
  if (hw1_user) atomic_store(&execObject(tex)->last_used_ticket, 2ull);   // the device bound it in ticket 2
  d->mapped_job_tex = tex;
  ExecMap m = {MOCK_FRESH_BASE + 3 * MEM_PAGE, 0, 1};
  uint32_t page = 9;
  Step12MapExRec r = {0};
  assert(execMapAsyncEx(e, &m, 1, &page, 1, on_step12_map_ex, &r));
  assert(wait_log_count_timeout(d, 4u, 2000));
  pthread_mutex_lock(&d->mu);
  assert(d->log[2].hw == 0 && d->log[2].ticket == 3 && d->log[2].wait_ev[1] == 0);   // the edit ticket (narrowed)
  o->hw_jobs = d->log[3].hw; o->t_jobs = d->log[3].ticket; o->w1 = d->log[3].wait_ev[1];
  pthread_mutex_unlock(&d->mu);
  assert(d->mapped_jobs_emitted == 1);
  execP2Stats(e, &o->ps);
  assert(execSubmit(e, 1, &s2.s) != 0);   // a later HW1 submit (a reader of the converted twin) follows the jobs
  assert(wait_log_count_timeout(d, 5u, 2000));
  pthread_mutex_lock(&d->mu);
  assert(d->log[4].hw == 1);
  o->w_after0 = d->log[4].wait_ev[0];
  pthread_mutex_unlock(&d->mu);
  for (uint64_t t = 2; t <= 5; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
  execDrain(e);
  assert(atomic_load(&r.calls) == 1 && atomic_load(&r.ok) && atomic_load(&r.ticket) == 4);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}
// Property (for --neg): the jobs of a twin with an in-flight HW1 reader wait on that HW1 ticket.
static int r16a3_waits_on_hw1_reader(uint32_t neg) {
  R16a3Out o; r16a3_case(neg, 1, &o);
  return o.hw_jobs == 0u && o.t_jobs == 4u && o.w1 >= 2u;
}
static void test_r86_16a3_map_narrow_join(void) {
  R16a3Out o;
  // (a) a fresh twin, no HW1 user: the jobs ticket does not wait on HW1 (narrowed; the skipped HW1 join counted)
  r16a3_case(0, 0, &o);
  assert(o.hw_jobs == 0 && o.t_jobs == 4 && o.w1 == 0);
  assert(o.ps.map_jobs_split == 1 && o.ps.map_jobs_narrow == 1 && o.ps.map_jobs_narrow_fb == 0 && o.ps.map_jobs_hw_skipped >= 1);
  assert(o.w_after0 >= 4);   // RAW: the later HW1 reader still follows the jobs
  // (b) the twin has an in-flight HW1 reader (ticket 2): the jobs wait on it (WAR)
  r16a3_case(0, 1, &o);
  assert(o.hw_jobs == 0 && o.t_jobs == 4 && o.w1 >= 2 && o.ps.map_jobs_narrow == 1 && o.w_after0 >= 4);
  assert(r16a3_waits_on_hw1_reader(0));
  printf("PASS test_r86_16a3_map_narrow_join\n");
}

// For a twin that shaders can reach without a binding (a published row, ever written, UAV / RT usage) the jobs ticket waits on every in-flight HW1+
// guest-shader ticket (tk_shd: a possible bindless reader or UAV writer) instead of every HW queue. Scenario as r16a3_case: ticket 1 ended, ticket 2
// in flight on HW1 (hw1_kind 0: a dispatch, 1: a texture copy of two unrelated textures: no guest shader), then a fresh map whose .mapped callback
// converts the twin (vis: 0 none, 1 row published, 2 UAV usage, 3 RT usage, 4 ever written). Out: the jobs ticket's HW1 wait and the counters.
typedef struct { uint64_t w1, w2, t_jobs, t_hw1, w_after0; uint32_t hw_jobs; ExecP2Stats ps; } R19cOut;
static void r19c_case(uint32_t neg, int vis, int hw1_kind, R19cOut *o) {
  memset(o, 0, sizeof *o);
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
  execTestUploadNeg(e, neg);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s1, s2;
  init_disp_stream(&s0, pipe); init_disp_stream(&s2, pipe);
  if (hw1_kind == 0) init_disp_stream(&s1, pipe);
  else init_copy_stream(&s1, make_tex(e), make_tex(e), EXEC_COPY_TEXTURE);
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, 1u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execDrain(e);
  assert(execSubmit(e, 1, &s1.s) != 0);   // ticket 2 in flight on HW1
  assert(wait_log_count_timeout(d, 2u, 2000));
  pthread_mutex_lock(&d->mu);
  assert(d->log[1].hw == 1 && d->log[1].ticket == 2);
  o->t_hw1 = d->log[1].ticket;
  pthread_mutex_unlock(&d->mu);
  const ExecHandle tex = up_tex(e);
  ExecObject *x = execObject(tex);
  if (vis == 1) execMarkRowPublished(e, tex);
  else if (vis == 2) x->usage |= 2u;
  else if (vis == 3) x->usage |= 4u;
  else if (vis == 4) x->ever_written = 1;
  d->mapped_job_tex = tex;
  ExecMap m = {MOCK_FRESH_BASE + 3 * MEM_PAGE, 0, 1};
  uint32_t page = 9;
  Step12MapExRec r = {0};
  assert(execMapAsyncEx(e, &m, 1, &page, 1, on_step12_map_ex, &r));
  assert(wait_log_count_timeout(d, 4u, 2000));
  pthread_mutex_lock(&d->mu);
  assert(d->log[2].hw == 0 && d->log[2].ticket == 3 && d->log[2].wait_ev[1] == 0);   // the edit ticket (narrowed)
  o->hw_jobs = d->log[3].hw; o->t_jobs = d->log[3].ticket; o->w1 = d->log[3].wait_ev[1]; o->w2 = d->log[3].wait_ev[2];
  pthread_mutex_unlock(&d->mu);
  assert(d->mapped_jobs_emitted == 1);
  execP2Stats(e, &o->ps);
  assert(execSubmit(e, 1, &s2.s) != 0);   // a later HW1 reader of the converted twin follows the jobs (RAW)
  assert(wait_log_count_timeout(d, 5u, 2000));
  pthread_mutex_lock(&d->mu);
  assert(d->log[4].hw == 1);
  o->w_after0 = d->log[4].wait_ev[0];
  pthread_mutex_unlock(&d->mu);
  for (uint64_t t = 2; t <= 5; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
  execDrain(e);
  assert(atomic_load(&r.calls) == 1 && atomic_load(&r.ok) && atomic_load(&r.ticket) == 4);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}
// Properties (for --neg): the jobs of a twin with a published row (a bindless reader may hold it: WAR) / with UAV usage
// (a bindless UAV writer: WAW) wait on the in-flight HW1 guest-shader ticket.
static int r19c_waits_on_hw1_bindless_reader(uint32_t neg) {
  R19cOut o; r19c_case(neg, 1, 0, &o);
  return o.hw_jobs == 0u && o.t_jobs == 4u && o.w1 >= o.t_hw1 && o.w_after0 >= 4u;
}
static int r19c_waits_on_hw1_uav_writer(uint32_t neg) {
  R19cOut o; r19c_case(neg, 2, 0, &o);
  return o.hw_jobs == 0u && o.t_jobs == 4u && o.w1 >= o.t_hw1 && o.w_after0 >= 4u;
}
static void test_map_narrow_v2(void) {
  R19cOut o;
  // (1) every such reason with an in-flight HW1 shader ticket: narrowed (no refusal). Row_pub (1), UAV (2) and ever_written (4) wait on HW1 shaders
  // (WAR / UAV WAW); RT usage alone (3, usage==4u) does not, because render passes and clears run on HW0 only (copies stamp last_used_ticket).
  for (int vis = 1; vis <= 4; vis++) {
    r19c_case(0, vis, 0, &o);
    if (vis == 3) {
      assert(o.hw_jobs == 0 && o.t_jobs == 4 && o.w1 == 0 && o.w_after0 >= 4);
      assert(o.ps.map_jobs_split == 1 && o.ps.map_jobs_narrow == 1 && o.ps.map_jobs_narrow_fb == 0);
      assert(o.ps.map_jobs_narrow_vis == 1 && o.ps.map_jobs_vis_tk == 0 && o.ps.map_jobs_hw_skipped >= 1);
    } else {
      assert(o.hw_jobs == 0 && o.t_jobs == 4 && o.w1 == o.t_hw1 && o.w_after0 >= 4);
      assert(o.ps.map_jobs_split == 1 && o.ps.map_jobs_narrow == 1 && o.ps.map_jobs_narrow_fb == 0);
      assert(o.ps.map_jobs_narrow_vis == 1 && o.ps.map_jobs_vis_tk == 1);
    }
  }
  // (2) the in-flight HW1 ticket runs no guest shader (a texture copy of other textures): not waited on.
  for (int vis = 1; vis <= 4; vis++) {
    r19c_case(0, vis, 1, &o);
    assert(o.hw_jobs == 0 && o.t_jobs == 4 && o.w1 == 0 && o.w_after0 >= 4);
    assert(o.ps.map_jobs_narrow == 1 && o.ps.map_jobs_narrow_vis == 1 && o.ps.map_jobs_vis_tk == 0 && o.ps.map_jobs_hw_skipped >= 1);
  }
  // (3) a twin without any such reason: only its own users count (not counted as vis).
  r19c_case(0, 0, 0, &o);
  assert(o.w1 == 0 && o.ps.map_jobs_narrow == 1 && o.ps.map_jobs_narrow_vis == 0 && o.ps.map_jobs_vis_tk == 0);
  // (5) the planted bugs are visible: skipping HW1 shader tickets drops the WAR / WAW wait.
  assert(r19c_waits_on_hw1_bindless_reader(0) && r19c_waits_on_hw1_uav_writer(0));
  assert(!r19c_waits_on_hw1_bindless_reader(EXEC_UP_NEG_MAP_VIS_SHD) && !r19c_waits_on_hw1_uav_writer(EXEC_UP_NEG_MAP_VIS_SHD));
  printf("PASS test_map_narrow_v2\n");
}
static int r86_19c_neg_controls(void) {
  int caught = 0;
  if (!r19c_waits_on_hw1_bindless_reader(EXEC_UP_NEG_MAP_VIS_SHD)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/2]: vis_scoped_map_jobs_skip_inflight_hw1_bindless_reader\n"); caught++;
  }
  if (!r19c_waits_on_hw1_uav_writer(EXEC_UP_NEG_MAP_VIS_SHD)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/2]: vis_scoped_map_jobs_skip_inflight_hw1_uav_writer\n"); caught++;
  }
  return caught;
}

// Who is made to wait for all queues, the shadow counters, and maps on title queues that wait for less. A title-queue stream [MAP, (DISPATCH)] at one
// page (page MEM_NONE: an unmap); flags: EXEC_ORDER_TOTAL makes the stream's other ops need the wait for all queues, so they show whether they took
// over the map ticket's narrower wait.
typedef struct { ExecOp ops[2]; ExecMap map; uint32_t page; ExecDispatch disp; ExecBind bind; ExecStream s; } TqMapStream;
static void init_tq_map_stream(TqMapStream *st, uint64_t va, uint32_t page, ExecHandle pipe, uint32_t flags) {
  memset(st, 0, sizeof *st);
  st->ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  st->map = (ExecMap){.va = va, .first_page = 0, .pages = 1};
  st->page = page;
  uint32_t n = 1;
  if (pipe) {
    st->ops[1] = (ExecOp){EXEC_OP_DISPATCH, 0};
    st->disp = (ExecDispatch){.pipeline = pipe, .count = {1, 1, 1}};
    n = 2;
  }
  st->s = (ExecStream){.version = EXEC_VERSION, .flags = flags, .nops = n, .ops = st->ops, .nmaps = 1, .maps = &st->map,
                       .npage_list = 1, .page_list = &st->page, .ndispatches = pipe ? 1u : 0u, .dispatches = &st->disp,
                       .nbinds = pipe ? 1u : 0u, .binds = &st->bind};
}
#define R86_LIVE_VA (MEM_LO + 8ull * MEM_PAGE)   // mock memGpuPageAt: a mapped page (a remap / unmap is live)
typedef struct {
  MockDev *d; Exec *e; ExecHandle pipe; SimpleStream s[4]; TqMapStream m; uint64_t t_hw1;
} TqEnv;
// Ticket 1 ended; then `hw1` in flight on HW1 (0: a dispatch on queue 1). Env pins are the caller's.
static void tq_env(TqEnv *u, uint32_t neg) {
  memset(u, 0, sizeof *u);
  u->d = calloc(1, sizeof *u->d);
  assert(u->d);
  u->e = make_exec(u->d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  execTestUploadNeg(u->e, neg);
  u->pipe = make_compute_pipe(u->e);
  init_disp_stream(&u->s[0], u->pipe);
  assert(execSubmit(u->e, 0, &u->s[0].s) != 0);
  assert(wait_log_count_timeout(u->d, 1u, 2000));
  execTicketEnded(u->e, 1, 0, NULL, 0, 0);
  execDrain(u->e);
}
static void tq_stream_done(ExecStream *s, void *ctx) { (void)s; atomic_store((_Atomic int *)ctx, 1); }
static uint32_t tq_nlog(TqEnv *u) { pthread_mutex_lock(&u->d->mu); uint32_t n = u->d->nlog; pthread_mutex_unlock(&u->d->mu); return n; }
static uint64_t tq_sync_calls(TqEnv *u) { pthread_mutex_lock(&u->d->mu); uint64_t n = u->d->sync_hw_calls; pthread_mutex_unlock(&u->d->mu); return n; }
// The HW1 work in flight: kind 0 a dispatch, 1 a queue-local writeback convert of [va, va + 4096), 2 a label at va.
static uint64_t tq_hw1(TqEnv *u, int kind, uint64_t va) {
  const uint32_t at = tq_nlog(u);
  if (kind == 0) { init_disp_stream(&u->s[1], u->pipe); assert(execSubmit(u->e, 1, &u->s[1].s) != 0); }
  else if (kind == 1) {
    ExecConvert wb = {.texture = make_tex(u->e), .va = va, .bytes = 4096, .to_title = 1};
    execConvertAsyncOnQueue(u->e, 1, &wb, 1, NULL, NULL);
  } else { init_label_stream(&u->s[1], va, 5); assert(execSubmit(u->e, 1, &u->s[1].s) != 0); }
  assert(wait_log_count_timeout(u->d, at + 1u, 2000));
  uint32_t hw; const uint64_t t = rb_last_ticket(u->d, at, &hw, NULL);
  assert(hw == 1u);
  u->t_hw1 = t;
  return t;
}
static void tq_done(TqEnv *u) {
  pthread_mutex_lock(&u->d->mu);
  const uint32_t n = u->d->nlog;
  uint64_t t[64]; uint32_t m = 0;
  for (uint32_t k = 1; k < n && m < 64u; k++) t[m++] = u->d->log[k].ticket;
  pthread_mutex_unlock(&u->d->mu);
  // A test may have ended a ticket itself (and waited for the contiguous frontier to pass it).
  for (uint32_t k = 0; k < m; k++) if (t[k] > execEnded(u->e)) execTicketEnded(u->e, t[k], 0, NULL, 0, 0);
  execDrain(u->e);
  assert(!u->d->dag_violation && !u->d->monotonic_violation && u->d->fault_msg[0] == 0);
  execDestroy(u->e);
  free(u->d);
}
// A fresh title-queue map in an EXEC_ORDER_TOTAL stream [MAP, DISPATCH] with HW1 work in flight. Out: the map
// ticket's HW1 wait, and the HW1 wait of the ticket that holds the dispatch (the last one). Property (returned): the
// dispatch waits on the in-flight HW1 ticket (its stream needs the all-HW join), whatever the map ticket waited on.
typedef struct { uint32_t nt; uint64_t t_map, w_map1, w_last1, t_hw1, sync_calls; int map_barrier; ExecP2Stats ps; uint8_t site_map, sub_map, site_last; } TqOut;
static int tq_l1_case(uint32_t neg, uint64_t va, uint32_t page, uint32_t flags, TqOut *o) {
  TqEnv u; tq_env(&u, neg);
  memset(o, 0, sizeof *o);
  o->t_hw1 = tq_hw1(&u, 0, 0);
  const uint32_t at = tq_nlog(&u);
  const uint64_t sc = tq_sync_calls(&u);
  init_tq_map_stream(&u.m, va, page, u.pipe, flags);
  _Atomic int fin = 0;
  u.m.s.done = tq_stream_done; u.m.s.ctx = (void *)&fin;   // tickets stay in flight (manual): no execDrain
  assert(execSubmit(u.e, 0, &u.m.s) != 0);
  for (int k = 0; k < 4000 && !atomic_load(&fin); k++) usleep(1000);
  assert(atomic_load(&fin));
  const uint32_t n = tq_nlog(&u);
  o->nt = n - at;
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  o->t_map = rb_last_ticket(u.d, at, &hw, w);
  assert(hw == 0u);
  o->w_map1 = w[1];
  pthread_mutex_lock(&u.d->mu); o->map_barrier = u.d->log[at].barrier; pthread_mutex_unlock(&u.d->mu);
  const uint64_t t_last = rb_last_ticket(u.d, n - 1u, &hw, w);
  assert(hw == 0u);
  o->w_last1 = w[1];
  o->sync_calls = tq_sync_calls(&u) - sc;
  execP2Stats(u.e, &o->ps);
  (void)execTicketAllSite(u.e, o->t_map, &o->site_map, &o->sub_map);
  (void)execTicketAllSite(u.e, t_last, &o->site_last, NULL);
  tq_done(&u);
  return o->w_last1 >= o->t_hw1;
}
static void test_l1_tq_fresh_map(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");   // wsrc_on (L0 attribution); no frame ever reaches it
  TqOut o;
  {  // (1) the edit ticket skips HW1 and commits alone; the dispatch re-begins all-HW.
    assert(tq_l1_case(0, MOCK_FRESH_BASE + 5 * MEM_PAGE, 9, EXEC_ORDER_TOTAL, &o));
    assert(o.nt == 2u && o.map_barrier && o.w_map1 == 0u && o.w_last1 == o.t_hw1 && o.sync_calls == 0u);
    assert(o.ps.map_narrowed == 1 && o.ps.map_narrowed_tq == 1 && o.ps.map_peer_skipped == 1 && o.ps.map_empty == 1);
    assert(o.ps.map_fallback_mode == 0 && o.ps.map_fallback_live == 0 && o.ps.map_narrowed_live == 0);
    assert(o.site_map == EXEC_ALL_SITE_NONE && o.site_last == EXEC_ALL_SITE_STREAM);   // narrowed / the stream's join
  }
  {  // (2) without EXEC_ORDER_TOTAL: the dispatch waits on what queue 0 waits on (nothing on HW1). It
     //     joins the FRESH edit ticket (1 ticket).
    (void)tq_l1_case(0, MOCK_FRESH_BASE + 5 * MEM_PAGE, 9, 0, &o);
    assert(o.nt == 1u && o.map_barrier && o.w_map1 == 0u && o.w_last1 == 0u && o.ps.map_narrowed_tq == 1 && o.site_last == 0);
  }
  {  // (5) the title's own fence wait on HW1 work still binds a narrowed edit ticket (queue[q].sync).
    TqEnv u; tq_env(&u, 0);
    uint64_t cell = 0;
    ExecFence *f = execFence(u.e, &cell);
    const uint64_t t1 = tq_hw1(&u, 0, 0);
    execSignal(u.e, 1, f, 1);
    execWait(u.e, 0, f, 1);
    const uint32_t at = tq_nlog(&u);
    init_tq_map_stream(&u.m, MOCK_FRESH_BASE + 6 * MEM_PAGE, 3, 0, 0);
    assert(execSubmit(u.e, 0, &u.m.s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
    (void)rb_last_ticket(u.d, at, &hw, w);
    ExecP2Stats ps; execP2Stats(u.e, &ps);
    assert(tq_nlog(&u) == at + 1u && hw == 0u && w[1] == t1 && ps.map_narrowed_tq == 1);
    tq_done(&u);
  }
  env_unpin(pp);
  printf("PASS test_l1_tq_fresh_map\n");
}
// A live edit of [va, va + 64 KiB) on queue 0 (q < MAPS) or MAPS while `kind` HW1 work is
// in flight (tq_hw1 at hw1_va). Out: the edit ticket's HW1 wait and the sync_hw wait before memGpuSubmit.
typedef struct { uint64_t t_hw1, t_map, w_map1, sync_w1, sync_calls; ExecP2Stats ps; uint8_t site, sub; uint64_t w_after0; } L2Out;
static void tq_l2_case(uint32_t neg, int kind, uint64_t hw1_va, int maps_q, uint32_t page, L2Out *o) {
  TqEnv u; tq_env(&u, neg);
  memset(o, 0, sizeof *o);
  o->t_hw1 = tq_hw1(&u, kind, hw1_va);
  const uint32_t at = tq_nlog(&u);
  const uint64_t sc = tq_sync_calls(&u);
  if (maps_q >= 2) {   // GfxVaFree's unmap (page is MEM_NONE by construction); 2: proven, 3: not proven
    ExecMap m = {R86_LIVE_VA, 0, 1};
    assert(page == MEM_NONE && execMapAsyncVaFree(u.e, &m, 1, 1, maps_q == 2, NULL, NULL));
  } else if (maps_q) {
    ExecMap m = {R86_LIVE_VA, 0, 1};
    assert(execMapAsync(u.e, &m, 1, &page, 1, NULL, NULL));
  } else {
    init_tq_map_stream(&u.m, R86_LIVE_VA, page, 0, 0);
    assert(execSubmit(u.e, 0, &u.m.s) != 0);
  }
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  o->t_map = rb_last_ticket(u.d, at, &hw, w);
  assert(hw == 0u);
  o->w_map1 = w[1];
  pthread_mutex_lock(&u.d->mu);
  o->sync_calls = u.d->sync_hw_calls - sc;
  o->sync_w1 = u.d->last_sync_wait[1];
  pthread_mutex_unlock(&u.d->mu);
  // ORDERING: a later HW1 ticket waits on the edit ticket (edit_sync_ticket), narrowed or not.
  init_disp_stream(&u.s[2], u.pipe);
  assert(execSubmit(u.e, 1, &u.s[2].s) != 0);
  assert(wait_log_count_timeout(u.d, at + 2u, 2000));
  (void)rb_last_ticket(u.d, at + 1u, &hw, w);
  assert(hw == 1u);
  o->w_after0 = w[0];
  execP2Stats(u.e, &o->ps);
  (void)execTicketAllSite(u.e, o->t_map, &o->site, &o->sub);
  tq_done(&u);
}
static void test_l2_live_tq_map(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  L2Out o;
  // (1) disjoint HW1 work (a dispatch: no convert, no raw write of the page): not waited on, remap and unmap.
  for (int unmap = 0; unmap < 2; unmap++) {
    tq_l2_case(0, 0, 0, 0, unmap ? MEM_NONE : 9u, &o);
    assert(o.w_map1 == 0u && o.sync_calls == 1u && o.sync_w1 == 0u && o.w_after0 >= o.t_map);
    assert(o.ps.map_narrowed_live == 1 && o.ps.map_live_fb == 0 && o.ps.map_fallback_live == 0 && o.ps.map_peer_skipped == 1);
    assert(o.site == EXEC_ALL_SITE_NONE);
  }
  // (2) an in-flight HW1 writeback convert of the edited page (conv_vas): waited on, before memGpuSubmit too.
  tq_l2_case(0, 1, R86_LIVE_VA + 4096, 0, 9u, &o);
  assert(o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1 && o.ps.map_narrowed_live == 1 && o.w_after0 >= o.t_map);
  // ... a convert of another page: not waited on.
  tq_l2_case(0, 1, R86_LIVE_VA + MEM_PAGE, 0, 9u, &o);
  assert(o.w_map1 == 0u && o.sync_w1 == 0u && o.ps.map_narrowed_live == 1);
  // (3) an in-flight HW1 raw writer (a label) inside the edited page (tk_rw): waited on.
  tq_l2_case(0, 2, R86_LIVE_VA + 64, 0, MEM_NONE, &o);
  assert(o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1 && o.ps.map_narrowed_live == 1);
  // ... a label on another page: not waited on.
  tq_l2_case(0, 2, R86_LIVE_VA + MEM_PAGE + 64, 0, MEM_NONE, &o);
  assert(o.w_map1 == 0u && o.sync_w1 == 0u && o.ps.map_narrowed_live == 1);
  // (4) MAPS-queue live edits keep the all-HW drain.
  tq_l2_case(0, 0, 0, 1, 9u, &o);
  assert(o.w_map1 == o.t_hw1 && o.sync_calls == 1u && o.sync_w1 == o.t_hw1);
  assert(o.ps.map_narrowed_live == 0 && o.ps.map_fallback_live == 1 && o.site == EXEC_ALL_SITE_MAP &&
         o.sub == EXEC_ALL_MAP_LIVE_REMAP);
  char buf[48];
  execAllSiteFormat(o.site, o.sub, buf, sizeof buf);
  assert(strcmp(buf, "map:live-remap/maps") == 0);
  env_unpin(pp);
  printf("PASS test_l2_live_tq_map\n");
}
// Functions and counters of exec.c for tests only, which no header has: declared here as exec.c defines them.
uint32_t execW22dCounters(Exec *e, uint64_t *out, uint32_t n);
void execTestW22dNeg(Exec *e, uint32_t mask);
enum { W22D_NEG_TQ_JOIN_ALL_SYNC = 1u };   // a planted fault in exec.c (--neg): the join under need_all_sync
enum {   // execW22dCounters' fixed order
  W22D_SMALL_UP = 0, W22D_UP_ISO, W22D_UP_SYNC, W22D_UP_DRY, W22D_SU_XWAIT, W22D_SU_CAPS, W22D_SU_OTHER,
  W22D_XWAIT_HW1, W22D_XWAIT_HW2, W22D_TQ_JOIN, W22D_HW_SWITCH, W22D_CROSS_WAIT,
  W22D_DRY, W22D_N
};
static void w22d_cnt(Exec *e, uint64_t c[W22D_N]) { assert(execW22dCounters(e, c, W22D_N) == (uint32_t)W22D_N); }
// Uploads and what flushes the open batch. UpEnv: the unrelated HW1 dispatch in flight; the 4 KiB upload of a never-published texture is below the 64
// KiB HW2 floor (EXEC_UP2_SMALL) and bypasses that HW1 work (scoped, up_maint).
enum {
  W22D_A1_LONE,            // the upload alone (no batch open)
  W22D_A1_SUBMIT_QUEUED,   // a HW0 SUBMIT queued behind it (gated: still queued when the upload runs)
  W22D_A1_HW2_BUSY,        // a large ds_early upload of another texture in flight on HW2
  W22D_A1_OPEN_HW0,        // a HW0 SUBMIT ahead of it (its batch is open when the upload runs)
  W22D_A1_XWAIT_HW2,       // OPEN_HW0 + a large ds_early upload of the same texture in flight on HW2 (write after
                           // write: the upload must wait on it; ds_early keeps it out of MAINT.sync, so the SUBMIT
                           // does not, and the open batch flushes for a cross wait on HW2 alone)
  W22D_A1_XWAIT_HW1,       // OPEN_HW0 + an in-flight HW1 raw writer of the upload's source bytes (a cross wait on HW1)
};
typedef struct { uint32_t hw, nt; uint64_t t_dep, w[EXEC_HW_QUEUES], c[W22D_N], hw0_flushes, hw2_ok, isolated; } W22dUp;
// ds: the upload is a DirectStorage early one (execConvertMaintEarlyRo). Out: the
// upload ticket's HW queue and waits, the new tickets, and the counter / HW0 flush deltas of the scenario.
static void w22d_a1_case(int sc, int ds, W22dUp *o) {
  EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
         p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536"), p3 = env_pin("XNATIVE_UP_HW2_SPLIT_MIN_BYTES", "524288");
  memset(o, 0, sizeof *o);
  UpEnv u; up_env(&u, 0);
  ExecHandle tex = up_tex(u.e);
  const uint64_t va = 0x8074000000ull;   // clear of MOCK_UNRESERVED_VA (MEM_LO + 0x70000000) and MOCK_FRESH_BASE
  static ExecCopy cp; static ExecOp cop; static ExecStream rw;   // live until the exec thread encodes them
  if (sc == W22D_A1_HW2_BUSY || sc == W22D_A1_XWAIT_HW2) {
    const uint32_t at = up_nlog(&u);
    ExecConvert big = {.texture = sc == W22D_A1_HW2_BUSY ? up_tex(u.e) : tex, .va = va + 0x100000ull, .bytes = 131072u};
    execConvertMaintEarlyRo(u.e, &big, 1u);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw = 99u; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 2u);
  } else if (sc == W22D_A1_XWAIT_HW1) {
    cp = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = va + 0x900000ull, .to_va = va, .bytes = 4096u};
    cop = (ExecOp){EXEC_OP_COPY, 0u};
    rw = (ExecStream){.version = EXEC_VERSION, .nops = 1u, .ops = &cop, .ncopies = 1u, .copies = &cp};
    const uint32_t at = up_nlog(&u);
    assert(execSubmit(u.e, 1u, &rw) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw = 99u; o->t_dep = rb_last_ticket(u.d, at, &hw, NULL);
    assert(hw == 1u);
  }
  uint64_t c0[W22D_N]; w22d_cnt(u.e, c0);
  ExecBatchSplitStats b0; execBatchSplitStats(u.e, &b0);
  ExecUpStats s0; execUpStats(u.e, &s0);
  const int sub_first = sc == W22D_A1_OPEN_HW0 || sc == W22D_A1_XWAIT_HW2 || sc == W22D_A1_XWAIT_HW1;
  SimpleStream *s = up_stream(&u); init_disp_stream(s, u.pipe);
  ExecConvert j = {.texture = tex, .va = va, .bytes = 4096u};
  const uint32_t at = up_nlog(&u);
  execGate(u.e, 1);
  if (sub_first) assert(execSubmit(u.e, 0, &s->s) != 0);
  if (ds) execConvertMaintEarlyRo(u.e, &j, 1u); else execConvertMaintUpload(u.e, &j, 1u);
  if (sc == W22D_A1_SUBMIT_QUEUED) assert(execSubmit(u.e, 0, &s->s) != 0);
  execGate(u.e, 0);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  usleep(30000);   // settle: the last open batch commits at idle (the dry flush)
  const uint32_t n = up_nlog(&u);
  o->nt = n - at;
  // The upload's ticket: the first new one when it ran first, else the last one (the SUBMIT's, or after it).
  (void)rb_last_ticket(u.d, sub_first ? n - 1u : at, &o->hw, o->w);
  uint64_t c1[W22D_N]; w22d_cnt(u.e, c1);
  for (uint32_t k = 0; k < (uint32_t)W22D_N; k++) o->c[k] = c1[k] - c0[k];
  ExecBatchSplitStats b1; execBatchSplitStats(u.e, &b1);
  o->hw0_flushes = b1.hw0_flushes - b0.hw0_flushes;
  ExecUpStats s1; execUpStats(u.e, &s1);
  o->hw2_ok = s1.hw2_ok - s0.hw2_ok;
  o->isolated = s1.isolated - s0.isolated;
  up_done(&u);
  env_unpin(p3); env_unpin(p2); env_unpin(p1); 
}
static void test_a0_census(void) {
  {  // the counter surface: n bounds the copy; no Exec, no copy
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    uint64_t c[W22D_N + 1];
    for (uint32_t k = 0; k <= (uint32_t)W22D_N; k++) c[k] = 77u;
    assert(execW22dCounters(e, c, 3u) == 3u && c[0] == 0u && c[2] == 0u && c[3] == 77u);
    assert(execW22dCounters(e, c, W22D_N + 1u) == (uint32_t)W22D_N && c[W22D_N] == 77u);
    assert(execW22dCounters(NULL, c, 3u) == 0u && execW22dCounters(e, NULL, 3u) == 0u);
    execDestroy(e); free(d);
  }
  W22dUp o;
  // (1) a lone small upload (no batch open), ds_early or not: HW0, its upload-only ticket's dry flush (FLUSH_UP_DRY).
  for (int ds = 0; ds < 2; ds++) {
    w22d_a1_case(W22D_A1_LONE, ds, &o);
    assert(o.nt == 1u && o.hw == 0u && o.hw2_ok == 0u);
    assert(o.hw0_flushes == 1u && o.c[W22D_UP_DRY] == 1u && o.c[W22D_DRY] == 0u);
  }
  // (3) a HW0 SUBMIT queued behind it: the upload shares that SUBMIT's HW0 ticket; with isolation forced (XNATIVE_UP_ISO=1) the SUBMIT pre-flushes
  // the bypassing upload's ticket, labelled FLUSH_UP_ISO.
  {
    w22d_a1_case(W22D_A1_SUBMIT_QUEUED, 0, &o);
    assert(o.nt == 1u && o.hw == 0u && o.hw2_ok == 0u);
    assert(o.c[W22D_UP_ISO] == 0u && o.c[W22D_DRY] == 1u && o.hw0_flushes == 1u);
    EnvPin iso = env_pin("XNATIVE_UP_ISO", "1");
    w22d_a1_case(W22D_A1_SUBMIT_QUEUED, 0, &o);
    env_unpin(iso);
    assert(o.nt == 2u && o.hw == 0u && o.hw2_ok == 0u);
    assert(o.c[W22D_UP_ISO] == 1u && o.c[W22D_SMALL_UP] == 0u && o.isolated == 1u && o.c[W22D_DRY] == 1u);
    w22d_a1_case(W22D_A1_HW2_BUSY, 0, &o);
    assert(o.nt == 1u && o.hw == 0u && o.c[W22D_UP_DRY] == 1u);
  }
  // (4) an open HW0 batch: the upload joins the SUBMIT's ticket (no HW_SWITCH flush).
  for (int ds = 0; ds < 2; ds++) {
    w22d_a1_case(W22D_A1_OPEN_HW0, ds, &o);
    assert(o.nt == 1u && o.hw == 0u);
    assert(o.c[W22D_HW_SWITCH] == 0u && o.hw0_flushes == 1u && o.c[W22D_DRY] == 1u);
  }
  // (5) the open HW0 batch flushes for a cross wait on HW2 alone: the SMALL_UP flush's hidden reason is the cross
  // wait on HW2, and the upload stays on HW0 waiting on HW2.
  w22d_a1_case(W22D_A1_XWAIT_HW2, 0, &o);
  assert(o.nt == 2u && o.c[W22D_CROSS_WAIT] == 0u);
  assert(o.hw == 0u && o.w[2] >= o.t_dep && o.hw2_ok == 0u && o.c[W22D_HW_SWITCH] == 0u);
  assert(o.c[W22D_SMALL_UP] == 1u && o.c[W22D_SU_XWAIT] == 1u && o.c[W22D_XWAIT_HW2] == 1u && o.c[W22D_XWAIT_HW1] == 0u);
  assert(o.c[W22D_UP_DRY] == 1u && o.hw0_flushes == 2u);
  // (6) the cross wait is on HW1 (an in-flight HW1 raw writer of its bytes): it stays on HW0, waits on
  // that writer, and the SMALL_UP flush is attributed to a cross wait on HW1.
  w22d_a1_case(W22D_A1_XWAIT_HW1, 0, &o);
  assert(o.nt == 2u && o.hw == 0u && o.w[1] >= o.t_dep && o.c[W22D_HW_SWITCH] == 0u);
  assert(o.c[W22D_SMALL_UP] == 1u && o.c[W22D_SU_XWAIT] == 1u && o.c[W22D_XWAIT_HW1] == 1u && o.c[W22D_XWAIT_HW2] == 0u);
  printf("PASS test_a0_census\n");
}
// Queue 0 runs [MAP of va (page; MEM_NONE: an unmap), post] (post: 0 none, 1 a dispatch, 2 a BUILD_AS) with a HW1
// dispatch in flight (TqEnv). Returns the EXEC_ORDER_TOTAL property: the stream's last
// ticket waits on the in-flight HW1 ticket.
typedef struct { uint32_t nt; uint64_t t_hw1, w_first1, w_last1, joined; int first_barrier; ExecP2Stats ps; } W22dTq;
static int w22d_tq_case(uint32_t neg, uint64_t va, uint32_t page, int post, uint32_t flags, W22dTq *o) {
  TqEnv u; tq_env(&u, 0);
  execTestW22dNeg(u.e, neg);
  memset(o, 0, sizeof *o);
  o->t_hw1 = tq_hw1(&u, 0, 0);
  const uint32_t at = tq_nlog(&u);
  init_tq_map_stream(&u.m, va, page, post == 1 ? u.pipe : 0, flags);
  static ExecBuildAS bas;
  if (post == 2) {
    bas = (ExecBuildAS){.type = EXEC_RT_TYPE_TLAS, .dst_va = 0x8000a00000ull, .instances_va = 0x8000b20000ull, .instance_count = 1};
    u.m.ops[1] = (ExecOp){EXEC_OP_BUILD_AS, 0};
    u.m.s.nops = 2; u.m.s.nbuild_as = 1; u.m.s.build_as = &bas;
  }
  _Atomic int fin = 0;
  u.m.s.done = tq_stream_done; u.m.s.ctx = (void *)&fin;   // tickets stay in flight (manual): no execDrain
  assert(execSubmit(u.e, 0, &u.m.s) != 0);
  for (int k = 0; k < 4000 && !atomic_load(&fin); k++) usleep(1000);
  assert(atomic_load(&fin));
  const uint32_t n = tq_nlog(&u);
  o->nt = n - at;
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  (void)rb_last_ticket(u.d, at, &hw, w);
  assert(hw == 0u);
  o->w_first1 = w[1];
  pthread_mutex_lock(&u.d->mu); o->first_barrier = u.d->log[at].barrier; pthread_mutex_unlock(&u.d->mu);
  (void)rb_last_ticket(u.d, n - 1u, &hw, w);
  assert(hw == 0u);
  o->w_last1 = w[1];
  uint64_t c[W22D_N]; w22d_cnt(u.e, c);
  o->joined = c[W22D_TQ_JOIN];
  execP2Stats(u.e, &o->ps);
  tq_done(&u);
  return o->w_last1 >= o->t_hw1;
}
static void test_a2_tq_join(void) {
  const uint64_t fresh = MOCK_FRESH_BASE + 5 * MEM_PAGE;
  W22dTq o;
  // (1) a fresh narrowed title-queue map + a dispatch (no EXEC_ORDER_TOTAL): joined:
  // one HW0 ticket (the edit ticket: its barrier, no HW1 wait).
  (void)w22d_tq_case(0, fresh, 9u, 1, 0, &o);
  assert(o.nt == 1u && o.joined == 1u && o.first_barrier && o.w_first1 == 0u && o.w_last1 == 0u);
  assert(o.ps.map_narrowed_tq == 1u && o.ps.map_empty == 1u);
  // (2) nothing to join: a lone MAP keeps its one ticket and counts no join.
  (void)w22d_tq_case(0, fresh, 9u, 0, 0, &o);
  assert(o.nt == 1u && o.joined == 0u && o.ps.map_narrowed_tq == 1u);
  // (3) EXEC_ORDER_TOTAL (need_all_sync): the dispatch still begins its own all-HW ticket (it waits on HW1).
  assert(w22d_tq_case(0, fresh, 9u, 1, EXEC_ORDER_TOTAL, &o));
  assert(o.nt == 2u && o.joined == 0u && o.w_first1 == 0u && o.w_last1 == o.t_hw1);
  // (4) a live narrowed title-queue edit (remap, unmap) still commits alone.
  for (int unmap = 0; unmap < 2; unmap++) {
    (void)w22d_tq_case(0, R86_LIVE_VA, unmap ? MEM_NONE : 9u, 1, 0, &o);
    assert(o.nt == 2u && o.joined == 0u && o.ps.map_narrowed_live == 1u && o.ps.map_narrowed_tq == 0u);
  }
  // (5) an RT post-op (BUILD_AS: its ticket merges rt_sync) still begins its own ticket.
  (void)w22d_tq_case(0, fresh, 9u, 2, 0, &o);
  assert(o.nt == 2u && o.joined == 0u && o.ps.map_narrowed_tq == 1u);
  // (6) the planted fault (also in --neg): joining under need_all_sync drops the dispatch's HW1 wait.
  assert(!w22d_tq_case(W22D_NEG_TQ_JOIN_ALL_SYNC, fresh, 9u, 1, EXEC_ORDER_TOTAL, &o));
  assert(o.nt == 1u && o.joined == 1u && o.w_last1 < o.t_hw1);
  printf("PASS test_a2_tq_join\n");
}
static int w22d_neg_controls(void) {
  W22dTq o;
  const uint64_t fresh = MOCK_FRESH_BASE + 5 * MEM_PAGE;
  // First without the fault: the same stream keeps its wait for all queues.
  if (!w22d_tq_case(0, fresh, 9u, 1, EXEC_ORDER_TOTAL, &o) || o.joined != 0u) {
    fprintf(stderr, "INTERNAL_NEG_ERROR: A2 positive precondition failed\n");
    return 0;
  }
  if (!w22d_tq_case(W22D_NEG_TQ_JOIN_ALL_SYNC, fresh, 9u, 1, EXEC_ORDER_TOTAL, &o) && o.nt == 1u && o.joined == 1u) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT: tq_join_under_need_all_sync_drops_inflight_hw1_wait\n");
    return 1;
  }
  return 0;
}
// A MAPS live edit keeps the all-HW drain; the shadow
// counts whether the exact accessor wait was computable and the in-flight HW1+ tickets it would have skipped.
static void test_maps_live_shadow(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  L2Out o;
  for (int unmap = 0; unmap < 2; unmap++) {
    // a disjoint HW1 dispatch: drained (unchanged); the shadow would have skipped it.
    tq_l2_case(0, 0, 0, 1, unmap ? MEM_NONE : 9u, &o);
    assert(o.w_map1 == o.t_hw1 && o.sync_calls == 1u && o.sync_w1 == o.t_hw1 && o.w_after0 >= o.t_map);
    assert(o.ps.map_narrowed_live == 0 && o.ps.map_fallback_live == 1 && o.site == EXEC_ALL_SITE_MAP);
    assert(o.sub == (unmap ? EXEC_ALL_MAP_LIVE_UNMAP : EXEC_ALL_MAP_LIVE_REMAP));
    assert(o.ps.maps_live_shadow_ok == 1 && o.ps.maps_live_shadow_skip == 1);
  }
  // an in-flight HW1 writeback of the edited page: drained; the shadow would have waited on it too (0 skipped).
  tq_l2_case(0, 1, R86_LIVE_VA + 4096, 1, 9u, &o);
  assert(o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1 && o.ps.map_fallback_live == 1);
  assert(o.ps.maps_live_shadow_ok == 1 && o.ps.maps_live_shadow_skip == 0);
  // a title-queue live edit is not a MAPS one: no shadow.
  tq_l2_case(0, 0, 0, 0, 9u, &o);
  assert(o.w_map1 == 0u && o.ps.map_narrowed_live == 1 && o.ps.maps_live_shadow_ok == 0 && o.ps.maps_live_shadow_skip == 0);
  env_unpin(pp);
  printf("PASS test_maps_live_shadow\n");
}
// GfxVaFree's provenanced unmap (execMapAsyncVaFree -> EXEC_MAPS_VA_FREE)
// waits on map_live_req (its exact accessors) instead of every HW queue; everything else on MAPS keeps the drain.
// Properties used by --neg (1: holds): a non-provenanced MAPS unmap drains the disjoint in-flight HW1 dispatch; a
// provenanced one joins the in-flight HW1 writeback convert / label of the unmapped page.
static int r19d_noprov_unmap_drains_hw1(uint32_t neg) {
  L2Out o; tq_l2_case(neg, 0, 0, 1, MEM_NONE, &o);
  return o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1;
}
static int r19d_proven_joins_hw1_writeback(uint32_t neg) {
  L2Out o; tq_l2_case(neg, 1, R86_LIVE_VA + 4096, 2, MEM_NONE, &o);
  return o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1;
}
static int r19d_proven_joins_hw1_label(uint32_t neg) {
  L2Out o; tq_l2_case(neg, 2, R86_LIVE_VA + 64, 2, MEM_NONE, &o);
  return o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1;
}
static void test_maps_live_narrow(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  L2Out o;
  char buf[48];
  {  // (0) the gfx gate: armed with > 1 HW queue; off with a single HW queue.
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    assert(execMapsLiveNarrowOn(e) == 1);
    execDestroy(e); free(d);
    d = calloc(1, sizeof *d); assert(d);
    e = make_exec(d, 1, 0);
    assert(execMapsLiveNarrowOn(e) == 0);
    execDestroy(e); free(d);
    assert(execMapsLiveNarrowOn(NULL) == 0);
  }
  {  // (0b) EXEC_MAPS_VA_FREE only on a map-only stream of unmaps.
    ExecOp ops[2] = {{EXEC_OP_MAP, 0}, {EXEC_OP_BARRIER, 0}};
    ExecMap m = {R86_LIVE_VA, 0, 1};
    uint32_t pg = MEM_NONE;
    ExecBarrier bar = {.before = EXEC_STAGE_ALL, .after = EXEC_STAGE_ALL};
    ExecStream st = {.version = EXEC_VERSION, .flags = EXEC_MAPS_VA_FREE, .nops = 1, .ops = ops, .nmaps = 1, .maps = &m,
                     .npage_list = 1, .page_list = &pg};
    ExecRefusal bad[2];
    assert(execCheckWith(NULL, &st, bad, 2) == 0);
    pg = 9;   // a remap
    assert(execCheckWith(NULL, &st, bad, 2) == 1 && strstr(bad[0].what, "not an unmap"));
    pg = MEM_NONE;
    st.nops = 2; st.nbarriers = 1; st.barriers = &bar;   // another op
    assert(execCheckWith(NULL, &st, bad, 2) >= 1 && strstr(bad[0].what, "not map-only"));
    st.nops = 1; st.nbarriers = 0; st.barriers = NULL;
    st.flags = EXEC_MAPS_VA_FREE | EXEC_ORDER_TOTAL;
    assert(execCheckWith(NULL, &st, bad, 2) >= 1 && strstr(bad[0].what, "not map-only"));
    st.flags = 16u;   // an unknown flag is still refused (8 is EXEC_MAPS_EPOCH)
    assert(execCheckWith(NULL, &st, bad, 2) >= 1 && strstr(bad[0].what, "stream flags"));
  }
  // (1) a provenanced unmap with a disjoint HW1 dispatch in flight: narrowed, the HW1 ticket is not waited on (neither
  // by the edit ticket nor by the sync_hw before memGpuSubmit); a later HW1 ticket still orders after the edit.
  tq_l2_case(0, 0, 0, 2, MEM_NONE, &o);
  assert(o.w_map1 == 0u && o.sync_calls == 1u && o.sync_w1 == 0u && o.w_after0 >= o.t_map);
  assert(o.ps.maps_live_narrow == 1 && o.ps.maps_live_narrow_skip >= 1 && o.ps.maps_live_narrow_fb == 0);
  assert(o.ps.map_fallback_live == 0 && o.ps.map_narrowed_live == 0 && o.ps.map_live_fb == 0 && o.ps.maps_live_noprov == 0);
  assert(o.ps.maps_live_shadow_ok == 0 && o.ps.maps_va_free_proven == 1 && o.ps.maps_va_free_unproven == 0);
  assert(o.site == EXEC_ALL_SITE_NONE);
  // (2) an in-flight HW1 writeback convert of the unmapped page (conv_vas): joined, before memGpuSubmit too.
  assert(r19d_proven_joins_hw1_writeback(0));
  tq_l2_case(0, 1, R86_LIVE_VA + 4096, 2, MEM_NONE, &o);
  assert(o.ps.maps_live_narrow == 1 && o.ps.maps_live_narrow_skip == 0 && o.w_after0 >= o.t_map);
  // ... a convert of another page: not joined.
  tq_l2_case(0, 1, R86_LIVE_VA + MEM_PAGE, 2, MEM_NONE, &o);
  assert(o.w_map1 == 0u && o.sync_w1 == 0u && o.ps.maps_live_narrow == 1 && o.ps.maps_live_narrow_skip >= 1);
  // (3) an in-flight HW1 label inside the unmapped page (tk_lbl / tk_rw): joined; one on another page: not.
  assert(r19d_proven_joins_hw1_label(0));
  tq_l2_case(0, 2, R86_LIVE_VA + MEM_PAGE + 64, 2, MEM_NONE, &o);
  assert(o.w_map1 == 0u && o.sync_w1 == 0u && o.ps.maps_live_narrow == 1);
  // (4) no provenance (an xnative_run.m-style execMapAsync unmap / remap): the all-HW drain, counted as noprov; the shadow still measures it.
  for (int unmap = 0; unmap < 2; unmap++) {
    tq_l2_case(0, 0, 0, 1, unmap ? MEM_NONE : 9u, &o);
    assert(o.w_map1 == o.t_hw1 && o.sync_calls == 1u && o.sync_w1 == o.t_hw1 && o.w_after0 >= o.t_map);
    assert(o.ps.maps_live_narrow == 0 && o.ps.maps_live_noprov == 1 && o.ps.map_fallback_live == 1);
    assert(o.ps.maps_live_shadow_ok == 1 && o.ps.maps_live_shadow_skip == 1);
    assert(o.site == EXEC_ALL_SITE_MAP && o.sub == (unmap ? EXEC_ALL_MAP_LIVE_UNMAP : EXEC_ALL_MAP_LIVE_REMAP));
  }
  assert(r19d_noprov_unmap_drains_hw1(0));
  // (5) gfx could not prove the epoch (patience ran out): execMapAsyncVaFree(proven = 0) sends no flag: the drain.
  tq_l2_case(0, 0, 0, 3, MEM_NONE, &o);
  assert(o.w_map1 == o.t_hw1 && o.sync_w1 == o.t_hw1 && o.ps.maps_live_narrow == 0 && o.ps.maps_live_noprov == 1);
  assert(o.ps.maps_va_free_proven == 0 && o.ps.maps_va_free_unproven == 1);
  execAllSiteFormat(o.site, o.sub, buf, sizeof buf);
  assert(strcmp(buf, "map:live-unmap/maps") == 0);
  // (8) the planted bugs are visible.
  assert(!r19d_noprov_unmap_drains_hw1(EXEC_UP_NEG_MLN_NOPROV));
  assert(!r19d_proven_joins_hw1_writeback(EXEC_UP_NEG_MLN_NOREQ) && !r19d_proven_joins_hw1_label(EXEC_UP_NEG_MLN_NOREQ));
  env_unpin(pp);
  printf("PASS test_maps_live_narrow\n");
}
static int r86_19d_neg_controls(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  int caught = 0;
  if (!r19d_noprov_unmap_drains_hw1(EXEC_UP_NEG_MLN_NOPROV)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/3]: maps_live_narrow_without_provenance_skips_inflight_hw1\n"); caught++;
  }
  if (!r19d_proven_joins_hw1_writeback(EXEC_UP_NEG_MLN_NOREQ)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/3]: maps_live_narrow_drops_overlapping_hw1_writeback\n"); caught++;
  }
  if (!r19d_proven_joins_hw1_label(EXEC_UP_NEG_MLN_NOREQ)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/3]: maps_live_narrow_drops_overlapping_hw1_label\n"); caught++;
  }
  env_unpin(pp);
  return caught;
}
// XNATIVE_MAPS_EPOCH_HOLD: the causal epoch of a held guest pure unmap (exec_maps_hold.h, as xnative_run.m
// drives it). The test's "host" sends with execMapAsyncEpoch and owns heap items.
typedef struct { Exec *e; _Atomic uint32_t sent, proven; } R19eHost;
static int r19e_send(void *host, XnMapsHoldItem *it, int proven) {
  R19eHost *h = (R19eHost *)host;
  const int ok = execMapAsyncEpoch(h->e, it->maps, it->nmaps, it->npages, proven, NULL, NULL);
  atomic_fetch_add(&h->sent, 1);
  if (proven) atomic_fetch_add(&h->proven, 1);
  xnMapsHoldItemFini(it);
  free(it);
  return ok;
}
static void r19e_hold(XnMapsHold *h, uint64_t va, uint64_t pres) {
  XnMapsHoldItem *it = calloc(1, sizeof *it);
  ExecMap m = {va, 0, 1};
  assert(it && xnMapsHoldItemInit(it, &m, 1, 1, NULL));
  it->has_pg = 1; it->pg_min = it->pg_max = 7;
  xnMapsHoldLock(h);
  assert(xnMapsHoldAppendLocked(h, it, pres));
  xnMapsHoldUnlock(h);
}
// e->ended advances on exec's finish path (dev.post), after execTicketEnded returns.
static int r19e_wait_ended(Exec *e, uint64_t E) {
  for (int k = 0; k < 2000; k++) { if (execEnded(e) >= E) return 1; usleep(1000); }
  return 0;
}
typedef struct { Exec *e; uint64_t A_seen; int ready_while_running; _Atomic int calls; } R19eRun;
static void r19e_on_run(void *ctx, uint32_t q, uint64_t arrival) {
  R19eRun *r = (R19eRun *)ctx;
  (void)q;
  uint64_t E = 0;
  if (execMapsEpochReady(r->e, arrival, &E)) r->ready_while_running = 1;
  r->A_seen = arrival;
  atomic_fetch_add(&r->calls, 1);
}
// Property (1: holds): execMapsEpochReady is 0 while a fence-held item that arrived <= A is queued (fail-closed).
static int r19e_ready_blocks_fence_held(uint32_t neg) {
  TqEnv u; tq_env(&u, neg);
  uint64_t cell = 0, E = 0;
  ExecFence *f = execFence(u.e, &cell);
  execWait(u.e, 0, f, 1);
  init_disp_stream(&u.s[1], u.pipe);
  assert(execSubmit(u.e, 0, &u.s[1].s) != 0);
  usleep(20000);   // exec has looked at queue 0 and left the WAIT at its head
  const uint64_t A = execArrivals(u.e);
  const int ready = execMapsEpochReady(u.e, A, &E);
  const uint32_t at = tq_nlog(&u);
  execSignal(u.e, 1, f, 1);   // release it: the dispatch runs
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  tq_done(&u);
  return !ready;
}
static void test_r86_19e1_epoch_ready(void) {
  uint64_t E = 0;
  {  // (1) idle: met at once, E = committed; ended >= E.
    TqEnv u; tq_env(&u, 0);
    const uint64_t A = execArrivals(u.e);
    assert(execMapsEpochReady(u.e, A, &E) == 1 && E == 1u && execMapsEpochEnded(u.e, E));
    assert(execMapsEpochReady(NULL, A, &E) == 0 && execMapsEpochReady(u.e, A, NULL) == 0 && !execMapsEpochEnded(NULL, 0));
    // (2) a committed, in-flight HW1 ticket: (a) holds (nothing queued / running), E covers it, (b) waits on its end.
    const uint64_t t1 = tq_hw1(&u, 0, 0);
    const uint64_t A2 = execArrivals(u.e);
    // The mock logs the ticket inside dev.commit; exec clears running_arrival only after that returns, and until then 0 is right.
    int ready = 0;
    for (int k = 0; k < 2000 && !(ready = execMapsEpochReady(u.e, A2, &E)); k++) usleep(1000);
    assert(ready == 1 && E >= t1 && !execMapsEpochEnded(u.e, E));
    execTicketEnded(u.e, t1, 0, NULL, 0, 0);
    assert(r19e_wait_ended(u.e, E));
    tq_done(&u);
  }
  {  // (3) queued (exec gated): an item that arrived <= A blocks; one that arrived after A does not.
    TqEnv u; tq_env(&u, 0);
    execGate(u.e, 1);
    init_disp_stream(&u.s[1], u.pipe);
    const uint64_t A0 = execArrivals(u.e);
    assert(execSubmit(u.e, 0, &u.s[1].s) != 0);
    const uint64_t A1 = execArrivals(u.e);
    assert(execMapsEpochReady(u.e, A0, &E) == 1);   // the queued item arrived after A0
    assert(execMapsEpochReady(u.e, A1, &E) == 0);
    const uint32_t at = tq_nlog(&u);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; const uint64_t t = rb_last_ticket(u.d, at, &hw, NULL);
    for (int k = 0; k < 400 && !execMapsEpochReady(u.e, A1, &E); k++) usleep(1000);
    assert(execMapsEpochReady(u.e, A1, &E) == 1 && E >= t && !execMapsEpochEnded(u.e, E));
    tq_done(&u);
  }
  // (4) fence-held (fail-closed: not excluded), and released afterwards.
  assert(r19e_ready_blocks_fence_held(0));
  {  // (5) running: never met for the arrival exec is running.
    TqEnv u; tq_env(&u, 0);
    R19eRun r = {.e = u.e};
    execTestOnItemRun(u.e, r19e_on_run, &r, 0);
    const uint32_t at = tq_nlog(&u);
    init_disp_stream(&u.s[1], u.pipe);
    assert(execSubmit(u.e, 0, &u.s[1].s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    execTestOnItemRun(u.e, NULL, NULL, 0);
    assert(atomic_load(&r.calls) >= 1 && r.A_seen && !r.ready_while_running);
    tq_done(&u);
  }
  // (6) the planted fault can be seen.
  assert(!r19e_ready_blocks_fence_held(EXEC_UP_NEG_EPOCH_HELDX));
  printf("PASS test_r86_19e1_epoch_ready\n");
}
// A held unmap of the mapped R86_LIVE_VA while a disjoint HW1 dispatch committed before A is in flight. Out: whether it
// was sent before that ticket ended, its MAPS ticket's HW1 waits, P2 stats. Property (1: holds): it is not stamped
// before the HW1 ticket of its epoch ended unless its edit waits on it.
typedef struct { int sent_early; L2Out l; uint32_t proven; } R19eOut;
static int r19e_case(uint32_t neg, R19eOut *o) {
  TqEnv u; tq_env(&u, neg);
  memset(o, 0, sizeof *o);
  R19eHost host = {.e = u.e};
  XnMapsHold h;
  xnMapsHoldInit(&h, u.e, r19e_send, &host);
  o->l.t_hw1 = tq_hw1(&u, 0, 0);
  const uint32_t at = tq_nlog(&u);
  const uint64_t sc = tq_sync_calls(&u);
  r19e_hold(&h, R86_LIVE_VA, 0);
  (void)xnMapsHoldPump(&h, 0, -1);
  usleep(10000);
  o->sent_early = atomic_load(&host.sent) != 0;
  if (!o->sent_early) assert(tq_nlog(&u) == at && xnMapsHoldCount(&h) == 1u);
  (void)xnMapsHoldPump(&h, 2, -1);   // within the patience: still held
  assert(o->sent_early || xnMapsHoldCount(&h) == 1u);
  execTicketEnded(u.e, o->l.t_hw1, 0, NULL, 0, 0);
  assert(r19e_wait_ended(u.e, o->l.t_hw1));
  for (int k = 0; k < 2000 && xnMapsHoldPump(&h, 2, -1) == 0u && xnMapsHoldCount(&h); k++) usleep(1000);
  assert(xnMapsHoldCount(&h) == 0u && atomic_load(&host.sent) == 1u);
  o->proven = atomic_load(&host.proven);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  o->l.t_map = rb_last_ticket(u.d, at, &hw, w);
  assert(hw == 0u);
  o->l.w_map1 = w[1];
  pthread_mutex_lock(&u.d->mu);
  o->l.sync_calls = u.d->sync_hw_calls - sc;
  o->l.sync_w1 = u.d->last_sync_wait[1];
  pthread_mutex_unlock(&u.d->mu);
  init_disp_stream(&u.s[2], u.pipe);   // ORDERING: a later HW1 ticket waits on the edit ticket
  assert(execSubmit(u.e, 1, &u.s[2].s) != 0);
  assert(wait_log_count_timeout(u.d, at + 2u, 2000));
  (void)rb_last_ticket(u.d, at + 1u, &hw, w);
  o->l.w_after0 = w[0];
  execP2Stats(u.e, &o->l.ps);
  xnMapsHoldDestroy(&h);
  tq_done(&u);
  return !o->sent_early || o->l.w_map1 >= o->l.t_hw1 || o->l.sync_w1 >= o->l.t_hw1;
}
static int r19e_epoch_waits_hw1(uint32_t neg) { R19eOut o; return r19e_case(neg, &o); }
// Property (1: holds): a remap of a held VA (the host's rt_cpm_wait_va: flush, then submit) reaches MAPS only after the
// held unmap. neg_hold: XN_NEG_HOLD_NOFLUSH.
static int r19e_remap_after_held_unmap(uint32_t neg_hold) {
  TqEnv u; tq_env(&u, 0);
  R19eHost host = {.e = u.e};
  XnMapsHold h;
  xnMapsHoldInit(&h, u.e, r19e_send, &host);
  atomic_store(&h.neg, neg_hold);
  const uint64_t t1 = tq_hw1(&u, 0, 0);   // keeps the epoch open
  const uint32_t at = tq_nlog(&u);
  r19e_hold(&h, R86_LIVE_VA, 0);
  (void)xnMapsHoldPump(&h, 0, -1);
  assert(xnMapsHoldCount(&h) == 1u);
  const uint64_t lo = R86_LIVE_VA, hi = R86_LIVE_VA + MEM_PAGE, other = R86_LIVE_VA + 4 * MEM_PAGE, other_hi = other + MEM_PAGE;
  assert(xnMapsHoldFlushVa(&h, &other, &other_hi, 1) == 0u && xnMapsHoldCount(&h) == 1u);   // disjoint: stays held
  (void)xnMapsHoldFlushVa(&h, &lo, &hi, 1);
  const int in_order = atomic_load(&host.sent) == 1u;   // the unmap is on MAPS before the remap below
  uint32_t page = 9;
  ExecMap m = {R86_LIVE_VA, 0, 1};
  assert(execMapAsync(u.e, &m, 1, &page, 1, NULL, NULL));
  atomic_store(&h.neg, 0u);
  (void)xnMapsHoldFlushAll(&h, EXEC_MEP_WHY_EXIT);
  // The held unmap and the remap went out asynchronously; tq_done ends only logged tickets, so wait for both map tickets first, or execDrain may
  // never return.
  assert(wait_log_count_timeout(u.d, at + 2u, 2000));
  execTicketEnded(u.e, t1, 0, NULL, 0, 0);
  assert(r19e_wait_ended(u.e, t1));
  ExecP2Stats ps; execP2Stats(u.e, &ps);
  if (in_order) assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT] == 1u && ps.maps_epoch_proven == 0u);
  xnMapsHoldDestroy(&h);
  tq_done(&u);
  return in_order;
}
static void test_r86_19e1_epoch_hold(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  R19eOut o;
  // (1) held until the HW1 ticket committed before A ended, then proven: narrowed (no HW1 wait, no all-HW sync), and a
  // later HW1 ticket still orders after the edit.
  assert(r19e_case(0, &o));
  assert(!o.sent_early && o.proven == 1u);
  assert(o.l.w_map1 == 0u && o.l.sync_calls == 1u && o.l.sync_w1 == 0u && o.l.w_after0 >= o.l.t_map);
  assert(o.l.ps.maps_epoch_narrow == 1u && o.l.ps.maps_epoch_proven == 1u && o.l.ps.maps_live_narrow == 1u);
  assert(o.l.ps.maps_live_noprov == 0u && o.l.ps.maps_live_narrow_fb == 0u && o.l.ps.maps_va_free_proven == 0u);
  for (int k = 0; k < EXEC_MEP_WHY_N; k++) assert(o.l.ps.maps_epoch_unproven[k] == 0u);
  assert(o.l.ps.maps_epoch_hold_ns_max > 0u);
  {  // (2) patience: 3 presents without the epoch met: unproven (the all-HW drain joins the in-flight HW1 ticket).
    TqEnv u; tq_env(&u, 0);
    R19eHost host = {.e = u.e};
    XnMapsHold h;
    xnMapsHoldInit(&h, u.e, r19e_send, &host);
    const uint64_t t1 = tq_hw1(&u, 0, 0);
    const uint32_t at = tq_nlog(&u);
    r19e_hold(&h, R86_LIVE_VA, 10);
    assert(xnMapsHoldPump(&h, 12, -1) == 0u && xnMapsHoldCount(&h) == 1u);
    assert(xnMapsHoldPump(&h, 13, -1) == 1u && xnMapsHoldCount(&h) == 0u && atomic_load(&host.proven) == 0u);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
    (void)rb_last_ticket(u.d, at, &hw, w);
    assert(w[1] == t1);
    ExecP2Stats ps; execP2Stats(u.e, &ps);
    assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_PATIENCE] == 1u && ps.maps_epoch_narrow == 0u && ps.maps_live_noprov == 1u);
    // (3) exit: a forced pump sends what is held, unproven unless met.
    r19e_hold(&h, R86_LIVE_VA + MEM_PAGE, 13);
    assert(xnMapsHoldPump(&h, 13, EXEC_MEP_WHY_EXIT) == 1u);
    execP2Stats(u.e, &ps);
    assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_EXIT] == 1u);
    // (5) a page free (XMemFreePhysicalPages) of a page a held unmap shows: flushed; other pages: not.
    r19e_hold(&h, R86_LIVE_VA + 2 * MEM_PAGE, 13);
    assert(xnMapsHoldFlushPages(&h, 8, 4) == 0u && xnMapsHoldFlushPages(&h, 6, 2) == 1u && xnMapsHoldCount(&h) == 0u);
    // (3) and (5) sent their maps asynchronously; tq_done ends only the tickets already logged, so wait for all three map tickets first, or execDrain
    // may never return.
    assert(wait_log_count_timeout(u.d, at + 3u, 2000));
    execTicketEnded(u.e, t1, 0, NULL, 0, 0);
    assert(r19e_wait_ended(u.e, t1));
    xnMapsHoldDestroy(&h);
    tq_done(&u);
  }
  {  // (4) the 64-item cap, and the budget flush (xnMapsHoldFlushAll; an idle exec: every epoch met, sent proven).
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    R19eHost host = {.e = e};
    XnMapsHold h; xnMapsHoldInit(&h, e, r19e_send, &host);
    for (int k = 0; k < XN_MAPS_HOLD_MAX; k++) r19e_hold(&h, MOCK_FRESH_BASE + (uint64_t)k * MEM_PAGE, 0);
    XnMapsHoldItem extra;
    ExecMap em = {R86_LIVE_VA, 0, 1};
    assert(xnMapsHoldItemInit(&extra, &em, 1, 1, NULL));
    xnMapsHoldLock(&h);
    assert(!xnMapsHoldAppendLocked(&h, &extra, 0));
    xnMapsHoldUnlock(&h);
    xnMapsHoldItemFini(&extra);
    xnMapsHoldNoteFull(&h);
    assert(xnMapsHoldFlushAll(&h, EXEC_MEP_WHY_FULL) == (uint32_t)XN_MAPS_HOLD_MAX && xnMapsHoldCount(&h) == 0u);
    execDrain(e);
    ExecP2Stats ps; execP2Stats(e, &ps);
    assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_FULL] == 1u && ps.maps_epoch_proven == (uint64_t)XN_MAPS_HOLD_MAX);
    assert(atomic_load(&host.proven) == (uint32_t)XN_MAPS_HOLD_MAX);
    xnMapsHoldDestroy(&h);
    execDestroy(e); free(d);
  }
  {  // (6) the gate: off, no narrowing (1 HW queue, P2 off, mc2), capture-v2: never held.
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    XnMapsHold h; xnMapsHoldInit(&h, e, r19e_send, NULL);
    assert(xnMapsHoldGate(&h, 1, 0) == -1 && xnMapsHoldGate(&h, 0, 0) == XN_HOLD_BYPASS_OFF);
    assert(xnMapsHoldGate(&h, 1, 1) == XN_HOLD_BYPASS_CAP);
    assert(xnMapsHoldPureUnmap(NULL, 3));
    const uint32_t pg[2] = {MEM_NONE, 4};
    assert(xnMapsHoldPureUnmap(pg, 1) && !xnMapsHoldPureUnmap(pg, 2));
    xnMapsHoldDestroy(&h);
    execDestroy(e); free(d);
    d = calloc(1, sizeof *d); assert(d);
    e = make_exec(d, 1, 0);
    xnMapsHoldInit(&h, e, r19e_send, NULL);
    assert(xnMapsHoldGate(&h, 1, 0) == XN_HOLD_BYPASS_NARROW);
    xnMapsHoldDestroy(&h);
    execDestroy(e); free(d);
  }
  {  // (7) EXEC_MAPS_EPOCH only on a map-only stream of unmaps (as EXEC_MAPS_VA_FREE).
    ExecOp ops[2] = {{EXEC_OP_MAP, 0}, {EXEC_OP_BARRIER, 0}};
    ExecMap m = {R86_LIVE_VA, 0, 1};
    uint32_t pg = MEM_NONE;
    ExecBarrier bar = {.before = EXEC_STAGE_ALL, .after = EXEC_STAGE_ALL};
    ExecStream st = {.version = EXEC_VERSION, .flags = EXEC_MAPS_EPOCH, .nops = 1, .ops = ops, .nmaps = 1, .maps = &m,
                     .npage_list = 1, .page_list = &pg};
    ExecRefusal bad[2];
    assert(execCheckWith(NULL, &st, bad, 2) == 0);
    pg = 9;
    assert(execCheckWith(NULL, &st, bad, 2) == 1 && strstr(bad[0].what, "not an unmap"));
    pg = MEM_NONE;
    st.nops = 2; st.nbarriers = 1; st.barriers = &bar;
    assert(execCheckWith(NULL, &st, bad, 2) >= 1 && strstr(bad[0].what, "not map-only"));
    st.nops = 1; st.nbarriers = 0; st.barriers = NULL;
    st.flags = EXEC_MAPS_EPOCH | EXEC_TIMES;
    assert(execCheckWith(NULL, &st, bad, 2) >= 1 && strstr(bad[0].what, "not map-only"));
  }
  // (9) remap after a held unmap: flushed first (in order, counted conflict).
  assert(r19e_remap_after_held_unmap(0));
  // (10) the planted bugs are visible.
  assert(!r19e_epoch_waits_hw1(EXEC_UP_NEG_EPOCH_EARLY));
  assert(!r19e_remap_after_held_unmap(XN_NEG_HOLD_NOFLUSH));
  env_unpin(pp);
  printf("PASS test_r86_19e1_epoch_hold\n");
}
static int r86_19e1_neg_controls(void) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", "1000000");
  int caught = 0;
  if (!r19e_epoch_waits_hw1(EXEC_UP_NEG_EPOCH_EARLY)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/3]: epoch_hold_stamps_before_hw1_ticket_of_epoch_ended\n"); caught++;
  }
  if (!r19e_ready_blocks_fence_held(EXEC_UP_NEG_EPOCH_HELDX)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/3]: epoch_ready_excludes_fence_held_items\n"); caught++;
  }
  if (!r19e_remap_after_held_unmap(XN_NEG_HOLD_NOFLUSH)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/3]: remap_overtakes_held_unmap_without_conflict_flush\n"); caught++;
  }
  env_unpin(pp);
  return caught;
}
// Shadow counters on a MAINT upload of [va, va + 4096) at `level` (wsrc on: XNATIVE_PASS_PROF > 0).
typedef enum { SH_PUB_DISJOINT, SH_PUB_OVERLAP, SH_PUB_SELF } ShCase;
static void l0_shadow_case(ShCase c, int prof, ExecUpStats *st, uint8_t *site, uint8_t *sub) {
  EnvPin pp = env_pin("XNATIVE_PASS_PROF", prof ? "1000000" : "0");
  EnvPin rp = env_pin("XNATIVE_UP_ROWPUB", "0");   // the fallback for a published row (XNATIVE_UP_ROWPUB=0)
  EnvPin vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0"); // ... and without vis_scope
  UpEnv u; up_env(&u, 0);
  env_unpin(vs); env_unpin(rp); env_unpin(pp);
  ExecHandle tex = up_tex(u.e);
  execObject(tex)->levels = 4;
  if (c == SH_PUB_SELF) execMarkRowPublished(u.e, tex);
  if (c == SH_PUB_DISJOINT || c == SH_PUB_OVERLAP) {   // a view of levels [2, 4) published
    ExecHandle v = up_tex(u.e);
    execObject(v)->view = 1; execObject(v)->parent = tex; execObject(v)->base_level = 2; execObject(v)->levels = 2;
    execMarkRowPublished(u.e, v);
  }
  const uint32_t at = up_nlog(&u);
  ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096, .level = (uint16_t)(c == SH_PUB_OVERLAP ? 3 : 0)};
  execConvertMaintUpload(u.e, &j, 1);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; uint64_t w[EXEC_HW_QUEUES];
  const uint64_t t = rb_last_ticket(u.d, at, &hw, w);
  assert(hw == 0u && w[1] >= u.t_hw1);   // every case here is a fallback: the all-HW join is unchanged
  execUpStats(u.e, st);
  (void)execTicketAllSite(u.e, t, site, sub);
  up_done(&u);
}
static void test_l0_attribution_and_shadow(void) {
  ExecUpStats st; uint8_t site, sub; char buf[48];
  l0_shadow_case(SH_PUB_DISJOINT, 1, &st, &site, &sub);   // level 0 upload, rows name levels 2..3 only
  assert(st.vis_row_pub == 1 && st.row_pub_level_disjoint == 1);
  execAllSiteFormat(site, sub, buf, sizeof buf);
  assert(site == EXEC_ALL_SITE_MAINT_UP && sub == 1 && strcmp(buf, "maint_up:row_pub") == 0);
  l0_shadow_case(SH_PUB_OVERLAP, 1, &st, &site, &sub);    // negative: level 3 is published
  assert(st.vis_row_pub == 1 && st.row_pub_level_disjoint == 0);
  l0_shadow_case(SH_PUB_SELF, 1, &st, &site, &sub);       // negative: a row on the storage itself names every level
  assert(st.vis_row_pub == 1 && st.row_pub_level_disjoint == 0);
  l0_shadow_case(SH_PUB_DISJOINT, 0, &st, &site, &sub);   // shadow off
  assert(st.vis_row_pub == 1 && st.row_pub_level_disjoint == 0);
  // Formatter edge cases.
  assert(execAllSiteFormat(0, 0, buf, sizeof buf) == 0 && buf[0] == 0);
  execAllSiteFormat(EXEC_ALL_SITE_STREAM, 0, buf, sizeof buf); assert(strcmp(buf, "stream") == 0);
  execAllSiteFormat(EXEC_ALL_SITE_OTHER, EXEC_ALL_OTHER_SERIAL, buf, sizeof buf); assert(strcmp(buf, "other:serial") == 0);
  execAllSiteFormat(EXEC_ALL_SITE_MAP, EXEC_ALL_MAP_JOBS, buf, sizeof buf); assert(strcmp(buf, "map:jobs/maps") == 0);
  execAllSiteFormat(EXEC_ALL_SITE_MAINT_UP, 200, buf, sizeof buf); assert(strcmp(buf, "maint_up:?") == 0);
  assert(execAllSiteFormat(EXEC_ALL_SITE_MAP, EXEC_ALL_MAP_LIVE_UNMAP | EXEC_ALL_MAP_TQ, buf, 8) == 7 && strcmp(buf, "map:liv") == 0);
  printf("PASS test_l0_attribution_and_shadow\n");
}
// --neg: each control removes one ordering edge and the scenario's property must break.
static int r86_2_neg_controls(void) {
  int caught = 0;
  TqOut o;
  if (!tq_l1_case(EXEC_UP_NEG_P2_TQ_OPEN, MOCK_FRESH_BASE + 5 * MEM_PAGE, 9, EXEC_ORDER_TOTAL, &o) && o.nt == 1u) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/3]: tq_edit_ticket_left_open_dispatch_inherits_narrowed_wait\n"); caught++;
  }
  L2Out l;
  tq_l2_case(EXEC_UP_NEG_P2_LIVE_CONV, 1, R86_LIVE_VA + 4096, 0, 9u, &l);
  if (l.w_map1 < l.t_hw1 && l.ps.map_narrowed_live == 1) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/3]: live_tq_edit_ignores_inflight_hw1_convert_of_page\n"); caught++;
  }
  tq_l2_case(EXEC_UP_NEG_P2_LIVE_RW, 2, R86_LIVE_VA + 64, 0, MEM_NONE, &l);
  if (l.w_map1 < l.t_hw1 && l.ps.map_narrowed_live == 1) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/3]: live_tq_edit_ignores_inflight_hw1_raw_writer_of_page\n"); caught++;
  }
  return caught;
}

// The UAV-dirty slots of each ticket and the stamps of a drain (as gfxEnded, gfx_device.c). First the slot allocator (exec_rb_slots.h, the code
// exec_metal runs): reuse, NOSLOT, reclaim spills, drains in pieces.
static void test_rb_slots_allocator(void) {
  _Atomic uint64_t *words = calloc((size_t)EXEC_RB_SLOTS * EXEC_RB_SLOT_WORDS, sizeof *words);
  _Atomic uint64_t *global = calloc(EXEC_RB_SLOT_WORDS, sizeof *global);
  assert(words && global);
  ExecRbSlots s; memset(&s, 0, sizeof s);
  uint32_t rows[8]; int ns = 0;
  assert(exec_rb_slot_acquire(&s, words, global, 0) == EXEC_RB_NOSLOT);   // ticket 0: never a slot
  for (uint64_t t = 1; t <= EXEC_RB_SLOTS; t++) assert(exec_rb_slot_acquire(&s, words, global, t) == (uint32_t)(t - 1u));
  assert(exec_rb_slot_acquire(&s, words, global, 3) == 2u);                // the same ticket again: its slot
  assert(exec_rb_slot_acquire(&s, words, global, 100) == EXEC_RB_NOSLOT);  // all owned, none done
  assert(s.noslot == 1 && s.acquired == EXEC_RB_SLOTS);
  // Ticket 5 wrote rows 7 and 70; ticket 2 row 9. Ticket 2 completes, nobody drains it: ticket 101 reclaims it and
  // its row goes to the global bitset (never lost); ticket 2 then has no slot (its drain falls back to the global).
  atomic_fetch_or(&exec_rb_slot_words(words, 4)[0], 1ull << 7);
  atomic_fetch_or(&exec_rb_slot_words(words, 4)[1], 1ull << 6);
  atomic_fetch_or(&exec_rb_slot_words(words, 1)[0], 1ull << 9);
  exec_rb_slot_done(&s, 1, 2);
  exec_rb_slot_done(&s, 1, 999);   // a stale owner: ignored
  assert(exec_rb_slot_acquire(&s, words, global, 101) == 1u && s.reclaimed == 1);
  assert(atomic_load(&global[0]) == (1ull << 9) && atomic_load(&exec_rb_slot_words(words, 1)[0]) == 0u);
  assert(exec_rb_slot_drain(&s, words, global, 2, rows, 8, 128, &ns) == 0 && ns == 1);
  // A not-done slot is never reclaimed.
  assert(exec_rb_slot_acquire(&s, words, global, 102) == EXEC_RB_NOSLOT);
  // Chunked drain of ticket 5: row 7 (max 1), then row 70, then the empty final chunk frees it.
  assert(exec_rb_slot_drain(&s, words, global, 5, rows, 1, 128, &ns) == 1 && ns == 0 && rows[0] == 7u && s.owner[4] == 5u);
  assert(exec_rb_slot_drain(&s, words, global, 5, rows, 1, 128, &ns) == 1 && rows[0] == 70u && s.owner[4] == 5u);
  assert(exec_rb_slot_drain(&s, words, global, 5, rows, 1, 128, &ns) == 0 && ns == 0 && s.owner[4] == 0u);
  // Rows past view_rows and row 0 are dropped; a drain under max frees at once.
  atomic_fetch_or(&exec_rb_slot_words(words, 5)[0], 1ull | (1ull << 3));
  atomic_fetch_or(&exec_rb_slot_words(words, 5)[3], 1ull);   // row 192 >= 128
  assert(exec_rb_slot_drain(&s, words, global, 6, rows, 8, 128, &ns) == 1 && rows[0] == 3u && s.owner[5] == 0u);
  // Release (max 0): bits to the global bitset, slot freed.
  atomic_fetch_or(&exec_rb_slot_words(words, 6)[2], 1ull << 1);
  assert(exec_rb_slot_drain(&s, words, global, 7, NULL, 0, 128, &ns) == 0 && ns == 0 && s.owner[6] == 0u);
  assert(atomic_load(&global[2]) == (1ull << 1));
  // Freed slots are taken again.
  assert(exec_rb_slot_acquire(&s, words, global, 103) == 4u);
  free(words); free(global);
  printf("PASS test_rb_slots_allocator\n");
}
// Exec + device: T on HW0 writes row 5 of slot(T); T2 on HW1 (put after T committed) writes row 9 mid-flight; T ends
// and gfxEnded drains slot(T) (own slot: stamp tk_max[T]; NOSLOT: execDrainStampCommitted). Sound = every drained
// row's writer item has arrival <= its stamp. shared = EXEC_UP_NEG_DIRTY_SLOT_SHARED.
typedef struct {
  int sound, noslot_t;
  uint32_t nrows_t, nrows_t2;
  uint64_t a_t, a_t2, stamp_t, stamp_t2, lite, now_held;
  ExecRbStats st;
} RbsOut;
static void rbs_drain(Exec *e, uint64_t t, uint64_t a5, uint64_t a9, uint32_t *n, uint64_t *stamp, int *noslot, int *sound) {
  uint32_t rows[256]; int ns = 1;
  *n = execDrainUavDirtyTicket(e, t, rows, 256u, &ns);
  *noslot = ns;
  *stamp = ns ? execDrainStampCommitted(e) : execTicketArrivalHi(e, t);
  for (uint32_t k = 0; k < *n; k++) {
    const uint64_t writer = rows[k] == 5u ? a5 : rows[k] == 9u ? a9 : UINT64_MAX;
    if (writer > *stamp) *sound = 0;
  }
  execRbSlotNote(e, ns, 0);
}
static void rbs_mark(MockDev *d, uint64_t t, uint32_t row) {   // a shader of t sets row's bit (dxil_emit uw[116])
  pthread_mutex_lock(&d->mu);
  const uint32_t k = exec_rb_slot_find(d->rbs, t);
  assert(k != EXEC_RB_NOSLOT);
  atomic_fetch_or(&exec_rb_slot_words(d->rbs_words, k)[row / 64u], 1ull << (row % 64u));
  pthread_mutex_unlock(&d->mu);
}
static void rbs_done(MockDev *d, uint64_t t) {   // the completion handler: no more writes into slot(t)
  pthread_mutex_lock(&d->mu);
  exec_rb_slot_done(d->rbs, exec_rb_slot_find(d->rbs, t), t);
  pthread_mutex_unlock(&d->mu);
}
static void rbs_case(uint32_t neg, RbsOut *out) {
  memset(out, 0, sizeof *out);
  out->sound = 1;
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  execTestUploadNeg(e, neg);
  pthread_mutex_lock(&d->mu);
  d->rbs_words = calloc((size_t)EXEC_RB_SLOTS * EXEC_RB_SLOT_WORDS, sizeof *d->rbs_words);
  d->rbs_global = calloc(EXEC_RB_SLOT_WORDS, sizeof *d->rbs_global);
  d->rbs = calloc(1, sizeof *d->rbs);
  assert(d->rbs_words && d->rbs_global && d->rbs);
  d->rbs->shared = (neg & EXEC_UP_NEG_DIRTY_SLOT_SHARED) ? 1 : 0;
  d->rbs_on = 1;
  pthread_mutex_unlock(&d->mu);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s0, s1, sheld, slbl;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe); init_disp_stream(&sheld, pipe);
  init_label_stream(&slbl, 0x8000002000ull, 7);
  uint32_t hw, nlog = 0;
  assert(execSubmit(e, 0, &s0.s) != 0);
  out->a_t = execArrivalEpoch(e);   // T's item (nothing else put since)
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  const uint64_t t = rb_last_ticket(d, 0, &hw, NULL); assert(hw == 0u);
  rbs_mark(d, t, 5u);
  assert(execSubmit(e, 1, &s1.s) != 0);
  out->a_t2 = execArrivalEpoch(e);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  const uint64_t t2 = rb_last_ticket(d, 1, &hw, NULL); assert(hw == 1u && t2 > t && out->a_t2 > out->a_t);
  rbs_mark(d, t2, 9u);   // T2 runs on HW1 and sets its row before T's drain
  // A title item that is put but held (queued, never dequeued) is above the committed bound, not below.
  execWaitLabel(e, 2, 0x8000002000ull, 8, 7);
  assert(execSubmit(e, 2, &sheld.s) != 0);
  out->now_held = execArrivalEpoch(e);
  out->lite = execDrainStampCommitted(e);
  // T ends: gfxEnded(T).
  rbs_done(d, t);
  execTicketEnded(e, t, 0, NULL, 0, 0);   // (no execDrain: it would wait for the held item)
  rbs_drain(e, t, out->a_t, out->a_t2, &out->nrows_t, &out->stamp_t, &out->noslot_t, &out->sound);
  // T2 ends: gfxEnded(T2).
  rbs_done(d, t2);
  execTicketEnded(e, t2, 0, NULL, 0, 0);
  int ns2 = 0;
  rbs_drain(e, t2, out->a_t, out->a_t2, &out->nrows_t2, &out->stamp_t2, &ns2, &out->sound);
  // Release the held item and retire the rest (their slots are released, as gfxEnded does without a row allocator).
  assert(execSubmit(e, 0, &slbl.s) != 0);
  for (uint32_t k = 0; k < 2; k++) {
    assert(wait_log_count_timeout(d, ++nlog, 2000));
    const uint64_t tk = rb_last_ticket(d, nlog - 1u, NULL, NULL);
    rbs_done(d, tk);
    execTicketEnded(e, tk, 0, NULL, 0, 0);
    int nsr = 0; (void)execDrainUavDirtyTicket(e, tk, NULL, 0u, &nsr);
  }
  execDrain(e);
  execRbStats(e, &out->st);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  if (!d->rbs->shared) for (uint32_t k = 0; k < EXEC_RB_SLOTS; k++) assert(d->rbs->owner[k] == 0u);   // no slot leaked
  free(d->rbs_words); free((void *)d->rbs_global); free(d->rbs);
  free(d);
}
static void test_rb_slot_stamps(void) {
  RbsOut o;
  rbs_case(0, &o);
  // Own slots: T's drain sees only row 5 at tk_max[T] (below T2's arrival: T2 is not waited by T's write-back);
  // T2's drain sees row 9 at tk_max[T2] >= its arrival.
  assert(o.sound && o.noslot_t == 0 && o.nrows_t == 1u && o.nrows_t2 == 1u);
  assert(o.stamp_t >= o.a_t && o.stamp_t < o.a_t2 && o.stamp_t2 >= o.a_t2);
  // The committed bound covers T2 (committed) and not the held item (only put).
  assert(o.lite >= o.a_t2 && o.lite < o.now_held);
  assert(o.st.rb_slot_ok == 2 && o.st.rb_slot_noslot == 0 && o.st.rb_slot_global_extra == 0);
  // No device hook: every ticket is NOSLOT (the global bitset path).
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
  uint32_t rows[4]; int ns = 0;
  assert(execDrainUavDirtyTicket(e, 1, rows, 4, &ns) == 0 && ns == 1);
  assert(execDrainUavDirtyTicket(NULL, 1, rows, 4, &ns) == 0 && ns == 1);
  execDestroy(e);
  free(d);
  printf("PASS test_rb_slot_stamps\n");
}
// --neg: each control removes one check and the scenario's property must break.
static int r86_6_neg_controls(void) {
  int caught = 0;
  RbsOut r;
  rbs_case(EXEC_UP_NEG_DIRTY_SLOT_SHARED, &r);
  if (!r.sound && r.noslot_t == 0 && r.nrows_t == 2u) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/1]: shared_dirty_slot_stamps_inflight_row_below_its_writer\n"); caught++;
  }
  return caught;
}

static void test_r85_scoped_readback_single_queue(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  // One HW queue (XNATIVE_ASYNC_COMPUTE off): no HW2 lane, counted as fallback_lane; also the first ticket.
  Exec *e = make_exec(d, 1, 1);
  ExecHandle tex = rb_make_tex(e);
  uint32_t hw;
  pthread_t th; RbCall c;
  rb_start(&th, &c, e, tex, 0x700000ull, 5, 0u);
  assert(wait_log_count_timeout(d, 1u, 2000));
  const uint64_t u1 = rb_last_ticket(d, 0, &hw, NULL); assert(hw == 0u);
  execTicketEnded(e, u1, 0, NULL, 0, 0);
  assert(rb_wait_done(&c, 2000)); pthread_join(th, NULL);
  assert(c.scoped == 0);
  ExecRbStats st; execRbStats(e, &st);
  assert(st.requests == 1 && st.fallback_lane == 1);
  execDrain(e);
  assert(d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_r85_scoped_readback_single_queue\n");
}

// What XNATIVE_BAR_VIS_MODE may leave out (exec_bar_vis.h).
typedef uint32_t (*BvDecideFn)(const XnBarVisQ *);
// Invariants every visibility policy must keep, over the whole input space. Returns the violation count.
static uint32_t bv_violations(BvDecideFn f) {
  uint32_t bad = 0;
  for (uint32_t mode = 0; mode <= 4; mode++)
    for (uint32_t kind = 0; kind <= 9; kind++)
      for (uint32_t after = 0; after < 32; after++)
        for (uint32_t before = 0; before < 32; before++)
          for (uint32_t bits = 0; bits < 32; bits++) {
            XnBarVisQ q = {.mode = mode, .kind = kind, .after = after, .before = before, .base_alias = (uint8_t)(bits & 1u),
                           .explicit_alias = (uint8_t)((bits >> 1) & 1u), .alias_dirty = (uint8_t)((bits >> 2) & 1u),
                           .sl_touched = (uint8_t)((bits >> 3) & 1u), .need_rs = (uint8_t)((bits >> 4) & 1u)};
            uint32_t r = f(&q);
            // I1: a Device barrier stays as it is.
            if (!q.base_alias && r != XN_BV_BASE_DEVICE) bad++;
            if (q.base_alias && r == XN_BV_BASE_DEVICE) bad++;
            // I2: modes 0 / 1 and unknown modes keep every VIS.
            if (q.base_alias && (mode < 2 || mode > 3) && r != XN_BV_KEEP_BASE) bad++;
            if (r != XN_BV_DOWNGRADE) continue;
            // I3: never downgrade an explicit alias, alias-dirty producer, SharedLinear touch, ResourceState / AS edge,
            // jobs / xlat / forced barrier, or a barrier with no named stage.
            if (q.explicit_alias || q.alias_dirty || q.sl_touched || q.need_rs || kind >= XN_BV_K_JOBS ||
                ((after | before) & (XN_BV_RS | XN_BV_AS)) || !after || !before) bad++;
            // I4: mode 2 only narrows Dispatch -> Dispatch at fw / prev / enc_d.
            if (mode == 2 && (after != XN_BV_DISP || before != XN_BV_DISP ||
                              !(kind == XN_BV_K_FW || kind == XN_BV_K_PREV || kind == XN_BV_K_ENC_D))) bad++;
            // I5: mode 3 is a superset of mode 2.
            if (mode == 2) { XnBarVisQ q3 = q; q3.mode = 3; if (f(&q3) != XN_BV_DOWNGRADE) bad++; }
          }
  return bad;
}
static uint32_t bv_broken_always(const XnBarVisQ *q) { return q->base_alias ? XN_BV_DOWNGRADE : XN_BV_BASE_DEVICE; }
static uint32_t bv_broken_ignores_explicit(const XnBarVisQ *q) {
  XnBarVisQ c = *q; c.explicit_alias = 0; return xnBarVisDecide(&c);
}
static uint32_t bv_broken_mode2_raster(const XnBarVisQ *q) {
  uint32_t r = xnBarVisDecide(q);
  if (q->mode == 2 && r == XN_BV_KEEP_CLASS && q->after == XN_BV_RASTER) return XN_BV_DOWNGRADE;
  return r;
}
static uint32_t bv_broken_mode1(const XnBarVisQ *q) {
  XnBarVisQ c = *q; if (c.mode == 1) c.mode = 3; return xnBarVisDecide(&c);
}
static uint32_t bv_broken_ignores_sl_touched(const XnBarVisQ *q) {
  XnBarVisQ c = *q; c.sl_touched = 0; return xnBarVisDecide(&c);
}
static int g_bv_alias_calls;
static int bv_aliased_yes(void *ctx) { (void)ctx; g_bv_alias_calls++; return 1; }
static int bv_aliased_no(void *ctx) { (void)ctx; g_bv_alias_calls++; return 0; }
static void test_bar_vis_policy(void) {
  // Positive: the shipped policy keeps every invariant.
  uint32_t v = bv_violations(xnBarVisDecide);
  if (v) fprintf(stderr, "bar_vis: %u invariant violations\n", v);
  assert(v == 0);
  // Negative (mutation) controls: each broken policy must be caught.
  assert(bv_violations(bv_broken_always) > 0);
  assert(bv_violations(bv_broken_ignores_explicit) > 0);
  assert(bv_violations(bv_broken_mode2_raster) > 0);
  assert(bv_violations(bv_broken_mode1) > 0);
  assert(bv_violations(bv_broken_ignores_sl_touched) > 0);
  // Liveness: modes 2 / 3 do narrow what they are meant to.
  XnBarVisQ q = {.mode = 2, .kind = XN_BV_K_ENC_D, .after = XN_BV_DISP, .before = XN_BV_DISP, .base_alias = 1};
  assert(xnBarVisDecide(&q) == XN_BV_DOWNGRADE);
  q.sl_touched = 1;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_EXPLICIT);
  q.sl_touched = 0;
  q.kind = XN_BV_K_FR; q.after = XN_BV_RASTER; q.before = XN_BV_RASTER;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_CLASS);
  q.mode = 3;
  assert(xnBarVisDecide(&q) == XN_BV_DOWNGRADE);
  q.explicit_alias = 1;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_EXPLICIT);
  q.explicit_alias = 0; q.kind = XN_BV_K_JOBS;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_EXPLICIT);
  q.kind = XN_BV_K_WANT; q.after = XN_BV_DISP | XN_BV_BLIT; q.before = XN_BV_DISP | XN_BV_BLIT; q.mode = 2;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_CLASS);
  q.mode = 3; q.alias_dirty = 1;
  assert(xnBarVisDecide(&q) == XN_BV_KEEP_EXPLICIT);

  // Which barriers: mode 0 needs all conditions; mode 1 differs from it exactly by the test for a COPY consumer.
  enum { NA = EXEC_BARRIER_NEEDS_ALIAS, CP = EXEC_STAGE_COPY };
  const uint32_t pages_v[] = {0u, 1u, 256u, 257u};
  uint32_t relaxed = 0;
  for (uint32_t pi = 0; pi < 4; pi++)
    for (uint32_t after = 0; after < 16; after++)
      for (uint32_t af = 0; af < 4; af++)
        for (uint32_t before = 1; before < 16; before++)
          for (uint32_t lean = 0; lean < 2; lean++)
            for (uint32_t al = 0; al < 2; al++) {
              uint32_t pages = pages_v[pi], a = after | (af & 1u ? (uint32_t)NA : 0u) | (af & 2u ? (uint32_t)EXEC_BARRIER_EXPLICIT_ALIAS : 0u);
              int r71 = pages && pages <= 256 && !(a & (NA | CP)) && !(before & CP) && lean && !al;
              int r71_m1 = pages && pages <= 256 && !(a & (NA | CP)) && lean && !al;
              for (uint32_t mode = 0; mode <= 3; mode++) {
                g_bv_alias_calls = 0;
                uint32_t why = xnBarScopeReason(mode, (int)lean, pages, a, before, NA, CP, al ? bv_aliased_yes : bv_aliased_no, NULL);
                int ok = (why == XN_BS_OK);
                assert(ok == (mode == 0 ? r71 : r71_m1));
                // the range test (mem lock) runs only when every cheap test passed
                assert(g_bv_alias_calls == ((why == XN_BS_OK || why == XN_BS_ALIASED) ? 1 : 0));
                if (mode == 1 && ok && !r71) { relaxed++; assert(before & CP); }
              }
            }
  assert(relaxed > 0);
  // The census class bits (and the older scope flags but NEEDS_ALIAS) never change the scope proof.
  {
    const uint32_t hi_v[] = {EXEC_BARRIER_TEX_ONLY, EXEC_BARRIER_AFTER_WRITES, EXEC_BARRIER_RAR, EXEC_BARRIER_COPY_ONLY,
                             EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_AFTER_WRITES | EXEC_BARRIER_RAR | EXEC_BARRIER_COPY_ONLY |
                             EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_EXPLICIT_ALIAS};
    for (uint32_t hi = 0; hi < 5u; hi++)
      for (uint32_t after = 1; after < 16; after++)
        for (uint32_t before = 1; before < 16; before++)
          for (uint32_t mode = 0; mode <= 3; mode++)
            for (uint32_t na = 0; na < 2; na++) {
              const uint32_t a = after | (na ? (uint32_t)NA : 0u);
              assert(xnBarScopeReason(mode, 1, 1, a | hi_v[hi], before, NA, CP, bv_aliased_no, NULL) ==
                     xnBarScopeReason(mode, 1, 1, a, before, NA, CP, bv_aliased_no, NULL));
            }
  }
  // Individual reasons.
  assert(xnBarScopeReason(0, 0, 1, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE, NA, CP, bv_aliased_no, NULL) == XN_BS_LEAN_OFF);
  assert(xnBarScopeReason(0, 1, 1, EXEC_STAGE_COMPUTE | NA, EXEC_STAGE_COMPUTE, NA, CP, bv_aliased_no, NULL) == XN_BS_NEEDS_ALIAS);
  assert(xnBarScopeReason(0, 1, 0, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE, NA, CP, bv_aliased_no, NULL) == XN_BS_NO_PAGES);
  assert(xnBarScopeReason(0, 1, 257, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE, NA, CP, bv_aliased_no, NULL) == XN_BS_BIG);
  assert(xnBarScopeReason(3, 1, 1, EXEC_STAGE_COPY, EXEC_STAGE_COMPUTE, NA, CP, bv_aliased_no, NULL) == XN_BS_COPY_AFTER);
  assert(xnBarScopeReason(0, 1, 1, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE | CP, NA, CP, bv_aliased_no, NULL) == XN_BS_COPY_BEFORE);
  assert(xnBarScopeReason(1, 1, 1, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE | CP, NA, CP, bv_aliased_no, NULL) == XN_BS_OK);
  assert(xnBarScopeReason(1, 1, 1, EXEC_STAGE_COMPUTE, EXEC_STAGE_COMPUTE | CP, NA, CP, bv_aliased_yes, NULL) == XN_BS_ALIASED);
  // Env parse: only "0".."3"; everything else is the baseline.
  assert(xnBarVisParseMode(NULL) == 0 && xnBarVisParseMode("") == 0 && xnBarVisParseMode("x") == 0);
  assert(xnBarVisParseMode("4") == 0 && xnBarVisParseMode("12") == 0 && xnBarVisParseMode("-1") == 0);
  assert(xnBarVisParseMode("0") == 0 && xnBarVisParseMode("1") == 1 && xnBarVisParseMode("2") == 2 && xnBarVisParseMode("3") == 3);
  printf("PASS test_bar_vis_policy\n");
}


// execWaitAllCommitted flushes an open batch and waits for every committed ticket; the pieces and releases of a slot drain (exec_rb_slots.h).
typedef struct { Exec *e; _Atomic int done; uint64_t got; } WacCall;
static void *wac_thread(void *arg) {
  WacCall *c = (WacCall *)arg;
  c->got = execWaitAllCommitted(c->e);
  atomic_store(&c->done, 1);
  return NULL;
}
static int wac_done(WacCall *c, uint64_t timeout_ms) {
  for (uint64_t k = 0; k < timeout_ms; k++) { if (atomic_load(&c->done)) return 1; usleep(1000); }
  return atomic_load(&c->done);
}
static void test_wait_all_committed(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
  // Manual completion: tickets end only when told.
  ExecHandle src = make_tex(e), dst = make_tex(e);
  SimpleStream st[4];
  for (int k = 0; k < 4; k++) init_copy_stream(&st[k], src, dst, EXEC_COPY_TEXTURE);
  assert(execWaitAllCommitted(e) == 0);   // nothing committed yet
  assert(execSubmit(e, 0, &st[0].s) == 1);
  assert(wait_log_count_timeout(d, 1u, 2000));
  assert(execSubmit(e, 0, &st[1].s) == 2);
  assert(wait_log_count_timeout(d, 2u, 2000));
  execTicketEnded(e, 1, 0, NULL, 0, 0);
  execTicketEnded(e, 2, 0, NULL, 0, 0);
  execDrain(e);
  assert(execEnded(e) == 2 && execWaitAllCommitted(e) == 2);   // already ended: returns at once
  // Open batch: t3 encoded but uncommitted. execWaitAllCommitted must flush it (despite execBatchBegin) and then wait
  // for its end.
  execBatchBegin(e);
  assert(execSubmit(e, 0, &st[2].s) == 3);
  execPoke(e);
  assert(wait_ops_seen_timeout(d, 3, 2000));
  assert(execCommitted(e) == 2);
  WacCall c = {.e = e};
  pthread_t th;
  assert(pthread_create(&th, NULL, wac_thread, &c) == 0);
  for (int k = 0; k < 2000 && execCommitted(e) < 3; k++) usleep(1000);
  assert(execCommitted(e) == 3);                              // the open batch was flushed for the waiter
  assert(!wac_done(&c, 50));                             // ...which still waits for t3's end
  execTicketEnded(e, 3, 0, NULL, 0, 0);
  assert(wac_done(&c, 2000) && c.got == 3);
  pthread_join(th, NULL);
  execBatchEnd(e);
  assert(execSubmit(e, 0, &st[3].s) == 4);
  assert(wait_log_count_timeout(d, 4u, 2000));
  execTicketEnded(e, 4, 0, NULL, 0, 0);
  execDrain(e);
  execDestroy(e);
  free(d);

  // Slot drain chunks: a non-final chunk keeps the slot, the final chunk frees it; a release (no rows) frees it too.
  ExecRbSlots *rs = calloc(1, sizeof *rs);
  _Atomic uint64_t *words = calloc((size_t)EXEC_RB_SLOTS * EXEC_RB_SLOT_WORDS, sizeof *words);
  _Atomic uint64_t *glob = calloc(EXEC_RB_SLOT_WORDS, sizeof *glob);
  assert(rs && words && glob);
  const uint32_t k = exec_rb_slot_acquire(rs, words, glob, 10);
  assert(k == 0u);
  atomic_fetch_or(&exec_rb_slot_words(words, k)[0], (1ull << 3) | (1ull << 5));
  uint32_t rows[4]; int ns = 1;
  assert(exec_rb_slot_drain(rs, words, glob, 10, rows, 1, 64u, &ns) == 1u && ns == 0 && rows[0] == 3u);
  assert(rs->owner[k] == 10);                                 // not the final chunk: kept
  assert(exec_rb_slot_drain(rs, words, glob, 10, rows, 4, 64u, &ns) == 1u && rows[0] == 5u);
  assert(rs->owner[k] == 0);                                  // final chunk: slot freed
  assert(exec_rb_slot_drain(rs, words, glob, 10, rows, 4, 64u, &ns) == 0u && ns == 1);
  assert(exec_rb_slot_acquire(rs, words, glob, 11) == 0u);
  assert(exec_rb_slot_drain(rs, words, glob, 11, NULL, 0, 64u, &ns) == 0u);
  assert(rs->owner[0] == 0);
  free(rs); free(words); free(glob);
  printf("PASS test_wait_all_committed\n");
}

// execProducerWait: a CPU access to linear memory shared with a texture waits for its writers on every queue. Each case returns its property (1 =
// held), so that --neg can run it with one check taken out (execTestUploadNeg EXEC_UP_NEG_PW_*).
typedef struct { Exec *e; ExecPwTarget tg; uint64_t epoch; uint32_t flags, mode; ExecProducerWait w; int r; _Atomic int done; } PwCall;
static void *pw_fn(void *raw) {
  PwCall *c = raw;
  c->r = execProducerWait(c->e, &c->tg, 1, c->epoch, c->flags, c->mode, &c->w);
  atomic_store(&c->done, 1);
  return NULL;
}
static void pw_start(pthread_t *th, PwCall *c, Exec *e, ExecHandle tex, uint64_t epoch, uint32_t flags, uint32_t mode) {
  memset(c, 0, sizeof *c);
  c->e = e; c->tg = (ExecPwTarget){.texture = tex, .va = 0x700000ull, .bytes = 4096};
  c->epoch = epoch; c->flags = flags; c->mode = mode;
  assert(!pthread_create(th, NULL, pw_fn, c));
}
static int pw_done_within(PwCall *c, int ms) {
  for (int k = 0; k < ms && !atomic_load(&c->done); k++) usleep(1000);
  return atomic_load(&c->done);
}
typedef struct { MockDev *d; Exec *e; ExecHandle p_unk, p_mem, p_img, tex; uint32_t nlog; } PwFix;
static void pw_fix(PwFix *f, uint32_t neg) {
  memset(f, 0, sizeof *f);
  f->d = calloc(1, sizeof *f->d);
  assert(f->d != NULL);
  f->e = make_exec(f->d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  execTestUploadNeg(f->e, neg);
  f->p_unk = texw_pipe(f->e, EXEC_PIPE_COMPUTE, 0u);
  f->p_mem = texw_pipe(f->e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM);
  f->p_img = texw_pipe(f->e, EXEC_PIPE_COMPUTE, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG);
  f->tex = rb_make_tex(f->e);
  SimpleStream s0;
  init_disp_stream(&s0, f->p_unk);
  assert(execSubmit(f->e, 0, &s0.s) != 0);   // ticket 1, ended: committed > 0, first-ticket barrier behind us
  assert(wait_log_count_timeout(f->d, ++f->nlog, 2000));
  execTicketEnded(f->e, rb_last_ticket(f->d, 0, NULL, NULL), 0, NULL, 0, 0);
  execDrain(f->e);
}
static uint64_t pw_put(PwFix *f, uint32_t q, ExecStream *s, uint32_t want_hw) {
  uint32_t hw;
  assert(execSubmit(f->e, q, s) != 0);
  assert(wait_log_count_timeout(f->d, ++f->nlog, 2000));
  const uint64_t t = rb_last_ticket(f->d, f->nlog - 1u, &hw, NULL);
  assert(hw == want_hw);
  return t;
}
static void pw_fix_done(PwFix *f) {
  execDrain(f->e);
  assert(!f->d->dag_violation && !f->d->monotonic_violation && f->d->fault_msg[0] == 0);
  execDestroy(f->e);
  free(f->d);
}

// producer_disjoint_hw0_hw1: the epoch's writer W on HW0; unrelated buffer-only work U on HW1 put after the epoch.
// The wait names {HW0: W} only and returns once W ends, U still running.
static int pw_disjoint_case(uint32_t neg) {
  PwFix f; pw_fix(&f, neg);
  SimpleStream sw, su;
  init_disp_stream(&sw, f.p_img); init_disp_stream(&su, f.p_mem);
  const uint64_t tw = pw_put(&f, 0, &sw.s, 0u);
  const uint64_t epoch = execArrivalEpoch(f.e);
  const uint64_t tu = pw_put(&f, 1, &su.s, 1u);
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
  int ok = !pw_done_within(&c, 30);              // W runs: no grant
  execTicketEnded(f.e, tw, 0, NULL, 0, 0);
  ok &= pw_done_within(&c, 2000);                // U (HW1) still in flight: does not block
  pthread_join(th, NULL);
  ok &= c.r == 1 && c.w.hw_ticket[0] == tw && c.w.hw_ticket[1] == 0u && c.w.hw_ticket[2] == 0u && c.w.waited;
  execTicketEnded(f.e, tu, 0, NULL, 0, 0);
  pw_fix_done(&f);
  return ok;
}
// producer_two_queues_one_part: writers on HW0 (A) and HW1 (B) of the same bytes, both before the epoch. B ends first:
// still no grant (one scalar max ticket, B, would grant here); A ends: granted. Both queues are reported.
static int pw_two_queues_case(uint32_t neg) {
  PwFix f; pw_fix(&f, neg);
  SimpleStream sa, sb;
  init_disp_stream(&sa, f.p_img); init_disp_stream(&sb, f.p_img);
  const uint64_t ta = pw_put(&f, 0, &sa.s, 0u);
  const uint64_t tb = pw_put(&f, 1, &sb.s, 1u);
  assert(tb > ta);
  const uint64_t epoch = execArrivalEpoch(f.e);
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
  int ok = !pw_done_within(&c, 30);
  execTicketEnded(f.e, tb, 0, NULL, 0, 0);
  ok &= !pw_done_within(&c, 40);                 // HW0's writer A is still running
  execTicketEnded(f.e, ta, 0, NULL, 0, 0);
  const int done = pw_done_within(&c, 2000);
  if (done) pthread_join(th, NULL);
  ok &= done && c.r == 1 && c.w.hw_ticket[0] == ta && c.w.hw_ticket[1] == tb;
  if (!done) pthread_join(th, NULL);
  pw_fix_done(&f);
  return ok;
}
// producer_queued_before_commit: the writer W is put (its write stamped with the epoch) and encoded into a TicketBatch
// held open (execBatchBegin): no ticket number is committed for it, so Phase 2 alone cannot see it. The wait must not
// grant before W is committed (Phase 1 flushes / waits the open batch) AND ended.
static int pw_precommit_case(uint32_t neg, uint32_t mode) {
  PwFix f; pw_fix(&f, neg);
  SimpleStream sw;
  init_disp_stream(&sw, f.p_img);
  const uint64_t c0 = execCommitted(f.e);
  execBatchBegin(f.e);
  assert(execSubmit(f.e, 0, &sw.s) != 0);
  const uint64_t epoch = execArrivalEpoch(f.e);
  execPoke(f.e);
  assert(wait_ops_seen_timeout(f.d, 2, 500));
  assert(execCommitted(f.e) == c0);              // encoded into the open batch: put, not committed
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, mode ? 1u : epoch, 0u, mode);   // READERS: any epoch (it is unknown scope)
  int ok = !pw_done_within(&c, 40);              // no grant while W is not committed
  execBatchEnd(f.e);
  assert(wait_log_count_timeout(f.d, ++f.nlog, 2000));
  uint32_t hw;
  const uint64_t tw = rb_last_ticket(f.d, f.nlog - 1u, &hw, NULL);
  ok &= !pw_done_within(&c, 40);                 // committed, still in flight
  execTicketEnded(f.e, tw, 0, NULL, 0, 0);
  ok &= pw_done_within(&c, 2000);
  if (!atomic_load(&c.done)) execTicketEnded(f.e, tw, 0, NULL, 0, 0);
  pthread_join(th, NULL);
  ok &= c.r == 1 && c.w.hw_ticket[hw] == tw;
  pw_fix_done(&f);
  return ok;
}
// recovered_writer_failed: the waited writer ends recovered (aborted): the wait returns 0 (failed), never 1.
static int pw_failed_case(uint32_t neg) {
  PwFix f; pw_fix(&f, neg);
  SimpleStream sw;
  init_disp_stream(&sw, f.p_img);
  const uint64_t tw = pw_put(&f, 0, &sw.s, 0u);
  const uint64_t epoch = execArrivalEpoch(f.e);
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
  int ok = !pw_done_within(&c, 30);
  execTicketEnded(f.e, tw, EXEC_TICKET_END_RECOVERED, "test recovery", 0, 0);
  ok &= pw_done_within(&c, 2000);
  pthread_join(th, NULL);
  ok &= c.r == 0 && c.w.failed == 1;
  pw_fix_done(&f);
  return ok;
}
// The UAV rule: a bindless-UAV-writable texture (ever_written) and an image-writing shader ticket D put after the epoch
// (its writes are marked only at its end): waited. A buffer-only ticket put after the epoch: not waited (TEXW >= 1).
static int pw_dynamic_case(uint32_t neg) {
  PwFix f; pw_fix(&f, neg);
  execObject(f.tex)->ever_written = 1;
  SimpleStream sd, sm;
  init_disp_stream(&sd, f.p_img); init_disp_stream(&sm, f.p_mem);
  const uint64_t epoch = execArrivalEpoch(f.e);
  const uint64_t td = pw_put(&f, 1, &sd.s, 1u);
  const uint64_t tm = pw_put(&f, 2, &sm.s, 2u);
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
  int ok = !pw_done_within(&c, 30);              // D (HW1) runs
  execTicketEnded(f.e, td, 0, NULL, 0, 0);
  ok &= pw_done_within(&c, 2000);                // the buffer-only HW2 ticket does not block
  pthread_join(th, NULL);
  ok &= c.r == 1 && c.w.hw_ticket[1] == td && c.w.hw_ticket[2] == 0u;
  execTicketEnded(f.e, tm, 0, NULL, 0, 0);
  pw_fix_done(&f);
  return ok;
}
static void test_producer_wait(void) {
  assert(pw_disjoint_case(0u));
  assert(pw_two_queues_case(0u));
  assert(pw_precommit_case(0u, 0u));
  assert(pw_precommit_case(0u, EXEC_PW_READERS));   // a store waits for a reader that is still queued too
  assert(pw_failed_case(0u));
  assert(pw_dynamic_case(0u));
  printf("PASS test_producer_wait (queued_before_commit, disjoint_hw0_hw1, two_queues_one_part, failed, dynamic)\n");
}
// What the producer wait counts: W (HW0, image writer) put before the epoch is an epoch ticket; D (HW1, image writer) put after it is added only by
// the UAV rule (n_uav_extra); M (HW2, buffers only) after it is in neither. Unknown scope (EXEC_RB_UNKNOWN): every in-flight ticket counts as epoch,
// nothing as extra.
static void test_r86_63eg_producer_wait_counts(void) {
  PwFix f; pw_fix(&f, 0u);
  execObject(f.tex)->ever_written = 1;
  SimpleStream sw, sd, sm;
  init_disp_stream(&sw, f.p_img); init_disp_stream(&sd, f.p_img); init_disp_stream(&sm, f.p_mem);
  const uint64_t tw = pw_put(&f, 0, &sw.s, 0u);
  const uint64_t epoch = execArrivalEpoch(f.e);
  const uint64_t td = pw_put(&f, 1, &sd.s, 1u);
  const uint64_t tm = pw_put(&f, 2, &sm.s, 2u);
  pthread_t th; PwCall c;
  pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
  assert(!pw_done_within(&c, 30));
  execTicketEnded(f.e, tw, 0, NULL, 0, 0);
  execTicketEnded(f.e, td, 0, NULL, 0, 0);
  assert(pw_done_within(&c, 2000));
  pthread_join(th, NULL);
  assert(c.r == 1 && c.w.fallback == 0 && c.w.ntickets == 2u);
  assert(c.w.n_epoch == 1u && c.w.n_uav_extra == 1u);
  assert(c.w.hw_ticket[0] == tw && c.w.hw_ticket[1] == td && c.w.hw_ticket[2] == 0u);
  // Unknown scope: the remaining in-flight ticket (M) is an epoch ticket.
  pw_start(&th, &c, f.e, f.tex, epoch, EXEC_RB_UNKNOWN, 0u);
  assert(!pw_done_within(&c, 30));
  execTicketEnded(f.e, tm, 0, NULL, 0, 0);
  assert(pw_done_within(&c, 2000));
  pthread_join(th, NULL);
  assert(c.r == 1 && c.w.fallback == 1 && c.w.hw_ticket[2] == tm);
  assert(c.w.n_epoch == 1u && c.w.n_uav_extra == 0u);
  pw_fix_done(&f);
  printf("PASS test_r86_63eg_producer_wait_counts\n");
}
// ExecConfig.premap's jobs for a page edit run in their own HW0 ticket that joins every HW queue
// and is committed before the edits are staged (the callback sees no staged edit; the edits are applied by the next
// ticket's memGpuSubmit). A return > max is called again for the rest (300 jobs: one ticket, 256 + 44). No jobs: no
// premap ticket.
static void test_premap_export(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d != NULL);
  g_premap = 1;
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual_complete */);
  g_premap = 0;
  ExecHandle pipe = make_compute_pipe(e);
  ExecHandle tex = rb_make_tex(e);
  SimpleStream s0, s1;
  init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe);
  uint32_t hw, nlog = 0;
  assert(execSubmit(e, 0, &s0.s) != 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  execTicketEnded(e, rb_last_ticket(d, 0, NULL, NULL), 0, NULL, 0, 0);
  execDrain(e);
  // An in-flight HW1 ticket: the export ticket must join it (a writer of the twin precedes its export).
  assert(execSubmit(e, 1, &s1.s) != 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  const uint64_t t_h1 = rb_last_ticket(d, nlog - 1u, &hw, NULL);
  assert(hw == 1u);
  static uint32_t pg = 0;
  static ExecMap me = {.va = 0x8000020000ull, .first_page = 0, .pages = 1};
  SimpleStream sm; memset(&sm, 0, sizeof sm);
  sm.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  sm.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = sm.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &pg};
  d->premap_job_tex = tex; d->premap_left = 300u;
  const uint64_t applied0 = g_mem.applied_edits;
  uint32_t jobs0 = atomic_load(&d->single_job_calls);
  assert(execSubmit(e, 0, &sm.s) != 0);
  assert(wait_log_count_timeout(d, nlog + 2u, 2000));
  uint64_t w[EXEC_HW_QUEUES];
  const uint64_t tp = rb_last_ticket(d, nlog, &hw, w);
  assert(hw == 0u && w[1] >= t_h1);                                // the export ticket joined HW1
  const uint64_t te = rb_last_ticket(d, nlog + 1u, &hw, NULL);
  assert(te == tp + 1u && hw == 0u);
  nlog += 2u;
  assert(d->premap_calls == 2u && d->premap_left == 0u);           // 256, then the 44 left
  assert(d->premap_nedits_seen == 0u && d->premap_nlog_seen == nlog - 2u);   // before the edits and their ticket
  assert(atomic_load(&d->single_job_calls) - jobs0 == 2u);          // both chunks encoded (in the export ticket)
  ExecRbStats st; execRbStats(e, &st);
  assert(st.premap_tickets == 1u && st.premap_jobs == 300u && st.premap_failed == 0u);
  execTicketEnded(e, tp, 0, NULL, 0, 0);
  execTicketEnded(e, te, 0, NULL, 0, 0);
  execTicketEnded(e, t_h1, 0, NULL, 0, 0);
  execDrain(e);
  assert(g_mem.applied_edits == applied0 + 1u && g_mem.last_map_submit_ticket == te);   // applied by the edit ticket
  // No export jobs: the callback is asked, no premap ticket is opened.
  static ExecMap me2 = {.va = 0x8000030000ull, .first_page = 0, .pages = 1};
  sm.s.maps = &me2;
  const uint32_t calls0 = d->premap_calls;
  assert(execSubmit(e, 0, &sm.s) != 0);
  assert(wait_log_count_timeout(d, ++nlog, 2000));
  const uint64_t te2 = rb_last_ticket(d, nlog - 1u, NULL, NULL);
  assert(d->premap_calls == calls0 + 1u);
  execTicketEnded(e, te2, 0, NULL, 0, 0);
  execDrain(e);
  execRbStats(e, &st);
  assert(st.premap_tickets == 1u && st.premap_jobs == 300u && st.premap_failed == 0u);
  assert(g_mem.last_map_submit_ticket == te2);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
  printf("PASS test_premap_export\n");
}

// Which in-flight shader tickets put after the epoch a wait for an ever_written linear texture covers. Waited: unknown store summary, KNOWN|IMG (the
// translator sets stores_image for image stores and atomics), a pass with one IMG or unknown draw among KNOWN ones. Skipped: a KNOWN|MEM dispatch, a
// pass of KNOWN-only draws. (A nested list counts as a writer: ops_may_write_tex EXEC_OP_LIST)
typedef struct { ExecOp op; ExecPass pass; ExecDraw draw[2]; ExecRaster raster; ExecBind bind; ExecStream s; } TexwPass2;
static void texw_pass2(TexwPass2 *p, ExecHandle rt, ExecHandle g0, ExecHandle g1) {
  memset(p, 0, sizeof *p);
  p->op = (ExecOp){EXEC_OP_PASS, 0};
  p->pass.color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD};
  p->pass.width = 64; p->pass.height = 64; p->pass.layers = 1; p->pass.first_draw = 0; p->pass.draws = 2;
  p->raster.shading_rate[0] = 1; p->raster.shading_rate[1] = 1; p->raster.topology = 4;
  p->draw[0] = (ExecDraw){.pipeline = g0, .count = {3}, .instances = 1};
  p->draw[1] = (ExecDraw){.pipeline = g1, .count = {3}, .instances = 1};
  p->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .npasses = 1, .ndraws = 2, .nrasters = 1, .nbinds = 1,
                      .ops = &p->op, .passes = &p->pass, .draws = p->draw, .rasters = &p->raster, .binds = &p->bind};
}
static int texw2_case(uint32_t neg, int *precise) {
  PwFix f; pw_fix(&f, neg);
  execObject(f.tex)->ever_written = 1;
  ExecHandle g_known = texw_pipe(f.e, EXEC_PIPE_GRAPHICS, XN_STAGE_STORES_KNOWN);
  ExecHandle g_img = texw_pipe(f.e, EXEC_PIPE_GRAPHICS, XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG);
  ExecHandle g_unk = texw_pipe(f.e, EXEC_PIPE_GRAPHICS, 0u);
  ExecHandle rt = rb_make_tex(f.e);
  SimpleStream s_unk, s_img, s_mem;
  init_disp_stream(&s_unk, f.p_unk); init_disp_stream(&s_img, f.p_img); init_disp_stream(&s_mem, f.p_mem);
  TexwPass2 p_mix, p_known, p_gunk;
  texw_pass2(&p_mix, rt, g_known, g_img);
  texw_pass2(&p_known, rt, g_known, g_known);
  texw_pass2(&p_gunk, rt, g_known, g_unk);
  // (A draw that names a dead handle or no pipeline is refused by the stream check before that; pipe_may_write_tex still says "writer" for one.)
  struct { ExecStream *s; uint32_t q, hw; int writer; } steps[] = {
    {&s_unk.s, 1, 1, 1}, {&s_img.s, 1, 1, 1}, {&s_mem.s, 1, 1, 0},
    {&p_mix.s, 0, 0, 1}, {&p_known.s, 0, 0, 0}, {&p_gunk.s, 0, 0, 1},
  };
  int sound = 1;
  *precise = 1;
  for (uint32_t k = 0; k < sizeof steps / sizeof steps[0]; k++) {
    const uint64_t epoch = execArrivalEpoch(f.e);
    const uint64_t tx = pw_put(&f, steps[k].q, steps[k].s, steps[k].hw);
    pthread_t th; PwCall c;
    pw_start(&th, &c, f.e, f.tex, epoch, 0u, 0u);
    const int waited = !pw_done_within(&c, 60);
    if (steps[k].writer && !waited) sound = 0;
    if (!steps[k].writer && waited) *precise = 0;
    execTicketEnded(f.e, tx, 0, NULL, 0, 0);
    assert(pw_done_within(&c, 2000));
    pthread_join(th, NULL);
    assert(c.r == 1);
  }
  pw_fix_done(&f);
  return sound;
}
static void test_rb_texw2_fallback_and_atomic_conservative(void) {
  int precise = 0;
  assert(texw2_case(0u, &precise));
  assert(precise);
  printf("PASS test_rb_texw2_fallback_and_atomic_conservative\n");
}

// 384 tickets in flight at once, 40 of them may write a bindless image (unknown summary, KNOWN|IMG, static UAV rows); uploads, copies, passes without
// UAVs and shaders that only read or write buffers take no slot. A slot is taken before the first such op (exec_rb_slot_op_needs): <= 40 slots, 0
// NOSLOT. Taking one for every ticket at its begin is the planted fault: 64 slots, 320 NOSLOT.
static int writer_slots_case(int eager, uint64_t *noslot, uint64_t *acquired) {
  ExecRbSlots s; memset(&s, 0, sizeof s);
  _Atomic uint64_t *base = calloc((size_t)EXEC_RB_SLOTS * EXEC_RB_SLOT_WORDS, sizeof *base);
  _Atomic uint64_t *global = calloc(EXEC_RB_SLOT_WORDS, sizeof *global);
  assert(base && global);
  uint32_t writers_noslot = 0;
  for (uint64_t t = 1; t <= 384; t++) {
    int shader_op = 1; uint32_t ss = XN_STAGE_STORES_KNOWN, rows = 0; int writer = 0;
    switch (t % 48) {
      case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: shader_op = 0; break;   // uploads / copies
      case 8: ss = 0u; writer = 1; break;                                                   // unknown summary
      case 9: ss = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG; writer = 1; break;          // image store / atomic
      case 10: if (t < 300) { rows = 2; writer = 1; } break;                                // static UAV rows
      case 11: case 12: case 13: case 14: case 15: ss = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM; break;
      default: break;                                                                       // RT / read-only passes
    }
    uint32_t k = EXEC_RB_NOSLOT;
    if (eager || exec_rb_slot_op_needs(shader_op, ss, rows)) k = exec_rb_slot_acquire(&s, base, global, t);
    if (!eager) assert(exec_rb_slot_op_needs(shader_op, ss, rows) == writer);
    if (writer && k == EXEC_RB_NOSLOT) writers_noslot++;
  }
  *noslot = s.noslot; *acquired = s.acquired;
  free(base); free(global);
  return writers_noslot == 0;
}
static void test_writer_slots_384_inflight(void) {
  uint64_t ns, acq;
  assert(writer_slots_case(0, &ns, &acq));
  assert(ns == 0 && acq <= 40 && acq >= 20);
  printf("PASS test_writer_slots_384_inflight (lazy: %llu slots, %llu noslot)\n", (unsigned long long)acq, (unsigned long long)ns);
}

// --neg: each check taken out breaks the property of its case (6).
static int r86_63_neg_controls(void) {
  int caught = 0, precise = 0;
  if (!pw_precommit_case(EXEC_UP_NEG_PW_PRECOMMIT, 0u)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[1/6]: producer_wait_ignoring_queued_before_commit_grants_early\n"); caught++;
  }
  if (!pw_two_queues_case(EXEC_UP_NEG_PW_SCALAR)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[2/6]: scalar_max_ticket_grants_with_hw0_writer_running\n"); caught++;
  }
  if (!pw_failed_case(EXEC_UP_NEG_PW_FAILED)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[3/6]: recovered_writer_published_as_ok\n"); caught++;
  }
  if (!pw_dynamic_case(EXEC_UP_NEG_PW_UAV)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[4/6]: dynamic_image_writer_ignored\n"); caught++;
  }
  if (!texw2_case(EXEC_UP_NEG_TEXW_STAMP, &precise)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[5/6]: texw2_without_writer_stamp_skips_image_writers\n"); caught++;
  }
  uint64_t ns, acq;
  if (!writer_slots_case(1, &ns, &acq) && ns > 0) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[6/6]: eager_slot_per_ticket_overflows_writers (%llu noslot)\n", (unsigned long long)ns); caught++;
  }
  return caught;
}

// What a live edit waits for on HW0: (1) a narrowed title-queue remap: precise_hw0=1 with the exact hw0_wait_ev (unrelated hw0 work ignored) and the
// counters of ExecP2Stats (precise_hw0_skip/wait, qtype, bound_gap_sum/cnt/hist); (2) an unmap on MAPS with EXEC_MAPS_VA_FREE: precise_hw0=1,
// qtype[3]; (3) one without: precise_hw0=0, full_turn_drain++.
static void test_r86_75b_precise_hw0(void) {
  // (1) A narrowed live remap on title queue 2 while the unrelated queue 0 has a newer hw0 ticket in flight: precise_hw0=1, hw0_wait_ev == 0
  // (bound_gap == t_q0 > 0), counted in qtype[0] (direct).
  {
    TqEnv u; tq_env(&u, 0);
    // Submit an unrelated HW0 dispatch on queue 0 (leaves a newer hw0 ticket in flight).
    init_disp_stream(&u.s[0], u.pipe);
    assert(execSubmit(u.e, 0, &u.s[0].s) != 0);
    assert(wait_log_count_timeout(u.d, 2u, 2000));
    uint32_t hw0_chk; uint64_t w0_chk[EXEC_HW_QUEUES];
    const uint64_t t_q0 = rb_last_ticket(u.d, 1u, &hw0_chk, w0_chk);
    assert(hw0_chk == 0u && t_q0 >= 2u);
    const uint32_t at = tq_nlog(&u);
    // Live remap on independent title queue 2 (no fence wait on queue 0).
    init_tq_map_stream(&u.m, R86_LIVE_VA, 9u, 0, 0);
    assert(execSubmit(u.e, 2, &u.m.s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    ExecP2Stats ps; execP2Stats(u.e, &ps);
    pthread_mutex_lock(&g_mem.mu);
    const int got_p = g_mem.last_map_precise_hw0;
    const uint64_t got_w = g_mem.last_map_hw0_wait_ev;
    pthread_mutex_unlock(&g_mem.mu);
    assert(got_p == 1 && got_w == 0ull);
    assert(ps.map_narrowed_live == 1 && ps.precise_hw0_skip == 1 && ps.precise_hw0_wait == 0 && ps.full_turn_drain == 0);
    // Queue 2 is EXEC_QUEUE_COPY (qtype[2]); gap == t_q0 (2) falls in bucket 1 (1..2).
    assert(ps.precise_hw0_qtype[2] == 1 && ps.precise_hw0_gap_cnt == 1 && ps.precise_hw0_gap_sum == t_q0);
    assert(ps.precise_hw0_gap_hist[1] == 1);
    tq_done(&u);
  }
  // (2) Provenanced MAPS live unmap (EXEC_MAPS_VA_FREE) -> precise_hw0=1, qtype[3] (MAPS).
  {
    L2Out o;
    tq_l2_case(0, 0, 0, 2, MEM_NONE, &o);
    pthread_mutex_lock(&g_mem.mu);
    const int got_p = g_mem.last_map_precise_hw0;
    pthread_mutex_unlock(&g_mem.mu);
    assert(got_p == 1 && o.ps.maps_live_narrow == 1 && o.ps.precise_hw0_qtype[3] == 1);
    assert(o.ps.precise_hw0_skip + o.ps.precise_hw0_wait == 1 && o.ps.full_turn_drain == 0);
  }
  // (3) Provenance-less MAPS live unmap -> precise_hw0=0, full_turn_drain == 1.
  {
    L2Out o;
    tq_l2_case(0, 0, 0, 1, MEM_NONE, &o);
    pthread_mutex_lock(&g_mem.mu);
    const int got_p = g_mem.last_map_precise_hw0;
    pthread_mutex_unlock(&g_mem.mu);
    assert(got_p == 0 && o.ps.maps_live_narrow == 0 && o.ps.full_turn_drain == 1);
    assert(o.ps.precise_hw0_skip == 0 && o.ps.precise_hw0_wait == 0);
  }
  printf("PASS test_r86_75b_precise_hw0\n");
}

// dev.hw0_done goes on without a slower HW1 ticket -> MEM_HW0_DRAIN_SKIP (below wait_ev -> MEM_HW0_DRAIN_WAIT); map_live_req takes no req.ev[0] from
// unrelated HW0 uploads on MAINT but waits on overlapping ones (conv_vas).
static void test_hw0_watermark(void) {
  EnvPin h2 = env_pin("XNATIVE_UP_HW2", "0"), rp = env_pin("XNATIVE_UP_ROWPUB", "0");
  EnvPin vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");

  // dev.hw0_done -> MEM_HW0_DRAIN_SKIP also when HW1 lags behind execEnded; req.ev[0] only from HW0 uploads on MAINT that overlap.
  {
    TqEnv u; tq_env(&u, 0);
    // 4a: An unrelated HW0 MAINT upload on disjoint VA -> map_live_req for R86_LIVE_VA gets hw0_wait_ev == 0 (SKIP).
    ExecHandle utex = up_tex(u.e);
    uint32_t at = tq_nlog(&u);
    ExecConvert j_disj = {.texture = utex, .va = R86_LIVE_VA + 0x100000ull, .bytes = 4096};
    execConvertMaintUpload(u.e, &j_disj, 1);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    const uint64_t t_maint_disj = rb_last_ticket(u.d, at, NULL, NULL);
    assert(t_maint_disj > 1u);
    at = tq_nlog(&u);
    init_tq_map_stream(&u.m, R86_LIVE_VA, 12u, 0, 0);
    assert(execSubmit(u.e, 2, &u.m.s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    pthread_mutex_lock(&g_mem.mu);
    assert(g_mem.last_map_precise_hw0 == 1 && g_mem.last_map_hw0_wait_ev == 0ull);
    pthread_mutex_unlock(&g_mem.mu);
    ExecP2Stats ps0; execP2Stats(u.e, &ps0);
    assert(ps0.precise_hw0_skip == 1 && ps0.precise_hw0_wait == 0);

    // 4b: An overlapping HW0 MAINT upload on R86_LIVE_VA -> map_live_req catches it via conv_vas.
    // With hw0_done < t_ov -> WAIT; with hw0_done >= t_ov (even while execEnded lags) -> SKIP.
    at = tq_nlog(&u);
    ExecConvert j_ov = {.texture = utex, .va = R86_LIVE_VA + 4096ull, .bytes = 4096};
    execConvertMaintUpload(u.e, &j_ov, 1);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    const uint64_t t_ov = rb_last_ticket(u.d, at, NULL, NULL);
    assert(t_ov > t_maint_disj);
    // hw0_done = t_ov - 1 -> WAIT
    pthread_mutex_lock(&u.d->mu);
    u.d->use_hw0_done_override = 1;
    u.d->hw0_done_override = t_ov - 1ull;
    pthread_mutex_unlock(&u.d->mu);
    at = tq_nlog(&u);
    init_tq_map_stream(&u.m, R86_LIVE_VA, 13u, 0, 0);
    assert(execSubmit(u.e, 2, &u.m.s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    pthread_mutex_lock(&g_mem.mu);
    assert(g_mem.last_map_precise_hw0 == 1 && g_mem.last_map_hw0_wait_ev == t_ov && g_mem.last_map_hw0_done_ev == t_ov - 1ull);
    pthread_mutex_unlock(&g_mem.mu);
    ExecP2Stats ps1; execP2Stats(u.e, &ps1);
    assert(ps1.precise_hw0_wait == 1 && ps1.precise_hw0_skip == 1);
    // Now hw0_done = t_ov while execEnded is still 1, on queue 3 -> hw0_wait_ev == t_ov -> SKIP.
    pthread_mutex_lock(&u.d->mu);
    u.d->hw0_done_override = t_ov;
    pthread_mutex_unlock(&u.d->mu);
    at = tq_nlog(&u);
    init_tq_map_stream(&u.m, R86_LIVE_VA, 14u, 0, 0);
    assert(execSubmit(u.e, 3, &u.m.s) != 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    pthread_mutex_lock(&g_mem.mu);
    assert(g_mem.last_map_precise_hw0 == 1 && g_mem.last_map_hw0_wait_ev == t_ov && g_mem.last_map_hw0_done_ev == t_ov);
    pthread_mutex_unlock(&g_mem.mu);
    ExecP2Stats ps2; execP2Stats(u.e, &ps2);
    assert(ps2.precise_hw0_skip == 2 && ps2.precise_hw0_wait == 1);
    tq_done(&u);
  }

  env_unpin(vs); env_unpin(rp); env_unpin(h2);
  printf("PASS test_hw0_watermark\n");
}

static void test_revive_coalesce(void) {
  EnvPin ml = env_pin("XNATIVE_P2_MAPS_LIVE", "1");
  EnvPin h2 = env_pin("XNATIVE_UP_HW2", "0"), rp = env_pin("XNATIVE_UP_ROWPUB", "0");
  EnvPin vs = env_pin("XNATIVE_UP_VIS_SCOPE", "0");
  EnvPin rc = env_pin("XNATIVE_REVIVE_COAL_CAP", "0"); // force distinct MAINT revive items to exercise up_group_run splice coalescing

  // up_group_run coalesces consecutive spliced revive_prio items even while an older
  //     non-map title SUBMIT is waiting on queue 0.
  {
    UpEnv u; up_env(&u, 0);
    ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
    SimpleStream ds; init_disp_stream(&ds, u.pipe);
    ExecConvert j1 = {.texture = t1, .va = 0x8000810000ull, .bytes = 4096};
    ExecConvert j2 = {.texture = t2, .va = 0x8000820000ull, .bytes = 4096};
    const uint32_t mc0 = atomic_load(&u.d->multi_calls);
    const uint32_t mi0 = atomic_load(&u.d->multi_items);
    const uint32_t at = up_nlog(&u);
    execBatchBegin(u.e);
    assert(execSubmit(u.e, 0, &ds.s) != 0);       // older non-map title SUBMIT
    execConvertMaintRevive(u.e, &j1, 1);           // spliced revive #1
    execConvertMaintRevive(u.e, &j2, 1);           // spliced revive #2 -> coalesced into same jobs_multi.
    execBatchEnd(u.e);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(30000);
    assert(atomic_load(&u.d->multi_calls) == mc0 + 1u);
    assert(atomic_load(&u.d->multi_items) == mi0 + 2u);
    up_done(&u);
  }

  env_unpin(rc); env_unpin(vs); env_unpin(rp); env_unpin(h2);
  env_unpin(ml);
  printf("PASS test_revive_coalesce\n");
}

static void test_hw2_burst(void) {
  // 2. A burst of large and small uploads coalesces into ONE HW2 ticket.
  {
    EnvPin p2 = env_pin("XNATIVE_UP_HW2", "1"), p3 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
    UpEnv u; up_env(&u, 0u);
    ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e), t3 = up_tex(u.e);
    const uint64_t S = 0x8000700000ull;
    ExecConvert j1 = {.texture = t1, .va = S, .bytes = 16384};
    ExecConvert j2 = {.texture = t2,  .va = S + 0x10000ull, .bytes = 4096};
    ExecConvert j3 = {.texture = t3, .va = S + 0x20000ull, .bytes = 4096};
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    execConvertMaintUpload(u.e, &j3, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    assert(up_nlog(&u) - at == 1u);
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at, &hw, w);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(hw == 2u && w[1] < u.t_hw1 && st.hw2_ok == 3 && st.hw2_fb_other == 0);
    up_done(&u);
    env_unpin(p3); env_unpin(p2);
  }

  // 3. A small burst ([4 KiB, 4 KiB, 4 KiB] >= 8 KiB) opens HW2 and becomes one HW2 ticket (nothing on HW0), while a lone 4 KiB upload stays on HW0.
  {
    EnvPin p2 = env_pin("XNATIVE_UP_HW2", "1"), p3 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
    UpEnv u; up_env(&u, 0u);
    ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e), t3 = up_tex(u.e);
    const uint64_t S = 0x8000700000ull;
    ExecConvert j1 = {.texture = t1, .va = S, .bytes = 4096};
    ExecConvert j2 = {.texture = t2, .va = S + 0x10000ull, .bytes = 4096};
    ExecConvert j3 = {.texture = t3, .va = S + 0x20000ull, .bytes = 4096};
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    execConvertMaintUpload(u.e, &j3, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    assert(up_nlog(&u) - at == 1u);
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at, &hw, w);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(hw == 2u && w[1] < u.t_hw1 && st.hw2_ok == 3 && st.hw2_why[EXEC_UP2_SMALL] == 0);
    up_done(&u);
    env_unpin(p3); env_unpin(p2);
  }

  // 4. An open HW2 batch, then an item below the floor through another handle of the same texture (split_hazard ends up_group_run, so the item enters
  // run_batched while b->hw == 2): it must join the open HW2 batch and not flush it and go to HW0.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
    UpEnv u; up_env(&u, 0u);
    ExecHandle base = up_tex(u.e), view = up_tex(u.e), t3 = up_tex(u.e);
    ExecObject *vo = execObject(view);
    vo->view = 1;
    vo->parent = base;
    const uint64_t S = 0x8000700000ull;
    ExecConvert j1 = {.texture = base, .va = S, .bytes = 16384};
    ExecConvert j2 = {.texture = view, .va = S + 0x10000ull, .bytes = 4096};
    ExecConvert j3 = {.texture = t3,   .va = S + 0x20000ull, .bytes = 16384};
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    execConvertMaintUpload(u.e, &j3, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    // All 3 land in ONE single HW2 ticket (zero HW0<->HW2 ping-pong).
    assert(up_nlog(&u) - at == 1u);
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at, &hw, w);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(hw == 2u && st.hw2_ok == 3 && st.hw2_why[EXEC_UP2_SMALL] == 0);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  printf("PASS test_hw2_burst\n");
}

// up_hw2_burst_ready_locked must add up MAINT uploads only to the earliest pending arrival elsewhere (a title SUBMIT or MAPS): a large upload behind
// a SUBMIT must not send a lone 4 KiB one before it to HW2.
static void test_hw2_burst_stops_at_submit(void) {
  // Case 1a: [4 KiB MAINT @ t=10], [hw0 SUBMIT @ t=15], [416 KiB MAINT @ t=20], floor 64 KiB: the 4 KiB stay on HW0 with the SUBMIT; the 416 KiB,
  // below split_min (512 KiB), stay in the open HW0 batch too.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536");
    UpEnv u; up_env(&u, 0u);
    ExecHandle t_small = up_tex(u.e), t_big = up_tex(u.e);
    const uint64_t S = 0x8000700000ull;
    ExecConvert j_small = {.texture = t_small, .va = S, .bytes = 4096};
    ExecConvert j_big   = {.texture = t_big,   .va = S + 0x100000ull, .bytes = 416u * 1024u};
    SimpleStream *sub = up_stream(&u); init_disp_stream(sub, u.pipe);
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j_small, 1);
    assert(execSubmit(u.e, 0, &sub->s) != 0);
    execConvertMaintUpload(u.e, &j_big, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 1u, 2000));
    usleep(50000);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(st.hw2_why[EXEC_UP2_SMALL] >= 1);
    assert(st.hw2_ok == 0);
    uint32_t hw0_first = 99u;
    (void)rb_last_ticket(u.d, at, &hw0_first, NULL);
    assert(hw0_first == 0u);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  // Case 1b: the same with 600 KiB (>= split_min): the 4 KiB stay on HW0 (EXEC_UP2_SMALL == 1), the 600 KiB go to HW2.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536");
    UpEnv u; up_env(&u, 0u);
    ExecHandle t_small = up_tex(u.e), t_big = up_tex(u.e);
    const uint64_t S = 0x8000700000ull;
    ExecConvert j_small = {.texture = t_small, .va = S, .bytes = 4096};
    ExecConvert j_big   = {.texture = t_big,   .va = S + 0x100000ull, .bytes = 600u * 1024u};
    SimpleStream *sub = up_stream(&u); init_disp_stream(sub, u.pipe);
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j_small, 1);
    assert(execSubmit(u.e, 0, &sub->s) != 0);
    execConvertMaintUpload(u.e, &j_big, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 2u, 2000));
    usleep(50000);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(st.hw2_why[EXEC_UP2_SMALL] == 1);
    assert(st.hw2_ok == 1 && st.hw2_jobs == 1 && st.hw2_bytes == 600u * 1024u);
    uint32_t hw_first = 99u, hw_second = 99u;
    (void)rb_last_ticket(u.d, at, &hw_first, NULL);
    (void)rb_last_ticket(u.d, at + 1u, &hw_second, NULL);
    assert(hw_first == 0u && hw_second == 2u);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  // Case 2: [32 KiB MAINT @ t=10], [40 KiB MAINT @ t=12], [hw0 SUBMIT @ t=15], floor 64 KiB: both arrive before the SUBMIT and make 72 KiB: one HW2
  // ticket.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536");
    UpEnv u; up_env(&u, 0u);
    ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
    const uint64_t S = 0x8000700000ull;
    ExecConvert j1 = {.texture = t1, .va = S, .bytes = 32u * 1024u};
    ExecConvert j2 = {.texture = t2, .va = S + 0x100000ull, .bytes = 40u * 1024u};
    SimpleStream *sub = up_stream(&u); init_disp_stream(sub, u.pipe);
    const uint32_t at = up_nlog(&u);
    execGate(u.e, 1);
    execConvertMaintUpload(u.e, &j1, 1);
    execConvertMaintUpload(u.e, &j2, 1);
    assert(execSubmit(u.e, 0, &sub->s) != 0);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at + 2u, 2000));
    usleep(50000);
    ExecUpStats st; execUpStats(u.e, &st);
    assert(st.hw2_why[EXEC_UP2_SMALL] == 0);
    assert(st.hw2_ok == 2 && st.hw2_jobs == 2 && st.hw2_bytes == 72u * 1024u);
    // First ticket is the coalesced HW2 upload burst; second ticket is the HW0 SUBMIT.
    uint32_t hw_first = 99u, hw_second = 99u;
    (void)rb_last_ticket(u.d, at, &hw_first, NULL);
    (void)rb_last_ticket(u.d, at + 1u, &hw_second, NULL);
    assert(hw_first == 2u && hw_second == 0u);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  printf("PASS test_hw2_burst_stops_at_submit\n");
}

static void test_ds_early_hw2_and_uav_clear_hw1(void) {
  // 1. execConvertMaintEarlyRo on HW2 stays out of MAINT.sync (frame N's HW0 submit does not wait on T_hw2) and stamps last_upload_hw2_ev on the
  // texture and its root; execPromoteDsEarlyHw2 puts T_hw2 into MAINT.sync.ev[2] for later submits.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
    UpEnv u; up_env(&u, 0u);
    ExecHandle base = up_tex(u.e);
    ExecHandle view = up_tex(u.e);
    execObject(view)->view = 1;
    execObject(view)->parent = base;
    const uint64_t S = 0x8000700000ull;
    ExecConvert j = {.texture = view, .va = S, .bytes = 16384};
    const uint32_t at0 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &j, 1);
    assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2 = rb_last_ticket(u.d, at0, &hw, w);
    assert(hw == 2u && t_hw2 > 0ull);
    // Both view and root must have last_upload_hw2_ev stamped with t_hw2.
    assert(atomic_load_explicit(&execObject(view)->last_upload_hw2_ev, memory_order_acquire) == t_hw2);
    assert(atomic_load_explicit(&execObject(base)->last_upload_hw2_ev, memory_order_acquire) == t_hw2);
    // Frame N's HW0 submit before execPromoteDsEarlyHw2 must not wait on HW2:t_hw2.
    SimpleStream sub0;
    init_disp_stream(&sub0, u.pipe);
    const uint32_t at1 = up_nlog(&u);
    execSubmit(u.e, 0, &sub0.s);
    assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
    uint32_t hw_s0 = 99u; uint64_t w_s0[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at1, &hw_s0, w_s0);
    assert(hw_s0 == 0u && w_s0[2] < t_hw2);
    // Now promoted, when the guest can see it (t_hw2 still in flight): the next HW0 submit must wait on t_hw2.
    execPromoteDsEarlyHw2(u.e, 1);
    SimpleStream sub1;
    init_disp_stream(&sub1, u.pipe);
    const uint32_t at2 = up_nlog(&u);
    execSubmit(u.e, 0, &sub1.s);
    assert(wait_log_count_timeout(u.d, at2 + 1u, 2000));
    uint32_t hw_s1 = 99u; uint64_t w_s1[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at2, &hw_s1, w_s1);
    assert(hw_s1 == 0u && w_s1[2] >= t_hw2);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  // 2. A clear of a UAV texture (no depth, no MSAA, MTLTextureUsageShaderWrite) stays on HW1 (execStreamNeedsPrimaryHw == 0); clears of targets
  // without ShaderWrite, of depth/stencil (format 252/260 or plane != 0) and of MSAA textures force HW0.
  {
    MockDev d;
    Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
    ExecHandle uav_tex = make_tex(e);
    execObject(uav_tex)->format = 70u; // RGBA8Unorm
    execObject(uav_tex)->usage = 1u | 2u; // ShaderRead | ShaderWrite
    execObject(uav_tex)->samples = 1u;

    ExecHandle rt_only = make_tex(e);
    execObject(rt_only)->format = 70u;
    execObject(rt_only)->usage = 1u | 4u; // ShaderRead | RenderTarget (no ShaderWrite)
    execObject(rt_only)->samples = 1u;

    ExecHandle ds_tex = make_tex(e);
    execObject(ds_tex)->format = 260u; // Depth32Float_Stencil8
    execObject(ds_tex)->usage = 1u | 2u | 4u;
    execObject(ds_tex)->samples = 1u;

    ExecHandle msaa_tex = make_tex(e);
    execObject(msaa_tex)->format = 70u;
    execObject(msaa_tex)->usage = 1u | 2u;
    execObject(msaa_tex)->samples = 4u;

    ExecOp clr_op = {EXEC_OP_CLEAR, 0};
    int need_all = 0;
    ExecClear c_uav  = {.texture = uav_tex,  .level = 0, .slice = 0, .plane = 0};
    ExecClear c_rt   = {.texture = rt_only,  .level = 0, .slice = 0, .plane = 0};
    ExecClear c_ds   = {.texture = ds_tex,   .level = 0, .slice = 0, .plane = 0};
    ExecClear c_pl   = {.texture = uav_tex,  .level = 0, .slice = 0, .plane = 1};
    ExecClear c_msaa = {.texture = msaa_tex, .level = 0, .slice = 0, .plane = 0};

    ExecStream s_uav  = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &c_uav};
    ExecStream s_rt   = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &c_rt};
    ExecStream s_ds   = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &c_ds};
    ExecStream s_pl   = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &c_pl};
    ExecStream s_msaa = {.version = EXEC_VERSION, .nops = 1, .nclears = 1, .ops = &clr_op, .clears = &c_msaa};

    assert(execStreamNeedsPrimaryHw(&s_uav, &need_all) == 0 && need_all == 0);
    assert(execStreamNeedsPrimaryHw(&s_rt, &need_all) == 1 && need_all == 0);
    assert(execStreamNeedsPrimaryHw(&s_ds, &need_all) == 1 && need_all == 0);
    assert(execStreamNeedsPrimaryHw(&s_pl, &need_all) == 1 && need_all == 0);
    assert(execStreamNeedsPrimaryHw(&s_msaa, &need_all) == 1 && need_all == 0);

    // End-to-end routing: UAV texture clear on async compute queue (q=1, hw_class=1) runs on HW1.
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream prime;
    init_disp_stream(&prime, pipe);
    assert(execSubmit(e, 0, &prime.s) != 0);
    execDrain(e);
    assert(execSubmit(e, 1, &s_uav) != 0);
    execDrain(e);
    pthread_mutex_lock(&d.mu);
    uint32_t uav_clear_hw = d.log[1].hw;
    pthread_mutex_unlock(&d.mu);
    assert(uav_clear_hw == 1u);
    execDestroy(e);
  }

  printf("PASS test_ds_early_hw2_and_uav_clear_hw1\n");
}

// (1) Lazy destinations are materialized ahead on HW2 and joined in up_group_run, with was_demat; (2) XNATIVE_UP_VIS_SCOPE (default 1): what uploads
// of row_pub / ever_written / uav_rt textures wait for on HW0 and HW2, with rb_open_shd for the open batch (faults: EXEC_UP_NEG_VIS,
// EXEC_UP_NEG_MAP_VIS_SHD); (3) XNATIVE_UP_ISO=3: HW0 is split only when an HW1/HW2 SUBMIT is queued, and iso_tickets never counts on HW2; (4)
// XNATIVE_UP_HW2_SPLIT_MIN_BYTES (default 512 KiB): uploads of 64 to 256 KiB do not break up an open HW0 batch, those of 512 KiB and more go to HW2,
// and with no batch open the 64 KiB floor holds.
static void test_wave_w1(void) {
  // (1) HW2 lazy materialization + coalesced lazy follow-up + was_demat preserved
  {
    g_mock_mat_lazy = 1;
    // 1a: two consecutive lazy streaming uploads materialize and coalesce onto HW2.
    {
      EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
             p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "4096");
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
      execObject(t1)->lazy = 1; execObject(t1)->object = NULL;
      execObject(t2)->lazy = 1; execObject(t2)->object = NULL;
      ExecConvert j1 = {.texture = t1, .va = 0x8000700000ull, .bytes = 8192};
      ExecConvert j2 = {.texture = t2, .va = 0x8000720000ull, .bytes = 4096};
      const uint32_t at = up_nlog(&u);
      execGate(u.e, 1);
      execConvertMaintUpload(u.e, &j1, 1);
      execConvertMaintUpload(u.e, &j2, 1);
      execGate(u.e, 0);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      assert(up_nlog(&u) == at + 1u);   // both materialized and coalesced into 1 HW2 ticket.
      uint32_t hw = 0; uint64_t w[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(u.d, at, &hw, w);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 2u && w[1] == 0u);
      assert(st.hw2_ok == 2u && st.hw2_why[EXEC_UP2_LAZY] == 0u && st.iso_tickets == 0u);
      assert(!execObject(t1)->lazy && execObject(t1)->object != NULL);
      assert(!execObject(t2)->lazy && execObject(t2)->object != NULL);
      assert(atomic_load(&u.d->mat_lazy_calls) >= 2u);
      up_done(&u);
      env_unpin(p2); env_unpin(p1);
    }
    // 1c: was_demat texture must not be pre-materialized (preserves UP_SUB_DEMAT -> HW0)
    {
      EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
             p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "4096");
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e);
      execObject(t1)->lazy = 1; execObject(t1)->was_demat = 1; execObject(t1)->object = NULL;
      uint32_t hw = 0; uint64_t w[EXEC_HW_QUEUES] = {0};
      (void)up_put(&u, t1, 0x8000700000ull, &hw, w);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 0u && st.hw2_ok == 0u && st.other_demat == 1u && execObject(t1)->was_demat == 1u);
      up_done(&u);
      env_unpin(p2); env_unpin(p1);
    }
    g_mock_mat_lazy = 0;
  }

  // (2) XNATIVE_UP_VIS_SCOPE=1 (default): row_pub / ever_written / uav_rt scoped via off-tgt tk_shd on HW0 & HW2
  {
    EnvPin p1 = env_pin("XNATIVE_UP_VIS_SCOPE", "1"),
           p2 = env_pin("XNATIVE_UP_ROWPUB", "0");
    // 2a: an HW2 upload of a texture that bindless shaders can see waits on in-flight HW0 and HW1 shader tickets (tk_shd)
    {
      EnvPin h2 = env_pin("XNATIVE_UP_HW2", "1"), hm = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "4096");
      UpEnv u; up_env(&u, 0);
      // A shader ticket in flight on HW0 too (u.t_hw1 is one on HW1).
      SimpleStream s0; init_disp_stream(&s0, u.pipe);
      const uint32_t at0 = up_nlog(&u);
      assert(execSubmit(u.e, 0, &s0.s) != 0);
      assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
      uint32_t hw0_c = 0; const uint64_t t_hw0_shd = rb_last_ticket(u.d, at0, &hw0_c, NULL);
      assert(hw0_c == 0u && t_hw0_shd > 1u);

      for (int kind = 0; kind < 3; kind++) {
        ExecHandle tex = up_tex(u.e);
        if (kind == 0) execMarkRowPublished(u.e, tex);
        else if (kind == 1) execObject(tex)->ever_written = 1;
        else execObject(tex)->usage |= 2u;
        uint32_t hw = 0; uint64_t w[EXEC_HW_QUEUES] = {0};
        (void)up_put(&u, tex, 0x8000700000ull + (uint64_t)kind * 0x10000ull, &hw, w);
        assert(hw == 2u && w[0] >= t_hw0_shd && w[1] >= u.t_hw1);
      }
      ExecUpStats st; execUpStats(u.e, &st);
      assert(st.scoped == 3u && st.vis_scoped == 3u && st.fallback_vis == 0u && st.hw2_ok == 3u);
      up_done(&u);
      env_unpin(hm); env_unpin(h2);
    }
    // 2b: Open HW0 shader batch (rb_open_shd=1): vis_need upload sets open_dep=1 and stays FIFO in HW0 batch.
    {
      EnvPin h2 = env_pin("XNATIVE_UP_HW2", "1"), hm = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
      UpEnv u; up_env(&u, 0);
      ExecHandle tex = up_tex(u.e);
      execObject(tex)->ever_written = 1;
      SimpleStream s0; init_disp_stream(&s0, u.pipe);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 65536};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      assert(execSubmit(u.e, 0, &s0.s) != 0);
      execConvertMaintUpload(u.e, &j, 1);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      // s0 waits on nothing (w[1]=0) and the upload needs w[1]=t_hw1, so batch_needs_flush_for flushes s0; the upload is judged again and stays on
      // HW0 (hw2_fb_open == 1).
      ExecUpStats st; execUpStats(u.e, &st);
      assert(st.scoped == 1u && st.vis_scoped == 1u && st.hw2_fb_open == 1u && st.hw2_ok == 0u);
      up_done(&u);
      env_unpin(hm); env_unpin(h2);
    }
    // 2c: Negative controls: EXEC_UP_NEG_MAP_VIS_SHD and EXEC_UP_NEG_VIS drop the HW1 shader wait.
    {
      EnvPin h2 = env_pin("XNATIVE_UP_HW2", "0");
      UpEnv u1; up_env(&u1, EXEC_UP_NEG_MAP_VIS_SHD);
      ExecHandle t1 = up_tex(u1.e); execObject(t1)->ever_written = 1;
      uint32_t hw1 = 0; uint64_t w1[EXEC_HW_QUEUES] = {0};
      (void)up_put(&u1, t1, 0x8000700000ull, &hw1, w1);
      assert(w1[1] < u1.t_hw1); // negative control proved vis_scope enforces tk_shd wait.
      up_done(&u1);

      UpEnv u2; up_env(&u2, EXEC_UP_NEG_VIS);
      ExecHandle t2 = up_tex(u2.e); execObject(t2)->usage |= 2u;
      uint32_t hw2 = 0; uint64_t w2[EXEC_HW_QUEUES] = {0};
      (void)up_put(&u2, t2, 0x8000700000ull, &hw2, w2);
      assert(w2[1] < u2.t_hw1); // negative control proved EXEC_UP_NEG_VIS still works.
      up_done(&u2);
      env_unpin(h2);
    }
    env_unpin(p2); env_unpin(p1);
  }

  // (3) XNATIVE_UP_ISO=3 (default): no HW0 isolation when no HW1/HW2 SUBMIT is queued; isolates when one is queued.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "0"),
           p2 = env_pin("XNATIVE_UP_ISO", "3");
    // 3a: No HW1 submit queued during a+U+b -> a+U+b share 1 HW0 ticket, iso_skip_no_waiter == 1, iso_tickets == 0.
    UpIso o; up_iso_run_ex(0, 1u, &o);
    assert(o.ntickets == 2u && o.hw[0] == 0u && o.hw[1] == 1u && o.w[0][1] == 0u);
    assert(o.st.scoped == 1u && o.st.iso_tickets == 0u && o.st.isolated == 0u && o.st.iso_skip_no_waiter == 1u);

    // 3b: HW1 submit c is queued alongside a+U+b -> U isolates so c waits on a+U, not b.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle tex = up_tex(u.e);
      SimpleStream *a = up_stream(&u), *b = up_stream(&u), *c = up_stream(&u);
      init_disp_stream(a, u.pipe); init_disp_stream(b, u.pipe); init_disp_stream(c, u.pipe);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      assert(execSubmit(u.e, 0, &a->s) != 0);
      execConvertMaintUpload(u.e, &j, 1);
      assert(execSubmit(u.e, 0, &b->s) != 0);
      assert(execSubmit(u.e, 1, &c->s) != 0);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 3u, 2000));
      uint32_t h0, h1, h2; uint64_t w0[EXEC_HW_QUEUES], w1[EXEC_HW_QUEUES], w2[EXEC_HW_QUEUES];
      const uint64_t t0 = rb_last_ticket(u.d, at, &h0, w0);
      const uint64_t t1 = rb_last_ticket(u.d, at + 1u, &h1, w1);
      (void)rb_last_ticket(u.d, at + 2u, &h2, w2);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(h0 == 0u && h1 == 0u && h2 == 1u && w2[0] >= t0 && w2[0] < t1);
      assert(st.iso_tickets == 1u && st.isolated == 1u && st.iso_skip_no_waiter == 0u);
      up_done(&u);
    }
    env_unpin(p2); env_unpin(p1);
  }

  // (4) XNATIVE_UP_HW2_SPLIT_MIN_BYTES (512 KiB default): avoid HW0->HW2->HW0 ping-pong on open HW0 SUBMIT batches
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536"), p3 = env_pin("XNATIVE_UP_HW2_SPLIT_MIN_BYTES", "524288"),
           p4 = env_pin("XNATIVE_UP_ISO", "3");
    // 4a: Open HW0 SUBMIT batch + 128 KiB upload + HW0 SUBMIT -> stays in 1 HW0 ticket (no ping-pong).
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle tex = up_tex(u.e);
      SimpleStream *a = up_stream(&u), *b = up_stream(&u);
      init_disp_stream(a, u.pipe); init_disp_stream(b, u.pipe);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 131072};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      assert(execSubmit(u.e, 0, &a->s) != 0);
      execConvertMaintUpload(u.e, &j, 1);
      assert(execSubmit(u.e, 0, &b->s) != 0);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      assert(up_nlog(&u) == at + 1u);
      uint32_t hw = 0; (void)rb_last_ticket(u.d, at, &hw, NULL);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 0u && st.hw2_ok == 0u && st.hw2_why[EXEC_UP2_SMALL] == 1u);
      up_done(&u);
    }
    // 4b: Open HW0 SUBMIT batch + 512 KiB upload -> DOES split onto HW2.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle tex = up_tex(u.e);
      SimpleStream *a = up_stream(&u);
      init_disp_stream(a, u.pipe);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 524288};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      assert(execSubmit(u.e, 0, &a->s) != 0);
      execConvertMaintUpload(u.e, &j, 1);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 2u, 2000));
      uint32_t h0 = 0, h1 = 0;
      (void)rb_last_ticket(u.d, at, &h0, NULL);
      (void)rb_last_ticket(u.d, at + 1u, &h1, NULL);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(h0 == 0u && h1 == 2u && st.hw2_ok == 1u);
      up_done(&u);
    }
    // 4c: Closed batch + 64 KiB upload -> still routes straight to HW2 (uses 64 KiB floor).
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle tex = up_tex(u.e);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 65536};
      const uint32_t at = up_nlog(&u);
      execConvertMaintUpload(u.e, &j, 1);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      uint32_t hw = 0; (void)rb_last_ticket(u.d, at, &hw, NULL);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 2u && st.hw2_ok == 1u);
      up_done(&u);
    }
    env_unpin(p4); env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  printf("PASS test_wave_w1\n");
}

// Keeping HW0 busy and its tickets few: (A) the early flush of a TicketBatch when at most one HW0 ticket is out (hw0_out <= 1): by ops, time or
// draws; off with env=0; a CONVERT is never split from its SUBMIT; (B) up_next_is_locked joins MAINT uploads across a WAIT_LABEL held on another
// queue, but never past a SUBMIT that is not held; (C) up_scoped_req_ex by vis_mask (UP_VIS_READ / UP_VIS_UAV / UP_VIS_RT): RT alone skips HW1, UAV
// alone skips HW1 shaders that write only buffers (tk_texw==0); shaders that write images (tk_texw==1), copies on HW1 (last_used_ticket) and bindless
// readers (UP_VIS_READ) are waited on; (D) wait_label_sync_locked leaves out HW2 tickets of nothing but uploads and keeps HW2 memory writers
// (EXEC_COPY_MEMORY) and HW1 shader writers; (E) with memHasPendingPromote a stream must run on HW0.
static void w13d_sleep_ops_hook(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  (void)ticket; (void)q; (void)sub; (void)from; (void)to;
  uint32_t us = *(const uint32_t *)ctx;
  if (us) usleep(us);
}
static void test_bubble_and_overlap(void) {
  // (A1) The decision to flush early (hw0_out <= 1), before and after an item
  {
    // hw0_out == 0 preserves existing thresholds
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 63u, 15u, 0ull, 0u) == 0);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 64u, 0u, 0ull, 0u) == 1);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 1u, 16u, 0ull, 0u) == 1);
    // hw0_out == 1 preserves small-stream coalescing (<256 ops, <64 draws, <0.8 ms) and flushes at runway bounds
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 80u, 0u, 100000ull, 1u) == 0);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 255u, 63u, 799999ull, 1u) == 0);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 256u, 0u, 0ull, 1u) == 1);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 1u, 64u, 0ull, 1u) == 1);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 10u, 0u, 800000ull, 1u) == 1);
    // hw0_out >= 2 never flushes early
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 0, 1024u, 200u, 5000000ull, 2u) == 0);
    // Negative gates: nsubs==0 (CONVERT+SUBMIT), hw1, up_maint, rec_on all block
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 0u, 0, 0, 512u, 100u, 2000000ull, 1u) == 0);
    assert(xnBatchIdleShouldPreFlushRunway(1, 1u, 1u, 0, 0, 512u, 100u, 2000000ull, 1u) == 0);
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 1, 0, 512u, 100u, 2000000ull, 1u) == 0);
    // Post-SUBMIT runway predicate
    assert(xnBatchIdleShouldPreFlushRunway(1, 0u, 1u, 0, 1, 512u, 100u, 2000000ull, 1u) == 0);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 1, 255u, 255u, 63u, 799999ull, 1u) == 0);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 1, 256u, 256u, 0u, 0ull, 1u) == 1);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 1, 10u, 10u, 64u, 0ull, 1u) == 1);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 1, 10u, 10u, 0u, 800000ull, 1u) == 1);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 0, 512u, 512u, 100u, 2000000ull, 1u) == 0);
    assert(xnBatchIdleShouldPostFlushRunway(1, 0u, 1u, 0, 0, 1, 512u, 512u, 100u, 2000000ull, 2u) == 0);
  }
  // (A2) In exec.c: hw0_out==1 splits submits of 2x260 ops and slow ones of 1.2 ms, hw0_out==2 joins them, and a CONVERT is never split from the
  // 260-op SUBMIT that uses it.
  {
    g_mock_hw_out_on = 1;
    // (a) hw0_out == 1 with 2x260-op submits -> 2 tickets
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 1u);
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[260];
      for (uint32_t k = 0; k < 260u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 260u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      ExecStream s2 = s1;
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1) != 0);
      assert(execSubmit(e, 0, &s2) != 0);
      execBatchEnd(e);
      execDrain(e);
      uint64_t pre = 0, post = 0;
      uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
      pthread_mutex_lock(&d->mu);
      assert(d->total_commits == 2ull && tot >= 1ull && (pre + post) >= 1ull);
      assert(d->log[0].hw == 0u && d->log[1].hw == 0u && d->log[1].wait_ev[1] == 0ull && d->log[1].wait_ev[2] == 0ull);
      pthread_mutex_unlock(&d->mu);
      execDestroy(e); free(d);
    }
    // (b) hw0_out == 1 with 2x10-op submits taking 1.2ms CPU encode -> time-based runway flush commits 2 tickets.
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 1u);
      uint32_t sleep_us = 1200u;
      pthread_mutex_lock(&d->mu); d->on_ops_hook = w13d_sleep_ops_hook; d->on_ops_ctx = &sleep_us; pthread_mutex_unlock(&d->mu);
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[10];
      for (uint32_t k = 0; k < 10u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 10u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      ExecStream s2 = s1;
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1) != 0);
      assert(execSubmit(e, 0, &s2) != 0);
      execBatchEnd(e);
      execDrain(e);
      uint64_t pre = 0, post = 0;
      uint64_t tot = execBatchIdleFlushStats(e, &pre, &post);
      pthread_mutex_lock(&d->mu);
      assert(d->total_commits == 2ull && tot >= 1ull);
      pthread_mutex_unlock(&d->mu);
      execDestroy(e); free(d);
    }
    // (c) hw0_out == 2 with 2x260-op submits -> coalesces into 1 ticket (well-fed GPU)
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 2u);
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[260];
      for (uint32_t k = 0; k < 260u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 260u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      ExecStream s2 = s1;
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1) != 0);
      assert(execSubmit(e, 0, &s2) != 0);
      execBatchEnd(e);
      execDrain(e);
      assert(execBatchIdleFlushStats(e, NULL, NULL) == 0ull);
      pthread_mutex_lock(&d->mu); assert(d->total_commits == 1ull); pthread_mutex_unlock(&d->mu);
      execDestroy(e); free(d);
    }
    // (d) Negative control: CONVERT + 260-op SUBMIT with hw0_out == 1 -> never splits CONVERT from SUBMIT.
    {
      EnvPin ph2 = env_pin("XNATIVE_UP_HW2", "0");
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 1u);
      ExecHandle tex = make_tex(e);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[260];
      for (uint32_t k = 0; k < 260u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 260u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      execBatchBegin(e);
      execConvert(e, &j, 1);
      assert(execSubmit(e, 0, &s1) != 0);
      execBatchEnd(e);
      execDrain(e);
      pthread_mutex_lock(&d->mu); assert(d->total_commits == 1ull); pthread_mutex_unlock(&d->mu);
      assert(execBatchIdleFlushStats(e, NULL, NULL) == 0ull);
      execDestroy(e); free(d);
      env_unpin(ph2);
    }
    g_mock_hw_out_on = 0;
  }

  // (B) up_next_is_locked joins MAINT uploads across a WAIT_LABEL held on another queue, but not across a SUBMIT on q0 that is not held.
  {
    EnvPin p1 = env_pin("XNATIVE_UPLOAD_BATCH", "1"),
           p2 = env_pin("XNATIVE_UP_HW2", "1"), p3 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
    // B1: a held WAIT_LABEL on q1 that arrived first, then 3 MAINT uploads -> 1 jobs_multi call and 1 HW2 ticket.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e), t3 = up_tex(u.e);
      ExecConvert j1 = {.texture = t1, .va = 0x8000700000ull, .bytes = 4096};
      ExecConvert j2 = {.texture = t2, .va = 0x8000710000ull, .bytes = 4096};
      ExecConvert j3 = {.texture = t3, .va = 0x8000720000ull, .bytes = 4096};
      const uint32_t at = up_nlog(&u);
      execGate(u.e, 1);
      // Unmet WAIT_LABEL on q1 arrives before the 3 MAINT uploads.
      execWaitLabel(u.e, 1, 0x8000050000ull, 8, 99999ull);
      execConvertMaintUpload(u.e, &j1, 1);
      execConvertMaintUpload(u.e, &j2, 1);
      execConvertMaintUpload(u.e, &j3, 1);
      execGate(u.e, 0);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      assert(up_nlog(&u) == at + 1u);
      ExecUpBatchStats ub; execUpBatchStats(u.e, &ub);
      assert(ub.calls_in == 3u && ub.calls_out == 1u && ub.items_merged == 2u);
      uint32_t hw = 99u; (void)rb_last_ticket(u.d, at, &hw, NULL);
      assert(hw == 2u);
      // Satisfy the WAIT_LABEL so that execDrain returns (an atomic store, because the exec thread's look() reads this word at the same time).
      __atomic_store_n((uint64_t *)(void *)(g_mem.page_buf + (0x8000050000ull % MEM_PAGE)), 99999ull, __ATOMIC_RELEASE);
      execPoke(u.e);
      up_done(&u);
    }
    // B2: a SUBMIT on q0 between U1 and U2, not held: U2 must not go ahead of it.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
      ExecConvert j1 = {.texture = t1, .va = 0x8000700000ull, .bytes = 4096};
      ExecConvert j2 = {.texture = t2, .va = 0x8000710000ull, .bytes = 4096};
      SimpleStream *sub = up_stream(&u);
      init_disp_stream(sub, u.pipe);
      const uint32_t at = up_nlog(&u);
      execGate(u.e, 1);
      execConvertMaintUpload(u.e, &j1, 1);
      assert(execSubmit(u.e, 0, &sub->s) != 0);
      execConvertMaintUpload(u.e, &j2, 1);
      execGate(u.e, 0);
      assert(wait_log_count_timeout(u.d, at + 3u, 2000));
      uint32_t h0 = 99u, h1 = 99u, h2 = 99u;
      (void)rb_last_ticket(u.d, at, &h0, NULL);
      (void)rb_last_ticket(u.d, at + 1u, &h1, NULL);
      (void)rb_last_ticket(u.d, at + 2u, &h2, NULL);
      assert(h0 == 2u && h1 == 0u && h2 == 2u); // U1 -> SUBMIT(hw0) -> U2
      ExecUpBatchStats ub; execUpBatchStats(u.e, &ub);
      assert(ub.calls_in == 2u && ub.calls_out == 2u && ub.items_merged == 0u);
      up_done(&u);
    }
    env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // (C) up_scoped_req_ex exact 3-class vis_mask (UP_VIS_READ / UP_VIS_UAV / UP_VIS_RT)
  {
    EnvPin p1 = env_pin("XNATIVE_UP_VIS_SCOPE", "1"),
           p2 = env_pin("XNATIVE_UP_HW2", "1"), p3 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0"), p5 = env_pin("XNATIVE_UP_ROWPUB", "1");
    // C1: an RT-only texture (usage==4u) skips even an HW1 compute shader that writes images, still waits on HW0, and still waits on a copy on HW1
    // (last_used_ticket).
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle p_img = make_compute_pipe(u.e);
      execObject(p_img)->stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG;
      SimpleStream s0, s1;
      init_disp_stream(&s0, p_img);
      init_disp_stream(&s1, p_img);
      const uint32_t at0 = up_nlog(&u);
      assert(execSubmit(u.e, 0, &s0.s) != 0);
      assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
      uint32_t h0 = 99u; const uint64_t t_hw0 = rb_last_ticket(u.d, at0, &h0, NULL);
      assert(h0 == 0u && t_hw0 > 1u);
      const uint32_t at1 = up_nlog(&u);
      assert(execSubmit(u.e, 1, &s1.s) != 0);
      assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
      uint32_t h1 = 99u; const uint64_t t_hw1_img = rb_last_ticket(u.d, at1, &h1, NULL);
      assert(h1 == 1u && t_hw1_img > t_hw0);

      ExecHandle rt_tex = up_tex(u.e);
      execObject(rt_tex)->usage = 4u; // RT-only (no UAV 2u, not ever_written, no row_pub)
      uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
      (void)up_put(&u, rt_tex, 0x8000700000ull, &hw, w);
      assert(hw == 2u && w[0] >= t_hw0 && w[1] == 0ull); // RT-only skips HW1.

      // Negative control: explicit HW1 usage (last_used_ticket == t_hw1_img) must still wait on HW1.
      ExecHandle rt_used = up_tex(u.e);
      execObject(rt_used)->usage = 4u;
      atomic_store_explicit(&execObject(rt_used)->last_used_ticket, t_hw1_img, memory_order_release);
      (void)up_put(&u, rt_used, 0x8000710000ull, &hw, w);
      assert(hw == 2u && w[0] >= t_hw0 && w[1] >= t_hw1_img);
      up_done(&u);
    }
    // C2: a UAV texture (usage==2u / ever_written==1) skips an HW1 shader that writes only buffers (tk_texw==0); (i) one that writes images
    // (tk_texw==1) is waited on (WAW), and (ii) for a revive upload with row_pub also the one that writes only buffers (WAR).
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual */);
      ExecHandle p_buf = make_compute_pipe(e);
      execObject(p_buf)->stage_stores = XN_STAGE_STORES_KNOWN; // buffer-only -> tk_texw == 0.
      ExecHandle p_img = make_compute_pipe(e);
      execObject(p_img)->stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_IMG; // image store -> tk_texw == 1.
      SimpleStream s0, s_buf, s_img;
      init_disp_stream(&s0, p_buf);
      init_disp_stream(&s_buf, p_buf);
      init_disp_stream(&s_img, p_img);
      // Warm up ticket 1 so e->committed > 0
      assert(execSubmit(e, 0, &s0.s) != 0);
      assert(wait_log_count_timeout(d, 1u, 2000));
      execTicketEnded(e, 1, 0, NULL, 0, 0);
      execDrain(e);
      // Ticket 2: an HW1 compute shader that writes only buffers, in flight (tk_shd=1, tk_texw=0)
      assert(execSubmit(e, 1, &s_buf.s) != 0);
      assert(wait_log_count_timeout(d, 2u, 2000));
      uint32_t h_buf = 99u; const uint64_t t_hw1_buf = rb_last_ticket(d, 1u, &h_buf, NULL);
      assert(h_buf == 1u && t_hw1_buf == 2u);

      // (a) UAV upload (ever_written=1, usage=2u) with CPU-authored row_pub_contract -> skips tk_texw==0 HW1.
      ExecHandle uav_tex = up_tex(e);
      execObject(uav_tex)->usage = 2u;
      execObject(uav_tex)->ever_written = 1;
      execMarkRowPublished(e, uav_tex);
      ExecConvert j_uav = {.texture = uav_tex, .va = 0x8000700000ull, .bytes = 4096};
      execConvertMaintUpload(e, &j_uav, 1);
      assert(wait_log_count_timeout(d, 3u, 2000));
      uint32_t h_up = 99u; uint64_t w_up[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(d, 2u, &h_up, w_up);
      assert(h_up == 2u && w_up[1] == 0ull); // buffer-only HW1 skipped.

      // (b) Negative control (WAR): revive upload (no row_pub_contract) on published texture must wait on t_hw1_buf.
      ExecHandle srv_tex = up_tex(e);
      execMarkRowPublished(e, srv_tex);
      ExecConvert j_rev = {.texture = srv_tex, .va = 0x8000710000ull, .bytes = 4096};
      execConvertMaintRevive(e, &j_rev, 1);
      assert(wait_log_count_timeout(d, 4u, 2000));
      uint32_t h_rev = 99u; uint64_t w_rev[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(d, 3u, &h_rev, w_rev);
      assert(h_rev == 2u && w_rev[1] >= t_hw1_buf); // WAR strictly enforced.

      // (c) Negative control (WAW): image-writing HW1 compute shader (tk_texw==1) must be waited on by UAV upload.
      assert(execSubmit(e, 1, &s_img.s) != 0);
      assert(wait_log_count_timeout(d, 5u, 2000));
      uint32_t h_img = 99u; const uint64_t t_hw1_img = rb_last_ticket(d, 4u, &h_img, NULL);
      assert(h_img == 1u && t_hw1_img > t_hw1_buf);
      ExecConvert j_uav2 = {.texture = uav_tex, .va = 0x8000720000ull, .bytes = 4096};
      execConvertMaintUpload(e, &j_uav2, 1);
      assert(wait_log_count_timeout(d, 6u, 2000));
      uint32_t h_up2 = 99u; uint64_t w_up2[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(d, 5u, &h_up2, w_up2);
      assert(h_up2 == 2u && w_up2[1] >= t_hw1_img); // WAW strictly enforced.

      for (uint64_t t = 2; t <= 6; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
      execDrain(e);
      execDestroy(e); free(d);
    }
    env_unpin(p5); env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // (D) wait_label_sync_locked leaves out HW2 tickets of nothing but uploads and keeps HW2 memory writers (EXEC_COPY_MEMORY) and HW1 shader writers.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "0");
    // D1: a ds_early HW2 upload in flight -> a WAIT_LABEL on q0 that the CPU has satisfied skips HW2.
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual */);
      ExecHandle pipe = make_compute_pipe(e);
      SimpleStream s0, s_cons;
      init_disp_stream(&s0, pipe);
      init_disp_stream(&s_cons, pipe);
      assert(execSubmit(e, 0, &s0.s) != 0);
      assert(wait_log_count_timeout(d, 1u, 2000));
      execTicketEnded(e, 1, 0, NULL, 0, 0);
      execDrain(e);
      // Ticket 2: ds_early pure upload on HW2 (not in MAINT.sync, tk_shd=0, tk_rw_n=0, to_title=0)
      ExecHandle tex = up_tex(e);
      ExecConvert j = {.texture = tex, .va = 0x8000700000ull, .bytes = 4096};
      execConvertMaintEarlyRo(e, &j, 1);
      assert(wait_log_count_timeout(d, 2u, 2000));
      uint32_t h2 = 99u; const uint64_t t_hw2_up = rb_last_ticket(d, 1u, &h2, NULL);
      assert(h2 == 2u && t_hw2_up == 2u);
      // Pre-populate guest label memory with 42 -> WAIT_LABEL met immediately via label_fallback.
      const uint64_t lva = 0x8000060000ull, lval = 42ull;
      memcpy(g_mem.page_buf + (lva % MEM_PAGE), &lval, 8u);
      execWaitLabel(e, 0, lva, 8, 42ull);
      assert(execSubmit(e, 0, &s_cons.s) != 0);
      assert(wait_log_count_timeout(d, 3u, 2000));
      uint32_t hc = 99u; uint64_t wc[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(d, 2u, &hc, wc);
      assert(hc == 0u && wc[2] == 0ull); // Pure HW2 upload not waited on by label_fallback.
      for (uint64_t t = 2; t <= 3; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
      execDrain(e);
      execDestroy(e); free(d);
    }
    // D2: an HW2 memory writer (EXEC_COPY_MEMORY) and an HW1 shader writer must still be waited on by label_fallback.
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 1 /* manual */);
      ExecHandle pipe = make_compute_pipe(e);
      SimpleStream s0, s1, s2, s_cons;
      init_disp_stream(&s0, pipe);
      init_disp_stream(&s1, pipe);
      init_copy_stream(&s2, 0, 0, EXEC_COPY_MEMORY);
      s2.copy.from_va = 0x8000070000ull; s2.copy.to_va = 0x8000060000ull; s2.copy.bytes = 64u;
      init_disp_stream(&s_cons, pipe);
      assert(execSubmit(e, 0, &s0.s) != 0);
      assert(wait_log_count_timeout(d, 1u, 2000));
      execTicketEnded(e, 1, 0, NULL, 0, 0);
      execDrain(e);
      assert(execSubmit(e, 1, &s1.s) != 0); // ticket 2 on HW1 (tk_shd=1)
      assert(execSubmit(e, 2, &s2.s) != 0); // ticket 3 on HW2 (tk_rw_n=1)
      assert(wait_log_count_timeout(d, 3u, 2000));
      uint32_t h1 = 99u, h2 = 99u;
      const uint64_t t_hw1 = rb_last_ticket(d, 1u, &h1, NULL);
      const uint64_t t_hw2 = rb_last_ticket(d, 2u, &h2, NULL);
      assert(h1 == 1u && h2 == 2u);
      const uint64_t lva = 0x8000060000ull, lval = 42ull;
      memcpy(g_mem.page_buf + (lva % MEM_PAGE), &lval, 8u);
      execWaitLabel(e, 0, lva, 8, 42ull);
      assert(execSubmit(e, 0, &s_cons.s) != 0);
      assert(wait_log_count_timeout(d, 4u, 2000));
      uint32_t hc = 99u; uint64_t wc[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(d, 3u, &hc, wc);
      assert(hc == 0u && wc[1] >= t_hw1 && wc[2] >= t_hw2); // Both real writers strictly waited.
      for (uint64_t t = 2; t <= 4; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
      execDrain(e);
      execDestroy(e); free(d);
    }
    env_unpin(p2); env_unpin(p1);
  }

  // (E) memHasPendingPromote(mem) == 1 forces compute work of q1 onto HW0; with 0 it goes to HW1 again.
  {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0, s1, s2;
    init_disp_stream(&s0, pipe);
    init_disp_stream(&s1, pipe);
    init_disp_stream(&s2, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    execDrain(e);
    atomic_store_explicit(&g_mem.pending_promote, 1, memory_order_release);
    assert(execSubmit(e, 1, &s1.s) != 0);
    execDrain(e);
    atomic_store_explicit(&g_mem.pending_promote, 0, memory_order_release);
    assert(execSubmit(e, 1, &s2.s) != 0);
    execDrain(e);
    pthread_mutex_lock(&d->mu);
    assert(d->nlog == 3u && d->log[1].hw == 0u && d->log[2].hw == 1u);
    pthread_mutex_unlock(&d->mu);
    execDestroy(e); free(d);
  }

  printf("PASS test_bubble_and_overlap\n");
}

// (A) The helpers of exec_upload.h (execVaSpansBuild, execVaSpansOverlap, execU32SortUnique, ExecHandleSet), exact in the gaps, also with more than
// 16 elements (heapsort). (B) up_scoped_req_ex: 1500 small MULTI_VA jobs on 96 different 64 KiB pages fit UP_PAGES_CAP (1024), more than 1024
// different physical pages do not; a raw writer in a gap is skipped, one that overlaps a job is waited on; a view and its parent are the same root in
// conv_vas. (C) execConvertMaintEarlyRo joins uploads when they are put, but not across an execMarkRowPublished (row_pub_seq). (D) map_run_inner
// joins several ExecMaps into one jobs ticket and keeps the HW1 waits of all of [from, to). (E) An open HW0 upload batch takes uploads of 64 to 511
// KiB; 512 KiB and more, or ds_early, go to HW2. (F) exec_batch_idle.h: a large open hw0 batch is flushed before exec sleeps in batch_depth > 0 when
// hw0_out <= 1, joined when hw0_out >= 2; and no linger for uploads when hw0 is idle.
static void test_fast_drive_upload_and_bubble(void) {
  // (A) Pure exec_upload.h helpers + gap-exactness & heapsort paths
  {
    GpuConvertJob jobs[24];
    memset(jobs, 0, sizeof jobs);
    // Unsorted, overlapping, abutting, and gapped intervals (>16 triggers heapsort).
    for (uint32_t k = 0; k < 20u; k++) {
      // 20 reversed 4 KiB abutting pieces in [0x100000, 0x114000)
      jobs[k].va = 0x100000ull + (uint64_t)(19u - k) * 4096ull;
      jobs[k].bytes = 4096u;
    }
    // Overlapping piece extending first span to 0x116000
    jobs[20].va = 0x112000ull; jobs[20].bytes = 16384u;
    // Disjoint second span across a gap [0x116000, 0x130000) -> [0x130000, 0x134000)
    jobs[21].va = 0x130000ull; jobs[21].bytes = 16384u;
    // Third span before first: [0x080000, 0x082000)
    jobs[22].va = 0x080000ull; jobs[22].bytes = 8192u;
    // Zero-length entry ignored
    jobs[23].va = 0x120000ull; jobs[23].bytes = 0u;

    ExecVaSpan spans[24];
    const uint32_t ns = execVaSpansBuild(jobs, 24u, spans);
    assert(ns == 3u);
    assert(spans[0].lo == 0x080000ull && spans[0].hi == 0x082000ull);
    assert(spans[1].lo == 0x100000ull && spans[1].hi == 0x116000ull);
    assert(spans[2].lo == 0x130000ull && spans[2].hi == 0x134000ull);
    // Positive overlaps
    assert(execVaSpansOverlap(spans, ns, 0x081fffull, 1u) == 1);
    assert(execVaSpansOverlap(spans, ns, 0x108000ull, 4096u) == 1);
    assert(execVaSpansOverlap(spans, ns, 0x115ff0ull, 64u) == 1);
    assert(execVaSpansOverlap(spans, ns, 0x130000ull, 1u) == 1);
    assert(execVaSpansOverlap(spans, ns, 0x120000ull, 0x20000ull) == 1); // spans into [0x130000, 0x134000)
    // Negative controls: gaps must not overlap.
    assert(execVaSpansOverlap(spans, ns, 0x070000ull, 0x10000ull) == 0); // ends exactly at 0x080000
    assert(execVaSpansOverlap(spans, ns, 0x082000ull, 0x7e000ull) == 0); // exact gap [0x082000, 0x100000)
    assert(execVaSpansOverlap(spans, ns, 0x116000ull, 0x1a000ull) == 0); // exact gap [0x116000, 0x130000)
    assert(execVaSpansOverlap(spans, ns, 0x134000ull, 4096u) == 0);      // past end
    assert(execVaSpansOverlap(spans, ns, 0x100000ull, 0u) == 0);

    // execU32SortUnique (>16 heapsort path)
    uint32_t vals[40];
    for (uint32_t k = 0; k < 40u; k++) vals[k] = 100u - (k % 17u);
    const uint32_t nu = execU32SortUnique(vals, 40u);
    assert(nu == 17u);
    for (uint32_t k = 0; k < nu; k++) assert(vals[k] == 84u + k);

    // ExecHandleSet
    uint32_t hbuf[512];
    const uint32_t hcap = execHandleSetCap(128u);
    assert(hcap <= 512u);
    ExecHandleSet hs;
    execHandleSetInit(&hs, hbuf, hcap);
    for (uint32_t k = 1u; k <= 128u; k++) execHandleSetAdd(&hs, k * 3u);
    assert(execHandleSetHas(&hs, 0u) == 0);
    for (uint32_t k = 1u; k <= 128u; k++) {
      assert(execHandleSetHas(&hs, k * 3u) == 1);
      assert(execHandleSetHas(&hs, k * 3u + 1u) == 0);
    }
  }

  // (B) up_scoped_req_ex: small MULTI_VA jobs on the same pages, more than 1024 pages, raw writers in gaps, a view and its parent.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536");
    // B1: 1500 jobs of 4 KiB in a row (94 different 64 KiB pages) with MEM_RB_MULTI_VA -> scoped on HW2 (no pages_cap fallback)
    {
      UpEnv u; up_env(&u, 0);
      atomic_store(&u.d->range_alias_ret, MEM_RB_MULTI_VA);
      ExecHandle tex = up_tex(u.e);
      ExecConvert *jobs = calloc(1500u, sizeof *jobs); assert(jobs);
      for (uint32_t k = 0; k < 1500u; k++) {
        jobs[k] = (ExecConvert){.texture = tex, .va = 0x8010000000ull + (uint64_t)k * 4096ull, .bytes = 4096u};
      }
      const uint32_t at = up_nlog(&u);
      execConvertMaintUpload(u.e, jobs, 1500u);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      uint32_t hw = 99u; (void)rb_last_ticket(u.d, at, &hw, NULL);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 2u && st.scoped == 1u && st.fallback_alias == 0u && st.alias_pages_cap == 0u && st.hw2_ok == 1u);
      free(jobs);
      up_done(&u);
    }
    // B2: 1030 different 64 KiB pages with MEM_RB_MULTI_VA -> must hit UP_SUB_ALIAS_PAGES_CAP.
    {
      UpEnv u; up_env(&u, 0);
      atomic_store(&u.d->range_alias_ret, MEM_RB_MULTI_VA);
      ExecHandle tex = up_tex(u.e);
      ExecConvert *jobs = calloc(1030u, sizeof *jobs); assert(jobs);
      for (uint32_t k = 0; k < 1030u; k++) {
        jobs[k] = (ExecConvert){.texture = tex, .va = 0x8020000000ull + (uint64_t)k * MEM_PAGE, .bytes = 4096u};
      }
      const uint32_t at = up_nlog(&u);
      execConvertMaintUpload(u.e, jobs, 1030u);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      ExecUpStats st; execUpStats(u.e, &st);
      assert(st.scoped == 0u && st.fallback_alias == 1u && st.alias_pages_cap == 1u);
      free(jobs);
      up_done(&u);
    }
    // B3: an HW1 raw writer in the gap at 0x8030010000 is skipped, one that overlaps the second span at 0x8030020000 is waited on.
    for (int overlap = 0; overlap < 2; overlap++) {
      UpEnv u; up_env(&u, 0);
      const uint64_t rw_va = overlap ? 0x8030020000ull : 0x8030010000ull;
      ExecCopy cp = {.kind = EXEC_COPY_MEMORY, .from_va = 0x8030090000ull, .to_va = rw_va, .bytes = 4096u};
      ExecOp op = {EXEC_OP_COPY, 0u};
      ExecStream rw_s = {.version = EXEC_VERSION, .nops = 1u, .ops = &op, .ncopies = 1u, .copies = &cp};
      const uint32_t at0 = up_nlog(&u);
      assert(execSubmit(u.e, 1u, &rw_s) != 0);
      assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
      uint32_t h_rw = 99u; const uint64_t t_rw = rb_last_ticket(u.d, at0, &h_rw, NULL);
      assert(h_rw == 1u);
      ExecHandle tex = up_tex(u.e);
      ExecConvert j2[2] = {
        {.texture = tex, .va = 0x8030000000ull, .bytes = 32768u},
        {.texture = tex, .va = 0x8030020000ull, .bytes = 32768u},
      };
      const uint32_t at1 = up_nlog(&u);
      execConvertMaintUpload(u.e, j2, 2u);
      assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
      uint32_t h_up = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(u.d, at1, &h_up, w);
      assert(h_up == 2u);
      if (overlap) assert(w[1] >= t_rw);
      else assert(w[1] == 0ull);
      up_done(&u);
    }
    // B4: an HW0 upload in flight on a view of `base` must be waited on by an HW2 upload on `base` itself.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle base = up_tex(u.e), view = up_tex(u.e);
      execObject(view)->view = 1;
      execObject(view)->parent = base;
      // First upload: small (4 KiB -> stays on HW0) on `view`
      ExecConvert j1 = {.texture = view, .va = 0x8040000000ull, .bytes = 4096u};
      const uint32_t at0 = up_nlog(&u);
      execConvertMaintUpload(u.e, &j1, 1u);
      assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
      uint32_t h0 = 99u; const uint64_t t0 = rb_last_ticket(u.d, at0, &h0, NULL);
      assert(h0 == 0u);
      // Second upload: large (64 KiB -> HW2) on `base` (different VA, same storage root)
      ExecConvert j2 = {.texture = base, .va = 0x8040100000ull, .bytes = 65536u};
      const uint32_t at1 = up_nlog(&u);
      execConvertMaintUpload(u.e, &j2, 1u);
      assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
      uint32_t h1 = 99u; uint64_t w1[EXEC_HW_QUEUES] = {0};
      (void)rb_last_ticket(u.d, at1, &h1, w1);
      assert(h1 == 2u && w1[0] >= t0);
      up_done(&u);
    }
    env_unpin(p2); env_unpin(p1);
  }

  // (C) Put-time coalescing for execConvertMaintEarlyRo + row_pub_seq negative control
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536"), p3 = env_pin("XNATIVE_UPLOAD_BATCH", "1");
    // C1: 8 dense execConvertMaintEarlyRo calls of 16 KiB in a row behind the gate -> 1 HW2 ticket.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle t[8];
      for (uint32_t k = 0; k < 8u; k++) t[k] = up_tex(u.e);
      const uint32_t at = up_nlog(&u);
      execGate(u.e, 1);
      for (uint32_t k = 0; k < 8u; k++) {
        ExecConvert j = {.texture = t[k], .va = 0x8050000000ull + (uint64_t)k * 16384ull, .bytes = 16384u};
        execConvertMaintEarlyRo(u.e, &j, 1u);
      }
      execGate(u.e, 0);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      assert(up_nlog(&u) == at + 1u);
      uint32_t hw = 99u; (void)rb_last_ticket(u.d, at, &hw, NULL);
      ExecUpStats st; execUpStats(u.e, &st);
      assert(hw == 2u && st.hw2_ok == 1u && st.hw2_jobs == 8u);
      up_done(&u);
    }
    // C3: an execMarkRowPublished between two EarlyRo calls must keep them apart, so that the second one sees pub <= arrival and falls back
    // (XNATIVE_UP_ROWPUB=0, UP_VIS_SCOPE=0).
    {
      EnvPin prp = env_pin("XNATIVE_UP_ROWPUB", "0"), pvs = env_pin("XNATIVE_UP_VIS_SCOPE", "0"),
             ph2 = env_pin("XNATIVE_UP_HW2", "0");
      UpEnv u; up_env(&u, 0);
      ExecHandle tA = up_tex(u.e), tB = up_tex(u.e);
      ExecConvert jA = {.texture = tA, .va = 0x8052000000ull, .bytes = 16384u};
      ExecConvert jB = {.texture = tB, .va = 0x8052010000ull, .bytes = 16384u};
      const uint32_t at = up_nlog(&u);
      execGate(u.e, 1);
      execConvertMaintEarlyRo(u.e, &jA, 1u);
      execMarkRowPublished(u.e, tB); // bumps row_pub_seq strictly above jA's snapshot.
      execConvertMaintEarlyRo(u.e, &jB, 1u);
      execGate(u.e, 0);
      assert(wait_log_count_timeout(u.d, at + 2u, 2000));
      ExecUpStats st; execUpStats(u.e, &st);
      assert(st.scoped == 1u && st.fallback_vis == 1u && st.vis_row_pub == 1u);
      up_done(&u);
      env_unpin(ph2); env_unpin(pvs); env_unpin(prp);
    }
    env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // (D) Two maps that don't overlap (tex1 not published, tex2 with an HW1 reader) make 1 jobs ticket (map_jobs_resplit == 0) that waits on the HW1
  // reader.
  {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0, s1;
    init_disp_stream(&s0, pipe); init_disp_stream(&s1, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    assert(execSubmit(e, 1, &s1.s) != 0); // ticket 2 in flight on HW1
    assert(wait_log_count_timeout(d, 2u, 2000));
    const ExecHandle t1 = up_tex(e), t2 = up_tex(e);
    atomic_store(&execObject(t2)->last_used_ticket, 2ull); // t2 has in-flight HW1 reader
    d->mapped_job_tex = t1;
    d->mapped_job_tex2 = t2;
    ExecMap maps[2] = {
      {MOCK_FRESH_BASE + 10 * MEM_PAGE, 0, 1},
      {MOCK_FRESH_BASE + 12 * MEM_PAGE, 1, 1},
    };
    uint32_t pages[2] = {10u, 11u};
    Step12MapExRec r = {0};
    assert(execMapAsyncEx(e, maps, 2u, pages, 2u, on_step12_map_ex, &r));
    assert(wait_log_count_timeout(d, 4u, 2000));
    usleep(30000);
    pthread_mutex_lock(&d->mu);
    assert(d->nlog == 4u); // ticket 3 = empty edit ticket, ticket 4 = single coalesced jobs ticket (no resplit)
    assert(d->log[2].hw == 0u && d->log[2].wait_ev[1] == 0ull);
    assert(d->log[3].hw == 0u && d->log[3].wait_ev[1] >= 2ull); // strictly waits on t2's HW1 reader.
    pthread_mutex_unlock(&d->mu);
    assert(d->mapped_jobs_emitted == 2u);
    ExecP2Stats ps; execP2Stats(e, &ps);
    assert(ps.map_jobs_split == 1u && ps.map_jobs_narrow == 1u && ps.map_jobs_resplit == 0u);
    for (uint64_t t = 2; t <= 4; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
    execDrain(e);
    execDestroy(e); free(d);
  }

  // (E) 128 KiB that are not ds_early join an open HW0 upload batch (below split_min, 512 KiB); 128 KiB of ds_early or 512 KiB go to HW2.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536"), p3 = env_pin("XNATIVE_UP_HW2_SPLIT_MIN_BYTES", "524288"),
           p4 = env_pin("XNATIVE_UPLOAD_BATCH", "0"); // force item-by-item run_batched evaluation
    // E1: an HW0 upload, then an ordinary one of 128 KiB -> 1 ticket on HW0
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
      execObject(t1)->was_demat = 1;   // never on HW2
      ExecConvert j1 = {.texture = t1, .va = 0x8060000000ull, .bytes = 4096u};
      ExecConvert j2 = {.texture = t2, .va = 0x8060010000ull, .bytes = 131072u};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      execConvertMaintUpload(u.e, &j1, 1u);
      execConvertMaintUpload(u.e, &j2, 1u);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 1u, 2000));
      usleep(30000);
      assert(up_nlog(&u) == at + 1u);
      uint32_t hw = 99u; (void)rb_last_ticket(u.d, at, &hw, NULL);
      assert(hw == 0u);
      up_done(&u);
    }
    // E2: an HW0 upload, then EarlyRo of 128 KiB (ds_early) -> goes to HW2.
    {
      UpEnv u; up_env(&u, 0);
      ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
      execObject(t1)->was_demat = 1;   // never on HW2
      ExecConvert j1 = {.texture = t1, .va = 0x8061000000ull, .bytes = 4096u};
      ExecConvert j2 = {.texture = t2, .va = 0x8061010000ull, .bytes = 131072u};
      const uint32_t at = up_nlog(&u);
      execBatchBegin(u.e);
      execConvertMaintUpload(u.e, &j1, 1u);
      execConvertMaintEarlyRo(u.e, &j2, 1u);
      execBatchEnd(u.e);
      assert(wait_log_count_timeout(u.d, at + 2u, 2000));
      uint32_t h0 = 99u, h1 = 99u;
      (void)rb_last_ticket(u.d, at, &h0, NULL);
      (void)rb_last_ticket(u.d, at + 1u, &h1, NULL);
      assert(h0 == 0u && h1 == 2u);
      up_done(&u);
    }
    env_unpin(p4); env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // (F) exec_batch_idle.h, and in exec.c the flush before sleeping in batch_depth > 0 and the linger
  {
    // F1: pure predicates
    assert(xnBatchIdleShouldFlushBeforeBatchSleep(1, 0u, 1u, 0, 0, 64u, 0u, 0ull, 0u) == 1);
    assert(xnBatchIdleShouldFlushBeforeBatchSleep(1, 0u, 1u, 0, 0, 1u, 16u, 0ull, 0u) == 1);
    assert(xnBatchIdleShouldFlushBeforeBatchSleep(1, 0u, 1u, 0, 0, 63u, 15u, 0ull, 0u) == 0);
    assert(xnBatchIdleShouldFlushBeforeBatchSleep(1, 0u, 1u, 0, 0, 256u, 0u, 0ull, 1u) == 1);
    assert(xnBatchIdleShouldFlushBeforeBatchSleep(1, 0u, 1u, 0, 0, 256u, 0u, 0ull, 2u) == 0);
    // Linger gate: idle hw0 skips hw0 revive linger; busy hw0 allows both revive & HW2 ds_early linger
    assert(xnBatchIdleAllowUploadLinger(0u, 1, 0, 0u) == 0); // idle hw0 -> no +400us EXEC_STARVE.
    assert(xnBatchIdleAllowUploadLinger(0u, 1, 0, 1u) == 1); // busy hw0 -> revive may linger
    assert(xnBatchIdleAllowUploadLinger(2u, 1, 0, 0u) == 1); // HW2 revive may linger
    assert(xnBatchIdleAllowUploadLinger(2u, 0, 1, 1u) == 1); // HW2 ds_early lingers when hw0 busy
    assert(xnBatchIdleAllowUploadLinger(2u, 0, 1, 0u) == 0); // HW2 ds_early does not linger when hw0 idle
    assert(xnBatchIdleAllowUploadLinger(0u, 0, 1, 1u) == 0); // HW0 ds_early never lingers

    // F2: hw0_out == 0 and execBatchBegin open: an HW0 SUBMIT of 100 ops is flushed at once, before execBatchEnd; with hw0_out == 2 it stays open
    // until execBatchEnd.
    g_mock_hw_out_on = 1;
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 0u);
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[100];
      for (uint32_t k = 0; k < 100u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 100u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1) != 0);
      execPoke(e); // wake worker while batch_depth is still 1 (simulates worker active during guest ECL)
      // Must commit without waiting for execBatchEnd.
      assert(wait_log_count_timeout(d, 1u, 2000));
      execBatchEnd(e);
      execDrain(e);
      assert(execBatchIdleFlushStats(e, NULL, NULL) >= 1ull);
      execDestroy(e); free(d);
    }
    // Negative control: hw0_out == 2 -> stays open in TicketBatch while batch_depth == 1, coalesces with s2.
    {
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 2u);
      ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
      ExecOp ops[100];
      for (uint32_t k = 0; k < 100u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
      ExecStream s1 = {.version = EXEC_VERSION, .nops = 100u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
      ExecStream s2 = s1;
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1) != 0);
      execPoke(e);
      usleep(20000);
      pthread_mutex_lock(&d->mu); assert(d->total_commits == 0ull); pthread_mutex_unlock(&d->mu);
      assert(execSubmit(e, 0, &s2) != 0);
      execBatchEnd(e);
      execDrain(e);
      pthread_mutex_lock(&d->mu); assert(d->total_commits == 1ull); pthread_mutex_unlock(&d->mu);
      assert(execBatchIdleFlushStats(e, NULL, NULL) == 0ull);
      execDestroy(e); free(d);
    }
    g_mock_hw_out_on = 0;
  }

  printf("PASS test_fast_drive_upload_and_bubble\n");
}

// Joined maps keep their order at an unmap or an overlap; memHasPendingPromote in up_hw2_why and batch_needs_flush_for
typedef struct {
  MockDev *d;
  ExecHandle tex;
  int mode; // 0 = disjoint pure maps ('M' + 1 job), 1 = map->unmap ('M'+job then 'U'), 2 = overlap ('1'/'2' + 1 job each)
  uint32_t calls;
} W16AMapHookCtx;

static uint32_t w16a_on_mapped_hook(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  W16AMapHookCtx *c = (W16AMapHookCtx *)ctx;
  MockDev *d = c->d;
  const uint32_t idx = c->calls++;
  int has_unmap = 0;
  for (uint32_t k = 0; k < n; k++) if (!pages || pages[k] == MEM_NONE) { has_unmap = 1; break; }
  pthread_mutex_lock(&d->mu);
  if (c->mode == 1 && has_unmap) m_call_locked(d, 'U');
  else if (c->mode == 2) m_call_locked(d, idx == 0u ? '1' : '2');
  else m_call_locked(d, 'M');
  pthread_mutex_unlock(&d->mu);
  if (c->mode == 1 && has_unmap) return 0u;
  if (!c->tex || !max) return 0u;
  jobs[0] = (GpuConvertJob){.texture = c->tex, .va = va, .bytes = 4096u};
  d->mapped_jobs_emitted++;
  return 1u;
}

static int w16a_find_char(const char *s, uint32_t n, char ch, uint32_t from) {
  for (uint32_t k = from; k < n; k++) if (s[k] == ch) return (int)k;
  return -1;
}

static void test_coal_maps_and_pending_promote(void) {
  // (A) Positive control: two disjoint pure-map ExecMaps coalesce into 1 jobs ticket (no resplit, both 'M' before 'J').
  {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0; init_disp_stream(&s0, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    ExecHandle t1 = up_tex(e);
    W16AMapHookCtx hc = {.d = d, .tex = t1, .mode = 0, .calls = 0};
    pthread_mutex_lock(&d->mu);
    d->log_calls = 1; d->ncalls = 0;
    d->on_mapped_hook = w16a_on_mapped_hook; d->on_mapped_ctx = &hc;
    pthread_mutex_unlock(&d->mu);
    ExecMap maps[2] = {
      {MOCK_FRESH_BASE + 10 * MEM_PAGE, 0, 1},
      {MOCK_FRESH_BASE + 12 * MEM_PAGE, 1, 1},
    };
    uint32_t pages[2] = {10u, 11u};
    Step12MapExRec r = {0};
    assert(execMapAsyncEx(e, maps, 2u, pages, 2u, on_step12_map_ex, &r));
    assert(wait_log_count_timeout(d, 3u, 2000));
    usleep(20000);
    pthread_mutex_lock(&d->mu);
    assert(d->nlog == 3u); // ticket 2 = empty edit ticket, ticket 3 = single coalesced jobs ticket
    int m0 = w16a_find_char(d->calls, d->ncalls, 'M', 0u);
    int m1 = m0 >= 0 ? w16a_find_char(d->calls, d->ncalls, 'M', (uint32_t)m0 + 1u) : -1;
    int j0 = w16a_find_char(d->calls, d->ncalls, 'J', 0u);
    assert(m0 >= 0 && m1 > m0 && j0 > m1); // Both map callbacks ran before the single coalesced dev.jobs call.
    pthread_mutex_unlock(&d->mu);
    assert(atomic_load(&d->single_job_calls) == 1u);
    assert(d->mapped_jobs_emitted == 2u);
    ExecP2Stats ps; execP2Stats(e, &ps);
    assert(ps.map_jobs_split == 1u && ps.map_jobs_resplit == 0u);
    for (uint64_t t = 2; t <= 3; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
    execDrain(e);
    execDestroy(e); free(d);
  }

  // (B1) Map 0 (a map with an upload job), then Map 1 (an unmap), with narrow==0 (live_unmap_split) and narrow==1 (title queue). Map 0's buffered job
  // ('J') must be flushed before Map 1's unmap callback ('U') runs.
  for (int tq_narrow = 0; tq_narrow < 2; tq_narrow++) {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0; init_disp_stream(&s0, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    ExecHandle stex = up_tex(e);
    W16AMapHookCtx hc = {.d = d, .tex = stex, .mode = 1, .calls = 0};
    pthread_mutex_lock(&d->mu);
    d->log_calls = 1; d->ncalls = 0;
    d->on_mapped_hook = w16a_on_mapped_hook; d->on_mapped_ctx = &hc;
    pthread_mutex_unlock(&d->mu);
    ExecMap maps[2] = {
      {MOCK_FRESH_BASE + 10 * MEM_PAGE, 0, 1},
      {MOCK_FRESH_BASE + 12 * MEM_PAGE, 1, 1},
    };
    uint32_t pages[2] = {10u, MEM_NONE};
    // The commit is logged before exec calls back and reads the stream once more: both live until execDrain.
    Step12MapExRec r = {0};
    ExecOp ops[2] = {{EXEC_OP_MAP, 0u}, {EXEC_OP_MAP, 1u}};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 2u, .ops = ops, .nmaps = 2u, .maps = maps, .npage_list = 2u, .page_list = pages};
    if (!tq_narrow) {
      assert(execMapAsyncEx(e, maps, 2u, pages, 2u, on_step12_map_ex, &r));
      assert(wait_log_count_timeout(d, 2u, 2000));
    } else {
      assert(execSubmit(e, 0, &ms) != 0);
      assert(wait_log_count_timeout(d, 3u, 2000));
    }
    usleep(20000);
    pthread_mutex_lock(&d->mu);
    int m_pos = w16a_find_char(d->calls, d->ncalls, 'M', 0u);
    int j_pos = w16a_find_char(d->calls, d->ncalls, 'J', 0u);
    int u_pos = w16a_find_char(d->calls, d->ncalls, 'U', 0u);
    // Strict map -> flush jobs -> unmap ordering.
    assert(m_pos >= 0 && j_pos > m_pos && u_pos > j_pos);
    // For narrow==0, no live_unmap_split reversed the order into 2 tickets (edit+unmap then jobs).
    if (!tq_narrow) assert(d->nlog == 2u);
    pthread_mutex_unlock(&d->mu);
    const uint64_t comm = execCommitted(e);
    for (uint64_t t = 2; t <= comm; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
    execDrain(e);
    execDestroy(e); free(d);
  }

  // (B2) Map 0 ([10, 12)), then an overlapping Map 1 ([11, 12)). Map 0's buffered job ('J') must be flushed before Map 1's callback ('2') runs.
  {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 1);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s0; init_disp_stream(&s0, pipe);
    assert(execSubmit(e, 0, &s0.s) != 0);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    execDrain(e);
    ExecHandle t1 = up_tex(e);
    W16AMapHookCtx hc = {.d = d, .tex = t1, .mode = 2, .calls = 0};
    pthread_mutex_lock(&d->mu);
    d->log_calls = 1; d->ncalls = 0;
    d->on_mapped_hook = w16a_on_mapped_hook; d->on_mapped_ctx = &hc;
    pthread_mutex_unlock(&d->mu);
    ExecMap maps[2] = {
      {MOCK_FRESH_BASE + 10 * MEM_PAGE, 0, 2},
      {MOCK_FRESH_BASE + 11 * MEM_PAGE, 2, 1}, // overlaps page 11 of Map 0.
    };
    uint32_t pages[3] = {10u, 11u, 12u};
    Step12MapExRec r = {0};
    assert(execMapAsyncEx(e, maps, 2u, pages, 3u, on_step12_map_ex, &r));
    assert(wait_log_count_timeout(d, 5u, 2000));
    usleep(20000);
    pthread_mutex_lock(&d->mu);
    int p1 = w16a_find_char(d->calls, d->ncalls, '1', 0u);
    int j1 = p1 >= 0 ? w16a_find_char(d->calls, d->ncalls, 'J', (uint32_t)p1 + 1u) : -1;
    int p2 = j1 >= 0 ? w16a_find_char(d->calls, d->ncalls, '2', (uint32_t)j1 + 1u) : -1;
    int j2 = p2 >= 0 ? w16a_find_char(d->calls, d->ncalls, 'J', (uint32_t)p2 + 1u) : -1;
    assert(p1 >= 0 && j1 > p1 && p2 > j1 && j2 > p2); // Map 0 -> J0 -> Map 1 -> J1
    pthread_mutex_unlock(&d->mu);
    assert(atomic_load(&d->single_job_calls) == 2u);
    const uint64_t comm = execCommitted(e);
    for (uint64_t t = 2; t <= comm; t++) execTicketEnded(e, t, 0, NULL, 0, 0);
    execDrain(e);
    execDestroy(e); free(d);
  }

  // (C1) memHasPendingPromote() == 1: up_hw2_why must not choose HW2 (HW0, EXEC_UP2_STAGED); with 0 it does.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "65536");
    UpEnv u; up_env(&u, 0);
    ExecHandle t1 = up_tex(u.e), t2 = up_tex(u.e);
    ExecConvert j1 = {.texture = t1, .va = 0x8070000000ull, .bytes = 65536u};
    ExecConvert j2 = {.texture = t2, .va = 0x8070010000ull, .bytes = 65536u};
    const uint32_t at0 = up_nlog(&u);
    atomic_store_explicit(&g_mem.pending_promote, 1, memory_order_release);
    execConvertMaintUpload(u.e, &j1, 1u);
    assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
    atomic_store_explicit(&g_mem.pending_promote, 0, memory_order_release);
    uint32_t h0 = 99u; (void)rb_last_ticket(u.d, at0, &h0, NULL);
    ExecUpStats st0; execUpStats(u.e, &st0);
    assert(h0 == 0u && st0.hw2_ok == 0u && st0.hw2_why[EXEC_UP2_STAGED] == 1u);
    // Positive control: once pending_promote clears, identical 64 KiB upload routes to HW2.
    const uint32_t at1 = up_nlog(&u);
    execConvertMaintUpload(u.e, &j2, 1u);
    assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
    uint32_t h1 = 99u; (void)rb_last_ticket(u.d, at1, &h1, NULL);
    ExecUpStats st1; execUpStats(u.e, &st1);
    assert(h1 == 2u && st1.hw2_ok == 1u);
    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  // (C2) memHasPendingPromote() == 1: batch_needs_flush_for must flush an open HW0 batch before a SUBMIT or a CONVERT is added; with 0 they make one
  // ticket.
  g_mock_hw_out_on = 1;
  for (int kind = 0; kind < 2; kind++) { // 0 = SUBMIT after open HW0 SUBMIT; 1 = CONVERT after open HW0 SUBMIT
    for (int pend = 0; pend < 2; pend++) {
      EnvPin ph = env_pin("XNATIVE_UP_HW2", "0");
      MockDev *d = calloc(1, sizeof *d); assert(d);
      Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
      atomic_store(&d->fake_hw_out[0], 2u); // keep HW0 TicketBatch open while batch_depth == 1
      ExecHandle pipe = make_compute_pipe(e);
      SimpleStream s1, s2;
      init_disp_stream(&s1, pipe); init_disp_stream(&s2, pipe);
      ExecHandle tex = make_tex(e);
      ExecConvert cj = {.texture = tex, .va = 0x8071000000ull, .bytes = 4096u};
      // Seed 1 completed ticket so e->committed > 0 (normal steady-state multi-HW scheduling).
      assert(execSubmit(e, 0, &s1.s) != 0);
      execDrain(e);
      pthread_mutex_lock(&d->mu);
      const uint64_t base_commits = d->total_commits;
      const uint64_t base_ops = d->ops_seen;
      pthread_mutex_unlock(&d->mu);
      // Open HW0 TicketBatch with s1 and wait until s1 is encoded (b->open == 1, not committed yet!).
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s1.s) != 0);
      execPoke(e);
      assert(wait_ops_seen_timeout(d, base_ops + 1ull, 2000));
      pthread_mutex_lock(&d->mu);
      assert(d->total_commits == base_commits); // proves HW0 TicketBatch is currently OPEN.
      pthread_mutex_unlock(&d->mu);
      if (pend) atomic_store_explicit(&g_mem.pending_promote, 1, memory_order_release);
      if (kind == 0) {
        assert(execSubmit(e, 0, &s2.s) != 0);
      } else {
        execConvertMaintUpload(e, &cj, 1u);
      }
      execBatchEnd(e);
      execDrain(e);
      atomic_store_explicit(&g_mem.pending_promote, 0, memory_order_release);
      pthread_mutex_lock(&d->mu);
      // pend == 0 -> coalesced into 1 HW0 ticket; pend == 1 -> flushed open HW0 batch so 2 HW0 tickets.
      assert(d->total_commits == base_commits + (pend ? 2ull : 1ull));
      pthread_mutex_unlock(&d->mu);
      execDestroy(e); free(d);
      env_unpin(ph);
    }
  }
  g_mock_hw_out_on = 0;

  printf("PASS test_coal_maps_and_pending_promote\n");
}

typedef struct {
  _Atomic int calls;
} StreamDoneRec;

static void stream_done_rec_cb(ExecStream *s, void *raw) {
  (void)s;
  StreamDoneRec *r = (StreamDoneRec *)raw;
  atomic_fetch_add_explicit(&r->calls, 1, memory_order_acq_rel);
}

// 1. The look ahead over the next submits (`xsub_la_prepare`) must check a queued stream with execCheckAll() before it indexes cs->ops, copies,
// labels, passes or draws. Built with the address sanitizer; arrays of one element on the heap, indices out of range (999999), NULL ops.
static void test_fix_xsub_la_malformed(void) {
  for (int variant = 0; variant < 4; variant++) {
    MockDev *d = calloc(1, sizeof *d);
    assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    ExecObject po = {.kind = EXEC_PIPE_GRAPHICS, .targets = 1, .color = {70}};
    ExecHandle gpipe = execAdd(e, &po);
    execObject(gpipe)->self_handle = gpipe;
    ExecHandle rt = make_tex(e);

    // Valid Submit A ending in a render pass on queue 0 (eligible for xsub_la_prepare).
    ExecOp op_a = {EXEC_OP_PASS, 0};
    ExecDraw dr_a = {.pipeline = gpipe, .count = {3}, .instances = 1};
    ExecPass pass_a = {0};
    pass_a.color[0] = (ExecTarget){.texture = rt, .load = EXEC_LOAD};
    pass_a.width = 64; pass_a.height = 64; pass_a.layers = 1; pass_a.first_draw = 0; pass_a.draws = 1;
    ExecRaster raster = {0};
    raster.shading_rate[0] = 1; raster.shading_rate[1] = 1; raster.topology = 4;
    ExecBind bind = {0};
    StreamDoneRec done_a = {0}, done_b = {0};
    ExecStream st_a = {.version = EXEC_VERSION, .nops = 1, .npasses = 1, .ndraws = 1, .nrasters = 1, .nbinds = 1,
                       .ops = &op_a, .passes = &pass_a, .draws = &dr_a, .rasters = &raster, .binds = &bind,
                       .done = stream_done_rec_cb, .ctx = &done_a};

    // A malformed Submit B right behind Submit A on queue 0, its arrays of one element on the heap, so that the address sanitizer sees any unchecked
    // index.
    ExecOp *bad_ops = calloc(1, sizeof *bad_ops);
    ExecLabel *bad_labels = calloc(1, sizeof *bad_labels);
    ExecCopy *bad_copies = calloc(1, sizeof *bad_copies);
    ExecPass *bad_passes = calloc(1, sizeof *bad_passes);
    assert(bad_ops && bad_labels && bad_copies && bad_passes);
    ExecStream st_b = {.version = EXEC_VERSION, .nops = 1, .done = stream_done_rec_cb, .ctx = &done_b};
    if (variant == 0) {
      bad_ops[0] = (ExecOp){EXEC_OP_LABEL, 999999u};
      st_b.ops = bad_ops; st_b.nlabels = 1; st_b.labels = bad_labels;
    } else if (variant == 1) {
      bad_ops[0] = (ExecOp){EXEC_OP_COPY, 999999u};
      st_b.ops = bad_ops; st_b.ncopies = 1; st_b.copies = bad_copies;
    } else if (variant == 2) {
      bad_ops[0] = (ExecOp){EXEC_OP_PASS, 999999u};
      st_b.ops = bad_ops; st_b.npasses = 1; st_b.passes = bad_passes;
    } else {
      st_b.ops = NULL; // nops=1 with NULL ops.
    }

    // The gate is shut while A and B are queued, so that B is at e->queue[0].head when A calls xsub_la_prepare().
    execGate(e, 1);
    assert(execSubmit(e, 0, &st_a) == 1);
    assert(execSubmit(e, 0, &st_b) == 2);
    execGate(e, 0);
    execDrain(e);

    assert(atomic_load_explicit(&done_a.calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&done_b.calls, memory_order_acquire) == 1);
    pthread_mutex_lock(&d->mu);
    uint64_t commits = d->total_commits;
    pthread_mutex_unlock(&d->mu);
    assert(commits == 1ull); // Submit A committed; malformed Submit B was refused cleanly without OOB read.
    ExecFaultCounts fc = execFaultCounts(e);
    assert(fc.refused_stream >= 1ull && fc.device_lost == 0ull);

    execDestroy(e);
    free(bad_ops); free(bad_labels); free(bad_copies); free(bad_passes);
    free(d);
  }

  printf("PASS test_fix_xsub_la_malformed\n");
}

// Hw0 starvation 4-way attribution (guest_late, queue_wait, encode_late, metal_sched)
static void test_starve_attribution(void) {
  const uint64_t MS = 1000000ull;

  // (1) The guest late: prev_end=10, submit=14, enc_start=14.1, commit=15, gpu_start=15.1
  // -> guest=4.0, qwait=0.1, enc=0.9, sched=0.1
  {
    ExecStarveAttr a = execStarveAttributeEx(10 * MS, 14 * MS, 14100000ull, 15 * MS, 15100000ull, 0ull);
    assert(a.guest_late_ns  == 4000000ull);
    assert(a.queue_wait_ns  ==  100000ull);
    assert(a.encode_late_ns ==  900000ull);
    assert(a.metal_sched_ns ==  100000ull);
    assert(a.cpu_starve_ns  == 5000000ull);
    assert(a.total_gap_ns   == 5100000ull);
    assert(a.guest_late_ns + a.queue_wait_ns + a.encode_late_ns == a.cpu_starve_ns);
    assert(a.cpu_starve_ns + a.metal_sched_ns == a.total_gap_ns);
  }

  // (2) Encoding late: prev_end=10, submit=8, enc_start=8.5, commit=13, gpu_start=13.1
  // -> guest=0.0, qwait=0.0, enc=3.0, sched=0.1
  {
    ExecStarveAttr a = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 13 * MS, 13100000ull, 0ull);
    assert(a.guest_late_ns  ==       0ull);
    assert(a.queue_wait_ns  ==       0ull);
    assert(a.encode_late_ns == 3000000ull);
    assert(a.metal_sched_ns ==  100000ull);
    assert(a.cpu_starve_ns  == 3000000ull);
    assert(a.total_gap_ns   == 3100000ull);
  }

  // (3) Both the queue and encoding late: prev_end=10, submit=9, enc_start=11.5, commit=13, gpu_start=13.2
  // -> guest=0.0, qwait=1.5, enc=1.5, sched=0.2
  {
    ExecStarveAttr a = execStarveAttributeEx(10 * MS, 9 * MS, 11500000ull, 13 * MS, 13200000ull, 0ull);
    assert(a.guest_late_ns  ==       0ull);
    assert(a.queue_wait_ns  == 1500000ull);
    assert(a.encode_late_ns == 1500000ull);
    assert(a.metal_sched_ns ==  200000ull);
    assert(a.cpu_starve_ns  == 3000000ull);
    assert(a.total_gap_ns   == 3200000ull);
  }

  // (4) Zero-starve: prev_end=10, gpu_start=10 (and overlapped gpu_start=9.5) -> all 0
  {
    ExecStarveAttr a0 = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 9 * MS, 10 * MS, 0ull);
    assert(a0.total_gap_ns == 0 && a0.cpu_starve_ns == 0 && a0.guest_late_ns == 0 &&
           a0.queue_wait_ns == 0 && a0.encode_late_ns == 0 && a0.metal_sched_ns == 0);
    ExecStarveAttr a1 = execStarveAttributeEx(10 * MS, 8 * MS, 8500000ull, 9 * MS, 9500000ull, 0ull);
    assert(a1.total_gap_ns == 0 && a1.cpu_starve_ns == 0 && a1.guest_late_ns == 0 &&
           a1.queue_wait_ns == 0 && a1.encode_late_ns == 0 && a1.metal_sched_ns == 0);
  }

  // (5) Edge cases: committed before prev_end (pure metal_sched), commit > gpu_start (jitter), missing timestamps.
  {
    // Pure metal_sched: commit=9 < prev_end=10 < gpu_start=12 -> only [10, 12] = 2ms attributed to metal_sched.
    ExecStarveAttr ms_only = execStarveAttributeEx(10 * MS, 7 * MS, 8 * MS, 9 * MS, 12 * MS, 0ull);
    assert(ms_only.guest_late_ns == 0 && ms_only.queue_wait_ns == 0 && ms_only.encode_late_ns == 0);
    assert(ms_only.cpu_starve_ns == 0 && ms_only.metal_sched_ns == 2 * MS && ms_only.total_gap_ns == 2 * MS);

    // Clock jitter commit > gpu_start: no underflow, metal_sched=0, partition sums to total_gap.
    ExecStarveAttr jit = execStarveAttributeEx(10 * MS, 11 * MS, 11500000ull, 12100000ull, 12 * MS, 0ull);
    assert(jit.guest_late_ns == 1 * MS && jit.queue_wait_ns == 500000ull && jit.encode_late_ns == 500000ull);
    assert(jit.metal_sched_ns == 0 && jit.cpu_starve_ns == 2 * MS && jit.total_gap_ns == 2 * MS);

    // Missing submit_ns & enc_start_ns (internal ticket): attributed to encode_late, never guest_late or underflow.
    ExecStarveAttr no_ts = execStarveAttributeEx(10 * MS, 0ull, 0ull, 12 * MS, 12500000ull, 0ull);
    assert(no_ts.guest_late_ns == 0 && no_ts.queue_wait_ns == 0 && no_ts.encode_late_ns == 2 * MS);
    assert(no_ts.metal_sched_ns == 500000ull && no_ts.total_gap_ns == 2500000ull);

    // 100 gaps of 40 us each on the CPU must add up to 4 ms in the buckets: total_gap_ns counts every gap; the 50 us threshold is only for
    // gap_tickets and starved_tickets.
    uint64_t sum_starve = 0, sum_guest = 0, sum_qwait = 0, sum_enc = 0, sum_sched = 0;
    uint64_t starved_tks = 0, gap_tks = 0;
    for (int i = 0; i < 100; i++) {
      ExecStarveAttr sm = execStarveAttributeEx(10 * MS, 10010000ull, 10025000ull, 10040000ull, 10045000ull, 0ull);
      assert(sm.cpu_starve_ns == 40000ull && sm.total_gap_ns == 45000ull);
      sum_starve += sm.cpu_starve_ns;
      if (sm.cpu_starve_ns >= 50000ull) starved_tks++;
      if (sm.total_gap_ns > 0ull) {
        sum_guest += sm.guest_late_ns;
        sum_qwait += sm.queue_wait_ns;
        sum_enc   += sm.encode_late_ns;
        sum_sched += sm.metal_sched_ns;
        if (sm.total_gap_ns >= 50000ull) gap_tks++;
      }
    }
    assert(sum_starve == 4 * MS && sum_guest + sum_qwait + sum_enc == sum_starve);
    assert(sum_guest == 1000000ull && sum_qwait == 1500000ull && sum_enc == 1500000ull && sum_sched == 500000ull);
    assert(starved_tks == 0ull && gap_tks == 0ull);
  }

  // (6) The times of a ticket from exec.c (execTakeTicketTimes): (a) one hw0 SUBMIT: 0 < t_before <= submit_ns <= enc_start_ns <= commit_ns; (b) two
  // streams in one TicketBatch: submit_ns is that of the first; (c) a wrong ticket number, or a second take, returns 0.
  {
    MockDev *d = calloc(1, sizeof *d); assert(d);
    typedef struct { uint64_t ticket, submit_ns, enc_start_ns, open_idle_ns, commit_ns; int took; } TkRec;
    TkRec recs[16];
    memset(recs, 0, sizeof recs);
    Exec *e = make_exec(d, 1, 0);
    pthread_mutex_lock(&d->mu);
    d->tk_times = (void *)recs;
    d->tk_times_cap = 16u;
    pthread_mutex_unlock(&d->mu);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s1, s2, s3;
    init_disp_stream(&s1, pipe);
    init_disp_stream(&s2, pipe);
    init_disp_stream(&s3, pipe);

    // (a) Single submit
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(execSubmit(e, 0, &s1.s) != 0);
    execDrain(e);
    assert(d->tk_times_n == 1u);
    assert(recs[0].took == 1);
    assert(recs[0].submit_ns >= t0);
    assert(recs[0].enc_start_ns >= recs[0].submit_ns);
    assert(recs[0].commit_ns >= recs[0].enc_start_ns);

    // (b) Coalesced TicketBatch (s2 submitted 3ms before s3 inside execBatchBegin..End -> 1 ticket, earliest submit_ns.)
    execBatchBegin(e);
    const uint64_t b0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(execSubmit(e, 0, &s2.s) != 0);
    const uint64_t b1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    usleep(3000);
    const uint64_t b2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(execSubmit(e, 0, &s3.s) != 0);
    execBatchEnd(e);
    execDrain(e);
    assert(d->tk_times_n == 2u);
    assert(recs[1].took == 1);
    assert(recs[1].submit_ns >= b0 && recs[1].submit_ns <= b1);
    assert(recs[1].submit_ns < b2); // strictly earlier than s3's submit.
    assert(recs[1].enc_start_ns >= recs[1].submit_ns);
    assert(recs[1].commit_ns >= recs[1].enc_start_ns);
    // (c) Taking already-consumed or wrong ticket returns 0
    uint64_t dummy_s = 123ull, dummy_e = 456ull, dummy_i = 789ull;
    assert(execTakeTicketTimes(e, recs[1].ticket, &dummy_s, &dummy_e) == 0);
    assert(execTakeTicketTimesEx(e, recs[1].ticket + 99ull, &dummy_s, &dummy_e, &dummy_i) == 0);
    assert(dummy_s == 123ull && dummy_e == 456ull && dummy_i == 789ull);

    // (d) The worker woken via execPoke(e) during execBatchBegin..End encodes s2,
    // sleeps 3ms holding the open hw0 batch (1 op < 64-op idle threshold), then coalesces s3 ->
    // open_idle_ns captures the open-batch sleep time accurately.
    // On a loaded machine exec's thread can start too late to sleep that long, so there are up to 12 tries.
    int slept = 0;
    for (uint32_t k = 2; k < 14u && !slept; k++) {
      execBatchBegin(e);
      assert(execSubmit(e, 0, &s2.s) != 0);
      execPoke(e);
      usleep(3000);
      assert(execSubmit(e, 0, &s3.s) != 0);
      execBatchEnd(e);
      execDrain(e);
      assert(d->tk_times_n == k + 1u && recs[k].took == 1);
      assert(recs[k].open_idle_ns <= recs[k].commit_ns - recs[k].enc_start_ns);
      slept = recs[k].open_idle_ns >= 1000000ull;
    }
    assert(slept);

    execDestroy(e);
    free(d);
  }

  // (7) The chain goes on across empty tickets (ge == 0.0), and the open_idle buckets add up.
  {
    ExecStarveChain ch;
    memset(&ch, 0, sizeof ch);
    uint64_t prev_end_ns = 0ull;
    assert(execStarveChainStep(&ch, 1u, 10 * MS, 0.010, 0.011, &prev_end_ns) == 0);
    assert(execStarveChainStep(&ch, 2u, 11100000ull, 0.0, 0.0, &prev_end_ns) == 0);
    assert(ch.last_end == 0.011 && ch.last_seq == 2u);
    assert(execStarveChainStep(&ch, 3u, 11400000ull, 0.0115, 0.012, &prev_end_ns) == 1);
    assert(prev_end_ns == 11 * MS && ch.tickets == 1u);
    ExecStarveAttr ex = execStarveAttributeEx(prev_end_ns, 11100000ull, 11200000ull, 11400000ull, 11500000ull, 150000ull);
    assert(ex.guest_late_ns == 100000ull && ex.queue_wait_ns == 100000ull &&
           ex.open_idle_ns == 150000ull && ex.encode_late_ns == 50000ull && ex.metal_sched_ns == 100000ull);
    assert(ex.guest_late_ns + ex.queue_wait_ns + ex.open_idle_ns + ex.encode_late_ns == ex.cpu_starve_ns);
    assert(ex.cpu_starve_ns + ex.metal_sched_ns == ex.total_gap_ns);
  }

  // (8) execPokeHw0Idle wakes a sleeping open hw0 batch when hw0_out drops from 1 to 0. With one ticket on hw0 exec commits an open batch by itself
  // after 0.8 ms (XN_BATCH_IDLE_RUNWAY_TIME_NS): "not committed yet" only holds for a look that comes sooner. On a loaded machine it can come later,
  // then the case runs again.
  int in_time = 0;
  for (int tries = 0; tries < 100 && !in_time; tries++) {
    g_mock_hw_out_on = 1;
    MockDev *d = calloc(1, sizeof *d); assert(d);
    Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
    atomic_store_explicit(&d->fake_hw_out[0], 1u, memory_order_seq_cst);
    ExecBarrier bar = {.after = EXEC_STAGE_COMPUTE, .before = EXEC_STAGE_COMPUTE};
    ExecOp ops[100];
    for (uint32_t k = 0; k < 100u; k++) ops[k] = (ExecOp){EXEC_OP_BARRIER, 0u};
    ExecStream s1 = {.version = EXEC_VERSION, .nops = 100u, .ops = ops, .nbarriers = 1u, .barriers = &bar};
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    execBatchBegin(e);
    assert(execSubmit(e, 0, &s1) != 0);
    execPoke(e);
    // Wait until s1 is encoded and exec thread enters open-batch sleep (not yet committed because hw0_out==1).
    usleep(120);
    pthread_mutex_lock(&d->mu);
    const uint64_t commits = d->total_commits;
    pthread_mutex_unlock(&d->mu);
    in_time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 < XN_BATCH_IDLE_RUNWAY_TIME_NS;
    assert(!in_time || commits == 0ull);
    atomic_store_explicit(&d->fake_hw_out[0], 0u, memory_order_seq_cst);
    execPokeHw0Idle(e);
    assert(wait_log_count_timeout(d, 1u, 2000));
    execBatchEnd(e);
    execDrain(e);
    execDestroy(e); free(d);
    g_mock_hw_out_on = 0;
  }
  if (!in_time) printf("NOT CHECKED: an open hw0 batch waits for the poke (100 looks came too late)\n");

  printf("PASS test_starve_attribution\n");
}

// 1. execPromoteDsEarlyHw2(e, 1) while a ds_early HW2 upload is queued or not yet committed (ds_early_hw2_pending_atomic == 0) raises
// ds_early_vis_arrival, so flush_batch puts ev[2] into MAINT.sync and the next HW0 draw waits on t_hw2 (with mark_vis=0 it does not). 2.
// execConvertMaintEarlyRo on a texture whose row is already published (row_pub_arrival != 0 on it or its root) keeps ev[2] in MAINT.sync, so the next
// HW0 draw waits on t_hw2 without any execPromoteDsEarlyHw2. 3. execLastShdHwEv gives the last committed shader ticket of each HW queue, and
// xnSparseLiveUnmapProvenEx holds published rows back from HW0 (exact wait) and HW1 (drain) shaders still in flight, not when idle or unpublished,
// nor with the switch at 0.
static void test_ds_early_hw2_races(void) {
  // 1. mark_vis=1 while an early upload on hardware queue 2 is still queued (not committed)
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192");
    UpEnv u; up_env(&u, 0u);
    ExecHandle tex_a = up_tex(u.e);
    ExecHandle tex_neg = up_tex(u.e);
    const uint64_t S1 = 0x8000800000ull, S2 = 0x8000810000ull;

    // Hold exec in gate while queuing ds_early so HW2 has not committed yet (ds_early_hw2_pending_atomic == 0).
    execGate(u.e, 1);
    ExecConvert ja = {.texture = tex_a, .va = S1, .bytes = 16384};
    const uint32_t at0 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &ja, 1);
    // Call execPromoteDsEarlyHw2(u.e, 1) before HW2 commits (simulating CreateSRV/CopyDescriptors Race A!).
    execPromoteDsEarlyHw2(u.e, 1);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2 = rb_last_ticket(u.d, at0, &hw, w);
    assert(hw == 2u && t_hw2 > 0ull);
    // The next HW0 draw must wait on t_hw2 (mark_vis=1 cleared defer_ds_hw2 before the commit).
    SimpleStream sub_a; init_disp_stream(&sub_a, u.pipe);
    const uint32_t at1 = up_nlog(&u);
    execSubmit(u.e, 0, &sub_a.s);
    assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
    uint32_t hw_a = 99u; uint64_t w_a[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at1, &hw_a, w_a);
    assert(hw_a == 0u && w_a[2] >= t_hw2);

    // Negative control: mark_vis=0 while HW2 is still queued does not advance ds_early_vis_arrival.
    execGate(u.e, 1);
    ExecConvert jn = {.texture = tex_neg, .va = S2, .bytes = 16384};
    const uint32_t at2 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &jn, 1);
    execPromoteDsEarlyHw2(u.e, 0); // mark_vis=0 before the commit
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at2 + 1u, 2000));
    uint32_t hw_n = 99u; uint64_t w_n[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2_n = rb_last_ticket(u.d, at2, &hw_n, w_n);
    assert(hw_n == 2u && t_hw2_n > t_hw2);
    SimpleStream sub_n; init_disp_stream(&sub_n, u.pipe);
    const uint32_t at3 = up_nlog(&u);
    execSubmit(u.e, 0, &sub_n.s);
    assert(wait_log_count_timeout(u.d, at3 + 1u, 2000));
    uint32_t hw_sn = 99u; uint64_t w_sn[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at3, &hw_sn, w_sn);
    assert(hw_sn == 0u && w_sn[2] < t_hw2_n); // proves mark_vis=0 missed the uncommitted HW2 batch.

    up_done(&u);
    env_unpin(p2); env_unpin(p1);
  }

  // 2. A bindless row that is published already (row_pub_arrival != 0) never puts hardware queue 2 off
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192"), p3 = env_pin("XNATIVE_UP_ROWPUB", "1");
    UpEnv u; up_env(&u, 0u);
    ExecHandle root = up_tex(u.e);
    ExecHandle view = up_tex(u.e);
    execObject(view)->view = 1;
    execObject(view)->parent = root;
    // Publish root's bindless row before ds_early upload arrives.
    execMarkRowPublished(u.e, root);
    assert(atomic_load_explicit(&execObject(root)->row_pub_arrival, memory_order_acquire) != 0ull);
    const uint64_t S = 0x8000820000ull;
    ExecConvert j = {.texture = view, .va = S, .bytes = 16384};
    const uint32_t at0 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &j, 1);
    assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2 = rb_last_ticket(u.d, at0, &hw, w);
    assert(hw == 2u && t_hw2 > 0ull);
    // Without calling execPromoteDsEarlyHw2, the very next HW0 draw must wait on t_hw2.
    SimpleStream sub0; init_disp_stream(&sub0, u.pipe);
    const uint32_t at1 = up_nlog(&u);
    execSubmit(u.e, 0, &sub0.s);
    assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
    uint32_t hw0 = 99u; uint64_t w0[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at1, &hw0, w0);
    assert(hw0 == 0u && w0[2] >= t_hw2);
    up_done(&u);
    env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // 2b. The first view of a texture while an early upload commits: 1. CreateSRV calls execPromoteDsEarlyHw2(e, 0) before execMarkRowPublished. 2. A
  // ds_early upload commits on HW2 between the two: flush_batch sees row_pub_arrival == 0, takes ev[2] out of MAINT.sync and notes
  // ds_early_hw2_pending = t_hw2. 3. execMarkRowPublished(e, view) sets row_pub_arrival and, under e->lock, puts ds_early_hw2_pending into
  // MAINT.sync.ev[2] before execViewRow returns. 4. The next HW0 bindless draw must wait on t_hw2. 5. execMarkRowPublished of another texture, and
  // execPromoteDsEarlyHw2(e, 0), while a new unpublished ds_early upload is queued must not raise the global ds_early_vis_arrival: that upload stays
  // out of MAINT.sync.
  {
    EnvPin p1 = env_pin("XNATIVE_UP_HW2", "1"),
           p2 = env_pin("XNATIVE_UP_HW2_MIN_BYTES", "8192"), p3 = env_pin("XNATIVE_UP_ROWPUB", "1");
    UpEnv u; up_env(&u, 0u);
    ExecHandle root = up_tex(u.e);
    ExecHandle view = up_tex(u.e);
    execObject(view)->view = 1;
    execObject(view)->parent = root;

    // Step 1: CreateSRV's call with mark_vis=0, before the row is published.
    execPromoteDsEarlyHw2(u.e, 0);

    // Step 2: a ds_early upload arrives and commits on HW2 before execMarkRowPublished.
    const uint64_t S = 0x8000830000ull;
    ExecConvert j = {.texture = root, .va = S, .bytes = 16384};
    const uint32_t at0 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &j, 1);
    assert(wait_log_count_timeout(u.d, at0 + 1u, 2000));
    uint32_t hw = 99u; uint64_t w[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2 = rb_last_ticket(u.d, at0, &hw, w);
    assert(hw == 2u && t_hw2 > 0ull);
    // Confirm row_pub_arrival is still 0 right before first SRV publication.
    assert(atomic_load_explicit(&execObject(root)->row_pub_arrival, memory_order_acquire) == 0ull);
    assert(atomic_load_explicit(&execObject(view)->row_pub_arrival, memory_order_acquire) == 0ull);

    // Step 3: the view row is published: execMarkRowPublished sets row_pub_arrival on view and root and puts the committed HW2 ticket into
    // MAINT.sync.ev[2].
    execMarkRowPublished(u.e, view);
    assert(atomic_load_explicit(&execObject(view)->row_pub_arrival, memory_order_acquire) != 0ull);
    assert(atomic_load_explicit(&execObject(root)->row_pub_arrival, memory_order_acquire) != 0ull);

    // Step 4: the next HW0 bindless draw must wait on t_hw2.
    SimpleStream sub0; init_disp_stream(&sub0, u.pipe);
    const uint32_t at1 = up_nlog(&u);
    execSubmit(u.e, 0, &sub0.s);
    assert(wait_log_count_timeout(u.d, at1 + 1u, 2000));
    uint32_t hw0 = 99u; uint64_t w0[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at1, &hw0, w0);
    assert(hw0 == 0u && w0[2] >= t_hw2);

    // Step 5: while an unrelated, unpublished ds_early upload is queued, execMarkRowPublished of another texture and execPromoteDsEarlyHw2(u.e, 0)
    // must leave ds_early_vis_arrival alone: that upload stays out of MAINT.sync.
    ExecHandle unpub_tex = up_tex(u.e);
    ExecHandle other_pub = up_tex(u.e);
    execGate(u.e, 1);
    const uint64_t S_unpub = 0x8000840000ull;
    ExecConvert ju = {.texture = unpub_tex, .va = S_unpub, .bytes = 16384};
    const uint32_t at2 = up_nlog(&u);
    execConvertMaintEarlyRo(u.e, &ju, 1);
    execPromoteDsEarlyHw2(u.e, 0);
    execMarkRowPublished(u.e, other_pub);
    execGate(u.e, 0);
    assert(wait_log_count_timeout(u.d, at2 + 1u, 2000));
    uint32_t hw_u = 99u; uint64_t w_u[EXEC_HW_QUEUES] = {0};
    uint64_t t_hw2_u = rb_last_ticket(u.d, at2, &hw_u, w_u);
    assert(hw_u == 2u && t_hw2_u > t_hw2);
    SimpleStream sub1; init_disp_stream(&sub1, u.pipe);
    const uint32_t at3 = up_nlog(&u);
    execSubmit(u.e, 0, &sub1.s);
    assert(wait_log_count_timeout(u.d, at3 + 1u, 2000));
    uint32_t hw1 = 99u; uint64_t w1[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, at3, &hw1, w1);
    assert(hw1 == 0u && w1[2] < t_hw2_u);

    up_done(&u);
    env_unpin(p3); env_unpin(p2); env_unpin(p1);
  }

  // 2b2. A row released while an older item is still queued: when that item is done, the later ticket the device
  // named must stay.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 1 /* manual_complete */);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s1, s2;
    init_disp_stream(&s1, pipe);
    init_disp_stream(&s2, pipe);
    assert(execRowTake(e, 11) == 1);
    execGate(e, 1);
    assert(execSubmit(e, 0, &s1.s) != 0);
    atomic_store_explicit(&d.row_retiring_return_ticket, 2ull, memory_order_release);
    execRowReleaseAfterQueuedGen(e, 11, 42u);
    execGate(e, 0);
    assert(wait_log_count_timeout(&d, 1u, 2000));
    int ms_left = 2000;
    while (execRunningArrival(e) && ms_left-- > 0) usleep(1000);
    assert(!execRunningArrival(e));
    assert(execRowFree(e, 11) == 0); // takes exec's lock: the release is resolved now
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    wait_active_finish_idle(&d);
    execFinish(e);
    if (d.nfreed_rows) fprintf(stderr, "row %u freed at ended=%llu, its patch is in ticket 2\n", d.freed_rows[0], (unsigned long long)execEnded(e));
    assert(d.nfreed_rows == 0u && execRowFree(e, 11) == 0);
    assert(execSubmit(e, 0, &s2.s) != 0);
    assert(wait_log_count_timeout(&d, 2u, 2000));
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    wait_active_finish_idle(&d);
    execFinish(e);
    assert(d.nfreed_rows == 1u && execRowFree(e, 11) == 1);
    execDestroy(e);
  }

  // 2c. dev.row_retiring: patches of a row that are already encoded. When execRowReleaseAfterQueuedGen / execRowRelease retires a row and the device
  // reports a patch encoded in a later ticket T_patch > retire_ticket, dev.row must not clear or free the row until T_patch has ended.
  {
    MockDev d;
    Exec *e = make_exec(&d, 1, 1 /* manual_complete */);
    ExecHandle pipe = make_compute_pipe(e);
    SimpleStream s1, s2;
    init_disp_stream(&s1, pipe);
    init_disp_stream(&s2, pipe);
    assert(execRowTake(e, 11) == 1);
    assert(execRowTake(e, 12) == 1);

    // Ticket 1 commits, then a patch encoded in ticket 2 is reported.
    assert(execSubmit(e, 0, &s1.s) != 0);
    wait_log_count(&d, 1);
    atomic_store_explicit(&d.row_retiring_return_ticket, 2ull, memory_order_release);
    execRowReleaseAfterQueuedGen(e, 11, 42u);
    assert(atomic_load_explicit(&d.row_retiring_calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&d.row_retiring_last_row, memory_order_acquire) == 11u);
    assert(atomic_load_explicit(&d.row_retiring_last_gen, memory_order_acquire) == 42u);

    // Also test explicit execRowRelease(e, 12, 1) with row_retiring returning ticket 2.
    execRowRelease(e, 12, 1ull);
    assert(atomic_load_explicit(&d.row_retiring_calls, memory_order_acquire) == 2u);
    assert(atomic_load_explicit(&d.row_retiring_last_row, memory_order_acquire) == 12u);

    // Only ticket 1 ends: rows 11 and 12 must not retire, for ticket 2 is still in flight.
    execTicketEnded(e, 1, 0, NULL, 0, 0);
    wait_active_finish_idle(&d);
    execFinish(e);
    assert(d.nfreed_rows == 0u);
    assert(execRowFree(e, 11) == 0 && execRowFree(e, 12) == 0);

    // Ticket 2 ends too: now rows 11 and 12 retire.
    assert(execSubmit(e, 0, &s2.s) != 0);
    wait_log_count(&d, 2);
    execTicketEnded(e, 2, 0, NULL, 0, 0);
    wait_active_finish_idle(&d);
    execFinish(e);
    assert(d.nfreed_rows == 2u);
    assert(execRowFree(e, 11) == 1 && execRowFree(e, 12) == 1);

    execDestroy(e);
  }

  printf("PASS test_ds_early_hw2_races\n");
}

// Three shortcuts in exec.c against the long way, through its test hooks (declared here as exec.c defines them; each runs while exec's thread is
// idle, ordered by e->lock). execTestMaintSeqProbe: min_maint_conv_seq_locked (the first CONVERT, or a scan when maint_conv_unsorted) against the
// full scan after every step of a script of MAINT link / promote / pop / boost. execTestUpPrepMatrix / execTestUpPrepEval: up_scoped_req_ex from one
// cached UpScopePrep against without. execTestMapLiveScan: map_live_req's one pass over merged spans against the scan for each map.
uint32_t execTestMaintSeqProbe(Exec *e, const char *script, int neg, uint64_t *out, uint32_t nout);
uint32_t execTestUpPrepMatrix(Exec *e, const ExecConvert *jobs, uint32_t n, uint32_t flags, uint64_t *out, uint32_t nout);
int execTestUpPrepEval(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t *io_tag, uint32_t mode, uint64_t *out, uint32_t nout);
uint32_t execTestMapLiveScan(Exec *e, uint64_t ended, uint64_t committed, const uint64_t *tk, uint32_t ntk,
                             const uint64_t *conv, uint32_t nconv, const uint64_t *maps, uint32_t nmaps,
                             uint32_t neg, uint32_t flags, uint64_t *out);
enum { W23_FB_NONE = 0, W23_FB_VIS = 1, W23_FB_SRC_GPU = 2, W23_FB_ALIAS = 3, W23_FB_OTHER = 4 };   // exec.c's UP_FB_*
enum { W23_LIVE_TK = 15u };   // execTestMapLiveScan's ticket record (exec.c EXEC_TEST_LIVE_TK)
enum { W23_EV_HITS = EXEC_HW_QUEUES + 3u, W23_EV_MISSES = EXEC_HW_QUEUES + 4u, W23_EV_SAVED = EXEC_HW_QUEUES + 5u,
       W23_EV_WAITED = EXEC_HW_QUEUES + 6u, W23_EV_N = EXEC_HW_QUEUES + 7u };   // execTestUpPrepEval's out[]
static uint64_t w23_rng(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static Exec *w23_idle_exec(MockDev **d) {   // an exec with nothing submitted (MAINT empty, no ticket in flight)
  *d = calloc(1, sizeof **d);
  assert(*d);
  return make_exec(*d, EXEC_HW_QUEUES, 1);
}
static void w23_idle_done(MockDev *d, Exec *e) {
  execDrain(e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0);
  execDestroy(e);
  free(d);
}

// (a) min_maint_conv_seq_locked. The expected calls of the fast and the slow path for each script (one call a step), and the flag after the last
// step; every step must equal the full scan (mismatches 0) on both.
typedef struct { const char *script; uint64_t fast, slow, flag; } W23MaintCase;
static void test_exec_opt_min_maint(void) {
  MockDev *d; Exec *e = w23_idle_exec(&d);
  static const W23MaintCase cs[] = {
    {"CCCPCXC", 7, 0, 0},   // tail appends, head pops, a splice of the first CONVERT: in order, fast path only
    {"ZCZCPZP", 7, 0, 0},   // CONVERTs without a maint_seq are skipped by both
    {"rCaCrP", 6, 0, 0},    // a gated ahead non-CONVERT before a CONVERT never breaks the CONVERT order
    {"CCBCB", 5, 0, 0},     // execBoostMaintUploadForTex's split: a copy with the same seq right before it
    {"AAC", 3, 0, 0},       // gated ahead CONVERTs that land at the tail (every earlier item ahead): in order
    {"CCACPC", 3, 3, 0},    // a gated ahead CONVERT before older ones: slow path until it leaves, then fast again
    {"CACAC", 1, 4, 1},     // two out-of-order ahead inserts: still unsorted at the end (the flag stays)
    {"CLG", 2, 1, 1},       // execGate's promotion of an ahead CONVERT appended while the gate was open
    {"CLGPC", 3, 2, 0},     // ... and back to the fast path once it was popped
    {"LCG", 2, 1, 0},       // a promotion that keeps the order: flagged conservatively, the scan clears it
  };
  uint64_t o[5];
  for (size_t k = 0; k < sizeof cs / sizeof cs[0]; k++) {
    const uint32_t rc = execTestMaintSeqProbe(e, cs[k].script, 0, o, 5);
    if (rc != 0 || o[1] != cs[k].fast || o[2] != cs[k].slow || o[3] != strlen(cs[k].script) || o[4] != cs[k].flag) {
      fprintf(stderr, "W23 min_maint '%s': rc %u fast %llu slow %llu steps %llu flag %llu\n", cs[k].script, rc,
              (unsigned long long)o[1], (unsigned long long)o[2], (unsigned long long)o[3], (unsigned long long)o[4]);
      assert(0);
    }
  }
  // The neg harness itself (the flag cleared after every step) adds no mismatch to an in-order script.
  assert(execTestMaintSeqProbe(e, "CCCPCXCB", 1, o, 5) == 0 && o[2] == 0);
  // Random scripts: every step exact; both paths taken.
  static const char alpha[] = "CCCCCAALZraPPPXBG";
  uint64_t seed = 0x9e3779b97f4a7c15ull, fast = 0, slow = 0;
  char script[48];
  for (uint32_t it = 0; it < 4000u; it++) {
    const uint32_t len = 1u + (uint32_t)(w23_rng(&seed) % 40u);
    for (uint32_t k = 0; k < len; k++) script[k] = alpha[w23_rng(&seed) % (sizeof alpha - 1u)];
    script[len] = 0;
    const uint32_t rc = execTestMaintSeqProbe(e, script, 0, o, 5);
    if (rc != 0) { fprintf(stderr, "W23 min_maint fuzz '%s': %u mismatches\n", script, rc); assert(0); }
    fast += o[1]; slow += o[2];
  }
  assert(fast > 0 && slow > 0);
  printf("  W23 min_maint fuzz: 4000 scripts, %llu fast / %llu slow calls, 0 mismatches\n",
         (unsigned long long)fast, (unsigned long long)slow);
  w23_idle_done(d, e);
  printf("PASS test_exec_opt_min_maint\n");
}

// (b) One UpScopePrep per upload item, reused across evaluations (tgt 0 / 2, vis_scope,
// record_stats), bit-identical to the uncached computation; invalidated by a GPU table change (up_prep_gen) and a
// re-derived root handle (the handle set).
static void w23_up_matrix(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t o[8]) {
  const uint32_t mm = execTestUpPrepMatrix(e, jobs, n, 0, o, 8);
  if (mm != 0 || o[0] != 16u || o[1] != 15u || o[2] != 1u) {
    fprintf(stderr, "W23 up_prep matrix: mismatches %u evals %llu hits %llu misses %llu\n", mm,
            (unsigned long long)o[0], (unsigned long long)o[1], (unsigned long long)o[2]);
    assert(0);
  }
}
// The item's root changes between two evaluations of one cached prep (a view re-parented onto p2, whose only in-flight
// link is a HW1 convert's conv_vas entry). Returns 1 when the cached evaluation equals the uncached one (extra: 32 =
// UP_PREP_NEG_ROOT, the handle set kept across the change). *t_cv: the convert's ticket; *w: the uncached HW1 wait.
static int w23_up_prep_root_case(uint32_t extra, uint64_t *t_cv_out, uint64_t *w_out) {
  UpEnv u; up_env(&u, 0);
  ExecHandle p1 = up_tex(u.e), p2 = up_tex(u.e), v = up_tex(u.e);
  execObject(v)->view = 1; execObject(v)->parent = p1;
  const uint32_t at = up_nlog(&u);
  ExecConvert cj = {.texture = p2, .va = 0x8000d00000ull, .bytes = 4096};
  execConvertAsyncOnQueue(u.e, 1, &cj, 1, NULL, NULL);
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  uint32_t hw; const uint64_t t_cv = rb_last_ticket(u.d, at, &hw, NULL);
  assert(hw == 1u && t_cv > u.t_hw1);
  const uint64_t lu = atomic_exchange(&execObject(p2)->last_used_ticket, 0u);   // gate (a) off: conv_vas is the only link
  const ExecConvert jobs[] = {{.texture = v, .va = R11_S, .bytes = 4096}};
  uint64_t tag = 0, o[W23_EV_N];
  assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 0, o, W23_EV_N) == W23_FB_NONE && o[1] < t_cv);   // root p1
  const uint64_t h0 = o[W23_EV_HITS], m0 = o[W23_EV_MISSES];
  execObject(v)->parent = p2;
  const int rc_c = execTestUpPrepEval(u.e, jobs, 1, &tag, extra, o, W23_EV_N);
  const uint64_t w_c = o[1];
  assert(o[W23_EV_HITS] == h0 + 1u && o[W23_EV_MISSES] == m0);   // the same item: a hit (the handle set re-derived)
  const int rc_f = execTestUpPrepEval(u.e, jobs, 1, &tag, 1u, o, W23_EV_N);
  const uint64_t w_f = o[1];
  assert(rc_f == W23_FB_NONE && w_f >= t_cv);
  if (!extra) {   // and back onto p1: rebuilt again, not waited
    execObject(v)->parent = p1;
    assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 0, o, W23_EV_N) == W23_FB_NONE && o[1] < t_cv);
  }
  execObject(v)->parent = p1;
  atomic_store(&execObject(p2)->last_used_ticket, lu);
  up_done(&u);
  if (t_cv_out) *t_cv_out = t_cv;
  if (w_out) *w_out = w_f;
  return rc_c == rc_f && w_c == w_f;
}
// The GPU table changes (here: the mock's range_alias answer, as memGpuSubmitEx would change it) between two
// evaluations of one cached prep. extra 0: begin_ex_map's up_prep_gen bump invalidates it; 16 (UP_PREP_NEG_GEN): the
// stale alias bits are reused. Returns 1 when the cached evaluation equals the uncached one.
static int w23_up_prep_gen_case(uint32_t extra) {
  UpEnv u; r11_env(&u, 0);
  ExecHandle a = up_tex(u.e);
  const ExecConvert jobs[] = {{.texture = a, .va = R11_S, .bytes = 4096}};
  uint64_t tag = 0, o[W23_EV_N];
  assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 0, o, W23_EV_N) == W23_FB_NONE);
  atomic_store(&u.d->range_alias_ret, MEM_RB_HOSTPG);
  const int rc_c = execTestUpPrepEval(u.e, jobs, 1, &tag, 2u | extra, o, W23_EV_N);
  const int rc_f = execTestUpPrepEval(u.e, jobs, 1, &tag, 1u, o, W23_EV_N);
  assert(rc_f == W23_FB_ALIAS);
  up_done(&u);
  return rc_c == rc_f;
}
static void test_exec_opt_up_prep(void) {
  uint64_t o[8], ev[W23_EV_N];
  // (1) MULTI_VA; sub-page, overlapping and out-of-order jobs of two textures plus one on its own page (D). In flight:
  //     the unrelated HW1 dispatch (t_hw1), a HW0 fill inside D (gate B by VA: FIFO for tgt 0, waited for tgt 2) and a
  //     HW1 label through W onto S's physical page (gate B, physical).
  {
    UpEnv u; r11_env(&u, 0);
    ExecHandle a = up_tex(u.e), b = up_tex(u.e);
    uint32_t hw;
    const uint64_t fill = R11_D + 512u, lbl = R11_W + 64u;
    const uint64_t t_fill = r11_writes(&u, 0, 0, &fill, 1, NULL, 0, &hw);
    assert(hw == 0u);
    const uint64_t t_lbl = r11_writes(&u, 1, 1, NULL, 0, &lbl, 1, &hw);
    assert(hw == 1u && t_lbl > t_fill);
    const ExecConvert jobs[] = {
      {.texture = a, .va = R11_S + 1024u, .bytes = 1024}, {.texture = a, .va = R11_S, .bytes = 1024},
      {.texture = b, .va = R11_D, .bytes = 4096},          {.texture = b, .va = R11_S + 2048u, .bytes = 2048},
      {.texture = a, .va = R11_S + 512u, .bytes = 256},
    };
    w23_up_matrix(u.e, jobs, 5, o);
    assert(o[4] == W23_FB_NONE && o[5] == (1u << W23_FB_NONE) && (o[7] & MEM_RB_MULTI_VA) && o[6] > 0u);
    uint64_t tag = 0;
    assert(execTestUpPrepEval(u.e, jobs, 5, &tag, 1u, ev, W23_EV_N) == W23_FB_NONE);   // uncached: the label's HW1 wait
    assert(ev[1] >= t_lbl && ev[W23_EV_SAVED] + ev[W23_EV_WAITED] > 0u);
    const uint64_t r0 = ev[0], r1 = ev[1], r2 = ev[2], sv = ev[W23_EV_SAVED], wt = ev[W23_EV_WAITED];
    assert(execTestUpPrepEval(u.e, jobs, 5, &tag, 0u, ev, W23_EV_N) == W23_FB_NONE);   // cached (cold), then warm
    assert(ev[0] == r0 && ev[1] == r1 && ev[2] == r2 && ev[W23_EV_SAVED] == sv && ev[W23_EV_WAITED] == wt);
    const uint64_t h0 = ev[W23_EV_HITS];
    assert(execTestUpPrepEval(u.e, jobs, 5, &tag, 4u, ev, W23_EV_N) == W23_FB_NONE);   // record_stats 0
    assert(ev[W23_EV_HITS] == h0 + 1u && ev[0] == r0 && ev[1] == r1 && ev[2] == r2);
    assert(ev[W23_EV_SAVED] == 0u && ev[W23_EV_WAITED] == 0u);
    up_done(&u);
  }
  // (2) vis: a UAV texture among the jobs: vis_scope 0 falls back (VIS), vis_scope 1 is scoped.
  {
    UpEnv u; up_env(&u, 0);
    ExecHandle a = up_tex(u.e), c = up_tex(u.e);
    execObject(c)->usage = 3u;
    const ExecConvert jobs[] = {{.texture = a, .va = R11_S, .bytes = 4096}, {.texture = c, .va = R11_D, .bytes = 4096}};
    w23_up_matrix(u.e, jobs, 2, o);
    assert((o[5] & (1u << W23_FB_VIS)) && o[5] != (1u << W23_FB_VIS));
    up_done(&u);
  }
  // (3) alias fallbacks: a range outside mem, and a MULTI_VA run past UP_PAGES_CAP distinct physical pages (pg_fb).
  {
    UpEnv u; up_env(&u, 0);
    atomic_store(&u.d->range_alias_ret, MEM_RB_OUTSIDE);
    ExecHandle a = up_tex(u.e);
    const ExecConvert jobs[] = {{.texture = a, .va = R11_S, .bytes = 4096}, {.texture = a, .va = R11_S + 8192u, .bytes = 64}};
    w23_up_matrix(u.e, jobs, 2, o);
    assert(o[5] == (1u << W23_FB_ALIAS) && (o[7] & MEM_RB_OUTSIDE));
    up_done(&u);
  }
  {
    UpEnv u; up_env(&u, 0);
    atomic_store(&u.d->range_alias_ret, MEM_RB_MULTI_VA);
    ExecHandle a = up_tex(u.e);
    ExecConvert *jobs = calloc(1030u, sizeof *jobs);
    assert(jobs);
    for (uint32_t k = 0; k < 1030u; k++) jobs[k] = (ExecConvert){.texture = a, .va = 0x8020000000ull + (uint64_t)k * MEM_PAGE, .bytes = 4096u};
    w23_up_matrix(u.e, jobs, 1030u, o);
    assert(o[5] == (1u << W23_FB_ALIAS));
    free(jobs);
    up_done(&u);
  }
  // (4) up_prep_gen: a GPU table change between evaluations re-derives the alias bits (and pages).
  assert(w23_up_prep_gen_case(0));
  {
    UpEnv u; r11_env(&u, 0);
    ExecHandle a = up_tex(u.e);
    const ExecConvert jobs[] = {{.texture = a, .va = R11_S, .bytes = 4096}};
    uint64_t tag = 0;
    assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 0, ev, W23_EV_N) == W23_FB_NONE);
    const uint64_t h0 = ev[W23_EV_HITS], m0 = ev[W23_EV_MISSES];
    assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 0, ev, W23_EV_N) == W23_FB_NONE);
    assert(ev[W23_EV_HITS] == h0 + 1u && ev[W23_EV_MISSES] == m0);   // same item, same table: reused
    assert(execTestUpPrepEval(u.e, jobs, 1, &tag, 2u, ev, W23_EV_N) == W23_FB_NONE);
    assert(ev[W23_EV_MISSES] == m0 + 1u);                               // a table change: recomputed
    uint64_t tag2 = 0;
    assert(execTestUpPrepEval(u.e, jobs, 1, &tag2, 0, ev, W23_EV_N) == W23_FB_NONE && tag2 != tag);
    assert(ev[W23_EV_MISSES] == m0 + 2u);                               // another item (conv_tag): recomputed
    up_done(&u);
  }
  // (5) a re-derived root handle rebuilds the handle set (the convert into the new root is waited on).
  uint64_t t_cv = 0, w = 0;
  assert(w23_up_prep_root_case(0, &t_cv, &w) && w >= t_cv);
  printf("PASS test_exec_opt_up_prep\n");
}

// (c) map_live_req's scan (every conv_vas entry and in-flight ticket once, against the sorted, merged edited spans) gives the same fallback and the
// same request as a scan for each map.
static void w23_tk(uint64_t *r, uint64_t t, uint32_t hw, uint32_t state, uint32_t nrw, const uint64_t *lo,
                   const uint64_t *hi, uint32_t nlbl, const uint64_t *lbl) {
  memset(r, 0, W23_LIVE_TK * sizeof *r);
  r[0] = t; r[1] = hw; r[2] = state; r[3] = nrw; r[12] = nlbl;
  for (uint32_t k = 0; k < nrw && k < 4u; k++) { r[4u + k] = lo[k]; r[8u + k] = hi[k]; }
  for (uint32_t k = 0; k < nlbl && k < 2u; k++) r[13u + k] = lbl[k];
}
static uint32_t w23_live(Exec *e, const uint64_t *tk, uint32_t ntk, const uint64_t *cv, uint32_t ncv,
                         const uint64_t *maps, uint32_t nmaps, uint32_t neg, uint32_t flags, uint64_t out[9]) {
  return execTestMapLiveScan(e, 200, 220, tk, ntk, cv, ncv, maps, nmaps, neg, flags, out);   // ended 200, committed 220
}
// Disjoint edited ranges {[B, B + P), [B + 2P, B + 3P)}: a HW1 writer in the gap, a HW2 label in the second range.
// flags 1 (planted): the spans bridge the gap. Returns 1 when the scan joined exactly the label.
static int w23_live_gap_case(uint32_t flags) {
  MockDev *d; Exec *e = w23_idle_exec(&d);
  const uint64_t B = 0x8040000000ull, P = MEM_PAGE;
  const uint64_t maps[] = {B + 2u * P, 1, B, 1};   // unsorted on purpose
  const uint64_t lo = B + P + 4096u, hi = lo + 4096u, lb = B + 2u * P + 64u;
  uint64_t tk[2 * W23_LIVE_TK], out[9];
  w23_tk(tk, 205, 2, 1, 1, &lo, &hi, 0, NULL);
  w23_tk(tk + W23_LIVE_TK, 210, 3, 1, 0, NULL, NULL, 1, &lb);
  const uint32_t rc = w23_live(e, tk, 2, NULL, 0, maps, 2, 0, flags, out);
  w23_idle_done(d, e);
  return rc == 0 && out[1] == 0 && out[5] == 0 && out[6] == 0 && out[7] == 210 && out[2 + 2] == 210 && out[3] == 0;
}
static void test_exec_opt_map_live(void) {
  MockDev *d; Exec *e = w23_idle_exec(&d);
  const uint64_t B = 0x8040000000ull, P = MEM_PAGE;
  uint64_t tk[64 * W23_LIVE_TK], cv[3 * 64], out[9];
  // (1) disjoint spans: the gap writer is not joined, the label in the second range is (and 2 spans).
  assert(w23_live_gap_case(0));
  // (2) overlapping, duplicate and abutting ranges merge into [B, B + 4P): its last 8 bytes are edited, B + 4P is not.
  {
    const uint64_t maps[] = {B + P, 2, B, 2, B, 2, B + 3u * P, 1};
    const uint64_t lo0 = B + 4u * P - 8u, hi0 = B + 4u * P, lo1 = B + 4u * P, hi1 = lo1 + 8u;
    w23_tk(tk, 207, 2, 1, 1, &lo0, &hi0, 0, NULL);
    w23_tk(tk + W23_LIVE_TK, 208, 3, 1, 1, &lo1, &hi1, 0, NULL);
    assert(w23_live(e, tk, 2, NULL, 0, maps, 4, 0, 0, out) == 0);
    assert(out[8] == 1 && out[1] == 0 && out[6] == 207 && out[7] == 0);
  }
  // (3) va 0 is a real range; no pages / va UINT64_MAX are empty; a range saturating at UINT64_MAX is kept.
  {
    const uint64_t maps[] = {B, 0, UINT64_MAX, 1, 0, 1, UINT64_MAX - 100u, 1};
    const uint64_t l0 = 0, l1 = UINT64_MAX - 50u, l2 = B;
    w23_tk(tk, 203, 2, 1, 0, NULL, NULL, 1, &l0);
    w23_tk(tk + W23_LIVE_TK, 204, 3, 1, 0, NULL, NULL, 1, &l1);
    w23_tk(tk + 2u * W23_LIVE_TK, 206, 1, 1, 0, NULL, NULL, 1, &l2);   // B: only a no-pages range names it
    assert(w23_live(e, tk, 3, NULL, 0, maps, 4, 0, 0, out) == 0);
    assert(out[8] == 2 && out[1] == 0 && out[5] == 0 && out[6] == 203 && out[7] == 204);
  }
  // (4) an AS build's "anything" span [0, UINT64_MAX) is joined; an unassigned writer of an edited range falls back,
  //     a disjoint one does not.
  {
    const uint64_t maps[] = {B, 1};
    const uint64_t lo = 0, hi = UINT64_MAX, in = B + 8u, far = B + 9u * P;
    w23_tk(tk, 206, 2, 1, 1, &lo, &hi, 0, NULL);
    w23_tk(tk + W23_LIVE_TK, 209, 0, 1, 0, NULL, NULL, 1, &far);
    assert(w23_live(e, tk, 2, NULL, 0, maps, 1, 0, 0, out) == 0 && out[1] == 0 && out[6] == 206);
    w23_tk(tk + W23_LIVE_TK, 209, 0, 1, 0, NULL, NULL, 1, &in);
    assert(w23_live(e, tk, 2, NULL, 0, maps, 1, 0, 0, out) == 0 && out[0] == 1 && out[1] == 1);
  }
  // (5) conv_vas: an in-flight convert of an edited range is joined (not with EXEC_UP_NEG_P2_LIVE_CONV); one past
  //     committed falls back; ended ones and ones not in flight are skipped; a raw writer is not joined with _RW.
  {
    const uint64_t maps[] = {B + 4u * P, 2, B, 1};
    const uint64_t lo = B + 5u * P, hi = lo + 64u;
    w23_tk(tk, 209, 2, 1, 0, NULL, NULL, 0, NULL);       // the convert's ticket (HW1)
    w23_tk(tk + W23_LIVE_TK, 211, 2, 2, 0, NULL, NULL, 0, NULL);   // done (state 2)
    w23_tk(tk + 2u * W23_LIVE_TK, 212, 3, 1, 1, &lo, &hi, 0, NULL);   // a HW2 raw writer
    const uint64_t c1[] = {B + P / 2u, 4096, 209, B, 64, 150, B, 64, 211, B + 3u * P, 4096, 230};
    assert(w23_live(e, tk, 3, c1, 4, maps, 2, 0, 0, out) == 0 && out[0] == 0 && out[6] == 209 && out[7] == 212);
    assert(w23_live(e, tk, 3, c1, 4, maps, 2, EXEC_UP_NEG_P2_LIVE_CONV, 0, out) == 0 && out[6] == 0 && out[7] == 212);
    assert(w23_live(e, tk, 3, c1, 4, maps, 2, EXEC_UP_NEG_P2_LIVE_RW, 0, out) == 0 && out[6] == 209 && out[7] == 0);
    const uint64_t c2[] = {B + 4u * P + 8u, 8, 231};   // past committed, inside an edited range
    assert(w23_live(e, tk, 3, c2, 1, maps, 2, 0, 0, out) == 0 && out[0] == 1 && out[1] == 1);
  }
  // (6) > 16 ranges (qsort): 40 disjoint pages in reverse order; writers in every gap are skipped, one inside is joined.
  {
    uint64_t maps[2 * 40];
    for (uint32_t k = 0; k < 40u; k++) { maps[2u * k] = B + (uint64_t)(39u - k) * 2u * P; maps[2u * k + 1u] = 1; }
    uint32_t n = 0;
    for (uint32_t k = 0; k < 19u; k++, n++) {   // tickets 201..219 (HW1), one per gap
      const uint64_t l = B + (2u * k + 1u) * P + 8u * k;
      w23_tk(tk + n * W23_LIVE_TK, 201u + n, 2, 1, 0, NULL, NULL, 1, &l);
    }
    const uint64_t in = B + 38u * P + 4088u;   // inside range 19: ticket 220 (HW2)
    w23_tk(tk + n * W23_LIVE_TK, 201u + n, 3, 1, 0, NULL, NULL, 1, &in); n++;
    assert(w23_live(e, tk, n, NULL, 0, maps, 40, 0, 0, out) == 0);
    assert(out[8] == 40 && out[1] == 0 && out[6] == 0 && out[7] == 220u);
  }
  // (7) random in-flight windows, conv_vas and map runs (unaligned, overlapping, empty, va 0, near UINT64_MAX, > 16
  // ranges, both neg masks): the scan equals the reference every time.
  uint64_t seed = 0x2545f4914f6cdd1dull, n_fb = 0, n_join = 0, n_any = 0;
  for (uint32_t it = 0; it < 3000u; it++) {
    const uint64_t win = (w23_rng(&seed) & 1u) ? 4u : 40u;   // small windows make "nothing joined" common too
    const uint64_t ended = 1000u + w23_rng(&seed) % 64u, committed = ended + 1u + w23_rng(&seed) % win;
    const uint64_t base = 0x8040000000ull;
    #define W23_VA() (w23_rng(&seed) % 23u == 0 ? (w23_rng(&seed) & 1u ? 0u : UINT64_MAX - w23_rng(&seed) % (2u * P)) \
                       : base + (w23_rng(&seed) % 24u) * P + (w23_rng(&seed) % 3u == 0 ? w23_rng(&seed) % P : 0u))
    static const uint64_t sz[] = {0, 8, 64, 4096, MEM_PAGE, 3u * MEM_PAGE, MEM_PAGE - 8u, 17u * MEM_PAGE};
    uint32_t ntk = 0;
    for (uint64_t t = ended + 1u; t <= committed && ntk < 64u; t++) {
      if (w23_rng(&seed) % 4u == 0) continue;   // a slot left as the idle exec has it (state 0: not in flight)
      const uint32_t hw = w23_rng(&seed) % 16u == 0 ? 0u : 1u + (uint32_t)(w23_rng(&seed) % EXEC_HW_QUEUES);
      const uint32_t st = w23_rng(&seed) % 8u == 0 ? 2u : 1u;
      const uint32_t nrw = (uint32_t)(w23_rng(&seed) % 5u), nl = (uint32_t)(w23_rng(&seed) % 3u);
      uint64_t lo[4], hi[4], lb[2];
      for (uint32_t r = 0; r < nrw; r++) {
        if (w23_rng(&seed) % 40u == 0) { lo[r] = 0; hi[r] = UINT64_MAX; continue; }
        lo[r] = W23_VA();
        const uint64_t b = sz[w23_rng(&seed) % 8u];
        hi[r] = b > UINT64_MAX - lo[r] ? UINT64_MAX : lo[r] + b;
      }
      for (uint32_t r = 0; r < nl; r++) lb[r] = W23_VA();
      w23_tk(tk + ntk * W23_LIVE_TK, t, hw, st, nrw, lo, hi, nl, lb);
      ntk++;
    }
    const uint32_t ncv = (uint32_t)(w23_rng(&seed) % 13u);
    for (uint32_t c = 0; c < ncv; c++) {
      cv[3u * c] = W23_VA(); cv[3u * c + 1u] = sz[w23_rng(&seed) % 8u];
      const uint64_t r = w23_rng(&seed) % 16u;
      cv[3u * c + 2u] = r == 0 ? committed + 1u + w23_rng(&seed) % 4u : r == 1 ? ended - w23_rng(&seed) % 4u
                                                                       : ended + 1u + w23_rng(&seed) % (committed - ended);
    }
    uint64_t maps[2 * 64];
    const uint32_t nm = w23_rng(&seed) % 6u == 0 ? 17u + (uint32_t)(w23_rng(&seed) % 48u) : 1u + (uint32_t)(w23_rng(&seed) % 8u);
    for (uint32_t j = 0; j < nm; j++) { maps[2u * j] = W23_VA(); maps[2u * j + 1u] = w23_rng(&seed) % 4u; }
    #undef W23_VA
    static const uint32_t negs[] = {0, 0, 0, EXEC_UP_NEG_P2_LIVE_CONV, EXEC_UP_NEG_P2_LIVE_RW};
    const uint32_t neg = negs[w23_rng(&seed) % 5u];
    const uint32_t rc = execTestMapLiveScan(e, ended, committed, tk, ntk, cv, ncv, maps, nm, neg, 0, out);
    if (rc != 0) {
      fprintf(stderr, "W23 map_live fuzz #%u: fb %llu/%llu req [%llx %llx %llx] / [%llx %llx %llx] nsp %llu\n", it,
              (unsigned long long)out[0], (unsigned long long)out[1], (unsigned long long)out[2], (unsigned long long)out[3],
              (unsigned long long)out[4], (unsigned long long)out[5], (unsigned long long)out[6], (unsigned long long)out[7],
              (unsigned long long)out[8]);
      assert(0);
    }
    if (out[0]) n_fb++;
    else if (out[5] | out[6] | out[7]) n_join++;
    n_any++;
  }
  assert(n_fb > 50u && n_join > 50u && n_any - n_fb - n_join > 50u);
  printf("  W23 map_live fuzz: %llu windows (%llu fallback, %llu joined, %llu none), inverted == reference\n",
         (unsigned long long)n_any, (unsigned long long)n_fb, (unsigned long long)n_join,
         (unsigned long long)(n_any - n_fb - n_join));
  w23_idle_done(d, e);
  printf("PASS test_exec_opt_map_live\n");
}
// --neg: each shortcut without its key step must break (5 faults).
static int w23_neg_controls(void) {
  int caught = 0;
  MockDev *d; Exec *e = w23_idle_exec(&d);
  uint64_t o[5];
  // Positive precondition: the same scripts are exact with the flag maintained.
  const int pos = execTestMaintSeqProbe(e, "CCAC", 0, o, 5) == 0 && execTestMaintSeqProbe(e, "CLG", 0, o, 5) == 0;
  if (pos && execTestMaintSeqProbe(e, "CCAC", 1, o, 5) > 0) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W23 1/5]: min_maint_fast_path_without_unsorted_flag_on_gated_ahead_insert\n"); caught++;
  }
  if (pos && execTestMaintSeqProbe(e, "CLG", 1, o, 5) > 0) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W23 2/5]: min_maint_fast_path_without_unsorted_flag_on_gate_promotion\n"); caught++;
  }
  w23_idle_done(d, e);
  if (w23_up_prep_gen_case(0) && !w23_up_prep_gen_case(16u)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W23 3/5]: up_prep_reused_across_gpu_table_change\n"); caught++;
  }
  if (w23_up_prep_root_case(0, NULL, NULL) && !w23_up_prep_root_case(32u, NULL, NULL)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W23 4/5]: up_prep_handle_set_kept_across_root_change\n"); caught++;
  }
  if (w23_live_gap_case(0) && !w23_live_gap_case(1u)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W23 5/5]: map_live_spans_bridged_across_gap\n"); caught++;
  }
  return caught;
}

// exec.c and exec_maps_hold.h: the bounded wait of a held guest unmap that a remap of its VA flushed before its epoch was met, with its HW0 shadow
// rows; and fresh requests of any size that share one edit ticket. Both run over the MockGpt page table, so what a lost or misplaced edit does to it
// is checked, not only which waits were asked for.
typedef struct { uint64_t t, arr; uint8_t hw, ended, edit; uint64_t w[EXEC_HW_QUEUES]; } W27Tk;
typedef struct {
  TqEnv u; MockGpt *g; XnMapsHold h; R19eHost host;
  SimpleStream *s; uint32_t ns; ExecHandle tex[2];
  W27Tk tk[1024]; uint32_t ntk;          // every logged ticket, in log order (tk[k] is u.d->log[k])
  uint32_t ref[GPT_PAGES], next_page;    // the table the guest's calls produce, in call order
} W27Env;
enum { W27_STREAMS = 256 };
static MockGpt *gpt_new(uint32_t mapped, uint32_t *ref) {   // VA pages [0, mapped) show physical pages 1000 + k
  MockGpt *g = calloc(1, sizeof *g);
  assert(g);
  for (uint32_t k = 0; k < GPT_PAGES; k++) { ref[k] = k < mapped ? 1000u + k : MEM_NONE; atomic_store(&g->cur[k], ref[k]); }
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = g; pthread_mutex_unlock(&g_mem.mu);
  return g;
}
static uint64_t gpt_va(uint32_t at) { return GPT_BASE + (uint64_t)at * MEM_PAGE; }
static uint32_t gpt_diff(MockGpt *g, const uint32_t *ref) {
  uint32_t n = 0;
  for (uint32_t k = 0; k < GPT_PAGES; k++) n += atomic_load(&g->cur[k]) != ref[k];
  return n;
}
// Registers what was logged since the last call.
static void w27_reg_locked(W27Env *v, uint64_t arr, int edit) {
  for (; v->ntk < v->u.d->nlog; v->ntk++) {
    assert(v->ntk < 1024u);
    const TicketRec *r = &v->u.d->log[v->ntk];
    W27Tk *k = &v->tk[v->ntk];
    *k = (W27Tk){.t = r->ticket, .arr = arr, .hw = (uint8_t)r->hw, .edit = (uint8_t)edit};
    memcpy(k->w, r->wait_ev, sizeof k->w);
  }
}
static void w27_sync(W27Env *v, uint32_t want, uint64_t arr, int edit) {   // waits until `want` tickets are logged
  assert(wait_log_count_timeout(v->u.d, want, 5000));
  pthread_mutex_lock(&v->u.d->mu); w27_reg_locked(v, arr, edit); pthread_mutex_unlock(&v->u.d->mu);
}
static void w27_env(W27Env *v, uint32_t neg) {
  memset(v, 0, sizeof *v);
  tq_env(&v->u, 0);
  execTestMapsFoldNeg(v->u.e, neg);
  v->g = gpt_new(512, v->ref);
  v->next_page = 100000u;
  v->s = calloc(W27_STREAMS, sizeof *v->s);
  assert(v->s);
  v->tex[0] = make_tex(v->u.e); v->tex[1] = make_tex(v->u.e);
  v->host.e = v->u.e;
  xnMapsHoldInit(&v->h, v->u.e, r19e_send, &v->host);
  w27_sync(v, 1, 1, 0);
  v->tk[0].ended = 1;
}
static void w27_end(W27Env *v, uint64_t t) {
  for (uint32_t k = 0; k < v->ntk; k++) {
    if (v->tk[k].t != t) continue;
    assert(!v->tk[k].ended);
    v->tk[k].ended = 1;
    if (v->tk[k].hw == 0u) {   // HW0's own event: it may be ahead of the contiguous frontier (execEnded)
      pthread_mutex_lock(&v->u.d->mu);
      v->u.d->use_hw0_done_override = 1; v->u.d->hw0_done_override = t;
      pthread_mutex_unlock(&v->u.d->mu);
    }
    execTicketEnded(v->u.e, t, 0, NULL, 0, 0);
    return;
  }
  assert(!"unknown ticket");
}
// Ends everything and destroys. twice / unexported: the model's own violations (0 unless a negative control runs).
static void w27_done(W27Env *v) {
  MockDev *d = v->u.d;
  // From here a new ticket ends in its own commit; the ones logged before end below.
  pthread_mutex_lock(&d->mu);
  d->manual_complete = 0; d->use_hw0_done_override = 0;
  w27_reg_locked(v, 0, 0);
  pthread_mutex_unlock(&d->mu);
  for (uint32_t k = 0; k < v->ntk; k++) if (!v->tk[k].ended) execTicketEnded(v->u.e, v->tk[k].t, 0, NULL, 0, 0);
  execDrain(v->u.e);
  assert(!d->dag_violation && !d->monotonic_violation && d->fault_msg[0] == 0 && !v->g->twice);
  xnMapsHoldDestroy(&v->h);
  execDestroy(v->u.e);
  g_mem.gpt = NULL;
  free(d); free(v->g); free(v->s);
}
// One item on title queue q (HW q) as its own ticket, in flight. Returns the ticket.
static uint64_t w27_work(W27Env *v, uint32_t q) {
  const uint32_t at = v->ntk;
  assert(v->ns < W27_STREAMS);
  SimpleStream *s = &v->s[v->ns++];
  if (q == 2u) init_copy_stream(s, v->tex[0], v->tex[1], EXEC_COPY_TEXTURE); else init_disp_stream(s, v->u.pipe);
  assert(execSubmit(v->u.e, q, &s->s) != 0);
  w27_sync(v, at + 1u, execArrivals(v->u.e), 0);
  assert(v->ntk == at + 1u && v->tk[at].hw == q);
  return v->tk[at].t;
}
static uint64_t w27_writeback(W27Env *v, uint32_t pg) {   // a tracked HW1 writer of VA page pg
  const uint32_t at = v->ntk;
  const ExecConvert wb = {.texture = v->tex[0], .va = gpt_va(pg), .bytes = 4096, .to_title = 1};
  execConvertAsyncOnQueue(v->u.e, 1, &wb, 1, NULL, NULL);
  w27_sync(v, at + 1u, execArrivals(v->u.e), 0);
  assert(v->ntk == at + 1u && v->tk[at].hw == 1u);
  return v->tk[at].t;
}
// The guest unmaps [pg, pg + n): held (the host's rt_phys_unmap path). Returns A.
static uint64_t w27_hold(W27Env *v, uint32_t pg, uint32_t n, uint64_t pres) {
  XnMapsHoldItem *it = calloc(1, sizeof *it);
  const ExecMap m = {gpt_va(pg), 0, n};
  assert(it && xnMapsHoldItemInit(it, &m, 1, n, NULL));
  const uint64_t A = execArrivals(v->u.e);
  xnMapsHoldLock(&v->h);
  assert(xnMapsHoldAppendLocked(&v->h, it, pres));
  xnMapsHoldUnlock(&v->h);
  for (uint32_t k = 0; k < n; k++) v->ref[pg + k] = MEM_NONE;
  return A;
}
typedef struct { uint64_t t, hw0_wait, hw0_cov, waited[EXEC_HW_QUEUES]; int mode; } W27Ed;
static W27Ed w27_ed(W27Env *v, uint64_t t) {   // what mem and HW0 had when ticket t's edit was applied
  W27Ed r = {.mode = -1};
  pthread_mutex_lock(&g_mem.mu);
  for (uint32_t k = 0; k < v->g->ned; k++) {
    // HW0 runs in order: an earlier edit's HW0 drain is behind this one too.
    const uint64_t cov = v->g->ed[k].mode == MEM_HW0_DRAIN_FULL ? v->g->ed[k].ticket - 1u : v->g->ed[k].hw0_wait;
    if (v->g->ed[k].ticket <= t && v->g->ed[k].mode != MEM_HW0_DRAIN_NONE && cov > r.hw0_cov) r.hw0_cov = cov;
    if (v->g->ed[k].ticket != t) continue;
    r.t = t; r.mode = v->g->ed[k].mode; r.hw0_wait = v->g->ed[k].hw0_wait;
    memcpy(r.waited, v->g->ed[k].waited, sizeof r.waited);
  }
  pthread_mutex_unlock(&g_mem.mu);
  assert(r.mode >= 0);
  return r;
}
// In-flight title tickets with an item that arrived <= A which the edit is not behind on the GPU.
static uint32_t w27_uncovered(const W27Env *v, uint64_t A, const W27Ed *ed) {
  uint32_t n = 0;
  for (uint32_t k = 0; k < v->ntk; k++) {
    const W27Tk *t = &v->tk[k];
    if (t->ended || t->edit || t->t >= ed->t || t->arr > A) continue;
    n += (t->hw == 0u ? ed->hw0_cov : ed->waited[t->hw]) < t->t;
  }
  return n;
}
// A remap of VA page pg conflicts with a held unmap: flushed (rt_cpm_wait_va). Returns 1 when it went out proven.
static int w27_flush(W27Env *v, uint32_t pg, W27Ed *ed) {
  const uint32_t at = v->ntk, p0 = atomic_load(&v->host.proven);
  const uint64_t lo = gpt_va(pg), hi = lo + MEM_PAGE;
  assert(xnMapsHoldFlushVa(&v->h, &lo, &hi, 1) == 1u);
  w27_sync(v, at + 1u, UINT64_MAX, 1);
  assert(v->ntk == at + 1u && v->tk[at].hw == 0u);
  *ed = w27_ed(v, v->tk[at].t);
  return atomic_load(&v->host.proven) != p0;
}
static uint64_t w27_remap(W27Env *v, uint32_t pg) {   // the guest maps a new page at pg
  const uint32_t at = v->ntk;
  const ExecMap m = {gpt_va(pg), 0, 1};
  v->ref[pg] = v->next_page++;
  assert(execMapAsync(v->u.e, &m, 1, &v->ref[pg], 1, NULL, NULL));
  w27_sync(v, at + 1u, UINT64_MAX, 1);
  assert(v->ntk == at + 1u && v->tk[at].hw == 0u);
  return v->tk[at].t;
}
// Property (1: holds): a conflict-flushed unmap is behind the HW1 and HW0 work the guest queued before its call.
static int w27_bound_covers_prior(uint32_t neg) {
  W27Env *v = malloc(sizeof *v); assert(v);
  w27_env(v, neg);
  W27Ed ed;
  (void)w27_work(v, 1); (void)w27_work(v, 0);
  const uint64_t A = w27_hold(v, 3, 1, 0);
  (void)w27_work(v, 1);   // keeps the frozen epoch open
  assert(!w27_flush(v, 3, &ed));
  const int ok = w27_uncovered(v, A, &ed) == 0u;
  (void)w27_remap(v, 3);
  assert(gpt_diff(v->g, v->ref) == 0u);
  w27_done(v); free(v);
  return ok;
}
// Property (1: holds): the remap of a held VA survives (its page is what the table shows once everything ran).
static int w27_remap_survives(uint32_t neg_hold) {
  W27Env *v = malloc(sizeof *v); assert(v);
  w27_env(v, 0);
  (void)w27_work(v, 1);
  (void)w27_hold(v, 3, 1, 0);
  (void)w27_work(v, 1);
  const uint64_t lo = gpt_va(3), hi = lo + MEM_PAGE;
  const uint32_t at = v->ntk;
  atomic_store(&v->h.neg, neg_hold);
  const uint32_t sent = xnMapsHoldFlushVa(&v->h, &lo, &hi, 1);
  atomic_store(&v->h.neg, 0u);
  w27_sync(v, at + sent, UINT64_MAX, 1);
  (void)w27_remap(v, 3);
  const uint32_t at2 = v->ntk, late = xnMapsHoldFlushAll(&v->h, EXEC_MEP_WHY_EXIT);
  w27_sync(v, at2 + late, UINT64_MAX, 1);
  const int ok = gpt_diff(v->g, v->ref) == 0u;
  w27_done(v); free(v);
  return ok;
}
static void w27_stats(W27Env *v, ExecMapsFoldStats *f, ExecP2Stats *ps) { execMapsFoldStats(v->u.e, f); execP2Stats(v->u.e, ps); }
static uint32_t w27_page_one(void *self, uint64_t va) { (void)self; (void)va; return 1u; }
static int w27_noop_send(void *host, XnMapsHoldItem *it, int proven) {   // a send that never reaches execMapAsyncEpoch
  (void)proven;
  *(XnMapsHoldItem **)host = it;
  return 0;
}
static void test_fold_wait(void) {
  W27Env *v = malloc(sizeof *v); assert(v);
  W27Ed ed; ExecMapsFoldStats f; ExecP2Stats ps;
  const ExecMapsShadowRow *b;
  {  // (1) Prior and newer work in flight on all three queues: exactly the prior tickets are waited for.
    w27_env(v, 0);
    const uint64_t p0 = w27_work(v, 0), p1 = w27_work(v, 1), p2 = w27_work(v, 2);
    const uint64_t A = w27_hold(v, 3, 2, 0);
    const uint64_t n0 = w27_work(v, 0), n1 = w27_work(v, 1), n2 = w27_work(v, 2);
    assert(!w27_flush(v, 4, &ed) && w27_uncovered(v, A, &ed) == 0u);
    assert(ed.mode == MEM_HW0_DRAIN_WAIT && ed.hw0_wait == p0 && ed.waited[1] == p1 && ed.waited[2] == p2);
    assert(n0 > p0 && n1 > p1 && n2 > p2);
    w27_stats(v, &f, &ps);
    assert(f.fold_applied == 1u && f.fold_hw0_skipped == 1u && f.fold_full_avoided == 0u && f.fold_fallback == 0u);
    assert(ps.full_turn_drain == 0u && ps.precise_hw0_wait == 1u && ps.maps_live_noprov == 0u);
    b = &f.shadow[XN_SH_BOUND];
    assert(b->runs == 1u && b->hw0_tk == 2u && b->hw0_skip == 1u && b->hw0_narrower == 1u && !b->hw0_free && !b->no_wait);
    b = &f.shadow[XN_SH_BOUND_EXACT];
    assert(b->runs == 1u && b->hw0_tk == 2u && b->hw0_skip == 2u && b->hw0_free == 1u && b->no_wait == 1u);
    // The remap is fresh by then: it joins nothing newer either, and later HW1 work is behind both edits.
    const uint64_t tr = w27_remap(v, 3);
    const W27Ed er = w27_ed(v, tr);
    assert(er.mode == MEM_HW0_DRAIN_NONE && er.waited[1] == p1 && er.waited[2] == p2);
    (void)w27_work(v, 1);
    assert(v->tk[v->ntk - 1u].w[0] >= tr && gpt_diff(v->g, v->ref) == 0u);
    w27_done(v);
  }
  {  // [MAPS_EARLY]: exec counts what the hold tells it of a send, and marks its ticket for the device.
    w27_env(v, 0);
    v->h.page_at = w27_page_one;
    (void)w27_work(v, 0);
    (void)w27_hold(v, 3, 2, 0);
    assert(!w27_flush(v, 4, &ed) && g_exec_early_edit == (ed.t << 2 | 1u));
    XnMapsHoldItem *it = calloc(1, sizeof *it);
    const ExecMap two[2] = {{gpt_va(6), 0, 1}, {gpt_va(8), 1, 1}};
    assert(it && xnMapsHoldItemInit(it, two, 2, 2, NULL));
    it->has_pg = 1; it->pg_min = 1; it->pg_max = 9;
    (void)w27_work(v, 0);
    xnMapsHoldLock(&v->h);
    assert(xnMapsHoldAppendLocked(&v->h, it, 0));
    xnMapsHoldUnlock(&v->h);
    v->ref[6] = v->ref[8] = MEM_NONE;
    const uint32_t at = v->ntk;
    assert(xnMapsHoldFlushPages(&v->h, 5, 1) == 1u);
    w27_sync(v, at + 1u, UINT64_MAX, 1);
    assert(g_exec_early_edit == (v->tk[at].t << 2 | 2u));
    w27_stats(v, &f, &ps);
    assert(f.early_runs[0] == 1u && f.early_waited[0] == 1u && f.early_along_waited[0] == 0u);
    assert(f.early_runs[1] == 1u && f.early_waited[1] == 1u && f.early_along_waited[1] == 2u);
    w27_done(v);
  }
  {  // (2) Everything prior has ended, newer work runs: no wait at all.
    w27_env(v, 0);
    const uint64_t p0 = w27_work(v, 0), p1 = w27_work(v, 1);
    const uint64_t A = w27_hold(v, 3, 1, 0);
    const uint64_t n0 = w27_work(v, 0); (void)w27_work(v, 1);
    w27_end(v, p0); w27_end(v, p1);
    assert(r19e_wait_ended(v->u.e, p1));
    assert(!w27_flush(v, 3, &ed) && w27_uncovered(v, A, &ed) == 0u);
    w27_stats(v, &f, &ps);
    assert(ed.mode == MEM_HW0_DRAIN_SKIP && ed.hw0_wait < n0 && ed.waited[1] <= p1);
    assert(f.fold_applied == 1u && f.fold_hw0_skipped == 1u && f.fold_full_avoided == 1u && ps.full_turn_drain == 0u);
    b = &f.shadow[XN_SH_BOUND];
    assert(b->runs == 1u && b->hw0_tk == 1u && b->hw0_skip == 1u && b->hw0_narrower == 1u && b->hw0_free == 1u && b->no_wait == 1u);
    assert(f.shadow[XN_SH_ALL_EXACT].runs == 1u && f.shadow[XN_SH_BOUND_EXACT].hw0_skip == 1u);
    (void)w27_remap(v, 3);
    assert(gpt_diff(v->g, v->ref) == 0u);
    w27_done(v);
  }
  {  // (3) The prior HW0 ticket ended ahead of an older HW1 one: HW1 is waited for, HW0 is not drained.
    w27_env(v, 0);
    const uint64_t p1 = w27_work(v, 1), p0 = w27_work(v, 0);
    const uint64_t A = w27_hold(v, 3, 1, 0);
    (void)w27_work(v, 0);
    w27_end(v, p0);
    assert(!w27_flush(v, 3, &ed) && w27_uncovered(v, A, &ed) == 0u && execEnded(v->u.e) < p1);
    assert(ed.mode == MEM_HW0_DRAIN_SKIP && ed.hw0_wait <= p0 && ed.waited[1] == p1);
    w27_stats(v, &f, &ps);
    assert(f.fold_applied == 1u && f.fold_hw0_skipped == 1u && f.fold_full_avoided == 1u && ps.full_turn_drain == 0u);
    w27_done(v);
  }
  {  // (4) Nothing newer: the same tickets as the all-HW drain, none left out.
    w27_env(v, 0);
    const uint64_t p0 = w27_work(v, 0), p1 = w27_work(v, 1);
    const uint64_t A = w27_hold(v, 3, 1, 0);
    assert(!w27_flush(v, 3, &ed) && w27_uncovered(v, A, &ed) == 0u);
    assert(ed.mode == MEM_HW0_DRAIN_WAIT && ed.hw0_wait == p0 && ed.waited[1] == p1);
    w27_stats(v, &f, &ps);
    assert(f.fold_applied == 1u && f.fold_hw0_skipped == 0u && f.fold_full_avoided == 0u);
    w27_done(v);
  }
  {  // (5) A tracked writer of the VA that arrived after A is still waited for (map_live_req); one of another VA is not.
    for (int own = 0; own < 2; own++) {
      w27_env(v, 0);
      const uint64_t p1 = w27_work(v, 1);
      const uint64_t A = w27_hold(v, 3, 1, 0);
      const uint64_t wb = w27_writeback(v, own ? 3u : 9u);
      assert(!w27_flush(v, 3, &ed) && w27_uncovered(v, A, &ed) == 0u);
      assert(ed.waited[1] == (own ? wb : p1));
      w27_done(v);
    }
  }
  {  // (7) One ticket with an item from before A and one from after it is waited for (tk_lo is its earliest arrival).
    w27_env(v, 0);
    const uint32_t at = v->ntk;
    init_disp_stream(&v->s[0], v->u.pipe); init_disp_stream(&v->s[1], v->u.pipe); v->ns = 2;
    execGate(v->u.e, 1);
    assert(execSubmit(v->u.e, 1, &v->s[0].s) != 0);
    const uint64_t A = w27_hold(v, 3, 1, 0);
    assert(execSubmit(v->u.e, 1, &v->s[1].s) != 0);
    execGate(v->u.e, 0);
    w27_sync(v, at + 1u, A, 0);
    usleep(5000);
    assert(tq_nlog(&v->u) == at + 1u);   // both in one ticket
    assert(!w27_flush(v, 3, &ed) && w27_uncovered(v, A, &ed) == 0u && ed.waited[1] == v->tk[at].t);
    w27_done(v);
  }
  {  // (8) Items <= A still queued at the flush: a gated one is encoded first and waited for; a fence-held one runs after
     // the edit and waits on it (as behind the all-HW drain), and nothing deadlocks.
    w27_env(v, 0);
    const uint32_t at = v->ntk;
    uint64_t cell = 0;
    ExecFence *fe = execFence(v->u.e, &cell);
    init_disp_stream(&v->s[0], v->u.pipe); init_disp_stream(&v->s[1], v->u.pipe); v->ns = 2;
    execGate(v->u.e, 1);
    assert(execSubmit(v->u.e, 1, &v->s[0].s) != 0);
    execWait(v->u.e, 0, fe, 1);
    assert(execSubmit(v->u.e, 0, &v->s[1].s) != 0);
    const uint64_t A = w27_hold(v, 3, 1, 0), lo = gpt_va(3), hi = lo + MEM_PAGE;
    assert(xnMapsHoldFlushVa(&v->h, &lo, &hi, 1) == 1u && atomic_load(&v->host.proven) == 0u);
    execGate(v->u.e, 0);
    assert(wait_log_count_timeout(v->u.d, at + 2u, 5000));
    w27_sync(v, at + 2u, A, 0);
    v->tk[at + 1u].edit = 1;
    ed = w27_ed(v, v->tk[at + 1u].t);
    assert(v->tk[at].hw == 1u && ed.waited[1] == v->tk[at].t && w27_uncovered(v, A, &ed) == 0u);
    execSignal(v->u.e, 1, fe, 1);
    w27_end(v, v->tk[at].t);
    w27_sync(v, at + 3u, A, 0);
    assert(v->tk[at + 2u].hw == 0u && v->tk[at + 2u].t > ed.t);
    w27_stats(v, &f, &ps);
    assert(f.fold_applied == 1u && ps.full_turn_drain == 0u);
    w27_done(v);
  }
  {  // (9) Patience, exit and full sends have no conflict: the all-HW drain. (10) So does a fold the mode refuses.
    static const int why[4] = {EXEC_MEP_WHY_PATIENCE, EXEC_MEP_WHY_EXIT, EXEC_MEP_WHY_FULL, -1};
    for (int k = 0; k < 4; k++) {
      w27_env(v, 0);
      (void)w27_work(v, 0);
      (void)w27_hold(v, 3, 1, 10);
      const uint64_t n0 = w27_work(v, 0), n1 = w27_work(v, 1);
      const uint32_t at = v->ntk;
      if (k == 0) assert(xnMapsHoldPump(&v->h, 13, -1) == 1u);
      else if (k == 1) assert(xnMapsHoldPump(&v->h, 10, EXEC_MEP_WHY_EXIT) == 1u);
      else if (k == 2) assert(xnMapsHoldFlushAll(&v->h, EXEC_MEP_WHY_FULL) == 1u);
      else { atomic_store(&v->u.d->serial_only_flag, 1); assert(!w27_flush(v, 3, &ed)); }
      w27_sync(v, at + 1u, UINT64_MAX, 1);
      ed = w27_ed(v, v->tk[at].t);
      atomic_store(&v->u.d->serial_only_flag, 0);
      assert(ed.mode == MEM_HW0_DRAIN_FULL && ed.hw0_cov >= n0 && ed.waited[1] == n1);
      w27_stats(v, &f, &ps);
      assert(!f.fold_applied && f.fold_fallback == (k == 3 ? 1u : 0u) && f.shadow[XN_SH_BOUND].runs == 0u);
      if (why[k] >= 0) assert(ps.maps_epoch_unproven[why[k]] == 1u && ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT] == 0u);
      else assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT] == 1u);
      w27_done(v);
    }
  }
  {  // (11) Two held unmaps, one flush: each has its own A.
    w27_env(v, 0);
    const uint64_t a1 = w27_work(v, 1), A1 = w27_hold(v, 3, 1, 0), a2 = w27_work(v, 1), A2 = w27_hold(v, 5, 1, 0);
    (void)w27_work(v, 1);
    const uint64_t lo = gpt_va(3), hi = gpt_va(6);
    const uint32_t at = v->ntk;
    assert(xnMapsHoldFlushVa(&v->h, &lo, &hi, 1) == 2u && atomic_load(&v->host.proven) == 0u);
    w27_sync(v, at + 2u, UINT64_MAX, 1);
    ed = w27_ed(v, v->tk[at].t);
    assert(ed.waited[1] == a1 && w27_uncovered(v, A1, &ed) == 0u);
    ed = w27_ed(v, v->tk[at + 1u].t);
    assert(ed.waited[1] == a2 && w27_uncovered(v, A2, &ed) == 0u);
    w27_done(v);
  }
  {  // (12) The bound is for one call: a send that never submits, or submits other runs, leaves nothing for a later one.
    w27_env(v, 0);
    (void)w27_work(v, 0);
    XnMapsHoldItem *kept = NULL;
    XnMapsHold h2; xnMapsHoldInit(&h2, v->u.e, w27_noop_send, &kept);
    XnMapsHoldItem *it = calloc(1, sizeof *it);
    const ExecMap m = {gpt_va(3), 0, 1}, other = {gpt_va(7), 0, 1};
    assert(it && xnMapsHoldItemInit(it, &m, 1, 1, NULL));
    xnMapsHoldLock(&h2); assert(xnMapsHoldAppendLocked(&h2, it, 0)); xnMapsHoldUnlock(&h2);
    const uint64_t n1 = w27_work(v, 1), lo = gpt_va(3), hi = lo + MEM_PAGE;
    assert(xnMapsHoldFlushVa(&h2, &lo, &hi, 1) == 1u && kept == it);
    uint32_t at = v->ntk;
    assert(execMapAsyncEpoch(v->u.e, it->maps, 1, 1, 0, NULL, NULL));   // the same runs, no bound any more
    w27_sync(v, at + 1u, UINT64_MAX, 1);
    ed = w27_ed(v, v->tk[at].t);
    assert(ed.mode == MEM_HW0_DRAIN_FULL && ed.waited[1] == n1);
    execMapsEpochBound(v->u.e, it->maps, 0);
    at = v->ntk;
    assert(execMapAsyncEpoch(v->u.e, &other, 1, 1, 0, NULL, NULL));     // other runs
    w27_sync(v, at + 1u, UINT64_MAX, 1);
    assert(w27_ed(v, v->tk[at].t).mode == MEM_HW0_DRAIN_FULL);
    execMapsEpochBound(v->u.e, NULL, 0);
    w27_stats(v, &f, &ps);
    assert(!f.fold_applied && ps.full_turn_drain == 2u);
    xnMapsHoldDestroy(&h2); xnMapsHoldItemFini(it); free(it);
    w27_done(v);
  }
  free(v);
  assert(w27_bound_covers_prior(0) && !w27_bound_covers_prior(XN_NEG_FOLD_NOBOUND));
  assert(w27_remap_survives(0) && !w27_remap_survives(XN_NEG_HOLD_NOFLUSH));
  printf("PASS test_fold_wait\n");
}
// Random guest programs over the three HW queues: work, in-order completions per queue, held unmaps, remaps (conflict
// flushes), tracked writers after the unmap, pumps. Returns the in-flight tickets from before an unmap's call that some
// unproven edit was not behind.
typedef struct { uint64_t applied, skipped, avoided, full, conflicts, proven; } W27Rnd;
static uint32_t w27_rnd(uint32_t seed, uint32_t neg, W27Rnd *o) {
  W27Env *v = malloc(sizeof *v); assert(v);
  w27_env(v, neg);
  uint32_t bad = 0;
  uint64_t A[8]; int held[8] = {0};
  uint64_t pres = 0;
#define RND() (seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5, seed)
  for (uint32_t step = 0; step < 90u; step++) {
    const uint32_t r = RND() % 16u;
    const uint32_t pg = RND() % 8u;
    if (r < 6u) (void)w27_work(v, r % 3u);
    else if (r < 10u) {   // the oldest in-flight ticket of a HW queue ends, once everything it waits for has
      const uint32_t h = RND() % 3u;
      for (uint32_t k = 0; k < v->ntk; k++) {
        if (v->tk[k].hw != h || v->tk[k].ended) continue;
        int can = 1;
        for (uint32_t j = 0; j < v->ntk; j++) if (!v->tk[j].ended && v->tk[j].hw != h && v->tk[j].t <= v->tk[k].w[v->tk[j].hw]) can = 0;
        if (can) w27_end(v, v->tk[k].t);
        break;
      }
    } else if (r < 13u) {
      if (!held[pg] && v->ref[pg] != MEM_NONE) { A[pg] = w27_hold(v, pg, 1, pres); held[pg] = 1; }
      else if (held[pg]) {   // the guest maps the VA again
        W27Ed ed;
        const int proven = w27_flush(v, pg, &ed);
        held[pg] = 0;
        bad += w27_uncovered(v, A[pg], &ed);
        if (proven) o->proven++; else o->conflicts++;
        const uint64_t t = w27_remap(v, pg);
        assert(t > ed.t);
      } else if (v->ref[pg] == MEM_NONE) (void)w27_remap(v, pg);
    } else if (r == 13u) { if (held[pg]) (void)w27_writeback(v, pg); }
    else {
      const uint32_t at = v->ntk, n0 = xnMapsHoldCount(&v->h), sent = xnMapsHoldPump(&v->h, pres += r - 14u, -1);
      w27_sync(v, at + sent, UINT64_MAX, 1);
      if (!sent) continue;
      assert(n0 >= sent);
      // Which of them went is the hold's: those whose VA is unmapped in the table now.
      for (uint32_t p = 0; p < 8u; p++) if (held[p] && atomic_load(&v->g->cur[p]) == MEM_NONE) held[p] = 0;
    }
  }
#undef RND
  const uint32_t at = v->ntk, left = xnMapsHoldFlushAll(&v->h, EXEC_MEP_WHY_EXIT);
  w27_sync(v, at + left, UINT64_MAX, 1);
  assert(gpt_diff(v->g, v->ref) == 0u);
  ExecMapsFoldStats f; ExecP2Stats ps;
  w27_stats(v, &f, &ps);
  assert(ps.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT] == f.fold_applied + f.fold_fallback);
  assert(f.fold_fallback == 0u);
  o->applied += f.fold_applied; o->skipped += f.fold_hw0_skipped; o->avoided += f.fold_full_avoided; o->full += ps.full_turn_drain;
  w27_done(v); free(v);
  return bad;
}
static void test_fold_random(void) {
  W27Rnd on = {0}, ng = {0};
  uint32_t caught = 0;
  for (uint32_t k = 0; k < 40u; k++) {
    const uint32_t seed = 0x2727u + k * 7919u;
    assert(w27_rnd(seed, 0, &on) == 0u);
    caught += w27_rnd(seed, XN_NEG_FOLD_NOBOUND, &ng) != 0u;
  }
  printf("  W27 fold, 40 random programs: conflicts %llu, applied %llu, HW0 tickets skipped %llu, no HW0 drain %llu; full drains "
         "%llu; bound-removed control caught in %u\n", (unsigned long long)on.conflicts, (unsigned long long)on.applied,
         (unsigned long long)on.skipped, (unsigned long long)on.avoided, (unsigned long long)on.full, caught);
  assert(on.applied && on.applied == on.conflicts && on.skipped && on.avoided && caught);
  printf("PASS test_fold_random\n");
}

// A request list is queued behind a closed gate and then runs.
enum { GRP_UNMAP = 0xffffffffu, GRP_LIVE = 2000u, GRP_LIVE_N = 200u, GRP_MAX = 128 };
typedef struct { uint32_t at, n, page, stride; } GrpRun;   // page 0: fresh numbers; stride: pages apart, one run each
typedef struct { char kind; uint8_t nr; GrpRun r[3]; } GrpReq;   // 'm' execMapAsync, 'x' execMapAsyncEx, 'd' a HW1 dispatch
struct GrpEnv;
typedef struct {
  struct GrpEnv *v; uint32_t id, calls, seq, np, shown; int bad, ok; uint64_t t, ex_t;
  ExecMap *maps; uint32_t *pages; uint32_t nmaps;
} GrpRec;
typedef struct GrpEnv {
  MockDev *d; Exec *e; MockGpt *g; ExecHandle pipe; SimpleStream *s; uint32_t ns;
  uint32_t ref[GPT_PAGES], next_page, seq, nrec, base;
  GrpRec rec[4096];
} GrpEnv;
static void grp_done_common(GrpRec *r) {
  r->calls++;
  r->seq = r->v->seq++;
  r->t = execCommitted(r->v->e);
  // What the caller may rely on in `done`: its pages are in the GPU table (nothing later has run yet).
  uint32_t at = 0, n = 0;
  for (uint32_t k = 0; k < r->nmaps; k++)
    for (uint32_t p = 0; p < r->maps[k].pages; p++, n++)
      if (gpt_at(&g_mem, r->maps[k].va + (uint64_t)p * MEM_PAGE, &at)) r->shown += atomic_load(&r->v->g->cur[at]) == r->pages[n];
}
static void grp_done(void *ctx) { grp_done_common(ctx); }
static void grp_done_ex(void *ctx, int ok, uint64_t t) { GrpRec *r = ctx; r->ok = ok; r->ex_t = t; grp_done_common(r); }
static GrpEnv *grp_env(uint32_t neg, int manual) {
  GrpEnv *v = calloc(1, sizeof *v); assert(v);
  v->d = calloc(1, sizeof *v->d); assert(v->d);
  g_premap = 1;
  v->e = make_exec_flags(v->d, EXEC_HW_QUEUES, manual, 0);
  g_premap = 0;
  execTestMapsFoldNeg(v->e, neg);
  v->g = gpt_new(0, v->ref);
  v->g->want_premap = 1;
  for (uint32_t k = GRP_LIVE; k < GRP_LIVE + GRP_LIVE_N; k++) { v->ref[k] = 5000u + k; atomic_store(&v->g->cur[k], v->ref[k]); }
  v->next_page = 100000u;
  v->pipe = make_compute_pipe(v->e);
  v->s = calloc(256, sizeof *v->s); assert(v->s);
  init_disp_stream(&v->s[v->ns++], v->pipe);
  assert(execSubmit(v->e, 0, &v->s[0].s));
  assert(wait_log_count_timeout(v->d, 1, 5000));
  if (manual) execTicketEnded(v->e, 1, 0, NULL, 0, 0);
  execDrain(v->e);
  v->base = 1;
  return v;
}
static uint32_t grp_tickets(GrpEnv *v) { pthread_mutex_lock(&v->d->mu); const uint32_t n = v->d->nlog; pthread_mutex_unlock(&v->d->mu); return n; }
static GrpRec *grp_put(GrpEnv *v, const GrpReq *q) {
  if (q->kind == 'd') {
    assert(v->ns < 256u);
    init_disp_stream(&v->s[v->ns], v->pipe);
    assert(execSubmit(v->e, 1, &v->s[v->ns++].s));
    return NULL;
  }
  assert(v->nrec < 4096u);
  GrpRec *r = &v->rec[v->nrec];
  *r = (GrpRec){.v = v, .id = v->nrec++};
  for (uint32_t k = 0; k < q->nr; k++) { r->np += q->r[k].n; r->nmaps += q->r[k].stride ? q->r[k].n : 1u; }
  r->maps = malloc(r->nmaps * sizeof *r->maps); r->pages = malloc(r->np * sizeof *r->pages);
  assert(r->maps && r->pages);
  uint32_t nm = 0, np = 0;
  for (uint32_t k = 0; k < q->nr; k++) {
    const GrpRun *g = &q->r[k];
    for (uint32_t p = 0; p < g->n; p++) {
      if (g->stride || !p) r->maps[nm++] = (ExecMap){gpt_va(g->at + p * (g->stride ? g->stride : 1u)), np, g->stride ? 1u : g->n};
      uint32_t page = g->page == GRP_UNMAP ? MEM_NONE : g->page && g->page != MOCK_BAD_PAGE ? g->page + p : v->next_page++;
      if (g->page == MOCK_BAD_PAGE && p == g->n / 2u) { page = MOCK_BAD_PAGE; r->bad = 1; }
      r->pages[np++] = page;
    }
  }
  np = 0;
  for (uint32_t k = 0; !r->bad && k < r->nmaps; k++)   // the guest's calls take effect in order; a refused one not at all
    for (uint32_t p = 0; p < r->maps[k].pages; p++) v->ref[(r->maps[k].va - GPT_BASE) / MEM_PAGE + p] = r->pages[np++];
  if (q->kind == 'x') assert(execMapAsyncEx(v->e, r->maps, r->nmaps, r->pages, r->np, grp_done_ex, r));
  else assert(execMapAsync(v->e, r->maps, r->nmaps, r->pages, r->np, grp_done, r));
  return r;
}
// Every request called back once, in queue order, with its own pages shown; the table is the calls' result.
static void grp_check(GrpEnv *v) {
  for (uint32_t k = 0; k < v->nrec; k++) {
    const GrpRec *r = &v->rec[k];
    assert(r->calls == 1u && r->seq == k && (r->bad || r->shown == r->np));
  }
  assert(gpt_diff(v->g, v->ref) == 0u && !v->g->twice && !v->g->unexported && !v->d->dag_violation && !v->d->monotonic_violation);
}
static void grp_free(GrpEnv *v) {   // after execDestroy
  g_mem.gpt = NULL;
  for (uint32_t k = 0; k < v->nrec; k++) { free(v->rec[k].maps); free(v->rec[k].pages); }
  free(v->d); free(v->g); free(v->s); free(v);
}
typedef struct { uint32_t tickets, faults, twice, unexported, diff, max_pages, max_runs; uint64_t t[GRP_MAX], w0[GRP_MAX]; ExecMapsFoldStats f; } GrpOut;
static void grp_run(const GrpReq *q, uint32_t n, uint32_t neg, int faults, GrpOut *o) {
  GrpEnv *v = grp_env(neg, 0);
  memset(o, 0, sizeof *o);
  v->d->expect_fault = faults;
  execGate(v->e, 1);
  for (uint32_t k = 0; k < n; k++) (void)grp_put(v, &q[k]);
  execGate(v->e, 0);
  execDrain(v->e);
  o->tickets = grp_tickets(v) - v->base;
  o->faults = atomic_load(&v->d->fault_count);
  o->twice = v->g->twice; o->unexported = v->g->unexported; o->diff = gpt_diff(v->g, v->ref);
  o->max_pages = v->g->max_pages; o->max_runs = v->g->max_runs;
  for (uint32_t k = 0; k < v->nrec && k < GRP_MAX; k++) {
    o->t[k] = v->rec[k].t;
    if (q[k].kind == 'x' && v->nrec == n) assert(v->rec[k].ok && v->rec[k].ex_t == v->rec[k].t);   // its own ticket, exactly
  }
  for (uint32_t k = 0; k < o->tickets && k < GRP_MAX; k++) o->w0[k] = v->d->log[v->base + k].wait_ev[0];
  execMapsFoldStats(v->e, &o->f);
  if (!neg) grp_check(v);
  if (!faults) assert(!o->faults);
  // A later HW1 dispatch is behind the last edit.
  (void)grp_put(v, &(GrpReq){'d', 0, {{0}}});
  execDrain(v->e);
  assert(v->d->log[v->d->nlog - 1u].hw == 1u && v->d->log[v->d->nlog - 1u].wait_ev[0] >= o->t[v->nrec - 1u]);
  execDestroy(v->e);
  grp_free(v);
}
#define GRP_CASE(q, want, o) do { grp_run((q), sizeof(q) / sizeof((q)[0]), 0, 0, (o)); \
  if ((o)->tickets != (want)) { printf("line %d: %u tickets\n", __LINE__, (o)->tickets); abort(); } } while (0)
static int w27_group_disjoint(uint32_t neg) {   // property (1): no ticket edits one VA page twice
  static const GrpReq q[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{2, 4, 0, 0}}}};
  GrpOut *o = malloc(sizeof *o); assert(o);
  grp_run(q, 2, neg, 0, o);
  const int ok = !o->twice;
  free(o);
  return ok;
}
static int w27_group_fresh(uint32_t neg) {   // property (1): a mapped page's contents are exported before it is replaced
  static const GrpReq q[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{GRP_LIVE, 4, 0, 0}}}};
  GrpOut *o = malloc(sizeof *o); assert(o);
  grp_run(q, 2, neg, 0, o);
  const int ok = !o->unexported;
  free(o);
  return ok;
}
static void test_group_multi(void) {
  GrpOut *o = malloc(sizeof *o); assert(o);
  {  // (1) 1-page, multi-page and multi-run requests share a ticket; (2) runs of 1-page requests are counted apart.
    static const GrpReq q[] = {{'m', 1, {{0, 1, 0, 0}}}, {'m', 1, {{8, 4, 0, 0}}}, {'m', 1, {{1, 1, 0, 0}}}, {'m', 1, {{100, 16, 0, 0}}},
                               {'m', 2, {{40, 3, 0, 0}, {30, 5, 0, 0}}}};
    GRP_CASE(q, 1u, o);
    assert(o->f.multi_groups == 1u && o->f.multi_reqs == 5u && o->f.multi_pages == 30u && !o->f.single_groups && !o->f.overlap_split && !o->f.cap_split);
    for (int j = 0; j < 5; j++) assert(o->t[j] == 2u);
    static const GrpReq ones[] = {{'m', 1, {{0, 1, 0, 0}}}, {'m', 1, {{1, 1, 0, 0}}}, {'m', 1, {{7, 1, 0, 0}}}};
    GRP_CASE(ones, 1u, o);
    assert(o->f.single_groups == 1u && o->f.single_reqs == 3u && !o->f.multi_groups);
  }
  {  // (3) The page cap: exactly 1,024 pages fit; one more page starts the next ticket; larger requests run alone.
    GrpReq q[9];
    for (uint32_t k = 0; k < 9u; k++) q[k] = (GrpReq){'m', 1, {{k * 128u, k < 8u ? 128u : 1u, 0, 0}}};
    grp_run(q, 8, 0, 0, o);
    assert(o->tickets == 1u && o->max_pages == 1024u && o->f.multi_pages == 1024u && !o->f.cap_split);
    grp_run(q, 9, 0, 0, o);
    assert(o->tickets == 2u && o->max_pages == 1024u && o->f.multi_reqs == 8u && o->f.cap_split == 1u && o->t[7] == 2u && o->t[8] == 3u);
    static const GrpReq full[] = {{'m', 1, {{0, 1024, 0, 0}}}, {'m', 1, {{1100, 1, 0, 0}}}, {'m', 1, {{1101, 2, 0, 0}}}};
    GRP_CASE(full, 2u, o);
    assert(o->f.cap_split == 1u && o->f.multi_reqs == 2u);
    static const GrpReq big[] = {{'m', 1, {{1100, 1, 0, 0}}}, {'m', 1, {{0, 1025, 0, 0}}}, {'m', 1, {{1101, 2, 0, 0}}}};
    GRP_CASE(big, 3u, o);
    assert(!o->f.multi_groups && o->max_pages == 1025u);
  }
  {  // (4) The run cap (256) and the request cap (32).
    GrpReq q[33];
    for (uint32_t k = 0; k < 5u; k++) q[k] = (GrpReq){'m', 1, {{k * 128u, 64u, 0, 2u}}};   // 64 runs each
    grp_run(q, 4, 0, 0, o);
    assert(o->tickets == 1u && o->max_runs == 256u && o->f.multi_reqs == 4u);
    grp_run(q, 5, 0, 0, o);
    assert(o->tickets == 2u && o->max_runs == 256u && o->f.cap_split == 1u);
    for (uint32_t k = 0; k < 33u; k++) q[k] = (GrpReq){'m', 1, {{k * 3u, 2u, 0, 0}}};
    grp_run(q, 33, 0, 0, o);
    assert(o->tickets == 2u && o->t[31] == 2u && o->t[32] == 3u);
  }
  {  // (5) Overlap with any earlier request ends the group; that request then maps the VA after it. Abutting is disjoint.
    static const GrpReq exact[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{0, 4, 0, 0}}}};
    static const GrpReq part[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{2, 4, 0, 0}}}};
    static const GrpReq below[] = {{'m', 1, {{2, 4, 0, 0}}}, {'m', 1, {{0, 3, 0, 0}}}};
    static const GrpReq inside[] = {{'m', 1, {{0, 9, 0, 0}}}, {'m', 1, {{4, 1, 0, 0}}}};
    static const GrpReq *const two[4] = {exact, part, below, inside};
    for (int k = 0; k < 4; k++) {
      grp_run(two[k], 2, 0, 0, o);
      assert(o->tickets == 2u && o->f.overlap_split == 1u && !o->f.multi_groups);
    }
    static const GrpReq far_[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{8, 4, 0, 0}}}, {'m', 2, {{20, 2, 0, 0}, {3, 2, 0, 0}}}, {'m', 1, {{30, 2, 0, 0}}}};
    GRP_CASE(far_, 3u, o);
    assert(o->f.overlap_split == 1u && o->f.multi_groups == 1u && o->f.multi_reqs == 2u);
    static const GrpReq gap[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{8, 4, 0, 0}}}, {'m', 1, {{4, 4, 0, 0}}}, {'m', 1, {{12, 1, 0, 0}}}};
    GRP_CASE(gap, 1u, o);
    assert(!o->f.overlap_split && o->f.multi_reqs == 4u);
    // (9) One physical page in two requests: apart, though their VAs are disjoint.
    static const GrpReq phys[] = {{'m', 1, {{0, 4, 700, 0}}}, {'m', 1, {{8, 4, 703, 0}}}};
    GRP_CASE(phys, 2u, o);
    assert(!o->f.overlap_split && !o->f.multi_groups);
  }
  {  // (6) A status-bearing request has its own ticket and reports it; (7) neither do requests with a mapped VA or an unmap.
    static const GrpReq ex[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{4, 4, 0, 0}}}, {'x', 1, {{8, 4, 0, 0}}}, {'m', 1, {{12, 4, 0, 0}}}, {'m', 1, {{16, 1, 0, 0}}}};
    GRP_CASE(ex, 3u, o);
    assert(o->f.multi_groups == 2u && o->f.multi_reqs == 4u && o->f.req_ex == 1u);
    static const GrpReq live[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{GRP_LIVE - 2u, 4, 0, 0}}}, {'m', 1, {{12, 4, 0, 0}}}, {'m', 1, {{16, 1, 0, 0}}}};
    GRP_CASE(live, 3u, o);
    assert(o->f.multi_groups == 1u && o->f.multi_reqs == 2u);
    static const GrpReq hole[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 2, {{4, 2, 0, 0}, {6, 2, GRP_UNMAP, 0}}}, {'m', 1, {{12, 4, 0, 0}}}, {'m', 1, {{16, 1, 0, 0}}}};
    GRP_CASE(hole, 3u, o);
    assert(o->f.multi_groups == 1u && o->f.req_unmap == 1u);
    static const GrpReq un[] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{GRP_LIVE, 4, GRP_UNMAP, 0}}}, {'m', 1, {{GRP_LIVE, 4, 0, 0}}}, {'m', 1, {{16, 1, 0, 0}}}};
    GRP_CASE(un, 3u, o);   // the remap behind the unmap is fresh by then
    assert(o->f.multi_groups == 1u && o->f.multi_reqs == 2u);
  }
  {  // (8) A refused request fails alone, wherever it is, as without grouping.
    for (uint32_t at = 0; at < 3u; at++) {
      GrpReq q[3] = {{'m', 1, {{0, 4, 0, 0}}}, {'m', 1, {{8, 4, 0, 0}}}, {'m', 1, {{16, 4, 0, 0}}}};
      q[at].r[0].page = MOCK_BAD_PAGE;
      grp_run(q, 3, 0, 1, o);
      assert(o->faults == 1u && o->tickets == (at == 0u ? 1u : 2u));   // (the two after a leading one group again)
    }
  }
  {  // (12) Title work between two requests: they stay apart, and it sees only the first.
    static const GrpReq q[] = {{'m', 1, {{0, 4, 0, 0}}}, {'d', 0, {{0}}}, {'m', 1, {{8, 4, 0, 0}}}};
    GRP_CASE(q, 3u, o);
    assert(o->w0[1] == 2u && !o->f.multi_groups);
  }
  {  // (13) The histogram: 1, 2-4, 5-16, 17-64, 65-256, > 256 pages.
    static const uint32_t sz[10] = {1, 2, 4, 5, 16, 17, 64, 65, 256, 257};
    GrpReq q[12];
    uint32_t at = 0;
    for (uint32_t k = 0; k < 10u; k++) { q[k] = (GrpReq){'m', 1, {{at, sz[k], 0, 0}}}; at += sz[k]; }
    q[10] = (GrpReq){'m', 1, {{GRP_LIVE, 9, GRP_UNMAP, 0}}};
    q[11] = (GrpReq){'x', 1, {{at, 9, 0, 0}}};
    grp_run(q, 12, 0, 0, o);
    static const uint64_t want[XN_MAPS_REQ_HIST] = {1, 2, 2, 2, 2, 1};
    assert(!memcmp(o->f.req_hist, want, sizeof want) && o->f.req_unmap == 1u && o->f.req_ex == 1u);
  }
  free(o);
  assert(w27_group_disjoint(0) && !w27_group_disjoint(XN_NEG_GROUP_OVERLAP));
  assert(w27_group_fresh(0) && !w27_group_fresh(XN_NEG_GROUP_LIVE));
  printf("PASS test_group_multi\n");
}
// Callbacks when things end badly: each request's `done` runs exactly once, in order.
static void test_group_failures(void) {
  {
    GrpEnv *v;
    {  // A conversion job of the group's ticket fails: the edits stay, everyone is called back.
      v = grp_env(0, 0);
      v->d->expect_fault = 1;
      v->d->mapped_job_tex = make_tex(v->e);
      atomic_store(&v->d->fail_next_jobs, 1);
      execGate(v->e, 1);
      for (uint32_t k = 0; k < 3u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * 8u, 4, 0, 0}}});
      execGate(v->e, 0);
      execDrain(v->e);
      assert(atomic_load(&v->d->fault_count) == 1u && v->d->mapped_jobs_emitted == 3u && !execIsDead(v->e));   // all 3 converted or tried
      grp_check(v);
      execDestroy(v->e); grp_free(v);
    }
    {  // Destroyed with requests queued behind the gate, and right after it opens.
      for (int open = 0; open < 2; open++) {
        v = grp_env(0, 0);
        execGate(v->e, 1);
        for (uint32_t k = 0; k < 40u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * 8u, 1u + k % 5u, 0, 0}}});
        if (open) execGate(v->e, 0);
        execDestroy(v->e);
        for (uint32_t k = 0; k < 40u; k++) assert(v->rec[k].calls == 1u && v->rec[k].seq == k);
        if (open) assert(gpt_diff(v->g, v->ref) == 0u);
        assert(!v->g->twice);
        grp_free(v);
      }
    }
    {  // Device lost with requests queued.
      v = grp_env(0, 0);
      v->d->expect_fault = 1;
      execGate(v->e, 1);
      for (uint32_t k = 0; k < 5u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * 8u, 4, 0, 0}}});
      execFault(v->e, "device-lost", "mock");
      execGate(v->e, 0);
      execDrain(v->e);
      for (uint32_t k = 0; k < 5u; k++) assert(v->rec[k].calls == 1u && v->rec[k].seq == k);
      execDestroy(v->e); grp_free(v);
    }
    {  // An earlier ticket fails between the group's staging and its commit: the edit ticket is aborted.
      v = grp_env(0, 1);
      v->d->expect_fault = 1;
      (void)grp_put(v, &(GrpReq){'d', 0, {{0}}});
      assert(wait_log_count_timeout(v->d, 2, 5000));
      OpsFailHookCtx h = {.e = v->e, .fail_ticket = 2, .trigger_on_ticket = 3};
      pthread_mutex_lock(&v->d->mu); v->d->before_commit_try_ctx = &h; v->d->before_commit_try_hook = on_before_commit_fail_prior_ticket; pthread_mutex_unlock(&v->d->mu);
      execGate(v->e, 1);
      for (uint32_t k = 0; k < 3u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * 8u, 4, 0, 0}}});
      execGate(v->e, 0);
      execDrain(v->e);
      assert(atomic_load(&h.fired) == 1 && execIsDead(v->e) && grp_tickets(v) == 2u);
      for (uint32_t k = 0; k < 3u; k++) assert(v->rec[k].calls == 1u && v->rec[k].seq == k);
      execDestroy(v->e); grp_free(v);
    }
  }
  {  // (11) GPU backlog, then nothing more from the producer: the last requests still go out (32 + 1).
    GrpEnv *v = grp_env(0, 1);
    for (uint32_t k = 0; k < 4u; k++) { (void)grp_put(v, &(GrpReq){'d', 0, {{0}}}); assert(wait_log_count_timeout(v->d, 2u + k, 5000)); }
    execGate(v->e, 1);
    for (uint32_t k = 0; k < 33u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * 3u, 2, 0, 0}}});
    execGate(v->e, 0);
    assert(wait_log_count_timeout(v->d, 7, 5000));
    for (uint64_t t = 2; t <= 7u; t++) execTicketEnded(v->e, t, 0, NULL, 0, 0);
    execDrain(v->e);
    assert(grp_tickets(v) == 7u && v->rec[31].t == 6u && v->rec[32].t == 7u);
    grp_check(v);
    execDestroy(v->e); grp_free(v);
  }
  printf("PASS test_group_failures\n");
}
// Random request streams in bursts of random length: the table, the callbacks and the refusals are
// those of the calls run one by one.
// big: requests of 65-400 pages over a VA range emptied before each burst (the page cap).
static uint32_t grp_rand(uint32_t seed, int big, uint32_t *refused, ExecMapsFoldStats *sum) {
  GrpEnv *v = grp_env(0, 0);
  v->d->expect_fault = 1;
  uint32_t last_page = 0, nbad = 0;
#define RND() (seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5, seed)
  for (uint32_t burst = 0; burst < 6u; burst++) {
    const uint32_t len = 1u + RND() % 45u;
    const uint32_t gated = RND() % 4u;   // 1 in 4: racing the exec thread
    if (gated) execGate(v->e, 1);
    for (uint32_t k = 0; big && k < 4u; k++) (void)grp_put(v, &(GrpReq){'m', 1, {{k * (GPT_PAGES / 4u), GPT_PAGES / 4u, GRP_UNMAP, 0}}});
    for (uint32_t k = 0; k < len; k++) {
      const uint32_t c = RND() % 32u;
      GrpReq q = {.kind = 'm', .nr = 1};
      if (c == 0u) { if (v->ns < 250u) (void)grp_put(v, &(GrpReq){'d', 0, {{0}}}); continue; }
      if (c == 1u) {   // recycle a stretch of VA
        q.r[0] = (GrpRun){.at = RND() % (GPT_PAGES - 400u), .page = GRP_UNMAP};
        q.r[0].n = 100u + RND() % 300u;
        (void)grp_put(v, &q); continue;
      }
      if (c == 2u) q.kind = 'x';
      const uint32_t szc = big && RND() % 4u ? 15u : RND() % 16u;
      const uint32_t n = szc < 8u ? 1u : szc < 13u ? 2u + RND() % 15u : szc < 15u ? 17u + RND() % 48u : 65u + RND() % 336u;
      uint32_t at = RND() % (GPT_PAGES - 1300u);
      if (RND() % 8u) {   // mostly a free stretch of VA
        for (uint32_t t = 0, run = 0; t < GPT_PAGES && run < n; t++) {
          const uint32_t p = (at + t) % GPT_PAGES;
          run = p == 0u ? 0u : run;
          run = v->ref[p] == MEM_NONE ? run + 1u : 0u;
          if (run == n) { at = p + 1u - n; break; }
        }
      }
      if (at + n > GPT_PAGES) at = GPT_PAGES - n;
      q.r[0] = (GrpRun){at, n, 0, 0};
      if (n > 3u && RND() % 4u == 0u) { q.nr = 2; q.r[0] = (GrpRun){at + n / 2u, n - n / 2u, 0, 0}; q.r[1] = (GrpRun){at, n / 2u, 0, 0}; }   // two runs, high VA first
      if (c == 3u && last_page) q.r[0].page = last_page;                                    // a page another request maps
      else if (c == 4u) { q.r[0].page = MOCK_BAD_PAGE; nbad++; }
      const GrpRec *r = grp_put(v, &q);
      last_page = r->pages[0] == MOCK_BAD_PAGE ? 0u : r->pages[0];
    }
    if (gated) execGate(v->e, 0);
    if (RND() % 2u) execDrain(v->e);
  }
#undef RND
  execDrain(v->e);
  grp_check(v);
  assert(atomic_load(&v->d->fault_count) == nbad && v->g->max_pages <= 1024u && v->g->max_runs <= 256u);
  for (uint32_t k = 0; k < v->nrec; k++) assert(v->rec[k].bad || !v->rec[k].ex_t || v->rec[k].ok);
  ExecMapsFoldStats f; execMapsFoldStats(v->e, &f);
  uint64_t reqs = f.req_unmap + f.req_ex;
  for (int k = 0; k < XN_MAPS_REQ_HIST; k++) reqs += f.req_hist[k];
  assert(reqs == v->nrec && f.multi_reqs >= 2u * f.multi_groups && f.single_reqs >= 2u * f.single_groups);
  sum->multi_groups += f.multi_groups; sum->multi_reqs += f.multi_reqs; sum->multi_pages += f.multi_pages;
  sum->overlap_split += f.overlap_split; sum->cap_split += f.cap_split; sum->single_groups += f.single_groups;
  *refused = nbad;
  const uint32_t nt = grp_tickets(v);
  execDestroy(v->e); grp_free(v);
  return nt;
}
// ExecObject.maint_uploads equals a count over queue[MAINT] at every enqueue, tail merge, boost
// split, dequeue and cancel. XNATIVE_UP_IDX_CHECK=1 compares them inside exec and aborts on a difference.
static int w28_up_idx_run(int corrupt, int cancel) {
  EnvPin p1 = env_pin("XNATIVE_UP_IDX_CHECK", "1");
  MockDev *d = calloc(1, sizeof(*d));
  assert(d);
  Exec *e = make_exec(d, 1, 0);
  ExecHandle pipe = make_compute_pipe(e), t[6];
  ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
  for (int k = 0; k < 6; k++) { t[k] = k < 5 ? execAdd(e, &o_ro) : make_tex(e); execObject(t[k])->self_handle = t[k]; }
#define UPS(h) atomic_load(&execObject(h)->maint_uploads)
  SimpleStream s0;
  init_disp_stream(&s0, pipe);
  GpuConvertJob j[40];
  memset(j, 0, sizeof j);
  uint32_t want[6] = {0};
  for (uint32_t k = 0; k < 40; k++) {
    const uint32_t w = k == 7u ? 5u : (k * 7u) % 5u;
    j[k] = (GpuConvertJob){.texture = t[w], .va = k % 9u == 8u ? 0ull : 0x8002000000ull + 0x10000ull * k, .bytes = 4096};
    want[w]++;
  }
  execGate(e, 1);
  assert(execSubmit(e, 0, &s0.s) == 1);
  execConvertMaintUpload(e, j, 40);                                    // over 32 jobs, one writable: a boost must split it
  for (int k = 0; k < 6; k++) assert(UPS(t[k]) == want[k]);
  execConvertMaintRevive(e, &j[0], 2);                                 // a revive item, then a merge into its tail
  execConvertMaintRevive(e, &j[2], 3);
  for (uint32_t k = 0; k < 5; k++) for (int m = 0; m < 6; m++) want[m] += j[k].texture == t[m];
  for (int k = 0; k < 6; k++) assert(UPS(t[k]) == want[k]);
  assert(execBoostMaintUploadForTex(e, t[1]) == 1);                    // the split only moves jobs
  for (int k = 0; k < 6; k++) assert(UPS(t[k]) == want[k]);
  assert(execTexUploadNeedsWait(e, t[2]));
  if (corrupt) atomic_fetch_add(&execObject(t[2])->maint_uploads, 1u); // a missed decrement: the check must abort
  if (cancel) execDestroy(e);                                          // quit with the queue full
  else {
    execGate(e, 0);
    execDrain(e);
    for (int k = 0; k < 6; k++) assert(UPS(t[k]) == 0u && !execTexUploadPending(t[k]));
    assert(execBoostMaintUploadForTex(e, t[1]) == 0);
    execConvertMaintUpload(e, &j[1], 1);                               // and again from zero
    execDrain(e);
    assert(UPS(j[1].texture) == 0u);
    execDestroy(e);
  }
#undef UPS
  free(d);
  env_unpin(p1);
  return 0;
}
static void test_up_idx(void) {
  w28_up_idx_run(0, 0);
  w28_up_idx_run(0, 1);
  printf("PASS test_up_idx\n");
}
// XNATIVE_SPLICE_MEMO: the remembered revive conflicts equal a full rescan at every question, over random
// backlogs of submits, map edits, uploads and revives that share pages and textures, with tail merges and boost splits
// while queued and while draining. XNATIVE_UP_IDX_CHECK=1 compares them inside exec and aborts on a difference.
static uint32_t w28_rnd(uint32_t *r, uint32_t n) { *r ^= *r << 13; *r ^= *r >> 17; *r ^= *r << 5; return *r % n; }
static int w28_splice_memo_run(const char *mode, uint32_t seeds) {
  EnvPin p0 = env_pin("XNATIVE_SPLICE_MEMO", mode), p1 = env_pin("XNATIVE_UP_IDX_CHECK", "1");
  uint32_t rng = 0x2545f491u;
#define RND(n) w28_rnd(&rng, (n))
  for (uint32_t seed = 0; seed < seeds; seed++) {
    MockDev *d = calloc(1, sizeof(*d));
    assert(d);
    Exec *e = make_exec(d, 1, 0);
    ExecHandle pipe = make_compute_pipe(e), t[12];
    ExecObject o_ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
    for (int k = 0; k < 12; k++) { t[k] = execAdd(e, &o_ro); execObject(t[k])->self_handle = t[k]; }
    SimpleStream sd;
    init_disp_stream(&sd, pipe);
    enum { NM = 16 };
    ExecMap maps[NM];
    ExecOp mop = {EXEC_OP_MAP, 0};
    ExecStream ms[NM];
    for (uint32_t k = 0; k < NM; k++) {
      maps[k] = (ExecMap){.va = 0x8000010000ull + 0x4000ull * k, .first_page = 0, .pages = 1};
      ms[k] = (ExecStream){.version = EXEC_VERSION, .nops = 1, .nmaps = 1, .ops = &mop, .maps = &maps[k]};
    }
    execGate(e, 1);
    for (uint32_t k = 0; k < 160; k++) {
      if (k == 120) execGate(e, 0);
      GpuConvertJob j[40];
      memset(j, 0, sizeof j);
      const uint32_t r = RND(16), n = r == 2 ? 33u + RND(8) : 1u + RND(4);
      for (uint32_t i = 0; i < n; i++)
        j[i] = (GpuConvertJob){.texture = t[RND(12)], .va = 0x8000010000ull + 0x1000ull * RND(4u * NM), .bytes = 4096u * (1u + RND(5))};
      if (r < 2) assert(execSubmit(e, RND(3), &sd.s) != 0);
      else if (r < 6) execConvertMaintUpload(e, j, n);
      else if (r == 6) assert(execSubmit(e, RND(3), &ms[RND(NM)]) != 0);
      else if (r < 9) (void)execBoostMaintUploadForTex(e, t[RND(12)]);
      else execConvertMaintRevive(e, j, n);
    }
    execDrain(e);
    execDestroy(e);
    free(d);
  }
#undef RND
  env_unpin(p1); env_unpin(p0);
  return 0;
}
// execExecutedArrival with the gate shut: an item that may pass the gate goes in front of older ones, so the head of a queue is
// not its oldest item. Storage of textures goes back by this position.
typedef struct { Exec *e; ExecHandle tex; } AheadConv;
static void *ahead_conv_thread(void *p) {
  const AheadConv *a = p;
  const GpuConvertJob j = {.texture = a->tex, .va = 0x8010000000ull, .bytes = 4096};
  execConvertSync(a->e, &j, 1);
  return NULL;
}
static void test_executed_arrival_gated(void) {
  MockDev *d = calloc(1, sizeof *d);
  assert(d);
  Exec *e = make_exec(d, EXEC_HW_QUEUES, 0);
  const ExecHandle old = make_tex(e), first = make_tex(e), second = make_tex(e);
  const GpuConvertJob j = {.texture = old, .va = 0x8010000000ull, .bytes = 4096};
  AheadConv a = {e, first}, b = {e, second};
  pthread_t ta, tb;
  execDrain(e);
  execGate(e, 1);
  execConvertMaintUpload(e, &j, 1);
  const uint64_t at = execArrivalEpoch(e);
  atomic_store(&d->park_tex, first);
  assert(!pthread_create(&ta, NULL, ahead_conv_thread, &a));
  for (int k = 0; k < 5000 && !atomic_load(&d->parked); k++) usleep(1000);
  assert(atomic_load(&d->parked) && execExecutedArrival(e) < at);
  assert(!pthread_create(&tb, NULL, ahead_conv_thread, &b));
  for (int k = 0; k < 5000 && execArrivalEpoch(e) < at + 2; k++) usleep(1000);
  assert(execArrivalEpoch(e) == at + 2);
  const uint64_t got = execExecutedArrival(e);   // `first` runs, `second` is at the head, `old` waits behind it
  if (got >= at) { fprintf(stderr, "FAIL test_executed_arrival_gated: executed up to %llu, but item %llu is still queued\n", (unsigned long long)got, (unsigned long long)at); abort(); }
  atomic_store(&d->park_tex, 0u);
  pthread_join(ta, NULL);
  pthread_join(tb, NULL);
  assert(execExecutedArrival(e) < at);
  execGate(e, 0);
  execDrain(e);
  assert(execExecutedArrival(e) >= at + 2);
  execDestroy(e);
  free(d);
  printf("PASS test_executed_arrival_gated\n");
}
static void test_splice_memo(void) {
  for (g_xn_choose_fast = 0; g_xn_choose_fast < 4u; g_xn_choose_fast++) w28_splice_memo_run("1", g_xn_choose_fast == 3u ? 300 : 60);
  g_xn_choose_fast = 0;
  printf("PASS test_splice_memo\n");
}
static int w28_neg_controls(void) {
  fflush(NULL);
  const pid_t pid = fork();
  if (pid == 0) { w28_up_idx_run(1, 0); _exit(0); }
  int st = 0;
  assert(pid > 0 && waitpid(pid, &st, 0) == pid);
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
  fprintf(stderr, "NEG_CONTROL_CAUGHT[W28 1/3]: up_idx_missed_decrement_aborts\n");
  fflush(NULL);
  const pid_t p2 = fork();
  if (p2 == 0) { w28_splice_memo_run("2", 60); _exit(0); }
  assert(p2 > 0 && waitpid(p2, &st, 0) == p2);
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 1;
  fprintf(stderr, "NEG_CONTROL_CAUGHT[W28 2/3]: splice_memo_missed_unblock_aborts\n");
  fflush(NULL);
  const pid_t p3 = fork();
  if (p3 == 0) { w28_splice_memo_run("3", 60); _exit(0); }
  assert(p3 > 0 && waitpid(p3, &st, 0) == p3);
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 2;
  fprintf(stderr, "NEG_CONTROL_CAUGHT[W28 3/3]: a_kept_range_that_misses_new_jobs_aborts\n");
  fflush(NULL);
  const pid_t p4 = fork();
  if (p4 == 0) { g_xn_choose_fast = 1; w28_splice_memo_run("4", 300); _exit(0); }
  assert(p4 > 0 && waitpid(p4, &st, 0) == p4);
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
  fprintf(stderr, "NEG_CONTROL_CAUGHT[CHOOSE_FAST]: a_place_kept_beyond_a_freed_upload_aborts\n");
  return 3;
}
static void test_group_random(void) {
  uint32_t on = 0;
  ExecMapsFoldStats s1 = {0};
  for (uint32_t k = 0; k < 60u; k++) {
    uint32_t r1 = 0;
    on += grp_rand(0x5eedu + k * 104729u, k % 3u == 2u, &r1, &s1);
  }
  printf("  60 random streams: %u tickets; %llu groups (%llu requests, %llu pages), %llu overlap splits, %llu cap splits\n",
         on, (unsigned long long)s1.multi_groups, (unsigned long long)s1.multi_reqs, (unsigned long long)s1.multi_pages,
         (unsigned long long)s1.overlap_split, (unsigned long long)s1.cap_split);
  assert(s1.multi_groups && s1.overlap_split && s1.cap_split);
  printf("PASS test_group_random\n");
}
static int w27_neg_controls(void) {
  int caught = 0;
  if (!w27_bound_covers_prior(0) || !w27_remap_survives(0) || !w27_group_disjoint(0) || !w27_group_fresh(0)) {
    fprintf(stderr, "INTERNAL_NEG_ERROR: W27 positive precondition failed\n"); return 0;
  }
  if (!w27_bound_covers_prior(XN_NEG_FOLD_NOBOUND)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W27 1/4]: maps_remap_fold_without_epoch_bound_skips_prior_hw_work\n"); caught++;
  }
  if (!w27_remap_survives(XN_NEG_HOLD_NOFLUSH)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W27 2/4]: hold_without_conflict_flush_unmaps_the_remap\n"); caught++;
  }
  if (!w27_group_disjoint(XN_NEG_GROUP_OVERLAP)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W27 3/4]: maps_group_overlap_edits_a_page_twice_in_one_ticket\n"); caught++;
  }
  if (!w27_group_fresh(XN_NEG_GROUP_LIVE)) {
    fprintf(stderr, "NEG_CONTROL_CAUGHT[W27 4/4]: maps_group_live_remap_skips_premap_export\n"); caught++;
  }
  return caught;
}
// next(): a mapping on a title queue goes ahead of older work, but not ahead of an older conversion of the same guest bytes,
// wherever that one stands in its queue. A is unrelated and stands before B on MAINT; the mapping takes B's range away.
typedef struct { MockDev *d; ExecHandle b; int seen, b_first, any_first; } MapLeap;
static uint32_t map_leap_hook(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  MapLeap *l = ctx;
  (void)va; (void)pages; (void)n; (void)jobs; (void)max;
  pthread_mutex_lock(&l->d->mu);
  l->seen++;
  l->any_first = l->d->njob_tex_log != 0;
  for (uint32_t k = 0; k < l->d->njob_tex_log; k++) l->b_first |= l->d->job_tex_log[k] == l->b;
  pthread_mutex_unlock(&l->d->mu);
  return 0;
}
enum { LEAP_B = 1, LEAP_A = 2 };
static MapLeap map_leap(int which) {
  MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), ta = make_tex(e), tb = make_tex(e);
  MapLeap l = {.d = &d, .b = tb};
  pthread_mutex_lock(&d.mu);
  d.log_calls = 1; d.on_mapped_hook = map_leap_hook; d.on_mapped_ctx = &l;
  pthread_mutex_unlock(&d.mu);
  SimpleStream disp, map;
  init_disp_stream(&disp, pipe);
  memset(&map, 0, sizeof map);
  uint32_t page = 5;
  ExecMap m = {.va = 0x8000200000ull, .first_page = 0, .pages = 1};
  map.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  map.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = map.ops, .nmaps = 1, .maps = &m, .npage_list = 1, .page_list = &page};
  const GpuConvertJob a = {.texture = ta, .va = 0x8000900000ull, .bytes = 4096, .to_title = 1}, b = {.texture = tb, .va = m.va, .bytes = 4096, .to_title = 1};
  execGate(e, 1);
  assert(execSubmit(e, 0, &disp.s) != 0);   // the oldest: what the mapping goes ahead of
  if (which & LEAP_A) execConvert(e, &a, 1);
  if (which & LEAP_B) execConvert(e, &b, 1);
  assert(execSubmit(e, 2, &map.s) != 0);
  execGate(e, 0);
  execDrain(e);
  assert(l.seen == 1);
  execDestroy(e);
  return l;
}
static void test_map_leap_behind_conversion(void) {
  const int alone = map_leap(LEAP_B).b_first, behind = map_leap(LEAP_A | LEAP_B).b_first, free_to_go = !map_leap(LEAP_A).any_first;
  if (!free_to_go) fprintf(stderr, "map leap: a conversion of other pages holds the mapping back\n");
  if (!alone || !behind) fprintf(stderr, "map leap: B ran before the mapping: at the head %d, behind another conversion %d\n", alone, behind);
  assert(alone && behind && free_to_go);
}

// EXEC_CONV_P5_LEAVE: a job whose page is unmapped when it is encoded, not when it was queued, is left out and has not
// failed. Jobs beside it, jobs without the bit and jobs with one mapped page are encoded.
static void leave_case(const char *batch) {
  EnvPin pin = env_pin("XNATIVE_UPLOAD_BATCH", batch);
  for (int maint = 0; maint < 2; maint++) {
    MockDev d;
    Exec *e = make_exec(&d, 1, 0);
    const uint64_t gone = 0x8000400000ull;
    ExecHandle t[5];
    for (int k = 0; k < 5; k++) t[k] = make_tex(e);
    pthread_mutex_lock(&d.mu); d.log_calls = 1; d.njob_tex_log = 0; pthread_mutex_unlock(&d.mu);
    GpuConvertJob j[5];
    memset(j, 0, sizeof j);
    for (int k = 0; k < 5; k++) { j[k].texture = t[k]; j[k].va = gone; j[k].bytes = 4096; j[k].param[5] = EXEC_CONV_P5_LEAVE; }
    j[1].va = gone + 8 * MEM_PAGE;                       // mapped
    j[2].param[5] = 0;                                   // the texture's own copy: runs as ever
    j[3].va = gone - MEM_PAGE; j[3].bytes = 2 * MEM_PAGE;   // one of its two pages is there
    const ExecCounts c0 = execCount(e);
    execGate(e, 1);
    for (int k = 0; k < 5; k++) if (maint) execConvertMaintUpload(e, &j[k], 1); else execConvert(e, &j[k], 1);
    atomic_store(&d.pg_unmapped_va, gone);
    execGate(e, 0);
    execDrain(e);
    const ExecCounts c1 = execCount(e);
    pthread_mutex_lock(&d.mu);
    assert(d.njob_tex_log == 3 && d.job_tex_log[0] == t[1] && d.job_tex_log[1] == t[2] && d.job_tex_log[2] == t[3]);
    // One item with some jobs left out, then one with none left.
    d.njob_tex_log = 0;
    pthread_mutex_unlock(&d.mu);
    if (maint) { execConvertMaintUpload(e, j, 2); execConvertMaintUpload(e, &j[4], 1); } else { execConvert(e, j, 2); execConvert(e, &j[4], 1); }
    execDrain(e);
    const ExecCounts c2 = execCount(e);
    pthread_mutex_lock(&d.mu);
    assert(d.njob_tex_log == 1 && d.job_tex_log[0] == t[1]);   // the log has an item's first job
    pthread_mutex_unlock(&d.mu);
    // Every item counts as converted: none failed.
    assert(c1.converts - c0.converts == 5 && c1.converts_left - c0.converts_left == 2);
    assert(c2.converts - c1.converts == 3 && c2.converts_left - c1.converts_left == 2);
    // The half-mapped one is counted, with the bytes that are gone; once, also when a job behind it is left out.
    assert(c1.converts_half - c0.converts_half == 1 && c1.half_bytes - c0.half_bytes == MEM_PAGE);
    assert(c2.converts_half == c1.converts_half && c2.half_bytes == c1.half_bytes);
    j[3].va += 4096; j[3].bytes -= 8192;                 // starts and ends inside its pages
    execGate(e, 1);
    if (maint) { execConvertMaintUpload(e, &j[3], 1); execConvertMaintUpload(e, &j[4], 1); } else { execConvert(e, &j[3], 1); execConvert(e, &j[4], 1); }
    if (maint) execConvertMaintUpload(e, &j[3], 2); else execConvert(e, &j[3], 2);
    execGate(e, 0);
    execDrain(e);
    const ExecCounts c3 = execCount(e);
    assert(c3.converts_half - c2.converts_half == 2 && c3.half_bytes - c2.half_bytes == 2 * (MEM_PAGE - 4096));
    assert(c3.converts_left - c2.converts_left == 2);
    execDestroy(e);
  }
  env_unpin(pin);
}
static void test_leave_unmapped_conversions(void) { leave_case("1"); leave_case("0"); }

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) return run_neg_control();
  const char *only = argc > 1 ? argv[1] : NULL;
  unsigned ran = 0;
#define RUN_T(fn) do { if (!only || strstr(#fn, only)) { fn(); ran++; } } while (0)
  RUN_T(test_concurrent_overlap_and_routing);
  RUN_T(test_map_leap_behind_conversion);
  RUN_T(test_leave_unmapped_conversions);
  RUN_T(test_upload_scope);
  RUN_T(test_up_iso);
  RUN_T(test_upload_batch);
  RUN_T(test_rw_narrow);
  RUN_T(test_s1_rw_exact);
  RUN_T(test_rowpub_contract);
  RUN_T(test_default_path_unchanged);
  RUN_T(test_wp7_map_edit_tap_order);
  RUN_T(test_upload_runs);
  RUN_T(test_progressive_batch);
  RUN_T(test_exit_drain_gate);
  RUN_T(test_exit_drain_reserved_ticket);
  RUN_T(test_fence_cross_queue_and_transitive);
  RUN_T(test_label_wait_cross_queue);
  RUN_T(test_convert_lane_coherence);
  RUN_T(test_map_sync_drains_and_syncs_back);
  RUN_T(test_out_of_order_retirement_safety);
  RUN_T(test_r86_handle_pool_reclaim);
  RUN_T(test_r86_reclaim_outlives_fast_schedule);
  RUN_T(test_r86_upload_counts_not_inherited);
  RUN_T(test_queued_export_holds_storage);
  RUN_T(test_sync_readback_out_of_order);
  RUN_T(test_scale_migration_and_serial_fallback);
  RUN_T(test_allowlist_primary_and_all_sync);
  RUN_T(test_label_merge_preserves_earlier_hw);
  RUN_T(test_map_noop_jobs_publish_to_lane_sync);
  RUN_T(test_serial_only_transition_drains_async_queues);
  RUN_T(test_pending_global_sync_and_mid_ticket_publish);
  RUN_T(test_resolve_and_blit_forced_primary);
  RUN_T(test_overlapping_32_64_label_flush);
  RUN_T(test_multiqueue_stress_monotonic_dag_and_sparse_edits);
  RUN_T(test_q2_unready_pipeline_fails_loud_no_hold);
  RUN_T(test_f11_held_cpu_signal_while_gpu_pending);
  RUN_T(test_f11_held_recycle_while_gpu_pending);
  RUN_T(test_f11_k2_release_during_hold);
  RUN_T(test_f11_k2_release_during_cap_hold);
  RUN_T(test_f11_k2_release_during_open_ticket_batch);
  RUN_T(test_replay_hooks_handles_qtype_and_max_barriers);
  RUN_T(test_replay_hooks_gate_ahead_and_queued_order);
  RUN_T(test_replay_hooks_gate_open_batch_and_destroy_while_gated);
  RUN_T(test_f12b_present2_flags_and_dropped_counter);
  RUN_T(test_f11_same_value_cpu_resignal_preserves_queued_gpu_signal);
  RUN_T(test_max_barriers_splits_mergeable_render_passes_and_serializes);
  RUN_T(test_map_convert_tap_and_queued_count);
  RUN_T(test_g05_queue_barrier_on_wait_and_wait_label);
  RUN_T(test_p1_prep_cpu_ns_can_opt_and_pass_prof);
  RUN_T(test_d11_scoped_faults_and_failed_producer);
  RUN_T(test_d11_r2_c1_to_c6_regressions);
  RUN_T(test_failed_ticket_halts_submission_preserving_ordered_retire);
  RUN_T(test_step12_explicit_conversion_homes_and_maint_signal);
  RUN_T(test_step12a_maps_reservation_ended_ok_and_cancel_drain_race);
  RUN_T(test_async_fresh_map_prefix);
  RUN_T(test_step12_r2_b1_b2_b3_b7_regressions);
  RUN_T(test_step12_r3_b2_b3_b5_b7_regressions);
  RUN_T(test_maint_revive_prio_leapfrog);
  RUN_T(test_boost_extract_tex_upload);
  RUN_T(test_waiter_grouping);
  RUN_T(test_r78_async_present2_and_batch_draw_split);
  RUN_T(test_present_keeps_the_mark);
  RUN_T(test_r78_staged_view_publication);
  RUN_T(test_r80_queue_local_convert_hw1);
  RUN_T(test_r81_async_compute_rt_build_hw1);
  RUN_T(test_r85_scoped_readback_hw2);
  RUN_T(test_r85c_uav_scoped_readback);
  RUN_T(test_rb_texw);
  RUN_T(test_rb1_tk_max);
  RUN_T(test_up_hw2);
  RUN_T(test_up_hw2_member);
  RUN_T(test_r85_scoped_readback_single_queue);
  RUN_T(test_p2_map_narrow_inflight);
  RUN_T(test_p2_map_jobs_split_ordering);
  RUN_T(test_r86_16a3_map_narrow_join);
  RUN_T(test_map_narrow_v2);
  RUN_T(test_l1_tq_fresh_map);
  RUN_T(test_l2_live_tq_map);
  RUN_T(test_a0_census);
  RUN_T(test_a2_tq_join);
  RUN_T(test_maps_live_shadow);
  RUN_T(test_maps_live_narrow);
  RUN_T(test_r86_19e1_epoch_ready);
  RUN_T(test_r86_19e1_epoch_hold);
  RUN_T(test_l0_attribution_and_shadow);
  RUN_T(test_bar_vis_policy);
  RUN_T(test_rb_slots_allocator);
  RUN_T(test_rb_slot_stamps);
  RUN_T(test_wait_all_committed);
  RUN_T(test_producer_wait);
  RUN_T(test_r86_63eg_producer_wait_counts);
  RUN_T(test_premap_export);
  RUN_T(test_rb_texw2_fallback_and_atomic_conservative);
  RUN_T(test_writer_slots_384_inflight);
  RUN_T(test_r86_75b_precise_hw0);
  RUN_T(test_hw0_watermark);
  RUN_T(test_revive_coalesce);
  RUN_T(test_hw2_burst);
  RUN_T(test_ds_early_hw2_and_uav_clear_hw1);
  RUN_T(test_wave_w1);
  RUN_T(test_hw2_burst_stops_at_submit);
  RUN_T(test_bubble_and_overlap);                             // Runway early-flush, MAINT coalescing, vis_mask & label_fallback narrowing
  RUN_T(test_fast_drive_upload_and_bubble);                   // O(log M) VA spans, O(1) handle set, MULTI_VA dedup, EarlyRo coal, map_run coal, batch-sleep flush
  RUN_T(test_coal_maps_and_pending_promote);                  // joined maps at an unmap or overlap; pending_promote on HW2 and at the batch flush
  RUN_T(test_fix_xsub_la_malformed);          // xsub_la_prepare's bounds, and the hook that promotes dense textures
  RUN_T(test_starve_attribution);                             // why hardware queue 0 stood idle, in 4 kinds, and the CLOCK_UPTIME_RAW times of submit / enc_start
  RUN_T(test_ds_early_hw2_races);   // races of early uploads on hardware queue 2
  RUN_T(test_exec_opt_min_maint);                              // min_maint_conv_seq_locked: fast path against slow path
  RUN_T(test_exec_opt_up_prep);                                // one UpScopePrep used again == without the cache
  RUN_T(test_exec_opt_map_live);                               // map_live_req's scan == reference
  RUN_T(test_fold_wait);                                       // the bounded wait of an unmap that a conflict flushed
  RUN_T(test_fold_random);
  RUN_T(test_group_multi);                                     // Multi-page fresh requests share an edit ticket
  RUN_T(test_group_failures);
  RUN_T(test_group_random);
  RUN_T(test_up_idx);
  RUN_T(test_splice_memo);
  RUN_T(test_executed_arrival_gated);
#undef RUN_T
  if (!ran) return 1;
  printf("%u async-compute exec unit tests PASSED!\n", ran);
  return 0;
}

// Tests that include this file use these helpers to plant faults and read the results.
__attribute__((unused)) static char *slurp(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); const long n = ftell(f); rewind(f);
  char *t = malloc((size_t)n + 1); assert(t && fread(t, 1, (size_t)n, f) == (size_t)n); t[n] = 0; fclose(f);
  return t;
}
__attribute__((unused)) static char *read_source(const char *path) {
  FILE *f = fopen(path, "r"); assert(f);
  fseek(f, 0, SEEK_END); const long n = ftell(f); rewind(f);
  char *s = calloc(1, (size_t)n + 1); assert(s && fread(s, 1, (size_t)n, f) == (size_t)n); fclose(f);
  return s;
}
__attribute__((unused)) static void spit(const char *path, const char *a, size_t na, const char *b, const char *c) {
  FILE *f = fopen(path, "wb"); assert(f);
  fwrite(a, 1, na, f); fputs(b, f); fputs(c, f); fclose(f);
}
