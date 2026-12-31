// The game's main loop waits just before it reads the controller, for about as long as its frame
// would otherwise lie finished in front of a busy GPU. The picture comes at the same moment, the stick position in it is newer. It looks only at how long the
// jobs of queue 0 stood between their commit and their start. The least wait of a turn is what could have come later without the GPU running dry.
//   longer   by RISE every DELAY turns while all of the last LOOK turns had more than the reserve and GAP over
//   shorter  at once by what is missing when a turn had less than half the reserve, then not again for DELAY turns: the jobs of the frames already under way still show the old wait
// When the game's own threads are the limit, or a frame rate limit, jobs start at once: the wait is 0 and so is the hold. No clock, no lock, no memory in the rule; one thread at a time.
#ifndef GFX_READ_HOLD_H
#define GFX_READ_HOLD_H
#include <stdatomic.h>
#include <stdint.h>
#ifndef GFX_RH_PLANT   // the test's planted faults
#define GFX_RH_PLANT 0
#endif
// Weak: the GPU side and the game's side are linked apart in some tests.
enum { GFX_READ_HOLD_MS = 3 };   // the reserve
__attribute__((weak)) _Atomic uint32_t g_xn_read_hold_least = UINT32_MAX;   // the least wait since the last turn, us
// A job of queue 0 ended that was committed at `commit` and started at `start` (seconds of one clock). Any thread.
static inline void gfxReadHoldJob(double commit, double start) {
  const double us = (start - commit) * 1e6;
  const uint32_t w = us <= 0. ? 0u : us > 1e6 ? 1000000u : (uint32_t)us;
  uint32_t was = atomic_load_explicit(&g_xn_read_hold_least, memory_order_relaxed);
  while (w < was && !atomic_compare_exchange_weak_explicit(&g_xn_read_hold_least, &was, w, memory_order_relaxed, memory_order_relaxed)) {}
}
enum { GFX_RH_LOOK = 12, GFX_RH_DELAY = 5, GFX_RH_RISE_US = 1000, GFX_RH_GAP_US = 1000, GFX_RH_MOST_US = 25000 };
typedef struct { uint32_t hold_us, calm, rest; } GfxReadHold;
// A new turn. least_us: the shortest wait of the jobs that ended since the last turn, UINT32_MAX = none ended. Returns the hold for this turn.
static inline uint32_t gfxReadHoldTurn(GfxReadHold *s, uint32_t least_us, uint32_t reserve_us) {
  if (s->rest && GFX_RH_PLANT != 1) s->rest--;
  if (least_us == UINT32_MAX) { s->calm = 0; return s->hold_us; }
  if (least_us < reserve_us / 2u) {
    s->calm = 0;
    if (!s->rest || GFX_RH_PLANT == 2) { const uint32_t cut = reserve_us - least_us; s->hold_us = s->hold_us > cut ? s->hold_us - cut : 0u; s->rest = GFX_RH_DELAY; }
  } else if (least_us > reserve_us + GFX_RH_GAP_US) {
    if (++s->calm >= (GFX_RH_PLANT == 3 ? 1u : (uint32_t)GFX_RH_LOOK)) { s->calm -= GFX_RH_PLANT == 3 ? 1u : (uint32_t)GFX_RH_DELAY; s->hold_us += GFX_RH_RISE_US; if (s->hold_us > GFX_RH_MOST_US) s->hold_us = GFX_RH_MOST_US; }
  } else if (GFX_RH_PLANT != 4) s->calm = 0;
  return s->hold_us;
}
#endif
