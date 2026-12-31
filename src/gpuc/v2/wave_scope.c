// wave_scope.c: Rank 2 Wave64-on-SIMD32 exchange clustering & barrier reduction.
// Runs after optTg64ExchangeMin on tg64 shaders to pack independent cross-half exchanges
// (BALLOT64 / ANY / READFIRSTLANE / READLANE) adjacent in each basic block so emit2's
// mixed tg64 batcher collapses them into ONE threadgroup_barrier.
#include "v2.h"
#include <stdlib.h>
#include <string.h>

static int wsIsTg64Exch(const V2Inst *in) {
  if (in->flags & V2_F_DEAD) return 0;
  if (in->kind == V2_OP_BALLOT && in->type == V2_T_U64) return 1;
  if (in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE) return 1;
  if (in->kind == V2_OP_ANY && in->aux0 == 0u) return 1;
  return 0;
}

static int wsIsPureMoveable(const V2Func *fn, const V2Inst *in) {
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
    case V2_OP_USER_PTR: case V2_OP_RODATA_ADDR: case V2_OP_LOAD_CB:
      return 1;
    case V2_OP_PIXEL_REDUCE:
      return (in->aux0 & 0x100u) == 0u;
    case V2_OP_CB_LOAD: {
      // Single-dword read-only constant-space CB load (no trailing RESULT_PART coupling)
      if ((in->aux0 & 0xffu) != 1u || in->nargs < 1u) return 0;
      V2Val cb = fn->args[in->arg_off];
      if (cb < fn->nval && (fn->insts[fn->def_inst[cb]].flags & V2_F_CONST_SPACE)) return 1;
      return (in->flags & V2_F_CONST_SPACE) != 0u;
    }
    default:
      return 0;
  }
}

void gpuc2WaveScopeCluster(V2Func *fn) {
  if (!fn || fn->oom || !fn->c || !fn->c->tg64 || fn->nrpo == 0u) return;

  uint32_t max_exc = (fn->c->p && fn->c->p->lds_bytes <= 32576u) ? 10u : 4u;
  uint8_t *dep_val = (uint8_t *)calloc(fn->nval ? fn->nval : 1u, 1u);
  if (!dep_val) return;

  enum { WS_MAX_PART = 128u, WS_MAX_DEP = 160u };
  uint32_t bef[WS_MAX_PART], exc[12], aft[WS_MAX_PART], dep_list[WS_MAX_DEP];

  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    uint32_t b = fn->rpo[ri];
    V2Block *bk = &fn->blocks[b];
    if (bk->ninst < 3u) continue;

    // Two passes per block catch chained barrier waves
    for (int pass = 0; pass < 2; pass++) {
      int changed = 0;
      for (uint32_t k = 0; k < bk->ninst; k++) {
        const V2Inst *ik = &fn->insts[bk->insts[k]];
        if (!wsIsTg64Exch(ik)) continue;

        uint32_t nbef = 0u, nexc = 0u, naft = 0u, ndep = 0u;
        exc[nexc++] = bk->insts[k];
        if (ik->dst < fn->nval) { dep_val[ik->dst] = 1u; dep_list[ndep++] = ik->dst; }
        uint32_t last_exch_j = k;
        uint32_t last_nbef = 0u, last_naft = 0u;

        for (uint32_t j = k + 1u; j < bk->ninst && (j - k) < WS_MAX_PART && nexc < max_exc; j++) {
          uint32_t jid = bk->insts[j];
          const V2Inst *ij = &fn->insts[jid];
          if (ij->flags & V2_F_DEAD) {
            if (naft < WS_MAX_PART) aft[naft++] = jid; else break;
            continue;
          }
          int reads_dep = 0;
          for (uint32_t a = 0; a < ij->nargs; a++) {
            V2Val av = fn->args[ij->arg_off + a];
            if (av < fn->nval && dep_val[av]) { reads_dep = 1; break; }
          }
          if (wsIsTg64Exch(ij)) {
            if (reads_dep) break;
            exc[nexc++] = jid;
            if (ij->dst < fn->nval && ndep < WS_MAX_DEP) { dep_val[ij->dst] = 1u; dep_list[ndep++] = ij->dst; }
            last_exch_j = j;
            last_nbef = nbef;
            last_naft = naft;
          } else if (wsIsPureMoveable(fn, ij)) {
            if (reads_dep) {
              if (naft >= WS_MAX_PART || ndep >= WS_MAX_DEP) break;
              aft[naft++] = jid;
              if (ij->dst < fn->nval) { dep_val[ij->dst] = 1u; dep_list[ndep++] = ij->dst; }
            } else {
              if (nbef >= WS_MAX_PART) break;
              bef[nbef++] = jid;
            }
          } else {
            break;
          }
        }

        for (uint32_t d = 0; d < ndep; d++) dep_val[dep_list[d]] = 0u;

        if (nexc >= 2u && (last_nbef > 0u || last_naft > 0u)) {
          uint32_t w = k;
          for (uint32_t i = 0; i < last_nbef; i++) bk->insts[w++] = bef[i];
          for (uint32_t i = 0; i < nexc; i++) bk->insts[w++] = exc[i];
          for (uint32_t i = 0; i < last_naft; i++) bk->insts[w++] = aft[i];
          changed = 1;
          k = last_exch_j;
        } else if (nexc >= 2u) {
          k = last_exch_j;
        }
      }
      if (!changed) break;
    }
  }
  free(dep_val);
}
