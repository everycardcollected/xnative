// include/xn_load_steps.h. CPU only.
#include <stdio.h>
#include "xn_load_steps.h"
static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); bad++; } } while (0)
static XnLoadSteps s;
static int run(uint32_t load, const uint32_t *save, int pictures, uint64_t *gap) {   // load: GPU us of the full picture. Returns the number of changes
  int n = 0;
  uint64_t t = 1ull << 40;
  for (int i = 0; i < pictures; i++) {
    uint32_t us = load;
    for (int k = 0; k < s.level; k++) us -= save[k];
    const int was = s.level, is = xnLoadStepsFeed(&s, us, us > 33333 ? us : 33333);
    t += us > 33333 ? us : 33333;
    CHECK(is - was <= 1 && was - is <= 1 && is >= 0 && is <= s.n);
    for (int k = 0; k < s.n; k++) CHECK(s.r[k].low == (uint32_t)(k < is));   // the steps taken are always the first ones
    if (is != was) { if (n && t < *gap) *gap = t; t = 0; n++; }
  }
  return n;
}
int main(void) {
  const uint32_t T = XN_LOAD_LOOKS_TARGET_US;
  const uint32_t save[2] = {2200, 5000};
  uint64_t gap = 1ull << 40;
  xnLoadStepsInit(&s, save, 1);
  CHECK(run(T + 700, save, 600, &gap) == 1 && s.level == 1);                     // one step: as the rule alone
  CHECK(run(T + 16700, save, 600, &gap) == 0 && s.level == 1);
  CHECK(run(25000, save, 1000, &gap) == 1 && s.level == 0);
  xnLoadStepsInit(&s, save, 2);
  CHECK(run(T - 3300, save, 600, &gap) == 0 && s.level == 0);
  CHECK(run(T + 1200, save, 600, &gap) == 1 && s.level == 1);                     // the first is enough
  CHECK(run(T + 4700, save, 600, &gap) == 1 && s.level == 2);                     // it is not
  CHECK(run(25000, save, 3000, &gap) == 2 && s.level == 0);                    // both back, one after the other
  CHECK(run(T + 11700, save, 600, &gap) == 2 && s.level == 2);                     // and both down
  CHECK(gap >= XN_LOAD_LOOKS_HOLD_US);
  xnLoadStepsInit(&s, save, 2); xnLoadStepsTake(&s, 1);
  CHECK(s.level == 1 && run(T - 2000, save, 1200, &gap) == 0 && run(25000, save, 1200, &gap) == 1 && s.level == 0);   // begun lowered
  xnLoadStepsInit(&s, save, 0);
  CHECK(run(60000, save, 300, &gap) == 0);
  printf(bad ? "test_xn_load_steps: %d FAILED\n" : "test_xn_load_steps: all good\n", bad);
  return bad != 0;
}
