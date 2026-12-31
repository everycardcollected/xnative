// CPU test of src/exec/exec_dark_watch.h: a road that goes black counts, a dark car that passes does not.
#include <stdio.h>
#include "exec_dark_watch.h"
static DwGrid G[6]; static const DwGrid *P[6]; static int bad;
static void reset(void) { for (int i = 0; i < 6; i++) { P[i] = &G[i]; G[i].f3d = 100u + (uint64_t)i; for (int y = 0; y < kDwH; y++) for (int x = 0; x < kDwW; x++) { G[i].luma[y][x] = 90.0f; G[i].z[y][x] = 0.01f; } } }
static void box(int i, float l, float z) { for (int y = 40; y < 50; y++) for (int x = 10; x < 40; x++) { G[i].luma[y][x] = l; G[i].z[y][x] = z; } }
static void want(const char *w, uint32_t n, uint32_t cells, uint32_t len) { uint32_t l, c = dw_judge(P, n, &l); if (c != cells || l != len) { bad = 1; printf("FAIL %s: %u cells, length %u; expected %u, %u\n", w, c, l, cells, len); } }
int main(void) {
  reset(); want("nothing", 6, 0, 0);
  box(4, 5, 0.01f); want("black for one picture", 6, 300, 1);
  box(3, 5, 0.01f); want("for two", 6, 300, 2);
  box(2, 5, 0.01f); want("for three", 6, 300, 3);
  box(1, 5, 0.01f); want("for four: not this fault", 6, 0, 0);
  reset(); box(4, 5, 0.0f); want("depth lost as well", 6, 300, 1);
  reset(); box(4, 5, 0.05f); want("a dark car passes", 6, 0, 0);
  reset(); box(4, 5, 0.01f); box(5, 90, 0.05f); want("another thing stands there afterwards", 6, 0, 0);
  reset(); box(4, 5, 0.01f); G[5].f3d++; want("a picture is missing", 6, 0, 0);
  reset(); box(4, 30, 0.01f); want("only shade", 6, 0, 0);
  reset(); box(1, 5, 0.01f); want("too few pictures yet", 2, 0, 0);
  puts(bad ? "test_dark_watch: FAILED" : "test_dark_watch: all passed"); return bad;
}
