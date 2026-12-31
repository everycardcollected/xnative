// XNATIVE_LOAD_LOOKS: when to lower the title's own live settings by one step, and when to raise them again. Only the decision: no clock, no memory,
// no lock, no knowledge of the settings. The caller feeds every finished picture once, in order, and applies what it gets back; one thread at a time.
// One step of 2.5 ms does better than two of 1.25. Full quality is the normal state: the target is 25 pictures a second, not 30, which would keep the
// settings lowered nearly all the time.
#ifndef XN_LOAD_LOOKS_H
#define XN_LOAD_LOOKS_H
#include <stdint.h>

#ifndef XN_LOAD_LOOKS_PLANT   // faults planted by the test
#define XN_LOAD_LOOKS_PLANT 0
#endif

enum {
  XN_LOAD_LOOKS_TARGET_US = 40000,   // a picture should take no longer
  XN_LOAD_LOOKS_DOWN = 30,           // lower when this many ...
  XN_LOAD_LOOKS_OF = 60,             // ... of the last so many pictures took longer (at most 64)
  XN_LOAD_LOOKS_HOLD_US = 4000000,   // least time from raising to lowering again
  XN_LOAD_LOOKS_UP_US = 8000000,     // raise after this much time with room for the step
  XN_LOAD_LOOKS_MARGIN_US = 3000,    // room beyond the step itself
  XN_LOAD_LOOKS_MISS = 20,           // a picture without that room takes back this many times its own length
  XN_LOAD_LOOKS_BACK = 15,           // raised too early: the next raise waits 2, 4, 8, then at most this many times as long (120 s)
  XN_LOAD_LOOKS_SETTLE = 12,         // pictures after a change that say nothing yet
  XN_LOAD_LOOKS_STOP_US = 100000,    // longer than this is a stop, not load
};

typedef struct {
  uint32_t save_us;                  // what lowering takes off a picture. If in doubt too much: too little makes it go up and down more often
  uint32_t low;                      // 1: lowered
  uint32_t skip, back, raised;
  uint64_t slow;                     // the last 64 pictures, 1 = too long
  uint64_t since_us, room_us;
  uint32_t downs, ups;               // for the log
} XnLoadLooks;

// save_us 0: never lowers anything.
static inline void xnLoadLooksInit(XnLoadLooks *s, uint32_t save_us) {
  *s = (XnLoadLooks){.save_us = save_us, .back = 1u, .since_us = XN_LOAD_LOOKS_HOLD_US};
}
// A jump, a loading screen, a menu: what was seen before says nothing about what comes. The settings stay as they are.
static inline void xnLoadLooksForget(XnLoadLooks *s) {
  s->slow = 0u; s->room_us = 0u; s->skip = XN_LOAD_LOOKS_SETTLE;
}
// gpu_us: the picture's GPU time, every moment once however many queues ran (not the time between pictures: that is never short of 33.3 ms
// with a 30 a second limit). pass_us: time since the picture before it. Returns 1 while the settings should be lowered.
static inline uint32_t xnLoadLooksFeed(XnLoadLooks *s, uint32_t gpu_us, uint32_t pass_us) {
  if (!s->save_us) return 0u;
  s->since_us += pass_us;
  if (XN_LOAD_LOOKS_PLANT != 1 && (!gpu_us || gpu_us > XN_LOAD_LOOKS_STOP_US || pass_us > XN_LOAD_LOOKS_STOP_US)) return s->low;
  if (s->skip) { s->skip--; if (XN_LOAD_LOOKS_PLANT != 2) return s->low; }
  s->slow = s->slow << 1 | (gpu_us > XN_LOAD_LOOKS_TARGET_US);
  int change = 0;
  if (s->low) {
    const uint64_t miss = (uint64_t)XN_LOAD_LOOKS_MISS * pass_us, need = (uint64_t)gpu_us + (XN_LOAD_LOOKS_PLANT == 3 ? 0u : s->save_us) + XN_LOAD_LOOKS_MARGIN_US;
    if (need <= XN_LOAD_LOOKS_TARGET_US) s->room_us += pass_us;
    else if (XN_LOAD_LOOKS_PLANT != 4) s->room_us = s->room_us > miss ? s->room_us - miss : 0u;
    change = s->room_us >= (uint64_t)XN_LOAD_LOOKS_UP_US * (XN_LOAD_LOOKS_PLANT == 5 ? 1u : s->back);
  } else {
    if (s->raised && s->since_us >= 4ull * XN_LOAD_LOOKS_UP_US) s->back = 1u;   // this raise lasted
    change = (s->since_us >= XN_LOAD_LOOKS_HOLD_US || XN_LOAD_LOOKS_PLANT == 6) &&
             __builtin_popcountll(s->slow & ((1ull << XN_LOAD_LOOKS_OF) - 1u)) >= (XN_LOAD_LOOKS_PLANT == 7 ? 1 : XN_LOAD_LOOKS_DOWN);
    if (change && s->raised && s->since_us < 2ull * XN_LOAD_LOOKS_UP_US) s->back = s->back * 2u > XN_LOAD_LOOKS_BACK ? XN_LOAD_LOOKS_BACK : s->back * 2u;
  }
  if (!change) return s->low;
  s->low ^= 1u;
  if (s->low) s->downs++; else s->ups++;
  s->raised = !s->low;
  xnLoadLooksForget(s);
  s->since_us = 0u;
  return s->low;
}
#endif
