// A title's page mapping (CopyPageMappingsBatchX: a SUBMIT with nothing but map edits) runs ahead of older work
// of other queues (next, exec.c). Which older work on the same address does it overtake, and does an order that the game gave hold?
// X shows page OLD. An older submission writes X, a newer mapping puts X at NEW. Where does the write land?
// CPU only: the mock device of test_exec_async_compute.c and its model of the GPU page table. A write lands in the page that X shows
// when its commands are encoded: an edit is in the table from its own ticket on, and tickets run in order around it. Tickets stay in
// flight until the case is over, so where the order is kept the edit must also WAIT for the write's ticket; that is checked too.
// test_exec_map_order every case against what exec does; exit 1 if one of them changed
// test_exec_map_order --strict the same: two edits of one address keep their order in the default run, too
// test_exec_map_order --neg DIR COMPILE changes a copy of exec.c; each change must be seen
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>

#define X_VA   (GPT_BASE + 3ull * MEM_PAGE)
#define L_VA   (MEM_LO + 0x42000000ull)      // a label, outside the model
#define A_VA   (MEM_LO + 0x43000000ull)      // unrelated
enum { P_OLD = 1003, P_NEW = 2000, P_HOST = 3000, WAIT_MS = 10000 };

enum { O_NONE, O_FENCE, O_FENCE_FIRST, O_LABEL_FIRST, O_CPU, O_SAME, O_KINDS };
static const char *const o_name[O_KINDS] = {
  "no order given", "fence: write, signal | wait, map", "fence, the wait queued before the write", "label in memory, the wait queued before the write",
  "the CPU waits for the fence, then maps", "both on one queue"};
enum { K_FILL, K_COPY, K_LABEL, K_KINDS };
static const char *const k_name[K_KINDS] = {"fill", "copy", "label write"};

typedef struct { MockDev *d; uint32_t q; uint64_t sub, ticket; uint32_t page; int seen; } Write;
static void on_write(void *ctx, uint64_t ticket, uint32_t q, uint64_t sub, uint32_t from, uint32_t to) {
  Write *w = ctx;
  (void)from; (void)to;
  const uint32_t page = memGpuPageAt(&g_mem, X_VA);
  pthread_mutex_lock(&w->d->mu);
  if (q == w->q && sub == w->sub && !w->seen) { w->seen = 1; w->ticket = ticket; w->page = page; }
  pthread_mutex_unlock(&w->d->mu);
}
static void on_flag(void *c) { atomic_store((_Atomic int *)c, 1); }
static MockGpt *table(void) {
  MockGpt *g = calloc(1, sizeof *g);
  assert(g);
  for (uint32_t k = 0; k < GPT_PAGES; k++) atomic_store(&g->cur[k], 1000u + k);
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = g; pthread_mutex_unlock(&g_mem.mu);
  return g;
}
static void hold_tickets(MockDev *d) { pthread_mutex_lock(&d->mu); d->manual_complete = 1; pthread_mutex_unlock(&d->mu); }
static void end_tickets(MockDev *d, uint32_t from) {   // everything held since log entry `from`; later tickets end by themselves
  pthread_mutex_lock(&d->mu);
  d->manual_complete = 0;
  const uint32_t n = d->nlog;
  pthread_mutex_unlock(&d->mu);
  for (uint32_t k = from; k < n; k++) execTicketEnded(d->e, d->log[k].ticket, 0, NULL, 0, 0);
}
static void map_stream(SimpleStream *s, const ExecMap *m, const uint32_t *page) {
  memset(s, 0, sizeof *s);
  s->ops[0] = (ExecOp){EXEC_OP_MAP, 0};
  s->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = s->ops, .nmaps = 1, .maps = m, .npage_list = 1, .page_list = page};
}
static void die(const char *what, const char *why) { printf("FAIL %s: %s\n", what, why); exit(1); }

typedef struct { uint32_t page; uint64_t t_write, t_edit; int waits; } Result;
// qw: the write's queue, qm: the mapping's (0 graphics, 1 compute, 2 copy).
static Result run(int order, int kind, uint32_t qw, uint32_t qm) {
  static MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  MockGpt *g = table();
  SimpleStream first, w = {0}, lab, mv;
  init_disp_stream(&first, make_compute_pipe(e));
  assert(execSubmit(e, 0, &first.s));          // exec's first ticket is special
  execDrain(e);
  ExecCopy cp = {.kind = kind == K_FILL ? EXEC_COPY_FILL : EXEC_COPY_MEMORY, .from_va = A_VA, .to_va = X_VA, .bytes = 4096, .fill = 7};
  if (kind == K_LABEL) init_label_stream(&w, X_VA, 7);
  else { w.ops[0] = (ExecOp){EXEC_OP_COPY, 0}; w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = w.ops, .ncopies = 1, .copies = &cp}; }
  init_label_stream(&lab, L_VA, 1);
  const ExecMap m = {.va = X_VA, .first_page = 0, .pages = 1};
  const uint32_t page = P_NEW;
  map_stream(&mv, &m, &page);
  uint64_t cell = 0;
  _Atomic int reached = 0;
  ExecFence *f = execFence(e, &cell);
  Write seen = {.d = &d, .q = qw};
  if (order == O_SAME) qm = qw;
  pthread_mutex_lock(&d.mu); const uint32_t log0 = d.nlog; d.on_ops_ctx = &seen; d.on_ops_hook = on_write; pthread_mutex_unlock(&d.mu);
  if (order != O_CPU) hold_tickets(&d);
  execGate(e, 1);                              // exec is behind: all of it is queued before exec looks
  if (order == O_FENCE_FIRST) execWait(e, qm, f, 1);
  if (order == O_LABEL_FIRST) execWaitLabel(e, qm, L_VA, 8, 1);
  const uint64_t sub = execSubmit(e, qw, &w.s);
  assert(sub);
  pthread_mutex_lock(&d.mu); seen.sub = sub; pthread_mutex_unlock(&d.mu);
  if (order == O_FENCE || order == O_FENCE_FIRST || order == O_CPU) execSignal(e, qw, f, 1);
  if (order == O_LABEL_FIRST) assert(execSubmit(e, qw, &lab.s));
  if (order == O_FENCE) execWait(e, qm, f, 1);
  if (order == O_CPU) {
    execGate(e, 0);
    execFenceNotify(f, 1, on_flag, &reached);
    for (int ms = 0; ms < WAIT_MS && !atomic_load(&reached); ms++) usleep(1000);
    if (!atomic_load(&reached)) die(o_name[order], "the CPU never saw the fence");
  }
  assert(execSubmit(e, qm, &mv.s));
  if (order != O_CPU) execGate(e, 0);
  int both = 0;
  for (int ms = 0; ms < WAIT_MS && !both; ms++) {
    pthread_mutex_lock(&d.mu); both = seen.seen; pthread_mutex_unlock(&d.mu);
    both = both && memGpuPageAt(&g_mem, X_VA) == P_NEW;
    if (!both) usleep(1000);
  }
  if (!both) die(o_name[order], "the write or the mapping never ran");
  if (order != O_CPU) end_tickets(&d, log0);
  execDrain(e);
  Result r = {.page = seen.page, .t_write = seen.ticket, .t_edit = g->last[3]};
  uint32_t hw = 0;
  for (uint32_t k = 0; k < d.nlog; k++) if (d.log[k].ticket == seen.ticket) hw = d.log[k].hw;
  for (uint32_t k = 0; k < g->ned; k++)
    if (g->ed[k].ticket == r.t_edit)
      r.waits = order == O_CPU || (hw ? g->ed[k].waited[hw] >= seen.ticket : g->ed[k].mode == MEM_HW0_DRAIN_FULL || (g->ed[k].mode == MEM_HW0_DRAIN_WAIT && g->ed[k].hw0_wait >= seen.ticket));
  if (d.fault_count || d.dag_violation || d.monotonic_violation) die(o_name[order], d.fault_msg);
  execDestroy(e);
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = NULL; pthread_mutex_unlock(&g_mem.mu);
  free(g);
  return r;
}
// The host's own edits of X (the title's VirtualFree or VirtualAlloc: execMapAsync, the lane MAPS), then the title maps X. The order is
// that of the title's calls. behind: older work waits on another queue. at: which pages the two edit. APART: the title's edit may overtake.
// Returns 1 if X shows the title's page in the end; *ahead: the title's edit ran before the host's.
enum { AT_SAME, AT_LAST, AT_FIRST, AT_APART, AT_KINDS };
static const struct { const char *name; int host, nhost, title, ntitle; } at_of[AT_KINDS] = {   // first page from X, pages
  {"of X", 0, 1, 0, 1}, {"that ends on X", -2, 3, 0, 3}, {"that starts on X", 0, 3, -2, 3}, {"right beside X", 1, 3, 0, 1}};
static int run_host(int unmap, int behind, int at, int *ahead) {
  static MockDev d;
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  MockGpt *g = table();
  SimpleStream first, draw, mv;
  const ExecHandle pipe = make_compute_pipe(e);
  init_disp_stream(&first, pipe); init_disp_stream(&draw, pipe);
  assert(execSubmit(e, 0, &first.s));
  execDrain(e);
  const ExecMap m = {.va = X_VA + (int64_t)at_of[at].title * (int64_t)MEM_PAGE, .first_page = 0, .pages = (uint32_t)at_of[at].ntitle};
  const ExecMap mh = {.va = X_VA + (int64_t)at_of[at].host * (int64_t)MEM_PAGE, .first_page = 0, .pages = (uint32_t)at_of[at].nhost};
  uint32_t host[3], page[3];
  for (uint32_t k = 0; k < 3; k++) host[k] = unmap ? MEM_NONE : P_HOST + k, page[k] = P_NEW + k;
  map_stream(&mv, &m, page);
  mv.s.npage_list = m.pages;
  execGate(e, 1);
  if (behind) assert(execSubmit(e, 0, &draw.s));
  assert(execMapAsync(e, &mh, 1, host, mh.pages, NULL, NULL));
  assert(execSubmit(e, 1, &mv.s));
  execGate(e, 0);
  execDrain(e);
  const uint32_t shows = memGpuPageAt(&g_mem, X_VA), want = P_NEW - (uint32_t)at_of[at].title;
  if (d.fault_count) die("host edit", d.fault_msg);
  if (g->twice) die("host edit", "one ticket edits an address twice");
  if (at != AT_APART && shows != want && shows != (unmap ? MEM_NONE : P_HOST - (uint32_t)at_of[at].host)) die("host edit", "X shows neither edit's page");
  const uint32_t x = 3;
  *ahead = g->last[x + at_of[at].title] < g->last[(int)x + (at_of[at].host < 0 ? at_of[at].host : at_of[at].host + 2 * (at_of[at].nhost > 1))];
  execDestroy(e);
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = NULL; pthread_mutex_unlock(&g_mem.mu);
  free(g);
  return shows == want;
}
static int cases(void) {
  static const char *const qn[3] = {"graphics", "compute", "copy"};
  static const uint32_t pair[][2] = {{0, 1}, {1, 0}, {2, 0}, {0, 2}};   // write, mapping
  int bad = 0, over = 0, broken = 0;
  for (int o = 0; o < O_KINDS; o++) for (int k = 0; k < K_KINDS; k++) for (uint32_t p = 0; p < 4; p++) {
    const Result r = run(o, k, pair[p][0], pair[p][1]);
    const int kept = r.page == P_OLD, given = o != O_NONE;
    if (r.page != P_OLD && r.page != P_NEW) die(o_name[o], "the write landed in neither page");
    if (kept != (r.t_write < r.t_edit)) die(o_name[o], "page and tickets disagree");
    const int ok = given ? kept && r.waits : !kept;            // without a given order the mapping overtakes
    printf("%s %s; %s on %s, mapping on %s: write in ticket %llu, edit in ticket %llu: the write lands in the %s page%s\n", ok ? "ok  " : "FAIL",
           o_name[o], k_name[k], qn[pair[p][0]], qn[o == O_SAME ? pair[p][0] : pair[p][1]], (unsigned long long)r.t_write, (unsigned long long)r.t_edit,
           kept ? "OLD" : "NEW", !kept ? " (OVERTAKEN)" : r.waits ? "" : ", but the edit does not wait for it");
    bad |= !ok; over += !kept && !given; broken += given && !(kept && r.waits);
  }
  int host = 0;
  for (int at = 0; at < AT_KINDS; at++) for (int u = 0; u < 2; u++) for (int b = 0; b < 2; b++) {
    int ahead = 0;
    const int won = run_host(u, b, at, &ahead), ok = won && (at != AT_APART || ahead == b);
    printf("%s host %s %s, then the title's mapping of X%s: in the end X shows %s%s\n", ok ? "ok  " : "FAIL", u ? "unmap" : "map", at_of[at].name,
           b ? ", older work waiting on another queue" : "", won ? "the title's page" : u ? "NOTHING (the older unmap ran last)" : "the OLDER edit's page (it ran last)",
           at == AT_APART ? ahead ? "; the title's ran ahead" : "; the title's ran behind" : "");
    bad |= !ok; host += !won;
  }
  printf("no order given: %d of 12 writes overtaken; order given with fence, label, CPU wait or one queue: %d of 60 broken; title's mapping lost to an older host edit: %d of 16\n", over, broken, host);
  return bad;
}

static const struct { const char *what, *from, *to, *want; } mut[] = {
  {"a mapping never runs ahead", "      if (map_leap_blocked_locked(e, i)) continue;\n      best = &e->queue[q];", "      continue;", "FAIL no order given"},
  {"a fence wait holds nothing", "    if (v >= i->value) return 0;\n    return 1;", "    return 0;", "FAIL fence, the wait queued before"},
  {"a label wait holds nothing", "  if (i->kind == WAIT_LABEL) return !i->met && !i->failed;\n  if (i->kind == PRESENT", "  if (i->kind == PRESENT", "FAIL label in memory"},
  {"a mapping stays behind every older host edit", "      if (map_leap_blocked_locked(e, i)) continue;\n      best = &e->queue[q];", "      if (map_leap_blocked_locked(e, i) || (e->queue[MAPS].head && e->queue[MAPS].head->arrival < i->arrival)) continue;\n      best = &e->queue[q];", "FAIL host map right beside X"},
  {"nobody looks for an older edit of the address", "c->stream->nmaps && maps_overlap(i->stream, c->stream)", "0", "FAIL host map of X"},
  {"an overlap by the older edit's last page is missed", "ye = y->va + (uint64_t)y->pages * MEM_PAGE;", "ye = y->va + (uint64_t)(y->pages - (y->pages > 1)) * MEM_PAGE;", "FAIL host map that ends on X"},
  {"an overlap by the older edit's first page is missed", "xe = x->va + (uint64_t)x->pages * MEM_PAGE, ", "xe = x->va + (uint64_t)(x->pages - (x->pages > 1)) * MEM_PAGE, ", "FAIL host map that starts on X"},
};
static int neg(const char *dir, const char *compile) {
  int bad = 0;
  char *src = slurp("src/exec/exec.c"); assert(src);
  for (uint32_t i = 0; i < sizeof mut / sizeof *mut; i++) {
    char *at = strstr(src, mut[i].from), file[512], cmd[8192];
    if (!at || strstr(at + 1, mut[i].from)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, mut[i].what); bad = 1; continue; }
    snprintf(file, sizeof file, "%s/exec_map_order_mut%u", dir, i);
    snprintf(cmd, sizeof cmd, "%s.c", file);
    FILE *f = fopen(cmd, "wb"); assert(f);
    fwrite(src, 1, (size_t)(at - src), f); fputs(mut[i].to, f); fputs(at + strlen(mut[i].from), f); fclose(f);
    snprintf(cmd, sizeof cmd, "%s %s.c -o %s >%s.log 2>&1", compile, file, file, file);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s.log\n", i, mut[i].what, file); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s >%s.log 2>&1", file, file);
    const int st = system(cmd);
    snprintf(cmd, sizeof cmd, "%s.log", file);
    char *said = slurp(cmd), *fail = said ? strstr(said, mut[i].want) : NULL;
    const int caught = WIFEXITED(st) && WEXITSTATUS(st) == 1 && fail;
    if (fail) fail[strcspn(fail, "\n")] = 0;
    printf("%s %u %s: %s\n", caught ? "seen  " : "MISSED", i, mut[i].what, fail ? fail + 5 : "");
    bad |= !caught; free(said);
  }
  free(src);
  printf("test_exec_map_order --neg: %s\n", bad ? "FAILED" : "every change was seen");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  const int strict = argc > 1 && !strcmp(argv[1], "--strict");
  const int bad = cases();
  printf("test_exec_map_order%s: %s\n", strict ? " --strict" : "", bad ? "FAILED" : strict ? "ok" : "ok (as exec behaves today)");
  return bad;
}
