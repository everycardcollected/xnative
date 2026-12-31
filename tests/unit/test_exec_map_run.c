// ExecConfig.mapped_run on the real executor, the real store of tex_store.c and the real owner of the read-only textures, with the
// memory and the device of test_map_busy_deadlock.c. CPU only. The same streams run with mapped_run and without; both must end the same.
//
// test_exec_map_run exit 1 = a case failed. tests/unit/tm_map_run_mutants.py plants the faults.
#define main deadlock_main
#include "test_map_busy_deadlock.c"
#undef main
#include "xn_tm.h"

enum { SL = 40, EDITS = 10, RO = 5000, WR = 1001 };   // SL: granules in use; handles
static int fails, on;
static const char *now = "";
#define OK(x, ...) do { if (!(x)) { if (!fails++) { printf("FAIL %s: ", now); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static Harness h;
static XnTm *tm;
static struct { uint64_t va; uint32_t n; } told[4096], came[4096];
static uint32_t ntold, ncame, runs, longest, bare, run_left, refuse_job;
static uint32_t want[MOCK_SLOTS]; static int want_on;   // the page table when a run was told: none of its conversions may see another one
static uint32_t copy_ro[8], copy_wr[8];                 // the page that the last conversion of a texture read
static GpuConvertJob ro[256]; static uint32_t nro, ro_at;

static uint32_t c_page(void *c, uint64_t va) { (void)c; return memGpuPageAt(&h.mem, va); }
static void c_arm(void *c, const XnTmArm *a, uint32_t n) { (void)c; (void)a; (void)n; }
static void c_export(void *c, const XnTmSpan *s, uint32_t n) { (void)c; (void)s; (void)n; }
static int c_release(void *c, uint32_t i, uint32_t x) { (void)c; (void)i; (void)x; return 0; }
static void c_convert(void *c, const XnTmRange *r, uint32_t n, uint32_t why, void *u) {
  (void)c; (void)u;
  for (uint32_t i = 0; i < n; i++) {
    const GpuConvertJob j = {.texture = r[i].handle, .va = r[i].va + r[i].lo, .bytes = (uint32_t)(r[i].hi - r[i].lo)};
    if (why == XN_TM_MAPPED && nro < 256) ro[nro++] = j; else copy_ro[r[i].handle - RO] = memGpuPageAt(&h.mem, j.va);
  }
}
static int jobs(void *self, const ExecConvert *j, uint32_t n) {
  int fills = 0;   // what goes back to guest memory belongs ahead of the edits
  for (uint32_t i = 0; i < n; i++) fills |= !j[i].to_title;
  for (uint32_t s = 0; fills && want_on && s < SL; s++) OK(memGpuPageAt(&h.mem, MOCK_VA_BASE + s * MEM_PAGE) == want[s], "a conversion found another page at place %u than when its run was told", s);
  if (fills && refuse_job && !--refuse_job) return 0;
  for (uint32_t i = 0; i < n; i++) {
    if (j[i].to_title) continue;
    const uint32_t pg = memGpuPageAt(&h.mem, j[i].va);
    if (j[i].texture >= RO && j[i].texture < RO + 8) copy_ro[j[i].texture - RO] = pg;
    if (j[i].texture >= WR && j[i].texture < WR + 8) copy_wr[j[i].texture - WR] = pg;
  }
  return m_jobs(self, j, n);
}
static void c_queued(void *c, uint64_t va, const uint32_t *p, uint32_t n) { (void)c; xnTmEditQueued(tm, va, p, n); }
static void c_run(void *c, const ExecEdit *e, uint32_t n) {
  (void)c;
  runs++; if (n > longest) longest = n;
  OK(!run_left, "a run is told while the one before is not done");
  for (uint32_t i = 0; i < n; i++) {
    told[ntold].va = e[i].va; told[ntold++].n = e[i].n;
    for (uint32_t k = 0; k < e[i].n; k++) {
      int later = 0;   // another edit of the run may have put another page there
      for (uint32_t z = i + 1; z < n; z++) later |= e[i].va + k * MEM_PAGE >= e[z].va && e[i].va + k * MEM_PAGE < e[z].va + e[z].n * MEM_PAGE;
      OK(later || memGpuPageAt(&h.mem, e[i].va + k * MEM_PAGE) == e[i].pages[k], "an edit is told before it is made");
    }
  }
  for (uint32_t s = 0; s < MOCK_SLOTS; s++) want[s] = memGpuPageAt(&h.mem, MOCK_VA_BASE + s * MEM_PAGE);
  want_on = 1;
  nro = ro_at = 0;
  xnTmMappedRun(tm, (const XnTmEdit *)e, n, execExecutedArrival(h.exec), NULL);
  texMappedRun(h.tex, (const TexEdit *)e, n);
  run_left = n;
}
static uint32_t c_mapped(void *c, uint64_t va, const uint32_t *p, uint32_t n, GpuConvertJob *j, uint32_t max) {   // as on_mem_mapped
  (void)c;
  came[ncame].va = va; came[ncame++].n = n;
  if (!on) { nro = ro_at = 0; xnTmMapped(tm, va, p, n, execExecutedArrival(h.exec), NULL); }
  const uint32_t mine = nro - ro_at;
  memcpy(j, ro + ro_at, mine * sizeof *j);
  ro_at = nro;
  const uint32_t k = texMapped(h.tex, va, p, n, j + mine, max - mine);
  OK(mine + k <= max, "more jobs than the test has room for");
  bare += on && !k;
  if (run_left) run_left--;
  return mine + k;
}
static TexId wr[3]; static uint32_t wr_at[3] = {4, 17, 33}, ro_tex[4], ro_where[4] = {2, 5, 17, 25};
static void begin_case(const char *what, int with) {
  now = what; on = with;
  ntold = ncame = run_left = refuse_job = 0; want_on = 0; nro = ro_at = 0;
  memset(&h, 0, sizeof h); memset(copy_ro, 0xff, sizeof copy_ro); memset(copy_wr, 0xff, sizeof copy_wr);
  mock_mem_init(&h.mem);
  pthread_mutex_init(&h.dev.mu, NULL); pthread_cond_init(&h.dev.cv, NULL);
  h.dev.mem = &h.mem;
  h.tex = texCreate(&h.mem);
  const XnTmHost th = {NULL, c_page, c_arm, c_export, c_convert, c_release, NULL};
  tm = xnTmCreate(&th);
  const ExecDev dev = {
    .self = &h.dev, .queue = (void *)0x1, .hw_queues = 1, .begin = m_begin, .sync_hw = m_sync_hw, .jobs = jobs, .ops = m_ops, .present = m_present,
    .commit = m_commit, .commit_checked = m_commit_checked, .abort_ticket = m_abort_ticket, .post = m_post, .show = m_show, .present2 = m_present2,
    .show2 = m_show2, .drop = m_drop, .row = m_row, .read = m_read, .read_out = m_read_out, .faults = m_faults, .cancel_maps = m_cancel_maps, .destroy = m_destroy,
  };
  const ExecConfig cfg = {.queues = 4, .view_rows = 64, .sampler_rows = 16, .fault = h_on_fault, .ended = h_on_ended, .mapped = c_mapped, .premap = h_on_premap,
    .mapped_run = with ? c_run : NULL, .edit_queued = c_queued, .map_acquire = h_on_map_acquire, .map_release = h_on_map_release, .ctx = &h, .clock_hz = 1000000000ull};
  ExecErr err = EXEC_OK;
  h.exec = execMake(&dev, &h.mem, &cfg, &err);
  CHECK(h.exec && err == EXEC_OK, "execMake");
  h.dev.e = h.exec;
  texSetRun(h.tex, h_on_tex_run, &h);
  texSetRbEpoch(h.tex, h_on_rb_epoch, &h);
  texSetMapWake(h.tex, (void (*)(void *))execPoke, h.exec);
  const TexDesc d = make_linear_desc(64, 256);   // one page
  for (uint32_t i = 0; i < 3; i++) CHECK(texAdd(h.tex, &d, MOCK_VA_BASE + wr_at[i] * MEM_PAGE, WR + i, 0, 1, &wr[i]) == TEX_OK, "texAdd");
  sync_tex(&h);
  for (uint32_t i = 0; i < 3; i++) copy_wr[i] = wr_at[i];   // as they are; from here on an edit has to convert them
  for (uint32_t i = 0; i < 4; i++) {
    const uint64_t key[4] = {i}; int made; uint32_t old; const XnTmMip m = {0, MEM_PAGE, 0, 0};
    ro_tex[i] = xnTmAdd(tm, MOCK_VA_BASE + ro_where[i] * MEM_PAGE, MEM_PAGE, key, &m, 1, RO + i, &made, &old);
    xnTmName(tm, ro_tex[i], 1);
  }
  xnTmSync(tm, XN_TM_SUBMIT, UINT64_MAX, NULL);
  execDrain(h.exec);
}
static void end_case(void) {
  execDrain(h.exec); execDestroy(h.exec);
  for (uint32_t i = 0; i < 3; i++) texRemove(h.tex, wr[i], 0);
  texDestroy(h.tex); xnTmDestroy(tm);
  pthread_cond_destroy(&h.dev.cv); pthread_mutex_destroy(&h.dev.mu); mock_mem_destroy(&h.mem);
}
typedef struct { uint32_t at, page; } Ed;
static void stream(const Ed *e, uint32_t n) {
  ExecOp ops[EDITS]; ExecMap maps[EDITS]; uint32_t pages[EDITS];
  for (uint32_t i = 0; i < n; i++) { ops[i] = (ExecOp){EXEC_OP_MAP, i}; maps[i] = (ExecMap){.va = MOCK_VA_BASE + e[i].at * MEM_PAGE, .first_page = i, .pages = 1}; pages[i] = e[i].page; }
  StreamDone sd = {0};
  ExecStream s = {.version = EXEC_VERSION, .ops = ops, .nops = n, .maps = maps, .nmaps = n, .page_list = pages, .npage_list = n, .done = on_stream_done, .ctx = &sd};
  (void)execSubmit(h.exec, 0, &s);
  execDrain(h.exec);
}
static void told_right(void) {
  if (!on) return;
  OK(ntold == ncame, "%u edits told, %u made", ntold, ncame);
  for (uint32_t i = 0; i < ntold && i < ncame; i++) OK(told[i].va == came[i].va && told[i].n == came[i].n, "edit %u of the run is another one", i);
  OK(!run_left, "%u edits were told and did not come", run_left);
}
static void textures_right(void) {
  for (uint32_t i = 0; i < 4; i++) { const uint32_t pg = h.mem.gpu_pages[ro_where[i]]; OK(pg == MEM_NONE || copy_ro[i] == pg, "read-only texture %u has page %u, not %u", i, copy_ro[i], pg); }
  for (uint32_t i = 0; i < 3; i++) { const uint32_t pg = h.mem.gpu_pages[wr_at[i]]; OK(pg == MEM_NONE || copy_wr[i] == pg, "writable texture %u has page %u, not %u", i, copy_wr[i], pg); }
}
static void middle(int with) {   // one edit in the middle of the run lies under a writable texture, none under a read-only one
  begin_case("middle", with);
  const Ed e[] = {{10, 50}, {11, 51}, {12, MEM_NONE}, {13, 52}, {4, 53}, {14, 54}, {15, MEM_NONE}, {16, 55}};
  stream(e, 8);
  told_right(); textures_right();
  OK(copy_wr[0] == 53, "the writable texture was not converted");
  end_case();
}
static void twice(int with) {
  begin_case("twice", with);
  const Ed e[] = {{4, MEM_NONE}, {4, 4}, {17, MEM_NONE}, {17, 56}, {5, 57}, {5, MEM_NONE}, {2, 58}, {2, 59}, {33, 60}, {33, MEM_NONE}};
  stream(e, 10);
  told_right(); textures_right();
  const Ed b[] = {{5, 57}, {33, 61}};
  stream(b, 2);
  told_right(); textures_right();
  end_case();
}
static void refused(int with) {   // the third edit is refused: none of the run is made, and none may be told
  begin_case("refused", with);
  const Ed e[] = {{17, 50}, {4, 51}, {5, 52}, {2, 53}};
  m_refuse_map = 3;
  stream(e, 4);
  OK(!m_refuse_map && atomic_load(&h.dev.faults), "the edit was not refused");
  OK(ntold == 0 && ncame == 0, "%u edits told and %u reported of a run that was not made", ntold, ncame);
  OK(h.mem.gpu_pages[17] == 17 && h.mem.gpu_pages[4] == 4, "the refused run changed the page table");
  end_case();
}
static void job_fails(int with) {   // a conversion of the run fails: all its edits are made, so all are told
  begin_case("job_fails", with);
  const Ed e[] = {{4, 50}, {5, 51}, {10, MEM_NONE}, {17, 52}, {33, 53}, {25, 54}};
  refuse_job = 1;
  stream(e, 6);
  told_right();
  OK(ncame == 6, "%u of 6 edits reported", ncame);
  for (uint32_t i = 0; i < 6; i++) if (e[i].page != MEM_NONE) OK(xnTmCovers(tm, e[i].page, 0) == (e[i].at == 5 || e[i].at == 17 || e[i].at == 25), "edit %u is not in the texture memory", i);
  end_case();
}
static void other_edit(void) {   // the store is given another edit than the one it was told
  begin_case("other_edit", 1);
  const uint32_t p[2] = {50, 51}; GpuConvertJob j[8];
  const TexEdit e = {.va = MOCK_VA_BASE + 10 * MEM_PAGE, .pages = p, .n = 1};
  h.mem.gpu_pages[4] = 51;
  texMappedRun(h.tex, &e, 1);
  OK(texMapped(h.tex, MOCK_VA_BASE + 4 * MEM_PAGE, p + 1, 1, j, 8) != 0, "the edit under a writable texture was taken for the bare one");
  end_case();
}
static uint32_t dice(uint32_t *s, uint32_t n) { *s = *s * 1664525u + 1013904223u; return (uint32_t)((uint64_t)*s * n >> 32); }
static void by_chance(uint32_t seed) {
  static char what[32]; snprintf(what, sizeof what, "seed %u", seed);
  uint32_t end_ro[2][4], end_wr[2][3];
  for (int with = 0; with < 2; with++) {
    begin_case(what, with);
    uint32_t s = seed * 7919 + 3;
    for (int k = 0; k < 12; k++) {
      Ed e[EDITS]; const uint32_t n = 1 + dice(&s, EDITS);
      for (uint32_t i = 0; i < n; i++) {
        e[i].at = i && !dice(&s, 3) ? e[i - 1].at : dice(&s, SL);
        e[i].page = dice(&s, 3) ? dice(&s, MOCK_NPAGES) : MEM_NONE;
      }
      stream(e, n);
      told_right(); textures_right();
    }
    for (uint32_t i = 0; i < 4; i++) end_ro[with][i] = h.mem.gpu_pages[ro_where[i]] == MEM_NONE ? 0 : copy_ro[i];
    for (uint32_t i = 0; i < 3; i++) end_wr[with][i] = h.mem.gpu_pages[wr_at[i]] == MEM_NONE ? 0 : copy_wr[i];
    OK(!atomic_load(&h.dev.faults), "the executor reports a fault");
    end_case();
  }
  OK(!memcmp(end_ro[0], end_ro[1], sizeof end_ro[0]) && !memcmp(end_wr[0], end_wr[1], sizeof end_wr[0]), "the textures end differently");
}
int main(void) {
  int bad = 0;
#define CASE(x) do { x; bad += fails != 0; fails = 0; } while (0)
  for (int with = 0; with < 2; with++) { CASE(middle(with)); CASE(twice(with)); CASE(refused(with)); CASE(job_fails(with)); }
  CASE(other_edit());
  for (uint32_t s = 1; s <= 60 && bad < 5; s++) CASE(by_chance(s));
  now = "counts";
  OK(longest > 4 && bare > 20, "longest run %u, edits without a job %u", longest, bare); bad += fails != 0;
  if (!bad) printf("test_exec_map_run: ok, %u runs, longest %u\n", runs, longest);
  return bad != 0;
}
