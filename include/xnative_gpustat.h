// xnative_gpustat.h: what the GPU driver says about itself, from its IOKit registry entry. No Metal call, so it can be asked
// while the GPU stands still. The numbers are for the whole machine; -1 = the driver does not give that one.
#ifndef XNATIVE_GPUSTAT_H
#define XNATIVE_GPUSTAT_H
#include <stdint.h>

typedef struct { int64_t device_pct, renderer_pct, in_use_bytes, alloc_bytes, resets; } XnGpuStat;
// The question runs on a thread of its own. 0: no answer within limit_ms, or no such entry. A question that never comes back
// costs one thread; while it hangs, no further one is asked.
int xnGpuStatRead(XnGpuStat *out, uint32_t limit_ms);
int xnGpuStatReadWith(int (*ask)(XnGpuStat *), XnGpuStat *out, uint32_t limit_ms);   // for the test
#endif
