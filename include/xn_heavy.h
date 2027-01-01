// XNATIVE_HEAVY selects passes only for shaders whose hash, length and digest match.
// XNATIVE_HEAVY_NOT skips rows by the first eight digits of their hashes.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shader.h"
#include "xn_heavy_on.h"
typedef struct {
  uint64_t id, sha;       // hash of the game's code; first 8 bytes of its SHA-256
  uint32_t bytes;         // length of the game's code
  uint8_t stage;
  uint32_t opts, forms;
  uint32_t facts;
} XnHeavy;
// Use the second form only when it is ready and the buffers meet every requirement in the table.
enum { XN_HEAVY_FACTS = SHADER_FORM_RT_STATED };   // the passes that rest on form_facts.tsv
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"   // most rows end before facts
static const XnHeavy kXnHeavy[] = {   // in order of the id
  {0x0123c9553353bddbull, 0x625edd7eb5982f3aull, 9980, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_TEXT},
  {0x0a7f019b4a473adfull, 0x727f287eb05d4f0dull, 6436, SHADER_STAGE_COMPUTE, SHADER_OPT_ONE_LANE | SHADER_OPT_PLAIN_MUL | SHADER_OPT_FORMAT_TABLE, 0},
  {0x0a996e183a0695e6ull, 0x8d02ef344f64ced8ull, 11260, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x12eeb1144e0f2c67ull, 0x7ae2618db7112014ull, 7888, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RCP},
  {0x15546cd6b0b8be27ull, 0xab873d1f28186e0eull, 61564, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_OWN},
  {0x18a7fa33f0483ed0ull, 0x44b663425c78a3d9ull, 11192, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST},
  {0x19305c23ea1aba1dull, 0x3cc36a6c4fc07385ull, 15024, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x1c860759cd539930ull, 0xfe22b7674b3c277full, 4460, SHADER_STAGE_COMPUTE, SHADER_OPT_ONE_LANE | SHADER_OPT_PLAIN_MUL | SHADER_OPT_FORMAT_TABLE, 0},
  {0x264c58073d49c934ull, 0x40d43392737fde82ull, 2312, SHADER_STAGE_COMPUTE, SHADER_OPT_ROUNDS | SHADER_OPT_PROVEN, 0},
  {0x276da6ef3ac9ac81ull, 0xe766ed86883dfae2ull, 14028, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x2f6b569e2d5bc92eull, 0xe6397c0d24b9f00dull, 14964, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x337729bd421114c0ull, 0x100f271195597875ull, 11964, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x3cf48ec5646830d2ull, 0xf71a0c03c8ed8913ull, 15076, SHADER_STAGE_MESH, SHADER_OPT_ALONE, 0},
  {0x3f3ccb17f6a37f03ull, 0x83a29e9f3e903674ull, 18460, SHADER_STAGE_MESH, SHADER_OPT_ALONE, 0},
  {0x3fa00465ccf80dbfull, 0x486f5dd0f3d5f646ull, 78880, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x44296406395575e3ull, 0x0002a7296b3c4686ull, 9976, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x462ec7020ab5b00aull, 0x3b6920fed5d4c15full, 5320, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ONLY_HIT, SHADER_FORM_RT_STATED},
  {0x468112bca16dde74ull, 0x04fb3cc597bad3f4ull, 8648, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x491a830291ac648dull, 0x3b375136e6171e34ull, 16444, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x4e0ef3bd6864cda7ull, 0xee98fc5fd5f73e11ull, 22076, SHADER_STAGE_COMPUTE, 0, 0, SHADER_FORM_RT_STATED},
  {0x5494e3e45f0bf0dbull, 0x4f1feba37aead767ull, 7840, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, SHADER_FORM_CONST},
  {0x6123cde44945402aull, 0x815eb148e9ef2cebull, 61884, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x6319bd65dcbf0ae5ull, 0x3fe0ed6fca420afdull, 10040, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x7998bb4ef911663bull, 0x7ac74a1575a11cfcull, 59832, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x7bab502958b34831ull, 0x458e1636f95a771full, 15072, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST},
  {0x83a693ff23fa3f0eull, 0x9f46bfdf326d5757ull, 14344, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x889268c6ef59962eull, 0x40136d6d98e19966ull, 65964, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0x952e06a1209ef3b5ull, 0x0683b22a46bfac7cull, 18656, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0x9b3b4265e8122ce7ull, 0x46e83e5586308594ull, 11368, SHADER_STAGE_COMPUTE, 0, 0, SHADER_FORM_RT_STATED},
  {0xa0ca56593b37d593ull, 0xfb8e97e04c164158ull, 23248, SHADER_STAGE_COMPUTE, 0, 0, SHADER_FORM_RT_STATED},
  {0xa15cbd782029d970ull, 0x3fd15e4c52854f1aull, 10876, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xa403e76ec4754f54ull, 0x715c944b5872d4f8ull, 14712, SHADER_STAGE_COMPUTE, 0, 0, SHADER_FORM_RT_STATED},
  {0xa893c749f18fa47aull, 0xa902033a3e321275ull, 13916, SHADER_STAGE_COMPUTE, 0, 0, SHADER_FORM_RT_STATED},
  {0xab71656851684a4dull, 0xdf39fe6ecd7373c3ull, 13628, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xbbcbacaebe2e06c0ull, 0x32d9d98788e70de6ull, 29740, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xbc992015478bf1caull, 0xf65481bbc5d02af9ull, 65076, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0xc44cdf54df105123ull, 0x5f37ad2e67b452e1ull, 3972, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xc6e7c24c4979fc23ull, 0x5c6210acd4224aa0ull, 16964, SHADER_STAGE_PIXEL, SHADER_OPT_JOIN_MANY, 0},
  {0xcdd3aa13383adf3eull, 0xf1e47dde8de57119ull, 13852, SHADER_STAGE_MESH, SHADER_OPT_ALONE, 0},
  {0xd31b2a126eab1bd7ull, 0x6247ee64c925b874ull, 3360, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xd41cfa1360f604cbull, 0x8572d17dfab594aaull, 65380, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT},
  {0xd42ca248093e118aull, 0xd11e7656bf591d05ull, 6632, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xe0071270c47d812cull, 0x545eeeaf2d9f75f9ull, 14340, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xe9727ec265b5bb7dull, 0xfacdd2b44bd505f1ull, 11256, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xe9e132dd600c03e7ull, 0x2076227a653f2b76ull, 9108, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, SHADER_FORM_CONST},
  {0xed6fc2160e65d367ull, 0x4b74a78ccd8074b9ull, 10876, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xf002bae10ef2f9e5ull, 0x9d5230d4af097c6full, 17800, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, SHADER_FORM_JOIN | SHADER_FORM_SLOTS | SHADER_FORM_FIRST},
  {0xf009e4f25170c43cull, 0x89333ec5c9523dc5ull, 6632, SHADER_STAGE_COMPUTE, 0, SHADER_FORM_RT_ALL},
  {0xfa7f3071e39764e9ull, 0xd4cbb3962db0a008ull, 9036, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN, 0},
};
#pragma clang diagnostic pop
enum { XN_HEAVY_ROWS = sizeof kXnHeavy / sizeof *kXnHeavy };
// The compute shaders below share one set of passes.
typedef struct { uint64_t id, sha; uint32_t bytes; } XnHeavyShort;
static const XnHeavyShort kXnShort[] = {
  {0x0bc2dbcec2d1df75ull, 0xd93be5da1f390ad6ull, 72248},
  {0x1ca4c7a4fa90f48cull, 0xe1749ff84ce060f1ull, 17296},
  {0x460dbcfadbd23c2eull, 0x1bf055231dd9c121ull, 11336},
  {0x476a7552a20dd66aull, 0x01f762d3a9b7b786ull, 67424},
  {0x4de77f26367858aaull, 0xd1a401d8dd696543ull, 11436},
  {0x55ea83d0891016bdull, 0x03234ada8140bf55ull, 74412},
  {0x6d0f0a858f67986dull, 0x20916856e6f13090ull, 15544},
  {0x6d8a6d7ff8f53d7bull, 0x40bf52d8cf729eefull, 65332},
  {0x8b0901567cff441full, 0xa8ffc2894856aceeull, 25064},
  {0x8fdb877da3bf5decull, 0x9449848af9ff9ecaull, 64856},
  {0x9630c72b8ef4d984ull, 0x0dc3e7295507f0c7ull, 66748},
  {0x97054012cfd6391dull, 0x155323764ebf653bull, 14548},
  {0xb6783ff7aa9484acull, 0x4dcb30ca16daaf1dull, 10880},
  {0xbcd607301edc9ff6ull, 0x013174cc417c2c6full, 65492},
  {0xc2cab29ab4ec24ceull, 0x804770a068d0bfbeull, 66444},
  {0xc5e085c1fef51d20ull, 0x32e21ba310196d4bull, 66952},
  {0xc7d5e1ac00f0570dull, 0x0884448186601bd3ull, 67508},
  {0xcee529d69d345583ull, 0x0e64dc73efd7321bull, 64860},
  {0xe042d720ff3426afull, 0xfa8287454d898fd5ull, 16040},
  {0xe7d662cd948079cdull, 0xb02a9d2ce1473bc0ull, 67940},
};
enum { XN_SHORT_ROWS = sizeof kXnShort / sizeof *kXnShort };
// The five cloud programs whose light samples two more waves work out (gpuc/compile/airhelp.h): program, first 8 bytes of the SHA-256 of its code, length.
static const XnHeavyShort kXnCloud[] = {
  {0x1ca4c7a4fa90f48cull, 0xe1749ff84ce060f1ull, 17296},
  {0x3a44bf34d708be5eull, 0xba4014ee81a34726ull, 17904},
  {0x4550aed63c171eb4ull, 0x68bd0b269bac6444ull, 17904},
  {0x8c5ee526c2fa2b61ull, 0x1985a505f88357ccull, 17296},
  {0xf42c20a6a97c21bbull, 0xf101369212751778ull, 16396},
};
static const XnHeavy kXnShortRow = {0, 0, 0, SHADER_STAGE_COMPUTE, SHADER_OPT_PROVEN | SHADER_OPT_FORMAT_TABLE, SHADER_FORM_ONCE | SHADER_FORM_OWN | SHADER_FORM_CUT, 0};
static inline const XnHeavyShort *xnShortFind(uint64_t id) {
  unsigned lo = 0, hi = XN_SHORT_ROWS;
  while (lo < hi) { const unsigned m = (lo + hi) / 2u; if (kXnShort[m].id < id) lo = m + 1u; else hi = m; }
  return lo < XN_SHORT_ROWS && kXnShort[lo].id == id ? &kXnShort[lo] : NULL;
}
static inline int xnHeavyLeftOut(uint64_t id) {
  const char *t = getenv("XNATIVE_HEAVY_NOT");
  char h[9]; snprintf(h, sizeof h, "%08x", (unsigned)(id >> 32));
  return t && strstr(t, h) != NULL;
}
// Whether a switched-on row has this id. For lines in the log only, not for a decision: it doesn't look at the code.
static inline int xnHeavyListed(uint64_t id) {
  for (unsigned i = 0; id && xnHeavyOn() && i < XN_HEAVY_ROWS; i++) if (kXnHeavy[i].id == id) return !xnHeavyLeftOut(id);
  return id && xnHeavyOn() && xnShortFind(id) && !xnHeavyLeftOut(id);
}
// Whether any switched-on row has a second form: then the check of form_facts.tsv is on from the start.
static inline int xnHeavyAnyFacts(void) {
  for (unsigned i = 0; i < XN_HEAVY_ROWS; i++) if (kXnHeavy[i].facts && xnHeavyListed(kXnHeavy[i].id)) return 1;
  return 0;
}
static inline int xnHeavyIsCode(const void *code, size_t len, uint64_t sha) {
  unsigned char d[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(code, (CC_LONG)len, d);
  uint64_t s = 0;
  for (int k = 0; k < 8; k++) s = s << 8 | d[k];
  return s == sha;
}
static inline int xnCloudMatch(uint64_t id, const void *code, size_t len) {
  for (unsigned i = 0; code && len && i < sizeof kXnCloud / sizeof *kXnCloud; i++) {
    const XnHeavyShort *r = &kXnCloud[i];
    if (r->id == id && r->bytes == len && xnHeavyIsCode(code, len, r->sha)) return 1;
  }
  return 0;
}
// The row of exactly this program, whether it is switched on or not; for a program of the short list the row they share, whose id is 0.
static inline const XnHeavy *xnHeavyRow(ShaderStage stage, uint64_t id, const void *code, size_t len) {
  for (unsigned i = 0; code && i < XN_HEAVY_ROWS; i++) {
    const XnHeavy *r = &kXnHeavy[i];
    if (r->id == id && r->stage == stage && r->bytes == len && xnHeavyIsCode(code, len, r->sha)) return r;
  }
  const XnHeavyShort *q = code && stage == SHADER_STAGE_COMPUTE ? xnShortFind(id) : NULL;
  return q && q->bytes == len && xnHeavyIsCode(code, len, q->sha) ? &kXnShortRow : NULL;
}
static inline const XnHeavy *xnHeavy(ShaderStage stage, uint64_t id, const void *code, size_t len) {
  const XnHeavy *r = xnHeavyOn() ? xnHeavyRow(stage, id, code, len) : NULL;
  return r && !xnHeavyLeftOut(id) ? r : NULL;
}
// The passes of the second form for a stage that is translated with `flags`; 0: none. What there is belongs to our own text of the ray shaders.
static inline uint32_t xnHeavyFacts(const XnHeavy *r, uint32_t flags) { return r && r->stage == SHADER_STAGE_COMPUTE && (flags & SHADER_OPT_RT_NATIVE) ? r->facts : 0u; }
