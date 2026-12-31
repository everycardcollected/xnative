// The part of src/app/xnative_gfxmenu.inc that runs with every picture (rt_gm_load_tick), and the pad. CPU only: no game, no window.
// The file is included as xnative_run.m does it; what it takes from there is stood in for below.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cpu_aot.h"
#include "gfx_show_even.h"
#include "host_rt.h"
#include "kid_mode.h"
#include "xn_prof.h"
#include "xnative_gameinput.h"
#include "xnative_window.h"

typedef struct M30Glue M30Glue;
typedef struct { M30Glue *glue; uint64_t title_base; cpu_aot *aot; int enable_audio; XnWindow *win; } XnRuntime;
HostRt *m30GlueHostRt(M30Glue *g);
static struct { int hud_mode, kid_mode, kid_audio; uint32_t console_mode; } g_xn_config;
_Atomic int g_xn_audio_off;
static uint32_t g_detail = 100;
typedef struct { const char *name; uint32_t *v; double lo, hi; } XnCtlSwitch;
static const XnCtlSwitch g_ctl_switches[] = {{"LOOK_DETAIL", &g_detail, 0, 400}};
static void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char g_log[8192];
static void rt_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vsnprintf(g_log + strlen(g_log), sizeof g_log - strlen(g_log), fmt, a); va_end(a); }
static int scale_signature(XnRuntime *rt, uint32_t rva, const char *sig, size_t n) { (void)rt; (void)rva; (void)sig; (void)n; return 0; }
static int rt_cpu_call(void *ctx, HostRt *h, uint64_t rip, const uint64_t *args, int nargs, uint64_t *ret) { (void)ctx; (void)h; (void)rip; (void)args; (void)nargs; (void)ret; return 1; }
static bool rt_kid_switch(XnRuntime *rt, bool on, int audio) { (void)rt; (void)on; (void)audio; return true; }
static int g_kid_starts;
static int rt_kid_start(XnRuntime *rt) { (void)rt; g_kid_starts++; return 0; }
static void rt_look_detail_hand(void *v) { (void)v; }
static uint32_t rt_place_speed(void) { return 0; }
uint64_t xnProf3dFrame(void) { return 0; }
uint32_t g_xn_show_even;
void xnativeGameInputSetPadFilter(XnPadFilter f, void *user) { (void)f; (void)user; }
void xnWindowSetHudMode(XnWindow *win, int mode) { (void)win; (void)mode; }
static char g_note[256];
void xnWindowNote(XnWindow *win, const char *text) { (void)win; snprintf(g_note, sizeof g_note, "%s", text); }
#include "../../src/app/xnative_gfxmenu.inc"

static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); bad++; } } while (0)

static void start(int profile) {   // a game that has just begun with this profile
  xnGmInit(&g_gm.m);
  memset(&g_gm.load, 0, sizeof g_gm.load);
  memset(&g_gm.load30, 0, sizeof g_gm.load30);
  g_gm.on = 1;
  g_gm.force = g_gm.load_fps = 0;
  g_gm.next = g_gm.ramp = 0;
  g_detail = 100;
  xnGmTake(&g_gm.m, profile);
  g_gm.load_edits = ~g_gm.m.edits;
  rt_gm_ours();
}
static void take(int profile) { xnGmTake(&g_gm.m, profile); rt_gm_ours(); }   // as the menu and scripts do it
static void pictures(int n, uint32_t us) { for (int i = 0; i < n; i++) rt_gm_load_tick(us, us, 5000); }
static int row(const char *key) { for (int i = 0; i < XN_GM_N; i++) if (!strcmp(kXnGm[i].key, key)) return i; return -1; }

// Object distance goes down one percent a picture. A choice of the player on the way must take hold, not leave it where it was.
static void testRamp(void) {
  start(XN_GM_P_AUTO);
  g_gm.force = 2;
  pictures(20, 20000);
  CHECK(g_gm.ramp && g_detail > 55 && g_detail < 100);   // half way
  take(XN_GM_P_X);
  pictures(1, 20000);
  CHECK(g_detail == 100 && !g_gm.ramp);
  pictures(50, 20000);
  CHECK(g_detail == 100);

  start(XN_GM_P_AUTO);   // the row itself
  g_gm.force = 2;
  pictures(20, 20000);
  CHECK(g_gm.ramp && g_detail > 55);
  CHECK(xnGmChoose(&g_gm.m, row("object_distance"), 0));
  rt_gm_ours();
  pictures(1, 20000);
  CHECK(g_detail == 40);
  pictures(300, 20000);
  CHECK(g_detail == 40 && !g_gm.ramp);
}

// Lowered by a heavy scene, switched off, and on again in a light one: it begins with full quality.
static void testAgain(int profile) {
  start(profile);
  pictures(400, 45000);
  CHECK(g_gm.m.level == 1 && !g_gm.ramp && g_detail < 100 && (profile == XN_GM_P_AUTO30 ? g_gm.load30.low == 1 : g_gm.load.level == 1));
  take(XN_GM_P_X);
  pictures(5, 45000);
  CHECK(!g_gm.m.level && g_detail == 100);
  take(profile);
  for (int i = 0; i < 20; i++) { pictures(1, 20000); CHECK(!g_gm.m.level && g_detail == 100); }
  pictures(400, 45000);
  CHECK(g_gm.m.level == 1);   // and it still lowers
}

// The stick is held to the left while the menu opens with G: rt_gm_pads takes it for a direction only from then on, and it must not change the profile.
static void testStick(void) {
  start(XN_GM_P_S);
  GameInputGamepadState st = {.leftThumbstickX = -1};
  rt_gm_pads(NULL, &st, 1);
  CHECK(st.leftThumbstickX == -1);   // the game's
  rt_gm_key(NULL);
  for (int i = 0; i < 3; i++) {
    st = (GameInputGamepadState){.leftThumbstickX = -1};
    rt_gm_pads(NULL, &st, 1);
    CHECK(st.leftThumbstickX == 0 && g_gm.m.active == XN_GM_P_S);
  }
  st = (GameInputGamepadState){0};
  rt_gm_pads(NULL, &st, 1);
  st.leftThumbstickX = -1;
  rt_gm_pads(NULL, &st, 1);
  CHECK(g_gm.m.active == XN_GM_P_NEAR);
  rt_gm_key(NULL);
  CHECK(!g_gm.m.open);
}

// A start with a settings file in every state, as rt_gm_install does it, on files of the test's own.
static char g_dir[PATH_MAX], g_path[PATH_MAX + 32], g_old[PATH_MAX + 64];
static XnRuntime g_rt;
static void put(const char *t) { FILE *f = fopen(g_path, "w"); fputs(t, f); fclose(f); }
static bool has(const char *path, const char *part) { int e; char *t = xnPfRead(path, &e); const bool ok = t && strstr(t, part); free(t); return ok; }
static void begin(uint32_t console) {
  memset(&g_gm, 0, sizeof g_gm);
  pthread_mutex_init(&g_gm.mu, NULL);
  for (int i = 0; i < XN_GM_OWN; i++) g_gm_own[i].v = g_gm_own[i].done = 0;
  memset(&g_xn_config, 0, sizeof g_xn_config);
  g_xn_config.console_mode = console;
  g_kid_starts = 0;
  *g_log = *g_note = 0;
  g_rt.win = (XnWindow *)&g_rt;   // only its presence counts
  rt_gm_install(&g_rt);
}
static bool kid(void) { return g_xn_config.kid_mode && g_kid_starts == 1 && g_gm_own[XN_GM_KID].v == 1 && xnGmShown(&g_gm.m, row("kid_mode")) == 1; }
static bool warned(void) {
  rt_gm_load_tick(20000, 20000, 5000);
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
  return strstr(g_note, "Kid Mode is on") && strstr(g_log, "Kid Mode is on");
}
static void choose(const char *key, int c) { CHECK(xnGmChoose(&g_gm.m, row(key), c)); pthread_mutex_lock(&g_gm.mu); rt_gm_ours(); rt_gm_closed(); pthread_mutex_unlock(&g_gm.mu); }
static void testFile(uint32_t console) {
  struct stat a, b;
  // As before: no file, a file without the row, On, Off.
  begin(console); CHECK(!g_xn_config.kid_mode && !warned() && stat(g_path, &a));
  put("sound = On\n"); begin(console); CHECK(!g_xn_config.kid_mode && !warned());
  put("kid_mode = Off\n"); begin(console); CHECK(!g_xn_config.kid_mode && !warned());
  put("kid_mode = On\nkid_sound = Mute\n"); begin(console); CHECK(kid() && g_xn_config.kid_audio == KID_AUDIO_MUTE && !warned());
  // Empty, cut off, a damaged line: on and said; a start and an end alone write nothing.
  static const char *const hurt[] = {"", "\n", "sound = On\ntrees = Lo", "sound = On\nkid_mode = O", "sound = On\nkid_mode = #\n", "kid_mode On\n", "kid_mode = On\nkid_mode = #\n"};
  for (size_t i = 0; i < sizeof hurt / sizeof *hurt; i++) {
    put(hurt[i]);
    stat(g_path, &a);
    begin(console);
    CHECK(kid() && warned());
    rt_gm_save();
    CHECK(!stat(g_path, &b) && a.st_ino == b.st_ino && a.st_size == b.st_size);
    choose("counter", 0);   // another choice: Kid Mode is not lost with it
    CHECK(has(g_path, "kid_mode = On\n"));
    begin(console); CHECK(kid() && !warned());
    choose("kid_mode", 0);
    begin(console); CHECK(!g_xn_config.kid_mode && !warned());
  }
  // There, but not to be opened, not to be read (a folder), too large, no text, a link that leads nowhere.
  for (int how = 0; how < 5; how++) {
    unlink(g_path);
    if (how == 1) mkdir(g_path, 0700);
    else if (how == 4) symlink("nowhere", g_path);
    else {
      put("kid_mode = On\nmine = 1\n");
      if (how == 0) chmod(g_path, 0);
      if (how == 2) { FILE *f = fopen(g_path, "a"); for (int i = 0; i < XN_PF_MAX; i++) fputc('#', f); fclose(f); }
      if (how == 3) { FILE *f = fopen(g_path, "a"); fputc(0, f); fclose(f); }
    }
    lstat(g_path, &a);
    begin(console);
    CHECK(kid() && warned());
    rt_gm_save();
    CHECK(!lstat(g_path, &b) && a.st_ino == b.st_ino && lstat(g_old, &b));   // untouched, no other file
    choose("kid_mode", 0);
    CHECK(has(g_path, "kid_mode = Off\n") && !lstat(g_old, &b) && a.st_ino == b.st_ino && a.st_size == b.st_size);   // the old one, whole, under its other name
    begin(console); CHECK(!g_xn_config.kid_mode && !warned());
    if (how == 1) rmdir(g_old); else unlink(g_old);
  }
  unlink(g_path);
}
int main(void) {
  @autoreleasepool {
    testRamp();
    testAgain(XN_GM_P_AUTO);
    testAgain(XN_GM_P_AUTO30);
    testStick();
    snprintf(g_dir, sizeof g_dir, "%s/xn_menu_file.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    if (!mkdtemp(g_dir)) return 2;
    snprintf(g_path, sizeof g_path, "%s/graphics.txt", g_dir);
    snprintf(g_old, sizeof g_old, "%s.unreadable", g_path);
    unsetenv("XNATIVE_GFX_MENU"); unsetenv("XNATIVE_CONTROL"); unsetenv("XNATIVE_SHOW_EVEN"); unsetenv("XNATIVE_LOOK_S_GRAPHICS"); unsetenv("XNATIVE_GFX_PROFILE");
    setenv("XNATIVE_GFX_FILE", g_path, 1);
    testFile(0x64u);   // Series X
    testFile(0);       // Series S: no graphics rows
    CHECK(!rmdir(g_dir));
  }
  printf(bad ? "test_gfx_menu_tick: %d FAILED\n" : "test_gfx_menu_tick: all good\n", bad);
  return bad != 0;
}
