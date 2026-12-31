// XNATIVE_MATCH_WINMAC plays our own faster shaders over the pack and allows shortcuts that can change the picture.
// Fading objects can appear at once, distant car lights stay thin and a glow can show through a wall.
// The shader folder supplies a corrected light probe shader because the one in the pack can miss walls.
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
// The folder with the match mode's shaders in `dir`, or 0. XNATIVE_MATCH_SHADERS may name up to three, with commas between them: SHADER_ALT 1, 2 and 3 (xn_shader_alt.inc).
static inline int xnMatchShaders(char *dir, size_t cap) {
  const char *m = getenv("XNATIVE_MATCH_SHADERS"); char root[900]; dir[0] = 0;
  if (!xnMatchWinMac() || getenv("XNATIVE_SHADER_ALT") || getenv("XNATIVE_SHADER_ALT_LIVE")) return 0;
  if (m) snprintf(dir, cap, "%s", m); else if (xnRepoRoot(root, sizeof root)) {
    snprintf(dir, cap, "%s/data/shader-packs/match_8_helpers", root);
    if (access(dir, R_OK)) snprintf(dir, cap, "%s/data/shader-packs/match_7_light", root);
    if (access(dir, R_OK)) snprintf(dir, cap, "%s/data/shader-packs/match_6_clouds", root);
    if (access(dir, R_OK)) snprintf(dir, cap, "%s/data/shader-packs/match_5_sun", root);
  }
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
