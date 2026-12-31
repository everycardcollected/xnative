// Names GPU work that is stuck, and slow residency requests. Log only, whatever memory looks like; the memory guard ([HOST_MEM_GUARD],
// xnative_memguard.h) reports only from 3 s on, and only while memory is short.
// The runtime takes one sample every XN_GPU_STALL_PERIOD_MS on a queue of its own (rt_start_stall_watch) and prints:
// [GPU_STALL stuck]: the oldest unfinished ticket did not finish for XN_GPU_STALL_MS: once per ticket, with its crumb, the queues' event values and
// the driver's own numbers
// [GPU_STALL moved]: that ticket finished: how long it took, what memory did, where the last static request was
// [GPU_STALL running]: a residency request runs for XN_GPU_STALL_MS and has not ended: once per request, so that one that hangs until the process
// ends is in the log ([RESID] and the line below print only at the end)
// [GPU_STALL request]: a residency request of 20 ms or more ended, with the last quick one of the same set before it
// What this can not tell. Metal gives a command buffer's GPU start and end (MTL4CommitFeedback), nothing in between. A buffer that started and then
// waits, for memory to come back or on another queue, counts as busy in ugpu / gpu_ms; so does the driver's "device %". So "stuck, no wait open,
// wired dropped, moved N ms after a static request ended" is evidence for lost memory, not proof. A ticket whose crumb says st=done has left the GPU:
// then the CPU side is late.
#ifndef XNATIVE_GPUSTALL_H
#define XNATIVE_GPUSTALL_H
#include <stddef.h>
#include <stdint.h>
#include "../src/mem/xn_ledger.h"

#define XN_GPU_STALL_PERIOD_MS 50u
#define XN_GPU_STALL_MS 250u
#define XN_GPU_STALL_RING 256u   // 12.8 s of samples

typedef struct {
  uint64_t t_ns, committed, ended;                       // CLOCK_UPTIME_RAW; tickets
  uint64_t wired, free, inactive, compressed;            // bytes, the whole machine; all 0: could not be read
  uint64_t swapins, swapouts;                            // pages since the start of the machine
} XnGpuStallSample;
typedef struct {
  XnGpuStallSample ring[XN_GPU_STALL_RING];
  uint64_t n;                                            // samples so far; the newest is ring[(n - 1) % XN_GPU_STALL_RING]
  uint64_t since_ns;                                     // the last sample with progress, or with nothing to wait for
  XnGpuStallSample from;                                 // that sample
  uint64_t stuck;                                        // the ticket reported as stuck, 0: none
  uint64_t moved_ticket, moved_ns;                       // for the `moved` line
  XnGpuStallSample moved_from;
  uint64_t wired_min, free_min, gap_max_ns;              // since `from`; gap: the longest time between two samples
  uint64_t moved_wired_min, moved_free_min, moved_gap_ns;
  uint64_t running[XN_LEDGER_BUCKET_COUNT];              // the start of the request reported as running
} XnGpuStall;
typedef enum { XN_GS_NONE, XN_GS_STUCK, XN_GS_MOVED } XnGpuStallEvent;

XnGpuStallEvent xnGpuStallStep(XnGpuStall *g, const XnGpuStallSample *s);
// After the step: is the `running` line of this set's request due?
int xnGpuStallRunning(XnGpuStall *g, const XnLedgerResidWatch *w, uint32_t bucket);
size_t xnGpuStallRunningText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, uint32_t bucket, char *out, size_t cap);
// The text of a line, after its tag. w: from xnLedgerResidWatch; ledger_ok: what that returned.
size_t xnGpuStallStuckText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, char *out, size_t cap);
size_t xnGpuStallMovedText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, char *out, size_t cap);
size_t xnGpuStallRequestText(const XnGpuStall *g, const XnLedgerResidRec *slow, const XnLedgerResidRec *quiet, char *out, size_t cap);
#endif
