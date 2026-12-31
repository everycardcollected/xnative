// LOOK_NO_MARKS, a look switch (xn_looks.h). The second drawing of damaged cars and marked bodies is left out. NOT the exact picture.
// The game draws every damaged car and every marked body once more into a hidden picture: one colour target of four 32-bit unsigned integers a pixel
// (Metal's RGBA32Uint, format 123 in the pass tables) with a depth buffer. It says for each pixel which object and which spot on it the pixel shows,
// and later steps lay burn, soot and blood marks onto wrecks and bodies from it.
// set LOOK_NO_MARKS 0   off. The start value; XNATIVE_LOOK_NO_MARKS=<n> sets it for the start, and XNATIVE_FASTER_LOOKS=1 gives 2
// (XN_LOOK_MARKS_FLAG)
// 1   every draw of such a pass is left out. By the pass's target format alone, decided once a pass
// 2   only the cars: the draws whose vertex shader is in the list
// 3   only the bodies: the draws whose vertex shader is not in the list
// The pass itself stays, with its clear: the steps that read the hidden picture find it empty. Compute work is never left out.
// The list of the cars, built in below, holds the game's own hashes of vertex shaders, 16 hex digits, as [LOOK_NO_MARKS] prints them for every shader
// it meets in such a pass, and as the column "geometry" of a pipeline table has them. Never a pipeline key (key32): that changes with every new
// version of a shader of ours. Without a list, cars and bodies cannot be told apart: 2 and 3 leave nothing out. With a list that names no shader of
// the pass, 2 leaves nothing out and 3 everything; either way the log says "list matches nothing" after XN_LOOK_MARKS_QUIET frames in which such a
// pass was drawn.
// Off, the encoder pays one load and one branch a render pass encoder. The state is a weak symbol, so nothing needs a new object file.
#ifndef XN_LOOK_MARKS_H
#define XN_LOOK_MARKS_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"

// The cars' vertex shaders, each as 0x0123456789abcdefull with a comma after it. Empty would mean "not known", and then the flag turns nothing on.
#define XN_LOOK_MARKS_CARS_BUILT_IN 0x2e71c21ba72a74f9ull, 0x128004ff3449dce9ull,
static const uint64_t kXnLookMarksCars[] = {XN_LOOK_MARKS_CARS_BUILT_IN 0ull};   // the 0 ends it
#define XN_LOOK_MARKS_CARS_N ((uint32_t)(sizeof kXnLookMarksCars / sizeof *kXnLookMarksCars) - 1u)
// What XNATIVE_FASTER_LOOKS gives the switch: the cars only, so that blood and marks on people stay; nothing while the cars are not known.
#define XN_LOOK_MARKS_FLAG (XN_LOOK_MARKS_CARS_N ? 2u : 0u)

enum {
  XN_LOOK_MARKS_FORMAT = 123,   // MTLPixelFormatRGBA32Uint, as ExecObject.format has it
  XN_LOOK_MARKS_ITEMS = 64,     // vertex shaders in a list
  XN_LOOK_MARKS_SEEN = 64,      // vertex shaders met in such passes, for the log
  XN_LOOK_MARKS_QUIET = 300,    // frames with such a pass and no match, then the log says so
  XN_LOOK_MARKS_PROOF = 120     // frames after a change, then the log says what was left out since
};
typedef struct {
  uint32_t n;
  uint64_t hash[XN_LOOK_MARKS_ITEMS];
  _Atomic uint64_t hits[XN_LOOK_MARKS_ITEMS];   // draws of each, while the switch was 2 or 3
} XnLookMarksList;
typedef struct { uint64_t hash; _Atomic uint64_t out, drawn; } XnLookMarksSeen;
typedef struct {
  uint32_t mode;                                // the live switch, 0 to 3 (g_ctl_switches)
  XnLookMarksList *_Atomic list;                // NULL: none. A list is never changed or freed once here
  _Atomic uint64_t out, drawn, passes;          // draws left out and drawn in such passes, and those passes, while the switch was on
  _Atomic uint32_t nseen;
  XnLookMarksSeen seen[XN_LOOK_MARKS_SEEN];
  _Atomic uint64_t unlisted;                    // draws of vertex shaders beyond the table
  // the encoding thread's own
  uint32_t was;                                 // the value at the last look
  const XnLookMarksList *was_list;
  uint64_t frame, proof_at, since_out, since_drawn, since_passes, since_frame;
  uint32_t frame_draws, frame_hits, quiet, told;
} XnLookMarks;
__attribute__((weak)) XnLookMarks g_xn_look_marks;

static inline uint32_t xnLookMarksMode(void) { return __atomic_load_n(&g_xn_look_marks.mode, __ATOMIC_RELAXED); }

// Does the pass draw the hidden picture? Exactly one colour target, of four 32-bit unsigned integers, and a depth buffer. Asked once a pass.
static inline int xnLookMarksPass(const ExecPass *p, uint32_t (*format)(ExecHandle)) {
  uint32_t n = 0, at = 0;
  if (!p->depth.texture) return 0;
  for (uint32_t k = 0; k < 8u; k++)
    if (p->color[k].texture) { n++; at = k; }
  return n == 1u && format(p->color[at].texture) == (uint32_t)XN_LOOK_MARKS_FORMAT;
}

__attribute__((unused)) static int xnLookMarksListed(XnLookMarksList *l, uint64_t hash) {   // its place in the list + 1, or 0
  if (l && hash)
    for (uint32_t i = 0; i < l->n; i++)
      if (l->hash[i] == hash) return (int)i + 1;
  return 0;
}
// One draw of such a pass, by the game's hash of its vertex shader (0: not known). 1: leave it out. mode is 1 to 3. Counts it. Encoding thread.
__attribute__((noinline, unused)) static int xnLookMarksDraw(uint32_t mode, uint64_t hash) {
  XnLookMarks *g = &g_xn_look_marks;
  int out = mode == 1u;
  if (mode >= 2u) {
    XnLookMarksList *l = atomic_load_explicit(&g->list, memory_order_acquire);
    const int at = xnLookMarksListed(l, hash);
    g->frame_draws++;
    if (at) { g->frame_hits++; atomic_fetch_add_explicit(&l->hits[at - 1], 1, memory_order_relaxed); }
    out = l && l->n ? (mode == 2u ? at != 0 : at == 0) : 0;
  }
  atomic_fetch_add_explicit(out ? &g->out : &g->drawn, 1, memory_order_relaxed);
  uint32_t i = 0;
  const uint32_t n = atomic_load_explicit(&g->nseen, memory_order_relaxed);
  while (i < n && g->seen[i].hash != hash) i++;
  if (i == n) {
    if (n == XN_LOOK_MARKS_SEEN) { atomic_fetch_add_explicit(&g->unlisted, 1, memory_order_relaxed); return out; }
    g->seen[n].hash = hash;
    atomic_store_explicit(&g->nseen, n + 1u, memory_order_release);
  }
  atomic_fetch_add_explicit(out ? &g->seen[i].out : &g->seen[i].drawn, 1, memory_order_relaxed);
  return out;
}
// Once a pass, with the switch's value of this encoder: that value if the pass's draws go into the hidden picture, else 0. Counts the pass.
static inline uint32_t xnLookMarksPassMode(uint32_t mode, const ExecPass *p, uint32_t (*format)(ExecHandle)) {
  if (!mode || !p->draws || !xnLookMarksPass(p, format)) return 0u;
  atomic_fetch_add_explicit(&g_xn_look_marks.passes, 1, memory_order_relaxed);
  return mode;
}

// The built-in list, or NULL when it is empty.
__attribute__((unused)) static XnLookMarksList *xnLookMarksBuiltIn(void) {
  if (!kXnLookMarksCars[0]) return NULL;
  XnLookMarksList *l = calloc(1, sizeof *l);
  for (const uint64_t *h = kXnLookMarksCars; l && *h && l->n < XN_LOOK_MARKS_ITEMS; h++)
    if (!xnLookMarksListed(l, *h)) l->hash[l->n++] = *h;
  return l;
}

__attribute__((unused)) static const char *xnLookMarksName(uint32_t mode) {
  return mode == 1u ? "every draw of the hidden picture is left out" : mode == 2u ? "the cars' draws are left out" : mode == 3u ? "the bodies' draws are left out" : "off";
}
// The vertex shaders met and the list, a line each.
__attribute__((unused)) static void xnLookMarksTables(FILE *f) {
  XnLookMarks *g = &g_xn_look_marks;
  XnLookMarksList *l = atomic_load_explicit(&g->list, memory_order_acquire);
  const uint32_t n = atomic_load_explicit(&g->nseen, memory_order_acquire);
  for (uint32_t i = 0; i < n; i++)
    fprintf(f, "[LOOK_NO_MARKS] vertex shader %016llx%s: left out %llu draws, drawn %llu\n", (unsigned long long)g->seen[i].hash, xnLookMarksListed(l, g->seen[i].hash) ? " (a car by the list)" : "",
            (unsigned long long)atomic_load_explicit(&g->seen[i].out, memory_order_relaxed), (unsigned long long)atomic_load_explicit(&g->seen[i].drawn, memory_order_relaxed));
  const uint64_t more = atomic_load_explicit(&g->unlisted, memory_order_relaxed);
  if (more) fprintf(f, "[LOOK_NO_MARKS] %llu draws of more vertex shaders than the %d counted here\n", (unsigned long long)more, XN_LOOK_MARKS_SEEN);
  for (uint32_t i = 0; l && i < l->n; i++)
    fprintf(f, "[LOOK_NO_MARKS] list %016llx: matched %llu draws\n", (unsigned long long)l->hash[i], (unsigned long long)atomic_load_explicit(&l->hits[i], memory_order_relaxed));
}
static inline void xnLookMarksTotals(FILE *f, const char *head, uint32_t mode, uint64_t out, uint64_t drawn, uint64_t passes) {
  XnLookMarksList *l = atomic_load_explicit(&g_xn_look_marks.list, memory_order_acquire);
  fprintf(f, "[LOOK_NO_MARKS] %s: value %u (%s), %llu draws left out and %llu drawn in %llu passes of the hidden picture, list of %u vertex shaders\n", head, mode, xnLookMarksName(mode),
          (unsigned long long)out, (unsigned long long)drawn, (unsigned long long)passes, l ? l->n : 0u);
}

// Once a render pass encoder while the switch is on, and once more after it went off; encoding thread. Writes what the log must know and returns which:
enum { XN_LOOK_MARKS_CHANGED = 1, XN_LOOK_MARKS_PROVED = 2, XN_LOOK_MARKS_NOTHING = 4 };
__attribute__((noinline, unused)) static uint32_t xnLookMarksTick(uint32_t mode, uint64_t f3d, FILE *f) {
  XnLookMarks *g = &g_xn_look_marks;
  const XnLookMarksList *l = atomic_load_explicit(&g->list, memory_order_acquire);
  const uint64_t out = atomic_load_explicit(&g->out, memory_order_relaxed), drawn = atomic_load_explicit(&g->drawn, memory_order_relaxed), passes = atomic_load_explicit(&g->passes, memory_order_relaxed);
  uint32_t said = 0;
  if (f3d != g->frame) {                                    // the frame before is complete: did the list match in it?
    if (g->frame_draws) {
      if (g->frame_hits) { g->quiet = 0; g->told = 0; }
      else if (++g->quiet >= XN_LOOK_MARKS_QUIET && !g->told && g->was >= 2u) {
        g->told = 1;
        said |= XN_LOOK_MARKS_NOTHING;
        fprintf(f, "[LOOK_NO_MARKS] f3d=%llu LOOK_NO_MARKS: list matches nothing. Value %u, %u frames in a row drew the hidden picture and no draw had a vertex shader of the list (%u in it%s): %s\n",
                (unsigned long long)f3d, g->was, g->quiet, g->was_list ? g->was_list->n : 0u, g->was_list && g->was_list->n ? "" : ", so cars and bodies cannot be told apart",
                g->was == 3u && g->was_list && g->was_list->n ? "EVERYTHING of that pass was left out, as with 1" : "nothing was left out");
        xnLookMarksTables(f);
      }
    }
    g->frame = f3d;
    g->frame_draws = g->frame_hits = 0;
  }
  if (mode != g->was || l != g->was_list) {
    said |= XN_LOOK_MARKS_CHANGED;
    if (mode != g->was) fprintf(f, "[LOOK_NO_MARKS] f3d=%llu now %u (%s), was %u; so far %llu draws left out and %llu drawn in %llu passes of the hidden picture; list of %u vertex shaders%s\n", (unsigned long long)f3d, mode,
                                xnLookMarksName(mode), g->was, (unsigned long long)out, (unsigned long long)drawn, (unsigned long long)passes, l ? l->n : 0u,
                                mode >= 2u && !(l && l->n) ? ": without a list cars and bodies cannot be told apart, nothing is left out" : "");
    else fprintf(f, "[LOOK_NO_MARKS] f3d=%llu another list, of %u vertex shaders; value %u\n", (unsigned long long)f3d, l ? l->n : 0u, mode);
    g->was = mode;
    g->was_list = l;
    g->quiet = g->told = 0;
    g->frame_draws = g->frame_hits = 0;
    g->proof_at = mode ? f3d + XN_LOOK_MARKS_PROOF : 0;
    g->since_out = out; g->since_drawn = drawn; g->since_passes = passes; g->since_frame = f3d;
  } else if (g->proof_at && f3d >= g->proof_at) {
    char head[96];
    said |= XN_LOOK_MARKS_PROVED;
    g->proof_at = 0;
    snprintf(head, sizeof head, "f3d=%llu the %llu frames since the change", (unsigned long long)f3d, (unsigned long long)(f3d - g->since_frame));
    xnLookMarksTotals(f, head, mode, out - g->since_out, drawn - g->since_drawn, passes - g->since_passes);
    xnLookMarksTables(f);
  }
  return said;
}
// The exit line, if the switch was ever on.
__attribute__((unused)) static void xnLookMarksReport(FILE *f, const char *why) {
  XnLookMarks *g = &g_xn_look_marks;
  const uint64_t out = atomic_load_explicit(&g->out, memory_order_relaxed), drawn = atomic_load_explicit(&g->drawn, memory_order_relaxed), passes = atomic_load_explicit(&g->passes, memory_order_relaxed);
  char head[96];
  if (!xnLookMarksMode() && !passes && !out && !drawn) return;
  snprintf(head, sizeof head, "exit (%s), the whole run", why);
  xnLookMarksTotals(f, head, xnLookMarksMode(), out, drawn, passes);
  xnLookMarksTables(f);
}
#endif
