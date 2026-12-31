// The frame with the most clearing (src/exec/xn_clear_top.h). test_clear_top.py takes one piece out at a time.
#include <stdio.h>
#include "xn_clear_top.h"
static int bad;
static void is(const char *what, XnClearFrame a, uint64_t f, uint64_t ns, uint64_t n) {
  if (a.f3d == f && a.ns == ns && a.n == n) return;
  bad = 1;
  printf("FAIL %s: frame %llu, %llu ns, %llu clears\n", what, (unsigned long long)a.f3d, (unsigned long long)a.ns, (unsigned long long)a.n);
}
int main(void) {
  XnClearTop t = {.mu = PTHREAD_MUTEX_INITIALIZER};
  is("nothing yet", xnClearTopTake(&t), 0, 0, 0);
  xnClearTopAdd(&t, 5, 100);
  xnClearTopAdd(&t, 6, 60); xnClearTopAdd(&t, 6, 60); xnClearTopAdd(&t, 6, 60);   // many small ones are more than a large one
  xnClearTopAdd(&t, 7, 150);
  is("three in one frame", xnClearTopTake(&t), 6, 180, 3);
  is("asked twice", xnClearTopTake(&t), 0, 0, 0);
  xnClearTopAdd(&t, 8, 10);
  is("less than before the question", xnClearTopTake(&t), 8, 10, 1);
  xnClearTopAdd(&t, 8, 5);
  is("the frame goes on", xnClearTopTake(&t), 8, 15, 2);
  printf(bad ? "FAILED\n" : "PASS\n");
  return bad;
}
