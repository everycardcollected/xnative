// XNATIVE_MATCH_WINMAC allows shortcuts that can change the picture.
#ifndef XN_MATCH_H
#define XN_MATCH_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "xn_repo_paths.h"
static inline int xnMatchWinMac(void) { const char *v = getenv("XNATIVE_MATCH_WINMAC"); return v && atoi(v) > 0; }
// The start value of a switch: its own variable, else what the match mode wants, else the usual value.
static inline uint32_t xnMatchStart(const char *name, uint32_t match, uint32_t usual, uint32_t most) {
  const char *v = getenv(name);
  if (v && *v) { const long n = strtol(v, NULL, 10); return n < 0 ? 0u : n > (long)most ? most : (uint32_t)n; }
  return xnMatchWinMac() ? match : usual;
}
// An explicit match folder can supply copies for timed shader swaps.
static inline int xnMatchShaders(char *dir, size_t cap) {
  const char *m = getenv("XNATIVE_MATCH_SHADERS"); dir[0] = 0;
  if (!m || !xnMatchWinMac() || getenv("XNATIVE_SHADER_ALT") || getenv("XNATIVE_SHADER_ALT_LIVE")) return 0;
  snprintf(dir, cap, "%s", m);
  char first[1024]; snprintf(first, sizeof first, "%s", dir); first[strcspn(first, ",")] = 0;
  return first[0] && access(first, R_OK) == 0;
}
// The folder with the shaders of the menu's row "Power lines" (xn_shader_alt.inc), or 0. In both modes: the row is off until someone chooses it.
static inline int xnWireShaders(char *dir, size_t cap) {
  const char *m = getenv("XNATIVE_WIRE_SHADERS"); char root[900]; dir[0] = 0;
  if (m) snprintf(dir, cap, "%s", m); else if (xnRepoRoot(root, sizeof root)) snprintf(dir, cap, "%s/data/shader-packs/wires_2", root);
  return dir[0] && access(dir, R_OK) == 0;
}
// The same for the menu's row "Smooth road near cars".
static inline int xnRoadShaders(char *dir, size_t cap) {
  const char *m = getenv("XNATIVE_ROAD_SHADERS"); char root[900]; dir[0] = 0;
  if (m) snprintf(dir, cap, "%s", m); else if (xnRepoRoot(root, sizeof root)) snprintf(dir, cap, "%s/data/shader-packs/smooth_road_2", root);
  return dir[0] && access(dir, R_OK) == 0;
}
#endif
