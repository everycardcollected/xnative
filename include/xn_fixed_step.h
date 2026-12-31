// Fixed game step for comparing builds (XNATIVE_FIXED_STEP). Pure logic, no host dependencies; test_xn_fixed_step.c.
//
// The input tape is keyed on 3D frames but the game steps by real time, so a faster build turns the camera less per
// frame and two builds see different views at the same frame number. The game takes its frame step from two
// QueryPerformanceCounter calls in one function (+0x22264d0): the first is "now", the second is stored as the start of
// the next frame. While the step is on, "now" is exactly 1/30 s after the stored value. 13 other call sites seed the
// engine's random generators from the same counter; they get a constant per site.
//
// For A/B runs only. At 47 ms per frame the game runs at 0.7 speed, so this is not an acceptance setting.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { XN_FIXED_STEP_TICKS = 333333, XN_FIXED_SEEDS = 13 }; // the title is told the counter runs at 10 MHz

typedef struct {
  uint64_t stored; // what the last +0x22266de call returned, 0 before the first
  uint64_t now;    // what the last +0x22266ba call returned
  uint32_t seed_hits[XN_FIXED_SEEDS]; // a site hit more than once draws the same numbers each time: check the log
} XnFixedStep;

static const uint32_t xn_fixed_seed_rva[XN_FIXED_SEEDS] = {
    0x1285dd7, 0x1285eb4, 0x12c44b6, 0x1441fb5, 0x1488f16, 0x285d09f, 0x285d6dc,
    0x2e4730f, 0x4640375, 0x48905b5, 0x59bb9e7, 0x5a94fb9, 0x5cd2638};

// The counter value for a call returning to title RVA `ret`; `real` is the true counter. `step_on` holds the frame step
// at 1/30 s (turn it on once gameplay runs: menus present hundreds of frames per second). Update-thread calls only for
// the two step sites; seed hits may race between threads, which costs at most a miscounted hit.
static inline uint64_t xnFixedQpc(XnFixedStep *s, uint64_t ret, uint64_t real, bool step_on) {
  if (ret == 0x22266ba) return s->now = step_on && s->stored ? s->stored + XN_FIXED_STEP_TICKS : real;
  if (ret == 0x22266de) return s->stored = step_on && s->now ? s->now : real;
  for (uint32_t i = 0; i < XN_FIXED_SEEDS; i++)
    if (ret == xn_fixed_seed_rva[i]) {
      s->seed_hits[i]++;
      return 0x1000193ull * (i + 1) + 0x5bd1e995ull;
    }
  return real;
}
