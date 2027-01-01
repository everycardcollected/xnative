#include "xn_scene.h"
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

// A stand-in for the game: it remembers what it was told.
typedef struct {
  uint32_t frame, fail, calls, thread;
  double now;
  bool stolen;               // the game draws its own camera until ours is made again
  uint32_t made;
  bool faded, collide, visible, frozen, rendering, active, focus;
  uint32_t cam, clock[3], weather;
  float cam_pos[3], cam_rot[3], ped[3], vel[3], scale;
  char log[200];
  const float *shot;         // the camera the frame before was drawn with, if not where it stands now
  uint32_t hits;
  uint64_t in[7];
  float heading, car[3];     // entity 21/22 is a vehicle
  bool car_frozen, car_open;
} World;
static bool native(void *u, uint32_t rva, const uint64_t *a, int n, uint64_t o[4]) {
  World *w = u;
  w->calls++;
  if (rva == w->fail) return false;
  switch (rva) {
    case XN_NAT_FRAME_COUNT: CHECK(n == 0); o[0] = w->frame; break;
    case XN_NAT_THREAD_ID: CHECK(n == 0); o[0] = w->thread; break;
    case XN_NAT_FADED_IN: CHECK(n == 0); o[0] = w->faded | 0xabcd00; break;
    case XN_NAT_PLAYER_PED_ID: CHECK(n == 0); o[0] = 7; o[1] = 9; break;
    case XN_NAT_GET_ENTITY_COORDS: CHECK(n == 3 && a[0] == 7 && a[1] == 9); xnCellV(o, w->ped[0], w->ped[1], w->ped[2]); break;
    case XN_NAT_SET_HEADING: CHECK(n == 3 && (a[0] == 7 || a[0] == 21)); memcpy(&w->heading, a + 2, 4); break;
    case XN_NAT_SET_COORDS_NO_OFFSET: if (a[0] == 21) { CHECK(n == 8 && a[1] == 22 && w->car_frozen && w->car_open); xnFromCells(a + 2, w->car); break; } CHECK(n == 8 && a[0] == 7 && w->frozen && !w->collide); xnFromCells(a + 2, w->ped); break;
    case XN_NAT_SET_ENTITY_COLLISION: if (a[0] == 21) { w->car_open = !a[2]; break; } CHECK(n == 5 && a[1] == 9); w->collide = a[2]; break;
    case XN_NAT_SET_ENTITY_VISIBLE: CHECK(n == 3); w->visible = a[2]; break;
    case XN_NAT_FREEZE_ENTITY: if (a[0] == 21) { w->car_frozen = a[2]; break; } CHECK(n == 3); w->frozen = a[2]; break;
    case XN_NAT_CREATE_CAM: CHECK(n == 8 && !w->cam && a[0] == XN_SCENE_CAMERA_HASH && a[7] == 2); w->cam = 42; o[0] = 42; w->stolen = false; w->made++; break;
    case XN_NAT_CAM_ACTIVE: CHECK(n == 2 && a[0] == 42); w->active = a[1]; break;
    case XN_NAT_RENDER_CAMS: CHECK(n == 6); w->rendering = a[0]; break;
    case XN_NAT_DESTROY_CAM: CHECK(n == 2 && a[0] == 42 && (w->stolen || (!w->active && !w->rendering))); w->cam = 0; break;
    case XN_NAT_CAM_COORD: CHECK(n == 4 && a[0] == 42); xnFromCells(a + 1, w->cam_pos); break;
    case XN_NAT_CAM_ROT: CHECK(n == 5 && a[3] == 2); xnFromCells(a + 1, w->cam_rot); break;
    case XN_NAT_RENDERED_COORD: { CHECK(n == 0); const float *c = w->shot ? w->shot : w->cam_pos; xnCellV(o, c[0] + (w->stolen ? 5 : 0), c[1], c[2]); break; }
    case XN_NAT_SET_FOCUS: CHECK(n == 4); w->focus = true; xnFromCells(a + 2, w->vel); break;
    case XN_NAT_CLEAR_FOCUS: CHECK(n == 0); w->focus = false; break;
    case XN_NAT_CLOCK: CHECK(n == 4); for (int i = 0; i < 3; i++) w->clock[i] = (uint32_t)a[i]; break;
    case XN_NAT_WEATHER: CHECK(n == 7 && a[1] == 1 && a[2] == 1 && a[3] == 1 && a[4] == 0 && a[5] == 1 && a[6] == 0); w->weather = (uint32_t)a[0]; break;
    case XN_NAT_TIMESCALE: CHECK(n == 1); memcpy(&w->scale, a, 4); break;
    case 0x5000: CHECK(n == 7); w->hits++; memcpy(w->in, a, 56); o[0] = 77; break;
    default: CHECK(!"unknown native");
  }
  return true;
}
static void on_log(void *u, const char *l) { snprintf(((World *)u)->log, 200, "%s", l); }
static void tick(XnScene *s, World *w, float dt) { w->frame++; w->now += dt; xnSceneTick(s, w->now, native, on_log, w); }
// Script 5 runs every frame, 3 for a while, 8 every other frame.
static void elect(XnScene *s, World *w) {
  for (int i = 0; i <= XN_SCENE_WATCH; i++) {
    w->frame++;
    static const uint32_t ids[] = {3, 8, 5};
    for (int k = 0; k < 3; k++) {
      if ((k == 0 && i > 20) || (k == 1 && i % 2)) continue;
      w->thread = ids[k];
      xnSceneTick(s, w->now, native, on_log, w);
    }
  }
  CHECK(s->owner == 5);
  w->thread = 5;
}
static bool near(float a, float b) { return fabsf(a - b) < 1e-3f; }
static bool released(const World *w) { return !w->cam && !w->rendering && !w->focus && w->collide && w->visible && !w->frozen; }

int main(void) {
  static XnScene s;
  World w = {.collide = true, .visible = true, .scale = 1};
  CHECK(xnJoaat("DEFAULT_SCRIPTED_CAMERA") == XN_SCENE_CAMERA_HASH && xnJoaat("a") == 0xca2e9442u);
  tick(&s, &w, 0.03f);
  CHECK(w.calls == 0);                                         // off costs nothing

  CHECK(xnSceneCommand(&s, "clock 15 30 0") && xnSceneBusy(&s) && !xnSceneCommand(&s, "off"));
  elect(&s, &w);
  CHECK(xnSceneBusy(&s) && w.clock[0] == 0);                   // waits for the fade-in
  w.thread = 8;
  w.faded = true;
  tick(&s, &w, 0.03f);
  CHECK(w.clock[0] == 0);                                      // not the owner
  w.thread = 5;
  tick(&s, &w, 0.03f);
  CHECK(!xnSceneBusy(&s) && w.clock[0] == 15 && w.clock[1] == 30);
  CHECK(xnSceneCommand(&s, "weather CLEAR")); tick(&s, &w, 0.03f);
  CHECK(w.weather == xnJoaat("clear"));
  CHECK(xnSceneCommand(&s, "timescale 0")); tick(&s, &w, 0.03f);
  CHECK(w.scale == 0);
  CHECK(xnSceneCommand(&s, "where")); tick(&s, &w, 0.03f);
  CHECK(!strncmp(w.log, "where player=", 13));

  static const char *const bad[] = {"play", "point 0 1 2 3 4", "point 0 1 2 3 4 5 6", "point 0 0 0 0 90 0", "point 0 nan 0 0 0 0", "go 1 2 3",
                                    "clock 24 0 0", "clock 1 60 0", "timescale 2", "weather", "weather a b", "off now", "", "fly"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
    if (xnSceneCommand(&s, bad[i])) { fprintf(stderr, "accepted: %s\n", bad[i]); return 1; }
  CHECK(!xnSceneBusy(&s) && s.n == 0);

  // 20 m north in 2 s while turning from 350 to 10 degrees, the short way.
  CHECK(xnSceneCommand(&s, "point 0 100 200 5 0 350") && xnSceneCommand(&s, "point 2 100 220 5 -10 10"));
  CHECK(!xnSceneCommand(&s, "point 2 0 0 0 0 0"));             // time must grow
  XnPose m = xnScenePose(s.pt, 2, 1);
  CHECK(near(m.y, 210) && near(m.pitch, -5) && near(m.yaw, 360) && near(xnScenePose(s.pt, 2, 9).y, 220));
  CHECK(xnSceneCommand(&s, "play"));
  tick(&s, &w, 0.5f);
  CHECK(w.cam && w.rendering && w.frozen && !w.visible && near(w.cam_pos[1], 200) && w.vel[1] == 0);
  const uint32_t calls = w.calls;
  xnSceneTick(&s, w.now + 0.5, native, on_log, &w);               // the same game frame again
  CHECK(w.calls == calls + 1 && near(w.cam_pos[1], 200));     // and nothing is looked up twice
  tick(&s, &w, 0.5f);
  w.thread = 8;                                                // a frame without the owner still moves the camera
  tick(&s, &w, 0.5f);
  w.thread = 5;
  CHECK(xnSceneBusy(&s) && near(w.cam_pos[1], 210) && near(w.vel[1], 10));
  CHECK(w.ped[1] < 207.1f && w.ped[1] > 206.9f);               // 3 m behind
  tick(&s, &w, 0.5f); tick(&s, &w, 0.5f);
  CHECK(!xnSceneBusy(&s) && !s.failed && near(w.cam_pos[1], 220) && !strncmp(w.log, "played 5 frames", 15));
  w.cam_pos[1] = 0;
  tick(&s, &w, 0.5f);
  CHECK(near(w.cam_pos[1], 220));                              // holds the last pose
  CHECK(xnSceneCommand(&s, "go 1 2 3 0 90"));                  // the same camera moves on
  tick(&s, &w, 0.03f); tick(&s, &w, 0.03f);
  CHECK(!xnSceneBusy(&s) && near(w.cam_pos[0], 1) && near(w.ped[0], 4) && w.vel[0] == 0);
  CHECK(xnSceneCommand(&s, "off")); tick(&s, &w, 0.03f);
  CHECK(released(&w) && !xnSceneBusy(&s));

  // The game draws its own camera while ours only holds: ours is made again, and the lap after it is a good one.
  CHECK(xnSceneCommand(&s, "go 1 2 3 0 0")); tick(&s, &w, 0.03f); tick(&s, &w, 0.03f);
  uint32_t made = w.made;
  for (int i = 0; i < 10; i++) tick(&s, &w, 0.03f);
  CHECK(w.made == made);                                       // never while ours is drawn
  w.stolen = true;
  for (int i = 0; i < XN_SCENE_TAKEOVER; i++) tick(&s, &w, 0.03f);
  CHECK(w.made == made);                                       // a few frames are allowed
  tick(&s, &w, 0.03f);
  CHECK(w.made == made + 1 && !w.stolen && w.active && w.rendering && near(w.cam_pos[0], 1) && strstr(w.log, "made again (1)"));
  CHECK(xnSceneCommand(&s, "clear") && xnSceneCommand(&s, "point 0 1 2 3 0 0") && xnSceneCommand(&s, "point 1 1 12 3 0 0") && xnSceneCommand(&s, "play"));
  while (xnSceneBusy(&s)) tick(&s, &w, 0.05f);
  CHECK(strstr(w.log, "at most 0.0 m") && w.made == made + 1);
  // In a lap: made again, the ride goes on, and its last line still tells.
  CHECK(xnSceneCommand(&s, "play"));
  for (int i = 0; i < 8; i++) tick(&s, &w, 0.05f);
  w.stolen = true;
  while (xnSceneBusy(&s)) tick(&s, &w, 0.05f);
  CHECK(!s.failed && !w.stolen && w.made == made + 2 && near(w.cam_pos[1], 12) && strstr(w.log, "at most 5.0 m"));
  // Game frames in which no script called are counted, and the log says so.
  CHECK(xnSceneCommand(&s, "play"));
  for (int i = 0; i < 4; i++) tick(&s, &w, 0.05f);
  w.frame += 2;
  while (xnSceneBusy(&s)) tick(&s, &w, 0.05f);
  CHECK(!s.failed && s.missed == 2 && s.missed_most == 2 && strstr(w.log, "stood still in 2 game frames"));
  CHECK(xnSceneCommand(&s, "play"));
  while (xnSceneBusy(&s)) tick(&s, &w, 0.05f);
  CHECK(s.missed == 0 && !strncmp(w.log, "played", 6));
  // Moved before the scripts as well: every game frame has a new pose, also those without a script, and none is a double step.
  for (int with = 0; with < 2; with++) {
    CHECK(xnSceneCommand(&s, "play") && !xnSceneStep(&s, w.now, false, native, &w));   // not flying yet
    tick(&s, &w, 0.05f); tick(&s, &w, 0.05f);
    const uint32_t kept = w.made;
    float at = w.cam_pos[1], least = 9, most = 0, shot[3];
    w.shot = shot;
    for (int i = 0; i < 12; i++) {
      memcpy(shot, w.cam_pos, sizeof shot);
      w.frame++; w.now += 0.05;
      if (with) CHECK(xnSceneStep(&s, w.now, false, native, &w));
      if (i % 3 != 1) xnSceneTick(&s, w.now, native, on_log, &w);   // no script in every third
      const float step = w.cam_pos[1] - at;
      at = w.cam_pos[1];
      least = fminf(least, step); most = fmaxf(most, step);
    }
    if (with) CHECK(near(least, .5f) && near(most, .5f) && s.bridged == 4);
    else CHECK(near(least, 0) && near(most, 1) && s.bridged == 0);
    while (xnSceneBusy(&s)) {
      memcpy(shot, w.cam_pos, sizeof shot);
      w.frame++; w.now += 0.05;
      if (with) xnSceneStep(&s, w.now, false, native, &w);
      xnSceneTick(&s, w.now, native, on_log, &w);
    }
    w.shot = NULL;
    CHECK(!s.failed && w.made == kept && near(s.off_m, 0) && s.missed == 4 && strstr(w.log, with ? "in 4 and stood still in 0" : "stood still in 4 game frames"));
  }
  CHECK(xnSceneCommand(&s, "off")); tick(&s, &w, 0.03f);
  CHECK(released(&w));

  // Whatever fails, the camera and the player are given back.
  static const uint32_t f[] = {XN_NAT_CREATE_CAM, XN_NAT_CAM_ACTIVE, XN_NAT_SET_ENTITY_COLLISION, XN_NAT_CAM_COORD, XN_NAT_SET_FOCUS};
  for (size_t i = 0; i < sizeof f / sizeof *f; i++) {
    CHECK(xnSceneCommand(&s, "go 1 2 3 0 0"));
    w.fail = f[i];
    tick(&s, &w, 0.03f);
    CHECK(!xnSceneBusy(&s) && s.failed && !strncmp(w.log, "FAILED", 6) && !s.bound);
    w.fail = 0;
    if (f[i] == XN_NAT_CAM_ACTIVE) w.active = false;
    CHECK(released(&w));
  }

  // The owner ends. Idle: another takes over. With the camera out: everything is given back and the job fails.
  CHECK(xnSceneCommand(&s, "go 1 2 3 0 0")); tick(&s, &w, 0.03f); tick(&s, &w, 0.03f);
  CHECK(s.bound && !xnSceneBusy(&s));
  w.thread = 6;
  for (int i = 0; i < XN_SCENE_SILENT + 2; i++) tick(&s, &w, 0.03f);
  CHECK(!s.bound && s.failed && released(&w) && strstr(w.log, "ended"));
  CHECK(xnSceneCommand(&s, "clock 1 2 3"));
  for (int i = 0; i < XN_SCENE_WATCH + 2; i++) tick(&s, &w, 0.03f);
  CHECK(s.owner == 6 && w.clock[2] == 3 && !s.failed);
  // Script functions by address: once, and every Nth frame, whichever script runs, without a camera.
  World q = {.collide = true, .visible = true, .faded = true, .ped = {10, 20, 30}};
  static XnScene z;
  float at[3];
  CHECK(xnSceneCommand(&z, "native 5000 ped near:1,2,3 i:-3 f:1.5 h:CLEAR")); 
  elect(&z, &q); tick(&z, &q, 0.03f);
  xnFromCells(q.in + 2, at);
  CHECK(q.hits == 1 && q.in[0] == 7 && q.in[1] == 9 && near(at[0], 11) && near(at[1], 22) && near(at[2], 33) && q.in[4] == 0xfffffffdu &&
        q.in[5] == xnCellF(1.5f) && q.in[6] == xnJoaat("clear") && strstr(q.log, "native 5000 -> 4d"));
  CHECK(xnSceneCommand(&z, "every 3 5000 ped ring:12,1 v:1,2,3 i:1") && !xnSceneBusy(&z));
  q.hits = 0;
  for (int i = 0; i < 30; i++) { q.thread = i % 2 ? 6 : 5; tick(&z, &q, 0.03f); }
  xnFromCells(q.in + 2, at);
  CHECK(q.hits == 10 && near(hypotf(at[0] - 10, at[1] - 20), 12) && near(at[2], 31) && !q.cam && z.rep_bad == 0);
  CHECK(xnSceneCommand(&z, "stop"));
  const uint32_t before = q.calls;
  tick(&z, &q, 0.03f);
  CHECK(q.hits == 10 && q.calls == before);
  // By seconds: a game with half the pictures gets as many calls, the first after one interval, and after a long picture one more at once, not all it missed.
  for (int fps = 15; fps <= 60; fps *= 2) {
    CHECK(xnSceneCommand(&z, "each 0.5 5000 ped ring:12,1 v:1,2,3 i:1") && !xnSceneBusy(&z));
    q.hits = 0;
    for (int i = 0; i < fps * 10 + 2; i++) { tick(&z, &q, 1.0f / fps); if (i == fps / 2 - 2) CHECK(q.hits == 0); }
    CHECK(q.hits >= 19 && q.hits <= 20 && z.rep_bad == 0);
    q.hits = 0;
    tick(&z, &q, 5); CHECK(q.hits == 1);
    tick(&z, &q, 0.03f); CHECK(q.hits == 2);
    tick(&z, &q, 0.03f); CHECK(q.hits == 2);
    CHECK(xnSceneCommand(&z, "stop"));
    tick(&z, &q, 5);
    CHECK(q.hits == 2);
  }
  q.hits = 10;
  // An entity one function gave goes into later calls; an empty slot makes the line fail instead of passing no entity on.
  q.thread = z.owner;
  CHECK(xnSceneCommand(&z, "native 5000 kept:3 i:4"));
  tick(&z, &q, 0.03f);
  CHECK(q.hits == 10 && z.failed && !xnSceneBusy(&z));
  z.gave[0] = 21; z.gave[1] = 22;
  CHECK(xnSceneCommand(&z, "keep 3"));
  z.gave[0] = z.gave[1] = 0;
  CHECK(xnSceneCommand(&z, "keep 3") && z.kept[3][0] == 21);
  CHECK(xnSceneCommand(&z, "native 5000 i:5 kept:3 i:4 i:0 i:0 i:0"));
  tick(&z, &q, 0.03f);
  CHECK(q.hits == 11 && !z.failed && q.in[0] == 5 && q.in[1] == 21 && q.in[2] == 22 && q.in[3] == 4 && z.gave[0] == 0x4d);
  static const char *const no[] = {"keep 8", "keep", "keep 1 2", "native 5000 kept:8", "native", "native 5000 x", "native 10 ped", "native 5000 i:1x", "native 5000 pedi:1", "every 0 5000", "every 2", "each 0 5000", "each 0.01 5000", "each nan 5000", "each 0.5", "each 4000 5000", "each", "native 5000 f:nan",
                                   "native 5000 ped ped ped ped ped ped ped ped i:1"};
  for (size_t i = 0; i < sizeof no / sizeof *no; i++)
    if (xnSceneCommand(&z, no[i])) { fprintf(stderr, "accepted: %s\n", no[i]); return 1; }
  // "carry": the player in front of the camera, in view and turned with it; then a vehicle in the player's place; then as always.
  for (int part = 0; part < 3; part++) {
    static XnScene c;
    World g = {.collide = true, .visible = true, .scale = 1, .faded = true, .heading = -1};
    c = (XnScene){0};
    CHECK(!xnSceneCommand(&c, "carry") && !xnSceneCommand(&c, "carry -1 0") && !xnSceneCommand(&c, "carry 6") && !xnSceneCommand(&c, "carry 6 2 3") && !xnSceneCommand(&c, "carry 6 2 9") && !xnSceneCommand(&c, "carry 6 2x"));
    c.kept[3][0] = 21; c.kept[3][1] = 22;
    CHECK(xnSceneCommand(&c, "carry 6 -2 3") && c.ride[0] == 21);
    CHECK(xnSceneCommand(&c, part == 0 ? "carry 6 -2" : part == 1 ? "carry 6 -2 3" : "carry 0 0"));
    CHECK(xnSceneCommand(&c, "point 0 100 200 30 -20 90") && xnSceneCommand(&c, "point 1 100 200 30 -20 90") && xnSceneCommand(&c, "play"));
    elect(&c, &g);
    for (int i = 0; i < 4; i++) tick(&c, &g, 0.03f);
    CHECK(c.bound && !c.failed && !xnSceneCommand(&c, "carry 0 0"));
    const float *at = part == 1 ? g.car : g.ped;
    if (part < 2) CHECK(near(at[0], 94) && near(at[1], 200) && near(at[2], 28) && near(g.heading, 90) && g.visible);
    else CHECK(near(at[0], 100 + 3 * cosf(20 * (float)M_PI / 180)) && near(at[2], 30 + 3 * sinf(20 * (float)M_PI / 180)) && g.heading == -1 && !g.visible);
    CHECK(part == 1 ? g.car_frozen && g.car_open && g.collide && !g.frozen : g.frozen && !g.car_frozen);
    // Before the scripts: what is carried goes with the camera, or the ride is left alone.
    g.now += 0.03;
    if (part < 2) CHECK(!xnSceneStep(&c, g.now, false, native, &g));
    g.ped[0] = g.car[0] = 0;
    CHECK(xnSceneStep(&c, g.now, true, native, &g) && (part == 2 ? g.ped[0] == 0 && g.car[0] == 0 : near(at[0], 94)));
    for (int i = 0; i < 60; i++) tick(&c, &g, 0.03f);
    CHECK(!xnSceneBusy(&c) && xnSceneCommand(&c, "off"));
    tick(&c, &g, 0.03f);
    CHECK(released(&g) && !g.car_frozen && !g.car_open);
  }
  puts("test_xn_scene: ok");
  return 0;
}
