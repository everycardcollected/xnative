// Match mode uses shorter versions of these shaders, which interpolate their inputs by hand.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "xn_match.h"

static const uint64_t kXnShortPixels[] = {
  0x5e7f8c1ada047621ull, 0x523bc585632da9d1ull, 0x06eb3949ec089f57ull, 0x0a515621d8091ca0ull,
  0x13228904367606d7ull, 0x21b4644c0debe3faull, 0x41fa8ac1d6a6f9dbull, 0x460ed92663e31b87ull,
  0x48e3aab01f501ae3ull, 0x4a456c7c20975b8aull, 0x5818d5a50f5cc435ull, 0x5938857185135458ull,
  0x6698faa22df4bf80ull, 0x68ba243f3121dce8ull, 0x6a3e0b1609c52f98ull, 0x8097d891c7ea8b42ull,
  0x8158fa68bb819a63ull, 0x92ac8136b1ae14e7ull, 0x9497aa3b22149b54ull, 0x98791f5309adde3aull,
  0x9a9e041a13f9d1d7ull, 0xaf59a414a77ec6d3ull, 0xc5067d30d4f4d26cull, 0xd42d12403820198full,
  0xd84425631f198027ull, 0xe16b44937b194a02ull, 0xf5ac38f0b06bbfb9ull, 0x63837d69223ba7ddull,
  0x706b1dc23d46e692ull, 0xa7562f6ec392ac8cull, 0x8165c0abf49bc5f7ull, 0x6739a82169e0ec63ull,
};

// The shorter ground shaders can round colors differently.
static const uint64_t kXnShortGround[] = { 0x36b6d36b2fd86e8dull, 0x4add8b780a50ba6full };

static const uint64_t kXnShortMore[] = {
  0x2b13136daba4b2e8ull, 0x33eb26740ebed0d2ull, 0x364bd1c801323eeaull, 0x55f764c36f87e6d3ull,
  0x5a81a59db6c631faull, 0x640e201493935934ull, 0x6fdb49e52e14d0d2ull, 0xde3151d80e93be9bull,
};

// The distant tree shader caps its depth at the surface depth so hidden pixels can be skipped.
static const uint64_t kXnShortFar[] = { 0x8d865fbe5389586cull };
static const uint64_t kXnShortBurnt[] = { 0xcc69d310752250e6ull };

// The packed plant shaders use half precision for changes in normals.
static const uint64_t kXnShortPlants[] = { 0x80c841b31ead9143ull, 0xbe8687af0f39770bull, 0xb160ee7b7ef6fb9cull, 0x119f630760ee6b20ull };

// The second list adds two more shaders at level two.
static const uint64_t kXnShortEvening[] = { 0x6087f1d07dfa9ed8ull, 0x0618915de75826a1ull, 0xb790c09794f2e20bull };
static const uint64_t kXnShortEveningMore[] = { 0x98e6d750cda28995ull, 0x507616658a4d6a9dull };

// Level two adds terrain shaders with larger rounding differences.
static const uint64_t kXnShortLand[] = { 0x81670bef14380edbull, 0xe537730f6d792026ull, 0xec05215a0c554abdull };
static const uint64_t kXnShortLandMore[] = { 0xa05bfd25749d3756ull, 0x035a6cca83da6bf4ull };

// These plants never write a depth greater than the surface depth.
static const uint64_t kXnShortDepth[] = { 0x86aed3b59c5cabe0ull, 0xb5796eb79d53f437ull, 0x2360e365506741c9ull };

// Leaves in the shadow map never write a depth below the surface depth.
static const uint64_t kXnShortLeaves[] = { 0x9f94e1d6680f0770ull, 0x4cad5e9ca5945d62ull };
static const uint64_t kXnShortLeavesMore[] = { 0xf783b191e46ec563ull };

// Three of the slow roads that were still our Metal text. Fifteen were tried (31 December 2026, te-hand-6, te-time78-hand, on version 77 with XNATIVE_CONST_READS=1), inputs by hand, ms in the passes that draw them:
// 7d5947e4 -1.09 +-0.02 in the city street (seldom drawn, dear when it is), faffad9d -0.20 at dusk, -0.15 among plants, -0.16 in the city, f6c8ad11 -0.12 +-0.05 among plants. 311ad76f, 2670f1d5 and 5d8559f8 save
// nothing; ac9d0cd6, 933bd875 and 82a152fd save nothing in the city; 236f9ff5, d9a3f751, abd1f977, b2599f5e, f9c56ec2 and 06b39167 were not drawn in the timed game. XNATIVE_SHORT_ROADS: 0 (default) off,
// 1 with their inputs by hand (SHADER_PIXEL_FORM_HAND), 2 with the chip's (not for play: faffad9d is up to 18 degrees off in single pixels), 3 as 1 but faffad9d as before.
static const uint64_t kXnShortRoads[] = { 0x7d5947e45a9ab56aull, 0xf6c8ad118347e718ull, 0xfaffad9d031713dfull };
static inline int xnShortRoads(void) { const char *v = getenv("XNATIVE_SHORT_ROADS"); return v ? atoi(v) : 0; }
static inline int xnShortRoad(uint64_t guest) {
  for (unsigned i = 0; i < sizeof kXnShortRoads / sizeof *kXnShortRoads; i++) if (kXnShortRoads[i] == guest) { const int v = xnShortRoads(); return v == 3 ? i != 2u : v; }
  return 0;
}

static inline int xnShortPixels(void) { return xnMatchStart("XNATIVE_SHORT_PIXELS", 1u, 0u, 1u) != 0u; }
static inline int xnShortGround(void) { const char *v = getenv("XNATIVE_SHORT_GROUND"); return !v || strcmp(v, "0") != 0; }
static inline int xnShortMore(void) { const char *v = getenv("XNATIVE_SHORT_MORE"); return !v || strcmp(v, "0") != 0; }
static inline int xnShortFar(void) { const char *v = getenv("XNATIVE_SHORT_FAR"); return !v || strcmp(v, "0") != 0; }
static inline int xnShortBurnt(void) { const char *v = getenv("XNATIVE_SHORT_BURNT"); return !v || strcmp(v, "0") != 0; }
static inline int xnShortPlants(void) { const char *v = getenv("XNATIVE_SHORT_PLANTS"); return !v || strcmp(v, "0") != 0; }
static inline int xnShortEvening(void) { const char *v = getenv("XNATIVE_SHORT_EVENING"); return !v || !*v ? 1 : atoi(v); }
static inline int xnShortLand(void) { const char *v = getenv("XNATIVE_SHORT_LAND"); return v ? atoi(v) : 0; }
static inline int xnShortDepth(void) { const char *v = getenv("XNATIVE_SHORT_DEPTH"); return v ? atoi(v) : 0; }
static inline int xnShortLeaves(void) { const char *v = getenv("XNATIVE_SHORT_LEAVES"); return v ? atoi(v) : 0; }
static inline int xnShortPixel(uint64_t guest) {
  if (xnShortRoad(guest) > 0) return 1;
  for (unsigned i = 0; i < sizeof kXnShortLeaves / sizeof *kXnShortLeaves; i++) if (kXnShortLeaves[i] == guest) return xnShortLeaves() > 0;
  for (unsigned i = 0; i < sizeof kXnShortLeavesMore / sizeof *kXnShortLeavesMore; i++) if (kXnShortLeavesMore[i] == guest && xnShortLeaves() > 1) return 1;
  for (unsigned i = 0; i < sizeof kXnShortDepth / sizeof *kXnShortDepth; i++) if (kXnShortDepth[i] == guest) return xnShortDepth() > 0;
  for (unsigned i = 0; i < sizeof kXnShortLand / sizeof *kXnShortLand; i++) if (kXnShortLand[i] == guest) return xnShortLand() > 0;
  for (unsigned i = 0; i < sizeof kXnShortLandMore / sizeof *kXnShortLandMore; i++) if (kXnShortLandMore[i] == guest) return xnShortLand() == 2 || (xnShortLand() == 3 && i == 1);
  for (unsigned i = 0; i < sizeof kXnShortEvening / sizeof *kXnShortEvening; i++) if (kXnShortEvening[i] == guest) return xnShortEvening() > 0;
  for (unsigned i = 0; i < sizeof kXnShortEveningMore / sizeof *kXnShortEveningMore; i++) if (kXnShortEveningMore[i] == guest) return xnShortEvening() > 1;
  for (unsigned i = 0; i < sizeof kXnShortPlants / sizeof *kXnShortPlants; i++) if (kXnShortPlants[i] == guest) return xnShortPlants();
  if (guest == kXnShortFar[0]) return xnShortFar();
  if (guest == kXnShortBurnt[0]) return xnShortBurnt();
  for (unsigned i = 0; i < sizeof kXnShortMore / sizeof *kXnShortMore; i++) if (kXnShortMore[i] == guest && xnShortMore()) return 1;   // off: the match list below decides, as before
  for (unsigned i = 0; i < sizeof kXnShortGround / sizeof *kXnShortGround; i++) if (kXnShortGround[i] == guest) return xnShortGround();
  for (unsigned i = 0; i < sizeof kXnShortPixels / sizeof *kXnShortPixels; i++) if (kXnShortPixels[i] == guest) return xnShortPixels();
  return 0;
}
// Short forms whose inputs come from the program's own two steps again, not from the chip's interpolation (SHADER_PIXEL_FORM_HAND). Both drawn in one frame beside our Metal text without fast maths
// (te-look-9, te-hand-1, 31 December 2026): by hand they stay with that text up to rounding; with the chip's inputs up to 0.4% of the normals are over 1 degree off, the worst by 118.
// XNATIVE_SHORT_HAND=1: these, where their short form is on. 0 (default): as before.
static const uint64_t kXnShortHand[] = {
  0x0618915de75826a1ull, 0x81670bef14380edbull, 0xe537730f6d792026ull, 0xec05215a0c554abdull, 0x6087f1d07dfa9ed8ull, 0xb160ee7b7ef6fb9cull, 0x035a6cca83da6bf4ull, 0xa05bfd25749d3756ull, 0xf783b191e46ec563ull,
  0x8097d891c7ea8b42ull, 0x41fa8ac1d6a6f9dbull,   // te-split-1, 31 December 2026: in their own passes +0.021 +-0.016 ms on the hill, -0.019 +-0.051 in the city
};
static inline int xnShortHand(uint64_t guest) {
  if (xnShortRoad(guest) > 0) return xnShortRoad(guest) == 1;
  const char *v = getenv("XNATIVE_SHORT_HAND");
  if (!v || atoi(v) <= 0 || !xnShortPixel(guest)) return 0;
  for (unsigned i = 0; i < sizeof kXnShortHand / sizeof *kXnShortHand; i++) if (kXnShortHand[i] == guest) return 1;
  return 0;
}
