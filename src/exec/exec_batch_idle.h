// exec_batch_idle.h: early TicketBatch flush when hw0 is idle or nearly so. Pure C11, no Metal; shared by exec.c and unit tests.
// With no GPU ticket in flight on hw0 (hw_out == 0), holding encoded SUBMIT work in an open TicketBatch while the CPU translates more
// streams starves the GPU. Flushing at SUBMIT boundaries wakes hw0 at once. While hw0 is busy, the 2048-op / 64-item coalescing applies.
#ifndef XNATIVE_EXEC_BATCH_IDLE_H
#define XNATIVE_EXEC_BATCH_IDLE_H

#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_BATCH_IDLE_PRE_OPS         = 64u,
  XN_BATCH_IDLE_PRE_DRAWS       = 16u,
  XN_BATCH_IDLE_POST_SOPS       = 128u,
  XN_BATCH_IDLE_POST_BOPS       = 256u,
  XN_BATCH_IDLE_RUNWAY_MAX_HW0  = 1u,        // flush between SUBMITs when hw0_out <= this
  XN_BATCH_IDLE_RUNWAY_OPS      = 256u,      // op threshold when hw0_out == 1
  XN_BATCH_IDLE_RUNWAY_DRAWS    = 64u,       // draw threshold when hw0_out == 1
  XN_BATCH_IDLE_RUNWAY_TIME_NS  = 800000u,   // 0.8 ms of CPU encode time in the open hw0 batch
};

struct Exec;
typedef void *(*ExecFreshMapBeginFn)(void *ctx, int fresh_map);
typedef void  (*ExecFreshMapEndFn)(void *ctx, uint64_t ticket, int barrier, int used_map_q);
void execSetFreshMapHooks(struct Exec *e, ExecFreshMapBeginFn begin_fn, ExecFreshMapEndFn end_fn, void *ctx);


// Common eligibility gate: batch open on hw0, at least one complete SUBMIT already in b (never splits a preceding CONVERT from its
// consuming SUBMIT), not an isolated up_maint upload batch, and not while recording.
static inline int xnBatchIdleEligible(int open, uint32_t hw, uint32_t nsubs,
                                      int up_maint, int rec_on) {
  return (open && hw == 0u && nsubs > 0u && !up_maint && !rec_on) ? 1 : 0;
}

// Flush before a SUBMIT? With hw0 idle: at 64 ops / 16 draws. With one ticket left (hw0_out == 1): once the open batch holds >= 256 ops,
// >= 64 draws, or >= 0.8 ms of CPU encode time. Only between complete SUBMITs.
static inline int xnBatchIdleShouldPreFlushRunway(int open, uint32_t hw, uint32_t nsubs,
                                                  int up_maint, int rec_on,
                                                  uint32_t b_ops, uint32_t b_draws,
                                                  uint64_t elapsed_ns, uint32_t hw0_out) {
  if (!xnBatchIdleEligible(open, hw, nsubs, up_maint, rec_on)) return 0;
  if (hw0_out == 0u) {
    return (b_ops >= XN_BATCH_IDLE_PRE_OPS || b_draws >= XN_BATCH_IDLE_PRE_DRAWS) ? 1 : 0;
  }
  if (hw0_out <= XN_BATCH_IDLE_RUNWAY_MAX_HW0) {
    return (b_ops >= XN_BATCH_IDLE_RUNWAY_OPS || b_draws >= XN_BATCH_IDLE_RUNWAY_DRAWS ||
            elapsed_ns >= (uint64_t)XN_BATCH_IDLE_RUNWAY_TIME_NS) ? 1 : 0;
  }
  return 0;
}

// Flush after a SUBMIT? When more work is queued (or an execBatchBegin..End block is open) and the SUBMIT was substantial: hw0_out == 0:
// s_nops >= 128 || b_ops >= 256; hw0_out == 1: b_ops >= 256 || b_draws >= 64 || elapsed_ns >= 0.8 ms.
static inline int xnBatchIdleShouldPostFlushRunway(int open, uint32_t hw, uint32_t nsubs,
                                                   int up_maint, int rec_on,
                                                   int more_queued, uint32_t s_nops, uint32_t b_ops,
                                                   uint32_t b_draws, uint64_t elapsed_ns, uint32_t hw0_out) {
  if (!xnBatchIdleEligible(open, hw, nsubs, up_maint, rec_on)) return 0;
  if (!more_queued) return 0;
  if (hw0_out == 0u) {
    return (s_nops >= XN_BATCH_IDLE_POST_SOPS || b_ops >= XN_BATCH_IDLE_POST_BOPS) ? 1 : 0;
  }
  if (hw0_out <= XN_BATCH_IDLE_RUNWAY_MAX_HW0) {
    return (b_ops >= XN_BATCH_IDLE_RUNWAY_OPS || b_draws >= XN_BATCH_IDLE_RUNWAY_DRAWS ||
            elapsed_ns >= (uint64_t)XN_BATCH_IDLE_RUNWAY_TIME_NS) ? 1 : 0;
  }
  return 0;
}

// When loop() is about to sleep for execBatchEnd() (batch_depth > 0) with encoded SUBMITs in an open hw0 batch: flush first if hw0_out <=
// 1 and the batch meets the bounds above, or the GPU starves while the CPU translates.
static inline int xnBatchIdleShouldFlushBeforeBatchSleep(int open, uint32_t hw, uint32_t nsubs,
                                                         int up_maint, int rec_on,
                                                         uint32_t b_ops, uint32_t b_draws,
                                                         uint64_t elapsed_ns, uint32_t hw0_out) {
  return xnBatchIdleShouldPreFlushRunway(open, hw, nsubs, up_maint, rec_on,
                                         b_ops, b_draws, elapsed_ns, hw0_out);
}

// May loop() hold an upload batch open for a moment to coalesce a streaming burst? Not when hw0 is idle: that would leave the GPU empty
// for up to 400 us. When hw0 is busy, yes, for only_revive_uploads and decoupled HW2 only_ds_early batches.
static inline int xnBatchIdleAllowUploadLinger(uint32_t hw,
                                               int only_revive, int only_ds_early,
                                               uint32_t hw0_out) {
  if (only_revive) {
    if (hw == 0u && hw0_out == 0u) return 0;
    return 1;
  }
  if (only_ds_early && hw == 2u && hw0_out >= 1u) return 1;
  return 0;
}

#ifdef __cplusplus
}
#endif
#endif
