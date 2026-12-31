// [HUNT]: counts for faults that are possible by reading the code but were never seen in play. Counters only: nothing here changes what the game or
// the GPU does. One line every 10 seconds and at the exit, and a line of its own for the first four cases. Always on.
#ifndef XN_HUNT_H
#define XN_HUNT_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// The names in the line. Those that end in _of are no faults: they show that the place was reached at all.
#define XN_HUNT_LIST(X) \
  X(A01, "a01") X(A06, "a06") X(A06_OF, "a06_of") X(A08, "a08") X(A08_OF, "a08_of") X(A08M, "a08m") X(A10, "a10") X(A11, "a11") \
  X(A13, "a13") X(A18, "a18") X(A18Z, "a18z") X(A19, "a19") X(A23, "a23") X(A24, "a24") X(A25S, "a25s") X(A25C, "a25c") X(A27, "a27") \
  X(A27H, "a27h") X(A32, "a32") X(A33, "a33") X(A34, "a34") X(A34_OF, "a34_of") X(A34E, "a34e") X(A37, "a37") X(T2C, "t2c") \
  X(T2P, "t2p") X(T3F, "t3f") X(T3W, "t3w")
typedef enum {
#define X(id, name) XN_HUNT_##id,
  XN_HUNT_LIST(X)
#undef X
  XN_HUNT_N
} XnHuntId;
enum { XN_HUNT_TOLD = 4 };

// Weak, so that every program that links only some of the files has them, once.
__attribute__((weak)) _Atomic uint64_t g_xn_hunt[XN_HUNT_N];
__attribute__((weak)) _Atomic uint64_t g_xn_hunt_f3d;   // the 3D frame when the encoder began its last ticket

static inline const char *xnHuntName(XnHuntId id) {
  static const char *const name[XN_HUNT_N] = {
#define X(id, name) name,
    XN_HUNT_LIST(X)
#undef X
  };
  return (unsigned)id < XN_HUNT_N ? name[id] : "?";
}
static inline uint64_t xnHuntGet(XnHuntId id) { return atomic_load_explicit(&g_xn_hunt[id], memory_order_relaxed); }
static inline void xnHunt(XnHuntId id) { atomic_fetch_add_explicit(&g_xn_hunt[id], 1u, memory_order_relaxed); }
static inline void xnHuntFrame(uint64_t f3d) { atomic_store_explicit(&g_xn_hunt_f3d, f3d, memory_order_relaxed); }
static inline void xnHuntSay(XnHuntId id, uint64_t addr, uint64_t more) {
  fprintf(stderr, "[HUNT_CASE] %s f3d=%llu at=%llx more=%llx\n", xnHuntName(id),
          (unsigned long long)atomic_load_explicit(&g_xn_hunt_f3d, memory_order_relaxed), (unsigned long long)addr, (unsigned long long)more);
}
// Counts a case and gives the first ones a line. Returns how many there were before.
static inline uint64_t xnHuntCase(XnHuntId id, uint64_t addr, uint64_t more) {
  const uint64_t before = atomic_fetch_add_explicit(&g_xn_hunt[id], 1u, memory_order_relaxed);
  if (__builtin_expect(before < XN_HUNT_TOLD, 0)) xnHuntSay(id, addr, more);
  return before;
}
// "[HUNT] f3d=.. a01=.. ..". Returns the length, or 0 if it does not fit.
static inline size_t xnHuntLine(char *out, size_t cap, uint64_t f3d, const uint64_t n[XN_HUNT_N]) {
  int k = snprintf(out, cap, "[HUNT] f3d=%llu", (unsigned long long)f3d);
  size_t at = k > 0 ? (size_t)k : 0u;
  for (int i = 0; i < XN_HUNT_N && at && at < cap; i++) {
    k = snprintf(out + at, cap - at, " %s=%llu", xnHuntName((XnHuntId)i), (unsigned long long)n[i]);
    at = k > 0 ? at + (size_t)k : 0u;
  }
  return at < cap ? at : 0u;
}

// A ring that starts over: is the GPU done with what is written over? Looked at when the ring enters the next of its 16 parts, against
// the last ticket that wrote into that part. One thread.
enum { XN_HUNT_PARTS = 16 };
typedef struct { uint64_t last[XN_HUNT_PARTS]; uint32_t at; } XnHuntRing;
// `ended`: the newest ticket up to which all have ended. Returns the ticket that is written over too early, or 0. *step: a new part.
static inline uint64_t xnHuntRingTake(XnHuntRing *r, uint32_t base, uint32_t cap, uint64_t ticket, uint64_t ended, int *step) {
  uint32_t part = base / (cap / XN_HUNT_PARTS);
  if (part >= XN_HUNT_PARTS) part = XN_HUNT_PARTS - 1u;
  *step = part != r->at;
  const uint64_t was = *step && r->last[part] > ended ? r->last[part] : 0u;
  r->at = part;
  r->last[part] = ticket;
  return was;
}
#endif
