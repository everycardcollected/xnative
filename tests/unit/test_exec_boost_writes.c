// A priority upload (execConvertMaintRevive, or one that execBoostMaintUploadForTex moved up) runs ahead of
// older queued draws. It must keep its place behind older queued work that writes the bytes it reads, or the texture keeps the old
// bytes. CPU only: the mock device of test_exec_async_compute.c. A page's number there is its address, but for one alias.
// test_exec_boost_writes every case
// test_exec_boost_writes --time how long an upload takes that finds one to join, behind held writes; build it without sanitizers
// test_exec_boost_writes --walk how long a boost takes behind 1000, 5000 and 15000 queued uploads; build it without sanitizers.
// -DNO_LISTS builds it with an exec.c without the lists per texture
// test_exec_boost_writes --frames TURN uploads in frames of three hardware queues with fences. TURN 1: a wait is queued ahead of its signal
// test_exec_boost_writes --neg DIR COMPILE plants faults in a copy of exec.c; each must be caught
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>
#include "exec_batch_idle.h"

#define X_VA    (MEM_LO + 0x40000000ull)     // what the upload reads
#define X_OTHER (MEM_LO + 0x41000000ull)     // a second address of the same page
#define A_VA    (MEM_LO + 0x42000000ull)     // unrelated
enum { X_BYTES = 4096 };

enum { K_FILL, K_COPY, K_CLEAR, K_LABEL, K_DISPATCH, K_KINDS };
static const char *const k_name[K_KINDS] = {"fill", "copy to memory", "buffer clear", "label", "dispatch, no known write"};
enum { H_REVIVE, H_BOOST, H_JOIN, H_KINDS };   // H_JOIN: a revive upload that finds an older one at the lane's end to join
static const char *const h_name[H_KINDS] = {"revive", "boost", "revive that could join an older one"};

typedef struct { MockDev *d; ExecHandle t; int ran, upload_first; uint64_t sub; uint32_t q; } Seen;
static void seen_ops(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  Seen *s = ctx;
  (void)ticket; (void)from; (void)to;
  if (q != s->q) return;
  pthread_mutex_lock(&s->d->mu);
  if (sub == s->sub && !s->ran) {
    s->ran = 1;
    for (uint32_t k = 0; k < s->d->w25->n; k++) if (s->d->w25->it[k].tex == s->t) s->upload_first = 1;
  }
  pthread_mutex_unlock(&s->d->mu);
}
static void remapped(ExecStream *s, void *ctx) {   // exec's thread, after the map edit: X_OTHER shows the upload's page now
  MockDev *d = ctx;
  (void)s;
  atomic_store(&d->pg_alias_va[1], X_VA); atomic_store(&d->pg_alias_va[0], X_OTHER); atomic_store(&d->range_alias_ret, MEM_RB_MULTI_VA);
}
// 1: the upload ran ahead of the older work. what: the address that work writes. map_q: the queue of an older map edit that puts the
// upload's page at X_OTHER, which shows another page until then; -1: none, X_OTHER shows it from the start.
static int run(int how, int kind, uint64_t what, int map_q) {
  static MockDev d;
  W25Log log = {0};
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), t = make_tex(e), t0 = make_tex(e);
  execObject(t)->usage = execObject(t0)->usage = 1;
  execObject(t)->object = execObject(t0)->object = (void *)0x1;
  if (what == X_OTHER && map_q < 0) { atomic_store(&d.pg_alias_va[0], X_OTHER); atomic_store(&d.pg_alias_va[1], X_VA); atomic_store(&d.range_alias_ret, MEM_RB_MULTI_VA); }
  SimpleStream first, before, w, mv = {0};
  init_disp_stream(&first, pipe); init_disp_stream(&before, pipe); init_disp_stream(&w, pipe);
  ExecCopy cp = {.kind = kind == K_FILL ? EXEC_COPY_FILL : EXEC_COPY_MEMORY, .from_va = A_VA + 0x100000, .to_va = what, .bytes = 4096, .fill = 7};
  ExecClear cl = {.to_va = what, .bytes = 4096};
  ExecLabel lb = {.va = what, .value = 1, .bytes = 8};
  if (kind == K_FILL || kind == K_COPY) { w.ops[0] = (ExecOp){EXEC_OP_COPY, 0}; w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .ncopies = 1, .copies = &cp}; }
  if (kind == K_CLEAR) { w.ops[0] = (ExecOp){EXEC_OP_CLEAR, 0}; w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .nclears = 1, .clears = &cl}; }
  if (kind == K_LABEL) { w.ops[0] = (ExecOp){EXEC_OP_LABEL, 0}; w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .nlabels = 1, .labels = &lb}; }
  const ExecMap me = {.va = X_OTHER, .first_page = 0, .pages = 1};
  const uint32_t page = m_gpu_page_at(&d, X_VA);
  mv.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  mv.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = mv.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &page, .done = remapped, .ctx = &d};
  assert(execSubmit(e, 0, &first.s));          // exec's first ticket is special
  execDrain(e);
  Seen s = {.d = &d, .t = t};
  const GpuConvertJob j = {.texture = t, .va = X_VA, .bytes = X_BYTES}, j0 = {.texture = t0, .va = A_VA + 0x200000, .bytes = X_BYTES};
  execGate(e, 1);                              // everything is queued before exec looks
  pthread_mutex_lock(&d.mu); d.w25 = &log; d.on_ops_hook = seen_ops; d.on_ops_ctx = &s; pthread_mutex_unlock(&d.mu);
  if (map_q >= 0) {                            // behind older work, so that exec asks about the upload while the map edit still waits
    assert(execSubmit(e, (uint32_t)map_q, &before.s));
    assert(execSubmit(e, (uint32_t)map_q, &mv.s));
  }
  if (how == H_JOIN) execConvertMaintRevive(e, &j0, 1);
  const uint64_t sub = execSubmit(e, 0, &w.s);
  assert(sub);
  pthread_mutex_lock(&d.mu); s.sub = sub; pthread_mutex_unlock(&d.mu);
  if (how == H_BOOST) { execConvertMaintUpload(e, &j, 1); assert(execBoostMaintUploadForTex(e, t)); }
  else execConvertMaintRevive(e, &j, 1);
  execGate(e, 0);
  execDrain(e);
  pthread_mutex_lock(&d.mu);
  int up = 0;
  for (uint32_t k = 0; k < log.n; k++) up |= log.it[k].tex == t;
  d.w25 = NULL; d.on_ops_hook = NULL;
  pthread_mutex_unlock(&d.mu);
#ifndef NO_COUNTS                              // to build it with an exec.c without the check
  const ExecCounts n = execCount(e);
  const int counted = how == H_JOIN || (s.upload_first ? n.uploads_ahead && !n.uploads_kept : n.uploads_kept && !n.uploads_ahead);
  if (!counted) { printf("FAIL %s, %s: the counts say ahead=%llu kept=%llu\n", h_name[how], k_name[kind], (unsigned long long)n.uploads_ahead, (unsigned long long)n.uploads_kept); exit(1); }
#endif
  if (!s.ran || !up) { printf("FAIL %s, %s: ran=%d uploaded=%d\n", h_name[how], k_name[kind], s.ran, up); exit(1); }
  execDestroy(e);
  return s.upload_first;
}
// exec has taken a map edit out of its queue and stands right before the change of the page table.
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; int armed, there, go; } Stop;
static void *stop_begin(void *ctx, int fresh) {
  Stop *p = ctx;
  (void)fresh;
  pthread_mutex_lock(&p->mu);
  if (p->armed) {
    p->armed = 0; p->there = 1; pthread_cond_broadcast(&p->cv);
    while (!p->go) pthread_cond_wait(&p->cv, &p->mu);
  }
  pthread_mutex_unlock(&p->mu);
  return NULL;
}
static void stop_end(void *ctx, uint64_t ticket, int barrier, int used) { (void)ctx; (void)ticket; (void)barrier; (void)used; }
// While exec stands there: a fill through X_OTHER, where the edit puts the upload's page, then the upload, with an older one to join.
// 1: the upload ran ahead of the fill. *joins: afterwards, with a fill elsewhere, an upload joins an older one again.
static int run_taken(uint32_t map_q, int *joins) {
  static MockDev d;
  W25Log log = {0};
  Stop p = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .armed = 1};
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), t = make_tex(e), t0 = make_tex(e);
  execObject(t)->usage = execObject(t0)->usage = 1;
  execObject(t)->object = execObject(t0)->object = (void *)0x1;
  SimpleStream first, w, w2, mv = {0};
  init_disp_stream(&first, pipe);
  ExecCopy cp = {.kind = EXEC_COPY_FILL, .to_va = X_OTHER, .bytes = 4096, .fill = 7}, cp2 = cp;
  cp2.to_va = A_VA;
  w.ops[0] = w2.ops[0] = (ExecOp){EXEC_OP_COPY, 0};
  w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .ncopies = 1, .copies = &cp};
  w2.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w2.ops, .ncopies = 1, .copies = &cp2};
  const ExecMap me = {.va = X_OTHER, .first_page = 0, .pages = 1};
  const uint32_t page = m_gpu_page_at(&d, X_VA);
  mv.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  mv.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = mv.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &page, .done = remapped, .ctx = &d};
  assert(execSubmit(e, 0, &first.s));
  execDrain(e);
  Seen s = {.d = &d, .t = t};
  const GpuConvertJob j = {.texture = t, .va = X_VA, .bytes = X_BYTES}, j0 = {.texture = t0, .va = A_VA + 0x200000, .bytes = X_BYTES};
  execSetFreshMapHooks(e, stop_begin, stop_end, &p);
  execGate(e, 1);
  pthread_mutex_lock(&d.mu); d.w25 = &log; d.on_ops_hook = seen_ops; d.on_ops_ctx = &s; pthread_mutex_unlock(&d.mu);
  assert(execSubmit(e, map_q, &mv.s));
  execConvertMaintRevive(e, &j0, 1);
  execGate(e, 0);
  pthread_mutex_lock(&p.mu);
  while (!p.there) pthread_cond_wait(&p.cv, &p.mu);
  pthread_mutex_unlock(&p.mu);
  assert(m_gpu_page_at(&d, X_OTHER) != page);
  const uint64_t sub = execSubmit(e, 0, &w.s);
  assert(sub);
  pthread_mutex_lock(&d.mu); s.sub = sub; pthread_mutex_unlock(&d.mu);
  execConvertMaintRevive(e, &j, 1);
  pthread_mutex_lock(&p.mu); p.go = 1; pthread_cond_broadcast(&p.cv); pthread_mutex_unlock(&p.mu);
  execDrain(e);
  int up = 0;
  pthread_mutex_lock(&d.mu);
  for (uint32_t k = 0; k < log.n; k++) up |= log.it[k].tex == t;
  d.w25 = NULL; d.on_ops_hook = NULL;
  pthread_mutex_unlock(&d.mu);
  if (!s.ran || !up) { printf("FAIL a map edit just taken: ran=%d uploaded=%d\n", s.ran, up); exit(1); }
  const uint64_t ahead = execCount(e).uploads_ahead;
  execGate(e, 1);
  assert(execSubmit(e, 0, &first.s));
  execConvertMaintRevive(e, &j0, 1);
  assert(execSubmit(e, 0, &w2.s));
  execConvertMaintRevive(e, &j, 1);
  execGate(e, 0);
  execDrain(e);
  *joins = execCount(e).uploads_ahead - ahead == 1u;   // one item, not two
  execDestroy(e);
  return s.upload_first;
}
// Work that a wait holds, then an upload, then the signal, then an upload that could join the first one and would run before that work.
// 1: it did. what: what the held fill writes. edit: held is a page edit of that address instead.
static void edited(ExecStream *s, void *ctx) {
  Seen *n = ctx;
  (void)s;
  pthread_mutex_lock(&n->d->mu);
  n->ran = 1;
  for (uint32_t k = 0; k < n->d->w25->n; k++) if (n->d->w25->it[k].tex == n->t) n->upload_first = 1;
  pthread_mutex_unlock(&n->d->mu);
}
static int run_held(uint64_t what, int edit) {
  static MockDev d;
  static uint64_t cell; cell = 0;
  W25Log log = {0};
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), t = make_tex(e), t0 = make_tex(e);
  ExecFence *f = execFence(e, &cell);
  execObject(t)->usage = execObject(t0)->usage = 1;
  execObject(t)->object = execObject(t0)->object = (void *)0x1;
  Seen s = {.d = &d, .t = t, .q = 1};
  SimpleStream first, w = {0};
  init_disp_stream(&first, pipe);
  const ExecCopy cp = {.kind = EXEC_COPY_FILL, .to_va = what, .bytes = 4096, .fill = 7};
  const ExecMap me = {.va = what, .first_page = 0, .pages = 1};
  const uint32_t page = 77;
  w.ops[0] = (ExecOp){edit ? EXEC_OP_MAP : EXEC_OP_COPY, 0};
  w.s = edit ? (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &page, .done = edited, .ctx = &s}
             : (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .ncopies = 1, .copies = &cp};
  assert(execSubmit(e, 0, &first.s));
  execDrain(e);
  const GpuConvertJob j = {.texture = t, .va = X_VA, .bytes = X_BYTES}, j0 = {.texture = t0, .va = A_VA + 0x200000, .bytes = X_BYTES};
  execGate(e, 1);
  pthread_mutex_lock(&d.mu); d.w25 = &log; if (!edit) d.on_ops_hook = seen_ops; d.on_ops_ctx = &s; pthread_mutex_unlock(&d.mu);
  execWait(e, 1, f, 1);
  const uint64_t sub = execSubmit(e, 1, &w.s);
  assert(sub);
  pthread_mutex_lock(&d.mu); s.sub = sub; pthread_mutex_unlock(&d.mu);
  execConvertMaintRevive(e, &j0, 1);
  execSignal(e, 0, f, 1);
  execConvertMaintRevive(e, &j, 1);
  execGate(e, 0);
  execDrain(e);
  int up = 0;
  pthread_mutex_lock(&d.mu);
  for (uint32_t k = 0; k < log.n; k++) up |= log.it[k].tex == t;
  d.w25 = NULL; d.on_ops_hook = NULL;
  pthread_mutex_unlock(&d.mu);
  if (!s.ran || !up) { printf("FAIL held work: ran=%d uploaded=%d\n", s.ran, up); exit(1); }
  execDestroy(e);
  return s.upload_first;
}
// An older fill through X_OTHER and an upload from X_VA. They share a page only once a queued page edit has run. 1: the upload ran before the fill.
enum { E_LATER, E_OWN, E_OWN_HELD, E_CASES };
static const char *const e_name[E_CASES] = {
  "a held fill, seen as harmless while another write is in the way; then an edit gives its address the upload's page",
  "an edit of the upload's own address, an upload to join, then a fill of the page it gets",
  "an edit of the upload's own address, a held fill of the page it gets, then an upload to join"};
static void own_remapped(ExecStream *s, void *ctx) {   // exec's thread, after the map edit: X_VA shows X_OTHER's page now
  MockDev *d = ctx;
  (void)s;
  atomic_store(&d->pg_alias_va[1], X_OTHER); atomic_store(&d->pg_alias_va[0], X_VA); atomic_store(&d->range_alias_ret, MEM_RB_MULTI_VA);
}
static int run_edit(int kase) {
  static MockDev d;
  static uint64_t cell; cell = 0;
  W25Log log = {0};
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), t = make_tex(e), t0 = make_tex(e);
  ExecFence *f = execFence(e, &cell);
  execObject(t)->usage = execObject(t0)->usage = 1;
  execObject(t)->object = execObject(t0)->object = (void *)0x1;
  Seen s = {.d = &d, .t = t, .q = kase == E_OWN_HELD ? 1 : 0};
  SimpleStream first, w = {0}, b = {0}, mv = {0};
  init_disp_stream(&first, pipe);
  const ExecCopy cw = {.kind = EXEC_COPY_FILL, .to_va = X_OTHER, .bytes = 4096, .fill = 7}, cb = {.kind = EXEC_COPY_FILL, .to_va = X_VA, .bytes = 4096, .fill = 8};
  const ExecMap me = {.va = kase == E_LATER ? X_OTHER : X_VA, .first_page = 0, .pages = 1};
  const uint32_t page = m_gpu_page_at(&d, kase == E_LATER ? X_VA : X_OTHER);
  w.ops[0] = b.ops[0] = (ExecOp){EXEC_OP_COPY, 0};
  w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .ncopies = 1, .copies = &cw};
  b.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = b.ops, .ncopies = 1, .copies = &cb};
  mv.ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  mv.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = mv.ops, .nmaps = 1, .maps = &me, .npage_list = 1, .page_list = &page, .done = kase == E_LATER ? remapped : own_remapped, .ctx = &d};
  assert(execSubmit(e, 0, &first.s));
  execDrain(e);
  const GpuConvertJob j = {.texture = t, .va = X_VA, .bytes = X_BYTES}, j0 = {.texture = t0, .va = A_VA + 0x200000, .bytes = X_BYTES};
  execGate(e, 1);
  pthread_mutex_lock(&d.mu); d.w25 = &log; d.on_ops_hook = seen_ops; d.on_ops_ctx = &s; pthread_mutex_unlock(&d.mu);
  if (kase != E_LATER) assert(execSubmit(e, EXEC_MAPS_QUEUE, &mv.s));
  if (kase == E_LATER) execWait(e, 0, f, 1);
  if (kase == E_OWN) execConvertMaintRevive(e, &j0, 1);
  if (kase == E_OWN_HELD) execWait(e, 1, f, 1);
  const uint64_t sub = execSubmit(e, s.q, &w.s);
  assert(sub);
  pthread_mutex_lock(&d.mu); s.sub = sub; pthread_mutex_unlock(&d.mu);
  if (kase == E_LATER) { assert(execSubmit(e, 1, &b.s)); assert(execSubmit(e, EXEC_MAPS_QUEUE, &mv.s)); execSignal(e, 1, f, 1); }
  if (kase == E_OWN_HELD) { execConvertMaintRevive(e, &j0, 1); execSignal(e, 0, f, 1); }
  execConvertMaintRevive(e, &j, 1);
  execGate(e, 0);
  execDrain(e);
  int up = 0;
  pthread_mutex_lock(&d.mu);
  for (uint32_t k = 0; k < log.n; k++) up |= log.it[k].tex == t;
  d.w25 = NULL; d.on_ops_hook = NULL;
  pthread_mutex_unlock(&d.mu);
  if (!s.ran || !up) { printf("FAIL %s: ran=%d uploaded=%d\n", e_name[kase], s.ran, up); exit(1); }
  execDestroy(e);
  return s.upload_first;
}
#ifndef NO_LISTS
// The same calls twice, on an executor that walks the whole queue for a boost (execTestBoostWalk) and then on one with a list per texture: after every
// call the queue holds the same items in the same order. The second one also compares its lists with the walk itself (XNATIVE_UP_IDX_CHECK=1).
enum { L_TEX = 24, L_JOBS = 40, L_OPS = 140, L_DUMP = 1 << 16 };
static uint32_t l_rng;
static uint32_t l_rnd(uint32_t n) { l_rng ^= l_rng << 13; l_rng ^= l_rng >> 17; l_rng ^= l_rng << 5; return l_rng % n; }
static uint64_t *l_was; static size_t l_cap;   // what the walk's run left behind: per call its answer, a length and the queue
static uint32_t l_boosts, l_moved;
static void lists_side(uint32_t seed, int walk) {
  static uint64_t now[L_DUMP];
  static MockDev d; static SimpleStream sd;
  size_t at = 0;
  ExecHandle t[L_TEX];
  l_rng = seed * 2654435761u | 1u;
  EnvPin pin = env_pin("XNATIVE_UP_IDX_CHECK", walk ? "0" : "1");
  Exec *e = make_exec(&d, 1, 0);
  env_unpin(pin);
  if (walk) execTestBoostWalk(e);
  const ExecHandle pipe = make_compute_pipe(e);
  const ExecObject ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
  for (uint32_t k = 0; k < L_TEX; k++) { t[k] = execAdd(e, &ro); execObject(t[k])->self_handle = t[k]; if (k % 8 == 7) execObject(t[k])->usage = 3; }
  init_disp_stream(&sd, pipe);
  execGate(e, 1);
  for (uint32_t op = 0; op < L_OPS; op++) {
    const uint32_t what = l_rnd(20), few = 1 + l_rnd(L_TEX), a = l_rnd(L_TEX), n = what < 4 ? 33 + l_rnd(8) : 1 + l_rnd(6);
    GpuConvertJob j[L_JOBS];
    memset(j, 0, sizeof j);
    for (uint32_t k = 0; k < n; k++) {
      const uint32_t x = l_rnd(few), page = l_rnd(256), pages = 1 + l_rnd(3), title = l_rnd(100) == 0;
      j[k] = (GpuConvertJob){.texture = t[x], .va = 0x8000010000ull + 0x1000ull * page, .bytes = 4096u * pages, .to_title = title && what < 9};
    }
    uint64_t said = 0;
    if (what < 9) execConvertMaintUpload(e, j, n);
    else if (what < 12) execConvertMaintEarlyRo(e, j, n);
    else if (what < 13) execConvertMaintRevive(e, j, n);
    else if (what < 14) assert(execSubmit(e, 0, &sd.s));
    else if (what < 15) execObject(t[a])->usage ^= 2u;
    else { said = (uint64_t)execBoostMaintUploadForTex(e, t[a]); if (walk) { l_boosts++; l_moved += said != 0; } }
    const uint32_t len = execTestMaintDump(e, t[0], now, L_DUMP);
    assert(len <= L_DUMP);
    if (walk) {
      if (at + len + 2 > l_cap) { l_cap = (at + len + 2) * 2; l_was = realloc(l_was, l_cap * sizeof *l_was); assert(l_was); }
      l_was[at] = said; l_was[at + 1] = len; memcpy(l_was + at + 2, now, len * sizeof *now);
      at += len + 2;
    } else {
      const int same = l_was[at + 1] == len && !memcmp(l_was + at + 2, now, len * sizeof *now);
      if (l_was[at] != said || !same) {
        printf("FAIL the lists per texture: seed %u, call %u (%u): the walk says %d, the list %d, the queues are %s\n", seed, op, what, (int)l_was[at], (int)said, same ? "the same" : "different");
        fflush(stdout); _exit(1);
      }
      at += len + 2;
    }
    if (l_rnd(60) == 0) { execGate(e, 0); execDrain(e); execGate(e, 1); }   // and again from an empty queue
  }
  // exec takes items out, from the front and from the middle, while boosts and uploads go on. Every other seed quits with a full queue instead.
  if (!walk && seed % 2) {
    execGate(e, 0);
    for (uint32_t op = 0; op < 60; op++) {
      const uint32_t what = l_rnd(8);
      GpuConvertJob j = {.texture = t[l_rnd(L_TEX)], .va = 0x8000010000ull + 0x1000ull * l_rnd(256), .bytes = 4096};
      if (what < 2) execConvertMaintUpload(e, &j, 1);
      else if (what < 3) execConvertMaintEarlyRo(e, &j, 1);
      else if (what < 4) assert(execSubmit(e, 0, &sd.s));
      else (void)execBoostMaintUploadForTex(e, t[l_rnd(L_TEX)]);
    }
    execDrain(e);
    for (uint32_t k = 0; k < L_TEX; k++) if (execObject(t[k])->up_first || execObject(t[k])->up_last) { printf("FAIL the lists per texture: seed %u: one is not empty after all has run\n", seed); fflush(stdout); _exit(1); }
  }
  execDestroy(e);
}
static int lists(void) {   // in a process of its own: exec aborts on a difference
  enum { SEEDS = 60 };
  fflush(stdout);
  const pid_t p = fork();
  if (!p) { for (uint32_t k = 1; k <= SEEDS; k++) { lists_side(k, 1); lists_side(k, 0); } printf("ok   %u of %u boosts moved something\n", l_moved, l_boosts); fflush(stdout); _exit(!l_moved || l_moved == l_boosts); }
  int st = -1;
  assert(p > 0 && waitpid(p, &st, 0) == p);
  const int ok = WIFEXITED(st) && !WEXITSTATUS(st);
  printf("%s the lists per texture move what the walk over the whole queue moves, %d random orders (status %d)\n", ok ? "ok  " : "FAIL", SEEDS, st);
  return !ok;
}
#endif
static int cases(void) {
  static const struct { uint64_t va; const char *name; int ahead; } at[] = {
    {X_VA, "writes the upload's bytes", 0}, {X_OTHER, "writes them through another address", 0}, {A_VA, "writes elsewhere", 1}};
  int bad = 0;
  for (int how = 0; how < H_KINDS; how++) for (int k = 0; k < K_KINDS; k++) for (int a = 0; a < 3; a++) {
    const int want = k == K_DISPATCH ? 1 : at[a].ahead;
    if (k == K_DISPATCH && a) continue;
    const int got = run(how, k, at[a].va, -1), ok = got == want;
    printf("%s %s; older %s %s: the upload %s\n", ok ? "ok  " : "FAIL", h_name[how], k_name[k], k == K_DISPATCH ? "" : at[a].name, got ? "goes ahead" : "keeps its place");
    bad |= !ok;
  }
  for (int how = 0; how < H_KINDS; how++) for (int k = 0; k < K_DISPATCH; k++) for (int q = 0; q < 2; q++) {
    const int got = run(how, k, X_OTHER, q);
    printf("%s %s; older %s through an address that a map edit queued on %s queue gives the upload's page: the upload %s\n", got ? "FAIL" : "ok  ",
           h_name[how], k_name[k], q ? "another" : "the same", got ? "goes ahead" : "keeps its place");
    bad |= got;
  }
  static const struct { uint64_t va; int edit, first; const char *name; } hold[] = {
    {X_VA, 0, 0, "fill of the upload's bytes"}, {X_OTHER, 0, 1, "fill elsewhere"}, {X_VA, 1, 0, "page edit of the upload's address"}, {X_OTHER, 1, 1, "page edit elsewhere"}};
  for (uint32_t k = 0; k < sizeof hold / sizeof *hold; k++) {
    const int got = run_held(hold[k].va, hold[k].edit), ok = got == hold[k].first;
    printf("%s a wait holds a %s, its signal comes behind an upload to join: the upload %s\n", ok ? "ok  " : "FAIL", hold[k].name, got ? "runs before it" : "runs behind it");
    bad |= !ok;
  }
  for (uint32_t q = 0; q < 2; q++) {
    int joins = 0;
    const int got = run_taken(q ? EXEC_MAPS_QUEUE : 1u, &joins);
    printf("%s fill through an address whose map edit exec has just taken from %s: the upload %s\n", got ? "FAIL" : "ok  ", q ? "the lane for page edits" : "a game queue", got ? "goes ahead" : "keeps its place");
    printf("%s after that edit an upload %s\n", joins ? "ok  " : "FAIL", joins ? "joins an older one again" : "no longer joins an older one");
    bad |= got || !joins;
  }
  for (int k = 0; k < E_CASES; k++) {
    const int got = run_edit(k);
    printf("%s %s: the upload runs %s the fill\n", got ? "FAIL" : "ok  ", e_name[k], got ? "before" : "behind");
    bad |= got;
  }
#ifndef NO_LISTS
  bad |= lists();
#endif
  return bad;
}

static const struct { const char *what, *from, *to; } mut[] = {
  {"nothing holds a priority upload back", "if (q != MAINT && qi->kind == SUBMIT && (stream_writes_reads(e, qi->stream, &r) || stream_maps_reads(e, qi->stream, &r))) {", "if (0 && q != MAINT && qi->kind == SUBMIT && (stream_writes_reads(e, qi->stream, &r) || stream_maps_reads(e, qi->stream, &r))) {"},
  {"an upload joins one that is ahead of the write", " && !written_since_locked(e, ti->arrival, jobs, n) && ", " && "},
  {"addresses are compared, not pages", "    const uint32_t x = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);\n    if (x == MEM_NONE ||", "    const uint32_t x = (uint32_t)(p & 0x3fffffu);\n    if (x == MEM_NONE ||"},
  {"copies are left out", "k < s->ncopies; k++) {\n    const ExecCopy *c = &s->copies[k];\n    if ((c->kind", "k < 0 * s->ncopies; k++) {\n    const ExecCopy *c = &s->copies[k];\n    if ((c->kind"},
  {"clears are left out", "k < s->nclears; k++) if (!s->clears[k].texture && up_reads", "k < 0 * s->nclears; k++) if (!s->clears[k].texture && up_reads"},
  {"labels are left out", "k < s->nlabels; k++) if (up_reads", "k < 0 * s->nlabels; k++) if (up_reads"},
  {"map edits are not looked at", "static int stream_maps_reads(const Exec *e, const ExecStream *s, UpReads *r) {\n  for (uint32_t k = 0; k < s->nmaps;", "static int stream_maps_reads(const Exec *e, const ExecStream *s, UpReads *r) {\n  for (uint32_t k = 0; k < 0 * s->nmaps;"},
  {"an upload joins one although a map edit waits", "if (seen > UP_JOIN_WRITES || edit_moves_reads(", "if (seen > UP_JOIN_WRITES || 0 * edit_moves_reads("},
  {"writes seen before the map edit ran are not looked at again", "e->splice_tab += moved;", "(void)moved;"},
  {"a map edit that exec has just taken is forgotten", "if (e->map_taken) return 1;", "if (0 && e->map_taken) return 1;"},
  {"an edit of the upload's own address is forgotten", "return !map_only(s) || map_stream_overlaps_conv(s, up) || stream_maps", "(void)up; return stream_maps"},
  {"held work is forgotten", "&& !held_write_locked(e, ti->arrival, jobs, n)) {", ") {"},
  {"held page edits are forgotten", "(!map_only(s) || map_stream_overlaps_conv(s, &up))", "0"},
  {"a map edit once taken counts for ever", "e->map_taken = 0;   //", ";   //"},
  {"jobs that join an item are not in the lists", "  up_list_add_locked(e, ti, jobs, n);\n", "  (void)e;\n"},
  {"an item that leaves stays in the lists", "  up_list_drop_locked(e, i);\n", ""},
  {"a split item stays in the texture's list", "if (x) up_node_drop_locked(e, ho, x);", "(void)x;"},
  {"an item taken from the middle leaves the next one a wrong place", "      at_set(pp);\n      if (!m->next) e->queue", "      if (!m->next) e->queue"},
  {"an item taken from the front leaves the next one a wrong place", "    at_set(&best->head);\n", ""},
  {"a job to the title is not noticed", "it->up_wb = 1; continue;", "continue;"},
  {"writable textures beside it are not looked at", "all_ro_up && k < it->n; k++)", "0 && all_ro_up && k < it->n; k++)"},
  {"a long item is moved whole", "int all_ro_up = it->n <= 32u;", "int all_ro_up = 1;"},
  {"a texture's second job in an item is not counted", "e->up_nodes[o->up_last].n++; continue;", "continue;"},
  {"only the oldest item is moved", "      boosted |= boost_item_locked(e, it, h, boost_by_list(", "      if (!boosted) boosted = boost_item_locked(e, it, h, boost_by_list("},
  {"a split goes to the front of the queue", "  Item **at = it->at;\n", "  Item **at = &e->queue[MAINT].head;\n"},
};
static int by_value(const void *a, const void *b) { const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
enum { LISTS = 48, COPIES = 8, EVERY4 = 4 };
static void writes_stream(SimpleStream *st, ExecCopy *cp, ExecOp *op, uint32_t n, uint64_t va) {
  memset(st, 0, sizeof *st);
  for (uint32_t k = 0; k < n; k++) { cp[k] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = va + k * 0x10000ull, .bytes = 4096, .fill = 7}; op[k] = (ExecOp){EXEC_OP_COPY, k}; }
  st->s = (ExecStream){.version = EXEC_VERSION, .nops = n, .ops = op, .ncopies = n, .copies = cp};
}
static void times(uint32_t writes, uint32_t pages) {
  enum { ROUNDS = 40, TRIES = 100 };
  static MockDev d; static SimpleStream first, w[64]; static ExecCopy cp[64][8]; static ExecOp op[64][8];
  static uint64_t ns[ROUNDS * TRIES], cell; cell = 0;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e), t = make_tex(e);
  ExecFence *f = execFence(e, &cell);
  execObject(t)->usage = 1; execObject(t)->object = (void *)0x1;
  init_disp_stream(&first, pipe);
  assert(execSubmit(e, 0, &first.s)); execDrain(e);
  for (uint32_t k = 0; k < writes / 8 + 1; k++) if (k * 8 < writes) writes_stream(&w[k], cp[k], op[k], writes - k * 8 < 8 ? writes - k * 8 : 8, A_VA + k * 0x100000ull);
  for (uint32_t r = 0, at = 0; r < ROUNDS; r++) {
    execGate(e, 1);
    execWait(e, 1, f, r + 1);
    for (uint32_t k = 0; k * 8 < writes; k++) assert(execSubmit(e, 1, &w[k].s));
    for (uint32_t k = 0; k <= TRIES; k++) {
      const GpuConvertJob j = {.texture = t, .va = X_VA + 0x10000000ull + (uint64_t)at * 0x100000, .bytes = pages * 65536ull};
      const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      execConvertMaintRevive(e, &j, 1);
      if (k) ns[at++] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;   // the first of each round finds none to join
    }
    execSignal(e, 0, f, r + 1);
    execGate(e, 0); execDrain(e);
  }
  uint64_t sum = 0;
  for (uint32_t k = 0; k < ROUNDS * TRIES; k++) sum += ns[k];
  qsort(ns, ROUNDS * TRIES, sizeof *ns, by_value);
  printf("time: %3u held writes, an upload of %u pages: average %llu ns, median %llu ns, 99%% %llu ns, worst %llu ns\n", writes, pages, (unsigned long long)(sum / (ROUNDS * TRIES)), (unsigned long long)ns[ROUNDS * TRIES / 2],
         (unsigned long long)ns[ROUNDS * TRIES * 99 / 100], (unsigned long long)ns[ROUNDS * TRIES - 1]);
  execDestroy(e);
}
// A boost behind n queued uploads. per: jobs to an item, each for a texture of its own; mixed: one of them can be written, so the item is split.
static void walk_times(uint32_t n, uint32_t per, int mixed) {
  enum { CALLS = 400, SETS = 5 };
  static MockDev d; static SimpleStream first; static uint64_t ns[2][CALLS * SETS];
  uint32_t at = 0;
  uint64_t put = 0, run = 0;
  ExecHandle *t = malloc(n * sizeof *t); assert(t);
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  init_disp_stream(&first, pipe);
  assert(execSubmit(e, 0, &first.s)); execDrain(e);
  const ExecObject ro = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = 64, .height = 64, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
  for (uint32_t k = 0; k < n; k++) { t[k] = execAdd(e, &ro); execObject(t[k])->self_handle = t[k]; execObject(t[k])->object = (void *)0x1; if (mixed && k % per == 0) execObject(t[k])->usage = 3; }
  for (uint32_t r = 0; r < SETS; r++) {
    execGate(e, 1);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (uint32_t k = 0; k < n; k += per) {
      GpuConvertJob j[64]; uint32_t m = 0;
      for (; m < per && k + m < n; m++) j[m] = (GpuConvertJob){.texture = t[k + m], .va = X_VA + (uint64_t)(k + m) * 0x10000, .bytes = 65536};
      execConvertMaintUpload(e, j, m);
    }
    put += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    for (uint32_t k = 0; k < CALLS; k++, at++) {
      uint32_t x = (uint32_t)((uint64_t)(k * 7919u + r * 131u) % n);
      if (mixed && x % per == 0) x++;
      for (int again = 0; again < 2; again++) {   // the second time there is nothing left to move
        t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        (void)execBoostMaintUploadForTex(e, t[x]);
        ns[again][at] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
      }
    }
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    execGate(e, 0); execDrain(e);
    run += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  }
  uint64_t sum[2] = {0, 0};
  for (int g = 0; g < 2; g++) { for (uint32_t k = 0; k < at; k++) sum[g] += ns[g][k]; qsort(ns[g], at, sizeof **ns, by_value); }
  printf("%5u uploads, %2u to an item%s: a boost %8.2f us (median %8.2f, p99 %8.2f), asked again %8.2f us; queueing %6.0f ns and running %6.0f ns an upload\n", n, per, mixed ? ", split" : "       ",
         (double)sum[0] / at / 1000, (double)ns[0][at / 2] / 1000, (double)ns[0][at * 99 / 100] / 1000, (double)sum[1] / at / 1000, (double)put / SETS / n, (double)run / SETS / n);
  execDestroy(e); free(t);
}
// 48 lists a frame, every 6th on the compute queue and every 12th on the copy queue; each has COPIES copies and waits for the list before it where the
// queue changes. Behind every 4th list 5 uploads. Every 8th list writes what the next uploads read.
static void frames(int turn) {
  enum { FRAMES = 40 };
  static MockDev d; static SimpleStream first, w[LISTS]; static ExecCopy cp[LISTS][COPIES]; static ExecOp op[LISTS][COPIES];
  static uint64_t cell; cell = 0;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  ExecHandle pipe = make_compute_pipe(e);
  ExecFence *f = execFence(e, &cell);
  init_disp_stream(&first, pipe);
  assert(execSubmit(e, 0, &first.s)); execDrain(e);
  uint64_t v = 0;
  for (uint32_t fr = 0; fr < FRAMES; fr++) {
    execGate(e, 1);
    uint32_t was = 0;
    for (uint32_t k = 0; k < LISTS; k++) {
      const uint32_t q = k % 12 == 8 ? 2 : k % 6 == 5 ? 1 : 0;
      writes_stream(&w[k], cp[k], op[k], COPIES, k % 8 == 2 ? X_VA + (k / EVERY4) * 0x1000000ull : A_VA + 0x10000000ull + k * 0x100000ull);
      if (q != was) {
        v++;
        if (!turn) execSignal(e, was, f, v);
        execWait(e, q, f, v);
      }
      assert(execSubmit(e, q, &w[k].s));
      for (uint32_t u = 0; k % EVERY4 == EVERY4 - 1 && u < 5; u++) {
        const ExecHandle t = make_tex(e);
        execObject(t)->usage = 1; execObject(t)->object = (void *)0x1;
        execConvertMaintRevive(e, &(GpuConvertJob){.texture = t, .va = X_VA + (k / EVERY4) * 0x1000000ull + u * 0x100000ull, .bytes = 65536}, 1);
      }
      if (q != was && turn) execSignal(e, was, f, v);
      was = q;
    }
    execGate(e, 0); execDrain(e);
  }
  const uint32_t calls = atomic_load(&d.single_job_calls) + atomic_load(&d.multi_items);
  printf("frames, a wait %s its signal: %d uploads a frame in %.1f items\n", turn ? "ahead of" : "behind", LISTS / EVERY4 * 5, (double)calls / FRAMES);
  execDestroy(e);
}
static int neg(const char *dir, const char *compile) {
  int bad = 0;
  char *src = slurp("src/exec/exec.c"); assert(src);
  for (uint32_t i = 0; i < sizeof mut / sizeof *mut; i++) {
    char *at = strstr(src, mut[i].from), file[512], cmd[8192];
    if (!at || strstr(at + 1, mut[i].from)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, mut[i].what); bad = 1; continue; }
    snprintf(file, sizeof file, "%s/exec_boost_mut%u", dir, i);
    snprintf(cmd, sizeof cmd, "%s.c", file);
    FILE *f = fopen(cmd, "wb"); assert(f);
    fwrite(src, 1, (size_t)(at - src), f); fputs(mut[i].to, f); fputs(at + strlen(mut[i].from), f); fclose(f);
    snprintf(cmd, sizeof cmd, "%s %s.c -o %s >%s.log 2>&1", compile, file, file, file);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s.log\n", i, mut[i].what, file); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s >%s.log 2>&1", file, file);
    const int st = system(cmd);
    snprintf(cmd, sizeof cmd, "%s.log", file);
    char *said = slurp(cmd), *fail = said ? strstr(said, "FAIL ") : NULL;
    const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && fail;
    if (fail) fail[strcspn(fail, "\n")] = 0;
    printf("%s %u %s: %s\n", caught ? "caught" : "MISSED", i, mut[i].what, fail ? fail + 5 : "");
    bad |= !caught; free(said);
  }
  free(src);
  printf("test_exec_boost_writes --neg: %s\n", bad ? "FAILED" : "every planted fault was caught");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  if (argc == 2 && !strcmp(argv[1], "--time")) {
    static const uint32_t w[] = {0, 10, 256, 257};
    for (uint32_t p = 1; p <= 8; p += 7) for (uint32_t k = 0; k < 4; k++) times(w[k], p);
    return 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--walk")) {
    static const uint32_t n[] = {1000, 5000, 15000};
    for (uint32_t k = 0; k < 3; k++) { walk_times(n[k], 1, 0); walk_times(n[k], 16, 0); walk_times(n[k], 16, 1); }
    return 0;
  }
  if (argc == 3 && !strcmp(argv[1], "--frames")) { frames(atoi(argv[2])); return 0; }
  const int bad = cases();
  printf("test_exec_boost_writes: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
