// A command file that drives one running game (XNATIVE_CONTROL=<path>), so many tests share one boot. Pure C, no game or
// host dependencies: tests/unit/test_xn_control.c.
//
// The file is read as it grows: write all of it before the launch, or append lines while the game runs. Commands run in
// order at a frame boundary, all of them up to the next wait. Nothing runs in the menus (3D frame count 0).
//
//   stick LX LY RX RY     hold the sticks, -1..1          wait N        hold everything for N 3D frames
//   trigger LT RT         hold the triggers, 0..1         until N       hold everything until 3D frame N
//   buttons 0xMASK        hold these buttons              label TEXT    name what follows in the log
//   set NAME VALUE        flip a registered switch        dump          save the next frame at full size
//   scene WORDS           hand WORDS to the scene (xn_scene.h) and hold everything until it is done
//   ready N               hold everything until no pipeline and no changed shader copy has been waited for in 30 3D frames in a row,
//                         N frames at most. The log says which of the two it was and how many are left; the script goes on either way.
//   # comment                                             quit          leave through the clean exit
//
// A bad line stops the script: running the rest of a test after a typo would give a wrong answer that looks right.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_CTL_LINE = 256 };
typedef enum { XN_CTL_NONE, XN_CTL_PAD, XN_CTL_WAIT, XN_CTL_LABEL, XN_CTL_SET, XN_CTL_DUMP, XN_CTL_QUIT, XN_CTL_BAD, XN_CTL_SCENE, XN_CTL_HOLD, XN_CTL_READY } XnCtlKind;

typedef struct { float lx, ly, rx, ry, lt, rt; uint32_t buttons; } XnCtlPad;
typedef struct { XnCtlKind kind; char name[64], text[XN_CTL_LINE]; double value; } XnCtlCmd;

typedef struct {
  FILE *fp;
  char line[XN_CTL_LINE];   // a line whose end has not been written yet
  uint32_t len, lineno;
  uint64_t resume;          // no command runs before this 3D frame
  bool stopped;             // quit, or a bad line
  bool holding;             // a scene command or a "ready" is still running
  XnCtlPad pad;
} XnControl;

// Every command that ran, for the log and for the kinds the runtime carries out (SET, SCENE, READY, DUMP, QUIT). For SET and
// SCENE return false when it cannot be done: the script then stops as for a bad line. After a SCENE or READY each tick asks
// HOLD: true while it is busy.
typedef bool (*XnCtlFn)(void *user, const XnCtlCmd *cmd, uint32_t lineno, uint64_t f3d);

static inline bool xnCtlNums(const char *s, double *out, int n, double lo, double hi) {
  for (int i = 0; i < n; i++) {
    char *end;
    out[i] = strtod(s, &end);
    if (end == s || !isfinite(out[i]) || out[i] < lo || out[i] > hi) return false;
    s = end;
  }
  return s[strspn(s, " \t")] == 0;
}

// Parses one line (no newline) and applies pads and waits to *c.
static inline XnCtlCmd xnCtlParse(XnControl *c, const char *s, uint64_t f3d) {
  XnCtlCmd r = {.kind = XN_CTL_BAD};
  double v[4];
  const char *const r_line = s;
  snprintf(r.text, sizeof r.text, "%s", s);
  s += strspn(s, " \t");
  if (!*s || *s == '#') { r.kind = XN_CTL_NONE; return r; }
  const size_t w = strcspn(s, " \t");
  const char *arg = s + w + strspn(s + w, " \t");
#define XN_CTL_IS(word) (w == sizeof word - 1 && !memcmp(s, word, w))
  if (XN_CTL_IS("stick")) {
    if (xnCtlNums(arg, v, 4, -1, 1)) {
      c->pad.lx = (float)v[0]; c->pad.ly = (float)v[1]; c->pad.rx = (float)v[2]; c->pad.ry = (float)v[3];
      r.kind = XN_CTL_PAD;
    }
  } else if (XN_CTL_IS("trigger")) {
    if (xnCtlNums(arg, v, 2, 0, 1)) { c->pad.lt = (float)v[0]; c->pad.rt = (float)v[1]; r.kind = XN_CTL_PAD; }
  } else if (XN_CTL_IS("buttons")) {
    if (xnCtlNums(arg, v, 1, 0, UINT32_MAX) && v[0] == floor(v[0])) { c->pad.buttons = (uint32_t)v[0]; r.kind = XN_CTL_PAD; }
  } else if (XN_CTL_IS("wait") || XN_CTL_IS("until")) {
    if (xnCtlNums(arg, v, 1, 0, 1e9) && v[0] == floor(v[0])) {
      c->resume = (uint64_t)v[0] + (w == 4 ? f3d : 0);
      r.kind = XN_CTL_WAIT;
    }
  } else if (XN_CTL_IS("label")) {
    if (*arg) { snprintf(r.name, sizeof r.name, "%s", arg); r.kind = strlen(arg) < sizeof r.name ? XN_CTL_LABEL : XN_CTL_BAD; }
  } else if (XN_CTL_IS("set")) {
    const size_t n = strcspn(arg, " \t");
    if (n && n < sizeof r.name && xnCtlNums(arg + n, v, 1, -1e15, 1e15)) {
      memcpy(r.name, arg, n);
      r.value = v[0];
      r.kind = XN_CTL_SET;
    }
  } else if (XN_CTL_IS("scene")) {
    if (*arg) { memmove(r.text, r.text + (arg - r_line), strlen(arg) + 1); r.kind = XN_CTL_SCENE; }
  } else if (XN_CTL_IS("ready")) {
    if (xnCtlNums(arg, v, 1, 1, 1e6) && v[0] == floor(v[0])) { r.value = v[0]; r.kind = XN_CTL_READY; }
  } else if (XN_CTL_IS("dump") && !*arg) {
    r.kind = XN_CTL_DUMP;
  } else if (XN_CTL_IS("quit") && !*arg) {
    r.kind = XN_CTL_QUIT;
  }
#undef XN_CTL_IS
  return r;
}

// What a "ready N" waits for. begun: real compiles since the start; one that came and went between two looks counts too.
enum { XN_CTL_QUIET = 30 };
typedef struct { uint64_t from, until, busy, begun; } XnCtlReady;   // until 0: none is running
static inline void xnCtlReadyStart(XnCtlReady *r, uint64_t f3d, uint64_t frames, uint64_t begun) {
  *r = (XnCtlReady){f3d, f3d + frames, f3d, begun};
}
// 0: go on holding, 1: ready, -1: the frames are over.
static inline int xnCtlReadyLook(XnCtlReady *r, uint64_t f3d, uint64_t waiting, uint64_t begun) {
  if (waiting || begun != r->begun) r->busy = f3d;
  r->begun = begun;
  const int now = f3d - r->busy >= XN_CTL_QUIET ? 1 : f3d >= r->until ? -1 : 0;
  if (now) r->until = 0;
  return now;
}

static inline bool xnCtlOpen(XnControl *c, const char *path) {
  *c = (XnControl){.fp = fopen(path, "r")};
  return c->fp != NULL;
}

// Once per present, on the present thread. Returns true while the script owns the pad (c->pad); after a quit or a bad
// line the pad is released to neutral and stays the script's.
static inline bool xnCtlTick(XnControl *c, uint64_t f3d, XnCtlFn fn, void *user) {
  if (!c->fp || !f3d) return false;
  if (c->holding) {
    const XnCtlCmd ask = {.kind = XN_CTL_HOLD};
    c->holding = fn(user, &ask, c->lineno, f3d);
  }
  while (!c->stopped && !c->holding && f3d >= c->resume) {
    int ch = 0;
    while (c->len < sizeof c->line - 1 && (ch = getc(c->fp)) != EOF && ch != '\n') c->line[c->len++] = (char)ch;
    if (ch == EOF) { clearerr(c->fp); break; }       // the rest of this line, or the next, may still be written
    c->lineno++;
    XnCtlCmd cmd;
    if (ch != '\n') {
      cmd = (XnCtlCmd){.kind = XN_CTL_BAD};          // too long
      snprintf(cmd.text, sizeof cmd.text, "%.*s", (int)c->len, c->line);
    } else {
      if (c->len && c->line[c->len - 1] == '\r') c->len--;
      c->line[c->len] = 0;
      cmd = xnCtlParse(c, c->line, f3d);
    }
    c->len = 0;
    if (cmd.kind == XN_CTL_NONE) continue;
    const bool ok = fn(user, &cmd, c->lineno, f3d);
    c->holding = (cmd.kind == XN_CTL_SCENE || cmd.kind == XN_CTL_READY) && ok;
    if ((cmd.kind == XN_CTL_SET || cmd.kind == XN_CTL_SCENE) && !ok) {
      cmd.kind = XN_CTL_BAD;
      fn(user, &cmd, c->lineno, f3d);
    }
    if (cmd.kind == XN_CTL_BAD || cmd.kind == XN_CTL_QUIT) {
      c->stopped = true;
      c->pad = (XnCtlPad){0};
    }
  }
  return true;
}
