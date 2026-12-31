// xn_tm_cost.h: what texture memory costs the CPU: the steps of a sync, and macOS protection calls (XNATIVE_MEMGATE=1, lines
// [TM_COST] and [TM_PROT]). Only counts and times; nothing reads them to decide anything.
#ifndef XN_TM_COST_H
#define XN_TM_COST_H
#include <stddef.h>
#include <stdint.h>

// Who changes protection: map edits and the rest; memGuardProtect; memMark; an access that faulted and is let through.
enum { XN_COST_OTHER, XN_COST_GUARD, XN_COST_MARK, XN_COST_GRANT, XN_COST_WHO };
// Steps outside the owner's sync: writes reported again, conversions put in the queue (submits only), op_hold, tm_report.
enum { XN_COST_HELD, XN_COST_SEND, XN_COST_HOLD, XN_COST_REPORT, XN_COST_STEPS };

typedef struct {
  // Around the protection calls of one memGuardProtect, memMark or grant on this thread; they nest, the inner one counts. A sync
  // opens XN_COST_MARK around all its marks, so calls of several marks are looked at together.
  void (*open)(int who);
  void (*close)(void);
  // One mprotect of n host pages (16 KiB) from address va on, `want` its new rights. Also in the fault handler: no lock, no malloc.
  void (*call)(uint64_t va, uint64_t n, int want, uint64_t ns);
  void (*armed)(int who, uint32_t page, uint32_t parts);   // these parts of a 64 KiB page lose the right to be written
  void (*wrote)(int who, uint32_t page, uint32_t parts);   // and get it back because of a write
  void (*step)(int step, uint64_t ns);
} XnTmCost;
extern const XnTmCost *_Atomic g_xn_tm_cost;   // xn_prof.c. NULL (the default): off. Set once, never taken back.

static inline const XnTmCost *xnTmCost(void) {
  const XnTmCost *c = __c11_atomic_load(&g_xn_tm_cost, __ATOMIC_ACQUIRE);
  return __builtin_expect(c != NULL, 0) ? c : NULL;
}

// Below: src/exec/xn_tm_cost.c, for the runtime only.
void xnTmCostOn(void);
struct XnTmTimes;
// Both lines, per 3D frame since the last call: "[TM_COST] ...\n[TM_PROT] ...". now: the owner's times, or NULL with the old system.
// One thread.
int xnTmCostFormat(char *buf, size_t cap, uint64_t f3d, const struct XnTmTimes *now);
#endif
