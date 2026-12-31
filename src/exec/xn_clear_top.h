// xn_clear_top.h: the 3D frame in which clearing new textures took exec's thread longest, since somebody last asked. For [TM_CLEAR],
// XNATIVE_MEMGATE=1. The frame is the one that was being counted while exec cleared, not the one the texture is for.
#ifndef XN_CLEAR_TOP_H
#define XN_CLEAR_TOP_H
#include <pthread.h>
#include <stdint.h>
typedef struct XnClearFrame { uint64_t f3d, ns, n; } XnClearFrame;   // n: textures
typedef struct XnClearTop { pthread_mutex_t mu; XnClearFrame now, top; } XnClearTop;
static inline void xnClearTopAdd(XnClearTop *t, uint64_t f3d, uint64_t ns) {
  pthread_mutex_lock(&t->mu);
  if (t->now.f3d != f3d) t->now = (XnClearFrame){f3d, 0, 0};
  t->now.ns += ns; t->now.n++;
  if (t->now.ns >= t->top.ns) t->top = t->now;
  pthread_mutex_unlock(&t->mu);
}
// All zero: nothing was cleared since. A frame that goes on after this counts from its start in the next answer too.
static inline XnClearFrame xnClearTopTake(XnClearTop *t) {
  pthread_mutex_lock(&t->mu);
  const XnClearFrame top = t->top;
  t->top = (XnClearFrame){0, 0, 0};
  pthread_mutex_unlock(&t->mu);
  return top;
}
#endif
