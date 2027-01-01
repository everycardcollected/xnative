// Decide after lowering. The console header alone cannot tell us whether
// two halves exchange data or a Metal thread runs two console lanes.
#ifndef GPUC_WIDE_H
#define GPUC_WIDE_H
#include "gpuc.h"
#include "shader.h"
#include "xn_wide_groups.h"

static inline XnWideReason gpuWideReason(const C *c, unsigned g, int paired,
                                        int exchange, int quads, int unknown) {
  const gpuProgram *p = c->p;
  if (p->stage != GPU_COMPUTE) return XN_WIDE_STAGE;
  if (p->flags & GPU_F_ORDERED) return XN_WIDE_GDS;
  if (p->lds_bytes || c->usesLds) return XN_WIDE_LDS;
  if (c->barriers) return XN_WIDE_BARRIER;
  // Check the decoded instructions, including operations that disappeared
  // during optimization. Data after the code is not an instruction stream.
  for (uint32_t k = 0; k < c->nop; k++) {
    const Inst *i = &c->op[k].i;
    const char *n = i->row->name;
    if (!strcmp(n, "s_barrier")) return XN_WIDE_BARRIER;
    if (i->row->enc == E_DS) {
      if (instField(i, 17, 1) || !strncmp(n, "ds_gws_", 7) || !strcmp(n, "ds_ordered_count") ||
          !strcmp(n, "ds_append") || !strcmp(n, "ds_consume")) return XN_WIDE_GDS;
      if (!strcmp(n, "ds_swizzle_b32")) {
        if (instField(i, 14, 2) == 2) return XN_WIDE_QUAD;
      } else if (strcmp(n, "ds_permute_b32") && strcmp(n, "ds_bpermute_b32")) return XN_WIDE_LDS;
    }
    if (i->row->enc == E_MUBUF && instField(i, 16, 1)) return XN_WIDE_LDS;
    if (i->form == FORM_DPP16 && instField(i, 40, 9) < 256) return XN_WIDE_QUAD;
    if (!strcmp(n, "image_get_lod") ||
        ((!strncmp(n, "image_sample", 12) || !strncmp(n, "image_gather4", 13)) &&
         !strstr(n, "_l") && !strstr(n, "_d"))) return XN_WIDE_QUAD;
  }
  if (quads || c->quads) return XN_WIDE_QUAD;
  if (c->waveSplit > 1) return XN_WIDE_SPLIT;
  if (paired || c->dual) return XN_WIDE_PAIRED;
  if (exchange) return XN_WIDE_EXCHANGE;
  if (!g || g % 32) return XN_WIDE_SHAPE;
  if (g >= XN_WIDE_THREADS) return XN_WIDE_LARGE;
  if (unknown) return XN_WIDE_UNKNOWN;
  // Ordinary device atomics impose no order on the start of different groups.
  return XN_WIDE_OK;
}

// Keep the names used by the rest of both Metal writers. Each consecutive
// run of 32 places has the same lanes as before, even in a short last group.
static inline void gpuWideInputs(Text *t, unsigned g, const char *bindings) {
  textAdd(t, "[[kernel, max_total_threads_per_threadgroup(%u)]] void main0(constant gpuEnv &env [[buffer(0)]]%s, uint3 grid_ [[thread_position_in_grid]]) {\n"
             "const uint3 group_ = uint3(grid_.x / %uu, grid_.y, grid_.z);\n"
             "const uint place_ = grid_.x %% %uu, sg_ = place_ / 32u, simd_ = place_ %% 32u;\n",
          XN_WIDE_THREADS, bindings, g, g);
}
#endif
