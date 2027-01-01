// The title patch (xn_title_patch.h). Included once by xnative_run.m. The patch "real-step" is on by default; XNATIVE_REAL_STEP=0 leaves it out
// (above 30 FPS the world then runs too fast). One repair is off: XNATIVE_END_SEARCH=1 ("end-search"). With it a [TITLE] line says every
// 1,800 presents and at the end how many searches it ended.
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

static bool g_title_counts;
static bool rt_title_broken(const char *name) {
  rt_log("FATAL: [TITLE] %s could not be written, and the game's own code could not be put back: the start ends here", name);
  return false;
}
static bool rt_title_repair(const XnTpIo *io, const char *sw, const char *name) {
  const char *v = getenv(sw);
  if (!v || !atoi(v)) return true;
  const int r = xnTitlePatchApply(io, name);
  if (r == XN_TP_BROKEN) return rt_title_broken(name);
  if (r == 1) g_title_counts = true;
  else rt_log("[TITLE] %s was refused: the game runs without it", name);
  return true;
}
static void rt_title_report(XnRuntime *rt, const char *why) {
  XnTpStat s;
  if (g_title_counts && rt_tp_read(rt, XN_TP_STAT_RVA, &s, sizeof s)) rt_log("[TITLE] %s: end-search ended %u searches", why, s.search_ended);
}
static void rt_title_tick(XnRuntime *rt, uint64_t fno) {   // once a present; fno is that present's own number
  if (g_title_counts && !(fno % 1800)) rt_title_report(rt, "so far");
}

static bool rt_title_install(XnRuntime *rt) {   // false: the title's code is half written, do not start it
  const XnTpIo io = {rt, rt_tp_read, rt_tp_write, rt_tp_log};
  const char *r = getenv("XNATIVE_REAL_STEP");
  const int step = r && !strcmp(r, "0") ? 0 : xnTitlePatchApply(&io, "real-step");
  if (step == XN_TP_BROKEN) return rt_title_broken("real-step");
  if (step < 0) rt_log("[TITLE] real-step was refused: above 30 FPS the game runs too fast");   // no reason to end the start
  return rt_title_repair(&io, "XNATIVE_END_SEARCH", "end-search");
}
