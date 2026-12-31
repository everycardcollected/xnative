// See storm_mock_dev.c.
#ifndef XNATIVE_STORM_MOCK_DEV_H
#define XNATIVE_STORM_MOCK_DEV_H

#include <stddef.h>
#include <stdint.h>
#include "gfx.h"
#include "gfx_front.h"
#include "exec_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  STORM_SCHED_ZERO_LAG   = 0,  // complete every ticket immediately (0 lag)
  STORM_SCHED_RANDOM_LAG = 1,  // seeded out-of-order completion holding up to max_lag tickets
  STORM_SCHED_BURST      = 2,  // accumulate bursts up to max_lag then drain in shuffled order
  STORM_SCHED_MANUAL     = 3,  // tickets stay in flight until explicitly completed/drained
} StormScheduleMode;

typedef struct {
  uint64_t dummy_bound_rows;             // draw/dispatch sampled a row whose texture is unmaterialized/dummy
  uint64_t rows_retired_under_queued_work; // row retired while in-flight ticket uses it, or sampled with stale gen
  uint64_t dead_handles;                 // draw/job/view/drop touched dead or [ALLOC_YOUNG] handle
  uint64_t dead_handle_converts;         // conversion job emitted for a dead texture handle
  uint64_t alloc_young_drops;            // ed_drop fired while last_used_ticket > ended_frontier
  uint64_t exec_faults;                  // unexpected execFault count
  uint64_t gfx_faults;                   // unexpected gfxFault count
  uint64_t max_observed_lag;             // max (committed - ended) observed
  uint64_t tickets_committed;
  uint64_t tickets_completed;
  uint64_t ops_batches_executed;
  uint64_t draws_executed;
  uint64_t dispatches_executed;
  uint64_t converts_executed;
  uint64_t map_edits_applied;
  uint64_t presents_completed;
  uint64_t live_handles;                 // live ExecObject count (must be 0 at end)
  uint64_t live_rows;                    // live view row count (must be 0 at end)
  uint64_t ledger_bytes_live;            // tracked materialized texture bytes (must be 0 at end)
  uint64_t ledger_bytes_peak;
} StormInvariants;

typedef struct StormMockEnv StormMockEnv;

typedef struct {
  uint32_t queues;
  uint32_t view_rows;
  uint32_t sampler_rows;
  uint32_t hw_queues;           // 1 default
  StormScheduleMode sched;
  uint32_t max_lag;             // max submissions held in flight (0..400)
  uint64_t rng_seed;
  int expect_exec_fault;        // 1 for failed_producer seed (allows expected device-lost fault)
  int has_window;               // 1 to exercise windowed PRESENT2 -> show2 -> gfxFramePacerMarkPresented handoff
} StormMockConfig;

StormMockEnv *stormMockCreate(const StormMockConfig *cfg);
void stormMockDestroy(StormMockEnv *env);

Mem *stormMockMem(StormMockEnv *env);
Tex *stormMockTex(StormMockEnv *env);
Exec *stormMockExec(StormMockEnv *env);
ID3D12Device2 *stormMockDevice(StormMockEnv *env);
GfxFramePacer *stormMockPacer(StormMockEnv *env);
void stormMockGetPacerStats(StormMockEnv *env, GfxFramePacerStats *out);
uint64_t stormMockMaxExecFrameLag(StormMockEnv *env);

// Snapshot of current always-on invariants (thread-safe).
void stormMockGetInvariants(StormMockEnv *env, StormInvariants *out);

// Reserve a host-committed VA slot with optional initial GPU sparse mapping (gpu_mapped=0 -> MEM_NONE until map_pages!).
int stormMockAllocVaSlot(StormMockEnv *env, uint32_t pages, int gpu_mapped, uint64_t *out_va);
void stormMockFreeVaSlot(StormMockEnv *env, uint64_t va, uint32_t pages);

// Synthetic valid DXBC+XBCH+FSSM shader container (caller frees returned buffer).
uint8_t *stormMakeShaderBlob(uint32_t id, ShaderStage stage, uint32_t user_words, size_t *out_len);

// Completion scheduler & fault-injection controls.
void stormMockSetSchedule(StormMockEnv *env, StormScheduleMode sched, uint32_t max_lag);
void stormMockTickCompletions(StormMockEnv *env, uint32_t max_to_complete);
void stormMockDrainCompletions(StormMockEnv *env);
int  stormMockWaitIdleTimeoutMs(StormMockEnv *env, uint32_t timeout_ms);
void stormMockStartAsyncTicker(StormMockEnv *env, uint32_t interval_us);
void stormMockStopAsyncTicker(StormMockEnv *env);
void stormMockArmFailNextTicket(StormMockEnv *env, int enable);
uint64_t stormMockCommittedTickets(StormMockEnv *env);
uint64_t stormMockCompletedTickets(StormMockEnv *env);
int stormMockLastFault(StormMockEnv *env, char out[256]);

// For --neg: fires ed_row(row) while a ticket in flight still uses it.
void stormMockInjectRowRetireNow(StormMockEnv *env, uint32_t row);

// Hooks for --neg:
void stormMockEnableDemat(StormMockEnv *env);
void stormMockArmFailNextViewRowAfterTake(StormMockEnv *env, int enable);
void stormMockSetJobsHook(StormMockEnv *env, void (*fn)(void *), void *ctx);
// Trigger mock Mem's registered tex_store MemTouch callback for [va, va + bytes) with access (MEM_R or MEM_W).
int  stormMockTouch(StormMockEnv *env, uint64_t va, uint64_t bytes, uint32_t access);

// The game's GfxFramePacer connected to exec.c, with an ExecFence per slot and the PRESENT2 handoff.
HRESULT stormPacerSetInterval(StormMockEnv *env, uint32_t interval_us, uint32_t period, uint32_t flags);
HRESULT stormPacerScheduleEvent(StormMockEnv *env, uint32_t event_type, uint32_t offset_us, uint32_t flags);
HRESULT stormPacerWaitEvent(StormMockEnv *env, uint32_t event_type, uint32_t timeout_ms, uint32_t flags,
                            uint64_t *in_out_token, int *out_token_written);
// Returns S_OK (0), S_FALSE (1), or E_FAIL on dead executor / safety deadline timeout.
HRESULT stormPacerWaitOrigin(StormMockEnv *env, uint32_t timeout_ms, uint64_t *out_token);
// Returns 1 if presented, 0 if dropped (DO_NOT_WAIT when in_flight >= N=2), -1 on dead executor / stall timeout.
int stormPacerPresent(StormMockEnv *env, uint32_t queue, ExecHandle tex_h, uint64_t token, uint32_t flags);
// For --neg. stormPacerInjectUnpacedPresent: a present that goes to exec.c past the pacer's limit of N=2. stormPacerInjectTokenInflation: drops
// pending_token before the next ORIGIN poll, so that the pacer makes a token twice.
int stormPacerInjectUnpacedPresent(StormMockEnv *env, uint32_t queue, ExecHandle tex_h, uint64_t token);
void stormPacerInjectTokenInflation(StormMockEnv *env);

#ifdef __cplusplus
}
#endif
#endif
