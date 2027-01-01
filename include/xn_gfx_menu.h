// xn_gfx_menu.h: the graphics settings a player may change, as a list, a state and the rules between them. Pure C: no window, no game, no threads.
//
//   XN_GM_I32, XN_GM_F32, XN_GM_BOOL   a word of the game's own graphics settings object (0x6f8 bytes, manager + 0x848). The game applies a changed copy itself.
//   XN_GM_SWITCH                       a live switch of ours, by its name in the control table (LOOK_DETAIL)
//   XN_GM_CROWD, XN_GM_TRAFFIC         a factor on the game's own density of people and of cars
//   XN_GM_FREE                         a live switch like XN_GM_SWITCH that no profile touches: frame generation, the upscaler, the counter, sound, Kid Mode
// Apply changes that rebuild render targets when the menu closes and save startup settings for the next launch.
//
// A setting nobody chose is not touched: then the game's own value (or the start switch's) stays, and the menu shows what was read.
// Settings are saved as "key = value" lines.
#ifndef XN_GFX_MENU_H
#define XN_GFX_MENU_H
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_GM_BLOCK = 0x6f8 };   // bytes of the game's settings object
typedef enum { XN_GM_I32, XN_GM_F32, XN_GM_BOOL, XN_GM_SWITCH, XN_GM_CROWD, XN_GM_TRAFFIC, XN_GM_AUTO, XN_GM_FREE } XnGmKind;
typedef enum { XN_GM_LOAD, XN_GM_PICTURE, XN_GM_SOUND, XN_GM_WORLD, XN_GM_SHADOWS, XN_GM_EFFECTS, XN_GM_GROUPS } XnGmGroup;
#ifndef XN_GM_PLANT   // the test's planted faults
#define XN_GM_PLANT 0
#endif
typedef enum { XN_GM_LIVE, XN_GM_PAUSE, XN_GM_START } XnGmWhen;   // at once; when the menu closes, the game stands still for a second; at the next start
typedef struct { const char *text; float v; } XnGmChoice;
typedef struct {
  const char *key, *label, *about;
  XnGmGroup group;
  XnGmKind kind;
  uint32_t at;             // offset in the settings object
  const char *sw;          // XN_GM_SWITCH, XN_GM_FREE: the switch's live name
  XnGmWhen when;
  uint8_t n;
  int8_t x, aut, s;        // the choice in Series X, in Automatic (this Mac) while there is room, and with the Series S look
  int8_t heavy;            // the choice while the picture is slow and "automatic" is on, for settings that stand where Automatic has them; -1: never (a pause, or a change one would see)
  XnGmChoice c[5];         // from least to most work
} XnGmOption;

// The order of the list is the order on the screen; groups must stay together.
static const XnGmOption kXnGm[] = {
    {"automatic", "Lower by itself", "Full quality while there is room, lower while the picture is slow. What you change below stays as you set it.", XN_GM_LOAD, XN_GM_AUTO, 0, NULL, XN_GM_LIVE,
     3, 1, 0, 0, -1, {{"On", 25}, {"Off", 0}, {"30 FPS", 30}}},   // "On" guards 25 pictures a second (xn_load_looks.h), "30 FPS" 30 (xn_load_30.h). The third stands last: scripts and files count on the first two

    {"frame_generation", "Frame generation", "A made-up picture between two real ones: smoother, but the controller answers a little later. ANR and both Redstones need HDR off, else Apple's is used. Lite costs less and looks almost the same.", XN_GM_PICTURE, XN_GM_FREE, 0, "FRAME_GEN", XN_GM_LIVE,
     5, 0, 0, 0, -1, {{"Off", 0}, {"Apple", 1}, {"ANR", 2}, {"Redstone Lite", 4}, {"Redstone", 3}}},
    {"even_pictures", "Even pictures", "Smoother: every picture stays equally long, and a single slow one is hidden. The controller answers about 8 ms later.", XN_GM_PICTURE, XN_GM_SWITCH, 0, "SHOW_EVEN", XN_GM_LIVE,
     2, 0, 0, XN_GM_PLANT == 4, -1, {{"Off", 0}, {"On", 8}}},   // 8 selects GFX_SHOW_AT_INPUT.
    {"upscaler", "Upscaler", "What makes the small picture large: Apple's, AMD's FSR 4 with a light, a large or a full-size network, or Arm's. Changes at once.", XN_GM_PICTURE, XN_GM_FREE, 0, "UPSCALER", XN_GM_LIVE,
     5, 1, 1, 1, -1, {{"Apple", 1}, {"FSR 4", 0}, {"FSR 4 large", 2}, {"FSR 4 max", 3}, {"Arm", 4}}},
    {"dark_areas", "Dark areas", "Lifts the dark tones, so nights are easier to see. Bright areas stay as they are. Not with HDR.", XN_GM_PICTURE, XN_GM_FREE, 0, "DARK_LIFT", XN_GM_LIVE,
     4, 0, 0, 0, -1, {{"As in the game", 0}, {"Lighter", 1}, {"Much lighter", 2}, {"Lightest", 3}}},   // xn_screen_space.h. In no profile: the person chooses it
    {"counter", "On-screen counter", "The number of real pictures a second. Details adds milliseconds, upscaler and frame generation. The panel also shows what sets the pace. F3 changes it, too.", XN_GM_PICTURE, XN_GM_FREE, 0, "COUNTER", XN_GM_LIVE,
     4, 1, 1, 1, -1, {{"Off", 0}, {"Number", 3}, {"Details", 4}, {"Panel", 2}}},

    {"sound", "Sound", "All sound of the game.", XN_GM_SOUND, XN_GM_FREE, 0, "SOUND", XN_GM_LIVE, 2, 1, 1, 1, -1, {{"Off", 0}, {"On", 1}}},
    {"kid_mode", "Kid Mode", "Hides swearing in text and in subtitled speech. While it is on, all sound comes 0.4 seconds later.", XN_GM_SOUND, XN_GM_FREE, 0, "KID_MODE", XN_GM_LIVE,
     2, 0, 0, 0, -1, {{"Off", 0}, {"On", 1}}},
    {"kid_sound", "Kid Mode sound", "What is heard in place of a hidden word.", XN_GM_SOUND, XN_GM_FREE, 0, "KID_SOUND", XN_GM_LIVE,
     3, 2, 2, 2, -1, {{"Unchanged", 0}, {"Mute", 2}, {"Bleep", 1}}},

    {"object_distance", "Object distance", "How far away trees, cars and people keep their full models.", XN_GM_WORLD, XN_GM_SWITCH, 0, "LOOK_DETAIL", XN_GM_LIVE,
     5, 4, 4, /* At 55% distant palms lose their crowns. */ 2, 2, {{"40%", 40}, {"55%", 55}, {"70%", 70}, {"85%", 85}, {"100%", 100}}},
    {"power_lines", "Power lines", "Thin wires against the sky break into dots. Thin draws them again as clean lines, after the upscaler.", XN_GM_WORLD, XN_GM_FREE, 0, "WIRES", XN_GM_LIVE,
     2, 0, 0, 0, -1, {{"As in the game", 0}, {"Thin", 3}}},
    {"smooth_road", "Smooth road near cars", "Fewer dark specks on the road around moving cars. Our own addition and not perfect: a faint edge can still show under a car.", XN_GM_WORLD, XN_GM_FREE, 0, "SMOOTH_ROAD", XN_GM_LIVE,
     2, 0, 0, 0, -1, {{"As in the game", 0}, {"On", 1}}},
    {"grass_distance", "Grass distance", "How far away grass keeps its detail.", XN_GM_WORLD, XN_GM_F32, 0x518, NULL, XN_GM_LIVE,
     4, 3, 3, 2, 1, {{"40%", .4f}, {"60%", .6f}, {"80%", .8f}, {"100%", 1}}},
    {"people", "People", "How many people walk around. Those already there leave slowly.", XN_GM_WORLD, XN_GM_CROWD, 0, NULL, XN_GM_LIVE,
     4, 3, 3, 1, -1, {{"25%", .25f}, {"50%", .5f}, {"75%", .75f}, {"100%", 1}}},
    {"traffic", "Traffic", "How many cars drive and park. Those already there leave slowly.", XN_GM_WORLD, XN_GM_TRAFFIC, 0, NULL, XN_GM_LIVE,
     4, 3, 3, 1, -1, {{"25%", .25f}, {"50%", .5f}, {"75%", .75f}, {"100%", 1}}},
    {"detailed_cars", "Most detailed cars", "Cars close by that use the finest model.", XN_GM_WORLD, XN_GM_I32, 0x5dc, NULL, XN_GM_LIVE,
     3, 2, 2, 0, -1, {{"None", 0}, {"1", 1}, {"2", 2}}},
    {"trees", "Trees", "Quality of the trees.", XN_GM_WORLD, XN_GM_I32, 0x5c8, NULL, XN_GM_LIVE, 2, 1, 1, 0, 0, {{"Low", 0}, {"Medium", 1}}},
    {"far_objects", "Distant stand-ins", "Quality of the flat pictures that stand in for far objects.", XN_GM_WORLD, XN_GM_I32, 0x5d0, NULL, XN_GM_LIVE,
     2, 1, 1, 0, 0, {{"Low", 0}, {"Medium", 1}}},
    {"surface_detail", "Surface shape", "How finely surfaces are divided to look uneven.", XN_GM_WORLD, XN_GM_I32, 0x4d0, NULL, XN_GM_LIVE,
     3, 2, 2, 0, 0, {{"Low", 0}, {"Medium", 1}, {"High", 2}}},

    {"sun_shadows", "Sun shadows", "Sharpness of the sun's shadows. On Medium those of large signs and the like appear late.", XN_GM_SHADOWS, XN_GM_I32, 0x4a0, NULL, XN_GM_PAUSE,
     // The game maps levels 0, 1 and 2 to 1536, 1280 and 2048 pixels per side. Large signs cast shadows late at 1280.
     3, 2, 2, /* "Faster": Medium; 1 for Medium plus */ 0, -1, {{"Medium", 1}, {"Medium plus", 0}, {"High", 2}}},
    {"lamp_shadows", "Lamp shadows", "Sharpness of the shadows of lamps and headlights.", XN_GM_SHADOWS, XN_GM_I32, 0x4b8, NULL, XN_GM_PAUSE,
     3, 2, 2, 0, -1, {{"Low", 0}, {"Medium", 1}, {"High", 2}}},
    {"lamp_turns", "Busy lamp shadows", "Every second frame: shadows of moving things under a busy street lamp follow a little later.", XN_GM_SHADOWS, XN_GM_SWITCH, 0, "LAMP_TURNS", XN_GM_LIVE,
     2, 1, 1, 1, XN_GM_PLANT == 6 ? 0 : -1, {{"Every 2nd frame", 1}, {"Every frame", 0}}},   // never by itself: a moving car stands in its own shadow of the frame before
    {"ray_scene", "Ray tracing detail", "How much of the world ray-traced light and reflections see.", XN_GM_SHADOWS, XN_GM_I32, 0x4f8, NULL, XN_GM_PAUSE,   // Read when the game recreates its render targets.
     3, 2, 2, 0, -1, {{"Low", 0}, {"Medium", 1}, {"High", 2}}},
    {"grass_shadows", "Grass shadows", "Shadows cast by grass.", XN_GM_SHADOWS, XN_GM_I32, 0x5a4, NULL, XN_GM_LIVE, 2, 1, 1, 0, 0, {{"Low", 0}, {"Medium", 1}}},
    {"glass_shadows", "See-through shadows", "Shadows cast by glass, smoke and leaves.", XN_GM_SHADOWS, XN_GM_I32, 0x59c, NULL, XN_GM_LIVE,
     2, 1, 1, 0, 0, {{"Low", 0}, {"Medium", 1}}},

    {"burn_marks", "Burn marks on cars", "Soot and burn marks on wrecked cars.", XN_GM_EFFECTS, XN_GM_SWITCH, 0, "LOOK_NO_MARKS", XN_GM_LIVE,
     2, 1, 1, 1, -1, {{"Off", 2}, {"On", 0}}},
    {"particles", "Particles", "Quality of smoke, sparks and dust.", XN_GM_EFFECTS, XN_GM_I32, 0x4c0, NULL, XN_GM_LIVE, 2, 1, 1, 1, 0, {{"Low", 0}, {"Medium", 1}}},
    {"hair", "Hair movement", "How finely hair moves.", XN_GM_EFFECTS, XN_GM_I32, 0x520, NULL, XN_GM_LIVE, 3, 2, 2, 0, 0, {{"Low", 0}, {"Medium", 1}, {"High", 2}}},
    {"waves", "Water waves", "Quality of the waves on water.", XN_GM_EFFECTS, XN_GM_I32, 0x608, NULL, XN_GM_LIVE, 3, 2, 2, 1, 0, {{"Low", 0}, {"Medium", 1}, {"High", 2}}},
    {"fog_light", "Light in fog", "Quality of light beams and lit fog.", XN_GM_EFFECTS, XN_GM_I32, 0x5e0, NULL, XN_GM_PAUSE, 2, 1, 1, 0, -1, {{"Low", 0}, {"Medium", 1}}},
};
enum { XN_GM_N = sizeof kXnGm / sizeof *kXnGm };
// The Faster profile also changes these settings, which have no menu rows.
typedef struct { uint32_t at; XnGmKind kind; XnGmWhen when; float x, s; } XnGmDeep;
static const XnGmDeep kXnGmDeep[] = {
    {0x4a4, XN_GM_I32, XN_GM_PAUSE, 2, 0}, {0x4b0, XN_GM_I32, XN_GM_PAUSE, 2, 1}, {0x504, XN_GM_I32, XN_GM_PAUSE, 0, 1}, {0x578, XN_GM_I32, XN_GM_PAUSE, 2, 0},
    {0x5bc, XN_GM_I32, XN_GM_PAUSE, 1, 0}, {0x604, XN_GM_I32, XN_GM_PAUSE, 2, 1}, {0x4d4, XN_GM_I32, XN_GM_LIVE, 2, 1}, {0x51c, XN_GM_I32, XN_GM_LIVE, 2, 0},
    {0x564, XN_GM_I32, XN_GM_LIVE, 1, 0}, {0x5a0, XN_GM_I32, XN_GM_LIVE, 1, 0}, {0x5d8, XN_GM_I32, XN_GM_LIVE, 3, 1}, {0x610, XN_GM_I32, XN_GM_LIVE, 1, 0},
    {0x61c, XN_GM_I32, XN_GM_LIVE, 1, 0}, {0x620, XN_GM_F32, XN_GM_LIVE, 0, -1.5f}};
enum { XN_GM_DEEP = sizeof kXnGmDeep / sizeof *kXnGmDeep };
static inline const char *xnGmGroupName(XnGmGroup g) {
  return g == XN_GM_LOAD ? "Automatic" : g == XN_GM_WORLD ? "World" : g == XN_GM_SHADOWS ? "Shadows and ray tracing" : g == XN_GM_PICTURE ? "Picture" : g == XN_GM_SOUND ? "Sound and family" : "Effects";
}

typedef enum { XN_GM_P_AUTO, XN_GM_P_X, XN_GM_P_S, XN_GM_P_AUTO30, XN_GM_P_NEAR, XN_GM_PROFILES, XN_GM_P_OWN = XN_GM_PROFILES } XnGmProfile;   // the numbers stay: test scripts name them
// The order on the profile line; going left from the first one leads to the last.
static inline int xnGmPlace(int k) { static const int8_t at[XN_GM_PROFILES] = {XN_GM_P_AUTO, XN_GM_P_X, XN_GM_P_NEAR, XN_GM_P_S, XN_GM_P_AUTO30}; return k >= XN_GM_PROFILES ? XN_GM_P_OWN : at[k]; }
static inline const char *xnGmProfileName(int p) {
  return p == XN_GM_P_AUTO ? "Automatic" : p == XN_GM_P_X ? "Always full quality" : p == XN_GM_P_S ? "Faster" : p == XN_GM_P_AUTO30 ? "Automatic: 30 FPS" : p == XN_GM_P_NEAR ? "Almost full quality" : "Custom";
}

typedef struct {
  int8_t want[XN_GM_N];    // the choice, -1: nobody chose
  // The profile line. One set of values of the player's own is kept beside the profiles: "Custom, from Automatic". It begins with the first row that is changed
  // in a profile, stays when another profile is picked, and is the last choice of the line. Changing a row in another profile would replace it, so that asks first.
  bool few;                // Series S: only the rows of kind XN_GM_FREE, no profiles
  int faster;              // "faster_start" of the file, the row "Faster settings" until version 23: 0 off, 1 on, 2 with a smaller picture
  bool moved;              // the file came from there and stands on "Faster" now
  int8_t active;           // the profile in use, XN_GM_P_OWN: the custom set; -1: nobody chose
  int8_t from;             // the profile the custom set began with
  bool have;               // there is a custom set
  int8_t own[XN_GM_N];     // its values while a profile is in use; while it is in use itself they stand in `want`
  int late;                // values of kXnGmDeep that wait for the menu to close
  int ask;                 // the row whose next press replaces the custom set, 0: none
  int8_t now[XN_GM_N];     // what was read from the game or the switch, -1: not read yet
  int level;               // automatic: steps taken now (xn_load_steps.h); the first one is the settings with a "heavy" choice
  int down, back;          // lowered now: the settings in the places back to down - 1. They follow the level one after the other (xnGmFollow), so that no change catches the eye;
                           // what went down first comes back first, object distance, which takes longest
  bool open;
  int sel;                 // 0: the profile, i + 1: option i
  bool fast;               // this game was started with its own Series S settings: no field goes above them (xnGmTop), whatever a profile or the file says
  uint32_t gen;            // goes up with everything the screen shows
  uint32_t edits;          // goes up with every choice
  uint64_t alone_at, tap_until;   // View or Menu alone, held back since; a short press handed on until
  uint32_t tap;
  uint32_t held;           // buttons of the last look at the pad
  bool first;              // just opened: the next look only learns what is held. The stick counts as a direction from then on, so it would look like a new press
  uint32_t old;            // held since the menu opened: they do nothing until they are let go
  bool drain;              // closed, but the closing buttons are still down: the game does not see the pad yet
  uint64_t repeat_at;      // ns
} XnGm;

static inline void xnGmInit(XnGm *g) {
  memset(g, 0, sizeof *g);
  memset(g->want, -1, sizeof g->want);
  memset(g->now, -1, sizeof g->now);
  memset(g->own, -1, sizeof g->own);
  g->active = g->from = -1;
}
static inline bool xnGmField(const XnGmOption *o) { return o->kind <= XN_GM_BOOL; }
static inline bool xnGmApart(const XnGmOption *o) { return o->kind == XN_GM_FREE; }   // no part of any profile
static inline int xnGmTop(const XnGm *g, int i) { return g->fast && xnGmField(&kXnGm[i]) ? kXnGm[i].s : kXnGm[i].n - 1; }   // the highest choice this game takes
static inline int xnGmBase(const XnGm *g, int i) { const int w = g->want[i], top = xnGmTop(g, i); return w > top ? top : w; }     // the choice without what Automatic lowers. -1: the game's own
static inline int xnGmShown(const XnGm *g, int i) { return g->want[i] >= 0 ? g->want[i] : g->now[i] >= 0 ? g->now[i] : kXnGm[i].x; }
// The choice is not what the running game uses, and only a start changes that.
static inline int xnGmAtStart(const XnGm *g, int i);
static inline bool xnGmWaits(const XnGm *g, int i) { return kXnGm[i].when != XN_GM_LIVE && g->want[i] >= 0 && g->now[i] >= 0 && xnGmAtStart(g, i) != g->now[i]; }
static inline int xnGmWaiting(const XnGm *g, XnGmWhen when) {
  int n = 0;
  for (int i = 0; i < XN_GM_N; i++) n += kXnGm[i].when == when && xnGmWaits(g, i);
  if (when == XN_GM_PAUSE) n += g->late;
  return n;
}
// Almost full quality lowers only lamp shadows.
static inline int xnGmNear(const XnGmOption *o) {
  return o->kind == XN_GM_I32 && o->at == 0x4b8 ? 0 : o->x;
}
static inline int xnGmOf(const XnGmOption *o, int p) {
  if (p == XN_GM_P_NEAR) return xnGmNear(o);
  if (p == XN_GM_P_AUTO30 && o->kind == XN_GM_AUTO) return 2;   // the same picture while there is room, another rule
  return p == XN_GM_P_AUTO || p == XN_GM_P_AUTO30 ? o->aut : p == XN_GM_P_X ? o->x : o->s;
}
static inline int xnGmHome(const XnGm *g) { return g->active == XN_GM_P_OWN ? g->from : g->active; }   // the profile the values began with, -1: none
static inline int xnGmProfile(const XnGm *g) {   // the profile the choices are, or XN_GM_P_OWN
  for (int p = 0; p < XN_GM_PROFILES; p++) {
    int i = 0;
    while (i < XN_GM_N && (xnGmApart(&kXnGm[i]) || xnGmShown(g, i) == xnGmOf(&kXnGm[i], p))) i++;
    if (i == XN_GM_N) return p;
  }
  return XN_GM_P_OWN;
}
static inline const char *xnGmOwnName(const XnGm *g) {
  static const char *const from[XN_GM_PROFILES] = {"Custom, from Automatic", "Custom, from Always full quality", "Custom, from Faster", "Custom, from Automatic: 30 FPS", "Custom, from Almost full quality"};
  return g->from >= 0 ? from[g->from] : "Custom";
}
static inline const char *xnGmNamed(const XnGm *g) {   // what the screen calls the choices: before the first one, the game runs as its start switches say
  return g->active == XN_GM_P_OWN ? xnGmOwnName(g) : g->active >= 0 ? xnGmProfileName(g->active) : xnGmProfile(g) < XN_GM_P_OWN ? xnGmProfileName(xnGmProfile(g)) : "As before";
}
static inline int xnGmNearestProfile(const XnGm *g) {   // the fewest rows apart; the first one of several
  int best = 0, least = XN_GM_N + 1;
  for (int p = 0; p < XN_GM_PROFILES; p++) {
    int n = 0;
    for (int i = 0; i < XN_GM_N; i++) n += !xnGmApart(&kXnGm[i]) && xnGmShown(g, i) != xnGmOf(&kXnGm[i], p);
    if (n < least) { least = n; best = p; }
  }
  return best;
}
static inline int xnGmFind(XnGmKind kind) { for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].kind == kind) return i; return -1; }
static inline int xnGmAutoFps(const XnGm *g) { const int a = xnGmFind(XN_GM_AUTO); return g->want[a] >= 0 ? (int)kXnGm[a].c[g->want[a]].v : 0; }   // the pictures a second it guards, 0: off
// Return the lowest setting Automatic may use at this frame rate, or -1 to keep the current choice.
static inline int xnGmHeavy(int i, int fps) { return fps == 30 && (kXnGm[i].at == 0x4f8 || kXnGm[i].at == 0x518 || kXnGm[i].at == 0x5dc || (kXnGm[i].sw && !strcmp(kXnGm[i].sw, "LOOK_DETAIL"))) ? 0 : kXnGm[i].heavy; }
// Even pictures rest while frame generation is on, which paces the pictures itself (gfxShowEven): the choice stays and counts again without it. `fg`: it is on now.
static inline bool xnGmRests(int i, bool fg) { return fg && XN_GM_PLANT != 5 && kXnGm[i].sw && !strcmp(kXnGm[i].sw, "SHOW_EVEN"); }
#define XN_GM_SMALL_CULL 0x55c, 4.0f   // a float of the game's settings without a row here, 1 in every profile: small things are left out from this many times the size
// Automatic may lower option i: it stands where the profile has it. Any other choice is the player's own and stays.
static inline bool xnGmFree(const XnGm *g, int i) { const int h = xnGmHeavy(i, xnGmAutoFps(g)); return h >= 0 && g->want[i] == xnGmOf(&kXnGm[i], xnGmHome(g) < 0 ? XN_GM_P_AUTO : xnGmHome(g)) && h < xnGmBase(g, i); }
static inline bool xnGmAutoOn(const XnGm *g) { return xnGmAutoFps(g) != 0; }
static inline bool xnGmAuto(const XnGm *g) {   // the row is on, and there is something to lower
  if (xnGmAutoOn(g)) for (int i = 0; i < XN_GM_N; i++) if (xnGmFree(g, i)) return true;
  return false;
}
static inline int xnGmTurn(int i) { int n = 0; for (int k = 0; k < i; k++) n += kXnGm[k].heavy >= 0; return n; }   // its place among those that can go down
// The choice in use. -1: the game's own.
static inline int xnGmUse(const XnGm *g, int i) { const int k = xnGmTurn(i); return k >= g->back && k < g->down && xnGmAutoOn(g) && xnGmFree(g, i) ? xnGmHeavy(i, xnGmAutoFps(g)) : xnGmBase(g, i); }
static inline bool xnGmSmall(const XnGm *g) { return xnGmAutoFps(g) == 30 && g->down > 0 && xnGmAuto(g); }   // XN_GM_SMALL_CULL is wanted now
static inline bool xnGmLevel(XnGm *g, int level) {   // true: the settings in use have changed
  if (g->level == level) return false;
  g->level = level;
  g->gen++;
  return true;
}
static inline bool xnGmMoving(const XnGm *g) { return g->level > 0 ? g->back || g->down < xnGmTurn(XN_GM_N) : g->down > 0; }   // not yet where the level wants them
// One setting further towards the level, those the player holds are passed over. True: the settings in use have changed.
static inline bool xnGmFollow(XnGm *g) {
  while (xnGmMoving(g)) {
    const int turn = g->level <= 0 ? g->back++ : g->back ? --g->back : g->down++;
    if (g->back == g->down) g->back = g->down = 0;   // all are up again
    for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].heavy >= 0 && xnGmTurn(i) == turn && xnGmFree(g, i) && xnGmAutoOn(g)) { g->gen++; return true; }
  }
  return false;
}
// The choice the game gets. "Ray tracing detail" takes hold only when the game makes its targets anew, at the start or with a pause, so nothing lowers it by itself
// while playing; "30 FPS" is lowered nearly always while driving: it has it low all the time. Only where the player left it to Automatic.
static inline int xnGmAtStart(const XnGm *g, int i) { return kXnGm[i].at == 0x4f8 && (XN_GM_PLANT == 1 ? xnGmAutoOn(g) : xnGmAutoFps(g) == 30 && (XN_GM_PLANT == 2 || xnGmFree(g, i))) && XN_GM_PLANT != 3 ? xnGmHeavy(i, 30) : xnGmUse(g, i); }
// For the FPS overlay: what Automatic is doing. `g`: the copy the window gets from XnMenuSource.view (m.gen says when it is new).
typedef enum { XN_GM_AUTO_OFF, XN_GM_AUTO_FULL, XN_GM_AUTO_GOING_DOWN, XN_GM_AUTO_LOWERED, XN_GM_AUTO_GOING_UP } XnGmAutoState;
static inline int xnGmLowered(const XnGm *g, int *which, int cap) {   // the settings lowered now, as places in kXnGm; returns how many, writes `cap` at most
  int n = 0;
  for (int i = 0; i < XN_GM_N; i++)
    if (xnGmUse(g, i) != xnGmBase(g, i)) { if (n < cap) which[n] = i; n++; }
  return n;
}
static inline XnGmAutoState xnGmAutoState(const XnGm *g) {
  if (!xnGmAuto(g)) return XN_GM_AUTO_OFF;
  return g->level > 0 ? (xnGmMoving(g) ? XN_GM_AUTO_GOING_DOWN : XN_GM_AUTO_LOWERED) : g->down ? XN_GM_AUTO_GOING_UP : XN_GM_AUTO_FULL;
}
static inline bool xnGmSet(XnGm *g, int i, int c) {
  if (i < 0 || i >= XN_GM_N || c < 0 || c >= kXnGm[i].n || g->want[i] == c) return false;
  if (kXnGm[i].kind == XN_GM_AUTO) {   // what goes down by itself needs a value to come back to
    if (kXnGm[i].c[c].v != 0) { for (int k = 0; k < XN_GM_N; k++) if (xnGmHeavy(k, (int)kXnGm[i].c[c].v) >= 0 && g->want[k] < 0) g->want[k] = (int8_t)xnGmShown(g, k); }
    else g->level = g->down = g->back = 0;
  }
  g->want[i] = (int8_t)c;
  g->edits++;
  g->gen++;
  return true;
}
// After a row has been changed: which profile is that now? Values that are exactly a profile's are that profile, not a custom set.
static inline void xnGmSettle(XnGm *g) {
  const int p = xnGmProfile(g);
  if (p != XN_GM_P_OWN) {
    if (g->active == XN_GM_P_OWN) g->have = false;
    g->active = (int8_t)p;
  } else if (g->active != XN_GM_P_OWN) {
    g->from = g->active >= 0 ? g->active : (int8_t)xnGmNearestProfile(g);
    g->active = XN_GM_P_OWN;
    g->have = true;
  }
}
static inline bool xnGmChoose(XnGm *g, int i, int c) {
  if (!xnGmSet(g, i, c)) return false;
  if (!xnGmApart(&kXnGm[i])) xnGmSettle(g);
  return true;
}
// A profile, or the custom set (XN_GM_P_OWN) when there is one. The custom set is put aside, not lost.
static inline void xnGmTake(XnGm *g, int p) {
  if (p < 0 || p > XN_GM_P_OWN || (p == XN_GM_P_OWN && (!g->have || g->active == p))) return;
  if (g->active == XN_GM_P_OWN) memcpy(g->own, g->want, sizeof g->own);
  for (int i = 0; i < XN_GM_N; i++)
    if (!xnGmApart(&kXnGm[i])) (void)xnGmSet(g, i, p == XN_GM_P_OWN ? g->own[i] >= 0 ? g->own[i] : xnGmOf(&kXnGm[i], g->from) : xnGmOf(&kXnGm[i], p));
  if (g->active != p) { g->edits++; g->gen++; }
  g->active = (int8_t)p;
}
// "Faster settings" was a row until version 23 and is the profile "Faster" now. A player who had it on keeps the picture and the speed they play with: what the
// game capped at its Series S values is now chosen at them; what turned settings down by itself goes on doing it. "Automatic" with it becomes exactly "Faster".
// The smaller picture (2) belongs to the launcher's quality preset (xlSmallerPicture).
static inline void xnGmFromFasterRow(XnGm *g) {
  if (g->active == XN_GM_P_OWN) {
    for (int i = 0; i < XN_GM_N; i++) if (xnGmField(&kXnGm[i]) && g->want[i] > kXnGm[i].s) (void)xnGmSet(g, i, kXnGm[i].s);
    g->active = XN_GM_P_S;
    g->have = false;
    xnGmSettle(g);
  } else if (g->active == XN_GM_P_AUTO30 || g->active == XN_GM_P_X) {
    const int a = xnGmFind(XN_GM_AUTO), was = g->want[a];
    xnGmTake(g, XN_GM_P_S);
    (void)xnGmChoose(g, a, was);
  } else xnGmTake(g, XN_GM_P_S);
  g->moved = true;
}
// The player changes a row. False: nothing was changed; g->ask says when that is because a custom set would be lost, and then the same press again does it.
static inline bool xnGmPress(XnGm *g, int i, int c) {
  if (c < 0 || c >= kXnGm[i].n || g->want[i] == c) return false;
  if (!xnGmApart(&kXnGm[i]) && g->have && g->active != XN_GM_P_OWN && g->ask != i + 1) { g->ask = i + 1; g->gen++; return false; }
  g->ask = 0;
  return xnGmChoose(g, i, c);
}
static inline void xnGmStep(XnGm *g, int d) {   // left and right on the selected line
  if (!g->sel) {
    const int n = XN_GM_PROFILES + g->have, p = g->active >= 0 ? g->active : xnGmProfile(g);
    int k = 0;
    while (k < XN_GM_PROFILES && xnGmPlace(k) != p) k++;
    xnGmTake(g, xnGmPlace(k >= n ? (d > 0 ? 0 : n - 1) : (k + d + n) % n));
    return;
  }
  const int top = xnGmTop(g, g->sel - 1), is = xnGmShown(g, g->sel - 1), c = (is > top ? top : is) + d;
  if (c >= 0 && c <= top) (void)xnGmPress(g, g->sel - 1, c);
}
static inline bool xnGmHas(const XnGm *g, int sel) { return !g->few || (sel > 0 && kXnGm[sel - 1].kind == XN_GM_FREE); }   // is line `sel` in this menu? 0: the profile
// Series S mode keeps its own graphics settings. What the file says about them is for Series X: it is forgotten here and, never changed, never written.
static inline void xnGmOnlyFree(XnGm *g) {
  g->few = true;
  for (int i = 0; i < XN_GM_N; i++) if (kXnGm[i].kind != XN_GM_FREE) g->want[i] = g->own[i] = -1;
  g->active = g->from = -1;
  g->have = false;
  while (!xnGmHas(g, g->sel)) g->sel++;
}
static inline void xnGmMove(XnGm *g, int d) {
  do g->sel = (g->sel + d + XN_GM_N + 1) % (XN_GM_N + 1); while (!xnGmHas(g, g->sel));
  g->ask = 0;
  g->gen++;
}
static inline void xnGmOpen(XnGm *g, bool open) {
  if (g->open == open) return;
  g->open = open;
  g->drain = !open;
  g->first = open;
  g->old = 0;
  g->ask = 0;
  g->repeat_at = 0;
  g->gen++;
}

// One look at the pad (keyboard and pad arrive as the same buttons). True: the game must not see the pad now.
// The menu opens with View and Menu held together, and closes with them, with B or with Menu.
typedef struct { uint32_t menu, view, a, b, x, up, down, left, right; } XnGmPad;   // the caller's button bits
// While the menu is closed, View or Menu pressed alone is held back for a moment: the second one of the pair may follow, and then the game must not have
// seen the first. A shorter press reaches the game when it is let go. `buttons`: what the pads say, and on return what the game may see.
static inline bool xnGmLook(XnGm *g, const XnGmPad *k, uint32_t *buttons, uint64_t now) {
  const uint64_t WAIT = 120000000ull, TAP = 80000000ull;
  const uint32_t both = k->menu | k->view;
  // A short press that is being handed on right now may come once more, noted for the game's read (xn_input_tap.h): the same press, it must not get longer.
  const uint32_t again = !g->open && now < g->tap_until ? g->tap & ~g->held : 0u;
  const uint32_t b = *buttons & ~again, down = b & ~g->held, nav = k->up | k->down | k->left | k->right;
  const bool pair = (b & both) == both && (g->held & both) != both;
  const uint32_t was = g->held & both;
  g->held = b;
  if (!g->open) {
    if (pair) { g->alone_at = g->tap_until = 0; xnGmOpen(g, true); return true; }
    if (g->drain) { g->drain = b != 0; return g->drain; }
    if ((b & both) && !was) g->alone_at = now;
    if (g->alone_at && !(b & both)) { g->tap = was; g->tap_until = now + TAP; g->alone_at = 0; }
    if (g->alone_at && now - g->alone_at < WAIT) *buttons &= ~both;
    else g->alone_at = 0;
    if (now < g->tap_until) *buttons |= g->tap;
    return false;
  }
  if (pair || down & (k->b | k->menu)) { xnGmOpen(g, false); return true; }
  if (g->first) { g->first = false; g->old = b; return true; }
  g->old &= b;
  const uint32_t held = b & nav & ~g->old;
  uint32_t go = down & nav;
  if (go) g->repeat_at = now + 400000000ull;
  else if (held && g->repeat_at && now >= g->repeat_at) { go = held; g->repeat_at = now + 110000000ull; }
  if (go & k->up) xnGmMove(g, -1);
  else if (go & k->down) xnGmMove(g, 1);
  else if (go & k->left) xnGmStep(g, -1);
  else if (go & k->right) xnGmStep(g, 1);
  if (down & k->x && g->sel) (void)xnGmPress(g, g->sel - 1, kXnGm[g->sel - 1].x);   // back to Series X
  return true;
}

// ---- the game's settings object
static inline float xnGmRead(const XnGmOption *o, const uint8_t *block) {
  int32_t i;
  float f;
  memcpy(&i, block + o->at, 4);
  memcpy(&f, block + o->at, 4);
  return o->kind == XN_GM_F32 ? f : o->kind == XN_GM_BOOL ? (float)block[o->at] : (float)i;
}
static inline int xnGmNearest(const XnGmOption *o, float v) {
  int best = 0;
  for (int c = 1; c < o->n; c++)
    if (fabsf(o->c[c].v - v) < fabsf(o->c[best].v - v)) best = c;
  return best;
}
static inline bool xnGmDeepWants(const XnGm *g, int i, const uint8_t *block, float *v) {   // true: the block has something else than the profile
  const XnGmDeep *d = &kXnGmDeep[i];
  const int home = xnGmHome(g);
  if (home < 0 || (g->fast && home != XN_GM_P_S)) return false;   // nobody chose; a game started with them keeps them
  *v = home == XN_GM_P_S ? d->s : d->x;
  float f;
  int32_t w;
  memcpy(&f, block + d->at, 4);
  memcpy(&w, block + d->at, 4);
  return (d->kind == XN_GM_F32 ? f : (float)w) != *v;
}
// Takes the choices into `block`. start: also the settings that need a start. Returns how many words changed.
static inline int xnGmApply(const XnGm *g, uint8_t *block, XnGmWhen upto) {
  int n = 0;
  for (int i = 0; i < XN_GM_N; i++) {
    const XnGmOption *o = &kXnGm[i];
    if (!xnGmField(o) || g->want[i] < 0 || o->when > upto) continue;
    const float v = o->c[xnGmAtStart(g, i)].v;
    if (xnGmRead(o, block) == v) continue;
    const int32_t w = (int32_t)v;
    if (o->kind == XN_GM_F32) memcpy(block + o->at, &v, 4);
    else if (o->kind == XN_GM_BOOL) block[o->at] = v != 0;
    else memcpy(block + o->at, &w, 4);
    n++;
  }
  for (int i = 0; i < XN_GM_DEEP; i++) {
    float v;
    if (kXnGmDeep[i].when > upto || !xnGmDeepWants(g, i, block, &v)) continue;
    const int32_t w = (int32_t)v;
    memcpy(block + kXnGmDeep[i].at, kXnGmDeep[i].kind == XN_GM_F32 ? (const void *)&v : (const void *)&w, 4);
    n++;
  }
  return n;
}
static inline void xnGmSeen(XnGm *g, int i, float v) {
  const int c = xnGmNearest(&kXnGm[i], v);
  if (g->now[i] == c) return;
  g->now[i] = (int8_t)c;
  g->gen++;
}
static inline void xnGmObserve(XnGm *g, const uint8_t *block) {
  for (int i = 0; i < XN_GM_N; i++)
    if (xnGmField(&kXnGm[i])) xnGmSeen(g, i, xnGmRead(&kXnGm[i], block));
  int late = 0;
  float v;
  for (int i = 0; i < XN_GM_DEEP; i++) late += kXnGmDeep[i].when == XN_GM_PAUSE && xnGmDeepWants(g, i, block, &v);
  if (late != g->late) { g->late = late; g->gen++; }
}
static inline float xnGmFactor(const XnGm *g, XnGmKind kind) {   // people and cars
  for (int i = 0; i < XN_GM_N; i++)
    if (kXnGm[i].kind == kind) return g->want[i] < 0 ? 1.0f : kXnGm[i].c[g->want[i]].v;
  return 1.0f;
}

// ---- the file
static inline size_t xnGmSave(const XnGm *g, char *out, size_t cap) {
  size_t at = 0;
  int n = snprintf(out, cap, "# graphics settings of the in-game menu (View + Menu on the pad, G on the keyboard). A setting that is not here stays the game's own.\n");
  if (n < 0 || (size_t)n >= cap) return 0;
  at = (size_t)n;
  for (int i = 0; i < XN_GM_N; i++) {
    if (g->want[i] < 0) continue;
    n = snprintf(out + at, cap - at, "%s = %s\n", kXnGm[i].key, kXnGm[i].c[g->want[i]].text);
    if (n < 0 || (size_t)n >= cap - at) return 0;
    at += (size_t)n;
  }
  if (g->active < 0) return at;
  // For versions up to 23: they start with the Series S settings when this is on, and so show the same picture as "Faster". The smaller picture stays on record.
  if (g->faster != 2) n = snprintf(out + at, cap - at, "faster_start = %s\n", xnGmHome(g) == XN_GM_P_S ? "On" : "Off");
  else n = 0;
  if (n < 0 || (size_t)n >= cap - at) return 0;
  at += (size_t)n;
  // Which profile that is, and the custom set. Versions up to 22 do not know these lines; they read the rows above.
  n = snprintf(out + at, cap - at, "chosen = %s\ncustom_from = %s\n", xnGmProfileName(g->active), g->have ? xnGmProfileName(g->from) : "None");
  if (n < 0 || (size_t)n >= cap - at) return 0;
  at += (size_t)n;
  for (int i = 0; g->have && i < XN_GM_N; i++) {
    const int c = g->active == XN_GM_P_OWN ? g->want[i] : g->own[i];
    if (c < 0 || xnGmApart(&kXnGm[i])) continue;
    n = snprintf(out + at, cap - at, "custom_%s = %s\n", kXnGm[i].key, kXnGm[i].c[c].text);
    if (n < 0 || (size_t)n >= cap - at) return 0;
    at += (size_t)n;
  }
  return at;
}
// "profile = Automatic" takes a whole profile; lines after it change single settings. "chosen" says which profile is in use: then its values count, not the rows,
// so that a profile that has changed since is taken as it is now. A file without it (versions up to 21, or written by hand): the rows count, and what is no
// profile becomes the custom set. Returns the number of lines that were not understood.
static inline int xnGmLoad(XnGm *g, const char *text) {
  int bad = 0, chosen = -1, from = -1;
  while (*text) {
    char line[160], *e, *v;
    const size_t n = strcspn(text, "\n");
    snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line ? n : sizeof line - 1), text);
    text += n + (text[n] == '\n');
    for (e = line + strlen(line); e > line && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\t');) *--e = 0;
    char *key = line + strspn(line, " \t");
    if (!*key || *key == '#') continue;
    if (!(v = strchr(key, '='))) { bad++; continue; }
    for (e = v; e > key && (e[-1] == ' ' || e[-1] == '\t'); e--) {}
    *e = 0;
    v++;
    v += strspn(v, " \t");
    bool ok = false;
    if (!strcmp(key, "profile")) {
      for (int p = 0; p < XN_GM_PROFILES && !ok; p++)
        if (!strcmp(v, xnGmProfileName(p)) || (p == XN_GM_P_S && !strcmp(v, "Series S look"))) { for (int i = 0; i < XN_GM_N; i++) if (!xnGmApart(&kXnGm[i])) (void)xnGmSet(g, i, xnGmOf(&kXnGm[i], p)); ok = true; }
    } else if (!strcmp(key, "faster_start")) {
      g->faster = !strcmp(v, "On") ? 1 : !strcmp(v, "On, smaller picture") ? 2 : 0;
      ok = g->faster || !strcmp(v, "Off");
    } else if (!strcmp(key, "chosen") || !strcmp(key, "custom_from")) {
      int *to = !strcmp(key, "chosen") ? &chosen : &from;
      ok = !strcmp(v, "None");
      if (ok) *to = -1;
      for (int p = 0; p <= XN_GM_P_OWN && !ok; p++) if (!strcmp(v, xnGmProfileName(p))) { *to = p; ok = true; }
    } else if (!strncmp(key, "custom_", 7)) {
      for (int i = 0; i < XN_GM_N && !ok; i++)
        if (!strcmp(key + 7, kXnGm[i].key)) for (int c = 0; c < kXnGm[i].n && !ok; c++) if (!strcmp(v, kXnGm[i].c[c].text)) { g->own[i] = (int8_t)c; ok = true; }
    } else {
      for (int i = 0; i < XN_GM_N && !ok; i++) {
        if (strcmp(key, kXnGm[i].key)) continue;
        for (int c = 0; c < kXnGm[i].n && !ok; c++)
          if (!strcmp(v, kXnGm[i].c[c].text)) { (void)xnGmSet(g, i, c); ok = true; }
      }
    }
    bad += !ok;
  }
  bool any = false;
  for (int i = 0; i < XN_GM_N; i++) any |= !xnGmApart(&kXnGm[i]) && g->want[i] >= 0;
  if (from >= 0 && from < XN_GM_PROFILES && chosen >= 0) { g->have = true; g->from = (int8_t)from; }
  if (chosen >= 0 && chosen < XN_GM_PROFILES) xnGmTake(g, chosen);
  else if (chosen == XN_GM_P_OWN && g->have) { g->active = -1; xnGmTake(g, XN_GM_P_OWN); }
  else if (any) {
    const int a = xnGmFind(XN_GM_AUTO), was = g->want[a];
    g->want[a] = kXnGm[a].s;   // the profile "Series S look" of versions up to 21 is "Faster" now, which also lowers by itself
    if (was != 1 || xnGmProfile(g) != XN_GM_P_S) g->want[a] = (int8_t)was;
    xnGmSettle(g);
  }
  if (chosen < 0 && g->faster) xnGmFromFasterRow(g);
  return bad;
}
#endif
