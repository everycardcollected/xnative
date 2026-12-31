// Finds what the CPU waited for while the GPU had no work (XNATIVE_GAP_DIAG=<min_us>).
// Unset (default): every hook is one branch on a cached value; nothing is printed or timed. Set: blocking waits of at least min_us (a bare "1" or any
// value below 50 means 500 us) print one line each, on the PASS_PROF clock (CLOCK_UPTIME_RAW seconds == CACurrentMediaTime, as in [PASS_PROF_VM]
// commit=...@ and [PASS_PROF_T] gpu_s / gpu_e), so a gap between commits can be matched to the guest wait that ended it:
// [GUEST_WAIT]        os_win32_thread.c  WaitForSingle/MultipleObjects that blocked (event set_by = the setter)
// [GUEST_FENCE_BLOCK] gfx_fence.c        SetEventOnCompletion(v, NULL) blocking the caller
// [GUEST_FENCE_FIRE]  gfx_fence.c        a fence callback firing (GPU completion -> CPU visible), with its age
// [GUEST_FENCE_POLL]  gfx_fence.c        GetCompletedValue polled below a pending value until it completed
// [GUEST_PACER_WAIT]  gfx_queue.c        WaitFrameEventX(ORIGIN) / PresentX capacity waits
// [P2_WAIT_EV]        exec_metal.m       exec-thread present2 waits (slot ring, slot reuse, sync fallback)
// Spinning on a fence's CPU address (GetCpuAddressX) and GPU label spins cannot be seen from the host.
#ifndef XNATIVE_XN_GAP_DIAG_H
#define XNATIVE_XN_GAP_DIAG_H
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

// 0 = off; otherwise the minimum blocking time (ns) worth a line. Parsed once per translation unit.
static inline uint64_t xnGapDiagMinNs(void) {
  static volatile int64_t cached = -1;
  int64_t v = cached;
  if (__builtin_expect(v >= 0, 1)) return (uint64_t)v;
  const char *e = getenv("XNATIVE_GAP_DIAG");
  long long us = (e && *e) ? atoll(e) : 0;
  v = us <= 0 ? 0 : (us < 50 ? 500000 : (int64_t)us * 1000);
  cached = v;
  return (uint64_t)v;
}
static inline uint64_t xnGapNowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline double xnGapSec(uint64_t ns) { return (double)ns * 1e-9; }
#endif
