// xn_tm_check.h: the running game's check of the texture memory owner (include/xn_tm.h).
//   * xnTmCheckClaims: the owner's "this part equals guest memory" as a claim source of the H check (include/xn_h.h),
//     which converts such parts back on the GPU and compares them with guest memory.
//   * xnTmCheckJoin: two claim sources as one, so a game that keeps surfaces in the old engine checks both.
//   * the [MEMGATE] line that ./xn loop gate judges.
#ifndef XN_TM_CHECK_H
#define XN_TM_CHECK_H
#include <stddef.h>
#include <stdint.h>
#include "xn_h.h"
#include "xn_tm.h"

// The caller fills the first five and zeroes the rest. It must outlive the XnH made from it.
typedef struct XnTmCheck {
  XnTm *tm;
  void *ctx;   // for the functions below
  // The copy -> guest jobs of `handle` over guest [lo_va, hi_va): at most `max` to `out`; returns how many there are.
  uint32_t (*jobs)(void *ctx, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out, uint32_t max);
  // The DXGI format of `handle`. NULL: unknown; then an R11G11B10 texture that holds NaNs is reported as different.
  uint8_t (*format)(void *ctx, uint32_t handle);
  void (*describe)(void *ctx, uint32_t handle, uint32_t page, char *buf, uint32_t cap);   // may be NULL
  // What the check really looked at. xn_h.c does not count a probe without jobs, nor the parts behind its last job, so without these
  // numbers "no violation" could mean "never compared". Atomic: the sampler and the compare thread add to them.
  uint64_t asked;      // probes that asked for jobs
  uint64_t no_jobs;    // ... and got none: nothing was compared
  uint64_t cut_jobs;   // ... and got more than fit: the parts behind the last job were not compared
  uint64_t compared;   // parts compared
  uint64_t gone;       // ... of them, not up to date any more when their bytes were there (H counts them as raced)
} XnTmCheck;
XnHClaims xnTmCheckClaims(XnTmCheck *);
void xnTmCheckReport(const XnTmCheck *, const char *why);   // one [TM_CHECK] line

// `a` (the old engine) and `b` (the new owner) as one source. A handle belongs to one of them at a time. Must outlive the XnH.
typedef struct { XnHClaims a, b; } XnTmJoin;
XnHClaims xnTmCheckJoin(XnTmJoin *);

// What the owner cannot know: 3D frame, Metal's allocated size, the pool that texture storage comes from, what the title
// counts as used in its own texture pool (all in bytes), and the time submits waited for conversions so far.
typedef struct { uint64_t f3d, mtl, tex_pool, title_used; double wait_ms; } XnTmGate;
// Frames between two lines for this value of XNATIVE_MEMGATE (`every`: another number of frames than 30); 0 = off. 2 is 1 and the costly checks (xn_tm_late.h, exec.c: old and new
// answers side by side). 3 is 1 and the timers [EX_F] and [JOBS_F], without those checks.
uint32_t xnTmGateEvery(const char *on, const char *every);
int xnTmGateFormat(char *buf, size_t cap, const XnTmGate *, const XnTmStats *);

// The [TM_LEVELS] line: the last call's counts, and every frame's since the line before.
enum { XN_TM_LEVEL_FRAMES = 30 };
typedef struct {
  uint32_t n;            // frames in here
  uint32_t left_out;     // frames after the 30th without a line; their changes are only in the sums
  uint32_t changes[XN_TM_LEVEL_FRAMES], kept_kib[XN_TM_LEVEL_FRAMES], pieces[XN_TM_LEVEL_FRAMES];
  XnTmLevels now;        // the counts of now, and sums over the frames
  double ms, max_ms;     // the time of xnTmLevelsFrame, all and longest
} XnTmLevelsLine;
void xnTmLevelsAdd(XnTmLevelsLine *, const XnTmLevels *, double ms);
// Empties the line's frames.
int xnTmLevelsFormat(char *buf, size_t cap, uint64_t f3d, XnTmLevelsLine *);
#endif
