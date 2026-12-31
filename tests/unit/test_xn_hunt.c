// include/xn_hunt.h: the [HUNT] line, the count of cases, and the look at a ring that starts over. CPU only.
#include "xn_hunt.h"
#include <string.h>

static int bad;
#define CHECK(x) do { if (!(x)) { bad++; fprintf(stderr, "test_xn_hunt: line %d: %s\n", __LINE__, #x); } } while (0)

static void line(void) {
  uint64_t n[XN_HUNT_N] = {0};
  char s[1024], small[40];
  n[XN_HUNT_A01] = 7; n[XN_HUNT_T3W] = 9;
  const size_t len = xnHuntLine(s, sizeof s, 1234, n);
  CHECK(len == strlen(s));
  CHECK(!strncmp(s, "[HUNT] f3d=1234 a01=7 a06=0 ", 28));
  CHECK(len > 6 && !strcmp(s + len - 6, " t3w=9"));
  int fields = 0;
  for (const char *p = s; *p; p++) fields += *p == '=';
  CHECK(fields == XN_HUNT_N + 1);
  for (int i = 0; i < XN_HUNT_N; i++) n[i] = UINT64_MAX;
  CHECK(xnHuntLine(s, sizeof s, UINT64_MAX, n) > 0);   // the largest line fits into what xnative_run.m gives
  CHECK(xnHuntLine(small, sizeof small, 1, n) == 0);
  for (int i = 0; i < XN_HUNT_N; i++) for (int j = 0; j < i; j++) CHECK(strcmp(xnHuntName((XnHuntId)i), xnHuntName((XnHuntId)j)));
}
static void cases(void) {
  xnHuntFrame(55);
  for (uint64_t i = 0; i < 6; i++) CHECK(xnHuntCase(XN_HUNT_A08, 0x1000 + i, i) == i);   // four lines on stderr
  xnHunt(XN_HUNT_A08);
  CHECK(xnHuntGet(XN_HUNT_A08) == 7 && xnHuntGet(XN_HUNT_A01) == 0);
}
static void ring(void) {
  enum { CAP = 1600 };   // 100 a part
  XnHuntRing r = {0};
  int step, steps = 0;
  // One lap in tickets 1 to 16: nothing was there before.
  for (uint32_t i = 0; i < 160; i++) {
    CHECK(xnHuntRingTake(&r, i * 10, CAP, 1 + i / 10, 0, &step) == 0);
    steps += step;
  }
  CHECK(steps == 15);
  XnHuntRing q = r;
  CHECK(xnHuntRingTake(&r, 0, CAP, 17, 1, &step) == 0 && step);        // ticket 1 has ended
  CHECK(xnHuntRingTake(&r, 10, CAP, 17, 0, &step) == 0 && !step);      // asked once for each part
  CHECK(xnHuntRingTake(&r, 100, CAP, 17, 1, &step) == 2 && step);      // ticket 2 still runs
  CHECK(xnHuntRingTake(&q, 0, CAP, 17, 0, &step) == 1);
  CHECK(xnHuntRingTake(&q, CAP, CAP, 18, 18, &step) == 0 && q.at == 15);   // an empty piece at the very end
}
int main(void) {
  line(); cases(); ring();
  fprintf(stderr, "test_xn_hunt: %s\n", bad ? "FAILED" : "ok");
  return bad != 0;
}
