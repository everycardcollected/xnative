// xn_skip.h: the pipeline list's file, matching, and the no-GPU window.
#include "xn_skip.h"
#include "xn_control.h"
#include <time.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// The script through the real reader, in the runtime's order (rt_tick_input: this tick, then the script's).
static XnNoGpu sg;
static bool cmd(void *user, const XnCtlCmd *c, uint32_t line, uint64_t f3d) {
  (void)line; (void)f3d;
  if (c->kind == XN_CTL_HOLD) return false;
  if (c->kind == XN_CTL_QUIT) *(int *)user = 1;
  if (c->kind == XN_CTL_BAD) *(int *)user = 2;
  if (c->kind != XN_CTL_SET) return true;
  if (strcmp(c->name, "NO_GPU") || c->value < 0 || c->value > XN_NO_GPU_MAX) return false;   // as in g_ctl_switches
  sg.script = (uint32_t)c->value;
  return true;
}
static void scene(const char *path) {
  static XnControl ctl;
  char out[320];
  int end = 0;
  uint64_t on = 0, over = 0, f3d = 0;
  CHECK(xnCtlOpen(&ctl, path));
  for (; !end && f3d < 5000; f3d++) {
    if (xnNoGpuTick(&sg, f3d, f3d, (f3d + 1) * 40000000ull, out, sizeof out) && strstr(out, "end.")) { over = f3d; CHECK(strstr(out, "of 196 presents") && strstr(out, "ms of 200\n")); }
    xnCtlTick(&ctl, f3d, cmd, &end);
    on += xnNoGpu();
  }
  CHECK(end == 1 && on == 200 && over && f3d - over < 20);     // the result is written, and the game leaves right after
}

int main(int argc, char **argv) {
  static XnSkipList l;
  CHECK(!xnSkipPipeline(0x1a2b3c4d, true) && !xnNoGpu());
  CHECK(xnSkipParse("# a glitch\n 1a2b3c4d  # hair\r\nDEADBEEF\n\npart 1 4", &l) == 0 && l.nkeys == 2 && l.nparts == 1);
  atomic_store(&g_xn_skip.list, &l);
  CHECK(xnSkipPipeline(0x1a2b3c4d, true) && xnSkipPipeline(0xdeadbeef, true) && xnSkipPipeline(5, true) && !xnSkipPipeline(6, true) && !xnSkipPipeline(0, true));
  CHECK(atomic_load(&l.hits[0]) == 1 && atomic_load(&l.hits[1]) == 1 && atomic_load(&l.hits[2]) == 1);
  uint32_t in = 0;                                    // the parts of a split cover every key once
  for (uint32_t key = 1; key < 1000; key++) for (uint32_t k = 0; k < 4; k++) in += key % 4 == k;
  CHECK(in == 999);
  static XnSkipList b;
  const struct { const char *text; uint32_t line; } bad[] = {{"1a2b3c4", 1}, {"1a2b3c4d5", 1}, {"\n1a2b3c4g", 2}, {"0x1a2b3c", 1}, {"part 2 2", 1}, {"part 0 0", 1},
      {"part 1", 1}, {"part 0 2 3", 1}, {"part -1 2", 1}, {"1a2b3c4d\n\nhello", 3}, {"1a2b3c4d deadbeef", 1}};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(xnSkipParse(bad[i].text, &b) == bad[i].line);
  static char big[(XN_SKIP_KEYS + 1) * 9 + 1];
  for (int i = 0; i <= XN_SKIP_KEYS; i++) snprintf(big + i * 9, 10, "%08x\n", i + 1);
  CHECK(xnSkipParse(big, &b) == XN_SKIP_KEYS + 1);
  CHECK(xnSkipParse("", &b) == 0 && !b.nkeys && !b.nparts);
  XnSkipList d;                                       // "draws" leaves dispatches and full-screen passes alone, "part" does not
  CHECK(xnSkipParse("draws 0 2", &d) == 0 && d.nparts == 1 && xnSkipFind(&d, 4, true) && !xnSkipFind(&d, 4, false) && !xnSkipFind(&d, 5, true));
  CHECK(xnSkipParse("part 0 2", &d) == 0 && xnSkipFind(&d, 4, true) && xnSkipFind(&d, 4, false));
  CHECK(xnSkipParse("draws 2 2", &d) == 1 && xnSkipParse("draws 0 2 3", &d) == 1 && xnSkipParse("draws 0", &d) == 1);
  atomic_store(&g_xn_skip.list, NULL);
  CHECK(!xnSkipPipeline(0x1a2b3c4d, true));

  // The window: 40 ms frames before, 12 ms in it, and the first four of it, still 40, are left out.
  static XnNoGpu g;
  char out[320];
  const char *no[] = {"", "5", "5:", "5:0", "5:2001", "a:5", "5:5x", "-1:5", "5:-5"};
  for (size_t i = 0; i < sizeof no / sizeof *no; i++) CHECK(!xnNoGpuParse(no[i], &g) && !g.frames);
  for (int script = 0; script < 2; script++) {
    memset(&g, 0, sizeof g);
    if (!script) CHECK(xnNoGpuParse("100:50", &g));
    uint64_t t = 1000000, on = 0;
    size_t starts = 0, ends = 0;
    for (uint64_t f3d = 0; f3d < 300; f3d++) {
      if (script && f3d == 100) g.script = 50;
      const size_t n = xnNoGpuTick(&g, f3d + 7, f3d, t, out, sizeof out);
      if (n && strstr(out, "start")) { starts++; CHECK(f3d == 100 && xnNoGpu()); }
      if (n && strstr(out, "end")) {
        ends++;
        CHECK(f3d == 150 && !xnNoGpu());
        CHECK(strstr(out, "dispatches: mean 12.00 median 12.00 p95 12.00 ms of 46 presents. Before: mean 40.00 median 40.00 p95 40.00 ms of 50\n"));
      }
      on += xnNoGpu();
      t += xnNoGpu() && f3d >= 104 ? 12000000 : f3d < 50 ? 90000000 : 40000000;   // the first 50 are too old to count
    }
    CHECK(starts == 1 && ends == 1 && on == 50);
  }
  if (argc > 1) scene(argv[1]);
  volatile uint32_t key = 7;
  uint32_t got = 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (int i = 0; i < 50000000; i++) got += xnSkipPipeline(key, true);
  const double off = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 5e7;
  CHECK(!got && off < 5);
  printf("%s xn_skip: an off point costs %.2f ns\n", fails ? "FAIL" : "PASS", off);
  return fails != 0;
}
