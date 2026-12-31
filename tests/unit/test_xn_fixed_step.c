#include "xn_fixed_step.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

int main(void) {
  XnFixedStep s = {0};
  // Off: real time everywhere, and turning it on later continues from the last stored value.
  CHECK(xnFixedQpc(&s, 0x22266ba, 1000, true) == 1000); // nothing stored yet
  CHECK(xnFixedQpc(&s, 0x22266de, 1005, false) == 1005);
  CHECK(xnFixedQpc(&s, 0x22266ba, 9000, false) == 9000);
  CHECK(xnFixedQpc(&s, 0x22266de, 9005, false) == 9005);
  uint64_t start = 9005;
  for (uint64_t f = 1; f <= 1000; f++) { // on: 1/30 s per frame whatever the real clock does
    uint64_t real = 9005 + f * 470000 + (f % 7) * 31000;
    uint64_t now = xnFixedQpc(&s, 0x22266ba, real, true);
    CHECK(now - start == XN_FIXED_STEP_TICKS);
    start = xnFixedQpc(&s, 0x22266de, real + 50, true);
    CHECK(start == now);
  }
  // Every other caller keeps real time; seeds are constant, non-zero and differ per site.
  CHECK(xnFixedQpc(&s, 0x22266bb, 77, true) == 77);
  CHECK(xnFixedQpc(&s, 0, 78, true) == 78);
  for (uint32_t i = 0; i < XN_FIXED_SEEDS; i++) {
    uint64_t v = xnFixedQpc(&s, xn_fixed_seed_rva[i], 1, false);
    CHECK(v && v == xnFixedQpc(&s, xn_fixed_seed_rva[i], 999, true));
    CHECK(s.seed_hits[i] == 2);
    for (uint32_t j = 0; j < i; j++) CHECK(v != xnFixedQpc(&s, xn_fixed_seed_rva[j], 1, true) && (s.seed_hits[j] -= 1));
  }
  puts("test_xn_fixed_step: ok");
  return 0;
}
