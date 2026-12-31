// exec_bar_defer.h: skips compute Dispatch -> Dispatch encoder barriers that exact access sets prove needless. Pure C11, no Metal; shared
// by exec_metal.m and tests/unit/test_exec_bar_defer.c.
// An epoch is the run of commands in one open compute encoder since the last hardware barrier that clears its Dispatch producers. Its
// dispatches may run concurrently. A guest barrier asks that every dispatch before it completes, and is visible, before every dispatch
// after it. Kept per epoch:
// pre: the union of the access sets of every dispatch before the latest deferred guest barrier (pre |= cur at each further guest barrier:
// the guest order is transitive)
// cur: the union of the dispatches since that barrier
// A dispatch C ordered after pre may skip the barrier iff both satisfy Bernstein's conditions, for buffers and textures:
// RAW  W(pre) ∩ R(C) = ∅,  WAW  W(pre) ∩ W(C) = ∅,  WAR  R(pre) ∩ W(C) = ∅
// No guest barrier flag or hint is trusted: only the access sets decide.
// Access sets (XnBdAcc). Buffers are sorted, disjoint byte ranges [lo, hi) in one address space per state. The engine uses physical pages
// (page << 16 | offset, xn_bd_buf_phys), so two guest VAs of one physical page name the same bytes. Textures are storage-root keys. Each
// of {buf_r, buf_w, tex_r, tex_w} is exact (a list) or unbounded (*_all). Range overflow merges the two closest neighbours (a superset);
// texture overflow sets the class's *_all bit. A buffer range without an exact physical place widens buf_*_all; a texture root that may
// share sparse tiles with another root widens tex_*_all. Buffers never alias textures, which are private Metal storage (except
// SharedLinear, below).
// alias: no proof at all (set only by tests). inexact: the accesses are not known (no MSC ABI, GLOBAL_HEAP, unknown binding kind, an
// untracked producer): no proof.
// why, why_*, merged: diagnostics only (what widened the set, per class, so a flush can name what decided it); never part of the proof.
// Engine contract (exec_metal.m). A deferral never clears pendingForDisp / encDirtyForDisp: the request stays pending, so every other
// consumer (render, blit, RT, own kernels, the next encoder) still waits. The engine calls:
// xn_bd_on_guest_barrier: a guest barrier adds or keeps a Dispatch request on the open encoder
// xn_bd_on_untracked: any producer or request the state cannot see
// xn_bd_try_defer: at the title dispatch that would emit the intra-encoder Dispatch -> Dispatch barrier
// xn_bd_record_dispatch: every title dispatch, after its barrier decision
// xn_bd_on_hw_barrier: a hardware barrier clears the Dispatch producers, or the encoder ends
#ifndef XNATIVE_EXEC_BAR_DEFER_H
#define XNATIVE_EXEC_BAR_DEFER_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
#define XN_BD_SASSERT(c, m) static_assert(c, m)
#else
#define XN_BD_SASSERT(c, m) _Static_assert(c, m)
#endif

// Test-only negative controls. Production builds leave XN_BD_NEG at 0, so every branch below folds away.
#ifndef XN_BD_NEG
#define XN_BD_NEG 0u
#endif
enum {
  XN_BD_NEG_RAW = 1u,          // skip the RAW test
  XN_BD_NEG_WAW = 2u,          // skip the WAW test
  XN_BD_NEG_WAR = 4u,          // skip the WAR test
  XN_BD_NEG_TEX = 8u,          // skip every texture test
  XN_BD_NEG_ALIAS = 16u,       // ignore alias (MULTI_VA / unbacked) ranges and alias barriers
  XN_BD_NEG_MERGE = 32u,       // range overflow drops the newest range instead of merging (loses coverage)
  XN_BD_NEG_TRANSITIVE = 64u,  // a nested guest barrier replaces pre with cur instead of pre |= cur
  XN_BD_NEG_BOX = 128u,        // one shared texture key never conflicts (boxes taken as always disjoint)
  XN_BD_NEG_BOX_UNION = 256u,  // a repeated key keeps its first box instead of the bounding box (loses coverage)
  XN_BD_NEG_SL = 512u,         // ignore SharedLinear tex_*_all -> buf_*_all widening
};

#define XN_BD_NRANGE 32u
#define XN_BD_NTEX 32u

typedef struct { uint64_t lo, hi; } XnBdRange; // [lo, hi)

// Diagnostic reasons a set is unbounded / inexact (XnBdAcc.why; counted per inexact_p / inexact_c flush).
enum {
  XN_BD_WHY_BUF_BIG = 0,      // buffer range > XN_BD_PHYS_MAXWALK pages, or no BUF_BIG cache: buf_*_all
  XN_BD_WHY_BUF_FRAG,         // buffer range > XN_BD_PHYS_MAXRUN physical runs: buf_*_all
  XN_BD_WHY_BUF_UNBACKED,     // buffer range outside mem / unbacked / host page: buf_*_all
  XN_BD_WHY_BUF_VSHARP,       // V# unread or remapped by the binder (CB heap, 0xc5 tag, band): buf_*_all
  XN_BD_WHY_INEX_GLOB,        // GLOBAL_HEAP program: inexact
  XN_BD_WHY_INEX_D1,          // 1D / 1DArray mirrors: inexact
  XN_BD_WHY_INEX_FB,          // no MSC program ran / no ABI: inexact
  XN_BD_WHY_TEX_SPARSE,       // writable / written placement-sparse root: tex_*_all
  XN_BD_WHY_TEX_NULL,         // texture with no view row / root: tex_*_all
  XN_BD_WHY_TEX_OVF,          // > XN_BD_NTEX texture keys: tex_*_all
  XN_BD_WHY_D1_BOUND,         // a 1D / 1DArray view was bound (exact root key; never widens: diagnostics)
  XN_BD_WHY_N
};
#define XN_BD_WHY(b) ((uint16_t)(1u << (b)))

// A texture view's subresource box, (level range, slice range). Every exact texture key of an access set carries the bounding box of the
// subresources accessed through it; two sets conflict on a shared key only when their boxes intersect (xn_bd_keys_hit_box). A box must
// cover every subresource the dispatch can touch through that key: the engine gives XN_BD_BOX_FULL (the whole root) whenever it cannot
// prove less. XnBdBoxes (diagnostics only): the epoch's per-key texture-write boxes of pre / cur for [BAR_DEFER_RAW].
// Packed: level lo / hi (8 bits each, hi exclusive), slice lo / hi (16 bits each, hi exclusive). Unknown: full box.
typedef struct { uint64_t key, box; } XnBdKeyBox;
#define XN_BD_NBOX 64u
#define XN_BD_BOX_FULL 0xffff0000ff00ull
typedef struct {
  XnBdKeyBox pw[XN_BD_NBOX], cw[XN_BD_NBOX];  // write boxes of pre / cur, one bounding box per key
  uint32_t npw, ncw;
  uint8_t pw_ovf, cw_ovf;                      // a write box was lost (list full): no verdict
} XnBdBoxes;
static inline uint64_t xn_bd_box(uint32_t lv0, uint32_t nlv, uint32_t sl0, uint32_t nsl) {
  const uint64_t l1 = (uint64_t)lv0 + nlv, s1 = (uint64_t)sl0 + nsl;
  if (!nlv || !nsl || lv0 > 255u || sl0 > 65535u) return XN_BD_BOX_FULL;
  return (uint64_t)lv0 | (uint64_t)(l1 > 255u ? 255u : l1) << 8 | (uint64_t)sl0 << 16 | (uint64_t)(s1 > 65535u ? 65535u : s1) << 32;
}
static inline int xn_bd_box_disjoint(uint64_t a, uint64_t b) {
  const uint64_t al0 = a & 0xffu, al1 = (a >> 8) & 0xffu, as0 = (a >> 16) & 0xffffu, as1 = (a >> 32) & 0xffffu;
  const uint64_t bl0 = b & 0xffu, bl1 = (b >> 8) & 0xffu, bs0 = (b >> 16) & 0xffffu, bs1 = (b >> 32) & 0xffffu;
  return al1 <= bl0 || bl1 <= al0 || as1 <= bs0 || bs1 <= as0;
}
static inline uint64_t xn_bd_box_union(uint64_t a, uint64_t b) {
  const uint64_t l0 = (a & 0xffu) < (b & 0xffu) ? (a & 0xffu) : (b & 0xffu);
  const uint64_t l1 = ((a >> 8) & 0xffu) > ((b >> 8) & 0xffu) ? ((a >> 8) & 0xffu) : ((b >> 8) & 0xffu);
  const uint64_t s0 = ((a >> 16) & 0xffffu) < ((b >> 16) & 0xffffu) ? ((a >> 16) & 0xffffu) : ((b >> 16) & 0xffffu);
  const uint64_t s1 = ((a >> 32) & 0xffffu) > ((b >> 32) & 0xffffu) ? ((a >> 32) & 0xffffu) : ((b >> 32) & 0xffffu);
  return l0 | l1 << 8 | s0 << 16 | s1 << 32;
}
// `key`'s box grows to the bounding box of `box` (a new key is appended; list full: *ovf).
static inline void xn_bd_box_add(XnBdKeyBox *v, uint32_t *n, uint8_t *ovf, uint64_t key, uint64_t box) {
  for (uint32_t i = 0; i < *n; i++) if (v[i].key == key) { v[i].box = xn_bd_box_union(v[i].box, box); return; }
  if (*n < XN_BD_NBOX) v[(*n)++] = (XnBdKeyBox){key, box};
  else *ovf = 1u;
}

// The header (every scalar field, before br) fully describes the set; the arrays are meaningful only within their counts (trb / twb
// follow tr / tw) and may hold stale bytes past them: xn_bd_acc_clear and xn_bd_acc_copy leave the tails alone. A new scalar field goes
// before br (XN_BD_ACC_HDR covers it), an array after.
typedef struct {
  uint8_t buf_r_all, buf_w_all, tex_r_all, tex_w_all; // unbounded classes
  uint8_t alias;                                      // a buffer range has no single guest-VA backing
  uint8_t inexact;                                    // accesses unknown
  uint8_t nbr, nbw, ntr, ntw;
  uint8_t alias_cb, alias_srv, alias_uav;             // diagnostics: which binding kind set alias (saturating)
  uint8_t merged;                                     // diagnostics: a range is a superset merge
  uint16_t why;                                       // diagnostics: XN_BD_WHY_* bits (never part of the proof)
  uint16_t why_inex, why_ball_r, why_ball_w, why_tall_r, why_tall_w; // diagnostics: why, per class
  XnBdRange br[XN_BD_NRANGE], bw[XN_BD_NRANGE];
  uint64_t tr[XN_BD_NTEX], tw[XN_BD_NTEX];
  uint64_t trb[XN_BD_NTEX], twb[XN_BD_NTEX];         // per-key subresource bounding box (xn_bd_box)
} XnBdAcc;
#define XN_BD_ACC_HDR offsetof(XnBdAcc, br)   // bytes of the header (32)
XN_BD_SASSERT(offsetof(XnBdAcc, why_tall_w) + sizeof(uint16_t) <= offsetof(XnBdAcc, br),
              "XnBdAcc: every scalar field must precede br (header-only clear / copy)");
XN_BD_SASSERT(offsetof(XnBdAcc, bw) > offsetof(XnBdAcc, br) && offsetof(XnBdAcc, tr) > offsetof(XnBdAcc, bw) &&
              offsetof(XnBdAcc, tw) > offsetof(XnBdAcc, tr) && offsetof(XnBdAcc, trb) > offsetof(XnBdAcc, tw) &&
              offsetof(XnBdAcc, twb) > offsetof(XnBdAcc, trb) &&
              offsetof(XnBdAcc, twb) + sizeof(uint64_t) * XN_BD_NTEX == sizeof(XnBdAcc),
              "XnBdAcc: the element arrays are the tail, in order br bw tr tw trb twb");
XN_BD_SASSERT(XN_BD_NRANGE <= 255u && XN_BD_NTEX <= 255u, "XnBdAcc counts are uint8_t");

// Flush reasons. A deferral opportunity is one title dispatch that would emit an intra-encoder Dispatch -> Dispatch
// barrier; it is either deferred or flushed for exactly one reason.
enum {
  XN_BD_OK = 0,
  XN_BD_F_RAW, XN_BD_F_WAW, XN_BD_F_WAR,
  XN_BD_F_INEXACT_P, XN_BD_F_INEXACT_C, XN_BD_F_ALIAS_P, XN_BD_F_ALIAS_C,
  XN_BD_F_IND,        // an indirect consumer in mode 1 (direct only)
  XN_BD_F_ALIAS_BAR,  // the pending request carries an aliasing guest barrier
  XN_BD_F_UNTRACKED,  // an untracked producer or request in this epoch
  XN_BD_F_SHAPE,      // the request is not intra-encoder Dispatch-only (queue / ordering point / blit / RT part)
  XN_BD_F_CULL,       // a cull-overlap obligation is outstanding for this consumer (exec_bd_co.h xn_bdco_block)
  XN_BD_F_N
};
static inline const char *xn_bd_reason_name(uint32_t r) {
  static const char *const n[XN_BD_F_N] = {"ok", "raw", "waw", "war", "inexact_p", "inexact_c", "alias_p", "alias_c",
                                           "ind", "alias_bar", "untracked", "shape", "cull"};
  return r < XN_BD_F_N ? n[r] : "?";
}

// Modes (the engine runs 2): 0 off, 1 direct dispatches only, 2 direct + indirect, 3 shadow (same proof and
// counters, every barrier emitted unchanged).
enum { XN_BD_MODE_OFF = 0, XN_BD_MODE_DIRECT = 1, XN_BD_MODE_ALL = 2, XN_BD_MODE_SHADOW = 3 };

typedef struct {
  uint64_t opps;                  // deferral opportunities seen
  uint64_t deferred;              // barriers skipped at their dispatch
  uint64_t deferred_ind;          // of which the consumer was an indirect dispatch (modes 2 / 3)
  uint64_t flushed[XN_BD_F_N];    // opportunities flushed, by reason ([0] unused)
  uint64_t flushed_non_cs;        // deferred barriers emitted by a non-title op (xnative kernel, blit, RT, label...)
  uint64_t flushed_shut;          // deferred barriers carried out of an ending encoder (served by a queue barrier)
  uint64_t saved_barriers;        // Dispatch -> Dispatch barriers avoided (deferrals absorbed by a later single flush)
  uint64_t alias_cb, alias_srv, alias_uav; // consumers whose alias came from a CB / SRV / UAV range
  uint64_t why[XN_BD_WHY_N];      // inexact_p / inexact_c flushes by XN_BD_WHY_* bit of the side that failed
  uint64_t why_none;              // of those, flushes whose side carried no why bit
  // Decisive attribution, counted only when XnBdState.diag: an inexact_p / inexact_c flush counts the why bits of the one class that
  // decided it (xn_bd_why_decisive), not the union of the failing side.
  uint64_t why2_p[XN_BD_WHY_N], why2_c[XN_BD_WHY_N], why2_none_c;
  uint64_t raw_buf, raw_tex;      // RAW flushes decided by the buffer / texture test
  uint64_t raw_buf_merged;        // of raw_buf: the producer or consumer set holds a superset-merged range
  uint64_t coll_tex, coll_disp;   // textures collected for access sets, and the dispatches whose sets were recorded
  uint64_t cull_blk[8];           // XN_BD_F_CULL flushes by exec_bd_co.h XN_BDCO_B_* blocker ([0] unused)
} XnBdStats;

typedef struct {
  uint8_t active;           // a deferrable guest request is tracked in this epoch (pre is meaningful)
  uint8_t untracked_dirty;  // an untracked producer / request happened in this epoch (no proof until a hw barrier)
  uint8_t alias_bar;        // an aliasing guest barrier is pending in this epoch
  // FREE_WAITS (set by the engine before each barrier and dispatch): 0 an aliasing guest barrier ends every proof of its epoch; 1 the same decisions, but the sets
  // stay readable, to count what 2 would leave out; 2 it is an ordinary barrier. The sets already name memory, not addresses: buffers by physical page, textures by
  // their Metal storage, and what may share either widens to "all". So two jobs whose sets are disjoint share no byte, whatever the title calls the memory.
  uint8_t alias_soft;
  uint32_t ndef;            // deferrals since the last hardware barrier
  XnBdAcc pre, cur;
  XnBdStats stats;
  // diag is set by tests/unit/test_exec_bar_defer.c. last_test / last_why2: the deciding test (XN_BD_T_*) and decisive why bits of the
  // latest counted opportunity. box: the epoch's texture-write boxes (NULL without diag).
  uint8_t diag, last_test, sl_active;
  uint16_t last_why2;
  XnBdBoxes *box;
} XnBdState;

// The empty set. Zeroes the 32-byte header only: the 2 KB element tail is never read past a count.
static inline void xn_bd_acc_clear(XnBdAcc *a) { memset(a, 0, XN_BD_ACC_HDR); }
// *dst = *src for every reader: header plus active elements (a struct assignment copies 2 KB). dst's tail keeps what it held. dst == src
// is a no-op.
static inline void xn_bd_acc_copy(XnBdAcc *dst, const XnBdAcc *src) {
  if (dst == src) return;
  memcpy(dst, src, XN_BD_ACC_HDR);
  const uint32_t nbr = src->nbr < XN_BD_NRANGE ? src->nbr : XN_BD_NRANGE, nbw = src->nbw < XN_BD_NRANGE ? src->nbw : XN_BD_NRANGE;
  const uint32_t ntr = src->ntr < XN_BD_NTEX ? src->ntr : XN_BD_NTEX, ntw = src->ntw < XN_BD_NTEX ? src->ntw : XN_BD_NTEX;
  dst->nbr = (uint8_t)nbr; dst->nbw = (uint8_t)nbw; dst->ntr = (uint8_t)ntr; dst->ntw = (uint8_t)ntw;
  if (nbr) memcpy(dst->br, src->br, (size_t)nbr * sizeof src->br[0]);
  if (nbw) memcpy(dst->bw, src->bw, (size_t)nbw * sizeof src->bw[0]);
  if (ntr) { memcpy(dst->tr, src->tr, (size_t)ntr * sizeof src->tr[0]); memcpy(dst->trb, src->trb, (size_t)ntr * sizeof src->trb[0]); }
  if (ntw) { memcpy(dst->tw, src->tw, (size_t)ntw * sizeof src->tw[0]); memcpy(dst->twb, src->twb, (size_t)ntw * sizeof src->twb[0]); }
}

// Insert [lo, hi) into a sorted, disjoint list of at most cap ranges. Touching or overlapping ranges coalesce; when the list would exceed
// cap, the two closest neighbours merge (a superset). Never loses coverage. Returns 1 when the cap forced a merge across a gap
// (XnBdAcc.merged), else 0.
static inline int xn_bd_range_add(XnBdRange *v, uint8_t *n, uint32_t cap, uint64_t lo, uint64_t hi) {
  if (lo >= hi || cap == 0u || cap > XN_BD_NRANGE) return 0;
  XnBdRange t[XN_BD_NRANGE + 1u];
  uint32_t k = 0u, m = *n;
  if (m > cap) m = cap;
  uint32_t i = 0u;
  while (i < m && v[i].lo < lo) t[k++] = v[i++];
  t[k++] = (XnBdRange){lo, hi};
  while (i < m) t[k++] = v[i++];
  uint32_t w = 0u;
  for (uint32_t j = 0; j < k; j++) {
    if (w > 0u && t[j].lo <= t[w - 1u].hi) {
      if (t[j].hi > t[w - 1u].hi) t[w - 1u].hi = t[j].hi;
    } else {
      t[w++] = t[j];
    }
  }
  const int over = w > cap;
  if (over) {
    if (XN_BD_NEG & XN_BD_NEG_MERGE) {
      // negative control: drop the inserted range (loses coverage)
      uint32_t d = 0u;
      for (uint32_t j = 0; j < w; j++) if (t[j].lo == lo && t[j].hi == hi) { d = j; break; }
      for (uint32_t j = d; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    } else {
      uint32_t best = 0u;
      uint64_t gap = UINT64_MAX;
      for (uint32_t j = 0; j + 1u < w; j++) {
        uint64_t g = t[j + 1u].lo - t[j].hi;
        if (g < gap) { gap = g; best = j; }
      }
      t[best].hi = t[best + 1u].hi;
      for (uint32_t j = best + 1u; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    }
  }
  memcpy(v, t, (size_t)w * sizeof *t);
  *n = (uint8_t)w;
  return over;
}
static inline void xn_bd_acc_buf_r(XnBdAcc *a, uint64_t lo, uint64_t hi) { a->merged |= (uint8_t)xn_bd_range_add(a->br, &a->nbr, XN_BD_NRANGE, lo, hi); }
static inline void xn_bd_acc_buf_w(XnBdAcc *a, uint64_t lo, uint64_t hi) { a->merged |= (uint8_t)xn_bd_range_add(a->bw, &a->nbw, XN_BD_NRANGE, lo, hi); }
// Returns 1 when this key overflowed the list (the class just became *_all). vb[i] is key v[i]'s box; a repeated key grows to the
// bounding box of both (never loses coverage).
static inline int xn_bd_key_add_box(uint64_t *v, uint64_t *vb, uint8_t *n, uint8_t *all, uint64_t key, uint64_t box) {
  if (*all) return 0;
  for (uint32_t i = 0; i < *n; i++)
    if (v[i] == key) {
      if (!(XN_BD_NEG & XN_BD_NEG_BOX_UNION)) vb[i] = xn_bd_box_union(vb[i], box);
      return 0;
    }
  if (*n < XN_BD_NTEX) { vb[*n] = box; v[(*n)++] = key; return 0; }
  *all = 1u;
  return 1;
}
static inline void xn_bd_acc_tex_r_box(XnBdAcc *a, uint64_t key, uint64_t box) {
  if (xn_bd_key_add_box(a->tr, a->trb, &a->ntr, &a->tex_r_all, key, box)) { a->why |= XN_BD_WHY(XN_BD_WHY_TEX_OVF); a->why_tall_r |= XN_BD_WHY(XN_BD_WHY_TEX_OVF); }
}
static inline void xn_bd_acc_tex_w_box(XnBdAcc *a, uint64_t key, uint64_t box) {
  if (xn_bd_key_add_box(a->tw, a->twb, &a->ntw, &a->tex_w_all, key, box)) { a->why |= XN_BD_WHY(XN_BD_WHY_TEX_OVF); a->why_tall_w |= XN_BD_WHY(XN_BD_WHY_TEX_OVF); }
}
// The whole root (XN_BD_BOX_FULL).
static inline void xn_bd_acc_tex_r(XnBdAcc *a, uint64_t key) { xn_bd_acc_tex_r_box(a, key, XN_BD_BOX_FULL); }
static inline void xn_bd_acc_tex_w(XnBdAcc *a, uint64_t key) { xn_bd_acc_tex_w_box(a, key, XN_BD_BOX_FULL); }
// Widen a class or make the set inexact, recording why per class and in the union.
static inline void xn_bd_widen_buf(XnBdAcc *a, int write, uint32_t why_bit) {
  const uint16_t w = XN_BD_WHY(why_bit);
  a->buf_r_all = 1u; a->why_ball_r |= w; a->why |= w;
  if (write) { a->buf_w_all = 1u; a->why_ball_w |= w; }
}
static inline void xn_bd_widen_tex(XnBdAcc *a, int write, uint32_t why_bit) {
  const uint16_t w = XN_BD_WHY(why_bit);
  a->tex_r_all = 1u; a->why_tall_r |= w; a->why |= w;
  if (write) { a->tex_w_all = 1u; a->why_tall_w |= w; }
}
// When SharedLinear textures exist, an unresolved/widened texture access may alias guest buffer memory.
static inline void xn_bd_widen_tex_sl(XnBdAcc *a, int write, uint32_t why_bit, int sl_active) {
  xn_bd_widen_tex(a, write, why_bit);
  if (sl_active && !(XN_BD_NEG & XN_BD_NEG_SL)) xn_bd_widen_buf(a, write, why_bit);
}
static inline void xn_bd_set_inexact(XnBdAcc *a, uint16_t why) { a->inexact = 1u; a->why_inex |= why; a->why |= why; }
// A packed GLOBAL_HEAP compute shader is taken as read-only only when the pack entry carries a validator-proven global_ro_proven=true and
// the stock ABI has no global write either.
static inline int xn_bd_global_may_write(int is_global, int abi_may_write,
                                         int pack_runs, int pack_ro_proven, int split_on) {
  if (!is_global) return 0;
  if (pack_runs && !pack_ro_proven) return 1;
  return split_on ? abi_may_write : 1;
}
// Apply GLOBAL_HEAP / GLOBAL_WRITE / GLOBAL_TEX_READ flags to a collected access set. Returns 1 when exact writes are preserved
// (non-global, or read-only global heap with split_on, XNATIVE_GLOBAL_HEAP_SPLIT); 0 when the dispatch must be treated as inexact (global
// write or split_on == 0).
static inline int xn_bd_apply_global_flags(XnBdAcc *a, int has_global, int has_global_write,
                                           int has_global_tex_read, int split_on) {
  if (!has_global) return 1;
  if (!split_on || has_global_write) {
    xn_bd_set_inexact(a, XN_BD_WHY(XN_BD_WHY_INEX_GLOB));
    return 0;
  }
  xn_bd_widen_buf(a, 0, XN_BD_WHY_INEX_GLOB);
  if (has_global_tex_read) xn_bd_widen_tex(a, 0, XN_BD_WHY_INEX_GLOB);
  return 1;
}
// The read-only GLOBAL_HEAP widening in place, for a collected set that is itself the consumer set (bd_acc_dispatch). split_on == 0 makes
// the set inexact. Returns xn_bd_apply_global_flags' result.
static inline int xn_bd_acc_set_global(XnBdAcc *a, int has_global_tex_read, int split_on) {
  return xn_bd_apply_global_flags(a, 1, 0, has_global_tex_read, split_on);
}
// An inexact consumer set (bd_acc_dispatch's fallback). why_union goes into the union bits only, never the decisive ones.
static inline void xn_bd_acc_reset_inexact(XnBdAcc *a, uint16_t why, uint16_t why_union) {
  xn_bd_acc_clear(a);
  xn_bd_set_inexact(a, why);
  a->why |= why_union;
}
static inline uint8_t xn_bd_sat8(uint32_t v) { return (uint8_t)(v > 255u ? 255u : v); }
// A canonical range list (what xn_bd_range_add always leaves): every lo < hi, sorted, and a gap after each range
// (touching ranges coalesce). xn_bd_ranges_hit's two-pointer sweep relies on it; the union fast path checks it.
static inline int xn_bd_ranges_canonical(const XnBdRange *v, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (v[i].lo >= v[i].hi) return 0;
    if (i && v[i].lo <= v[i - 1u].hi) return 0;
  }
  return 1;
}
// xn_bd_acc_buf_r / _w for every range of s, with the same result. When both lists are canonical and nd + ns <= cap, no insert can reach
// the cap, so one linear merge gives the same list and never sets merged. Otherwise the sequential inserts run.
static inline void xn_bd_ranges_union(XnBdRange *d, uint8_t *nd, uint8_t *merged, const XnBdRange *s, uint32_t ns) {
  if (!ns) return;
  const uint32_t n0 = *nd;
  if (n0 + ns <= XN_BD_NRANGE && xn_bd_ranges_canonical(d, n0) && xn_bd_ranges_canonical(s, ns)) {
    XnBdRange t[XN_BD_NRANGE];
    uint32_t i = 0u, j = 0u, w = 0u;
    while (i < n0 || j < ns) {
      const XnBdRange r = (j >= ns || (i < n0 && d[i].lo <= s[j].lo)) ? d[i++] : s[j++];
      if (w && r.lo <= t[w - 1u].hi) { if (r.hi > t[w - 1u].hi) t[w - 1u].hi = r.hi; }
      else t[w++] = r;
    }
    memcpy(d, t, (size_t)w * sizeof *t);
    *nd = (uint8_t)w;
    return;
  }
  for (uint32_t k = 0; k < ns; k++) *merged |= (uint8_t)xn_bd_range_add(d, nd, XN_BD_NRANGE, s[k].lo, s[k].hi);
}
// d |= s in place, with the same result as adding s element by element. An inexact d stops at the header; texture keys keep the
// sequential xn_bd_key_add_box order and are skipped only when they would change nothing.
static inline void xn_bd_acc_union_in_place(XnBdAcc *d, const XnBdAcc *s) {
  d->buf_r_all |= s->buf_r_all; d->buf_w_all |= s->buf_w_all; d->tex_r_all |= s->tex_r_all; d->tex_w_all |= s->tex_w_all;
  d->alias |= s->alias; d->inexact |= s->inexact; d->why |= s->why; d->merged |= s->merged;
  d->why_inex |= s->why_inex; d->why_ball_r |= s->why_ball_r; d->why_ball_w |= s->why_ball_w;
  d->why_tall_r |= s->why_tall_r; d->why_tall_w |= s->why_tall_w;
  d->alias_cb = xn_bd_sat8((uint32_t)d->alias_cb + s->alias_cb);
  d->alias_srv = xn_bd_sat8((uint32_t)d->alias_srv + s->alias_srv);
  d->alias_uav = xn_bd_sat8((uint32_t)d->alias_uav + s->alias_uav);
  if (d->inexact) return; // an inexact set never proves anything: its lists no longer matter
  xn_bd_ranges_union(d->br, &d->nbr, &d->merged, s->br, s->nbr);
  xn_bd_ranges_union(d->bw, &d->nbw, &d->merged, s->bw, s->nbw);
  if (!d->tex_r_all) for (uint32_t i = 0; i < s->ntr; i++) xn_bd_acc_tex_r_box(d, s->tr[i], s->trb[i]);
  if (!d->tex_w_all) for (uint32_t i = 0; i < s->ntw; i++) xn_bd_acc_tex_w_box(d, s->tw[i], s->twb[i]);
}
static inline void xn_bd_acc_union(XnBdAcc *d, const XnBdAcc *s) { xn_bd_acc_union_in_place(d, s); }
static inline void xnBdAccCopy(XnBdAcc *dst, const XnBdAcc *src) { xn_bd_acc_copy(dst, src); }
static inline int xnBdAccSetGlobal(XnBdAcc *a, int has_global_tex_read, int split_on) { return xn_bd_acc_set_global(a, has_global_tex_read, split_on); }
static inline void xnBdAccUnionInPlace(XnBdAcc *d, const XnBdAcc *s) { xn_bd_acc_union_in_place(d, s); }

// A guest-VA buffer range in physical pages. page_at(ud, va) returns the 64 KiB physical page the committed GPU mappings put at va (64
// KiB aligned), XN_BD_PG_NONE when none. The engine's page table cannot change inside an epoch (memGpuSubmit runs only at ticket begin,
// and every epoch ends at a ticket); the engine walks it with memGpuPhysRuns (mem.m), which uses the same XnBdRunB.
// On XN_BD_PHYS_OK every byte of [lo, hi) was added (read; write too when write); otherwise nothing was and the caller must widen the
// class. More than XN_BD_PHYS_MAXRUN discontiguous runs: the closest neighbours merge into a superset (XnBdAcc.merged).
#define XN_BD_PG_SHIFT 16u
#define XN_BD_PG_NONE 0xffffffffu
#define XN_BD_PHYS_MAXPG 64u    // <= 4 MiB of guest VA
#define XN_BD_PHYS_MAXRUN 16u   // <= 16 physical runs per range (more: closest-gap superset merge)
enum { XN_BD_PHYS_OK = 0, XN_BD_PHYS_BIG, XN_BD_PHYS_FRAG, XN_BD_PHYS_UNBACKED };   // FRAG is never returned
typedef uint32_t (*XnBdPageAt)(void *ud, uint64_t va);

// Insert run [lo, hi) into the sorted, disjoint run list v[0, *n) (room for cap runs, in place). Overlapping or
// touching runs coalesce. A list that would exceed cap merges its two closest neighbours, the new run included, across
// the smallest gap (a superset: never loses coverage; the first smallest gap wins ties). Returns 1 when a merge across
// a gap happened (XN_BD_NEG_MERGE: the new run is dropped instead, which loses coverage), else 0.
static inline int xn_bd_run_insert(uint64_t (*v)[2], uint32_t *n, uint32_t cap, uint64_t lo, uint64_t hi) {
  if (lo >= hi || cap == 0u) return 0;
  uint32_t m = *n < cap ? *n : cap;
  uint32_t j = 0u;
  while (j < m && v[j][1] < lo) j++;          // v[0, j) ends before lo (no touch)
  uint32_t k = j;
  while (k < m && v[k][0] <= hi) k++;         // v[j, k) overlaps or touches [lo, hi]
  if (k > j) {
    if (v[j][0] < lo) lo = v[j][0];
    if (v[k - 1u][1] > hi) hi = v[k - 1u][1];
    v[j][0] = lo; v[j][1] = hi;
    const uint32_t gone = k - j - 1u;
    if (gone) {
      for (uint32_t x = j + 1u; x + gone < m; x++) { v[x][0] = v[x + gone][0]; v[x][1] = v[x + gone][1]; }
      m -= gone;
    }
    *n = m;
    return 0;
  }
  if (m < cap) {
    for (uint32_t x = m; x > j; x--) { v[x][0] = v[x - 1u][0]; v[x][1] = v[x - 1u][1]; }
    v[j][0] = lo; v[j][1] = hi;
    *n = m + 1u;
    return 0;
  }
  if (XN_BD_NEG & XN_BD_NEG_MERGE) { *n = m; return 1; }   // negative control: drop the new run
  // Full: the virtual list e(0..m) is v[0, j), [lo, hi), v[j, m). Merge its pair (b, b + 1) with the smallest gap.
  uint64_t best = UINT64_MAX;
  uint32_t b = 0u;
  for (uint32_t x = 0u; x < m; x++) {
    const uint64_t a_hi = x < j ? v[x][1] : x == j ? hi : v[x - 1u][1];
    const uint64_t b_lo = x + 1u < j ? v[x + 1u][0] : x + 1u == j ? lo : v[x][0];
    if (b_lo - a_hi < best) { best = b_lo - a_hi; b = x; }
  }
  if (b + 1u == j) {
    v[j - 1u][1] = hi;                         // (v[j - 1], new)
  } else if (b == j) {
    v[j][0] = lo;                              // (new, v[j])
  } else {
    const uint32_t a = b < j ? b : b - 1u;     // two old runs (a, a + 1); then insert the new one
    v[a][1] = v[a + 1u][1];
    for (uint32_t x = a + 1u; x + 1u < m; x++) { v[x][0] = v[x + 1u][0]; v[x][1] = v[x + 1u][1]; }
    const uint32_t jj = a < j ? j - 1u : j;
    for (uint32_t x = m - 1u; x > jj; x--) { v[x][0] = v[x - 1u][0]; v[x][1] = v[x - 1u][1]; }
    v[jj][0] = lo; v[jj][1] = hi;
  }
  *n = m;
  return 1;
}
// A run builder: pieces arrive in guest-VA page order (one per page), coalesce while physically contiguous, and are
// inserted (sorted, capped, merged) when a discontinuity ends a run. merged: some insert merged across a gap.
typedef struct { uint64_t (*v)[2]; uint32_t n, cap; uint64_t lo, hi; uint8_t has, merged; } XnBdRunB;
static inline void xn_bd_runb_init(XnBdRunB *b, uint64_t (*v)[2], uint32_t cap) {
  b->v = v; b->n = 0u; b->cap = cap; b->lo = b->hi = 0u; b->has = b->merged = 0u;
}
static inline void xn_bd_runb_piece(XnBdRunB *b, uint64_t lo, uint64_t hi) {
  if (b->has && b->hi == lo) { b->hi = hi; return; }
  if (b->has) b->merged |= (uint8_t)xn_bd_run_insert(b->v, &b->n, b->cap, b->lo, b->hi);
  b->lo = lo; b->hi = hi; b->has = 1u;
}
// Page (pg, physical phys) of guest range [lo, hi): its piece in physical bytes (page << 16 | offset).
static inline void xn_bd_runb_page(XnBdRunB *b, uint64_t lo, uint64_t hi, uint64_t pg, uint32_t phys) {
  const uint64_t pm = (1ull << XN_BD_PG_SHIFT) - 1ull;
  const uint64_t sub_lo = pg == (lo >> XN_BD_PG_SHIFT) ? (lo & pm) : 0ull;
  const uint64_t sub_hi = pg == ((hi - 1ull) >> XN_BD_PG_SHIFT) ? ((hi - 1ull) & pm) + 1ull : pm + 1ull;
  const uint64_t base = (uint64_t)phys << XN_BD_PG_SHIFT;
  xn_bd_runb_piece(b, base + sub_lo, base + sub_hi);
}
static inline uint32_t xn_bd_runb_done(XnBdRunB *b) {
  if (b->has) { b->merged |= (uint8_t)xn_bd_run_insert(b->v, &b->n, b->cap, b->lo, b->hi); b->has = 0u; }
  return b->n;
}
static inline uint64_t xn_bd_runs_bytes(const uint64_t (*v)[2], uint32_t n) {
  uint64_t t = 0u;
  for (uint32_t i = 0; i < n; i++) t += v[i][1] - v[i][0];
  return t;
}
// Add physical runs to the buffer classes (read; write too when write). merged: they hold a superset merge.
static inline void xn_bd_acc_add_runs(XnBdAcc *a, const uint64_t (*v)[2], uint32_t n, int write, int merged) {
  for (uint32_t k = 0; k < n; k++) {
    xn_bd_acc_buf_r(a, v[k][0], v[k][1]);
    if (write) xn_bd_acc_buf_w(a, v[k][0], v[k][1]);
  }
  if (merged) a->merged = 1u;
}
// The test model of memGpuPhysRuns + bd_buf: the same builder over page_at.
static inline uint32_t xn_bd_buf_phys(XnBdAcc *a, uint64_t lo, uint64_t hi, int write, XnBdPageAt page_at, void *ud) {
  if (lo >= hi) return XN_BD_PHYS_OK;
  const uint64_t p0 = lo >> XN_BD_PG_SHIFT, p1 = (hi - 1ull) >> XN_BD_PG_SHIFT;
  if (p1 - p0 + 1ull > XN_BD_PHYS_MAXPG) return XN_BD_PHYS_BIG;
  uint64_t runs[XN_BD_PHYS_MAXRUN][2];
  XnBdRunB b;
  xn_bd_runb_init(&b, runs, XN_BD_PHYS_MAXRUN);
  for (uint64_t p = p0; p <= p1; p++) {
    const uint32_t phys = page_at(ud, p << XN_BD_PG_SHIFT);
    if (phys == XN_BD_PG_NONE) return XN_BD_PHYS_UNBACKED;
    xn_bd_runb_page(&b, lo, hi, p, phys);
  }
  const uint32_t nr = xn_bd_runb_done(&b);
  xn_bd_acc_add_runs(a, (const uint64_t (*)[2])runs, nr, write, b.merged);
  return XN_BD_PHYS_OK;
}

// The BUF_BIG cache. A range of XN_BD_PHYS_MAXPG < pages <= XN_BD_PHYS_MAXWALK (<= 1 GiB) is walked once per (lo, hi, table version) and
// its <= XN_BD_PHYS_MAXRUN runs kept in a direct-mapped cache (a collision overwrites). The runs depend only on [lo, hi) and the GPU
// table, and equal versions mean equal tables (memGpuTableGen), so a hit adds what a fresh walk would. An unbacked range is cached too
// (valid 2: widen). More pages: XN_BD_PHYS_BIG without a walk (widen).
// Single-threaded: one cache per engine, used only on the thread that edits the table.
#define XN_BD_PHYS_MAXWALK 16384u   // pages (1 GiB of guest VA); more: BUF_BIG without a walk
#define XN_BD_BIG_CACHE_N 512u      // power of two
enum { XN_BD_BIG_EMPTY = 0, XN_BD_BIG_OK = 1, XN_BD_BIG_UNBACKED = 2 };
typedef struct {
  uint64_t lo, hi, gen, sl_gen;
  uint64_t runs[XN_BD_PHYS_MAXRUN][2];
  uint8_t valid;    // XN_BD_BIG_EMPTY / _OK / _UNBACKED
  uint8_t nr;
  uint8_t merged;   // the runs hold more bytes than [lo, hi) (a superset merge)
  uint8_t has_sl;   // exact per-page SharedLinear hit during the walk, before runs merge
} XnBdBigEntry;
typedef struct {
  XnBdBigEntry e[XN_BD_BIG_CACHE_N];
  uint64_t lookups, hits, walks, huge;   // diagnostics (plain counters)
} XnBdBigCache;
// walk(ud, lo, hi, runs, cap, &nr): XN_BD_PHYS_OK with nr runs, or anything else (unbacked: nothing reported).
typedef uint32_t (*XnBdWalk)(void *ud, uint64_t lo, uint64_t hi, uint64_t (*runs)[2], uint32_t cap, uint32_t *nr);
typedef uint32_t (*XnBdWalkSl)(void *ud, uint64_t lo, uint64_t hi, uint64_t (*runs)[2], uint32_t cap, uint32_t *nr, int *has_sl);
static inline uint32_t xn_bd_big_slot(uint64_t lo, uint64_t hi) {
  uint64_t h = lo ^ (hi * 0x9E3779B97F4A7C15ull);
  h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
  return (uint32_t)h & (XN_BD_BIG_CACHE_N - 1u);
}
// BUF_BIG lookup with cached has_sl keyed by (lo, hi, gen, sl_gen).
static inline uint32_t xn_bd_big_get_sl(XnBdBigCache *c, uint64_t lo, uint64_t hi, uint64_t gen, uint64_t sl_gen,
                                        XnBdWalkSl walk, void *ud, const XnBdBigEntry **out, int *hit) {
  *out = NULL; *hit = 0;
  c->lookups++;
  const uint64_t npg = ((hi - 1ull) >> XN_BD_PG_SHIFT) - (lo >> XN_BD_PG_SHIFT) + 1ull;
  if (npg > (uint64_t)XN_BD_PHYS_MAXWALK) { c->huge++; return XN_BD_PHYS_BIG; }
  XnBdBigEntry *e = &c->e[xn_bd_big_slot(lo, hi)];
  if (e->valid != XN_BD_BIG_EMPTY && e->lo == lo && e->hi == hi && e->gen == gen && e->sl_gen == sl_gen) {
    c->hits++; *hit = 1;
  } else {
    c->walks++;
    uint32_t nr = 0u;
    int has_sl = 0;
    e->lo = lo; e->hi = hi; e->gen = gen; e->sl_gen = sl_gen; e->nr = 0u; e->merged = 0u; e->has_sl = 0u;
    if (walk(ud, lo, hi, e->runs, XN_BD_PHYS_MAXRUN, &nr, &has_sl) == XN_BD_PHYS_OK && nr <= XN_BD_PHYS_MAXRUN) {
      e->nr = (uint8_t)nr;
      e->merged = (uint8_t)(xn_bd_runs_bytes((const uint64_t (*)[2])e->runs, nr) > hi - lo);
      e->has_sl = (uint8_t)(has_sl != 0);
      e->valid = XN_BD_BIG_OK;
    } else {
      e->valid = XN_BD_BIG_UNBACKED;
    }
  }
  if (e->valid != XN_BD_BIG_OK) return XN_BD_PHYS_UNBACKED;
  *out = e;
  return XN_BD_PHYS_OK;
}
// Look up / fill the entry of [lo, hi) at version gen (lo < hi). Returns XN_BD_PHYS_OK (*out: the entry, runs valid),
// XN_BD_PHYS_UNBACKED or XN_BD_PHYS_BIG (> XN_BD_PHYS_MAXWALK pages, nothing walked or cached). *hit: served from cache.
static inline uint32_t xn_bd_big_get(XnBdBigCache *c, uint64_t lo, uint64_t hi, uint64_t gen, XnBdWalk walk, void *ud,
                                     const XnBdBigEntry **out, int *hit) {
  *out = NULL; *hit = 0;
  c->lookups++;
  const uint64_t npg = ((hi - 1ull) >> XN_BD_PG_SHIFT) - (lo >> XN_BD_PG_SHIFT) + 1ull;
  if (npg > (uint64_t)XN_BD_PHYS_MAXWALK) { c->huge++; return XN_BD_PHYS_BIG; }
  XnBdBigEntry *e = &c->e[xn_bd_big_slot(lo, hi)];
  if (e->valid != XN_BD_BIG_EMPTY && e->lo == lo && e->hi == hi && e->gen == gen) {
    c->hits++; *hit = 1;
  } else {
    c->walks++;
    uint32_t nr = 0u;
    e->lo = lo; e->hi = hi; e->gen = gen; e->sl_gen = 0u; e->nr = 0u; e->merged = 0u; e->has_sl = 0u;
    if (walk(ud, lo, hi, e->runs, XN_BD_PHYS_MAXRUN, &nr) == XN_BD_PHYS_OK && nr <= XN_BD_PHYS_MAXRUN) {
      e->nr = (uint8_t)nr;
      e->merged = (uint8_t)(xn_bd_runs_bytes((const uint64_t (*)[2])e->runs, nr) > hi - lo);
      e->valid = XN_BD_BIG_OK;
    } else {
      e->valid = XN_BD_BIG_UNBACKED;
    }
  }
  if (e->valid != XN_BD_BIG_OK) return XN_BD_PHYS_UNBACKED;
  *out = e;
  return XN_BD_PHYS_OK;
}
// The test model's walker: memGpuPhysRuns over page_at (the same builder). ud: an XnBdPageWalk.
typedef struct { XnBdPageAt page_at; void *ud; } XnBdPageWalk;
static inline uint32_t xn_bd_page_walk(void *ud, uint64_t lo, uint64_t hi, uint64_t (*runs)[2], uint32_t cap, uint32_t *nr) {
  const XnBdPageWalk *w = (const XnBdPageWalk *)ud;
  *nr = 0u;
  XnBdRunB b;
  xn_bd_runb_init(&b, runs, cap);
  for (uint64_t p = lo >> XN_BD_PG_SHIFT, p1 = (hi - 1ull) >> XN_BD_PG_SHIFT; p <= p1; p++) {
    const uint32_t phys = w->page_at(w->ud, p << XN_BD_PG_SHIFT);
    if (phys == XN_BD_PG_NONE) return XN_BD_PHYS_UNBACKED;
    xn_bd_runb_page(&b, lo, hi, p, phys);
  }
  *nr = xn_bd_runb_done(&b);
  return XN_BD_PHYS_OK;
}
// The test model of bd_buf for any size: <= XN_BD_PHYS_MAXPG pages walk directly, more go through the cache. BIG / UNBACKED: nothing
// added, the caller widens.
static inline uint32_t xn_bd_buf_phys_cached(XnBdAcc *a, XnBdBigCache *c, uint64_t gen, uint64_t lo, uint64_t hi,
                                             int write, XnBdPageAt page_at, void *ud) {
  if (lo >= hi) return XN_BD_PHYS_OK;
  const uint32_t r = xn_bd_buf_phys(a, lo, hi, write, page_at, ud);
  if (r != XN_BD_PHYS_BIG) return r;
  XnBdPageWalk w = {page_at, ud};
  const XnBdBigEntry *e;
  int hit;
  const uint32_t g = xn_bd_big_get(c, lo, hi, gen, xn_bd_page_walk, &w, &e, &hit);
  if (g == XN_BD_PHYS_OK) xn_bd_acc_add_runs(a, (const uint64_t (*)[2])e->runs, e->nr, write, e->merged);
  return g;
}

static inline int xn_bd_acc_empty(const XnBdAcc *a) {
  return !(a->buf_r_all | a->buf_w_all | a->tex_r_all | a->tex_w_all | a->alias | a->inexact |
           a->nbr | a->nbw | a->ntr | a->ntw);
}

// Two sorted, disjoint range lists: 1 if any pair overlaps (two-pointer sweep).
static inline int xn_bd_ranges_hit(const XnBdRange *a, uint32_t na, const XnBdRange *b, uint32_t nb) {
  uint32_t i = 0u, j = 0u;
  while (i < na && j < nb) {
    if (a[i].lo < b[j].hi && b[j].lo < a[i].hi) return 1;
    if (a[i].hi <= b[j].hi) i++; else j++;
  }
  return 0;
}
static inline int xn_bd_keys_hit(const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb) {
  for (uint32_t i = 0; i < na; i++)
    for (uint32_t j = 0; j < nb; j++)
      if (a[i] == b[j]) return 1;
  return 0;
}
// A shared key conflicts only when its two subresource boxes intersect.
static inline int xn_bd_keys_hit_box(const uint64_t *a, const uint64_t *ab, uint32_t na, const uint64_t *b,
                                     const uint64_t *bb, uint32_t nb) {
  for (uint32_t i = 0; i < na; i++)
    for (uint32_t j = 0; j < nb; j++)
      if (a[i] == b[j] && !(XN_BD_NEG & XN_BD_NEG_BOX) && !xn_bd_box_disjoint(ab[i], bb[j])) return 1;
  return 0;
}
// One class of the producer side against one of the consumer side: 0 disjoint (or a side empty), 1 exact overlap,
// 2 the producer side is unbounded, 3 the consumer side is.
static inline int xn_bd_cls_buf(const XnBdRange *p, uint32_t np, uint32_t pall, const XnBdRange *c, uint32_t nc, uint32_t call) {
  if (!(np || pall) || !(nc || call)) return 0;
  if (pall) return 2;
  if (call) return 3;
  return xn_bd_ranges_hit(p, np, c, nc);
}
static inline int xn_bd_cls_tex(const uint64_t *p, const uint64_t *pb, uint32_t np, uint32_t pall, const uint64_t *c,
                                const uint64_t *cb, uint32_t nc, uint32_t call) {
  if (XN_BD_NEG & XN_BD_NEG_TEX) return 0; // negative control: textures never conflict
  if (!(np || pall) || !(nc || call)) return 0;
  if (pall) return 2;
  if (call) return 3;
  return xn_bd_keys_hit_box(p, pb, np, c, cb, nc);
}
static inline uint32_t xn_bd_cls_reason(int k, uint32_t exact_reason) {
  return k == 1 ? exact_reason : k == 2 ? (uint32_t)XN_BD_F_INEXACT_P : (uint32_t)XN_BD_F_INEXACT_C;
}

// The test that decided a flush (diagnostics only).
enum {
  XN_BD_T_NONE = 0, XN_BD_T_INEX_P, XN_BD_T_ALIAS_P, XN_BD_T_INEX_C, XN_BD_T_ALIAS_C,
  XN_BD_T_BUF_RAW, XN_BD_T_TEX_RAW, XN_BD_T_BUF_WAW, XN_BD_T_TEX_WAW, XN_BD_T_BUF_WAR, XN_BD_T_TEX_WAR
};
// The proof: XN_BD_OK only when all six intersections (RAW / WAW / WAR, buffers and textures) are provably empty. *test: the test that
// failed (XN_BD_T_*). sl_active != 0 (SharedLinear textures exist): an unbounded texture class widens the matching buffer class too.
static inline uint32_t xn_bd_conflict_ex_sl(const XnBdAcc *pre, const XnBdAcc *c, int sl_active, uint32_t *test) {
  int k;
  *test = XN_BD_T_NONE;
#define XN_BD_FAIL(t, r) do { *test = (t); return (r); } while (0)
  if (pre->inexact) XN_BD_FAIL(XN_BD_T_INEX_P, XN_BD_F_INEXACT_P);
  if (pre->alias && !(XN_BD_NEG & XN_BD_NEG_ALIAS)) XN_BD_FAIL(XN_BD_T_ALIAS_P, XN_BD_F_ALIAS_P);
  if (c->inexact) XN_BD_FAIL(XN_BD_T_INEX_C, XN_BD_F_INEXACT_C);
  if (c->alias && !(XN_BD_NEG & XN_BD_NEG_ALIAS)) XN_BD_FAIL(XN_BD_T_ALIAS_C, XN_BD_F_ALIAS_C);
  const int sl = sl_active && !(XN_BD_NEG & XN_BD_NEG_SL);
  const uint32_t p_bw_all = pre->buf_w_all | (sl ? pre->tex_w_all : 0u);
  const uint32_t p_br_all = pre->buf_r_all | (sl ? pre->tex_r_all : 0u);
  const uint32_t c_br_all = c->buf_r_all | (sl ? c->tex_r_all : 0u);
  const uint32_t c_bw_all = c->buf_w_all | (sl ? c->tex_w_all : 0u);
  if (!(XN_BD_NEG & XN_BD_NEG_RAW)) {
    if ((k = xn_bd_cls_buf(pre->bw, pre->nbw, p_bw_all, c->br, c->nbr, c_br_all))) XN_BD_FAIL(XN_BD_T_BUF_RAW, xn_bd_cls_reason(k, XN_BD_F_RAW));
    if ((k = xn_bd_cls_tex(pre->tw, pre->twb, pre->ntw, pre->tex_w_all, c->tr, c->trb, c->ntr, c->tex_r_all))) XN_BD_FAIL(XN_BD_T_TEX_RAW, xn_bd_cls_reason(k, XN_BD_F_RAW));
  }
  if (!(XN_BD_NEG & XN_BD_NEG_WAW)) {
    if ((k = xn_bd_cls_buf(pre->bw, pre->nbw, p_bw_all, c->bw, c->nbw, c_bw_all))) XN_BD_FAIL(XN_BD_T_BUF_WAW, xn_bd_cls_reason(k, XN_BD_F_WAW));
    if ((k = xn_bd_cls_tex(pre->tw, pre->twb, pre->ntw, pre->tex_w_all, c->tw, c->twb, c->ntw, c->tex_w_all))) XN_BD_FAIL(XN_BD_T_TEX_WAW, xn_bd_cls_reason(k, XN_BD_F_WAW));
  }
  if (!(XN_BD_NEG & XN_BD_NEG_WAR)) {
    if ((k = xn_bd_cls_buf(pre->br, pre->nbr, p_br_all, c->bw, c->nbw, c_bw_all))) XN_BD_FAIL(XN_BD_T_BUF_WAR, xn_bd_cls_reason(k, XN_BD_F_WAR));
    if ((k = xn_bd_cls_tex(pre->tr, pre->trb, pre->ntr, pre->tex_r_all, c->tw, c->twb, c->ntw, c->tex_w_all))) XN_BD_FAIL(XN_BD_T_TEX_WAR, xn_bd_cls_reason(k, XN_BD_F_WAR));
  }
#undef XN_BD_FAIL
  return XN_BD_OK;
}
static inline uint32_t xn_bd_conflict_ex(const XnBdAcc *pre, const XnBdAcc *c, uint32_t *test) {
  return xn_bd_conflict_ex_sl(pre, c, 0, test);
}
static inline uint32_t xn_bd_conflict(const XnBdAcc *pre, const XnBdAcc *c) {
  uint32_t t;
  return xn_bd_conflict_ex(pre, c, &t);
}
// The why bits that decided an inexact_p / inexact_c flush: those of the failing side's one class the deciding test found unbounded (or
// its inexact bits), never the bits of a class that did not conflict. 0 otherwise.
static inline uint16_t xn_bd_why_decisive(uint32_t r, uint32_t test, const XnBdAcc *pre, const XnBdAcc *c) {
  if (r == XN_BD_F_INEXACT_P && pre) {
    switch (test) {
      case XN_BD_T_INEX_P: return pre->why_inex;
      case XN_BD_T_BUF_RAW: case XN_BD_T_BUF_WAW: return pre->why_ball_w;
      case XN_BD_T_BUF_WAR: return pre->why_ball_r;
      case XN_BD_T_TEX_RAW: case XN_BD_T_TEX_WAW: return pre->why_tall_w;
      case XN_BD_T_TEX_WAR: return pre->why_tall_r;
      default: return 0u;
    }
  }
  if (r == XN_BD_F_INEXACT_C && c) {
    switch (test) {
      case XN_BD_T_INEX_C: return c->why_inex;
      case XN_BD_T_BUF_RAW: return c->why_ball_r;
      case XN_BD_T_BUF_WAW: case XN_BD_T_BUF_WAR: return c->why_ball_w;
      case XN_BD_T_TEX_RAW: return c->why_tall_r;
      case XN_BD_T_TEX_WAW: case XN_BD_T_TEX_WAR: return c->why_tall_w;
      default: return 0u;
    }
  }
  return 0u;
}
// A texture RAW (pre's exact writes vs the consumer's exact reads, cr: the consumer's (key, view box) reads): 1 when every conflicting
// key's boxes are disjoint (pre's per-key write bounding box vs each view of c), 0 when one overlaps, 2 unknown (a box list overflowed,
// or no conflicting key found in cr).
static inline uint32_t xn_bd_tex_raw_boxes(const XnBdBoxes *bx, const XnBdAcc *pre, const XnBdKeyBox *cr, uint32_t ncr,
                                           int cr_ovf) {
  if (!bx || bx->pw_ovf || cr_ovf) return 2u;
  uint32_t hits = 0u;
  for (uint32_t i = 0; i < ncr; i++) {
    if (!xn_bd_keys_hit(pre->tw, pre->ntw, &cr[i].key, 1u)) continue;
    uint32_t j = 0u;
    while (j < bx->npw && bx->pw[j].key != cr[i].key) j++;
    if (j == bx->npw) return 2u;
    if (!xn_bd_box_disjoint(bx->pw[j].box, cr[i].box)) return 0u;
    hits++;
  }
  return hits ? 1u : 2u;
}

static inline void xn_bd_reset(XnBdState *st) {
  st->active = st->untracked_dirty = st->alias_bar = 0u;
  st->ndef = 0u;
  xn_bd_acc_clear(&st->pre);
  xn_bd_acc_clear(&st->cur);
  if (__builtin_expect(st->box != NULL, 0)) { st->box->npw = st->box->ncw = 0u; st->box->pw_ovf = st->box->cw_ovf = 0u; }
}
// A hardware barrier cleared the encoder's Dispatch producers: the epoch ends. extra = 1 when this barrier is an extra one (a deferred
// request served by another op or carried out of the encoder), so the deferrals absorbed by it save one barrier fewer.
static inline void xn_bd_on_hw_barrier(XnBdState *st, uint32_t extra) {
  if (st->ndef > extra) st->stats.saved_barriers += (uint64_t)(st->ndef - extra);
  xn_bd_reset(st);
}
// An encoder-scope Dispatch->Dispatch barrier with at least Device visibility makes non-aliased Dispatch writes visible and ends the
// epoch, even when BAR_VIS_MODE=2 leaves encDirtyForDisp set for a later ResourceAlias flush. A None (WAR-only) barrier does not publish
// prior writes and must not reset untracked_dirty.
static inline int xn_bd_vis_ends_epoch(int has_device_vis) {
  return has_device_vis ? 1 : 0;
}
static inline int xn_bd_stage_end_resets_epoch(int keep, int emitted_disp_dev, int enc_disp_dirty) {
  return (!keep && (emitted_disp_dev || !enc_disp_dirty)) ? 1 : 0;
}
// The encoder ends. A deferred request stays pending and is served by the next consumer's queue barrier.
static inline void xn_bd_on_shut(XnBdState *st) {
  if (st->ndef) st->stats.flushed_shut++;
  xn_bd_on_hw_barrier(st, st->ndef ? 1u : 0u);
}
// A guest barrier added (or kept) a Dispatch request on the open encoder. Everything recorded so far precedes it.
static inline void xn_bd_on_guest_barrier(XnBdState *st, int is_alias) {
  if (XN_BD_NEG & XN_BD_NEG_TRANSITIVE) {
    // negative control: forget the dispatches ordered by the earlier (still deferred) barriers
    xn_bd_acc_copy(&st->pre, &st->cur);
  } else {
    xn_bd_acc_union(&st->pre, &st->cur);
  }
  xn_bd_acc_clear(&st->cur);
  if (__builtin_expect(st->box != NULL, 0)) {   // diagnostics: pre's write boxes follow pre
    XnBdBoxes *b = st->box;
    if (XN_BD_NEG & XN_BD_NEG_TRANSITIVE) { b->npw = 0u; b->pw_ovf = 0u; }
    for (uint32_t i = 0; i < b->ncw; i++) xn_bd_box_add(b->pw, &b->npw, &b->pw_ovf, b->cw[i].key, b->cw[i].box);
    b->pw_ovf |= b->cw_ovf;
    b->ncw = 0u; b->cw_ovf = 0u;
  }
  st->active = 1u;
  if (st->untracked_dirty) st->pre.inexact = 1u;
  if (is_alias && !(XN_BD_NEG & XN_BD_NEG_ALIAS)) { st->alias_bar = 1u; if (!st->alias_soft) st->pre.inexact = 1u; }
}
// An untracked producer or request: an xnative kernel / blit / RT / label op, a non-dispatch stream op, an ordering
// point, an indirect-run fold in mode 1. Whatever it wrote or asked for is unknown, so no proof holds until the next
// hardware barrier. A request it made orders everything so far (pre |= cur, inexact).
static inline void xn_bd_on_untracked(XnBdState *st) {
  st->untracked_dirty = 1u;
  st->active = 1u;
  st->pre.inexact = 1u; // pre now absorbs cur at the next guest barrier: lists are moot once inexact
}
// The state-only part of the proof (no consumer set needed): XN_BD_OK when a consumer may still be proven.
static inline uint32_t xn_bd_pre_reason(const XnBdState *st, int is_indirect, int mode) {
  if (!st->active || st->untracked_dirty) return XN_BD_F_UNTRACKED;
  if (st->alias_bar && st->alias_soft < 2u) return XN_BD_F_ALIAS_BAR;
  if (st->pre.inexact) return XN_BD_F_INEXACT_P;
  if (st->pre.alias && !(XN_BD_NEG & XN_BD_NEG_ALIAS)) return XN_BD_F_ALIAS_P;
  if (is_indirect && mode == XN_BD_MODE_DIRECT) return XN_BD_F_IND;
  return XN_BD_OK;
}
static inline void xn_bd_count_alias_src(XnBdState *st, const XnBdAcc *c) {
  if (c->alias_cb) st->stats.alias_cb++;
  if (c->alias_srv) st->stats.alias_srv++;
  if (c->alias_uav) st->stats.alias_uav++;
}
// Diagnostics: an inexact_p / inexact_c flush, by the failing side's why bits.
static inline void xn_bd_count_why(XnBdState *st, uint16_t why) {
  if (!(why & (uint16_t)~XN_BD_WHY(XN_BD_WHY_D1_BOUND))) st->stats.why_none++;   // D1_BOUND never widens anything
  for (uint32_t b = 0; b < XN_BD_WHY_N; b++) if (why & XN_BD_WHY(b)) st->stats.why[b]++;
}
// One deferral opportunity flushed for reason r (classified before the barrier is emitted).
static inline void xn_bd_count_flush(XnBdState *st, uint32_t r) {
  st->stats.opps++;
  st->stats.flushed[r < XN_BD_F_N ? r : 0u]++;
}
// With st->diag: the deciding test and decisive why bits of an opportunity counted with reason r.
static inline void xn_bd_diag_note(XnBdState *st, uint32_t r, uint32_t test, const XnBdAcc *c) {
  const uint16_t w = xn_bd_why_decisive(r, test, &st->pre, c);
  st->last_test = (uint8_t)test;
  st->last_why2 = w;
  if (r == XN_BD_F_INEXACT_P || r == XN_BD_F_INEXACT_C) {
    uint64_t *v = r == XN_BD_F_INEXACT_P ? st->stats.why2_p : st->stats.why2_c;
    if (!w && r == XN_BD_F_INEXACT_C) st->stats.why2_none_c++;
    for (uint32_t b = 0; b < XN_BD_WHY_N; b++) if (w & XN_BD_WHY(b)) v[b]++;
  } else if (r == XN_BD_F_RAW) {
    if (test == XN_BD_T_BUF_RAW) {
      st->stats.raw_buf++;
      if (st->pre.merged || (c && c->merged)) st->stats.raw_buf_merged++;
    } else st->stats.raw_tex++;
  }
}
// A state-only flush (xn_bd_pre_reason != XN_BD_OK, no consumer set): counted like xn_bd_decide's.
static inline void xn_bd_count_pre_flush(XnBdState *st, uint32_t r) {
  xn_bd_count_flush(st, r);
  if (r == XN_BD_F_INEXACT_P) xn_bd_count_why(st, st->pre.why);
  if (__builtin_expect(st->diag, 0)) xn_bd_diag_note(st, r, r == XN_BD_F_INEXACT_P ? XN_BD_T_INEX_P : XN_BD_T_NONE, NULL);
}
// The full decision for consumer c (a title dispatch whose need_stage would emit the Dispatch -> Dispatch encoder
// barrier). Returns the reason: XN_BD_OK = provably independent of pre (deferral counted). The caller skips the
// barrier only in modes 1 / 2 and only on XN_BD_OK (xn_bd_try_defer); shadow mode emits it either way.
static inline uint32_t xn_bd_decide(XnBdState *st, const XnBdAcc *c, int is_indirect, int mode) {
  uint32_t r = xn_bd_pre_reason(st, is_indirect, mode), test = r == XN_BD_F_INEXACT_P ? XN_BD_T_INEX_P : XN_BD_T_NONE;
  if (r == XN_BD_OK) r = xn_bd_conflict_ex_sl(&st->pre, c, st->sl_active, &test);
  if (__builtin_expect(st->diag, 0)) xn_bd_diag_note(st, r, test, c);
  if (r == XN_BD_F_ALIAS_C) xn_bd_count_alias_src(st, c);
  if (r == XN_BD_F_INEXACT_P) xn_bd_count_why(st, st->pre.why);
  else if (r == XN_BD_F_INEXACT_C) xn_bd_count_why(st, c->why);
  if (r == XN_BD_OK) {
    st->stats.opps++; st->stats.deferred++; st->ndef++;
    if (is_indirect) st->stats.deferred_ind++;
  }
  else xn_bd_count_flush(st, r);
  return r;
}
// 1: skip the hardware barrier now (pendingForDisp / encDirtyForDisp stay set). 0: emit it.
static inline int xn_bd_try_defer(XnBdState *st, const XnBdAcc *c, int is_indirect, int mode) {
  if (mode != XN_BD_MODE_DIRECT && mode != XN_BD_MODE_ALL && mode != XN_BD_MODE_SHADOW) return 0;
  const uint32_t r = xn_bd_decide(st, c, is_indirect, mode);
  return r == XN_BD_OK && mode != XN_BD_MODE_SHADOW;
}
// A title dispatch ran in the epoch (after its barrier decision).
static inline void xn_bd_record_dispatch(XnBdState *st, const XnBdAcc *c) {
  xn_bd_acc_union(&st->cur, c);
  st->stats.coll_disp++;
}

#ifdef __cplusplus
}
#endif
#endif
