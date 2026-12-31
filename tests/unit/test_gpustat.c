// The GPU driver's numbers with a time limit. Reads the IOKit registry only; no Metal, no GPU work.
#include "xnative_gpustat.h"
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static int bad;
static atomic_int hold, asked;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok   " : "WRONG", what); bad += !ok; }
static int stuck(XnGpuStat *s) {
  atomic_fetch_add(&asked, 1);
  while (atomic_load(&hold)) usleep(1000);
  s->resets = 7;
  return 1;
}
static int none(XnGpuStat *s) { (void)s; return 0; }
int main(void) {
  XnGpuStat s = {0};
  check(xnGpuStatRead(&s, 5000) && s.device_pct >= 0 && s.in_use_bytes > 0 && s.resets >= 0, "the driver answers");
  printf("      device=%lld%% in_use=%lld resets=%lld\n", (long long)s.device_pct, (long long)s.in_use_bytes, (long long)s.resets);
  atomic_store(&hold, 1);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  check(!xnGpuStatReadWith(stuck, &s, 100), "a driver that hangs: no answer");
  check(!xnGpuStatReadWith(stuck, &s, 100) && atomic_load(&asked) == 1, "while it hangs, it is not asked again");
  const uint64_t ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000u;
  check(ms >= 200 && ms < 2000, "both came back at their limits");
  atomic_store(&hold, 0);
  check(xnGpuStatReadWith(stuck, &s, 5000) && s.resets == 7, "it answers late: the next question gets an answer");
  check(!xnGpuStatReadWith(none, &s, 5000), "no such entry");
  check(xnGpuStatRead(&s, 5000) && s.in_use_bytes > 0, "the driver again");
  printf("%s\n", bad ? "FAILED" : "all passed");
  return bad != 0;
}
