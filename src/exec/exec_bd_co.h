// exec_bd_co.h: how compute barrier deferral (exec_bar_defer.h) and cull overlap (exec_cull_ovl.h) work together. Pure C11, no Metal;
// shared by exec_metal.m and tests/unit/test_bar_defer_cull.c.
// The two track disjoint obligations. Cull overlap diverts the render bits (kGeometry | Fragment) of render -> compute requests and the
// label's Blit bit; compute deferral only holds the intra-encoder Dispatch -> Dispatch request (pendingForDisp & encDirtyForDisp ==
// Dispatch). Order for each title dispatch (need_stage):
// 1. co_resolve: every diverted request is proven against this consumer or put back into pendingForDisp;
// 2. the queue barrier serves every request on earlier encoders / passes (render bits included);
// 3. the candidate encoder barrier must be Dispatch only: no Blit / AS / RT part, no ordering point (exec_metal.m bd_title_stage,
//    XN_BD_F_SHAPE);
// 4. xn_bdco_block (below): no cull obligation may still be outstanding for this consumer;
// 5. the compute access proof (xn_bd_decide); any failure emits the barrier at once.
// What the combined proof cannot represent starts a fresh compute epoch (xn_bd_on_untracked): a co_fold that put a request back, a
// cross-queue edge, a jobs batch. Render passes, copies, clears, labels and ordering points do so anyway.
#ifndef XNATIVE_EXEC_BD_CO_H
#define XNATIVE_EXEC_BD_CO_H

#include <stdint.h>
#include <stdlib.h>
#include "exec_bar_defer.h"
#include "exec_cull_ovl.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_BDCO_ACTIVE = 2 };   // printed as with_cull in the [BAR_DEFER_CO] line

// Cull-state blockers (XnBdStats.cull_blk[], one per XN_BD_F_CULL flush).
enum {
  XN_BDCO_OK = 0,
  XN_BDCO_B_PENDING_Q,  // a non-Dispatch obligation (render / Blit / AS / ResourceState) is still pending for Dispatch
  XN_BDCO_B_RENDER,     // a diverted render -> compute request is not proven for this consumer
  XN_BDCO_B_LABEL,      // a diverted (sticky) label request is outstanding
  XN_BDCO_B_ALIAS,      // an explicit alias request waits for a Dispatch consumer
  XN_BDCO_B_N
};
_Static_assert(XN_BDCO_B_N <= sizeof(((XnBdStats *)0)->cull_blk) / sizeof(uint64_t), "cull_blk holds every blocker");

// Step 4, after co_resolve (step 1) and the queue barrier (step 2) of this title dispatch's need_stage.
// pend_live:  pendingForDisp (scopedDisp merged) & (prevDirtyForDisp | encDirtyForDisp | ResourceState)
// disp_bit:   the Dispatch stage bit
// disp_dirty: prevDirtyForDisp | encDirtyForDisp (the producers a Dispatch consumer may still have to wait for)
// xa_disp:    an explicit alias request waits for a Dispatch consumer (exec_metal.m xaMask & XA_DISP)
// Returns XN_BDCO_OK when no cull-state obligation is outstanding for this consumer, else the first blocker. The render / label tests
// apply only while cull overlap diverts (modes 1 / 3): in mode 2 (dry run) every request stays in pendingForDisp.
// A diverted render request that co_resolve proved for this very op (res_seq == op_seq, res_why == OK) is allowed: the consumer cannot
// race those passes. Any other remaining render request blocks. A sticky label blocks even when proven (strict).
static inline uint32_t xn_bdco_block(const XnCo *co, uint64_t pend_live, uint64_t disp_bit, uint64_t disp_dirty, int xa_disp) {
  if (pend_live & ~disp_bit) return XN_BDCO_B_PENDING_Q;
  if (xa_disp) return XN_BDCO_B_ALIAS;
  if (!xn_co_diverts(co)) return XN_BDCO_OK;
  if (co->lbl) return XN_BDCO_B_LABEL;
  const uint64_t rp = (co->impl[0] | co->guest[0] | co->guest_sc) & disp_dirty;
  if (rp && !(co->cur_valid && co->res_seq[0] == co->op_seq && co->res_why[0] == XN_CO_OK)) return XN_BDCO_B_RENDER;
  return XN_BDCO_OK;
}

// `xa_disp` for xn_bdco_block(). Explicit D3D12 aliasing (`xa_disp_req`) always blocks deferral. A SharedLinear Dispatch write in the
// encoder (`sl_enc_disp`) blocks only when it is not tracked in the current epoch (`sl_enc_disp_untracked != 0`); when it is in
// `st->pre`, xn_bd_decide proves disjointness itself and `slEncDirty` stays set for the later VIS flush.
static inline int xn_bdco_xa_disp(int xa_disp_req, int sl_enc_disp, int sl_enc_disp_untracked) {
  return (xa_disp_req || (sl_enc_disp && sl_enc_disp_untracked)) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif
#endif
