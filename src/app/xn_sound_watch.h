// xn_sound_watch.h: does the Mac's sound output still ask for sound? Pure C, for the pace thread of xnative_wasapi.inc.
// The game's mixer runs only when we wake it, and it opens a new stream after half a second without a wake. So the wakes must not hang on the output:
// headphones that come and go, or a Mac under load, stop it for a while.
#ifndef XN_SOUND_WATCH_H
#define XN_SOUND_WATCH_H
#include <stdbool.h>
#include <stdint.h>

#define XN_SOUND_STILL_NS 100000000ull    // no call for so long: it has stopped, wake the mixer by the clock
#define XN_SOUND_REOPEN_NS 2000000000ull  // and for so long: open it again, then after twice the time, up to 16 s (a slow device needs time to begin)
enum { XN_SOUND_FULL = 12000, XN_SOUND_KEEP = 2880 };   // frames: more than the first is never waiting while the output runs (at most 10,080 seen); then all but the last 60 ms goes

typedef struct { uint64_t calls, moved_ns, tried_ns, wait_ns; bool begun; } XnSoundWatch;
typedef struct { bool runs, reopen; } XnSoundState;
// `calls`: how often the output has asked so far, 0 without one.
static inline XnSoundState xnSoundLook(XnSoundWatch *w, uint64_t calls, uint64_t now_ns) {
  if (!w->begun || calls != w->calls) {
    const bool runs = calls != 0;
    w->calls = calls;
    w->moved_ns = w->tried_ns = now_ns;
    w->wait_ns = XN_SOUND_REOPEN_NS;
    w->begun = true;
    return (XnSoundState){runs, false};
  }
  XnSoundState s = {calls && now_ns - w->moved_ns < XN_SOUND_STILL_NS, false};
  if (now_ns - w->tried_ns >= w->wait_ns) {
    s.reopen = true;
    w->tried_ns = now_ns;
    if (w->wait_ns < 8 * XN_SOUND_REOPEN_NS) w->wait_ns *= 2;
  }
  return s;
}
#endif
