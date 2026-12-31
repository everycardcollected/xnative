// The title patch (xn_title_patch.h). Included once by xnative_run.m. The patch "real-step" is on by default; XNATIVE_REAL_STEP=0 leaves it out
// (above 30 FPS the world then runs too fast).
#include "xn_title_patch.h"

static bool rt_tp_read(void *ctx, uint32_t rva, void *dst, uint32_t n) {
  XnRuntime *rt = ctx;
  return !hostRead(m30GlueHostRt(rt->glue), rt->title_base + rva, dst, n);
}
static bool rt_tp_write(void *ctx, uint32_t rva, const void *src, uint32_t n) {
  XnRuntime *rt = ctx;
  const OsMemOps *o = &rt->space.mem;
  const uint64_t va = rt->title_base + rva, lo = va & ~(OS_MEM_UNIT - 1), len = ((va + n + OS_MEM_UNIT - 1) & ~(OS_MEM_UNIT - 1)) - lo;
  if (o->protect(o->ctx, lo, len, OS_R | OS_W, NULL)) return false;
  const bool ok = !hostWrite(m30GlueHostRt(rt->glue), va, src, n);
  return !o->protect(o->ctx, lo, len, OS_R | OS_X, NULL) && ok;
}
static void rt_tp_log(void *ctx, const char *line) {
  (void)ctx;
  rt_log("[TITLE] %s", line);
}

static void rt_title_install(XnRuntime *rt) {
  const XnTpIo io = {rt, rt_tp_read, rt_tp_write, rt_tp_log};
  const char *r = getenv("XNATIVE_REAL_STEP");
  if (!(r && !strcmp(r, "0")) && xnTitlePatchApply(&io, "real-step") < 0)
    rt_log("[TITLE] real-step was refused: above 30 FPS the game runs too fast");   // no reason to end the start
}
