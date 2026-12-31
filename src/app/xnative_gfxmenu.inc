// The graphics settings of the in-game menu in a running game (xn_gfx_menu.h has the list and the rules). Included once by xnative_run.m, after
// xnative_control.inc. XNATIVE_GFX_MENU=0 leaves all of it out: no hook, no menu. XNATIVE_GFX_FILE=<file>: read at the start, written when the menu
// closes; without it the choices end with the game.
// The way of a change: every frame the game asks its settings manager "is there anything to do" (+0x4f6c90, manager in rcx; its only use is the
// manager's function table at +0x6194cc0). A thunk answers in its place with the same answer. When a choice of ours is new, it first hands the
// manager's own set function (+0x2244bf0: manager, settings) a changed copy of the current settings. That function keeps the copy as pending, the
// answer becomes yes, and the game's update commits it through its own apply (+0x1d70c40) in the same frame. Settings that make the game build its
// render targets anew (XN_GM_PAUSE, 1.0 to 1.7 s without a picture) wait until the menu is closed. Those that only work from the start (XN_GM_START)
// are written when the game loads its settings (rt_gm_start, called behind +0x5b56b90); none is on the list. People and cars: the four small
// functions that return a density factor are answered with the game's own product times ours.
#include "xn_gfx_menu.h"
#include "xn_player_file.h"
#include "xn_load_steps.h"
#include "xn_load_30.h"

enum { XN_GM_ASK = 0x4f6c90, XN_GM_SET = 0x2244bf0, XN_GM_MGR_BLOCK = 0x848, XN_GM_PENDING = 0x2488, XN_GM_LATER = 0x248b, XN_GM_DETAIL = 0x524, XN_GM_RAW = 48, XN_GM_RESET = 0x75de420 };
static struct {
  pthread_mutex_t mu;
  XnGm m;
  int on, live;            // menu in use; the hook for a running game stands
  const char *path;        // XNATIVE_GFX_FILE or NULL
  XnWindow *win;
  uint32_t given, saved;   // m.edits when the game and the file last had them
  bool pause;              // settings with a pause may be handed over: after a start and when the menu has closed, never by themselves while playing
  int unread;              // the file is there but could not be read: why (errno). It is kept under another name when the player's choices are written
  bool kid_unsure;         // it could not be read, or its Kid Mode line could not: Kid Mode is on until the player says otherwise
  bool told;               // the profile's name was shown at the start
  int8_t kept[XN_GM_N];    // the choices the file has, or that came from a script and stay out of it
  uint32_t looks;          // calls of the question
  uint32_t sets, refused;
  int all;                 // tests only (set GFX_LIVE_RESET 1): settings with a start (XN_GM_START) are applied while it runs, too
  struct { uint32_t at; char kind; bool on, have; uint8_t to[4], own[4]; } raw[XN_GM_RAW];   // tests only: fields by address, set GFX_W_<hex> and so on
  uint64_t asked, asked_f3d;
  int timed;               // after the first set GFX_CALLS: the hooks are timed
  _Atomic uint64_t ns;     // spent in them since the last GFX_CALLS
  _Atomic uint32_t crowd, traffic;   // float bits
  _Atomic int automatic;   // the player wants the settings to follow the load
  XnLoadSteps load;
  XnLoad30 load30;         // the row on "30 FPS"
  bool small;              // XN_GM_SMALL_CULL is handed over
  int load_fps;            // which of the two rules runs, 0: none yet
  int speed;               // tests only (set GFX_SPEED n): the speed the 30 rule is told, in m/s and one more; 0: the player's own
  uint32_t load_edits;     // m.edits at the last picture: a choice of the player starts the count anew
  int reset_known;         // its code is the known one
  int reset;               // tests only (set GFX_RESET 1): the game is asked once to make its render targets anew, after the settings have been taken
  int bare, burst;         // tests only: set GFX_HAND 1, the block carries the game's own object distance; set GFX_BURST 1, all settings follow in one picture
  int force;               // tests only (set GFX_LOW): 1 up, 2 lowered, whatever the load; 0 the rule
  uint32_t next;           // pictures until the next setting follows the level
  uint32_t ramp;           // LOOK_DETAIL is on its way in small steps, so that nothing jumps: pictures since it left
} g_gm = {.mu = PTHREAD_MUTEX_INITIALIZER, .crowd = 0x3f800000u, .traffic = 0x3f800000u};

static uint64_t rt_gm_clock(void) { return __builtin_expect(g_gm.timed, 0) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0; }
// Rows that are no switch of the control table: the value the row stands for, and what a new one does.
enum { XN_GM_COUNTER, XN_GM_HEARD, XN_GM_KID, XN_GM_KID_SOUND, XN_GM_OWN };
static struct { const char *name; uint32_t v, done; } g_gm_own[XN_GM_OWN] = {{"COUNTER", 0, 0}, {"SOUND", 0, 0}, {"KID_MODE", 0, 0}, {"KID_SOUND", 0, 0}};
static XnRuntime *g_gm_rt;
static void rt_gm_kid(void *unused) {   // its own queue: files are read and decoders waited for
  (void)unused;
  const bool on = __atomic_load_n(&g_gm_own[XN_GM_KID].v, __ATOMIC_RELAXED);
  if (rt_kid_switch(g_gm_rt, on, (int)__atomic_load_n(&g_gm_own[XN_GM_KID_SOUND].v, __ATOMIC_RELAXED))) return;
  pthread_mutex_lock(&g_gm.mu);   // the menu does not say "On" for something that is off
  for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].kind == XN_GM_FREE && !strcmp(kXnGm[i].sw, "KID_MODE")) (void)xnGmChoose(&g_gm.m, i, 0);
  g_gm_own[XN_GM_KID].v = g_gm_own[XN_GM_KID].done = 0;
  pthread_mutex_unlock(&g_gm.mu);
}
static void rt_gm_own(void) {   // under the lock: what has changed since the last time
  static dispatch_queue_t kid;
  bool changed[XN_GM_OWN];
  for (int i = 0; i < XN_GM_OWN; i++) { changed[i] = g_gm_own[i].v != g_gm_own[i].done; g_gm_own[i].done = g_gm_own[i].v; }
  if (changed[XN_GM_COUNTER]) {
    const int mode = (int)g_gm_own[XN_GM_COUNTER].v;
    g_xn_config.hud_mode = mode;   // for a window that is still to come
    dispatch_async(dispatch_get_main_queue(), ^{ if (g_gm_rt->win) xnWindowSetHudMode(g_gm_rt->win, mode); });
  }
  if (changed[XN_GM_HEARD]) atomic_store_explicit(&g_xn_audio_off, !g_gm_own[XN_GM_HEARD].v, memory_order_relaxed);
  if (changed[XN_GM_KID] || (changed[XN_GM_KID_SOUND] && g_gm_own[XN_GM_KID].v)) {
    if (!kid) kid = dispatch_queue_create("kid mode", DISPATCH_QUEUE_SERIAL);
    dispatch_async_f(kid, NULL, rt_gm_kid);
  }
}
static uint32_t *rt_gm_switch(const char *name) {
  for (int i = 0; i < XN_GM_OWN; i++) if (!strcmp(g_gm_own[i].name, name)) return &g_gm_own[i].v;
  for (size_t i = 0; i < sizeof g_ctl_switches / sizeof *g_ctl_switches; i++)
    if (!strcmp(g_ctl_switches[i].name, name)) return g_ctl_switches[i].v;
  return NULL;
}
static void rt_gm_factor(_Atomic uint32_t *to, float v) {
  uint32_t b;
  memcpy(&b, &v, 4);
  atomic_store_explicit(to, b, memory_order_relaxed);
}
// Our own switches and the densities take a choice at once. Under the lock.
static void rt_gm_ours(void) {
  for (int i = 0; i < XN_GM_N; i++) {
    const XnGmOption *o = &kXnGm[i];
    uint32_t *v = o->kind == XN_GM_SWITCH || o->kind == XN_GM_FREE ? rt_gm_switch(o->sw) : NULL;
    if (!v) continue;
    const int c = xnGmUse(&g_gm.m, i);
    if (c >= 0 && !(g_gm.ramp && !strcmp(o->sw, "LOOK_DETAIL"))) __atomic_store_n(v, (uint32_t)o->c[c].v, __ATOMIC_RELAXED);
    if (g_gm.m.level || g_gm.m.down || g_gm.ramp) continue;   // not what the player's own settings are
    xnGmSeen(&g_gm.m, i, (float)__atomic_load_n(v, __ATOMIC_RELAXED));
  }
  rt_gm_own();
  atomic_store_explicit(&g_gm.automatic, xnGmAuto(&g_gm.m), memory_order_relaxed);
  rt_gm_factor(&g_gm.crowd, xnGmFactor(&g_gm.m, XN_GM_CROWD));
  rt_gm_factor(&g_gm.traffic, xnGmFactor(&g_gm.m, XN_GM_TRAFFIC));
}

// The settings follow the load (the row "Lower by itself"): every finished picture once, from the thread that hands it to the screen. gpu_us: its GPU time,
// overlapping queues counted once; pass_us: time since the picture before; draws: few in menus and loading screens.
// The steps in the order they are taken, with what each takes off a picture (us). A next one goes below: its saving here, its effect where m.level is read.
static const uint32_t kGmStepSave[] = {2200};   // the settings with a "heavy" choice, all together, at 25 m/s: measured 2.22 +-0.45 ms
static const uint32_t kGmSave30 = 3100;         // "30 FPS": those and the deeper ones (xnGmHeavy), 2.22 + 0.94 ms
enum { XN_GM_STEPS = sizeof kGmStepSave / sizeof *kGmStepSave };
static void rt_gm_load_tick(uint32_t gpu_us, uint32_t pass_us, uint64_t draws) {
  if (g_gm.on && g_gm.path && (!g_gm.m.few || g_gm.kid_unsure) && !g_gm.told && draws >= 1000) {   // the first picture of the world. Benchmarks have no file of choices, and a script wants no note in its pictures
    g_gm.told = true;
    if (!getenv("XNATIVE_CONTROL")) {
      pthread_mutex_lock(&g_gm.mu);
      const char *name = xnGmNamed(&g_gm.m);   // a constant
      pthread_mutex_unlock(&g_gm.mu);
      NSString *say = g_gm.kid_unsure && g_gm_own[XN_GM_KID].v ? @"The settings couldn't be read. Kid Mode is on; the menu turns it off." : [NSString stringWithFormat:@"Profile: %s", name];
      dispatch_async(dispatch_get_main_queue(), ^{ if (g_gm_rt->win) xnWindowNote(g_gm_rt->win, say.UTF8String); });
    }
  }
  if (!g_gm.on || (!atomic_load_explicit(&g_gm.automatic, memory_order_relaxed) && !g_gm.ramp && !g_gm.m.down)) return;
  pthread_mutex_lock(&g_gm.mu);
  const int fps = xnGmAutoFps(&g_gm.m);
  if (!g_gm.load.n || (fps && fps != g_gm.load_fps)) {   // the other rule goes on from the level that stands
    xnLoadStepsInit(&g_gm.load, kGmStepSave, XN_GM_STEPS);
    xnLoadStepsTake(&g_gm.load, g_gm.m.level);
    xnLoad30Init(&g_gm.load30, kGmSave30);
    g_gm.load30.low = g_gm.m.level > 0;
    g_gm.load_fps = fps;
  }
  if (g_gm.load_edits != g_gm.m.edits || g_gm.m.open || draws < 50) {
    if (g_gm.load_edits != g_gm.m.edits && g_gm.ramp) { g_gm.ramp = 0; rt_gm_ours(); }   // a choice takes hold at once; object distance, left out while on its way, does so here
    g_gm.load_edits = g_gm.m.edits;
    // Off while lowered puts the level back to 0, and this function may not have run since: a rule that still says "lowered" begins anew, or it would lower at once.
    const bool stale = !g_gm.m.level && (fps == 30 ? g_gm.load30.low != 0 : g_gm.load.level > 0);
    if (xnGmAuto(&g_gm.m) && !stale) { xnLoadStepsForget(&g_gm.load); xnLoad30Forget(&g_gm.load30); }
    else { xnLoadStepsInit(&g_gm.load, kGmStepSave, XN_GM_STEPS); xnLoad30Init(&g_gm.load30, kGmSave30); (void)xnGmLevel(&g_gm.m, 0); }
  } else {
    const bool any = xnGmAuto(&g_gm.m);
    const uint32_t cms = g_gm.speed ? (uint32_t)(g_gm.speed - 1) * 100u : rt_place_speed();
    const int rule = !any || g_gm.force ? 0 : fps == 30 ? (int)xnLoad30Feed(&g_gm.load30, gpu_us, pass_us, cms) : xnLoadStepsFeed(&g_gm.load, gpu_us, pass_us), was = g_gm.m.level, level = !any ? 0 : g_gm.force ? g_gm.force - 1 : rule;
    if (xnGmLevel(&g_gm.m, level)) {
      g_gm.next = 0;
      rt_log("[LOAD_LOOKS] f3d=%llu %s, step %d of %d: this picture took the GPU %.1f ms%s%s", (unsigned long long)xnProf3dFrame(), level > was ? "lowered" : "back up", level, XN_GM_STEPS, gpu_us / 1e3,
             g_gm.force ? ", by a script" : "", fps == 30 ? ", 30 FPS rule" : "");
      if (fps == 30 && !g_gm.force) rt_log("[LOAD_LOOKS] 30 FPS rule: full quality would take %.1f ms (last 12 pictures) and %.1f (last 90), %.1f m/s%s", g_gm.load30.quick / 256e3, g_gm.load30.slow / 256e3, cms / 100.0, g_gm.load30.fast ? ", moving fast" : "");
    }
    if (xnGmMoving(&g_gm.m) && !g_gm.next--) {   // one setting at a time: quickly down, slowly up
      g_gm.next = g_gm.m.level > 0 ? 8 : 20;
      if (xnGmFollow(&g_gm.m)) {
        while ((g_gm.burst || fps == 30) && xnGmFollow(&g_gm.m)) {}   // the 30 rule: all at once
        if (!g_gm.ramp) g_gm.ramp = 1;
        rt_gm_ours();
        g_gm.given = ~g_gm.m.edits;   // the game's own fields at its next question
      }
    }
    if (g_gm.ramp) {
      uint32_t *v = rt_gm_switch("LOOK_DETAIL");
      int to = -1;
      for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].kind == XN_GM_SWITCH && !strcmp(kXnGm[i].sw, "LOOK_DETAIL")) to = xnGmUse(&g_gm.m, i) < 0 ? -1 : (int)kXnGm[i].c[xnGmUse(&g_gm.m, i)].v;
      const int is = v ? (int)__atomic_load_n(v, __ATOMIC_RELAXED) : to;
      if (to < 0 || is == to) g_gm.ramp = 0;
      else {
        if (is > to) __atomic_store_n(v, (uint32_t)(is - 1), __ATOMIC_RELAXED);
        else if (!(g_gm.ramp & 3)) __atomic_store_n(v, (uint32_t)(is + 1), __ATOMIC_RELAXED);
        g_gm.ramp++;
      }
    }
  }
  pthread_mutex_unlock(&g_gm.mu);
}
static void rt_gm_save(void) {   // under the lock: only the rows the player changed; the launcher owns other lines of the file
  if (!g_gm.path || g_gm.saved == g_gm.m.edits) return;
  char text[8192];
  XnPfSet set[2 * XN_GM_N + 2];
  int n = 0;
  if (!xnGmSave(&g_gm.m, text, sizeof text)) return;
  for (char *p = text, *next; *p; p = next) {   // "key = value" lines, a comment first
    next = p + strcspn(p, "\n");
    if (*next) *next++ = 0;
    char *eq = strstr(p, " = ");
    if (*p == '#' || !eq) continue;
    *eq = 0;
    bool same = false;
    for (int i = 0; i < XN_GM_N; i++) same |= !strcmp(p, kXnGm[i].key) && g_gm.m.want[i] == g_gm.kept[i];
    if (!same) set[n++] = (XnPfSet){p, eq + 3};
  }
  char old[PATH_MAX];
  const int bad = !n ? 0 : g_gm.unread ? xnPfReplace(g_gm.path, set, n, old, sizeof old) : xnPfWrite(g_gm.path, set, n);
  if (bad) { rt_log("[GFX_MENU] %s could not be written: %s; the next time the menu closes it is tried again", g_gm.path, strerror(bad)); return; }
  if (n && g_gm.unread) { rt_log("[GFX_MENU] %s is a new file with the choices of now; the one that could not be read is %s", g_gm.path, old); g_gm.unread = 0; }
  g_gm.kid_unsure = false;   // the player was in the menu, and the file says it again
  memcpy(g_gm.kept, g_gm.m.want, sizeof g_gm.kept);
  g_gm.saved = g_gm.m.edits;
}

static void rt_gm_closed(void) {   // under the lock: now the settings that make the game stand still for a second
  g_gm.given = ~g_gm.m.edits;
  g_gm.pause = true;
  rt_gm_save();
}

// Behind the game's load of its settings section, before it applies them: all choices, those that need a start included.
static void rt_gm_start(XnRuntime *rt, uint64_t at) {
  if (!g_gm.on || g_gm.m.few) return;
  uint8_t b[XN_GM_BLOCK];
  HostRt *h = m30GlueHostRt(rt->glue);
  if (hostRead(h, at, b, sizeof b)) return;
  pthread_mutex_lock(&g_gm.mu);
  const int n = xnGmApply(&g_gm.m, b, XN_GM_START);
  const int bad = n ? hostWrite(h, at, b, sizeof b) : 0;
  if (!bad) xnGmObserve(&g_gm.m, b);
  pthread_mutex_unlock(&g_gm.mu);
  rt_log("[GFX_MENU] start: %d settings differ from the game's own%s", n, bad ? ", BUT THEY COULD NOT BE WRITTEN" : n ? ", NOT the exact picture" : "");
}

// Under the lock. A field nobody asks for any more gets the game's own value back.
static int rt_gm_raw(uint8_t *b) {
  int n = 0;
  for (int i = 0; i < XN_GM_RAW; i++) {
    if (!g_gm.raw[i].kind) continue;
    const size_t len = g_gm.raw[i].kind == 'B' ? 1 : 4;
    uint8_t *at = b + g_gm.raw[i].at;
    if (g_gm.raw[i].on && !g_gm.raw[i].have) { memcpy(g_gm.raw[i].own, at, len); g_gm.raw[i].have = true; }
    if (!g_gm.raw[i].have) continue;
    const uint8_t *v = g_gm.raw[i].on ? g_gm.raw[i].to : g_gm.raw[i].own;
    if (memcmp(at, v, len)) { memcpy(at, v, len); n++; }
    if (!g_gm.raw[i].on) memset(&g_gm.raw[i], 0, sizeof g_gm.raw[i]);
  }
  return n;
}
static int rt_gm_raw_set(char kind, const char *hex, double v) {   // under the lock
  char *end;
  const unsigned long at = strtoul(hex, &end, 16);
  const size_t len = kind == 'B' ? 1 : 4;
  // Never: 0x58c (heap damage), 0x4c4 (crash), the picture sizes, the packed word and the section's key.
  if (end == hex || *end || at + len > XN_GM_BLOCK || at % len || (at >= 0x58c && at < 0x590) || (at >= 0x4c4 && at < 0x4c8) || (at >= 0x63c && at < 0x65c) || (at >= 0x674 && at < 0x678) || at >= 0x6f0) return 0;
  int k = -1;
  for (int i = XN_GM_RAW - 1; i >= 0; i--)
    if (!g_gm.raw[i].kind && (k < 0 || g_gm.raw[k].kind == 0)) k = i;
    else if (g_gm.raw[i].kind && at < g_gm.raw[i].at + 4u && g_gm.raw[i].at < at + 4u && (g_gm.raw[i].at != at || g_gm.raw[i].kind != kind)) return 0;   // never two that overlap
  for (int i = 0; i < XN_GM_RAW; i++) if (g_gm.raw[i].kind == kind && g_gm.raw[i].at == at) k = i;
  if (k < 0) return 0;
  const float f = (float)v;
  const int32_t w = (int32_t)v;
  const uint8_t c = (uint8_t)v;
  g_gm.raw[k].kind = kind;
  g_gm.raw[k].at = (uint32_t)at;
  g_gm.raw[k].on = true;
  memcpy(g_gm.raw[k].to, kind == 'F' ? (const void *)&f : kind == 'B' ? (const void *)&c : (const void *)&w, len);
  return 1;
}

static void rt_gm_small(void) {   // under the lock, before the fields are handed over: "30 FPS" while lowered. rt_gm_raw keeps the game's own value and gives it back
  static const struct { uint32_t at; float v; } S = {XN_GM_SMALL_CULL};
  const bool want = xnGmSmall(&g_gm.m);
  char hex[12];
  if (want == g_gm.small) return;
  snprintf(hex, sizeof hex, "%x", S.at);
  if (want && !rt_gm_raw_set('F', hex, S.v)) return;
  if (!want) for (int i = 0; i < XN_GM_RAW; i++) if (g_gm.raw[i].kind == 'F' && g_gm.raw[i].at == S.at) g_gm.raw[i].on = false;
  g_gm.small = want;
}
static uint8_t rt_gm_byte(HostRt *h, uint64_t at) { uint8_t v = 0; return hostRead(h, at, &v, 1) ? 0 : v; }
static void dyn_gm_ask(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  HostRt *h = m30GlueHostRt(rt->glue);
  uint64_t *r = cpu_ctx_gpr(ctx);
  const uint64_t mgr = r[CPU_RCX];
  const uint64_t t_in = rt_gm_clock();
  pthread_mutex_lock(&g_gm.mu);
  g_gm.asked++;
  const uint32_t edits = g_gm.m.edits;
  // A new choice, and every 64th time a look whether the game has put back its own values.
  const bool look = (g_gm.given != edits || !(g_gm.looks++ & 63)) && xnProf3dFrame() && !rt_gm_byte(h, mgr + XN_GM_PENDING) && !rt_gm_byte(h, mgr + XN_GM_LATER);
  uint8_t b[XN_GM_BLOCK];
  int n = 0;
  if (look && !hostRead(h, mgr + XN_GM_MGR_BLOCK, b, sizeof b)) {
    rt_gm_small();
    uint8_t was[XN_GM_BLOCK];
    memcpy(was, b, sizeof b);
    n = xnGmApply(&g_gm.m, b, g_gm.all ? XN_GM_START : g_gm.m.open || !g_gm.pause ? XN_GM_LIVE : XN_GM_PAUSE) + rt_gm_raw(b);
    // The game makes its targets anew by itself for every field with a pause except the ray scene's.
    bool ray = false, own = false;
    for (int i = 0; i < XN_GM_N; i++) if (xnGmField(&kXnGm[i]) && kXnGm[i].when == XN_GM_PAUSE && memcmp(was + kXnGm[i].at, b + kXnGm[i].at, 4)) { if (kXnGm[i].at == 0x4f8) ray = true; else own = true; }
    for (int i = 0; i < XN_GM_DEEP; i++) own |= kXnGmDeep[i].when == XN_GM_PAUSE && memcmp(was + kXnGmDeep[i].at, b + kXnGmDeep[i].at, 4);
    if (ray && !own && g_gm.reset_known) g_gm.reset = 1;
    if (!n && !g_gm.m.open) g_gm.pause = false;   // everything has been taken
    if (n && !g_gm.bare) rt_look_detail_hand(b + XN_GM_DETAIL);
    xnGmObserve(&g_gm.m, b);
    g_gm.given = edits;
  }
  bool reset = false;
  if (g_gm.reset && !n && g_gm.given == edits && !rt_gm_byte(h, mgr + XN_GM_PENDING) && !rt_gm_byte(h, mgr + XN_GM_LATER)) { reset = true; g_gm.reset = 0; }
  pthread_mutex_unlock(&g_gm.mu);
  if (reset) {   // the game's own request (+0x2473560 compares this byte with 1, calls everything on its list of targets and clears it)
    const uint8_t one = 1;
    const int bad = hostWrite(h, rt->title_base + XN_GM_RESET, &one, 1);
    rt_log("[GFX_MENU] f3d=%llu the game is asked to make its targets anew%s", (unsigned long long)xnProf3dFrame(), bad ? ": NOT WRITTEN" : "");
  }
  if (n) {   // the copy lies on the game's own stack, below everything in use; the lock is open, the game's code runs now
    const uint64_t sp = r[CPU_RSP], at = (sp - XN_GM_BLOCK - 64) & ~63ull, args[2] = {mgr, at};
    uint64_t ret = 0;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int bad = hostWrite(h, at, b, sizeof b);
    if (!bad) {
      r[CPU_RSP] = at - 64;
      bad = rt_cpu_call(rt, h, rt->title_base + XN_GM_SET, args, 2, &ret);
      r[CPU_RSP] = sp;
    }
    const bool took = !bad && (ret & 1);
    if (took) g_gm.sets++; else g_gm.refused++;
    if (g_gm.sets + g_gm.refused <= 200)
      rt_log("[GFX_MENU] f3d=%llu %d settings handed to the game: %s, %.2f ms, pending %u, with new targets %u", (unsigned long long)xnProf3dFrame(), n,
             bad ? "THE CALL FAILED" : took ? "taken" : "NOT TAKEN", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6, rt_gm_byte(h, mgr + XN_GM_PENDING),
             rt_gm_byte(h, mgr + XN_GM_LATER));
  }
  // The game's own answer, instruction by instruction.
  uint32_t state = 0;
  (void)hostRead(h, mgr + 0x840, &state, 4);
  const uint8_t fl = rt_gm_byte(h, mgr + 0x844);
  uint8_t al = 1;
  if (state != 1u && !(fl & 2u) && state && !(fl & 1u) && !rt_gm_byte(h, mgr + XN_GM_PENDING)) al = rt_gm_byte(h, mgr + 0x2489);
  r[CPU_RAX] = (r[CPU_RAX] & ~0xffull) | al;
  if (t_in) atomic_fetch_add_explicit(&g_gm.ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t_in, memory_order_relaxed);
}

// The densities: the factors the game multiplies, by address; ceil: a ceiling the product meets after ceil_after factors.
typedef struct { uint32_t fn; const char *sig; uint8_t len, nf, ceil_after; uint32_t f[9], ceil; int cars; } XnGmDensity;
static const XnGmDensity kGmDensity[] = {
    {0x4ed4f00, "\xc5\xfa\x10\x05\x78\x09\xf0\x01\xc5\xfa\x59\x05\x60\x09\xf0\x01\xc3", 17, 2, 0, {0x6dd5880, 0x6dd5870}, 0, 0},
    {0x00e9f40, "\xc5\xfa\x10\x05\x3c\xb9\xce\x06\xc5\xfa\x59\x05\x28\xb9\xce\x06\xc3", 17, 2, 0, {0x6dd5884, 0x6dd5878}, 0, 0},
    {0x513f300, "\xc5\xfa\x10\x05\x0c\x8a\x36\x05\xc5\xfa\x59\x05\x1c\x8a\x36\x05\xc5\xfa\x59\x05\x10\x8a\x36\x05\xc5\xfa\x59\x05\xec\x89\x36\x05\xc5\xfa\x59\x05\xc8\x89\x36\x05\xc5\xfa\x59\x05\xcc\x89\x36\x05\xc5\xfa\x59\x05\xd0\x89\x36\x05\xc5\xfa\x59\x05\xf8\x89\x36\x05\xc5\xfa\x59\x05\xf8\x89\x36\x05\xc5\xfa\x5d\x05\xcc\x89\x36\x05\xc3", 81, 9, 9,
     {0xa4a7d14, 0xa4a7d2c, 0xa4a7d28, 0xa4a7d0c, 0xa4a7cf0, 0xa4a7cfc, 0xa4a7d08, 0xa4a7d38, 0xa4a7d40}, 0xa4a7d1c, 1},
    {0x4f566a0, "\xc5\xfa\x10\x05\x78\x16\x55\x05\xc5\xfa\x59\x05\x80\x16\x55\x05\xc5\xfa\x59\x05\x58\x16\x55\x05\xc5\xfa\x5d\x05\x64\x16\x55\x05\xc5\xfa\x59\x05\x74\x16\x55\x05\xc3", 41, 4, 3,
     {0xa4a7d20, 0xa4a7d30, 0xa4a7d10, 0xa4a7d3c}, 0xa4a7d24, 1}};
typedef struct { XnRuntime *rt; const XnGmDensity *d; } XnGmDensityUse;
static XnGmDensityUse g_gm_density[4];
static _Atomic uint64_t g_gm_density_calls[4];
static void dyn_gm_density(cpu_ctx *ctx, void *user) {
  const XnGmDensityUse *u = user;
  HostRt *h = m30GlueHostRt(u->rt->glue);
  atomic_fetch_add_explicit(&g_gm_density_calls[u - g_gm_density], 1, memory_order_relaxed);
  const uint64_t t_in = rt_gm_clock();
  float v = 1, f = 0;
  for (uint32_t i = 0; i < u->d->nf; i++) {
    if (hostRead(h, u->rt->title_base + u->d->f[i], &f, 4)) f = 0;
    v *= f;
    if (u->d->ceil_after == i + 1u && !hostRead(h, u->rt->title_base + u->d->ceil, &f, 4)) v = v < f ? v : f;
  }
  const uint32_t bits = atomic_load_explicit(u->d->cars ? &g_gm.traffic : &g_gm.crowd, memory_order_relaxed);
  memcpy(&f, &bits, 4);
  cpu_ymm y = {{0}};
  y.f[0] = v * f;
  cpu_ctx_set_ymm(ctx, 0, &y);
  if (t_in) atomic_fetch_add_explicit(&g_gm.ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t_in, memory_order_relaxed);
}

// the pad and the window
static const XnGmPad kGmPad = {.menu = GameInputGamepadMenu, .view = GameInputGamepadView, .a = GameInputGamepadA, .b = GameInputGamepadB, .x = GameInputGamepadX,
                               .up = GameInputGamepadDPadUp, .down = GameInputGamepadDPadDown, .left = GameInputGamepadDPadLeft, .right = GameInputGamepadDPadRight};
// All pads as the game would see them; the menu takes what belongs to it. Present thread, and the game's main loop (rt_fresh_input).
// 1: the menu kept them, the game sees nothing.
static int rt_gm_pads(void *user, GameInputGamepadState *st, uint32_t n) {
  (void)user;
  if (!g_gm.on || !n) return 0;
  const uint64_t t0 = rt_gm_clock();
  uint32_t b = 0;
  for (uint32_t i = 0; i < n; i++) b |= st[i].buttons;
  pthread_mutex_lock(&g_gm.mu);
  if (g_gm.m.open)
    for (uint32_t i = 0; i < n; i++)
      b |= (st[i].leftThumbstickY > 0.6f ? GameInputGamepadDPadUp : 0) | (st[i].leftThumbstickY < -0.6f ? GameInputGamepadDPadDown : 0) |
           (st[i].leftThumbstickX > 0.6f ? GameInputGamepadDPadRight : 0) | (st[i].leftThumbstickX < -0.6f ? GameInputGamepadDPadLeft : 0);
  const bool was = g_gm.m.open;
  const uint32_t edits = g_gm.m.edits;
  uint32_t see = b;
  const bool ours = xnGmLook(&g_gm.m, &kGmPad, &see, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
  if (g_gm.m.edits != edits) rt_gm_ours();
  if (was && !g_gm.m.open) rt_gm_closed();
  pthread_mutex_unlock(&g_gm.mu);
  if (ours) memset(st, 0, n * sizeof *st);
  else if (see != b) {
    for (uint32_t i = 0; i < n; i++) st[i].buttons &= ~(b & ~see);
    st[0].buttons |= see & ~b;
  }
  if (t0) atomic_fetch_add_explicit(&g_gm.ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, memory_order_relaxed);
  return ours;
}
static uint32_t rt_gm_view(void *user, void *out) {   // main thread
  (void)user;
  pthread_mutex_lock(&g_gm.mu);
  const uint32_t gen = g_gm.m.gen;
  if (out) memcpy(out, &g_gm.m, sizeof g_gm.m);
  pthread_mutex_unlock(&g_gm.mu);
  return gen;
}
static void rt_gm_key(void *user) {   // main thread: G
  (void)user;
  pthread_mutex_lock(&g_gm.mu);
  xnGmOpen(&g_gm.m, !g_gm.m.open);
  if (!g_gm.m.open) rt_gm_closed();
  pthread_mutex_unlock(&g_gm.mu);
}
static void rt_gm_counter(void *user, int mode) {   // main thread: F3 has changed the counter
  (void)user;
  pthread_mutex_lock(&g_gm.mu);
  for (int i = 0; i < XN_GM_N; i++)
    if (kXnGm[i].kind == XN_GM_FREE && !strcmp(kXnGm[i].sw, "COUNTER")) (void)xnGmChoose(&g_gm.m, i, xnGmNearest(&kXnGm[i], (float)mode));
  rt_gm_ours();
  if (!g_gm.m.open) rt_gm_save();
  pthread_mutex_unlock(&g_gm.mu);
}
// Control scripts, all in the running game and never written to the player's file:
//   set GFX_<key, large or small letters> <choice, counted from 0>    set GFX_PROFILE <0 Automatic, 1 always full quality, 2 Faster, 3 Automatic: 30 FPS, 4 almost full quality, 5 the custom set>    set GFX_MENU 0|1
//   set GFX_LIVE_RESET 1                      settings that need a restart (XN_GM_START) are applied at once, too
//   set GFX_W_<hex> n, GFX_F_<hex> x, GFX_B_<hex> n    a field of the settings block as whole number, float or byte; set GFX_RAW 0 gives the game's own back
//   set GFX_SHOT n                            the open menu as it is drawn, written to <XNATIVE_GFX_FILE>.n.png
//   set GFX_SAVE 1                            everything as it is now is written to XNATIVE_GFX_FILE, a script's choices too
//   set GFX_LOW 0|1|2                         with "automatic" on: by the load, always up, always lowered (one more for each further step)
//   set GFX_RESET 1                           the game makes its render targets anew once (a pause)
//   set GFX_SPEED n                           the 30 FPS rule is told n - 1 m/s; 0: the player's own speed
//   set GFX_HAND 1, set GFX_BURST 1           see "bare, burst" above
//   set GFX_CALLS 1                           logs how often the hooks were called since the last time
static int rt_gm_control(const char *name, double v) {   // -1: not ours
  if (strncmp(name, "GFX_", 4)) return -1;
  const char *k = name + 4;
  if (!g_gm.on || !isfinite(v)) return 0;
  const bool whole = v == floor(v) && v >= 0 && v <= 65535;
  int ok = 0;
  pthread_mutex_lock(&g_gm.mu);
  const uint32_t before = g_gm.m.edits;
  int8_t was[XN_GM_N];
  memcpy(was, g_gm.m.want, sizeof was);
  if (k[0] && k[1] == '_' && strchr("WFB", k[0])) {
    ok = (k[0] == 'F' || (whole && (k[0] == 'W' || v < 256))) && rt_gm_raw_set(k[0], k + 2, v);
    if (ok) g_gm.given = ~g_gm.m.edits;   // hand over at the next question
  } else if (!strcmp(k, "RAW")) {
    for (int i = 0; i < XN_GM_RAW; i++) g_gm.raw[i].on = false;
    g_gm.given = ~g_gm.m.edits;
    ok = v == 0;
  } else if (!whole) ok = 0;
  else if (!strcmp(k, "MENU")) { xnGmOpen(&g_gm.m, v > 0); g_gm.given = ~g_gm.m.edits; g_gm.pause = true; ok = 1; }
  else if (!strcmp(k, "SHOT")) {
    char to[PATH_MAX];
    snprintf(to, sizeof to, "%s.%d.png", g_gm.path ? g_gm.path : "", (int)v);
    if ((ok = g_gm.path != NULL)) xnWindowMenuShot(g_gm.win, to);
  }
  else if (!strcmp(k, "LOW")) { if ((ok = v <= XN_GM_STEPS + 1)) { g_gm.force = (int)v; xnLoadStepsInit(&g_gm.load, kGmStepSave, XN_GM_STEPS); xnLoad30Init(&g_gm.load30, kGmSave30); g_gm.load_edits = ~g_gm.m.edits; } }
  else if (!strcmp(k, "SAVE")) { memset(g_gm.kept, -1, sizeof g_gm.kept); g_gm.saved = ~g_gm.m.edits; rt_gm_save(); ok = g_gm.path != NULL; }
  else if (!strcmp(k, "HAND")) { g_gm.bare = v > 0; ok = 1; }
  else if (!strcmp(k, "BURST")) { g_gm.burst = v > 0; ok = 1; }
  else if (!strcmp(k, "RESET")) {   // only with the known code: cmp byte ptr [+0x75de420], 1; jne
    if ((ok = v == 1 && g_gm.reset_known)) g_gm.reset = 1;
  }
  else if (!strcmp(k, "SPEED")) { g_gm.speed = (int)v; ok = 1; }
  else if (!strcmp(k, "LIVE_RESET")) { g_gm.all = v > 0; g_gm.given = ~g_gm.m.edits; ok = 1; }
  else if (!strcmp(k, "PROFILE")) { if (!g_gm.m.few && (v < XN_GM_PROFILES || (v == XN_GM_P_OWN && g_gm.m.have))) { xnGmTake(&g_gm.m, (int)v); ok = 1; } }
  else if (!strcmp(k, "CALLS")) {
    const uint64_t f = xnProf3dFrame(), n = f > g_gm.asked_f3d ? f - g_gm.asked_f3d : 1;
    double c[4];
    for (int i = 0; i < 4; i++) c[i] = (double)atomic_exchange(&g_gm_density_calls[i], 0) / (double)n;
    rt_log("[GFX_MENU] calls a frame over %llu frames: question %.2f, people %.2f and %.2f, cars %.2f, parked %.2f; %.4f ms a frame in all hooks%s", (unsigned long long)n, (double)g_gm.asked / (double)n, c[0], c[1], c[2], c[3], (double)atomic_exchange(&g_gm.ns, 0) / 1e6 / (double)n, g_gm.timed ? "" : " (not timed before now)");
    g_gm.timed = 1;
    g_gm.asked = 0;
    g_gm.asked_f3d = f;
    ok = 1;
  } else for (int i = 0; i < XN_GM_N; i++)
    if (xnGmHas(&g_gm.m, i + 1) && !strcasecmp(k, kXnGm[i].key) && v < kXnGm[i].n) { (void)xnGmChoose(&g_gm.m, i, (int)v); ok = 1; }
  if (g_gm.m.edits != before) {
    g_gm.pause = true;
    if (g_gm.saved == before) g_gm.saved = g_gm.m.edits;   // a script's choice is no choice of the player
    for (int i = 0; i < XN_GM_N; i++) if (g_gm.m.want[i] != was[i]) g_gm.kept[i] = g_gm.m.want[i];
    rt_gm_ours();
  }
  pthread_mutex_unlock(&g_gm.mu);
  return ok;
}
static void rt_gm_window(XnWindow *w) {
  if (!g_gm.on) return;
  static const XnMenuSource src = {rt_gm_view, rt_gm_key, rt_gm_counter};
  g_gm.win = w;
  xnWindowSetMenu(w, &src, NULL, g_gm.path != NULL);
}

// A file that still has the row "Faster settings": a copy of it is kept beside it, once, and then it is written as it is read now. Without a copy it
// stays as it is.
static void rt_gm_moved(const char *path) {
  char to[PATH_MAX];
  int err = 0;
  char *old = xnPfRead(path, &err);
  snprintf(to, sizeof to, "%s.before-faster", path);
  FILE *f = old ? fopen(to, "wx") : NULL;
  bool ok = !f && old && errno == EEXIST;
  if (f) { ok = fputs(old, f) >= 0; ok = !fclose(f) && ok; if (!ok) remove(to); }
  free(old);
  if (ok) { memset(g_gm.kept, -1, sizeof g_gm.kept); g_gm.saved = ~g_gm.m.edits; rt_gm_save(); }
  rt_log("[GFX_MENU] \"Faster settings\" is the profile \"Faster\" now: the file stands on \"%s\"%s%s", xnGmNamed(&g_gm.m), ok ? ", the old one is " : ", but no copy could be made and it is not changed", ok ? to : "");
}
static void rt_gm_install(XnRuntime *rt) {   // after rt_looks_install and rt_control_install
  const char *e = getenv("XNATIVE_GFX_MENU"), *path = getenv("XNATIVE_GFX_FILE");
  if (e && *e == '0') return;
  const bool few = g_xn_config.console_mode != 0x64u;   // Series S mode: no graphics settings of the game, no hooks for them
  xnGmInit(&g_gm.m);
  memset(g_gm.kept, -1, sizeof g_gm.kept);
  g_gm_rt = rt;
  // How this game was started; what the file says comes on top of it.
  g_gm_own[XN_GM_COUNTER].v = g_xn_config.hud_mode == XN_HUD_OFF || g_xn_config.hud_mode == XN_HUD_DETAILED || g_xn_config.hud_mode == XN_HUD_MEDIUM ? (uint32_t)g_xn_config.hud_mode : XN_HUD_MINIMAL;
  g_gm_own[XN_GM_HEARD].v = rt->enable_audio != 0;
  g_gm_own[XN_GM_KID].v = g_xn_config.kid_mode != 0;
  g_gm_own[XN_GM_KID_SOUND].v = g_xn_config.kid_mode ? (uint32_t)g_xn_config.kid_audio : KID_AUDIO_BLEEP;
  for (int i = 0; i < XN_GM_OWN; i++) g_gm_own[i].done = g_gm_own[i].v;
  g_gm.pause = true;
  // A start with the game's own Series S settings: tests only, the menu does it with the profile "Faster"
  e = getenv("XNATIVE_LOOK_S_GRAPHICS");
  g_gm.m.fast = e && *e == '1';
  if (path && *path) {
    g_gm.path = path;
    int err = 0;
    char *text = xnPfRead(path, &err);
    struct stat st;
    if (!text && (err != ENOENT || !lstat(path, &st))) g_gm.unread = err;   // not a first start; a link that leads nowhere is none either
    g_gm.kid_unsure = text ? xnPfOnOff(text, "kid_mode") == XN_PF_DAMAGED : g_gm.unread != 0;
    if (text) {
      int bad = xnGmLoad(&g_gm.m, text);
      char other[128];
      for (size_t i = 0; i < sizeof kXnPfLauncher / sizeof *kXnPfLauncher; i++) bad -= xnPfGet(text, kXnPfLauncher[i], other, sizeof other);   // the launcher's own
      rt_log("[GFX_MENU] %s: %u choices%s", path, g_gm.m.edits, bad > 0 ? ", some lines were not understood" : "");
      free(text);
    } else if (g_gm.unread) rt_log("[GFX_MENU] %s could not be read: %s", path, strerror(err));
    memcpy(g_gm.kept, g_gm.m.want, sizeof g_gm.kept);
    e = getenv("XNATIVE_GFX_PROFILE");
    if (few) {
      xnGmOnlyFree(&g_gm.m);
      memcpy(g_gm.kept, g_gm.m.want, sizeof g_gm.kept);
    } else if (g_gm.m.active < 0) {   // the first time: Almost full quality, or what the start asks for
      if (!e || *e < '0' || *e >= '0' + XN_GM_PROFILES || e[1]) e = "4";
      _Static_assert(XN_GM_P_NEAR == 4, "the default");
      xnGmTake(&g_gm.m, *e - '0');   // `kept` stays empty: the first change writes the whole profile
      rt_log("[GFX_MENU] %s holds no choices, starting with the profile %s", path, xnGmProfileName(*e - '0'));
    }
    for (int i = 0; i < XN_GM_N && g_gm.kid_unsure; i++) {
      if (kXnGm[i].kind != XN_GM_FREE || strcmp(kXnGm[i].sw, "KID_MODE")) continue;
      g_gm.m.want[i] = 1;    // no choice of the player: nothing is written for it alone
      g_gm.kept[i] = -1;     // but with the next choice it is, so that the file says it again
      rt_log("[GFX_MENU] the settings could not be read (%s): Kid Mode is on, the menu turns it off", g_gm.unread ? "the file" : "the line of Kid Mode");
    }
    g_gm.saved = g_gm.m.edits;
    if (g_gm.m.moved && !few) rt_gm_moved(path);
  }
  if (few) xnGmOnlyFree(&g_gm.m);
  static const char ask[] = "\x8b\x91\x40\x08\x00\x00\xb0\x01\x83\xfa\x01\x74\x29\x44\x8a\x81\x44\x08\x00\x00\x45\x89\xc1\x41\x80\xe1\x02\x75\x19\x85\xd2\x74\x15"
                            "\x41\x80\xe0\x01\x75\x0f\x80\xb9\x88\x24\x00\x00\x00\x75\x06\x8a\x81\x89\x24\x00\x00\xc3";
  static const char set[] = "\x56\x57\x55\x53\x48\x83\xec\x28\x48\x89\xce\x48\x81\xc1\x48\x08\x00\x00\x48\x89\xd7";
  _Static_assert(sizeof ask - 1 == 0x37, "the whole function");
  if (!few && scale_signature(rt, XN_GM_ASK, ask, sizeof ask - 1) && scale_signature(rt, XN_GM_SET, set, sizeof set - 1))
    g_gm.live = cpu_aot_add_thunk2(rt->aot, rt->title_base + XN_GM_ASK, dyn_gm_ask, rt) == CPU_OK;
  static const char reset[] = "\x80\x3d\x63\xae\x16\x05\x01\x75\x36";
  g_gm.reset_known = scale_signature(rt, 0x24735b6, reset, sizeof reset - 1);
  int dens = 0;
  for (int i = 0; !few && i < 4; i++) {
    g_gm_density[i] = (XnGmDensityUse){rt, &kGmDensity[i]};
    const uint32_t half = kGmDensity[i].len > 64 ? 64 : kGmDensity[i].len;   // the compare takes 64 bytes at most
    dens += scale_signature(rt, kGmDensity[i].fn, kGmDensity[i].sig, half) && scale_signature(rt, kGmDensity[i].fn + half, kGmDensity[i].sig + half, kGmDensity[i].len - half) &&
            cpu_aot_add_thunk2(rt->aot, rt->title_base + kGmDensity[i].fn, dyn_gm_density, &g_gm_density[i]) == CPU_OK;
  }
  // Even pictures asked for by the start stay on until the row is changed; 0 is no choice, every play script passes it.
  e = getenv("XNATIVE_SHOW_EVEN");
  if (e && *e >= '1' && *e <= '8' && !e[1]) {
    g_xn_show_even = (uint32_t)(*e - '0');   // the window, made later, sets the same
    for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].sw && !strcmp(kXnGm[i].sw, "SHOW_EVEN")) g_gm.m.want[i] = g_gm.kept[i] = -1;
  }
  // The start's own report names the flags; where the file says otherwise, the log has to say what the game really plays with.
  for (int i = 0; path && *path && i < XN_GM_N; i++) {
    const XnGmOption *o = &kXnGm[i];
    const int c = g_gm.m.want[i];
    if (c < 0 || (o->kind != XN_GM_FREE && o->kind != XN_GM_SWITCH) || !strcmp(o->sw, "KID_SOUND") || (!strcmp(o->sw, "KID_MODE") && g_xn_config.kid_mode) || (!strcmp(o->sw, "SOUND") && !rt->enable_audio)) continue;
    const uint32_t *v = rt_gm_switch(o->sw);
    if (!v || *v == (uint32_t)o->c[c].v) continue;
    const char *was = "another value";
    for (int k = 0; k < o->n; k++) if ((uint32_t)o->c[k].v == *v) was = o->c[k].text;
    rt_log("[GFX_MENU] the settings file overrules the start: %s = %s (the start said %s, %u)", o->key, o->c[c].text, was, *v);
  }
  // Kid Mode of the start stays on, whatever the file says; Kid Mode of the file is on before the game's first word, or the game does not start.
  for (int i = 0; i < XN_GM_N; i++) {
    if (kXnGm[i].kind != XN_GM_FREE || strcmp(kXnGm[i].sw, "KID_MODE")) continue;
    if (g_xn_config.kid_mode) g_gm.m.want[i] = g_gm.kept[i] = -1;
    else if (g_gm.m.want[i] == 1) {
      const int sound = g_gm.m.want[i + 1];   // the row behind it
      g_xn_config.kid_mode = 1;
      g_xn_config.kid_audio = sound >= 0 ? (int)kXnGm[i + 1].c[sound].v : KID_AUDIO_BLEEP;
      if (rt_kid_start(rt) < 0) exit(1);
      g_gm_own[XN_GM_KID].v = g_gm_own[XN_GM_KID].done = 1;
      g_gm_own[XN_GM_KID_SOUND].v = g_gm_own[XN_GM_KID_SOUND].done = (uint32_t)g_xn_config.kid_audio;
    }
  }
  g_gm.on = 1;
  xnativeGameInputSetPadFilter(rt_gm_pads, NULL);
  pthread_mutex_lock(&g_gm.mu);
  rt_gm_ours();
  pthread_mutex_unlock(&g_gm.mu);
  rt_log("[GFX_MENU] ready: G on the keyboard, View + Menu on the pad; %s; %d of 4 densities%s", few ? "Series S: only picture, sound and family" : g_gm.live ? "settings change while the game runs" : "SETTINGS CHANGE ONLY AT A START, the game's code is not the known one", dens,
         g_gm.path ? "" : "; choices are not kept, XNATIVE_GFX_FILE is not set");
  if (g_gm.m.fast) rt_log("[GFX_MENU] started with the game's Series S settings: no choice goes above them in this game");
}
