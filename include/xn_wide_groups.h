// The host and both shader writers must agree on this width.
#ifndef XN_WIDE_GROUPS_H
#define XN_WIDE_GROUPS_H
#include <stdint.h>
#include <string.h>

enum { XN_WIDE_THREADS = 256 };
_Static_assert(XN_WIDE_THREADS > 32 && XN_WIDE_THREADS <= 1024 && !(XN_WIDE_THREADS % 32), "whole SIMD groups");

typedef enum {
  XN_WIDE_OK, XN_WIDE_STAGE, XN_WIDE_LDS, XN_WIDE_BARRIER, XN_WIDE_GDS,
  XN_WIDE_QUAD, XN_WIDE_SPLIT, XN_WIDE_PAIRED, XN_WIDE_EXCHANGE,
  XN_WIDE_SHAPE, XN_WIDE_LARGE, XN_WIDE_UNKNOWN, XN_WIDE_BINDINGS,
  XN_WIDE_COMPILE, XN_WIDE_PIPELINE, XN_WIDE_PARTICLE, XN_WIDE_REASONS
} XnWideReason;

static inline const char *xnWideName(XnWideReason r) {
  static const char *const names[] = {
    "taken", "other stage", "LDS", "barrier", "GDS or ordered append",
    "derivatives or quads", "split wave", "paired lanes", "translator group exchange",
    "group shape or SIMD width", "already wide", "unknown group use", "different bindings",
    "translation failed", "pipeline failed", "particle groups chosen by CPU"
  };
  _Static_assert(sizeof names / sizeof *names == XN_WIDE_REASONS, "one name per reason");
  return names[r];
}

static inline XnWideReason xnWideFailure(const char *why) {
  for (unsigned i = 1; i < XN_WIDE_REASONS; i++)
    if (!strcmp(why, xnWideName((XnWideReason)i))) return (XnWideReason)i;
  return XN_WIDE_COMPILE;
}

typedef enum { XN_WIDE_RUN, XN_WIDE_INDIRECT, XN_WIDE_SMALL, XN_WIDE_LATE,
               XN_WIDE_OVERFLOW, XN_WIDE_PARTIAL, XN_WIDE_LIST, XN_WIDE_ALTERNATE,
               XN_WIDE_UNAVAILABLE, XN_WIDE_REFUSED,
               XN_WIDE_DISPATCHES = XN_WIDE_REFUSED + XN_WIDE_REASONS } XnWideDispatch;

static inline XnWideDispatch xnWideRefused(XnWideReason why) {
  return (XnWideDispatch)(XN_WIDE_REFUSED + why);
}

static inline const char *xnWideDispatchName(XnWideDispatch which) {
  static const char *const names[] = {
    "wide", "indirect", "too small", "late", "overflow", "partial console group",
    "group list", "alternate pipeline", "no wide copy"
  };
  _Static_assert(sizeof names / sizeof *names == XN_WIDE_REFUSED, "one label per decision");
  return which < XN_WIDE_REFUSED ? names[which] : xnWideName((XnWideReason)(which - XN_WIDE_REFUSED));
}

// A request in threads has to cover whole groups along all three guest
// axes. The flattened Metal width alone cannot tell us that.
static inline int xnWideWhole(const uint32_t count[3], const uint32_t guest[3], const uint32_t metal[3]) {
  for (unsigned i = 0; i < 3; i++) {
    const uint32_t unit = guest[i] ? guest[i] : metal[i];
    if (!unit || count[i] % unit) return 0;
  }
  return 1;
}

// XNATIVE_WIDE_GROUPS 1: only the shaders that were measured to gain, the ones that bend people (first 14: for the picture,
// next five: with last picture's place as well) and wrecks (last two). Each thread does little and each group starts with much to read.
// 2: every shader that allows it. Measured 1 Jan 2027 at ten places on five roads (wide87-1): nothing gained beyond these, and clearing
// lists of groups (70086fa8) got 0.05 ms slower.
static inline int xnWideGains(uint64_t guest) {
  switch ((uint32_t)(guest >> 32)) {
    // Every written word equal in both forms inside the game (WIDE_CHECK).
    case 0x1c860759u: case 0x6312a36cu: case 0xf1257b0au: case 0x027ad385u: case 0xf9b4eaf6u:
    case 0x60808ec8u: case 0xb6880269u: case 0x8be298b7u: case 0x8c101840u:
    // Independent of the group size by their text. They write through
    // addresses read from a table, so WIDE_CHECK can't name their ranges.
    case 0x0a7f019bu: case 0xcbddad9fu: case 0x7b458dd1u: case 0xe1d81158u: case 0xe00f66beu:
    // Not compared yet, so in their normal form: 8ae60179 759b67cd
    // 7e9c1b84 08b50536 b7fdb6e6 0a234ba1 ac0f6df0.
      return 1;
    default: return 0;
  }
}

static inline uint32_t xnGroupsForThreads(uint32_t threads, uint32_t guest_size) {
  return (uint32_t)(((uint64_t)threads + guest_size - 1) / guest_size);
}

// The format checks have already chosen a handle. Within that handle,
// only its own two programs may use the copies built from its code.
static inline int xnWideSlot(const void *selected, const void *usual, const void *second) {
  if (selected && selected == usual) return 0;
  if (selected && selected == second) return 1;
  return -1;
}

static inline int xnWideReady(uint32_t made, uint32_t now, int at_frame) {
  return !at_frame || made != now;
}

// nx is the group count after any rounding of a request in threads.
// The shader's grid position is a uint even on a 64-bit host.
static inline XnWideDispatch xnWideDispatch(int indirect, uint32_t nx, uint32_t g,
                                           int ready, uint32_t *threads) {
  if (indirect) return XN_WIDE_INDIRECT;
  const uint64_t x = (uint64_t)nx * g;
  if (x < 64) return XN_WIDE_SMALL;
  if (x > UINT32_MAX) return XN_WIDE_OVERFLOW;
  if (!ready) return XN_WIDE_LATE;
  *threads = (uint32_t)x;
  return XN_WIDE_RUN;
}
#endif
