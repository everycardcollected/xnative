// The [BATCH_DRY_WAKE] counts through the real exec.c and a mock device. exec.c is included, so the test can see that the exec
// thread is asleep before it puts work: nothing here depends on a race between the two threads.
#ifndef EXEC_C
#define EXEC_C "src/exec/exec.c"
#endif
#include EXEC_C

static uint32_t g_checks, g_fail;
// The first failure ends the test: the waits after it would each run into their limit.
#undef CHECK
#define CHECK(c, ...) do { g_checks++; if (!(c)) { fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); _Exit(1); } } while (0)

// mock Mem
struct Mem { _Alignas(8) uint8_t page[MEM_PAGE]; uint64_t win[1024]; };
static Mem g_mem;
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *p, uint32_t n, uint64_t b) { (void)m; (void)va; (void)p; (void)n; (void)b; return MEM_OK; }
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) { (void)m; (void)va; return 0u; }
const void *memPagePin(Mem *m, uint32_t page) { (void)page; return m->page; }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
const uint64_t *memGpuWindowTableHost(Mem *m) { return m->win; }
MemErr memGpuSubmit(Mem *m, void *q, uint64_t t, int *b) { (void)m; (void)q; (void)t; if (b) *b = 0; return MEM_OK; }
MemErr memGpuSubmitEx(Mem *m, void *q, uint64_t t, int *b, const MemSubmitHw0 *h) { (void)h; return memGpuSubmit(m, q, t, b); }
void memGpuEnded(Mem *m, uint64_t t, int f) { (void)m; (void)t; (void)f; }
void memGpuCancelMaps(Mem *m, uint64_t t) { (void)m; (void)t; }
int memGpuFailed(Mem *m) { (void)m; return 0; }

// mock device: a ticket ends at its commit; ev holds the work and the commits in order
typedef struct { char k; uint32_t id; } Ev;   // 'w' work, 'C' commit
enum { MAX_EV = 256 };
typedef struct { Exec *e; uint32_t n; uint64_t t; Ev ev[MAX_EV]; _Atomic uint32_t work; } Dev;
static void put_ev(Dev *d, char k, uint32_t id) { if (d->n < MAX_EV) d->ev[d->n++] = (Ev){k, id}; else g_fail++; }
static void d_begin(void *p, uint32_t hw, uint64_t t, int b, const uint64_t w[EXEC_HW_QUEUES]) { (void)hw; (void)b; (void)w; ((Dev *)p)->t = t; }
static int d_jobs(void *p, const ExecConvert *j, uint32_t n) { (void)p; (void)j; (void)n; return 1; }
static void d_ops(void *p, const ExecStream *s, const ExecEncoder *pl, uint32_t ne, uint32_t from, uint32_t to, uint32_t q, uint64_t sub) {
  (void)pl; (void)ne; (void)q; (void)sub; Dev *d = p;
  for (uint32_t k = from; k < to; k++) if (s->ops[k].op == EXEC_OP_LABEL) { put_ev(d, 'w', (uint32_t)s->labels[s->ops[k].at].value); atomic_fetch_add(&d->work, 1u); }
}
static void d_commit(void *p) { Dev *d = p; put_ev(d, 'C', 0u); execTicketEnded(d->e, d->t, 0, NULL, 0u, 0u); }
static void d_post(void *p) { Dev *d = p; if (d->e) execFinish(d->e); }
static void d_drop(void *p, ExecObject *o) { (void)p; (void)o; }
static void d_row(void *p, uint32_t r) { (void)p; (void)r; }
static void d_none(void *p) { (void)p; }
static uint32_t d_out(void *p, uint32_t hw) { (void)p; (void)hw; return 2u; }   // no idle or runway cut
static void c_ended(void *c, uint64_t t, int f) { (void)c; (void)t; (void)f; }
static void c_fault(void *c, const char *k, const char *t) { (void)c; fprintf(stderr, "exec fault %s: %s\n", k, t); g_fail++; }

typedef struct { ExecStream s; ExecOp op; ExecLabel lab; } G;   // a list that writes one label
static G *g_all[64]; static uint32_t g_n;
static void on_done(ExecStream *s, void *c) { (void)s; (void)c; }
static void work(Exec *e, uint32_t q, uint32_t id) {
  G *g = calloc(1, sizeof *g); if (!g || g_n == 64u) abort();
  g_all[g_n++] = g; g->s.version = EXEC_VERSION; g->s.done = on_done;
  g->lab = (ExecLabel){.va = MEM_LO + 8ull * id, .value = id, .bytes = 8u}; g->s.nlabels = 1u; g->s.labels = &g->lab;
  g->op = (ExecOp){EXEC_OP_LABEL, 0u}; g->s.nops = 1u; g->s.ops = &g->op;
  execSubmit(e, q, &g->s);
}
static uint32_t place(const Dev *d, uint32_t id) { for (uint32_t k = 0; k < d->n; k++) if (d->ev[k].k == 'w' && d->ev[k].id == id) return k; return UINT32_MAX; }
static uint64_t g_cell; static ExecFence *g_fence;
static Exec *open_exec(Dev *d) {
  memset(d, 0, sizeof *d); memset(g_mem.page, 0, sizeof g_mem.page);
  ExecDev v; memset(&v, 0, sizeof v);
  v.self = d; v.hw_queues = 3u; v.begin = d_begin; v.jobs = d_jobs; v.ops = d_ops; v.commit = d_commit; v.post = d_post;
  v.drop = d_drop; v.row = d_row; v.faults = d_none; v.destroy = d_none; v.hw_outstanding = d_out;
  ExecConfig c; memset(&c, 0, sizeof c);
  c.queues = 3u; c.view_rows = 64u; c.sampler_rows = 16u; c.ended = c_ended; c.fault = c_fault; c.ctx = d;
  ExecErr err = EXEC_OK; Exec *e = execMake(&v, &g_mem, &c, &err);
  if (!e) { fprintf(stderr, "execMake failed\n"); exit(2); }
  d->e = e;
  execSetQueueType(e, 0u, EXEC_QUEUE_DIRECT); execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE); execSetQueueType(e, 2u, EXEC_QUEUE_COPY);
  g_cell = 0; g_fence = execFence(e, &g_cell);
  return e;
}
static void close_exec(Exec *e) {
  execDrain(e); execRbReport(e, "test"); execDestroy(e);
  for (uint32_t k = 0; k < g_n; k++) free(g_all[k]);
  g_n = 0;
}
// Waits until the thread sleeps: with no batch open (dry) or with one.
static void until_asleep(Exec *e, int dry) {
  for (uint32_t k = 0; k < 40000u; k++) {
    pthread_mutex_lock(&e->lock); const int ok = e->sleeping && e->asleep_dry == dry && e->batch.open == !dry; pthread_mutex_unlock(&e->lock);
    if (ok) return;
    usleep(50);
  }
  CHECK(0, "the exec thread never went to sleep (dry=%d)", dry);
}
static int ran(Dev *d, uint32_t n, uint32_t ms) {   // n pieces of work have run within ms
  for (uint32_t k = 0; k < ms * 10u && atomic_load(&d->work) < n; k++) usleep(100);
  return atomic_load(&d->work) >= n;
}
static void stats(Exec *e, uint32_t c, uint64_t *puts, uint64_t *sleeps, uint64_t *ns) {
  pthread_mutex_lock(&e->lock); *puts = e->dry_puts[c]; *sleeps = e->dry_sleeps[c]; *ns = e->dry_ns[c]; pthread_mutex_unlock(&e->lock);
}
static uint32_t commits(const Dev *d) { uint32_t n = 0; for (uint32_t k = 0; k < d->n; k++) n += d->ev[k].k == 'C'; return n; }

// One sleep of the exec thread: lists on queues q (a string of digits), `ms` apart, then the batch ends.
static void one_sleep(Exec *e, const char *q, uint32_t ms) {
  static uint32_t id = 100;
  until_asleep(e, 1);
  execBatchBegin(e);
  for (; *q; q++) { work(e, (uint32_t)(*q - '0'), id++ % 500u); usleep(ms * 1000u); }
  execBatchEnd(e); execDrain(e); until_asleep(e, 1);
}
static DryFrame last_frame(Exec *e, uint64_t *n) {
  pthread_mutex_lock(&e->lock); *n = e->dry_frames; const DryFrame f = e->dry_ring[(*n - 1u) % DRY_RING]; pthread_mutex_unlock(&e->lock);
  return f;
}
static size_t report_text(Exec *e, char *out, size_t max) {   // what execRbReport prints
  int p[2]; fflush(stderr); const int keep = dup(2);
  if (keep < 0 || pipe(p) || dup2(p[1], 2) < 0) abort();
  close(p[1]); execRbReport(e, "test"); fflush(stderr); dup2(keep, 2); close(keep);
  size_t n = 0; ssize_t k;
  while (n + 1u < max && (k = read(p[0], out + n, max - 1u - n)) > 0) n += (size_t)k;
  close(p[0]); out[n] = 0; return n;
}
static void frames_test(void) {
  static Dev d; uint64_t n; const uint64_t MS = 1000000u;
  Exec *e = open_exec(&d);
  // Two queues in one sleep: the time both waited counts once.
  const uint64_t f0 = xnProf3dFrame();
  one_sleep(e, "01", 10u);
  DryFrame a = last_frame(e, &n);
  CHECK(n == 1u && a.f3d == f0 && a.lists[0] == 1u && a.lists[1] == 1u && !a.lists[2], "frame 0: one main and one compute list");
  CHECK(a.held_ns[0] >= 20u * MS && a.held_ns[1] >= 10u * MS && a.held_ns[0] >= a.held_ns[1] + 10u * MS, "frame 0: held times");
  CHECK(a.union_ns == a.held_ns[0] && a.sum_ns[0] == a.held_ns[0] && a.sum_ns[1] == a.held_ns[1] && a.max_ns[0] == a.held_ns[0], "frame 0: the two waits overlap");
  // A second sleep in the same frame, copy queue only: two lists, and nothing for main+compute.
  one_sleep(e, "22", 10u);
  DryFrame b = last_frame(e, &n);
  CHECK(n == 1u && b.lists[2] == 2u && b.union_ns == a.union_ns && b.lists[0] == 1u, "frame 0: the copy queue counts apart");
  CHECK(b.sum_ns[2] >= b.held_ns[2] + 10u * MS && b.sum_ns[2] <= 2u * b.held_ns[2] - 10u * MS && b.max_ns[2] == b.held_ns[2], "frame 0: two copy lists, one 10 ms after the other");
  // Next frame but one, two sleeps: held times add up, the longest does not. The compute list comes first here.
  xnProfNoteFrame(1u, 100u); xnProfNoteFrame(2u, 100u); xnProfNoteFrame(3u, 3u);   // the last one is no 3D frame
  one_sleep(e, "10", 10u);
  a = last_frame(e, &n);
  CHECK(n == 2u && a.f3d == f0 + 2u && a.union_ns == a.held_ns[1] && a.held_ns[1] >= a.held_ns[0] + 10u * MS && !a.lists[2], "frame 2: a frame of its own, held %llu", (unsigned long long)a.held_ns[1]);
  one_sleep(e, "0", 5u);
  b = last_frame(e, &n);
  const uint64_t second = b.held_ns[0] - a.held_ns[0];
  CHECK(n == 2u && b.lists[0] == 2u && second >= 5u * MS && b.union_ns == a.union_ns + second && b.sum_ns[0] == b.held_ns[0], "frame 2: two sleeps add up");
  CHECK(b.max_ns[0] == (second > a.held_ns[0] ? second : a.held_ns[0]) && b.held_ns[1] == a.held_ns[1], "frame 2: the longest is one wait");
  // A frame with only a signal, or with nothing, is not listed.
  xnProfNoteFrame(4u, 100u);
  until_asleep(e, 1); execBatchBegin(e); execSignal(e, 0u, g_fence, 1u); execBatchEnd(e); execDrain(e); until_asleep(e, 1);
  (void)last_frame(e, &n); CHECK(n == 2u, "a signal alone is no waiting list");
  for (uint32_t k = 0; k < 18u; k++) { xnProfNoteFrame(5u + k, 100u); one_sleep(e, "0", 0u); }
  a = last_frame(e, &n); CHECK(n == 20u && a.f3d == f0 + 21u, "one entry per frame (%llu)", (unsigned long long)n);
  // The log: every frame once, in order, 14 numbers each, in us. A second report prints nothing.
  static char text[65536]; report_text(e, text, sizeof text);
  CHECK(strstr(text, "[BATCH_DRY_WAKE] test: on=0 frames=20 listed=20 (lists/sleeps/held_ms/max_ms) direct="), "the summary line: %s", text);
  uint32_t at = 0;
  for (char *l = text; (l = strstr(l, "[BATCH_DRY_WAKE_F]")); ) {
    l += strlen("[BATCH_DRY_WAKE_F]");
    while (*l == ' ') {
      uint64_t v[14];
      for (uint32_t k = 0; k < 14u; k++) { l++; char *end; v[k] = strtoull(l, &end, 10); CHECK(end != l, "a number is missing in frame %u", at); l = end; }
      CHECK(at < 20u, "too many frames");
      const DryFrame *f = &e->dry_ring[at++];
      CHECK(v[0] == f->f3d && v[1] == (f->union_ns + 500u) / 1000u, "frame %u: number and main+compute", at - 1u);
      for (uint32_t c = 0; c < 3u; c++)
        CHECK(v[2u + 4u * c] == f->lists[c] && v[3u + 4u * c] == (f->sum_ns[c] + 500u) / 1000u && v[4u + 4u * c] == (f->max_ns[c] + 500u) / 1000u &&
              v[5u + 4u * c] == (f->held_ns[c] + 500u) / 1000u, "frame %u queue %u: lists/sum/longest/held", at - 1u, c);
    }
    CHECK(*l == '\n', "a line ends after its last frame");
  }
  CHECK(at == 20u, "%u frames in the log, want 20", at);
  report_text(e, text, sizeof text); CHECK(!strstr(text, "BATCH_DRY_WAKE"), "a second report prints it again");
  // A full ring forgets the oldest frame.
  pthread_mutex_lock(&e->lock); e->dry_frames = DRY_RING; pthread_mutex_unlock(&e->lock);
  xnProfNoteFrame(30u, 100u); one_sleep(e, "0", 0u);
  a = last_frame(e, &n); CHECK(n == DRY_RING + 1u && a.f3d == xnProf3dFrame() && a.lists[0] == 1u && e->dry_ring[0].f3d == a.f3d, "the ring wraps");
  close_exec(e);
}

int main(void) {
  static Dev d; uint64_t puts, sleeps, ns;
  for (uint32_t k = 0; k < 1024u; k++) g_mem.win[k] = 0x10000000000ull;
  for (uint32_t m = 0; m < 2u; m++) for (uint32_t q = 0; q < 3u; q++) {
    // One list put while the thread sleeps with nothing open. It lies there until execBatchEnd, or until something else wakes the thread.
    Exec *e = open_exec(&d);
    until_asleep(e, 1);
    execBatchBegin(e);
    work(e, q, 1u);
    CHECK(!ran(&d, 1u, 20u), "queue %u: the first list ran before the batch ended", q);
    // Woken: the thread now sleeps with that list's batch open. The next lists do not find it asleep with nothing open.
    if (m) { execPoke(e); CHECK(ran(&d, 1u, 10000u), "queue %u: the first list did not run", q); until_asleep(e, 0); }
    work(e, q, 2u); work(e, q, 3u);
    stats(e, q, &puts, &sleeps, &ns);
    CHECK(sleeps == 1u && puts == (m ? 1u : 3u), "queue %u: %llu lists in %llu sleeps", q, (unsigned long long)puts, (unsigned long long)sleeps);
    execBatchEnd(e); execDrain(e);
    stats(e, q, &puts, &sleeps, &ns);
    CHECK(atomic_load(&d.work) == 3u && place(&d, 1u) < place(&d, 2u) && place(&d, 2u) < place(&d, 3u) && place(&d, 3u) != UINT32_MAX, "queue %u: each list runs once, in order", q);
    CHECK(ns >= 20000000u, "queue %u: the held time is counted (%llu ns)", q, (unsigned long long)ns);
    CHECK(commits(&d) == 1u, "queue %u, woken %u: %u command buffers, want 1", q, m, commits(&d));
    close_exec(e);
  }
  Exec *e = open_exec(&d);
  for (uint32_t k = 1; k <= 20u; k++) {
    until_asleep(e, 1);
    execBatchBegin(e); work(e, k % 3u, k);
    execBatchEnd(e); execDrain(e);
  }
  // Something that is not a list is counted apart and does not wake the thread. Outside a batch nothing is counted.
  until_asleep(e, 1);
  execBatchBegin(e); execSignal(e, 0u, g_fence, 1u);
  stats(e, 3u, &puts, &sleeps, &ns);
  usleep(20000);
  CHECK(puts == 1u && !__atomic_load_n(&g_cell, __ATOMIC_ACQUIRE), "a signal in a batch: %llu counted, or it woke the thread", (unsigned long long)puts);
  execBatchEnd(e); execDrain(e); until_asleep(e, 1);
  CHECK(__atomic_load_n(&g_cell, __ATOMIC_ACQUIRE) == 1u, "the signal ran after the batch");
  work(e, 0u, 21u); execDrain(e);
  uint64_t all = 0; for (uint32_t c = 0; c < 3u; c++) { stats(e, c, &puts, &sleeps, &ns); all += puts; }
  CHECK(all == 20u, "%llu lists counted, want 20", (unsigned long long)all);
  close_exec(e);
  frames_test();
  CHECK(!g_fail, "%u faults in the mock device", g_fail);
  printf("PASS exec_dry_wake (%u checks)\n", g_checks);
  return 0;
}
