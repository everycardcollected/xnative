// Frame generation and the upscaler, changed while the game runs, and what really ran. Pure C.
// The choices are live switches (FRAME_GEN, UPSCALER in the control table, two rows of the graphics menu). Each place that follows them reads them
// once a picture: the executor at a present (exec_metal.m fg_follow) and at the upscaler's own step, the window when it is handed a picture
// (xnWindowFollowFrameGen). A picture made with the other choice than the one the window has now is still right: without its in-between picture it is
// shown as a plain one. *_can: fixed at the start. Without it the choice does nothing, and the menu says so.
#ifndef XN_PICTURE_H
#define XN_PICTURE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum { XN_UP_FSR4 = 0, XN_UP_APPLE = 1, XN_UP_FSR4_BIG = 2, XN_UP_FSR4_MAX = 3, XN_UP_ARM = 4 };   // g_xn_upscaler. FSR4: the light network the game starts with; BIG: the full one
                                                                                     // (4.1.1) on the same reduced grid; MAX: the full one on the full grid. ARM: Arm's (exec_nss.h)
enum { XN_RAN_NONE = 0, XN_RAN_FSR4 = 1, XN_RAN_APPLE = 2, XN_RAN_PLAIN = 3, XN_RAN_FSR4_BIG = 4, XN_RAN_FSR4_MAX = 5, XN_RAN_ARM = 6 };  // g_xn_upscaler_ran: the last picture's. PLAIN: only enlarged
enum { XN_FG_KIND_APPLE = 1, XN_FG_KIND_ANR = 2, XN_FG_KIND_REDSTONE = 3, XN_FG_KIND_LITE = 4 };      // LITE: Redstone with a smaller network. g_xn_frame_gen besides 0 = off, and g_xn_frame_gen_ran: who made the last pair. exec_anr.h, exec_redstone.h (AMD)
extern uint32_t g_xn_nss_test;                                                  // exec_nss.m
extern uint32_t g_xn_frame_gen_ran, g_xn_anr_fast;                              // exec_metal.m; anr_fast: ANR and Redstone do not pause in fast movement (kRedNet in exec_metal.m); 0: by the choice
extern uint32_t g_xn_frame_gen, g_xn_frame_gen_can;                            // exec_metal.m
extern uint32_t g_xn_upscaler, g_xn_upscaler_can, g_xn_upscaler_ran;           // exec_metal.m; can: FSR 4 was set up

static inline bool xnFrameGenOn(void) { return __atomic_load_n(&g_xn_frame_gen, __ATOMIC_RELAXED) && __atomic_load_n(&g_xn_frame_gen_can, __ATOMIC_RELAXED); }
static inline bool xnUpscalerFsr4(void) { return __atomic_load_n(&g_xn_upscaler, __ATOMIC_RELAXED) != XN_UP_APPLE; }
static inline uint32_t xnUpscalerRuns(uint32_t want) { return want == XN_UP_APPLE ? XN_RAN_APPLE : want == XN_UP_FSR4_BIG ? XN_RAN_FSR4_BIG : want == XN_UP_FSR4_MAX ? XN_RAN_FSR4_MAX : want == XN_UP_ARM ? XN_RAN_ARM : XN_RAN_FSR4; }   // XN_UP_ to XN_RAN_
static inline void xnUpscalerRan(uint32_t what) { if (__atomic_load_n(&g_xn_upscaler_ran, __ATOMIC_RELAXED) != what) __atomic_store_n(&g_xn_upscaler_ran, what, __ATOMIC_RELAXED); }

// Frame generation leaves its pictures out by itself in fast movement and where there is no 3D scene: on is not the same as running.
typedef enum { XN_FG_OFF, XN_FG_PAUSED, XN_FG_RUNS } XnFgState;
enum { XN_FG_SEEN_NS = 500000000 };   // an in-between picture was on the screen within this time: it runs
static inline XnFgState xnFgState(bool on, uint64_t now, uint64_t last_made) {
  return !on ? XN_FG_OFF : last_made && (now < last_made || now - last_made < XN_FG_SEEN_NS) ? XN_FG_RUNS : XN_FG_PAUSED;
}
static inline const char *xnUpscalerName(uint32_t ran) { return ran == XN_RAN_FSR4 ? "FSR 4" : ran == XN_RAN_FSR4_BIG ? "FSR 4 large" : ran == XN_RAN_FSR4_MAX ? "FSR 4 max" : ran == XN_RAN_ARM ? "Arm" : ran == XN_RAN_APPLE ? "Apple" : ran == XN_RAN_PLAIN ? "no upscaler" : ""; }

static inline const char *xnFgKindName(uint32_t ran) { return ran == XN_FG_KIND_ANR ? "ANR" : ran == XN_FG_KIND_REDSTONE ? "Redstone" : ran == XN_FG_KIND_LITE ? "Redstone Lite" : ran == XN_FG_KIND_APPLE ? "Apple FG" : "FG"; }   // FG: nobody has made one yet

// all: always the whole state (the opened overlay). Otherwise only what differs from how the game usually runs, "" when nothing does (the pill).
static inline void xnPictureTag(char *out, size_t cap, uint32_t ran, bool fsr4_can, XnFgState fg, bool all) {
  const bool other = ran != XN_RAN_NONE && ran != (fsr4_can ? XN_RAN_FSR4 : XN_RAN_APPLE);
  const char *up = all || other || fg != XN_FG_OFF ? xnUpscalerName(ran) : "", *f = fg == XN_FG_OFF ? "" : xnFgKindName(__atomic_load_n(&g_xn_frame_gen_ran, __ATOMIC_RELAXED));
  snprintf(out, cap, "%s%s%s%s", up, *up && *f ? " · " : "", f, fg == XN_FG_PAUSED ? " paused" : "");
}
// The note beside a row of the menu.
static inline const char *xnFgNote(bool can, XnFgState s, uint32_t want) { return !can ? "not in this game" : s == XN_FG_RUNS ? (want <= XN_FG_KIND_APPLE || __atomic_load_n(&g_xn_frame_gen_ran, __ATOMIC_RELAXED) == want ? "running" : __atomic_load_n(&g_xn_frame_gen_ran, __ATOMIC_RELAXED) >= XN_FG_KIND_REDSTONE && want >= XN_FG_KIND_REDSTONE ? "changing" : "Apple's runs") : s == XN_FG_PAUSED ? "pausing now" : ""; }
static inline const char *xnUpscalerNote(bool fsr4_can, uint32_t want, uint32_t ran) {
  if (want != XN_UP_APPLE && !fsr4_can) return "not in this game";
  if (ran == XN_RAN_NONE) return "";
  return ran == xnUpscalerRuns(want) ? "running" : ran == XN_RAN_FSR4 ? "FSR 4 runs" : ran == XN_RAN_APPLE ? "Apple's runs" : ran == XN_RAN_PLAIN ? "none runs" : "changing";
}
#endif
