// No fill is left out, or runs without a part, for an edit that was put behind it; and exec's own count of that
// ([TM_GONE], xn_gone_order.h) is right, with and without XNATIVE_MEMGATE; and the alarm for lost fills fires for each fill that is lost or whose
// loss nobody can explain, and for no other. Random queues of fills, unmaps, maps and draws on a few pages, some title queues held by a fence.
// CPU only: the mock device of test_exec_async_compute.c and its model of the GPU page table. This test keeps its own record of which edit
// took a page, by the calls exec makes, and compares every sum. All of a batch is queued before exec looks, and exec is idle between batches.
// Work that is put while exec runs is not covered. An unmap makes fills here, which the real owners of textures never do: only so are
// there many that an edit makes and that find their pages gone.
// test_exec_gone_order 400 seeds; exit 1 if a fill is lost, meets a later edit, or a sum differs
// test_exec_gone_order --seeds FROM N the same for these
// test_exec_gone_order --counts FROM N losses are allowed and must happen: only the sums are compared
// test_exec_gone_order --neg DIR COMPILE [first [last]] plants faults in copies of exec.c and xn_gone_order.h; each must be seen
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include "xn_gone_order.h"
#include "xn_alarm.h"
#include <sys/stat.h>
#include <sys/wait.h>

enum { PAGES = 40, BATCHES = 10, PUTS = 36, OPS = BATCHES * PUTS + 1, TEX = 20, OWN = 1 << 20 };
typedef struct { ExecOp ops[2]; ExecMap map; uint32_t page[3]; ExecDispatch disp; ExecBind bind; ExecStream s; } Edit;
typedef struct { uint32_t first, n, batch; int fill, edit, unmaps, own, done; } Put;   // by its number, from 1
static struct {
  Put put[OPS]; Edit ed[OPS]; SimpleStream draw[OPS]; ExecHandle tex[TEX];
  uint32_t nput, batch, first;
  // By page, on exec's thread: mapped, the last edit, the edit that took it, the newest fill left out for it since.
  int mapped[PAGES]; uint32_t last[PAGES], taken[PAGES], left_for[PAGES];
  uint64_t left[XN_GONE_KINDS], half[XN_GONE_KINDS], before_map, ran, later, split;
  char bad[256];
} T;
static uint64_t g_rng;
static uint32_t rnd(uint32_t n) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)((g_rng >> 11) % n); }
static uint64_t va_of(uint32_t page) { return GPT_BASE + (uint64_t)page * MEM_PAGE; }

static int why(uint32_t no, int own, uint32_t first, uint32_t n) {   // what the record says of a fill that lacks a page
  if (own) return XN_GONE_OWN;   // made when its edit ran, which may have been behind a later one: its queue was held (seed 261)
  int kind = XN_GONE_NEVER;
  for (uint32_t p = first; p < first + n; p++) {
    const uint32_t by = T.taken[p];
    if (T.mapped[p] || !by) continue;
    const int k = by > no ? XN_GONE_OLDER : T.put[by].batch < T.put[no].batch ? XN_GONE_AFTER : XN_GONE_WAITING;
    if (k < kind) kind = k;
  }
  return kind;
}
static void job_of(const ExecConvert *j, uint32_t *no, uint32_t *first, uint32_t *n) {
  *no = j->param[7] & (OWN - 1);
  *first = (uint32_t)((j->va - GPT_BASE) / MEM_PAGE);
  *n = (uint32_t)((j->va + j->bytes - 1 - GPT_BASE) / MEM_PAGE) - *first + 1;
}
static void on_job(const ExecConvert *j, uint32_t count) {
  for (uint32_t k = 0; k < count; k++) {
    uint32_t no, first, n, gone = 0;
    job_of(&j[k], &no, &first, &n);
    T.ran++;
    for (uint32_t p = first; p < first + n; p++) {
      gone += !T.mapped[p];
      if (T.last[p] > no && !(j[k].param[7] & OWN)) {
        T.later++;
        if (!T.bad[0]) snprintf(T.bad, sizeof T.bad, "fill %u ran behind edit %u of its page %u, which was put later", no, T.last[p], p);
      }
    }
    if (gone) T.half[why(no, (j[k].param[7] & OWN) != 0, first, n)]++;
  }
}
static void on_left(void *ctx, const ExecConvert *j) {
  (void)ctx;
  uint32_t no, first, n;
  job_of(j, &no, &first, &n);
  const int own = (j->param[7] & OWN) != 0, k = why(no, own, first, n);
  T.left[k]++;
  for (uint32_t p = first; p < first + n; p++) if (!own && no > T.left_for[p]) T.left_for[p] = no;
  if (k == XN_GONE_OLDER && !T.bad[0]) snprintf(T.bad, sizeof T.bad, "fill %u was lost: an edit put later took its pages from %u on", no, first);
}
// Right behind each edit. Of the edits that wait only one has this address, length and first page.
static uint32_t on_edit(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max) {
  (void)ctx;
  const uint32_t first = (uint32_t)((va - GPT_BASE) / MEM_PAGE);
  uint32_t no = T.first;
  while (no <= T.nput && !(T.put[no].edit && !T.put[no].done && T.put[no].first == first && T.put[no].n == n && T.ed[no].page[0] == pages[0])) no++;
  assert(no <= T.nput && max);
  T.put[no].done = 1;
  uint32_t took = 0;
  for (uint32_t p = first; p < first + n; p++) {
    T.last[p] = no;
    if (T.put[no].unmaps) {
      if (T.mapped[p]) { T.taken[p] = no; T.left_for[p] = 0; took++; }
      T.mapped[p] = 0;
    } else {
      if (T.left_for[p] > no) T.before_map++;
      T.left_for[p] = 0;
      T.mapped[p] = 1;
    }
  }
  if (!T.put[no].own || !took) return 0;
  jobs[0] = (GpuConvertJob){.texture = T.tex[0], .va = va, .bytes = (uint64_t)n * MEM_PAGE};
  jobs[0].param[5] = EXEC_CONV_P5_LEAVE; jobs[0].param[7] = OWN | no;
  return 1;
}
static uint32_t put_no(void) { const uint32_t no = ++T.nput; assert(no < OPS); T.put[no].batch = T.batch; return no; }

static void put_fill(Exec *e) {
  ExecConvert j[3];
  memset(j, 0, sizeof j);
  const uint32_t no = put_no(), njobs = 1 + rnd(3);
  T.put[no].fill = 1;
  for (uint32_t k = 0; k < njobs; k++) {
    const uint32_t n = 1 + rnd(3), first = rnd(PAGES - n + 1);
    j[k].texture = T.tex[1 + rnd(TEX - 1)];
    j[k].va = va_of(first) + (rnd(2) ? 0 : 4096);
    j[k].bytes = (uint64_t)n * MEM_PAGE - 8192;
    j[k].param[5] = EXEC_CONV_P5_LEAVE; j[k].param[7] = no;
  }
  switch (rnd(5)) {
  case 0: execConvert(e, j, njobs); break;
  case 1: case 2: execConvertMaintUpload(e, j, njobs); break;
  case 3: execConvertMaintRevive(e, j, njobs); break;
  default: execConvertMaintEarlyRo(e, j, njobs); break;
  }
  if (!rnd(4)) T.split += execBoostMaintUploadForTex(e, j[0].texture) != 0;
}
static void put_edit(Exec *e, ExecHandle pipe) {
  static uint32_t fresh = 100000;
  const uint32_t n = 1 + rnd(3), first = rnd(PAGES - n + 1);
  const int unmaps = rnd(5) < 3;
  for (uint32_t k = T.first; unmaps && k <= T.nput; k++) if (T.put[k].edit && T.put[k].unmaps && T.put[k].first == first && T.put[k].n == n) return;
  const uint32_t no = put_no();
  T.put[no] = (Put){.first = first, .n = n, .batch = T.batch, .edit = 1, .unmaps = unmaps, .own = !rnd(4)};
  Edit *d = &T.ed[no];
  if (fresh > 3000000) fresh = 100000;
  for (uint32_t k = 0; k < n; k++) d->page[k] = unmaps ? MEM_NONE : fresh++;
  d->map = (ExecMap){.va = va_of(first), .first_page = 0, .pages = n};
  d->ops[0] = (ExecOp){EXEC_OP_MAP, 0}; d->ops[1] = (ExecOp){EXEC_OP_DISPATCH, 0};
  d->disp = (ExecDispatch){.pipeline = pipe, .count = {1, 1, 1}};
  d->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = d->ops, .nmaps = 1, .maps = &d->map, .npage_list = n, .page_list = d->page};
  const uint32_t how = rnd(8);
  if (how < 3) { assert(execMapAsync(e, &d->map, 1, d->page, n, NULL, NULL)); return; }
  if (how == 7) { d->s.nops = 2; d->s.ndispatches = 1; d->s.dispatches = &d->disp; d->s.nbinds = 1; d->s.binds = &d->bind; }
  assert(execSubmit(e, how == 7 ? 0 : how % 3, &d->s));
}
static uint64_t alarms_now(void) { XnAlarmState a; xnAlarmGet(XN_ALARM_WORK_LEFT_OUT, &a); return a.bad + a.known; }
// xnAlarmPlantForTest: fill takes one fill whose pages are there: the alarm must fire for it, once, and the fill stays out.
static int planted_fill(void) {
  static MockDev d;
  memset(&T, 0, sizeof T);
  unsetenv("XNATIVE_MEMGATE");
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  const ExecHandle tex = make_tex(e);
  ExecConvert j = {.texture = tex, .va = GPT_BASE, .bytes = MEM_PAGE};
  j.param[5] = EXEC_CONV_P5_LEAVE;
  uint64_t n[3];
  xnAlarmResetForTest();
  execConvertMaintUpload(e, &j, 1); execDrain(e); n[0] = alarms_now();
  xnAlarmPlantForTest("fill", 0);
  execConvertMaintUpload(e, &j, 1); execDrain(e); n[1] = alarms_now();
  execConvertMaintUpload(e, &j, 1); execDrain(e); n[2] = alarms_now();
  xnAlarmPlantForTest(NULL, 0);
  const uint64_t out = execCount(e).converts_left;
  execDestroy(e);
  if (n[0] || n[1] != 1 || n[2] != 1 || out != 1) {
    printf("FAIL planted fill: the alarm fired %llu times before it, %llu with it, %llu behind it (wanted 0 1 1), %llu fills left out\n", (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2], (unsigned long long)out);
    return 1;
  }
  return 0;
}
static int seed(uint64_t s, int counts, uint64_t sums[2 * XN_GONE_KINDS + 4]) {
  static MockDev d;
  memset(&T, 0, sizeof T);
  g_rng = s * 0x9e3779b97f4a7c15ull | 1u;
  const int joins = s & 1u;   // fills may join an older item of fills: then their number is that item's, and before_map says less
  const int gate = (s >> 1) & 1u;   // the count and the alarm need no setting
  if (gate) setenv("XNATIVE_MEMGATE", "1", 1); else unsetenv("XNATIVE_MEMGATE");
  xnAlarmResetForTest();
  if (joins) unsetenv("XNATIVE_REVIVE_COAL_CAP"); else setenv("XNATIVE_REVIVE_COAL_CAP", "0", 1);
  Exec *e = make_exec(&d, EXEC_HW_QUEUES, 0);
  MockGpt *g = calloc(1, sizeof *g);
  assert(g);
  for (uint32_t k = 0; k < GPT_PAGES; k++) atomic_store(&g->cur[k], k < PAGES && k % 4 == 3 ? MEM_NONE : 1000u + k);
  for (uint32_t k = 0; k < PAGES; k++) T.mapped[k] = k % 4 != 3;
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = g; pthread_mutex_unlock(&g_mem.mu);
  const ExecHandle pipe = make_compute_pipe(e);
  for (uint32_t k = 0; k < TEX; k++) { T.tex[k] = make_tex(e); if (k % 3) execObject(T.tex[k])->usage = 1; }
  execSetLeftOut(e, on_left, NULL);
  uint64_t cell = 0, value = 0;
  ExecFence *f = execFence(e, &cell);
  SimpleStream first;
  init_disp_stream(&first, pipe);
  assert(execSubmit(e, 0, &first.s));   // exec's first ticket is special
  execDrain(e);
  pthread_mutex_lock(&d.mu); d.on_mapped_hook = on_edit; pthread_mutex_unlock(&d.mu);
  g_mock_page_at_gpt = 1; g_mock_jobs_hook = on_job;
  int bad = 0;
  for (T.batch = 1; T.batch <= BATCHES && !bad; T.batch++) {
    T.first = T.nput + 1;
    int waits = 0;
    execGate(e, 1);
    for (uint32_t k = 4 + rnd(PUTS - 4); k; k--) {
      const uint32_t w = rnd(20);
      if (w < 9) put_fill(e);
      else if (w < 15) put_edit(e, pipe);
      else if (w < 19) { SimpleStream *st = &T.draw[put_no()]; init_disp_stream(st, pipe); assert(execSubmit(e, rnd(2), &st->s)); }
      else if (!waits) { execWait(e, 1 + rnd(2), f, ++value); waits = 1; }
      else { execSignal(e, 0, f, value); waits = 0; }
    }
    if (waits) execSignal(e, 0, f, value);
    execGate(e, 0);
    execDrain(e);
    for (uint32_t k = T.first; k <= T.nput; k++) if (T.put[k].edit && !T.put[k].done) { printf("FAIL seed %llu: edit %u never ran\n", (unsigned long long)s, k); bad = 1; }
    ExecGoneStats got;
    if (execGoneOrder(e, &got) != gate) { printf("FAIL seed %llu: exec does not say whether XNATIVE_MEMGATE is on\n", (unsigned long long)s); bad = 1; }
    if (!counts && T.bad[0]) { printf("FAIL seed %llu: %s\n", (unsigned long long)s, T.bad); bad = 1; }
    for (int k = 0; k < XN_GONE_KINDS && !bad; k++)
      if (got.left[k] != T.left[k] || got.half[k] != T.half[k]) {
        printf("FAIL seed %llu: exec counts %llu left out and %llu in part of kind %d, the record %llu and %llu\n", (unsigned long long)s, (unsigned long long)got.left[k],
               (unsigned long long)got.half[k], k, (unsigned long long)T.left[k], (unsigned long long)T.half[k]);
        bad = 1;
      }
    const uint64_t lost = T.left[XN_GONE_OLDER] + T.half[XN_GONE_OLDER] + T.left[XN_GONE_NEVER] + T.half[XN_GONE_NEVER], alarms = alarms_now();
    if (!bad && alarms != lost) { printf("FAIL seed %llu: the alarm fired %llu times, the record has %llu lost or unexplained\n", (unsigned long long)s, (unsigned long long)alarms, (unsigned long long)lost); bad = 1; }
    if (!bad && (joins ? got.before_map > T.before_map : got.before_map != T.before_map)) {
      printf("FAIL seed %llu: exec counts %llu pages mapped later by an older edit, the record %llu\n", (unsigned long long)s, (unsigned long long)got.before_map, (unsigned long long)T.before_map);
      bad = 1;
    }
    if (d.fault_count) { printf("FAIL seed %llu: %s\n", (unsigned long long)s, d.fault_msg); bad = 1; }
    if (g->twice) { printf("FAIL seed %llu: one ticket edits an address twice\n", (unsigned long long)s); bad = 1; }
  }
  for (int k = 0; k < XN_GONE_KINDS; k++) { sums[k] += T.left[k]; sums[XN_GONE_KINDS + k] += T.half[k]; }
  uint64_t *more = sums + 2 * XN_GONE_KINDS;
  more[0] += T.before_map; more[1] += T.ran; more[2] += T.later; more[3] += T.split;
  execDestroy(e);
  g_mock_jobs_hook = NULL; g_mock_page_at_gpt = 0;
  pthread_mutex_lock(&g_mem.mu); g_mem.gpt = NULL; pthread_mutex_unlock(&g_mem.mu);
  free(g);
  return bad;
}
static int seeds(uint64_t from, uint32_t count, int counts) {
  uint64_t n[2 * XN_GONE_KINDS + 4] = {0};
  alarm(300);
  int bad = planted_fill();
  for (uint32_t k = 0; k < count && !bad; k++) bad = seed(from + k, counts, n);
  alarm(0);
#define N(k) (unsigned long long)n[k]
  printf("%u seeds: %llu fills ran, %llu behind a later edit of their pages; %llu uploads moved up\n"
         "  left out: %llu lost, %llu put behind an unmap that waited, %llu when the page had gone, %llu made by the edit, %llu no unmap known; in part: %llu %llu %llu %llu %llu; %llu pages mapped later by an older edit\n",
         count, N(11), N(12), N(13), N(0), N(1), N(2), N(3), N(4), N(5), N(6), N(7), N(8), N(9), N(10));
  if (bad) return 1;
  // Proves nothing if a kind hardly happens.
  if (count >= 50) for (int k = XN_GONE_WAITING; k < XN_GONE_KINDS; k++) if (n[k] < count / 10) { printf("FAIL kind %d is too rare\n", k); return 1; }
  if (count >= 50 && (!n[10] || !n[13])) { printf("FAIL no page mapped later by an older edit, or no upload moved up\n"); return 1; }
  if (counts && (!n[0] || !n[5])) { printf("FAIL nothing was lost: this says nothing about the count\n"); return 1; }
  return 0;
}

#define LEAP "(c->kind == CONVERT && map_stream_overlaps_conv(i->stream, c)) ||"
#define LATER "x->by > arrival ? XN_GONE_OLDER"
#define LOST "return kind == XN_GONE_OLDER || kind == XN_GONE_NEVER;"
typedef struct { const char *file, *from, *to; } Change;
typedef struct { const char *what, *mode; int st; const char *want; Change c[2]; } Mut;
static const Mut mut[] = {
  {"an unmap passes an older fill", "--seeds", 1, "FAIL seed", {{"exec.c", LEAP, ""}}},
  {"an unmap passes an older fill, and exec counts each loss", "--counts", 0, "seeds:", {{"exec.c", LEAP, ""}}},
  {"an unmap passes an older fill, and the count misses it", "--counts", 1, "FAIL seed", {{"exec.c", LEAP, ""}, {"xn_gone_order.h", LATER, "x->by > arrival + 1000u ? XN_GONE_OLDER"}}},
  {"the order is counted the wrong way round", "--seeds", 1, "of kind", {{"xn_gone_order.h", LATER, "x->by < arrival ? XN_GONE_OLDER"}}},
  {"a fill in a group counts with the group's first number", "--seeds", 1, "of kind", {{"exec.c", "items[of]->arrival", "items[0]->arrival"}, {"exec.c", "items[i]->arrival", "items[0]->arrival"}}},
  {"an edit counts without its number", "--seeds", 1, "of kind", {{"exec.c", "e->at_arrival, ticket, newest", "0, ticket, newest"}}},
  {"a fill that an edit makes takes the edit's number (once a false loss in seed 261)", "--seeds", 1, "of kind", {{"exec.c", "if (!dev_jobs(e, jobs, cnt, 0)) st->jobs_ok", "if (!dev_jobs(e, jobs, cnt, e->at_arrival)) st->jobs_ok"}}},
  {"an unmap of a page that had gone counts as the one that took it", "--seeds", 1, "of kind", {{"xn_gone_order.h", "    if (!mapped) return;", "    (void)mapped;"}}},
  {"when the unmap ran is not kept", "--seeds", 1, "of kind", {{"xn_gone_order.h", "p->ran = (uint32_t)newest;", "p->ran = (uint32_t)by; (void)newest;"}}},
  {"ordinary counted as lost: put behind an unmap that waited", "--seeds", 1, "the alarm fired", {{"xn_gone_order.h", LOST, "return kind == XN_GONE_OLDER || kind == XN_GONE_NEVER || kind == XN_GONE_WAITING;"}}},
  {"ordinary counted as lost: put when the page had gone", "--seeds", 1, "the alarm fired", {{"xn_gone_order.h", LOST, "return kind == XN_GONE_OLDER || kind == XN_GONE_NEVER || kind == XN_GONE_AFTER;"}}},
  {"lost counted as ordinary", "--counts", 1, "the alarm fired", {{"exec.c", LEAP, ""}, {"xn_gone_order.h", LOST, "return kind == XN_GONE_NEVER;"}}},
  {"a loss without a known unmap counted as ordinary", "--seeds", 1, "the alarm fired", {{"xn_gone_order.h", LOST, "return kind == XN_GONE_OLDER;"}}},
  {"the unmaps are kept only with XNATIVE_MEMGATE", "--seeds", 1, "of kind", {{"exec.c", "  gone_edits(e, s, from, to, ticket);", "  if (e->left_on) gone_edits(e, s, from, to, ticket);"}}},
  {"a planted fill passes for ordinary", "--seeds", 1, "FAIL planted fill", {{"exec.c", "gone_job(e, j, arrival, gone) || planted;", "gone_job(e, j, arrival, gone) && !planted;"}}},
  {"a page mapped later by an older edit is not seen", "--seeds", 1, "pages mapped later", {{"xn_gone_order.h", "if (p->left > by)", "if (p->left > by + 1000u)"}}},
};
static int plant(const char *dir, const char *file, const Mut *m) {   // file, with m's changes to it, into dir
  char path[640];
  snprintf(path, sizeof path, "src/exec/%s", file);
  char *text = slurp(path); assert(text);
  for (uint32_t k = 0; k < 2; k++) {
    const Change *c = &m->c[k];
    if (!c->file || strcmp(c->file, file)) continue;
    char *at = strstr(text, c->from);
    if (!at || strstr(at + 1, c->from)) { free(text); return 0; }
    const size_t head = (size_t)(at - text), size = strlen(text) + strlen(c->to) + 1;
    char *t = malloc(size); assert(t);
    snprintf(t, size, "%.*s%s%s", (int)head, text, c->to, at + strlen(c->from));
    free(text); text = t;
  }
  snprintf(path, sizeof path, "%s/%s", dir, file);
  FILE *f = fopen(path, "wb"); assert(f);
  fputs(text, f); fclose(f); free(text);
  return 1;
}
static int neg(const char *dir, const char *compile, uint32_t from, uint32_t last) {   // each fault in a folder of its own: exec.c takes the header beside it
  int bad = from >= sizeof mut / sizeof *mut;   // none left to plant is no success
  for (uint32_t i = from; i < sizeof mut / sizeof *mut && i <= last; i++) {
    const Mut *m = &mut[i];
    char d[512], cmd[8192];
    snprintf(d, sizeof d, "%s/exec_gone_order_mut%u", dir, i); mkdir(d, 0777);
    if (!plant(d, "exec.c", m) || !plant(d, "xn_gone_order.h", m)) { printf("NOT PLANTED %u %s: the text must be there once\n", i, m->what); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s %s/exec.c -o %s/t >%s/log 2>&1", compile, d, d, d);
    if (system(cmd)) { printf("DID NOT BUILD %u %s, see %s/log\n", i, m->what, d); bad = 1; continue; }
    snprintf(cmd, sizeof cmd, "%s/t %s 1 100 >%s/log 2>%s/err", d, m->mode, d, d);
    const int st = system(cmd);
    snprintf(cmd, sizeof cmd, "%s/log", d);
    char *said = slurp(cmd), *at = said ? strstr(said, m->want) : NULL, *line = m->st && said ? strstr(said, "FAIL ") : said;
    const int ok = WIFEXITED(st) && WEXITSTATUS(st) == m->st && at;
    if (line && m->st) line[strcspn(line, "\n")] = 0;
    printf("%s %u %s: %s%s", ok ? "seen  " : "MISSED", i, m->what, line ? line : "it said nothing", m->st || !line ? "\n" : "");
    bad |= !ok; free(said);
  }
  printf("test_exec_gone_order --neg: faults %u to %u of 0 to %zu, %s\n", from, last < sizeof mut / sizeof *mut ? last : (uint32_t)(sizeof mut / sizeof *mut) - 1u, sizeof mut / sizeof *mut - 1u, bad ? "FAILED" : "every planted fault was seen");
  return bad;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 4 && argc <= 6 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3], argc >= 5 ? (uint32_t)atoi(argv[4]) : 0, argc == 6 ? (uint32_t)atoi(argv[5]) : 1000);
  if (argc == 4 && !strcmp(argv[1], "--seeds")) return seeds(strtoull(argv[2], NULL, 0), (uint32_t)atoi(argv[3]), 0);
  if (argc == 4 && !strcmp(argv[1], "--counts")) return seeds(strtoull(argv[2], NULL, 0), (uint32_t)atoi(argv[3]), 1);
  const int bad = seeds(1, 400, 0);
  printf("test_exec_gone_order: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
