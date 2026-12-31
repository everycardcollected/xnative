// exec_ind_plan.h: indirect-argument routing for exec's `over` kernel (exec_kernels.inc), pure C so exec_metal.m and
// tests/unit/test_exec_ind_1d.c share one plan.
// Console mesh launches are one-dimensional. An indirect DISPATCH_MESH record is {ThreadGroupCountX, Reserved0,
// Reserved1_And_PayloadAddr_39_36, PayloadAddr_35_4}, and titles write {X, 0, 0, 0}; Metal's drawMeshThreadgroupsWithIndirectBuffer reads
// a 3-D grid, and X*0*0 is 0 groups. Kind 4 (MESH_1D) rewrites every indirect mesh record to {X, 1, 1}. Compute DispatchIndirect (kind 1)
// keeps D3D12's 3-D semantics.
#ifndef XN_EXEC_IND_PLAN_H
#define XN_EXEC_IND_PLAN_H
#include <stddef.h>
#include <stdint.h>
#include "exec.h"

// Record.kind & 0xff in exec_kernels.inc `over`.
enum {
  EXEC_IND_KIND_DRAW = 0u,         // DrawInstanced / DrawIndexedInstanced args, passed through (20-byte dst)
  EXEC_IND_KIND_GROUPS = 1u,       // 3-D compute groups, (wave_split << 8) multiplies Z
  EXEC_IND_KIND_RECT = 2u,         // rect-list draw (vertex count / 3 * 6)
  EXEC_IND_KIND_RECT_INDEXED = 3u, // indexed rect-list draw
  EXEC_IND_KIND_MESH_1D = 4u,      // console 1-D DispatchMesh: {a[0], 1, 1}
  EXEC_IND_KIND_WIDE = 5u,         // EXEC_TOPO_WIDE_LIST; + 1 indexed; + 2 EXEC_TOPO_WIDE_STRIP
  EXEC_IND_KIND_MESH_WIDE = 9u,    // console 1-D DispatchMesh with EXEC_TOPO_WIDE_LIST: {a[0] * EXEC_WIDE_MESH_SLICES, 1, 1}
};
#define EXEC_IND_MESH_1D_MAX 0x1000000u // same per-dimension bound as GROUPS

static inline uint32_t xn_ind_record_kind(uint32_t draw_flags, uint32_t topology, int mesh_ind_1d) {
  if ((draw_flags & EXEC_DRAW_MESH) && execTopoWide(topology)) return EXEC_IND_KIND_MESH_WIDE;
  if (draw_flags & EXEC_DRAW_MESH) return mesh_ind_1d ? EXEC_IND_KIND_MESH_1D : EXEC_IND_KIND_GROUPS;
  if (topology == 17u) return (draw_flags & EXEC_DRAW_INDEXED) ? EXEC_IND_KIND_RECT_INDEXED : EXEC_IND_KIND_RECT;
  if (execTopoExpands(topology)) return EXEC_IND_KIND_WIDE + (draw_flags & EXEC_DRAW_INDEXED ? 1u : 0u) + (topology == EXEC_TOPO_WIDE_STRIP ? 2u : 0u);
  return EXEC_IND_KIND_DRAW;
}
// A render range's indirect draws must go through `over` (never straight from guest memory).
static inline int xn_ind_needs_over(int clamp_indirect, int any_rect_ind, int any_mesh_ind, int mesh_ind_1d) {
  return (clamp_indirect != 0) || (any_rect_ind != 0) || (any_mesh_ind != 0 && mesh_ind_1d != 0);
}
// Per-draw gate: does this indirect draw need `over`? When clamp_indirect == 0, plain indirect draws (EXEC_IND_KIND_DRAW) read straight
// from guest memory even in mixed passes that also contain 1-D mesh or rect-list indirect draws.
static inline int xn_ind_draw_needs_over(int clamp_indirect, uint32_t draw_flags, uint32_t topology, int mesh_ind_1d) {
  if (clamp_indirect != 0) return 1;
  if (draw_flags & EXEC_DRAW_MESH) return mesh_ind_1d != 0 || execTopoWide(topology);
  return execTopoExpands(topology);
}
// Direct compute dispatch with any 0 grid axis runs no threadgroups on both console and Metal: skip it before its barriers and clears.
static inline int xn_disp_is_direct_zero(uint32_t flags, uint32_t cx, uint32_t cy, uint32_t cz) {
  return !(flags & EXEC_DRAW_INDIRECT) && (!cx || !cy || !cz);
}
static inline int xn_ind_use_direct(int clamp_indirect, int any_rect_ind, int any_mesh_ind, int mesh_ind_1d, int has_pre_clamped) {
  return !has_pre_clamped && !xn_ind_needs_over(clamp_indirect, any_rect_ind, any_mesh_ind, mesh_ind_1d);
}
// ops(): one `over` dispatch ahead of a run of consecutive render passes.
static inline int xn_ind_hoist_run(uint32_t total_ind, int clamp_indirect, int any_rect_ind, int any_mesh_ind, int mesh_ind_1d) {
  return total_ind > 0u && total_ind <= 2048u && xn_ind_needs_over(clamp_indirect, any_rect_ind, any_mesh_ind, mesh_ind_1d);
}
// May the `over` clamps of a later pass be hoisted across this barrier or pass (t_ops())?
enum {
  XN_CH_REJ_NONE     = 0u,
  XN_CH_REJ_TOGGLE   = 1u, // XNATIVE_CLAMP_HOIST_RO_BAR=0
  XN_CH_REJ_PRIOR_WR = 2u, // prior pass may write guest buffers / SL / unknown stores
  XN_CH_REJ_ALIAS    = 3u, // barrier carries NEEDS_ALIAS / EXPLICIT_ALIAS / SL_TEX
  XN_CH_REJ_WORK_BAR = 4u, // work->render barrier neither TEX_ONLY/WAR_ONLY/RAR nor unaliased
};
enum {
  XN_CH_RO_OK  = 0u,
  XN_CH_RO_UNK = 1u, // pipeline missing/non-gfx or !XN_STAGE_STORES_KNOWN
  XN_CH_RO_MEM = 2u, // XN_STAGE_STORES_MEM or DXIL_ABI_F_HAS_1D_UAV
  XN_CH_RO_IMG = 3u, // XN_STAGE_STORES_IMG while sl_active
  XN_CH_RO_SL  = 4u, // SharedLinear attachment
};
// Returns:
// 0 = allowed: no render-producer or compute/copy->render barrier
// 1 = allowed: every prior pass provably wrote no guest buffer, and the barrier has no alias/SL flags and is a pure render-producer, a
// private TEX_ONLY, a read-only WAR_ONLY/RAR, or an unaliased work->render barrier (records() already waits on all prior kWork)
// -1 = blocked: stop extending the hoisted run; *out_rej receives the reason
static inline int xn_ind_clamp_hoist_bar_ok_ex(int ro_bar_on, int prior_no_guest_mem_writes,
                                               uint32_t bar_after, uint32_t bar_before,
                                               int bar_range_unaliased_ok, uint32_t *out_rej) {
  const uint32_t rend = EXEC_STAGE_GEOMETRY | EXEC_STAGE_PIXEL;
  const uint32_t work = EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY;
  const int base_block = ((bar_after & rend) != 0u) ||
                         (((bar_after & work) != 0u) && ((bar_before & rend) != 0u));
  if (!base_block) {
    if (out_rej) *out_rej = XN_CH_REJ_NONE;
    return 0;
  }
  if (!ro_bar_on) {
    if (out_rej) *out_rej = XN_CH_REJ_TOGGLE;
    return -1;
  }
  if (!prior_no_guest_mem_writes) {
    if (out_rej) *out_rej = XN_CH_REJ_PRIOR_WR;
    return -1;
  }
  if (bar_after & (EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)) {
    if (out_rej) *out_rej = XN_CH_REJ_ALIAS;
    return -1;
  }
  if ((bar_after & work) == 0u) {
    if (out_rej) *out_rej = XN_CH_REJ_NONE;
    return 1;
  }
  if ((bar_after & (EXEC_BARRIER_TEX_ONLY | EXEC_BARRIER_WAR_ONLY | EXEC_BARRIER_RAR)) != 0u) {
    if (out_rej) *out_rej = XN_CH_REJ_NONE;
    return 1;
  }
  if (bar_range_unaliased_ok) {
    if (out_rej) *out_rej = XN_CH_REJ_NONE;
    return 1;
  }
  if (out_rej) *out_rej = XN_CH_REJ_WORK_BAR;
  return -1;
}
// May a graphics draw write guest buffer memory (`args_va`)? Unlike rk_draw_stores(), which also rejects read-only DXIL_ABI_F_HAS_1D_OP
// and non-SL IMG stores, hoisting an `over` clamp only needs zero guest-buffer/SL writes.
static inline int xn_ind_draw_writes_guest_buf(int pipe_valid, int is_gfx, uint32_t stage_stores,
                                               uint32_t abi_flags, uint32_t f_has_1d_uav,
                                               int sl_active, uint32_t *out_why) {
  if (!pipe_valid || !is_gfx || !(stage_stores & XN_STAGE_STORES_KNOWN)) {
    if (out_why) *out_why = XN_CH_RO_UNK;
    return 1;
  }
  if ((stage_stores & XN_STAGE_STORES_MEM) || (abi_flags & f_has_1d_uav)) {
    if (out_why) *out_why = XN_CH_RO_MEM;
    return 1;
  }
  if (sl_active && (stage_stores & XN_STAGE_STORES_IMG)) {
    if (out_why) *out_why = XN_CH_RO_IMG;
    return 1;
  }
  if (out_why) *out_why = XN_CH_RO_OK;
  return 0;
}
// Does an EXEC_OP_LABEL write overlap an indirect draw's args_va read? Returns 1 on overlap or invalid/zero/overflowing bounds: the
// caller must not hoist across the label.
static inline int xn_ind_label_overlaps_args(uint64_t lbl_va, uint32_t lbl_bytes,
                                             uint64_t args_va, uint32_t args_bytes) {
  if (!lbl_va || !lbl_bytes || !args_va || !args_bytes) return 1;
  if (lbl_va > UINT64_MAX - (uint64_t)lbl_bytes) return 1;
  if (args_va > UINT64_MAX - (uint64_t)args_bytes) return 1;
  return (lbl_va < args_va + (uint64_t)args_bytes && args_va < lbl_va + (uint64_t)lbl_bytes) ? 1 : 0;
}
// Lookahead across the SUBMITs of one HW0 TicketBatch for hoisting `over`. Set by exec.c around dev_ops() on the exec thread and cleared
// on return.
#define XN_XSUB_LA_MAX 4u
typedef struct {
  const ExecStream *stream;
  uint64_t submission;
  uint32_t first_pass_op;
  uint32_t first_pass_end;
} XnXsubLookaheadItem;
typedef struct {
  uint32_t n;
  uint32_t queue;
  uint64_t ticket;
  XnXsubLookaheadItem items[XN_XSUB_LA_MAX];
} XnXsubLookahead;
extern __thread XnXsubLookahead g_xn_xsub_la;
// May two render passes of one stream be merged across a render-producer BUFFER_ONLY barrier? Yes when neither side writes guest memory,
// images or SharedLinear and the barrier is not aliasing: then it orders nothing (exec_rp_keep.h K3).
static inline int xn_rp_merge_ro_buf_bar_ok(int ro_bar_on, int prior_no_guest_mem_writes,
                                            int next_no_guest_mem_writes,
                                            uint32_t bar_after, int range_unaliased_ok) {
  if (!ro_bar_on || !prior_no_guest_mem_writes || !next_no_guest_mem_writes) return 0;
  if (!(bar_after & EXEC_BARRIER_BUFFER_ONLY)) return 0;
  if (bar_after & (EXEC_BARRIER_NEEDS_ALIAS | EXEC_BARRIER_EXPLICIT_ALIAS | EXEC_BARRIER_SL_TEX)) return 0;
  return range_unaliased_ok ? 1 : 0;
}

// CPU reference of `kernel void over` for one record. src: the guest args (NULL = unmapped VA); dst: 5 words, of which
// groups kinds (1, 4) write 3. fault_cnt / fault_min_op model count[0] / count[1].
static inline void xn_ind_over_eval(uint32_t kind, const uint32_t *src, uint32_t dst[5], uint32_t *fault_cnt,
                                    uint32_t *fault_min_op, uint32_t op) {
  const uint32_t kbase = kind & 0xffu;
  const int groups = kbase == 1u;
  if (!src) {
    dst[0] = 0u; dst[1] = 0u; dst[2] = 0u;
    if (!groups && kbase != 4u && kbase != 9u) { dst[3] = 0u; dst[4] = 0u; }
    return;
  }
  if (kbase == 4u || kbase == 9u) {
    const uint32_t gx = src[0];
    if (gx <= EXEC_IND_MESH_1D_MAX) {
      dst[0] = kbase == 9u ? gx * EXEC_WIDE_MESH_SLICES : gx; dst[1] = 1u; dst[2] = 1u;
    } else {
      dst[0] = 0u; dst[1] = 0u; dst[2] = 0u;
      (*fault_cnt)++;
      if (op < *fault_min_op) *fault_min_op = op;
    }
    return;
  }
  const uint32_t zmul = (groups && (kind >> 8) > 1u) ? (kind >> 8) : 1u;
  const uint32_t a0 = src[0], a1 = src[1], a2 = src[2];
  const uint32_t n = kbase >= 7u ? execTopoVertices(EXEC_TOPO_WIDE_STRIP, a0) : kbase >= 5u ? execTopoVertices(EXEC_TOPO_WIDE_LIST, a0) : kbase >= 2u ? (a0 / 3u) * 6u : a0;
  const uint64_t a2z64 = groups ? ((uint64_t)a2 * (uint64_t)zmul) : (uint64_t)a2;
  const uint32_t a2z = (uint32_t)a2z64;
  const uint32_t w[3] = {n, a1, groups ? a2z : 1u};
  const uint64_t xy = (uint64_t)w[0] * w[1];
  const int fits = groups
      ? (a2z64 <= 0x1000000ull && w[0] <= 0x1000000u && w[1] <= 0x1000000u && w[2] <= 0x1000000u &&
         (!w[2] || (xy <= (1ull << 28) && xy * w[2] <= (1ull << 28))))
      : (xy <= (1ull << 26));
  if (fits) {
    dst[0] = n; dst[1] = a1; dst[2] = groups ? a2z : a2;
    if (!groups) {
      const uint32_t a4 = src[4];
      dst[3] = kbase == 3u || kbase == 6u || kbase == 8u ? a4 : src[3];
      dst[4] = a4;
    }
  } else {
    dst[0] = 0u; dst[1] = 0u; dst[2] = 0u;
    if (!groups) { dst[3] = 0u; dst[4] = 0u; }
    (*fault_cnt)++;
    if (op < *fault_min_op) *fault_min_op = op;
  }
}
#endif
