// test_lane_order.m: the question to the GPU whether threads 0 to 31 of a group are one SIMD group (exec_lane_order.h, .inc). Without arguments: the decision alone, no Metal. "text": the question itself, for the compiler. "gpu": also asks this GPU, once as in the
// game and once with lanes turned about on purpose, which must be a no.
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include "../../src/exec/exec_lane_order.inc"
static int bad;
static void is(int ok, const char *what) { if (!ok) { printf("FAIL %s\n", what); bad++; } }
static void all(uint32_t r[XN_LANE_KERNELS][XN_LANE_ROWS]) { for (uint32_t k = 0; k < XN_LANE_KERNELS; k++) for (uint32_t i = 0; i < XN_LANE_ROWS; i++) r[k][i] = kXnLaneRows[i] * XN_LANE_GROUPS; }
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "text")) { puts(lane_order_text(argc > 2).UTF8String); return 0; }   // for the metal compiler
  uint32_t r[XN_LANE_KERNELS][XN_LANE_ROWS]; char say[256] = "";
  all(r); is(xnLaneOrderJudge(r, say, sizeof say) && !say[0], "all in place: yes, and nothing to say");
  unsigned tried = 0;
  for (uint32_t k = 0; k < XN_LANE_KERNELS; k++) for (uint32_t i = 0; i < XN_LANE_ROWS; i++) {   // each number on its own a little wrong
    const uint32_t right = kXnLaneRows[i] * XN_LANE_GROUPS, wrong[] = {0, 1, right - 1u, right + 1u, UINT32_MAX};
    for (unsigned j = 0; j < sizeof wrong / sizeof *wrong; j++) {
      char want[64]; snprintf(want, sizeof want, "groups of %u%s: %u of", kXnLaneRows[i], k ? " with group memory" : "", wrong[j]);
      all(r); r[k][i] = wrong[j]; tried++;
      is(!xnLaneOrderJudge(r, say, sizeof say) && strstr(say, want) == say, want);
    }
  }
  memset(r, 0, sizeof r); is(!xnLaneOrderJudge(r, say, sizeof say), "a GPU that did nothing: no");
  int has64 = 0; for (uint32_t i = 0; i < XN_LANE_ROWS; i++) { is(kXnLaneRows[i] <= 512u, "room in the group memory"); has64 |= kXnLaneRows[i] == 64u; }
  is(has64, "the size of the proven forms");
  is(execLaneOrder() == 1, "nobody asked: yes");
  if (argc > 1 && !strcmp(argv[1], "gpu")) {
    id<MTLDevice> const dev = MTLCreateSystemDefaultDevice();
    is(lane_order_ask(dev, 1, say, sizeof say) == 0 && strstr(say, "groups of ") == say, "lanes turned about: a no that names the group size"); printf("planted: %s\n", say);
    lane_order_start(dev); lane_order_start(dev);
    const int v = execLaneOrder(); is(v, "this GPU"); is(execLaneOrder() == v, "the same answer again");
  }
  printf("test_lane_order: %s, %u wrong counts tried\n", bad ? "FAIL" : "PASS", tried);
  return bad != 0;
}
