// exec_bar_vis.h: which visibility option a barrier gets (XNATIVE_BAR_VIS_MODE). Pure C, checked by unit tests without Metal.
// MTL4VisibilityOptionDevice makes writes visible device-wide; MTL4VisibilityOptionResourceAlias also flushes so that aliased virtual
// addresses (two GPU VAs over the same physical bytes) are consistent. exec_metal.m's VIS is Device | ResourceAlias.
// Where aliases exist:
// - Guest memory: sparse MTLBuffer windows over placement-heap pages (mem.m). A page mapped at more than one guest VA, an unmapped page,
//   and the STEP overlap between adjacent windows are aliases; memGpuRangeAliased() reports exactly these.
// - MTLTextures are their own allocations. Traffic between them and guest memory is explicit copies, which carry their own barriers (kind
//   7) and set encAliasDirty.
// - D3D12 ALIASING barriers are emulated (texActivate / DiscardResource) and forwarded as EXEC_BARRIER_NEEDS_ALIAS |
//   EXEC_BARRIER_EXPLICIT_ALIAS (ALL -> ALL).
// Modes (cumulative):
// 0 a barrier is Device only when every request it consumes is scoped: a named range of <= 256 pages, not NEEDS_ALIAS, no COPY producer
// or consumer, memGpuRangeAliased() == 0.
// 1 as 0, but a COPY consumer no longer disqualifies the scope: that half goes to pendingForBlit and is always VIS; only the Dispatch /
// Geometry / Pixel half may be Device. See xnBarScopeReason().
// 2 also Device for a barrier whose producers and consumers are both exactly Dispatch, unless an explicit alias request is pending, the
// encoder (for a queue barrier: an earlier one) did alias-dirty work (blit / AS / conversion / jobs), a SharedLinear resource was touched
// since the last full ResourceAlias barrier (`sl_touched`), or ResourceState is involved.
// 3 Device for every guest-driven barrier (fw/fr/prev/want/enc_d/enc_b/inside) except what mode 2 keeps (explicit_alias, per-consumer
// alias_dirty and sl_touched, need_rs, RS/AS stage bits).
// Jobs (7), translator (8) and forced (9) barriers are the same in every mode. A Device barrier never clears producer dirty state, so a
// later alias edge still finds its producer.
#ifndef XNATIVE_EXEC_BAR_VIS_H
#define XNATIVE_EXEC_BAR_VIS_H
#include <stdint.h>

enum { XN_BV_MODE_BASE = 0u, XN_BV_MODE_SOUND = 1u, XN_BV_MODE_DISPATCH = 2u, XN_BV_MODE_ALIAS_ONLY = 3u, XN_BV_MODE_MAX = 3u };

// Stage classes, independent of MTLStages (exec_metal.m converts).
enum { XN_BV_DISP = 1u, XN_BV_BLIT = 2u, XN_BV_AS = 4u, XN_BV_RASTER = 8u, XN_BV_RS = 16u };

// Barrier kinds, the BarProf / bp_note() numbering.
enum {
  XN_BV_K_FW = 0u, XN_BV_K_FR = 1u, XN_BV_K_PREV = 2u, XN_BV_K_WANT = 3u, XN_BV_K_ENC_D = 4u, XN_BV_K_ENC_B = 5u,
  XN_BV_K_INSIDE = 6u, XN_BV_K_JOBS = 7u, XN_BV_K_XLAT = 8u, XN_BV_K_FORCED = 9u
};

// Decision outcomes.
enum {
  XN_BV_BASE_DEVICE = 0u,   // the baseline already chose Device: never touched
  XN_BV_KEEP_BASE = 1u,     // VIS kept: mode 0 / 1
  XN_BV_DOWNGRADE = 2u,     // VIS -> Device
  XN_BV_KEEP_EXPLICIT = 3u, // VIS kept: explicit alias / ResourceState / AS / alias-dirty producer / jobs / xlat / forced
  XN_BV_KEEP_CLASS = 4u     // VIS kept: mode 2 class limit (render / blit producer or consumer, want / inside)
};

typedef struct {
  uint32_t mode, kind;
  uint32_t after, before;   // XN_BV_* stage classes
  uint8_t base_alias;       // the baseline decision was VIS
  uint8_t explicit_alias;   // an explicit alias request (D3D12 ALIASING / enhanced UNDEFINED layout) is pending
  uint8_t alias_dirty;      // encoder (or earlier encoder, for queue scope) did blit / AS / conversion / jobs work
  uint8_t sl_touched;       // a SharedLinear resource was touched since the last full ResourceAlias barrier
  uint8_t need_rs;          // the barrier carries the ResourceState sync of a mapping edit
} XnBarVisQ;

static inline uint32_t xnBarVisDecide(const XnBarVisQ *q) {
  if (!q->base_alias) return XN_BV_BASE_DEVICE;
  if (q->mode < XN_BV_MODE_DISPATCH || q->mode > XN_BV_MODE_MAX) return XN_BV_KEEP_BASE;
  if (q->kind >= XN_BV_K_JOBS) return XN_BV_KEEP_EXPLICIT;
  if (!q->after || !q->before) return XN_BV_KEEP_EXPLICIT; // nothing named: never guess
  if (q->mode == XN_BV_MODE_DISPATCH) {
    if (q->kind == XN_BV_K_FR || q->kind == XN_BV_K_WANT || q->kind == XN_BV_K_INSIDE || q->kind == XN_BV_K_ENC_B)
      return XN_BV_KEEP_CLASS;
    if (q->after != XN_BV_DISP || q->before != XN_BV_DISP) return XN_BV_KEEP_CLASS;
  }
  if (q->explicit_alias || q->alias_dirty || q->sl_touched || q->need_rs || ((q->after | q->before) & (XN_BV_RS | XN_BV_AS)))
    return XN_BV_KEEP_EXPLICIT;
  return XN_BV_DOWNGRADE;
}

// First matching reason for XN_BV_KEEP_EXPLICIT (they sum to kept_alias_explicit).
enum {
  XN_BV_KE_KIND = 0u, // kind >= XN_BV_K_JOBS (jobs / xlat / forced)
  XN_BV_KE_XA   = 1u, // explicit D3D12 aliasing request (xaMask)
  XN_BV_KE_RS   = 2u, // need_rs, ResourceState stage bit, or empty after/before
  XN_BV_KE_AD   = 3u, // alias-dirty producer on the waited stage(s)
  XN_BV_KE_SL   = 4u, // SharedLinear dirty producer on the waited stage(s)
  XN_BV_KE_AS   = 5u, // AccelerationStructure stage bit (XN_BV_AS)
  XN_BV_KE_N    = 6u
};
static inline uint32_t xnBarVisKeepReason(const XnBarVisQ *q) {
  if (q->kind >= XN_BV_K_JOBS) return XN_BV_KE_KIND;
  if (q->explicit_alias) return XN_BV_KE_XA;
  if (q->need_rs || ((q->after | q->before) & XN_BV_RS) || !q->after || !q->before) return XN_BV_KE_RS;
  if ((q->after | q->before) & XN_BV_AS) return XN_BV_KE_AS;
  if (q->alias_dirty) return XN_BV_KE_AD;
  return XN_BV_KE_SL;
}

// Per-barrier scope proof, with mode 1's COPY-consumer relaxation. The first failing reason, or XN_BS_OK.
enum {
  XN_BS_OK = 0u, XN_BS_LEAN_OFF, XN_BS_NO_PAGES, XN_BS_NEEDS_ALIAS, XN_BS_BIG, XN_BS_COPY_AFTER, XN_BS_COPY_BEFORE,
  XN_BS_ALIASED, XN_BS_N
};
// pages: barrier.end_page - barrier.first_page; after / before: ExecBarrier stage words (EXEC_STAGE_* | flags).
// range_aliased(ctx) is evaluated last and only when every cheap test passed (it takes the mem lock).
static inline uint32_t xnBarScopeReason(uint32_t mode, int lean, uint32_t pages, uint32_t after, uint32_t before,
                                        uint32_t needs_alias_flag, uint32_t copy_stage,
                                        int (*range_aliased)(void *ctx), void *ctx) {
  if (!lean) return XN_BS_LEAN_OFF;
  if (after & needs_alias_flag) return XN_BS_NEEDS_ALIAS;
  if (!pages) return XN_BS_NO_PAGES;
  if (pages > 256u) return XN_BS_BIG;
  if (after & copy_stage) return XN_BS_COPY_AFTER;
  if ((before & copy_stage) && mode < XN_BV_MODE_SOUND) return XN_BS_COPY_BEFORE;
  if (range_aliased && range_aliased(ctx)) return XN_BS_ALIASED;
  return XN_BS_OK;
}

// Sets xaMask bits only for consumer classes that matched a dirty producer (mg/mf/md/mb != 0); a barrier that waits for nothing would
// otherwise stop later deferrals and downgrades.
static inline uint8_t xnBarXaMaskForHits(int want_xa, uint64_t mg, uint64_t mf, uint64_t md, uint64_t mb,
                                         uint8_t xa_geom, uint8_t xa_frag, uint8_t xa_disp, uint8_t xa_blit) {
  if (!want_xa) return 0u;
  return (uint8_t)((mg ? xa_geom : 0u) | (mf ? xa_frag : 0u) | (md ? xa_disp : 0u) | (mb ? xa_blit : 0u));
}

// Per-stage SharedLinear dirty masks (`slEncDirty`, `slPrevDirtyForDisp`, `slPrevDirtyForRender`). A VIS barrier clears exactly the
// stages it flushed, so an unflushed stage does not hold unrelated ones.
static inline uint64_t xnBarSlClearStages(uint64_t mask, uint64_t flushed_after, int is_vis) {
  return is_vis ? (mask & ~flushed_after) : mask;
}
// Per-consumer SharedLinear dirty check, in the encoder and across encoders. Mirrors xnBarAliasDirtyForBarEx, so a Dispatch-only VIS
// clears only slEncDirtyForDisp and keeps slEncDirtyForBlit / slEncDirtyForRender.
static inline int xnBarSlTouchedForBarEx(uint64_t after, uint32_t before_cls, uint32_t kind, int queue_scope,
                                         uint64_t sl_enc_disp, uint64_t sl_enc_blit, uint64_t sl_enc_render,
                                         uint64_t sl_prev_disp, uint64_t sl_prev_blit, uint64_t sl_prev_render) {
  uint64_t dirty = 0ull;
  const int want_render = (kind == XN_BV_K_FR || (before_cls & XN_BV_RASTER) != 0u);
  const int want_disp   = ((before_cls & (XN_BV_DISP | XN_BV_AS)) != 0u);
  const int want_blit   = ((before_cls & XN_BV_BLIT) != 0u);
  if (want_render) dirty |= sl_enc_render | (queue_scope ? sl_prev_render : 0ull);
  if (want_disp)   dirty |= sl_enc_disp   | (queue_scope ? sl_prev_disp   : 0ull);
  if (want_blit)   dirty |= sl_enc_blit   | (queue_scope ? sl_prev_blit   : 0ull);
  if (!want_render && !want_disp && !want_blit)
    dirty |= (sl_enc_disp | sl_enc_blit | sl_enc_render) |
             (queue_scope ? (sl_prev_disp | sl_prev_blit | sl_prev_render) : 0ull);
  return (after & dirty) != 0ull ? 1 : 0;
}
static inline int xnBarSlTouchedForNoteEx(uint64_t ma, int before_disp, int before_blit, int before_render,
                                          uint64_t sl_enc_disp, uint64_t sl_enc_blit, uint64_t sl_enc_render,
                                          uint64_t sl_prev_disp, uint64_t sl_prev_blit, uint64_t sl_prev_render) {
  if (before_disp && (ma & (sl_enc_disp | sl_prev_disp))) return 1;
  if (before_blit && (ma & (sl_enc_blit | sl_prev_blit))) return 1;
  if (before_render && (ma & (sl_enc_render | sl_prev_render))) return 1;
  return 0;
}
// SharedLinear check per resource sub-range; never walks VA gaps between distinct resources. With range_n > 0 each [first_page, end_page)
// is checked:
// - more than 16384 pages, or empty: sl_touched_since_full_bar (not a bounded hit)
// - 1..16384 pages: range_has_sl(ctx, first_page, rp); a hit sets *out_bounded_sl = 1 and returns 1
// With range_n == 0 the hull [hull_first_page, hull_first_page + hull_pages) is checked instead.
typedef struct { uint32_t first_page, end_page; } XnBarPageRange;
static inline int xnBarRangesHaveSharedLinear(int sl_active, uint32_t hull_first_page, uint32_t hull_pages,
                                              const XnBarPageRange *ranges, uint32_t range_n,
                                              int sl_touched_since_full_bar,
                                              int (*range_has_sl)(void *ctx, uint32_t first_page, uint32_t pages),
                                              void *ctx, int *out_bounded_sl) {
  if (out_bounded_sl) *out_bounded_sl = 0;
  if (!sl_active) return 0;
  if (ranges && range_n > 0u) {
    int global_hit = 0;
    for (uint32_t i = 0u; i < range_n; i++) {
      const uint32_t fp = ranges[i].first_page, ep = ranges[i].end_page;
      const uint32_t rp = ep > fp ? ep - fp : 0u;
      if (rp == 0u || rp > 16384u) {
        if (sl_touched_since_full_bar) global_hit = 1;
      } else if (range_has_sl && range_has_sl(ctx, fp, rp)) {
        if (out_bounded_sl) *out_bounded_sl = 1;
        return 1;
      }
    }
    return global_hit;
  }
  if (hull_pages > 0u && hull_pages <= 16384u) {
    const int hit = (range_has_sl && range_has_sl(ctx, hull_first_page, hull_pages)) ? 1 : 0;
    if (out_bounded_sl) *out_bounded_sl = hit;
    return hit;
  }
  return sl_touched_since_full_bar ? 1 : 0;
}
// A TEX_ONLY barrier without NEEDS_ALIAS or SL_TEX names only standalone private MTLTextures (SharedLinear textures set NEEDS_ALIAS |
// SL_TEX in gfxBarrierIncludeRanges). They never alias m->window[] or the SharedLinear heap.
static inline int xnBarIsPrivTexOnly(uint32_t after, uint32_t tex_only_flag,
                                     uint32_t needs_alias_flag, uint32_t sl_tex_flag) {
  return ((after & tex_only_flag) != 0u && (after & (needs_alias_flag | sl_tex_flag)) == 0u) ? 1 : 0;
}
// Alias check per resource for non-SharedLinear memory. 1 iff `range_aliased` reports any sub-range (or the single bounded hull): window
// STEP overlap, window boundary cross, more than one VA, unmapped page, or SharedLinear. To spare the mem lock: XN_BS_OK gives 0, an
// exact-hull XN_BS_ALIASED gives 1, global/overflowed gives 0.
static inline int xnBarRangesAliased(uint32_t scope_why, uint32_t hull_first_page, uint32_t hull_pages,
                                     const XnBarPageRange *ranges, uint32_t range_n,
                                     int (*range_aliased)(void *ctx, uint32_t first_page, uint32_t pages),
                                     void *ctx) {
  if (scope_why == XN_BS_OK) return 0;
  // XN_BS_ALIASED decides only when ranges[] is empty or is the hull xnBarScopeReason() checked: mixed buffer + private-texture barriers
  // carry buffer sub-ranges strictly inside the hull.
  const int hull_eq_single = (ranges && range_n == 1u &&
                              ranges[0].first_page == hull_first_page &&
                              ranges[0].end_page >= ranges[0].first_page &&
                              (ranges[0].end_page - ranges[0].first_page) == hull_pages);
  if (scope_why == XN_BS_ALIASED && (!ranges || range_n == 0u || hull_eq_single)) return 1;
  if (ranges && range_n > 0u) {
    for (uint32_t i = 0u; i < range_n; i++) {
      const uint32_t fp = ranges[i].first_page, ep = ranges[i].end_page;
      const uint32_t rp = ep > fp ? ep - fp : 0u;
      if (rp == 0u) continue;
      if (rp > 16384u) return 1;
      if (range_aliased && range_aliased(ctx, fp, rp)) return 1;
    }
    return 0;
  }
  if (scope_why == XN_BS_LEAN_OFF && hull_pages > 0u && hull_pages <= 256u) {
    return (range_aliased && range_aliased(ctx, hull_first_page, hull_pages)) ? 1 : 0;
  }
  return 0;
}
// Record SharedLinear dirty bits only on an exact bounded hit, or when sl_active && (EXPLICIT_ALIAS || (SL_TEX && !WAR_ONLY)). A pure WAR
// on a texture read does not dirty the memory.
static inline int xnBarSlExplicitAlias(uint32_t after, uint32_t explicit_alias_flag,
                                       uint32_t sl_tex_flag, uint32_t war_only_flag) {
  return (((after & explicit_alias_flag) != 0u) ||
          (((after & sl_tex_flag) != 0u) && ((after & war_only_flag) == 0u))) ? 1 : 0;
}
static inline int xnBarSlShouldCheckBuf(int write, uint64_t sl_enc_dirty, uint64_t disp_stage, int sl_active) {
  return (write && !(sl_enc_dirty & disp_stage) && sl_active) ? 1 : 0;
}
static inline int xnBarSlShouldRecordOnBarrierEx(uint64_t ma_dirty, int bounded_sl,
                                                 int sl_active, int sl_explicit_alias) {
  if (!ma_dirty) return 0;
  return (bounded_sl || (sl_active && sl_explicit_alias)) ? 1 : 0;
}
static inline uint8_t xnBarXaMaskSettle(uint8_t xa_mask,
                                        uint64_t pend_g, uint64_t pend_f, uint64_t pend_d, uint64_t pend_b,
                                        uint8_t xa_g, uint8_t xa_f, uint8_t xa_d, uint8_t xa_b) {
  if (!xa_mask) return 0u;
  if (!pend_g) xa_mask &= (uint8_t)~xa_g;
  if (!pend_f) xa_mask &= (uint8_t)~xa_f;
  if (!pend_d) xa_mask &= (uint8_t)~xa_d;
  if (!pend_b) xa_mask &= (uint8_t)~xa_b;
  return xa_mask;
}

// Per-stage alias-dirty masks (`encAliasDirty`, `prevAliasDirtyFor{Disp,Blit,Render}`), so that a Dispatch-only wait clears its own
// stages and an unflushed Blit does not hold the rest.
static inline uint64_t xnBarAliasClearStages(uint64_t mask, uint64_t flushed_after, int is_vis) {
  return is_vis ? (mask & ~flushed_after) : mask;
}
static inline int xnBarAliasDirtyForBarEx(uint64_t after, uint32_t before_cls, uint32_t kind, int queue_scope,
                                          uint64_t enc_disp, uint64_t enc_blit, uint64_t enc_render,
                                          uint64_t prev_disp, uint64_t prev_blit, uint64_t prev_render) {
  uint64_t dirty = 0ull;
  const int want_render = (kind == XN_BV_K_FR || (before_cls & XN_BV_RASTER) != 0u);
  const int want_disp   = ((before_cls & (XN_BV_DISP | XN_BV_AS)) != 0u);
  const int want_blit   = ((before_cls & XN_BV_BLIT) != 0u);
  if (want_render) dirty |= enc_render | (queue_scope ? prev_render : 0ull);
  if (want_disp)   dirty |= enc_disp   | (queue_scope ? prev_disp   : 0ull);
  if (want_blit)   dirty |= enc_blit   | (queue_scope ? prev_blit   : 0ull);
  if (!want_render && !want_disp && !want_blit)
    dirty |= (enc_disp | enc_blit | enc_render) |
             (queue_scope ? (prev_disp | prev_blit | prev_render) : 0ull);
  return (after & dirty) != 0ull ? 1 : 0;
}
static inline uint32_t xnBarVisParseMode(const char *s) {
  if (!s || !*s) return XN_BV_MODE_BASE;
  if (s[0] >= '0' && s[0] <= '3' && s[1] == 0) return (uint32_t)(s[0] - '0');
  return XN_BV_MODE_BASE; // anything else: the baseline
}

// The mapping of ExecBarrier stage bits to Metal stage masks. EXEC_STAGE_COPY is Dispatch | Blit, not AccelerationStructure; only
// EXEC_STAGE_ALL includes AS.
static inline uint64_t xnBarMapExecStages(uint32_t st,
                                          uint32_t st_geom, uint32_t st_pixel, uint32_t st_comp, uint32_t st_copy,
                                          uint32_t st_all,
                                          uint64_t mtl_geom, uint64_t mtl_frag, uint64_t mtl_disp, uint64_t mtl_blit,
                                          uint64_t mtl_as) {
  if (!st) return 0ull;
  if ((st & st_all) == st_all) return mtl_geom | mtl_frag | mtl_disp | mtl_blit | mtl_as;
  uint64_t m = 0ull;
  if (st & st_geom)  m |= mtl_geom;
  if (st & st_pixel) m |= mtl_frag;
  if (st & st_comp)  m |= mtl_disp;
  if (st & st_copy)  m |= (mtl_disp | mtl_blit);
  return m;
}

// XN_BV_AS is passed to xnBarVisDecide only when AccelerationStructure is part of this barrier edge (or ppInRt is active) and AS was
// produced for the waiting consumer.
static inline uint32_t xnBarVisMaskAs(uint32_t stage_cls, int as_active) {
  return as_active ? stage_cls : (stage_cls & ~XN_BV_AS);
}

// AS counts only inside RT emission (`pp_in_rt`), when `before` consumes AS, or when `after` waits on AS that is dirty for this barrier's
// own consumer (`consumer_as_dirty`).
static inline int xnBarVisAsActive(uint64_t after, uint64_t before, uint64_t as_stage,
                                   uint64_t consumer_as_dirty, int pp_in_rt) {
  if (pp_in_rt) return 1;
  if (before & as_stage) return 1;
  if ((after & as_stage) && (consumer_as_dirty & as_stage)) return 1;
  return 0;
}

// Stage mask for a cross-queue wait or a reset: includes `as_stage` only when an AccelerationStructure build or copy ran on a queue that
// matters.
static inline uint64_t xnBarCrossQueueStages(int any_as, uint64_t all_stages, uint64_t as_stage) {
  return any_as ? all_stages : (all_stages & ~as_stage);
}

// Does t_queue_barrier() on `cur_hw` see a newer commit on any other hardware queue since it last synced with it? A WAIT_LABEL /
// WAIT_FENCE on the same queue returns 0.
static inline int xnBarTqueueBarrierNeedsPeerSync(uint32_t cur_hw, uint32_t n_hw,
                                                  const uint64_t *signaled_ev, const uint64_t *synced_peer_ev,
                                                  const uint64_t *rt_as_gen, const uint64_t *synced_peer_as_gen,
                                                  int *out_peer_as) {
  int need_sync = 0;
  int peer_as = 0;
  if (out_peer_as) *out_peer_as = 0;
  if (n_hw <= 1u || !signaled_ev || !synced_peer_ev) return 0;
  for (uint32_t p = 0u; p < n_hw; p++) {
    if (p == cur_hw) continue;
    if (signaled_ev[p] > synced_peer_ev[p]) {
      need_sync = 1;
      if (rt_as_gen && synced_peer_as_gen && rt_as_gen[p] > synced_peer_as_gen[p]) peer_as = 1;
    }
  }
  if (out_peer_as) *out_peer_as = peer_as;
  return need_sync;
}

// A ticket of queue `cur_hw` begins and asks for wait_ev: which peers' work must it mark as unwaited, so that its first readers get the
// cache barrier that belongs to the wait? Bits 1 << peer. waited_ev: the queue is ordered behind these values. marked_ev: up to here the
// queue's barrier state has the mark. A present puts its waits on queue 0 and marks nothing, so the first can run ahead of the second.
// own_marks 0: a value waited for counts as marked. *out_missed: what only own_marks finds.
static inline uint32_t xnBarPeerMarks(uint32_t cur_hw, uint32_t n_hw, const uint64_t *wait_ev, const uint64_t *waited_ev,
                                      const uint64_t *marked_ev, int own_marks, uint32_t *out_missed) {
  uint32_t marks = 0u, missed = 0u;
  for (uint32_t p = 0u; p < n_hw; p++) {
    if (p == cur_hw) continue;
    if (wait_ev[p] > waited_ev[p]) marks |= 1u << p;
    else if (wait_ev[p] > marked_ev[p]) missed |= 1u << p;
  }
  if (out_missed) *out_missed = missed;
  return own_marks ? marks | missed : marks;
}


// Alias taint after a copy. Reading an aliased source needs VIS before the copy (RAW on src); only an aliased destination (SharedLinear,
// aliased guest buffer, RT/jobs writeback, or unknown) leaves dirty aliased writes after it.
static inline int xnBarCopyPostAliasTaint(int dst_aliased, int in_rt_or_jobs, int unknown_target) {
  return (dst_aliased || in_rt_or_jobs || unknown_target) ? 1 : 0;
}

// Whether note_barrier() checks non-SharedLinear memory for aliases (xnBarRangesAliased). Not for:
// - EXEC_BARRIER_TEX_ONLY: private MTLTextures are never backed by m->window[], and the guest VA of a private texture gives false hits
//   (placed heaps, unmapped GPU-only textures, streaming pools). SharedLinear, RT_ALIAS_SHARE and explicit aliasing are tracked elsewhere
//   (EXEC_BARRIER_SL_TEX, d->rtaTrack, xaMask).
// - EXEC_BARRIER_WAR_ONLY / EXEC_BARRIER_RAR: a producer that only read leaves no dirty cache lines, so ordering is enough.
static inline int xnBarShouldCheckNonSlAlias(uint32_t after, uint32_t tex_only_flag,
                                             uint32_t war_only_flag, uint32_t rar_flag) {
  if (after & tex_only_flag) return 0;
  if (after & (war_only_flag | rar_flag)) return 0;
  return 1;
}

// For counting only: a barrier that passed xnBarShouldCheckNonSlAliasEx and got 0 from xnBarRangesAliased without a look at a page, because it names no ranges.
// 0: it was looked at. 1: global or without ranges, but covered elsewhere (SharedLinear texture: slEncDirty; explicit alias: xaMask) or empty.
// 2: not covered: global (a NULL UAV barrier, an unknown resource). 3: a hull is known, its ranges are not: more than EXEC_BAR_MAX_RANGES of them.
static inline int xnBarAliasUnseen(uint32_t scope_why, uint32_t hull_pages, uint32_t range_n, uint32_t after,
                                   uint32_t needs_alias_flag, uint32_t sl_tex_flag, uint32_t explicit_alias_flag) {
  if (range_n || scope_why == XN_BS_OK || scope_why == XN_BS_ALIASED) return 0;
  if (scope_why == XN_BS_LEAN_OFF && hull_pages && hull_pages <= 256u) return 0;
  if (after & (sl_tex_flag | explicit_alias_flag)) return 1;
  if (hull_pages) return 3;
  return (after & needs_alias_flag) ? 2 : 1;
}

// Skips the memGpuRangeAliased() check when bounded_sl already put the same producer->consumer edges into slEncDirty*/slPrevDirty*.
static inline int xnBarShouldCheckNonSlAliasEx(uint32_t after, uint32_t tex_only_flag,
                                               uint32_t war_only_flag, uint32_t rar_flag,
                                               int bounded_sl) {
  if (bounded_sl) return 0;
  return xnBarShouldCheckNonSlAlias(after, tex_only_flag, war_only_flag, rar_flag);
}

// Producers that can cause note_barrier()'s non-SharedLinear alias taint. Not MTLStageBlit: a blit that writes aliased memory sets
// encAliasDirty itself. Not MTLStageAccelerationStructure: XN_BV_AS always keeps VIS for it.
static inline uint64_t xnBarNoteAliasProducers(uint64_t ma_dirty, uint64_t blit_stage, uint64_t as_stage) {
  return ma_dirty & ~(blit_stage | as_stage);
}

// In the RT blit callbacks (rt_cb_{write,fill,copy}_buf) only guest m->window[] buffers (private storage, length >= STEP = 2 GiB) can
// alias guest memory; our own RT metadata buffers never do.
static inline int xnBarRtBufMayBeGuestWindow(int is_shared_storage, uint64_t buf_len) {
  return (!is_shared_storage && buf_len >= (2ull << 30)) ? 1 : 0;
}

// Alias taint around t_jobs_live().
// - Entry needs VIS iff a job writes back to guest memory (!all_pure_guest_up), reads an aliased guest source (any_src_aliased), or
//   targets a SharedLinear texture (any_dst_sl). It applies to Dispatch / Blit consumers only.
// - Exit needs encAliasDirty only when a job wrote guest memory or targeted a SharedLinear texture.
static inline int xnBarTjobsEntryAlias(int all_pure_guest_up, int any_src_aliased, int any_dst_sl) {
  return (!all_pure_guest_up || any_src_aliased || any_dst_sl) ? 1 : 0;
}
// With XNATIVE_MEM_DECOUPLE=1, pure uploads that are not GPU-resident go through the private upload ring (conv_stage_host_upload) and
// never read m->window[] on the GPU: no alias check.
static inline int xnBarTjobsSrcNeedsAliasCheck(int decouple_on, int gpu_resident) {
  return (decouple_on && !gpu_resident) ? 0 : 1;
}
// The Blit consumer of t_jobs_live() needs taint only when jobs write back, target SharedLinear, or can take the linear direct-blit path
// from aliased guest memory. Swizzled converts read guest memory only in Dispatch.
static inline int xnBarTjobsEntryBlitAlias(int all_pure_guest_up, int any_src_aliased,
                                           int any_direct_blit, int any_dst_sl) {
  return (!all_pure_guest_up || any_dst_sl || (any_src_aliased && any_direct_blit)) ? 1 : 0;
}
static inline int xnBarTjobsExitAlias(int all_pure_guest_up, int any_dst_sl) {
  return (!all_pure_guest_up || any_dst_sl) ? 1 : 0;
}

// Which earlier producers t_jobs_live()'s entry taint covers. For pure uploads to private textures only stages that may have written
// guest buffers (buf_dirty_stages = renderBufDirty | dispBufDirty) can have dirty aliased lines; aliased Blits have tainted themselves
// and AS is covered by XN_BV_AS. Anything else: all of dirty_stages.
static inline uint64_t xnBarTjobsPreWorkMask(int all_pure_guest_up, int any_dst_sl,
                                             uint64_t dirty_stages, uint64_t buf_dirty_stages,
                                             uint64_t blit_stage, uint64_t as_stage) {
  if (!all_pure_guest_up || any_dst_sl) return dirty_stages;
  return (dirty_stages & buf_dirty_stages) & ~(blit_stage | as_stage);
}

// For BUFFER_ONLY barriers: leaves out render stages that wrote no guest buffer (render_buf_dirty), which cannot have dirty aliased
// buffer writes.
static inline uint64_t xnBarFilterBufOnlyRender(uint64_t ma_r, int is_buf_only, uint64_t render_buf_dirty) {
  return is_buf_only ? (ma_r & render_buf_dirty) : ma_r;
}

// The same for Dispatch: a compute shader known to store only to textures (XN_STAGE_STORES_KNOWN && !XN_STAGE_STORES_MEM), or a pure
// texture-upload kernel, leaves no dirty buffer writes (disp_buf_dirty). Mixed barriers are filtered only when
// xnBarNonSlAliasBufFilterOk() allows it.
static inline uint64_t xnBarFilterBufOnlyDisp(uint64_t dirty_stages, int is_buf_only,
                                              uint64_t disp_buf_dirty, uint64_t disp_stage) {
  if (!is_buf_only) return dirty_stages;
  return (dirty_stages & ~disp_stage) | (dirty_stages & disp_stage & disp_buf_dirty);
}
// A mixed buffer + private-texture barrier without NEEDS_ALIAS / EXPLICIT_ALIAS / SL_TEX can alias m->window[] only through its buffer
// sub-ranges, so filtering to buffer-writing producers is sound when BUFFER_ONLY is set or (!alias_flags && sub_range_n > 0).
static inline int xnBarNonSlAliasBufFilterOk(uint32_t after, uint32_t sub_range_n,
                                             uint32_t buf_only_flag, uint32_t needs_alias_flag,
                                             uint32_t explicit_alias_flag, uint32_t sl_tex_flag) {
  if (after & buf_only_flag) return 1;
  if (sub_range_n > 0u && (after & (needs_alias_flag | explicit_alias_flag | sl_tex_flag)) == 0u) return 1;
  return 0;
}

// What a render pass is taken to read, per stage, in co_build_pass(). Narrower than everything only when proven: no pixel stage, a
// non-global MSC ABI, GLOBAL_HEAP without GLOBAL_TEX_READ or a possible global write, or NB_EXACT.
enum {
  XN_CO_GFX_READ_NONE              = 0u, // stage absent (e.g. depth-only shadow pass with ps_absent)
  XN_CO_GFX_READ_MSC_EXACT         = 1u, // non-global MSC ABI: walk res_heap[] for exact buffers & textures
  XN_CO_GFX_READ_MSC_GLOB_BUF_ONLY = 2u, // GLOBAL_HEAP && !GLOBAL_TEX_READ && !global_may_write: buf_r_all=1, exact textures
  XN_CO_GFX_READ_NB_EXACT          = 3u, // native binding with XN_STAGE_STORES_NB_EXACT: walk bind_slots[]
  XN_CO_GFX_READ_ALL               = 4u, // fail-closed: buf_r_all=1, tex_r_all=1
};
static inline uint32_t xnCoGfxStageReadPolicy(int stage_absent, int has_bind, int has_pack_stage,
                                              int rp_or_rt_env, int has_msc_abi, uint32_t abi_flags,
                                              uint32_t abi_n_res_heap, uint32_t max_res_heap,
                                              int global_split_on, int global_may_write,
                                              uint32_t f_legacy_only, uint32_t f_global_heap,
                                              uint32_t f_global_tex_read, uint32_t f_vertex_fetch,
                                              int nb_exact, int has_nb_slots,
                                              uint8_t *out_buf_r_all, uint8_t *out_tex_r_all) {
  if (stage_absent) {
    if (out_buf_r_all) *out_buf_r_all = 0u;
    if (out_tex_r_all) *out_tex_r_all = 0u;
    return XN_CO_GFX_READ_NONE;
  }
  if (!has_bind || has_pack_stage || rp_or_rt_env) {
    if (out_buf_r_all) *out_buf_r_all = 1u;
    if (out_tex_r_all) *out_tex_r_all = 1u;
    return XN_CO_GFX_READ_ALL;
  }
  if (has_msc_abi) {
    if ((abi_flags & f_legacy_only) || abi_n_res_heap > max_res_heap) {
      if (out_buf_r_all) *out_buf_r_all = 1u;
      if (out_tex_r_all) *out_tex_r_all = 1u;
      return XN_CO_GFX_READ_ALL;
    }
    if (abi_flags & f_global_heap) {
      if (out_buf_r_all) *out_buf_r_all = 1u;
      if (!global_split_on || (abi_flags & f_global_tex_read) || global_may_write) {
        if (out_tex_r_all) *out_tex_r_all = 1u;
        return XN_CO_GFX_READ_ALL;
      }
      if (out_tex_r_all) *out_tex_r_all = 0u;
      return XN_CO_GFX_READ_MSC_GLOB_BUF_ONLY;
    }
    if (out_buf_r_all) *out_buf_r_all = (abi_flags & f_vertex_fetch) ? 1u : 0u;
    if (out_tex_r_all) *out_tex_r_all = 0u;
    return XN_CO_GFX_READ_MSC_EXACT;
  }
  if (nb_exact && has_nb_slots) {
    if (out_buf_r_all) *out_buf_r_all = 0u;
    if (out_tex_r_all) *out_tex_r_all = 0u;
    return XN_CO_GFX_READ_NB_EXACT;
  }
  if (out_buf_r_all) *out_buf_r_all = 1u;
  if (out_tex_r_all) *out_tex_r_all = 1u;
  return XN_CO_GFX_READ_ALL;
}

// Where alias dirt came from, for the [BAR_VIS_AD] report.
enum {
  XN_BV_AD_NOTE_BAR  = 0u, // note_barrier (xnBarRangesAliased on written buffer/mixed range)
  XN_BV_AD_COPY_PRE  = 1u, // EXEC_OP_COPY pre-copy aliased range/SL
  XN_BV_AD_COPY_POST = 2u, // EXEC_OP_COPY / copy() post-copy aliased dst
  XN_BV_AD_CLEAR     = 3u, // clear_buf_body / clear() aliased dst
  XN_BV_AD_LABEL     = 4u, // label() / resolve() aliased dst
  XN_BV_AD_TJOBS     = 5u, // t_jobs_live / rt_poison / export_jobs
  XN_BV_AD_SPARSE    = 6u, // sparse_ensure_mapped / promote_sparse_to_dense
  XN_BV_AD_RTA       = 7u, // RT_ALIAS_SHARE (rtaTrack / rta_sync_share_gen)
  XN_BV_AD_RESET     = 8u, // hw_reset_barriers / t_open reset
  XN_BV_AD_OTHER     = 9u, // RT AS/blit / transfer4444 / upgrades / total-order / present
  XN_BV_AD_SITE_N    = 10u
};
// note_barrier() sub-counters for [BAR_VIS_AD].
enum {
  XN_BV_BSUB_BUF   = 0u, // set(bar) with EXEC_BARRIER_BUFFER_ONLY
  XN_BV_BSUB_MIX   = 1u, // set(bar) with mixed (neither TEX_ONLY nor BUFFER_ONLY)
  XN_BV_BSUB_MVA   = 2u, // aliased range had MEM_RB_MULTI_VA (refs > 1)
  XN_BV_BSUB_UNB   = 3u, // aliased range had MEM_RB_UNBACKED (b == 0)
  XN_BV_BSUB_WIN   = 4u, // aliased range had rb == 0 (STEP overlap / slot boundary / SL pin)
  XN_BV_BSUB_BIG   = 5u, // aliased sub-range > 16384 pages (> 1 GiB)
  XN_BV_BSUB_SL_SK   = 6u, // skipped non-SL check because bounded_sl already covered it
  XN_BV_BSUB_FLT0    = 7u, // aliased range hit, but 0 buffer-writing producers remained after filtering
  XN_BV_BSUB_MIX_OVF = 8u, // set(bar) mixed hit with sub_range_n == 0 (hull/overflow fallback)
  XN_BV_BSUB_N       = 9u
};
static inline uint32_t xnBarAdPrimarySite(uint16_t mask) {
  if (!mask) return XN_BV_AD_OTHER;
  uint32_t idx = (uint32_t)__builtin_ctz((unsigned)mask);
  return idx < XN_BV_AD_SITE_N ? idx : XN_BV_AD_OTHER;
}
// Which alias source a [BAR_VIS_AD] hit is counted for: reads only the consumer domains whose dirty mask matched `after`.
static inline uint16_t xnBarAdHitSrcMask(uint64_t after, uint32_t before_cls, uint32_t kind, int queue_scope,
                                         int before_geom,
                                         uint64_t enc_disp, uint64_t enc_blit, uint64_t enc_render,
                                         uint64_t prev_disp, uint64_t prev_blit, uint64_t prev_geom, uint64_t prev_frag,
                                         uint16_t s_enc_disp, uint16_t s_enc_blit, uint16_t s_enc_render,
                                         uint16_t s_prev_disp, uint16_t s_prev_blit, uint16_t s_prev_geom, uint16_t s_prev_frag) {
  uint16_t src = 0u;
  const int want_render = (kind == XN_BV_K_FR || (before_cls & XN_BV_RASTER) != 0u);
  const int want_disp   = ((before_cls & (XN_BV_DISP | XN_BV_AS)) != 0u);
  const int want_blit   = ((before_cls & XN_BV_BLIT) != 0u);
  const int want_all    = (!want_render && !want_disp && !want_blit);
  if (want_render || want_all) {
    if (after & enc_render) src |= s_enc_render;
    if (queue_scope) {
      if (before_geom && (after & prev_geom)) src |= s_prev_geom;
      if (after & prev_frag) src |= s_prev_frag;
    }
  }
  if (want_disp || want_all) {
    if (after & enc_disp) src |= s_enc_disp;
    if (queue_scope && (after & prev_disp)) src |= s_prev_disp;
  }
  if (want_blit || want_all) {
    if (after & enc_blit) src |= s_enc_blit;
    if (queue_scope && (after & prev_blit)) src |= s_prev_blit;
  }
  return src;
}

// Previous-dirty mask for render consumers. A Geometry barrier (before_geom=1) can stand for a Fragment wait too, so it checks (prev_geom
// | prev_frag). A Fragment-only barrier checks and clears only prev_frag, even while dirtyForGeom is non-zero.
static inline uint64_t xnBarRenderPrevMask(int before_geom, uint64_t prev_geom, uint64_t prev_frag) {
  return before_geom ? (prev_geom | prev_frag) : prev_frag;
}

// Which consumers note_barrier() marks SharedLinear / alias dirty: only consumer C (Disp, Blit, Render) that `before` targets and for
// which a producer stage in `ma` is dirty.
typedef struct {
  uint64_t enc_disp, enc_blit, enc_render;
  uint64_t prev_disp, prev_blit, prev_geom, prev_frag;
} XnBarDirtyMasksGF;

static inline XnBarDirtyMasksGF xnBarPropagateNoteDirtyGF(
    uint64_t ma, int before_disp, int before_blit, int before_geom, int before_frag,
    uint64_t enc_dirty_disp, uint64_t enc_dirty_blit, uint64_t enc_prod,
    uint64_t prev_dirty_disp, uint64_t prev_dirty_blit,
    uint64_t dirty_geom, uint64_t dirty_frag,
    uint64_t work_mask, uint64_t render_mask) {
  XnBarDirtyMasksGF add = {0, 0, 0, 0, 0, 0, 0};
  const uint64_t ma_w = ma & work_mask;
  const uint64_t ma_r = ma & render_mask;
  const uint64_t dg = before_geom ? dirty_geom : 0ull;
  const uint64_t df = before_frag ? dirty_frag : 0ull;
  if (ma_w) {
    if (before_disp) {
      add.enc_disp  |= ma_w & enc_dirty_disp;
      add.prev_disp |= ma_w & prev_dirty_disp;
    }
    if (before_blit) {
      add.enc_blit  |= ma_w & enc_dirty_blit;
      add.prev_blit |= ma_w & prev_dirty_blit;
    }
    if (before_geom || before_frag) {
      add.enc_render |= ma_w & (dg | df) & enc_prod;
      add.prev_geom  |= ma_w & dg;
      add.prev_frag  |= ma_w & df;
    }
  }
  if (ma_r) {
    if (before_disp) add.prev_disp |= ma_r & prev_dirty_disp;
    if (before_blit) add.prev_blit |= ma_r & prev_dirty_blit;
    if (before_geom) add.prev_geom |= ma_r & dg;
    if (before_frag) add.prev_frag |= ma_r & df;
  }
  return add;
}
#endif
