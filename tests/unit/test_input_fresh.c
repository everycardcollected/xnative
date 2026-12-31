// When the controller is sampled (src/app/xn_input_fresh.h), CPU only: a present thread and a main loop on one clock. Sampling only at a present must
// hand the game old states, sampling at the read must not.
#include "xn_input_fresh.h"
#include "xn_gfx_menu.h"
#include "xn_input_tap.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define MS 1000000ull

typedef struct { double got_ms, got_max_ms, old_ms, old_max_ms; unsigned turns, presents, fresh, lines, split, stale; } Drive;

// 600 frames of `frame_ms`; the main loop reads `phase_ms` after a present, three times, 1 ms apart. The pad moves all the time: its state is the clock.
// split: turns whose reads saw different states. stale: turns whose first read got a state over 1 ms old.
static Drive drive(bool on, uint64_t frame_ms, uint64_t phase_ms) {
  XnInputFresh f;
  Drive d = {0};
  char line[320] = "";
  memset(&f, 0, sizeof f);
  for (uint64_t i = 0; i < XN_INPUT_REPORT; i++) {
    const uint64_t present = 1000 * MS + i * frame_ms * MS;
    uint64_t state = present, first = 0;   // the sample of PresentX
    xnInputPresent(&f, present);
    for (int r = 0; r < 3; r++) {
      const uint64_t now = present + (phase_ms + (uint64_t)r) * MS;
      if (xnInputTurn(&f, now)) {
        if (on) state = now;
        const size_t n = xnInputRead(&f, on ? now : 0u, now, line, sizeof line);
        d.lines += n != 0;
        CHECK(n == 0 || n == strlen(line));
        d.stale += now - state > MS;
      }
      if (!r) first = state;
      d.split += state != first;
    }
  }
  if (sscanf(line, "[INPUT_AGE] %u turns, %u presents: the pad's state was %lf ms old at the game's read (largest %lf); sampled only in PresentX %lf (largest %lf); %u fresh",
             &d.turns, &d.presents, &d.got_ms, &d.got_max_ms, &d.old_ms, &d.old_max_ms, &d.fresh) != 7) { printf("FAIL the line: %s\n", line); fails++; }
  return d;
}

// Several threads read at the same time at the start of every turn: one of them samples.
enum { THREADS = 4, ROUNDS = 2000 };
static XnInputFresh g_f;
static _Atomic uint32_t g_round, g_done, g_claims;
static void *reader(void *p) {
  const uint64_t late = *(const uint64_t *)p;   // ns after the turn began: the clocks of the threads need not come in order
  for (uint32_t r = 1; r <= ROUNDS; r++) {
    while (atomic_load(&g_round) < r) {}
    if (xnInputTurn(&g_f, 1000 * MS + r * 10 * MS + late)) atomic_fetch_add(&g_claims, 1u);
    atomic_fetch_add(&g_done, 1u);
  }
  return NULL;
}
static void test_one_thread_claims(void) {
  pthread_t t[THREADS];
  uint64_t late[THREADS];
  uint32_t wrong = 0;
  for (int i = 0; i < THREADS; i++) {
    late[i] = (uint64_t)i * 300u;
    if (pthread_create(&t[i], NULL, reader, &late[i])) { printf("FAIL no thread\n"); fails++; exit(1); }
  }
  for (uint32_t r = 1; r <= ROUNDS; r++) {
    atomic_store(&g_claims, 0u);
    atomic_store(&g_done, 0u);
    atomic_store(&g_round, r);
    while (atomic_load(&g_done) < THREADS) {}
    wrong += atomic_load(&g_claims) != 1u;
  }
  for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
  CHECK(wrong == 0);
}

// Short presses (include/xn_input_tap.h). One press of `press` ms that begins `at` ms after a read, reads every `gap` ms: in how many reads the game sees it.
// held: how many reads fall into the press itself. That is all there is with tap false.
static unsigned reads_of(uint64_t gap, uint64_t press, uint64_t at, bool tap, unsigned *held) {
  enum { A = 4 };
  XnInputTaps t;
  unsigned seen = 0;
  memset(&t, 0, sizeof t);
  *held = 0;
  const uint64_t t0 = 1000 * MS, down = t0 + at * MS + MS / 2, up = down + press * MS;
  bool noted = false;
  for (uint64_t now = t0; now < up + 5 * gap * MS; now += gap * MS) {
    if (!noted && now > down) { xnTapDown(&t, A, down); noted = true; }
    const uint32_t state = now > down && now < up ? A : 0;
    *held += state != 0;
    seen += (tap ? xnTapRead(&t, state, now) : state) != 0;
  }
  return seen;
}
static void test_short_presses(void) {
  unsigned lost = 0, held;
  static const uint64_t gaps[] = {17, 33, 70, 120, 400};
  for (size_t g = 0; g < sizeof gaps / sizeof *gaps; g++)
    for (uint64_t press = 10; press <= 200; press += 10)
      for (uint64_t at = 0; at < gaps[g]; at++) {
        lost += reads_of(gaps[g], press, at, false, &held) == 0;
        const unsigned seen = reads_of(gaps[g], press, at, true, &held);
        CHECK(seen == (held ? held : 1u));   // never lost, never a read longer than it was
      }
  CHECK(lost > 0);   // with tap false some are lost

  enum { A = 4, B = 8 };
  XnInputTaps t;
  uint64_t now = 1000 * MS;
  memset(&t, 0, sizeof t);
  xnTapDown(&t, A, now);   // down, read, read, up, read
  CHECK(xnTapRead(&t, A, now + MS) == A && xnTapRead(&t, A, now + 34 * MS) == A && xnTapRead(&t, 0, now + 67 * MS) == 0);
  CHECK(xnTapRead(&t, A, now + 100 * MS) == A);   // the state was seen before the note of the press came
  xnTapDown(&t, A, now + 101 * MS);
  CHECK(xnTapRead(&t, 0, now + 133 * MS) == 0);
  xnTapDown(&t, B, now + 140 * MS);               // B short while A is held
  CHECK(xnTapRead(&t, A, now + 166 * MS) == (A | B) && xnTapRead(&t, A, now + 200 * MS) == A && xnTapRead(&t, 0, now + 233 * MS) == 0);
  xnTapDown(&t, A, now + 240 * MS);               // long ago: a loading screen
  CHECK(xnTapRead(&t, 0, now + 240 * MS + XN_INPUT_TAP_NS + 1) == 0 && xnTapRead(&t, 0, now + 5000 * MS) == 0);
  xnTapDown(&t, A, now + 6000 * MS);              // noted while the read was already under way
  CHECK(xnTapRead(&t, 0, now + 5999 * MS) == A);
}

// The in-game menu looks at every sample, PresentX's too, but only the game's read takes the notes. Two presents between two reads: the menu has seen a whole
// press before the note of it comes. As rt_gm_pads and the bridge do it; mend false: the notes stay after the menu acted.
enum { MENU = 1, VIEW = 2, CLOSE = 8, DOWN = 64 };
static const XnGmPad kPad = {.menu = MENU, .view = VIEW, .a = 4, .b = CLOSE, .x = 16, .up = 32, .down = DOWN, .left = 128, .right = 256};
typedef struct { XnGm g; XnInputTaps t; bool mend; } Walk;
static uint32_t walk(Walk *w, bool read, uint32_t state, uint64_t ms) {   // returns what the game may see
  const uint64_t now = (1000 + ms) * MS;
  const uint32_t b = read ? xnTapRead(&w->t, state, now) : state;
  uint32_t see = b;
  const bool took = xnGmLook(&w->g, &kPad, &see, now);
  if (took && w->mend) xnTapUsed(&w->t, b);
  return took ? 0u : see;
}
static void walk_start(Walk *w, bool mend, bool open) {
  memset(w, 0, sizeof *w);
  xnGmInit(&w->g);
  w->mend = mend;
  xnGmOpen(&w->g, open);
  (void)walk(w, true, 0, 0);
}
static void test_menu_and_notes(void) {
  Walk w;
  for (int mend = 0; mend < 2; mend++) {
    walk_start(&w, mend, false);   // View + Menu open it, once
    xnTapDown(&w.t, VIEW | MENU, 1001 * MS);
    (void)walk(&w, false, VIEW | MENU, 2);
    CHECK(w.g.open);
    (void)walk(&w, false, 0, 35);
    (void)walk(&w, true, 0, 60);
    CHECK(w.g.open == (mend != 0));
    walk_start(&w, mend, true);    // B closes it and does not reach the game
    xnTapDown(&w.t, CLOSE, 1001 * MS);
    (void)walk(&w, false, CLOSE, 2);
    (void)walk(&w, false, 0, 35);
    CHECK(!w.g.open && walk(&w, true, 0, 60) == (mend ? 0u : CLOSE));
    walk_start(&w, mend, true);    // one step down, not two
    xnTapDown(&w.t, DOWN, 1001 * MS);
    (void)walk(&w, false, DOWN, 2);
    (void)walk(&w, false, 0, 35);
    (void)walk(&w, true, 0, 60);
    CHECK(w.g.sel == (mend ? 1 : 2));
  }
  walk_start(&w, true, false);     // both held for two seconds: open all the time, and after it
  xnTapDown(&w.t, VIEW | MENU, 1001 * MS);
  for (unsigned i = 0; i < 120; i++) { CHECK(!walk(&w, i & 1, VIEW | MENU, 2 + i * 17)); CHECK(w.g.open); }
  for (unsigned i = 120; i < 130; i++) { CHECK(!walk(&w, i & 1, 0, 2 + i * 17)); CHECK(w.g.open); }

  walk_start(&w, true, false);     // View alone, short: handed on for 80 ms from its end, and the note does not begin that anew
  xnTapDown(&w.t, VIEW, 1001 * MS);
  CHECK(!walk(&w, false, VIEW, 2) && walk(&w, false, 0, 40) == VIEW && walk(&w, true, 0, 60) == VIEW && walk(&w, false, 0, 70) == VIEW);
  CHECK(walk(&w, true, 0, 100) == VIEW && !walk(&w, true, 0, 130) && !walk(&w, true, 0, 163));
  walk_start(&w, true, false);     // the read comes after those 80 ms: the note brings it, once
  xnTapDown(&w.t, VIEW, 1001 * MS);
  CHECK(!walk(&w, false, VIEW, 2) && walk(&w, false, 0, 40) == VIEW && !walk(&w, true, 0, 200) && walk(&w, false, 0, 210) == VIEW);
  CHECK(walk(&w, true, 0, 233) == VIEW && walk(&w, true, 0, 266) == VIEW && !walk(&w, true, 0, 300) && !walk(&w, true, 0, 333));
}

int main(void) {
  for (uint64_t phase = 2; phase <= 26; phase += 8) {
    const Drive was = drive(false, 33, phase), is = drive(true, 33, phase);
    // Sampling only at a present: every turn gets the state of the last present, as old as the phase.
    CHECK(was.stale == XN_INPUT_REPORT && was.got_ms == (double)phase && was.got_max_ms == (double)phase && was.fresh == 0);
    // The new one: the state of the read itself, and the line still tells what it would have been.
    CHECK(is.stale == 0 && is.got_ms == 0. && is.got_max_ms == 0. && is.fresh == XN_INPUT_REPORT);
    CHECK(is.old_ms == (double)phase && was.old_ms == is.old_ms && is.old_max_ms == (double)phase);
    CHECK(was.split == 0 && is.split == 0);   // the reads of one turn see the same buttons
    CHECK(is.turns == XN_INPUT_REPORT && is.presents == XN_INPUT_REPORT && is.lines == 1 && was.lines == 1);
  }
  {   // where a turn begins
    XnInputFresh f;
    memset(&f, 0, sizeof f);
    const uint64_t t = 1000 * MS;
    CHECK(xnInputTurn(&f, t));
    CHECK(!xnInputTurn(&f, t + 4 * MS) && !xnInputTurn(&f, t + 8 * MS));   // counted from the newest read, not from the first
    CHECK(!xnInputTurn(&f, t + 8 * MS + XN_INPUT_TURN_NS));
    CHECK(xnInputTurn(&f, t + 8 * MS + 2 * XN_INPUT_TURN_NS + 1));
  }
  {   // before the first present nothing is counted; a present that sampled while the read waited for the lock is no age below zero
    XnInputFresh f;
    char line[320];
    memset(&f, 0, sizeof f);
    CHECK(xnInputRead(&f, 0u, 1000 * MS, line, sizeof line) == 0 && f.turns == 0);
    xnInputPresent(&f, 1001 * MS);
    CHECK(xnInputRead(&f, 0u, 1000 * MS, line, sizeof line) == 0 && f.turns == 1 && f.old_max == 0 && f.got_max == 0);
  }
  test_one_thread_claims();
  test_short_presses();
  test_menu_and_notes();
  if (fails) return 1;
  printf("PASS test_input_fresh\n");
  return 0;
}
