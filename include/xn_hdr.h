// HDR output, XNATIVE_HDR=1 (the launcher's setting hdr). Off by default; off, only xnHdrAnswer below is used, to say no.
// On, and if the screen has headroom above white:
// 1. xnWindowCreate makes the window's layer extended sRGB in half floats, with extended range.
// 2. The game's question XDisplayTryEnableHdrMode is answered "enabled" with the brightest value to aim for.
// 3. The game then hands PresentX a scene plane in HDR10 (colour space 12) and its menus and HUD as a usual sRGB plane, in either order. The bridge
// puts the scene plane first and marks the present EXEC_PRESENT2_HDR10.
// 4. comp2d / comp2d_pair turn the scene plane into the layer's values (exec_hdr_core.h), then blend the HUD over it.
// Frame generation works on the scene plane's own PQ values, in half floats.
// XNATIVE_HDR_PAPER_WHITE (optional, 80..500, 203 unless set): how many nits of the game are as bright as white elsewhere on the screen. Smaller =
// brighter picture. While it runs, in a control script: set HDR_PAPER 150
#ifndef XN_HDR_H
#define XN_HDR_H
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#define XN_HDR_CORE(...) __VA_ARGS__
#include "../src/exec/exec_hdr_core.h"
#undef XN_HDR_CORE

enum { XN_HDR_CS_HDR10 = 12u };   // DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, the plane's color_space in PresentX

static inline int xnHdrAsked(const char *v) { return v && v[0] == '1' && !v[1]; }

// A number of nits from a variable, held to lo..hi; `usual` if it is unset or no number.
static inline float xnHdrNits(const char *v, float lo, float hi, float usual) {
  char *end = NULL;
  const float n = v && *v ? strtof(v, &end) : 0.0f;
  if (!end || end == v || *end || !isfinite(n)) return usual;
  return n < lo ? lo : n > hi ? hi : n;
}
static inline uint32_t xnHdrPaperStart(const char *v) { return (uint32_t)(xnHdrNits(v, 80.0f, 500.0f, 203.0f) + 0.5f); }

enum { XN_HDR_GAMMA = 230u };   // percent: the gamma of the screen the game's picture is meant for (exec_hdr_core.h says why). Smaller = darker shadows; 0 = its light exactly
// White and gamma in the one number the kernels get. Never 0 or 1, which mean other things there.
static inline uint32_t xnHdrWord(uint32_t paper, uint32_t gamma) { return (paper & 0xffffu) | gamma << 16; }

// What the game is told to aim for. headroom: the most the screen can ever do, in multiples of white
// (maximumPotentialExtendedDynamicRangeColorComponentValue). The momentary headroom is no use here: macOS raises it only
// once something bright is on the screen. 1000 nits is what HDR pictures are usually made for.
static inline float xnHdrPeak(double headroom, uint32_t paper) {
  float can = (float)(headroom * (double)paper);
  if (!(can > 200.0f)) can = 200.0f;
  return can < 1000.0f ? can : 1000.0f;
}

// The answer to XDisplayTryEnableHdrMode: 1 enabled, 2 disabled (told: nits, 0 = HDR off), and what goes to the game's
// structure, which is these three floats. Both answers write exactly this much: what lies behind it is the game's own.
typedef struct { float least, most, most_whole; } XnHdrInfo;   // nits; most_whole: over the whole screen
static inline uint32_t xnHdrAnswer(float told, XnHdrInfo *info) {
  const int on = told > 0.0f;
  info->least = on ? 0.001f : 0.0f;
  info->most = info->most_whole = on ? told : 0.0f;
  return on ? 1u : 2u;
}

// Which of the presented planes is the HDR10 scene; -1: none. Neither order nor size tells it.
static inline int xnHdrScenePlane(const uint32_t *color_space, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) if (color_space[i] == XN_HDR_CS_HDR10) return (int)i;
  return -1;
}

// One HDR10 pixel to the layer's extended sRGB values: what comp_pq_to_edr does on the GPU.
static inline void xnHdrPixel(const float pq[3], uint32_t word, float out[3]) {
  const float white = (float)(word & 0xffffu), gamma = (float)(word >> 16) / 100.0f;
  const float r = xnPqNits(pq[0]) / white, g = xnPqNits(pq[1]) / white, b = xnPqNits(pq[2]) / white;
  out[0] = xnHdrOut(xnHdrRed(r, g, b), gamma);
  out[1] = xnHdrOut(xnHdrGreen(r, g, b), gamma);
  out[2] = xnHdrOut(xnHdrBlue(r, g, b), gamma);
}

#ifdef __cplusplus
extern "C" {
#endif
extern uint32_t g_xn_hdr_paper;   // nits of white now; 0 until the first HDR picture asks for it. exec_metal.m
#ifdef __cplusplus
}
#endif
#endif
