// Scenes: a scripted camera that carries the player, for a stress route that is the same in every run. Pure C; the game is reached only through
// XnSceneCall, so tests/unit/test_xn_scene.c runs it against a stand-in.
// Adapted from two GPL projects: the script-camera sequence and the native argument layouts from larp-more-better (GPL-3.0-or-later,
// apps/larp/src/bench_route.rs, spawn_spot.rs), carrying the player 3 m behind the camera from Legend (crates/larp-hle/src/benchflight/
// player_flight.rs), names and addresses from ragetools/openrage (MIT). Changed for xnative in December 2026: written anew in C, with commands of its
// own, camera steps on the game's clock and calls of any script function. NOTICE has the addresses of the projects.
// Commands ("scene ..." lines of the control file, xn_control.h):
// clock H M S: set the time of day.  weather NAME: set the weather.  timescale S: 0..1, 0 holds the world still
// point T X Y Z PITCH YAW: add a camera pose at T seconds.  play: fly the points, then hold the last pose.  clear: drop the points
// go X Y Z PITCH YAW: hold the camera at one pose.  off: give the camera and the player back
// where: log the player's position and the game camera's
// native RVA ARG...: call one script function once and log its result cells
// every N RVA ARG...: call it in every Nth frame until "stop" (stress scenes; up to XN_SCENE_REPEATS of them).  stop: drop all "every" and "each" lines
// each S RVA ARG...: the same every S seconds (0.05 to 3600), the first time after S: as many calls in a faster game as in a slower one
// carry AHEAD UP [K]: from now on the player rides AHEAD metres in front of the camera (level with the ground, along its yaw) and UP above it, in
// view and turned with it, as when somebody plays; with K the entity kept under K (a vehicle the player sits in) is carried in the player's place.
// "carry 0 0" goes back to 3 m behind the camera, unseen
// keep K: remember the entity the last "native" gave (its first 2 cells) under K, 0 to 7; if it gave none, what is there stays
// ARG: ped (the player, 2 cells), i:-3, f:1.5, h:NAME (its hash), v:X,Y,Z (2 cells), near:X,Y,Z (2 cells, from the player), ring:R,Z (2 cells: R
// metres from the player, another direction in every call), kept:K (2 cells: the entity kept under K when the line is read; none there: the line
// fails)
// Nothing here checks what the function wants.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// A native handler at title RVA `rva`: n argument cells in, up to 4 cells out. Script thread only.
typedef bool (*XnSceneCall)(void *user, uint32_t rva, const uint64_t *args, int n, uint64_t out[4]);
typedef void (*XnSceneLog)(void *user, const char *line);

enum {
  XN_NAT_PLAYER_PED_ID = 0x4504480, XN_NAT_GET_ENTITY_COORDS = 0x3c09d00, XN_NAT_SET_COORDS_NO_OFFSET = 0x3c136d0,
  XN_NAT_SET_ENTITY_COLLISION = 0x3c134d0, XN_NAT_SET_ENTITY_VISIBLE = 0x3c14f80, XN_NAT_FREEZE_ENTITY = 0x3c08a00,
  XN_NAT_CREATE_CAM = 0x3ccfee0, XN_NAT_CAM_ACTIVE = 0x3cd64a0, XN_NAT_CAM_COORD = 0x3cd6540, XN_NAT_CAM_ROT = 0x3cd67e0,
  XN_NAT_RENDER_CAMS = 0x3cd5ee0, XN_NAT_DESTROY_CAM = 0x3cd00e0, XN_NAT_RENDERED_COORD = 0x3cd2f10,
  XN_NAT_SET_FOCUS = 0x446a220, XN_NAT_CLEAR_FOCUS = 0x445c750, XN_NAT_CLOCK = 0x3cd69a0, XN_NAT_WEATHER = 0x3e920d0,
  XN_NAT_TIMESCALE = 0x3e91720, XN_NAT_SET_HEADING = 0x3c13b80, XN_NAT_FADED_IN = 0x3cd48c0, XN_NAT_FRAME_COUNT = 0x3e85700, XN_NAT_THREAD_ID = 0x4468ff0,
};
#define XN_SCENE_CAMERA_HASH 0x019286a9u   // "DEFAULT_SCRIPTED_CAMERA"
enum { XN_SCENE_POINTS = 256, XN_SCENE_THREADS = 64, XN_SCENE_WATCH = 60, XN_SCENE_SILENT = 90,   // these two in frames
       XN_SCENE_TAKEOVER = 3, XN_SCENE_RETAKES = 20 };

typedef struct { float t, x, y, z, pitch, yaw; } XnPose;   // seconds, metres, degrees
typedef enum { XN_SC_IDLE, XN_SC_CLOCK, XN_SC_WEATHER, XN_SC_TIMESCALE, XN_SC_PLAY, XN_SC_OFF, XN_SC_WHERE, XN_SC_NATIVE } XnSceneKind;

enum { XN_SCENE_REPEATS = 24, XN_SCENE_CELLS = 16 };
typedef enum { XN_ARG_CELL, XN_ARG_PED, XN_ARG_VEC, XN_ARG_NEAR, XN_ARG_RING, XN_ARG_KEPT } XnArgKind;
typedef struct {
  uint32_t rva, every, count, cells, n;   // every: 0 for "each", which goes by seconds
  double each, due;          // due: 0 until the first tick has seen it
  struct { XnArgKind kind; uint64_t cell, cell2; float v[3]; } arg[XN_SCENE_CELLS];
} XnNative;

typedef struct {
  XnPose pt[XN_SCENE_POINTS];
  uint32_t n;
  XnSceneKind job;           // work for the script thread; IDLE when done
  uint32_t a[3];
  float scale;
  XnNative once, rep[XN_SCENE_REPEATS];
  uint32_t nrep, rep_frame, rep_n, rep_bad;
  uint64_t gave[2], kept[8][2];   // the last native's first two cells; "keep"
  float ahead, up;           // "carry"; 0 ahead: behind the camera, unseen
  uint64_t ride[2];          // the vehicle carried in the player's place; 0: the player
  bool ride_held;            // its collision is off and it is frozen
  bool failed;               // the last job could not be done
  // The flight; script thread only.
  bool flying, bound;
  uint32_t cam, last_frame;
  uint64_t ped[2];
  // The game deletes a script's cameras when that script ends, so one long-lived script does all the work: the one seen
  // in the most frames of the first 60. If it goes silent before the flight another is chosen; during one, the flight fails.
  struct { uint32_t id, frames, frame; } seen[XN_SCENE_THREADS];
  uint32_t nseen, owner, owner_frame, watch_from;
  double clock;              // the time of the last tick that did something
  float t, off_m;            // off_m: the furthest the drawn camera was from the one before's target
  uint32_t ticks;
  uint32_t missed, missed_most;   // game frames of this flight in which the camera stood still because no script called us, and the most in a row
  uint32_t lost, retakes;    // frames in a row another camera was drawn, and how often ours was made again since the last play
  // Some game frames run no script at all. xnSceneStep moves the camera in every frame before the scripts, and the scripts' own tick then
  // gives it the same pose again.
  uint32_t bridged;          // game frames of this flight without a script, in which only xnSceneStep moved the camera
  bool stepped;              // xnSceneStep moved it and no tick has come since
  XnPose now, step, drawn;   // the last tick's pose, the last step's, and the one the camera of the frame before should have been drawn with
} XnScene;

static inline uint32_t xnJoaat(const char *s) {
  uint32_t h = 0;
  for (; *s; s++) { h += (uint8_t)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s); h += h << 10; h ^= h >> 6; }
  h += h << 3; h ^= h >> 11; h += h << 15;
  return h;
}
static inline uint64_t xnCellF(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }
static inline void xnCellV(uint64_t c[2], float x, float y, float z) { c[0] = xnCellF(x) | xnCellF(y) << 32; c[1] = xnCellF(z); }
static inline void xnFromCells(const uint64_t c[2], float v[3]) { memcpy(v, c, 12); }

// The pose at time t: straight lines between points, the yaw the short way round.
static inline XnPose xnScenePose(const XnPose *p, uint32_t n, float t) {
  uint32_t i = 1;
  while (i + 1 < n && p[i].t <= t) i++;
  if (n == 1 || t <= p[0].t) return p[0];
  const XnPose *a = &p[i - 1], *b = &p[i];
  float k = b->t > a->t ? (t - a->t) / (b->t - a->t) : 1;
  k = k > 1 ? 1 : k;
  float dy = fmodf(b->yaw - a->yaw, 360);
  dy = dy > 180 ? dy - 360 : dy < -180 ? dy + 360 : dy;
  return (XnPose){t, a->x + (b->x - a->x) * k, a->y + (b->y - a->y) * k, a->z + (b->z - a->z) * k,
                  a->pitch + (b->pitch - a->pitch) * k, a->yaw + dy * k};
}

// "RVA ARG..." of a native line.
static inline bool xnSceneNativeParse(XnNative *f, const char *s) {
  int end = 0;
  *f = (XnNative){0};
  if (sscanf(s, "%x%n", &f->rva, &end) != 1 || !end || f->rva < 0x1000 || f->rva >= 0x10000000) return false;
  for (s += end; ; s += end) {
    const size_t gap = strspn(s, " \t");
    s += gap;
    if (!*s) return true;
    if (!gap || f->n == XN_SCENE_CELLS) return false;
    const uint32_t k = f->n++;
    float *v = f->arg[k].v;
    int32_t i;
    char w[64];
    end = 0;
    if (!strncmp(s, "ped", 3)) { f->arg[k].kind = XN_ARG_PED; end = 3; f->cells++; }
    else if (sscanf(s, "i:%d%n", &i, &end) == 1 && end) f->arg[k].cell = (uint32_t)i;
    else if (end = 0, sscanf(s, "f:%f%n", v, &end) == 1 && end) f->arg[k].cell = xnCellF(v[0]);
    else if (end = 0, sscanf(s, "h:%63[A-Za-z0-9_]%n", w, &end) == 1 && end) f->arg[k].cell = xnJoaat(w);
    else if (end = 0, sscanf(s, "v:%f,%f,%f%n", v, v + 1, v + 2, &end) == 3 && end) { f->arg[k].kind = XN_ARG_VEC; f->cells++; }
    else if (end = 0, sscanf(s, "near:%f,%f,%f%n", v, v + 1, v + 2, &end) == 3 && end) { f->arg[k].kind = XN_ARG_NEAR; f->cells++; }
    else if (end = 0, sscanf(s, "ring:%f,%f%n", v, v + 2, &end) == 2 && end) { f->arg[k].kind = XN_ARG_RING; f->cells++; }
    else if (end = 0, sscanf(s, "kept:%d%n", &i, &end) == 1 && end && i >= 0 && i < 8) { f->arg[k].kind = XN_ARG_KEPT; f->arg[k].cell = (uint32_t)i; f->cells++; }   // xnSceneNativeFill puts the entity in
    else return false;
    if (!isfinite(v[0] + v[1] + v[2]) || ++f->cells > XN_SCENE_CELLS) return false;
  }
}

// The entities a line names, as they are kept now.
static inline void xnSceneNativeFill(const XnScene *s, XnNative *f) {
  for (uint32_t i = 0; i < f->n; i++)
    if (f->arg[i].kind == XN_ARG_KEPT) { const uint64_t *e = s->kept[f->arg[i].cell & 7u]; f->arg[i].cell = e[0]; f->arg[i].cell2 = e[1]; }
}

static inline bool xnSceneNativeCall(XnNative *f, XnSceneCall call, void *u, uint64_t out[4]) {
  uint64_t in[XN_SCENE_CELLS] = {0}, ped[4] = {0}, at[4] = {0};
  float p[3] = {0};
  int n = 0;
  bool want_ped = false, want_at = false;
  for (uint32_t i = 0; i < f->n; i++) {
    want_ped |= f->arg[i].kind == XN_ARG_PED;
    want_at |= f->arg[i].kind == XN_ARG_NEAR || f->arg[i].kind == XN_ARG_RING;
  }
  if ((want_ped || want_at) && (!call(u, XN_NAT_PLAYER_PED_ID, NULL, 0, ped) || !(ped[0] | ped[1]))) return false;
  if (want_at && !call(u, XN_NAT_GET_ENTITY_COORDS, (uint64_t[]){ped[0], ped[1], 0}, 3, at)) return false;
  xnFromCells(at, p);
  const float turn = (float)f->count++ * 2.39996f;   // the golden angle: directions never repeat, and are the same in every run
  for (uint32_t i = 0; i < f->n; i++) {
    const float *v = f->arg[i].v;
    switch (f->arg[i].kind) {
      case XN_ARG_CELL: in[n++] = f->arg[i].cell; break;
      case XN_ARG_KEPT:
        if (!(f->arg[i].cell | f->arg[i].cell2)) return false;
        in[n] = f->arg[i].cell; in[n + 1] = f->arg[i].cell2; n += 2; break;
      case XN_ARG_PED: in[n] = ped[0]; in[n + 1] = ped[1]; n += 2; break;
      case XN_ARG_VEC: xnCellV(in + n, v[0], v[1], v[2]); n += 2; break;
      case XN_ARG_NEAR: xnCellV(in + n, p[0] + v[0], p[1] + v[1], p[2] + v[2]); n += 2; break;
      case XN_ARG_RING: xnCellV(in + n, p[0] + v[0] * cosf(turn), p[1] + v[0] * sinf(turn), p[2] + v[2]); n += 2; break;
    }
  }
  return call(u, f->rva, in, n, out);
}

// Takes one command. False for a bad one; the caller then stops the script. Call with the scene lock held.
static inline bool xnSceneCommand(XnScene *s, const char *line) {
  XnPose p = {0};
  float v;
  char w[64];
  int end = 0;
#define XN_SC_DONE (end && !line[end + (int)strspn(line + end, " \t")])
  if (s->job != XN_SC_IDLE) return false;
  s->failed = false;
  if (sscanf(line, "point %f %f %f %f %f %f%n", &p.t, &p.x, &p.y, &p.z, &p.pitch, &p.yaw, &end) == 6 && XN_SC_DONE) {
    if (s->n == XN_SCENE_POINTS || !(p.t >= 0) || (s->n && !(p.t > s->pt[s->n - 1].t)) ||
        !isfinite(p.t + p.x + p.y + p.z + p.yaw) || !(fabsf(p.pitch) <= 80)) return false;
    s->pt[s->n++] = p;
    return true;
  }
  if (sscanf(line, "go %f %f %f %f %f%n", &p.x, &p.y, &p.z, &p.pitch, &p.yaw, &end) == 5 && XN_SC_DONE) {
    if (!isfinite(p.x + p.y + p.z + p.yaw) || !(fabsf(p.pitch) <= 80)) return false;
    s->pt[0] = p;
    s->n = 1;
    s->job = XN_SC_PLAY;
    return true;
  }
  if (sscanf(line, "clock %u %u %u%n", &s->a[0], &s->a[1], &s->a[2], &end) == 3 && XN_SC_DONE) {
    if (s->a[0] > 23 || s->a[1] > 59 || s->a[2] > 59) return false;
    s->job = XN_SC_CLOCK;
    return true;
  }
  if (sscanf(line, "weather %63s%n", w, &end) == 1 && XN_SC_DONE) {
    s->a[0] = xnJoaat(w);
    s->job = XN_SC_WEATHER;
    return true;
  }
  if (sscanf(line, "timescale %f%n", &v, &end) == 1 && XN_SC_DONE) {
    if (!(v >= 0 && v <= 1)) return false;
    s->scale = v;
    s->job = XN_SC_TIMESCALE;
    return true;
  }
  if (!strncmp(line, "native ", 7)) {
    if (!xnSceneNativeParse(&s->once, line + 7)) return false;
    xnSceneNativeFill(s, &s->once);
    s->job = XN_SC_NATIVE;
    return true;
  }
  if (sscanf(line, "every %u %n", &s->a[0], &end) == 1 && end) {
    if (!s->a[0] || s->nrep == XN_SCENE_REPEATS || !xnSceneNativeParse(&s->rep[s->nrep], line + end)) return false;
    xnSceneNativeFill(s, &s->rep[s->nrep]);
    s->rep[s->nrep++].every = s->a[0];
    return true;
  }
  double each = 0;
  if (sscanf(line, "each %lf %n", &each, &end) == 1 && end) {
    if (!(each >= 0.05 && each <= 3600) || s->nrep == XN_SCENE_REPEATS || !xnSceneNativeParse(&s->rep[s->nrep], line + end)) return false;
    xnSceneNativeFill(s, &s->rep[s->nrep]);
    s->rep[s->nrep].every = 0; s->rep[s->nrep].due = 0; s->rep[s->nrep++].each = each;
    return true;
  }
  if (!strcmp(line, "stop")) { s->nrep = 0; return true; }
  float up;
  int32_t k = -1;
  if ((sscanf(line, "carry %f %f%n", &v, &up, &end) == 2 && XN_SC_DONE) || (sscanf(line, "carry %f %f %d%n", &v, &up, &k, &end) == 3 && XN_SC_DONE)) {
    if (!(v >= 0 && v <= 50 && fabsf(up) <= 50) || k > 7 || (k >= 0 && (v == 0 || !(s->kept[k][0] | s->kept[k][1])))) return false;
    if (s->bound) return false;   // the camera is out: what it carries is settled when it is taken
    s->ahead = v; s->up = up;
    s->ride[0] = k < 0 ? 0 : s->kept[k][0]; s->ride[1] = k < 0 ? 0 : s->kept[k][1];
    return true;
  }
  end = 0;
  uint32_t slot = 0;
  if (sscanf(line, "keep %u%n", &slot, &end) == 1 && XN_SC_DONE) {
    if (slot > 7) return false;
    if (s->gave[0] | s->gave[1]) memcpy(s->kept[slot], s->gave, sizeof s->gave);
    return true;
  }
  end = 0;
#undef XN_SC_DONE
  if (!strcmp(line, "clear")) { s->n = 0; return true; }
  if (!strcmp(line, "play") && s->n) { s->job = XN_SC_PLAY; return true; }
  if (!strcmp(line, "off")) { s->job = XN_SC_OFF; return true; }
  if (!strcmp(line, "where")) { s->job = XN_SC_WHERE; return true; }
  return false;
}

static inline bool xnSceneBusy(const XnScene *s) { return s->job != XN_SC_IDLE; }

// Puts the camera at the pose, the player 3 m behind it (or where "carry" says), and the streaming focus on it.
static inline bool xnScenePlace(XnScene *s, XnPose p, float dt, XnSceneCall call, void *u) {
  uint64_t o[4], c[2], r[2], v[2] = {0}, b[2];
  const float rad = (float)M_PI / 180, cp = cosf(p.pitch * rad);
  const float f[3] = {-sinf(p.yaw * rad) * cp, cosf(p.yaw * rad) * cp, sinf(p.pitch * rad)};
  xnCellV(c, p.x, p.y, p.z);
  xnCellV(r, p.pitch * rad, 0, p.yaw * rad);
  const bool seen = s->ahead > 0, rides = seen && (s->ride[0] | s->ride[1]);
  const uint64_t *who = rides ? s->ride : s->ped;
  if (seen) xnCellV(b, p.x - s->ahead * sinf(p.yaw * rad), p.y + s->ahead * cosf(p.yaw * rad), p.z + s->up);
  else xnCellV(b, p.x - 3 * f[0], p.y - 3 * f[1], p.z - 3 * f[2]);
  if (dt > 0) {
    const float d[3] = {(p.x - s->now.x) / dt, (p.y - s->now.y) / dt, (p.z - s->now.z) / dt};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 150 * 150) xnCellV(v, d[0], d[1], d[2]);
  }
  s->now = s->drawn = p;
  s->stepped = false;
  return call(u, XN_NAT_CAM_COORD, (uint64_t[]){s->cam, c[0], c[1], 0}, 4, o) &&
         call(u, XN_NAT_CAM_ROT, (uint64_t[]){s->cam, r[0], r[1], 2, 0}, 5, o) &&
         call(u, XN_NAT_SET_COORDS_NO_OFFSET, (uint64_t[]){who[0], who[1], b[0], b[1], 0, 0, 1, 0}, 8, o) &&
         (!seen || call(u, XN_NAT_SET_HEADING, (uint64_t[]){who[0], who[1], xnCellF(p.yaw)}, 3, o)) &&
         call(u, XN_NAT_SET_FOCUS, (uint64_t[]){c[0], c[1], v[0], v[1]}, 4, o);
}

// Makes the camera at the pose and has it drawn.
static inline bool xnSceneTake(XnScene *s, XnPose p, XnSceneCall call, void *u) {
  uint64_t o[4] = {0}, c[2], r[2];
  const float rad = (float)M_PI / 180;
  xnCellV(c, p.x, p.y, p.z);
  xnCellV(r, p.pitch * rad, 0, p.yaw * rad);
  if (!call(u, XN_NAT_CREATE_CAM, (uint64_t[]){XN_SCENE_CAMERA_HASH, c[0], c[1], r[0], r[1], xnCellF(50), 1, 2}, 8, o) ||
      (int32_t)o[0] <= 0) return false;
  s->cam = (uint32_t)o[0];
  s->bound = true;           // from here "off" has something to undo
  s->now = s->drawn = p;
  s->stepped = false;
  return call(u, XN_NAT_CAM_ACTIVE, (uint64_t[]){s->cam, 1}, 2, o) &&
         call(u, XN_NAT_RENDER_CAMS, (uint64_t[]){1, 0, 0, 1, 0, 0}, 6, o);
}

static inline bool xnSceneBind(XnScene *s, XnSceneCall call, void *u) {
  uint64_t o[4] = {0};
  if (!call(u, XN_NAT_PLAYER_PED_ID, NULL, 0, o) || !(o[0] | o[1])) return false;
  s->ped[0] = o[0]; s->ped[1] = o[1];
  if (s->ahead > 0 && (s->ride[0] | s->ride[1])) {   // the player sits in it and moves with it
    if (!call(u, XN_NAT_SET_ENTITY_COLLISION, (uint64_t[]){s->ride[0], s->ride[1], 0, 0, 0}, 5, o) ||
        !call(u, XN_NAT_FREEZE_ENTITY, (uint64_t[]){s->ride[0], s->ride[1], 1}, 3, o)) return false;
    s->ride_held = true;
    return xnSceneTake(s, s->pt[0], call, u);
  }
  return xnSceneTake(s, s->pt[0], call, u) &&
         call(u, XN_NAT_SET_ENTITY_COLLISION, (uint64_t[]){s->ped[0], s->ped[1], 0, 0, 0}, 5, o) &&
         call(u, XN_NAT_FREEZE_ENTITY, (uint64_t[]){s->ped[0], s->ped[1], 1}, 3, o) &&
         call(u, XN_NAT_SET_ENTITY_VISIBLE, (uint64_t[]){s->ped[0], s->ped[1], s->ahead > 0}, 3, o);
}

// How far the camera the game drew is from where ours was put (m); negative when the game does not say. The game sometimes goes back to its own
// camera behind the player, about 5 m off (cause not known). Ours is then made again. The lap in which that happens still reports the distance, so it
// does not pass for a good one.
static inline float xnSceneDrawnOff(XnScene *s, XnSceneCall call, XnSceneLog log, void *u, bool *ok) {
  uint64_t o[4] = {0};
  float c[3];
  char msg[120];
  if (!call(u, XN_NAT_RENDERED_COORD, NULL, 0, o)) return -1;
  xnFromCells(o, c);
  const float d = sqrtf((c[0] - s->drawn.x) * (c[0] - s->drawn.x) + (c[1] - s->drawn.y) * (c[1] - s->drawn.y) +
                        (c[2] - s->drawn.z) * (c[2] - s->drawn.z));
  s->lost = d <= 0.5f ? 0 : s->lost + 1;
  if (s->lost > XN_SCENE_TAKEOVER && s->retakes < XN_SCENE_RETAKES) {
    s->lost = 0;
    s->retakes++;
    snprintf(msg, sizeof msg, "camera made again (%u): another one was drawn, %.1f m from ours", s->retakes, d);
    log(u, msg);
    call(u, XN_NAT_DESTROY_CAM, (uint64_t[]){s->cam, 0}, 2, o);
    *ok = xnSceneTake(s, s->now, call, u);
  }
  return d;
}

// The player stays where the flight ended.
static inline void xnSceneUnbind(XnScene *s, XnSceneCall call, void *u) {
  uint64_t o[4];
  if (!s->bound) return;
  call(u, XN_NAT_RENDER_CAMS, (uint64_t[]){0, 0, 0, 1, 0, 0}, 6, o);
  call(u, XN_NAT_CAM_ACTIVE, (uint64_t[]){s->cam, 0}, 2, o);
  call(u, XN_NAT_DESTROY_CAM, (uint64_t[]){s->cam, 0}, 2, o);
  call(u, XN_NAT_CLEAR_FOCUS, NULL, 0, o);
  call(u, XN_NAT_SET_ENTITY_VISIBLE, (uint64_t[]){s->ped[0], s->ped[1], 1}, 3, o);
  call(u, XN_NAT_SET_ENTITY_COLLISION, (uint64_t[]){s->ped[0], s->ped[1], 1, 0, 0}, 5, o);
  call(u, XN_NAT_FREEZE_ENTITY, (uint64_t[]){s->ped[0], s->ped[1], 0}, 3, o);
  if (s->ride_held) {
    call(u, XN_NAT_SET_ENTITY_COLLISION, (uint64_t[]){s->ride[0], s->ride[1], 1, 0, 0}, 5, o);
    call(u, XN_NAT_FREEZE_ENTITY, (uint64_t[]){s->ride[0], s->ride[1], 0}, 3, o);
    s->ride_held = false;
  }
  s->bound = s->flying = false;
}

// Is the script now running the one that does the work?
static inline bool xnSceneOwner(XnScene *s, uint32_t id, uint32_t frame) {
  if (s->owner && id == s->owner) { s->owner_frame = frame; return true; }
  if (s->owner) {
    if (frame - s->owner_frame < XN_SCENE_SILENT) return false;
    s->owner = 0;            // gone: with a camera out, the next owner's tick reports it
    s->nseen = 0;
  }
  if (!s->nseen) s->watch_from = frame;
  uint32_t i = 0;
  while (i < s->nseen && s->seen[i].id != id) i++;
  if (i == s->nseen) {
    if (i == XN_SCENE_THREADS) return false;
    s->seen[s->nseen].id = id;
    s->seen[s->nseen].frame = frame - 1;
    s->seen[s->nseen++].frames = 0;
  }
  if (s->seen[i].frame != frame) { s->seen[i].frame = frame; s->seen[i].frames++; }
  if (frame - s->watch_from < XN_SCENE_WATCH) return false;
  uint32_t best = 0;
  for (i = 1; i < s->nseen; i++)
    if (s->seen[i].frames > s->seen[best].frames || (s->seen[i].frames == s->seen[best].frames && s->seen[i].id < s->seen[best].id)) best = i;
  s->owner = s->seen[best].id;
  s->owner_frame = frame;
  return id == s->owner;
}

// Once in every game frame, after the game's clock has moved on and before the scripts run, on any thread, with the scene lock held: the
// camera goes on in a flight also when no script runs in this frame. `now` is the clock xnSceneTick gets. What "carry" shows moves with it if `carried`;
// else a ride with "carry" is left to the scripts.
static inline bool xnSceneStep(XnScene *s, double now, bool carried, XnSceneCall call, void *u) {
  uint64_t o[4], c[2], r[2], b[2];
  if (!s->bound || !s->flying || s->job != XN_SC_PLAY || (s->ahead > 0 && !carried)) return false;
  if (s->stepped) { s->drawn = s->step; s->bridged++; }   // the frame before had no tick
  const float rad = (float)M_PI / 180;
  const XnPose p = xnScenePose(s->pt, s->n, s->t + (float)(now - s->clock));
  xnCellV(c, p.x, p.y, p.z);
  xnCellV(r, p.pitch * rad, 0, p.yaw * rad);
  s->step = p;
  s->stepped = true;
  if (!call(u, XN_NAT_CAM_COORD, (uint64_t[]){s->cam, c[0], c[1], 0}, 4, o) ||
      !call(u, XN_NAT_CAM_ROT, (uint64_t[]){s->cam, r[0], r[1], 2, 0}, 5, o)) return false;
  if (!(s->ahead > 0)) return true;
  const uint64_t *who = s->ride[0] | s->ride[1] ? s->ride : s->ped;
  xnCellV(b, p.x - s->ahead * sinf(p.yaw * rad), p.y + s->ahead * cosf(p.yaw * rad), p.z + s->up);
  return call(u, XN_NAT_SET_COORDS_NO_OFFSET, (uint64_t[]){who[0], who[1], b[0], b[1], 0, 0, 1, 0}, 8, o) &&
         call(u, XN_NAT_SET_HEADING, (uint64_t[]){who[0], who[1], xnCellF(p.yaw)}, 3, o);
}

// Is an "each" line due? After a long picture one call follows at once, the others it missed are dropped; lines with the same interval go off a little apart.
static inline bool xnSceneDue(XnNative *f, double now, uint32_t i) {
  if (f->due == 0) { f->due = now + f->each + 0.06 * i; return false; }
  if (now < f->due) return false;
  f->due = fmax(f->due + f->each, now);
  return true;
}

// On a script thread, any number of times a frame: the work is done once per game frame. `now` is in seconds: the game's own clock, so that
// the camera and the cars step together, or 3D frames / 30 under the fixed step. Call with the scene lock held.
static inline void xnSceneTick(XnScene *s, double now, XnSceneCall call, XnSceneLog log, void *u) {
  uint64_t o[4] = {0};
  char msg[200];
  if (s->job == XN_SC_IDLE && !s->bound && !s->nrep) return;
  if (!call(u, XN_NAT_FRAME_COUNT, NULL, 0, o)) return;
  const uint32_t frame = (uint32_t)o[0], had = s->owner;
  if (frame == s->last_frame && frame == s->owner_frame) return;
  o[0] = 0;
  if (!call(u, XN_NAT_THREAD_ID, NULL, 0, o) || !(uint32_t)o[0]) return;
  const bool mine = xnSceneOwner(s, (uint32_t)o[0], frame);
  if (s->bound && had && s->owner != had) {
    log(u, "FAILED: the script that owned the camera ended");
    s->failed = true;
    xnSceneUnbind(s, call, u);
    s->job = XN_SC_IDLE;
    return;
  }
  if (s->nrep && frame != s->rep_frame) {   // any script, once a frame
    s->rep_frame = frame;
    s->rep_n++;
    for (uint32_t i = 0; i < s->nrep; i++) {
      XnNative *f = &s->rep[i];
      if (f->every ? (s->rep_n + i) % f->every != 0 : !xnSceneDue(f, now, i)) continue;
      if (!xnSceneNativeCall(f, call, u, o)) s->rep_bad++;
    }
  }
  // The owner skips a frame now and then (about one in seven), so any script may move the camera.
  if (frame == s->last_frame || !(mine || (s->bound && (s->flying || s->job == XN_SC_IDLE)))) return;
  if (s->job == XN_SC_IDLE && !s->bound) return;
  if (s->flying && frame - s->last_frame > 1) {
    const uint32_t gap = frame - s->last_frame - 1;
    s->missed += gap;
    if (gap > s->missed_most) s->missed_most = gap;
  }
  s->last_frame = frame;
  float dt = (float)(now - s->clock);
  s->clock = now;
  if (s->job != XN_SC_IDLE && !s->bound && (!call(u, XN_NAT_FADED_IN, NULL, 0, o) || !(o[0] & 0xff))) return;   // not in play yet
  bool ok = true, done = true;
  switch (s->job) {
    case XN_SC_IDLE:         // hold the last pose
      (void)xnSceneDrawnOff(s, call, log, u, &ok);
      ok = ok && xnScenePlace(s, s->now, 0, call, u);
      break;
    case XN_SC_CLOCK: ok = call(u, XN_NAT_CLOCK, (uint64_t[]){s->a[0], s->a[1], s->a[2], 0}, 4, o); break;
    // hash, 1, 1, 1, 0.0, 1, 0: with only the first flag most kinds do not take
    case XN_SC_WEATHER: ok = call(u, XN_NAT_WEATHER, (uint64_t[]){s->a[0], 1, 1, 1, xnCellF(0), 1, 0}, 7, o); break;
    case XN_SC_TIMESCALE: ok = call(u, XN_NAT_TIMESCALE, (uint64_t[]){xnCellF(s->scale)}, 1, o); break;
    case XN_SC_OFF: xnSceneUnbind(s, call, u); break;
    case XN_SC_WHERE: {
      float p[3] = {0}, c[3] = {0};
      ok = call(u, XN_NAT_PLAYER_PED_ID, NULL, 0, o) && call(u, XN_NAT_GET_ENTITY_COORDS, (uint64_t[]){o[0], o[1], 0}, 3, o);
      xnFromCells(o, p);
      ok = ok && call(u, XN_NAT_RENDERED_COORD, NULL, 0, o);
      xnFromCells(o, c);
      snprintf(msg, sizeof msg, "where player=%.2f,%.2f,%.2f camera=%.2f,%.2f,%.2f", p[0], p[1], p[2], c[0], c[1], c[2]);
      log(u, msg);
      break;
    }
    case XN_SC_NATIVE:
      memset(o, 0, sizeof o);
      ok = xnSceneNativeCall(&s->once, call, u, o);
      memcpy(s->gave, o, sizeof s->gave);
      snprintf(msg, sizeof msg, "native %x -> %llx %llx %llx %llx, repeats refused %u", s->once.rva, (unsigned long long)o[0],
               (unsigned long long)o[1], (unsigned long long)o[2], (unsigned long long)o[3], s->rep_bad);
      log(u, msg);
      break;
    case XN_SC_PLAY:
      if (!s->flying) {
        if (!s->bound && !xnSceneBind(s, call, u)) { ok = false; break; }
        s->flying = true;
        s->t = s->pt[0].t;
        s->ticks = 0;
        s->off_m = 0;
        s->lost = s->retakes = 0;
        s->missed = s->missed_most = s->bridged = 0;
        dt = 0;
      } else {
        const float d = xnSceneDrawnOff(s, call, log, u, &ok);
        if (d >= 0 && s->ticks > XN_SCENE_TAKEOVER && !(d <= s->off_m)) s->off_m = d;   // the camera needs a few frames to take over
        if (!ok) break;
      }
      s->t += dt;
      s->ticks++;
      ok = xnScenePlace(s, xnScenePose(s->pt, s->n, s->t), dt, call, u);
      done = s->t >= s->pt[s->n - 1].t && s->ticks > 1;
      if (ok && done) {
        s->flying = false;
        snprintf(msg, sizeof msg, "played %u frames, %.1f s, drawn camera at most %.1f m from its last pose", s->ticks, s->t - s->pt[0].t, s->off_m);
        log(u, msg);
        if (s->missed) {
          const uint32_t still = s->missed > s->bridged ? s->missed - s->bridged : 0;
          if (s->bridged) snprintf(msg, sizeof msg, "no script called in %u game frames of this flight, at most %u in a row: the camera was moved without one in %u and stood still in %u", s->missed, s->missed_most, s->bridged, still);
          else snprintf(msg, sizeof msg, "the camera stood still in %u game frames of this flight, at most %u in a row: no script called", s->missed, s->missed_most);
          log(u, msg);
        }
      }
      break;
  }
  if (!ok) {
    snprintf(msg, sizeof msg, "FAILED job %d at t=%.2f: the camera and the player are given back", (int)s->job, s->t);
    log(u, msg);
    s->failed = true;
    xnSceneUnbind(s, call, u);
  }
  if (done || !ok) s->job = XN_SC_IDLE;
}
