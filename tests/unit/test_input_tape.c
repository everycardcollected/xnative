// Extract the C block between XN_INPUT_TAPE_BEGIN and XN_INPUT_TAPE_END in src/app/xnative_run.m as xn_input_tape_extract.h.
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xnative_gameinput.h"

#include "xn_input_tape_extract.h"

static int g_pass, g_fail;

#define CHECK(cond, msg, ...)                                                          \
  do {                                                                                 \
    if (cond) {                                                                        \
      g_pass++;                                                                        \
    } else {                                                                           \
      g_fail++;                                                                        \
      fprintf(stderr, "[FAIL] %s:%d: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__);   \
    }                                                                                  \
  } while (0)

static char g_dir[] = "/tmp/xn_input_tape_XXXXXX";
static char g_path[128];

static const char *tmp_path(const char *name) {
  snprintf(g_path, sizeof g_path, "%s/%s", g_dir, name);
  return g_path;
}

static void write_file(const char *path, const char *text) {
  FILE *fp = fopen(path, "w");
  if (!fp || fputs(text, fp) < 0 || fclose(fp)) {
    perror(path);
    exit(2);
  }
}

static int same(const GameInputGamepadState *a, const GameInputGamepadState *b) { return !memcmp(a, b, sizeof *a); }

static uint32_t rnd(uint32_t *s) {
  *s ^= *s << 13;
  *s ^= *s >> 17;
  *s ^= *s << 5;
  return *s;
}

static float stick(uint32_t *s) { return (float)((double)rnd(s) / 2147483647.5 - 1.0); }

// A drive: menus at f3d 0, then FRAMES 3D frames of holds, button steps and stick ramps
enum { FRAMES = 6000 };

static void drive_step(GameInputGamepadState *st, uint32_t f, uint32_t *seed) {
  if (f % 97u == 0u) st->buttons ^= 1u << (rnd(seed) % 14u);
  if (f % 240u == 0u) st->rightTrigger = f % 480u ? 1.0f : 0.0f;
  if (f % 311u == 0u) st->leftTrigger = (float)(rnd(seed) % 1000u) / 999.0f;
  if (f % 600u < 200u) {  // steering: a new value every frame
    st->leftThumbstickX = stick(seed);
    st->leftThumbstickY = stick(seed) * 1e-3f;
  }
  if (f % 500u == 0u) st->rightThumbstickX = -0.0f;          // differs from 0.0f in its bits only
  if (f % 700u == 0u) st->rightThumbstickY = 1.17549435e-38f / 3.0f;  // a denormal
  if (f % 701u == 0u) st->rightThumbstickY = 0.0f;
}

static void test_round_trip(void) {
  static GameInputGamepadState truth[FRAMES + 1];
  const char *path = tmp_path("drive.tsv");
  XnInputTapeRec rec;
  CHECK(xnInputTapeRecOpen(&rec, path) == 0, "open");

  GameInputGamepadState menu = {.buttons = GameInputGamepadA, .leftThumbstickX = 0.5f};
  for (int i = 0; i < 300; i++) xnInputTapeRecord(&rec, 0, &menu);
  CHECK(rec.events == 0 && rec.first_f3d == 0, "menu input at f3d 0 is not recorded");

  uint32_t seed = 0x1234567u;
  GameInputGamepadState st = {0};
  uint64_t changes = 0;
  for (uint32_t f = 1; f <= FRAMES; f++) {
    drive_step(&st, f, &seed);
    truth[f] = st;
    if (f == 1 || !same(&truth[f], &truth[f - 1])) changes++;
    xnInputTapeRecord(&rec, f, &st);
  }
  CHECK(xnInputTapeRecClose(&rec) == 1, "the first close closes");
  CHECK(xnInputTapeRecClose(&rec) == 0, "the second does not");
  xnInputTapeRecord(&rec, FRAMES + 5u, &menu);
  CHECK(rec.events == changes, "one row per change: %llu rows, %llu changes", (unsigned long long)rec.events,
        (unsigned long long)changes);
  CHECK(changes > 1024u && changes < FRAMES / 2u, "the drive needs a tape that grows and holds: %llu",
        (unsigned long long)changes);
  CHECK(rec.first_f3d == 1 && rec.last_f3d == FRAMES && !rec.stalled && !rec.io_error, "counters");

  XnInputTape t;
  char err[256];
  CHECK(xnInputTapeLoad(&t, path, err, sizeof err) == changes, "load: %zu events, \"%s\"", t.n, err);
  uint32_t bad = 0;
  for (uint32_t f = 1; f <= FRAMES; f++) {
    GameInputGamepadState got = xnInputTapeAt(&t, f);
    bad += !same(&got, &truth[f]);
  }
  CHECK(!bad, "%u of %u frames replay a different state", bad, FRAMES);
  const GameInputGamepadState none = {0};
  GameInputGamepadState got = xnInputTapeAt(&t, 0);
  CHECK(same(&got, &none), "neutral before the first row");
  got = xnInputTapeAt(&t, FRAMES + 1u);
  CHECK(same(&got, &truth[FRAMES]), "the last row holds past the end");
  got = xnInputTapeAt(&t, UINT64_MAX);
  CHECK(same(&got, &truth[FRAMES]), "and holds forever");
  xnInputTapeFree(&t);
  CHECK(!t.ev && !t.n, "free");
}

// The text itself, and changes while f3d stands still
static void test_format_and_stall(void) {
  const char *path = tmp_path("format.tsv");
  XnInputTapeRec rec;
  CHECK(xnInputTapeRecOpen(&rec, path) == 0, "open");
  GameInputGamepadState st = {0};
  xnInputTapeRecord(&rec, 1, &st);  // the first frame gets a row even when nothing is held
  xnInputTapeRecord(&rec, 2, &st);
  st.buttons = 0x1004u;
  st.leftThumbstickX = -0.25f;
  st.leftThumbstickY = 0.1f;
  st.rightThumbstickX = 0.5f;
  st.rightThumbstickY = -1.0f;
  st.leftTrigger = 0.75f;
  st.rightTrigger = 1.0f;
  xnInputTapeRecord(&rec, 10, &st);
  xnInputTapeRecord(&rec, 200, &st);
  st.buttons = 0x4u;
  xnInputTapeRecord(&rec, 200, &st);  // loading: presents go on, f3d does not
  xnInputTapeRecord(&rec, 200, &st);
  st.buttons = 0x8u;
  xnInputTapeRecord(&rec, 200, &st);
  CHECK(rec.stalled == 1, "stalled %llu", (unsigned long long)rec.stalled);
  st.buttons = 0x10u;
  xnInputTapeRecord(&rec, 150, &st);  // a late present: must not write a tape that goes back
  CHECK(rec.last_f3d == 200 && rec.stalled == 2, "f3d is clamped to the last frame");
  xnInputTapeRecord(&rec, 300, &st);
  CHECK(xnInputTapeRecClose(&rec) == 1 && rec.events == 5 && rec.first_f3d == 1 && rec.last_f3d == 300,
        "events %llu, last f3d %llu", (unsigned long long)rec.events, (unsigned long long)rec.last_f3d);

  static const char want[] =
      "# xn_input_tape v1\n"
      "f3d\tbuttons_hex\tlx\tly\trx\try\tlt\trt\n"
      "1\t0x0\t0\t0\t0\t0\t0\t0\n"
      "10\t0x1004\t-0.25\t0.100000001\t0.5\t-1\t0.75\t1\n"
      "200\t0x4\t-0.25\t0.100000001\t0.5\t-1\t0.75\t1\n"
      "200\t0x8\t-0.25\t0.100000001\t0.5\t-1\t0.75\t1\n"
      "200\t0x10\t-0.25\t0.100000001\t0.5\t-1\t0.75\t1\n";
  char text[1024];
  FILE *fp = fopen(path, "r");
  size_t n = fp ? fread(text, 1, sizeof text - 1, fp) : 0;
  if (fp) fclose(fp);
  text[n] = '\0';
  CHECK(!strcmp(text, want), "the file is:\n%s", text);

  XnInputTape t;
  char err[256];
  CHECK(xnInputTapeLoad(&t, path, err, sizeof err) == 5, "load: %s", err);
  CHECK(xnInputTapeAt(&t, 9).buttons == 0u, "holds up to the frame before a step");
  CHECK(xnInputTapeAt(&t, 10).buttons == 0x1004u, "steps on its own frame");
  CHECK(xnInputTapeAt(&t, 199).buttons == 0x1004u, "holds across a gap");
  CHECK(xnInputTapeAt(&t, 200).buttons == 0x10u, "the last row of a frame wins");
  xnInputTapeFree(&t);
}

// What load accepts and refuses
#define HEAD "# xn_input_tape v1\nf3d\tbuttons_hex\tlx\tly\trx\try\tlt\trt\n"
#define ROW(f) f "\t0x4\t0\t0\t0\t0\t0\t1\n"

static void test_load_errors(void) {
  static const struct {
    const char *what, *text, *err;  // err: part of the message
  } bad[] = {
      {"an empty file", "", "no events"},
      {"a header alone", HEAD, "no events"},
      {"menu rows alone", HEAD ROW("0") ROW("0"), "no events"},
      {"no magic", "f3d\tbuttons_hex\n" ROW("1"), "line 1"},
      {"another version", "# xn_input_tape v2\n" ROW("1"), "line 1"},
      {"a missing field", HEAD ROW("1") "2\t0x4\t0\t0\t0\t0\t0\n", "line 4"},
      {"an extra field", HEAD "1\t0x4\t0\t0\t0\t0\t0\t0\t0\n", "line 3"},
      {"an empty field", HEAD "1\t0x4\t0\t\t0\t0\t0\t0\n", "line 3"},
      {"an empty last field", HEAD "1\t0x4\t0\t0\t0\t0\t0\t\n", "line 3"},
      {"spaces for tabs", HEAD "1 0x4 0 0 0 0 0 0\n", "line 3"},
      {"buttons that are not hex", HEAD "1\tA+B\t0\t0\t0\t0\t0\t0\n", "line 3"},
      {"buttons past 32 bits", HEAD "1\t0x100000000\t0\t0\t0\t0\t0\t0\n", "line 3"},
      {"a negative f3d", HEAD "-1\t0x4\t0\t0\t0\t0\t0\t0\n", "line 3"},
      {"an f3d past 64 bits", HEAD "99999999999999999999\t0x4\t0\t0\t0\t0\t0\t0\n", "line 3"},
      {"a nan", HEAD "1\t0x4\tnan\t0\t0\t0\t0\t0\n", "line 3"},
      {"an overflow to inf", HEAD "1\t0x4\t0\t0\t0\t0\t0\t1e99\n", "line 3"},
      {"a row cut short", HEAD ROW("1") "25\t0x", "line 4"},
      {"f3d going back", HEAD ROW("7") ROW("9") ROW("8"), "line 5 goes back from f3d 9 to 8"},
  };
  XnInputTape t;
  char err[256];
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    const char *path = tmp_path("bad.tsv");
    write_file(path, bad[i].text);
    CHECK(!xnInputTapeLoad(&t, path, err, sizeof err) && !t.ev && !t.n, "%s loads", bad[i].what);
    CHECK(strstr(err, bad[i].err), "%s: \"%s\"", bad[i].what, err);
  }
  CHECK(!xnInputTapeLoad(&t, tmp_path("missing.tsv"), err, sizeof err) && !strcmp(err, strerror(ENOENT)),
        "a missing file: \"%s\"", err);
  CHECK(!xnInputTapeLoad(&t, g_dir, err, sizeof err) && err[0], "a directory: \"%s\"", err);

  // Edited by hand: CRLF, comments, blank lines, menu rows, bare hex, no newline at the end.
  const char *path = tmp_path("hand.tsv");
  write_file(path, "# xn_input_tape v1\r\n# a note\r\n\r\n0\t0x1\t0\t0\t0\t0\t0\t0\r\n"
                   "5\tff\t1\t0\t0\t0\t0\t0\r\n5\t0x2\t0\t0\t0\t0\t0\t0\n9\t0x3\t0\t0\t0\t0\t0\t0.5");
  CHECK(xnInputTapeLoad(&t, path, err, sizeof err) == 3, "a tape edited by hand: %zu, \"%s\"", t.n, err);
  if (t.n == 3) {
    CHECK(t.ev[0].st.buttons == 0xffu && t.ev[0].st.leftThumbstickX == 1.0f, "bare hex");
    CHECK(xnInputTapeAt(&t, 4).buttons == 0u && xnInputTapeAt(&t, 5).buttons == 2u, "the menu row does not replay");
    CHECK(xnInputTapeAt(&t, 9).rightTrigger == 0.5f, "the last line needs no newline");
  }
  xnInputTapeFree(&t);
}

// Exits and failures while recording
static void test_kill_keeps_rows(void) {
  const char *path = tmp_path("killed.tsv");
  pid_t pid = fork();
  if (!pid) {  // no close, no stdio flush: every row must be on disk already
    XnInputTapeRec rec;
    if (xnInputTapeRecOpen(&rec, path)) _exit(3);
    for (uint32_t f = 1; f <= 700; f++) {
      GameInputGamepadState st = {.buttons = f, .rightTrigger = (float)f / 700.0f};
      xnInputTapeRecord(&rec, f, &st);
    }
    kill(getpid(), SIGKILL);
    _exit(4);
  }
  int status = 0;
  CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
        "the child died by SIGKILL (status 0x%x)", (unsigned)status);
  XnInputTape t;
  char err[256];
  CHECK(xnInputTapeLoad(&t, path, err, sizeof err) == 700, "%zu of 700 rows survive a SIGKILL \"%s\"", t.n, err);
  CHECK(xnInputTapeAt(&t, 700).buttons == 700u, "the last row is whole");
  xnInputTapeFree(&t);
}

static void test_record_failures(void) {
  XnInputTapeRec rec = {0};
  GameInputGamepadState st = {.buttons = 1};
  xnInputTapeRecord(&rec, 1, &st);
  CHECK(!xnInputTapeRecClose(&rec) && !rec.events, "off: nothing is recorded or closed");
  CHECK(xnInputTapeRecOpen(&rec, tmp_path("no/such/dir.tsv")) == ENOENT && !rec.on, "an unwritable path");

  CHECK(xnInputTapeRecOpen(&rec, tmp_path("empty.tsv")) == 0, "open");
  CHECK(xnInputTapeRecClose(&rec) == 1 && !rec.events, "closed before the first 3D frame");
  XnInputTape t;
  char err[256];
  CHECK(!xnInputTapeLoad(&t, tmp_path("empty.tsv"), err, sizeof err) && strstr(err, "no events"), "\"%s\"", err);

  CHECK(xnInputTapeRecOpen(&rec, tmp_path("io.tsv")) == 0, "open");
  close(fileno(rec.fp));  // as a volume that goes away
  xnInputTapeRecord(&rec, 1, &st);
  CHECK(rec.io_error, "a failed write is reported");
  (void)xnInputTapeRecClose(&rec);
}

// The present thread records while exit paths close
static XnInputTapeRec g_rec;
static _Atomic uint64_t g_f3d;
static _Atomic int g_closed;

static void *recorder(void *arg) {
  uint32_t seed = (uint32_t)(uintptr_t)arg;
  for (int i = 0; i < 4000; i++) {
    GameInputGamepadState st = {.buttons = rnd(&seed) & 0xffffu, .leftThumbstickX = stick(&seed)};
    xnInputTapeRecord(&g_rec, ++g_f3d, &st);
  }
  return NULL;
}

static void *closer(void *arg) {
  (void)arg;
  while (g_f3d < 3000u) usleep(50);
  if (xnInputTapeRecClose(&g_rec)) {
    g_closed++;
    CHECK(g_rec.events > 0 && g_rec.events <= g_rec.last_f3d, "the closer reads final counters");
  }
  return NULL;
}

static void test_threads(void) {
  const char *path = tmp_path("threads.tsv");
  CHECK(xnInputTapeRecOpen(&g_rec, path) == 0, "open");
  pthread_t th[4];
  pthread_create(&th[0], NULL, recorder, (void *)(uintptr_t)0x1111);
  pthread_create(&th[1], NULL, recorder, (void *)(uintptr_t)0x2222);
  pthread_create(&th[2], NULL, closer, NULL);
  pthread_create(&th[3], NULL, closer, NULL);
  for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
  CHECK(g_closed == 1, "exactly one close saves the tape: %d", g_closed);
  XnInputTape t;
  char err[256];
  CHECK(xnInputTapeLoad(&t, path, err, sizeof err) == g_rec.events, "%zu rows, %llu events, \"%s\"", t.n,
        (unsigned long long)g_rec.events, err);
  xnInputTapeFree(&t);
}

int main(void) {
  if (!mkdtemp(g_dir)) {
    perror("mkdtemp");
    return 2;
  }
  test_round_trip();
  test_format_and_stall();
  test_load_errors();
  test_kill_keeps_rows();
  test_record_failures();
  test_threads();
  static const char *const files[] = {"drive.tsv", "format.tsv", "bad.tsv",  "hand.tsv",
                                      "killed.tsv", "empty.tsv", "io.tsv", "threads.tsv"};
  for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) unlink(tmp_path(files[i]));
  CHECK(rmdir(g_dir) == 0, "leftover files in %s", g_dir);
  printf("test_input_tape: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
