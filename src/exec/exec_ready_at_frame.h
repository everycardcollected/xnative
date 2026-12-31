// exec_ready_at_frame.h: READY_AT_FRAME, and what WAIT_CHECK compares beside the pixels. No Metal: tests/unit/test_ready_at_frame.c.
//
// Other threads build further versions of a pipeline (with fixed formats, with facts from the bindings, changed copies), and one can become ready at any moment. A version whose check keeps
// failing is given up and tried again after a count of binds. Both used to be looked at for every draw, so one picture could draw the same object in two ways. The versions are compiled
// apart, and the last bit of a depth may differ between them.
// Here the first look of a picture decides for all of it. Kept is only WHETHER there was a version: if it was replaced since, the new one is taken, because the old one may be released.
// Nothing waits that would be missing otherwise: a draw its usual pipeline cannot bind takes the held version or its fallback as soon as there is one.
#ifndef EXEC_READY_AT_FRAME_H
#define EXEC_READY_AT_FRAME_H
#include "exec_class_facts.h"
#include <stdint.h>

// Per pipeline, encoding thread only. pic: the picture of the last look, 0 for none.
typedef struct { uint32_t pic; uint8_t spec, text, tries; } XnReadyPic;
enum { XN_CLASS_PICTURES = 64u };   // a version that was given up is tried for one whole picture in so many
_Static_assert(!(XN_CLASS_PICTURES & (XN_CLASS_PICTURES - 1u)) && XN_CLASS_PICTURES <= 256u, "turn is one byte");

static inline void xnReadyLook(XnReadyPic *r, uint32_t pic, int spec, int text, XnClassTries *t) {
  if (r->pic == pic) return;
  *r = (XnReadyPic){.pic = pic, .spec = spec != 0, .text = text != 0, .tries = t->bad < XN_CLASS_GIVE_UP || !(++t->turn & (XN_CLASS_PICTURES - 1u))};
}

// Per pipeline with changed copies (xn_shader_alt.inc), a bit for each set.
typedef struct { uint32_t pic; uint8_t looked, ready; } XnReadySets;
static inline int xnReadySet(XnReadySets *r, uint32_t pic, unsigned set, int there) {
  const uint8_t b = (uint8_t)(1u << set);
  if (r->pic != pic) *r = (XnReadySets){.pic = pic};
  if (!(r->looked & b)) { r->looked |= b; if (there) r->ready |= b; }
  return there && (r->ready & b);
}

// What each draw of one drawing of a pass was drawn with. A draw that was left out has 0.
enum { XN_DRAW_LOG = 16384 };
typedef struct { uint32_t n, key[XN_DRAW_LOG]; uint64_t with[XN_DRAW_LOG]; uint8_t kind[XN_DRAW_LOG]; } XnDrawLog;
static inline void xnDrawNext(XnDrawLog *l, uint32_t key) {
  if (l->n < XN_DRAW_LOG) { l->with[l->n] = 0u; l->key[l->n] = key; l->kind[l->n] = 0u; }
  l->n++;
}
static inline void xnDrawWith(XnDrawLog *l, const void *pipe, uint8_t kind) {
  if (l->n && l->n <= XN_DRAW_LOG) { l->with[l->n - 1u] = (uint64_t)(uintptr_t)pipe; l->kind[l->n - 1u] = kind; }
}
// known 0: not the same draws, or too many. other: issued both times, with another pipeline. left: issued only once. at_*: the first of each.
typedef struct { uint32_t known, other, left, at_other, at_left; } XnDrawDiff;
static inline XnDrawDiff xnDrawCompare(const XnDrawLog *a, const XnDrawLog *b) {
  XnDrawDiff d = {.known = a->n == b->n && a->n <= XN_DRAW_LOG};
  for (uint32_t i = 0; d.known && i < a->n; i++) {
    if (a->with[i] == b->with[i]) continue;
    if (!a->with[i] || !b->with[i]) { if (!d.left++) d.at_left = i; }
    else if (!d.other++) d.at_other = i;
  }
  return d;
}
// The picture as in play (N) and two behind a full wait (R, Z). n_z, r_z: do the pixels differ?
// Only another pipeline for the same issued draw excuses a difference. A draw that was left out never does: a player would miss that object.
enum { XN_WC_SAME, XN_WC_FAULT, XN_WC_VERSIONS, XN_WC_LEFT_OUT, XN_WC_UNSURE };
static inline int xnWaitVerdict(int n_z, int r_z, const XnDrawDiff *nz, const XnDrawDiff *rz) {
  if (!n_z && !r_z) return XN_WC_SAME;
  if (nz->left || rz->left) return XN_WC_LEFT_OUT;
  if (r_z) return rz->known && rz->other ? XN_WC_VERSIONS : XN_WC_UNSURE;
  return nz->known && nz->other ? XN_WC_VERSIONS : XN_WC_FAULT;
}
// Steps of the last bit between two depths of 32 bits. Zero has two signs.
static inline uint32_t xnDepthSteps(uint32_t a, uint32_t b) {
  if (!(a << 1)) a = 0u;
  if (!(b << 1)) b = 0u;
  return a > b ? a - b : b - a;
}
#endif
