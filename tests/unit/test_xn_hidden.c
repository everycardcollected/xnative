// test_xn_hidden.c: pictures are left out only while the window is hidden and surfaces come late.
#include "xn_hidden.h"
#include <stdio.h>
static int g_fail;
#define CHECK(c) do { if (!(c)) { g_fail++; fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #c); } } while (0)
#define MS 1000000ull
int main(void) {
  XnHidden h = {0};
  uint64_t t = 1000 * MS;
  CHECK(!xnHiddenSkip(&h, false, t) && !xnHiddenSkip(&h, true, t));   // hidden, but the surfaces come
  xnHiddenAsked(&h, true, t, t + 5 * MS);
  CHECK(!xnHiddenSkip(&h, true, t + 5 * MS));
  xnHiddenAsked(&h, false, t, t + 1000 * MS); t += 1000 * MS;
  CHECK(xnHiddenSkip(&h, true, t) && xnHiddenSkip(&h, true, t + 9999 * MS) && !xnHiddenSkip(&h, true, t + 10000 * MS));
  CHECK(!xnHiddenSkip(&h, false, t));                                 // visible again: at once, slow or not
  xnHiddenAsked(&h, true, t, t + 300 * MS);
  CHECK(xnHiddenSkip(&h, true, t + 300 * MS));                        // late counts like none
  xnHiddenAsked(&h, true, t, t + 1 * MS);
  CHECK(!xnHiddenSkip(&h, true, t + 1 * MS));
  printf("test_xn_hidden: %s\n", g_fail ? "FAILED" : "all good");
  return g_fail != 0;
}
