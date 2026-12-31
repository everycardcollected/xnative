// xn_pass_prof_obs.h: the encoder-level pass profile (PASS_PROF `enc`) as an observer. Serves runtime mode (`execSetPassProf(e,
// EXEC_PASS_PROF_ENC)` -> `execTakePassProf(e, &snap)`) and single-frame env mode (`XNATIVE_PASS_PROF=<f>`, default `enc`). The
// mid-encoder modes (`barrier` / `pipe`) are not observers.
#ifndef XNATIVE_XN_PASS_PROF_OBS_H
#define XNATIVE_XN_PASS_PROF_OBS_H

#include "exec_dev.h"
#include "xn_observer.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnPassProfObs XnPassProfObs;

typedef struct {
  // 0 = runtime mode (records all tickets, prints f=1, keeps the segment list for the snapshot); >0 = single-frame mode (records only
  // tickets with frame_3d == target_frame, prints the summary once frame_3d > target_frame and all submitted tickets are complete).
  uint64_t target_frame;
  int record_segs;  // 1 to capture ExecPassProfSeg[] for ExecPassProfSnapshot
  int print_lines;  // 1 to print [PASS_PROF_T]/[PASS_PROF]/[PASS_PROF_SUM]/[PASS_PROF_TOP] to stderr
} XnPassProfObsConfig;

// Create an encoder-level PASS_PROF observer instance (pure C11, per-Exec state).
XnPassProfObs *xnPassProfObsCreate(const XnPassProfObsConfig *cfg);

// Fill an `XnObserver` registration descriptor bound to `obs` (`caps = XN_OBS_CAP_TIMESTAMPS`). Caller registers it on `XnObserverHub`
// via `xnObserverHubAdd()` outside `e->lock`.
void xnPassProfObsFillDescriptor(XnPassProfObs *obs, const char *name, XnObserver *out_desc);

// Finalize summary and optionally populate `out_snap` (`mode = EXEC_PASS_PROF_ENC`). Caller must have already removed `obs` from its
// `XnObserverHub` (or drained the hub) so no callbacks are in flight. Returns 1 if >=1 ticket was recorded, 0 otherwise.
int xnPassProfObsFinish(XnPassProfObs *obs, ExecPassProfSnapshot *out_snap);

// Lock-free query: returns 1 once single-frame env summary has been detached & emitted (all
// target-frame tickets completed so caller may detach the observer cleanly on the next ticket).
int xnPassProfObsIsSummaryEmitted(const XnPassProfObs *obs);
uint32_t xnPassProfObsSegCount(const XnPassProfObs *obs);

// Destroy `obs` and free all owned memory (if `flush_summary != 0` and summary was not yet emitted and >=1 ticket was recorded, emits
// `[PASS_PROF_SUM]`/`[PASS_PROF_TOP]` first). Caller must guarantee no callbacks are in flight (removed or hub drained).
void xnPassProfObsDestroy(XnPassProfObs *obs, int flush_summary);

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_XN_PASS_PROF_OBS_H
