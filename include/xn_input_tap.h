// xn_input_tap.h: a button pressed and let go between two reads of the game.
// Keys and pads only hold their state of now. In a long frame a short press can begin and end without the game ever looking, and is lost. So what goes down is
// noted, and the game's next read gets it once. It never makes a press longer: a button the game has already been shown is what its state says.
#ifndef XN_INPUT_TAP_H
#define XN_INPUT_TAP_H
#include <stdatomic.h>
#include <stdint.h>

#define XN_INPUT_TAP_NS 1000000000ull   // older than this it is not handed on: nobody means a key pressed during a loading screen for what comes after it

typedef struct {
  _Atomic uint32_t bits;   // went down since the game's last read
  _Atomic uint64_t at;     // the newest of them
  uint32_t shown;          // what the game got at its last read; under the lock that covers sampling
} XnInputTaps;             // one for each source: the keyboard, every pad

// Any thread: these buttons went down at `now`.
static inline void xnTapDown(XnInputTaps *t, uint32_t bits, uint64_t now) {
  atomic_store_explicit(&t->at, now, memory_order_relaxed);
  atomic_fetch_or_explicit(&t->bits, bits, memory_order_release);
}
// The game's read, and only that one: a sample the game may never look at must not use the presses up. `state`: the buttons that are down now.
// A note that comes after its press was already seen, because the state and the note travel on different ways, is dropped by `shown`.
static inline uint32_t xnTapRead(XnInputTaps *t, uint32_t state, uint64_t now) {
  const uint32_t bits = atomic_exchange_explicit(&t->bits, 0u, memory_order_acquire);
  const uint64_t at = atomic_load_explicit(&t->at, memory_order_relaxed);
  if (now <= at || now - at <= XN_INPUT_TAP_NS) state |= bits & ~t->shown;
  return t->shown = state;
}
// The in-game menu acted on a sample with these buttons down. Every present looks for it, not only the game's reads: noted again, the same press would close what it
// has just opened, or reach the game.
static inline void xnTapUsed(XnInputTaps *t, uint32_t bits) { atomic_fetch_and_explicit(&t->bits, ~bits, memory_order_relaxed); }
#endif
