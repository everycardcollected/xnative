// The game's object distance, lowered by us (LOOK_DETAIL): which value is the game's own, which is ours. No game memory here, xnative_looks.inc reads
// and writes.
// The game holds it twice: in its settings block (+0x524) and in one float every frame reads (the root). Its apply, which runs whenever any setting
// is handed over, writes the root from the block. A block with the game's own value in it would put the distance back to full until our next look:
// near models come in for the whole town and go again, 5,000 to 14,000 texture jobs and pictures of 60 to 85 ms. So a block we hand over carries the
// lowered value.
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct {
  float base, put;     // the root: the game's own value; what we wrote last, 0: nothing of ours stands there
  float own, handed;   // the block: the game's own value; what the last block of ours carried, 0: none yet
} XnLookDetail;
static inline float xnLookDetailAt(float own, uint32_t pct) { return pct >= 100u ? own : own * (float)(pct < 30u ? 30u : pct) / 100.0f; }
static inline bool xnLookDetailIdle(const XnLookDetail *d, uint32_t pct) { return pct >= 100u && d->put == 0 && d->handed == 0; }
// Every picture. `is`: the root now. True: write *to there.
static inline bool xnLookDetailStep(XnLookDetail *d, uint32_t pct, float is, float *to) {
  if (d->base == 0 || (is != d->put && is != d->handed)) d->base = is;   // the game's own value
  *to = xnLookDetailAt(d->base, pct);
  d->put = pct < 100u ? *to : 0;
  return is != *to;
}
// `is`: the value in the block that will be handed over. Returns what it has to carry.
static inline float xnLookDetailHand(XnLookDetail *d, uint32_t pct, float is) {
  if (d->own == 0 || is != d->handed) d->own = is;
  if (d->base == 0) d->base = d->own;
  return d->handed = xnLookDetailAt(d->own, pct);
}
