// exec_bar_war.h: barrier visibility for write-after-read. Pure C, checked by unit tests without Metal.
// A write-after-read (WAR) barrier only orders execution: no written cache lines need flushing, so MTL4VisibilityOptionNone is enough
// when every pending edge the barrier consumes is strictly EXEC_BARRIER_WAR_ONLY. Any other edge (RAW/WAW/implicit/cross-ticket),
// need_rs, explicit_alias, alias_dirty, a ResourceState/AS stage bit, or a jobs/xlat/forced barrier takes the normal bar_vis() path.
#ifndef XNATIVE_EXEC_BAR_WAR_H
#define XNATIVE_EXEC_BAR_WAR_H

#include <stdint.h>
#include "exec_bar_vis.h"

// Test-only mutation hook (tests/unit/test_exec_bar_war.c --neg); compiles to 0 in production.
#ifndef EXEC_BAR_WAR_NEG
#define EXEC_BAR_WAR_NEG(bit) 0
#endif

enum {
  XN_BW_NEG_EDGE_ALIAS     = 1u << 1,
  XN_BW_NEG_MIXED_NONWAR   = 1u << 2,
  XN_BW_NEG_EXPLICIT_ALIAS = 1u << 3,
  XN_BW_NEG_ALIAS_DIRTY    = 1u << 4,
  XN_BW_NEG_NEED_RS        = 1u << 5,
  XN_BW_NEG_STAGE_RS_AS    = 1u << 6,
  XN_BW_NEG_KIND           = 1u << 7,
  XN_BW_NEG_EMPTY_STAGES   = 1u << 8,
  XN_BW_NEG_PP_RT          = 1u << 9,
};

// Decision outcomes for xnBarWarDecide().
enum {
  XN_BW_NONE              = 0u, // Safe to emit MTL4VisibilityOptionNone
  XN_BW_FB_OFF            = 1u, // .enabled 0 (only in test_exec_bar_war.c)
  XN_BW_FB_MIXED          = 2u, // Not strictly WAR-only (mixed with RAW/WAW/implicit/want)
  XN_BW_FB_KIND           = 3u, // Non-guest barrier kind (jobs/xlat/forced/want/inside)
  XN_BW_FB_EXPLICIT_ALIAS = 4u, // Pending explicit alias request (xaMask)
  XN_BW_FB_ALIAS_DIRTY    = 5u, // Encoder (or prior encoder for queue scope) did alias-dirty work
  XN_BW_FB_NEED_RS        = 6u, // Barrier carries ResourceState sync of a mapping edit
  XN_BW_FB_STAGE          = 7u, // Empty stages, ResourceState/AS stage bit, or ppInRt
  XN_BW_FB_N              = 8u,
};

// Per-incoming-barrier check in note_barrier: strictly WAR_ONLY with no NEEDS_ALIAS / EXPLICIT_ALIAS.
static inline int xnBarWarEdgeOk(uint32_t after, uint32_t war_only_flag, uint32_t bad_alias_flags) {
  if (!(after & war_only_flag)) return 0;
  if ((after & bad_alias_flags) && !EXEC_BAR_WAR_NEG(XN_BW_NEG_EDGE_ALIAS)) return 0;
  return 1;
}

// Pure-C model of a single consumer channel's pending WAR vs non-WAR masks (matches ExecMetal's war* vs pending*|scoped*).
typedef struct {
  uint64_t war;      // stages added strictly by xnBarWarEdgeOk() guest barriers
  uint64_t non_war;  // stages added by any non-WAR guest barrier, implicit barrier, fold, or cross-ticket load
} XnBarWarChan;

static inline void xnBarWarAccum(XnBarWarChan *ch, uint64_t stages, int is_war_edge) {
  if (!stages) return;
  if (is_war_edge) ch->war |= stages;
  else ch->non_war |= stages;
}

static inline int xnBarWarChanPure(const XnBarWarChan *ch) {
  if (!ch->war) return 0;
  if (ch->non_war && !EXEC_BAR_WAR_NEG(XN_BW_NEG_MIXED_NONWAR)) return 0;
  return 1;
}

// Two-channel combination (e.g., first_work `both` = disp & blit, or first_render `geom` subsuming `frag`):
// pure WAR only if the primary channel has WAR bits and NEITHER channel has any non-WAR bits.
static inline int xnBarWarPairPure(const XnBarWarChan *a, const XnBarWarChan *b, int require_b_war) {
  if (!a->war) return 0;
  if (require_b_war && !b->war) return 0;
  if ((a->non_war || b->non_war) && !EXEC_BAR_WAR_NEG(XN_BW_NEG_MIXED_NONWAR)) return 0;
  return 1;
}

// For counting only: the channel with `placed` (requests in the place of a skipped pass, xn_co_route_guest_ex) filed under the
// write-after-read barrier that brought them.
static inline XnBarWarChan xnBarWarChanOld(uint64_t war, uint64_t pending, uint64_t scoped, uint64_t placed) {
  const uint64_t p = pending & placed;
  XnBarWarChan ch = {war | p, (pending & ~p) | scoped};
  return ch;
}

typedef struct {
  uint32_t kind;           // XN_BV_K_* (BarProf / bp_note numbering)
  uint32_t after, before;  // XN_BV_* stage classes
  uint8_t enabled;         // 1; 0 only in test_exec_bar_war.c
  uint8_t war_only;        // 1 iff every accumulated pending edge on this emission is strictly WAR_ONLY
  uint8_t explicit_alias;  // xaMask matches consumer
  uint8_t alias_dirty;     // encAliasDirty || (queue_scope && prevAliasDirty)
  uint8_t need_rs;         // ResourceState sync required
  uint8_t pp_in_rt;        // inside RT acceleration-structure emission
} XnBarWarQ;

static inline uint32_t xnBarWarDecide(const XnBarWarQ *q) {
  if (!q->enabled) return XN_BW_FB_OFF;
  if (!q->war_only && !EXEC_BAR_WAR_NEG(XN_BW_NEG_MIXED_NONWAR)) return XN_BW_FB_MIXED;
  // Never downgrade ordering-point (WANT), intra-encoder flush (INSIDE), jobs, translator, or forced barriers.
  if ((q->kind == XN_BV_K_WANT || q->kind == XN_BV_K_INSIDE || q->kind >= XN_BV_K_JOBS) &&
      !EXEC_BAR_WAR_NEG(XN_BW_NEG_KIND))
    return XN_BW_FB_KIND;
  if (q->explicit_alias && !EXEC_BAR_WAR_NEG(XN_BW_NEG_EXPLICIT_ALIAS)) return XN_BW_FB_EXPLICIT_ALIAS;
  if (q->alias_dirty && !EXEC_BAR_WAR_NEG(XN_BW_NEG_ALIAS_DIRTY)) return XN_BW_FB_ALIAS_DIRTY;
  if (q->need_rs && !EXEC_BAR_WAR_NEG(XN_BW_NEG_NEED_RS)) return XN_BW_FB_NEED_RS;
  if (q->pp_in_rt && !EXEC_BAR_WAR_NEG(XN_BW_NEG_PP_RT)) return XN_BW_FB_STAGE;
  if ((!q->after || !q->before) && !EXEC_BAR_WAR_NEG(XN_BW_NEG_EMPTY_STAGES)) return XN_BW_FB_STAGE;
  if (((q->after | q->before) & (XN_BV_RS | XN_BV_AS)) && !EXEC_BAR_WAR_NEG(XN_BW_NEG_STAGE_RS_AS))
    return XN_BW_FB_STAGE;
  return XN_BW_NONE;
}

#endif
