// gpuc2 SSA optimization pipeline:
//   1. Constant folding + Uniformity propagation
//   2. BDD EXEC/mask algebra + psel elimination (including pure-ALU inactive-lane proof!)
//   3. SSA resource provenance + compact 12-byte CB promotion + dominator View/Sampler dedup + .rodata slicing
//   4. Waterfall loop detection & uniform-descriptor elimination
//   5. Iterated Dead Code Elimination (DCE)
#include "v2.h"
#include "tables2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// O(1) union-find SSA forwarding table (eliminates O(N^2) v2ReplaceAllUses on giant megashaders!)
typedef struct {
  V2Val   *fwd;
  uint32_t cap;
  int      dirty;
} OptFwd;

static int optFwdInit(OptFwd *of, const V2Func *fn) {
  of->cap = fn->nval ? fn->nval : 1u;
  of->fwd = (V2Val *)malloc((size_t)of->cap * sizeof *of->fwd);
  of->dirty = 0;
  if (!of->fwd) return 0;
  for (uint32_t i = 0; i < of->cap; i++) of->fwd[i] = i;
  return 1;
}

static inline V2Val optFwdGet(OptFwd *of, V2Val v) {
  if (v >= of->cap) return v;
  V2Val r = v;
  while (r < of->cap && of->fwd[r] != r) r = of->fwd[r];
  while (v < of->cap && of->fwd[v] != r) { V2Val nx = of->fwd[v]; of->fwd[v] = r; v = nx; }
  return r;
}

static inline void optFwdReplace(OptFwd *of, V2Val oldv, V2Val newv) {
  if (oldv >= of->cap) return;
  V2Val r = optFwdGet(of, newv);
  if (r == oldv) return;
  of->fwd[oldv] = r;
  of->dirty = 1;
}

static inline void optFwdRewriteInst(OptFwd *of, V2Func *fn, V2Inst *in) {
  if (!of->dirty) return;
  for (uint32_t a = 0; a < in->nargs; a++) {
    V2Val v = fn->args[in->arg_off + a];
    if (v < of->cap && of->fwd[v] != v) fn->args[in->arg_off + a] = optFwdGet(of, v);
  }
}

static void optFwdFlushAndFree(OptFwd *of, V2Func *fn) {
  if (of->dirty) {
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v < of->cap && of->fwd[v] != v) fn->args[in->arg_off + a] = optFwdGet(of, v);
      }
    }
  }
  free(of->fwd);
  of->fwd = NULL;
  of->cap = 0;
  of->dirty = 0;
}

static int v2IsConstU32(const V2Func *fn, V2Val v, uint32_t *out) {
  if (v >= fn->nval) return 0;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->kind == V2_OP_CONST && in->type == V2_T_U32) {
    if (out) *out = (uint32_t)in->imm64;
    return 1;
  }
  return 0;
}

static int v2IsConstBool(const V2Func *fn, V2Val v, bool *out) {
  if (v >= fn->nval) return 0;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->kind == V2_OP_CONST && in->type == V2_T_BOOL) {
    if (out) *out = (in->imm64 != 0ull);
    return 1;
  }
  return 0;
}

static uint32_t v2Rev32(uint32_t x) {
  x = ((x & 0x55555555u) << 1) | ((x >> 1) & 0x55555555u);
  x = ((x & 0x33333333u) << 2) | ((x >> 2) & 0x33333333u);
  x = ((x & 0x0f0f0f0fu) << 4) | ((x >> 4) & 0x0f0f0f0fu);
  x = ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu);
  return (x << 16) | (x >> 16);
}

static int quadsEnv(void) {   // for measuring: 1 the proven pixel forms without the option, 2 more tells, 4 more only the quads
  static int on = -1;
  if (on < 0) { const char *e = getenv("XNATIVE_DEAD_QUADS"); on = e ? atoi(e) : 0; }
  return on;
}
static int optProvenPixel(const V2Func *fn) { return (quadsEnv() || (fn->c->p->flags & GPU_F_PROVEN)) && !(quadsEnv() & 4) && fn->msc_route && fn->c->p->stage == GPU_PIXEL; }
// Pass 1: Constant folding + copy/trivial-phi propagation + optimistic uniformity fixpoint
static void optCanonConsts(V2Func *fn);
// Compute programs of 64 lanes on two SIMD groups, first attempt only (without group memory): a mask that was turned into two numbers and back is itself. That takes away the
// questions only all 64 lanes can answer; v2HalvesApart (halves2.c) then has to prove the others, or gpuc2.c goes back to the form with group memory, where this is off.
// For compute programs with the option SHADER_OPT_PROVEN (GPU_F_PROVEN), or XNATIVE_LEAN bit 67108864 while it is measured.
static int optHalves(const V2Func *fn) {
  static int v = -1;
  if (v < 0) { const char *t = getenv("XNATIVE_LEAN"); v = t ? (atoi(t) >> 26) & 1 : 0; }
  const gpuProgram *p = fn->c->p;
  return p->stage == GPU_COMPUTE && fn->wave64 && !fn->c->tg64 && !fn->c->dual && (v || (p->flags & GPU_F_PROVEN)) && p->group[0] * p->group[1] * p->group[2] == 64u;
}

static void optConstAndUniform(V2Func *fn) {
  const int own_bits = optHalves(fn);
  optCanonConsts(fn);
  if (fn->oom) return;
  OptFwd of;
  if (!optFwdInit(&of, fn)) { fn->oom = 1; return; }
  // Step 1a: Forward RPO pass for copy/trivial-phi/constant folding
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      V2Val same = V2_VAL_NONE;
      int trivial = 1;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val op = fn->args[in->arg_off + a];
        if (op != in->dst) {
          if (same == V2_VAL_NONE) same = op;
          else if (same != op) trivial = 0;
        }
      }
      if (trivial && same != V2_VAL_NONE) {
        in->flags |= V2_F_DEAD;
        optFwdReplace(&of, in->dst, same);
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      if (in->kind == V2_OP_COPY && in->nargs == 1u) {
        in->flags |= V2_F_DEAD;
        optFwdReplace(&of, in->dst, fn->args[in->arg_off]);
        continue;
      }
      // Constant fold EXTRACT_LO/HI of PACK2 or CONST u64, and PACK2(EXTRACT_LO(x), EXTRACT_HI(x)) -> x
      if (in->kind == V2_OP_PACK2 && in->nargs == 2u) {
        V2Val lo = fn->args[in->arg_off], hi = fn->args[in->arg_off + 1u];
        const V2Inst *dlo = &fn->insts[fn->def_inst[lo]], *dhi = &fn->insts[fn->def_inst[hi]];
        if (dlo->kind == V2_OP_EXTRACT_LO && dhi->kind == V2_OP_EXTRACT_HI &&
            dlo->nargs == 1u && dhi->nargs == 1u &&
            optFwdGet(&of, fn->args[dlo->arg_off]) == optFwdGet(&of, fn->args[dhi->arg_off])) {
          V2Val orig = optFwdGet(&of, fn->args[dlo->arg_off]);
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of, in->dst, orig);
          continue;
        }
      }
      if ((in->kind == V2_OP_EXTRACT_LO || in->kind == V2_OP_EXTRACT_HI) && in->nargs == 1u) {
        int is_hi = (in->kind == V2_OP_EXTRACT_HI);
        V2Val av = fn->args[in->arg_off];
        const V2Inst *di = &fn->insts[fn->def_inst[av]];
        if (di->kind == V2_OP_PACK2 && di->nargs == 2u) {
          V2Val part = optFwdGet(&of, fn->args[di->arg_off + (is_hi ? 1u : 0u)]);
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of, in->dst, part);
          continue;
        }
        // And back: a number whose bits became the lanes' conditions, asked for as a number again, is that number (64 lanes, all there).
        if (own_bits && di->kind == V2_OP_BALLOT && di->type == V2_T_U64 && di->nargs == 1u && !di->aux0) {
          const V2Inst *bit = &fn->insts[fn->def_inst[optFwdGet(&of, fn->args[di->arg_off])]];
          if (bit->kind == V2_OP_MASK_BIT && bit->nargs == 2u) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, optFwdGet(&of, fn->args[bit->arg_off + (is_hi ? 1u : 0u)]));
            fn->halves = 1;
            continue;
          }
        }
        if (di->kind == V2_OP_CONST && di->type == V2_T_U64) {
          in->kind = V2_OP_CONST;
          in->nargs = 0u;
          in->uni = V2_UNI_CONST;
          in->flags |= V2_F_UNIFORM_OP;
          in->imm64 = is_hi ? (di->imm64 >> 32) : (di->imm64 & 0xffffffffull);
          continue;
        }
      }
      // The bit a lane reads back from a mask that was made of one condition is that condition of its own: ballot(m) has bit k set exactly when lane k has m, and every lane of a compute
      // program is there. The two halves of the mask then need not be brought together at all.
      if (own_bits && in->kind == V2_OP_MASK_BIT && in->nargs == 2u) {
        const V2Inst *lo = &fn->insts[fn->def_inst[fn->args[in->arg_off]]], *hi = &fn->insts[fn->def_inst[fn->args[in->arg_off + 1u]]];
        if (lo->kind == V2_OP_EXTRACT_LO && hi->kind == V2_OP_EXTRACT_HI && optFwdGet(&of, fn->args[lo->arg_off]) == optFwdGet(&of, fn->args[hi->arg_off])) {
          const V2Inst *b = &fn->insts[fn->def_inst[optFwdGet(&of, fn->args[lo->arg_off])]];
          if (b->kind == V2_OP_BALLOT && b->type == V2_T_U64 && b->nargs == 1u && !b->aux0) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, optFwdGet(&of, fn->args[b->arg_off]));
            fn->halves = 1;
            continue;
          }
        }
      }
      // Constant fold 32-bit SALU ops (essential for descriptor table offset folding!)
      if (in->kind == V2_OP_SALU && in->type == V2_T_U32 && in->aux1 == 0u) {
        uint32_t ca = 0, cb = 0, res = 0;
        int ha = (in->nargs >= 1u) && v2IsConstU32(fn, fn->args[in->arg_off], &ca);
        int hb = (in->nargs >= 2u) && v2IsConstU32(fn, fn->args[in->arg_off + 1u], &cb);
        int folded = 0;
        if (in->aux0 >= V2_SSUB_AND32 && in->aux0 <= V2_SSUB_NOT32) {
          if (in->aux0 == V2_SSUB_NOT32 && ha) { res = ~ca; folded = 1; }
          else if (ha && hb) {
            switch (in->aux0) {
              case V2_SSUB_AND32:   res = ca & cb; folded = 1; break;
              case V2_SSUB_OR32:    res = ca | cb; folded = 1; break;
              case V2_SSUB_XOR32:   res = ca ^ cb; folded = 1; break;
              case V2_SSUB_ANDN232: res = ca & ~cb; folded = 1; break;
              case V2_SSUB_ORN232:  res = ca | ~cb; folded = 1; break;
              case V2_SSUB_NAND32:  res = ~(ca & cb); folded = 1; break;
              case V2_SSUB_NOR32:   res = ~(ca | cb); folded = 1; break;
              case V2_SSUB_XNOR32:  res = ~(ca ^ cb); folded = 1; break;
            }
          }
        } else if (in->aux0 < (uint32_t)V2_NSCALAR_ROWS) {
          const char *sn = v2ScalarRows[in->aux0].name;
          if (!strcmp(sn, "s_brev_b32") && ha) { res = v2Rev32(ca); folded = 1; }
          else if (ha && hb) {
            if (!strcmp(sn, "s_add_u32") || !strcmp(sn, "s_add_i32") || !strcmp(sn, "s_addk_i32")) { res = ca + cb; folded = 1; }
            else if (!strcmp(sn, "s_sub_u32") || !strcmp(sn, "s_sub_i32")) { res = ca - cb; folded = 1; }
            else if (!strcmp(sn, "s_lshl_b32")) { res = ca << (cb & 31u); folded = 1; }
            else if (!strcmp(sn, "s_lshr_b32")) { res = ca >> (cb & 31u); folded = 1; }
            else if (!strcmp(sn, "s_ashr_i32")) { res = (uint32_t)((int32_t)ca >> (cb & 31u)); folded = 1; }
            else if (!strcmp(sn, "s_mul_i32") || !strcmp(sn, "s_mulk_i32")) { res = ca * cb; folded = 1; }
            else if (!strcmp(sn, "s_lshl1_add_u32")) { res = (ca << 1) + cb; folded = 1; }
            else if (!strcmp(sn, "s_lshl2_add_u32")) { res = (ca << 2) + cb; folded = 1; }
            else if (!strcmp(sn, "s_lshl3_add_u32")) { res = (ca << 3) + cb; folded = 1; }
            else if (!strcmp(sn, "s_lshl4_add_u32")) { res = (ca << 4) + cb; folded = 1; }
          }
        }
        if (folded) {
          in->kind = V2_OP_CONST;
          in->nargs = 0u;
          in->uni = V2_UNI_CONST;
          in->flags |= V2_F_UNIFORM_OP;
          in->imm64 = res;
        }
      }
      // Constant fold SELECT with constant condition
      if (in->kind == V2_OP_SELECT && in->nargs == 3u) {
        bool cb = false;
        if (v2IsConstBool(fn, fn->args[in->arg_off], &cb)) {
          V2Val pick = fn->args[in->arg_off + (cb ? 1u : 2u)];
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of, in->dst, pick);
        }
      }
    }
  }
  optFwdFlushAndFree(&of, fn);
  // Collapse multi-block trivial/constant PHI chains exposed by canonicalization/folding
  for (int piter = 0; piter < 4 && !fn->oom; piter++) {
    OptFwd pof;
    if (!optFwdInit(&pof, fn)) { fn->oom = 1; return; }
    int pch = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      V2Block *bk = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        V2Inst *in = &fn->insts[bk->phis[k]];
        if (in->flags & V2_F_DEAD) continue;
        optFwdRewriteInst(&pof, fn, in);
        V2Val same = V2_VAL_NONE;
        int trivial = 1;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val op = fn->args[in->arg_off + a];
          if (op != in->dst) {
            if (same == V2_VAL_NONE) same = op;
            else if (same != op) { trivial = 0; break; }
          }
        }
        if (trivial && same != V2_VAL_NONE) {
          in->flags |= V2_F_DEAD;
          optFwdReplace(&pof, in->dst, same);
          pch = 1;
        }
      }
      for (uint32_t k = 0; k < bk->ninst; k++) {
        V2Inst *in = &fn->insts[bk->insts[k]];
        if (!(in->flags & V2_F_DEAD)) optFwdRewriteInst(&pof, fn, in);
      }
    }
    optFwdFlushAndFree(&pof, fn);
    if (!pch) break;
  }

  // Step 1b: Optimistic uniformity fixpoint across loops, SGPR PHIs & divergent branches!
  // On non-lossy stages (CS/MS), RDNA2 wave-wide ops (ANY/BALLOT/READFIRSTLANE/READLANE) are wave-uniform.
  // On lossy stages (PS/VS), Metal executes 32-lane SIMD groups across multiple 4-lane quads / vertices,
  // so quad_* wave ops & quad-divergent branches are ONLY quad-uniform (V2_UNI_DIV across SIMD32)!
  const int lossy = fn->c->lossy ? 1 : 0;
  v2ComputePostDom(fn);
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_CONST) {
      in->uni = V2_UNI_CONST;
    } else if (in->kind == V2_OP_PARAM) {
      if (lossy) {
        int draw_unif = 0;
        if (in->reg < R_SCC) {
          draw_unif = 1;
          const gpuProgram *gp = fn->c->p;
          for (uint32_t k = 0; k < gp->ninit; k++) {
            const gpuInit *gi = &gp->init[k];
            if (!gi->vgpr && in->reg >= gi->reg && in->reg < gi->reg + gi->count) {
              draw_unif = (gi->kind == GPU_IN_USER || gi->kind == GPU_IN_CONST);
              break;
            }
          }
        }
        in->uni = draw_unif ? V2_UNI_WAVE : V2_UNI_DIV;
      } else {
        in->uni = (in->reg < 256u || in->reg >= 0x400u) ? V2_UNI_WAVE : V2_UNI_DIV;
      }
    } else if ((in->kind == V2_OP_ANY && in->aux0 != 2u) || in->kind == V2_OP_BALLOT ||
               in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) {
      in->uni = V2_UNI_WAVE;
    } else if (in->kind == V2_OP_PIXEL_REDUCE) {
      in->uni = (fn->c->tg64 && !(in->aux0 & 0x100u)) ? V2_UNI_SIMD32 : V2_UNI_WAVE;
    } else if (in->kind == V2_OP_PHI) {
      in->uni = (((in->reg < R_SCC || in->reg >= 0x400u) && in->type != V2_T_BOOL) || in->reg == R_SCC) ? V2_UNI_WAVE : V2_UNI_DIV;
    } else if (in->kind == V2_OP_SALU || in->kind == V2_OP_PACK2 ||
               in->kind == V2_OP_EXTRACT_LO || in->kind == V2_OP_EXTRACT_HI ||
               in->kind == V2_OP_SMEM_LOAD || in->kind == V2_OP_LOAD_WB || in->kind == V2_OP_WB_LOAD ||
               in->kind == V2_OP_RESULT_PART ||
               in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP ||
               in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_CB_LOAD ||
               in->kind == V2_OP_LOAD_BD ||
               in->kind == V2_OP_BOOL_NOT || (in->kind >= V2_OP_BOOL_AND && in->kind <= V2_OP_BOOL_XNOR) ||
               in->kind == V2_OP_CMP || in->kind == V2_OP_SELECT || in->kind == V2_OP_PSEL ||
               in->kind == V2_OP_CARRY_ADD || in->kind == V2_OP_CARRY_SUB || in->kind == V2_OP_CARRY_OUT ||
               in->kind == V2_OP_VALU || in->kind == V2_OP_MUL_LEGACY || in->kind == V2_OP_MAD_LEGACY ||
               (in->kind == V2_OP_IMG_OP && in->type != V2_T_VOID && !(in->flags & V2_F_SIDE_FX))) {
      in->uni = V2_UNI_WAVE;
    } else {
      in->uni = V2_UNI_DIV;
    }
  }
  uint32_t nb = fn->nblock;
  uint8_t *phi_cap = (uint8_t *)malloc(nb ? nb : 1u);
  uint8_t *br_cap = (uint8_t *)malloc(nb ? nb : 1u);
  uint32_t *bfs_q = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *bfs_q);
  uint32_t *bfs_vis = (uint32_t *)calloc(nb ? nb : 1u, sizeof *bfs_vis);
  uint32_t bfs_gen = 0u;
  if (!phi_cap || !br_cap || !bfs_q || !bfs_vis) {
    free(phi_cap); free(br_cap); free(bfs_q); free(bfs_vis);
    fn->oom = 1;
    return;
  }
  memset(phi_cap, V2_UNI_WAVE, nb);
  memset(br_cap, V2_UNI_WAVE, nb);
  int uni_max = (int)fn->nrpo + 16;
  if (uni_max < 64) uni_max = 64;
  int uni_conv = 0;
  for (int iter = 0; iter < uni_max; iter++) {
    int ch = 0;
    // Propagate divergent-branch control dependence to join/loop-header PHIs
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t d = fn->rpo[ri];
      const V2Block *db = &fn->blocks[d];
      if (db->nsucc < 2u || db->ninst == 0u) continue;
      const V2Inst *ti = &fn->insts[db->insts[db->ninst - 1u]];
      if ((ti->flags & V2_F_DEAD) || ti->kind != V2_OP_BRANCH || ti->nargs < 1u) continue;
      V2Val cv = fn->args[ti->arg_off];
      uint8_t cu = (cv < fn->nval) ? fn->insts[fn->def_inst[cv]].uni : V2_UNI_DIV;
      if (cu < br_cap[d]) {
        br_cap[d] = cu;
        int32_t m = db->ipdom;
        if (m >= 0 && (uint32_t)m < nb && cu < phi_cap[m]) phi_cap[m] = cu;
        bfs_gen++;
        uint32_t qh = 0u, qt = 0u;
        for (uint8_t s = 0; s < db->nsucc; s++) {
          int32_t nx = db->succ[s];
          if (nx < 0 || (uint32_t)nx >= nb || !fn->blocks[nx].reachable) continue;
          if (cu < phi_cap[nx]) phi_cap[nx] = cu;
          if (nx != m && bfs_vis[nx] != bfs_gen) { bfs_vis[nx] = bfs_gen; bfs_q[qt++] = (uint32_t)nx; }
        }
        while (qh < qt) {
          uint32_t u = bfs_q[qh++];
          const V2Block *ub = &fn->blocks[u];
          for (uint8_t s = 0; s < ub->nsucc; s++) {
            int32_t nx = ub->succ[s];
            if (nx < 0 || (uint32_t)nx >= nb || !fn->blocks[nx].reachable) continue;
            if (cu < phi_cap[nx]) phi_cap[nx] = cu;
            if (nx != m && bfs_vis[nx] != bfs_gen) { bfs_vis[nx] = bfs_gen; bfs_q[qt++] = (uint32_t)nx; }
          }
        }
      }
    }
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t b = fn->rpo[ri];
      V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        V2Inst *in = &fn->insts[bk->phis[k]];
        if ((in->flags & V2_F_DEAD) || in->uni == V2_UNI_DIV) continue;
        V2Val first_other = V2_VAL_NONE;
        int multi_in = 0;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val op = fn->args[in->arg_off + a];
          if (op == in->dst) continue;
          if (first_other == V2_VAL_NONE) first_other = op;
          else if (op != first_other) { multi_in = 1; break; }
        }
        uint8_t min_u = multi_in ? phi_cap[b] : V2_UNI_CONST;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val op = fn->args[in->arg_off + a];
          uint8_t u = (op < fn->nval) ? fn->insts[fn->def_inst[op]].uni : V2_UNI_DIV;
          if (u < min_u) min_u = u;
        }
        uint8_t nu = (min_u >= V2_UNI_SIMD32) ? min_u : V2_UNI_DIV;
        if (nu < in->uni) { in->uni = nu; ch = 1; }
      }
      for (uint32_t k = 0; k < bk->ninst; k++) {
        V2Inst *in = &fn->insts[bk->insts[k]];
        if ((in->flags & V2_F_DEAD) || in->uni == V2_UNI_DIV) continue;
        if (in->kind == V2_OP_CONST || in->kind == V2_OP_PARAM ||
            in->kind == V2_OP_PIXEL_REDUCE) continue;
        if (!lossy && ((in->kind == V2_OP_ANY && in->aux0 != 2u) || in->kind == V2_OP_BALLOT ||
                       in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE)) continue;
        uint8_t nu = V2_UNI_DIV;
        if (lossy && (in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE)) {
          V2Val sv = (in->nargs >= 1u) ? fn->args[in->arg_off] : V2_VAL_NONE;
          uint8_t su = (sv < fn->nval) ? fn->insts[fn->def_inst[sv]].uni : V2_UNI_DIV;
          nu = (su >= V2_UNI_SIMD32) ? ((su == V2_UNI_CONST) ? V2_UNI_WAVE : su) : V2_UNI_DIV;
        } else if (in->kind == V2_OP_IMG_OP && in->type != V2_T_VOID && !(in->flags & V2_F_SIDE_FX) && in->nargs >= 2u) {
          uint8_t u_img = V2_UNI_WAVE;
          for (uint32_t a = 0; a + 1u < in->nargs; a++) {
            V2Val op = fn->args[in->arg_off + a];
            uint8_t u = (op < fn->nval) ? fn->insts[fn->def_inst[op]].uni : V2_UNI_DIV;
            if (u < u_img) u_img = u;
          }
          nu = (u_img >= V2_UNI_SIMD32) ? ((u_img == V2_UNI_CONST) ? V2_UNI_WAVE : u_img) : V2_UNI_DIV;
        } else {
          uint8_t min_u = V2_UNI_CONST;
          uint32_t nchk = in->nargs;
          // For SMEM_LOAD with explicit exec guard (from de-waterfall), ignore trailing exec for uniformity
          if (in->kind == V2_OP_SMEM_LOAD && (in->flags & V2_F_HAS_EXEC) && nchk > 0u) nchk--;
          for (uint32_t a = 0; a < nchk; a++) {
            V2Val op = fn->args[in->arg_off + a];
            uint8_t u = (op < fn->nval) ? fn->insts[fn->def_inst[op]].uni : V2_UNI_DIV;
            if (u < min_u) min_u = u;
          }
          if (in->kind == V2_OP_SMEM_LOAD || in->kind == V2_OP_LOAD_WB || in->kind == V2_OP_WB_LOAD ||
              in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_CB_LOAD || in->kind == V2_OP_LOAD_BD ||
              in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP || in->kind == V2_OP_RESULT_PART ||
              (lossy && ((in->kind == V2_OP_ANY && in->aux0 != 2u) || in->kind == V2_OP_BALLOT))) {
            nu = (min_u >= V2_UNI_SIMD32) ? ((min_u == V2_UNI_CONST) ? V2_UNI_WAVE : min_u) : V2_UNI_DIV;
          } else {
            nu = min_u;
          }
        }
        if (nu < in->uni) { in->uni = nu; ch = 1; }
      }
    }
    if (!ch) { uni_conv = 1; break; }
  }
  free(phi_cap); free(br_cap); free(bfs_q); free(bfs_vis);
  if (!uni_conv) {
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_CONST || in->kind == V2_OP_PARAM ||
          in->kind == V2_OP_PIXEL_REDUCE) continue;
      if (!lossy && ((in->kind == V2_OP_ANY && in->aux0 != 2u) || in->kind == V2_OP_BALLOT ||
                     in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE)) continue;
      in->uni = V2_UNI_DIV;
    }
  }

  // Step 1c: Sync V2_F_UNIFORM_OP (clearing V2_F_CONST_SPACE if no longer uniform!) & fold READFIRSTLANE(uniform)
  uint8_t rfl_min_uni = fn->c->tg64 ? V2_UNI_WAVE : V2_UNI_SIMD32;
  if (!optFwdInit(&of, fn)) { fn->oom = 1; return; }
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      if (in->uni >= V2_UNI_SIMD32) in->flags |= V2_F_UNIFORM_OP;
      else in->flags &= (uint16_t)~(V2_F_UNIFORM_OP | V2_F_CONST_SPACE);
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      if (in->uni >= V2_UNI_SIMD32) in->flags |= V2_F_UNIFORM_OP;
      else in->flags &= (uint16_t)~(V2_F_UNIFORM_OP | V2_F_CONST_SPACE);
      if (in->kind == V2_OP_READFIRSTLANE && in->nargs >= 1u) {
        V2Val src = fn->args[in->arg_off];
        if (src < fn->nval && fn->insts[fn->def_inst[src]].uni >= rfl_min_uni) {
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of, in->dst, src);
        }
      }
    }
  }
  optFwdFlushAndFree(&of, fn);
}

// R86-61 diagnostics (XNATIVE_GPUC_OPT_DIAG=1): counters only, never change the IR.
typedef struct {
  uint32_t widen, widen_true, none_psel, dem_iters, dem_conv, dem_max, bnd_conv;
  uint32_t psel_pre_b, psel_elim_b, surv_true, surv_part, nphi_arm, sidefx_fix;
} OptDiag;
static _Thread_local OptDiag g_od;
static int optDiagOn(void) { const char *e = getenv("XNATIVE_GPUC_OPT_DIAG"); return e && e[0] == '1'; }

// Pass 2: BDD EXEC-mask algebra + psel elimination
static BddId v2GetBdd(V2Func *fn, V2Val v) {
  if (v >= fn->nval) return BDD_NONE;
  if (fn->val_bdd[v] != BDD_NONE) return fn->val_bdd[v];
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  BddId r = BDD_NONE;
  if (in->kind == V2_OP_CONST && in->type == V2_T_BOOL) {
    r = in->imm64 ? BDD_TRUE : BDD_FALSE;
  } else if (in->kind == V2_OP_NONHELPER) {
    r = bddNewVar(&fn->bdd, BDD_VAR_NONHELP, v);
  } else if (in->kind == V2_OP_BOOL_NOT && in->nargs == 1u) {
    r = bddNot(&fn->bdd, v2GetBdd(fn, fn->args[in->arg_off]));
  } else if (in->kind >= V2_OP_BOOL_AND && in->kind <= V2_OP_BOOL_XNOR && in->nargs == 2u) {
    BddId a = v2GetBdd(fn, fn->args[in->arg_off]);
    BddId b = v2GetBdd(fn, fn->args[in->arg_off + 1u]);
    switch (in->kind) {
      case V2_OP_BOOL_AND:   r = bddAnd(&fn->bdd, a, b); break;
      case V2_OP_BOOL_OR:    r = bddOr(&fn->bdd, a, b); break;
      case V2_OP_BOOL_XOR:   r = bddXor(&fn->bdd, a, b); break;
      case V2_OP_BOOL_ANDN2: r = bddAndNot(&fn->bdd, a, b); break;
      case V2_OP_BOOL_ORN2:  r = bddOr(&fn->bdd, a, bddNot(&fn->bdd, b)); break;
      case V2_OP_BOOL_NAND:  r = bddNot(&fn->bdd, bddAnd(&fn->bdd, a, b)); break;
      case V2_OP_BOOL_NOR:   r = bddNot(&fn->bdd, bddOr(&fn->bdd, a, b)); break;
      case V2_OP_BOOL_XNOR:  r = bddNot(&fn->bdd, bddXor(&fn->bdd, a, b)); break;
      default: break;
    }
  } else if (in->kind == V2_OP_PHI) {
    r = bddNewVar(&fn->bdd, BDD_VAR_PHI, v);
  } else if (in->kind == V2_OP_WQM) {
    // Metal rasterizer only launches 2x2 pixel quads with >=1 non-helper pixel,
    // so quad_any(!simd_is_helper_thread()) is identically TRUE in pixel stage!
    if (fn->c->p->stage == GPU_PIXEL && in->nargs == 1u) {
      V2Val src = fn->args[in->arg_off];
      const V2Inst *si = &fn->insts[fn->def_inst[src]];
      if (si->kind == V2_OP_NONHELPER || v2GetBdd(fn, src) == BDD_TRUE) {
        r = BDD_TRUE;
        fn->val_bdd[v] = r;
        return r;
      }
    }
    r = bddNewVar(&fn->bdd, BDD_VAR_QUAD, v);
  } else if (in->uni >= V2_UNI_SIMD32) {
    r = bddNewVar(&fn->bdd, BDD_VAR_UNIFORM, v);
  } else {
    r = bddNewVar(&fn->bdd, BDD_VAR_LANE, v);
  }
  fn->val_bdd[v] = r;
  return r;
}

// R86-61 (XNATIVE_GPUC_EXEC_DEMAND, default 0 = off, see shader.h): optDemandOr widened any union that created more than 16 BDD nodes to
// its top 5 decisions (sound: f => widen(f)), which over-approximated demand and kept PSELs/PHIs whose old arm no lane
// observes (e7d662cd 2000->1984 B, 3b51c4f5 1344->1312 B G17S stack when lifted). With the option the threshold is
// 2048 nodes while the table holds < 600k nodes (BDD_MAX_NODES is 1M); past that it falls back to 16. Deterministic: it
// depends only on the IR. Widening itself is unchanged, so every demand set stays a sound over-approximation.
static _Thread_local uint32_t g_demand_grow = 16u;
static inline BddId optDemandOr(BddTab *t, BddId cur, BddId add) {
  if (cur == BDD_TRUE || add == BDD_TRUE || add == BDD_NONE) return BDD_TRUE;
  if (add == BDD_FALSE || cur == add) return cur;
  if (cur == BDD_FALSE) return add;
  uint32_t before = t->nnodes;
  uint32_t grow = (g_demand_grow > 16u && before < 600000u) ? g_demand_grow : 16u;
  BddId r = bddOr(t, cur, add);
  if (r == BDD_NONE || t->nnodes > before + grow) {
    g_od.widen++;
    // Widen both operands to top 5 outer decisions instead of collapsing straight to BDD_TRUE!
    BddId wc = bddWidenDepth(t, cur, 5);
    BddId wa = bddWidenDepth(t, add, 5);
    BddId wr = bddOr(t, wc, wa);
    if (wr == BDD_NONE) { g_od.widen_true++; return BDD_TRUE; }
    wr = bddWidenDepth(t, wr, 5);
    if (wr == BDD_TRUE) g_od.widen_true++;
    return wr;
  }
  return r;
}

// Algebraic PSEL bypass helpers:
//   PSEL(p2, nv, PSEL(p1, _, ov)) == PSEL(p2, nv, ov)  whenever p1 => p2 (eliminates dead VGPR overwrite chains!)
//   PSEL(p2, PSEL(p1, n1, o1), ov) == PSEL(p2, n1, ov) if p2 => p1, or PSEL(p2, o1, ov) if p2 & p1 == 0!
static V2Val optBypassPselOld(V2Func *fn, V2Val ov, BddId pb, uint32_t cur_blk, int depth) {
  while (depth < 16 && ov < fn->nval) {
    const V2Inst *oi = &fn->insts[fn->def_inst[ov]];
    if (oi->flags & V2_F_DEAD) break;
    if (oi->kind == V2_OP_PSEL && oi->nargs == 3u) {
      V2Val opv = fn->args[oi->arg_off];
      BddId opb = v2GetBdd(fn, opv);
      if (opb != BDD_NONE && bddImplies(&fn->bdd, opb, pb)) {
        ov = fn->args[oi->arg_off + 2u];
        depth++;
        continue;
      }
    } else if (oi->kind == V2_OP_PHI && oi->nargs > 0u && depth < 6 && !fn->blocks[oi->block].header) {
      int has_back = 0;
      for (uint32_t a = 0; a < oi->nargs; a++) {
        uint32_t pb_blk = fn->phi_blks[oi->arg_off + a];
        if (pb_blk >= fn->nblock || fn->blocks[pb_blk].rpo >= fn->blocks[oi->block].rpo) { has_back = 1; break; }
      }
      if (has_back) break;
      V2Val common = V2_VAL_NONE;
      int ok = 1;
      for (uint32_t a = 0; a < oi->nargs; a++) {
        V2Val av = fn->args[oi->arg_off + a];
        if (av == ov) continue; // self-loop edge preserves common
        V2Val sv = optBypassPselOld(fn, av, pb, cur_blk, depth + 1);
        if (common == V2_VAL_NONE) common = sv;
        else if (sv != common) { ok = 0; break; }
      }
      if (ok && common != V2_VAL_NONE && common != ov && common < fn->nval) {
        const V2Inst *ci = &fn->insts[fn->def_inst[common]];
        if (ci->kind == V2_OP_CONST || v2Dominates(fn, ci->block, cur_blk)) {
          ov = common;
          depth++;
          continue;
        }
      }
    }
    break;
  }
  return ov;
}

static V2Val optBypassPselNew(V2Func *fn, V2Val nv, BddId pb, int depth) {
  while (depth < 16 && nv < fn->nval) {
    const V2Inst *ni = &fn->insts[fn->def_inst[nv]];
    if (ni->flags & V2_F_DEAD) break;
    if (ni->kind == V2_OP_PSEL && ni->nargs == 3u) {
      V2Val npv = fn->args[ni->arg_off];
      BddId npb = v2GetBdd(fn, npv);
      if (npb != BDD_NONE && bddImplies(&fn->bdd, pb, npb)) {
        nv = fn->args[ni->arg_off + 1u];
        depth++;
        continue;
      }
      if (npb != BDD_NONE && bddDisjoint(&fn->bdd, pb, npb)) {
        nv = fn->args[ni->arg_off + 2u];
        depth++;
        continue;
      }
    }
    break;
  }
  return nv;
}

// Helper: prove ANY(ev) holds at block `b` (or on edge `pred -> b`), checking dominating `if (ANY(m))`
// branches, pixel entry_nh, and loop-header PHIs whose every incoming edge guarantees ANY(arg_k)!
static int optEdgeHasAny(V2Func *fn, uint32_t pred, uint32_t dst, V2Val ev, BddId eb) {
  const V2Block *pb = &fn->blocks[pred];
  if (pb->nsucc == 2u && pb->ninst > 0u) {
    const V2Inst *term = &fn->insts[pb->insts[pb->ninst - 1u]];
    if (term->kind == V2_OP_BRANCH && term->nargs >= 1u) {
      V2Val cv = fn->args[term->arg_off];
      if (cv < fn->nval) {
        const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
        if (ci->kind == V2_OP_ANY && ci->nargs == 1u) {
          V2Val mv = fn->args[ci->arg_off];
          int32_t act_s = term->aux0 ? pb->succ[1] : pb->succ[0];
          int32_t skp_s = term->aux0 ? pb->succ[0] : pb->succ[1];
          if (act_s == (int32_t)dst && act_s != skp_s) {
            BddId mb = v2GetBdd(fn, mv);
            if (mv == ev || (mb != BDD_NONE && eb != BDD_NONE && bddImplies(&fn->bdd, mb, eb)))
              return 1;
          }
        }
      }
    }
  }
  return 0;
}

// R86-47b: lane condition every lane satisfies on the CFG edge pred -> dst. The only source is a uniform branch on
// ANY(m) (s_cbranch_execz / execnz / vccz / vccnz, or SCC = ANY(m) from s_and_saveexec): on the edge taken when
// ANY(m) is false, m is false in every lane, so the lane condition is !m. BDD_TRUE when nothing is known. Not used
// in the pixel stage: there ANY ignores helper lanes (SM 6.6 wave ops), and a helper lane may still hold m.
static BddId optEdgeLaneCond(V2Func *fn, uint32_t pred, uint32_t dst) {
  if (pred >= fn->nblock) return BDD_TRUE;
  const V2Block *pb = &fn->blocks[pred];
  if (pb->nsucc != 2u || pb->ninst == 0u || pb->succ[0] == pb->succ[1]) return BDD_TRUE;
  const V2Inst *term = &fn->insts[pb->insts[pb->ninst - 1u]];
  if (term->kind != V2_OP_BRANCH || term->nargs < 1u) return BDD_TRUE;
  V2Val cv = fn->args[term->arg_off];
  if (cv >= fn->nval) return BDD_TRUE;
  const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
  if ((ci->flags & V2_F_DEAD) || ci->kind != V2_OP_ANY || ci->nargs != 1u || ci->aux0 == 2u) return BDD_TRUE;
  int32_t skp_s = term->aux0 ? pb->succ[0] : pb->succ[1];
  if (skp_s != (int32_t)dst) return BDD_TRUE;
  BddId mb = v2GetBdd(fn, fn->args[ci->arg_off]);
  if (mb == BDD_NONE) return BDD_TRUE;
  BddId nm = bddNot(&fn->bdd, mb);
  return nm == BDD_NONE ? BDD_TRUE : nm;
}

static int optBlockHasAny(V2Func *fn, uint32_t b, V2Val ev, BddId eb, int is_pixel, BddId entry_nh, int depth) {
  if (is_pixel && entry_nh != BDD_NONE && eb != BDD_NONE && bddImplies(&fn->bdd, entry_nh, eb))
    return 1;
  uint32_t cur = b;
  for (int up = 0; up < 64; up++) {
    int32_t p = fn->blocks[cur].idom;
    if (p < 0 || (uint32_t)p == cur) break;
    const V2Block *pb = &fn->blocks[p];
    if (pb->nsucc == 2u && pb->ninst > 0u) {
      const V2Inst *term = &fn->insts[pb->insts[pb->ninst - 1u]];
      if (term->kind == V2_OP_BRANCH && term->nargs >= 1u) {
        V2Val cv = fn->args[term->arg_off];
        if (cv < fn->nval) {
          const V2Inst *ci = &fn->insts[fn->def_inst[cv]];
          if (ci->kind == V2_OP_ANY && ci->nargs == 1u) {
            V2Val mv = fn->args[ci->arg_off];
            int32_t act_s = term->aux0 ? pb->succ[1] : pb->succ[0];
            int32_t skp_s = term->aux0 ? pb->succ[0] : pb->succ[1];
            if (act_s >= 0 && act_s != skp_s && fn->blocks[act_s].npred == 1u &&
                v2Dominates(fn, (uint32_t)act_s, b)) {
              BddId mb = v2GetBdd(fn, mv);
              if (mv == ev || (mb != BDD_NONE && eb != BDD_NONE && bddImplies(&fn->bdd, mb, eb)))
                return 1;
            }
          }
        }
      }
    }
    cur = (uint32_t)p;
  }
  // If ev is a PHI (e.g., waterfall loop `rem = phi(init, rem_next)`), ANY(ev) holds at ev->block (and
  // any block dominated by it) whenever EVERY incoming edge (pb -> ev->block) guarantees ANY(arg_k)!
  if (depth < 2 && ev < fn->nval) {
    const V2Inst *ei = &fn->insts[fn->def_inst[ev]];
    if (ei->kind == V2_OP_PHI && ei->nargs > 0u && v2Dominates(fn, ei->block, b)) {
      int all_ok = 1;
      for (uint32_t a = 0; a < ei->nargs && all_ok; a++) {
        V2Val av = fn->args[ei->arg_off + a];
        uint32_t pb = fn->phi_blks[ei->arg_off + a];
        if (pb >= fn->nblock) { all_ok = 0; break; }
        BddId ab = v2GetBdd(fn, av);
        if (!optEdgeHasAny(fn, pb, ei->block, av, ab) &&
            !optBlockHasAny(fn, pb, av, ab, is_pixel, entry_nh, depth + 1)) {
          all_ok = 0;
        }
      }
      if (all_ok) return 1;
    }
  }
  return 0;
}

static void optBddAndPsel(V2Func *fn) {
  memset(&g_od, 0, sizeof g_od);
  int exec_demand = !(shaderGpucR61OffMask() & V2_R61_EXEC_DEMAND);
  g_demand_grow = exec_demand ? 2048u : 16u;
  // Track decomposition `m = entry_nonhelper && uni_part[m]` so ANY(m) folds directly to uni_part[m]!
  // Valid on GPU_PIXEL (rasterizer launches >=1 non-helper pixel per quad) AND on 1-wave CS/MS (lane 0 always in-bounds)!
  int is_pixel = (fn->c->p->stage == GPU_PIXEL);
  unsigned cs_thr = fn->c->p->group[0] * fn->c->p->group[1] * fn->c->p->group[2];
  int any_nh_ok = is_pixel ||
                  ((fn->c->p->stage == GPU_COMPUTE || fn->c->p->stage == GPU_MESH) &&
                   cs_thr > 0u && cs_thr <= (fn->wave64 ? 64u : 32u) && fn->c->waveSplit <= 1u);
  V2Val *uni_part = NULL;
  uint8_t *has_nh = NULL;
  if (any_nh_ok && fn->nval > 0u) {
    uni_part = (V2Val *)malloc((size_t)fn->nval * sizeof *uni_part);
    has_nh = (uint8_t *)calloc(fn->nval, 1u);
    if (uni_part) {
      for (uint32_t v = 0; v < fn->nval; v++) uni_part[v] = V2_VAL_NONE;
    }
  }
  OptFwd of;
  if (!optFwdInit(&of, fn)) { free(uni_part); free(has_nh); fn->oom = 1; return; }
  V2Val const_true_v = V2_VAL_NONE;

  // Step A: Build canonical BDDs for every V2_T_BOOL instruction in RPO order,
  // and fold any boolean op whose BDD collapses to FALSE, TRUE, or an existing dominating value!
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      if (in->type == V2_T_BOOL) (void)v2GetBdd(fn, in->dst);
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of, fn, in);
      // Uniform READFIRSTLANE(uniform_val, exec) == uniform_val (eliminates useless SHUFFLE+BALLOT!)
      // In tg64 (Wave64 = 2x SIMD32), SIMD32-uniform values can differ across the two halves, so require V2_UNI_WAVE!
      if (in->kind == V2_OP_READFIRSTLANE && in->nargs >= 1u) {
        V2Val src = fn->args[in->arg_off];
        uint8_t rfl_min_u = fn->c->tg64 ? V2_UNI_WAVE : V2_UNI_SIMD32;
        if (src < fn->nval && fn->insts[fn->def_inst[src]].uni >= rfl_min_u) {
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of, in->dst, src);
          continue;
        }
      }
      if (in->type == V2_T_BOOL && in->dst != V2_VAL_NONE) {
        BddId bd = v2GetBdd(fn, in->dst);
        if (bd == BDD_TRUE && in->kind != V2_OP_CONST) {
          in->kind = V2_OP_CONST; in->nargs = 0u; in->imm64 = 1ull; in->uni = V2_UNI_CONST; in->flags |= V2_F_UNIFORM_OP;
          if (const_true_v == V2_VAL_NONE) const_true_v = in->dst;
          continue;
        }
        if (bd == BDD_FALSE && in->kind != V2_OP_CONST) {
          in->kind = V2_OP_CONST; in->nargs = 0u; in->imm64 = 0ull; in->uni = V2_UNI_CONST; in->flags |= V2_F_UNIFORM_OP;
          continue;
        }
        // Track `nonhelper && uniform_expr` decomposition so ANY(nonhelper && U) == U!
        if (any_nh_ok && uni_part && has_nh && in->dst < fn->nval) {
          uint8_t nh_min_u = fn->c->tg64 ? V2_UNI_WAVE : V2_UNI_SIMD32;
          if (in->kind == V2_OP_NONHELPER) {
            has_nh[in->dst] = 1u;
            uni_part[in->dst] = V2_VAL_NONE; // represents pure `nonhelper` (uni_part == TRUE)
          } else if (in->kind == V2_OP_BOOL_AND && in->nargs == 2u) {
            V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
            if (a < fn->nval && bv < fn->nval) {
              if (has_nh[a] == 1u && fn->insts[fn->def_inst[bv]].uni >= nh_min_u && uni_part[a] == V2_VAL_NONE) {
                has_nh[in->dst] = 1u; uni_part[in->dst] = bv;
              } else if (has_nh[bv] == 1u && fn->insts[fn->def_inst[a]].uni >= nh_min_u && uni_part[bv] == V2_VAL_NONE) {
                has_nh[in->dst] = 1u; uni_part[in->dst] = a;
              }
            }
          } else if (in->kind == V2_OP_BOOL_ANDN2 && in->nargs == 2u) {
            // (nonhelper && !(nonhelper && U)) == (nonhelper && !U) => quad_any == !U!
            // Also (nonhelper && !U) => quad_any == !U!
            V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
            if (a < fn->nval && bv < fn->nval && has_nh[a] == 1u && uni_part[a] == V2_VAL_NONE) {
              V2Val u_neg = V2_VAL_NONE;
              if (fn->insts[fn->def_inst[bv]].uni >= nh_min_u) u_neg = bv;
              else if (has_nh[bv] == 1u && uni_part[bv] != V2_VAL_NONE) u_neg = uni_part[bv];
              if (u_neg != V2_VAL_NONE) {
                // Mark as negated uniform part using high bit in has_nh (2 = negated uni_part)
                has_nh[in->dst] = 2u;
                uni_part[in->dst] = u_neg;
              }
            }
          }
        }
        // If BOOL_AND/OR/XOR simplifies algebraically back to one of its operands or an earlier EXEC value!
        if (bd != BDD_NONE && in->kind >= V2_OP_BOOL_AND && in->kind <= V2_OP_BOOL_XNOR && in->nargs == 2u) {
          V2Val a = fn->args[in->arg_off], bval = fn->args[in->arg_off + 1u];
          if (bd == fn->val_bdd[a]) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, a);
            continue;
          }
          if (bd == fn->val_bdd[bval]) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, bval);
            continue;
          }
        }
        // ANY(uniform_bool) == uniform_bool; ANY(TRUE) == TRUE; ANY(FALSE) == FALSE!
        // Pixel / 1-wave CS/MS: ANY(nonhelper) == TRUE; ANY(nonhelper && U) == U; ANY(nonhelper && !U) == !U!
        if (in->kind == V2_OP_ANY && in->nargs == 1u && in->aux0 != 2u) {
          V2Val m = fn->args[in->arg_off];
          BddId mb = v2GetBdd(fn, m);
          if (mb == BDD_TRUE) {
            in->kind = V2_OP_CONST; in->nargs = 0u; in->imm64 = 1ull; in->uni = V2_UNI_CONST;
            fn->val_bdd[in->dst] = BDD_TRUE;
            continue;
          }
          if (mb == BDD_FALSE) {
            in->kind = V2_OP_CONST; in->nargs = 0u; in->imm64 = 0ull; in->uni = V2_UNI_CONST;
            fn->val_bdd[in->dst] = BDD_FALSE;
            continue;
          }
          uint8_t any_min_uni = fn->c->tg64 ? V2_UNI_WAVE : V2_UNI_SIMD32;
          if (fn->insts[fn->def_inst[m]].uni >= any_min_uni) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, m);
            continue;
          }
          if (any_nh_ok && uni_part && has_nh && m < fn->nval && has_nh[m] != 0u) {
            if (has_nh[m] == 1u && uni_part[m] == V2_VAL_NONE) {
              in->kind = V2_OP_CONST; in->nargs = 0u; in->imm64 = 1ull; in->uni = V2_UNI_CONST; in->flags |= V2_F_UNIFORM_OP;
              fn->val_bdd[in->dst] = BDD_TRUE;
              continue;
            } else if (has_nh[m] == 1u && uni_part[m] != V2_VAL_NONE) {
              in->flags |= V2_F_DEAD;
              optFwdReplace(&of, in->dst, uni_part[m]);
              continue;
            } else if (has_nh[m] == 2u && uni_part[m] != V2_VAL_NONE) {
              in->kind = V2_OP_BOOL_NOT;
              fn->args[in->arg_off] = uni_part[m];
              in->uni = fn->insts[fn->def_inst[uni_part[m]]].uni;
              in->flags |= V2_F_UNIFORM_OP;
              fn->val_bdd[in->dst] = bddNot(&fn->bdd, v2GetBdd(fn, uni_part[m]));
              continue;
            }
          }
        }
      }
    }
  }
  optFwdFlushAndFree(&of, fn);
  free(uni_part);
  free(has_nh);

  // Step A2: Compute sound BDD lower/upper bounds (lb[v] <= v <= ub[v]) for every V2_T_BOOL value,
  // especially boolean EXEC PHIs across if/else merges and loops!
  // Without ub[phi], a merge PHI like `exec = phi(v552_, v959_)` gets an opaque BDD var and forgets
  // that every incoming arm implies outer masks `v110_` and `v14_`, breaking upstream PSEL elimination!
  BddId *val_lb = (BddId *)malloc((size_t)(fn->nval ? fn->nval : 1u) * sizeof *val_lb);
  BddId *val_ub = (BddId *)malloc((size_t)(fn->nval ? fn->nval : 1u) * sizeof *val_ub);
  if (!val_lb || !val_ub) { free(val_lb); free(val_ub); fn->oom = 1; return; }
  for (uint32_t v = 0; v < fn->nval; v++) { val_lb[v] = BDD_FALSE; val_ub[v] = BDD_TRUE; }

  // Initialize non-PHI boolean values and PHIs (ub starts FALSE for least fixpoint; lb starts FALSE for safety)
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
      val_lb[in->dst] = BDD_FALSE;
      val_ub[in->dst] = BDD_FALSE;
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
      BddId bd = v2GetBdd(fn, in->dst);
      if (bd != BDD_NONE) { val_lb[in->dst] = bd; val_ub[in->dst] = bd; }
    }
  }
  int bnd_max = (int)fn->nrpo + 16;
  if (bnd_max < 64) bnd_max = 64;
  int bnd_conv = 0;
  for (int iter = 0; iter < bnd_max; iter++) {
    int ch = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        const V2Inst *in = &fn->insts[bk->phis[k]];
        if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
        BddId u = val_ub[in->dst];
        int all_earlier = !bk->header;
        BddId l = BDD_TRUE;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val av = fn->args[in->arg_off + a];
          if (av >= fn->nval) { u = BDD_TRUE; l = BDD_FALSE; continue; }
          u = optDemandOr(&fn->bdd, u, val_ub[av]);
          if (all_earlier) {
            uint32_t db = fn->insts[fn->def_inst[av]].block;
            if (fn->blocks[db].rpo >= bk->rpo) all_earlier = 0;
            else {
              BddId nl = (l == BDD_TRUE) ? val_lb[av] : bddAnd(&fn->bdd, l, val_lb[av]);
              l = (nl == BDD_NONE) ? BDD_FALSE : nl;
            }
          }
        }
        if (!all_earlier) l = BDD_FALSE;
        if (u != val_ub[in->dst]) { val_ub[in->dst] = u; ch = 1; }
        if (l != val_lb[in->dst]) { val_lb[in->dst] = l; ch = 1; }
      }
      for (uint32_t k = 0; k < bk->ninst; k++) {
        const V2Inst *in = &fn->insts[bk->insts[k]];
        if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
        BddId nl = val_lb[in->dst], nu = val_ub[in->dst];
        if (in->kind == V2_OP_BOOL_NOT && in->nargs == 1u) {
          V2Val a = fn->args[in->arg_off];
          if (a < fn->nval) {
            nl = bddNot(&fn->bdd, val_ub[a]);
            nu = bddNot(&fn->bdd, val_lb[a]);
          }
        } else if (in->kind == V2_OP_BOOL_AND && in->nargs == 2u) {
          V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          if (a < fn->nval && bv < fn->nval) {
            nl = bddAnd(&fn->bdd, val_lb[a], val_lb[bv]);
            nu = bddAnd(&fn->bdd, val_ub[a], val_ub[bv]);
          }
        } else if (in->kind == V2_OP_BOOL_ANDN2 && in->nargs == 2u) {
          V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          if (a < fn->nval && bv < fn->nval) {
            nl = bddAndNot(&fn->bdd, val_lb[a], val_ub[bv]);
            nu = bddAndNot(&fn->bdd, val_ub[a], val_lb[bv]);
          }
        } else if (in->kind == V2_OP_BOOL_OR && in->nargs == 2u) {
          V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          if (a < fn->nval && bv < fn->nval) {
            nl = bddOr(&fn->bdd, val_lb[a], val_lb[bv]);
            nu = optDemandOr(&fn->bdd, val_ub[a], val_ub[bv]);
          }
        } else if (in->kind == V2_OP_BOOL_ORN2 && in->nargs == 2u) {
          V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          if (a < fn->nval && bv < fn->nval) {
            BddId nub = bddNot(&fn->bdd, val_ub[bv]);
            BddId nlb = bddNot(&fn->bdd, val_lb[bv]);
            nl = (nub != BDD_NONE) ? bddOr(&fn->bdd, val_lb[a], nub) : BDD_FALSE;
            nu = (nlb != BDD_NONE) ? optDemandOr(&fn->bdd, val_ub[a], nlb) : BDD_TRUE;
          }
        } else if ((in->kind == V2_OP_PSEL || in->kind == V2_OP_SELECT) && in->nargs == 3u) {
          V2Val pv = fn->args[in->arg_off], nv = fn->args[in->arg_off + 1u], ov = fn->args[in->arg_off + 2u];
          if (pv < fn->nval && nv < fn->nval && ov < fn->nval) {
            BddId lt = bddAnd(&fn->bdd, val_lb[pv], val_lb[nv]);
            BddId lf = bddAndNot(&fn->bdd, val_lb[ov], val_ub[pv]);
            nl = (lt != BDD_NONE && lf != BDD_NONE) ? bddOr(&fn->bdd, lt, lf) : BDD_FALSE;
            BddId ut = bddAnd(&fn->bdd, val_ub[pv], val_ub[nv]);
            BddId uf = bddAndNot(&fn->bdd, val_ub[ov], val_lb[pv]);
            nu = (ut != BDD_NONE && uf != BDD_NONE) ? optDemandOr(&fn->bdd, ut, uf) : BDD_TRUE;
          }
        } else if (in->kind == V2_OP_WQM && in->nargs == 1u) {
          // If input is always FALSE, quad_any(FALSE) == FALSE; otherwise keep exact BDD var
          V2Val a = fn->args[in->arg_off];
          if (a < fn->nval && val_ub[a] == BDD_FALSE) { nl = BDD_FALSE; nu = BDD_FALSE; }
        } else {
          continue;
        }
        if (nl == BDD_NONE) nl = BDD_FALSE;
        if (nu == BDD_NONE) nu = BDD_TRUE;
        // Also intersect/union with exact val_bdd[dst] when valid (keeps exactness for non-PHI expressions!)
        BddId ex = fn->val_bdd[in->dst];
        if (ex != BDD_NONE) {
          BddId cl = bddOr(&fn->bdd, nl, ex);
          // Only tighten with `ex` if `ex` is exact (non-PHI) — here `in` is non-PHI, so `nl <= ex <= nu` if inputs exact;
          // when inputs are PHIs, `ex` has the opaque PHI var while `nu` has the concrete outer mask bound!
          // Keep `nu` (concrete upper bound) and `nl` (concrete lower bound)!
          (void)cl;
        }
        if (nl != val_lb[in->dst]) { val_lb[in->dst] = nl; ch = 1; }
        if (nu != val_ub[in->dst]) { val_ub[in->dst] = nu; ch = 1; }
      }
    }
    if (!ch) { bnd_conv = 1; break; }
  }
  if (!bnd_conv) {
    for (uint32_t v = 0; v < fn->nval; v++) { val_lb[v] = BDD_FALSE; val_ub[v] = BDD_TRUE; }
  }
  // Step A3: Refine exact fn->val_bdd[v] for every boolean PHI using the identity:
  //   lb[phi] <= phi <= ub[phi]  ==>  phi == lb[phi] | (x_phi & ub[phi])
  // This preserves exact self-implication (phi => phi) while exposing all outer mask implications (phi => v110_ => v14_)!
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
      BddId xp = fn->val_bdd[in->dst];
      BddId l = val_lb[in->dst], u = val_ub[in->dst];
      if (l == u && l != BDD_NONE) {
        fn->val_bdd[in->dst] = l;
      } else if (xp != BDD_NONE && u != BDD_TRUE) {
        BddId xu = bddAnd(&fn->bdd, xp, u);
        BddId rep = (xu != BDD_NONE) ? bddOr(&fn->bdd, l, xu) : BDD_NONE;
        if (rep != BDD_NONE) fn->val_bdd[in->dst] = rep;
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if ((in->flags & V2_F_DEAD) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
      BddId r = BDD_NONE;
      if (in->kind == V2_OP_BOOL_NOT && in->nargs == 1u) {
        r = bddNot(&fn->bdd, fn->val_bdd[fn->args[in->arg_off]]);
      } else if (in->kind >= V2_OP_BOOL_AND && in->kind <= V2_OP_BOOL_XNOR && in->nargs == 2u) {
        BddId a = fn->val_bdd[fn->args[in->arg_off]];
        BddId bv = fn->val_bdd[fn->args[in->arg_off + 1u]];
        switch (in->kind) {
          case V2_OP_BOOL_AND:   r = bddAnd(&fn->bdd, a, bv); break;
          case V2_OP_BOOL_OR:    r = bddOr(&fn->bdd, a, bv); break;
          case V2_OP_BOOL_XOR:   r = bddXor(&fn->bdd, a, bv); break;
          case V2_OP_BOOL_ANDN2: r = bddAndNot(&fn->bdd, a, bv); break;
          case V2_OP_BOOL_ORN2:  r = bddOr(&fn->bdd, a, bddNot(&fn->bdd, bv)); break;
          case V2_OP_BOOL_NAND:  r = bddNot(&fn->bdd, bddAnd(&fn->bdd, a, bv)); break;
          case V2_OP_BOOL_NOR:   r = bddNot(&fn->bdd, bddOr(&fn->bdd, a, bv)); break;
          case V2_OP_BOOL_XNOR:  r = bddNot(&fn->bdd, bddXor(&fn->bdd, a, bv)); break;
          default: break;
        }
      }
      if (r != BDD_NONE) fn->val_bdd[in->dst] = r;
    }
  }
  free(val_lb);
  free(val_ub);

  // Step A4: Algebraic PSEL chain bypass BEFORE backward demand!
  // Rewriting PSEL(p2, nv, PSEL(p1, _, ov)) -> PSEL(p2, nv, ov) (when p1 => p2) breaks false
  // !p2 demand cascades along VGPR overwrite chains inside predicated blocks!
  {
    OptFwd of_bp;
    if (optFwdInit(&of_bp, fn)) {
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->nphi; k++) {
          V2Inst *in = &fn->insts[bk->phis[k]];
          if (!(in->flags & V2_F_DEAD)) optFwdRewriteInst(&of_bp, fn, in);
        }
        for (uint32_t k = 0; k < bk->ninst; k++) {
          V2Inst *in = &fn->insts[bk->insts[k]];
          if (in->flags & V2_F_DEAD) continue;
          optFwdRewriteInst(&of_bp, fn, in);
          if (in->kind != V2_OP_PSEL || in->nargs != 3u) continue;
          V2Val pv = fn->args[in->arg_off];
          V2Val nv = fn->args[in->arg_off + 1u];
          V2Val ov = fn->args[in->arg_off + 2u];
          BddId pb = v2GetBdd(fn, pv);
          if (pb != BDD_NONE) {
            V2Val nnv = optBypassPselNew(fn, nv, pb, 0);
            V2Val nov = optBypassPselOld(fn, ov, pb, b, 0);
            fn->args[in->arg_off + 1u] = nnv;
            fn->args[in->arg_off + 2u] = nov;
            nv = nnv; ov = nov;
          }
          if (nv == ov || pb == BDD_TRUE) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of_bp, in->dst, nv);
            fn->stat_psel_elim++;
          } else if (pb == BDD_FALSE) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of_bp, in->dst, ov);
            fn->stat_psel_elim++;
          }
        }
      }
      optFwdFlushAndFree(&of_bp, fn);
    }
  }

  // Map every BDD variable to its defining block's RPO so loop backedges existentially abstract loop-variant vars!
  uint32_t *var_rpo = (uint32_t *)calloc(fn->bdd.nvars ? fn->bdd.nvars : 1u, sizeof *var_rpo);
  if (var_rpo) {
    for (uint32_t v = 0; v < fn->bdd.nvars; v++) {
      V2Val sv = fn->bdd.vars[v].val;
      if (sv < fn->nval) {
        uint32_t db = fn->insts[fn->def_inst[sv]].block;
        var_rpo[v] = (db < fn->nblock && fn->blocks[db].rpo >= 0) ? (uint32_t)fn->blocks[db].rpo : 0u;
      }
    }
  }

  // Helper: detect dominating ANY(m) guards per block so V2_OP_READFIRSTLANE(v, ev) can safely demand val_bdd[ev]
  // instead of BDD_TRUE whenever ANY(ev) is guaranteed true at block b!
  BddId entry_nh_pre = BDD_NONE;
  if (is_pixel) {
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_NONHELPER && in->dst < fn->nval) {
        entry_nh_pre = v2GetBdd(fn, in->dst);
        break;
      }
    }
  }

  // Step B: Exact backward demanded-lane BDD dataflow for sound V2_OP_PSEL elimination!
  // demand[v] = BDD union of lane masks on which value v's lane contents are actually observed.
  // For PSEL(p, newv, oldv):
  //   - if demand[dst] implies p (i.e. demand[dst] & ~p == FALSE), oldv is NEVER observed -> replace with newv!
  //   - if demand[dst] & p == FALSE, newv is NEVER observed -> replace with oldv!
  const uint32_t ndemand = fn->nval;   // Step B2 may append constants: demand[] covers the values before it
  BddId *demand = (BddId *)malloc((size_t)(fn->nval ? fn->nval : 1u) * sizeof *demand);
  if (!demand) { free(var_rpo); fn->oom = 1; return; }
  for (uint32_t v = 0; v < fn->nval; v++) demand[v] = BDD_FALSE;

  int dem_max = (int)fn->nrpo + 16;
  if (dem_max < 64) dem_max = 64;
  int dem_conv = 0;
  for (int iter = 0; iter < dem_max; iter++) {
    int changed = 0;
    for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (int k = (int)bk->ninst - 1; k >= 0; k--) {
        const V2Inst *in = &fn->insts[bk->insts[k]];
        if (in->flags & V2_F_DEAD) continue;
        BddId d_out = (in->dst < fn->nval) ? demand[in->dst] : BDD_TRUE;
        if (in->kind == V2_OP_PSEL && in->nargs == 3u) {
          V2Val pv = fn->args[in->arg_off], nv = fn->args[in->arg_off + 1u], ov = fn->args[in->arg_off + 2u];
          BddId pb = v2GetBdd(fn, pv);
          BddId d_new = (pb != BDD_NONE && d_out != BDD_NONE) ? bddAnd(&fn->bdd, d_out, pb) : BDD_TRUE;
          BddId d_old = (pb != BDD_NONE && d_out != BDD_NONE) ? bddAndNot(&fn->bdd, d_out, pb) : BDD_TRUE;
          if (d_new == BDD_NONE || d_old == BDD_NONE || pb == BDD_NONE) g_od.none_psel++;
          BddId n_p = optDemandOr(&fn->bdd, demand[pv], d_out);
          BddId n_n = optDemandOr(&fn->bdd, demand[nv], d_new);
          BddId n_o = optDemandOr(&fn->bdd, demand[ov], d_old);
          if (n_p != demand[pv]) { demand[pv] = n_p; changed = 1; }
          if (n_n != demand[nv]) { demand[nv] = n_n; changed = 1; }
          if (n_o != demand[ov]) { demand[ov] = n_o; changed = 1; }
          continue;
        }
        if (in->kind == V2_OP_SELECT && in->nargs == 3u) {
          V2Val cv = fn->args[in->arg_off], tv = fn->args[in->arg_off + 1u], fv = fn->args[in->arg_off + 2u];
          BddId cb = v2GetBdd(fn, cv);
          BddId d_t = (cb != BDD_NONE && d_out != BDD_NONE) ? bddAnd(&fn->bdd, d_out, cb) : BDD_TRUE;
          BddId d_f = (cb != BDD_NONE && d_out != BDD_NONE) ? bddAndNot(&fn->bdd, d_out, cb) : BDD_TRUE;
          BddId n_c = optDemandOr(&fn->bdd, demand[cv], d_out);
          BddId n_t = optDemandOr(&fn->bdd, demand[tv], d_t);
          BddId n_f = optDemandOr(&fn->bdd, demand[fv], d_f);
          if (n_c != demand[cv]) { demand[cv] = n_c; changed = 1; }
          if (n_t != demand[tv]) { demand[tv] = n_t; changed = 1; }
          if (n_f != demand[fv]) { demand[fv] = n_f; changed = 1; }
          continue;
        }
        if ((in->kind == V2_OP_BOOL_AND || in->kind == V2_OP_BOOL_ANDN2 || in->kind == V2_OP_BOOL_OR) && in->nargs == 2u) {
          V2Val av = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          BddId ab = v2GetBdd(fn, av);
          BddId d_b = (ab != BDD_NONE && d_out != BDD_NONE)
                    ? ((in->kind == V2_OP_BOOL_OR) ? bddAndNot(&fn->bdd, d_out, ab) : bddAnd(&fn->bdd, d_out, ab))
                    : BDD_TRUE;
          BddId n_a = optDemandOr(&fn->bdd, demand[av], d_out);
          BddId n_b = optDemandOr(&fn->bdd, demand[bv], d_b);
          if (n_a != demand[av]) { demand[av] = n_a; changed = 1; }
          if (n_b != demand[bv]) { demand[bv] = n_b; changed = 1; }
          continue;
        }
        // Exact demand for V2_OP_READFIRSTLANE(v, ev): if ANY(ev) is guaranteed true at block b
        // (by a dominating `if (ANY(m))` branch with m <= ev, or pixel nonhelper <= ev),
        // ctz(BALLOT(ev)) strictly picks an active lane of ev -> only demands eb on v!
        if (in->kind == V2_OP_READFIRSTLANE && in->nargs == 2u) {
          V2Val vv = fn->args[in->arg_off], ev = fn->args[in->arg_off + 1u];
          BddId eb = v2GetBdd(fn, ev);
          int any_guaranteed = optBlockHasAny(fn, b, ev, eb, is_pixel, entry_nh_pre, 0);
          BddId nd_e = optDemandOr(&fn->bdd, demand[ev], BDD_TRUE);
          if (nd_e != demand[ev]) { demand[ev] = nd_e; changed = 1; }
          BddId nd_v = optDemandOr(&fn->bdd, demand[vv], (any_guaranteed && eb != BDD_NONE) ? eb : BDD_TRUE);
          if (nd_v != demand[vv]) { demand[vv] = nd_v; changed = 1; }
          continue;
        }
        // Exact demand for cross-lane ops that explicitly mask out !exec lanes!
        if (in->kind == V2_OP_LDS_OP && (in->aux1 == 1u || in->aux1 == 2u)) {
          V2Val ev = fn->args[in->arg_off + in->nargs - 1u];
          V2Val vv = fn->args[in->arg_off + (in->aux1 == 2u ? 1u : 0u)];
          BddId eb = v2GetBdd(fn, ev);
          BddId nd_e = optDemandOr(&fn->bdd, demand[ev], BDD_TRUE);
          if (nd_e != demand[ev]) { demand[ev] = nd_e; changed = 1; }
          BddId nd_v = optDemandOr(&fn->bdd, demand[vv], eb != BDD_NONE ? eb : BDD_TRUE);
          if (nd_v != demand[vv]) { demand[vv] = nd_v; changed = 1; }
          if (in->aux1 == 2u) {
            V2Val av = fn->args[in->arg_off];
            BddId nd_a = optDemandOr(&fn->bdd, demand[av], BDD_TRUE);
            if (nd_a != demand[av]) { demand[av] = nd_a; changed = 1; }
          }
          continue;
        }
        if (in->kind == V2_OP_DPP && in->nargs == 2u && !(in->aux1 & 2u)) {
          V2Val vv = fn->args[in->arg_off], ev = fn->args[in->arg_off + 1u];
          BddId eb = v2GetBdd(fn, ev);
          BddId nd_e = optDemandOr(&fn->bdd, demand[ev], BDD_TRUE);
          if (nd_e != demand[ev]) { demand[ev] = nd_e; changed = 1; }
          BddId nd_v = optDemandOr(&fn->bdd, demand[vv], eb != BDD_NONE ? eb : BDD_TRUE);
          if (nd_v != demand[vv]) { demand[vv] = nd_v; changed = 1; }
          continue;
        }
        if (in->kind == V2_OP_PERMLANE && in->nargs == 5u && !(in->aux0 & 2u)) {
          V2Val vv = fn->args[in->arg_off], s1 = fn->args[in->arg_off + 1u], s2 = fn->args[in->arg_off + 2u];
          V2Val ev = fn->args[in->arg_off + 3u], ov = fn->args[in->arg_off + 4u];
          BddId eb = v2GetBdd(fn, ev);
          BddId nd_v = optDemandOr(&fn->bdd, demand[vv], eb != BDD_NONE ? eb : BDD_TRUE);
          if (nd_v != demand[vv]) { demand[vv] = nd_v; changed = 1; }
          BddId nd_s1 = optDemandOr(&fn->bdd, demand[s1], BDD_TRUE);
          if (nd_s1 != demand[s1]) { demand[s1] = nd_s1; changed = 1; }
          BddId nd_s2 = optDemandOr(&fn->bdd, demand[s2], BDD_TRUE);
          if (nd_s2 != demand[s2]) { demand[s2] = nd_s2; changed = 1; }
          BddId nd_e = optDemandOr(&fn->bdd, demand[ev], BDD_TRUE);
          if (nd_e != demand[ev]) { demand[ev] = nd_e; changed = 1; }
          BddId nd_o = optDemandOr(&fn->bdd, demand[ov], d_out);
          if (nd_o != demand[ov]) { demand[ov] = nd_o; changed = 1; }
          continue;
        }
        // Determine demanded mask for operands of this instruction
        BddId arg_d = d_out;
        if (in->kind == V2_OP_BRANCH || in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT ||
            in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE || in->kind == V2_OP_WRITELANE ||
            in->kind == V2_OP_PERMLANE || in->kind == V2_OP_DPP || in->kind == V2_OP_DPP_VALID ||
            in->kind == V2_OP_PIXEL_REDUCE || in->kind == V2_OP_MBCNT ||
            in->kind == V2_OP_WQM ||
            (in->kind == V2_OP_SMEM_LOAD && !(in->flags & V2_F_HAS_EXEC)) ||
            in->kind == V2_OP_LOAD_WB || in->kind == V2_OP_WB_LOAD ||
            in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_CB_LOAD ||
            in->kind == V2_OP_LOAD_BD ||
            in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP) {
          arg_d = BDD_TRUE;
        } else if (in->flags & V2_F_HAS_EXEC) {
          V2Val ev = fn->args[in->arg_off + in->nargs - 1u];
          BddId eb = v2GetBdd(fn, ev);
          // Implicit-LOD image_sample (pixel or compute quad) & image_get_lod need all 4 quad lanes for derivatives
          int need_helpers = 0;
          if (in->kind == V2_OP_IMG_OP) {
            const char *inm = fn->c->op[in->aux0].i.row->name;
            if (!strcmp(inm, "image_get_lod") ||
                (!strncmp(inm, "image_sample", 12) && !strstr(inm, "_lz") && !strstr(inm, "_l") && !strstr(inm, "_d")))
              need_helpers = 1;
          }
          arg_d = need_helpers ? BDD_TRUE : (eb != BDD_NONE ? eb : BDD_TRUE);
          // R86-61 soundness: a side-effecting op with a result (returning atomics: buffer / global / image / LDS rtn)
          // consumes its operands on every exec lane whether or not its result is observed, so its operand demand is
          // exec, never exec & demand(result). Before R86-61 an unused (or narrowly used) atomic return let a PSEL
          // feeding the atomic's data/address collapse to one arm on lanes the atomic still executes.
          if (in->dst < fn->nval && d_out != BDD_NONE && arg_d != BDD_TRUE) {
            if (!(in->flags & V2_F_SIDE_FX)) arg_d = bddAnd(&fn->bdd, arg_d, d_out);
            else if (d_out != BDD_TRUE && !bddImplies(&fn->bdd, arg_d, d_out)) g_od.sidefx_fix++;
          }
        }
        if (arg_d == BDD_FALSE) continue;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val av = fn->args[in->arg_off + a];
          if (av >= fn->nval) continue;
          BddId nd = optDemandOr(&fn->bdd, demand[av], arg_d);
          if (nd != demand[av]) { demand[av] = nd; changed = 1; }
        }
      }
      for (uint32_t k = 0; k < bk->nphi; k++) {
        const V2Inst *in = &fn->insts[bk->phis[k]];
        if (in->flags & V2_F_DEAD) continue;
        BddId d_out = (in->dst < fn->nval) ? demand[in->dst] : BDD_TRUE;
        if (d_out == BDD_FALSE) continue;
        BddId d_back = d_out;
        int has_back_edge = bk->header ? 1 : 0;
        if (!has_back_edge) {
          for (uint32_t a = 0; a < in->nargs; a++) {
            uint32_t pb = fn->phi_blks[in->arg_off + a];
            if (pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo) { has_back_edge = 1; break; }
          }
        }
        if (has_back_edge && var_rpo && bk->rpo >= 0) {
          d_back = bddExistsGe(&fn->bdd, d_out, var_rpo, (uint32_t)bk->rpo);
        }
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val av = fn->args[in->arg_off + a];
          if (av >= fn->nval) continue;
          uint32_t pb = fn->phi_blks[in->arg_off + a];
          BddId d_edge = (has_back_edge && (pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo)) ? d_back : d_out;
          // R86-47b: predecessor-edge demand. The arm is only observed on lanes that can arrive along this edge.
          if (!is_pixel && d_edge != BDD_FALSE) {
            BddId ec = optEdgeLaneCond(fn, pb, b);
            if (ec != BDD_TRUE) {
              BddId de = bddAnd(&fn->bdd, d_edge, ec);
              if (de != BDD_NONE) d_edge = de;
            }
          }
          BddId nd = optDemandOr(&fn->bdd, demand[av], d_edge);
          if (nd != demand[av]) { demand[av] = nd; changed = 1; }
        }
      }
    }
    g_od.dem_iters = (uint32_t)iter + 1u;
    if (!changed) { dem_conv = 1; break; }
  }
  g_od.dem_conv = (uint32_t)dem_conv; g_od.dem_max = (uint32_t)dem_max; g_od.bnd_conv = (uint32_t)bnd_conv;
  if (!dem_conv) {
    for (uint32_t v = 0; v < fn->nval; v++) demand[v] = BDD_TRUE;
  }

  OptFwd of2;
  if (optFwdInit(&of2, fn)) {
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t b = fn->rpo[ri];
      V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->ninst; k++) {
        V2Inst *in = &fn->insts[bk->insts[k]];
        if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_PSEL) continue;
        g_od.psel_pre_b++;
        optFwdRewriteInst(&of2, fn, in);
        V2Val pv = fn->args[in->arg_off];
        V2Val nv = fn->args[in->arg_off + 1u];
        V2Val ov = fn->args[in->arg_off + 2u];
        BddId pb = v2GetBdd(fn, pv);
        BddId dm = demand[in->dst];
        if (nv == ov || pb == BDD_TRUE || (dm != BDD_NONE && pb != BDD_NONE && bddImplies(&fn->bdd, dm, pb))) {
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of2, in->dst, nv);
          fn->stat_psel_elim++;
          g_od.psel_elim_b++;
          continue;
        }
        if (pb == BDD_FALSE || (dm != BDD_NONE && pb != BDD_NONE && bddDisjoint(&fn->bdd, dm, pb))) {
          in->flags |= V2_F_DEAD;
          optFwdReplace(&of2, in->dst, ov);
          fn->stat_psel_elim++;
          g_od.psel_elim_b++;
          continue;
        }
        if (dm == BDD_TRUE) g_od.surv_true++; else g_od.surv_part++;
      }
    }
    optFwdFlushAndFree(&of2, fn);
  }
  // Step B2 (R86-47b): PHI arms no lane can observe. An arm whose edge demand is empty (e.g. the old value on the
  // s_cbranch_execz skip edge around a predicated body whose result is only read under the body's mask) is replaced
  // by the constant 0, so the old value no longer has to stay live across the body just to reach this edge. If every
  // other arm then carries one value that dominates the join, the PHI is that value. 32/64-bit scalar PHIs only.
  if (!is_pixel && dem_conv && fn->nrpo > 0u) {
    uint32_t nval0 = fn->nval;
    V2Val zero32 = V2_VAL_NONE, zero64 = V2_VAL_NONE;
    OptFwd of3;
    if (optFwdInit(&of3, fn)) {
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->nphi; k++) {
          V2Inst *in = &fn->insts[bk->phis[k]];
          if ((in->flags & V2_F_DEAD) || in->dst >= nval0 || in->nargs < 2u) continue;
          int t64 = in->type == V2_T_U64;
          if (!t64 && in->type != V2_T_U32 && in->type != V2_T_I32 && in->type != V2_T_F32) continue;
          BddId d_out = demand[in->dst];
          if (d_out == BDD_FALSE || d_out == BDD_TRUE) continue;
          int has_back_edge = bk->header ? 1 : 0;
          for (uint32_t a = 0; a < in->nargs && !has_back_edge; a++) {
            uint32_t pb = fn->phi_blks[in->arg_off + a];
            if (pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo) has_back_edge = 1;
          }
          BddId d_back = (has_back_edge && var_rpo && bk->rpo >= 0)
                         ? bddExistsGe(&fn->bdd, d_out, var_rpo, (uint32_t)bk->rpo) : d_out;
          V2Val keep = V2_VAL_NONE;
          int nkeep = 0, ndrop = 0;
          for (uint32_t a = 0; a < in->nargs; a++) {
            V2Val av = fn->args[in->arg_off + a];
            uint32_t pb = fn->phi_blks[in->arg_off + a];
            if (av >= fn->nval) { nkeep = 2; continue; }
            BddId d_edge = (has_back_edge && (pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo)) ? d_back : d_out;
            BddId ec = optEdgeLaneCond(fn, pb, b);
            BddId de = (ec != BDD_TRUE && d_edge != BDD_NONE) ? bddAnd(&fn->bdd, d_edge, ec) : d_edge;
            if (de == BDD_FALSE) {
              if (fn->insts[fn->def_inst[av]].kind == V2_OP_CONST) continue;
              V2Val *z = t64 ? &zero64 : &zero32;
              if (*z == V2_VAL_NONE) {
                *z = t64 ? v2ConstU64(fn, fn->rpo[0], 0ull) : v2ConstU32(fn, fn->rpo[0], 0u);
                in = &fn->insts[bk->phis[k]];   // insts may have been reallocated
                if (*z == V2_VAL_NONE) goto b2_done;
              }
              fn->args[in->arg_off + a] = *z;
              fn->stat_phi_arm_elim++;
              ndrop++;
              continue;
            }
            if (keep == V2_VAL_NONE) { keep = av; nkeep = 1; }
            else if (keep != av) nkeep = 2;
          }
          if (ndrop && nkeep == 1 && keep < fn->nval && keep != in->dst &&
              v2Dominates(fn, fn->insts[fn->def_inst[keep]].block, b)) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of3, in->dst, keep);
          }
        }
      }
b2_done:
      optFwdFlushAndFree(&of3, fn);   // rewrites every use of a PHI replaced above
    }
  }
  free(var_rpo);
  // Step C: Eliminate provably no-op V2_OP_KILL (e.g., `exp mrt0 done vm` when no non-helper pixel was killed!)
  // Preserves hardware Early-Z on non-alpha-test fragment shaders.
  BddId entry_nh = BDD_NONE;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_NONHELPER && in->dst < fn->nval) {
      entry_nh = v2GetBdd(fn, in->dst);
      break;
    }
  }
  if (fn->c->p->stage == GPU_PIXEL) {
    BddId base_m = (entry_nh != BDD_NONE) ? entry_nh : BDD_TRUE;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_KILL || in->nargs < 1u) continue;
      BddId eb = v2GetBdd(fn, fn->args[in->arg_off]);
      if (eb == BDD_TRUE || (eb != BDD_NONE && bddImplies(&fn->bdd, base_m, eb))) {
        in->flags |= V2_F_DEAD;
      }
    }
  }
  free(fn->val_demand);
  fn->val_demand = demand;
  fn->nval_demand = ndemand;
  if (optDiagOn())
    fprintf(stderr, "[OPT61 w=%u stage=%d] bdd=%u/%u bnd_conv=%u dem=%u/%u conv=%u widen=%u->T%u none_psel=%u psel_pre=%u elim=%u surv(T=%u part=%u) sidefx_fix=%u\n",
            fn->c->p->words, (int)fn->c->p->stage, fn->bdd.nnodes, fn->bdd.nvars, g_od.bnd_conv, g_od.dem_iters, g_od.dem_max,
            g_od.dem_conv, g_od.widen, g_od.widen_true, g_od.none_psel, g_od.psel_pre_b, g_od.psel_elim_b, g_od.surv_true, g_od.surv_part, g_od.sidefx_fix);
}

// Canonicalize all live V2_OP_CONST instructions to a single entry-block-0 definition per (type, imm64).
// Ensures hash-based CSE (SMEM_LOAD, SALU, CB_LOAD, LOAD_CB, RESOLVE_VIEW) matches identical constant operands!
static void optCanonConsts(V2Func *fn) {
  if (!fn || fn->oom || fn->nblock == 0u || fn->nval == 0u) return;
  typedef struct { uint64_t imm64; uint8_t type; V2Val dst; uint32_t next; } ConstEnt;
  enum { CC_BUCKETS = 2048u, CC_MASK = CC_BUCKETS - 1u };
  uint32_t *head = (uint32_t *)malloc(CC_BUCKETS * sizeof *head);
  uint32_t orig_ninst = fn->ninst;
  uint32_t orig_nval = fn->nval;
  V2Val *rep = (V2Val *)malloc((size_t)orig_nval * sizeof *rep);
  ConstEnt *ce = NULL;
  uint32_t nce = 0u, cap_ce = 0u;
  int dirty = 0;
  if (!head || !rep) { free(head); free(rep); return; }
  memset(head, 0xff, CC_BUCKETS * sizeof *head);
  for (uint32_t i = 0; i < orig_nval; i++) rep[i] = V2_VAL_NONE;

  for (uint32_t ri = 0; ri < fn->nrpo && !fn->oom; ri++) {
    uint32_t b = fn->rpo[ri];
    for (uint32_t k = 0; k < fn->blocks[b].ninst && !fn->oom; k++) {
      uint32_t id = fn->blocks[b].insts[k];
      if (id >= orig_ninst) continue;
      V2Inst *in = &fn->insts[id];
      if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_CONST) continue;
      uint64_t imm = in->imm64;
      uint8_t ty = in->type;
      V2Val old_dst = in->dst;
      uint32_t h = ((uint32_t)imm ^ (uint32_t)(imm >> 32) ^ ((uint32_t)ty * 2654435761u)) & CC_MASK;
      V2Val canon = V2_VAL_NONE;
      for (uint32_t ci = head[h]; ci != UINT32_MAX; ci = ce[ci].next) {
        if (ce[ci].type == ty && ce[ci].imm64 == imm) { canon = ce[ci].dst; break; }
      }
      if (canon == V2_VAL_NONE) {
        uint32_t nid = v2EmitInst(fn, 0u, UINT32_MAX, V2_OP_CONST, ty, V2_F_UNIFORM_OP, 0u, NULL, 0u);
        if (nid == UINT32_MAX || fn->oom) break;
        fn->insts[nid].uni = V2_UNI_CONST;
        fn->insts[nid].imm64 = imm;
        canon = fn->insts[nid].dst;
        if (ty == V2_T_BOOL && canon < fn->nval) fn->val_bdd[canon] = imm ? BDD_TRUE : BDD_FALSE;
        if (nce >= cap_ce) {
          uint32_t nc = cap_ce ? cap_ce * 2u : 64u;
          ConstEnt *np = (ConstEnt *)realloc(ce, (size_t)nc * sizeof *np);
          if (!np) { fn->oom = 1; break; }
          ce = np; cap_ce = nc;
        }
        ce[nce] = (ConstEnt){ .imm64 = imm, .type = ty, .dst = canon, .next = head[h] };
        head[h] = nce++;
      }
      fn->insts[id].flags |= V2_F_DEAD;
      if (old_dst < orig_nval) { rep[old_dst] = canon; dirty = 1; }
    }
  }
  // Place newly emitted canonical constants (id >= orig_ninst) at the very front of block 0!
  V2Block *b0 = &fn->blocks[0];
  if (nce > 0u && b0->ninst > 0u && !fn->oom) {
    uint32_t *tmp = (uint32_t *)malloc((size_t)b0->ninst * sizeof *tmp);
    if (tmp) {
      uint32_t w = 0u;
      for (uint32_t k = 0; k < b0->ninst; k++) if (b0->insts[k] >= orig_ninst) tmp[w++] = b0->insts[k];
      for (uint32_t k = 0; k < b0->ninst; k++) if (b0->insts[k] < orig_ninst) tmp[w++] = b0->insts[k];
      memcpy(b0->insts, tmp, (size_t)b0->ninst * sizeof *tmp);
      free(tmp);
    } else {
      fn->oom = 1;
    }
  }
  if (dirty && !fn->oom) {
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v < orig_nval && rep[v] != V2_VAL_NONE) fn->args[in->arg_off + a] = rep[v];
      }
    }
  }
  free(rep);
  free(head);
  free(ce);
}

// Compute 16-bit mask of live RESULT_PART indices immediately following insts[k] in block bk.
static uint16_t optPartsMask(const V2Func *fn, const V2Block *bk, uint32_t k, V2Val base_dst) {
  uint16_t mask = 0u;
  for (uint32_t j = k + 1u; j < bk->ninst; j++) {
    const V2Inst *pj = &fn->insts[bk->insts[j]];
    if (pj->flags & V2_F_DEAD) continue;
    if (pj->kind != V2_OP_RESULT_PART || pj->nargs != 1u || fn->args[pj->arg_off] != base_dst) break;
    if (pj->aux0 < 16u) mask |= (uint16_t)(1u << pj->aux0);
  }
  return mask;
}

// Dominator-tree GVN/CSE for pure SALU, immutable descriptor loads, LOAD_CB/LOAD_WB, CB_LOAD/WB_LOAD & RESULT_PART.
static void optMemCse(V2Func *fn, int ro_shader, int has_barrier) {
  if (!fn || fn->oom) return;
  typedef struct {
    uint8_t kind; uint8_t type; uint8_t nargs; uint8_t fl;
    uint16_t parts_mask;
    uint32_t aux0, aux1; uint64_t imm64;
    V2Val a[5]; V2Val dst; uint32_t blk; uint32_t next;
  } MemCse;
  MemCse *mc = NULL;
  uint32_t nmc = 0, cap_mc = 0;
  enum { MC_BUCKETS = 4096u, MC_MASK = MC_BUCKETS - 1u };
  uint32_t *mhead = (uint32_t *)malloc(MC_BUCKETS * sizeof *mhead);
  OptFwd of_c;
  if (!mhead || !optFwdInit(&of_c, fn)) { free(mhead); return; }
  memset(mhead, 0xff, MC_BUCKETS * sizeof *mhead);

  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      V2Inst *in = &fn->insts[bk->phis[k]];
      if (!(in->flags & V2_F_DEAD)) optFwdRewriteInst(&of_c, fn, in);
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      optFwdRewriteInst(&of_c, fn, in);
      int elig = 0, is_mw = 0;
      if (in->kind == V2_OP_SMEM_LOAD && !(in->flags & V2_F_COHERENT) && in->nargs <= 5u) {
        if (in->flags & V2_F_RAW_DESC) { elig = 1; is_mw = 1; }
        else if ((in->flags & V2_F_UNIFORM_OP) && (ro_shader || (!has_barrier && (in->flags & V2_F_CONST_SPACE)))) {
          elig = 1; is_mw = 1;
        }
      } else if ((in->kind == V2_OP_LOAD_CB || in->kind == V2_OP_LOAD_WB || in->kind == V2_OP_LOAD_BD) && in->nargs <= 5u) {
        elig = 1;
      } else if ((in->kind == V2_OP_CB_LOAD || in->kind == V2_OP_WB_LOAD) &&
                 (ro_shader || (in->kind == V2_OP_CB_LOAD && (in->flags & V2_F_CONST_SPACE)) ||
                  (!has_barrier && (in->flags & V2_F_CONST_SPACE))) && in->nargs <= 5u) {
        elig = 1; is_mw = 1;
      } else if (in->kind == V2_OP_SALU && in->type != V2_T_VOID && in->nargs <= 5u) {
        elig = 1;
      } else if (in->kind == V2_OP_RESULT_PART && in->nargs == 1u) {
        elig = 1;
      }
      if (!elig) continue;
      uint8_t fl = (uint8_t)(((in->flags & V2_F_HAS_EXEC) ? 1u : 0u) | ((in->flags & V2_F_COHERENT) ? 2u : 0u));
      uint16_t pm = is_mw ? optPartsMask(fn, bk, k, in->dst) : 0u;
      uint32_t h = ((uint32_t)in->kind * 2654435761u) ^ ((uint32_t)in->type * 40503u) ^ ((uint32_t)fl * 2246822519u) ^
                   (in->aux0 * 2246822519u) ^ (in->aux1 * 3266489917u) ^
                   (uint32_t)in->imm64 ^ (uint32_t)(in->imm64 >> 32);
      for (uint32_t j = 0; j < in->nargs; j++) h = (h * 16777619u) ^ fn->args[in->arg_off + j];
      h &= MC_MASK;
      V2Val hit = V2_VAL_NONE;
      for (uint32_t ci = mhead[h]; ci != UINT32_MAX; ci = mc[ci].next) {
        if (mc[ci].kind != in->kind || mc[ci].type != in->type || mc[ci].fl != fl ||
            mc[ci].nargs != in->nargs || mc[ci].aux0 != in->aux0 ||
            mc[ci].aux1 != in->aux1 || mc[ci].imm64 != in->imm64) continue;
        if (is_mw && (pm & ~mc[ci].parts_mask) != 0u) continue;
        if (!v2Dominates(fn, mc[ci].blk, b)) continue;
        int eq = 1;
        for (uint32_t j = 0; j < in->nargs; j++) if (mc[ci].a[j] != fn->args[in->arg_off + j]) { eq = 0; break; }
        if (eq) { hit = mc[ci].dst; break; }
      }
      if (hit != V2_VAL_NONE) {
        in->flags |= V2_F_DEAD;
        optFwdReplace(&of_c, in->dst, hit);
      } else {
        if (nmc >= cap_mc) {
          uint32_t nc = cap_mc ? cap_mc * 2u : 64u;
          MemCse *np = (MemCse *)realloc(mc, (size_t)nc * sizeof *np);
          if (!np) { fn->oom = 1; break; }
          mc = np; cap_mc = nc;
        }
        MemCse ent = { .kind = in->kind, .type = in->type, .nargs = (uint8_t)in->nargs, .fl = fl, .parts_mask = pm,
                       .aux0 = in->aux0, .aux1 = in->aux1, .imm64 = in->imm64,
                       .dst = in->dst, .blk = b, .next = mhead[h] };
        for (uint32_t j = 0; j < in->nargs; j++) ent.a[j] = fn->args[in->arg_off + j];
        mhead[h] = nmc;
        mc[nmc++] = ent;
      }
    }
  }
  optFwdFlushAndFree(&of_c, fn);
  free(mhead);
  free(mc);
}

// R86-61 (XNATIVE_GPUC_CB_RAW_REUSE, default 1): exact component-level reuse of uniform V2_OP_CB_LOAD dwords.
// A CB_LOAD (s_buffer_load_dword*, promoted to a compact CB) returns, per dword k, a pure function of
// (cb handle, dword byte address A_k, buffer size, memory bytes): mem[A_k] when the dword lies inside the buffer, else 0.
// Both DXIL lowerings (dxEmitCbLoad: legacy CB rows for constant offsets, raw loads for dynamic ones) and the MSL one
// compute A_k and the in-bounds test from (cb, so, imm64, k) only. So a later load L2 may take dword j from a
// dominating load L1's dword i when:
//   - same cb SSA value and same lowering class: either
//       dynamic (so is not a V2 CONST, aux1 == 0): same so SSA value AND identical imm64 -> i = j (same addresses, same
//         u32 arithmetic; offsets that differ are NOT reused: bo = (so+off)&~3 can wrap near 2^32 differently), or
//       static (aux1 == 1 or so is a V2 CONST, as dxTryConstU32 decides): exact constant byte bases b1, b2 with
//         b1 == b2 (mod 4), b2 >= b1, i = j + (b2-b1)/4, no u32 overflow, and both on the same side of the legacy-CB
//         limit dxEmitCbLoad uses (end <= 0x3fffff00), so both take the same lowering;
//   - both non-coherent (no GLC/DLC) and eligible for the existing optMemCse CB rule (ro_shader or CONST_SPACE);
//   - L1 dominates L2 and NO memory clobber (any side-effecting op other than LDS / KILL: stores, atomics, image
//     writes, exports, barriers, fences, sendmsg) lies on ANY CFG path from L1 to L2 (checked per pair, including
//     cycles through L2's block that avoid L1's block);
//   - every live dword of L2 maps to a live value of L1 (L1.dst or an existing RESULT_PART of L1 that dominates L2).
// LDS ops are not clobbers: LDS is threadgroup memory and cannot hold device buffer bytes.
typedef struct { uint32_t loads, pairs, reused_loads, reused_dwords, rej_clob, rej_parts, rej_off, dyn, stat, mat_parts; } OptCbDiag;
static _Thread_local OptCbDiag g_cbd;


static int optIsMemClobber(const V2Inst *in) {
  if (in->flags & V2_F_DEAD) return 0;
  if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_BUF_ATOMIC ||
      in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC || in->kind == V2_OP_BARRIER ||
      in->kind == V2_OP_FENCE) return 1;
  if (!(in->flags & V2_F_SIDE_FX)) return 0;
  return in->kind != V2_OP_LDS_OP && in->kind != V2_OP_KILL;
}

// 1 if the static/dynamic class + constant byte base of a CB_LOAD can be decided; *is_static / *base out.
static void optCbLoadClass(const V2Func *fn, const V2Inst *in, int *is_static, uint64_t *base) {
  uint32_t c = 0;
  V2Val so = fn->args[in->arg_off + 1u];
  if (in->aux1 == 1u) { *is_static = 1; *base = (uint64_t)(uint32_t)in->imm64; return; }
  if (v2IsConstU32(fn, so, &c)) { *is_static = 1; *base = (uint64_t)(uint32_t)((uint32_t)in->imm64 + c); return; }
  *is_static = 0; *base = 0u;
}

static void optCbCompReuse(V2Func *fn, int ro_shader) {
  memset(&g_cbd, 0, sizeof g_cbd);
  // MSC (DXIL) route, non-pixel stages only. The gpuc2-MSL route already gets constant-space load merging from the
  // Metal compiler (reuse only stretched live ranges: 5e7f8c1a 80->112 B, 63837d69 576->608 B stack), and on MSC pixel
  // stages it gained nothing and pushed 9b418a8d across the G17S 56-register cliff (R86-61 offline eval).
  // Size gate (empirical, R86-61 offline G17S): below ~16K guest words the reuse only moved G17S spill around
  // (+16..+48 B stack on 6d0f0a85 / 9b6fe400 / bd0df7e2 / b4eb1228, words 3760..8928); every stack win was on
  // >= 17376-word material shaders already spilling 1.3-2 KB. Distance caps did not separate the two.
  if (!fn || fn->oom || !fn->nrpo || !fn->msc_route || fn->c->p->stage == GPU_PIXEL || fn->c->p->words < 16384u ||
      (shaderGpucR61OffMask() & V2_R61_CB_RAW_REUSE)) return;
  uint32_t nb = fn->nblock, ni = fn->ninst;
  // Per-instruction position in its block, per-block clobber summary.
  uint32_t *pos = (uint32_t *)malloc((size_t)(ni ? ni : 1u) * sizeof *pos);
  int32_t *first_cl = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *first_cl);
  int32_t *last_cl = (int32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *last_cl);
  uint32_t *stampf = (uint32_t *)calloc(nb ? nb : 1u, sizeof *stampf);
  uint32_t *stampb = (uint32_t *)calloc(nb ? nb : 1u, sizeof *stampb);
  uint32_t *stk = (uint32_t *)malloc((size_t)(nb ? nb : 1u) * sizeof *stk);
  // Live RESULT_PARTs per CB_LOAD (index by inst id of the load): parts[ld][k], k = 1..15.
  typedef struct { uint32_t ld; V2Val part[16]; uint32_t part_inst[16]; } CbParts;
  CbParts *cp = NULL; uint32_t ncp = 0;
  uint32_t *cp_of = (uint32_t *)malloc((size_t)(ni ? ni : 1u) * sizeof *cp_of);
  OptFwd of;
  int any_clob = 0;
  if (!pos || !first_cl || !last_cl || !stampf || !stampb || !stk || !cp_of || !optFwdInit(&of, fn)) {
    free(pos); free(first_cl); free(last_cl); free(stampf); free(stampb); free(stk); free(cp_of); return;
  }
  for (uint32_t i = 0; i < ni; i++) cp_of[i] = UINT32_MAX;
  for (uint32_t b = 0; b < nb; b++) {
    const V2Block *bk = &fn->blocks[b];
    first_cl[b] = INT32_MAX; last_cl[b] = -1;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      pos[id] = k;
      const V2Inst *in = &fn->insts[id];
      if (optIsMemClobber(in)) { if (first_cl[b] == INT32_MAX) first_cl[b] = (int32_t)k; last_cl[b] = (int32_t)k; any_clob = 1; }
      if (in->kind == V2_OP_CB_LOAD && !(in->flags & V2_F_DEAD)) g_cbd.loads++;
    }
  }
  // Collect parts.
  for (uint32_t i = 0; i < ni; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_RESULT_PART || in->nargs != 1u || in->aux0 == 0u || in->aux0 >= 16u) continue;
    V2Val bv = fn->args[in->arg_off];
    if (bv >= fn->nval) continue;
    uint32_t li = fn->def_inst[bv];
    if (fn->insts[li].kind != V2_OP_CB_LOAD || (fn->insts[li].flags & V2_F_DEAD)) continue;
    if (cp_of[li] == UINT32_MAX) {
      CbParts *np = (CbParts *)realloc(cp, (size_t)(ncp + 1u) * sizeof *np);
      if (!np) { fn->oom = 1; goto done; }
      cp = np; memset(&cp[ncp], 0xff, sizeof cp[ncp]); cp[ncp].ld = li; cp_of[li] = ncp++;
    }
    CbParts *c = &cp[cp_of[li]];
    if (c->part[in->aux0] != V2_VAL_NONE) { c->part[in->aux0] = V2_VAL_NONE - 1u; continue; }   // duplicate part: never reuse
    c->part[in->aux0] = in->dst; c->part_inst[in->aux0] = i;
  }
  {
    // Candidate list in RPO order (dominators first).
    uint32_t *cand = (uint32_t *)malloc((size_t)(ni ? ni : 1u) * sizeof *cand);
    uint32_t ncand = 0, stamp = 0;
    if (!cand) goto done;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->ninst; k++) {
        uint32_t id = bk->insts[k];
        V2Inst *in = &fn->insts[id];
        if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_CB_LOAD || in->nargs != 2u) continue;
        optFwdRewriteInst(&of, fn, in);   // offsets may be dwords of loads already reused above
        if (in->flags & (V2_F_COHERENT | V2_F_HAS_EXEC)) continue;
        if (!(ro_shader || (in->flags & V2_F_CONST_SPACE))) continue;
        unsigned n2 = in->aux0 & 0xffu;
        if (!n2 || n2 > 16u) continue;
        int st2; uint64_t b2b; optCbLoadClass(fn, in, &st2, &b2b);
        if (st2) g_cbd.stat++; else g_cbd.dyn++;
        int done_one = 0;
        for (uint32_t ci = ncand; ci-- > 0 && !done_one;) {
          const V2Inst *l1 = &fn->insts[cand[ci]];
          if ((l1->flags & V2_F_DEAD) || fn->args[l1->arg_off] != fn->args[in->arg_off]) continue;
          if (!v2Dominates(fn, l1->block, b)) continue;
          int st1; uint64_t b1b; optCbLoadClass(fn, l1, &st1, &b1b);
          if (st1 != st2) continue;
          unsigned n1 = l1->aux0 & 0xffu;
          uint32_t dsh = 0;   // dword shift: L2 dword j == L1 dword j + dsh
          if (!st2) {
            if (fn->args[l1->arg_off + 1u] != fn->args[in->arg_off + 1u] || l1->imm64 != in->imm64) continue;
          } else {
            if (b2b < b1b || ((b2b - b1b) & 3u)) { g_cbd.rej_off++; continue; }
            uint64_t e1 = (b1b & ~3ull) + 4ull * n1, e2 = (b2b & ~3ull) + 4ull * n2;
            if (e1 > 0xffffffffull || e2 > 0xffffffffull) { g_cbd.rej_off++; continue; }
            if ((e1 <= 0x3fffff00ull) != (e2 <= 0x3fffff00ull)) { g_cbd.rej_off++; continue; }
            dsh = (uint32_t)((b2b - b1b) >> 2);
            if (dsh >= n1) continue;
          }
          g_cbd.pairs++;
          // Map every live dword of L2.
          V2Val map[16]; int ok = 1, nmap = 0;
          CbParts *p1 = cp_of[cand[ci]] != UINT32_MAX ? &cp[cp_of[cand[ci]]] : NULL;
          CbParts *p2 = cp_of[id] != UINT32_MAX ? &cp[cp_of[id]] : NULL;
          for (unsigned j = 0; j < n2 && ok; j++) {
            map[j] = V2_VAL_NONE;
            int live = (j == 0u) ? 1 : (p2 && p2->part[j] != V2_VAL_NONE);
            if (p2 && j && p2->part[j] == V2_VAL_NONE - 1u) { ok = 0; break; }
            if (!live) continue;
            unsigned i1 = j + dsh;
            if (i1 >= n1) { ok = 0; break; }
            if (i1 == 0u) { map[j] = l1->dst; nmap++; continue; }
            if (p1 && p1->part[i1] == V2_VAL_NONE - 1u) { ok = 0; break; }
            if (!p1 || p1->part[i1] == V2_VAL_NONE) { map[j] = V2_VAL_NONE - 1u; nmap++; continue; }   // materialized below
            uint32_t pi = p1->part_inst[i1];   // UINT32_MAX: materialized right after L1 by this pass (dominates as L1 does)
            if (pi != UINT32_MAX) {
              uint32_t pb = fn->insts[pi].block;
              if (pi >= ni || !(pb == b ? pos[pi] < k : v2Dominates(fn, pb, b))) { ok = 0; break; }
            }
            map[j] = p1->part[i1]; nmap++;
          }
          if (!ok) { g_cbd.rej_parts++; continue; }
          // Path clobber check L1 -> L2.
          uint32_t D = l1->block, kd = pos[cand[ci]];
          int clob = 0;
          if (any_clob) {
            if (D == b) {
              for (uint32_t q = kd + 1u; q < k && !clob; q++) clob = optIsMemClobber(&fn->insts[bk->insts[q]]);
            } else {
              if (last_cl[D] > (int32_t)kd || first_cl[b] < (int32_t)k) clob = 1;
              if (!clob) {
                // forward from succ(D) avoiding D; backward from pred(U) avoiding D.
                stamp++;
                if (stamp == UINT32_MAX) { memset(stampf, 0, nb * sizeof *stampf); memset(stampb, 0, nb * sizeof *stampb); stamp = 1; }
                uint32_t sp = 0;
                const V2Block *dk = &fn->blocks[D];
                for (uint32_t s = 0; s < dk->nsucc; s++) {
                  int32_t sb = dk->succ[s];
                  if (sb >= 0 && (uint32_t)sb != D && stampf[sb] != stamp) { stampf[sb] = stamp; stk[sp++] = (uint32_t)sb; }
                }
                while (sp) {
                  const V2Block *xb = &fn->blocks[stk[--sp]];
                  for (uint32_t s = 0; s < xb->nsucc; s++) {
                    int32_t sb = xb->succ[s];
                    if (sb >= 0 && (uint32_t)sb != D && stampf[sb] != stamp) { stampf[sb] = stamp; stk[sp++] = (uint32_t)sb; }
                  }
                }
                const V2Block *uk = &fn->blocks[b];
                for (uint32_t s = 0; s < uk->npred; s++) {
                  uint32_t pb = uk->preds[s];
                  if (pb < nb && pb != D && stampb[pb] != stamp) { stampb[pb] = stamp; stk[sp++] = pb; }
                }
                while (sp) {
                  const V2Block *xb = &fn->blocks[stk[--sp]];
                  for (uint32_t s = 0; s < xb->npred; s++) {
                    uint32_t pb = xb->preds[s];
                    if (pb < nb && pb != D && stampb[pb] != stamp) { stampb[pb] = stamp; stk[sp++] = pb; }
                  }
                }
                for (uint32_t m = 0; m < nb && !clob; m++) {
                  if (stampf[m] != stamp || stampb[m] != stamp) continue;
                  if (first_cl[m] != INT32_MAX) clob = 1;   // m == U here means U lies on a cycle avoiding D
                }
              }
            }
          }
          if (clob) { g_cbd.rej_clob++; continue; }
          // Materialize L1 dwords that have no live RESULT_PART yet (L1 already loads them), right after L1 / its parts.
          for (unsigned j = 0; j < n2 && ok; j++) {
            if (map[j] != V2_VAL_NONE - 1u) continue;
            unsigned i1 = j + dsh;
            uint32_t l1id = cand[ci];
            V2Val bv = fn->insts[l1id].dst;
            uint32_t pid = v2EmitInst(fn, D, UINT32_MAX, V2_OP_RESULT_PART, V2_T_U32, V2_F_UNIFORM_OP, fn->insts[l1id].reg, &bv, 1u);
            if (pid == UINT32_MAX || fn->oom) { ok = 0; break; }
            in = &fn->insts[id]; l1 = &fn->insts[l1id];   // insts may have been reallocated
            fn->insts[pid].aux0 = i1; fn->insts[pid].uni = fn->insts[l1id].uni;
            // move it from the end of D to just after L1
            V2Block *dbk = &fn->blocks[D];
            uint32_t at = pos[l1id] + 1u, pp = dbk->ninst - 1u;
            while (pp > at && dbk->insts[pp] != pid) pp--;   // v2EmitInst places it before the terminator
            if (dbk->insts[pp] != pid) { fn->oom = 1; ok = 0; break; }
            for (uint32_t m = pp; m > at; m--) dbk->insts[m] = dbk->insts[m - 1u];
            dbk->insts[at] = pid;
            for (uint32_t m = at; m < dbk->ninst; m++) if (dbk->insts[m] < ni) pos[dbk->insts[m]] = m;
            if (D == b) k++;   // L2 shifted one slot down in the same block
            if (first_cl[D] != INT32_MAX && first_cl[D] >= (int32_t)at) first_cl[D]++;
            if (last_cl[D] >= (int32_t)at) last_cl[D]++;
            if (p1 == NULL) {
              uint32_t p2i = p2 ? (uint32_t)(p2 - cp) : UINT32_MAX;
              CbParts *np = (CbParts *)realloc(cp, (size_t)(ncp + 1u) * sizeof *np);
              if (!np) { fn->oom = 1; ok = 0; break; }
              cp = np; memset(&cp[ncp], 0xff, sizeof cp[ncp]); cp[ncp].ld = l1id; cp_of[l1id] = ncp++;
              p1 = &cp[cp_of[l1id]];
              p2 = (p2i != UINT32_MAX) ? &cp[p2i] : NULL;
            }
            p1->part[i1] = fn->insts[pid].dst; p1->part_inst[i1] = UINT32_MAX;
            map[j] = fn->insts[pid].dst;
            g_cbd.mat_parts++;
          }
          if (!ok) { g_cbd.rej_parts++; continue; }
          // Rewrite: L2 and all its parts die, their values forward to L1's.
          in->flags |= V2_F_DEAD;
          for (unsigned j = 0; j < n2; j++) {
            if (j == 0u) { optFwdReplace(&of, in->dst, map[0]); continue; }
            if (p2 && p2->part[j] != V2_VAL_NONE) {
              fn->insts[p2->part_inst[j]].flags |= V2_F_DEAD;
              optFwdReplace(&of, p2->part[j], map[j]);
            }
          }
          g_cbd.reused_loads++; g_cbd.reused_dwords += (uint32_t)nmap;
          done_one = 1;
        }
        if (!done_one) cand[ncand++] = id;
      }
    }
    free(cand);
  }
done:
  optFwdFlushAndFree(&of, fn);
  free(pos); free(first_cl); free(last_cl); free(stampf); free(stampb); free(stk); free(cp_of); free(cp);
  if (optDiagOn())
    fprintf(stderr, "[CBR61 w=%u] cb_loads=%u (dyn=%u stat=%u) pairs=%u reused=%u dwords=%u mat=%u rej(clob=%u parts=%u off=%u)\n",
            fn->c->p->words, g_cbd.loads, g_cbd.dyn, g_cbd.stat, g_cbd.pairs, g_cbd.reused_loads, g_cbd.reused_dwords, g_cbd.mat_parts,
            g_cbd.rej_clob, g_cbd.rej_parts, g_cbd.rej_off);
}

// Pass 3: SSA resource provenance + compact CB promotion + dominator View/Sampler dedup + .rodata slicing
static void optResources(V2Func *fn) {
  int has_mem_store = fn->c->memWritten ? 1 : 0;
  for (uint32_t i = 0; i < fn->ninst && !has_mem_store; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_BUF_ATOMIC ||
        in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC)
      has_mem_store = 1;
  }
  int ro_shader = !has_mem_store;
  int has_barrier = fn->uses_barriers ? 1 : 0;
  int has_coh_smem = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_BARRIER) has_barrier = 1;
    if (in->kind == V2_OP_SMEM_LOAD && (in->flags & V2_F_COHERENT)) has_coh_smem = 1;
  }
  // On RDNA2, non-coherent SMEM (Scalar K$) is never coherent with vector UAV stores without
  // s_dcache_inv / s_gl1_inv / glc (all of which set c->coherent, has_coh_smem, or reject gpuc2).
  // Proven user descriptor tables (V2_F_RAW_DESC) and uniform s_buffer_load CBs are immutable
  // across s_barrier whenever !c->coherent && !has_coh_smem.
  int const_cb_ok   = !fn->c->coherent && !has_coh_smem;
  optCanonConsts(fn);

  // Step A: Propagate provenance through SALU adds & mark constant-space SMEM loads from user descriptor tables!
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_SALU && in->type == V2_T_U32 && in->nargs == 2u && in->aux0 < (uint32_t)V2_NSCALAR_ROWS) {
        const char *sn = v2ScalarRows[in->aux0].name;
        if (!strcmp(sn, "s_add_u32") || !strcmp(sn, "s_add_i32") || !strcmp(sn, "s_addk_i32")) {
          V2Val a = fn->args[in->arg_off], bv = fn->args[in->arg_off + 1u];
          uint32_t pa = fn->val_prov[a], pb = fn->val_prov[bv];
          uint32_t c = 0;
          if (pa != 0u && v2IsConstU32(fn, bv, &c)) {
            uint32_t pid = v2AddProv(fn, (V2Prov){
              .kind = V2_PROV_ADDR_OFF, .is_const = fn->provs[pa].is_const,
              .base_prov = pa, .const_off = (int64_t)c, .dyn_val = V2_VAL_NONE
            });
            fn->val_prov[in->dst] = pid;
          } else if (pb != 0u && v2IsConstU32(fn, a, &c)) {
            uint32_t pid = v2AddProv(fn, (V2Prov){
              .kind = V2_PROV_ADDR_OFF, .is_const = fn->provs[pb].is_const,
              .base_prov = pb, .const_off = (int64_t)c, .dyn_val = V2_VAL_NONE
            });
            fn->val_prov[in->dst] = pid;
          }
        }
      }
      if (in->kind == V2_OP_SMEM_LOAD) {
        int is_buf = (in->aux0 & 0x100u) != 0u;
        int coh = (in->flags & V2_F_COHERENT) != 0u;
        int unif = (in->flags & V2_F_UNIFORM_OP) != 0u;
        if (!coh) {
          if (!is_buf && in->nargs >= 2u) {
            V2Val lo = fn->args[in->arg_off], hi = fn->args[in->arg_off + 1u];
            uint32_t hi_c = 0;
            uint32_t plo = fn->val_prov[lo];
            if (v2IsConstU32(fn, hi, &hi_c)) {
              if ((hi_c >> 8) == 0xc5u) {
                // .rodata load! Track accessed word slice!
                uint32_t lo_c = 0;
                uint32_t cnt = in->aux0 & 0xffu;
                if (v2IsConstU32(fn, lo, &lo_c) && in->aux1 == 1u) {
                  uint32_t byte_a = (uint32_t)((int64_t)lo_c + (int64_t)in->imm64);
                  uint32_t w0 = byte_a >> 2, w1 = w0 + cnt;
                  if (fn->nrodata < 16u) fn->rodata[fn->nrodata++] = (V2RodataSlice){ w0, w1 };
                  else fn->rodata_full = 1;
                } else {
                  fn->rodata_full = 1;
                }
              } else if (hi_c == 0u && plo != 0u && fn->provs[plo].is_const && (int64_t)in->imm64 >= 0) {
                // Proven 32-bit descriptor-table load (safe for both uniform constant & divergent/storing device)!
                in->flags |= V2_F_RAW_DESC;
                if (const_cb_ok && unif) in->flags |= V2_F_CONST_SPACE;
              }
            }
          } else if (is_buf && const_cb_ok && unif) {
            in->flags |= V2_F_CONST_SPACE;
          }
        }
      }
    }
  }

  // Step A2: Pre-CB/WB dominator-tree CSE on immutable descriptor loads & pure SALU!
  // Collapses duplicate descriptor-table reloads BEFORE Step B creates V2_OP_LOAD_CB / V2_OP_LOAD_WB!
  optMemCse(fn, ro_shader, has_barrier);

  // Compute natural loop depth per block for LICM hoisting of LOAD_CB & LOAD_WB out of hot loops!
  uint8_t *loop_depth = (uint8_t *)calloc(fn->nblock ? fn->nblock : 1u, 1u);
  if (loop_depth && fn->nblock > 0u) {
    uint8_t *in_lp = (uint8_t *)malloc(fn->nblock);
    uint32_t *stk = (uint32_t *)malloc((size_t)fn->nblock * sizeof *stk);
    if (in_lp && stk) {
      for (uint32_t u = 0; u < fn->nblock; u++) {
        const V2Block *ub = &fn->blocks[u];
        if (!ub->reachable) continue;
        for (uint8_t s = 0; s < ub->nsucc; s++) {
          int32_t h = ub->succ[s];
          if (h >= 0 && (uint32_t)h < fn->nblock && v2Dominates(fn, (uint32_t)h, u)) {
            memset(in_lp, 0, fn->nblock);
            uint32_t sp = 0u;
            in_lp[h] = 1u;
            if (!in_lp[u]) { in_lp[u] = 1u; stk[sp++] = u; }
            while (sp > 0u) {
              uint32_t cur = stk[--sp];
              const V2Block *cbk = &fn->blocks[cur];
              for (uint32_t p = 0; p < cbk->npred; p++) {
                uint32_t pr = cbk->preds[p];
                if (pr < fn->nblock && fn->blocks[pr].reachable && !in_lp[pr]) {
                  in_lp[pr] = 1u;
                  stk[sp++] = pr;
                }
              }
            }
            for (uint32_t b = 0; b < fn->nblock; b++) if (in_lp[b] && loop_depth[b] < 255u) loop_depth[b]++;
          }
        }
      }
    }
    free(in_lp);
    free(stk);
  }

  // Step B: Compact 12-byte CB promotion with dominator-LCA + LICM loop hoisting!
  // For every unique 4-tuple (d0, d1, d2, d3) used by non-coherent uniform s_buffer_load_dword*,
  // hoist ONE V2_OP_LOAD_CB to the loop-invariant dominator LCA of all uses and rewrite to V2_OP_CB_LOAD!
  {
    typedef struct { V2Val d[4]; uint32_t lca_blk; V2Val cb; uint32_t next; } CbGrp;
    CbGrp *cg = NULL;
    uint32_t ncg = 0, cap_cg = 0;
    enum { CG_BUCKETS = 1024u, CG_MASK = CG_BUCKETS - 1u };
    uint32_t *chead = (uint32_t *)malloc(CG_BUCKETS * sizeof *chead);
    if (chead) {
      memset(chead, 0xff, CG_BUCKETS * sizeof *chead);
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        const V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          const V2Inst *in = &fn->insts[bk->insts[k]];
          if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_SMEM_LOAD) continue;
          if (!(in->aux0 & 0x100u) || (in->flags & (V2_F_COHERENT | V2_F_HAS_EXEC))) continue;
          if (in->nargs < 5u) continue;
          V2Val d[4] = { fn->args[in->arg_off], fn->args[in->arg_off + 1u], fn->args[in->arg_off + 2u], fn->args[in->arg_off + 3u] };
          int uni_d = 1;
          for (int s = 0; s < 4; s++) {
            if (d[s] >= fn->nval || fn->insts[fn->def_inst[d[s]]].uni < V2_UNI_SIMD32) { uni_d = 0; break; }
          }
          if (!uni_d) continue;
          uint32_t h = ((d[0] * 2654435761u) ^ (d[1] * 2246822519u) ^ (d[2] * 3266489917u) ^ (d[3] * 668265263u)) & CG_MASK;
          uint32_t found = UINT32_MAX;
          for (uint32_t ci = chead[h]; ci != UINT32_MAX; ci = cg[ci].next) {
            if (cg[ci].d[0] == d[0] && cg[ci].d[1] == d[1] && cg[ci].d[2] == d[2] && cg[ci].d[3] == d[3]) { found = ci; break; }
          }
          if (found != UINT32_MAX) {
            cg[found].lca_blk = v2DomLca(fn, cg[found].lca_blk, b);
          } else {
            if (ncg >= cap_cg) {
              uint32_t nc = cap_cg ? cap_cg * 2u : 32u;
              CbGrp *np = (CbGrp *)realloc(cg, (size_t)nc * sizeof *np);
              if (!np) { fn->oom = 1; break; }
              cg = np; cap_cg = nc;
            }
            cg[ncg] = (CbGrp){ .d = {d[0], d[1], d[2], d[3]}, .lca_blk = b, .cb = V2_VAL_NONE, .next = chead[h] };
            chead[h] = ncg++;
          }
        }
      }
      for (uint32_t gi = 0; gi < ncg && !fn->oom; gi++) {
        uint32_t lb = cg[gi].lca_blk;
        // LICM hoist out of enclosing loops whenever all 4 descriptor operands dominate idom(lb)!
        while (loop_depth && loop_depth[lb] > 0u) {
          int32_t par = fn->blocks[lb].idom;
          if (par < 0 || (uint32_t)par == lb) break;
          int ok = 1;
          for (int s = 0; s < 4; s++) {
            V2Val dv = cg[gi].d[s];
            if (dv < fn->nval) {
              const V2Inst *di = &fn->insts[fn->def_inst[dv]];
              if (di->kind != V2_OP_CONST && !v2Dominates(fn, di->block, (uint32_t)par)) { ok = 0; break; }
            }
          }
          if (!ok) break;
          lb = (uint32_t)par;
        }
        uint16_t cb_fl = V2_F_UNIFORM_OP | (const_cb_ok ? V2_F_CONST_SPACE : 0u);
        uint32_t cbid = v2EmitInst(fn, lb, UINT32_MAX, V2_OP_LOAD_CB, V2_T_CB, cb_fl, 0u, cg[gi].d, 4u);
        if (cbid == UINT32_MAX || fn->oom) break;
        fn->insts[cbid].uni = V2_UNI_WAVE;
        cg[gi].cb = fn->insts[cbid].dst;
        fn->stat_cb_promoted++;
        V2Block *lbk = &fn->blocks[lb];
        uint32_t ins_pos = 0u;
        for (int s = 0; s < 4; s++) {
          V2Val dv = cg[gi].d[s];
          if (dv < fn->nval) {
            uint32_t di = fn->def_inst[dv];
            if (fn->insts[di].block == lb && fn->insts[di].kind != V2_OP_PHI) {
              for (uint32_t k = 0; k < lbk->ninst; k++) {
                if (lbk->insts[k] == di && k + 1u > ins_pos) ins_pos = k + 1u;
              }
            }
          }
        }
        uint32_t pos = lbk->ninst - 1u;
        while (pos > ins_pos && lbk->insts[pos] != cbid) pos--;
        if (pos > ins_pos && lbk->insts[pos] == cbid) {
          for (uint32_t m = pos; m > ins_pos; m--) lbk->insts[m] = lbk->insts[m - 1u];
          lbk->insts[ins_pos] = cbid;
        }
      }
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          V2Inst *in = &fn->insts[bk->insts[k]];
          if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_SMEM_LOAD) continue;
          if (!(in->aux0 & 0x100u) || (in->flags & (V2_F_COHERENT | V2_F_HAS_EXEC))) continue;
          if (in->nargs < 5u) continue;
          V2Val d[4] = { fn->args[in->arg_off], fn->args[in->arg_off + 1u], fn->args[in->arg_off + 2u], fn->args[in->arg_off + 3u] };
          V2Val so = fn->args[in->arg_off + 4u];
          uint32_t h = ((d[0] * 2654435761u) ^ (d[1] * 2246822519u) ^ (d[2] * 3266489917u) ^ (d[3] * 668265263u)) & CG_MASK;
          V2Val found_cb = V2_VAL_NONE;
          for (uint32_t ci = chead[h]; ci != UINT32_MAX; ci = cg[ci].next) {
            if (cg[ci].d[0] == d[0] && cg[ci].d[1] == d[1] && cg[ci].d[2] == d[2] && cg[ci].d[3] == d[3]) { found_cb = cg[ci].cb; break; }
          }
          if (found_cb == V2_VAL_NONE) continue;
          in->kind = V2_OP_CB_LOAD;
          in->nargs = 2u;
          fn->args[in->arg_off]      = found_cb;
          fn->args[in->arg_off + 1u] = so;
          in->aux0 = in->aux0 & 0xffu;
          if (const_cb_ok) in->flags |= V2_F_CONST_SPACE;
        }
      }
    }
    free(chead);
    free(cg);
  }

  // Step B2: Uniform WinBase hoisting with LICM out of loops!
  // Never place an out-of-line g_winbase_u call inside a hot loop unless cnt >= 4;
  // whenever (lo, hi) is loop-invariant, hoist V2_OP_LOAD_WB completely outside enclosing loops!
  {
    typedef struct { V2Val lo, hi; uint32_t cnt; uint32_t lca_blk; int in_loop; V2Val wb; uint32_t next; } WbGrp;
    WbGrp *wg = NULL;
    uint32_t nwg = 0, cap_wg = 0;
    enum { WG_BUCKETS = 1024u, WG_MASK = WG_BUCKETS - 1u };
    uint32_t *whead = (uint32_t *)malloc(WG_BUCKETS * sizeof *whead);
    if (whead) {
      memset(whead, 0xff, WG_BUCKETS * sizeof *whead);
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        const V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          const V2Inst *in = &fn->insts[bk->insts[k]];
          if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_SMEM_LOAD) continue;
          if (in->aux0 & 0x100u) continue;
          if (in->flags & (V2_F_COHERENT | V2_F_RAW_DESC | V2_F_HAS_EXEC)) continue;
          if (!(in->flags & V2_F_UNIFORM_OP)) continue;
          if (in->nargs < 3u) continue;
          V2Val lo = fn->args[in->arg_off], hi = fn->args[in->arg_off + 1u];
          uint32_t hi_c = 0;
          if (v2IsConstU32(fn, hi, &hi_c) && (hi_c >> 8) == 0xc5u) continue;
          uint32_t h = ((lo * 2654435761u) ^ (hi * 2246822519u)) & WG_MASK;
          uint32_t found = UINT32_MAX;
          for (uint32_t ci = whead[h]; ci != UINT32_MAX; ci = wg[ci].next) {
            if (wg[ci].lo == lo && wg[ci].hi == hi) { found = ci; break; }
          }
          int il = (loop_depth && loop_depth[b] > 0u) ? 1 : 0;
          if (found != UINT32_MAX) {
            wg[found].cnt++;
            wg[found].lca_blk = v2DomLca(fn, wg[found].lca_blk, b);
            if (il) wg[found].in_loop = 1;
          } else {
            if (nwg >= cap_wg) {
              uint32_t nc = cap_wg ? cap_wg * 2u : 32u;
              WbGrp *np = (WbGrp *)realloc(wg, (size_t)nc * sizeof *np);
              if (!np) { fn->oom = 1; break; }
              wg = np; cap_wg = nc;
            }
            wg[nwg] = (WbGrp){ .lo = lo, .hi = hi, .cnt = 1u, .lca_blk = b, .in_loop = il, .wb = V2_VAL_NONE, .next = whead[h] };
            whead[h] = nwg++;
          }
        }
      }
      for (uint32_t gi = 0; gi < nwg && !fn->oom; gi++) {
        uint32_t lb = wg[gi].lca_blk;
        // LICM hoist out of enclosing loops whenever (lo, hi) both dominate idom(lb)!
        while (loop_depth && loop_depth[lb] > 0u) {
          int32_t par = fn->blocks[lb].idom;
          if (par < 0 || (uint32_t)par == lb) break;
          int ok = 1;
          V2Val pair[2] = { wg[gi].lo, wg[gi].hi };
          for (int s = 0; s < 2; s++) {
            if (pair[s] < fn->nval) {
              const V2Inst *di = &fn->insts[fn->def_inst[pair[s]]];
              if (di->kind != V2_OP_CONST && !v2Dominates(fn, di->block, (uint32_t)par)) { ok = 0; break; }
            }
          }
          if (!ok) break;
          lb = (uint32_t)par;
        }
        // Only hoist WinBase if it escaped the loop (depth 0 with >=2 uses or in-loop uses), OR >=4 uses inside loop!
        uint8_t ld = loop_depth ? loop_depth[lb] : 0u;
        if (ld > 0u && wg[gi].cnt < 4u) continue;
        if (ld == 0u && wg[gi].cnt < 2u && !wg[gi].in_loop) continue;
        V2Val args[2] = { wg[gi].lo, wg[gi].hi };
        uint32_t wbid = v2EmitInst(fn, lb, UINT32_MAX, V2_OP_LOAD_WB, V2_T_WINBASE, V2_F_UNIFORM_OP, 0u, args, 2u);
        if (wbid == UINT32_MAX || fn->oom) break;
        fn->insts[wbid].uni = V2_UNI_WAVE;
        wg[gi].wb = fn->insts[wbid].dst;
        V2Block *lbk = &fn->blocks[lb];
        uint32_t ins_pos = 0u;
        for (int s = 0; s < 2; s++) {
          V2Val dv = args[s];
          if (dv < fn->nval) {
            uint32_t di = fn->def_inst[dv];
            if (fn->insts[di].block == lb && fn->insts[di].kind != V2_OP_PHI) {
              for (uint32_t k = 0; k < lbk->ninst; k++) {
                if (lbk->insts[k] == di && k + 1u > ins_pos) ins_pos = k + 1u;
              }
            }
          }
        }
        uint32_t pos = lbk->ninst - 1u;
        while (pos > ins_pos && lbk->insts[pos] != wbid) pos--;
        if (pos > ins_pos && lbk->insts[pos] == wbid) {
          for (uint32_t m = pos; m > ins_pos; m--) lbk->insts[m] = lbk->insts[m - 1u];
          lbk->insts[ins_pos] = wbid;
        }
      }
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          V2Inst *in = &fn->insts[bk->insts[k]];
          if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_SMEM_LOAD) continue;
          if (in->aux0 & 0x100u) continue;
          if (in->flags & (V2_F_COHERENT | V2_F_RAW_DESC | V2_F_HAS_EXEC)) continue;
          if (!(in->flags & V2_F_UNIFORM_OP)) continue;
          if (in->nargs < 3u) continue;
          V2Val lo = fn->args[in->arg_off], hi = fn->args[in->arg_off + 1u], so = fn->args[in->arg_off + 2u];
          uint32_t h = ((lo * 2654435761u) ^ (hi * 2246822519u)) & WG_MASK;
          V2Val wb = V2_VAL_NONE;
          for (uint32_t ci = whead[h]; ci != UINT32_MAX; ci = wg[ci].next) {
            if (wg[ci].lo == lo && wg[ci].hi == hi) { wb = wg[ci].wb; break; }
          }
          if (wb == V2_VAL_NONE) continue;
          uint32_t so_c = 1u;
          int zero_so = v2IsConstU32(fn, so, &so_c) && so_c == 0u;
          in->kind = V2_OP_WB_LOAD;
          in->nargs = 2u;
          fn->args[in->arg_off]      = wb;
          fn->args[in->arg_off + 1u] = so;
          in->aux0 = in->aux0 & 0xffu;
          in->aux1 = zero_so ? 1u : 0u;
        }
      }
    }
    free(whead);
    free(wg);
  }

  // Step B3: Uniform buffer-descriptor (V2BD) hoisting with LICM out of loops!
  // Pre-decodes & pre-translates uniform 4-word SRDs shared across non-coherent buffer_load_dword*
  // AND buffer_store_dword* ops, eliminating per-op descriptor unpacking, v2_xlate_va/g_host_w, and slow calls!
  {
    typedef struct { V2Val d[4]; uint32_t cnt; uint32_t lca_blk; int in_loop; V2Val bd; uint32_t next; } BdGrp;
    BdGrp *bg = NULL;
    uint32_t nbg = 0, cap_bg = 0;
    enum { BG_BUCKETS = 1024u, BG_MASK = BG_BUCKETS - 1u };
    uint32_t *bhead = (uint32_t *)malloc(BG_BUCKETS * sizeof *bhead);
    if (bhead) {
      memset(bhead, 0xff, BG_BUCKETS * sizeof *bhead);
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        const V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          const V2Inst *in = &fn->insts[bk->insts[k]];
          if (in->flags & V2_F_DEAD) continue;
          int is_ld = (in->kind == V2_OP_BUF_LOAD);
          int is_st = (in->kind == V2_OP_BUF_STORE);
          if (!is_ld && !is_st) continue;
          if (in->flags & V2_F_COHERENT) continue;
          unsigned cnt = in->aux1 & 0xffu;
          if (cnt < 1u || cnt > 4u || (in->aux1 & 0x300u)) continue;
          if (is_ld && in->nargs < 8u) continue;
          if (is_st && in->nargs != 8u + cnt) continue;
          const Inst *inst = &fn->c->op[in->aux0].i;
          const char *rest = strchr(inst->row->name, '_');
          if (!rest) continue;
          if (is_ld && strncmp(rest + 1, "load_dword", 10) != 0) continue;
          if (is_st && strncmp(rest + 1, "store_dword", 11) != 0) continue;
          V2Val d[4] = { fn->args[in->arg_off], fn->args[in->arg_off + 1u], fn->args[in->arg_off + 2u], fn->args[in->arg_off + 3u] };
          int uni_d = 1;
          for (int s = 0; s < 4; s++) {
            if (d[s] >= fn->nval || fn->insts[fn->def_inst[d[s]]].uni < V2_UNI_SIMD32) { uni_d = 0; break; }
          }
          if (!uni_d) continue;
          uint32_t h = ((d[0] * 2654435761u) ^ (d[1] * 2246822519u) ^ (d[2] * 3266489917u) ^ (d[3] * 668265263u)) & BG_MASK;
          uint32_t found = UINT32_MAX;
          for (uint32_t ci = bhead[h]; ci != UINT32_MAX; ci = bg[ci].next) {
            if (bg[ci].d[0] == d[0] && bg[ci].d[1] == d[1] && bg[ci].d[2] == d[2] && bg[ci].d[3] == d[3]) { found = ci; break; }
          }
          int il = (loop_depth && loop_depth[b] > 0u) ? 1 : 0;
          if (found != UINT32_MAX) {
            bg[found].cnt++;
            bg[found].lca_blk = v2DomLca(fn, bg[found].lca_blk, b);
            if (il) bg[found].in_loop = 1;
          } else {
            if (nbg >= cap_bg) {
              uint32_t nc = cap_bg ? cap_bg * 2u : 32u;
              BdGrp *np = (BdGrp *)realloc(bg, (size_t)nc * sizeof *np);
              if (!np) { fn->oom = 1; break; }
              bg = np; cap_bg = nc;
            }
            bg[nbg] = (BdGrp){ .d = {d[0], d[1], d[2], d[3]}, .cnt = 1u, .lca_blk = b, .in_loop = il, .bd = V2_VAL_NONE, .next = bhead[h] };
            bhead[h] = nbg++;
          }
        }
      }
      for (uint32_t gi = 0; gi < nbg && !fn->oom; gi++) {
        uint32_t lb = bg[gi].lca_blk;
        while (loop_depth && loop_depth[lb] > 0u) {
          int32_t par = fn->blocks[lb].idom;
          if (par < 0 || (uint32_t)par == lb) break;
          int ok = 1;
          for (int s = 0; s < 4; s++) {
            V2Val dv = bg[gi].d[s];
            if (dv < fn->nval) {
              const V2Inst *di = &fn->insts[fn->def_inst[dv]];
              if (di->kind != V2_OP_CONST && !v2Dominates(fn, di->block, (uint32_t)par)) { ok = 0; break; }
            }
          }
          if (!ok) break;
          lb = (uint32_t)par;
        }
        uint8_t ld = loop_depth ? loop_depth[lb] : 0u;
        if (bg[gi].cnt < 2u && !bg[gi].in_loop) continue;
        if (ld > 0u && bg[gi].cnt < 2u) continue;
        uint32_t bdid = v2EmitInst(fn, lb, UINT32_MAX, V2_OP_LOAD_BD, V2_T_RAWBUF, V2_F_UNIFORM_OP, 0u, bg[gi].d, 4u);
        if (bdid == UINT32_MAX || fn->oom) break;
        fn->insts[bdid].uni = V2_UNI_WAVE;
        bg[gi].bd = fn->insts[bdid].dst;
        V2Block *lbk = &fn->blocks[lb];
        uint32_t ins_pos = 0u;
        for (int s = 0; s < 4; s++) {
          V2Val dv = bg[gi].d[s];
          if (dv < fn->nval) {
            uint32_t di = fn->def_inst[dv];
            if (fn->insts[di].block == lb && fn->insts[di].kind != V2_OP_PHI) {
              for (uint32_t k = 0; k < lbk->ninst; k++) {
                if (lbk->insts[k] == di && k + 1u > ins_pos) ins_pos = k + 1u;
              }
            }
          }
        }
        uint32_t pos = lbk->ninst - 1u;
        while (pos > ins_pos && lbk->insts[pos] != bdid) pos--;
        if (pos > ins_pos && lbk->insts[pos] == bdid) {
          for (uint32_t m = pos; m > ins_pos; m--) lbk->insts[m] = lbk->insts[m - 1u];
          lbk->insts[ins_pos] = bdid;
        }
      }
      for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst; k++) {
          V2Inst *in = &fn->insts[bk->insts[k]];
          if (in->flags & V2_F_DEAD) continue;
          int is_ld = (in->kind == V2_OP_BUF_LOAD);
          int is_st = (in->kind == V2_OP_BUF_STORE);
          if (!is_ld && !is_st) continue;
          if (in->flags & V2_F_COHERENT) continue;
          unsigned cnt = in->aux1 & 0xffu;
          if (cnt < 1u || cnt > 4u || (in->aux1 & 0x300u)) continue;
          if (is_ld && in->nargs < 8u) continue;
          if (is_st && in->nargs != 8u + cnt) continue;
          const Inst *inst = &fn->c->op[in->aux0].i;
          const char *rest = strchr(inst->row->name, '_');
          if (!rest) continue;
          if (is_ld && strncmp(rest + 1, "load_dword", 10) != 0) continue;
          if (is_st && strncmp(rest + 1, "store_dword", 11) != 0) continue;
          V2Val d[4] = { fn->args[in->arg_off], fn->args[in->arg_off + 1u], fn->args[in->arg_off + 2u], fn->args[in->arg_off + 3u] };
          uint32_t h = ((d[0] * 2654435761u) ^ (d[1] * 2246822519u) ^ (d[2] * 3266489917u) ^ (d[3] * 668265263u)) & BG_MASK;
          V2Val bd = V2_VAL_NONE;
          for (uint32_t ci = bhead[h]; ci != UINT32_MAX; ci = bg[ci].next) {
            if (bg[ci].d[0] == d[0] && bg[ci].d[1] == d[1] && bg[ci].d[2] == d[2] && bg[ci].d[3] == d[3]) { bd = bg[ci].bd; break; }
          }
          if (bd == V2_VAL_NONE) continue;
          V2Val vidx = fn->args[in->arg_off + 4u];
          V2Val voff = fn->args[in->arg_off + 5u];
          V2Val soff = fn->args[in->arg_off + 6u];
          if (is_ld) {
            V2Val ev = fn->args[in->arg_off + in->nargs - 1u];
            in->kind = V2_OP_BD_LOAD;
            in->nargs = 5u;
            fn->args[in->arg_off]      = bd;
            fn->args[in->arg_off + 1u] = vidx;
            fn->args[in->arg_off + 2u] = voff;
            fn->args[in->arg_off + 3u] = soff;
            fn->args[in->arg_off + 4u] = ev;
          } else {
            V2Val vals[4];
            for (unsigned c = 0; c < cnt; c++) vals[c] = fn->args[in->arg_off + 7u + c];
            V2Val ev = fn->args[in->arg_off + 7u + cnt];
            in->kind = V2_OP_BD_STORE;
            in->nargs = (uint16_t)(5u + cnt);
            fn->args[in->arg_off]      = bd;
            fn->args[in->arg_off + 1u] = vidx;
            fn->args[in->arg_off + 2u] = voff;
            fn->args[in->arg_off + 3u] = soff;
            for (unsigned c = 0; c < cnt; c++) fn->args[in->arg_off + 4u + c] = vals[c];
            fn->args[in->arg_off + 4u + cnt] = ev;
          }
        }
      }
    }
    free(bhead);
    free(bg);
  }

  // Step C: Dominator-tree GVN/CSE on LOAD_CB, CB_LOAD, LOAD_WB, WB_LOAD, LOAD_BD, RESULT_PART, RESOLVE_VIEW & RESOLVE_SAMP!
  // Respects VIEW_PATCH_DEMAT (exec_metal.m:7205): caches ONLY validated ViewRow indices (uint row), NEVER raw MTLResourceID!
  {
    // C1: Second CSE pass catches promoted LOAD_CB/CB_LOAD/LOAD_WB/WB_LOAD/LOAD_BD!
    optMemCse(fn, ro_shader, has_barrier);
    // R86-61: component-level CB_LOAD reuse (exact; see optCbCompReuse).
    optCbCompReuse(fn, ro_shader);

    // C2: Hash-indexed dedup + LICM loop hoisting of V2_OP_RESOLVE_VIEW & V2_OP_RESOLVE_SAMP!
    typedef struct { V2Val w[8]; uint32_t aux0; V2Val dst; uint32_t blk; uint8_t kind; uint32_t next; } ResCache;
    ResCache *rc = NULL;
    uint32_t nrc = 0, cap_rc = 0;
    uint32_t *rhead = (uint32_t *)malloc(1024u * sizeof *rhead);
    OptFwd of_r;
    uint32_t orig_ninst_r = fn->ninst;
    if (rhead && optFwdInit(&of_r, fn)) {
      memset(rhead, 0xff, 1024u * sizeof *rhead);
      for (uint32_t ri = 0; ri < fn->nrpo && !fn->oom; ri++) {
        uint32_t b = fn->rpo[ri];
        V2Block *bk = &fn->blocks[b];
        for (uint32_t k = 0; k < bk->ninst && !fn->oom; k++) {
          uint32_t id = bk->insts[k];
          if (id >= orig_ninst_r) continue;
          V2Inst *in = &fn->insts[id];
          if (in->flags & V2_F_DEAD) continue;
          optFwdRewriteInst(&of_r, fn, in);
          if (in->kind != V2_OP_RESOLVE_VIEW && in->kind != V2_OP_RESOLVE_SAMP) continue;
          uint32_t nw = (in->kind == V2_OP_RESOLVE_VIEW) ? 8u : 4u;
          if (in->nargs < nw) continue;
          V2Val wv[8];
          for (uint32_t j = 0; j < nw; j++) wv[j] = fn->args[in->arg_off + j];
          uint32_t h = (uint32_t)in->kind * 2654435761u;
          for (uint32_t j = 0; j < nw; j++) h = (h * 16777619u) ^ wv[j];
          h &= 1023u;
          V2Val hit = V2_VAL_NONE;
          for (uint32_t ci = rhead[h]; ci != UINT32_MAX; ci = rc[ci].next) {
            if (rc[ci].kind != in->kind) continue;
            if (in->kind == V2_OP_RESOLVE_SAMP && rc[ci].aux0 != in->aux0) continue;
            if (!v2Dominates(fn, rc[ci].blk, b)) continue;
            int eq = 1;
            for (uint32_t j = 0; j < nw; j++) if (rc[ci].w[j] != wv[j]) { eq = 0; break; }
            if (eq) {
              if (in->kind == V2_OP_RESOLVE_VIEW && in->aux0) fn->insts[fn->def_inst[rc[ci].dst]].aux0 = 1u;
              hit = rc[ci].dst;
              break;
            }
          }
          if (hit != V2_VAL_NONE) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of_r, in->dst, hit);
            fn->stat_views_dedup++;
          } else {
            uint32_t dst_blk = b;
            V2Val dst_val = in->dst;
            // LICM hoist uniform RESOLVE_VIEW / RESOLVE_SAMP out of loops!
            if (loop_depth && loop_depth[b] > 0u) {
              int uni_w = 1;
              for (uint32_t j = 0; j < nw; j++) {
                if (wv[j] >= fn->nval || fn->insts[fn->def_inst[wv[j]]].uni < V2_UNI_SIMD32) { uni_w = 0; break; }
              }
              if (uni_w) {
                uint32_t lb = b;
                while (loop_depth[lb] > 0u) {
                  int32_t par = fn->blocks[lb].idom;
                  if (par < 0 || (uint32_t)par == lb) break;
                  int ok = 1;
                  for (uint32_t j = 0; j < nw; j++) {
                    const V2Inst *di = &fn->insts[fn->def_inst[wv[j]]];
                    if (di->kind != V2_OP_CONST && !v2Dominates(fn, di->block, (uint32_t)par)) { ok = 0; break; }
                  }
                  if (!ok) break;
                  lb = (uint32_t)par;
                }
                if (lb != b) {
                  uint8_t rkind = in->kind, rty = in->type, runi = in->uni;
                  uint16_t rfl = in->flags;
                  uint32_t raux0 = in->aux0, raux1 = in->aux1;
                  uint32_t nid = v2EmitInst(fn, lb, UINT32_MAX, rkind, rty, rfl, 0u, wv, nw);
                  if (nid != UINT32_MAX && !fn->oom) {
                    fn->insts[nid].aux0 = raux0;
                    fn->insts[nid].aux1 = raux1;
                    fn->insts[nid].uni = runi;
                    V2Val nv = fn->insts[nid].dst;
                    V2Block *lbk = &fn->blocks[lb];
                    uint32_t ins_pos = 0u;
                    for (uint32_t j = 0; j < nw; j++) {
                      uint32_t di = fn->def_inst[wv[j]];
                      if (fn->insts[di].block == lb && fn->insts[di].kind != V2_OP_PHI) {
                        for (uint32_t m = 0; m < lbk->ninst; m++)
                          if (lbk->insts[m] == di && m + 1u > ins_pos) ins_pos = m + 1u;
                      }
                    }
                    uint32_t pos = lbk->ninst - 1u;
                    while (pos > ins_pos && lbk->insts[pos] != nid) pos--;
                    if (pos > ins_pos && lbk->insts[pos] == nid) {
                      for (uint32_t m = pos; m > ins_pos; m--) lbk->insts[m] = lbk->insts[m - 1u];
                      lbk->insts[ins_pos] = nid;
                    }
                    fn->insts[id].flags |= V2_F_DEAD;
                    optFwdReplace(&of_r, dst_val, nv);
                    dst_val = nv;
                    dst_blk = lb;
                  }
                }
              }
            }
            if (nrc >= cap_rc) {
              uint32_t nc = cap_rc ? cap_rc * 2u : 32u;
              ResCache *np = (ResCache *)realloc(rc, (size_t)nc * sizeof *np);
              if (!np) { fn->oom = 1; break; }
              rc = np; cap_rc = nc;
            }
            ResCache ent = {0};
            for (uint32_t j = 0; j < nw; j++) ent.w[j] = wv[j];
            ent.aux0 = fn->insts[fn->def_inst[dst_val]].aux0;
            ent.dst = dst_val; ent.blk = dst_blk;
            ent.kind = fn->insts[fn->def_inst[dst_val]].kind;
            ent.next = rhead[h];
            rhead[h] = nrc;
            rc[nrc++] = ent;
          }
        }
      }
      optFwdFlushAndFree(&of_r, fn);
    }
    free(rhead);
    free(rc);
  }
  free(loop_depth);
}

// Pass 4: Iterated Dead Code Elimination (DCE)
static void optDce(V2Func *fn) {
  if (!fn->ninst) return;
  uint8_t *live = (uint8_t *)calloc(fn->ninst, 1u);
  uint32_t *wl = (uint32_t *)malloc((size_t)fn->ninst * sizeof *wl);
  if (!live || !wl) { free(live); free(wl); return; }
  uint32_t wn = 0u;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if ((in->flags & V2_F_SIDE_FX) || in->dst == V2_VAL_NONE ||
        in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH || in->kind == V2_OP_END) {
      live[i] = 1u;
      wl[wn++] = i;
    }
  }
  for (uint32_t h = 0u; h < wn; h++) {
    const V2Inst *in = &fn->insts[wl[h]];
    for (uint32_t a = 0; a < in->nargs; a++) {
      V2Val v = fn->args[in->arg_off + a];
      if (v < fn->nval) {
        uint32_t d = fn->def_inst[v];
        if (d < fn->ninst && !live[d] && !(fn->insts[d].flags & V2_F_DEAD)) {
          live[d] = 1u;
          wl[wn++] = d;
        }
      }
    }
  }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    if (!(fn->insts[i].flags & V2_F_DEAD) && !live[i]) fn->insts[i].flags |= V2_F_DEAD;
  }
  free(live);
  free(wl);
  v2ComputeUseCounts(fn);
  // R86-69 (Neon #4 Bug 3A): demote dead-return 64-bit image atomics (glc=1 with zero uses of dst / RESULT_PART)
  // to exact void atomics so both MSC (dxil_emit.c) and gpuc2 (emit2.c) lower them losslessly.
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_IMG_OP || in->type == V2_T_VOID) continue;
    if (in->aux0 >= fn->c->nop || in->dst >= fn->nval) continue;
    const char *nm = fn->c->op[in->aux0].i.row->name;
    if (V2_IMG_IS_ATOM64(nm, in->aux1) && fn->use_cnt[in->dst] == 0u) {
      in->aux1 &= ~0x1000u;
      in->type = V2_T_VOID;
      in->dst = V2_VAL_NONE;
    }
  }
}

// Loops over what the lanes ask for that compare their numbers in pairs (v_cmp_eq_u64): for the programs with a proven form only, all others keep their text.
static int optWfPairs(const V2Func *fn) { return optProvenPixel(fn) || (fn->msc_route && fn->c->p->stage == GPU_MESH && (fn->c->p->flags & GPU_F_ALONE)); }
// Helper: parse conjunction tree of `m = rem_phi && eq_0 && ... && eq_k` inside block `b`
static int optWfParseAnd(const V2Func *fn, uint32_t b, V2Val v,
                         const V2Val *rem_phis, uint32_t nrem,
                         const V2Val *rfl_dst, const V2Val *rfl_src, uint32_t nrfl,
                         uint32_t *saw_rem, uint32_t *saw_eq_mask,
                         V2Val *dead_vs, uint32_t *ndead, uint32_t max_dead, int depth) {
  if (depth > 8 || v >= fn->nval) return 0;
  for (uint32_t i = 0; i < nrem; i++) if (v == rem_phis[i]) { *saw_rem = 1u; return 1; }
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if ((in->flags & V2_F_DEAD) || in->block != b) return 0;
  if (in->kind == V2_OP_BOOL_AND && in->nargs == 2u) {
    if (*ndead < max_dead) dead_vs[(*ndead)++] = v;
    return optWfParseAnd(fn, b, fn->args[in->arg_off], rem_phis, nrem, rfl_dst, rfl_src, nrfl,
                         saw_rem, saw_eq_mask, dead_vs, ndead, max_dead, depth + 1) &&
           optWfParseAnd(fn, b, fn->args[in->arg_off + 1u], rem_phis, nrem, rfl_dst, rfl_src, nrfl,
                         saw_rem, saw_eq_mask, dead_vs, ndead, max_dead, depth + 1);
  }
  if (in->kind == V2_OP_CMP && in->aux0 == 2u && in->nargs == 2u) {
    char tc = (char)(in->aux1 & 0xffu);
    uint32_t mods = in->aux1 >> 8;
    int plain = (mods == 0u) ||
                (!v2ModNeg(mods, 0) && !v2ModAbs(mods, 0) && !v2ModSext(mods, 0) && v2ModSel(mods, 0) == 6 &&
                 !v2ModNeg(mods, 1) && !v2ModAbs(mods, 1) && !v2ModSext(mods, 1) && v2ModSel(mods, 1) == 6);
    V2Val a0 = fn->args[in->arg_off], a1 = fn->args[in->arg_off + 1u];
    if ((tc == 'U' || tc == 'L') && optWfPairs(fn) && plain) {   // two numbers against two at once: each half with its own
      const V2Inst *p0 = a0 < fn->nval ? &fn->insts[fn->def_inst[a0]] : NULL, *p1 = a1 < fn->nval ? &fn->insts[fn->def_inst[a1]] : NULL;
      if (!p0 || !p1 || p0->kind != V2_OP_PACK2 || p1->kind != V2_OP_PACK2 || p0->nargs != 2u || p1->nargs != 2u) return 0;
      uint32_t saw = 0;
      for (uint32_t h = 0; h < 2u; h++) {
        const V2Val x = fn->args[p0->arg_off + h], y = fn->args[p1->arg_off + (v2QuadsPlant == 7 ? 0u : h)];
        uint32_t i = 0;
        while (i < nrfl && !((x == rfl_dst[i] && y == rfl_src[i]) || (y == rfl_dst[i] && x == rfl_src[i]))) i++;
        if (i == nrfl && v2QuadsPlant != 7) return 0;
        if (i < nrfl) saw |= 1u << i;
      }
      *saw_eq_mask |= saw;
      if (*ndead < max_dead) dead_vs[(*ndead)++] = v;
      return 1;
    }
    if ((tc != 'u' && tc != 'i') || !plain) return 0;
    for (uint32_t i = 0; i < nrfl; i++) {
      if ((a0 == rfl_dst[i] && a1 == rfl_src[i]) || (a1 == rfl_dst[i] && a0 == rfl_src[i])) {
        *saw_eq_mask |= (1u << i);
        if (*ndead < max_dead) dead_vs[(*ndead)++] = v;
        return 1;
      }
    }
  }
  return 0;
}

// Certified Waterfall Loop Flattening:
// Converts single-block RDNA2 scalarization loops (`for (;;) { idx = rfl(vidx, rem); m = rem && idx==vidx;
// desc = s_load(base+idx); if (m) res = buf/img_load(desc); phi = PSEL(m, res, phi); rem = rem && !m; if (ANY(rem)) continue; }`)
// into straight-line parallel per-lane execution with guarded `if (init_exec)` descriptor loads!
// Preserves implicit-LOD image_sample in waterfall unless all keys are wave-uniform.
// A sample that takes its slopes from the neighbour pixels, in a loop over the numbers the lanes ask for (a texture each). The emitter works out the slopes of the coordinates itself when the texture is not
// the same in all lanes (pixel_grad, dxil_emit.c), in the loop as well as without it. So the loop may go if no coordinate hangs on the number of the turn: then a neighbour has the same one in and out of the loop.
static int optOwnPlace(const V2Func *fn, OptFwd *of, uint32_t b, const V2Inst *img, const V2Val *key, uint32_t nkey) {
  const char *nm = fn->c->op[img->aux0].i.row->name;
  const unsigned dim = instField(&fn->c->op[img->aux0].i, 3, 3);
  if (strstr(nm, "_c") || !strncmp(nm, "image_get_lod", 13) || dim == 0u || dim == 4u || img->nargs < 3u) return 0;   // no compare with slopes in the converter's language, none for 1D
  if (v2QuadsPlant == 6) return 1;
  const V2Val tex = optFwdGet(of, fn->args[img->arg_off]);
  if (tex >= fn->nval || fn->insts[fn->def_inst[tex]].uni >= V2_UNI_SIMD32) return 0;   // the loop's sample would take the hardware's own slopes
  uint8_t *turn = (uint8_t *)calloc(fn->nval + 1u, 1u);
  if (!turn) return 0;
  for (uint32_t i = 0; i < nkey; i++) turn[key[i]] = 1u;
  const V2Block *bk = &fn->blocks[b];
  for (uint32_t k = 0; k < bk->nphi; k++) turn[fn->insts[bk->phis[k]].dst] = 1u;   // what the turns hand on
  int ok = 0;
  for (uint32_t k = 0; k < bk->ninst; k++) {
    const V2Inst *in = &fn->insts[bk->insts[k]];
    if (in->flags & V2_F_DEAD) continue;
    if (in == img) {
      ok = 1;
      const uint32_t at = (in->aux1 & 0x100u) ? 2u : 1u, na = in->aux1 & 0xffu;   // the words of the place; behind them perhaps the old value, of which each lane keeps its own half
      if (at + na >= in->nargs) ok = 0;
      for (uint32_t a = at; ok && a < at + na; a++) { const V2Val v = optFwdGet(of, fn->args[in->arg_off + a]); if (v >= fn->nval || turn[v]) ok = 0; }
      break;
    }
    if (in->dst < fn->nval) for (uint32_t a = 0; a < in->nargs; a++) { const V2Val v = optFwdGet(of, fn->args[in->arg_off + a]); if (v < fn->nval && turn[v]) { turn[in->dst] = 1u; break; } }
  }
  free(turn);
  return ok;
}
static void optDeWaterfall(V2Func *fn) {
  if (!fn || fn->oom || fn->nval == 0u) return;
  uint8_t *ext_used = (uint8_t *)calloc(fn->nval, 1u);
  if (!ext_used) return;
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable) continue;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val av = fn->args[in->arg_off + a];
        if (av < fn->nval && fn->insts[fn->def_inst[av]].block != b) ext_used[av] = 1u;
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val av = fn->args[in->arg_off + a];
        if (av < fn->nval && fn->insts[fn->def_inst[av]].block != b) ext_used[av] = 1u;
      }
    }
  }

  // Pre-allocate false_const BEFORE optFwdInit so false_const < of.cap!
  int has_hdr = 0;
  for (uint32_t b = 0; b < fn->nblock; b++) if (fn->blocks[b].reachable && fn->blocks[b].header) { has_hdr = 1; break; }
  if (!has_hdr) { free(ext_used); return; }
  V2Val false_const = v2ConstBool(fn, 0u, false);
  if (false_const == V2_VAL_NONE || fn->oom) { free(ext_used); return; }

  OptFwd of;
  if (!optFwdInit(&of, fn)) { free(ext_used); fn->oom = 1; return; }

  for (uint32_t ri = 0; ri < fn->nrpo && !fn->oom; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    if (!bk->reachable || !bk->header || bk->nsucc != 2u || bk->npred != 2u || bk->ninst == 0u) continue;
    int back_s = (bk->succ[0] == (int32_t)b) ? 0 : (bk->succ[1] == (int32_t)b) ? 1 : -1;
    if (back_s < 0) continue;
    int32_t exit_blk = bk->succ[1 - back_s];
    if (exit_blk < 0 || exit_blk == (int32_t)b) continue;
    uint32_t pre_blk = UINT32_MAX;
    if (bk->preds[0] == b && bk->preds[1] != b) pre_blk = bk->preds[1];
    else if (bk->preds[1] == b && bk->preds[0] != b) pre_blk = bk->preds[0];
    if (pre_blk == UINT32_MAX) continue;

    // Terminator must be BRANCH(ANY(rem_next)) looping back to `b` when ANY(rem_next) is TRUE
    uint32_t term_id = bk->insts[bk->ninst - 1u];
    const V2Inst *term = &fn->insts[term_id];
    if (term->kind != V2_OP_BRANCH || term->nargs < 1u) continue;
    int back_on_true = ((back_s == 0 && term->aux0 == 0u) || (back_s == 1 && term->aux0 != 0u));
    if (!back_on_true) continue;
    V2Val cond_v = optFwdGet(&of, fn->args[term->arg_off]);
    if (cond_v >= fn->nval) continue;
    const V2Inst *any_i = &fn->insts[fn->def_inst[cond_v]];
    if ((any_i->flags & V2_F_DEAD) || any_i->kind != V2_OP_ANY || any_i->block != b || any_i->nargs != 1u) continue;
    V2Val rem_next = optFwdGet(&of, fn->args[any_i->arg_off]);
    if (rem_next >= fn->nval) continue;
    const V2Inst *rn_i = &fn->insts[fn->def_inst[rem_next]];
    if ((rn_i->flags & V2_F_DEAD) || rn_i->block != b || rn_i->nargs != 2u) continue;
    if (rn_i->kind != V2_OP_BOOL_ANDN2 && rn_i->kind != V2_OP_BOOL_XOR) continue;

    // Collect `rem` PHIs: PHI(pre: init_exec, b: rem_next)
    V2Val rem_phis[8];
    uint32_t nrem = 0u;
    V2Val init_exec = V2_VAL_NONE;
    int bad_rem = 0;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *phi = &fn->insts[bk->phis[k]];
      if ((phi->flags & V2_F_DEAD) || phi->nargs != 2u) continue;
      V2Val v_pre = V2_VAL_NONE, v_bk = V2_VAL_NONE;
      for (uint32_t a = 0; a < 2u; a++) {
        if (fn->phi_blks[phi->arg_off + a] == pre_blk) v_pre = optFwdGet(&of, fn->args[phi->arg_off + a]);
        else if (fn->phi_blks[phi->arg_off + a] == b) v_bk = optFwdGet(&of, fn->args[phi->arg_off + a]);
      }
      if (v_bk == rem_next) {
        if (init_exec == V2_VAL_NONE) init_exec = v_pre;
        else if (init_exec != v_pre) { bad_rem = 1; break; }
        if (nrem < 8u) rem_phis[nrem++] = phi->dst;
        else { bad_rem = 1; break; }
      }
    }
    if (bad_rem || nrem == 0u || init_exec == V2_VAL_NONE) continue;

    // Verify rem_next == (rem_phi && !m) or (rem_phi ^ m)
    V2Val rn_a = optFwdGet(&of, fn->args[rn_i->arg_off]);
    V2Val rn_b = optFwdGet(&of, fn->args[rn_i->arg_off + 1u]);
    V2Val m_val = V2_VAL_NONE;
    int rn_a_rem = 0, rn_b_rem = 0;
    for (uint32_t i = 0; i < nrem; i++) {
      if (rn_a == rem_phis[i]) rn_a_rem = 1;
      if (rn_b == rem_phis[i]) rn_b_rem = 1;
    }
    if (rn_a_rem) m_val = rn_b;
    else if (rn_i->kind == V2_OP_BOOL_XOR && rn_b_rem) m_val = rn_a;
    if (m_val == V2_VAL_NONE) continue;

    // Collect all READFIRSTLANE keys in block `b`
    V2Val rfl_dst[4], rfl_src[4];
    uint32_t rfl_id[4];
    uint32_t nrfl = 0u;
    int all_uni = 1, ok = 1;
    for (uint32_t k = 0; k < bk->ninst && ok; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_READFIRSTLANE) {
        if (in->nargs < 2u || nrfl >= 4u) { ok = 0; break; }
        V2Val sv = optFwdGet(&of, fn->args[in->arg_off]);
        V2Val ev = optFwdGet(&of, fn->args[in->arg_off + 1u]);
        int ev_ok = 0;
        for (uint32_t i = 0; i < nrem; i++) if (ev == rem_phis[i]) ev_ok = 1;
        if (!ev_ok || sv >= fn->nval) { ok = 0; break; }
        const V2Inst *si = &fn->insts[fn->def_inst[sv]];
        if (si->kind != V2_OP_CONST && (si->block == b || !v2Dominates(fn, si->block, b))) { ok = 0; break; }
        if (si->uni < (fn->c->tg64 ? V2_UNI_WAVE : V2_UNI_SIMD32)) all_uni = 0;
        rfl_dst[nrfl] = in->dst;
        rfl_src[nrfl] = sv;
        rfl_id[nrfl] = bk->insts[k];
        nrfl++;
      }
    }
    if (!ok || nrfl == 0u) continue;
    fn->stat_wf_found++;

    // Verify `m_val` is `rem_phi && (idx_0 == vidx_0) && ...` covering ALL nrfl keys
    uint32_t saw_rem = 0u, saw_eq = 0u, ndead = 0u;
    V2Val dead_vs[16];
    int wf_diag = (getenv("XNATIVE_GPUC2_DIAG") && getenv("XNATIVE_GPUC2_DIAG")[0] == '2');
    if (!optWfParseAnd(fn, b, m_val, rem_phis, nrem, rfl_dst, rfl_src, nrfl,
                       &saw_rem, &saw_eq, dead_vs, &ndead, 16u, 0) ||
        !saw_rem || saw_eq != ((1u << nrfl) - 1u)) {
      if (wf_diag) fprintf(stderr, "  [wf b%u] bail parseAnd saw_rem=%u saw_eq=%u nrfl=%u\n", b, saw_rem, saw_eq, nrfl);
      continue;
    }

    // Verify every instruction in `b` is safe to flatten
    uint32_t smem_ids[32];
    uint32_t nsmem = 0u;
    uint32_t bad_kind = 0u;
    for (uint32_t k = 0; k < bk->ninst && ok; k++) {
      uint32_t id = bk->insts[k];
      const V2Inst *in = &fn->insts[id];
      if (in->flags & V2_F_DEAD) continue;
      switch (in->kind) {
        case V2_OP_BARRIER: case V2_OP_LDS_OP:
        case V2_OP_KILL: case V2_OP_EXPORT: case V2_OP_SET_MODE:
        case V2_OP_VFETCH: case V2_OP_SENDMSG:
        case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PERMLANE:
        case V2_OP_PIXEL_REDUCE: case V2_OP_BALLOT: case V2_OP_READLANE:
        case V2_OP_WRITELANE: case V2_OP_MBCNT: case V2_OP_WQM:
        case V2_OP_BUF_STORE: case V2_OP_BD_STORE: case V2_OP_BUF_ATOMIC:
        case V2_OP_GLOBAL_STORE: case V2_OP_GLOBAL_ATOMIC:
          ok = 0; bad_kind = in->kind; break;
        case V2_OP_ANY:
          if (in->dst != cond_v) { ok = 0; bad_kind = 100u; }
          break;
        case V2_OP_SMEM_LOAD:
          if (!all_uni) {
            if (nsmem >= 32u) { ok = 0; bad_kind = 101u; }
            else smem_ids[nsmem++] = id;
          }
          break;
        case V2_OP_BUF_LOAD: case V2_OP_BD_LOAD: case V2_OP_GLOBAL_LOAD: case V2_OP_BVH_INTERSECT:
          if (!(in->flags & V2_F_HAS_EXEC) || in->nargs == 0u ||
              optFwdGet(&of, fn->args[in->arg_off + in->nargs - 1u]) != m_val) { ok = 0; bad_kind = 102u; }
          break;
        case V2_OP_IMG_OP: {
          if (in->flags & V2_F_SIDE_FX) { ok = 0; bad_kind = 103u; break; }
          if (!(in->flags & V2_F_HAS_EXEC) || in->nargs == 0u ||
              optFwdGet(&of, fn->args[in->arg_off + in->nargs - 1u]) != m_val) { ok = 0; bad_kind = 104u; break; }
          const char *nm = fn->c->op[in->aux0].i.row->name;
          int impl = !strcmp(nm, "image_get_lod") ||
                     (!strncmp(nm, "image_sample", 12) && !strstr(nm, "_lz") && !strstr(nm, "_l") && !strstr(nm, "_d"));
          if (impl && !all_uni && !(optProvenPixel(fn) && optOwnPlace(fn, &of, b, in, rfl_dst, nrfl))) { ok = 0; bad_kind = 105u; }
          break;
        }
        default: break;
      }
    }
    if (!ok) {
      if (wf_diag) fprintf(stderr, "  [wf b%u] bail inst bad_kind=%u\n", b, bad_kind);
      continue;
    }

    // Verify every non-rem PHI in `b` is a lane-disjoint PSEL(m_val, ..., phi) merge (or invariant)!
    V2Val merge_phi[64], merge_init[64], merge_back[64];
    uint32_t nmerge = 0u;
    uint32_t bad_phi_reg = 0u, bad_phi_bk_kind = 0u;
    for (uint32_t k = 0; k < bk->nphi && ok; k++) {
      const V2Inst *phi = &fn->insts[bk->phis[k]];
      if (phi->flags & V2_F_DEAD) continue;
      int is_r = 0;
      for (uint32_t i = 0; i < nrem; i++) if (phi->dst == rem_phis[i]) is_r = 1;
      if (is_r) continue;
      if (phi->nargs != 2u || nmerge >= 64u) { ok = 0; break; }
      V2Val v_pre = V2_VAL_NONE, v_bk = V2_VAL_NONE;
      for (uint32_t a = 0; a < 2u; a++) {
        if (fn->phi_blks[phi->arg_off + a] == pre_blk) v_pre = optFwdGet(&of, fn->args[phi->arg_off + a]);
        else if (fn->phi_blks[phi->arg_off + a] == b) v_bk = optFwdGet(&of, fn->args[phi->arg_off + a]);
      }
      if (v_pre == V2_VAL_NONE || v_bk == V2_VAL_NONE) { ok = 0; break; }
      if (v_bk != phi->dst) {
        // Walk PSEL(m_val, _, old) chain back to phi->dst
        V2Val cur = v_bk;
        int matched = 0;
        for (int dep = 0; dep < 4 && cur < fn->nval; dep++) {
          const V2Inst *pi = &fn->insts[fn->def_inst[cur]];
          if (pi->kind == V2_OP_PSEL && pi->block == b && pi->nargs == 3u &&
              optFwdGet(&of, fn->args[pi->arg_off]) == m_val) {
            V2Val ov = optFwdGet(&of, fn->args[pi->arg_off + 2u]);
            if (ov == phi->dst) { matched = 1; break; }
            cur = ov;
          } else break;
        }
        if (!matched) { ok = 0; bad_phi_reg = phi->reg; bad_phi_bk_kind = fn->insts[fn->def_inst[v_bk]].kind; break; }
      }
      merge_phi[nmerge]  = phi->dst;
      merge_init[nmerge] = v_pre;
      merge_back[nmerge] = v_bk;
      nmerge++;
    }
    if (!ok) {
      if (wf_diag) fprintf(stderr, "  [wf b%u] bail phi reg=%u bk_kind=%u\n", b, bad_phi_reg, bad_phi_bk_kind);
      continue;
    }

    // External-use soundness check (when divergent, ONLY merge_back[] and rem_next may escape block `b`!)
    uint32_t bad_ext_kind = 0u, bad_ext_reg = 0u;
    if (!all_uni) {
      for (uint32_t k = 0; k < bk->nphi && ok; k++) {
        const V2Inst *phi = &fn->insts[bk->phis[k]];
        if (!(phi->flags & V2_F_DEAD) && phi->dst < fn->nval && ext_used[phi->dst]) { ok = 0; bad_ext_kind = 200u; bad_ext_reg = phi->reg; }
      }
      for (uint32_t k = 0; k < bk->ninst && ok; k++) {
        const V2Inst *in = &fn->insts[bk->insts[k]];
        if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval || !ext_used[in->dst]) continue;
        if (in->dst == rem_next) continue;
        int allowed = 0;
        for (uint32_t m = 0; m < nmerge; m++) if (in->dst == merge_back[m]) { allowed = 1; break; }
        if (!allowed) { ok = 0; bad_ext_kind = in->kind; bad_ext_reg = in->reg; }
      }
    }
    if (!ok) {
      if (wf_diag) fprintf(stderr, "  [wf b%u] bail ext kind=%u reg=%u\n", b, bad_ext_kind, bad_ext_reg);
      continue;
    }

    // CERTIFIED REWRITE!
    bk = &fn->blocks[b];

    for (uint32_t i = 0; i < nrem; i++) {
      fn->insts[fn->def_inst[rem_phis[i]]].flags |= V2_F_DEAD;
      optFwdReplace(&of, rem_phis[i], init_exec);
    }
    for (uint32_t m = 0; m < nmerge; m++) {
      fn->insts[fn->def_inst[merge_phi[m]]].flags |= V2_F_DEAD;
      optFwdReplace(&of, merge_phi[m], merge_init[m]);
    }
    for (uint32_t i = 0; i < nrfl; i++) {
      (void)rfl_id[i];
      optFwdReplace(&of, rfl_dst[i], rfl_src[i]);
    }
    (void)dead_vs; (void)ndead;
    optFwdReplace(&of, m_val, init_exec);
    optFwdReplace(&of, rem_next, false_const);
    optFwdReplace(&of, cond_v, false_const);

    // Guard flattened divergent SMEM_LOADs with `if (init_exec)` so inactive lanes never deref garbage vidx!
    bool init_const_true = false;
    int need_smem_guard = !all_uni && !(v2IsConstBool(fn, init_exec, &init_const_true) && init_const_true);
    for (uint32_t i = 0; i < nsmem; i++) {
      uint32_t sid = smem_ids[i];
      fn->insts[sid].uni = V2_UNI_DIV;
      fn->insts[sid].flags &= (uint16_t)~(V2_F_UNIFORM_OP | V2_F_CONST_SPACE);
      if (need_smem_guard && !(fn->insts[sid].flags & V2_F_HAS_EXEC)) {
        if (v2AppendArg(fn, sid, init_exec)) fn->insts[sid].flags |= V2_F_HAS_EXEC;
      }
    }

    // Rewrite block `b` CFG from self-loop to straight-line jump -> exit_blk!
    bk->nphi = 0u;
    bk->header = 0u;
    bk->is_waterfall = 1u;
    bk->nsucc = 1u;
    bk->succ[0] = exit_blk;
    bk->succ[1] = -1;
    bk->npred = 1u;
    bk->preds[0] = pre_blk;
    V2Inst *tmut = &fn->insts[term_id];
    tmut->kind = V2_OP_JUMP;
    tmut->nargs = 0u;
    tmut->aux0 = 0u;
    fn->stat_wf_elim++;
  }

  optFwdFlushAndFree(&of, fn);
  free(ext_used);
}

// Pass 5: Exact SSA float-class dataflow for sound v_mul_legacy_f32 / v_mad_legacy_f32 discharge!
// Tracks per-SSA-value (eb, fl):
//   eb <= 127 : proven finite with |x| <= 2^eb; eb == 128 : proven finite; eb == 255 : unknown.
//   fl (non-zero only when eb <= 128): VF_NZ=1 (x!=0 after FTZ), VF_NN=2 (x>=0), VF_POSN=4 (x>=2^-60).
enum { V2_VF_NZ = 1u, V2_VF_NN = 2u, V2_VF_POSN = 4u };

static void optFloatConst(uint32_t w, uint8_t *eb, uint8_t *fl) {
  *eb = 255u; *fl = 0u;
  uint32_t mag = w & 0x7fffffffu;
  uint32_t exp = mag & 0x7f800000u;
  if (exp == 0x7f800000u) return; // Inf or NaN
  if (mag == 0u) { *eb = 0u; *fl = V2_VF_NN; return; }
  // A subnormal may reach a use through a PHI in a different denorm mode.
  if (exp == 0u) { *eb = 0u; *fl = (w >> 31) ? 0u : V2_VF_NN; return; }
  int e = (int)(exp >> 23) - 127;
  *eb = (e + 1 < 0) ? 0u : (e + 1 > 127 ? 128u : (uint8_t)(e + 1));
  uint8_t f = V2_VF_NZ;
  if (!(w >> 31)) { f |= V2_VF_NN; if (e >= -60) f |= V2_VF_POSN; }
  *fl = f;
}

static void optFloatArg(const V2Func *fn, const uint8_t *veb, const uint8_t *vfl,
                        V2Val v, uint32_t mods, int idx, uint8_t *out_e, uint8_t *out_f) {
  *out_e = 255u; *out_f = 0u;
  if (v2ModSel(mods, idx) != 6) return;
  uint32_t cv = 0u;
  if (v2IsConstU32(fn, v, &cv)) {
    if (v2ModAbs(mods, idx)) cv &= 0x7fffffffu;
    if (v2ModNeg(mods, idx)) cv ^= 0x80000000u;
    optFloatConst(cv, out_e, out_f);
    return;
  }
  if (v < fn->nval) {
    uint8_t e = veb[v], f = vfl[v];
    *out_e = e;
    if (e <= 128u) {
      if (v2ModAbs(mods, idx)) f |= V2_VF_NN;
      if (v2ModNeg(mods, idx)) f &= (uint8_t)~(V2_VF_NN | V2_VF_POSN);
      *out_f = f;
    }
  }
}

static int optFloatConstPosNeg(const V2Func *fn, V2Val v, uint32_t mods, int idx) {
  if (v2ModSel(mods, idx) != 6) return 0;
  uint32_t w = 0u;
  if (!v2IsConstU32(fn, v, &w)) return 0;
  uint32_t exp = w & 0x7f800000u;
  if (exp == 0u || exp == 0x7f800000u) return 0;
  if (v2ModAbs(mods, idx)) w &= 0x7fffffffu;
  if (v2ModNeg(mods, idx)) w ^= 0x80000000u;
  return (w >> 31) ? -1 : 1;
}

static int optSameFloatArg(const V2Func *fn, V2Val a, V2Val b, uint32_t mods, int ia, int ib) {
  if (a != b || a >= fn->nval) return 0;
  if (v2ModSel(mods, ia) != 6 || v2ModSel(mods, ib) != 6) return 0;
  if (v2ModNeg(mods, ia) != v2ModNeg(mods, ib) || v2ModAbs(mods, ia) != v2ModAbs(mods, ib)) return 0;
  return 1;
}

// Ordinary float compares and legacy multiplicands ignore the sign of an
// input zero. Keep every other use (including cmp_class and bitcasts) exact.
static int optIgnoresZeroSign(const V2Inst *use, unsigned a) {
  if (a >= 2u) return 0;
  if (use->kind == V2_OP_CMP)
    return use->aux0 != V2_CMP_CLASS && (use->aux1 & 0xffu) == 'f' && v2ModSel(use->aux1 >> 8, a) == 6;
  if (use->kind == V2_OP_MUL_LEGACY || use->kind == V2_OP_MAD_LEGACY)
    return v2ModSel(use->aux1, a) == 6;
  return 0;
}

// R86-47b: how a use treats the zero sign of operand a. 0 = ignores it, 1 = observes it, 2 = passes it on only to
// the zero sign of its own result (copies, PHIs, selects, and the FP ops below, where swapping +0 and -0 in an
// operand can change the result at most in its own zero sign: add/sub, mul, fma/mad, min/max). NaN signs and
// payloads are free (CONTRACT 2a). Float-to-int conversions ignore it (+0 and -0 both convert to 0).
static int optZeroSignUse(const V2Func *fn, const V2Inst *use, unsigned a, int mul_ext) {
  if (optIgnoresZeroSign(use, a)) return 0;
  if (use->dst >= fn->nval) return 1;
  switch (use->kind) {
    case V2_OP_COPY: case V2_OP_PHI:
      return 2;
    // Another lane's value, moved as it is (proven pixel form only, so that the other forms keep their text).
    case V2_OP_DPP:
      return optProvenPixel(fn) && a == 0u ? 2 : 1;
    // A picture is read alike at +0 and -0: coordinates, layer, level, bias and gradients, every way of wrapping and filtering (counted on the GPU, 30 Dec 2026: 12 million reads, none differs).
    // Not the offset (bits), and not the number compared with, which nobody counted.
    case V2_OP_IMG_OP: {
      if (!optProvenPixel(fn) || a < 2u || a >= 2u + (use->aux1 & 0xffu) || !(use->aux1 & 0x100u) || use->aux0 >= fn->c->nop) return 1;
      const char *nm = fn->c->op[use->aux0].i.row->name;
      return !strncmp(nm, "image_sample", 12) && !strstr(nm, "_o") && !strstr(nm, "_c") ? 0 : 1;
    }
    case V2_OP_BITCAST: case V2_OP_READFIRSTLANE: case V2_OP_READLANE:
      return mul_ext ? 2 : 1;
    case V2_OP_PSEL: case V2_OP_SELECT:
      return a >= 1u ? 2 : 1;
    case V2_OP_MAD_LEGACY:
      return (a == 2u && v2ModSel(use->aux1, 2) == 6) ? 2 : 1;
    case V2_OP_VALU: {
      if (mul_ext && use->aux0 == V2_VSUB_FMA_MIX_F32 && a < 3u && ((use->aux1 >> 3) & 7u) == 0u)
        return 2;
      if (use->aux0 >= (uint32_t)V2_NVECTOR_ROWS || a >= 3u || v2ModSel(use->aux1, (int)a) != 6) return 1;
      if (((use->imm64 >> 12) & 1u) != 0u) return 1;   // SDWA destination
      const V2VectorRow *vr = &v2VectorRows[use->aux0];
      const char *nm = vr->name;
      if (mul_ext && a + 1u < strlen(vr->type) && vr->type[a + 1u] == 'f' && v2ModAbs(use->aux1, (int)a))
        return 0; // |+0.0f| == |-0.0f| == +0.0f bit-identically
      if (mul_ext && a <= 1u && use->nargs >= 2u &&
          !v2ModNeg(use->aux1, 0) && !v2ModAbs(use->aux1, 0) && !v2ModNeg(use->aux1, 1) && !v2ModAbs(use->aux1, 1) &&
          v2ModSel(use->aux1, 0) == 6 && v2ModSel(use->aux1, 1) == 6) {
        uint32_t oc = 0u;
        if (v2IsConstU32(fn, fn->args[use->arg_off + (1u - a)], &oc)) {
          if (!strcmp(nm, "v_and_b32") && oc == 0x7fffffffu) return 0; // clears sign bit
          if (!strcmp(nm, "v_or_b32") && oc == 0x80000000u) return 0;  // sets sign bit
          if (!strcmp(nm, "v_xor_b32") && oc == 0x80000000u) return 2; // flips sign bit only
        }
      }
      if (a == 0u && (!strcmp(nm, "v_cvt_i32_f32") || !strcmp(nm, "v_cvt_u32_f32") ||
                      !strcmp(nm, "v_cvt_flr_i32_f32") || !strcmp(nm, "v_cvt_rpi_i32_f32"))) return 0;
      if (mul_ext && a == 0u && (!strcmp(nm, "v_cos_f32") || !strcmp(nm, "v_exp_f32"))) return 0;
      if (a == 0u && !strcmp(nm, "v_mov_b32")) return 2;
      if (mul_ext && a == 0u && (!strcmp(nm, "v_floor_f32") || !strcmp(nm, "v_ceil_f32") ||
                                 !strcmp(nm, "v_trunc_f32") || !strcmp(nm, "v_rndne_f32") ||
                                 !strcmp(nm, "v_fract_f32") || !strcmp(nm, "v_sqrt_f32") ||
                                 !strcmp(nm, "v_sin_f32"))) return 2;
      if (a <= 1u && (!strcmp(nm, "v_cndmask_b32") || !strcmp(nm, "v_add_f32") || !strcmp(nm, "v_sub_f32") ||
                      !strcmp(nm, "v_subrev_f32") || !strcmp(nm, "v_mul_f32") || !strcmp(nm, "v_min_f32") ||
                      !strcmp(nm, "v_max_f32"))) return 2;
      if (!strcmp(nm, "v_fma_f32") || !strcmp(nm, "v_mad_f32") || !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") ||
          (mul_ext && (!strcmp(nm, "v_fmaak_f32") || !strcmp(nm, "v_madak_f32") ||
                       !strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32") ||
                       !strcmp(nm, "v_min3_f32") || !strcmp(nm, "v_max3_f32") || !strcmp(nm, "v_med3_f32"))))
        return 2;
      return 1;
    }
    default:
      return 1;
  }
}

static void optMulLegacyEx(V2Func *fn, const BindPlan *bp, const VariantProof *vp) {
  if (!fn->c->fastMath || fn->stat_mulleg_in == 0u || fn->nval == 0u) return;
  const int mul_ext = !(shaderGpucR69OffMask() & V2_R69_MUL_LEGACY_EXT);
  uint8_t *veb = (uint8_t *)malloc(fn->nval);
  uint8_t *vfl = (uint8_t *)calloc(fn->nval, 1u);
  uint8_t *vinit = (uint8_t *)calloc(fn->nval, 1u);
  uint8_t *phi_hits = (uint8_t *)calloc(fn->ninst ? fn->ninst : 1u, 1u);
  uint8_t *img_norm = mul_ext ? (uint8_t *)calloc(fn->ninst ? fn->ninst : 1u, 1u) : NULL;
  if (!veb || !vfl || !vinit || !phi_hits || (mul_ext && !img_norm)) {
    free(veb); free(vfl); free(vinit); free(phi_hits); free(img_norm); return;
  }
  memset(veb, 255, fn->nval);

  // R86-69: Seed UNORM/SNORM texture finiteness on V2_OP_IMG_OP reads (1 = UNORM [0,1], 2 = SNORM [-1,1]).
  // Comparison samples/gathers (_c) always return finite [0, 1] regardless of texture format.
  if (mul_ext) {
    int have_norm_vp = bp && vp && vp->specialize == VARIANT_MSC_SLOT_CLASSES &&
      (vp->unorm_view_mask[0] || vp->unorm_view_mask[1] || vp->unorm_view_mask[2] || vp->unorm_view_mask[3] ||
       vp->snorm_view_mask[0] || vp->snorm_view_mask[1] || vp->snorm_view_mask[2] || vp->snorm_view_mask[3]);
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_IMG_OP || in->aux0 >= fn->c->nop || in->nargs < 1u) continue;
      const Inst *iinst = &fn->c->op[in->aux0].i;
      if (instField(iinst, 63, 1) || instField(iinst, 21, 1) || instField(iinst, 22, 1)) continue; // d16 / tfe / lwe
      const char *nm = iinst->row->name;
      int is_cmp_sample = (!strncmp(nm, "image_sample_c", 14) || !strncmp(nm, "image_gather4_c", 15));
      if (is_cmp_sample) {
        img_norm[i] = 1u;
        continue;
      }
      if (!have_norm_vp) continue;
      int is_rd = !strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip") ||
                  !strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_gather4", 13);
      if (!is_rd) continue;
      V2Val vv = fn->args[in->arg_off];
      if (vv >= fn->nval) continue;
      uint32_t vdef = fn->def_inst[vv];
      if (vdef >= fn->ninst) continue;
      for (uint32_t u = 0; u < bp->nuses; u++) {
        const BindUse *bu = &bp->uses[u];
        if (bu->effect_id == vdef && bu->opcode_class == BIND_OP_VIEW && bu->slot < VARIANT_MAX_SLOTS) {
          if (vproofBit(vp->unorm_view_mask, bu->slot)) img_norm[i] = 1u;
          else if (vproofBit(vp->snorm_view_mask, bu->slot)) img_norm[i] = 2u;
          break;
        }
      }
    }
  }

  // Initialize constants immediately so PHI arm 0 is always ready on pass 1
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval) continue;
    if (in->kind == V2_OP_CONST && in->type == V2_T_U32) {
      optFloatConst((uint32_t)in->imm64, &veb[in->dst], &vfl[in->dst]);
      vinit[in->dst] = 1u;
    } else if (in->kind == V2_OP_PARAM) {
      vinit[in->dst] = 1u;
    }
  }

  int flt_max = (int)fn->nrpo + 32;
  if (flt_max < 64) flt_max = 64;
  int flt_conv = 0;
  for (int iter = 0; iter < flt_max; iter++) {
    int chg = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        uint32_t id = bk->phis[k];
        const V2Inst *in = &fn->insts[id];
        if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval || in->type != V2_T_U32) continue;
        uint8_t ne = 0u, nf = V2_VF_NZ | V2_VF_NN | V2_VF_POSN;
        int any_arm = 0;
        for (uint32_t a = 0; a < in->nargs; a++) {
          V2Val av = fn->args[in->arg_off + a];
          if (av >= fn->nval) { ne = 255u; nf = 0u; any_arm = 1; break; }
          if (av == in->dst) continue;
          if (!vinit[av]) continue;
          if (!any_arm) { ne = veb[av]; nf = vfl[av]; any_arm = 1; }
          else {
            if (veb[av] > ne) ne = veb[av];
            nf = (ne <= 128u) ? (uint8_t)(nf & vfl[av]) : 0u;
          }
        }
        if (!any_arm) { ne = 255u; nf = 0u; }
        if (!vinit[in->dst]) {
          veb[in->dst] = ne; vfl[in->dst] = nf; vinit[in->dst] = 1u; chg = 1;
        } else if (ne != veb[in->dst] || nf != vfl[in->dst]) {
          if (++phi_hits[id] >= 2u) { ne = 255u; nf = 0u; }
          if (ne != veb[in->dst] || nf != vfl[in->dst]) {
            veb[in->dst] = ne; vfl[in->dst] = nf; chg = 1;
          }
        }
      }
      for (uint32_t k = 0; k < bk->ninst; k++) {
        uint32_t id = bk->insts[k];
        const V2Inst *in = &fn->insts[id];
        if ((in->flags & V2_F_DEAD) || in->dst >= fn->nval) continue;
        if (in->kind == V2_OP_CONST || in->kind == V2_OP_PARAM) continue;
        uint8_t ne = 255u, nf = 0u;
        if (in->type == V2_T_U32) {
          if (mul_ext && in->kind == V2_OP_IMG_OP && img_norm[id] != 0u) {
            ne = 0u;
            nf = (img_norm[id] == 1u) ? V2_VF_NN : 0u;
          } else if (mul_ext && in->kind == V2_OP_RESULT_PART && in->nargs >= 1u) {
            V2Val av = fn->args[in->arg_off];
            if (av < fn->nval && fn->def_inst[av] < fn->ninst &&
                fn->insts[fn->def_inst[av]].kind == V2_OP_IMG_OP && img_norm[fn->def_inst[av]] != 0u && vinit[av]) {
              ne = veb[av]; nf = vfl[av];
            }
          } else if ((in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST ||
                      in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) && in->nargs >= 1u) {
            V2Val av = fn->args[in->arg_off];
            if (av < fn->nval && vinit[av]) { ne = veb[av]; nf = vfl[av]; }
          } else if ((in->kind == V2_OP_SELECT || in->kind == V2_OP_PSEL) && in->nargs >= 3u) {
            V2Val a1 = fn->args[in->arg_off + 1u], a2 = fn->args[in->arg_off + 2u];
            if (a1 < fn->nval && a2 < fn->nval && vinit[a1] && vinit[a2]) {
              ne = veb[a1] > veb[a2] ? veb[a1] : veb[a2];
              nf = ne <= 128u ? (uint8_t)(vfl[a1] & vfl[a2]) : 0u;
            }
          } else if ((in->kind == V2_OP_VALU || in->kind == V2_OP_MUL_LEGACY || in->kind == V2_OP_MAD_LEGACY) &&
                     in->aux0 < (uint32_t)V2_NVECTOR_ROWS) {
            int is_sdwa = ((in->imm64 >> 12) & 1u) != 0u;
            unsigned dstSel = (unsigned)(in->imm64 & 0xfu);
            const V2VectorRow *vr = &v2VectorRows[in->aux0];
            char rt = vr->type[0];
            int ok_dst = !(is_sdwa && dstSel != 6u) && (rt == 'f' || rt == 'u' || rt == 'b');
            if (ok_dst) {
              uint32_t mods = in->aux1;
              unsigned n = (unsigned)strlen(vr->type) - 1u;
              uint8_t eb[4] = {255u, 255u, 255u, 255u}, fl[4] = {0u, 0u, 0u, 0u};
              for (unsigned ai = 0; ai < n && ai < 3u && ai < in->nargs; ai++)
                optFloatArg(fn, veb, vfl, fn->args[in->arg_off + ai], mods, (int)ai, &eb[ai], &fl[ai]);
              const char *nm = vr->name;
              if (!strcmp(nm, "v_mov_b32")) {
                ne = eb[0]; nf = fl[0];
              } else if (!strcmp(nm, "v_and_b32") || !strcmp(nm, "v_xor_b32") || !strcmp(nm, "v_or_b32")) {
                if (v2ModSel(mods, 0) == 6 && v2ModSel(mods, 1) == 6 &&
                    !v2ModNeg(mods, 0) && !v2ModAbs(mods, 0) && !v2ModNeg(mods, 1) && !v2ModAbs(mods, 1) && in->nargs >= 2u) {
                  uint32_t c0 = 0u, c1 = 0u;
                  int ok0 = v2IsConstU32(fn, fn->args[in->arg_off], &c0);
                  int ok1 = v2IsConstU32(fn, fn->args[in->arg_off + 1u], &c1);
                  if (!strcmp(nm, "v_and_b32")) {
                    if ((ok0 && c0 == 0u) || (ok1 && c1 == 0u)) { ne = 0u; nf = V2_VF_NN; }
                    else if (ok0 && c0 == 0x7fffffffu) { ne = eb[1]; nf = eb[1] <= 128u ? (uint8_t)(fl[1] | V2_VF_NN) : 0u; }
                    else if (ok1 && c1 == 0x7fffffffu) { ne = eb[0]; nf = eb[0] <= 128u ? (uint8_t)(fl[0] | V2_VF_NN) : 0u; }
                  } else {
                    if (ok0 && c0 == 0x80000000u) { ne = eb[1]; nf = eb[1] <= 128u ? (uint8_t)(fl[1] & V2_VF_NZ) : 0u; }
                    else if (ok1 && c1 == 0x80000000u) { ne = eb[0]; nf = eb[0] <= 128u ? (uint8_t)(fl[0] & V2_VF_NZ) : 0u; }
                  }
                }
              } else if (!strcmp(nm, "v_cndmask_b32")) {
                ne = eb[0] > eb[1] ? eb[0] : eb[1];
                nf = ne <= 128u ? (uint8_t)(fl[0] & fl[1]) : 0u;
              } else if (!strncmp(nm, "v_cvt_f32_ubyte", 15)) {
                ne = 8u; nf = V2_VF_NN;
              } else if (!strcmp(nm, "v_cvt_f32_u16")) {
                ne = 16u; nf = V2_VF_NN;
              } else if (!strcmp(nm, "v_cvt_f32_i16")) {
                ne = 16u;
              } else if (!strcmp(nm, "v_cvt_f32_u32")) {
                ne = 32u; nf = V2_VF_NN;
              } else if (!strcmp(nm, "v_cvt_f32_i32")) {
                ne = 32u;
              } else if (!strcmp(nm, "v_add_f32") || !strcmp(nm, "v_sub_f32") || !strcmp(nm, "v_subrev_f32")) {
                uint8_t m = eb[0] > eb[1] ? eb[0] : eb[1];
                if (m <= 126u) {
                  ne = (uint8_t)(m + 1u);
                  if (!strcmp(nm, "v_add_f32") && (fl[0] & V2_VF_NN) && (fl[1] & V2_VF_NN)) {
                    nf = V2_VF_NN;
                    if ((fl[0] & V2_VF_POSN) || (fl[1] & V2_VF_POSN)) nf |= V2_VF_POSN | V2_VF_NZ;
                  }
                }
              } else if (!strcmp(nm, "v_mul_f32") || !strcmp(nm, "v_mul_legacy_f32")) {
                if (eb[0] <= 127u && eb[1] <= 127u && (unsigned)eb[0] + (unsigned)eb[1] <= 127u) {
                  ne = (uint8_t)(eb[0] + eb[1]);
                  int sq = (in->nargs >= 2u) && optSameFloatArg(fn, fn->args[in->arg_off], fn->args[in->arg_off + 1u], mods, 0, 1);
                  if (sq || ((fl[0] & V2_VF_NN) && (fl[1] & V2_VF_NN))) nf = V2_VF_NN;
                }
              } else if (!strcmp(nm, "v_fma_f32") || !strcmp(nm, "v_mad_f32") || !strcmp(nm, "v_mad_legacy_f32") ||
                         !strcmp(nm, "v_fmaak_f32") || !strcmp(nm, "v_madak_f32") ||
                         !strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32") ||
                         !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") || !strcmp(nm, "v_mac_legacy_f32")) {
                int mk = !strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32");
                int mac = !strcmp(nm, "v_fmac_f32") || !strcmp(nm, "v_mac_f32") || !strcmp(nm, "v_mac_legacy_f32");
                int m1i = mk ? 2 : 1;
                uint8_t em0 = eb[0], em1 = eb[m1i], fm0 = fl[0], fm1 = fl[m1i];
                uint8_t eadd = 255u, fadd = 0u;
                if (mk) { eadd = eb[1]; fadd = fl[1]; }
                else if (mac && in->nargs > n) {
                  V2Val ov = fn->args[in->arg_off + n];
                  if (ov < fn->nval && vinit[ov]) { eadd = veb[ov]; fadd = vfl[ov]; }
                } else { eadd = eb[2]; fadd = fl[2]; }
                uint8_t pe = (em0 <= 127u && em1 <= 127u && (unsigned)em0 + (unsigned)em1 <= 126u) ? (uint8_t)(em0 + em1) : 255u;
                uint8_t m = pe > eadd ? pe : eadd;
                if (m <= 126u) {
                  ne = (uint8_t)(m + 1u);
                  int sq = ((unsigned)m1i < in->nargs) && optSameFloatArg(fn, fn->args[in->arg_off], fn->args[in->arg_off + (unsigned)m1i], mods, 0, m1i);
                  int pnn = sq || ((fm0 & V2_VF_NN) && (fm1 & V2_VF_NN));
                  if (pnn && (fadd & V2_VF_NN)) {
                    nf = V2_VF_NN;
                    if (fadd & V2_VF_POSN) nf |= V2_VF_POSN | V2_VF_NZ;
                  }
                }
              } else if (!strcmp(nm, "v_min_f32") || !strcmp(nm, "v_max_f32")) {
                if (eb[0] <= 128u && eb[1] <= 128u) {
                  int isMax = !strcmp(nm, "v_max_f32");
                  if (!isMax && (fl[0] & V2_VF_NN) && (fl[1] & V2_VF_NN)) {
                    ne = eb[0] < eb[1] ? eb[0] : eb[1];
                    nf = (uint8_t)(fl[0] & fl[1]);
                  } else {
                    ne = eb[0] > eb[1] ? eb[0] : eb[1];
                    nf = isMax ? (uint8_t)((fl[0] & fl[1]) | ((fl[0] | fl[1]) & (V2_VF_NN | V2_VF_POSN)))
                               : (uint8_t)(fl[0] & fl[1]);
                    if (isMax && (nf & V2_VF_POSN)) nf |= V2_VF_NZ | V2_VF_NN;
                  }
                  int want = isMax ? 1 : -1;
                  if (in->nargs >= 2u &&
                      (optFloatConstPosNeg(fn, fn->args[in->arg_off], mods, 0) == want ||
                       optFloatConstPosNeg(fn, fn->args[in->arg_off + 1u], mods, 1) == want)) {
                    nf |= V2_VF_NZ;
                    if (isMax) nf |= V2_VF_NN;
                  }
                }
              } else if (!strcmp(nm, "v_min3_f32") || !strcmp(nm, "v_max3_f32") || !strcmp(nm, "v_med3_f32")) {
                if (!strcmp(nm, "v_med3_f32")) {
                  int fin_cnt = (eb[0] <= 128u) + (eb[1] <= 128u) + (eb[2] <= 128u);
                  if (fin_cnt == 3) {
                    uint8_t hi = eb[0] > eb[1] ? eb[0] : eb[1], lo = eb[0] > eb[1] ? eb[1] : eb[0];
                    ne = eb[2] > hi ? hi : (eb[2] > lo ? eb[2] : lo);
                    int nnCnt = ((fl[0] & V2_VF_NN) != 0) + ((fl[1] & V2_VF_NN) != 0) + ((fl[2] & V2_VF_NN) != 0);
                    int posCnt = ((fl[0] & V2_VF_POSN) != 0) + ((fl[1] & V2_VF_POSN) != 0) + ((fl[2] & V2_VF_POSN) != 0);
                    nf = (uint8_t)(fl[0] & fl[1] & fl[2]);
                    if (nnCnt >= 2) nf |= V2_VF_NN;
                    if (posCnt >= 2) nf |= V2_VF_POSN | V2_VF_NZ | V2_VF_NN;
                  } else if (fin_cnt == 2) {
                    // Two finite operands clamp ±Inf/NaN into [lo, hi] -> finite!
                    uint8_t fm = 0u;
                    int nnCnt = 0, posCnt = 0;
                    for (int t = 0; t < 3; t++) {
                      if (eb[t] <= 128u) {
                        if (eb[t] > fm) fm = eb[t];
                        if (fl[t] & V2_VF_NN) nnCnt++;
                        if (fl[t] & V2_VF_POSN) posCnt++;
                      }
                    }
                    ne = fm;
                    if (nnCnt == 2) nf |= V2_VF_NN;
                    if (posCnt == 2) nf |= V2_VF_POSN | V2_VF_NZ | V2_VF_NN;
                  }
                } else if (eb[0] <= 128u && eb[1] <= 128u && eb[2] <= 128u) {
                  uint8_t m = eb[0] > eb[1] ? eb[0] : eb[1];
                  ne = m > eb[2] ? m : eb[2];
                  nf = (uint8_t)(fl[0] & fl[1] & fl[2]);
                  if (!strcmp(nm, "v_max3_f32")) {
                    nf |= (uint8_t)((fl[0] | fl[1] | fl[2]) & (V2_VF_NN | V2_VF_POSN));
                    if (nf & V2_VF_POSN) nf |= V2_VF_NZ | V2_VF_NN;
                  }
                }
              } else if (!strcmp(nm, "v_sin_f32") || !strcmp(nm, "v_cos_f32")) {
                if (eb[0] <= 128u) ne = 0u;
              } else if (!strcmp(nm, "v_fract_f32")) {
                if (eb[0] <= 128u) { ne = 0u; nf = V2_VF_NN; }
              } else if (!strcmp(nm, "v_trunc_f32")) {
                if (eb[0] <= 128u) { ne = eb[0]; nf = (uint8_t)(fl[0] & V2_VF_NN); }
              } else if (!strcmp(nm, "v_floor_f32") || !strcmp(nm, "v_ceil_f32") || !strcmp(nm, "v_rndne_f32")) {
                if (eb[0] <= 126u) { ne = (uint8_t)(eb[0] + 1u); nf = (uint8_t)(fl[0] & V2_VF_NN); }
              } else if (!strcmp(nm, "v_sqrt_f32")) {
                if (eb[0] <= 128u && (fl[0] & V2_VF_NN)) {
                  ne = eb[0] <= 127u ? (uint8_t)((eb[0] + 1u) / 2u) : 64u;
                  nf = (uint8_t)(V2_VF_NN | ((fl[0] & V2_VF_POSN) ? (V2_VF_POSN | V2_VF_NZ) : 0u));
                }
              } else if (!strcmp(nm, "v_rcp_f32") || !strcmp(nm, "v_rcp_iflag_f32")) {
                if (eb[0] <= 128u && (fl[0] & V2_VF_POSN)) {
                  ne = 60u;
                  nf = (uint8_t)(V2_VF_NN | (eb[0] <= 60u ? (V2_VF_POSN | V2_VF_NZ) : (eb[0] <= 125u ? V2_VF_NZ : 0u)));
                }
              } else if (!strcmp(nm, "v_rsq_f32")) {
                if (eb[0] <= 128u && (fl[0] & V2_VF_POSN)) {
                  ne = 30u;
                  nf = (uint8_t)(V2_VF_NN | V2_VF_NZ | (eb[0] <= 120u ? V2_VF_POSN : 0u));
                }
              } else if (!strcmp(nm, "v_exp_f32")) {
                if (eb[0] <= 6u) {
                  ne = (uint8_t)(1u << eb[0]);
                  nf = (uint8_t)(V2_VF_NN | V2_VF_NZ | (eb[0] <= 5u ? V2_VF_POSN : 0u));
                }
              } else if (!strcmp(nm, "v_log_f32")) {
                if (eb[0] <= 128u && (fl[0] & V2_VF_POSN)) { ne = 7u; nf = 0u; }
              }
              if (rt == 'f') {
                unsigned omod = (in->flags & V2_F_OMOD_MASK) >> V2_F_OMOD_SHIFT;
                if (omod == 1u) { ne = ne <= 126u ? (uint8_t)(ne + 1u) : 255u; if (ne > 128u) nf = 0u; }
                else if (omod == 2u) { ne = ne <= 125u ? (uint8_t)(ne + 2u) : 255u; if (ne > 128u) nf = 0u; }
                else if (omod == 3u) { nf &= V2_VF_NN; }
                if (in->flags & V2_F_CLAMP) {
                  // g_sat / saturate ALWAYS returns finite [0.0f, 1.0f] even on NaN/±Inf!
                  uint8_t was_pos = (ne <= 128u && (nf & V2_VF_POSN)) ? (V2_VF_POSN | V2_VF_NZ) : 0u;
                  ne = 0u;
                  nf = (uint8_t)(V2_VF_NN | was_pos);
                }
              }
            }
          } else if (in->kind == V2_OP_VALU && in->aux0 == V2_VSUB_FMA_MIX_F32 && in->nargs >= 3u) {
            unsigned selHi = (in->aux1 >> 3) & 7u, neg = (in->aux1 >> 6) & 7u, negHi = (in->aux1 >> 9) & 7u;
            if (selHi == 0u) {
              uint8_t eb[3] = {255u, 255u, 255u}, fl[3] = {0u, 0u, 0u};
              for (int ai = 0; ai < 3; ai++) {
                uint32_t m = 6u << (ai * 6 + 3);
                if ((neg >> ai) & 1u)   m |= 1u << (ai * 6);
                if ((negHi >> ai) & 1u) m |= 1u << (ai * 6 + 1);
                optFloatArg(fn, veb, vfl, fn->args[in->arg_off + (unsigned)ai], m, ai, &eb[ai], &fl[ai]);
              }
              uint8_t pe = (eb[0] <= 127u && eb[1] <= 127u && (unsigned)eb[0] + (unsigned)eb[1] <= 126u)
                           ? (uint8_t)(eb[0] + eb[1]) : 255u;
              uint8_t m = pe > eb[2] ? pe : eb[2];
              if (m <= 126u) {
                ne = (uint8_t)(m + 1u);
                if ((fl[0] & V2_VF_NN) && (fl[1] & V2_VF_NN) && (fl[2] & V2_VF_NN)) {
                  nf = V2_VF_NN;
                  if (fl[2] & V2_VF_POSN) nf |= V2_VF_POSN | V2_VF_NZ;
                }
              }
            }
            unsigned omod = (in->flags & V2_F_OMOD_MASK) >> V2_F_OMOD_SHIFT;
            if (omod == 1u) { ne = ne <= 126u ? (uint8_t)(ne + 1u) : 255u; if (ne > 128u) nf = 0u; }
            else if (omod == 2u) { ne = ne <= 125u ? (uint8_t)(ne + 2u) : 255u; if (ne > 128u) nf = 0u; }
            else if (omod == 3u) { nf &= V2_VF_NN; }
            if (in->flags & V2_F_CLAMP) {
              uint8_t was_pos = (ne <= 128u && (nf & V2_VF_POSN)) ? (V2_VF_POSN | V2_VF_NZ) : 0u;
              ne = 0u;
              nf = (uint8_t)(V2_VF_NN | was_pos);
            }
          }
          if (ne > 128u) nf = 0u;
        }
        if (!vinit[in->dst] || ne != veb[in->dst] || nf != vfl[in->dst]) {
          veb[in->dst] = ne; vfl[in->dst] = nf; vinit[in->dst] = 1u; chg = 1;
        }
      }
    }
    if (!chg) { flt_conv = 1; break; }
  }
  if (!flt_conv) {
    for (uint32_t v = 0; v < fn->nval; v++) { veb[v] = 255u; vfl[v] = 0u; }
  }

  // Reuse the initialization bitmap after the float classes have converged.
  // R86-47b: sign_used is a backward fixpoint. A value's zero sign is used if some use observes it, or passes it
  // on (optZeroSignUse == 2) to a result whose zero sign is used. Monotone (bits only go 0 -> 1), so it converges.
  uint8_t *sign_used = vinit;
  memset(sign_used, 0, fn->nval);
  for (int iter = 0, chg = 1; chg && iter < 1024; iter++) {
    chg = 0;
    for (uint32_t i = fn->ninst; i-- > 0u;) {
      const V2Inst *use = &fn->insts[i];
      if (use->flags & V2_F_DEAD) continue;
      for (unsigned a = 0; a < use->nargs; a++) {
        V2Val v = fn->args[use->arg_off + a];
        if (v >= fn->nval || sign_used[v]) continue;
        int k = optZeroSignUse(fn, use, a, mul_ext);
        if (k == 1 || (k == 2 && sign_used[use->dst])) { sign_used[v] = 1u; chg = 1; }
      }
    }
    if (chg && iter == 1023) memset(sign_used, 1, fn->nval);
  }

  // Stamp discharge mode in imm64[17:16]: 1=g_mul/g_mad, 2=g_mulleg_f1(a,b), 3=g_mulleg_f1(b,a)
  fn->stat_mulleg_elim = 0u;
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if ((in->flags & V2_F_DEAD) || (in->kind != V2_OP_MUL_LEGACY && in->kind != V2_OP_MAD_LEGACY)) continue;
      if (in->nargs < 2u) continue;
      uint32_t mods = in->aux1;
      uint8_t e0 = 255u, f0 = 0u, e1 = 255u, f1 = 0u;
      optFloatArg(fn, veb, vfl, fn->args[in->arg_off], mods, 0, &e0, &f0);
      optFloatArg(fn, veb, vfl, fn->args[in->arg_off + 1u], mods, 1, &e1, &f1);
      int same = optSameFloatArg(fn, fn->args[in->arg_off], fn->args[in->arg_off + 1u], mods, 0, 1);
      // A finite partner excludes 0 * Inf/NaN, but can still produce -0.
      // For MAD, adding a nonzero operand hides the product's zero sign.
      int ignore_sign = in->dst < fn->nval && !sign_used[in->dst];
      if (in->kind == V2_OP_MAD_LEGACY && in->nargs >= 3u) {
        uint8_t ec, fc;
        optFloatArg(fn, veb, vfl, fn->args[in->arg_off + 2u], mods, 2, &ec, &fc);
        if (fc & V2_VF_NZ) ignore_sign = 1;
      }
      // Skip a zero test only when its operand cannot be zero, or when
      // its partner is finite and the sign is immaterial. A square of
      // identical modified inputs always has positive sign at zero.
      int skip_a = (f0 & V2_VF_NZ) || (ignore_sign && e1 <= 128u);
      int skip_b = (f1 & V2_VF_NZ) || (ignore_sign && e0 <= 128u);
      uint64_t ml = 0ull;
      if (same || (skip_a && skip_b)) {
        ml = 1ull;
        fn->stat_mulleg_elim++;
      } else if (skip_b) {
        ml = 2ull;
      } else if (skip_a) {
        ml = 3ull;
      }
      in->imm64 = (in->imm64 & ~(3ull << 16)) | (ml << 16);
    }
  }
  free(veb); free(vfl); free(vinit); free(phi_hits); free(img_norm);
}

static void optMulLegacy(V2Func *fn) {
  optMulLegacyEx(fn, NULL, NULL);
}

void gpuc2ReoptMulLegacy(V2Func *fn, const BindPlan *bp, const VariantProof *vp) {
  if (!fn || !bp || !vp || vp->specialize != VARIANT_MSC_SLOT_CLASSES) return;
  if (shaderGpucR69OffMask() & V2_R69_MUL_LEGACY_EXT) return;
  if (fn->stat_mulleg_in == 0u) return;
  if (!(vp->unorm_view_mask[0] || vp->unorm_view_mask[1] || vp->unorm_view_mask[2] || vp->unorm_view_mask[3] ||
        vp->snorm_view_mask[0] || vp->snorm_view_mask[1] || vp->snorm_view_mask[2] || vp->snorm_view_mask[3]))
    return;
  optMulLegacyEx(fn, bp, vp);
}

// Phase C2: tg64 Wave64 exchange minimization (hoist BALLOT into dominating ANY, dominator CSE on
// BALLOT/ANY, ANY-from-BALLOT, and intra-block SSA scheduling to cluster independent tg64 exchanges).
static inline uint64_t optMaskKey(const V2Func *fn, V2Val mv) {
  if (mv < fn->nval && fn->val_bdd && fn->val_bdd[mv] != BDD_NONE) return (uint64_t)fn->val_bdd[mv];
  return (1ull << 32) | (uint64_t)mv;
}

static int optIsPureSchedOp(const V2Inst *in) {
  if (in->flags & V2_F_SIDE_FX) return 0;
  switch (in->kind) {
    case V2_OP_CONST: case V2_OP_COPY: case V2_OP_BITCAST:
    case V2_OP_PACK2: case V2_OP_EXTRACT_LO: case V2_OP_EXTRACT_HI:
    case V2_OP_BOOL_NOT: case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR:
    case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR:
    case V2_OP_CMP: case V2_OP_SELECT: case V2_OP_PSEL:
    case V2_OP_SALU: case V2_OP_VALU: case V2_OP_MUL_LEGACY: case V2_OP_MAD_LEGACY:
    case V2_OP_CARRY_ADD: case V2_OP_CARRY_SUB: case V2_OP_CARRY_OUT:
    case V2_OP_MASK_BIT: case V2_OP_MBCNT: case V2_OP_WRITELANE:
    case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PERMLANE:
      return 1;
    case V2_OP_PIXEL_REDUCE:
      return (in->aux0 & 0x100u) == 0u;
    default:
      return 0;
  }
}

// R86-47a: a CONST of type ty and value imm that dominates every use in the function, for rewrites that create new
// uses anywhere (including block 0 itself). Reuses a live CONST of block 0 and moves it to the front of block 0, or
// emits one there (v2ConstU32/U64 append it before block 0's terminator, which can follow a new use in block 0: the
// post-opt "b0 inst N uses later intra-block def N"). A CONST has no operands, so moving it earlier within block 0
// is always valid. Returns the value (V2_VAL_NONE on oom); *front_shift = 1 when an instruction was put at index 0
// of block 0, so a caller walking block 0 by index must advance its indices by one.
static V2Val optEntryConst(V2Func *fn, V2Type ty, uint64_t imm, int *front_shift) {
  *front_shift = 0;
  if (fn->oom || fn->nblock == 0u) return V2_VAL_NONE;
  V2Block *b0 = &fn->blocks[0];
  uint32_t at = UINT32_MAX;
  for (uint32_t k = 0; k < b0->ninst; k++) {
    const V2Inst *ci = &fn->insts[b0->insts[k]];
    if (!(ci->flags & V2_F_DEAD) && ci->kind == V2_OP_CONST && ci->type == (uint8_t)ty && ci->imm64 == imm && ci->nargs == 0u &&
        ci->dst != V2_VAL_NONE) { at = k; break; }
  }
  if (at == UINT32_MAX) {
    V2Val v = (ty == V2_T_U64) ? v2ConstU64(fn, 0u, imm) : v2ConstU32(fn, 0u, (uint32_t)imm);
    if (fn->oom || v == V2_VAL_NONE) return V2_VAL_NONE;
    b0 = &fn->blocks[0];
    uint32_t id = fn->def_inst[v];
    for (uint32_t k = 0; k < b0->ninst; k++) if (b0->insts[k] == id) { at = k; break; }
    if (at == UINT32_MAX) { fn->oom = 1; return V2_VAL_NONE; }
  }
  uint32_t id = b0->insts[at];
  if (at > 0u) {
    for (uint32_t k = at; k > 0u; k--) b0->insts[k] = b0->insts[k - 1u];
    b0->insts[0] = id;
    *front_shift = 1;
  }
  return fn->insts[id].dst;
}

static int optIsTg64Exch(const V2Inst *in) {
  if (in->flags & V2_F_DEAD) return 0;
  if (in->kind == V2_OP_BALLOT && in->type == V2_T_U64) return 1;
  if (in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) return 1;
  if (in->kind == V2_OP_ANY && in->aux0 == 0u) return 1;
  return 0;
}

static void optTg64ExchangeMin(V2Func *fn) {
  if (!fn || fn->oom || fn->nrpo == 0u) return;

  // Step A: In Wave64/tg64, if a live BALLOT64(m) is dominated (within 4 idom hops) by ANY(m),
  // hoist BALLOT64(m) right before ANY(m) and rewrite ANY(m) to (ballot != 0ul) — 2 barriers -> 1!
  if (fn->wave64) {
    V2Val z64 = V2_VAL_NONE;
    for (uint32_t ri = 0; ri < fn->nrpo && !fn->oom; ri++) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->ninst && !fn->oom; k++) {
        uint32_t bid = bk->insts[k];
        const V2Inst *bi = &fn->insts[bid];
        if ((bi->flags & V2_F_DEAD) || bi->kind != V2_OP_BALLOT || bi->type != V2_T_U64 || bi->nargs != 1u) continue;
        uint64_t mkey = optMaskKey(fn, fn->args[bi->arg_off]);
        int32_t cur = (int32_t)b;
        for (int hops = 0; hops < 5 && cur >= 0; hops++) {
          V2Block *abk = &fn->blocks[cur];
          int found = 0;
          for (uint32_t j = 0; j < abk->ninst; j++) {
            uint32_t aid = abk->insts[j];
            if (aid == bid) break;
            V2Inst *ai = &fn->insts[aid];
            if ((ai->flags & V2_F_DEAD) || ai->kind != V2_OP_ANY || ai->aux0 != 0u || ai->nargs != 1u) continue;
            if (optMaskKey(fn, fn->args[ai->arg_off]) != mkey) continue;
            V2Val m_any = fn->args[ai->arg_off];
            if (z64 == V2_VAL_NONE) {
              int sh = 0;
              z64 = optEntryConst(fn, V2_T_U64, 0ull, &sh);
              if (fn->oom || z64 == V2_VAL_NONE) break;
              // The zero went to the front of block 0: positions in block 0 moved up by one.
              if (sh && cur == 0) j++;
              if (sh && b == 0u) k++;
            }
            uint32_t qid = v2EmitInst(fn, (uint32_t)cur, UINT32_MAX, V2_OP_BALLOT, V2_T_U64, V2_F_UNIFORM_OP, 0u, &m_any, 1u);
            if (qid == UINT32_MAX || fn->oom) break;
            fn->insts[qid].uni = V2_UNI_WAVE;
            // Splice qid right before aid (v2EmitInst inserted qid at ninst-2 before terminator)
            uint32_t pos = abk->ninst;
            for (uint32_t t = abk->ninst; t > 0u; t--) {
              if (abk->insts[t - 1u] == qid) { pos = t - 1u; break; }
            }
            if (pos < abk->ninst && pos > j) {
              for (uint32_t t = pos; t > j; t--) abk->insts[t] = abk->insts[t - 1u];
              abk->insts[j] = qid;
            }
            // Refresh ai pointer (fn->insts may have been realloc'd by v2EmitInst!)
            ai = &fn->insts[aid];
            V2Val qdst = fn->insts[qid].dst;
            ai->kind = V2_OP_CMP;
            ai->aux0 = V2_CMP_NE;
            ai->aux1 = (uint32_t)'U' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14);
            ai->uni = V2_UNI_WAVE;
            ai->flags |= V2_F_UNIFORM_OP;
            fn->args[ai->arg_off] = qdst;
            v2AppendArg(fn, aid, z64);
            found = 1;
            break;
          }
          if (found) break;
          int32_t idm = fn->blocks[cur].idom;
          if (idm == cur) break;
          cur = idm;
        }
      }
    }
  }

  // Step B: Dominator-tree CSE for V2_OP_BALLOT and V2_OP_ANY, plus rewrite ANY(m) from dominating BALLOT(m)!
  typedef struct { uint64_t mkey; uint32_t block, aux0; uint8_t type; V2Val dst; } ExEnt;
  uint32_t nbal = 0u, cap_bal = 64u, nany = 0u, cap_any = 64u;
  ExEnt *bals = (ExEnt *)malloc(cap_bal * sizeof *bals);
  ExEnt *anys = (ExEnt *)malloc(cap_any * sizeof *anys);
  OptFwd of;
  if (bals && anys && optFwdInit(&of, fn)) {
    V2Val z64 = V2_VAL_NONE, z32 = V2_VAL_NONE;
    for (uint32_t ri = 0; ri < fn->nrpo && !fn->oom; ri++) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; k < bk->nphi; k++) {
        V2Inst *pi = &fn->insts[bk->phis[k]];
        if (!(pi->flags & V2_F_DEAD)) optFwdRewriteInst(&of, fn, pi);
      }
      for (uint32_t k = 0; k < bk->ninst && !fn->oom; k++) {
        uint32_t id = bk->insts[k];
        V2Inst *in = &fn->insts[id];
        if (in->flags & V2_F_DEAD) continue;
        optFwdRewriteInst(&of, fn, in);
        if (in->kind == V2_OP_BALLOT && in->nargs == 1u) {
          uint64_t mk = optMaskKey(fn, fn->args[in->arg_off]);
          V2Val hit = V2_VAL_NONE;
          for (uint32_t e = 0; e < nbal; e++) {
            if (bals[e].mkey == mk && bals[e].type == in->type && bals[e].aux0 == in->aux0 &&
                v2Dominates(fn, bals[e].block, b)) { hit = bals[e].dst; break; }
          }
          if (hit != V2_VAL_NONE) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, hit);
          } else {
            if (nbal >= cap_bal) {
              cap_bal *= 2u;
              ExEnt *nb2 = (ExEnt *)realloc(bals, cap_bal * sizeof *nb2);
              if (!nb2) { fn->oom = 1; break; }
              bals = nb2;
            }
            bals[nbal++] = (ExEnt){ mk, b, in->aux0, in->type, in->dst };
          }
        } else if (in->kind == V2_OP_ANY && in->aux0 == 0u && in->nargs == 1u) {
          uint64_t mk = optMaskKey(fn, fn->args[in->arg_off]);
          // First check if a dominating BALLOT(m) already computed the full mask!
          V2Val bhit = V2_VAL_NONE;
          uint8_t bty = 0u;
          for (uint32_t e = 0; e < nbal; e++) {
            int full_bal = fn->wave64 ? (bals[e].type == V2_T_U64) : (bals[e].type == V2_T_U32 && bals[e].aux0 == 0u);
            if (full_bal && bals[e].mkey == mk && v2Dominates(fn, bals[e].block, b)) {
              bhit = bals[e].dst; bty = bals[e].type; break;
            }
          }
          if (bhit != V2_VAL_NONE) {
            V2Val *zp = (bty == V2_T_U64) ? &z64 : &z32;
            if (*zp == V2_VAL_NONE) {
              int sh = 0;
              *zp = optEntryConst(fn, bty == V2_T_U64 ? V2_T_U64 : V2_T_U32, 0ull, &sh);
              if (sh && b == 0u) k++;   // block 0 shifted by one: keep k on this instruction
            }
            V2Val zv = *zp;
            if (!fn->oom && zv != V2_VAL_NONE) {
              in = &fn->insts[id];
              in->kind = V2_OP_CMP;
              in->aux0 = V2_CMP_NE;
              in->aux1 = (uint32_t)(bty == V2_T_U64 ? 'U' : 'u') | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14);
              in->uni = V2_UNI_WAVE;
              in->flags |= V2_F_UNIFORM_OP;
              fn->args[in->arg_off] = bhit;
              v2AppendArg(fn, id, zv);
            }
            continue;
          }
          // Otherwise check dominating identical ANY(m)
          V2Val ahit = V2_VAL_NONE;
          for (uint32_t e = 0; e < nany; e++) {
            if (anys[e].mkey == mk && v2Dominates(fn, anys[e].block, b)) { ahit = anys[e].dst; break; }
          }
          if (ahit != V2_VAL_NONE) {
            in->flags |= V2_F_DEAD;
            optFwdReplace(&of, in->dst, ahit);
          } else {
            if (nany >= cap_any) {
              cap_any *= 2u;
              ExEnt *na2 = (ExEnt *)realloc(anys, cap_any * sizeof *na2);
              if (!na2) { fn->oom = 1; break; }
              anys = na2;
            }
            anys[nany++] = (ExEnt){ mk, b, 0u, V2_T_BOOL, in->dst };
          }
        }
      }
    }
    optFwdFlushAndFree(&of, fn);
  }
  free(bals);
  free(anys);
  if (fn->oom || !fn->c->tg64) return;

  // Step C: Intra-block pure-SSA scheduling to cluster independent tg64 exchanges adjacent
  // so emit2 can fuse them into ONE single threadgroup_barrier!
  uint8_t *dep_val = (uint8_t *)calloc(fn->nval ? fn->nval : 1u, 1u);
  if (!dep_val) return;
  uint32_t bef[48], exc[8], aft[48], dep_list[64];
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    if (bk->ninst < 3u) continue;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *ik = &fn->insts[bk->insts[k]];
      if (!optIsTg64Exch(ik)) continue;
      uint32_t nbef = 0u, nexc = 0u, naft = 0u, ndep = 0u;
      exc[nexc++] = bk->insts[k];
      if (ik->dst < fn->nval) { dep_val[ik->dst] = 1u; dep_list[ndep++] = ik->dst; }
      uint32_t last_exch_j = k;
      uint32_t last_nbef = 0u, last_naft = 0u;
      for (uint32_t j = k + 1u; j < bk->ninst && (j - k) < 40u && nexc < 6u; j++) {
        uint32_t jid = bk->insts[j];
        const V2Inst *ij = &fn->insts[jid];
        if (ij->flags & V2_F_DEAD) {
          if (naft < 48u) aft[naft++] = jid; else break;
          continue;
        }
        int reads_dep = 0;
        for (uint32_t a = 0; a < ij->nargs; a++) {
          V2Val av = fn->args[ij->arg_off + a];
          if (av < fn->nval && dep_val[av]) { reads_dep = 1; break; }
        }
        if (optIsTg64Exch(ij)) {
          if (reads_dep) break;
          exc[nexc++] = jid;
          if (ij->dst < fn->nval && ndep < 64u) { dep_val[ij->dst] = 1u; dep_list[ndep++] = ij->dst; }
          last_exch_j = j;
          last_nbef = nbef;
          last_naft = naft;
        } else if (optIsPureSchedOp(ij)) {
          if (reads_dep) {
            if (naft >= 48u || ndep >= 64u) break;
            aft[naft++] = jid;
            if (ij->dst < fn->nval) { dep_val[ij->dst] = 1u; dep_list[ndep++] = ij->dst; }
          } else {
            if (nbef >= 48u) break;
            bef[nbef++] = jid;
          }
        } else {
          break;
        }
      }
      for (uint32_t d = 0; d < ndep; d++) dep_val[dep_list[d]] = 0u;
      if (nexc >= 2u && last_nbef > 0u) {
        // Rewrite bk->insts[k .. last_exch_j] as [bef[0..last_nbef), exc[0..nexc), aft[0..last_naft)]
        uint32_t w = k;
        for (uint32_t i = 0; i < last_nbef; i++) bk->insts[w++] = bef[i];
        for (uint32_t i = 0; i < nexc; i++) bk->insts[w++] = exc[i];
        for (uint32_t i = 0; i < last_naft; i++) bk->insts[w++] = aft[i];
        k = last_exch_j;
      } else if (nexc >= 2u) {
        k = last_exch_j;
      }
    }
  }
  free(dep_val);
}

// Phase C2: Exact SSA 32-lane integer butterfly reduction recognizer for compute shaders:
// Matches `4x DPP(0xde54c1, 0x936012, 0x924, row_mirror) + permlanex16(0,0) + op` with full EXEC
// and rewrites the final VALU op into hardware `V2_OP_PIXEL_REDUCE` (`simd_sum`/`simd_min`/etc.)!
static int optMatchDppStep(const V2Func *fn, V2Val cur, uint32_t want_row, int eight, uint32_t want_ctrl, V2Val *out_prev) {
  if (cur >= fn->nval) return 0;
  const uint32_t plain2 = v2PackMod(0, 0, 0, 6) | (v2PackMod(0, 0, 0, 6) << 6);
  const V2Inst *op = &fn->insts[fn->def_inst[cur]];
  if ((op->flags & V2_F_DEAD) || op->kind != V2_OP_VALU || op->nargs != 2u || op->aux0 != want_row ||
      ((op->aux1 & 0xfffu) != 0u && (op->aux1 & 0xfffu) != plain2) ||
      (op->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || ((op->imm64 >> 12) & 1u)) return 0;
  V2Val a0 = fn->args[op->arg_off], a1 = fn->args[op->arg_off + 1u];
  for (int side = 0; side < 2; side++) {
    V2Val dv = side ? a1 : a0, ov = side ? a0 : a1;
    if (dv >= fn->nval) continue;
    const V2Inst *di = &fn->insts[fn->def_inst[dv]];
    if ((di->flags & V2_F_DEAD) || di->kind != V2_OP_DPP || di->nargs < 2u) continue;
    if (fn->args[di->arg_off] != ov) continue;
    int is8 = (di->aux1 & 1u) != 0u;
    if (is8 != eight) continue;
    if (eight) {
      if ((di->aux0 >> 8) != want_ctrl) continue;
    } else {
      if (((di->aux0 >> 8) & 511u) != want_ctrl || (di->aux0 >> 24) != 0xffu) continue;
    }
    V2Val ev = fn->args[di->arg_off + 1u];
    int ex_ok = ((di->aux1 & 2u) != 0u) || (ev < fn->nval && fn->val_bdd[ev] == BDD_TRUE);
    if (!ex_ok) continue;
    *out_prev = ov;
    return 1;
  }
  return 0;
}

// A sum of 1.0 or 0.0 over the wave in 64-bit floats is a count of lanes, and every partial sum is a whole number, so the count is exact with any order and any rounding:
//   x = m ? 1.0 : 0.0;  4 x (dpp + x), permlanex16 + x, readlane 32 + x, readlane 0;  v_cvt_f32_f64   ->   v_cvt_f32_u32(s_bcnt1_i32_b64(ballot(m)))
// Only for programs that ask for 64-bit additions in whole numbers (GPU_F_SOFT_F64): there each of the six additions costs some 700 bytes of machine code and 4 of them two or more waits of the group.
static const V2Inst *optDef(const V2Func *fn, V2Val v, unsigned kind) {
  if (v >= fn->nval || fn->def_inst[v] >= fn->ninst) return NULL;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  return (in->flags & V2_F_DEAD) || in->kind != kind ? NULL : in;
}
static V2Val optPastMove(const V2Func *fn, V2Val v) {   // through plain v_mov_b32: a dpp read is one
  for (int k = 0; k < 4; k++) {
    const V2Inst *x = optDef(fn, v, V2_OP_VALU);
    if (!x || x->nargs != 1u || x->aux0 >= (uint32_t)V2_NVECTOR_ROWS || strcmp(v2VectorRows[x->aux0].name, "v_mov_b32") ||
        ((x->aux1 & 63u) != 0u && (x->aux1 & 63u) != v2PackMod(0, 0, 0, 6)) || (x->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || ((x->imm64 >> 12) & 1u)) break;
    v = fn->args[x->arg_off];
  }
  return v;
}
static int optIsHalf(const V2Func *fn, V2Val v, V2Val of, int hi) {   // v is the lower or upper word of the 64-bit value of
  const V2Inst *x = optDef(fn, v, hi ? V2_OP_EXTRACT_HI : V2_OP_EXTRACT_LO);
  if (x) return fn->args[x->arg_off] == of;
  x = optDef(fn, of, V2_OP_PACK2);
  return x && fn->args[x->arg_off + (hi ? 1u : 0u)] == v;
}
static int optAllLanes(const V2Func *fn, V2Val ex) { return ex < fn->nval && fn->val_bdd && fn->val_bdd[ex] == BDD_TRUE; }
// Is v the word of value `of` as another lane has it? step 0..2 dpp8, 3 dpp16 mirror, 4 permlanex16, 5 readlane 32, 6 readlane 0
static int optFromLane(const V2Func *fn, V2Val v, V2Val of, int hi, unsigned step) {
  static const uint32_t ctrl[4] = {0xde54c1u, 0x936012u, 0x924u, 0x140u};
  uint32_t c = 1u, c2 = 1u;
  v = optPastMove(fn, v);
  const V2Inst *x = optDef(fn, v, step < 4u ? V2_OP_DPP : step == 4u ? V2_OP_PERMLANE : V2_OP_READLANE);
  if (!x || x->nargs < 2u || !optIsHalf(fn, fn->args[x->arg_off], of, hi)) return 0;
  if (step < 4u) {
    if (((x->aux1 & 1u) != 0u) != (step < 3u)) return 0;
    if (step < 3u ? (x->aux0 >> 8) != ctrl[step] : ((x->aux0 >> 8) & 511u) != ctrl[3] || (x->aux0 >> 24) != 0xffu) return 0;
    return (x->aux1 & 2u) != 0u || optAllLanes(fn, fn->args[x->arg_off + 1u]);
  }
  if (step == 4u) {
    return x->nargs >= 4u && (x->aux0 & 1u) && v2IsConstU32(fn, fn->args[x->arg_off + 1u], &c) && c == 0u &&
           v2IsConstU32(fn, fn->args[x->arg_off + 2u], &c2) && c2 == 0u && ((x->aux0 & 2u) != 0u || optAllLanes(fn, fn->args[x->arg_off + 3u]));
  }
  return v2IsConstU32(fn, fn->args[x->arg_off + 1u], &c) && (c & 63u) == (step == 5u ? 32u : 0u);
}
static int optImplies(const V2Func *fn, V2Val c, V2Val m) {   // c is m, or m and something
  if (c == m) return 1;
  if (c < fn->nval && m < fn->nval && fn->val_bdd && fn->val_bdd[c] != BDD_NONE && fn->val_bdd[c] == fn->val_bdd[m]) return 1;
  const V2Inst *x = optDef(fn, c, V2_OP_BOOL_AND);
  return x && (optImplies(fn, fn->args[x->arg_off], m) || optImplies(fn, fn->args[x->arg_off + 1u], m));
}
static V2Val optChoice(const V2Func *fn, V2Val v, uint32_t want) {   // v is c ? want : 0  ->  c
  v = optPastMove(fn, v);
  const uint32_t plain = v2PackMod(0, 0, 0, 6) | (v2PackMod(0, 0, 0, 6) << 6);
  const V2Inst *x = optDef(fn, v, V2_OP_SELECT);
  V2Val c, t, f;
  uint32_t k = 1u;
  if (x) { c = fn->args[x->arg_off]; t = fn->args[x->arg_off + 1u]; f = fn->args[x->arg_off + 2u]; }
  else {
    x = optDef(fn, v, V2_OP_VALU);
    if (!x || x->nargs != 3u || x->aux0 >= (uint32_t)V2_NVECTOR_ROWS || strcmp(v2VectorRows[x->aux0].name, "v_cndmask_b32") ||
        ((x->aux1 & 0xfffu) != 0u && (x->aux1 & 0xfffu) != plain) || (x->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || ((x->imm64 >> 12) & 1u)) return V2_VAL_NONE;
    f = fn->args[x->arg_off]; t = fn->args[x->arg_off + 1u]; c = fn->args[x->arg_off + 2u];
  }
  if (c >= fn->nval || fn->insts[fn->def_inst[c]].type != V2_T_BOOL || !v2IsConstU32(fn, optPastMove(fn, f), &k) || k != 0u) return V2_VAL_NONE;
  t = optPastMove(fn, t);
  for (int n = 0; n < 4; n++) {   // a write under a mask, read only where the mask holds
    const V2Inst *w = optDef(fn, t, V2_OP_PSEL);
    if (!w || !optImplies(fn, c, fn->args[w->arg_off])) break;
    t = optPastMove(fn, fn->args[w->arg_off + 1u]);
  }
  return v2IsConstU32(fn, t, &k) && k == want ? c : V2_VAL_NONE;
}
static V2Val optCountMask(const V2Func *fn, V2Val sum) {   // the value before the last readlane -> m
  for (unsigned step = 6u; step-- > 0u;) {
    const V2Inst *op = optDef(fn, sum, V2_OP_VALU);
    const uint32_t plain = v2PackMod(0, 0, 0, 6) | (v2PackMod(0, 0, 0, 6) << 6);
    if (!op || op->nargs != 2u || op->aux0 >= (uint32_t)V2_NVECTOR_ROWS || strcmp(v2VectorRows[op->aux0].name, "v_add_f64") ||
        ((op->aux1 & 0xfffu) != 0u && (op->aux1 & 0xfffu) != plain) || (op->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || ((op->imm64 >> 12) & 1u)) return V2_VAL_NONE;
    V2Val prev = V2_VAL_NONE;
    for (unsigned side = 0; side < 2u && prev == V2_VAL_NONE; side++) {
      V2Val o = fn->args[op->arg_off + side], own = fn->args[op->arg_off + 1u - side];
      const V2Inst *p = optDef(fn, o, V2_OP_PACK2);
      if (p && optFromLane(fn, fn->args[p->arg_off], own, 0, step) && optFromLane(fn, fn->args[p->arg_off + 1u], own, 1, step)) prev = own;
    }
    if (prev == V2_VAL_NONE) return V2_VAL_NONE;
    sum = prev;
  }
  const V2Inst *p = optDef(fn, sum, V2_OP_PACK2);
  uint32_t z = 1u;
  if (!p) return V2_VAL_NONE;
  if (!(v2IsConstU32(fn, optPastMove(fn, fn->args[p->arg_off]), &z) && z == 0u) && optChoice(fn, fn->args[p->arg_off], 0u) == V2_VAL_NONE) return V2_VAL_NONE;
  return optChoice(fn, fn->args[p->arg_off + 1u], 0x3ff00000u);
}
static int optRowOf(const char *nm) { for (uint32_t r = 0; r < (uint32_t)V2_NVECTOR_ROWS; r++) if (!strcmp(v2VectorRows[r].name, nm)) return (int)r; return -1; }
static void optCountLanes(V2Func *fn) {
  if (!fn || fn->oom || !fn->wave64 || fn->c->p->stage != GPU_COMPUTE || !(fn->c->p->flags & GPU_F_SOFT_F64)) return;
  int to_u = optRowOf("v_cvt_f32_u32"), bcnt = -1;
  for (uint32_t r = 0; r < (uint32_t)V2_NSCALAR_ROWS; r++) if (!strcmp(v2ScalarRows[r].name, "s_bcnt1_i32_b64")) bcnt = (int)r;
  if (to_u < 0 || bcnt < 0) return;
  // A permlane names the register's old value for lanes that are off. With every lane on nobody reads it (the emitters ask the same), but it kept the sum before it alive.
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_PERMLANE && in->nargs == 5u && ((in->aux0 & 2u) || optAllLanes(fn, fn->args[in->arg_off + 3u]))) fn->args[in->arg_off + 4u] = fn->args[in->arg_off];
  }
  uint32_t *uses = (uint32_t *)calloc(fn->nval ? fn->nval : 1u, sizeof *uses);
  if (!uses) return;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    for (uint32_t a = 0; a < in->nargs; a++) if (fn->args[in->arg_off + a] < fn->nval) uses[fn->args[in->arg_off + a]]++;
  }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_VALU || in->nargs != 1u || in->aux0 >= (uint32_t)V2_NVECTOR_ROWS ||
        strcmp(v2VectorRows[in->aux0].name, "v_cvt_f32_f64") || ((in->aux1 & 63u) != 0u && (in->aux1 & 63u) != v2PackMod(0, 0, 0, 6)) || ((in->imm64 >> 12) & 1u)) continue;
    const V2Inst *p = optDef(fn, fn->args[in->arg_off], V2_OP_PACK2);
    if (!p || uses[p->dst] != 1u) continue;
    V2Val lo = fn->args[p->arg_off], hi = fn->args[p->arg_off + 1u];
    const V2Inst *rh = optDef(fn, hi, V2_OP_READLANE), *x = rh ? optDef(fn, fn->args[rh->arg_off], V2_OP_EXTRACT_HI) : NULL;
    if (!x || uses[hi] != 1u) continue;   // what is written over may have no other reader
    V2Val sum = fn->args[x->arg_off];
    if (!optFromLane(fn, lo, sum, 0, 6u) || !optFromLane(fn, hi, sum, 1, 6u)) continue;
    V2Val m = optCountMask(fn, sum);
    if (m == V2_VAL_NONE || fn->insts[fn->def_inst[m]].type != V2_T_BOOL) continue;
    V2Inst *b = &fn->insts[fn->def_inst[hi]], *n = &fn->insts[fn->def_inst[in->nargs ? fn->args[in->arg_off] : 0u]];
    b->kind = V2_OP_BALLOT; b->type = V2_T_U64; b->aux0 = b->aux1 = 0u; b->imm64 = 0u; b->nargs = 1u; b->uni = V2_UNI_WAVE; b->flags |= V2_F_UNIFORM_OP; fn->args[b->arg_off] = m;
    n->kind = V2_OP_SALU; n->type = V2_T_U32; n->aux0 = (uint32_t)bcnt; n->aux1 = 0u; n->imm64 = 0u; n->nargs = 1u; n->uni = V2_UNI_WAVE; n->flags |= V2_F_UNIFORM_OP; fn->args[n->arg_off] = hi;
    in->aux0 = (uint32_t)to_u; in->imm64 &= ~(1ull << 15);
  }
  free(uses);
}

static void optComputeSimdReduce(V2Func *fn) {
  if (!fn || fn->oom || fn->c->p->stage != GPU_COMPUTE) return;
  const uint32_t plain2 = v2PackMod(0, 0, 0, 6) | (v2PackMod(0, 0, 0, 6) << 6);
  static const char *const kRed[8] = {
    "v_min_u32", "v_max_u32", "v_min_i32", "v_max_i32",
    "v_or_b32", "v_and_b32", "v_xor_b32", "v_add_nc_u32"
  };
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t blk = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[blk];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *op = &fn->insts[bk->insts[k]];
      if (op->flags & V2_F_DEAD) continue;
      // 1. Intra-SIMD32 4xDPP + permlanex16(0,0) + op -> hardware simd_<op>
      if (op->kind == V2_OP_VALU && op->nargs == 2u &&
          op->aux0 < (uint32_t)V2_NVECTOR_ROWS && ((op->aux1 & 0xfffu) == 0u || (op->aux1 & 0xfffu) == plain2) &&
          !(op->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) && !((op->imm64 >> 12) & 1u)) {
        int ridx = -1;
        const char *nm = v2VectorRows[op->aux0].name;
        for (int r = 0; r < 8; r++) if (!strcmp(nm, kRed[r])) { ridx = r; break; }
        if (ridx >= 0) {
          V2Val a0 = fn->args[op->arg_off], a1 = fn->args[op->arg_off + 1u];
          V2Val s4 = V2_VAL_NONE;
          for (int side = 0; side < 2 && s4 == V2_VAL_NONE; side++) {
            V2Val pv = side ? a1 : a0, ov = side ? a0 : a1;
            if (pv >= fn->nval) continue;
            const V2Inst *pi = &fn->insts[fn->def_inst[pv]];
            if ((pi->flags & V2_F_DEAD) || pi->kind != V2_OP_PERMLANE || pi->nargs < 4u) continue;
            if (!(pi->aux0 & 1u)) continue; // must be permlanex16 (XOR 16)
            if (fn->args[pi->arg_off] != ov) continue;
            uint32_t c1 = 1u, c2 = 1u;
            if (!v2IsConstU32(fn, fn->args[pi->arg_off + 1u], &c1) || c1 != 0u) continue;
            if (!v2IsConstU32(fn, fn->args[pi->arg_off + 2u], &c2) || c2 != 0u) continue;
            V2Val ev = fn->args[pi->arg_off + 3u];
            int ex_ok = ((pi->aux0 & 2u) != 0u) || (ev < fn->nval && fn->val_bdd[ev] == BDD_TRUE);
            if (!ex_ok) continue;
            s4 = ov;
          }
          if (s4 != V2_VAL_NONE) {
            V2Val s3 = V2_VAL_NONE, s2 = V2_VAL_NONE, s1 = V2_VAL_NONE, s0 = V2_VAL_NONE;
            if (optMatchDppStep(fn, s4, op->aux0, 0, 0x140u, &s3) &&
                optMatchDppStep(fn, s3, op->aux0, 1, 0x924u, &s2) &&
                optMatchDppStep(fn, s2, op->aux0, 1, 0x936012u, &s1) &&
                optMatchDppStep(fn, s1, op->aux0, 1, 0xde54c1u, &s0)) {
              op->kind = V2_OP_PIXEL_REDUCE;
              op->aux0 = (uint32_t)ridx;
              op->aux1 = 0u;
              op->nargs = 1u;
              op->uni = fn->c->tg64 ? V2_UNI_SIMD32 : V2_UNI_WAVE;
              op->flags |= V2_F_UNIFORM_OP;
              fn->args[op->arg_off] = s0;
              continue;
            }
          }
        }
      }
      // 2. Wave64 tg64 cross-half reduction pair: READLANE(op(READLANE(x, 32), x), 0) -> 1 barrier!
      if (fn->c->tg64 && op->kind == V2_OP_READLANE && op->nargs == 2u) {
        uint32_t l2 = 0u;
        if (!v2IsConstU32(fn, fn->args[op->arg_off + 1u], &l2)) continue;
        l2 &= 63u;
        if (l2 != 0u && l2 != 32u) continue;
        V2Val ov = fn->args[op->arg_off];
        if (ov >= fn->nval) continue;
        const V2Inst *oi = &fn->insts[fn->def_inst[ov]];
        if ((oi->flags & V2_F_DEAD) || oi->block != blk || oi->kind != V2_OP_VALU || oi->nargs != 2u ||
            oi->aux0 >= (uint32_t)V2_NVECTOR_ROWS || ((oi->aux1 & 0xfffu) != 0u && (oi->aux1 & 0xfffu) != plain2) ||
            (oi->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || ((oi->imm64 >> 12) & 1u)) continue;
        int ridx = -1;
        const char *nm = v2VectorRows[oi->aux0].name;
        for (int r = 0; r < 8; r++) if (!strcmp(nm, kRed[r])) { ridx = r; break; }
        if (ridx < 0) continue;
        V2Val a0 = fn->args[oi->arg_off], a1 = fn->args[oi->arg_off + 1u];
        V2Val xval = V2_VAL_NONE;
        for (int side = 0; side < 2 && xval == V2_VAL_NONE; side++) {
          V2Val sv = side ? a1 : a0, xv = side ? a0 : a1;
          if (sv >= fn->nval) continue;
          const V2Inst *si = &fn->insts[fn->def_inst[sv]];
          uint32_t l0 = 0u;
          if ((si->flags & V2_F_DEAD) || si->block != blk || si->kind != V2_OP_READLANE || si->nargs != 2u) continue;
          if (fn->args[si->arg_off] != xv) continue;
          if (!v2IsConstU32(fn, fn->args[si->arg_off + 1u], &l0) || ((l0 & 63u) != (l2 ^ 32u))) continue;
          xval = xv;
        }
        if (xval != V2_VAL_NONE) {
          op->kind = V2_OP_PIXEL_REDUCE;
          op->aux0 = 0x100u | (uint32_t)ridx;
          op->aux1 = 0u;
          op->nargs = 1u;
          op->uni = V2_UNI_WAVE;
          op->flags |= V2_F_UNIFORM_OP;
          fn->args[op->arg_off] = xval;
        }
      }
    }
  }
}

// Rank 3: Prune unread VS/MS attribute & clip exports and masked-off PS color-target exports
// before optDce so dead vertex fetches, texture loads, interpolators, and shading math vanish!
static void optPruneDeadExports(V2Func *fn) {
  if (!fn || !fn->c || !fn->c->p) return;
  const C *c = fn->c;
  const gpuProgram *p = c->p;
  int st = p->stage;
  if (st != GPU_PIXEL && st != GPU_VERTEX && st != GPU_MESH) return;
  if (st == GPU_PIXEL && !c->hasPsRtMask) return;
  if ((st == GPU_VERTEX || st == GPU_MESH) && !c->compactAttrs) return;

  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_EXPORT || in->nargs < 5u) continue;
    unsigned tgt = in->aux0 & 0x3fu;
    unsigned en = (in->aux0 >> 8) & 0xfu;
    if (st == GPU_PIXEL) {
      if (tgt >= 8u) continue; // keep depth/stencil/coverage intact
      unsigned compr = (in->aux0 >> 12) & 1u;
      unsigned vm = (in->aux0 >> 13) & 1u;
      unsigned live_ch = (c->psRtChanMask >> (4u * tgt)) & 0xfu;
      if (!live_ch) { in->flags |= V2_F_DEAD; continue; }
      if (!compr) {
        unsigned new_en = en & live_ch;
        if (!new_en) { in->flags |= V2_F_DEAD; continue; }
        V2Val live_arg = V2_VAL_NONE;
        for (unsigned k = 0; k < 4u; k++) if ((new_en >> k) & 1u) { live_arg = fn->args[in->arg_off + k]; break; }
        for (unsigned k = 0; k < 4u; k++) if (!((new_en >> k) & 1u)) fn->args[in->arg_off + k] = live_arg;
        in->aux0 = tgt | (new_en << 8) | (vm << 13);
      } else {
        unsigned new_en = 0u;
        if ((en & 1u) && (live_ch & 0x3u)) new_en |= 1u;
        if ((en & 4u) && (live_ch & 0xcu)) new_en |= 4u;
        if (!new_en) { in->flags |= V2_F_DEAD; continue; }
        V2Val live_arg = (new_en & 1u) ? fn->args[in->arg_off + 0u] : fn->args[in->arg_off + 1u];
        if (!(new_en & 1u)) fn->args[in->arg_off + 0u] = live_arg;
        if (!(new_en & 4u)) fn->args[in->arg_off + 1u] = live_arg;
        fn->args[in->arg_off + 2u] = live_arg;
        fn->args[in->arg_off + 3u] = live_arg;
        in->aux0 = tgt | (new_en << 8) | (1u << 12) | (vm << 13);
      }
    } else {
      if (tgt == 12u || tgt == 20u) continue; // always keep position & mesh prim
      unsigned live_ch = 0xfu;
      if (tgt >= 32u) {
        unsigned param = tgt - 32u;
        live_ch = 0u;
        if (param < p->nattr) {
          unsigned s = p->attr[param].semantic;
          int lo = p->attr[param].linear, hi = p->attr[param].sample;
          int whole = (!lo && !hi) || (s < 32u && ((c->extraAttrMask >> s) & 1u));
          if (whole && s < 32u) {
            unsigned w = (unsigned)((c->attrWidthA >> (2u * s)) & 3u);
            if (w == 1u) live_ch |= 0x3u;
            else if (w == 2u) live_ch |= 0x7u;
            else if (w == 3u) live_ch |= 0xfu;
          }
          if (lo && s < 32u && ((c->extraAttrLMask >> s) & 1u)) live_ch |= 0xfu;
          if (hi && s < 32u && ((c->extraAttrHMask >> s) & 1u)) live_ch |= 0xfu;
        }
      } else if (tgt >= 13u && tgt <= 15u) {
        uint32_t cc = p->clip_control;
        unsigned k = tgt - 12u;
        int base = -1;
        if (st == GPU_VERTEX) {
          if (cc & ((1u << 24) | 0x1f0000u)) { if (k == 1u) base = -2; else k--; }
          if (base == -1 && (cc & (1u << 22))) { if (k == 1u) base = 0; else k--; }
          if (base == -1 && (cc & (1u << 23)) && k == 1u) base = 4;
          if (base == -2) live_ch = (cc & ((1u << 18) | (1u << 19))) ? 0x4u : 0u;
          else if (base >= 0) live_ch = (cc >> (unsigned)base) & 0xfu;
          else live_ch = 0u;
        } else {
          if (cc & (1u << 22)) { if (k == 1u) base = 0; else k--; }
          if (base == -1 && (cc & (1u << 23)) && k == 1u) base = 4;
          live_ch = (base >= 0) ? ((cc >> (unsigned)base) & 0xfu) : 0u;
        }
      }
      unsigned new_en = en & live_ch;
      if (!new_en) { in->flags |= V2_F_DEAD; continue; }
      V2Val live_arg = V2_VAL_NONE;
      for (unsigned k = 0; k < 4u; k++) if ((new_en >> k) & 1u) { live_arg = fn->args[in->arg_off + k]; break; }
      for (unsigned k = 0; k < 4u; k++) if (!((new_en >> k) & 1u)) fn->args[in->arg_off + k] = live_arg;
      in->aux0 = tgt | (new_en << 8);
    }
  }
}

static void optRecomputeStageMasks(V2Func *fn) {
  if (!fn || !fn->c || !fn->c->p) return;
  const C *c = fn->c;
  int st = c->p->stage;
  if (st == GPU_PIXEL && c->hasPsRtMask) {
    uint32_t exp_m = 0u;
    memset(fn->attr_modes, 0, sizeof fn->attr_modes);
    memset(fn->attr_chan, 0, sizeof fn->attr_chan);
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_EXPORT) {
        unsigned tgt = in->aux0 & 0x3fu;
        if (tgt < 8u) exp_m |= 1u << tgt;
      } else if (in->kind == V2_OP_INTERP) {
        unsigned a = in->aux0, chan = in->aux1 & 3u, mode = (in->aux1 >> 2) & 0xfu, half = (in->aux1 >> 6) & 3u;
        if (a < 32u) {
          fn->attr_modes[a] |= 1u << (mode + 8u * half);
          if (half == 0u) fn->attr_chan[a] |= (uint8_t)(1u << chan);
        }
      }
    }
    fn->exported_mask = exp_m;
  } else if ((st == GPU_VERTEX || st == GPU_MESH) && c->compactAttrs) {
    uint32_t exp_m = 0u;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_EXPORT) continue;
      unsigned tgt = in->aux0 & 0x3fu;
      if (tgt >= 32u && (tgt - 32u) < 32u) exp_m |= 1u << (tgt - 32u);
    }
    fn->exported_mask = exp_m;
  }
}

// Pixel programs on the converter route: "is my quad alive" goes where nobody can tell (quads2.c).
static int optDeadQuads(V2Func *fn) {
  const int on = quadsEnv();
  if ((!on && !(fn->c->p->flags & GPU_F_PROVEN)) || !fn->msc_route || fn->c->p->stage != GPU_PIXEL) return 0;
  V2Quads told;
  const unsigned n = v2QuadsDead(fn, (fn->c->p->flags & (GPU_F_SHORT_PIXEL | GPU_F_HELPERS)) != 0u, &told);
  if (on & 2) fprintf(stderr, "[QUADS] all %u gone %u kept %u why %s\n", told.all, told.gone, told.kept, told.why ? told.why : "-");
  return n != 0u;
}
// Pixel programs again (the same option): what the questions on the way here have answered already.
// An empty end: every way into the block is the "nobody" side of a question any(q), and the lanes the block's mask still names were all in q. Then no pixel is in the mask (a helper pixel may be, but what it
// throws away or writes goes nowhere): the mask is "no", and the pixel is thrown away without a question. After a hole test every console program ends like that.
static int optNobody(V2Func *fn, uint32_t b, V2Val m, int depth) {
  if (depth > 6 || m >= fn->nval) return 0;
  const V2Inst *d = &fn->insts[fn->def_inst[m]];
  if (d->flags & V2_F_DEAD) return 0;
  if (d->kind == V2_OP_CONST) return d->imm64 == 0u;
  if (v2QuadsPlant == 5) return 1;
  if (d->kind != V2_OP_PHI && d->block == b) {   // made here from what came in
    const V2Val *a = fn->args + d->arg_off;
    if (d->kind == V2_OP_COPY || d->kind == V2_OP_BOOL_ANDN2) return optNobody(fn, b, a[0], depth + 1);
    if (d->kind == V2_OP_BOOL_AND) return optNobody(fn, b, a[0], depth + 1) || optNobody(fn, b, a[1], depth + 1);
    if (d->kind == V2_OP_BOOL_OR) return optNobody(fn, b, a[0], depth + 1) && optNobody(fn, b, a[1], depth + 1);
    return 0;
  }
  const V2Block *bk = &fn->blocks[b];
  uint32_t ways = 0;
  for (uint32_t k = 0; k < bk->npred; k++) {
    const uint32_t p = bk->preds[k];
    if (p >= fn->nblock) return 0;
    if (!fn->blocks[p].reachable) continue;
    V2Val x = m;
    if (d->kind == V2_OP_PHI && d->block == b) {
      x = V2_VAL_NONE;
      for (uint32_t a = 0; a < d->nargs; a++) if (fn->phi_blks[d->arg_off + a] == p) x = fn->args[d->arg_off + a];
      if (x == V2_VAL_NONE) return 0;
    }
    ways++;
    const BddId none = optEdgeLaneCond(fn, p, b), xb = v2GetBdd(fn, x);
    if (none != BDD_TRUE && none != BDD_NONE && xb != BDD_NONE && bddDisjoint(&fn->bdd, xb, none)) continue;
    if (!optNobody(fn, p, x, depth + 1)) return 0;
  }
  return ways != 0u;
}
static unsigned optEmptyEnds(V2Func *fn) {
  unsigned n = 0;
  for (uint32_t i = 0, n0 = fn->ninst; i < n0; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || (in->kind != V2_OP_KILL && in->kind != V2_OP_EXPORT) || !in->nargs || !(in->flags & V2_F_HAS_EXEC) || !fn->blocks[in->block].reachable) continue;
    const uint32_t b = in->block, slot = in->arg_off + in->nargs - 1u;
    const V2Val m = fn->args[slot];
    if (m >= fn->nval || fn->insts[fn->def_inst[m]].kind == V2_OP_CONST || !optNobody(fn, b, m, 0)) continue;
    const V2Val no = v2ConstBool(fn, b, false);
    if (fn->oom || no == V2_VAL_NONE) return n;
    V2Block *bk = &fn->blocks[b];
    uint32_t at = 0;
    while (at < bk->ninst && bk->insts[at] != fn->def_inst[no]) at++;
    for (const uint32_t c = fn->def_inst[no]; at > 0u && at < bk->ninst; at--) { bk->insts[at] = bk->insts[at - 1u]; if (at == 1u) bk->insts[0] = c; }
    fn->args[slot] = no; n++;
  }
  return n;
}
// Pixel programs (the same option): a row of a descriptor table is read once.
// A program that mixes several pictures reads the same rows again in every part, each time for the pixels that need them there. The dominating read already holds the row, if every pixel that looks at the later
// one was among those that read then. Nothing is read earlier or for more pixels than before, so no read can leave the table that did not before. In the pixels the later read is switched off for it gave 0 and now
// gives the row: allowed only if nobody looks (optRowSeen). The table can't change in between: only tables the rule for V2_F_RAW_DESC took, and no program that writes memory or pictures.
// The check of the row (RESOLVE_VIEW, RESOLVE_SAMP) goes with it: the same words in a dominated block give the same answer.
int v2RowsPlant;   // tests: leaves out one condition (1 pixels of the earlier read, 2 who looks, 3 writes, 4 dominance, 5 the address; 9 nothing is done)
V2RowsTold v2RowsTold;   // tests and counts
static BddId optRowSeen(V2Func *fn, const uint32_t *use0, const uint32_t *uses, V2Val v, int depth) {   // the pixels that look at v; BDD_TRUE: perhaps all
  if (v >= fn->nval_demand || !fn->val_demand || depth > 3) return BDD_TRUE;
  BddId all = BDD_FALSE;
  for (uint32_t u = use0[v]; u < use0[v + 1u]; u++) {
    const V2Inst *in = &fn->insts[uses[u]];
    if (in->flags & V2_F_DEAD) continue;
    BddId x = BDD_TRUE;
    if (in->kind == V2_OP_RESULT_PART || in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP) x = optRowSeen(fn, use0, uses, in->dst, depth + 1);
    else if (in->kind == V2_OP_IMG_OP && (in->flags & V2_F_HAS_EXEC) && !(in->flags & V2_F_SIDE_FX) && in->dst < fn->nval_demand && v != fn->args[in->arg_off + in->nargs - 1u]) {
      const uint32_t na = in->aux1 & 0xffu;   // view, sampler, address: the row may only be the picture or the sampler
      int addr = 0;
      for (uint32_t a = (in->aux1 & 0x100u) ? 2u : 1u; a < in->nargs; a++) addr |= fn->args[in->arg_off + a] == v;
      if (!addr && na) x = fn->val_demand[in->dst];
    } else if (in->kind != V2_OP_IMG_OP) x = fn->val_demand[v];
    if (x == BDD_NONE || x == BDD_TRUE) return BDD_TRUE;
    all = bddOr(&fn->bdd, all, x);
    if (all == BDD_NONE) return BDD_TRUE;
  }
  return all;
}
unsigned v2RowsOnce(V2Func *fn) {   // after the list of bindings: its hash, which the recorded facts go by, counts these reads
  typedef struct { uint32_t id, blk; } Row;
  unsigned n = 0;
  v2RowsTold = (V2RowsTold){0};
  if (!optProvenPixel(fn) || v2RowsPlant == 9 || fn->oom || !fn->nval || !fn->ninst) return 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && (in->flags & V2_F_SIDE_FX) && in->kind != V2_OP_EXPORT && in->kind != V2_OP_KILL && in->kind != V2_OP_JUMP && in->kind != V2_OP_BRANCH && in->kind != V2_OP_END &&
        v2RowsPlant != 3) { v2RowsTold.writes = 1; return 0; }
  }
  uint32_t *use0 = (uint32_t *)calloc((size_t)fn->nval + 2u, sizeof *use0), *uses = NULL, nu = 0;
  Row *row = (Row *)malloc((size_t)fn->ninst * sizeof *row);
  OptFwd f;
  if (!use0 || !row || !optFwdInit(&f, fn)) { free(use0); free(row); return 0; }
  for (int fill = 0; fill < 2; fill++) {
    if (fill) {
      for (uint32_t v = 0; v <= fn->nval; v++) use0[v + 1u] += use0[v];
      nu = use0[fn->nval]; uses = (uint32_t *)malloc(((size_t)nu + 1u) * sizeof *uses);
      if (!uses) break;
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        const V2Val v = fn->args[in->arg_off + a];
        if (v >= fn->nval) continue;
        if (fill) uses[--use0[v + 1u]] = i; else use0[v + 1u]++;
      }
    }
  }
  // use0[v + 1] now is where the uses of v begin: move it down by one
  if (uses) { for (uint32_t v = 0; v < fn->nval; v++) use0[v] = use0[v + 1u]; use0[fn->nval] = nu; }
  uint32_t nrow = 0;
  for (uint32_t ri = 0; uses && ri < fn->nrpo && !fn->oom; ri++) {
    const uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      V2Inst *in = &fn->insts[bk->insts[k]];
      if ((in->flags & V2_F_DEAD)) continue;
      const int check = in->kind == V2_OP_RESOLVE_VIEW || in->kind == V2_OP_RESOLVE_SAMP;
      if (check) optFwdRewriteInst(&f, fn, in);
      else if (in->kind != V2_OP_SMEM_LOAD || !(in->flags & V2_F_RAW_DESC) || (in->flags & V2_F_COHERENT) || !(in->flags & V2_F_HAS_EXEC) || !in->nargs) continue;
      const uint32_t na = check ? in->nargs : in->nargs - 1u;
      const V2Val *a = fn->args + in->arg_off;
      const V2Inst *hit = NULL;
      int apart = 0;
      for (uint32_t r = 0; r < nrow && !hit; r++) {
        const V2Inst *o = &fn->insts[row[r].id];
        if (o->kind != in->kind || o->type != in->type || o->nargs != in->nargs || o->uni != in->uni || o->flags != in->flags || o->aux1 != in->aux1 || o->imm64 != in->imm64 ||
            (in->kind != V2_OP_RESOLVE_VIEW && o->aux0 != in->aux0)) continue;   // RESOLVE_VIEW's aux0 only asks for the kind of number as well
        int same = 1;
        for (uint32_t j = 0; j < na; j++) same &= fn->args[o->arg_off + j] == a[j] || (v2RowsPlant == 5 && j + 1u == na);
        if (!same) continue;
        if (!v2Dominates(fn, row[r].blk, b) && v2RowsPlant != 4) { apart = 1; continue; }
        if (!check) {
          const V2Val m1 = fn->args[o->arg_off + na], m2 = a[na];
          const BddId b1 = v2GetBdd(fn, m1), b2 = v2GetBdd(fn, m2);
          if (m1 != m2 && b1 != BDD_TRUE && v2RowsPlant != 1) { v2RowsTold.lanes++; continue; }
          if (m1 != m2 && b2 != BDD_TRUE && v2RowsPlant != 2) {
            const BddId seen = optRowSeen(fn, use0, uses, in->dst, 0);
            if (b2 == BDD_NONE || seen == BDD_TRUE || !bddImplies(&fn->bdd, seen, b2)) { v2RowsTold.seen++; continue; }
          }
        }
        hit = o;
      }
      if (!hit) { if (!check) { v2RowsTold.reads++; v2RowsTold.apart += (unsigned)apart; } row[nrow++] = (Row){ bk->insts[k], b }; continue; }
      if (check) { if (in->aux0) fn->insts[fn->def_inst[hit->dst]].aux0 = in->aux0; v2RowsTold.checks++; }
      else {
        // every number of the row the later read hands out must be there already
        V2Val part[16]; uint32_t want = 0, have = 0;
        for (uint32_t u = use0[in->dst]; u < use0[in->dst + 1u]; u++) if (fn->insts[uses[u]].kind == V2_OP_RESULT_PART && fn->insts[uses[u]].aux0 < 16u) want |= 1u << fn->insts[uses[u]].aux0;
        for (uint32_t u = use0[hit->dst]; u < use0[hit->dst + 1u]; u++) {
          const V2Inst *q = &fn->insts[uses[u]];
          if (!(q->flags & V2_F_DEAD) && q->kind == V2_OP_RESULT_PART && q->aux0 < 16u && q->block == hit->block) { have |= 1u << q->aux0; part[q->aux0] = q->dst; }
        }
        if (want & ~have) { v2RowsTold.reads++; row[nrow++] = (Row){ bk->insts[k], b }; continue; }
        for (uint32_t u = use0[in->dst]; u < use0[in->dst + 1u]; u++) {
          V2Inst *q = &fn->insts[uses[u]];
          if ((q->flags & V2_F_DEAD) || q->kind != V2_OP_RESULT_PART || q->aux0 >= 16u) continue;
          q->flags |= V2_F_DEAD; optFwdReplace(&f, q->dst, part[q->aux0]);
        }
        v2RowsTold.reads++; v2RowsTold.gone++;
      }
      in->flags |= V2_F_DEAD; optFwdReplace(&f, in->dst, hit->dst); n++;
    }
  }
  optFwdFlushAndFree(&f, fn);
  free(use0); free(uses); free(row);
  return n;
}
void v2DropUnread(V2Func *fn) { optDce(fn); }
void gpuc2Optimize(V2Func *fn) {
  if (!fn || fn->oom) return;
  optPruneDeadExports(fn);
  optConstAndUniform(fn);
  optDce(fn);
  optDeWaterfall(fn);
  if (fn->stat_wf_elim > 0u) { optDce(fn); optConstAndUniform(fn); }
  if (optDeadQuads(fn)) { optDce(fn); optConstAndUniform(fn); }
  optBddAndPsel(fn);
  optConstAndUniform(fn);
  optResources(fn);
  optDce(fn);
  // Second pass after DCE & PSEL elim catches newly-exposed uniform values, READFIRSTLANE(unif), & ANY(unif)!
  optConstAndUniform(fn);
  optBddAndPsel(fn);
  if (optDeadQuads(fn)) { optDce(fn); optConstAndUniform(fn); optBddAndPsel(fn); }
  if (optProvenPixel(fn) && optEmptyEnds(fn)) { optDce(fn); optConstAndUniform(fn); optBddAndPsel(fn); }
  optCountLanes(fn);
  optComputeSimdReduce(fn);
  optTg64ExchangeMin(fn);
  gpuc2WaveScopeCluster(fn);
  optDce(fn);
  optRecomputeStageMasks(fn);
  optMulLegacy(fn);
}
