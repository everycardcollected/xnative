// An upload that may overtake a waiting draw is held up by an older page edit. exec remembers which one, and must
// forget it whichever way the edit leaves its queue: by itself, or taken along with an older edit (try_async_pages). CPU only: a mock device.
// test_exec_queue_exits [SEEDS] exit 0: right
#include "../src/exec/exec_dev.h"
static Exec *exits_make(const ExecDev *, Mem *, const ExecConfig *, ExecErr *);
#define main async_compute_main
#define execMake exits_make
#include "test_exec_async_compute.c"
#undef execMake
#undef main

enum { ITEMS = 300, MOST = 6, TEX = 300, PAGES = 64 };   // PAGES: as many as the mock's fresh range has
static MockDev D;
static uint32_t order[ITEMS * MOST], norder;   // the item of every job, as encoded; exec's thread
static void encoded(const ExecConvert *j, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) { assert(norder < ITEMS * MOST); order[norder++] = (uint32_t)(j[k].va >> 4 & 0xfffu); }
}
static int exits_jobs(void *self, const ExecConvert *j, uint32_t n) { encoded(j, n); return m_jobs(self, j, n); }
static int exits_jobs_multi(void *self, const ExecConvert *j, uint32_t n, const uint32_t *ends, uint32_t items, uint8_t *failed) {
  encoded(j, n);
  return m_jobs_multi(self, j, n, ends, items, failed);
}
static Exec *exits_make(const ExecDev *d, Mem *m, const ExecConfig *c, ExecErr *why) {
  ExecDev dev = *d;
  dev.jobs = exits_jobs; dev.jobs_multi = exits_jobs_multi;
  return execMake(&dev, m, c, why);
}
static uint32_t rnd(uint64_t *s, uint32_t n) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; *s = x; return (uint32_t)(x >> 20) % n; }
static void edit(Exec *e, uint32_t at, uint32_t phys) {
  const ExecMap m = {.va = MOCK_FRESH_BASE + (uint64_t)at * MEM_PAGE, .first_page = 0, .pages = 1};
  assert(execMapAsync(e, &m, 1, &phys, 1, NULL, NULL));
}
// A draw, `edits` page edits, a draw, and an upload to the page of the last edit. When the first draw has gone the edits go out together, and
// then nothing is in the upload's way: it runs ahead of the second draw.
static int freed(uint32_t edits) {
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 0);
  static SimpleStream draw;
  init_disp_stream(&draw, make_compute_pipe(e));
  const ExecHandle t = up_tex(e);
  execGate(e, 1);
  assert(execSubmit(e, 0, &draw.s));
  for (uint32_t k = 0; k < edits; k++) edit(e, k, 100u + k);
  assert(execSubmit(e, 0, &draw.s));
  const ExecConvert j = {.texture = t, .va = MOCK_FRESH_BASE + (uint64_t)(edits - 1u) * MEM_PAGE, .bytes = 4096u};
  execConvertMaintRevive(e, &j, 1);
  execGate(e, 0);
  execDrain(e);
  const uint64_t ahead = execCount(e).uploads_ahead, grouped = execTestEditFreed(e);
  execDestroy(e);
  if (ahead != 1u || grouped != (edits > 1u)) {
    printf("FAIL %u edits: %llu uploads ran ahead of the draw, not 1; %llu freed by a group\n", edits, (unsigned long long)ahead, (unsigned long long)grouped);
    return 1;
  }
  return 0;
}
static uint64_t by_group;
static void run(uint64_t seed, const char *memo) {
  uint64_t s = seed * 0x9e3779b97f4a7c15ull | 1u;
  norder = 0;
  const EnvPin pin = env_pin("XNATIVE_SPLICE_MEMO", memo);   // 0: no answer is kept, every question goes over the queues
  Exec *e = make_exec(&D, seed & 1u ? EXEC_HW_QUEUES : 1, 0);
  env_unpin(pin);
  ExecHandle t[TEX];
  for (uint32_t k = 0; k < TEX; k++) t[k] = up_tex(e);
  static SimpleStream draw;
  init_disp_stream(&draw, make_compute_pipe(e));
  uint32_t phys = 100000u;
  execGate(e, 1);
  assert(execSubmit(e, 0, &draw.s));
  for (uint32_t k = 0; k < ITEMS; k++) {
    ExecConvert j[MOST];
    const uint32_t r = rnd(&s, 24), n = 1u + rnd(&s, MOST), near = rnd(&s, PAGES);
    memset(j, 0, sizeof j);
    for (uint32_t x = 0; x < n; x++)
      j[x] = (ExecConvert){.texture = t[rnd(&s, TEX)], .va = MOCK_FRESH_BASE + (uint64_t)((near + rnd(&s, 2)) % PAGES) * MEM_PAGE + k * 16u, .bytes = 4096u};
    if (r < 2) assert(execSubmit(e, rnd(&s, 3), &draw.s));
    else if (r < 5) for (uint32_t x = 1u + rnd(&s, 5); x; x--) edit(e, rnd(&s, PAGES), phys++);
    else if (r < 7) execConvertMaintUpload(e, j, n);
    else execConvertMaintRevive(e, j, n);
  }
  execGate(e, 0);
  execDrain(e);
  if (atoi(memo)) by_group += execTestEditFreed(e);
  execDestroy(e);
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  alarm(300);
  int bad = 0;
  for (uint32_t edits = 1; edits <= 4; edits++) bad |= freed(edits);
  static uint32_t want[ITEMS * MOST];
  const uint32_t seeds = argc > 1 ? (uint32_t)atoi(argv[1]) : 200u;
  uint32_t wrong = 0;
  for (uint64_t seed = 1; seed <= seeds; seed++) {
    run(seed, "0");
    const uint32_t n = norder;
    memcpy(want, order, n * sizeof *want);
    run(seed, "1");
    uint32_t at = 0;
    while (at < n && at < norder && want[at] == order[at]) at++;
    if ((at < n || norder != n) && !wrong++) printf("FAIL seed %llu: job %u of %u/%u is not the one that a look at the whole queue takes\n", (unsigned long long)seed, at, norder, n);
  }
  printf("%u of %u random queues in another order; %llu uploads were freed by a group of edits\n", wrong, seeds, (unsigned long long)by_group);
  if (!by_group) { printf("FAIL no upload waited for an edit of a group\n"); bad = 1; }
  bad |= wrong != 0;
  printf("test_exec_queue_exits: %s\n", bad ? "FAILED" : "ok");
  return bad;
}
