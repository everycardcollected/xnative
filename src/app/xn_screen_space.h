// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef XN_SCREEN_SPACE_H
#define XN_SCREEN_SPACE_H
// The colour space the finished picture is labelled with. macOS reads our numbers by it, so a label with another curve shows the same pixels lighter or
// darker, without work of ours. Only for the picture without HDR.
#include <CoreGraphics/CoreGraphics.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifndef XN_SS_PLANT
#define XN_SS_PLANT 0   // planted faults for the unit test
#endif
enum { XN_LIFT_MOST = 3, XN_LIFT_POINTS = 4096, XN_LIFT_TAGS = 9, XN_LIFT_CURVE = 12 + 2 * XN_LIFT_POINTS,
       XN_LIFT_BYTES = 128 + 4 + 12 * XN_LIFT_TAGS + 104 + 24 + 4 * 20 + XN_LIFT_CURVE };

static inline double xnSrgbToLinear(double v) { return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
// DARK_LIFT: the sRGB value that v is shown as. Black and white stay, the dark tones come up, and no two tones change places.
static inline double xnDarkLift(uint32_t lift, double v) {
  static const double k[XN_LIFT_MOST + 1] = {0, 0.8, 1.6, 2.6}, n[XN_LIFT_MOST + 1] = {1, 5, 5, 6};
  if (!lift || lift > XN_LIFT_MOST) return v;
  return v * (1 + k[lift] * pow(1 - v, XN_SS_PLANT == 1 ? 1 : n[lift]));
}

static inline uint8_t *xnIcc32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; return p + 4; }
static inline uint8_t *xnIccName(uint8_t *p, const char *four) { memcpy(p, four, 4); return p + 4; }
// An ICC 2.1 profile of a screen with the primaries of sRGB (adapted to D50, as ICC wants them) and the lifted curve, the same for all three colours.
static inline void xnDarkLiftProfile(uint32_t lift, uint8_t out[XN_LIFT_BYTES]) {
  static const char *const names[XN_LIFT_TAGS] = {"desc", "cprt", "wtpt", "rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC"};
  static const double xyz[4][3] = {{0.9642, 1, 0.8249}, {0.43607, 0.22249, 0.01392}, {0.38515, 0.71687, 0.09708}, {0.14307, 0.06061, 0.71410}};
  static const char text[] = "xnative dark areas";
  memset(out, 0, XN_LIFT_BYTES);
  xnIcc32(out, XN_LIFT_BYTES);
  xnIcc32(out + 8, 0x02100000u);
  xnIccName(xnIccName(xnIccName(out + 12, "mntr"), "RGB "), "XYZ ");
  out[24] = 0x07; out[25] = 0xea; out[27] = 12; out[29] = 31;   // made on 31 Dec 2026
  xnIccName(out + 36, "acsp");
  for (int i = 0; i < 3; i++) xnIcc32(out + 68 + 4 * i, (uint32_t)lround(xyz[0][i] * 65536));
  uint32_t at = 128 + 4 + 12 * XN_LIFT_TAGS;
  uint8_t *tag = xnIcc32(out + 128, XN_LIFT_TAGS);
  for (int t = 0; t < XN_LIFT_TAGS; t++) {
    const uint32_t size = t == 0 ? 104 : t == 1 ? 24 : t < 6 ? 20 : XN_LIFT_CURVE;
    tag = xnIcc32(xnIcc32(xnIccName(tag, names[t]), at), size);
    if (t > 6) continue;   // all three colours use the one curve
    uint8_t *p = out + at;
    if (t == 0) { xnIccName(p, "desc"); xnIcc32(p + 8, sizeof text); memcpy(p + 12, text, sizeof text); }
    else if (t == 1) { xnIccName(p, "text"); memcpy(p + 8, "No copyright", 13); }
    else if (t < 6) { xnIccName(p, "XYZ "); for (int i = 0; i < 3; i++) xnIcc32(p + 8 + 4 * i, (uint32_t)lround(xyz[t - 2][i] * 65536)); }
    else {
      xnIccName(p, "curv"); xnIcc32(p + 8, XN_LIFT_POINTS);
      for (uint32_t i = 0; i < XN_LIFT_POINTS; i++) {
        const double f = xnDarkLift(lift, i / (XN_LIFT_POINTS - 1.0));
        const uint32_t v = (uint32_t)lround((XN_SS_PLANT == 2 ? f : xnSrgbToLinear(f)) * 65535);
        p[12 + 2 * i] = (uint8_t)(v >> 8); p[13 + 2 * i] = (uint8_t)v;
      }
    }
    if (t != 6) at += size;
  }
}

// gamma: SCREEN_GAMMA, in tenths. lift: DARK_LIFT, which wins. Both 0: plain sRGB. The caller releases it; NULL when macOS does not take it.
static inline CGColorSpaceRef xnScreenSpace(uint32_t gamma, uint32_t lift) {
  if (lift || XN_SS_PLANT == 3) {
    uint8_t icc[XN_LIFT_BYTES];
    xnDarkLiftProfile(lift, icc);
    CFDataRef data = CFDataCreate(NULL, icc, sizeof icc);
    CGColorSpaceRef cs = data ? CGColorSpaceCreateWithICCData(data) : NULL;
    if (data) CFRelease(data);
    return cs;
  }
  if (!gamma) return CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  const CGFloat g = gamma / 10.0, white[3] = {0.9505, 1.0, 1.0890}, black[3] = {0, 0, 0}, gam[3] = {g, g, g};
  const CGFloat to_xyz[9] = {0.4124, 0.2126, 0.0193, 0.3576, 0.7152, 0.1192, 0.1805, 0.0722, 0.9505};   // the primaries of sRGB: colours keep their hue
  return CGColorSpaceCreateCalibratedRGB(white, black, gam, to_xyz);
}
#endif
