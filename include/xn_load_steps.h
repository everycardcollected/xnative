// xn_load_steps.h: an ordered list of steps that make pictures cheaper, each with its saving, taken one after the other while pictures are slow and given back in
// reverse. Every step has the rule of xn_load_looks.h; this only says which rules are asked. Level n: the first n steps are taken. Pure C, one thread at a time.
#pragma once
#include "xn_load_looks.h"
enum { XN_LOAD_STEPS = 4 };   // at most
typedef struct { XnLoadLooks r[XN_LOAD_STEPS]; int n, level; } XnLoadSteps;

static inline void xnLoadStepsInit(XnLoadSteps *s, const uint32_t *save_us, int n) {
  s->n = n < XN_LOAD_STEPS ? n : XN_LOAD_STEPS;
  s->level = 0;
  for (int i = 0; i < s->n; i++) xnLoadLooksInit(&s->r[i], save_us[i]);
}
// Begin with the first `level` steps taken (a start: going up later is less of a jolt than going down at once).
static inline void xnLoadStepsTake(XnLoadSteps *s, int level) {
  s->level = level < s->n ? level : s->n;
  for (int i = 0; i < s->n; i++) s->r[i].low = i < s->level;
}
static inline void xnLoadStepsForget(XnLoadSteps *s) { for (int i = 0; i < s->n; i++) xnLoadLooksForget(&s->r[i]); }
// Every finished picture once (see xnLoadLooksFeed). Returns the level from now on; it moves by one at most.
static inline int xnLoadStepsFeed(XnLoadSteps *s, uint32_t gpu_us, uint32_t pass_us) {
  const int l = s->level;
  int to = l;
  if (l < s->n && xnLoadLooksFeed(&s->r[l], gpu_us, pass_us)) to = l + 1;              // the next one
  else if (l > 0 && !xnLoadLooksFeed(&s->r[l - 1], gpu_us, pass_us)) to = l - 1;       // the last one back
  if (to == l) return l;
  xnLoadStepsForget(s);
  if (to < s->n) s->r[to].since_us = 0;       // no second change right behind the first, in either direction
  s->level = to;
  return to;
}
