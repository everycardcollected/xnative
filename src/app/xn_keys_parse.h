// Scripted --keys "frame:TOKEN:dur,..." parser/evaluator (digital + analog RT/LT/LX/LY/RX/RY). Pure C, shared between xnative_run.m and unit tests.
#ifndef XNATIVE_XN_KEYS_PARSE_H
#define XNATIVE_XN_KEYS_PARSE_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "xnative_gameinput.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_KEY_AXIS_NONE = 0,
  XN_KEY_AXIS_RT   = 1,
  XN_KEY_AXIS_LT   = 2,
  XN_KEY_AXIS_LX   = 3,
  XN_KEY_AXIS_LY   = 4,
  XN_KEY_AXIS_RX   = 5,
  XN_KEY_AXIS_RY   = 6,
};

typedef struct {
  uint64_t start_frame;
  uint64_t end_frame;
  uint32_t button_mask;
  uint8_t  axis;
  float    axis_val;
} XnKeyEvent;

static inline float xn_keys_clampf(float v, float lo, float hi) {
  if (!(v == v)) return 0.0f; // NaN guard
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t xnKeysParseBtnName(const char *s) {
  if (!s) return 0;
  if (strcasecmp(s, "A") == 0) return GameInputGamepadA;
  if (strcasecmp(s, "B") == 0) return GameInputGamepadB;
  if (strcasecmp(s, "X") == 0) return GameInputGamepadX;
  if (strcasecmp(s, "Y") == 0) return GameInputGamepadY;
  if (strcasecmp(s, "UP") == 0) return GameInputGamepadDPadUp;
  if (strcasecmp(s, "DOWN") == 0) return GameInputGamepadDPadDown;
  if (strcasecmp(s, "LEFT") == 0) return GameInputGamepadDPadLeft;
  if (strcasecmp(s, "RIGHT") == 0) return GameInputGamepadDPadRight;
  if (strcasecmp(s, "MENU") == 0 || strcasecmp(s, "START") == 0) return GameInputGamepadMenu;
  if (strcasecmp(s, "VIEW") == 0 || strcasecmp(s, "BACK") == 0) return GameInputGamepadView;
  if (strcasecmp(s, "LB") == 0) return GameInputGamepadLeftShoulder;
  if (strcasecmp(s, "RB") == 0) return GameInputGamepadRightShoulder;
  return 0;
}

static inline int xnKeysParseToken(const char *s, uint32_t *out_mask, uint8_t *out_axis, float *out_val) {
  if (out_mask) *out_mask = 0u;
  if (out_axis) *out_axis = XN_KEY_AXIS_NONE;
  if (out_val) *out_val = 0.0f;
  if (!s || !*s) return 0;
  uint32_t mask = xnKeysParseBtnName(s);
  if (mask) {
    if (out_mask) *out_mask = mask;
    return 1;
  }
  const char *eq = strchr(s, '=');
  char name[16] = {0};
  size_t nlen = eq ? (size_t)(eq - s) : strlen(s);
  if (nlen == 0 || nlen >= sizeof name) return 0;
  memcpy(name, s, nlen);
  name[nlen] = '\0';

  float val = 0.0f;
  int has_val = 0;
  if (eq) {
    char *endp = NULL;
    val = strtof(eq + 1, &endp);
    if (!endp || endp == eq + 1 || *endp != '\0' || !isfinite(val)) return 0;
    has_val = 1;
  }

  uint8_t axis = XN_KEY_AXIS_NONE;
  int is_trigger = 0;
  float def_val = 1.0f;
  if (strcasecmp(name, "RT") == 0) { axis = XN_KEY_AXIS_RT; is_trigger = 1; def_val = 1.0f; }
  else if (strcasecmp(name, "LT") == 0) { axis = XN_KEY_AXIS_LT; is_trigger = 1; def_val = 1.0f; }
  else if (strcasecmp(name, "LX+") == 0) { axis = XN_KEY_AXIS_LX; def_val = 1.0f; }
  else if (strcasecmp(name, "LX-") == 0) { axis = XN_KEY_AXIS_LX; def_val = -1.0f; }
  else if (strcasecmp(name, "LX") == 0 && has_val) { axis = XN_KEY_AXIS_LX; }
  else if (strcasecmp(name, "LY+") == 0) { axis = XN_KEY_AXIS_LY; def_val = 1.0f; }
  else if (strcasecmp(name, "LY-") == 0) { axis = XN_KEY_AXIS_LY; def_val = -1.0f; }
  else if (strcasecmp(name, "LY") == 0 && has_val) { axis = XN_KEY_AXIS_LY; }
  else if (strcasecmp(name, "RX+") == 0) { axis = XN_KEY_AXIS_RX; def_val = 1.0f; }
  else if (strcasecmp(name, "RX-") == 0) { axis = XN_KEY_AXIS_RX; def_val = -1.0f; }
  else if (strcasecmp(name, "RX") == 0 && has_val) { axis = XN_KEY_AXIS_RX; }
  else if (strcasecmp(name, "RY+") == 0) { axis = XN_KEY_AXIS_RY; def_val = 1.0f; }
  else if (strcasecmp(name, "RY-") == 0) { axis = XN_KEY_AXIS_RY; def_val = -1.0f; }
  else if (strcasecmp(name, "RY") == 0 && has_val) { axis = XN_KEY_AXIS_RY; }
  else return 0;

  float fv = has_val ? val : def_val;
  fv = is_trigger ? xn_keys_clampf(fv, 0.0f, 1.0f) : xn_keys_clampf(fv, -1.0f, 1.0f);
  if (out_axis) *out_axis = axis;
  if (out_val) *out_val = fv;
  return 1;
}

static inline void xnKeysParseSpec(const char *spec, XnKeyEvent *out, uint32_t cap, uint32_t *io_count) {
  if (!spec || !*spec || !out || !io_count) return;
  char buf[2048];
  snprintf(buf, sizeof buf, "%s", spec);
  char *save = NULL;
  for (char *tok = strtok_r(buf, ",", &save); tok && *io_count < cap; tok = strtok_r(NULL, ",", &save)) {
    unsigned long long f = 0, dur = 12;
    char btn[32] = {0};
    if (sscanf(tok, "%llu:%31[^:]:%llu", &f, btn, &dur) >= 2) {
      uint32_t mask = 0;
      uint8_t axis = XN_KEY_AXIS_NONE;
      float val = 0.0f;
      if (xnKeysParseToken(btn, &mask, &axis, &val)) {
        XnKeyEvent *e = &out[(*io_count)++];
        e->start_frame = f;
        e->end_frame = f + (dur ? dur : 1);
        e->button_mask = mask;
        e->axis = axis;
        e->axis_val = val;
      }
    }
  }
}

static inline void xnKeysEvalFrame(const XnKeyEvent *ev, uint32_t n, uint64_t fno,
                                   uint32_t *io_mask, float *io_lx, float *io_ly,
                                   float *io_rx, float *io_ry, float *io_lt, float *io_rt) {
  if (!ev || !n) return;
  for (uint32_t i = 0; i < n; i++) {
    if (fno < ev[i].start_frame || fno >= ev[i].end_frame) continue;
    if (io_mask) *io_mask |= ev[i].button_mask;
    switch (ev[i].axis) {
      case XN_KEY_AXIS_RT: if (io_rt && ev[i].axis_val > *io_rt) *io_rt = xn_keys_clampf(ev[i].axis_val, 0.0f, 1.0f); break;
      case XN_KEY_AXIS_LT: if (io_lt && ev[i].axis_val > *io_lt) *io_lt = xn_keys_clampf(ev[i].axis_val, 0.0f, 1.0f); break;
      case XN_KEY_AXIS_LX: if (io_lx) *io_lx = xn_keys_clampf(*io_lx + ev[i].axis_val, -1.0f, 1.0f); break;
      case XN_KEY_AXIS_LY: if (io_ly) *io_ly = xn_keys_clampf(*io_ly + ev[i].axis_val, -1.0f, 1.0f); break;
      case XN_KEY_AXIS_RX: if (io_rx) *io_rx = xn_keys_clampf(*io_rx + ev[i].axis_val, -1.0f, 1.0f); break;
      case XN_KEY_AXIS_RY: if (io_ry) *io_ry = xn_keys_clampf(*io_ry + ev[i].axis_val, -1.0f, 1.0f); break;
      default: break;
    }
  }
}

#ifdef __cplusplus
}
#endif

#endif
