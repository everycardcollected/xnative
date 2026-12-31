// What a burst of 1,000, 5,000 and 15,000 conversions costs exec's thread, and how much of that is looking for the unfinished
// conversions an upload must wait for: with the walk over all of them, and with the index. CPU only: the mock device of test_exec_async_compute.c. It measures; only the sums of [GROUP_W] are judged.
// test_exec_burst [short | sums] short: only the uploads behind a waiting draw. sums: only the check of [GROUP_W]
// test_exec_burst choose CHOOSE_FAST 0 to 3 for revives behind a waiting draw
// test_exec_burst --neg DIR COMPILE SOURCES a planted fault in a copy of exec.c must be seen by that check
#include "../src/exec/exec_dev.h"
#include "xn_prof.h"
static Exec *burst_make(const ExecDev *, Mem *, const ExecConfig *, ExecErr *);
#define main async_compute_main
#define execMake burst_make
#include "test_exec_async_compute.c"
#undef execMake
#undef main

// The GPU: a ticket ends gpu_us after its commit. In the game most conversions of a burst are unfinished until the burst is encoded.
enum { RUN = 4096 };
static MockDev D;
static struct { uint64_t t, due; } line[RUN];
static uint32_t at, n, quit, gpu_us;
static uint64_t encoded_jobs, last_ns;   // exec's thread
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void *gpu(void *e) {
  pthread_mutex_lock(&mu);
  for (;;) {
    while (!n && !quit) pthread_cond_wait(&cv, &mu);
    if (!n) break;
    const uint64_t t = line[at].t, due = line[at].due, now = now_ns();
    at = (at + 1) % RUN; n--;
    pthread_mutex_unlock(&mu);
    if (due > now) usleep((useconds_t)((due - now) / 1000u));
    execTicketEnded(e, t, 0, NULL, 0, 0);
    pthread_mutex_lock(&mu);
  }
  pthread_mutex_unlock(&mu);
  return NULL;
}
static int burst_commit(void *self) {
  const uint64_t t = D.cur_ticket;
  if (!m_commit_checked(self)) return 0;
  last_ns = now_ns();
  pthread_mutex_lock(&mu);
  assert(n < RUN);
  line[(at + n) % RUN].t = t; line[(at + n++) % RUN].due = last_ns + gpu_us * 1000ull;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  return 1;
}
static int burst_jobs(void *self, const ExecConvert *j, uint32_t k) { encoded_jobs += k; return m_jobs(self, j, k); }
static int burst_jobs_multi(void *self, const ExecConvert *j, uint32_t k, const uint32_t *ends, uint32_t items, uint8_t *failed) {
  encoded_jobs += k;
  return m_jobs_multi(self, j, k, ends, items, failed);
}
static _Atomic uint32_t table[1u << 22];   // as mem.m's: one load per page
static uint32_t page_at(void *self, uint64_t va) {
  (void)self;
  const uint32_t p = atomic_load_explicit(&table[va / MEM_PAGE & ((1u << 22) - 1u)], memory_order_acquire);
  return p ? p - 1u : MEM_NONE;
}
static Exec *burst_make(const ExecDev *d, Mem *m, const ExecConfig *c, ExecErr *why) {
  ExecDev dev = *d;
  dev.gpu_page_at = page_at;
  dev.commit_checked = burst_commit; dev.jobs = burst_jobs; dev.jobs_multi = burst_jobs_multi;
  return execMake(&dev, m, c, why);
}

// Items of 15 jobs of 17 KiB for one to three textures of their own, all queued before exec starts. revives: two of three are.
typedef struct { double ms, put_ms, walk_ms, lock_ms, part[XN_EX_PARTS]; uint32_t calls, items, commits, walks, members, walked, pairs, subs; uint64_t entries; } Cost;
static int older;   // a draw is queued before the uploads: revives overtake it, one after the other, and leave the other uploads behind
static uint32_t titles, title_writes, title_edits;   // that many submissions wait behind the draw, each writing that many places, or mapping that many pages, nothing reads
static uint32_t job_bytes = 17408u;
static uint32_t writers, range_pages; static int pages_mode;   // unfinished tickets of 64 written ranges each; execTestTkPagesMode's
static void write_ranges(Exec *e) {
  static ExecCopy cp[16][64]; static ExecOp op[64]; static ExecStream s[16];
  for (uint32_t w = 0; w < writers; w++) {
    for (uint32_t k = 0; k < 64; k++) {
      cp[w][k] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = 0x9000000000ull + (uint64_t)(w * 64u + k) * 0x1000000ull, .bytes = (uint64_t)range_pages * MEM_PAGE - 8u, .fill = 7};
      op[k] = (ExecOp){EXEC_OP_COPY, k};
    }
    s[w] = (ExecStream){.version = EXEC_VERSION, .nops = 64, .ncopies = 64, .ops = op, .copies = cp[w]};
    const uint32_t was = (uint32_t)D.total_commits;
    assert(execSubmit(e, 1, &s[w]));
    for (uint32_t k = 0; k < 20000 && (uint32_t)D.total_commits == was; k++) usleep(50);
    assert((uint32_t)D.total_commits != was);
  }
}
// ask: with everything queued, the questions to the title queues are timed alone. [0] going from item to item, [1] the questions with the memory out of
// the cache, [2] at once again, [3] a table instead, memory out of the cache, [4] at once again. ask_skip: exec then does not ask them at all.
static int mix;   // the items' jobs lie between each other's, as in the game: ranges overlap, pages do not
static int ask, ask_skip; static uint64_t asked_ns[5][5];
static void cold(void) {
  enum { B = 256u << 20 };
  static uint8_t *big;
  if (!big) assert((big = malloc(B)));
  for (uint32_t k = 0; k < B; k += 64u) big[k]++;
}
static void ask_all(Exec *e) {
  uint64_t o[5];
  static const int what[5] = {0, 1, 1, 2, 2};
  for (uint32_t k = 0; k < 5; k++) {
    if (k == 1 || k == 3) cold();
    if (!k) execTestTitleAsk(e, 0, o);
    execTestTitleAsk(e, what[k], o);
    if (!asked_ns[k][0] || o[0] < asked_ns[k][0]) memcpy(asked_ns[k], o, sizeof o);
  }
}
static Cost burst(uint32_t jobs, int revives, int mode) {   // mode: execTestConvIndexMode's
  enum { ITEM = 15 };
  quit = 0; at = n = 0; encoded_jobs = 0;
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 1);
  execTestConvIndexMode(e, mode); execTestTkPagesMode(e, pages_mode);
  atomic_store(&D.range_alias_ret, writers ? 2u /* MULTI_VA */ : 0u);
  pthread_t th;
  assert(!pthread_create(&th, NULL, gpu, e));
  static SimpleStream first;
  init_disp_stream(&first, make_compute_pipe(e));
  assert(execSubmit(e, 0, &first.s)); execDrain(e);
  const uint32_t commits = (uint32_t)D.total_commits, calls = atomic_load(&D.multi_calls) + atomic_load(&D.single_job_calls),
                 items = atomic_load(&D.multi_items) + atomic_load(&D.single_job_calls);
  XnBurstFrame *f = xnBurstFrame();
  assert(f);
  memset(f, 0, sizeof *f);
  const uint32_t f3d = (uint32_t)xnProf3dFrame();
  uint64_t was[XN_EX_PARTS], is[XN_EX_PARTS];
  (void)xnExFrameGroup(f3d, was);
  uint64_t va = 0x8100000000ull;
  if (writers) write_ranges(e);
  static SimpleStream draw;
  init_disp_stream(&draw, make_compute_pipe(e));
  execGate(e, 1);
  if (older) assert(execSubmit(e, 0, &draw.s));
  // Each submission has memory of its own, as the game's have.
  typedef struct { ExecStream s; ExecCopy cp[16]; ExecOp op[16]; uint32_t pages[256]; uint8_t apart[8192]; } Title;
  static Title *ts[2048];
  assert(titles <= 2048u && title_writes <= 16u && title_edits <= 256u);
  for (uint32_t k = 0; k < titles; k++) {
    if (!ts[k]) ts[k] = calloc(1, sizeof *ts[k]);
    assert(ts[k]);
    if (title_edits) {
      const ExecMap m = {.va = 0xa000000000ull + (uint64_t)k * 256u * MEM_PAGE, .first_page = 0, .pages = title_edits};
      for (uint32_t w = 0; w < title_edits; w++) ts[k]->pages[w] = 100000u + k * 256u + w;
      assert(execMapAsync(e, &m, 1, ts[k]->pages, title_edits, NULL, NULL));
      continue;
    }
    ts[k]->s = draw.s;
    for (uint32_t w = 0; w < title_writes; w++) {
      ts[k]->cp[w] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = 0x9000000000ull + (uint64_t)(k * 16u + w) * MEM_PAGE, .bytes = 64u, .fill = 7};
      ts[k]->op[w] = (ExecOp){EXEC_OP_COPY, w};
    }
    if (title_writes) ts[k]->s = (ExecStream){.version = EXEC_VERSION, .nops = title_writes, .ncopies = title_writes, .ops = ts[k]->op, .copies = ts[k]->cp};
    assert(execSubmit(e, k % 3u, &ts[k]->s));
  }
  uint64_t put = 0;
  for (uint32_t k = 0, i = 0; k < jobs; k += ITEM, i++) {
    ExecConvert j[ITEM];
    ExecHandle t[3];
    const uint32_t m = jobs - k < ITEM ? jobs - k : ITEM;
    for (uint32_t x = 0; x < 3; x++) t[x] = up_tex(e);
    memset(j, 0, sizeof j);
    for (uint32_t x = 0; x < m; x++, va += job_bytes) j[x] = (ExecConvert){.texture = t[x * (1u + i % 3u) / ITEM], .va = va, .bytes = job_bytes};
    if (mix) for (uint32_t x = 0; x < m; x++) j[x].va = 0x8100000000ull + ((uint64_t)x * 8192u + i) * 2u * MEM_PAGE;
    va += 0x10000u;
    const uint64_t t1 = now_ns();
    if (revives && i % 3u) execConvertMaintRevive(e, j, m); else execConvertMaintUpload(e, j, m);
    put += now_ns() - t1;
  }
  if (ask) ask_all(e);
  if (ask_skip) { uint64_t o[5]; execTestTitleAsk(e, 3, o); }
  const uint64_t t0 = now_ns();
  execGate(e, 0); execDrain(e);
  if (encoded_jobs != jobs) { printf("FAIL %llu of %u jobs were encoded\n", (unsigned long long)encoded_jobs, jobs); exit(1); }
  Cost c = {.put_ms = (double)put / 1e6, .ms = (double)(last_ns - t0) / 1e6, .walk_ms = f->walk_ns / 1e6, .lock_ms = f->lock_ns / 1e6, .walks = f->walks, .entries = f->entries,
                  .calls = atomic_load(&D.multi_calls) + atomic_load(&D.single_job_calls) - calls, .commits = (uint32_t)D.total_commits - commits,
                  .items = atomic_load(&D.multi_items) + atomic_load(&D.single_job_calls) - items};
  c.members = f->members; c.walked = f->walked; c.pairs = f->pairs; c.subs = f->subs;
  (void)xnExFrameGroup(f3d, is);
  for (uint32_t k = 0; k < XN_EX_PARTS; k++) c.part[k] = (double)(is[k] - was[k]) / 1e6;
  pthread_mutex_lock(&mu); quit = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
  pthread_join(th, NULL);
  execDestroy(e);
  return c;
}
// The sums of [GROUP_W] against what was put into the queues. Behind a draw, `subs` submissions with 0 to 16 writes each or, with edits, every second a
// page edit of 1 to 40 pages. Then 21 revives with an ordinary upload behind each, so that no two become one item. The first revive is asked about
// before grouping starts and is not in the sums; each other one meets every submission once. hit: the second revive reads what the last submission
// writes with its third of eight writes. That stops the question there, and nothing is left to ask when the submission has gone.
static int sums(uint32_t subs, int edits, int hit, int on) {
  enum { UP = 21, MOST = 64 };
  typedef struct { ExecStream s; ExecCopy cp[16]; ExecOp op[16]; uint32_t pages[40]; } T;
  static T ts[MOST];
  const uint32_t n = subs;   // hides the gpu line's n
  assert(n <= MOST);
  setenv("XNATIVE_MEMGATE", on ? "3" : "1", 1);
  quit = 0; at = 0; gpu_us = 2000;
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 1);
  pthread_t th;
  assert(!pthread_create(&th, NULL, gpu, e));
  static SimpleStream draw;
  init_disp_stream(&draw, make_compute_pipe(e));
  assert(execSubmit(e, 0, &draw.s)); execDrain(e);
  XnBurstFrame *f = xnBurstFrame();
  assert(f);
  memset(f, 0, sizeof *f);
  execGate(e, 1);
  assert(execSubmit(e, 0, &draw.s));
  uint64_t writes = 0, pages = 0;
  const uint64_t base = 0x9000000000ull;
  for (uint32_t k = 0; k < n; k++) {
    T *t = &ts[k];
    if (edits && k % 2u) {
      const uint32_t p = 1u + k * 5u % 40u;
      const ExecMap m = {.va = 0xa000000000ull + (uint64_t)k * 256u * MEM_PAGE, .first_page = 0, .pages = p};
      for (uint32_t w = 0; w < p; w++) t->pages[w] = 0x7f000000u + k * 256u + w;   // no upload's page
      assert(execMapAsync(e, &m, 1, t->pages, p, NULL, NULL));
      pages += p;
      continue;
    }
    const uint32_t w = hit && k == n - 1u ? 8u : k * 7u % 17u;
    for (uint32_t x = 0; x < w; x++) {
      t->cp[x] = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = base + (uint64_t)(k * 16u + x) * MEM_PAGE, .bytes = 64u, .fill = 7};
      t->op[x] = (ExecOp){EXEC_OP_COPY, x};
    }
    t->s = w ? (ExecStream){.version = EXEC_VERSION, .nops = w, .ncopies = w, .ops = t->op, .copies = t->cp} : draw.s;
    assert(execSubmit(e, hit && k == n - 1u ? 2u : k % 3u, &t->s));
    writes += w;
  }
  uint64_t va = 0x8100000000ull;
  for (uint32_t k = 0; k < 2u * UP; k++, va += 0x20000u) {
    const ExecConvert j = {.texture = up_tex(e), .va = hit && k == 2u ? base + (uint64_t)((n - 1u) * 16u + 2u) * MEM_PAGE : va, .bytes = 4096u};
    if (k % 2u) execConvertMaintUpload(e, &j, 1); else execConvertMaintRevive(e, &j, 1);
  }
  execGate(e, 0); execDrain(e);
  const uint64_t w_own = on ? (UP - 1u) * writes - (hit ? 8u - 3u : 0u) : 0u, p_own = on ? (UP - 1u) * pages : 0u, s_own = on ? (UP - 1u) * (n + 1u) : 0u;
  const int bad = f->writes != w_own || f->pages != p_own || f->subs != s_own;
  printf("%s [GROUP_W] %2u submissions%s%s, XNATIVE_MEMGATE=%d: %u writes, own count %llu; %u pages, own count %llu; %u questions, own count %llu\n", bad ? "FAIL" : "ok  ", n, edits ? ", every second a page edit" : "",
         hit ? ", one stands in an upload's way" : "", on ? 3 : 1, f->writes, (unsigned long long)w_own, f->pages, (unsigned long long)p_own, f->subs, (unsigned long long)s_own);
  pthread_mutex_lock(&mu); quit = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
  pthread_join(th, NULL);
  execDestroy(e);
  return bad;
}
// The line as the game writes it when it ends, against the sums of this frame.
static int printed(void) {
  const XnBurstFrame *f = xnBurstFrame();
  char want[64], line[4096]; int seen = 0;
  snprintf(want, sizeof want, " %u:%u/%u", (unsigned)xnProf3dFrame(), f->writes, f->pages);
  FILE *t = tmpfile();
  assert(t);
  fflush(stderr);
  const int was = dup(2);
  assert(was >= 0 && dup2(fileno(t), 2) == 2);
  xnBurstReport();
  fflush(stderr);
  assert(dup2(was, 2) == 2); close(was);
  rewind(t);
  while (fgets(line, sizeof line, t))
    if (!strncmp(line, "[GROUP_W]", 9)) { line[strcspn(line, "\n")] = 0; seen += !strcmp(line + 9, want); printf("     %s\n", line); }
  fclose(t);
  printf("%s the printed line, own:%s\n", seen == 1 ? "ok  " : "FAIL", want);
  return seen != 1;
}
static int all_sums(void) {
  for (uint32_t k = 0; k < 1u << 22; k++) atomic_store_explicit(&table[k], 1u + k, memory_order_relaxed);
  const int bad = sums(1, 0, 0, 1) | sums(40, 0, 0, 1) | sums(40, 0, 1, 1) | sums(40, 1, 0, 1) | printed() | sums(40, 1, 0, 0);
  for (uint32_t k = 0; k < 1u << 22; k++) atomic_store_explicit(&table[k], 0, memory_order_relaxed);
  return bad;
}
// The planted fault: a question that ends at a submission in the way is left out of the sums.
static int neg(const char *dir, const char *compile, const char *sources) {
  static const char was[] = "    e->sp_writes += r.writes; e->sp_pages += r.pages;\n    if (blk) {", now[] = "    if (!blk) { e->sp_writes += r.writes; e->sp_pages += r.pages; }\n    if (blk) {";
  FILE *f = fopen("src/exec/exec.c", "r");
  assert(f && !fseek(f, 0, SEEK_END));
  const long len = ftell(f);
  char *s = calloc(1, (size_t)len + 1u), path[512], cmd[8192];
  rewind(f);
  assert(s && fread(s, 1, (size_t)len, f) == (size_t)len);
  fclose(f);
  char *p = strstr(s, was);
  if (!p || strstr(p + 1, was)) { printf("FAIL the place for the planted fault is not there once\n"); return 1; }
  snprintf(path, sizeof path, "%s/exec_burst_neg.c", dir);
  assert((f = fopen(path, "w")));
  fwrite(s, 1, (size_t)(p - s), f); fputs(now, f); fputs(p + sizeof was - 1u, f);
  assert(!fclose(f));
  free(s);
  snprintf(cmd, sizeof cmd, "%s %s %s -o %s/test_exec_burst_neg", compile, path, sources, dir);
  if (system(cmd)) { printf("DID NOT BUILD the planted fault\n"); return 1; }
  snprintf(cmd, sizeof cmd, "%s/test_exec_burst_neg sums", dir);
  const int st = system(cmd), seen = WIFEXITED(st) && WEXITSTATUS(st) == 1;
  printf("%s: a question that ends at a submission in the way is left out of the sums\n", seen ? "SEEN" : "MISSED");
  return !seen;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 5 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3], argv[4]);
  alarm(400);
  if (all_sums()) return 1;
  if (argc > 1 && !strcmp(argv[1], "sums")) return 0;
  if (argc > 1 && !strcmp(argv[1], "choose")) {
    setenv("XNATIVE_MEMGATE", "3", 1);
    gpu_us = 40000; older = 1;
    for (mix = 0; mix < 2; mix++)
      for (uint32_t r = 250; r <= 2000; r *= 2u)
        for (uint32_t f = 0; f < 4; f++) {
          char v[2] = {(char)('0' + f), 0};
          setenv("XNATIVE_CHOOSE_FAST", v, 1);
          Cost b = {.ms = 1e9};
          for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(r / 2u * 3u * 15u, 1, 0); if (c.ms < b.ms) b = c; }
          printf("%s %4u revives, CHOOSE_FAST %u: %7.2f ms | choose %6.2f ms | %u chosen, %u walked, %u pairs\n", mix ? "mixed " : "apart ", r, f, b.ms, b.part[2], b.members, b.walked, b.pairs);
        }
    return 0;
  }
  static const uint32_t size[] = {1000, 5000, 15000};
  setvbuf(stdout, NULL, _IOLBF, 0);
  setenv("XNATIVE_MEMGATE", "1", 1);
  alarm(400);
  gpu_us = 40000;
  (void)burst(1000, 0, 0);
  printf("exec's thread, the fastest of 5. look: looking for conversions to wait for\n");
  if (argc < 2)   // any argument: only the uploads behind a waiting draw
  for (int mode = 2; mode >= 0; mode -= 2)
  for (int revives = 0; revives < 2; revives++)
    for (uint32_t s = 0; s < 3; s++) {
      Cost b = {.ms = 1e9};
      for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(size[s], revives, mode); if (c.ms < b.ms) b = c; }
      printf("%-5s %-12s %5u jobs: %7.2f ms, %5.2f us per job | look %7.2f ms, %5.2f us per job, %5u times, %9llu entries | rest %5.2f us per job | %u items, %u calls, %u tickets\n",
             mode ? "walk" : "index", revives ? "with revives" : "uploads only", size[s], b.ms, b.ms * 1e3 / size[s], b.walk_ms, b.walk_ms * 1e3 / size[s], b.walks, (unsigned long long)b.entries,
             (b.ms - b.walk_ms) * 1e3 / size[s], b.items, b.calls, b.commits);
    }
  // An older draw waits, N revives overtake it and half as many other uploads. Every frame of the game's long bursts looks like this.
  setenv("XNATIVE_MEMGATE", "3", 1);
  older = 1;
  printf("revives behind a waiting draw, the fastest of 5; ms by the parts of [GROUP_F]. 0: 150 other uploads and no revive\n");
  static const uint32_t many[] = {0, 50, 100, 250, 500, 1000, 2000};
  for (uint32_t x = 0; x < sizeof many / sizeof *many; x++) {
    const uint32_t n = many[x];
    Cost b = {.ms = 1e9};
    for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(n ? n / 2u * 3u * 15u : 150u * 15u, n != 0, 0); if (c.ms < b.ms) b = c; }
    double group = 0;
    for (uint32_t k = 0; k < XN_EX_PARTS; k++) group += b.part[k];
    printf("%5u revives: %7.2f ms, queueing them %.3f | group %7.2f: rest %.2f lock %.2f choose %.2f make %.2f ask %.2f join %.2f after %.2f | %u chosen, %u walked, %u pairs, %u submissions\n",
           n, b.ms, b.put_ms, group, b.part[0], b.part[1], b.part[2], b.part[3], b.part[4], b.part[5], b.part[6], b.members, b.walked, b.pairs, b.subs);
  }
  // The same with more submissions waiting. The game's slowest frames: 745 chosen, 140 submissions looked at for each.
  printf("750 revives behind a waiting draw and more submissions; the fastest of 5\n");
  for (uint32_t k = 0; k < 1u << 22; k++) atomic_store_explicit(&table[k], 1u + k, memory_order_relaxed);   // an unmapped write would hold up every upload
  static const uint32_t wait_n[] = {0, 50, 150, 300};
  static const struct { uint32_t writes, edits; } wait_w[] = {{0, 0}, {1, 0}, {4, 0}, {16, 0}, {0, 1}, {0, 16}, {0, 256}};
  for (uint32_t y = 0; y < sizeof wait_w / sizeof *wait_w; y++)
    for (uint32_t x = y ? 1 : 0; x < 4; x++) {
      titles = wait_n[x]; title_writes = wait_w[y].writes; title_edits = wait_w[y].edits;
      Cost b = {.ms = 1e9};
      for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(750u / 2u * 3u * 15u, 1, 0); if (c.ms < b.ms) b = c; }
      printf("%4u more submissions, %2u writes, %3u pages mapped each: %7.2f ms | choose %6.2f ms | %u chosen, %u walked, %u pairs, %u submissions%s\n", titles, title_writes, title_edits,
             b.ms, b.part[2], b.members, b.walked, b.pairs, b.subs, titles && b.subs < titles * 300u ? "  <- WORTHLESS: the uploads were held up" : "");
    }
  title_edits = 0;
  // The queues of the game, measured: the average frame and the slowest 5%. How many places a submission of the game writes is not known.
  printf("queues of tm-early-x1; the questions to the submissions alone, then choose with and without them; the fastest of 9\n");
  static const struct { const char *name; uint32_t up, subs; } fl[] = {{"average", 84, 230}, {"slowest 5%", 682, 278}};   // chosen; submissions, so that the questions are the measured 9,501 and 94,343 (two neighbouring revives become one item)
  static const uint32_t fw[] = {0, 1, 2, 3, 4, 6, 8, 16};
  for (uint32_t y = 0; y < 2; y++)
    for (uint32_t x = 0; x < sizeof fw / sizeof *fw; x++) {
      titles = fl[y].subs - 1u; title_writes = fw[x];
      memset(asked_ns, 0, sizeof asked_ns);
      double with = 1e9, none = 1e9; uint32_t subs = 0, subs0 = 0, chosen = 0, walked = 0;
      const uint32_t jobs = fl[y].up / 2u * 3u * 15u;
      for (uint32_t k = 0; k < 9; k++) {
        ask = 1; (void)burst(jobs, 1, 0); ask = 0;
        Cost c = burst(jobs, 1, 0); if (c.part[2] < with) with = c.part[2]; subs = c.subs; chosen = c.members; walked = c.walked;
        ask_skip = 1; c = burst(jobs, 1, 0); ask_skip = 0; if (c.part[2] < none) none = c.part[2]; subs0 = c.subs;
      }
      const double q = (double)asked_ns[1][2];
      printf("%-10s %2u writes: per question: walk %5.1f ns, asked warm %5.1f, cold %5.1f (first upload %6.1f) | in ms: warm %.3f cold %.3f, table warm %.3f cold %.3f (making it %.3f) | choose %.3f, not asked %.3f: %.3f | %.0f questions, %llu yes; exec %u and %u, %u chosen, %u walked\n",
             fl[y].name, fw[x], asked_ns[0][0] / q, asked_ns[2][0] / q, asked_ns[1][0] / q, (double)asked_ns[1][1] / fl[y].subs, asked_ns[2][0] / 1e6, asked_ns[1][0] / 1e6,
             asked_ns[4][0] / 1e6, asked_ns[3][0] / 1e6, asked_ns[3][1] / 1e6, with, none, with - none, q, (unsigned long long)(asked_ns[1][3] + asked_ns[3][3]), subs, subs0, chosen, walked);
    }
  titles = 0; title_writes = 0;
  // The same submissions, but uploads that read more pages: 15 jobs of so many bytes each. What an upload reads is listed for each question anew.
  static const uint32_t size_n[] = {17408u, 5u * MEM_PAGE, 20u * MEM_PAGE, 40u * MEM_PAGE};
  for (uint32_t y = 0; y < 3; y++)
    for (uint32_t x = 0; x < sizeof size_n / sizeof *size_n; x++) {
      titles = y ? 150u : 0u; title_writes = y == 2u ? 4u : 0u; job_bytes = size_n[x];
      Cost b = {.ms = 1e9};
      for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(750u / 2u * 3u * 15u, 1, 0); if (c.ms < b.ms) b = c; }
      printf("%4u more submissions, %2u writes each, uploads of %4u KiB: %7.2f ms | choose %6.2f ms, %5.2f us per upload | %u chosen, %u walked, %u pairs, %u submissions%s\n", titles, title_writes, 15u * job_bytes >> 10,
             b.ms, b.part[2], b.part[2] * 1e3 / (b.members ? b.members : 1u), b.members, b.walked, b.pairs, b.subs, titles && b.subs < titles * 300u ? "  <- WORTHLESS: the uploads were held up" : "");
    }
  job_bytes = 17408u; title_writes = 0;
  titles = 0;
  older = 0;
  setenv("XNATIVE_MEMGATE", "1", 1);
  if (argc > 1) return 0;
  // Uploads whose memory is mapped twice, beside unfinished tickets that write ranges elsewhere.
  for (uint32_t k = 0; k < 1u << 22; k++) atomic_store_explicit(&table[k], 1u + (k * 2654435761u >> 10), memory_order_relaxed);
  gpu_us = 150000;
  printf("mapped twice, beside unfinished tickets with 64 written ranges each; the fastest of 5\n");
  static const struct { uint32_t writers, pages; } shape[] = {{1, 1}, {2, 4}, {2, 16}, {3, 20}, {3, 60}};
  for (uint32_t x = 0; x < sizeof shape / sizeof *shape; x++)
    for (pages_mode = 2; pages_mode >= 0; pages_mode -= 2) {
      writers = shape[x].writers; range_pages = shape[x].pages;
      Cost b = {.ms = 1e9};
      for (uint32_t k = 0; k < 5; k++) { const Cost c = burst(8000, 0, 0); if (c.ms < b.ms) b = c; }
      printf("%-10s %u tickets, %2u pages a range: %7.2f ms, %6.2f us per upload | %u uploads, %u calls, %u tickets\n", pages_mode ? "translated" : "kept", writers, range_pages,
             b.ms, b.ms * 1e3 / b.items, b.items, b.calls, b.commits);
    }
  return 0;
}
