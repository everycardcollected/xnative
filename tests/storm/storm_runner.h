// Plays a trace through gfx, tex_store and exec.c with seeded completion times, and checks what must always hold.
#ifndef XNATIVE_STORM_RUNNER_H
#define XNATIVE_STORM_RUNNER_H

#include <stdint.h>
#include "storm_mock_dev.h"
#include "storm_trace.h"

// N = 2 frames is written out here, so that a change of the header's macro is noticed.
enum { STORM_FIXED_MAX_IN_FLIGHT = 2u };

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  StormScheduleMode sched;
  uint32_t max_lag;           // completion lag budget (e.g. 0, 64, 400)
  uint64_t rng_seed;
  uint32_t drain_timeout_ms;  // bounded wait for idle at drain/teardown (default 3000 ms)
  int expect_exec_fault;      // 1 for failed_producer seed
  int allow_dead_exec;        // 1 if exec is expected to be dead at teardown (failed_producer)
} StormRunOpts;

typedef struct {
  int passed;                 // 1 iff 0 invariant violations & clean teardown & bounded lag
  int timed_out;              // 1 if drain timed out (e.g. deadlock / missed label wake / held fence)
  int exec_dead;              // 1 if execIsDead() at end
  uint32_t ops_executed;
  uint32_t live_com_at_end;   // gfxLiveObjects() before device Release (must be 0)
  StormInvariants inv;        // snapshot right before device/exec teardown
  StormInvariants inv_end;    // final live_handles / live_rows / ledger_bytes after drain+release
  GfxFramePacerStats pacer;   // the counts of the real GfxFramePacer
  uint64_t max_exec_frame_lag;// independent exec.c-measured max in-flight frames
  char fail_reason[256];
} StormRunReport;

// Plays `tr` and checks everything.
int stormRunTrace(const StormTrace *tr, const StormRunOpts *opts, StormRunReport *out);

#ifdef __cplusplus
}
#endif
#endif
