// The guard that ends the program before the Mac runs out of memory (xnative_memguard.h), CPU only. The samples were measured in the game on a Mac
// with 48 GB: two runs that hung, with 0.68 and 0.23 GB free while no ticket ended for 15 s and more with work in flight, and a healthy one, with 0.1
// to 0.5 GB free for minutes while tickets went on ending. --neg: claims that the second hang does not trip the guard, which must fail.
#include "xnative_memguard.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

#define GB(x) ((uint64_t)((x) * 1073741824.0))
#define MS(x) ((uint64_t)(x) * 1000000ull)
static const uint64_t kPhys48 = 51539607552ull; // hw.memsize on the 48 GB machine

// The breakdown for the log reads the host's figures; it must agree with the value the guard decides by.
static void test_vm_stats_breakdown(void) {
  XnVmStats v;
  CHECK(xnMemGuardVmStats(NULL) == 0, "NULL out is rejected");
  CHECK(xnMemGuardVmStats(&v) == 1, "host VM stats are readable");
  CHECK(v.free_bytes + v.spec_bytes + v.inactive_bytes > 0, "some free/spec/inactive memory exists");
  CHECK(v.pageins > 0, "lifetime pageins are nonzero on a booted host");
  // free+spec moves between samples; it must land in the same ballpark as xnMemGuardHostFreeBytes().
  const uint64_t hf = xnMemGuardHostFreeBytes();
  const uint64_t ours = v.free_bytes + v.spec_bytes;
  const uint64_t diff = hf > ours ? hf - ours : ours - hf;
  CHECK(hf && diff <= GB(2.0), "free+spec matches xnMemGuardHostFreeBytes within 2 GB");
}

// Stalled or dead: `ended` stands still for stall_ms (little free, a large GPU footprint), then goes on. Returns the time of the first event `want`
// in ms since the stall began, or -1.
typedef struct { int stall_at, recovered_at, trip_at; } StepTimes;
static StepTimes step_run(XnMemGuard *g, uint32_t stall_ms, int gpu_faulted, uint64_t t0_ms) {
  StepTimes r = {-1, -1, -1};
  // One progress sample opens the window at t0.
  CHECK(xnMemGuardStep(g, MS(t0_ms), GB(0.2), GB(19.6), kPhys48, 26000, 25953, 0) == XN_MG_OK, "progress sample is OK");
  for (uint32_t t = XN_MEMGUARD_PERIOD_MS; t <= stall_ms; t += XN_MEMGUARD_PERIOD_MS) {
    XnMemGuardEvent ev = xnMemGuardStep(g, MS(t0_ms + t), GB(0.2), GB(19.6), kPhys48, 26000, 25953, gpu_faulted);
    if (ev == XN_MG_STALL) { CHECK(r.stall_at < 0, "STALL reported once per episode"); r.stall_at = (int)t; }
    if (ev == XN_MG_RECOVERED) CHECK(0, "no recovery while frozen");
    if (ev == XN_MG_TRIP) { r.trip_at = (int)t; break; }
  }
  if (r.trip_at < 0) {
    XnMemGuardEvent ev = xnMemGuardStep(g, MS(t0_ms + stall_ms + XN_MEMGUARD_PERIOD_MS), GB(0.2), GB(19.6), kPhys48,
                                        26004, 25960, gpu_faulted);
    if (ev == XN_MG_RECOVERED) r.recovered_at = (int)(stall_ms + XN_MEMGUARD_PERIOD_MS);
  }
  return r;
}

static void test_step_stall_recovers(void) {
  XnMemGuard g = {0};
  StepTimes r = step_run(&g, 3500, 0, 1000);
  CHECK(r.stall_at >= (int)XN_MEMGUARD_STALL_MS && r.stall_at <= (int)(XN_MEMGUARD_STALL_MS + 2u * XN_MEMGUARD_PERIOD_MS),
        "(a) 3.5 s stall: STALL at ~3 s");
  CHECK(r.trip_at < 0 && !g.tripped, "(a) 3.5 s stall does not trip");
  CHECK(r.recovered_at > 0 && g.recoveries == 1u && !g.stalled_logged, "(a) RECOVERED once tickets end, recoveries == 1");
  CHECK(xnMemGuardStep(&g, MS(6000), GB(0.2), GB(19.6), kPhys48, 26010, 25970, 0) == XN_MG_OK, "(a) progress after recovery is OK");
  // Re-armed: a second stall is reported again and recovers again.
  StepTimes r2 = step_run(&g, 3500, 0, 10000);
  CHECK(r2.stall_at >= (int)XN_MEMGUARD_STALL_MS && r2.recovered_at > 0 && g.recoveries == 2u && !g.tripped,
        "(a) re-armed: second stall reported and recovered");
}

static void test_step_faulted_trips(void) {
  XnMemGuard g = {0};
  StepTimes r = step_run(&g, 3500, 1, 1000);
  CHECK(r.trip_at >= (int)XN_MEMGUARD_STALL_MS && r.trip_at <= (int)(XN_MEMGUARD_STALL_MS + XN_MEMGUARD_PERIOD_MS),
        "(b) GPU fault + 3 s stall trips immediately");
  CHECK(g.tripped && xnMemGuardStep(&g, MS(99999), GB(8), GB(1), kPhys48, 1, 1, 0) == XN_MG_TRIP, "(b) trip is sticky");
  // A fault with the GPU still finishing tickets is not this guard's to stop.
  XnMemGuard h = {0};
  int bad = 0;
  for (uint64_t i = 0; i < 60; i++)
    if (xnMemGuardStep(&h, MS(1000 + i * XN_MEMGUARD_PERIOD_MS), GB(0.2), GB(19.6), kPhys48, 26000 + i + 2, 26000 + i, 1) != XN_MG_OK) bad++;
  CHECK(!bad && !h.tripped, "(b) GPU fault while tickets keep ending does not trip");
}

static void test_step_long_stall_trips(void) {
  XnMemGuard g = {0};
  StepTimes r = step_run(&g, 12000, 0, 1000);
  CHECK(r.stall_at >= (int)XN_MEMGUARD_STALL_MS && r.stall_at <= (int)(XN_MEMGUARD_STALL_MS + 2u * XN_MEMGUARD_PERIOD_MS),
        "(c) STALL at ~3 s");
  CHECK(r.trip_at >= (int)XN_MEMGUARD_FATAL_MS && r.trip_at <= (int)(XN_MEMGUARD_FATAL_MS + 2u * XN_MEMGUARD_PERIOD_MS),
        "(c) TRIP at ~8 s");
  CHECK(g.tripped && g.recoveries == 0u, "(c) tripped, no recovery");
  // A long stall with plenty of free memory still trips at 8 s (free+spec fluctuates while wiring) ...
  XnMemGuard h = {0};
  int trip_at = -1, stalls = 0;
  for (uint32_t t = 0; t <= 12000; t += XN_MEMGUARD_PERIOD_MS) {
    XnMemGuardEvent ev = xnMemGuardStep(&h, MS(1000 + t), GB((t / 250u) % 2u ? 8.0 : 0.3), GB(19.6), kPhys48, 26000, 25953, 0);
    if (ev == XN_MG_STALL) stalls++;
    if (ev == XN_MG_TRIP) { trip_at = (int)t; break; }
  }
  CHECK(trip_at >= (int)XN_MEMGUARD_FATAL_MS && stalls == 0, "(c) fluctuating free+spec: no STALL, TRIP at ~8 s");
  // ... but not with a small Metal footprint, nor with nothing in flight.
  XnMemGuard k = {0};
  for (uint32_t t = 0; t <= 20000; t += XN_MEMGUARD_PERIOD_MS)
    (void)xnMemGuardStep(&k, MS(1000 + t), GB(0.2), GB(4.0), kPhys48, 26000, 25953, 0);
  CHECK(!k.tripped, "(c) small GPU footprint never trips");
  XnMemGuard m = {0};
  for (uint32_t t = 0; t <= 20000; t += XN_MEMGUARD_PERIOD_MS)
    (void)xnMemGuardStep(&m, MS(1000 + t), GB(0.2), GB(19.6), kPhys48, 25953, 25953, 0);
  CHECK(!m.tripped && !m.stalled_logged, "(c) idle GPU never stalls or trips");
}

static void test_vm_pressure_level(void) {
  const int lv = xnMemGuardVmPressureLevel();
  CHECK(lv == 0 || lv == 1 || lv == 2 || lv == 4, "(d) pressure level is 0, 1, 2 or 4");
  CHECK(xnMemGuardPressureName(lv) != NULL, "(d) pressure name non-NULL");
  CHECK(strcmp(xnMemGuardPressureName(1), "normal") == 0 && strcmp(xnMemGuardPressureName(2), "warn") == 0 &&
        strcmp(xnMemGuardPressureName(4), "critical") == 0 && strcmp(xnMemGuardPressureName(7), "unknown") == 0,
        "(d) pressure names");
  printf("test_memguard: host VM pressure level %d (%s)\n", lv, xnMemGuardPressureName(lv));
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    XnMemGuard g = {0};
    CHECK(step_run(&g, 12000, 0, 1000).trip_at < 0, "neg: claims the r6 wedge is safe");
    fprintf(stderr, "test_memguard --neg: %d failed as expected\n", g_fail);
    return g_fail ? 1 : 0;
  }
  test_vm_stats_breakdown();
  test_step_stall_recovers();
  test_step_faulted_trips();
  test_step_long_stall_trips();
  test_vm_pressure_level();
  if (g_fail) { fprintf(stderr, "test_memguard: %d passed, %d FAILED\n", g_pass, g_fail); return 1; }
  printf("test_memguard: ALL %d CHECKS PASSED\n", g_pass);
  return 0;
}
