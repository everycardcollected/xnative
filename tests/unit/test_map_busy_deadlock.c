// Two threads must not wait for each other: exec in map_run -> texMapped -> wait_turn, and a guest thread in current() / touch() that holds slot.busy
// and waits for MAINT 16 or in phase 1 of execProducerWait. The real src/exec/exec.c, src/tex/tex_store.c and Rust coherence (XnRa) with a mock mem
// and device, CPU only, for both sanitizers.
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../src/exec/exec_dev.h"
#include "exec.h"
#include "mem.h"
#include "tex.h"
#include "xn_ra.h"

#define CHECK(c, ...) do { \
  if (!(c)) { \
    fprintf(stderr, "FAIL %s:%d: %s ", __FILE__, __LINE__, #c); \
    fprintf(stderr, "" __VA_ARGS__); \
    fprintf(stderr, "\n"); \
    abort(); \
  } \
} while (0)

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void sleep_ms(uint32_t ms) {
  struct timespec ts = { (time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000u) };
  nanosleep(&ts, NULL);
}

// Deterministic CPU-only mock Mem (tracks VA->page map + touch hook)
enum { MOCK_NPAGES = 64, MOCK_SLOTS = 64 };
#define MOCK_VA_BASE (MEM_LO + 0x10000000ull)

struct Mem {
  pthread_mutex_t mu;
  uint64_t committed;
  uint64_t last_ended;
  int (*touch_fn)(void *ctx, uint32_t page, uint32_t part, uint32_t access);
  void *touch_ctx;
  uint32_t gpu_pages[MOCK_SLOTS];
  uint8_t page_data[MOCK_NPAGES][MEM_PAGE];
  uint32_t staged_pages[MOCK_SLOTS];
  uint8_t staged_valid[MOCK_SLOTS];
  uint64_t staged_ticket[MOCK_SLOTS];
};

static __thread uint64_t tls_fva;
static __thread uint32_t tls_fbytes;
static __thread int tls_allow_by_hand;

static uint32_t va_slot(uint64_t va) {
  if (va < MOCK_VA_BASE || va >= MOCK_VA_BASE + (uint64_t)MOCK_SLOTS * MEM_PAGE) return UINT32_MAX;
  return (uint32_t)((va - MOCK_VA_BASE) / MEM_PAGE);
}

static void mock_mem_init(Mem *m) {
  memset(m, 0, sizeof *m);
  pthread_mutex_init(&m->mu, NULL);
  for (uint32_t i = 0; i < MOCK_SLOTS; i++) m->gpu_pages[i] = i;
}
static void mock_mem_destroy(Mem *m) { pthread_mutex_destroy(&m->mu); }

static int mock_mem_fault(Mem *m, uint32_t page, uint32_t part, uint32_t access, uint64_t fva, uint32_t fbytes, int allow_bh) {
  pthread_mutex_lock(&m->mu);
  int (*fn)(void *, uint32_t, uint32_t, uint32_t) = m->touch_fn;
  void *ctx = m->touch_ctx;
  pthread_mutex_unlock(&m->mu);
  tls_fva = fva;
  tls_fbytes = fbytes;
  tls_allow_by_hand = allow_bh;
  return fn ? fn(ctx, page, part, access) : 1;
}

void memSetTouch(Mem *m, int (*fn)(void *, uint32_t, uint32_t, uint32_t), void *ctx) {
  pthread_mutex_lock(&m->mu);
  m->touch_fn = fn;
  m->touch_ctx = ctx;
  pthread_mutex_unlock(&m->mu);
}
MemErr memMark(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts, uint32_t right) {
  (void)m; (void)pages; (void)n; (void)parts; (void)right; return MEM_OK;
}
MemErr memMarkRevokeRead(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts) {
  (void)m; (void)pages; (void)n; (void)parts; return MEM_OK;
}
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  uint32_t s = va_slot(va);
  if (s >= MOCK_SLOTS) return MEM_NONE;
  pthread_mutex_lock(&m->mu);
  uint32_t p = m->gpu_pages[s];
  pthread_mutex_unlock(&m->mu);
  return p;
}
uint32_t memPageAt(Mem *m, uint64_t va) { return memGpuPageAt(m, va); }
const void *memPagePin(Mem *m, uint32_t page) {
  return (m && page < MOCK_NPAGES) ? m->page_data[page] : NULL;
}
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
uint64_t memLastTouchRange(uint32_t *bytes, int *allow_by_hand) {
  if (bytes) *bytes = tls_fbytes;
  if (allow_by_hand) *allow_by_hand = tls_allow_by_hand;
  return tls_fva;
}
uint32_t memLastTouchSrc(void) { return 0; }
int memGpuFailed(Mem *m) { (void)m; return 0; }
int memHostRead(Mem *m, uint64_t va, void *out, uint64_t bytes, uint64_t *bad) {
  (void)m; (void)va; if (bad) *bad = 0; if (out && bytes) memset(out, 0, (size_t)bytes); return 1;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  (void)m; (void)bytes;
  return (va >= MOCK_VA_BASE && va < MOCK_VA_BASE + (uint64_t)MOCK_SLOTS * MEM_PAGE) ? va : 0;
}
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
uint32_t memGpuRangeUpAlias(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)va; (void)bytes; return 0; }

static uint32_t m_refuse_map;   // test_exec_map_run.c: the n-th edit from now is refused; 0 = none
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  if (!n || va % MEM_PAGE) return MEM_ALIGN;
  if (m_refuse_map && !--m_refuse_map) return MEM_FULL;
  pthread_mutex_lock(&m->mu);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t s = va_slot(va + (uint64_t)i * MEM_PAGE);
    if (s >= MOCK_SLOTS) { pthread_mutex_unlock(&m->mu); return MEM_RANGE; }
    m->staged_pages[s] = pages ? pages[i] : MEM_NONE;
    m->staged_valid[s] = 1;
    m->staged_ticket[s] = before;
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)hw0;
  return memGpuSubmit(m, queue, ticket, barrier);
}
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  (void)queue;
  pthread_mutex_lock(&m->mu);
  int had_map = 0;
  for (uint32_t s = 0; s < MOCK_SLOTS; s++) {
    if (m->staged_valid[s] && m->staged_ticket[s] <= ticket) {
      m->gpu_pages[s] = m->staged_pages[s];
      m->staged_valid[s] = 0;
      had_map = 1;
    }
  }
  if (barrier) *barrier = had_map;
  m->committed = ticket;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) {
  (void)failed;
  pthread_mutex_lock(&m->mu);
  m->last_ended = ticket;
  pthread_mutex_unlock(&m->mu);
}

// Minimal CPU-only Mock ExecDev
typedef struct {
  Exec *e;
  Mem *mem;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint64_t cur_ticket;
  int active_finish;
  _Atomic uint32_t faults;
  _Atomic uint32_t jobs_ran;
  _Atomic uint32_t ops_ran;
} MockDev;

// A test that wants to know what the device is given, in its order (test_tm_home.c); NULL = nobody.
static void (*m_saw_jobs)(Mem *, const ExecConvert *, uint32_t n);
static void (*m_saw_ops)(Mem *, const ExecStream *, uint32_t from, uint32_t to);
static int (*m_take_ticket)(MockDev *, uint64_t);

static void *finish_thr(void *arg) {
  MockDev *d = (MockDev *)arg;
  execFinish(d->e);
  pthread_mutex_lock(&d->mu);
  d->active_finish--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return NULL;
}

static void m_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  MockDev *d = (MockDev *)self;
  (void)hw; (void)barrier; (void)wait_ev;
  pthread_mutex_lock(&d->mu);
  d->cur_ticket = ticket;
  pthread_mutex_unlock(&d->mu);
}
static void m_sync_hw(void *self, uint32_t dst_hw, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  (void)self; (void)dst_hw; (void)wait_ev;
}
static int m_jobs(void *self, const ExecConvert *j, uint32_t n) {
  MockDev *d = (MockDev *)self;
  if (m_saw_jobs) m_saw_jobs(d->mem, j, n);
  atomic_fetch_add_explicit(&d->jobs_ran, n, memory_order_relaxed);
  return 1;
}
static void m_ops(void *self, const ExecStream *s, const ExecEncoder *enc, uint32_t nenc,
                  uint32_t from, uint32_t to, uint32_t q, uint64_t num) {
  MockDev *d = (MockDev *)self; (void)enc; (void)nenc; (void)q; (void)num;
  if (m_saw_ops) m_saw_ops(d->mem, s, from, to);
  atomic_fetch_add_explicit(&d->ops_ran, to - from, memory_order_relaxed);
}
static int m_present(void *self, ExecHandle h, const int32_t r[4], uint32_t iv, uint64_t tok, uint32_t flags) {
  (void)self; (void)h; (void)r; (void)iv; (void)tok; (void)flags; return 1;
}
static void m_commit(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  pthread_mutex_unlock(&d->mu);
  execTicketEnded(d->e, t, 0, NULL, 0, 0);
}
static int m_commit_checked(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  pthread_mutex_unlock(&d->mu);
  if (!execCommitTryBegin(d->e, t)) {
    execTicketEnded(d->e, t, 1, "halted", 0, 0);
    return 0;
  }
  execCommitEnd(d->e);
  if (m_take_ticket) return m_take_ticket(d, t);
  execTicketEnded(d->e, t, 0, NULL, 0, 0);
  return 1;
}
static void m_abort_ticket(void *self, const char *why) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  pthread_mutex_unlock(&d->mu);
  execTicketEnded(d->e, t, 1, why ? why : "abort", 0, 0);
}
static void m_post(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  d->active_finish++;
  pthread_mutex_unlock(&d->mu);
  pthread_t th;
  if (pthread_create(&th, NULL, finish_thr, d) == 0) {
    pthread_detach(th);
  } else {
    pthread_mutex_lock(&d->mu);
    d->active_finish--;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
  }
}
static void m_show(void *self, uint32_t slot) { (void)self; (void)slot; }
static int m_present2(void *self, ExecHandle a, ExecHandle b, uint64_t f, uint32_t fl) {
  (void)self; (void)a; (void)b; (void)f; (void)fl; return 0;
}
static void m_show2(void *self, uint32_t slot) { (void)self; (void)slot; }
static void m_drop(void *self, ExecObject *o) { (void)self; (void)o; }
static void m_row(void *self, uint32_t r) { (void)self; (void)r; }
static int m_read(void *self, ExecHandle h, uint32_t l, uint32_t s, const uint32_t r[6], size_t b) {
  (void)self; (void)h; (void)l; (void)s; (void)r; (void)b; return 1;
}
static void m_read_out(void *self, void *out, size_t b) { (void)self; memset(out, 0, b); }
static void m_faults(void *self) { (void)self; }
static void m_cancel_maps(void *self, uint64_t before) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mem->mu);
  for (uint32_t s = 0; s < MOCK_SLOTS; s++) {
    if (d->mem->staged_valid[s] && d->mem->staged_ticket[s] == before) d->mem->staged_valid[s] = 0;
  }
  pthread_mutex_unlock(&d->mem->mu);
}
static void m_destroy(void *self) {
  MockDev *d = (MockDev *)self;
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
}

// Harness binding Exec + Tex + Mem
typedef struct {
  Mem mem;
  MockDev dev;
  Exec *exec;
  Tex *tex;
  // Synchronization hooks for deterministic race injection
  _Atomic int hook_run_gate;          // 1 = pause inside on_tex_run until hook_run_release
  _Atomic int hook_run_entered;
  _Atomic int hook_run_release;
  _Atomic int hook_run_timed_maint;   // 1 = submit async MAINT and wait up to 150ms (for neg A)
  _Atomic int hook_run_maint_done;
  _Atomic uint64_t hook_run_ticket;   // that MAINT's. Not a local: the commit comes after the wait has been given up
  _Atomic int hook_mapped_entered;
  _Atomic int hook_map_acquire_calls;
  _Atomic int hook_map_acquire_busy;
  _Atomic int hook_map_release_calls;
  _Atomic int hook_sl_gate;
  _Atomic int hook_sl_entered;
  _Atomic int hook_sl_release;
  _Atomic uint32_t last_pw_held_skip;
  _Atomic int pw_started;
  _Atomic int pw_finished;
} Harness;

static void h_on_fault(void *ctx, const char *name, const char *detail) {
  Harness *h = (Harness *)ctx;
  atomic_fetch_add(&h->dev.faults, 1u);
  fprintf(stderr, "EXEC FAULT: %s: %s\n", name ? name : "", detail ? detail : "");
}
static void h_on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx; (void)ticket; (void)failed;
}
static uint32_t h_on_premap(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                            GpuConvertJob *jobs, uint32_t max) {
  Harness *h = (Harness *)ctx;
  return texRemapExport(h->tex, va, pages, n, jobs, max);
}
static uint32_t h_on_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                            GpuConvertJob *jobs, uint32_t max) {
  Harness *h = (Harness *)ctx;
  atomic_store_explicit(&h->hook_mapped_entered, 1, memory_order_release);
  return texMapped(h->tex, va, pages, n, jobs, max);
}
static int h_on_map_acquire(void *ctx, uint64_t fence_id, const ExecMap *maps, uint32_t nmaps) {
  Harness *h = (Harness *)ctx;
  atomic_fetch_add_explicit(&h->hook_map_acquire_calls, 1, memory_order_relaxed);
  TexMapRange rv[64];
  uint32_t n = nmaps < 64u ? nmaps : 64u;
  for (uint32_t i = 0; i < n; i++) rv[i] = (TexMapRange){.va = maps[i].va, .pages = maps[i].pages, .pad = 0};
  int ok = texMapAcquire(h->tex, fence_id, rv, n);
  if (!ok) atomic_fetch_add_explicit(&h->hook_map_acquire_busy, 1, memory_order_relaxed);
  return ok;
}
static void h_on_map_release(void *ctx, uint64_t fence_id) {
  Harness *h = (Harness *)ctx;
  atomic_fetch_add_explicit(&h->hook_map_release_calls, 1, memory_order_relaxed);
  texMapRelease(h->tex, fence_id);
}

static void neg_maint_on_commit(void *ctx, uint64_t ticket) {
  _Atomic uint64_t *slot = (_Atomic uint64_t *)ctx;
  atomic_store_explicit(slot, ticket ? ticket : 1ull, memory_order_release);
}

static uint64_t h_on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  Harness *h = (Harness *)ctx;
  if (atomic_load_explicit(&h->hook_run_gate, memory_order_acquire)) {
    atomic_store_explicit(&h->hook_run_entered, 1, memory_order_release);
    while (!atomic_load_explicit(&h->hook_run_release, memory_order_acquire)) sched_yield();
  }
  if (atomic_load_explicit(&h->hook_run_timed_maint, memory_order_acquire)) {
    // Submit a MAINT convert and poll for up to 150 ms, so that --neg can see that it is starved without hanging the test.
    _Atomic uint64_t *committed = &h->hook_run_ticket;
    atomic_store(committed, 0);
    execConvertAsync(h->exec, jobs, n, neg_maint_on_commit, committed);
    uint64_t t0 = now_ns();
    while (!atomic_load_explicit(committed, memory_order_acquire) && now_ns() - t0 < 150000000ull) {
      sleep_ms(1);
    }
    uint64_t tk = atomic_load_explicit(committed, memory_order_acquire);
    atomic_store_explicit(&h->hook_run_maint_done, tk != 0 ? 1 : 0, memory_order_release);
    return tk;
  }
  return execConvertSync(h->exec, jobs, n);
}

static int h_on_sl_wait(void *ctx, const TexSlTarget *targets, uint32_t n, uint64_t epoch,
                        uint32_t flags, uint32_t mode, TexSlWaitOut *out) {
  Harness *h = (Harness *)ctx;
  if (atomic_load_explicit(&h->hook_sl_gate, memory_order_acquire)) {
    atomic_store_explicit(&h->hook_sl_entered, 1, memory_order_release);
    while (!atomic_load_explicit(&h->hook_sl_release, memory_order_acquire)) sched_yield();
  }
  ExecPwTarget pt[16];
  uint32_t cnt = n < 16u ? n : 16u;
  for (uint32_t i = 0; i < cnt; i++) pt[i] = (ExecPwTarget){.texture = targets[i].handle, .va = targets[i].va, .bytes = targets[i].bytes};
  ExecProducerWait pw;
  memset(&pw, 0, sizeof pw);
  atomic_store_explicit(&h->pw_started, 1, memory_order_release);
  int r = execProducerWait(h->exec, pt, cnt, epoch, flags, (mode & TEX_SL_WAIT_READERS) ? EXEC_PW_READERS : 0u, &pw);
  atomic_store_explicit(&h->last_pw_held_skip, pw.held_skip, memory_order_release);
  atomic_store_explicit(&h->pw_finished, 1, memory_order_release);
  if (out) {
    out->ntickets = pw.ntickets;
    out->held_skip = pw.held_skip;
    out->precommit = pw.precommit;
    out->waited = pw.waited;
    out->failed = pw.failed;
    out->dead = pw.dead;
  }
  return r;
}

static int h_on_sl_detach(void *ctx, uint32_t handle) { (void)ctx; (void)handle; return 1; }
static uint64_t h_on_rb_epoch(void *ctx) { return execArrivalEpoch(((Harness *)ctx)->exec); }

static void harness_init(Harness *h, int wire_map_fence) {
  memset(h, 0, sizeof *h);
  mock_mem_init(&h->mem);
  pthread_mutex_init(&h->dev.mu, NULL);
  pthread_cond_init(&h->dev.cv, NULL);
  h->dev.mem = &h->mem;

  h->tex = texCreate(&h->mem);
  CHECK(h->tex != NULL, "texCreate");

  ExecDev dev = {
    .self = &h->dev, .queue = (void *)0x1, .hw_queues = 1,
    .begin = m_begin, .sync_hw = m_sync_hw, .jobs = m_jobs, .ops = m_ops,
    .present = m_present, .commit = m_commit, .commit_checked = m_commit_checked,
    .abort_ticket = m_abort_ticket, .post = m_post, .show = m_show,
    .present2 = m_present2, .show2 = m_show2, .drop = m_drop, .row = m_row,
    .read = m_read, .read_out = m_read_out, .faults = m_faults,
    .cancel_maps = m_cancel_maps, .destroy = m_destroy,
  };
  ExecConfig cfg = {
    .queues = 4, .view_rows = 64, .sampler_rows = 16,
    .fault = h_on_fault, .ended = h_on_ended,
    .mapped = h_on_mapped, .premap = h_on_premap,
    .map_acquire = wire_map_fence ? h_on_map_acquire : NULL,
    .map_release = wire_map_fence ? h_on_map_release : NULL,
    .ctx = h, .clock_hz = 1000000000ull,
  };
  ExecErr err = EXEC_OK;
  h->exec = execMake(&dev, &h->mem, &cfg, &err);
  CHECK(h->exec != NULL && err == EXEC_OK, "execMake err=%d", err);
  h->dev.e = h->exec;

  texSetRun(h->tex, h_on_tex_run, h);
  texSetRbEpoch(h->tex, h_on_rb_epoch, h);
  texSetSharedLinear(h->tex, h_on_sl_wait, h_on_sl_detach, h);
  if (wire_map_fence) texSetMapWake(h->tex, (void (*)(void *))execPoke, h->exec);
}

static void harness_destroy(Harness *h) {
  execDrain(h->exec);
  CHECK(xn_coh_map_fence_active(texRa(h->tex)) == 0, "map fence must be inactive after drain");
  execDestroy(h->exec);
  texDestroy(h->tex);
  pthread_cond_destroy(&h->dev.cv);
  pthread_mutex_destroy(&h->dev.mu);
  mock_mem_destroy(&h->mem);
}

static TexDesc make_linear_desc(uint32_t w, uint32_t h) {
  TexDesc d;
  memset(&d, 0, sizeof d);
  d.format = 87; // DXGI_FORMAT_B8G8R8A8_UNORM
  d.dimension = 2;
  d.width = w;
  d.height = h;
  d.depth = 1;
  d.levels = 1;
  d.slices = 1;
  d.samples = 1;
  d.mode = 0; // linear
  return d;
}

static void sync_tex(Harness *h) {
  GpuConvertJob jobs[64];
  for (uint32_t n; (n = texSync(h->tex, jobs, 64)) > 0;) {   // until all are fetched, as sync_tex_all does
    execConvertMaintUpload(h->exec, jobs, n < 64u ? n : 64u);
    if (n <= 64u) break;
  }
  texHanded(h->tex);
}

typedef struct {
  _Atomic int done;
  _Atomic int ok;
} StreamDone;

static void on_stream_done(ExecStream *s, void *ctx) {
  (void)s;
  StreamDone *sd = (StreamDone *)ctx;
  atomic_store_explicit(&sd->ok, 1, memory_order_release);
  atomic_store_explicit(&sd->done, 1, memory_order_release);
}

typedef struct {
  Harness *h;
  uint32_t page, part, access;
  uint64_t fva;
  uint32_t fbytes;
  int allow_bh;
  _Atomic int done;
} TouchThreadArg;

static void *touch_thread_fn(void *arg) {
  TouchThreadArg *a = (TouchThreadArg *)arg;
  int r = mock_mem_fault(&a->h->mem, a->page, a->part, a->access, a->fva, a->fbytes, a->allow_bh);
  CHECK(r >= 1, "touch failed: %d", r);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

typedef struct {
  Harness *h;
  uint64_t va;
  uint32_t handle;
  _Atomic int done;
} AddThreadArg;

static void *add_thread_fn(void *arg) {
  AddThreadArg *a = (AddThreadArg *)arg;
  TexDesc d = make_linear_desc(64, 256); // 64 KiB
  TexId tid = 0;
  TexErr err = texAdd(a->h->tex, &d, a->va, a->handle, 0, 0, &tid);
  CHECK(err == TEX_OK && tid != 0, "concurrent texAdd failed: %d", err);
  texRemove(a->h->tex, tid, 0);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

// Scenario 1: Deterministic touch() -> slot.busy -> MAINT 16 vs EXEC_OP_MAP (pure + mixed + MAPS)
static void test_deadlock_touch_vs_map(void) {
  static Harness h;   // 4 MB: several of them do not fit on the stack
  harness_init(&h, 1);

  const uint64_t va0 = MOCK_VA_BASE;
  TexDesc d = make_linear_desc(64, 256); // 64 KiB (1 page)
  TexId tid = 0;
  CHECK(texAdd(h.tex, &d, va0, 1001, 0, 1, &tid) == TEX_OK, "texAdd");
  sync_tex(&h);

  for (int round = 0; round < 40; round++) {
    texGpuWroteArea(h.tex, tid, NULL, 1, 0);
    const uint32_t cur_pg = memGpuPageAt(&h.mem, va0);
    const uint32_t next_pg = (cur_pg == 0u) ? 1u : 0u;

    atomic_store(&h.hook_run_gate, 1);
    atomic_store(&h.hook_run_entered, 0);
    atomic_store(&h.hook_run_release, 0);
    atomic_store(&h.hook_mapped_entered, 0);

    // 1. Start guest thread: takes slot.busy on va0 and pauses in on_tex_run right before MAINT 16.
    TouchThreadArg ta = {.h = &h, .page = cur_pg, .part = 0, .access = MEM_R, .fva = va0 + 16, .fbytes = 4, .allow_bh = 0};
    pthread_t t_guest;
    CHECK(pthread_create(&t_guest, NULL, touch_thread_fn, &ta) == 0, "pthread_create guest");
    while (!atomic_load_explicit(&h.hook_run_entered, memory_order_acquire)) sched_yield();

    // 2. Submit EXEC_OP_MAP on va0 (in turns a stream of maps only and a mixed [COPY, MAP, COPY]).
    const int mixed = (round & 1);
    ExecOp ops[3];
    ExecCopy copies[2];
    memset(copies, 0, sizeof copies);
    copies[0] = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = MOCK_VA_BASE + 8 * MEM_PAGE, .to_va = MOCK_VA_BASE + 9 * MEM_PAGE, .bytes = 64};
    copies[1] = (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = MOCK_VA_BASE + 9 * MEM_PAGE, .to_va = MOCK_VA_BASE + 10 * MEM_PAGE, .bytes = 64};
    ExecMap map0 = {.va = va0, .first_page = 0, .pages = 1};
    uint32_t page_list[1] = { next_pg };
    StreamDone sd = {0};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION;
    s.maps = &map0; s.nmaps = 1;
    s.page_list = page_list; s.npage_list = 1;
    s.done = on_stream_done; s.ctx = &sd;
    if (mixed) {
      ops[0] = (ExecOp){EXEC_OP_COPY, 0};
      ops[1] = (ExecOp){EXEC_OP_MAP, 0};
      ops[2] = (ExecOp){EXEC_OP_COPY, 1};
      s.ops = ops; s.nops = 3; s.copies = copies; s.ncopies = 2;
    } else {
      ops[0] = (ExecOp){EXEC_OP_MAP, 0};
      s.ops = ops; s.nops = 1;
    }

    int busy_before = atomic_load(&h.hook_map_acquire_busy);
    CHECK(execSubmit(h.exec, (uint32_t)(round % 2), &s) != 0, "execSubmit map");
    // Wait until exec hits map_acquire, sees slot.busy != 0, and defers (map_busy_wait = 1).
    uint64_t wait_t0 = now_ns();
    while (atomic_load(&h.hook_map_acquire_busy) == busy_before) {
      CHECK(now_ns() - wait_t0 < 2000000000ull, "round %d: exec never deferred on map_acquire", round);
      sched_yield();
    }
    // Verify texMapped was not entered while slot.busy was held.
    CHECK(atomic_load(&h.hook_mapped_entered) == 0, "round %d: texMapped entered before busy drained!", round);

    // 3. Also spawn a concurrent texAdd -> current() on va0 while map-fence is armed (must WaitTurn cleanly).
    AddThreadArg aa = {.h = &h, .va = va0, .handle = 2000u + (uint32_t)round};
    pthread_t t_add;
    int spawned_add = (round % 4 == 0);
    if (spawned_add) CHECK(pthread_create(&t_add, NULL, add_thread_fn, &aa) == 0, "pthread_create add");

    // 4. Release guest thread to submit MAINT 16 execConvertSync -> must complete in milliseconds.
    atomic_store_explicit(&h.hook_run_release, 1, memory_order_release);
    uint64_t t0 = now_ns();
    while (!atomic_load_explicit(&ta.done, memory_order_acquire) || !atomic_load_explicit(&sd.done, memory_order_acquire)) {
      CHECK(now_ns() - t0 < 5000000000ull, "round %d: DEADLOCK between touch(MAINT 16) and map_run!", round);
      sleep_ms(1);
    }
    pthread_join(t_guest, NULL);
    if (spawned_add) pthread_join(t_add, NULL);
    CHECK(memGpuPageAt(&h.mem, va0) == next_pg, "round %d: map did not apply", round);
  }

  // Also exercise MAPS queue async batching (try_async_pages fallback when busy!).
  for (int r = 0; r < 10; r++) {
    texGpuWroteArea(h.tex, tid, NULL, 1, 0);
    const uint32_t cur_pg = memGpuPageAt(&h.mem, va0);
    const uint32_t next_pg = (cur_pg == 0u) ? 2u : 0u;
    atomic_store(&h.hook_run_gate, 1);
    atomic_store(&h.hook_run_entered, 0);
    atomic_store(&h.hook_run_release, 0);
    TouchThreadArg ta = {.h = &h, .page = cur_pg, .part = 0, .access = MEM_R, .fva = va0 + 16, .fbytes = 4, .allow_bh = 0};
    pthread_t t_guest;
    CHECK(pthread_create(&t_guest, NULL, touch_thread_fn, &ta) == 0, "pthread_create maps guest");
    while (!atomic_load_explicit(&h.hook_run_entered, memory_order_acquire)) sched_yield();

    ExecMap am0 = {.va = va0, .first_page = 0, .pages = 1};
    CHECK(execMapAsync(h.exec, &am0, 1, &next_pg, 1, NULL, NULL) != 0, "execMapAsync 0");
    uint32_t pg2 = 3u + (uint32_t)(r & 1);
    ExecMap am1 = {.va = MOCK_VA_BASE + 5 * MEM_PAGE, .first_page = 0, .pages = 1};
    CHECK(execMapAsync(h.exec, &am1, 1, &pg2, 1, NULL, NULL) != 0, "execMapAsync 1");
    sleep_ms(2);
    atomic_store_explicit(&h.hook_run_release, 1, memory_order_release);
    pthread_join(t_guest, NULL);
    execDrain(h.exec);
    CHECK(memGpuPageAt(&h.mem, va0) == next_pg, "MAPS async map applied");
  }

  CHECK(atomic_load(&h.dev.faults) == 0u, "zero exec faults");
  texRemove(h.tex, tid, 0);
  harness_destroy(&h);
  printf("PASS test_deadlock_touch_vs_map (40 mixed/pure + 10 MAPS rounds, busy_defers=%d)\n",
         atomic_load(&h.hook_map_acquire_busy));
}

// Case 2: linear memory shared with a texture: touch() -> slot.busy -> execProducerWait phase 1, against map_busy_wait
static void test_deadlock_shared_linear_pw_phase1(void) {
  static Harness h;   // 4 MB: several of them do not fit on the stack
  harness_init(&h, 1);

  const uint64_t va1 = MOCK_VA_BASE + 2 * MEM_PAGE;
  TexDesc d = make_linear_desc(64, 256); // 64 KiB (1 page)
  uint32_t handle = 3001, stencil = 0;
  TexId tid = 0;
  CHECK(texAddOrJoinEx(h.tex, &d, va1, &handle, &stencil, 1, TEX_ADD_SHARED_LINEAR, &tid) == TEX_OK, "texAdd SL");
  CHECK(texIsSharedLinear(h.tex, tid) == 1, "must be SharedLinear");
  sync_tex(&h); // Both

  // Keep it SharedLinear across writes so we can run 10 rounds.
  texSetSlKeepOnWrite(h.tex, 64);

  for (int round = 0; round < 10; round++) {
    const uint32_t cur_pg = memGpuPageAt(&h.mem, va1);
    const uint32_t next_pg = cur_pg; // same page remap still enters map_run & acquires VA fence.

    atomic_store(&h.hook_sl_gate, 1);
    atomic_store(&h.hook_sl_entered, 0);
    atomic_store(&h.hook_sl_release, 0);
    atomic_store(&h.last_pw_held_skip, 0);

    // 1. A guest thread writes and faults on a shared part that is Both: it sets slot.busy, enters on_sl_wait and stops before execProducerWait.
    TouchThreadArg ta = {.h = &h, .page = cur_pg, .part = 0, .access = MEM_W, .fva = va1 + 64, .fbytes = 4, .allow_bh = 1};
    pthread_t t_guest;
    CHECK(pthread_create(&t_guest, NULL, touch_thread_fn, &ta) == 0, "pthread_create SL guest");
    while (!atomic_load_explicit(&h.hook_sl_entered, memory_order_acquire)) sched_yield();

    // 2. Submit EXEC_OP_MAP on va1 before releasing guest thread -> arrival <= E.
    ExecOp op0 = {EXEC_OP_MAP, 0};
    ExecMap map0 = {.va = va1, .first_page = 0, .pages = 1};
    uint32_t page_list[1] = { next_pg };
    StreamDone sd = {0};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION; s.ops = &op0; s.nops = 1; s.maps = &map0; s.nmaps = 1;
    s.page_list = page_list; s.npage_list = 1; s.done = on_stream_done; s.ctx = &sd;

    int busy_before = atomic_load(&h.hook_map_acquire_busy);
    CHECK(execSubmit(h.exec, 0, &s) != 0, "execSubmit SL map");
    uint64_t wt0 = now_ns();
    while (atomic_load(&h.hook_map_acquire_busy) == busy_before) {
      CHECK(now_ns() - wt0 < 2000000000ull, "round %d: exec did not defer on SL slot.busy", round);
      sched_yield();
    }

    // 3. The guest thread goes on into execProducerWait(EXEC_PW_READERS). E = e->arrivals >= the map item's arrival, so phase 1 must see
    // h->map_busy_wait and count it as stuck (hs++).
    atomic_store_explicit(&h.hook_sl_release, 1, memory_order_release);
    uint64_t t0 = now_ns();
    while (!atomic_load_explicit(&ta.done, memory_order_acquire) || !atomic_load_explicit(&sd.done, memory_order_acquire)) {
      CHECK(now_ns() - t0 < 5000000000ull, "round %d: DEADLOCK in execProducerWait Phase 1!", round);
      sleep_ms(1);
    }
    pthread_join(t_guest, NULL);
    CHECK(atomic_load(&h.last_pw_held_skip) >= 1u, "round %d: Phase 1 must count map_busy_wait in held_skip", round);
    sync_tex(&h); // re-protect Cpu -> Both for next round
  }

  CHECK(atomic_load(&h.dev.faults) == 0u, "zero exec faults");
  texRemove(h.tex, tid, 0);
  harness_destroy(&h);
  printf("PASS test_deadlock_shared_linear_pw_phase1 (10 rounds, 0 deadlocks)\n");
}

// Scenario 3: Multithreaded chaos stress (ASan + TSan clean, 0 deadlocks)
typedef struct {
  Harness *h;
  TexId tids[4];
  _Atomic int stop;
  uint32_t id;
} StressArg;

static void *stress_guest_fn(void *arg) {
  StressArg *sa = (StressArg *)arg;
  uint64_t rng = 0x9e3779b97f4a7c15ull * (sa->id + 1u);
  for (int it = 0; it < 120; it++) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    uint32_t slot = (uint32_t)(rng & 3u);
    uint64_t va = MOCK_VA_BASE + (uint64_t)slot * MEM_PAGE;
    uint32_t pg = memGpuPageAt(&sa->h->mem, va);
    if (pg != MEM_NONE) {
      if ((rng >> 4) & 1u) texGpuWroteArea(sa->h->tex, sa->tids[slot], NULL, 1, 0);
      int r = mock_mem_fault(&sa->h->mem, pg, (uint32_t)((rng >> 8) & 3u), ((rng >> 12) & 1u) ? MEM_W : MEM_R,
                             va + ((rng >> 8) & 3u) * 16384u + 16u, 4, 1);
      CHECK(r >= 1, "stress touch failed");
    }
    if ((it & 7) == 0) {
      TexDesc d = make_linear_desc(64, 256);
      TexId tmp = 0;
      uint32_t hh = 50000u + sa->id * 1000u + (uint32_t)it;
      if (texAdd(sa->h->tex, &d, va, hh, 0, 0, &tmp) == TEX_OK && tmp) texRemove(sa->h->tex, tmp, 0);
    }
  }
  return NULL;
}

static void *stress_map_fn(void *arg) {
  StressArg *sa = (StressArg *)arg;
  uint64_t rng = 0x517cc1b727220a95ull * (sa->id + 1u);
  for (int it = 0; it < 100; it++) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    uint32_t slot = (uint32_t)(rng & 3u);
    uint64_t va = MOCK_VA_BASE + (uint64_t)slot * MEM_PAGE;
    uint32_t pg = 16u + (uint32_t)((rng >> 8) & 15u);
    ExecOp op0 = {EXEC_OP_MAP, 0};
    ExecMap map0 = {.va = va, .first_page = 0, .pages = 1};
    StreamDone sd = {0};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION; s.ops = &op0; s.nops = 1; s.maps = &map0; s.nmaps = 1;
    s.page_list = &pg; s.npage_list = 1; s.done = on_stream_done; s.ctx = &sd;
    CHECK(execSubmit(sa->h->exec, sa->id & 3u, &s) != 0, "stress submit map");
    uint64_t t0 = now_ns();
    while (!atomic_load_explicit(&sd.done, memory_order_acquire)) {
      CHECK(now_ns() - t0 < 10000000000ull, "stress map deadlock!");
      sched_yield();
    }
  }
  return NULL;
}

static void test_multithreaded_stress(void) {
  static Harness h;   // 4 MB: several of them do not fit on the stack
  harness_init(&h, 1);
  TexDesc d = make_linear_desc(64, 256);
  TexId tids[4];
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t hh = 4000u + i, st = 0;
    uint32_t fl = (i == 3) ? TEX_ADD_SHARED_LINEAR : 0u;
    CHECK(texAddOrJoinEx(h.tex, &d, MOCK_VA_BASE + (uint64_t)i * MEM_PAGE, &hh, &st, 1, fl, &tids[i]) == TEX_OK, "add");
  }
  sync_tex(&h);

  StressArg ga[4], ma[2];
  pthread_t gt[4], mt[2];
  for (uint32_t i = 0; i < 4; i++) {
    ga[i] = (StressArg){.h = &h, .id = i};
    memcpy(ga[i].tids, tids, sizeof tids);
    CHECK(pthread_create(&gt[i], NULL, stress_guest_fn, &ga[i]) == 0, "spawn guest");
  }
  for (uint32_t i = 0; i < 2; i++) {
    ma[i] = (StressArg){.h = &h, .id = i};
    CHECK(pthread_create(&mt[i], NULL, stress_map_fn, &ma[i]) == 0, "spawn map");
  }
  for (uint32_t i = 0; i < 4; i++) pthread_join(gt[i], NULL);
  for (uint32_t i = 0; i < 2; i++) pthread_join(mt[i], NULL);
  execDrain(h.exec);
  CHECK(atomic_load(&h.dev.faults) == 0u, "zero stress faults");
  for (uint32_t i = 0; i < 4; i++) texRemove(h.tex, tids[i], 0);
  harness_destroy(&h);
  printf("PASS test_multithreaded_stress (4 guest + 2 map threads, busy_defers=%d, acquires=%d, releases=%d)\n",
         atomic_load(&h.hook_map_acquire_busy), atomic_load(&h.hook_map_acquire_calls),
         atomic_load(&h.hook_map_release_calls));
}

// Scenario 4: Negative controls proving both failure modes are caught
static void test_negative_controls(void) {
  // A: without map_acquire / map_release exec sleeps in texMapped -> wait_turn and MAINT 16 never runs (hook_run_maint_done == 0 after 150 ms).
  {
    static Harness h;   // 4 MB: several of them do not fit on the stack
    harness_init(&h, 0); // No VA map-fence.
    const uint64_t va0 = MOCK_VA_BASE;
    TexDesc d = make_linear_desc(64, 256);
    TexId tid = 0;
    CHECK(texAdd(h.tex, &d, va0, 6001, 0, 1, &tid) == TEX_OK, "negA add");
    sync_tex(&h);
    texGpuWroteArea(h.tex, tid, NULL, 1, 0);

    atomic_store(&h.hook_run_gate, 1);
    atomic_store(&h.hook_run_entered, 0);
    atomic_store(&h.hook_run_release, 0);
    atomic_store(&h.hook_run_timed_maint, 1);
    atomic_store(&h.hook_run_maint_done, -1);
    atomic_store(&h.hook_mapped_entered, 0);

    TouchThreadArg ta = {.h = &h, .page = 0, .part = 0, .access = MEM_R, .fva = va0 + 16, .fbytes = 4, .allow_bh = 0};
    pthread_t t_guest;
    CHECK(pthread_create(&t_guest, NULL, touch_thread_fn, &ta) == 0, "negA guest");
    while (!atomic_load_explicit(&h.hook_run_entered, memory_order_acquire)) sched_yield();

    ExecOp op0 = {EXEC_OP_MAP, 0};
    ExecMap map0 = {.va = va0, .first_page = 0, .pages = 1};
    uint32_t next_pg = 1u;
    StreamDone sd = {0};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION; s.ops = &op0; s.nops = 1; s.maps = &map0; s.nmaps = 1;
    s.page_list = &next_pg; s.npage_list = 1; s.done = on_stream_done; s.ctx = &sd;
    CHECK(execSubmit(h.exec, 0, &s) != 0, "negA submit map");
    // Wait until exec enters texMapped (and parks inside wait_turn because slot.busy != 0!).
    while (!atomic_load_explicit(&h.hook_mapped_entered, memory_order_acquire)) sched_yield();
    sleep_ms(5);

    // Release guest thread to submit MAINT 16: with map_acquire=NULL, MAINT 16 is starved for the full 150 ms.
    atomic_store_explicit(&h.hook_run_release, 1, memory_order_release);
    pthread_join(t_guest, NULL);
    CHECK(atomic_load(&h.hook_run_maint_done) == 0,
          "NEG A failed: expected pre-fix MAINT 16 starvation without map_acquire!");
    // Once guest returned & cleared slot.busy, exec unblocked and finished cleanly.
    execDrain(h.exec);
    CHECK(atomic_load(&sd.done) == 1, "negA map completed after manual unstick");
    texRemove(h.tex, tid, 0);
    harness_destroy(&h);
    printf("PASS NEG-A: reproduced pre-fix AB-BA deadlock (MAINT 16 starved 150ms when map_acquire=NULL)\n");
  }

  // B: phase 1 of execProducerWait without the check of map_busy_wait (EXEC_UP_NEG_PW_MAP_WAIT) hangs until the flag is cleared.
  {
    static Harness h;   // 4 MB: several of them do not fit on the stack
    harness_init(&h, 1);
    execTestUploadNeg(h.exec, EXEC_UP_NEG_PW_MAP_WAIT);

    const uint64_t va1 = MOCK_VA_BASE + 2 * MEM_PAGE;
    TexDesc d = make_linear_desc(64, 256);
    uint32_t handle = 6002, stencil = 0;
    TexId tid = 0;
    CHECK(texAddOrJoinEx(h.tex, &d, va1, &handle, &stencil, 1, TEX_ADD_SHARED_LINEAR, &tid) == TEX_OK, "negB add SL");
    sync_tex(&h);

    atomic_store(&h.hook_sl_gate, 1);
    atomic_store(&h.hook_sl_entered, 0);
    atomic_store(&h.hook_sl_release, 0);
    atomic_store(&h.pw_started, 0);
    atomic_store(&h.pw_finished, 0);

    TouchThreadArg ta = {.h = &h, .page = 2, .part = 0, .access = MEM_W, .fva = va1 + 64, .fbytes = 4, .allow_bh = 1};
    pthread_t t_guest;
    CHECK(pthread_create(&t_guest, NULL, touch_thread_fn, &ta) == 0, "negB guest");
    while (!atomic_load_explicit(&h.hook_sl_entered, memory_order_acquire)) sched_yield();

    ExecOp op0 = {EXEC_OP_MAP, 0};
    ExecMap map0 = {.va = va1, .first_page = 0, .pages = 1};
    uint32_t next_pg = 2u;
    StreamDone sd = {0};
    ExecStream s;
    memset(&s, 0, sizeof s);
    s.version = EXEC_VERSION; s.ops = &op0; s.nops = 1; s.maps = &map0; s.nmaps = 1;
    s.page_list = &next_pg; s.npage_list = 1; s.done = on_stream_done; s.ctx = &sd;
    CHECK(execSubmit(h.exec, 0, &s) != 0, "negB submit map");
    while (atomic_load(&h.hook_map_acquire_busy) == 0) sched_yield();

    atomic_store_explicit(&h.hook_sl_release, 1, memory_order_release);
    while (!atomic_load_explicit(&h.pw_started, memory_order_acquire)) sched_yield();
    sleep_ms(120);
    CHECK(atomic_load_explicit(&h.pw_finished, memory_order_acquire) == 0,
          "NEG B failed: expected execProducerWait Phase 1 hang under EXEC_UP_NEG_PW_MAP_WAIT!");

    // Clear the flag and wake e->moved through execGate(1)/execGate(0) so that phase 1 goes on.
    execTestUploadNeg(h.exec, 0);
    execGate(h.exec, 1);
    execGate(h.exec, 0);
    pthread_join(t_guest, NULL);
    execDrain(h.exec);
    CHECK(atomic_load(&h.pw_finished) == 1 && atomic_load(&sd.done) == 1, "negB recovered cleanly");
    texRemove(h.tex, tid, 0);
    harness_destroy(&h);
    printf("PASS NEG-B: caught missing map_busy_wait Phase-1 skip (hung 120ms under EXEC_UP_NEG_PW_MAP_WAIT)\n");
  }
}

int main(int argc, char **argv) {
  int only_neg = (argc > 1 && strcmp(argv[1], "--neg") == 0);
  if (!only_neg) {
    test_deadlock_touch_vs_map();
    test_deadlock_shared_linear_pw_phase1();
    test_multithreaded_stress();
  }
  test_negative_controls();
  printf("ALL MAP-BUSY DEADLOCK TESTS PASSED!\n");
  return 0;
}
