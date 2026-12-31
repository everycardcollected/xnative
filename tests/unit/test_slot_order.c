// Work handed over after a descriptor was written has to come behind the texture's upload on the GPU, also when nobody
// waited for it on the CPU. CPU only, on the mock device of test_exec_async_compute.c: looked at is the wait a ticket gives the GPU.
// The descriptor's write itself is no call into exec here: nothing is staged, nobody waits. Pictures: test_tm_frames.
//   test_slot_order                      every case
//   test_slot_order --neg DIR COMPILE    plants faults in copies of exec.c; each must be caught by the case it is meant for
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
enum { EARLY = 1, INDIRECT = 2, EDIT = 4, FENCED = 8 };
static const uint64_t FROM = 0x8000820000ull;

// The one ticket that comes after `at` others: its number, its hardware queue, what it waits for.
static uint64_t next_ticket(UpEnv *u, uint32_t at, uint32_t *hw, uint64_t w[EXEC_HW_QUEUES]) {
  assert(wait_log_count_timeout(u->d, at + 1u, 2000));
  return rb_last_ticket(u->d, at, hw, w);
}
// A read-only texture, shown: whose row exists already, and work on queue 0 that has not ended and may read any slot.
static ExecHandle start(UpEnv *u, int shown) {
  up_env(u, 0);
  const ExecHandle t = up_tex(u->e);
  if (shown) execMarkRowPublished(u->e, t);
  SimpleStream *old = up_stream(u);
  init_disp_stream(old, u->pipe);
  const uint32_t at = up_nlog(u);
  assert(execSubmit(u->e, 0, &old->s));
  uint32_t hw; (void)next_ticket(u, at, &hw, NULL);
  assert(hw == 0);
  return t;
}
static void later(UpEnv *u, uint32_t q, int indirect) {
  SimpleStream *s = up_stream(u);
  init_disp_stream(s, u->pipe);
  if (indirect) { s->disp.flags = EXEC_DRAW_INDIRECT; s->disp.args_va = FROM + 0x40000; s->disp.args_stride = 12; s->disp.args_max = 1; }
  assert(execSubmit(u->e, q, &s->s));
}

// An early upload out of DirectStorage goes to hardware queue 2 and is left out of what later work waits for, unless a row shows its texture
// (shown; exec.c shown_by_row). Without a row, the call at the write of a descriptor brings back one that is on the GPU already
// (execPromoteDsEarlyHw2(e, 0)), and the load's end, told to the game, also one that is still queued (1). queued: which of the two.
// With a row nothing is called.
static void early(uint32_t q, int queued, int shown) {
  UpEnv u;
  const ExecHandle t = start(&u, shown);
  const ExecConvert j = {.texture = t, .va = FROM, .bytes = 16384};
  if (queued) execGate(u.e, 1);
  const uint32_t at = up_nlog(&u);
  execConvertMaintEarlyRo(u.e, &j, 1);
  uint32_t hu = 9, hl = 9; uint64_t up = 0, w[EXEC_HW_QUEUES] = {0};
  if (!queued) up = next_ticket(&u, at, &hu, NULL);
  if (!shown) execPromoteDsEarlyHw2(u.e, queued);
  later(&u, q, 0);
  if (queued) { execGate(u.e, 0); up = next_ticket(&u, at, &hu, NULL); }
  (void)next_ticket(&u, at + 1, &hl, w);
  CHECK(hu == 2 && hl == q, "early upload: the upload went to hardware queue %u and the work to %u, not to 2 and %u", hu, hl, q);
  CHECK(w[2] >= up, "early upload, %s when the slot was written, %s row before: work on queue %u behind it does not wait for it", queued ? "queued" : "on the GPU", shown ? "a" : "no", q);
  up_done(&u);
}
// The same with the descriptor written while the upload is queued, before the load's end was told. Told, not judged: a game that waits for
// its load never gets here, and the write of a slot without a wait on the CPU is meant to close it.
static int early_untold(void) {
  UpEnv u;
  const ExecHandle t = start(&u, 1);
  const ExecConvert j = {.texture = t, .va = FROM, .bytes = 16384};
  execGate(u.e, 1);
  const uint32_t at = up_nlog(&u);
  execConvertMaintEarlyRo(u.e, &j, 1);
  execPromoteDsEarlyHw2(u.e, 0);
  later(&u, 0, 0);
  execGate(u.e, 0);
  uint32_t h; uint64_t w[EXEC_HW_QUEUES] = {0};
  const uint64_t up = next_ticket(&u, at, &h, NULL);
  (void)next_ticket(&u, at + 1, &h, w);
  up_done(&u);
  return w[2] >= up;
}
// An indirect dispatch behind the write: its arguments are read by the GPU, its place in the order is that of any other work.
static void indirect(uint32_t q, int queued) {
  UpEnv u;
  const ExecHandle t = start(&u, 1);
  const ExecConvert j = {.texture = t, .va = FROM, .bytes = 16384};
  if (queued) execGate(u.e, 1);
  const uint32_t at = up_nlog(&u);
  execConvertMaintUpload(u.e, &j, 1);
  uint32_t hu = 9, hl = 9; uint64_t up = 0, tl, w[EXEC_HW_QUEUES] = {0};
  if (!queued) up = next_ticket(&u, at, &hu, NULL);
  later(&u, q, 1);
  if (queued) { execGate(u.e, 0); up = next_ticket(&u, at, &hu, NULL); }
  tl = next_ticket(&u, at + 1, &hl, w);
  CHECK(hu == 2 && hl == q && tl > up, "indirect: the upload went to hardware queue %u and the work to %u, not to 2 and %u, or the work came first", hu, hl, q);
  CHECK(w[2] >= up, "indirect work on queue %u, the upload %s when the slot was written: it does not wait for the upload", q, queued ? "queued" : "on the GPU");
  up_done(&u);
}
// A page edit and the write. first: the edit comes first and the upload reads by the new pages; else it comes behind the upload. Work on
// hardware queue 1 has to wait for both: the edit runs on queue 0.
static void edit(int first) {
  UpEnv u;
  const ExecHandle t = start(&u, 1);
  const ExecConvert j = {.texture = t, .va = FROM, .bytes = 16384};
  static TqMapStream m;
  init_tq_map_stream(&m, MOCK_FRESH_BASE + 5 * MEM_PAGE, 9, 0, 0);
  uint32_t hu = 9, he = 9, hl = 9; uint64_t up = 0, ed = 0, w[EXEC_HW_QUEUES] = {0};
  for (int k = 0; k < 2; k++) {
    const uint32_t at = up_nlog(&u);
    if (k == !first) { assert(execSubmit(u.e, 0, &m.s)); ed = next_ticket(&u, at, &he, NULL); }
    else { execConvertMaintUpload(u.e, &j, 1); up = next_ticket(&u, at, &hu, NULL); }
  }
  const uint32_t at = up_nlog(&u);
  later(&u, 1, 0);
  (void)next_ticket(&u, at, &hl, w);
  CHECK(hu == 2 && he == 0 && hl == 1, "page edit: upload, edit and work went to hardware queues %u, %u, %u, not to 2, 0, 1", hu, he, hl);
  CHECK(w[2] >= up, "page edit %s the upload: the work does not wait for the upload", first ? "before" : "behind");
  CHECK(w[0] >= ed, "page edit %s the upload: the work does not wait for the edit", first ? "before" : "behind");
  up_done(&u);
}
// A slot is written twice with work in between, and nobody waits (xn_same_staged.h). Older work on queue 1 stands behind a fence of the game, so
// it is not even encoded. The work in between and the work behind the second write, on queue 0, have to come behind the upload that was put before
// each. Returns how much of queue 0's work went ahead of the older work: that the rows then change before the older work reads them is known.
static uint32_t fenced(void) {
  UpEnv u;
  static uint64_t cell;
  const ExecHandle t = start(&u, 1);
  ExecFence *f = execFence(u.e, &cell);
  const uint64_t v = cell + 1;
  execWait(u.e, 1, f, v);
  later(&u, 1, 0);
  uint32_t ahead = 0;
  for (uint32_t k = 0; k < 2; k++) {
    const ExecConvert j = {.texture = t, .va = FROM + 0x20000 * k, .bytes = 16384};
    uint32_t hu = 9, hl = 9; uint64_t w[EXEC_HW_QUEUES] = {0};
    uint32_t at = up_nlog(&u);
    execConvertMaintUpload(u.e, &j, 1);
    const uint64_t up = next_ticket(&u, at, &hu, NULL);
    at = up_nlog(&u);
    later(&u, 0, 0);
    (void)next_ticket(&u, at, &hl, w);
    CHECK(hu == 2 && hl == 0, "fence: the upload went to hardware queue %u and the work to %u, not to 2 and 0", hu, hl);
    CHECK(w[2] >= up, "fence: work on queue 0 behind write %u does not wait for the upload", k + 1);
    ahead += hl == 0;
  }
  const uint32_t at = up_nlog(&u);
  uint32_t hw = 9;
  execFenceSet(f, v);
  (void)next_ticket(&u, at, &hw, NULL);
  CHECK(hw == 1, "fence: the older work went to hardware queue %u, not to 1", hw);
  up_done(&u);
  return ahead;
}
static void cases(int which) {
  setenv("XNATIVE_UP_HW2", "1", 1); setenv("XNATIVE_UP_HW2_MIN_BYTES", "0", 1);
  for (uint32_t q = 0; q < 2; q++) for (int queued = 0; queued < 2; queued++) {
    if (which & EARLY) { early(q, queued, 0); early(q, queued, 1); }
    if (which & INDIRECT) indirect(q, queued);
  }
  if (which & EDIT) { edit(0); edit(1); }
  if (which & FENCED) { const uint32_t n = fenced(); if (which != FENCED) printf("older work behind a fence on queue 1: %u of 2 later submissions on queue 0 went ahead of it (known)\n", n); }
  if (which == (EARLY | INDIRECT | EDIT | FENCED))
    printf("an early upload that is still queued when the slot is written, its load not told as done: later work %s\n", early_untold() ? "waits for it" : "does NOT wait for it (known)");
}

static const struct { int which; const char *what, *from, *to; } fault[] = {
  {EARLY, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {INDIRECT, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {EDIT, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {FENCED, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {EARLY, "the write does not bring back an early upload that runs", "hwsync_set(&e->queue[MAINT].sync, 2, pend);", ";"},
  {EARLY, "a load's end does not bring back a queued early upload", "if (ci->arrival <= e->ds_early_vis_arrival) defer_ds_hw2", "if (0) defer_ds_hw2"},
  {EARLY, "an early upload is left out although a row shows its texture", "else if (shown_by_row(ci)) {", "else if (0 && shown_by_row(ci)) {"},
  {EDIT, "work does not wait for page edits", "    hwsync_set(&req, 0, e->edit_sync_ticket);\n  }\n  if (__builtin_expect(e->wsrc_on, 0)) {\n    HwSync edit = {0}, none", "  }\n  if (__builtin_expect(e->wsrc_on, 0)) {\n    HwSync edit = {0}, none"},
  // Two things keep this order: items are taken as they arrived, and a submission waits for earlier uploads (need_maint_seq). Either is enough
  // here, so the fault gets past both.
  {INDIRECT, "indirect work is taken before queued uploads", "    if (!maint_reads && q < MAPS && i->kind == SUBMIT && i->need_maint_seq && i->need_maint_seq >= maint_min) continue;",
   "    if (!maint_reads && q < MAPS && i->kind == SUBMIT && i->stream->ndispatches && i->stream->dispatches[0].flags & EXEC_DRAW_INDIRECT) { best = &e->queue[q]; break; }\n    if (!maint_reads && q < MAPS && i->kind == SUBMIT && i->need_maint_seq && i->need_maint_seq >= maint_min) continue;"},
};
static int neg(const char *dir, const char *compile) {
  int missed = 0;
  char *s = read_source("src/exec/exec.c");
  for (uint32_t k = 0; k < sizeof fault / sizeof *fault; k++) {
    char path[1024], cmd[4096];
    const char *of = fault[k].which == EARLY ? "early upload" : fault[k].which == INDIRECT ? "indirect" : fault[k].which == FENCED ? "fence" : "page edit";
    char *at = strstr(s, fault[k].from);
    if (!at || strstr(at + 1, fault[k].from)) { printf("NOT PLANTED %s: %s\n", of, fault[k].what); missed++; continue; }
    snprintf(path, sizeof path, "%s/slot_order_%u.c", dir, k);
    FILE *f = fopen(path, "w"); assert(f);
    fwrite(s, 1, (size_t)(at - s), f); fputs(fault[k].to, f); fputs(at + strlen(fault[k].from), f); fclose(f);
    snprintf(cmd, sizeof cmd, "%s %s -o %s/slot_order_%u", compile, path, dir, k);
    if (system(cmd)) { printf("DOES NOT BUILD %s: %s\n", of, fault[k].what); missed++; continue; }
    snprintf(cmd, sizeof cmd, "%s/slot_order_%u %d > %s/slot_order_%u.txt 2>&1", dir, k, fault[k].which, dir, k);
    const int rc = system(cmd), found = WIFEXITED(rc) && WEXITSTATUS(rc) == 1;   // 1: a check failed; an assert or a crash is no catch
    printf("%s %s: %s\n", found ? "caught" : "MISSED", of, fault[k].what);
    missed += !found;
  }
  free(s);
  return missed != 0;
}
int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  cases(argc == 2 ? atoi(argv[1]) : EARLY | INDIRECT | EDIT | FENCED);
  printf("slot_order %s\n", bad ? "FAIL" : "ok");
  return bad != 0;
}
