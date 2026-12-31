// xn_same_staged.h: a slot is written once more while its row O still waits for its change (it is staged), work was handed over in between, and the
// new row N shows the same texture. That work wants O's texture, which is N's too, so one row can serve everybody: N shows what O shows until then
// and changes together with O, for the same draw and in the same flush. Then nobody waits. Used by t_stage_view_row; test_own_row's model asks the same.
//   work before O was staged   finds what the slot showed before O, through N as through O
//   work since then            finds the texture through N's view instead of O's: it must not get less than O's view gives
#ifndef XN_SAME_STAGED_H
#define XN_SAME_STAGED_H
#include <stdint.h>

typedef struct {
  uint32_t texture, format, type;
  uint32_t first, end, slice, slices;   // the texture's levels [first, end) and slices
  uint32_t word1, word3;                // of the row once it shows its own texture
  int by_level;                         // rows show only levels that something has filled
} XnSameView;
enum {
  XN_SAME_GO,        // N goes along with O
  XN_SAME_TEXTURE,   // another texture: the work in between wants O's
  XN_SAME_CHANGED,   // what O shows was made anew, and that change still waits
  XN_SAME_VIEW,      // other slices, format, type or channels
  XN_SAME_LEVELS,    // N begins behind O or ends before it: the work in between would get softer levels
  XN_SAME_WHOLE,     // not by level, and N has other levels: an upload for them that was put behind that work would be missing
  XN_SAME_TIME,      // N is staged already and does not change together with O
  XN_SAME_COUNT
};
// changed: XN_SAME_CHANGED is so. n_at: N's staged_at if it is staged already, else UINT64_MAX.
static inline uint32_t xnSameStaged(const XnSameView *o, const XnSameView *n, int changed, uint64_t o_at, uint64_t n_at) {
  const uint32_t levels = 0xffu << 12;   // of word3; compared as levels
  if (!n->texture || o->texture != n->texture) return XN_SAME_TEXTURE;
  if (changed) return XN_SAME_CHANGED;
  if (o->slice != n->slice || o->slices != n->slices || o->format != n->format || o->type != n->type || o->word1 != n->word1 || (o->word3 & ~levels) != (n->word3 & ~levels)) return XN_SAME_VIEW;
  if (n->first > o->first || n->end < o->end) return XN_SAME_LEVELS;
  if (!n->by_level && (n->first != o->first || n->end != o->end)) return XN_SAME_WHOLE;
  if (n_at != UINT64_MAX && n_at != o_at) return XN_SAME_TIME;
  return XN_SAME_GO;
}
// May a row be staged that is not staged yet, or does a change of its own still run (last_ticket, 0: it never had one)? That change was taken for a
// ticket before the staging, so it runs behind it and writes the row's own texture over what the staging shows: older work behind it would find the
// new texture too early. One of a row that is staged already was made for that (rows_build_locked, from_base). on: STAGE_BUSY_ROW; 0: nobody asks.
static inline int xnRowOwnChange(uint64_t last_ticket, int staged, uint64_t ended, uint32_t on) { return on && !staged && last_ticket > ended; }
#endif
