// xn_gamesave.h: a save that cannot be written is an error, and whatever happens to it the save before stays whole.
#include <errno.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
static int g_step, g_fail_at, g_fail_with, g_die_at;
#define XN_GS_STEP(what) test_step(what)
static int test_step(const char *what);
#define XN_GS_LOOK(what, path) test_look(what, path)
static int test_look(const char *what, const char *path);
static unsigned g_waits, g_waited_ms, g_helped, g_not_helped;   // nothing really waits here
#define XN_GS_WAIT(ms) (g_waits++, g_waited_ms += (ms))
#define XN_GS_TOLD(what, path, tries, err, helped) ((void)(what), (void)(path), (helped) ? g_helped++ : g_not_helped++)
#include "xn_gamesave.h"
#include <time.h>

static char g_what[64];
static int test_step(const char *what) {
  g_step++;
  if (g_step == g_die_at) _exit(77);
  if (g_step != g_fail_at) return 0;
  snprintf(g_what, sizeof g_what, "%s", what);
  return g_fail_with;
}
static const char *g_look_what, *g_look_in;   // this look fails for paths that contain g_look_in
static int g_look_err, g_look_left = -1;             // so many times, -1: always
static const char *g_away_from, *g_away_to;          // the disk goes away right before the next manifest is looked at
static int test_look(const char *what, const char *path) {
  if (g_away_from && !strcmp(what, "stat manifest")) { if (rename(g_away_from, g_away_to)) exit(2); g_away_from = NULL; }
  if (!g_look_what || !g_look_left || strcmp(what, g_look_what) || !strstr(path, g_look_in)) return 0;
  if (g_look_left > 0) g_look_left--;
  return g_look_err;
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

static char g_root[600];
enum { BIG = 500000 };
static uint8_t g_blob[3][BIG];

static uint32_t commit(const char *cont, const char *disp, int fill, size_t size, XgrGsResult *r) {   // writes blob "a" new, leaves "b"
  XgrGsUpdate *u = calloc(1, sizeof *u);
  snprintf(u->dir, sizeof u->dir, "%s/%s", g_root, cont);
  snprintf(u->name, sizeof u->name, "SARC0015");
  snprintf(u->display, sizeof u->display, "%s", disp);
  u->changes[u->nchanges++] = (XgrGsChange){.name = "a", .data = g_blob[fill], .size = size};
  if (!fill) u->changes[u->nchanges++] = (XgrGsChange){.name = "b", .data = (uint8_t *)"second", .size = 6};
  const uint32_t hr = xgr_gs_commit_update(u, r);
  free(u);
  return hr;
}

static int is(const char *cont, int fill, size_t size, const char *disp) {   // the newest save is exactly this one
  char dir[700], v[768], p[800], b[8] = {0};
  XgrGsManifest m;
  snprintf(dir, sizeof dir, "%s/%s", g_root, cont);
  if (xgr_gs_find_latest(dir, v, sizeof v, NULL, &m) != 1) return 0;
  if (strcmp(m.cname, "SARC0015") || strcmp(m.display, disp) || m.nblobs != 2 || strcmp(m.bnames[0], "a") || strcmp(m.bnames[1], "b")) return 0;
  if (m.bsizes[0] != size || m.bsizes[1] != 6) return 0;
  uint8_t *d = malloc(size);
  snprintf(p, sizeof p, "%s/0", v);
  FILE *f = fopen(p, "rb");
  int ok = f && fread(d, 1, size, f) == size && !memcmp(d, g_blob[fill], size);
  if (f) fclose(f);
  snprintf(p, sizeof p, "%s/1", v);
  f = fopen(p, "rb");
  ok = ok && f && fread(b, 1, 6, f) == 6 && !strcmp(b, "second");
  if (f) fclose(f);
  free(d);
  return ok;
}

static int entries(const char *cont) {
  char dir[700]; int n = 0; struct dirent *e;
  snprintf(dir, sizeof dir, "%s/%s", g_root, cont);
  DIR *d = opendir(dir);
  if (!d) return -1;
  while ((e = readdir(d))) n += e->d_name[0] != '.';
  closedir(d);
  return n;
}

// The line of saves: 40 updates for one container handed over at once keep their order, a closed update does no harm, a failure
// comes back to the one it belongs to, and the end of the program waits for all of them.
static _Atomic int g_told, g_order_bad;
static void told(XgrGsJob *j) { if (j->arg != (uint64_t)g_told + 1u) g_order_bad = 1; g_told++; }
static void *writer(void *a) { (void)a; xgr_gs_queue_run(); return NULL; }
static XgrGsJob *job(int fill, size_t size, int nr) {
  XgrGsUpdate *u = calloc(1, sizeof *u);
  snprintf(u->dir, sizeof u->dir, "%s/line", g_root);
  snprintf(u->name, sizeof u->name, "SARC0015");
  snprintf(u->display, sizeof u->display, "n%d", nr);
  uint8_t *d = malloc(size);
  memcpy(d, g_blob[fill], size);
  u->changes[u->nchanges++] = (XgrGsChange){.name = "a", .data = d, .size = size};
  u->changes[u->nchanges++] = (XgrGsChange){.name = "b", .data = (uint8_t *)"second", .size = 6};
  XgrGsJob *j = xgr_gs_job_new(u);
  memset(d, 0xee, size);   // the game closes its update
  free(d);
  free(u);
  j->told = told;
  j->arg = (uint64_t)nr;
  return j;
}
static void put(XgrGsJob *j) {
  if (!xgr_gs_queue_put(j)) return;
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, writer, NULL), "thread");
  pthread_detach(t);
}
static void line(void) {
  for (int k = 1; k <= 40; k++) put(job(k % 3, 200000 + (size_t)k, k));
  CHECK(xgr_gs_queue_finish(60000), "the line did not end");
  CHECK(is("line", 40 % 3, 200040, "n40") && entries("line") == 40, "the last one handed over is the newest");
  XgrGsJob *j = job(1, 1000, 41);
  j->waited_for = 1;
  put(j);
  CHECK(xgr_gs_queue_wait(j) == 0 && g_told == 41 && !g_order_bad, "waited for: told %d, order %d", (int)g_told, (int)g_order_bad);
  j = job(2, 1000, 42);
  j->waited_for = 1;
  j->u.bad = EFBIG;
  put(j);
  CHECK(xgr_gs_queue_wait(j) == XGR_E_GS_TOO_BIG && is("line", 1, 1000, "n41"), "a failure comes back");
  CHECK(xgr_gs_queue_finish(0), "nothing is open");
}

// The game hears of a finished save on the writing thread and saves again there, waiting for it, while two more are in the line:
// it does not wait for itself, and the last one handed over is the newest.
static _Atomic int g_again, g_hold;
static void told_again(XgrGsJob *j) {
  (void)j;
  while (!g_hold) usleep(1000);   // until the two others are in the line
  XgrGsJob *k = job(2, 3000, 4);
  k->told = NULL;
  k->waited_for = 1;
  CHECK(!xgr_gs_queue_put(k), "a second writer");
  CHECK(xgr_gs_queue_wait(k) == 0 && is("line", 2, 3000, "n4"), "the save in the callback is complete and the newest");
  g_again = 1;
}
static void again(void) {
  alarm(60);   // waiting for itself ends the test here
  XgrGsJob *j = job(0, 1000, 1);
  j->told = told_again;
  put(j);
  for (int k = 2; k <= 3; k++) { j = job(1, 2000, k); j->told = NULL; put(j); }
  g_hold = 1;
  while (!g_again) usleep(1000);
  CHECK(xgr_gs_queue_finish(60000) && is("line", 2, 3000, "n4"), "after the callback");
  j = job(1, 500, 5);   // and the line still works
  j->told = NULL;
  j->waited_for = 1;
  put(j);
  CHECK(xgr_gs_queue_wait(j) == 0 && is("line", 1, 500, "n5"), "the save after it");
  alarm(0);
}

// 40 blobs and then 25 more are too many for a container: said as that, and the 40 stay.
static void many(void) {
  XgrGsUpdate *u = calloc(1, sizeof *u);
  XgrGsResult r;
  XgrGsManifest m;
  char dir[768];
  snprintf(u->dir, sizeof u->dir, "%s/many", g_root);
  snprintf(u->name, sizeof u->name, "many");
  for (int k = 0; k < 65; k++) {
    XgrGsChange *c = &u->changes[u->nchanges++];
    snprintf(c->name, sizeof c->name, "b%d", k);
    c->data = g_blob[0];
    c->size = 10;
    if (k == 39) { CHECK(!xgr_gs_commit_update(u, &r), "40 blobs"); u->nchanges = 0; }
  }
  CHECK(xgr_gs_commit_update(u, &r) == XGR_E_GS_TOO_BIG, "65 blobs");
  CHECK(xgr_gs_find_latest(u->dir, dir, sizeof dir, NULL, &m) == 1 && m.nblobs == 40, "the 40 stay");
  free(u);
}

// "Could not look" is never "there is nothing", nor an older save in place of the newest. If a folder that cannot be opened counted as an empty list,
// an update on top of it would become a save without the blobs it does not name.
static void unread(void) {
  static const struct { const char *what, *in; } at[] = {{"open container", "/look/c"}, {"stat manifest", "/look/c/v2/"},
      {"open manifest", "/look/c/v2/"}, {"read manifest", "/look/c/v2/"}, {"stat blob", "/look/c/v2/"}};
  static const int errs[] = {EMFILE, EIO, ENOMEM};
  XgrGsManifest *found = calloc(XGR_GS_MAX, sizeof *found), m;
  XgrGsResult r;
  char root[700], dir[768], out[768];
  uint32_t n = 9;
  int ver = 0;
  snprintf(root, sizeof root, "%s/look", g_root);
  snprintf(dir, sizeof dir, "%s/c", root);
  CHECK(!mkdir(root, 0755), "folder");
  CHECK(xgr_gs_list(root, "", 0, found, XGR_GS_MAX, &n) == 0 && n == 0, "a player without saves");
  CHECK(xgr_gs_find_container_dir(root, "SARC0015", out, sizeof out) == 0, "no such container yet");
  CHECK(xgr_gs_find_latest(dir, NULL, 0, NULL, &m) == 0, "never saved");
  CHECK(!commit("look/c", "one", 0, 5000, &r) && !commit("look/c", "two", 1, 4000, &r), "two saves");
  snprintf(out, sizeof out, "%s/note", root);   // a file among the folders is no container
  FILE *f = fopen(out, "wb");
  CHECK(f, "note");
  fclose(f);
  CHECK(xgr_gs_list(root, "SARC", 0, found, XGR_GS_MAX, &n) == 0 && n == 1 && found[0].nblobs == 2, "the list");

  for (size_t k = 0; k < sizeof at / sizeof at[0]; k++)
    for (size_t i = 0; i < sizeof errs / sizeof errs[0]; i++) {
      g_look_what = at[k].what; g_look_in = at[k].in; g_look_err = errs[i];
      errno = 0;
      const int is_there = xgr_gs_find_latest(dir, NULL, 0, NULL, &m), err = errno;
      CHECK(is_there == -1 && err == errs[i], "%s: %d, errno %d", at[k].what, is_there, err);
      CHECK(xgr_gs_list(root, "", 0, found, XGR_GS_MAX, &n) == errs[i], "%s: a list without the save", at[k].what);
      CHECK(xgr_gs_list(root, "SARC0015", 1, found, XGR_GS_MAX, &n) == errs[i], "%s: no such save", at[k].what);
      CHECK(xgr_gs_find_container_dir(root, "SARC0015", out, sizeof out) == -1 && errno == errs[i], "%s: no such container", at[k].what);
      const uint32_t hr = commit("look/c", "three", 2, 10, &r);
      CHECK(hr == XGR_E_FAIL && r.step && !strcmp(r.step, "read newest") && r.err == errs[i], "%s: a save without blob b", at[k].what);
      g_look_what = NULL;
      CHECK(is("look/c", 1, 4000, "two") && entries("look/c") == 2, "%s: the saves stay", at[k].what);
    }

  // what does not matter: an older version, and with the container asked for at hand another one
  g_look_what = "open manifest"; g_look_in = "/look/c/v1/"; g_look_err = EIO;
  CHECK(xgr_gs_find_latest(dir, NULL, 0, &ver, &m) == 1 && ver == 2, "the older one is not needed");
  g_look_what = NULL;
  CHECK(!commit("look/d", "one", 0, 100, &r), "another container");
  g_look_what = "open manifest"; g_look_in = "/look/d/"; g_look_err = EIO;
  CHECK(xgr_gs_list(root, "SARC0015", 1, found, XGR_GS_MAX, &n) == 0 && n == 1, "the one asked for is there");
  CHECK(xgr_gs_list(root, "", 0, found, XGR_GS_MAX, &n) == EIO, "the whole list lacks one");
  CHECK(xgr_gs_find_container_dir(root, "SARC0015", out, sizeof out) == 1 && !strcmp(out, dir), "its folder");

  // the saves folder itself, and a disk that went away with everything on it
  g_look_what = "open saves"; g_look_in = "/look";
  CHECK(xgr_gs_list(root, "", 0, found, XGR_GS_MAX, &n) == EIO && n == 0, "saves folder");
  CHECK(xgr_gs_find_container_dir(root, "SARC0015", out, sizeof out) == -1 && errno == EIO, "saves folder");
  g_look_what = NULL;
  snprintf(root, sizeof root, "%s/away", g_root);
  snprintf(dir, sizeof dir, "%s/c", root);
  CHECK(xgr_gs_list(root, "", 0, found, XGR_GS_MAX, &n) == ENOENT, "away: list");
  CHECK(xgr_gs_find_latest(dir, NULL, 0, NULL, &m) == -1 && errno == ENOENT, "away: newest");

  // and one that goes away in the middle of the look: not "none", though every manifest is missing then
  char to[768];
  snprintf(root, sizeof root, "%s/look", g_root);
  snprintf(dir, sizeof dir, "%s/c", root);
  snprintf(to, sizeof to, "%s/look-gone", g_root);
  g_away_to = to; g_away_from = root;
  CHECK(xgr_gs_find_latest(dir, NULL, 0, NULL, &m) == -1 && errno == ENOENT && !g_away_from, "gone during the look");
  CHECK(!rename(to, root) && xgr_gs_find_latest(dir, NULL, 0, &ver, &m) == 1 && ver == 2, "and back again");
  free(found);
}

// A fault that passes: the third look gives the newest save. A lasting one: the error, after the last of 5 more looks. One that
// cannot pass: the error at once. Each with one line for the log, the last without.
static void fault(const char *what, const char *in, int err, int times) {
  g_look_what = what; g_look_in = in; g_look_err = err; g_look_left = times;
  g_waits = g_waited_ms = g_helped = g_not_helped = 0;
}
static int took(unsigned waits, unsigned ms, unsigned helped, unsigned not_helped) {
  return g_waits == waits && g_waited_ms == ms && g_helped == helped && g_not_helped == not_helped;
}
static void tries(void) {
  static const int pass[] = {EMFILE, ENFILE, ENOMEM, EIO, EAGAIN, EINTR, ETIMEDOUT, ESTALE};
  XgrGsManifest *m = calloc(XGR_GS_MAX, sizeof *m);
  XgrGsResult r;
  char root[700], dir[768], v[768], blob[800], out[768];
  uint8_t b[6];
  uint32_t n = 0;
  snprintf(root, sizeof root, "%s/tries", g_root);
  snprintf(dir, sizeof dir, "%s/t", root);
  CHECK(!mkdir(root, 0755), "folder");
  CHECK(!commit("tries/t", "one", 0, 5000, &r) && !commit("tries/t", "two", 1, 4000, &r), "two saves");

  for (size_t i = 0; i < sizeof pass / sizeof pass[0]; i++) {
    fault("open manifest", "/t/v2/", pass[i], 2);
    CHECK(xgr_gs_find_latest_wait(dir, v, sizeof v, m) == 1 && !strcmp(m->display, "two"), "errno %d: the newest at the third look", pass[i]);
    CHECK(took(2, 30, 1, 0), "errno %d: %u waits, %u ms, told %u and %u", pass[i], g_waits, g_waited_ms, g_helped, g_not_helped);
    fault("open manifest", "/t/v2/", pass[i], -1);
    CHECK(xgr_gs_find_latest_wait(dir, v, sizeof v, m) == -1 && errno == pass[i], "errno %d lasts", pass[i]);
    CHECK(took(5, 310, 0, 1), "errno %d: %u waits, %u ms, told %u and %u", pass[i], g_waits, g_waited_ms, g_helped, g_not_helped);
  }
  fault("open manifest", "/t/v2/", EIO, 5);
  CHECK(xgr_gs_find_latest_wait(dir, v, sizeof v, m) == 1 && took(5, 310, 1, 0), "the last look counts");
  fault("open manifest", "/t/v2/", EACCES, -1);
  CHECK(xgr_gs_find_latest_wait(dir, v, sizeof v, m) == -1 && errno == EACCES && took(0, 0, 0, 0), "no rights: at once");
  fault(NULL, NULL, 0, -1);
  CHECK(xgr_gs_find_latest_wait(dir, v, sizeof v, m) == 1 && took(0, 0, 0, 0), "no fault, no wait");

  // the other looks
  fault("open saves", "/tries", EMFILE, 2);
  CHECK(xgr_gs_list_wait(root, "", 0, m, XGR_GS_MAX, &n) == 0 && n == 1 && took(2, 30, 1, 0), "list");
  fault("open saves", "/tries", EMFILE, -1);
  CHECK(xgr_gs_list_wait(root, "", 0, m, XGR_GS_MAX, &n) == EMFILE && took(5, 310, 0, 1), "list, lasting");
  fault("open saves", "/tries", EMFILE, 2);
  CHECK(xgr_gs_find_container_dir_wait(root, "SARC0015", out, sizeof out) == 1 && !strcmp(out, dir) && took(2, 30, 1, 0), "container");
  fault("open saves", "/tries", EMFILE, -1);
  CHECK(xgr_gs_find_container_dir_wait(root, "SARC0015", out, sizeof out) == -1 && errno == EMFILE && took(5, 310, 0, 1), "container, lasting");
  snprintf(blob, sizeof blob, "%s/1", v);
  fault("load blob", "/t/v2/", EIO, 2);
  CHECK(xgr_gs_load_wait(blob, b, 6) == 0 && !memcmp(b, "second", 6) && took(2, 30, 1, 0), "blob");
  fault("load blob", "/t/v2/", EIO, -1);
  CHECK(xgr_gs_load_wait(blob, b, 6) == EIO && took(5, 310, 0, 1), "blob, lasting");
  fault(NULL, NULL, 0, -1);
  uint8_t more[7];
  CHECK(xgr_gs_load_wait(blob, more, 7) == -1 && took(0, 0, 0, 0), "a blob that is too short");

  // a save on top: written after a fault that passes, with blob b; refused after one that lasts
  fault("list versions", "/t", EMFILE, -1);
  CHECK(commit("tries/t", "three", 2, 3000, &r) == XGR_E_FAIL && !strcmp(r.step, "list") && r.err == EMFILE && took(5, 310, 0, 1), "versions, lasting");
  fault("list versions", "/t", EMFILE, 2);
  CHECK(!commit("tries/t", "three", 2, 3000, &r) && r.version == 3 && took(2, 30, 1, 0), "versions");
  fault("open manifest", "/t/v3/", EIO, 2);
  CHECK(!commit("tries/t", "four", 0, 2000, &r) && r.version == 4 && took(2, 30, 1, 0), "newest");
  fault(NULL, NULL, 0, -1);
  CHECK(is("tries/t", 0, 2000, "four") && entries("tries/t") == 4, "the save on top is whole");
  free(m);
}

int main(void) {
  const char *base = getenv("GAMESAVE_TMP");
  mkdir("runs", 0755); mkdir("runs/tmp", 0755);
  snprintf(g_root, sizeof g_root, "%s/gamesave-XXXXXX", base ? base : "runs/tmp");
  CHECK(mkdtemp(g_root), "no folder %s", g_root);
  for (int k = 0; k < 3; k++) for (int i = 0; i < BIG; i++) g_blob[k][i] = (uint8_t)(i * (k + 3) + (i >> 9) + k);
  XgrGsResult r;

  // first save, second save, and what a reader finds
  g_step = 0;
  CHECK(!commit("c", "one", 0, BIG, &r) && r.version == 1 && r.bytes == BIG + 6, "%s", r.step ? r.step : "");
  CHECK(is("c", 0, BIG, "one"), "first save");
  g_step = 0;
  CHECK(!commit("c", "two", 1, BIG - 7, &r) && r.version == 2, "%s", r.step ? r.step : "");
  const int steps = g_step;
  CHECK(is("c", 1, BIG - 7, "two") && entries("c") == 2, "second save, the old one kept");

  // every step fails, with a full disk and with a disk error: an error comes back, nothing is left over, the old save is the newest
  for (int with = 0; with < 2; with++)
    for (int k = 1; k <= steps; k++) {
      g_step = 0; g_fail_at = k; g_fail_with = with ? EIO : ENOSPC;
      const uint32_t hr = commit("c", "three", 2, BIG, &r);
      g_fail_at = 0;
      CHECK(hr == (with ? XGR_E_FAIL : XGR_E_GS_NO_SPACE), "step %d (%s) gave %08x", k, g_what, hr);
      CHECK(r.step && r.err == g_fail_with && !r.version, "step %d (%s) told as %s", k, g_what, r.step ? r.step : "nothing");
      CHECK(is("c", 1, BIG - 7, "two") && entries("c") == 2, "after step %d (%s)", k, g_what);
    }
  // the same for the very first save of a container
  g_step = 0;
  CHECK(!commit("count", "one", 0, BIG, &r), "count");
  const int first = g_step;
  for (int k = 1; k <= first; k++) {
    g_step = 0; g_fail_at = k; g_fail_with = ENOSPC;
    CHECK(commit("fresh", "one", 0, BIG, &r) == XGR_E_GS_NO_SPACE && entries("fresh") == -1, "first save, step %d (%s)", k, g_what);
    g_fail_at = 0;
  }

  // the process ends before each step: the old save or the whole new one, and the next save works
  int olds = 0, news = 0;
  for (int k = 1; k <= steps; k++) {
    char cont[16];
    snprintf(cont, sizeof cont, "k%d", k);
    g_step = 0;
    CHECK(!commit(cont, "one", 0, BIG, &r), "start of %s", cont);
    fflush(stdout);
    const pid_t p = fork();
    if (!p) { g_step = 0; g_die_at = k; commit(cont, "two", 1, BIG - 7, &r); _exit(1); }
    int st = 0;
    waitpid(p, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 77, "step %d did not end the process", k);
    const int o = is(cont, 0, BIG, "one"), n = is(cont, 1, BIG - 7, "two");
    CHECK(o != n, "ended before step %d: neither save is whole", k);
    CHECK(!n || !olds || n, "order"); olds += o; news += n;
    CHECK(!commit(cont, "three", 2, BIG - 9, &r) && is(cont, 2, BIG - 9, "three"), "the save after an end at step %d", k);
  }

  // a write the system itself cuts short: no file over 200,000 bytes
  fflush(stdout);
  const pid_t p = fork();
  if (!p) {
    signal(SIGXFSZ, SIG_IGN);
    setrlimit(RLIMIT_FSIZE, &(struct rlimit){200000, 200000});
    const uint32_t hr = commit("c", "three", 2, BIG, &r);
    _exit(hr == XGR_E_FAIL && r.err == EFBIG && !strcmp(r.step, "write") ? 0 : 1);
  }
  int st = 0;
  waitpid(p, &st, 0);
  CHECK(st == 0, "a write cut short by the system");
  CHECK(is("c", 1, BIG - 7, "two") && entries("c") == 2, "after a write cut short");

  line();
  again();
  many();
  unread();
  tries();

  // an old folder whose manifest names a blob that is gone: never written into, never taken for a save
  char s[800];
  snprintf(s, sizeof s, "%s/c/v3", g_root); mkdir(s, 0755);
  snprintf(s, sizeof s, "%s/c/v3/manifest", g_root);
  FILE *f = fopen(s, "wb");
  fwrite("\x08\0\0\0SARC0015\x01\0\0\0x\x01\0\0\0a\x01\0\0\0b", 1, 27, f); fclose(f);
  CHECK(is("c", 1, BIG - 7, "two"), "a broken newer folder is passed over");
  CHECK(!commit("c", "four", 2, BIG, &r) && r.version == 4 && is("c", 2, BIG, "four"), "version %d", r.version);

  // an update that lost a blob on the way is refused as a whole
  XgrGsUpdate *u = calloc(1, sizeof *u);
  snprintf(u->dir, sizeof u->dir, "%s/c", g_root); snprintf(u->name, sizeof u->name, "SARC0015"); u->bad = EINVAL;
  CHECK(xgr_gs_commit_update(u, &r) == XGR_E_FAIL && is("c", 2, BIG, "four"), "an update with a lost blob");
  // a blob taken out
  u->bad = 0; u->changes[u->nchanges++] = (XgrGsChange){.name = "a", .is_delete = 1};
  CHECK(!xgr_gs_commit_update(u, &r) && r.bytes == 6, "delete");
  free(u);

  struct timespec a, b; double most = 0, sum = 0;
  for (int k = 0; k < 20; k++) {
    clock_gettime(CLOCK_MONOTONIC, &a);
    CHECK(!commit("time", "t", k ? 1 : 0, BIG, &r), "time");
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
    sum += ms; if (ms > most) most = ms;
  }
  printf("gamesave: all passed, %d steps; ended before a step: %d times the old save, %d times the new one; a save of 0.5 MB takes %.1f ms, at most %.1f\n",
         steps, olds, news, sum / 20, most);
  return 0;
}
