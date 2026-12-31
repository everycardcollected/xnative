// Pictures shown evenly (scene switch SHOW_EVEN, off by default). The game asks for a picture every 33.3 ms (SetFrameIntervalX). With the switch
// on every picture stays on the screen at least that long, and finished ones wait for their turn, so that a slow frame uses up the reserve
// instead of being seen. The value K is how many intervals before its turn on the screen a frame may start: more = more reserve and more delay
// between the stick and the screen. The window says when the newest picture is due, the pacer holds the game's next frame.
#ifndef GFX_SHOW_EVEN_H
#define GFX_SHOW_EVEN_H
#include <stdint.h>
#define GFX_SHOW_EVEN_NS 33333333ull
extern uint32_t g_xn_show_hold;          // frame generation is on: SHOW_EVEN counts as 0 until it is off again (gfxShowEven). gfx_queue.c
extern uint32_t g_xn_show_even;          // 0 = off, else K. gfx_queue.c
static inline uint32_t gfxShowEven(void) { return __atomic_load_n(&g_xn_show_hold, __ATOMIC_RELAXED) ? 0u : __atomic_load_n(&g_xn_show_even, __ATOMIC_RELAXED); }   // the value in use
extern _Atomic uint64_t g_xn_show_due;   // when the newest picture handed to the window is due, CLOCK_UPTIME_RAW; 0 = none yet
// A picture is handed over at `now`: when it is due, given when the one before was.
static inline uint64_t gfxShowEvenNext(uint64_t due, uint64_t now) { return due && due + GFX_SHOW_EVEN_NS > now ? due + GFX_SHOW_EVEN_NS : now; }
// The earliest start of a new frame while `ahead` frames are being made whose pictures are not handed over yet. 0 = at once.
static inline uint64_t gfxShowEvenStart(uint64_t due, uint32_t ahead, uint32_t k) {
  if (!k || !due) return 0;
  const uint64_t turn = due + (uint64_t)(ahead + 1u) * GFX_SHOW_EVEN_NS, lead = (uint64_t)k * GFX_SHOW_EVEN_NS;
  return turn > lead ? turn - lead : 0;
}

// Values 7 and 8: as much reserve as the last seconds needed, no more. A frame starts `lead` before its picture's turn on the screen; the turn
// is counted from the newest picture the display really showed, 33.3 ms a picture. A late picture makes the lead longer; when every one of the
// last pictures lay ready for some time, half of the shortest of those times is taken off the lead. When frames take longer than 33.3 ms the
// lead grows until nothing is held: then it is as without the switch. 7 holds the game's submit thread after its wait for the picture before the
// last one, 8 the main loop just before it reads the controller. Only while 3D pictures are drawn; a hold never lasts longer than GFX_SHOW_HOLD_NS.
#define GFX_SHOW_AT_SUBMIT 7u
#define GFX_SHOW_AT_INPUT 8u
#define GFX_SHOW_HOLD_NS 50000000ull
#define GFX_SHOW_LATE_NS (GFX_SHOW_EVEN_NS + 4000000ull)   // on the screen longer than this: the next picture was late (a refresh of 120 Hz is 8.3 ms)
enum { GFX_SHOW_LOOK = 15, GFX_SHOW_REST = 30, GFX_SHOW_SCENE_DRAWS = 50, GFX_SHOW_SCENE_FRAMES = 30 };   // 50 as everywhere (f3d): 3D scenes have 65 draws a frame and more, menus and loading at most 23
typedef struct {
  uint64_t lead_ns;               // 0 = taken from the next start, which is not held
  uint64_t base_ns;               // from ready to the screen when a picture did not have to wait
  uint64_t seen_frame, seen_ns;   // the newest picture that was on the screen
  uint64_t most_ns;               // the earliest a frame could start before its turn lately: a longer lead would hold nothing
  uint64_t least_ns;              // the shortest wait of a ready picture in this look
  uint32_t looked, rest, late;    // pictures in this look; pictures until the reserve may shrink again after a late one; late ones since the start
} GfxShowAuto;
#define GFX_SHOW_GROW_NS 4000000ull
#define GFX_SHOW_KEEP_NS 2000000ull
#define GFX_SHOW_CUT_NS 12000000ull
// Picture `frame` was finished at `ready` and on the screen at `shown` (0 = never).
static inline void gfxShowAutoSeen(GfxShowAuto *s, uint64_t frame, uint64_t ready, uint64_t shown) {
  if (!shown || shown < ready || frame <= s->seen_frame || shown <= s->seen_ns) return;
  const uint64_t gap = s->seen_ns ? shown - s->seen_ns : 0u, wait = shown - ready;
  s->seen_frame = frame; s->seen_ns = shown;
  if (!s->base_ns) s->base_ns = 14000000ull;
  if (!gap || gap > 200000000ull) { s->looked = 0; return; }   // the first one, or a stop: no reserve can hide it
  if (gap > GFX_SHOW_LATE_NS) {
    s->late++; s->looked = 0; s->rest = GFX_SHOW_REST;
    const uint64_t w = wait > 30000000ull ? 30000000ull : wait;
    s->base_ns = (7u * s->base_ns + w) / 8u;
    if (s->lead_ns) { s->lead_ns += GFX_SHOW_GROW_NS; if (s->lead_ns > s->most_ns + GFX_SHOW_GROW_NS) s->lead_ns = s->most_ns + GFX_SHOW_GROW_NS; }
    return;
  }
  if (s->rest) { s->rest--; return; }
  const uint64_t room = wait > s->base_ns ? wait - s->base_ns : 0u;
  if (!s->looked || room < s->least_ns) s->least_ns = room;
  if (++s->looked < GFX_SHOW_LOOK) return;
  s->looked = 0;
  if (s->least_ns <= GFX_SHOW_KEEP_NS || !s->lead_ns) return;
  uint64_t cut = (s->least_ns - GFX_SHOW_KEEP_NS) / 2u;
  if (cut > GFX_SHOW_CUT_NS) cut = GFX_SHOW_CUT_NS;
  s->lead_ns = s->lead_ns > GFX_SHOW_EVEN_NS + cut ? s->lead_ns - cut : GFX_SHOW_EVEN_NS;
}
// The earliest start of the frame whose picture is number `frame`. 0 = at once.
static inline uint64_t gfxShowAutoStart(GfxShowAuto *s, uint64_t frame, uint64_t now) {
  if (!s->seen_ns || frame <= s->seen_frame || frame - s->seen_frame > 8u || now > s->seen_ns + 200000000ull) return 0;
  const uint64_t turn = s->seen_ns + (frame - s->seen_frame) * GFX_SHOW_EVEN_NS;
  const uint64_t left = turn > now ? turn - now : 0u;
  s->most_ns = left > s->most_ns ? left : s->most_ns > GFX_SHOW_EVEN_NS + 100000u ? s->most_ns - 100000u : GFX_SHOW_EVEN_NS;
  if (!s->lead_ns) { s->lead_ns = s->most_ns; return 0; }
  if (left <= s->lead_ns) return 0;
  const uint64_t hold = left - s->lead_ns;
  return now + (hold < GFX_SHOW_HOLD_NS ? hold : GFX_SHOW_HOLD_NS);
}

extern uint32_t g_xn_show_sync;           // always 1: with SHOW_EVEN the layer waits for the display (read in xnative_window.m)
int gfxShowEvenKeeps(uint32_t even);      // the window: does this picture stay at least 33.3 ms?
void gfxShowScene(uint64_t draws);        // a frame with so many draws was handed over by the game
void gfxShowSeen(uint64_t frame, uint64_t ready, uint64_t shown);
void gfxShowInput(void);                  // the game is about to read the controller
#endif
