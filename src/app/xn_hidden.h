// xn_hidden.h: a window nobody sees gets no surface from macOS, and asking for one takes up to a second. With frame generation every picture waits its turn
// for that, and in the end the game does. So while the window is hidden and an answer took long, pictures are given back unseen. Pure C.
// Both are needed: a window that is only thought to be hidden still gets its surfaces at once, and keeps being drawn.
#ifndef XN_HIDDEN_H
#define XN_HIDDEN_H
#include <stdbool.h>
#include <stdint.h>
#define XN_HIDDEN_SLOW_NS 200000000ull
#define XN_HIDDEN_AGAIN_NS 10000000000ull   // asks again so often, should macOS never say that the window is back
typedef struct { uint64_t starved_ns; } XnHidden;   // when an answer last took long; 0: they come at once
static inline bool xnHiddenSkip(const XnHidden *h, bool hidden, uint64_t now_ns) { return hidden && h->starved_ns && now_ns - h->starved_ns < XN_HIDDEN_AGAIN_NS; }
static inline void xnHiddenAsked(XnHidden *h, bool got, uint64_t from_ns, uint64_t to_ns) { h->starved_ns = !got || to_ns - from_ns >= XN_HIDDEN_SLOW_NS ? to_ns : 0; }
#endif
