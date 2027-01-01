// The look switches (xn_looks.h: XNATIVE_FASTER_LOOKS) as far as the app owns them. Included once by xnative_run.m, before xnative_control.inc.
//   LOOK_NO_MARKS (xn_look_marks.h): its start value, the built-in list of the cars' vertex shaders, and its exit line.
//   LOOK_DETAIL (30 to 100, percent): the game's own detail scale of the world, below.
//   XNATIVE_LOOK_S_GRAPHICS (xn_look_xbs.h): one place of the game answers "Series S" in Series X mode, below. Never under the flag.
//   The load of the game's graphics preset section (xn_look_preset.h), where the in-game menu's choices that need a start go in, below.
#include "xn_look_marks.h"

// The game's Series S graphics preset in Series X mode (xn_look_xbs.h). A start switch without a live form, off by default, not under
// XNATIVE_FASTER_LOOKS. NOT the exact Series X picture.
// XNATIVE_LOOK_S_GRAPHICS=1: the game's own Series S graphics preset inside Series X mode; render size, memory, pools, display and upscaler stay
// Series X. One place of the game carries it, +0x5b56bcc (xn_look_s_graphics.inc), so the switch is 0 or 1.
// The place answers Series S because its call of the platform number (+0x501ad20) is rewritten to "mov eax, 1", here, before any of the game's code
// is translated. All other places keep calling the game's own code: a question costs what it costs the game, and no host code runs. Nothing is done
// in Series S mode, and nothing when a byte of the game's code that this relies on differs: then a log line says so and the game runs as always. A
// value that cannot be understood ends the start.
#include "xn_look_xbs.h"
#include "xn_look_preset.h"
enum { XN_LOOK_XBS_FN = 0x501acf0, XN_LOOK_XBS_S = 0x677c929, XN_LOOK_XBS_X = 0x6778c58 };
static XnXbs g_look_xbs;
static int g_look_xbs_armed;   // 1: the armed places' calls were rewritten
static bool rt_tp_read(void *ctx, uint32_t rva, void *dst, uint32_t n);          // xnative_title.inc: the title's memory by RVA
static bool rt_tp_write(void *ctx, uint32_t rva, const void *src, uint32_t n);   // it reaches code pages

// The load of the game's graphics preset section (xn_look_preset.h).
static void rt_gm_start(XnRuntime *rt, uint64_t at);   // xnative_gfxmenu.inc
static struct {
  int code;                  // the game's code was compared: 1 as expected, -1 not, 0 not asked yet
  uint32_t differs;          // where it is not
} g_look_preset;
// Is the game's code around the preset load as expected. Asked once, before anything of +0x5b56bc0 is rewritten.
static int rt_look_preset_code(XnRuntime *rt) {
  if (!g_look_preset.code) {
    const XnPresetIo io = {rt, rt_tp_read, rt_tp_write};
    g_look_preset.differs = xnPresetCheck(&io);
    g_look_preset.code = g_look_preset.differs ? -1 : 1;
  }
  return g_look_preset.code > 0;
}
// In place of the stub +0x5b56b90 ("jmp +0x5b56bc0"), for the choices of the in-game menu that need a start: manager in rcx, the settings copy in rdx.
// The game's own function runs with the game's two arguments, and the game gets its return value. The game applies the copy right after.
static void dyn_gm_load(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  const uint64_t args[2] = {cpu_ctx_gpr(ctx)[CPU_RCX], cpu_ctx_gpr(ctx)[CPU_RDX]};
  uint64_t ret = 0;
  if (!rt_cpu_call(rt, m30GlueHostRt(rt->glue), rt->title_base + XN_PRESET_FN, args, 2, &ret)) rt_gm_start(rt, args[1]);
  cpu_ctx_gpr(ctx)[CPU_RAX] = ret;
}
static void rt_look_preset_install(XnRuntime *rt) {
  const char *menu = getenv("XNATIVE_GFX_MENU");
  if (!(menu && *menu == '0') && (!rt_look_preset_code(rt) || cpu_aot_add_thunk2(rt->aot, rt->title_base + XN_PRESET_STUB, dyn_gm_load, rt) != CPU_OK))
    rt_log("[GFX_MENU] settings that need a start cannot be changed: the game's code at +0x%x is not the known one", XN_PRESET_STUB);
}
static int rt_look_xbs_same(XnRuntime *rt, uint32_t rva, const void *want, size_t n) {   // n bytes of the game's code, up to 128
  uint8_t have[128];
  return n <= sizeof have && !hostRead(m30GlueHostRt(rt->glue), rt->title_base + rva, have, n) && !memcmp(have, want, n);
}
static int rt_look_xbs_install(XnRuntime *rt) {   // 0: the start ends, a switch was not understood or could not be done as asked
  const char *gr = getenv("XNATIVE_LOOK_S_GRAPHICS");
  uint32_t g = 0;
  char why[240], line[4096];
  if (!(gr && *gr)) return 1;
  if (xnXbsNumber(gr, XN_XBS_G_MOST, &g)) {
    rt_log("FATAL: XNATIVE_LOOK_S_GRAPHICS=%s (0 to %d) is not a whole number of its range", gr, XN_XBS_G_MOST);
    return 0;
  }
  if (xnXbsPlan(&g_look_xbs, g, why, sizeof why)) {
    rt_log("FATAL: the Series S places cannot be armed as asked: %s", why);
    return 0;
  }
  if (!g_look_xbs.nanswer) return 1;   // 0: nothing was asked for
  if (g_xn_config.console_mode != 0x64u) {
    rt_log("[LOOK_XBS] not armed: console mode 0x%x is not Series X, the game takes its Series S forms by itself", g_xn_config.console_mode);
    return 1;
  }
  // sub rsp, 0x28; call +0x501ad20; cmp eax, 2; jne +0x501ad0a; lea rax, [.xbx]; add rsp, 0x28; ret; lea rax, [.xbs]; jmp +0x501ad05
  static const char fn[] = "\x48\x83\xec\x28\xe8\x27\x00\x00\x00\x83\xf8\x02\x75\x0c\x48\x8d\x05\x53\xdf\x75\x01\x48\x83\xc4\x28\xc3"
                           "\x48\x8d\x05\x18\x1c\x76\x01\xeb\xf2";
  _Static_assert(sizeof fn - 1 == 35, "the whole function");
  const XnXbsIo io = {rt, rt_tp_read, rt_tp_write};
  if (!rt_look_xbs_same(rt, XN_LOOK_XBS_FN, fn, sizeof fn - 1) || !rt_look_xbs_same(rt, XN_LOOK_XBS_S, ".xbs", 5) || !rt_look_xbs_same(rt, XN_LOOK_XBS_X, ".xbx", 5)) {
    rt_log("[LOOK_XBS] not armed: the game's code at +0x%x or its strings \".xbs\" at +0x%x and \".xbx\" at +0x%x are not what was read from the game file; nothing is changed", XN_LOOK_XBS_FN, XN_LOOK_XBS_S, XN_LOOK_XBS_X);
    return 1;
  }
  const uint32_t differs = xnXbsCheck(&io);   // the question, the platform number, and the call or jump at every place of the table
  if (differs) {
    rt_log("[LOOK_XBS] not armed: the game's code at +0x%x is not what was read from the game file (%s); nothing is changed", differs,
           differs == XN_XBS_ASK ? "the function \"is this a Series S\"" : differs == XN_XBS_PLAT ? "the platform number" : "the call or jump the table has there");
    return 1;
  }
  uint32_t bad = 0;   // each armed place's call becomes "mov eax, 1"
  if (xnXbsRewrite(&g_look_xbs, &io, &bad) < 0) {
    rt_log("FATAL: the Series S places cannot be armed: the call at +0x%x could not be rewritten; the places written before it have their calls back", bad);
    return 0;
  }
  g_look_xbs_armed = 1;
  xnXbsGraphicsLine(&g_look_xbs, line, sizeof line);   // what is on, in plain words; the line after it has every armed place
  rt_log("[LOOK_S_GRAPHICS] on: %s", line);
  xnXbsStartLine(&g_look_xbs, line, sizeof line);
  rt_log("[LOOK_XBS] armed, NOT the exact picture: %s | %s | memory, pools, display, upscaler and the console's name stay Series X", line,
         "each of these calls is now \"mov eax, 1\"; every other place asks the game's own code, nothing is counted");
  return 1;
}

#include "xn_look_detail.h"
// LOOK_DETAIL: the root of the game's detail scale, one float the game writes at its start and with the graphics settings (the store at +0x2243612).
// Every frame the game multiplies it with the time of day's and the camera zoom's factors, so both go on working. Looked at in every present: a value
// we did not write is the game's own and becomes the new base. At 100 nothing is written, except once to give the game its value back.
enum { XN_LOOK_DETAIL_ROOT = 0xa15e200, XN_LOOK_DETAIL_STORE = 0x2243612 };
static uint32_t g_look_detail = 100u;
static XnRuntime *g_look_detail_rt;   // set only when the game's code is as expected
static XnLookDetail g_look_detail_now;
static pthread_mutex_t g_look_detail_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_look_detail_writes;
// Every present.
static void rt_looks_tick(uint64_t f3d) {
  XnRuntime *rt = g_look_detail_rt;
  if (!rt || !f3d || pthread_mutex_trylock(&g_look_detail_mu)) return;
  const uint32_t pct = __atomic_load_n(&g_look_detail, __ATOMIC_RELAXED);
  float is = 0, want;
  if (!xnLookDetailIdle(&g_look_detail_now, pct) && !hostRead(m30GlueHostRt(rt->glue), rt->title_base + XN_LOOK_DETAIL_ROOT, &is, sizeof is) && is >= 0.1f && is <= 4.0f &&
      xnLookDetailStep(&g_look_detail_now, pct, is, &want) && !hostWrite(m30GlueHostRt(rt->glue), rt->title_base + XN_LOOK_DETAIL_ROOT, &want, sizeof want) && ++g_look_detail_writes <= 400u)
    rt_log("[LOOK_DETAIL] f3d=%llu %u percent: the game's detail scale was %.3f, its own is %.3f, now %.3f", (unsigned long long)f3d, pct, (double)is, (double)g_look_detail_now.base, (double)want);
  pthread_mutex_unlock(&g_look_detail_mu);
}
// A settings block on its way to the game: `v` is its object distance (+0x524), which the game's apply writes over ours (xn_look_detail.h).
static void rt_look_detail_hand(void *v) {
  float f;
  if (!g_look_detail_rt) return;
  memcpy(&f, v, sizeof f);
  if (!(f >= 0.1f && f <= 4.0f)) return;
  pthread_mutex_lock(&g_look_detail_mu);
  f = xnLookDetailHand(&g_look_detail_now, __atomic_load_n(&g_look_detail, __ATOMIC_RELAXED), f);
  pthread_mutex_unlock(&g_look_detail_mu);
  memcpy(v, &f, sizeof f);
}
static void rt_look_detail_install(XnRuntime *rt) {
  g_look_detail = xnLookStart("XNATIVE_LOOK_DETAIL");
  if (!g_look_detail || g_look_detail > 100u) g_look_detail = 100u;   // 0 means off, as for the other look switches
  if (scale_signature(rt, XN_LOOK_DETAIL_STORE, "\xc5\xfa\x11\x05\xe6\xab\xf1\x07", 8)) g_look_detail_rt = rt;   // vmovss [+0xa15e200], xmm0
  if (!g_look_detail_rt) rt_log("[LOOK_DETAIL] cannot be used: the game's code at +0x%x does not match the expected instructions", XN_LOOK_DETAIL_STORE);
  else if (g_look_detail < 100u) rt_log("[LOOK_DETAIL] starts at %u percent, NOT the exact picture", g_look_detail);
}

static int rt_looks_install(XnRuntime *rt) {
  int by = XN_LOOK_BY_USUAL;
  const uint32_t v = xnLookStartIn(kXnLooks, "XNATIVE_LOOK_NO_MARKS", getenv, &by);
  XnLookMarksList *l = xnLookMarksBuiltIn();
  if (l) atomic_store(&g_xn_look_marks.list, l);
  __atomic_store_n(&g_xn_look_marks.mode, v, __ATOMIC_RELAXED);
  if (v)
    rt_log("[LOOK_NO_MARKS] starts at %u (%s), by %s; list of the cars: %u vertex shaders, built in%s", v, xnLookMarksName(v),
           by == XN_LOOK_BY_OWN ? "its own setting" : by == XN_LOOK_BY_FLAG ? "XNATIVE_FASTER_LOOKS" : "the usual value", l ? l->n : 0u,
           v >= 2u && !(l && l->n) ? ": without a list 2 and 3 leave nothing out" : "");
  rt_look_preset_install(rt);   // first: it compares the game's code that the next one may rewrite
  if (!rt_look_xbs_install(rt)) return 0;
  rt_look_detail_install(rt);
  return 1;
}

static void rt_looks_report(const char *why) {
  static _Atomic int done;
  if (atomic_exchange(&done, 1)) return;
  xnLookMarksReport(stderr, why);
  if (g_look_xbs_armed) {
    char line[4096];
    xnXbsStartLine(&g_look_xbs, line, sizeof line);
    rt_log("[LOOK_XBS] exit (%s): the whole run had %s | by rewritten calls: nothing was counted", why, line);
    xnXbsGraphicsLine(&g_look_xbs, line, sizeof line);
    rt_log("[LOOK_S_GRAPHICS] exit (%s): the whole run had %s", why, line);
  }
}
