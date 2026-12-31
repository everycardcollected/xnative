// "Automatic: 30 FPS" (the menu's row "Lower by itself" on "30 FPS"): when to lower the title's own live settings so that pictures stay under 33.3
// ms, and when to give them back. The other Automatic (xn_load_looks.h) keeps full quality as the normal state and only guards 25 pictures a second;
// this one lowers ahead of trouble. Only the decision: no clock, no memory, no lock. Fed with every finished picture once, in order, from one thread.
// It thinks in one number: what the picture would cost at full quality, the measured GPU time plus what lowering takes off now. Two means of it, a
// quick one (about 12 pictures) and a slow one (about 90); the quick one's lead over the slow one is the trend.
// lower: while moving fast as soon as quick mean + trend reaches NEAR_US; otherwise when the quick mean reaches TARGET_US.
// raise: after UP_US in which the slow mean had MARGIN_US of room below the target, not while moving fast unless the room is FAST_MORE_US larger; a
// raise that did not last BACK_US doubles the next wait, up to 8 times.
// It gives the full picture back only where there is plenty of room: expect it to be lowered most of the time, and always while driving fast. All
// settings go over in one step.
#ifndef XN_LOAD_30_H
#define XN_LOAD_30_H
#include <stdint.h>

#ifndef XN_LOAD_30_PLANT   // faults planted by the test
#define XN_LOAD_30_PLANT 0
#endif
#ifndef XN_LOAD_30_TUNED   // the replay sets its own
enum {
  XN_L30_TARGET_US = 32000,     // the quick mean at full quality may reach this
  XN_L30_NEAR_US = 30000,       // moving fast: lower from here on
  XN_L30_MARGIN_US = 3000,      // room below the target before going up again
  XN_L30_FAST_MORE_US = 2000,   // that much more of it while moving fast
  XN_L30_UP_US = 12000000,      // the room must last this long
  XN_L30_HOLD_US = 4000000,     // least time between two changes
  XN_L30_BACK_US = 20000000,    // a raise that lasted less than this was too early
};
#endif
enum {
  XN_L30_FAST_CMS = 800,        // moving fast from 8 m/s on ...
  XN_L30_SLOW_CMS = 500,        // ... until below 5 m/s
  XN_L30_SETTLE = 12,           // pictures after a change or a jump that say nothing yet
  XN_L30_STOP_US = 100000,      // longer than this is a stop, not load
};
typedef struct {
  uint32_t save_us, low, skip, back, fast;
  uint32_t raised;              // the last change was a raise
  int64_t quick, slow;          // means of the full picture's GPU time, us * 256; 0: none yet
  uint64_t since_us, room_us;
  uint32_t downs, ups;          // for the log
} XnLoad30;

static inline void xnLoad30Init(XnLoad30 *s, uint32_t save_us) { *s = (XnLoad30){.save_us = save_us, .back = 1u, .since_us = XN_L30_HOLD_US}; }
// A jump, a loading screen, a menu: what was seen before says nothing about what comes. The settings stay as they are.
static inline void xnLoad30Forget(XnLoad30 *s) { s->quick = s->slow = 0; s->room_us = 0u; s->skip = XN_L30_SETTLE; }
// gpu_us: the picture's GPU time as measured, overlapping queues counted once. pass_us: time since the picture before. speed_cms: the player's speed, 0 if unknown.
// Returns 1 while the settings should be lowered.
static inline uint32_t xnLoad30Feed(XnLoad30 *s, uint32_t gpu_us, uint32_t pass_us, uint32_t speed_cms) {
  if (!s->save_us) return 0u;
  s->since_us += pass_us;
  s->fast = speed_cms >= XN_L30_FAST_CMS || (s->fast && speed_cms >= XN_L30_SLOW_CMS);
  if (XN_LOAD_30_PLANT == 7) s->fast = 0u;
  if (XN_LOAD_30_PLANT != 1 && (!gpu_us || gpu_us > XN_L30_STOP_US || pass_us > XN_L30_STOP_US)) return s->low;
  if (s->skip) { s->skip--; if (XN_LOAD_30_PLANT != 2) return s->low; }
  const int64_t full = ((int64_t)gpu_us + (s->low && XN_LOAD_30_PLANT != 3 ? s->save_us : 0u)) * 256;
  if (!s->quick) s->quick = s->slow = full;
  else { s->quick += (full - s->quick) / 12; s->slow += (full - s->slow) / 90; }
  int change = 0;
  if (s->low) {
    const int64_t room = (int64_t)XN_L30_TARGET_US - XN_L30_MARGIN_US - (s->fast ? XN_L30_FAST_MORE_US : 0);
    if (s->slow <= room * 256 && s->quick <= room * 256) s->room_us += pass_us; else s->room_us = 0u;
    change = s->room_us >= (uint64_t)XN_L30_UP_US * (XN_LOAD_30_PLANT == 4 ? 1u : s->back);
  } else {
    const int64_t trend = s->quick > s->slow ? s->quick - s->slow : 0;
    change = s->fast ? s->quick + trend >= (int64_t)XN_L30_NEAR_US * 256 : s->quick >= (int64_t)XN_L30_TARGET_US * 256;
    if (s->raised && s->since_us >= (uint64_t)XN_L30_BACK_US) s->back = 1u;
  }
  if (!change || (s->since_us < (uint64_t)XN_L30_HOLD_US && XN_LOAD_30_PLANT != 5)) return s->low;
  if (!s->low && s->raised && s->since_us < (uint64_t)XN_L30_BACK_US) s->back = s->back >= 8u ? 8u : s->back * 2u;
  s->low ^= 1u;
  if (s->low) s->downs++; else s->ups++;
  s->raised = !s->low;
  if (XN_LOAD_30_PLANT != 6) s->since_us = 0u;
  s->room_us = 0u;
  s->skip = XN_L30_SETTLE;   // the means go on: they are of the full picture
  return s->low;
}
#endif
