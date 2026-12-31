// LAMP_TURNS (xn_lamp_turns.h). Named cases for each way a map could end up with doubled or missing shadows, then random frames against a model of
// what every map holds: after a frame a lamp's map must be whole, from this frame or from the one before. CPU only.
#define XN_LT_MAPS 256u   // small, so that it fills
#include "xn_lamp_turns.h"
#include <stdio.h>
#include <stdlib.h>
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static XnLt t; static uint64_t frame;
static void start(void) { memset(&t, 0, sizeof t); t.mode = 1u; frame = 1000u; xnLtFrame(&t, frame); }
static void present(void) { xnLtFrame(&t, ++frame); }
enum { LAMP = 7, STORED = 9, MIN = 100 };
static int copy(uint32_t n) { return xnLtCopy(&t, LAMP, 0, STORED, 0, n, 1, MIN); }
static int pass(uint32_t slice, uint32_t n) { return xnLtPass(&t, LAMP, slice, n, 1, 150, 1, MIN); }
static int until_out(uint32_t n) {   // whole frames until the copy is left out; 0: never
  for (int k = 0; k < 6; k++) { if (copy(n)) return 1; for (uint32_t i = 0; i < n; i++) CHECK(!pass(i, 1)); present(); }
  return 0;
}
static void cases(void) {
  // the plain turn: left out with its draws, then drawn
  start(); CHECK(until_out(6)); for (uint32_t i = 0; i < 6; i++) CHECK(pass(i, 1)); present(); CHECK(!copy(6)); CHECK(!pass(0, 1));
  // 1: the copy of the next frame could not be read, so it ran: the draws must come too
  start(); CHECK(until_out(1)); CHECK(pass(0, 1)); present(); CHECK(!pass(0, 1));
  // two frames under one number: the second is drawn
  start(); CHECK(until_out(1)); CHECK(pass(0, 1)); CHECK(!copy(1)); CHECK(!pass(0, 1));
  // 2: the table fills up between a copy that was left out and its draws
  start(); CHECK(until_out(1));
  for (uint32_t i = 0; i < 2000u; i++) (void)xnLtCopy(&t, 100u + i, 0, 5000u + i, 0, 1, 1, MIN);
  CHECK(t.no_room > 0u); CHECK(pass(0, 1)); present(); CHECK(t.cleaned == 1u); CHECK(!copy(1)); CHECK(!pass(0, 1));
  // and it gets room again
  for (int k = 0; k < 12; k++) present();
  CHECK(t.used <= 2u); CHECK(until_out(1)); CHECK(pass(0, 1));   // only the lamp and its stored map are left
  // a pass over every texture there is doesn't fill it
  start(); for (uint32_t i = 1; i < 5000u; i++) CHECK(!xnLtPass(&t, i, 0, 1, 1, 200, 1, MIN)); CHECK(t.used == 0u);
  // 3: six faces left out one by one, then drawn by one pass with six layers
  start(); CHECK(until_out(6)); CHECK(pass(0, 6)); present(); CHECK(!copy(6)); CHECK(!pass(0, 6)); present(); CHECK(!copy(6));   // drawn by layers: not known well enough, never left out
  // 4: a change far up in an array of stored maps
  start(); for (int k = 0; k < 6; k++) { const int out = xnLtCopy(&t, LAMP, 0, STORED, 100, 1, 1, MIN); if (k > 3) CHECK(!out); if (!out) CHECK(!pass(0, 1)); else CHECK(pass(0, 1));
    present(); if (k >= 3) CHECK(!xnLtPass(&t, STORED, 0, 128, 0, 5, 1, MIN)); }
  // the stored map was cleared, copied into or drawn
  start(); CHECK(until_out(1)); CHECK(pass(0, 1)); present(); CHECK(!copy(1)); CHECK(!pass(0, 1)); present(); xnLtChanged(&t, STORED, 0); CHECK(!copy(1));
  // a present that was thrown away, then a copy that could not be read: the draws must come
  start(); CHECK(until_out(1)); CHECK(pass(0, 1)); xnLtDropped(&t); frame++; CHECK(!pass(0, 1)); present(); CHECK(t.now == frame);
  // the map was cleared between its copy and its draws
  start(); CHECK(until_out(1)); xnLtChanged(&t, LAMP, 0); CHECK(!pass(0, 1));
  // no room for the second face: the copy runs over the first one too
  start(); CHECK(until_out(1)); for (uint32_t i = 0; i < 6000u; i++) (void)xnLtCopy(&t, 100u + i, 0, 9000u + i, 0, 1, 1, MIN);
  { const uint64_t was = t.no_room; CHECK(!copy(2)); CHECK(t.no_room > was); CHECK(!pass(0, 1)); }
  // mode 2 leaves nothing out
  start(); t.mode = 2u; CHECK(!until_out(1)); CHECK(t.out > 0u);
}
// The model: a map holds the stored picture it was copied from and the movers drawn since, each with its frame.
typedef struct { uint32_t base; uint64_t base_f, movers_f; int mixed; } Pic;
static void random_frames(unsigned seed) {
  enum { L = 60, F = 6 }; static Pic pic[L][F]; static uint32_t stored[L]; static uint32_t many[L]; uint64_t outs = 0, bad = 0, moved = 0;
  srand(seed); start(); memset(pic, 0, sizeof pic); for (int l = 0; l < L; l++) stored[l] = 1u, many[l] = (uint32_t)(rand() % 200);
  for (int k = 0; k < 4000; k++) {
    for (int l = 0; l < L; l++) if (rand() % 40 == 0) { stored[l]++; moved++; for (uint32_t i = 0; i < F; i++) { if (rand() & 1) CHECK(!xnLtPass(&t, 500u + (uint32_t)l, i, 1, 0, 3, 1, MIN)); else xnLtChanged(&t, 500u + (uint32_t)l, i); } }
    int left[L];
    for (int l = 0; l < L; l++) {
      if (rand() % 50 == 0) { left[l] = -1; continue; }                     // this lamp isn't updated in this frame
      const int unread = rand() % 100 == 0;                                 // its copy could not be read: it runs
      left[l] = unread ? 0 : xnLtCopy(&t, 100u + (uint32_t)l, 0, 500u + (uint32_t)l, 0, F, 1, MIN);
      if (!left[l]) for (int i = 0; i < F; i++) pic[l][i] = (Pic){stored[l], frame, 0, 0};
      if (rand() % 8 == 0) for (int j = 0; j < 20; j++) (void)xnLtCopy(&t, 1000u + (uint32_t)(rand() % 100000), 0, 200000u + (uint32_t)(rand() % 100000), 0, 1, 1, MIN);   // new textures all the time
    }
    for (int l = 0; l < L; l++) {
      if (left[l] < 0) continue;
      const int layered = rand() % 30 == 0;
      for (uint32_t i = 0; i < F; i += layered ? F : 1u) {
        const int out = xnLtPass(&t, 100u + (uint32_t)l, i, layered ? F : 1u, 1, many[l], 1, MIN); outs += (uint64_t)out;
        for (uint32_t j = i; j < (layered ? F : i + 1u); j++) if (!out) { Pic *p = &pic[l][j]; if (p->movers_f || p->base_f != frame) p->mixed = 1; p->movers_f = frame; }
      }
      for (int i = 0; i < F; i++) { const Pic *p = &pic[l][i]; if (p->mixed || p->base != stored[l] || p->movers_f != p->base_f || p->base_f + 1u < frame) bad++; }
    }
    present();
  }
  if (bad) printf("FAIL seed %u: %llu maps doubled, bare or old\n", seed, (unsigned long long)bad), fails++;
  CHECK(outs > 1000u); CHECK(moved > 100u); CHECK(t.cleaned > 10u);
}
int main(void) {
  cases(); for (unsigned s = 1; s <= 20u; s++) random_frames(s);
  printf(fails ? "test_xn_lamp_turns: %d FAILED\n" : "test_xn_lamp_turns: all passed\n", fails); return fails != 0;
}
