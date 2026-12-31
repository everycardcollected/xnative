// [PUB_WHY], why a descriptor's row could not be staged, and how long the writer waited then (exec.c). CPU only, on the mock
// device of test_exec_async_compute.c, which refuses with the reason it is told. The device's own reasons: test_tm_frames, copied-while-read.
// test_pub_why every case
// test_pub_why --neg DIR COMPILE [FROM] plants faults in copies of exec.c and xn_pub_tex.h, from number FROM on; each must be caught
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include "xn_pub_tex.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
typedef struct { MockDev *d; Exec *e; _Atomic int stop; uint32_t told; } Ender;
static void end_all(Ender *x) {
  pthread_mutex_lock(&x->d->mu); const uint32_t n = x->d->nlog; pthread_mutex_unlock(&x->d->mu);
  while (x->told < n) execTicketEnded(x->e, ++x->told, 0, NULL, 0, 0);
}
static void *later(void *a) { Ender *x = a; usleep(20000); while (!atomic_load(&x->stop)) { end_all(x); usleep(1000); } return NULL; }
void upload(Exec *e, ExecHandle t);
void upload(Exec *e, ExecHandle t) { const ExecConvert j = {.texture = t, .va = 0x8010000000ull + t * 0x10000ull, .bytes = 4096}; execConvertMaintRevive(e, &j, 1); }
__attribute__((noinline)) int from_view(Exec *e, ExecHandle t);
__attribute__((noinline)) int from_view(Exec *e, ExecHandle t) { const int r = execWaitTexPublication(e, t); __asm__ volatile(""); return r; }
__attribute__((noinline)) int from_copy(Exec *e, ExecHandle t);
__attribute__((noinline)) int from_copy(Exec *e, ExecHandle t) { const int r = execWaitTexPublication(e, t); __asm__ volatile("nop"); return r; }

typedef struct { Exec *e; ExecHandle t; _Atomic int done; } Writer;
static void *writes(void *a) { Writer *w = a; (void)execWaitTexPublication(w->e, w->t); atomic_store(&w->done, 1); return NULL; }
// The work that may read the row is held by a wait, and its signal comes only when the descriptor has been written: the writer's wait has to
// end by the upload. writes_too: held work also writes the bytes the upload reads. An exec of its own, so that the counts above stay.
static void held_reader(int writes_too) {
  MockDev *d = calloc(1, sizeof *d);
  Exec *e = make_exec(d, 1, 1);
  const ExecHandle pipe = make_compute_pipe(e), t = up_tex(e);
  Ender x = {.d = d, .e = e};
  static uint64_t cell;
  static SimpleStream s;
  static struct { ExecStream s; ExecOp op; ExecCopy c; } w;
  cell = 0;
  ExecFence *f = execFence(e, &cell);
  const uint64_t shown = execArrivalEpoch(e) + 1;
  execWait(e, 0, f, 1);
  init_disp_stream(&s, pipe);
  assert(execSubmit(e, 0, &s.s));
  if (writes_too) {
    memset(&w, 0, sizeof w);
    w.op = (ExecOp){EXEC_OP_COPY, 0};
    w.c = (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = 0x8010000000ull + t * 0x10000ull, .bytes = 4096};
    w.s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &w.op, .ncopies = 1, .copies = &w.c};
    assert(execSubmit(e, 0, &w.s));
  }
  upload(e, t);
  CHECK(!execStageViewRowForUpload(e, t, 30, 1, 5, 1, shown) && t_exec_stage.why == EXEC_NS_IN_USE, "held work may read the row, and it was staged");
  pthread_t th, wr;
  Writer who = {.e = e, .t = t};
  assert(!pthread_create(&th, NULL, later, &x) && !pthread_create(&wr, NULL, writes, &who));
  for (int i = 0; i < 3000 && !atomic_load(&who.done); i++) usleep(1000);
  CHECK(atomic_load(&who.done), "the writer waits for held work whose signal comes only after its write%s", writes_too ? ", which writes what the upload reads" : "");
  execFenceSet(f, 1);
  pthread_join(wr, NULL);
  execDrain(e);
  atomic_store(&x.stop, 1); pthread_join(th, NULL);
  execDestroy(e);
  free(d);
}
static Exec *put_to; static SimpleStream put_s[2]; static int nput;
static void puts_work(MockDev *d) { (void)d; assert(execSubmit(put_to, 0, &put_s[nput++].s)); }
static void cases(const char *me) {
  char path[1024], line[1024];
  snprintf(path, sizeof path, "%s.log_XXXXXX", me);   // beside the program
  const int fd = mkstemp(path), old = dup(2);
  assert(fd >= 0 && old >= 0);
  fflush(stderr); dup2(fd, 2);
  MockDev *d = calloc(1, sizeof *d);
  static SimpleStream s[8];
  setenv("XNATIVE_MEMGATE", "1", 1);
  Exec *e = make_exec(d, 1, 1);
  const ExecHandle pipe = make_compute_pipe(e);
  Ender x = {.d = d, .e = e};
  // Refused, by both callers, with a texture, an empty view and unreadable words in the slot. The last one waits without having asked.
  static const struct { int why, copy; uint32_t row, gen; } c[5] = {{EXEC_NS_OTHER_OLD, 1, 5, 2}, {EXEC_NS_OTHER_OLD, 1, 6, 1}, {EXEC_NS_TYPE, 0, 0, 0}, {EXEC_NS_NEW_PATCH, 1, 0, 1}, {EXEC_NS_NONE, 1, 0, 0}};
  for (uint32_t k = 0; k < 5; k++) {
    init_disp_stream(&s[k], pipe);
    const ExecHandle t = up_tex(e);
    assert(execSubmit(e, 0, &s[k].s));
    upload(e, t);
    d->stage_says = (ExecStageSaid){.why = (uint8_t)c[k].why};
    if (c[k].why) assert(!execStageViewRowForUpload(e, t, 20 + k, 1, c[k].row, c[k].gen, 0));
    pthread_t th;
    atomic_store(&x.stop, 0);
    assert(!pthread_create(&th, NULL, later, &x));
    const int waited = c[k].copy ? from_copy(e, t) : from_view(e, t);
    CHECK(waited == 1, "case %u did not wait", k);
    execDrain(e);
    atomic_store(&x.stop, 1); pthread_join(th, NULL);
    CHECK(!(c[k].copy ? from_copy(e, t) : from_view(e, t)), "case %u waits with nothing queued", k);   // counted as no wait
  }
  // A row that is in a slot since before work that has not ended is not staged: its writer waits, and that is counted apart. One that is
  // in none is staged, and so is one that went into a slot after the newest work, and any when the work has ended.
  const ExecHandle t = up_tex(e);
  const uint64_t before = execArrivalEpoch(e) + 1;
  d->stage_says = (ExecStageSaid){0};
  init_disp_stream(&s[5], pipe);
  execGate(e, 1);                                      // the work is queued; below it runs
  assert(execSubmit(e, 0, &s[5].s));
  upload(e, t);
  CHECK(!execStageViewRowForUpload(e, t, 30, 1, 5, 1, before) && t_exec_stage.why == EXEC_NS_IN_USE, "queued work may read the row, and it was staged");
  CHECK(execStageViewRowForUpload(e, t, 31, 1, 5, 1, 0), "a row that is in no slot was not staged");
  CHECK(execStageViewRowForUpload(e, t, 31, 1, 5, 1, execArrivalEpoch(e) + 1), "a row newer than all work was not staged");
  execGate(e, 0);
  const uint32_t want = d->nlog + 1;
  (void)wait_log_count_timeout(d, want, 2000);
  CHECK(!execStageViewRowForUpload(e, t, 30, 1, 5, 1, before) && t_exec_stage.why == EXEC_NS_IN_USE, "running work may read the row, and it was staged");
  pthread_t th;
  atomic_store(&x.stop, 0);
  assert(!pthread_create(&th, NULL, later, &x));
  CHECK(from_copy(e, t) == 1, "the writer did not wait for the work that may read the row");
  execDrain(e);
  atomic_store(&x.stop, 1); pthread_join(th, NULL);
  CHECK(execStageViewRowForUpload(e, t, 30, 1, 0, 0, before), "all work has ended, and the row was not staged");
  // Another thread hands work over while the row is staged, twice; the second time the row had been staged before.
  put_to = e; d->stage_does = puts_work;
  for (int k = 0; k < 2; k++) {
    init_disp_stream(&put_s[k], pipe);
    d->stage_says.again = (uint8_t)k;
    atomic_store(&x.stop, 0);
    CHECK(execStageViewRowForUpload(e, t, 30, 1, 5, 1, before), "row not staged, %d", k);
    assert(!pthread_create(&th, NULL, later, &x));
    execDrain(e);
    atomic_store(&x.stop, 1); pthread_join(th, NULL);
  }
  d->stage_does = NULL;
  d->stage_says = (ExecStageSaid){0};
  execDestroy(e);
  fflush(stderr); dup2(old, 2); close(old);
  FILE *f = fopen(path, "r");
  int copy_other = 0, not_asked = 0, copy_patch = 0, in_use = 0, view_type = 0, lines = 0, sum = 0, named = 0, had = 0;
  while (f && fgets(line, sizeof line, f)) {
    if (!strstr(line, "[PUB_WHY]")) continue;
    char *p; unsigned long long n = 0, v[6]; double ms = 0, most = 0;
    if (strstr(line, "may be in use")) { named++; continue; }
    if ((p = strstr(line, "rows staged over"))) {
      sum = sscanf(p, "rows staged over a texture=%llu, over an empty view=%llu, over unreadable words=%llu; of all these possibly in use=%llu, certainly in a slot before=%llu; no wait after a refusal=%llu", v, v + 1, v + 2, v + 3, v + 4, v + 5) == 6 &&
            v[0] == 4 && v[1] == 1 && v[2] == 0 && v[3] == 2 && v[4] == 1 && v[5] == 5;
      if (!sum) printf("  %s", line);
      continue;
    }
    if (!(p = strstr(line, " n=")) || sscanf(p, " n=%llu ms=%lf most_ms=%lf", &n, &ms, &most) != 3) continue;
    lines++;
    const int copy = strstr(line, "from=from_copy") != NULL;
    if (strstr(line, "with another old texture")) copy_other = copy && n == 2 && ms >= 30 && ms < 4000 && most >= 15 && most < ms;
    if (strstr(line, "change back has not ended")) copy_patch = copy && n == 1 && strstr(line, "the new row's") != NULL;
    if (strstr(line, "may have the new row in use")) in_use = copy && n == 1 && ms >= 15;
    if (strstr(line, "not asked")) not_asked = copy && n == 1;
    if (strstr(line, "another type")) view_type = !copy && n == 1;
    had += (strstr(line, "slot had a texture") && copy && n == 4) || (strstr(line, "slot had an empty view") && !copy && n == 1) || (strstr(line, "slot had words") && copy && n == 1);
  }
  if (f) fclose(f);
  close(fd); unlink(path);
  CHECK(copy_other, "another old texture: from the copy, 2 waits of about 20 ms");
  CHECK(copy_patch, "the new row's change back: from the copy, 1 wait");
  CHECK(in_use, "a row that may be in use: from the copy, 1 wait");
  CHECK(not_asked, "a wait without a refusal before it: 1 from the copy");
  CHECK(view_type, "another type: from the view, 1 wait");
  CHECK(had == 3 && lines == 8, "what the slots had: %d right, %d lines", had, lines);
  CHECK(sum, "the sums of the staged rows");
  CHECK(named == 1, "a texture that may be in use is named once: %d", named);
  free(d);
}
// [PUB_TEX]: one line for each wait, printed at the end. The old row's change waits at first, has a ticket after a while and ends before the
// upload does; in the second wait it had ended long before and nothing more is heard of it.
// What the slot's old row shows when the wait begins (xnRowNow): table, own texture 7, older one 9.
static void row_shows(void) {
  static const struct { const char *what; XnRowKnown r; uint64_t ended, newest; XnRowNow want; } c[] = {
    {"staged, no work since", {.own = 7, .shows = 9, .staged = 1, .shows_first = 2, .first = 1, .staged_at = 50}, 10, 50, {9, 2, 0}},
    {"staged, work since", {.own = 7, .shows = 9, .staged = 1, .shows_first = 2, .first = 1, .staged_at = 50}, 10, 51, {9, 2, 1}},
    {"staged over its own texture", {.own = 7, .shows = 7, .staged = 1, .shows_first = 3, .first = 1, .staged_at = 50}, 10, 51, {7, 3, 1}},
    {"staged over the empty view", {.own = 7, .staged = 1, .shows_first = 2, .first = 1, .staged_at = 50}, 10, 51, {0, XN_LEVEL_NONE, 1}},
    {"its change is with the GPU", {.own = 7, .shows = 9, .stage_ticket = 11, .shows_first = 2, .first = 1, .staged_at = 50}, 10, 60, {9, 2, 1}},
    {"its change has ended", {.own = 7, .shows = 9, .stage_ticket = 10, .shows_first = 2, .first = 1, .staged_at = 50}, 10, 60, {7, 1, -1}},
    {"its levels change", {.own = 7, .first = 1, .first_was = 4, .first_at = 11}, 10, 60, {7, 4, -1}},
    {"its levels have changed", {.own = 7, .first = 1, .first_was = 4, .first_at = 10}, 10, 60, {7, 1, -1}},
    {"there is no old row", {.first = XN_LEVEL_NONE}, 10, 60, {0, XN_LEVEL_NONE, -1}}};
  for (uint32_t k = 0; k < sizeof c / sizeof *c; k++) {
    const XnRowNow n = xnRowNow(&c[k].r, c[k].ended, c[k].newest);
    CHECK(n.tex == c[k].want.tex && n.first == c[k].want.first && n.since == c[k].want.since, "%s: shows texture %u from level %u, work since %d", c[k].what, n.tex, n.first, n.since);
  }
}
// Which waits could go: the conditions of reasons 1 and 3, each broken alone.
static void rows_met(void) {
#define PAIR(...) {.known = 1, .by_level = 1, .step = XN_STEP_EQUAL, .channels = 1, .old_level = 2, .new_level = 1, .old_end = 9, .new_end = 9, .old_slices = 6, .new_slices = 6, __VA_ARGS__}
#define SAYS(w, ...) {.why = w, .old_tex = 7, .new_tex = 7, .pair = PAIR(__VA_ARGS__)}
  _Pragma("clang diagnostic push") _Pragma("clang diagnostic ignored \"-Winitializer-overrides\"")
  static const struct { const char *what; ExecStageSaid s; int met; } c[] = {
    {"in step, finer", SAYS(EXEC_NS_OLD_CHANGES, .old_staged = 0), 1}, {"in step, the same level", SAYS(EXEC_NS_OLD_CHANGES, .new_level = 2), 1},
    {"coarser", SAYS(EXEC_NS_OLD_CHANGES, .new_level = 3), 0}, {"made after the change", SAYS(EXEC_NS_OLD_CHANGES, .step = XN_STEP_NEVER), 0},
    {"changed before it", SAYS(EXEC_NS_OLD_CHANGES, .step = XN_STEP_OLDER), 0}, {"changed after it", SAYS(EXEC_NS_OLD_CHANGES, .step = XN_STEP_NEWER), 0},
    {"not kept by level", SAYS(EXEC_NS_OLD_CHANGES, .by_level = 0), 0}, {"the old row is staged", SAYS(EXEC_NS_OLD_CHANGES, .old_staged = 1), 0},
    {"other channels", SAYS(EXEC_NS_OLD_CHANGES, .channels = 0), 0}, {"another first slice", SAYS(EXEC_NS_OLD_CHANGES, .new_slice = 1), 0}, {"fewer slices", SAYS(EXEC_NS_OLD_CHANGES, .new_slices = 1), 0},
    {"another texture", {.why = EXEC_NS_OLD_CHANGES, .old_tex = 9, .new_tex = 7, .pair = PAIR(.old_staged = 0)}, 0}, {"nothing known", {.why = EXEC_NS_OLD_CHANGES}, 0},
    {"ends earlier", SAYS(EXEC_NS_OLD_CHANGES, .new_end = 8), 0}, {"ends later", SAYS(EXEC_NS_OLD_CHANGES, .old_end = 8), 1},
    {"staged, work since", SAYS(EXEC_NS_OLD_STAGED, .old_staged = 1, .step = XN_STEP_NEVER), 1}, {"staged, not by level, finer", SAYS(EXEC_NS_OLD_STAGED, .old_staged = 1, .by_level = 0), 0},
    {"staged, not by level, the same levels", SAYS(EXEC_NS_OLD_STAGED, .old_staged = 1, .by_level = 0, .new_level = 2), 1}, {"staged, coarser", SAYS(EXEC_NS_OLD_STAGED, .old_staged = 1, .new_level = 3), 0},
    {"own row new, the shared one in step", {.why = EXEC_NS_OLD_CHANGES, .old_tex = 7, .new_tex = 7, .pair = PAIR(.step = XN_STEP_NEVER), .shared = PAIR(.old_staged = 0)}, 1},
    {"own row and shared one not in step", {.why = EXEC_NS_OLD_CHANGES, .old_tex = 7, .new_tex = 7, .pair = PAIR(.step = XN_STEP_NEVER), .shared = PAIR(.step = XN_STEP_OLDER)}, 0},
    {"with the GPU", SAYS(EXEC_NS_OLD_PATCH, .old_staged = 0), 0}, {"another reason", SAYS(EXEC_NS_CLASS, .old_staged = 0), 0}};
  _Pragma("clang diagnostic pop")
  for (uint32_t k = 0; k < sizeof c / sizeof *c; k++) CHECK(xnPubMet(&c[k].s) == c[k].met, "reason %d, %s: met %d", xnPubReason(c[k].s.why), c[k].what, xnPubMet(&c[k].s));
}
static struct { MockDev *d; Exec *e; } row_of;
static SimpleStream put_more;
static void *row_changes(void *a) {
  (void)a;
  usleep(30000);
  atomic_store(&row_of.d->row_ticket, 2);
  assert(execSubmit(row_of.e, 0, &put_more.s));        // another thread's work during the wait
  for (uint32_t k = 1; k < 3; k++) { execTicketEnded(row_of.e, k, 0, NULL, 0, 0); usleep(30000); }   // three works are running
  end_all(&(Ender){.d = row_of.d, .e = row_of.e, .told = 2});
  return NULL;
}
static void tex_lines(const char *self) {
  char path[1024], line[2048];
  snprintf(path, sizeof path, "%s.tex.%d.txt", self, (int)getpid());
  const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600), old = dup(2);
  assert(fd >= 0 && old >= 0);
  fflush(stderr); dup2(fd, 2);
  MockDev *d = calloc(1, sizeof *d);
  static SimpleStream s[4];
  setenv("XNATIVE_MEMGATE", "1", 1);
  Exec *e = make_exec(d, 1, 1);
  const ExecHandle pipe = make_compute_pipe(e), t = up_tex(e), was = up_tex(e);
  for (uint32_t k = 0; k < 3; k++) {
    init_disp_stream(&s[k], pipe);
    assert(execSubmit(e, 0, &s[k].s));
    CHECK(wait_log_count_timeout(d, k + 1, 2000), "work %u did not start", k);
  }
  upload(e, t);
  atomic_store(&d->row_ticket, UINT64_MAX);
  d->stage_says = (ExecStageSaid){.shared = {.known = 1, .step = XN_STEP_NEWER}};
  CHECK(!execStageViewRowForUpload(e, t, 30, 1, 5, 1, 1), "the shared row was not refused");   // work may have it in use
  d->stage_says = (ExecStageSaid){.why = EXEC_NS_OLD_STAGED, .old_tex = was, .new_tex = t, .now = {t, 3, 1}, .to_first = 2, .new_first = 1, .pair = {.known = 1, .step = XN_STEP_OLDER, .old_level = 2, .old_slices = 6, .new_slice = 4, .new_slices = 1}};
  CHECK(!execStageViewRowForUpload(e, t, 31, 1, 5, 1, 0), "the slot's own row was not refused");
  row_of.d = d; row_of.e = e;
  init_disp_stream(&put_more, pipe);
  pthread_t th;
  assert(!pthread_create(&th, NULL, row_changes, NULL));
  CHECK(from_view(e, t) == 1, "no wait");
  pthread_join(th, NULL);
  execDrain(e);
  init_disp_stream(&s[3], pipe);
  assert(execSubmit(e, 0, &s[3].s));
  upload(e, t);
  d->stage_says = (ExecStageSaid){.why = EXEC_NS_OLD_CHANGES, .old_tex = t, .old_at = 2, .new_tex = t, .now = {was, 0, -1}, .to_first = XN_LEVEL_NONE, .pair = {.known = 1, .by_level = 1, .step = XN_STEP_EQUAL, .channels = 1}};
  CHECK(!execStageViewRowForUpload(e, t, 30, 1, 5, 1, 0), "the row was not refused");
  Ender x = {.d = d, .e = e, .told = execEnded(e) > UINT32_MAX ? 0 : (uint32_t)execEnded(e)};
  assert(!pthread_create(&th, NULL, later, &x));
  CHECK(from_view(e, t) == 1, "no second wait");
  execDrain(e);
  atomic_store(&x.stop, 1); pthread_join(th, NULL);
  execDestroy(e);
  fflush(stderr); dup2(old, 2); close(old);
  FILE *f = fopen(path, "r");
  int n = 0, sum = 0, by = 0;
  while (f && fgets(line, sizeof line, f)) {
    if (!strstr(line, "[PUB_TEX]")) continue;
    sum += strstr(line, "waits=2, left out=0") != NULL;
    unsigned reason, waits, met; double all_ms, met_ms; const char *at = strstr(line, ": reason "), *of = strstr(line, ": waits="), *so = strstr(line, "met: waits=");
    if (at && of && so && sscanf(at, ": reason %u", &reason) == 1 && sscanf(of, ": waits=%u ms=%lf", &waits, &all_ms) == 2 && sscanf(so, "met: waits=%u ms=%lf", &met, &met_ms) == 2)
      by += reason == 2 ? !waits && !met : waits == 1 && all_ms > 5 && met == (reason == 3) && (reason == 3 ? met_ms == all_ms : met_ms == 0);
    char *p = strstr(line, " ms="), *q = strstr(line, " row_first="), *b = strstr(line, "| new: tex="), *a = strstr(line, "| old: tex=");
    double ms, first, ended; unsigned why, tried, h, was_h;
    if (!p || !q || !a || !b) continue;
    const int read = sscanf(p, " ms=%lf from=%*u why=%u first_why=%u", &ms, &why, &tried) == 3 && sscanf(q, " row_first=%lf row_ended=%lf", &first, &ended) == 2 && sscanf(b, "| new: tex=%u", &h) == 1 && sscanf(a, "| old: tex=%u", &was_h) == 1;
    const int right = read && h == t && was_h == (n ? t : was) && ms > 5 &&
                      (n ? why == EXEC_NS_OLD_CHANGES && !tried && first < 0 && ended < 0 : why == EXEC_NS_OLD_STAGED && tried == EXEC_NS_IN_USE && first > 20 && ended > first + 15 && ended + 15 < ms);
    CHECK(right, "line %d: %s", n, line);
    static const char *const shows[2] = {" old_row_shows=this old_first=3 old_to=2 new_first=1 work_since=1 work_meanwhile=", " old_row_shows=another old_first=0 old_to=-1 new_first=0 work_since=-1 work_meanwhile=0 "};
    const char *w = n < 2 ? strstr(line, shows[n]) : NULL;
    CHECK(strstr(line, n ? " new_row_changed=equal old_view=0-0:0+0 new_view=0-0:0+0 channels=same shared_row_changed=- met=1 " : " new_row_changed=older old_view=2-0:0+6 new_view=0-0:4+1 channels=other shared_row_changed=newer met=0 "), "the two rows, line %d: %s", n, line);
    CHECK(w && (n || atoi(w + strlen(shows[0])) > 0), "what the old row shows, line %d: %s", n, line);
    n++;
  }
  if (f) fclose(f);
  close(fd); unlink(path);
  CHECK(n == 2 && sum == 1 && by == 3, "%d lines of waits, %d sums, %d right by reason", n, sum, by);
  free(d);
}
typedef struct { const char *what, *from, *to; int head; } Fault;   // head: in xn_pub_tex.h, else in exec.c
static const Fault fault[] = {
  {"the wait forgets the reason", "e->pub_why[who][said.why].n++;", "e->pub_why[who][0].n++;", 0},
  {"the reason stays for the next wait", "  if (publish) t_exec_stage = (ExecStageSaid){0};\n", "  if (publish) t_exec_stage.why = EXEC_NS_CLASS;\n", 0},
  {"all callers in one place", "e->pub_old[who][said.old].n++;", "e->pub_old[0][said.old].n++;", 0},
  {"unreadable words count as an empty view", "old_gen ? EXEC_OLD_UNREAD : EXEC_OLD_EMPTY", "EXEC_OLD_EMPTY", 0},
  {"MEM-64: a row that may be in use is staged", "  int ok = !used && e->dev.stage", "  int ok = e->dev.stage", 0},
  {"MEM-64: a row in no slot is not staged", "if (!shown || e->newest_bind < shown) return 0;", "if (e->newest_bind < shown) return 0;", 0},
  {"work older than the row counts", "if (!shown || e->newest_bind < shown) return 0;", "if (!shown) return 0;", 0},
  {"only queued work counts", "return e->last_bind_arrival || e->last_bind_ticket > e->ended;", "return e->last_bind_arrival != 0;", 0},
  {"work that has ended counts", "return e->last_bind_arrival || e->last_bind_ticket > e->ended;", "return 1;", 0},
  {"rows staged before are not told apart", "e->pub_used[1] += said.again;", "e->pub_used[1]++;", 0},
  {"held work holds up everything", "e->n.waits_held++; continue; }", "e->n.waits_held++; return NULL; }", 0},
  {"a texture is named again and again", "e->pub_tex[k] != upload", "1", 0},
  {"PUB_TEX: an old change counts for the new one", "(at == said->old_at && at <= p->ended_from)", "0", 0},
  {"PUB_TEX: a ticket counts as ended when it is known", "if (*row_at <= e->ended) p->row_ended", "p->row_ended", 0},
  {"PUB_TEX: the try with a row of its own is not seen", "t_exec_stage.first_why = before.why;", "t_exec_stage.first_why = 0;", 0},
  {"PUB_TEX: work of other threads is not counted", "    newest = e->newest_bind;", "    newest = e->newest_bind + 1;", 0},
  {"PUB_TEX: a row stands for the older texture for ever", "r->staged || r->stage_ticket > ended", "r->staged || r->stage_ticket", 1},
  {"PUB_TEX: a row shows its own texture as soon as its change has a ticket", "r->staged || r->stage_ticket > ended", "r->staged", 1},
  {"PUB_TEX: new levels count as shown before their ticket has ended", "r->first_at > ended ? r->first_was : r->first", "r->first", 1},
  {"PUB_TEX: old work counts as work since", "newest > r->staged_at", "newest >= r->staged_at", 1},
  {"PUB_TEX: a row that is not in step counts as met", " && p->step == XN_STEP_EQUAL", "", 1},
  {"PUB_TEX: softer levels count as met", "p->new_level > p->old_level", "0", 1},
  {"PUB_TEX: fewer levels at the end count as met", "p->new_end < p->old_end", "0", 1},
  {"PUB_TEX: other levels count as met for a texture that is not kept by level", "(p->by_level || (p->new_level", "(1 || (p->new_level", 1},
  {"PUB_TEX: other slices count as met", "p->old_slices != p->new_slices", "0", 1},
  {"PUB_TEX: another texture counts as met", "s->new_tex != s->old_tex", "0", 1},
  {"PUB_TEX: a staged old row counts as met for reason 3", "p->by_level && !p->old_staged", "p->by_level", 1},
  {"PUB_TEX: all waits count as met in the sum", "sum[about - 1].met_ms += met ? ms : 0", "sum[about - 1].met_ms += ms", 0},
  {"PUB_TEX: the shared row is not looked at", "r == 3 && s->shared.known ?", "0 ?", 1},
  {"PUB_TEX: the shared row's pair is lost", "t_exec_stage.shared = before.pair;", "", 0},
  {"PUB_TEX: this and another are mixed up", "p->now.tex == p->new_tex ? \"this\"", "p->now.tex != p->new_tex ? \"this\"", 1},
};
static int neg(const char *dir, const char *compile, uint32_t first) {
  int missed = 0;
  char *const src = read_source("src/exec/exec.c"), *const head = read_source("src/exec/xn_pub_tex.h");
  for (uint32_t k = first; k < sizeof fault / sizeof *fault; k++) {
    char path[1024], cmd[4096];
    const char *s = fault[k].head ? head : src;
    const char *at = strstr(s, fault[k].from);
    if (!at || strstr(at + 1, fault[k].from)) { printf("NOT PLANTED %s\n", fault[k].what); missed++; continue; }
    // A copy of the header beside the copy of exec.c, in a folder of its own, is found before the right one.
    snprintf(cmd, sizeof cmd, "%s/pub_why_%u.d", dir, k); (void)mkdir(cmd, 0755);
    snprintf(path, sizeof path, "%s/pub_why_%u.d/%s", dir, k, fault[k].head ? "xn_pub_tex.h" : "exec.c");
    FILE *f = fopen(path, "w"); assert(f);
    fwrite(s, 1, (size_t)(at - s), f); fputs(fault[k].to, f); fputs(at + strlen(fault[k].from), f); fclose(f);
    if (fault[k].head) {                               // exec.c finds the header beside itself first
      snprintf(path, sizeof path, "%s/pub_why_%u.d/exec.c", dir, k);
      f = fopen(path, "w"); assert(f); fputs(src, f); fclose(f);
    }
    snprintf(cmd, sizeof cmd, "%s -iquote %s/pub_why_%u.d %s -o %s/pub_why_%u", compile, dir, k, path, dir, k);
    if (system(cmd)) { printf("DOES NOT BUILD %s\n", fault[k].what); missed++; continue; }
    snprintf(cmd, sizeof cmd, "%s/pub_why_%u > /dev/null 2>&1", dir, k);
    const int rc = system(cmd), found = WIFEXITED(rc) && WEXITSTATUS(rc) == 1;
    printf("%s %s\n", found ? "caught" : "MISSED", fault[k].what);
    missed += !found;
  }
  free(src); free(head);
  return missed != 0;
}
int main(int argc, char **argv) {
  if (argc >= 4 && !strcmp(argv[1], "--neg")) return neg(argv[2], argv[3], argc > 4 ? (uint32_t)atoi(argv[4]) : 0);
  cases(argv[0]);
  held_reader(0);
  held_reader(1);
  row_shows();
  rows_met();
  tex_lines(argv[0]);
  printf("[PUB_WHY] %s\n", bad ? "FAIL" : "ok");
  return bad != 0;
}
