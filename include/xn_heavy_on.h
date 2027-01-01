// xn_heavy_on.h: is XNATIVE_HEAVY=1? Off by default. It switches on the table in xn_heavy.h, the fast ray walks of kXnRtBranch (xn_rt_shaders.h) and the lines of slot_facts.tsv and text_facts.tsv behind their
// "# only with XNATIVE_HEAVY=1", so that a game without it plays what version 73 played.
#pragma once
#include <stdlib.h>
static inline int xnCloudHelpOn(void) {
  static _Atomic int on = -1;
  int v = on;
  if (v < 0) { const char *t = getenv("XNATIVE_CLOUD_HELP"); on = v = t && t[0] == '1' && !t[1]; }
  return v;
}
static inline int xnHeavyOn(void) {
  static _Atomic int on = -1;
  int v = on;
  if (v < 0) { const char *t = getenv("XNATIVE_HEAVY"); on = v = t && atoi(t) > 0; }
  return v;
}
