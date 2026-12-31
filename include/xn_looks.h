// XNATIVE_FASTER_LOOKS=1 (off by default): shortcuts that change the picture and are worth their price. NOT the exact picture. It is apart from
// XNATIVE_MATCH_WINMAC (xn_match.h); both may be on together, neither sets anything of the other.
// The flag gives each switch of the table below another start value. A switch's own variable always wins: one shortcut can be turned off with the
// flag on, and on with the flag off. While the game runs, `set <name without XNATIVE_> <value>` in a control script works as for any switch. The
// start log says which look switches are on and where each value comes from: one line, [FASTER_LOOKS].
// Not in the table: XNATIVE_LOOK_S_GRAPHICS=1 (xn_look_xbs.h, src/app/xnative_looks.inc), the game's own Series S graphics preset inside Series X
// mode, set only by its own variable.
// A new look switch is ONE row in kXnLooks. The place that owns the switch takes its start value with xnLookStart("XNATIVE_ITS_NAME"). The variable's
// whole name stands in the row, so that --env knows it (the Makefile collects the names for build/xn_env_names.h).
#ifndef XN_LOOKS_H
#define XN_LOOKS_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_look_marks.h"   // XN_LOOK_MARKS_FLAG

typedef struct {
  const char *var;      // the switch's own variable; its live name is the same without "XNATIVE_"
  uint32_t usual;       // start value without the flag: what keeps the picture
  uint32_t flag;        // start value with the flag. The same as usual: the flag does nothing for this switch
  uint32_t most;        // the highest value
  const char *loses;    // what the picture loses, in a few words
} XnLook;

// One row a switch, the empty row last.
static const XnLook kXnLooks[] = {
    {"XNATIVE_LOOK_NO_MARKS", 0u, XN_LOOK_MARKS_FLAG, 3u, "burnt-out cars lose their soot and burn marks; marks on people stay"},   // xn_look_marks.h: 2 under the flag, the cars only
    {"XNATIVE_LOOK_DETAIL", 100u, 70u, 100u, "distant trees, cars and people take their simpler models earlier"},   // xnative_looks.inc: percent of the game's own detail scale
    {"XNATIVE_LAMP_TURNS", 0u, 1u, 2u, "at night, shadows of moving things under a standing lamp with many of them follow in every second frame"},   // exec_lamp_turns.inc: 2 only counts
    {"XNATIVE_RT_OFF", 0u, 1u, 3u, "in ray traced light and reflections, parts of an object that come back all at once (a car breaking up) can be missing for some frames"},   // exec_rt.m: empty triangles left out of the ray objects; 2 and 3 are tests
    {NULL, 0u, 0u, 0u, NULL}};

enum { XN_LOOK_BY_USUAL, XN_LOOK_BY_FLAG, XN_LOOK_BY_OWN, XN_LOOK_BY_NOBODY };   // where a start value comes from; NOBODY: no such row
typedef char *(*XnLookEnv)(const char *);                                        // getenv, or a test's own

static inline int xnLooksFlagIn(XnLookEnv env) { const char *v = env("XNATIVE_FASTER_LOOKS"); return v && atoi(v) > 0; }

// The rule. own: the text of the switch's own variable, NULL or empty when it is not set.
static inline uint32_t xnLookValue(const XnLook *l, const char *own, int flag, int *by) {
  if (own && *own) {
    const long n = strtol(own, NULL, 10);
    if (by) *by = XN_LOOK_BY_OWN;
    return n < 0 ? 0u : n > (long)l->most ? l->most : (uint32_t)n;
  }
  if (by) *by = flag ? XN_LOOK_BY_FLAG : XN_LOOK_BY_USUAL;
  return flag ? l->flag : l->usual;
}
static inline const XnLook *xnLookFind(const XnLook *t, const char *var) {
  for (; t->var; t++)
    if (!strcmp(t->var, var)) return t;
  return NULL;
}
static inline uint32_t xnLookStartIn(const XnLook *t, const char *var, XnLookEnv env, int *by) {
  const XnLook *l = xnLookFind(t, var);
  if (!l) { if (by) *by = XN_LOOK_BY_NOBODY; return 0u; }   // a switch without a row stays off
  return xnLookValue(l, env(l->var), xnLooksFlagIn(env), by);
}
// The start value of a look switch: its own variable, else what the flag gives, else the usual value.
static inline uint32_t xnLookStart(const char *var) { return xnLookStartIn(kXnLooks, var, getenv, NULL); }

// The start line, without a line end. Every switch with its start value; "on" is any value but the usual one.
static inline size_t xnLooksLine(const XnLook *t, XnLookEnv env, char *out, size_t cap) {
  const int flag = xnLooksFlagIn(env);
  size_t at = 0, on = 0, rows = 0;
  if (!cap) return 0;
  out[0] = 0;
  for (const XnLook *l = t; l->var; l++, rows++) on += xnLookValue(l, env(l->var), flag, NULL) != l->usual;
#define XN_LOOKS_PUT(...) do { const int n_ = snprintf(out + at, cap - at, __VA_ARGS__); if (n_ > 0) at = at + (size_t)n_ < cap ? at + (size_t)n_ : cap - 1; } while (0)
  XN_LOOKS_PUT("[FASTER_LOOKS] flag %d, %zu of %zu look switches on%s", flag, on, rows, on ? ", NOT the exact picture" : "");
  for (const XnLook *l = t; l->var; l++) {
    int by;
    const uint32_t v = xnLookValue(l, env(l->var), flag, &by);
    const char *name = strncmp(l->var, "XNATIVE_", 8) ? l->var : l->var + 8;
    XN_LOOKS_PUT("%s %s %u %s", l == t ? ":" : " |", name, v, v != l->usual ? "on" : "off");
    if (by == XN_LOOK_BY_OWN) {
      if (flag && v != l->flag) XN_LOOKS_PUT(" (own setting, the flag gives %u)", l->flag);
      else XN_LOOKS_PUT(" (own setting)");
    } else if (by == XN_LOOK_BY_FLAG) {
      if (l->flag != l->usual) XN_LOOKS_PUT(" (flag)");
      else XN_LOOKS_PUT(" (the flag gives nothing for it yet)");
    }
  }
#undef XN_LOOKS_PUT
  return at;
}
#endif
