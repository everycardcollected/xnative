// What the texture memory owner (xn_tm.h) needs from mem, over mem's guard (mem.h: memSetGuard). The host of
// the owner calls the first two from its XnTmHost.page_at and XnTmHost.protect.
//
// Lock order: the owner's `turn`, then mem's lock, then the owner's `state`. xnTmGuardPageAt runs with `state` held and takes
// no lock. xnTmGuardProtect runs with `turn` held and waits for host brackets and stores by hand on the parts: a thread
// that holds a bracket (memHostBegin, memPageHostBegin) must not call xnTmSync*, xnTmMapped or xnTmCollect, nor wait for a
// thread that may.
#ifndef XN_TM_GUARD_H
#define XN_TM_GUARD_H
#include "mem.h"
#include "xn_tm.h"
#ifdef __cplusplus
extern "C" {
#endif

// The page behind va in the GPU's page table now; XN_TM_NO_PAGE if there is none.
uint32_t xnTmGuardPageAt(Mem *, uint64_t va);
// Write-protects the parts; returns once every write begun before is done. Ends the process if the calling thread holds a
// bracket on one of them, or if the guard is not on: the promise cannot be kept, and a copy would go stale unseen.
void xnTmGuardProtect(Mem *, const XnTmArm *arm, uint32_t n);

// On: writes to protected parts call xnTmTouch, and a protected page that is freed and used again is reported with
// xnTmWrote. On before the owner's first xnTmSync* or xnTmMapped; off before xnTmDestroy, when none of them can run any more.
void xnTmGuardOn(Mem *, XnTm *);
void xnTmGuardOff(Mem *);

#ifdef __cplusplus
}
#endif
#endif
