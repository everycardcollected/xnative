// exec_bar_chain.h: waits that reach their consumer through a step in between.
//
// D3D12 barriers form chains. Job A writes X, a barrier lets pixel work wait for A, the next barrier lets compute wait for pixel work:
// job B in compute then has to wait for A too, whether or not anything was drawn in between. The executor keeps per consumer (vertex,
// pixel, compute, copy) what it still has to wait for. If nothing drew, "wait for pixel work" finds no pixel work, and the wait for A,
// which stands with the pixel consumer, was lost.
//
// A record here says: the work of class `cls` was told to wait for `stages` over these pages. A later barrier behind that class over
// any of the same pages hands the wait on. Two cases:
//   plain  the class has not waited yet (nothing of it ran since): only then is the wait still owed. If it ran, it waited itself, and
//          whoever waits for it waits for the producer as well.
//   read   the later barrier goes from one reader to another (pixel read -> compute read). It asks for no wait for the reader, so the
//          producer has to be waited for also when the reader ran in between.
//
// What is handed on is the work that was open when the first barrier came, per consumer, and no longer than that consumer leaves it
// open. Work of the same stage that runs later is not meant: xn_chn_before_work keeps the two apart.
//
// Pure C, stage masks are opaque 64 bit sets (MTLStages in the executor). Exec thread only.
#ifndef XN_EXEC_BAR_CHAIN_H
#define XN_EXEC_BAR_CHAIN_H
#include <stdint.h>
#include <string.h>

enum { XN_CHN_GEOM, XN_CHN_FRAG, XN_CHN_DISP, XN_CHN_BLIT, XN_CHN_CLASSES };
enum { XN_CHN_RECS = 16 };
#ifndef XN_CHN_NEG
#define XN_CHN_NEG(x) 0   // the unit test plants faults here
#endif

typedef struct {
  uint32_t first, end;                    // pages; end 0: everything
  uint32_t call;                          // the barrier call of the game it came with
  uint32_t tag;                           // for reports: what ran last in front of it
  uint8_t owed;                           // the class itself has not waited since
  uint8_t joined;                         // made of several when the list was full: holds for more pages than the game named
  uint64_t enc[XN_CHN_CLASSES], prev[XN_CHN_CLASSES];   // what the class was told to wait for and class c has not waited for: in the open encoder / before it
} XnChainRec;
typedef struct {
  XnChainRec r[XN_CHN_CLASSES][XN_CHN_RECS];
  uint8_t n[XN_CHN_CLASSES];
  uint32_t call;
} XnChain;
// What each class has not waited for yet, as the executor's dirty masks say.
typedef struct { uint64_t enc[XN_CHN_CLASSES], prev[XN_CHN_CLASSES]; } XnChainDirty;
typedef struct { XnChainDirty open; uint32_t tag; uint8_t joined; } XnChainHand;   // what goes into the next record of the chain

// The two switches. chain, WAIT_CHAIN: 0 off, 1 count only, 2 hand waits on, 3 also through read -> read. reads, WAIT_READS: at 2 also through
// read -> read, but only to new readers in compute and copies. Drawing has nearly all such barriers and no wait to gain from them.
// Which new readers of a read -> read barrier from x to y get a record. work: the stages of compute and copies.
static inline uint32_t xn_chn_new_readers(uint32_t chain, uint32_t x, uint32_t y, uint32_t work) {
  if (!chain || !x) return 0;
  return y & ~x & ((chain & 1u) ? ~0u : work);
}
// That record is only looked at and changes nothing.
static inline int xn_chn_look_only(uint32_t chain, uint32_t reads) { return chain == 2u && !reads; }
// The waits found for a barrier are asked for, not only counted.
static inline int xn_chn_acts(uint32_t chain, uint32_t reads, int chain_only) {
  return chain_only ? chain == 3u || (chain == 2u && reads) : chain >= 2u;
}
// Where a record that is only looked at stands, seen from dispatch (or copy) number `at` of its stream: 0 right in front of it, 1 further on, -1 gone by.
static inline int xn_chn_look_at(uint32_t dispatches, uint32_t copies, int copy, uint32_t at) {
  const uint32_t n = copy ? copies : dispatches;
  return n > at ? 1 : n < at ? -1 : 0;
}

static inline int xn_chn_meet(uint32_t af, uint32_t ae, uint32_t bf, uint32_t be) { return !ae || !be || (af < be && bf < ae); }

// Several barriers can come from one call of the game. They stand side by side: none of them follows another.
static inline void xn_chn_call(XnChain *c, int same_call) {
  if (!same_call || XN_CHN_NEG(1)) c->call++;
}
// `classes`: bits 1 << XN_CHN_*, the barrier's producers. What `dst` has to wait for because they were told to. read: see above.
// *hand (added to): the same for every class. The record of `dst` needs that: `dst` may have waited, the next in the chain not.
static inline uint64_t xn_chn_owed(const XnChain *c, uint32_t classes, uint32_t dst, uint32_t first, uint32_t end, int read, XnChainHand *hand) {
  uint64_t o = 0;
  if (XN_CHN_NEG(2)) return 0;
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) {
    if (!(classes & 1u << k) || k == dst) continue;
    for (uint32_t i = 0; i < c->n[k]; i++) {
      const XnChainRec *r = &c->r[k][i];
      if (r->call == c->call || (!r->owed && !read && !XN_CHN_NEG(3))) continue;
      if (read && !r->owed && XN_CHN_NEG(4)) continue;
      if (!xn_chn_meet(r->first, r->end, first, end)) continue;
      o |= r->enc[dst] | r->prev[dst];
      if (!hand) continue;
      for (uint32_t j = 0; j < XN_CHN_CLASSES; j++) { hand->open.enc[j] |= r->enc[j]; hand->open.prev[j] |= r->prev[j]; }
      hand->joined |= r->joined;
      if (r->enc[dst] | r->prev[dst]) hand->tag = r->tag;
    }
  }
  return o;
}
static inline int xn_chn_done(const XnChainRec *r) {
  uint64_t o = 0;
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) o |= r->enc[k] | r->prev[k];
  return !o;
}
// A barrier told class `cls` to wait for `stages`, of which `d` is open, and for what it hands on.
static inline void xn_chn_note(XnChain *c, uint32_t cls, uint64_t stages, const XnChainHand *hand, uint32_t first, uint32_t end, const XnChainDirty *d, uint32_t tag) {
  XnChainRec r = {.first = first, .end = end, .call = c->call, .tag = tag, .joined = hand ? hand->joined : 0};
  if (XN_CHN_NEG(10) && hand) for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) stages |= hand->open.enc[k] | hand->open.prev[k];
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) {
    r.enc[k] = (stages & d->enc[k]) | (hand ? hand->open.enc[k] : 0); r.prev[k] = (stages & d->prev[k]) | (hand ? hand->open.prev[k] : 0);
  }
  if (XN_CHN_NEG(9)) for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) { r.enc[k] &= r.enc[cls]; r.prev[k] &= r.prev[cls]; }
  if (xn_chn_done(&r)) return;
  uint32_t n = 0;
  for (uint32_t i = 0; i < c->n[cls]; i++) if (!xn_chn_done(&c->r[cls][i])) c->r[cls][n++] = c->r[cls][i];
  if (n == XN_CHN_RECS) {   // full: one record for everything, which hands on too much and never too little
    XnChainRec all = c->r[cls][0];
    for (uint32_t i = 1; i < n; i++) {
      const XnChainRec *r = &c->r[cls][i];
      all.owed |= r->owed;
      for (uint32_t k = 0; k < XN_CHN_CLASSES; k++) { all.enc[k] |= r->enc[k]; all.prev[k] |= r->prev[k]; }
    }
    all.first = all.end = 0; all.joined = 1;
    all.call = c->call - 1u;   // some of it can be of this very call: hand it on all the same
    if (XN_CHN_NEG(5)) all = c->r[cls][n - 1];
    c->r[cls][0] = all; n = 1;
  }
  r.owed = ((r.enc[cls] | r.prev[cls]) != 0);
  c->r[cls][n++] = r;
  c->n[cls] = (uint8_t)n;
}
// The executor put a wait in front of class `cls`: for `stages`, in the open encoder or (queue) in everything before it.
static inline void xn_chn_waited(XnChain *c, uint32_t cls, uint64_t stages, int queue) {
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++)
    for (uint32_t i = 0; i < c->n[k]; i++) {
      XnChainRec *r = &c->r[k][i];
      if (queue || XN_CHN_NEG(6)) r->prev[cls] &= ~stages;
      if (!queue || XN_CHN_NEG(7)) r->enc[cls] &= ~stages;
      if (k == cls && !(r->enc[cls] | r->prev[cls])) r->owed = 0;
    }
}
// Work is about to run, `d` as before it. What a class has no longer open there it has waited for, reported or not; without this the
// new work would be taken for the old.
static inline void xn_chn_before_work(XnChain *c, const XnChainDirty *d) {
  if (XN_CHN_NEG(11)) return;
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++)
    for (uint32_t i = 0; i < c->n[k]; i++) {
      XnChainRec *r = &c->r[k][i];
      for (uint32_t j = 0; j < XN_CHN_CLASSES; j++) { r->enc[j] &= d->enc[j]; r->prev[j] &= d->prev[j]; }
      if (!(r->enc[k] | r->prev[k])) r->owed = 0;
    }
}
// The open encoder ends: what was in it now lies before the next one.
static inline void xn_chn_shut(XnChain *c) {
  if (XN_CHN_NEG(8)) return;
  for (uint32_t k = 0; k < XN_CHN_CLASSES; k++)
    for (uint32_t i = 0; i < c->n[k]; i++)
      for (uint32_t j = 0; j < XN_CHN_CLASSES; j++) { c->r[k][i].prev[j] |= c->r[k][i].enc[j]; c->r[k][i].enc[j] = 0; }
}
static inline void xn_chn_reset(XnChain *c) { memset(c->n, 0, sizeof c->n); }   // everybody waits for everything
#endif
