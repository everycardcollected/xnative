// When the controller is sampled.
// The game's main loop reads the pad once a turn, at any moment between two presents. A sample taken only in PresentX is up to a whole frame old by then.
// So the first read of a new turn takes a new sample. The other reads of that turn do not: all of them must see the same buttons.
#ifndef XN_INPUT_FRESH_H
#define XN_INPUT_FRESH_H
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define XN_INPUT_TURN_NS 5000000ull   // so long without a read: the next one begins a turn (the rule of gfxShowInput)
enum { XN_INPUT_REPORT = 600 };       // turns per log line

typedef struct {
  _Atomic uint64_t read_ns;   // the game's newest read, by any thread
  // the rest under the caller's lock, the one that also covers taking and publishing a sample
  uint64_t present_ns;        // the newest sample taken in PresentX; 0 = none yet
  uint64_t old_sum, old_max;  // the age that sample had at the first read of a turn: what the game would get without the new sample
  uint64_t got_sum, got_max;  // the age of the sample the game really got
  uint32_t turns, fresh, presents;
} XnInputFresh;

// The game reads the pad at `now`. True for the first read of a turn, and for one thread only: the exchange hands the old time to one of them.
static inline bool xnInputTurn(XnInputFresh *f, uint64_t now) {
  return now > atomic_exchange_explicit(&f->read_ns, now, memory_order_relaxed) + XN_INPUT_TURN_NS;
}
// PresentX samples at `now`.
static inline void xnInputPresent(XnInputFresh *f, uint64_t now) { f->present_ns = now; f->presents++; }
// The first read of a turn goes on at `now`, with a sample of its own taken at `sample_ns` (0: with the one of PresentX). Returns the length of a line for
// the log, 0 = none yet.
static inline size_t xnInputRead(XnInputFresh *f, uint64_t sample_ns, uint64_t now, char *out, size_t cap) {
  if (!f->present_ns) return 0;
  const uint64_t old = now > f->present_ns ? now - f->present_ns : 0u;
  const uint64_t got = !sample_ns ? old : now > sample_ns ? now - sample_ns : 0u;
  f->old_sum += old; if (old > f->old_max) f->old_max = old;
  f->got_sum += got; if (got > f->got_max) f->got_max = got;
  f->fresh += sample_ns != 0u;
  if (++f->turns < XN_INPUT_REPORT) return 0;
  const int n = snprintf(out, cap, "[INPUT_AGE] %u turns, %u presents: the pad's state was %.2f ms old at the game's read (largest %.2f); sampled only in PresentX %.2f (largest %.2f); %u fresh samples",
                         f->turns, f->presents, (double)f->got_sum / f->turns * 1e-6, (double)f->got_max * 1e-6, (double)f->old_sum / f->turns * 1e-6, (double)f->old_max * 1e-6, f->fresh);
  f->old_sum = f->old_max = f->got_sum = f->got_max = 0u;
  f->turns = f->fresh = f->presents = 0u;
  return n > 0 && (size_t)n < cap ? (size_t)n : 0u;
}
#endif
