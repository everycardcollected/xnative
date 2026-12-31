// The book-keeping behind the alarm ray_blind (exec_rt_scene_log.h), without a GPU. Every case is made to happen
// and must be the only one counted; the good runs must count none. The last line tells what one dispatch costs.
#include <stdlib.h>
#include <time.h>
#include "../../src/exec/exec_rt_scene_log.h"

static RslLog l;
static uint32_t fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { A = 0x10000, B = 0x20000, TABLE = 0x5000, SH = 3 };
static uint32_t seq;
static uint64_t now;   // frame of the builds
static void ask(uint64_t va) { rslAsk(&l, va, now); }
static void lose(uint64_t va, RslState s, RslWhy why) { rslLost(&l, va, s, why, now, NULL); }
static void build(uint64_t va, uint32_t objects) { ask(va); ++seq; rslBuilt(&l, va, seq, objects, 0, seq); }
static void start(uint64_t table, uint64_t frame) { rslStart(&l, &(RslStart){.shader = SH, .table = table, .frame = frame, .reached = {UINT64_MAX}}); }
static FILE *said;
static void none(void) { memset(&l, 0, sizeof l); l.out = said; xnAlarmResetForTest(); seq = 0; now = 0; }
static void fresh(void) { none(); build(A, 5); build(B, 2); }
static uint64_t alarms(void) { XnAlarmState a; xnAlarmGet(XN_ALARM_RAY_BLIND, &a); return a.bad; }
static uint64_t alarm_of(int c) {
  XnAlarmState a;
  xnAlarmGet(XN_ALARM_RAY_BLIND, &a);
  for (uint32_t i = 0; i < a.nkinds; i++) if (!strcmp(a.kinds[i].kind, kRslName[c])) return a.kinds[i].bad;
  return 0;
}
static void only(int want, uint64_t n, uint64_t first, uint64_t last, uint64_t row, int line) {   // want < 0: no case at all
  for (int c = 0; c < RSL_CASES; c++) {
    const RslCount *k = &l.count[SH][c];
    if (c != want) { CHECK(!k->n, "line %d: %s counted %llu times", line, kRslName[c], (unsigned long long)k->n); continue; }
    CHECK(k->n == n && k->first == first && k->last == last && k->longest == row, "line %d: %s: %llu, frames %llu to %llu, %llu in a row", line, kRslName[c],
          (unsigned long long)k->n, (unsigned long long)k->first, (unsigned long long)k->last, (unsigned long long)k->longest);
  }
  const uint64_t alarm = want >= 0 && want < RSL_FAULTS ? n : 0;
  CHECK(alarms() == alarm, "line %d: the alarm says %llu", line, (unsigned long long)alarms());
  if (alarm) CHECK(alarm_of(want) == n, "line %d: under another name", line);
}
#define ONLY(c, n, first, last, row) only((int)(c), n, first, last, row, __LINE__)
#define GOOD() only(-1, 0, 0, 0, 0, __LINE__)

// Lines with all of these words since the last call; what is in `said` is taken out.
static uint32_t lines(const char *a, const char *b, const char *c) {
  static char row[2048];
  uint32_t n = 0;
  rewind(said);
  while (fgets(row, sizeof row, said)) n += strstr(row, a) && strstr(row, b) && strstr(row, c);
  return n;
}
static void quiet(void) { if (said) fclose(said); said = tmpfile(); l.out = said; }

// n scenes, all built in every frame, the first one first. lost: from this frame on, for `row` frames, the first one is lost after the last build.
static void many(uint32_t n, uint64_t lost, uint64_t row, uint64_t end, const RslStart *with) {
  for (now = 1; now <= end; now++) {
    for (uint32_t i = 0; i < n; i++) build(A + 0x100000ull * i, 5);
    if (now >= lost && now < lost + row) lose(A, RSL_IS_OFF, RSL_W_REBUILT);
    RslStart s = with ? *with : (RslStart){0};
    s.shader = SH; s.table = TABLE; s.frame = now; s.reached[0] = UINT64_MAX;
    rslStart(&l, &s);
  }
}

int main(void) {
  quiet();
  fresh();
  for (uint64_t f = 1; f <= 20; f++) {
    now = f;
    build(A, 5); build(B, 2);
    start(TABLE, f);
    rslStart(&l, &(RslStart){.shader = SH, .table = TABLE, .indirect = 1, .frame = f, .reached = {UINT64_MAX}});
    rslVerdict(&l, seq, 0, 2); rslVerdict(&l, seq - 1, 0, 5);
  }
  GOOD();
  CHECK(l.started[SH] == 40 && l.indirect[SH] == 20 && l.meshLooked[SH] == 80 && l.meshPairs[SH] == 80, "%llu %llu %llu %llu", (unsigned long long)l.started[SH],
        (unsigned long long)l.indirect[SH], (unsigned long long)l.meshLooked[SH], (unsigned long long)l.meshPairs[SH]);

  // address 0, by cause
  none(); start(0, 1);
  ONLY(RSL_NONE_BUILT, 1, 1, 1, 1);
  fresh(); start(0, 7); start(0, 7); start(0, 8); start(TABLE, 9); start(0, 10);
  ONLY(RSL_NO_TABLE, 4, 7, 10, 2);
  fresh(); rslStart(&l, &(RslStart){.shader = SH, .bySwitch = 1, .frame = 5, .reached = {UINT64_MAX}});
  ONLY(RSL_SWITCH, 1, 5, 5, 1);

  fresh(); build(A, 0); build(B, 0); start(TABLE, 3);
  ONLY(RSL_ALL_EMPTY, 1, 3, 3, 1);
  fresh(); build(B, 0); start(TABLE, 3);
  ONLY(RSL_ONE_EMPTY, 1, 3, 3, 1);

  fresh(); ask(A); start(TABLE, 4); ++seq; rslBuilt(&l, A, seq, 5, 0, seq); start(TABLE, 5);
  ONLY(RSL_OLD, 1, 4, 4, 1);

  fresh(); lose(B, RSL_IS_OUT, RSL_W_SLOT_TAKEN); start(TABLE, 6); build(B, 2); start(TABLE, 7);
  ONLY(RSL_NO_SLOT, 1, 6, 6, 1);
  fresh(); ask(B); lose(B, RSL_IS_OUT, RSL_W_NO_MEMORY); start(TABLE, 6);   // a build that failed
  ONLY(RSL_NO_SLOT, 1, 6, 6, 1);

  fresh(); lose(A, RSL_IS_OFF, RSL_W_EVICTED); start(TABLE, 6); now = 7; build(A, 5); build(B, 2); start(TABLE, 7);
  ONLY(RSL_OFF, 1, 6, 6, 1);
  fresh(); lose(A, RSL_IS_OFF, RSL_W_EVICTED);   // the game goes on without it
  for (now = 1; now <= 3; now++) build(B, 2), start(TABLE, now);
  CHECK(l.count[SH][RSL_OFF].n == 1 && l.count[SH][RSL_LONG_GONE].n == 2, "%llu, %llu", (unsigned long long)l.count[SH][RSL_OFF].n, (unsigned long long)l.count[SH][RSL_LONG_GONE].n);

  // However many scenes a frame has, the first one is not overlooked, and the shader's own scene decides where it is known.
  static const uint32_t kMany[] = {1, 2, 4, 5, 8, 20, 64, 100};
  for (uint32_t i = 0; i < sizeof kMany / sizeof *kMany; i++) {
    none(); many(kMany[i], 0, 0, 40, NULL); GOOD();
    none(); quiet(); many(kMany[i], 10, 7, 40, NULL);
    ONLY(RSL_OFF, 7, 10, 16, 7);
    const RslScene *s = rslFind(&l, A);
    CHECK(s && s->loss[RSL_W_REBUILT].n == 7 && s->badFrames.n == 7 && s->state == RSL_ON, "%u scenes", kMany[i]);
    CHECK(lines("[RAY_STATE]", "scene 10000 ", " BAD:") == 7 && lines("[RAY_STATE]", "frame 17 scene 10000 ", "GOOD") == 1 && lines("[RAY_STATE]", " BAD:", "object rebuilt in new memory") == 7, "%u scenes: the lines", kMany[i]);
    CHECK(lines("[RAY_LOST]", "scene 10000 ", "after its build (number 1 of") == 7, "%u scenes: when it was lost", kMany[i]);
    if (kMany[i] < 2) continue;
    none(); many(kMany[i], 10, 7, 40, &(RslStart){.given = {{A, 0x20, RSL_LOADED}}, .ngiven = 1});   // this shader has the first one
    ONLY(RSL_OFF, 7, 10, 16, 7);
    CHECK(l.addrRead[SH] == 40 && rslFind(&l, A)->allGivenBad == 7, "given");
    none(); many(kMany[i], 10, 7, 40, &(RslStart){.given = {{A + 0x100000, 0x20, RSL_LOADED}}, .ngiven = 1});   // this one another: nothing is wrong for it
    ONLY(RSL_NOT_GIVEN, 7, 10, 16, 7);
    none(); many(kMany[i], 10, 7, 40, &(RslStart){.given = {{A + 0x100000, 0x20, RSL_LOADED}}, .ngiven = 1, .part = 1});   // but part of its tables could not be read
    ONLY(RSL_OFF, 7, 10, 16, 7);
    CHECK(l.addrPart[SH] == 40 && !l.addrRead[SH], "part");
    const uint32_t root[] = {7, A, 0, 7};
    none(); many(kMany[i], 10, 7, 40, &(RslStart){.root = root, .nroot = 4});
    ONLY(RSL_OFF, 7, 10, 16, 7);
    CHECK(l.places[SH][0].at == RSL_AT_ROOT + 4 && l.nplaces[SH] == 1, "root");
  }
  none(); quiet(); now = 1; build(A, 5); start(TABLE, 1);   // the build is left out five times: a line for each frame
  for (now = 2; now <= 6; now++) { ask(A); start(TABLE, now); }
  ONLY(RSL_OLD, 5, 2, 6, 5);
  rslFrame(&l, 7);
  CHECK(lines("[RAY_STATE]", " BAD:", "asked for, not built") == 5, "lines while it is old");
  // What only stands in the table is no fault; what is not known to be loaded is told, and is no fault either.
  none(); quiet(); many(5, 10, 7, 40, &(RslStart){.given = {{A, 0xa0, RSL_STANDS}, {A + 0x100000, 0x20, RSL_LOADED}}, .ngiven = 2});
  ONLY(RSL_NOT_GIVEN, 7, 10, 16, 7);
  CHECK(lines("[RAY_GIVEN]", "+a0 names scene 10000", "not loaded by the shader") == 1 && rslFind(&l, A)->allGiven == 0, "stands only");
  none(); many(5, 10, 7, 40, &(RslStart){.given = {{A, 0xa0, RSL_UNKNOWN}, {A + 0x100000, 0x20, RSL_LOADED}}, .ngiven = 2, .unsure = 1});
  ONLY(RSL_TABLE_ONLY, 7, 10, 16, 7);
  none(); many(5, 10, 7, 40, &(RslStart){.unsure = 1});   // nothing known at all about this shader
  ONLY(RSL_TABLE_ONLY, 7, 10, 16, 7);
  none(); many(5, 10, 7, 40, &(RslStart){.given = {{A, 0x20, RSL_LOADED}}, .ngiven = 1, .unsure = 1});   // but this place it does load
  ONLY(RSL_OFF, 7, 10, 16, 7);
  none(); quiet();   // frame numbers are skipped, and the scene is still in use
  now = 5; build(A, 5); lose(A, RSL_IS_OFF, RSL_W_EVICTED); start(TABLE, 9);
  ONLY(RSL_OFF, 1, 9, 9, 1);
  none(); quiet(); fresh();   // the shader's table is changed: the new place is told, once
  for (uint64_t f = 1; f < 5; f++) rslStart(&l, &(RslStart){.shader = SH, .table = TABLE, .frame = f, .reached = {UINT64_MAX}, .given = {{f < 3 ? A : B, 0x20, RSL_LOADED}}, .ngiven = 1});
  CHECK(lines("[RAY_GIVEN]", "+20 names scene 10000", "frame 1 ") == 1 && lines("[RAY_GIVEN]", "+20 names scene 20000", "frame 3 ") == 1 && lines("[RAY_GIVEN]", "", "") == 2, "places");
  fresh(); rslStart(&l, &(RslStart){.shader = SH, .table = TABLE, .frame = 1, .reached = {UINT64_MAX}, .given = {{0x777700, 0x20, RSL_LOADED}}, .ngiven = 1});
  ONLY(RSL_GIVEN_NEW, 1, 1, 1, 1);
  none(); quiet(); fresh();
  rslLost(&l, A, RSL_IS_OFF, RSL_W_EVICTED, 0, &(RslObjects){.in = 1, .out = 2, .unknown = 3, .va = 0x99});
  CHECK(lines("[RAY_LOST]", "1 in the scene, 2 not in it, 3 not known, one is 99", "") == 1 && l.scenes[0].loss[RSL_W_EVICTED].out == 2, "objects");
  lose(A, RSL_IS_OUT, RSL_W_SCENE_FREED);   // the first reason stays
  CHECK(l.scenes[0].why == RSL_W_EVICTED && l.scenes[0].state == RSL_IS_OUT, "why");

  fresh(); ask(A); rslBuilt(&l, A, ++seq, 5, 1, 50);   // on queue 1
  start(TABLE, 2);
  ONLY(RSL_OTHER_QUEUE, 1, 2, 2, 1);
  rslStart(&l, &(RslStart){.shader = SH, .table = TABLE, .frame = 3, .reached = {UINT64_MAX, 50}});   // it waits for that build
  ONLY(RSL_OTHER_QUEUE, 1, 2, 2, 1);
  rslStart(&l, &(RslStart){.shader = SH, .table = TABLE, .frame = 3, .reached = {1, UINT64_MAX}});   // B is on queue 0, ticket 2
  ONLY(RSL_OTHER_QUEUE, 2, 2, 3, 2);
  CHECK(l.otherQueue[SH] == 3, "%llu", (unsigned long long)l.otherQueue[SH]);

  none(); start(TABLE, 3);
  ONLY(RSL_NONE_LEFT, 1, 3, 3, 1);
  fresh(); ask(0x30000); rslCopied(&l, 0x30000, A, 0, seq); start(TABLE, 3);
  GOOD();

  fresh(); start(TABLE, 11); start(TABLE, 12);   // the verdict comes later, and for one build only
  GOOD();
  CHECK(!l.meshLooked[SH] && l.meshPairs[SH] == 4, "a verdict nobody gave");
  rslVerdict(&l, 1, 3, 5); rslVerdict(&l, 1, 3, 5);
  ONLY(RSL_NO_MESH, 2, 11, 12, 2);
  start(TABLE, 13);
  ONLY(RSL_NO_MESH, 3, 11, 13, 3);
  build(A, 5); rslVerdict(&l, seq, 0, 5); start(TABLE, 14);
  ONLY(RSL_NO_MESH, 3, 11, 13, 3);
  rslPrint(&l, stdout); l.out = said;

  fresh();   // more scenes than there is room for: the ones asked for last stay
  for (uint32_t i = 0; i < 2 * RSL_SCENES; i++) build(0x100000 + i * 256ull, 1);
  CHECK(l.forgotten == 2 + RSL_SCENES && l.forgottenInUse == l.forgotten, "forgotten %llu", (unsigned long long)l.forgotten);
  CHECK(l.nscenes == RSL_SCENES && !rslFind(&l, A) && rslFind(&l, 0x100000 + (2 * RSL_SCENES - 1) * 256ull), "%u scenes", l.nscenes);
  start(TABLE, 1);
  rslStart(&l, &(RslStart){.shader = XN_RT_SHADERS, .table = TABLE});
  GOOD();

  enum { TIMES = 1000000 };   // the list of scenes is full
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  for (uint32_t i = 0; i < TIMES; i++) start(TABLE, 1 + i / 30);
  clock_gettime(CLOCK_MONOTONIC, &b);
  printf("one dispatch, %u scenes known: %.0f ns\n", l.nscenes, ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec)) / TIMES);
  puts(fails ? "test_ray_scene_log: FAIL" : "test_ray_scene_log: PASS");
  return fails != 0;
}
