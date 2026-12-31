// Three more orders behind a descriptor's write, beside test_slot_order.c. CPU only, on the mock device of
// test_exec_async_compute.c: looked at is the wait a ticket gives the GPU. shown: the texture
// has a row before the upload, so its ticket is never left out (exec.c shown_by_row). Without one it is, until its first row is made.
//   test_slot_order_more                      every case
//   test_slot_order_more --neg DIR COMPILE    plants faults in copies of exec.c; each must be caught by the case it is meant for
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
enum { JOIN = 1, STREAM = 2, ROW = 4 };
static const uint64_t FROM = 0x8000820000ull;

static uint64_t ticket(UpEnv *u, uint32_t at, uint32_t *hw, uint64_t w[EXEC_HW_QUEUES]) {
  assert(wait_log_count_timeout(u->d, at + 1u, 2000));
  return rb_last_ticket(u->d, at, hw, w);
}
static void work(UpEnv *u, uint32_t q) {
  SimpleStream *s = up_stream(u);
  init_disp_stream(s, u->pipe);
  assert(execSubmit(u->e, q, &s->s));
}
// A read-only texture, shown: with a row, and work on queue 0 that has not ended and may read any slot.
static ExecHandle start(UpEnv *u, int shown) {
  up_env(u, 0);
  const ExecHandle t = up_tex(u->e);
  if (shown) execMarkRowPublished(u->e, t);
  const uint32_t at = up_nlog(u);
  work(u, 0);
  uint32_t hw; (void)ticket(u, at, &hw, NULL);
  assert(hw == 0);
  return t;
}
// An upload that is on the GPU, on hardware queue 2. early: out of DirectStorage; if no row shows the texture, later work
// does not wait for it yet.
static uint64_t upload(UpEnv *u, ExecHandle t, int early) {
  const ExecConvert j = {.texture = t, .va = FROM, .bytes = 16384};
  const uint32_t at = up_nlog(u);
  if (early) execConvertMaintEarlyRo(u->e, &j, 1); else execConvertMaintUpload(u->e, &j, 1);
  uint32_t hw; const uint64_t up = ticket(u, at, &hw, NULL);
  CHECK(hw == 2, "the upload went to hardware queue %u, not to 2", hw);
  return up;
}

// The later work finds a ticket of its queue that is open already. Without a row that one took its waits when the upload was left out, and then
// the first row is made: it has to be closed, and the later work gets one with the wait. With a row it waits for the upload already, so the
// later work may join it.
static void join(int shown) {
  UpEnv u;
  const ExecHandle t = start(&u, shown);
  const uint64_t up = upload(&u, t, 1);
  const uint32_t at = up_nlog(&u);
  pthread_mutex_lock(&u.d->mu); const uint64_t seen = u.d->ops_seen; pthread_mutex_unlock(&u.d->mu);
  execBatchBegin(u.e);
  work(&u, 0);
  execPoke(u.e);
  assert(wait_ops_seen_timeout(u.d, seen + 1, 2000));
  CHECK(up_nlog(&u) == at, "open ticket: the older work's ticket was not open any more, the case shows nothing");
  if (!shown) execMarkRowPublished(u.e, t);
  work(&u, 0);
  execBatchEnd(u.e);
  assert(wait_ops_seen_timeout(u.d, seen + 2, 2000));
  uint32_t h0 = 9, h1 = 9; uint64_t w0[EXEC_HW_QUEUES] = {0}, w1[EXEC_HW_QUEUES] = {0};
  const uint64_t t0 = ticket(&u, at, &h0, w0);
  const int two = wait_log_count_timeout(u.d, at + 2u, 500);
  const uint64_t t1 = two ? rb_last_ticket(u.d, at + 1, &h1, w1) : t0;
  printf("open ticket, %s: upload %llu on queue 2; older work in ticket %llu, waits on queue 2 up to %llu; later work in ticket %llu, up to %llu\n", shown ? "a row before the upload" : "its first row after it",
         (unsigned long long)up, (unsigned long long)t0, (unsigned long long)w0[2], (unsigned long long)t1, (unsigned long long)(two ? w1[2] : w0[2]));
  if (shown) CHECK(h0 == 0 && w0[2] >= up && (!two || (h1 == 0 && w1[2] >= up)), "open ticket: work behind an early upload that a row shows does not wait for it");
  else {
    CHECK(h0 == 0 && w0[2] < up, "open ticket: the older work waits for the upload already, the case shows nothing");
    CHECK(two, "open ticket: the later work joined it and does not wait for the upload");
    CHECK(!two || (h1 == 0 && w1[2] >= up), "open ticket: the later work's own ticket does not wait for the upload");
  }
  up_done(&u);
}
// Page edit and work in one list. The edit's ticket may wait for less than others do; the work behind it in the same list may not.
static void stream(uint32_t q, int early) {
  UpEnv u;
  const ExecHandle t = start(&u, 1);
  const uint64_t up = upload(&u, t, early);
  static TqMapStream m;
  init_tq_map_stream(&m, MOCK_FRESH_BASE + 5 * MEM_PAGE, 9, u.pipe, 0);
  const uint32_t at = up_nlog(&u);
  pthread_mutex_lock(&u.d->mu); const uint64_t seen = u.d->ops_seen; pthread_mutex_unlock(&u.d->mu);
  assert(execSubmit(u.e, q, &m.s));
  assert(wait_ops_seen_timeout(u.d, seen + 1, 2000));
  assert(wait_log_count_timeout(u.d, at + 1u, 2000));
  execPoke(u.e);
  // The work is in the last ticket. What it or an earlier one of these tickets on its hardware queue waits for, it waits for.
  const uint32_t n = up_nlog(&u);
  uint32_t hl = 9; (void)rb_last_ticket(u.d, n - 1, &hl, NULL);
  uint64_t most = 0;
  for (uint32_t k = at; k < n; k++) {
    uint32_t h; uint64_t w[EXEC_HW_QUEUES] = {0};
    (void)rb_last_ticket(u.d, k, &h, w);
    if (h == hl && w[2] > most) most = w[2];
  }
  CHECK(hl != 2 && most >= up, "edit and work in one list, queue %u, %s upload: the work does not wait for the upload", q, early ? "early" : "plain");
  up_done(&u);
}
// An early upload that runs. Its texture's first row brings its ticket back; if it had a row before, nothing has to.
static void row(uint32_t q, int shown) {
  UpEnv u;
  const ExecHandle t = start(&u, shown);
  const uint64_t up = upload(&u, t, 1);
  if (!shown) execMarkRowPublished(u.e, t);
  const uint32_t at = up_nlog(&u);
  work(&u, q);
  uint32_t h = 9; uint64_t w[EXEC_HW_QUEUES] = {0};
  (void)ticket(&u, at, &h, w);
  CHECK(h == q && w[2] >= up, "%s: work on queue %u behind it does not wait for the early upload", shown ? "a row before the upload" : "first row", q);
  up_done(&u);
}
static void cases(int which) {
  setenv("XNATIVE_UP_HW2", "1", 1); setenv("XNATIVE_UP_HW2_MIN_BYTES", "0", 1);
  if (which & JOIN) { join(0); join(1); }
  for (uint32_t q = 0; q < 2; q++) {
    if (which & STREAM) { stream(q, 0); stream(q, 1); }
    if (which & ROW) { row(q, 0); row(q, 1); }
  }
}

static const struct { int which; const char *what, *from, *to; } fault[] = {
  {JOIN, "an open ticket is not closed for a new wait", "if (h != hw && req->ev[h] > b->wait_sync.ev[h]) return FLUSH_CROSS_WAIT;", "if (h != hw && h != 2u && req->ev[h] > b->wait_sync.ev[h]) return FLUSH_CROSS_WAIT;"},
  {STREAM, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {ROW, "work does not wait for uploads", "  hwsync_merge(&req, &ms);\n  if (has_rt) {", "  if (has_rt) {"},
  {ROW, "the first row does not bring back an early upload", "    promote_ds_early_hw2_locked(e, 0);\n  }\n", "  }\n"},
  {JOIN, "an early upload is left out although a row shows its texture", "else if (shown_by_row(ci)) {", "else if (0 && shown_by_row(ci)) {"},
  {STREAM, "an early upload is left out although a row shows its texture", "else if (shown_by_row(ci)) {", "else if (0 && shown_by_row(ci)) {"},
  {ROW, "an early upload is left out although a row shows its texture", "else if (shown_by_row(ci)) {", "else if (0 && shown_by_row(ci)) {"},
};
static int neg(const char *dir, const char *compile) {
  int missed = 0;
  char *s = read_source("src/exec/exec.c");
  for (uint32_t k = 0; k < sizeof fault / sizeof *fault; k++) {
    char path[1024], cmd[4096];
    const char *of = fault[k].which == JOIN ? "open ticket" : fault[k].which == STREAM ? "one list" : "row";
    char *at = strstr(s, fault[k].from);
    if (!at || strstr(at + 1, fault[k].from)) { printf("NOT PLANTED %s: %s\n", of, fault[k].what); missed++; continue; }
    snprintf(path, sizeof path, "%s/slot_more_%u.c", dir, k);
    FILE *f = fopen(path, "w"); assert(f);
    fwrite(s, 1, (size_t)(at - s), f); fputs(fault[k].to, f); fputs(at + strlen(fault[k].from), f); fclose(f);
    snprintf(cmd, sizeof cmd, "%s %s -o %s/slot_more_%u", compile, path, dir, k);
    if (system(cmd)) { printf("DOES NOT BUILD %s: %s\n", of, fault[k].what); missed++; continue; }
    snprintf(cmd, sizeof cmd, "%s/slot_more_%u %d > %s/slot_more_%u.txt 2>&1", dir, k, fault[k].which, dir, k);
    const int rc = system(cmd), found = WIFEXITED(rc) && WEXITSTATUS(rc) == 1;   // 1: a check failed; an assert or a crash is no catch
    printf("%s %s: %s\n", found ? "caught" : "MISSED", of, fault[k].what);
    missed += !found;
  }
  free(s);
  return missed != 0;
}
int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3]);
  cases(argc == 2 ? atoi(argv[1]) : JOIN | STREAM | ROW);
  printf("slot_order_more %s\n", bad ? "FAIL" : "ok");
  return bad != 0;
}
