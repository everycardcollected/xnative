#include "xn_tm_guard.h"
#include "xn_tm_cost.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

_Static_assert(sizeof(XnTmArm) == 8 && offsetof(XnTmArm, page) == 0 && offsetof(XnTmArm, parts) == 4, "an arm is {page, parts}");
_Static_assert(MEM_NONE == XN_TM_NO_PAGE, "no page");
_Static_assert(MEM_PHYS_PAGES == XN_TM_PAGES, "PAGES_MAX of core.rs");

uint32_t xnTmGuardPageAt(Mem *m, uint64_t va) {
  const uint32_t p = memGpuPageAt(m, va);
  return p < MEM_PHYS_PAGES ? p : XN_TM_NO_PAGE;   // host-only memory has no page number the owner could protect
}

static void check(MemErr e, uint32_t n, uint32_t page) {
  if (e == MEM_OK) return;
  fprintf(stderr, "[RED] xn_tm_guard: cannot protect %u part(s) or page(s) from page %u: %s\n", n, page,
          e == MEM_BUSY ? "the calling thread holds a host bracket on one of them (memHostBegin / memPageHostBegin); it must "
                          "end the bracket before it calls xnTmSync*, xnTmMapped or xnTmCollect"
          : e == MEM_NOT_RESERVED ? "the guard is not on (xnTmGuardOn)"
                                  : memText(e));
  abort();
}
void xnTmGuardProtect(Mem *m, const XnTmArm *arm, uint32_t n) {
  if (!n) return;
  const XnTmCost *c = xnTmCost();
  if (c) {
    c->open(XN_COST_GUARD);
    for (uint32_t i = 0; i < n; i++) c->armed(XN_COST_GUARD, arm[i].page, arm[i].parts);   // before a write can fault on it
  }
  const MemErr e = memGuardProtect(m, (const uint32_t (*)[2])arm, n);
  if (c) c->close();
  check(e, n, arm[0].page);
}

static uint32_t touch(void *tm, uint32_t page, uint32_t part) {
  const uint32_t may = xnTmTouch(tm, page, part);
  const XnTmCost *c = xnTmCost();
  if (c) c->wrote(XN_COST_GUARD, page, may | 1u << part);
  return may;
}
// Position 0: no GPU work is behind it. The zeros are there before the page can be protected, so converted, again.
static void fresh(void *tm, uint32_t page, uint32_t parts) { xnTmWrote(tm, page, parts, XN_TM_W_CPU, 0); }

void xnTmGuardOn(Mem *m, XnTm *tm) { memSetGuard(m, touch, fresh, tm); }
void xnTmGuardOff(Mem *m) { memSetGuard(m, NULL, NULL, NULL); }
