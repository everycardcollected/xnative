// When a barrier may go out with MTL4VisibilityOptionNone (src/exec/exec_bar_war.h): only with XNATIVE_BAR_WAR_NONE=1, when every edge joined into it
// is EXEC_BARRIER_WAR_ONLY without NEEDS_ALIAS / EXPLICIT_ALIAS, and there is no RAW, WAW or implicit edge, no alias, no need_rs, no ResourceState or
// AS stage, no pp_in_rt, and no WANT / INSIDE / JOBS / XLAT / FORCED barrier. --neg plants one fault at a time (EXEC_BAR_WAR_NEG); each must fail a
// check. Exits 1 printing "NEG CONTROL DETECTED ALL 9/9".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"

static uint32_t g_neg, g_fail, g_checks;
#define EXEC_BAR_WAR_NEG(bit) ((g_neg & (bit)) != 0u)
#include "exec_bar_war.h"
#include "exec_bd_co.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static int mock_range_aliased_yes(void *ctx) { (void)ctx; return 1; }
static int mock_range_aliased_no(void *ctx) { (void)ctx; return 0; }
// Mock per-page SL callback where only physical/guest page *(uint32_t *)ctx is SL-pinned.
static int mock_range_has_sl_page(void *ctx, uint32_t first_page, uint32_t pages) {
  const uint32_t sl_page = *(const uint32_t *)ctx;
  return (pages > 0u && sl_page >= first_page && sl_page < first_page + pages) ? 1 : 0;
}

static XnBarWarQ base_ok_query(void) {
  return (XnBarWarQ){
    .kind = XN_BV_K_ENC_D,
    .after = XN_BV_DISP,
    .before = XN_BV_DISP,
    .enabled = 1u,
    .war_only = 1u,
    .explicit_alias = 0u,
    .alias_dirty = 0u,
    .need_rs = 0u,
    .pp_in_rt = 0u,
  };
}

static uint32_t oracle_decide(const XnBarWarQ *q) {
  if (!q->enabled) return XN_BW_FB_OFF;
  if (!q->war_only) return XN_BW_FB_MIXED;
  if (q->kind == XN_BV_K_WANT || q->kind == XN_BV_K_INSIDE || q->kind >= XN_BV_K_JOBS) return XN_BW_FB_KIND;
  if (q->explicit_alias) return XN_BW_FB_EXPLICIT_ALIAS;
  if (q->alias_dirty) return XN_BW_FB_ALIAS_DIRTY;
  if (q->need_rs) return XN_BW_FB_NEED_RS;
  if (q->pp_in_rt || !q->after || !q->before || ((q->after | q->before) & (XN_BV_RS | XN_BV_AS))) return XN_BW_FB_STAGE;
  return XN_BW_NONE;
}

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s;
  x ^= x << 13; x ^= x >> 7; x ^= x << 17;
  *s = x;
  return x;
}

static void run_all(void) {
  // 2. Incoming barrier edge classification.
  const uint32_t bad_alias = EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS;
  CHECK(xnBarWarEdgeOk(EXEC_STAGE_COMPUTE | EXEC_BARRIER_WAR_ONLY, EXEC_BARRIER_WAR_ONLY, bad_alias) == 1,
        "pure WAR_ONLY edge accepted");
  // D3D12's Read -> Write transitions set WAR_ONLY and AFTER_WRITES (the consumer writes): must be accepted.
  CHECK(xnBarWarEdgeOk(EXEC_STAGE_COMPUTE | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_AFTER_WRITES,
                       EXEC_BARRIER_WAR_ONLY, bad_alias) == 1,
        "WAR_ONLY + AFTER_WRITES accepted");
  CHECK(xnBarWarEdgeOk(EXEC_STAGE_COMPUTE | EXEC_BARRIER_AFTER_WRITES, EXEC_BARRIER_WAR_ONLY, bad_alias) == 0,
        "RAW/WAW without WAR_ONLY rejected");
  CHECK(xnBarWarEdgeOk(EXEC_STAGE_COMPUTE | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_NEEDS_ALIAS,
                       EXEC_BARRIER_WAR_ONLY, bad_alias) == 0,
        "WAR_ONLY + NEEDS_ALIAS rejected");
  CHECK(xnBarWarEdgeOk(EXEC_STAGE_COMPUTE | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_EXPLICIT_ALIAS,
                       EXEC_BARRIER_WAR_ONLY, bad_alias) == 0,
        "WAR_ONLY + EXPLICIT_ALIAS rejected");
  // Barriers on linear memory shared with a texture carry EXEC_BARRIER_NEEDS_ALIAS (from gfxBarrierIncludeCls) or touch memLinPagePinned pages
  // (memGpuRangeAliased() == 1), or both. Neither XNATIVE_BAR_WAR_NONE nor XNATIVE_LEAN_VIS may drop MTL4VisibilityOptionResourceAlias there.
  {
    const uint32_t sl_war_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_NEEDS_ALIAS;
    CHECK(xnBarWarEdgeOk(sl_war_after, EXEC_BARRIER_WAR_ONLY, bad_alias) == 0,
          "SharedLinear WAR+NEEDS_ALIAS never uses XNATIVE_BAR_WAR_NONE");
    CHECK(xnBarScopeReason(2u, 1, 9u, sl_war_after, EXEC_STAGE_COMPUTE, EXEC_BARRIER_NEEDS_ALIAS, EXEC_STAGE_COPY,
                           mock_range_aliased_no, NULL) == XN_BS_NEEDS_ALIAS,
          "SharedLinear NEEDS_ALIAS never drops ResourceAlias under XNATIVE_LEAN_VIS");
    // Even for a raw-buffer barrier without NEEDS_ALIAS, memGpuRangeAliased() == 1 (m->lin.pin != 0) vetoes LEAN_VIS.
    const uint32_t buf_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_AFTER_WRITES;
    CHECK(xnBarScopeReason(2u, 1, 9u, buf_after, EXEC_STAGE_COMPUTE, EXEC_BARRIER_NEEDS_ALIAS, EXEC_STAGE_COPY,
                           mock_range_aliased_yes, NULL) == XN_BS_ALIASED,
          "SharedLinear-pinned buffer range reports XN_BS_ALIASED and keeps ResourceAlias");
    CHECK(xnBarScopeReason(2u, 1, 9u, buf_after, EXEC_STAGE_COMPUTE, EXEC_BARRIER_NEEDS_ALIAS, EXEC_STAGE_COPY,
                           mock_range_aliased_no, NULL) == XN_BS_OK,
          "control: unpinned unaliased buffer range still scopes cleanly");
    // A WAR_ONLY buffer barrier over such pages without NEEDS_ALIAS has why == XN_BS_ALIASED: range_aliased = 1 must go into co_alias, block is_war
    // and set xaMask, so that neither XNATIVE_BAR_WAR_NONE nor XNATIVE_BAR_VIS_MODE=2/3 can drop ResourceAlias.
    const uint32_t buf_war_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_BUFFER_ONLY | EXEC_BARRIER_WAR_ONLY;
    const uint32_t why_sl = xnBarScopeReason(2u, 1, 9u, buf_war_after, EXEC_STAGE_COMPUTE, EXEC_BARRIER_NEEDS_ALIAS,
                                             EXEC_STAGE_COPY, mock_range_aliased_yes, NULL);
    const int range_aliased = (why_sl == XN_BS_ALIASED);
    const int co_alias = ((buf_war_after & bad_alias) != 0u) || range_aliased;
    const int is_war_sl = !range_aliased && xnBarWarEdgeOk(buf_war_after, EXEC_BARRIER_WAR_ONLY, bad_alias);
    CHECK(range_aliased == 1 && co_alias == 1 && is_war_sl == 0,
          "XN_BS_ALIASED buffer WAR barrier folds into co_alias and vetoes is_war");
    XnBarWarQ q_sl = base_ok_query();
    q_sl.war_only = (uint8_t)is_war_sl;
    q_sl.explicit_alias = (uint8_t)range_aliased;
    CHECK(xnBarWarDecide(&q_sl) != XN_BW_NONE, "aliased buffer WAR never emits VisibilityNone");
    XnBarVisQ vq_sl = {
      .mode = XN_BV_MODE_DISPATCH, .kind = XN_BV_K_ENC_D, .after = XN_BV_DISP, .before = XN_BV_DISP,
      .base_alias = 1u, .explicit_alias = (uint8_t)range_aliased, .alias_dirty = 0u, .need_rs = 0u,
    };
    CHECK(xnBarVisDecide(&vq_sl) == XN_BV_KEEP_EXPLICIT,
          "aliased buffer WAR sets xaMask -> keeps ResourceAlias even under bar_vis_mode=2");
    // Sl_touched alone vetoes Mode 2 / Mode 3 VIS downgrade even without xaMask or alias_dirty.
    XnBarVisQ vq_slt = {
      .mode = XN_BV_MODE_DISPATCH, .kind = XN_BV_K_ENC_D, .after = XN_BV_DISP, .before = XN_BV_DISP,
      .base_alias = 1u, .explicit_alias = 0u, .alias_dirty = 0u, .sl_touched = 1u, .need_rs = 0u,
    };
    CHECK(xnBarVisDecide(&vq_slt) == XN_BV_KEEP_EXPLICIT,
          "sl_touched=1 vetoes BAR_VIS_MODE=2 VIS->Device downgrade");
    vq_slt.sl_touched = 0u;
    CHECK(xnBarVisDecide(&vq_slt) == XN_BV_DOWNGRADE,
          "sl_touched=0 allows pure Dispatch->Dispatch Device downgrade under BAR_VIS_MODE=2");
    // Control: unaliased buffer WAR_ONLY barrier still gets is_war == 1 and XN_BW_NONE.
    const uint32_t why_ok = xnBarScopeReason(2u, 1, 9u, buf_war_after, EXEC_STAGE_COMPUTE, EXEC_BARRIER_NEEDS_ALIAS,
                                             EXEC_STAGE_COPY, mock_range_aliased_no, NULL);
    const int is_war_ok = (why_ok != XN_BS_ALIASED) && xnBarWarEdgeOk(buf_war_after, EXEC_BARRIER_WAR_ONLY, bad_alias);
    CHECK(why_ok == XN_BS_OK && is_war_ok == 1, "control: unaliased buffer WAR still emits VisibilityNone");

    // Shared linear memory by stage, and xaMask only on a hit:
    const uint64_t W_DISP = 1ull << 0, W_BLIT = 1ull << 1;
    const uint64_t R_GEOM = 1ull << 3, R_FRAG = 1ull << 4;
    // (e) No-op barrier (md == 0) must not poison xaMask with XA_DISP (stops BAR_DEFER abort cascade).
    const uint8_t XA_G = 1u, XA_F = 2u, XA_D = 4u, XA_B = 8u;
    CHECK(xnBarXaMaskForHits(1, 0ull, 0ull, 0ull, 0ull, XA_G, XA_F, XA_D, XA_B) == 0u,
          "e: no-op barrier (mg=mf=md=mb=0) produces xaMask == 0");
    CHECK(xnBarXaMaskForHits(1, R_FRAG, 0ull, 0ull, 0ull, XA_G, XA_F, XA_D, XA_B) == XA_G,
          "e: geom-only hit sets only XA_GEOM, NOT XA_DISP");
    CHECK(xnBarXaMaskForHits(1, 0ull, 0ull, W_DISP, 0ull, XA_G, XA_F, XA_D, XA_B) == XA_D,
          "e: disp hit (md != 0) sets XA_DISP");
    CHECK(xnBarXaMaskForHits(0, R_GEOM, R_FRAG, W_DISP, W_BLIT, XA_G, XA_F, XA_D, XA_B) == 0u,
          "e: want_xa == 0 always produces xaMask == 0");

    // The dirty masks of each stage, a mask that must not set itself again, and bar_vis_settle after unused bits are taken out: (f) a diverted label
    // (MTLStageBlit) in the open encoder must not hold Dispatch->Dispatch after a Dispatch VIS barrier.
    {
      uint64_t sl_enc = W_DISP | W_BLIT;
      // Non-VIS barrier never clears sl_enc.
      CHECK(xnBarSlClearStages(sl_enc, W_DISP, 0) == (W_DISP | W_BLIT),
            "f: Device/None barrier must not clear slEncDirty");
      // Dispatch VIS barrier clears W_DISP even while diverted W_BLIT stays dirty in encDirtyForDisp.
      sl_enc = xnBarSlClearStages(sl_enc, W_DISP, 1);
      CHECK(sl_enc == W_BLIT, "f: Dispatch VIS barrier clears W_DISP while preserving W_BLIT");
    }
    // (h) bar_vis_settle (xnBarXaMaskSettle) after dead-bit stripping clears stuck XA_DISP without touching XA_GEOM.
    {
      uint64_t prev_dirty = R_FRAG, enc_dirty = 0ull;
      uint64_t pend_d = R_FRAG | W_DISP; // W_DISP is dead (neither in prev_dirty nor enc_dirty)
      uint8_t xa = (uint8_t)(XA_D | XA_G);
      // Queue barrier flushes prev_d = R_FRAG.
      prev_dirty &= ~R_FRAG;
      pend_d &= ~(R_FRAG & ~enc_dirty);
      // Before dead-bit stripping, dead W_DISP bit would falsely keep XA_D pinned:
      CHECK(pend_d == W_DISP && xnBarXaMaskSettle(xa, R_FRAG, 0ull, pend_d, 0ull, XA_G, XA_F, XA_D, XA_B) == (XA_D | XA_G),
            "h: dead pending bit before stripping leaves XA_D stuck");
      // After dead-bit stripping, bar_vis_settle clears XA_D while preserving XA_G:
      pend_d &= (prev_dirty | enc_dirty);
      xa = xnBarXaMaskSettle(xa, R_FRAG, 0ull, pend_d, 0ull, XA_G, XA_F, XA_D, XA_B);
      CHECK(pend_d == 0ull && xa == XA_G,
            "h: dead-bit stripping + bar_vis_settle clears XA_D and keeps XA_G");
    }

    // (i) A barrier's exact ranges: two ordinary buffers with a shared page between them must not count as aliased.
    {
      uint32_t sl_page = 500u;
      const XnBarPageRange straddle[2] = {{100u, 104u}, {900u, 904u}};
      int bounded_sl = -1;
      // The hull [100, 904) would take in the shared page 500:
      CHECK(xnBarRangesHaveSharedLinear(1, 100u, 804u, NULL, 0u, 0, mock_range_has_sl_page, &sl_page, &bounded_sl) == 1 &&
            bounded_sl == 1,
            "i: control: hull [100, 904) falsely hits SL page 500");
      // Exact sub-ranges skip the VA gap -> range_aliased == 0, bounded_sl == 0:
      CHECK(xnBarRangesHaveSharedLinear(1, 100u, 804u, straddle, 2u, 1, mock_range_has_sl_page, &sl_page, &bounded_sl) == 0 &&
            bounded_sl == 0,
            "i: two non-SL buffers straddling SL page 500 produce range_aliased=0");
      // Two distant non-SL buffers whose hull exceeds 16384 pages still stay exact (no global fallback!):
      const XnBarPageRange far_clean[2] = {{100u, 104u}, {30000u, 30004u}};
      CHECK(xnBarRangesHaveSharedLinear(1, 100u, 29904u, far_clean, 2u, 1, mock_range_has_sl_page, &sl_page, &bounded_sl) == 0 &&
            bounded_sl == 0,
            "i: distant non-SL buffers (hull > 16384) stay exact without global fallback");
      // Exact sub-range hitting SL page 500 inside a >16384-page hull still detects bounded_sl=1:
      const XnBarPageRange far_hit[3] = {{100u, 104u}, {498u, 502u}, {30000u, 30004u}};
      CHECK(xnBarRangesHaveSharedLinear(1, 100u, 29904u, far_hit, 3u, 0, mock_range_has_sl_page, &sl_page, &bounded_sl) == 1 &&
            bounded_sl == 1,
            "i: exact sub-range hitting SL page 500 returns range_aliased=1, bounded_sl=1");
      // Sub-range > 16384 pages uses global fallback (never sets bounded_sl=1):
      const XnBarPageRange huge_sub[1] = {{1000u, 20000u}};
      CHECK(xnBarRangesHaveSharedLinear(1, 1000u, 19000u, huge_sub, 1u, 0, mock_range_has_sl_page, &sl_page, &bounded_sl) == 0 &&
            bounded_sl == 0,
            "i: >16384 sub-range with sl_touched=0 returns 0");
      CHECK(xnBarRangesHaveSharedLinear(1, 1000u, 19000u, huge_sub, 1u, 1, mock_range_has_sl_page, &sl_page, &bounded_sl) == 1 &&
            bounded_sl == 0,
            "i: >16384 sub-range with sl_touched=1 returns 1 without bounded_sl self-re-pin");
    }
    // (j) NULL UAV barrier (EXEC_BARRIER_NEEDS_ALIAS without EXEC_BARRIER_SL_TEX / EXPLICIT_ALIAS) must not poison slEncDirty.
    {
      const uint32_t null_uav_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_AFTER_WRITES;
      const uint32_t sl_tex_after   = EXEC_STAGE_COMPUTE | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX | EXEC_BARRIER_TEX_ONLY;
      const uint32_t exp_alias_after = EXEC_STAGE_ALL | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS;
      CHECK((EXEC_BARRIER_FLAGS & EXEC_BARRIER_SL_TEX) != 0u && !(EXEC_BARRIER_SL_TEX & EXEC_STAGE_ALL),
            "j: EXEC_BARRIER_SL_TEX is in EXEC_BARRIER_FLAGS");
      const int sl_exp_null = (null_uav_after & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)) != 0u;
      const int sl_exp_tex  = (sl_tex_after   & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)) != 0u;
      const int sl_exp_al   = (exp_alias_after & (EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)) != 0u;
      CHECK(sl_exp_null == 0 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_null) == 0,
            "j: NULL UAV (NEEDS_ALIAS without SL_TEX) does NOT poison slEncDirty");
      CHECK(sl_exp_tex == 1 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_tex) == 1,
            "j: SharedLinear texture barrier (SL_TEX) DOES record SL touch");
      CHECK(sl_exp_al == 1 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_al) == 1,
            "j: EXPLICIT_ALIAS barrier DOES record SL touch");
      // range_aliased must not set want_xa / xaMask (bar_vis() already sees sl_touched via slEncDirty/slPrevDirtyFor*).
      const int want_xa_null = (null_uav_after & EXEC_BARRIER_EXPLICIT_ALIAS) != 0u;
      CHECK(want_xa_null == 0 && xnBarXaMaskForHits(want_xa_null, R_GEOM, R_FRAG, W_DISP, W_BLIT, XA_G, XA_F, XA_D, XA_B) == 0u,
            "j: non-EXPLICIT_ALIAS barrier never sets xaMask even when range_aliased=1");
    }
    // Only writes make shared memory dirty; a pure WAR on SL_TEX.
    {
      CHECK(xnBarSlShouldCheckBuf(0, 0ull, W_DISP, 1) == 0,
            "k: SL read (write=0) never checks/dirties slEncDirty");
      CHECK(xnBarSlShouldCheckBuf(1, 0ull, W_DISP, 1) == 1,
            "k: SL write (write=1) with clean slEncDirty and sl_active=1 checks SL");
      CHECK(xnBarSlShouldCheckBuf(1, W_DISP, W_DISP, 1) == 0,
            "k: SL write when Dispatch already dirty skips redundant walk");
      CHECK(xnBarSlShouldCheckBuf(1, 0ull, W_DISP, 0) == 0,
            "k: SL write with sl_active=0 skips walk");
      const uint32_t sl_war_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX |
                                    EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_WAR_ONLY;
      const uint32_t sl_raw_after = EXEC_STAGE_COMPUTE | EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_SL_TEX |
                                    EXEC_BARRIER_TEX_ONLY;
      const uint32_t exp_war_after = EXEC_STAGE_ALL | EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_WAR_ONLY;
      const uint32_t null_after    = EXEC_STAGE_COMPUTE | EXEC_BARRIER_NEEDS_ALIAS;
      const int sl_exp_war = xnBarSlExplicitAlias(sl_war_after, EXEC_BARRIER_EXPLICIT_ALIAS,
                                                  EXEC_BARRIER_SL_TEX, EXEC_BARRIER_WAR_ONLY);
      const int sl_exp_raw = xnBarSlExplicitAlias(sl_raw_after, EXEC_BARRIER_EXPLICIT_ALIAS,
                                                  EXEC_BARRIER_SL_TEX, EXEC_BARRIER_WAR_ONLY);
      const int sl_exp_al  = xnBarSlExplicitAlias(exp_war_after, EXEC_BARRIER_EXPLICIT_ALIAS,
                                                  EXEC_BARRIER_SL_TEX, EXEC_BARRIER_WAR_ONLY);
      const int sl_exp_nul = xnBarSlExplicitAlias(null_after, EXEC_BARRIER_EXPLICIT_ALIAS,
                                                  EXEC_BARRIER_SL_TEX, EXEC_BARRIER_WAR_ONLY);
      CHECK(sl_exp_war == 0 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_war) == 0,
            "k: SL_TEX | WAR_ONLY does NOT trigger sl_explicit_alias or poison slEncDirty");
      CHECK(sl_exp_raw == 1 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_raw) == 1,
            "k: SL_TEX without WAR_ONLY DOES trigger sl_explicit_alias");
      CHECK(sl_exp_al == 1 && xnBarSlShouldRecordOnBarrierEx(W_DISP, 0, 1, sl_exp_al) == 1,
            "k: EXPLICIT_ALIAS | WAR_ONLY still triggers sl_explicit_alias");
      CHECK(sl_exp_nul == 0,
            "k: NEEDS_ALIAS alone never triggers sl_explicit_alias");
    }
    // encAliasDirty by stage, prevAliasDirtyFor{Disp,Blit,Render} by consumer, and the reasons for keeping VIS.
    {
      // (l1) An MTLStageBlit that has not been flushed in an open compute+blit encoder must not block the downgrade of Dispatch->Dispatch.
      uint64_t enc_ad = W_BLIT;
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0, enc_ad, enc_ad, enc_ad, 0ull, 0ull, 0ull) == 0,
            "(l1): encAliasDirty=BLIT does NOT block Dispatch->Dispatch VIS->Device downgrade");
      CHECK(xnBarAliasDirtyForBarEx(W_BLIT, XN_BV_DISP, XN_BV_K_ENC_D, 0, enc_ad, enc_ad, enc_ad, 0ull, 0ull, 0ull) == 1,
            "(l1): encAliasDirty=BLIT DOES keep Blit->Dispatch VIS");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP | W_BLIT, XN_BV_DISP, XN_BV_K_ENC_D, 0, enc_ad, enc_ad, enc_ad, 0ull, 0ull, 0ull) == 1,
            "(l1): encAliasDirty=BLIT DOES keep (Dispatch|Blit)->Dispatch VIS");
      // Copy kernel on Dispatch sets W_DISP alongside unflushed W_BLIT; Dispatch VIS clears W_DISP without dropping W_BLIT.
      enc_ad |= W_DISP;
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0, enc_ad, enc_ad, enc_ad, 0ull, 0ull, 0ull) == 1,
            "(l1): encAliasDirty=(DISP|BLIT) keeps Dispatch->Dispatch VIS");
      CHECK(xnBarAliasClearStages(enc_ad, W_DISP, 0) == (W_DISP | W_BLIT),
            "(l1): Device/None barrier must not clear encAliasDirty");
      enc_ad = xnBarAliasClearStages(enc_ad, W_DISP, 1);
      CHECK(enc_ad == W_BLIT,
            "(l1): Dispatch VIS barrier clears W_DISP while preserving unflushed W_BLIT");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0, enc_ad, enc_ad, enc_ad, 0ull, 0ull, 0ull) == 0,
            "(l1): subsequent Dispatch->Dispatch downgrades to Device even while W_BLIT stays dirty");
      // (l2) prevAliasDirtyForBlit that has not been flushed does not hold Dispatch.
      uint64_t prev_d = W_DISP | W_BLIT, prev_b = W_DISP | W_BLIT, prev_r = W_DISP | W_BLIT;
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_FW, 1, 0ull, 0ull, 0ull, prev_d, prev_b, prev_r) == 1,
            "(l2): fw Dispatch->Dispatch sees prevAliasDirtyForDisp");
      prev_d = xnBarAliasClearStages(prev_d, W_DISP, 1);
      CHECK(prev_d == W_BLIT && prev_b == (W_DISP | W_BLIT),
            "(l2): fw VIS clears W_DISP from prevAliasDirtyForDisp only");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_PREV, 1, W_BLIT, W_BLIT, W_BLIT, prev_d, prev_b, prev_r) == 0,
            "(l2): prev_d Dispatch->Dispatch downgrades despite unflushed prevAliasDirtyForBlit & enc W_BLIT");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP | XN_BV_BLIT, XN_BV_K_FW, 1, 0ull, 0ull, 0ull, prev_d, prev_b, prev_r) == 1,
            "(l2): combined Disp|Blit consumer checks prevAliasDirtyForBlit too");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_BLIT, XN_BV_K_PREV, 1, 0ull, 0ull, 0ull, prev_d, prev_b, prev_r) == 1,
            "(l2): Blit consumer checks prevAliasDirtyForBlit");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1, 0ull, 0ull, 0ull, 0ull, 0ull, prev_r) == 1,
            "(l2): Render consumer checks prevAliasDirtyForRender");
      prev_r = xnBarAliasClearStages(prev_r, W_DISP, 1);
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1, 0ull, 0ull, 0ull, W_DISP, W_DISP, prev_r) == 0,
            "(l2): cleared prevAliasDirtyForRender ignores Disp/Blit domains");
      // Copy-kernel pre-mark (enc_ad = W_DISP) keeps queue-scope fw/prev Dispatch->Dispatch VIS even when prev_d == 0.
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_FW, 1, W_DISP, W_DISP, W_DISP, 0ull, 0ull, 0ull) == 1,
            "(l2): pre-marked encAliasDirty=DISP keeps queue-scope fw VIS");
      // Fail-closed on empty/unknown consumer stage class for queue-scope barriers.
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, 0u, XN_BV_K_PREV, 1, 0ull, 0ull, 0ull, 0ull, W_DISP, 0ull) == 1,
            "(l2): unknown before_cls on queue-scope barrier fails closed across all domains");
      // (l3) Full xnBarVisDecide + xnBarVisKeepReason integration check.
      XnBarVisQ vq = {
        .mode = XN_BV_MODE_DISPATCH, .kind = XN_BV_K_ENC_D,
        .after = XN_BV_DISP, .before = XN_BV_DISP, .base_alias = 1u,
      };
      CHECK(xnBarVisDecide(&vq) == XN_BV_DOWNGRADE, "(l3): clean Dispatch->Dispatch downgrades");
      vq.sl_touched = 1u;
      CHECK(xnBarVisDecide(&vq) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq) == XN_BV_KE_SL,
            "(l3): sl_touched classifies as XN_BV_KE_SL");
      vq.alias_dirty = 1u;
      CHECK(xnBarVisDecide(&vq) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq) == XN_BV_KE_AD,
            "(l3): alias_dirty classifies as XN_BV_KE_AD");
      vq.need_rs = 1u;
      CHECK(xnBarVisDecide(&vq) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq) == XN_BV_KE_RS,
            "(l3): need_rs classifies as XN_BV_KE_RS");
      vq.explicit_alias = 1u;
      CHECK(xnBarVisDecide(&vq) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq) == XN_BV_KE_XA,
            "(l3): explicit_alias classifies as XN_BV_KE_XA");
      vq.kind = XN_BV_K_JOBS;
      CHECK(xnBarVisDecide(&vq) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq) == XN_BV_KE_KIND,
            "(l3): kind>=JOBS classifies as XN_BV_KE_KIND");
      // XN_BV_KE_AS apart from XN_BV_KE_RS; mode 2 looks at KEEP_CLASS before KEEP_EXPLICIT.
      XnBarVisQ vq_as = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_ENC_D,
        .after = XN_BV_AS, .before = XN_BV_DISP, .base_alias = 1u,
      };
      CHECK(xnBarVisDecide(&vq_as) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq_as) == XN_BV_KE_AS,
            "AS stage classifies as XN_BV_KE_AS (separate from XN_BV_KE_RS)");
      vq_as.need_rs = 1u;
      CHECK(xnBarVisDecide(&vq_as) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&vq_as) == XN_BV_KE_RS,
            "need_rs takes precedence as XN_BV_KE_RS");
      XnBarVisQ vq_cls = {
        .mode = XN_BV_MODE_DISPATCH, .kind = XN_BV_K_FR,
        .after = XN_BV_RASTER, .before = XN_BV_RASTER, .base_alias = 1u, .alias_dirty = 1u, .sl_touched = 1u,
      };
      CHECK(xnBarVisDecide(&vq_cls) == XN_BV_KEEP_CLASS,
            "mode 2 classifies non-Dispatch K_FR as KEEP_CLASS before KEEP_EXPLICIT");
      vq_cls.kind = XN_BV_K_FW; vq_cls.after = XN_BV_DISP; vq_cls.before = XN_BV_DISP | XN_BV_BLIT;
      CHECK(xnBarVisDecide(&vq_cls) == XN_BV_KEEP_CLASS,
            "mode 2 classifies mixed Disp|Blit consumer as KEEP_CLASS before KEEP_EXPLICIT");
    }
    // The masks inside an encoder by consumer (`slEncDirtyFor{Disp,Blit,Render}`, `encAliasDirtyFor{Disp,Blit,Render}`,
    // `slPrevDirtyFor{Disp,Blit,Render}`): (a) a Dispatch writes shared memory, a VIS for Dispatch alone fires: a later Blit in the encoder and a
    // later Render after shut(d) still get VIS. (b) after that VIS, while Blit/Geom/Frag are still dirty, Dispatches on other memory see
    // slEncDirtyForDisp==0, encAliasDirtyForDisp==0, slEncDispUntracked==0 (also after bd_reset_epoch), get a Device barrier only and may be
    // deferred.
    {
      // Simulate compute encoder where Dispatch A writes both SL and aliased resources.
      uint64_t sl_enc_d = W_DISP, sl_enc_b = W_DISP, sl_enc_r = W_DISP;
      uint64_t ad_enc_d = W_DISP, ad_enc_b = W_DISP, ad_enc_r = W_DISP;
      uint64_t sl_prev_d = 0ull, sl_prev_b = 0ull, sl_prev_r = 0ull;
      uint64_t ad_prev_d = 0ull, ad_prev_b = 0ull, ad_prev_r = 0ull;
      int sl_untr = 1;

      // 1. First Dispatch->Dispatch barrier sees both sl_touched=1 and alias_dirty=1 -> keeps VIS.
      CHECK(xnBarSlTouchedForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                   sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r) == 1,
            "a: Dispatch->Dispatch sees slEncDirtyForDisp before VIS");
      CHECK(xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                    ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r) == 1,
            "a: Dispatch->Dispatch sees encAliasDirtyForDisp before VIS");

      // 2. A VIS for Dispatch alone clears only the Disp masks and slEncDispUntracked. Those of Blit and Render stay (also while
      // encDirtyForBlit/dirtyForGeom/dirtyForFrag hold W_DISP).
      sl_enc_d = xnBarSlClearStages(sl_enc_d, W_DISP, 1);
      if (!(sl_enc_d & W_DISP)) sl_untr = 0;
      ad_enc_d = xnBarAliasClearStages(ad_enc_d, W_DISP, 1);
      CHECK(sl_enc_d == 0ull && ad_enc_d == 0ull && sl_untr == 0,
            "b: Dispatch-only VIS clears Disp masks and slEncDispUntracked");
      CHECK(sl_enc_b == W_DISP && sl_enc_r == W_DISP && ad_enc_b == W_DISP && ad_enc_r == W_DISP,
            "a: Dispatch-only VIS preserves Blit & Render intra-encoder SL/alias masks");

      // 3. bd_reset_epoch() checks slEncDirtyForDisp only -> must not re-escalate slEncDispUntracked.
      if (sl_enc_d & W_DISP) sl_untr = 1;
      CHECK(sl_untr == 0, "b: bd_reset_epoch sees slEncDirtyForDisp==0 -> slEncDispUntracked stays 0");
      CHECK(xn_bdco_xa_disp(0, (sl_enc_d & W_DISP) != 0ull, sl_untr) == 0,
            "b: BAR_DEFER is NOT blocked (co_blocked.alias == 0) after Dispatch-only VIS");

      // 4. Subsequent non-SL Dispatch->Dispatch in the same encoder downgrades VIS -> Device.
      XnBarVisQ vq_next = {
        .mode = XN_BV_MODE_DISPATCH, .kind = XN_BV_K_ENC_D,
        .after = XN_BV_DISP, .before = XN_BV_DISP, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                                        ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r),
        .sl_touched = (uint8_t)xnBarSlTouchedForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                                      sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r),
      };
      CHECK(vq_next.alias_dirty == 0u && vq_next.sl_touched == 0u && xnBarVisDecide(&vq_next) == XN_BV_DOWNGRADE,
            "b: subsequent non-SL Dispatch->Dispatch downgrades to Device despite unflushed Blit/Render masks");

      // 5. note_barrier SL check: COMPUTE->COMPUTE sees 0, while COMPUTE->COPY (Blit) and COMPUTE->PIXEL (Render) see 1.
      CHECK(xnBarSlTouchedForNoteEx(W_DISP, 1, 0, 0,
                                    sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r) == 0,
            "b: COMPUTE->COMPUTE note_barrier sees sl_touched=0 after Dispatch-only VIS");
      CHECK(xnBarSlTouchedForNoteEx(W_DISP, 1, 1, 0,
                                    sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r) == 1,
            "a: COMPUTE->COPY note_barrier still sees slEncDirtyForBlit=1");
      CHECK(xnBarSlTouchedForNoteEx(W_DISP, 0, 0, 1,
                                    sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r) == 1,
            "a: COMPUTE->PIXEL note_barrier still sees slEncDirtyForRender=1 before shut(d)");

      // 6. A later Blit in the same encoder still gets VIS.
      XnBarVisQ vq_blit = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_ENC_B,
        .after = XN_BV_DISP, .before = XN_BV_BLIT, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_BLIT, XN_BV_K_ENC_B, 0,
                                                        ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r),
        .sl_touched = (uint8_t)xnBarSlTouchedForBarEx(W_DISP, XN_BV_BLIT, XN_BV_K_ENC_B, 0,
                                                      sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r),
      };
      CHECK(vq_blit.alias_dirty == 1u && vq_blit.sl_touched == 1u && xnBarVisDecide(&vq_blit) == XN_BV_KEEP_EXPLICIT,
            "a: later Blit in same encoder STILL keeps VIS after Dispatch-only VIS");
      // Blit VIS clears only Blit masks, leaving Render intact.
      sl_enc_b = xnBarSlClearStages(sl_enc_b, W_DISP, 1);
      ad_enc_b = xnBarAliasClearStages(ad_enc_b, W_DISP, 1);
      CHECK(sl_enc_b == 0ull && ad_enc_b == 0ull && sl_enc_r == W_DISP && ad_enc_r == W_DISP,
            "a: Blit VIS clears only Blit masks and leaves Render masks intact");

      // 7. shut(d) propagates remaining per-consumer intra-encoder masks to prev* masks.
      sl_prev_d |= sl_enc_d; sl_prev_b |= sl_enc_b; sl_prev_r |= sl_enc_r;
      ad_prev_d |= ad_enc_d; ad_prev_b |= ad_enc_b; ad_prev_r |= ad_enc_r;
      sl_enc_d = sl_enc_b = sl_enc_r = 0ull;
      ad_enc_d = ad_enc_b = ad_enc_r = 0ull;
      CHECK(sl_prev_d == 0ull && sl_prev_b == 0ull && sl_prev_r == W_DISP &&
            ad_prev_d == 0ull && ad_prev_b == 0ull && ad_prev_r == W_DISP,
            "a: shut(d) carries unflushed Render SL/alias bits to prev*ForRender without dirtying Disp/Blit");

      // 8. A later Render pass still gets VIS (also in mode 3), while a Dispatch in a new compute encoder sees 0.
      XnBarVisQ vq_rend = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_FR,
        .after = XN_BV_DISP, .before = XN_BV_RASTER, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1,
                                                        ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r),
        .sl_touched = (uint8_t)xnBarSlTouchedForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1,
                                                      sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r),
      };
      CHECK(vq_rend.alias_dirty == 1u && vq_rend.sl_touched == 1u && xnBarVisDecide(&vq_rend) == XN_BV_KEEP_EXPLICIT,
            "a: later Render pass after shut(d) STILL keeps VIS");
      CHECK(xnBarSlTouchedForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_FW, 1,
                                   sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r) == 0 &&
            xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_FW, 1,
                                    ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r) == 0,
            "b: next compute encoder Dispatch sees 0 despite unflushed Render prev masks");

      // 9. Next SL buffer write check uses intersection (Disp & Blit & Render): re-walks after ANY single consumer cleared.
      CHECK(xnBarSlShouldCheckBuf(1, (W_DISP & 0ull & W_DISP), W_DISP, 1) == 1,
            "xnBarSlShouldCheckBuf walks again when Blit cleared even if Disp/Render still set");
      CHECK(xnBarSlShouldCheckBuf(1, (W_DISP & W_DISP & W_DISP), W_DISP, 1) == 0,
            "xnBarSlShouldCheckBuf skips redundant walk only when all 3 consumer masks already set");
    }
    {   // xnBarAliasUnseen: only what xnBarRangesAliased answers 0 without a look, and which of it nothing else covers
      const uint32_t na = EXEC_BARRIER_NEEDS_ALIAS, sl = EXEC_BARRIER_SL_TEX, xa = EXEC_BARRIER_EXPLICIT_ALIAS;
#define UNSEEN(why, pages, n, after) xnBarAliasUnseen(why, pages, n, after, na, sl, xa)
      CHECK(UNSEEN(XN_BS_NEEDS_ALIAS, 0u, 0u, na) == 2, "unseen: global");
      CHECK(UNSEEN(XN_BS_NEEDS_ALIAS, 0u, 0u, na | sl) == 1, "unseen: SharedLinear texture has its own marks");
      CHECK(UNSEEN(XN_BS_NEEDS_ALIAS, 0u, 0u, na | xa) == 1, "unseen: explicit alias has xaMask");
      CHECK(UNSEEN(XN_BS_NO_PAGES, 0u, 0u, 0u) == 1, "unseen: nothing named");
      CHECK(UNSEEN(XN_BS_BIG, 5000u, 0u, 0u) == 3, "unseen: more ranges than fit");
      CHECK(UNSEEN(XN_BS_COPY_AFTER, 40u, 0u, 0u) == 3, "unseen: more ranges than fit, after a copy");
      CHECK(UNSEEN(XN_BS_BIG, 5000u, 3u, 0u) == 0, "unseen: ranges are looked at");
      CHECK(UNSEEN(XN_BS_ALIASED, 40u, 0u, 0u) == 0, "unseen: found aliased");
      CHECK(UNSEEN(XN_BS_OK, 40u, 0u, 0u) == 0, "unseen: hull looked at");
      CHECK(UNSEEN(XN_BS_LEAN_OFF, 40u, 0u, 0u) == 0, "unseen: small hull looked at");
      CHECK(UNSEEN(XN_BS_LEAN_OFF, 400u, 0u, 0u) == 3, "unseen: large hull is not");
#undef UNSEEN
    }
    // XNATIVE_BAR_VIS_MODE=3 with aliases that are not shared linear memory (overlapping steps, across windows, several VAs with refs>1): why ==
    // XN_BS_ALIASED, or a hit in the exact part, must mark encAliasDirtyFor* / prevAliasDirtyFor*, so that mode 3 keeps ResourceAlias on
    // Dispatch->Render (first_render), Dispatch->Dispatch and Render->Dispatch, and still drops VIS on ranges without an alias.
    {
      uint32_t aliased_page = 500u;
      const XnBarPageRange single_hit[1] = {{498u, 502u}};
      const XnBarPageRange multi_gap_clean[2] = {{100u, 104u}, {900u, 904u}};
      const XnBarPageRange multi_big_hit[2] = {{100u, 104u}, {498u, 502u}};
      // 1. Fast paths & exact sub-range checks in xnBarRangesAliased():
      CHECK(xnBarRangesAliased(XN_BS_OK, 100u, 4u, NULL, 0u, mock_range_has_sl_page, &aliased_page) == 0,
            "XN_BS_OK returns 0 without extra lock");
      CHECK(xnBarRangesAliased(XN_BS_ALIASED, 498u, 4u, NULL, 0u, NULL, NULL) == 1,
            "single-range XN_BS_ALIASED (range_n=0) returns 1");
      CHECK(xnBarRangesAliased(XN_BS_ALIASED, 498u, 4u, single_hit, 1u, NULL, NULL) == 1,
            "single-range XN_BS_ALIASED (range_n=1) returns 1");
      CHECK(xnBarRangesAliased(XN_BS_ALIASED, 100u, 804u, multi_gap_clean, 2u, mock_range_has_sl_page, &aliased_page) == 0,
            "two non-aliased resources straddling an aliased gap return 0 (no false VIS regression)");
      CHECK(xnBarRangesAliased(XN_BS_BIG, 100u, 402u, multi_big_hit, 2u, mock_range_has_sl_page, &aliased_page) == 1,
            "XN_BS_BIG with exact aliased sub-range returns 1");
      CHECK(xnBarRangesAliased(XN_BS_NO_PAGES, 0u, 0u, NULL, 0u, mock_range_has_sl_page, &aliased_page) == 0,
            "global barrier (pages=0, range_n=0) returns 0");
      // 2. Mode 3 end-to-end simulation: non-SL aliased Dispatch -> Render (first_render) & Dispatch -> Dispatch keep VIS.
      uint64_t ad_enc_d = 0ull, ad_enc_b = 0ull, ad_enc_r = 0ull;
      uint64_t ad_prev_d = 0ull, ad_prev_b = 0ull, ad_prev_r = 0ull;
      // Producer: Dispatch ran in current work encoder (dirty for Disp/Blit/Geom/Frag).
      // note_barrier sees why == XN_BS_ALIASED, sl_touched == 0, explicit_alias == 0.
      const int hit = xnBarRangesAliased(XN_BS_ALIASED, 498u, 4u, single_hit, 1u, mock_range_has_sl_page, &aliased_page);
      CHECK(hit == 1, "non-SL STEP/multi-VA alias triggers xnBarRangesAliased");
      if (hit) {
        ad_enc_d |= W_DISP; ad_enc_b |= W_DISP; ad_enc_r |= W_DISP;
        ad_prev_r |= W_DISP;
      }
      // Dispatch -> Dispatch (intra-encoder, mode 3, sl_touched=0, explicit_alias=0) must keep VIS.
      XnBarVisQ q_dd = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_ENC_D,
        .after = XN_BV_DISP, .before = XN_BV_DISP, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                                        ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r),
      };
      CHECK(q_dd.alias_dirty == 1u && xnBarVisDecide(&q_dd) == XN_BV_KEEP_EXPLICIT &&
            xnBarVisKeepReason(&q_dd) == XN_BV_KE_AD,
            "mode 3 Dispatch->Dispatch preserves ResourceAlias on non-SL alias");
      // Clear Disp VIS, shut(d) -> Render (first_render, mode 3) must still keep VIS.
      ad_enc_d = xnBarAliasClearStages(ad_enc_d, W_DISP, 1);
      ad_prev_d |= ad_enc_d; ad_prev_b |= ad_enc_b; ad_prev_r |= ad_enc_r;
      ad_enc_d = ad_enc_b = ad_enc_r = 0ull;
      XnBarVisQ q_dr = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_FR,
        .after = XN_BV_DISP, .before = XN_BV_RASTER, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1,
                                                        ad_enc_d, ad_enc_b, ad_enc_r, ad_prev_d, ad_prev_b, ad_prev_r),
      };
      CHECK(q_dr.alias_dirty == 1u && xnBarVisDecide(&q_dr) == XN_BV_KEEP_EXPLICIT &&
            xnBarVisKeepReason(&q_dr) == XN_BV_KE_AD,
            "mode 3 Dispatch->Render (first_render) preserves ResourceAlias on non-SL alias");
      ad_prev_r = xnBarAliasClearStages(ad_prev_r, W_DISP, 1);
      // Render -> Dispatch (PIXEL->COMPUTE on non-SL alias, mode 3) must keep VIS without pinning unrelated stages.
      ad_prev_d |= R_FRAG;
      XnBarVisQ q_rd = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_FW,
        .after = XN_BV_RASTER, .before = XN_BV_DISP, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(R_FRAG, XN_BV_DISP, XN_BV_K_FW, 1,
                                                        0ull, 0ull, 0ull, ad_prev_d, 0ull, 0ull),
      };
      CHECK(q_rd.alias_dirty == 1u && xnBarVisDecide(&q_rd) == XN_BV_KEEP_EXPLICIT &&
            xnBarVisKeepReason(&q_rd) == XN_BV_KE_AD,
            "mode 3 Render->Dispatch preserves ResourceAlias on non-SL alias");
      ad_prev_d = xnBarAliasClearStages(ad_prev_d, R_FRAG, 1);
      // Control: normal non-aliased Dispatch->Render in mode 3 still downgrades VIS -> Device.
      XnBarVisQ q_clean = {
        .mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_FR,
        .after = XN_BV_DISP, .before = XN_BV_RASTER, .base_alias = 1u,
        .alias_dirty = (uint8_t)xnBarAliasDirtyForBarEx(W_DISP, XN_BV_RASTER, XN_BV_K_FR, 1,
                                                        0ull, 0ull, 0ull, ad_prev_d, 0ull, ad_prev_r),
      };
      CHECK(q_clean.alias_dirty == 0u && xnBarVisDecide(&q_clean) == XN_BV_DOWNGRADE,
            "normal non-aliased Dispatch->Render in mode 3 still downgrades VIS->Device");
    }
  }

  // 3. Per-channel and pair accumulation (strict fail-closed on ANY non-WAR edge).
  {
    XnBarWarChan ch = {0, 0};
    CHECK(xnBarWarChanPure(&ch) == 0, "empty channel is not pure WAR");
    xnBarWarAccum(&ch, XN_BV_DISP, 1);
    CHECK(xnBarWarChanPure(&ch) == 1, "single WAR edge is pure");
    xnBarWarAccum(&ch, XN_BV_RASTER, 1);
    CHECK(xnBarWarChanPure(&ch) == 1, "multiple WAR edges stay pure");
    xnBarWarAccum(&ch, XN_BV_DISP, 0);
    CHECK(xnBarWarChanPure(&ch) == 0, "adding non-WAR edge poisons channel");
  }
  {
    // Non-WAR first, WAR second: must stay poisoned.
    XnBarWarChan ch = {0, 0};
    xnBarWarAccum(&ch, XN_BV_RASTER, 0);
    xnBarWarAccum(&ch, XN_BV_DISP, 1);
    CHECK(xnBarWarChanPure(&ch) == 0, "non-WAR before WAR stays poisoned");
  }
  {
    // Pair checks (first_work `both` = require_b_war=1; first_render `geom` subsuming `frag` = require_b_war=0).
    XnBarWarChan a = {XN_BV_DISP, 0}, b = {XN_BV_RASTER, 0};
    CHECK(xnBarWarPairPure(&a, &b, 1) == 1, "both pure WAR");
    CHECK(xnBarWarPairPure(&a, &b, 0) == 1, "a pure WAR, b pure WAR");
    XnBarWarChan b_empty = {0, 0};
    CHECK(xnBarWarPairPure(&a, &b_empty, 1) == 0, "require_b_war rejects empty b");
    CHECK(xnBarWarPairPure(&a, &b_empty, 0) == 1, "geom pure WAR with empty frag accepted");
    XnBarWarChan b_mixed = {XN_BV_RASTER, XN_BV_DISP};
    CHECK(xnBarWarPairPure(&a, &b_mixed, 0) == 0, "non-WAR on subsumed frag poisons geom");
    CHECK(xnBarWarPairPure(&a, &b_mixed, 1) == 0, "non-WAR on blit poisons both");
    XnBarWarChan b_nonwar = {0, XN_BV_DISP};
    CHECK(xnBarWarPairPure(&a, &b_nonwar, 0) == 0, "pure non-WAR on subsumed frag poisons geom");
  }

  // 4. Decision matrix: positive cases.
  const uint32_t ok_kinds[] = {XN_BV_K_FW, XN_BV_K_FR, XN_BV_K_PREV, XN_BV_K_ENC_D, XN_BV_K_ENC_B};
  for (size_t i = 0; i < sizeof ok_kinds / sizeof ok_kinds[0]; ++i) {
    XnBarWarQ q = base_ok_query();
    q.kind = ok_kinds[i];
    CHECK(xnBarWarDecide(&q) == XN_BW_NONE, "ok kind %u emits None", q.kind);
  }
  {
    XnBarWarQ q = base_ok_query();
    q.kind = XN_BV_K_FR;
    q.after = XN_BV_DISP | XN_BV_RASTER;
    q.before = XN_BV_RASTER;
    CHECK(xnBarWarDecide(&q) == XN_BW_NONE, "render WAR emits None");
  }
  {
    XnBarWarQ q = base_ok_query();
    q.kind = XN_BV_K_ENC_B;
    q.after = XN_BV_DISP;
    q.before = XN_BV_BLIT;
    CHECK(xnBarWarDecide(&q) == XN_BW_NONE, "dispatch->blit WAR emits None");
  }

  // 5. Decision matrix: every single veto condition must fail closed (never XN_BW_NONE).
  {
    XnBarWarQ q = base_ok_query(); q.enabled = 0u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_OFF, "disabled vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.war_only = 0u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_MIXED, "mixed non-WAR vetoes None");
  }
  const uint32_t bad_kinds[] = {XN_BV_K_WANT, XN_BV_K_INSIDE, XN_BV_K_JOBS, XN_BV_K_XLAT, XN_BV_K_FORCED};
  for (size_t i = 0; i < sizeof bad_kinds / sizeof bad_kinds[0]; ++i) {
    XnBarWarQ q = base_ok_query(); q.kind = bad_kinds[i];
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_KIND, "kind %u vetoes None", q.kind);
  }
  {
    XnBarWarQ q = base_ok_query(); q.explicit_alias = 1u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_EXPLICIT_ALIAS, "explicit_alias vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.alias_dirty = 1u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_ALIAS_DIRTY, "alias_dirty vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.need_rs = 1u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_NEED_RS, "need_rs vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.pp_in_rt = 1u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "pp_in_rt vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.after = 0u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "empty after vetoes None");
    q = base_ok_query(); q.before = 0u;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "empty before vetoes None");
  }
  {
    XnBarWarQ q = base_ok_query(); q.after = XN_BV_DISP | XN_BV_RS;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "after RS vetoes None");
    q = base_ok_query(); q.before = XN_BV_DISP | XN_BV_RS;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "before RS vetoes None");
    q = base_ok_query(); q.after = XN_BV_AS;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "after AS vetoes None");
    q = base_ok_query(); q.before = XN_BV_AS;
    CHECK(xnBarWarDecide(&q) == XN_BW_FB_STAGE, "before AS vetoes None");
  }

    // Mode 3 (XN_BV_MODE_ALIAS_ONLY).
    {
      // (a) Clean Render/Blit edges downgrade to Device under Mode 3, while Mode 2 keeps them via XN_BV_KEEP_CLASS.
      const struct { uint32_t kind, after, before; const char *name; } clean_cases[] = {
        {XN_BV_K_FR,    XN_BV_DISP,             XN_BV_RASTER, "Disp->Render (K_FR)"},
        {XN_BV_K_FR,    XN_BV_RASTER,           XN_BV_RASTER, "Render->Render (K_FR)"},
        {XN_BV_K_FW,    XN_BV_RASTER,           XN_BV_DISP,   "Render->Disp (K_FW)"},
        {XN_BV_K_FW,    XN_BV_DISP,             XN_BV_BLIT,   "Disp->Blit (K_FW)"},
        {XN_BV_K_PREV,  XN_BV_RASTER,           XN_BV_BLIT,   "Render->Blit (K_PREV)"},
        {XN_BV_K_WANT,  XN_BV_DISP,             XN_BV_DISP | XN_BV_BLIT, "Disp->Work (K_WANT)"},
        {XN_BV_K_ENC_B, XN_BV_DISP,             XN_BV_BLIT,   "Disp->Blit (K_ENC_B)"},
      };
      for (size_t ci = 0; ci < sizeof clean_cases / sizeof clean_cases[0]; ++ci) {
        XnBarVisQ q2 = {
          .mode = XN_BV_MODE_DISPATCH, .kind = clean_cases[ci].kind,
          .after = clean_cases[ci].after, .before = clean_cases[ci].before, .base_alias = 1u,
        };
        XnBarVisQ q3 = q2;
        q3.mode = XN_BV_MODE_ALIAS_ONLY;
        CHECK(xnBarVisDecide(&q2) == XN_BV_KEEP_CLASS,
              "Mode 2 keeps %s via KEEP_CLASS", clean_cases[ci].name);
        CHECK(xnBarVisDecide(&q3) == XN_BV_DOWNGRADE,
              "Mode 3 downgrades clean %s to Device", clean_cases[ci].name);

        // (b) SL-dirty render/blit keeps VIS under Mode 3.
        XnBarVisQ q3_sl = q3; q3_sl.sl_touched = 1u;
        CHECK(xnBarVisDecide(&q3_sl) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&q3_sl) == XN_BV_KE_SL,
              "Mode 3 keeps VIS on SL-dirty %s", clean_cases[ci].name);

        // (c) Alias-dirty render/blit keeps VIS under Mode 3.
        XnBarVisQ q3_ad = q3; q3_ad.alias_dirty = 1u;
        CHECK(xnBarVisDecide(&q3_ad) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&q3_ad) == XN_BV_KE_AD,
              "Mode 3 keeps VIS on alias-dirty %s", clean_cases[ci].name);

        // (d) Explicit-alias keeps VIS under Mode 3.
        XnBarVisQ q3_xa = q3; q3_xa.explicit_alias = 1u;
        CHECK(xnBarVisDecide(&q3_xa) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&q3_xa) == XN_BV_KE_XA,
              "Mode 3 keeps VIS on explicit-alias %s", clean_cases[ci].name);
      }
      // (e) By consumer in mode 3: Render's dirty bits stay apart from Disp's, and Blit's can still be seen by K_ENC_B / K_FW(Blit) after a VIS for
      // Disp alone has cleared the Disp masks.
      const uint64_t W_DISP = 1ull << 0, R_FRAG = 1ull << 4;
      uint64_t sl_enc_d = W_DISP, sl_enc_b = W_DISP, sl_enc_r = W_DISP;
      uint64_t sl_prev_d = R_FRAG, sl_prev_b = R_FRAG, sl_prev_r = R_FRAG;
      // Dispatch-only VIS clears only Disp masks:
      sl_enc_d = xnBarSlClearStages(sl_enc_d, W_DISP, 1);
      sl_prev_d = xnBarSlClearStages(sl_prev_d, R_FRAG, 1);
      // Blit consumer still sees SL-dirty W_DISP (enc) and R_FRAG (prev) -> Mode 3 keeps VIS.
      int blit_sl_enc = xnBarSlTouchedForBarEx(W_DISP, XN_BV_BLIT, XN_BV_K_ENC_B, 0,
                                               sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r);
      int blit_sl_prev = xnBarSlTouchedForBarEx(R_FRAG, XN_BV_BLIT, XN_BV_K_FW, 1,
                                                sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r);
      int render_sl_prev = xnBarSlTouchedForBarEx(R_FRAG, XN_BV_RASTER, XN_BV_K_FR, 1,
                                                  sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r);
      int disp_sl_clean = xnBarSlTouchedForBarEx(W_DISP, XN_BV_DISP, XN_BV_K_ENC_D, 0,
                                                 sl_enc_d, sl_enc_b, sl_enc_r, sl_prev_d, sl_prev_b, sl_prev_r);
      CHECK(blit_sl_enc == 1 && blit_sl_prev == 1 && render_sl_prev == 1 && disp_sl_clean == 0,
            "Mode 3 per-consumer SL masks keep Blit/Render VIS while Disp downgrades cleanly");
      // (f) K_INSIDE with kWork (includes XN_BV_AS) and K_JOBS/XLAT/FORCED always keep VIS under Mode 3.
      XnBarVisQ q3_ins = {.mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_INSIDE,
                          .after = XN_BV_DISP, .before = XN_BV_DISP | XN_BV_BLIT | XN_BV_AS, .base_alias = 1u};
      CHECK(xnBarVisDecide(&q3_ins) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&q3_ins) == XN_BV_KE_AS,
            "Mode 3 keeps K_INSIDE(kWork) VIS via XN_BV_AS");
      XnBarVisQ q3_jobs = {.mode = XN_BV_MODE_ALIAS_ONLY, .kind = XN_BV_K_JOBS,
                           .after = XN_BV_DISP, .before = XN_BV_DISP, .base_alias = 1u};
      CHECK(xnBarVisDecide(&q3_jobs) == XN_BV_KEEP_EXPLICIT && xnBarVisKeepReason(&q3_jobs) == XN_BV_KE_KIND,
            "Mode 3 never downgrades K_JOBS");
    }

  // 6. Randomized sequence fuzzing against independent strict oracle.
  uint64_t rng = 0x51a7f00d9e3779b9ull;
  for (uint32_t t = 0; t < 2000u; ++t) {
    XnBarWarChan ch = {0, 0};
    int saw_war = 0, saw_nonwar = 0;
    uint32_t nedges = 1u + (uint32_t)(xorshift64(&rng) % 6u);
    for (uint32_t e = 0; e < nedges; ++e) {
      uint64_t r = xorshift64(&rng);
      uint32_t after = (uint32_t)(r & EXEC_STAGE_ALL);
      if (!after) after = EXEC_STAGE_COMPUTE;
      if ((r >> 8) & 1u) after |= EXEC_BARRIER_WAR_ONLY;
      if ((r >> 9) & 1u) after |= EXEC_BARRIER_AFTER_WRITES;
      if (((r >> 10) & 7u) == 0u) after |= EXEC_BARRIER_NEEDS_ALIAS;
      if (((r >> 13) & 7u) == 0u) after |= EXEC_BARRIER_EXPLICIT_ALIAS;
      int is_war = xnBarWarEdgeOk(after, EXEC_BARRIER_WAR_ONLY, bad_alias);
      int oracle_war = ((after & EXEC_BARRIER_WAR_ONLY) != 0u) && ((after & bad_alias) == 0u);
      CHECK(is_war == oracle_war, "fuzz edge %u.%u war mismatch", t, e);
      uint64_t st = (r >> 16) & 31u;
      if (!st) st = XN_BV_DISP;
      xnBarWarAccum(&ch, st, is_war);
      if (is_war) saw_war = 1;
      else saw_nonwar = 1;
    }
    int pure = xnBarWarChanPure(&ch);
    int oracle_pure = (saw_war && !saw_nonwar) ? 1 : 0;
    CHECK(pure == oracle_pure, "fuzz %u pure=%d oracle=%d", t, pure, oracle_pure);

    uint64_t r = xorshift64(&rng);
    XnBarWarQ q = {
      .kind = (uint32_t)(r % 10u),
      .after = (uint32_t)((r >> 4) & 31u),
      .before = (uint32_t)((r >> 9) & 31u),
      .enabled = (uint8_t)(((r >> 14) & 7u) != 0u),
      .war_only = (uint8_t)pure,
      .explicit_alias = (uint8_t)(((r >> 17) & 7u) == 0u),
      .alias_dirty = (uint8_t)(((r >> 20) & 3u) == 0u),
      .need_rs = (uint8_t)(((r >> 22) & 7u) == 0u),
      .pp_in_rt = (uint8_t)(((r >> 25) & 7u) == 0u),
    };
    uint32_t got = xnBarWarDecide(&q);
    uint32_t exp = oracle_decide(&q);
    CHECK(got == exp, "fuzz %u decide=%u oracle=%u", t, got, exp);
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {XN_BW_NEG_EDGE_ALIAS,     "edge_alias_flag"},
      {XN_BW_NEG_MIXED_NONWAR,   "mixed_nonwar_edge"},
      {XN_BW_NEG_EXPLICIT_ALIAS, "explicit_alias_veto"},
      {XN_BW_NEG_ALIAS_DIRTY,    "alias_dirty_veto"},
      {XN_BW_NEG_NEED_RS,        "need_rs_veto"},
      {XN_BW_NEG_STAGE_RS_AS,    "stage_rs_as_veto"},
      {XN_BW_NEG_KIND,           "kind_veto"},
      {XN_BW_NEG_EMPTY_STAGES,   "empty_stages_veto"},
      {XN_BW_NEG_PP_RT,          "pp_in_rt_veto"},
    };
    uint32_t caught = 0u, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t i = 0; i < total; ++i) {
      g_neg = negs[i].bit; g_fail = 0u; g_checks = 0u;
      run_all();
      if (g_fail) caught++;
      else printf("NEG MISSED: %s\n", negs[i].name);
    }
    if (caught == total) {
      printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, total);
      return 1;
    }
    printf("NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 0;
  }
  g_neg = 0u; g_fail = 0u; g_checks = 0u;
  run_all();
  if (g_fail) {
    printf("FAILED %u / %u checks\n", g_fail, g_checks);
    return 1;
  }
  printf("PASS test_exec_bar_war (%u checks)\n", g_checks);
  return 0;
}
