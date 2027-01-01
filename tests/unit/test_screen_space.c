// SPDX-License-Identifier: GPL-3.0-or-later
// DARK_LIFT (src/app/xn_screen_space.h): the curve, the profile made of it, and what CoreGraphics makes of the profile. CPU only.
#include "xn_screen_space.h"
#include <stdio.h>
static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static bool shown(CGColorSpaceRef from, CGColorSpaceRef srgb, const CGFloat rgb[3], double out[3]) {
  const CGFloat in[4] = {rgb[0], rgb[1], rgb[2], 1};
  CGColorRef a = CGColorCreate(from, in), b = a ? CGColorCreateCopyByMatchingToColorSpace(srgb, kCGRenderingIntentRelativeColorimetric, a, NULL) : NULL;
  if (b) for (int i = 0; i < 3; i++) out[i] = CGColorGetComponents(b)[i];
  CGColorRelease(a);
  const bool ok = b != NULL;
  CGColorRelease(b);
  return ok;
}

int main(void) {
  // strictly rising, never darker than the game, and in the dark tones each level lighter than the one before (from 0.385 up 3 lies a step of 255 below 2)
  for (uint32_t lift = 0; lift <= XN_LIFT_MOST; lift++) {
    CHECK(xnDarkLift(lift, 0) == 0 && xnDarkLift(lift, 1) == 1);
    for (int i = 1; i <= 65535; i++) {
      const double v = i / 65535.0, f = xnDarkLift(lift, v);
      if (f <= xnDarkLift(lift, (i - 1) / 65535.0) || (lift ? f < v : f != v) || (lift && v <= 0.38 && f < xnDarkLift(lift - 1, v))) { printf("level %u is wrong at %d\n", lift, i); fails++; break; }
    }
  }
  CHECK(xnDarkLift(XN_LIFT_MOST + 1, 0.25) == 0.25);

  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB), plain = xnScreenSpace(0, 0);
  CFStringRef name = plain ? CGColorSpaceCopyName(plain) : NULL;
  CHECK(name && CFEqual(name, kCGColorSpaceSRGB) && CFEqual(plain, srgb));
  if (name) CFRelease(name);
  CGColorSpaceRelease(plain);

  static const int codes[] = {0, 4, 8, 16, 32, 64, 128, 192, 255};
  for (uint32_t lift = 1; lift <= XN_LIFT_MOST; lift++) {
    CGColorSpaceRef cs = xnScreenSpace(0, lift), both = xnScreenSpace(24, lift);
    CHECK(cs && both && CGColorSpaceGetModel(cs) == kCGColorSpaceModelRGB && CGColorSpaceGetNumberOfComponents(cs) == 3);
    if (!cs || !both) continue;
    CHECK(CFEqual(cs, both));   // it wins over SCREEN_GAMMA
    printf("level %u:", lift);
    for (unsigned i = 0; i < sizeof codes / sizeof *codes; i++) {
      const double v = codes[i] / 255.0, want = 255 * xnDarkLift(lift, v);
      const CGFloat grey[3] = {v, v, v};
      double got[3] = {-1, -1, -1};
      CHECK(shown(cs, srgb, grey, got));
      printf(" %d->%.1f (%.1f)", codes[i], 255 * got[1], want);
      for (int c = 0; c < 3; c++) CHECK(fabs(255 * got[c] - want) <= 1.0);
    }
    printf("\n");
    for (int c = 0; c < 3; c++) {   // full red, green and blue stay what they are
      CGFloat one[3] = {0, 0, 0};
      double got[3] = {-1, -1, -1};
      one[c] = 1;
      CHECK(shown(cs, srgb, one, got));
      for (int j = 0; j < 3; j++) CHECK(fabs(255 * (got[j] - one[j])) <= 1.5);
    }
    CGColorSpaceRelease(cs); CGColorSpaceRelease(both);
  }
  CGColorSpaceRelease(srgb);
  printf(fails ? "%d faults\n" : "screen space: ok\n", fails);
  return fails != 0;
}
