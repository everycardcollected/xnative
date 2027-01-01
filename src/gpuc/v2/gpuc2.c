// gpuc2 top-level driver & opt-in allowlist integration with gpuc1.
// Controlled by XNATIVE_GPUC2:
//   - unset / "0"  : disabled (100% gpuc1 byte-identical!)
//   - "1" / "all"  : try gpuc2 on all shaders, fall back cleanly to gpuc1 on GPU2_FALLBACK
//   - comma-separated tokens (supports negation with '!'):
//       cs | vs | ps | ms           : match stage
//       <stage|all>:R/D             : shard match ((fnv32 % D) == R) for fast bisect
//       <8-hex>                     : match exact FNV-1a key32
//   - XNATIVE_GPUC2_STRICT=1  : treat GPU2_FALLBACK as GPU_REFUSED (for coverage audits)
#include "v2.h"
#include "../../../include/shader.h"
#include "../backend/dxil_emit.h"
#include "xn_between.h"
void (*gpuc2TextFuncTap)(const V2Func *fn);
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int v2MatchTok(const char *tok, size_t n, const gpuProgram *p, uint32_t fnv, const char hex[16]) {
  if (n == 0u) return 0;
  const char *st = (p->stage == GPU_COMPUTE) ? "cs" : (p->stage == GPU_VERTEX) ? "vs" :
                   (p->stage == GPU_PIXEL) ? "ps" : (p->stage == GPU_MESH) ? "ms" : "";
  const char *col = memchr(tok, ':', n);
  if (col) {
    size_t pn = (size_t)(col - tok);
    int stage_ok = (pn == 3u && !memcmp(tok, "all", 3)) || (pn == 2u && !memcmp(tok, st, 2));
    if (!stage_ok) return 0;
    unsigned rem = 0u, div = 0u;
    char buf[32];
    size_t rn = n - pn - 1u;
    if (rn == 0u || rn >= sizeof buf) return 0;
    memcpy(buf, col + 1, rn); buf[rn] = '\0';
    if (sscanf(buf, "%u/%u", &rem, &div) == 2 && div > 0u) return (fnv % div) == rem;
    return 0;
  }
  if ((n == 1u && tok[0] == '1') || (n == 3u && !memcmp(tok, "all", 3))) return 1;
  if (n == 2u && !memcmp(tok, st, 2)) return 1;
  if (n == 8u && !memcmp(tok, hex, 8)) return 1;
  return 0;
}

int gpuc2Enabled(const gpuProgram *p, const gpuOptions *o) {
  if (o && o->rt_native) return 0;   // only gpuc1 (compile/rt.c) lowers ray loops; v2 would emit the guest's walk, which finds an empty scene
  const char *env = getenv("XNATIVE_GPUC2");
  if (!env || !env[0] || !strcmp(env, "0")) return 0;
  if (!strcmp(env, "1") || !strcmp(env, "all")) return 1;
  uint32_t fnv = gpuCodeHash32(p);
  char hex[16];
  snprintf(hex, sizeof hex, "%08x", fnv);
  int on = 0, saw_pos = 0;
  for (const char *q = env; *q; ) {
    const char *c = strchr(q, ',');
    size_t n = c ? (size_t)(c - q) : strlen(q);
    if (n > 0u) {
      if (q[0] == '!') {
        if (!saw_pos) on = 1;
        if (v2MatchTok(q + 1, n - 1u, p, fnv, hex)) on = 0;
      } else {
        saw_pos = 1;
        if (v2MatchTok(q, n, p, fnv, hex)) on = 1;
      }
    }
    if (!c) break;
    q = c + 1;
  }
  return on;
}

int gpuc2MscEnabled(const gpuProgram *p, const gpuOptions *o) {
  if (!p || (p->stage != GPU_COMPUTE && p->stage != GPU_PIXEL && p->stage != GPU_VERTEX && p->stage != GPU_MESH)) return 0;
  if ((p->stage == GPU_VERTEX && (p->flags & GPU_F_RECT)) || (p->flags & GPU_F_CONSERVATIVE)) return 0;
  if ((p->stage == GPU_MESH || p->stage == GPU_VERTEX) && (!o || !o->compact_attrs)) return 0;
  if (o && (o->no_msc || o->rt_native || o->rawpages || o->readthrough || o->gpu_tripwires || o->fault_trap)) return 0;
  if (gpucLightBeams(p)) return 0;   // its faster text exists only as Metal text
  const char *env = getenv(p->stage == GPU_VERTEX ? "XNATIVE_MSC_VS" :
                           p->stage == GPU_MESH ? "XNATIVE_MSC_MESH" :
                           p->stage == GPU_PIXEL ? "XNATIVE_MSC_PS" : "XNATIVE_MSC_CS");
  if (!env || !env[0] || !strcmp(env, "0")) return 0;
  if (!strcmp(env, "1") || !strcmp(env, "all")) return 1;
  uint32_t fnv = gpuCodeHash32(p);
  char hex[16];
  snprintf(hex, sizeof hex, "%08x", fnv);
  int on = 0, saw_pos = 0;
  for (const char *q = env; *q; ) {
    const char *c = strchr(q, ',');
    size_t n = c ? (size_t)(c - q) : strlen(q);
    if (n > 0u) {
      if (q[0] == '!') {
        if (!saw_pos) on = 1;
        if (v2MatchTok(q + 1, n - 1u, p, fnv, hex)) on = 0;
      } else {
        saw_pos = 1;
        if (v2MatchTok(q, n, p, fnv, hex)) on = 1;
      }
    }
    if (!c) break;
    q = c + 1;
  }
  return on;
}

static void v2DiagDump(const V2Func *fn) {
  static const char *const kOps[] = {
    [V2_OP_NOP] = "NOP", [V2_OP_PARAM] = "PARAM", [V2_OP_CONST] = "CONST",
    [V2_OP_PHI] = "PHI", [V2_OP_PSEL] = "PSEL", [V2_OP_SELECT] = "SELECT",
    [V2_OP_COPY] = "COPY", [V2_OP_BITCAST] = "BITCAST", [V2_OP_PACK2] = "PACK2",
    [V2_OP_EXTRACT_LO] = "EXLO", [V2_OP_EXTRACT_HI] = "EXHI", [V2_OP_RESULT_PART] = "RPART",
    [V2_OP_BOOL_NOT] = "NOT", [V2_OP_BOOL_AND] = "AND", [V2_OP_BOOL_OR] = "OR",
    [V2_OP_BOOL_XOR] = "XOR", [V2_OP_BOOL_ANDN2] = "ANDN2", [V2_OP_BOOL_ORN2] = "ORN2",
    [V2_OP_BOOL_NAND] = "NAND", [V2_OP_BOOL_NOR] = "NOR", [V2_OP_BOOL_XNOR] = "XNOR",
    [V2_OP_WQM] = "WQM", [V2_OP_NONHELPER] = "NONH", [V2_OP_SALU] = "SALU",
    [V2_OP_VALU] = "VALU", [V2_OP_MUL_LEGACY] = "MULL", [V2_OP_MAD_LEGACY] = "MADL",
    [V2_OP_CMP] = "CMP", [V2_OP_CARRY_ADD] = "CADD", [V2_OP_CARRY_SUB] = "CSUB",
    [V2_OP_CARRY_OUT] = "COUT", [V2_OP_ANY] = "ANY", [V2_OP_BALLOT] = "BALLOT",
    [V2_OP_MASK_BIT] = "MBIT", [V2_OP_READFIRSTLANE] = "RFL", [V2_OP_READLANE] = "RLANE",
    [V2_OP_WRITELANE] = "WLANE", [V2_OP_MBCNT] = "MBCNT", [V2_OP_PERMLANE] = "PLM",
    [V2_OP_DPP] = "DPP", [V2_OP_DPP_VALID] = "DPPV", [V2_OP_PIXEL_REDUCE] = "PRED",
    [V2_OP_USER_PTR] = "UPTR", [V2_OP_RODATA_ADDR] = "RODATA", [V2_OP_SMEM_LOAD] = "SMEM",
    [V2_OP_LOAD_WB] = "LWB", [V2_OP_WB_LOAD] = "WBLD", [V2_OP_LOAD_CB] = "LCB",
    [V2_OP_CB_LOAD] = "CBLD", [V2_OP_LOAD_BD] = "LBD", [V2_OP_BD_LOAD] = "BDLD",
    [V2_OP_BD_STORE] = "BDST", [V2_OP_BUF_LOAD] = "BLD", [V2_OP_BUF_STORE] = "BST",
    [V2_OP_BUF_ATOMIC] = "BATM", [V2_OP_GLOBAL_LOAD] = "GLD", [V2_OP_GLOBAL_STORE] = "GST",
    [V2_OP_GLOBAL_ATOMIC] = "GATM", [V2_OP_RESOLVE_VIEW] = "RVIEW", [V2_OP_RESOLVE_SAMP] = "RSAMP",
    [V2_OP_IMG_OP] = "IMG", [V2_OP_BVH_INTERSECT] = "BVH", [V2_OP_LDS_OP] = "LDS",
    [V2_OP_INTERP] = "INTERP", [V2_OP_VFETCH] = "VFETCH", [V2_OP_SENDMSG] = "SMSG",
    [V2_OP_EXPORT] = "EXP", [V2_OP_KILL] = "KILL", [V2_OP_BARRIER] = "BAR",
    [V2_OP_FENCE] = "FENCE", [V2_OP_SET_MODE] = "MODE", [V2_OP_JUMP] = "JMP",
    [V2_OP_BRANCH] = "BR", [V2_OP_END] = "END", [V2_OP_TABLE] = "TABLE",
  };
  _Static_assert(sizeof kOps / sizeof *kOps == V2_OP_COUNT, "Missing V2 operation name");
  uint32_t n_psel = 0, d_true = 0, d_other = 0, d_false = 0, d_none = 0, p_phi = 0;
  uint32_t n_smem = 0, n_smem_u = 0, n_cb = 0, n_lwb = 0, n_wbld = 0, n_rfl = 0, n_sgphi = 0, n_sgphi_u = 0;
  uint32_t true_root[V2_OP_COUNT] = {0};
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_PSEL) {
      n_psel++;
      BddId dm = (fn->val_demand && in->dst < fn->nval_demand) ? fn->val_demand[in->dst] : BDD_NONE;
      V2Val pv = fn->args[in->arg_off];
      if (dm == BDD_TRUE) d_true++;
      else if (dm == BDD_FALSE) d_false++;
      else if (dm == BDD_NONE) d_none++;
      else d_other++;
      if (pv < fn->nval && fn->insts[fn->def_inst[pv]].kind == V2_OP_PHI) p_phi++;
    } else if (in->kind == V2_OP_SMEM_LOAD) {
      if (!(in->aux0 & 0x100u)) { n_smem++; if (in->flags & V2_F_UNIFORM_OP) n_smem_u++; }
    } else if (in->kind == V2_OP_CB_LOAD) {
      n_cb++;
    } else if (in->kind == V2_OP_LOAD_WB) {
      n_lwb++;
    } else if (in->kind == V2_OP_WB_LOAD) {
      n_wbld++;
    } else if (in->kind == V2_OP_READFIRSTLANE) {
      n_rfl++;
    } else if (in->kind == V2_OP_PHI && in->reg < R_SCC && in->type != V2_T_BOOL) {
      n_sgphi++; if (in->uni >= V2_UNI_SIMD32) n_sgphi_u++;
    }
    BddId dout = (in->dst < fn->nval_demand) ? fn->val_demand[in->dst] : BDD_TRUE;
    if (fn->val_demand && (dout != BDD_TRUE || in->dst == V2_VAL_NONE)) {
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val av = fn->args[in->arg_off + a];
        if (av < fn->nval_demand && fn->val_demand[av] == BDD_TRUE && fn->insts[fn->def_inst[av]].type != V2_T_BOOL) {
          if (in->kind < V2_OP_COUNT) true_root[in->kind]++;
          break;
        }
      }
    }
  }
  uint32_t n_hdr = 0, n_wf = 0, n_wf_impl = 0;
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->header) continue;
    n_hdr++;
    if (bk->nsucc == 2 && (bk->succ[0] == (int32_t)b || bk->succ[1] == (int32_t)b)) {
      int hr = 0, hi = 0;
      for (uint32_t k = 0; k < bk->ninst; k++) {
        const V2Inst *in = &fn->insts[bk->insts[k]];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_READFIRSTLANE) hr = 1;
        if (in->kind == V2_OP_IMG_OP) {
          const char *nm = fn->c->op[in->aux0].i.row->name;
          if (!strcmp(nm, "image_get_lod") ||
              (!strncmp(nm, "image_sample", 12) && !strstr(nm, "_lz") && !strstr(nm, "_l") && !strstr(nm, "_d"))) hi = 1;
        }
      }
      if (hr) { n_wf++; if (hi) n_wf_impl++; }
    }
  }
  fprintf(stderr, "[V2DIAG %08x w=%u blk=%u] bdd=(%u/%u oom=%d) psel=(live=%u elim=%u | T=%u O=%u F=%u N=%u pvPhi=%u)\n",
          gpuCodeHash32(fn->c->p), fn->c->p->words, fn->nblock, fn->bdd.nnodes, fn->bdd.nvars, fn->bdd.oom,
          n_psel, fn->stat_psel_elim, d_true, d_other, d_false, d_none, p_phi);
  fprintf(stderr, "  smem=(ld:%u/%u wb:%u/%u cb:%u sgphi:%u/%u rfl:%u) wf=(%u/%u) loops=(hdr:%u self_wf:%u impl:%u) true_roots:",
          n_smem_u, n_smem, n_lwb, n_wbld, n_cb, n_sgphi_u, n_sgphi, n_rfl,
          fn->stat_wf_elim, fn->stat_wf_found, n_hdr, n_wf, n_wf_impl);
  for (int k = 0; k < V2_OP_COUNT; k++) if (true_root[k]) fprintf(stderr, " %s=%u", kOps[k], true_root[k]);
  fprintf(stderr, "\n");
}

// Reuses gpuc1's frontend analysis (programRead + flow + fence/lds/barrier flow) then runs gpuc2!
int gpuc2TranslateFromCtx(const C *c, char **text, size_t *n, gpuReflect *r, char why[160]) {
  V2Func fn;
  int rc = gpuc2Build(c, &fn);
  if (rc != GPU2_OK) {
    snprintf(why, 160, "%s", fn.fallback_why[0] ? fn.fallback_why : "build fallback");
    v2FuncFree(&fn);
    return rc;
  }

  char verr[160] = "";
  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    snprintf(why, 160, "v2 verify(post-build): %s", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }

  gpuc2Optimize(&fn);
  if (gpuc2FinalizeInterpF16(&fn, why) != 0) { v2FuncFree(&fn); return GPU2_FALLBACK; }
  if (getenv("XNATIVE_GPUC2_DIAG")) v2DiagDump(&fn);

  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    snprintf(why, 160, "v2 verify(post-opt): %s", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }

  // Post-optimization Wave64 single/tg64 soundness check (matches state.c:16, lanes.c:11/:72, lds.c:24)
  if ((c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH) && c->wave64 && !c->dual) {
    if (!c->tg64) {
      if (fn.halves && !v2HalvesApart(&fn, NULL)) { v2FuncFree(&fn); return GPU2_NEED_DUAL; }
      for (uint32_t i = 0; i < fn.ninst; i++) {
        const V2Inst *in = &fn.insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BALLOT || in->kind == V2_OP_READLANE ||
            (in->kind == V2_OP_BARRIER && (in->aux0 & 0x100u))) {
          if (getenv("XNATIVE_GPUC2_DIAG")) {
            fprintf(stderr, "  [V2 NEED_DUAL single] inst=%u kind=%u blk=%u reg=%u aux0=0x%x src_op=%u (%s) dst=%u\n",
                    i, in->kind, in->block, in->reg, in->aux0, in->src_op,
                    (in->src_op < c->nop) ? c->op[in->src_op].i.row->name : "synth", in->dst);
            for (uint32_t j = 0; j < fn.ninst; j++) {
              const V2Inst *u = &fn.insts[j];
              if (u->flags & V2_F_DEAD) continue;
              for (uint32_t a = 0; a < u->nargs; a++) {
                if (fn.args[u->arg_off + a] == in->dst) {
                  fprintf(stderr, "    used by inst=%u kind=%u blk=%u reg=%u src_op=%u (%s)\n",
                          j, u->kind, u->block, u->reg, u->src_op,
                          (u->src_op < c->nop) ? c->op[u->src_op].i.row->name : "synth");
                  for (uint32_t k2 = 0; k2 < fn.ninst; k2++) {
                    const V2Inst *u2 = &fn.insts[k2];
                    if (u2->flags & V2_F_DEAD) continue;
                    for (uint32_t a2 = 0; a2 < u2->nargs; a2++)
                      if (fn.args[u2->arg_off + a2] == u->dst)
                        fprintf(stderr, "      -> inst=%u kind=%u blk=%u src_op=%u (%s)\n",
                                k2, u2->kind, u2->block, u2->src_op,
                                (u2->src_op < c->nop) ? c->op[u2->src_op].i.row->name : "synth");
                  }
                }
              }
            }
          }
          v2FuncFree(&fn);
          return GPU2_NEED_DUAL;
        }
      }
    } else {
      if ((c->waveSplit > 1u && (fn.uses_lds || fn.uses_barriers)) ||
          (fn.uses_lds && c->p->lds_bytes > 32684u)) {
        v2FuncFree(&fn);
        return GPU2_NEED_DUAL;
      }
      for (uint32_t i = 0; i < fn.ninst; i++) {
        const V2Inst *in = &fn.insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_READLANE && in->nargs >= 2u) {
          V2Val lv = fn.args[in->arg_off + 1u];
          if (lv < fn.nval && fn.insts[fn.def_inst[lv]].uni < V2_UNI_WAVE) {
            v2FuncFree(&fn);
            return GPU2_NEED_DUAL;
          }
        }
      }
    }
  }

  BindPlan bp;
  gpuc2BindPlanInit(&bp);
  int have_bp = gpuc2PlanBindings(&fn, &bp);
  if (have_bp && getenv("XNATIVE_GPUC2_BIND_DIAG")) {
    char lbl[32];
    snprintf(lbl, sizeof lbl, "%08x", gpuCodeHash32(c->p));
    gpuc2BindPlanDump(&bp, stderr, lbl);
  }

  Text out = {0};
  rc = gpuc2EmitBound(&fn, NULL, NULL, &out, r, why);
  v2FuncFree(&fn);
  if (rc != GPU2_OK) {
    gpuc2BindPlanFree(&bp);
    free(out.p);
    return rc;
  }

  if (have_bp && r) {
    memcpy(r->bind_plan_digest, bp.plan_digest, sizeof r->bind_plan_digest);
    r->bind_plan_flags    = bp.plan_flags;
    r->bind_nslots        = (uint16_t)(bp.nslots > UINT16_MAX ? UINT16_MAX : bp.nslots);
    r->bind_n_static_cb   = (uint16_t)(bp.n_static_cb > UINT16_MAX ? UINT16_MAX : bp.n_static_cb);
    r->bind_n_static_view = (uint16_t)(bp.n_static_view > UINT16_MAX ? UINT16_MAX : bp.n_static_view);
    r->bind_n_static_samp = (uint16_t)(bp.n_static_samp > UINT16_MAX ? UINT16_MAX : bp.n_static_samp);
    r->bind_n_static_buf  = (uint16_t)(bp.n_static_buf > UINT16_MAX ? UINT16_MAX : bp.n_static_buf);
    r->bind_n_dynamic     = (uint16_t)(bp.n_dynamic > UINT16_MAX ? UINT16_MAX : bp.n_dynamic);
    r->bind_n_escaped     = (uint16_t)(bp.n_escaped > UINT16_MAX ? UINT16_MAX : bp.n_escaped);
  }
  gpuc2BindPlanFree(&bp);

  *text = out.p;
  *n = out.n;
  return GPU2_OK;
}

int gpuc2TranslateBoundFromCtx(const C *c, const VariantProof *vp, char **text, size_t *n,
                               gpuReflect *r, BindPlan *bp_out, char why[160]) {
  V2Func fn;
  int rc = gpuc2Build(c, &fn);
  if (rc != GPU2_OK) {
    snprintf(why, 160, "%s", fn.fallback_why[0] ? fn.fallback_why : "build fallback");
    v2FuncFree(&fn);
    return rc;
  }

  char verr[160] = "";
  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    snprintf(why, 160, "v2 verify(post-build): %s", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }

  gpuc2Optimize(&fn);
  if ((c->p->forms & SHADER_FORM_FIRST) && gpuc2FirstLane(&fn)) v2DropUnread(&fn);
  if (gpuc2FinalizeInterpF16(&fn, why) != 0) { v2FuncFree(&fn); return GPU2_FALLBACK; }
  if (getenv("XNATIVE_GPUC2_DIAG")) v2DiagDump(&fn);

  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    snprintf(why, 160, "v2 verify(post-opt): %s", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }

  // Post-optimization Wave64 single/tg64 soundness check
  if ((c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH) && c->wave64 && !c->dual) {
    if (!c->tg64) {
      if (fn.halves && !v2HalvesApart(&fn, NULL)) { v2FuncFree(&fn); return GPU2_NEED_DUAL; }
      for (uint32_t i = 0; i < fn.ninst; i++) {
        const V2Inst *in = &fn.insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_BALLOT || in->kind == V2_OP_READLANE ||
            (in->kind == V2_OP_BARRIER && (in->aux0 & 0x100u))) {
          v2FuncFree(&fn);
          return GPU2_NEED_DUAL;
        }
      }
    } else {
      if ((c->waveSplit > 1u && (fn.uses_lds || fn.uses_barriers)) ||
          (fn.uses_lds && c->p->lds_bytes > 32684u)) {
        v2FuncFree(&fn);
        return GPU2_NEED_DUAL;
      }
      for (uint32_t i = 0; i < fn.ninst; i++) {
        const V2Inst *in = &fn.insts[i];
        if (in->flags & V2_F_DEAD) continue;
        if (in->kind == V2_OP_READLANE && in->nargs >= 2u) {
          V2Val lv = fn.args[in->arg_off + 1u];
          if (lv < fn.nval && fn.insts[fn.def_inst[lv]].uni < V2_UNI_WAVE) {
            v2FuncFree(&fn);
            return GPU2_NEED_DUAL;
          }
        }
      }
    }
  }

  BindPlan bp;
  gpuc2BindPlanInit(&bp);
  int have_bp = gpuc2PlanBindings(&fn, &bp);
  if (have_bp && vp) gpuc2ReoptMulLegacy(&fn, &bp, vp);
  if (have_bp && getenv("XNATIVE_GPUC2_BIND_DIAG")) {
    char lbl[32];
    snprintf(lbl, sizeof lbl, "%08x", gpuCodeHash32(c->p));
    gpuc2BindPlanDump(&bp, stderr, lbl);
  }

  Text out = {0};
  if (gpuc2TextFuncTap) gpuc2TextFuncTap(&fn);
  rc = gpuc2EmitBound(&fn, have_bp ? &bp : NULL, vp, &out, r, why);
  v2FuncFree(&fn);
  if (rc != GPU2_OK) {
    gpuc2BindPlanFree(&bp);
    free(out.p);
    return rc;
  }

  if (have_bp && r) {
    memcpy(r->bind_plan_digest, bp.plan_digest, sizeof r->bind_plan_digest);
    r->bind_plan_flags    = bp.plan_flags;
    r->bind_nslots        = (uint16_t)(bp.nslots > UINT16_MAX ? UINT16_MAX : bp.nslots);
    r->bind_n_static_cb   = (uint16_t)(bp.n_static_cb > UINT16_MAX ? UINT16_MAX : bp.n_static_cb);
    r->bind_n_static_view = (uint16_t)(bp.n_static_view > UINT16_MAX ? UINT16_MAX : bp.n_static_view);
    r->bind_n_static_samp = (uint16_t)(bp.n_static_samp > UINT16_MAX ? UINT16_MAX : bp.n_static_samp);
    r->bind_n_static_buf  = (uint16_t)(bp.n_static_buf > UINT16_MAX ? UINT16_MAX : bp.n_static_buf);
    r->bind_n_dynamic     = (uint16_t)(bp.n_dynamic > UINT16_MAX ? UINT16_MAX : bp.n_dynamic);
    r->bind_n_escaped     = (uint16_t)(bp.n_escaped > UINT16_MAX ? UINT16_MAX : bp.n_escaped);
    // The caller clears this flag if it cannot extract every slot.
    r->img_wr_static      = bp.img_wr_static ? 1u : 0u;
  }
  if (bp_out) {
    if (have_bp) *bp_out = bp;
    else gpuc2BindPlanInit(bp_out);
  } else {
    gpuc2BindPlanFree(&bp);
  }

  *text = out.p;
  *n = out.n;
  return GPU2_OK;
}

// The executor can enumerate all image writes only if every static write slot has a matching UAV entry.
static int gpuc2ImgStaticAbiOk(const BindPlan *bp, const DxilAbi *abi) {
  if (!bp || !abi || !bp->img_wr_static || abi->n_res_heap > DXIL_MAX_RES_HEAP) return 0;
  for (uint32_t i = 0; i < bp->nuses; i++) {
    const BindUse *u = &bp->uses[i];
    if (u->opcode_class != BIND_OP_VIEW || !(u->flags & BIND_F_STATIC) || !(u->flags & BIND_F_WRITE)) continue;
    if (u->slot == UINT32_MAX || u->slot >= 0xfffeu) return 0;
    int found = 0;
    for (uint32_t j = 0; j < abi->n_res_heap && !found; j++)
      found = abi->res_heap[j].kind == DX_BIND_UAV && abi->res_heap[j].bp_slot == u->slot;
    if (!found) return 0;
  }
  return 1;
}

int gpuc2CompileMscFromCtx(const C *c, const VariantProof *vp, uint8_t **out_mlib, size_t *out_mlib_len,
                           void **out_abi, uint32_t *out_abi_bytes,
                           gpuReflect *r, BindPlan *bp_out, char why[160]) {
  int is_pixel = (c && c->p && c->p->stage == GPU_PIXEL);
  if (!c || !c->p || (c->p->stage != GPU_COMPUTE && c->p->stage != GPU_MESH && c->p->stage != GPU_VERTEX && !is_pixel) || c->dual || c->needDual) {
    if (why) snprintf(why, 160, "msc: unsupported stage/dual");
    return GPU2_FALLBACK;
  }
  V2Func fn;
  int rc = gpuc2Build(c, &fn);
  if (rc != GPU2_OK) {
    if (why) snprintf(why, 160, "%s", fn.fallback_why[0] ? fn.fallback_why : "build fallback");
    v2FuncFree(&fn);
    return rc;
  }
  char verr[160] = "";
  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    if (why) snprintf(why, 160, "v2 verify(post-build): %s", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }
  fn.msc_route = 1;
  // Between the phases of this route a more urgent translation may run on another thread (xn_between.h): what this
  // one has is in `fn` and, inside the optimizer, in thread-local state.
  xnBetween(XN_BETWEEN_STEP);
  gpuc2Optimize(&fn);
  xnBetween(XN_BETWEEN_STEP);
  {
    char fwhy[160] = "";
    if (gpuc2FinalizeInterpF16(&fn, fwhy) != 0) {
      if (why) snprintf(why, 160, "%s", fwhy);
      v2FuncFree(&fn);
      return GPU2_FALLBACK;
    }
  }
  if (c->p->stage == GPU_MESH && (c->p->forms & SHADER_MESH_FORM_WIRE)) {   // refused: the caller gets the text route's program, which has no table of bindings, and leaves it (gfx_pso.c)
    char wwhy[160] = "";
    if (!v2WireForm(&fn, wwhy)) { fprintf(stderr, "[WIRES] 3: %s\n", wwhy); if (why) snprintf(why, 160, "%s", wwhy); v2FuncFree(&fn); return GPU2_FALLBACK; }
  }
  if (c->p->stage == GPU_COMPUTE && (c->p->forms & SHADER_FORM_ROAD)) {   // refused as above (roadStage, gfx_pso.c)
    char rwhy[160] = "";
    if (!v2RoadForm(&fn, rwhy)) { fprintf(stderr, "[SMOOTH_ROAD] %s\n", rwhy[0] ? rwhy : "road form: no memory"); if (why) snprintf(why, 160, "%s", rwhy); v2FuncFree(&fn); return GPU2_FALLBACK; }
  }
  if (gpuc2Verify(&fn, verr, sizeof verr) != 0) {
    if (why) snprintf(why, 160, "v2 verify(post-opt): %s", verr);
    if (c->p->stage == GPU_MESH && c->p->forms) fprintf(stderr, "[WIRES] 3: %s\n", verr);
    if (c->p->stage == GPU_COMPUTE && (c->p->forms & SHADER_FORM_ROAD)) fprintf(stderr, "[SMOOTH_ROAD] %s\n", verr);
    v2FuncFree(&fn);
    return GPU2_FALLBACK;
  }
  if (fn.halves && !v2HalvesApart(&fn, NULL)) {   // as in the text route: a mask was taken for itself, but the two halves of the wave can't run apart
    if (why) snprintf(why, 160, "wave64-cross-half");
    v2FuncFree(&fn);
    return GPU2_NEED_DUAL;
  }

  BindPlan bp;
  gpuc2BindPlanInit(&bp);
  int have_bp = gpuc2PlanBindings(&fn, &bp);
  if (!have_bp) {
    gpuc2BindPlanFree(&bp);
    v2FuncFree(&fn);
    if (why) snprintf(why, 160, "msc: no BindPlan");
    return GPU2_FALLBACK;
  }
  (void)v2RowsOnce(&fn);
  if (vp) gpuc2ReoptMulLegacy(&fn, &bp, vp);

  DxilAbi abi;
  memset(&abi, 0, sizeof abi);
  uint8_t *mlib = NULL;
  size_t mlib_len = 0;
  if (r) memset(r, 0, sizeof *r);
  xnBetween(XN_BETWEEN_STEP);
  rc = gpuc2EmitDxilEx(&fn, &bp, vp, r, &mlib, &mlib_len, &abi, why);
  if (rc != GPU2_OK || !mlib || !mlib_len) {
    // Preserve the reason for the refusal.
    if (why && !why[0]) snprintf(why, 160, "msc: DXIL emit %s (rc %d, %zu bytes)", rc == GPU2_NEED_DUAL ? "needs dual wave64" : "refused", rc, mlib_len);
    free(mlib);
    gpuc2BindPlanFree(&bp);
    v2FuncFree(&fn);
    return rc == GPU2_NEED_DUAL ? rc : GPU2_FALLBACK;
  }

  // Dispatch reads the ABI again after choosing a fixed format. Keep it and reflection together.
  if (c->p->stage == GPU_COMPUTE && (c->p->forms & SHADER_FORM_HELP) && (c->p->flags & GPU_F_WAVE32) &&
      abi.gx == 32 && abi.gy == 1 && abi.gz == 1 && (!r || r->wave_split <= 1)) {
    xnBetween(XN_BETWEEN_OUTSIDE_BEGIN);
    int changed = gpuHelpLibrary(&mlib, &mlib_len);
    xnBetween(XN_BETWEEN_OUTSIDE_END);
    if (changed) { abi.gx = 8; abi.gy = 4; abi.gz = 3; }
  }
  DxilAbi *abi_copy = (DxilAbi *)malloc(sizeof *abi_copy);
  if (!abi_copy) {
    free(mlib);
    gpuc2BindPlanFree(&bp);
    v2FuncFree(&fn);
    if (why) snprintf(why, 160, "msc: oom abi");
    return GPU2_FALLBACK;
  }
  *abi_copy = abi;

  if (r) {
    r->simd = 32u;
    if (!is_pixel && c->p->stage != GPU_VERTEX) {
      r->group[0] = abi.gx ? abi.gx : 1u;
      r->group[1] = abi.gy ? abi.gy : 1u;
      r->group[2] = abi.gz ? abi.gz : 1u;
    }
    uint32_t stores_mem = r->stores_memory, stores_img = r->stores_image;
    for (uint32_t i = 0; i < fn.ninst; i++) {
      const V2Inst *in = &fn.insts[i];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC || in->kind == V2_OP_BD_STORE ||
          in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC)
        stores_mem = 1u;
      else if (in->kind == V2_OP_IMG_OP && in->aux0 < c->nop) {
        const char *inm = c->op[in->aux0].i.row->name;
        if (strstr(inm, "store") || strstr(inm, "atomic")) stores_img = 1u;
      }
    }
    for (uint32_t i = 0; i < abi.n_res_heap; i++) {
      uint8_t k = abi.res_heap[i].kind;
      if (k == DX_BIND_SRV) r->reads_views = 1u;
      else if (k == DX_BIND_UAV) stores_img = 1u;
      else if (k == DX_BIND_RAW_UAV || k == DX_BIND_TYPED_UAV) stores_mem = 1u;
    }
    r->stores_memory = stores_mem;
    r->stores_image  = stores_img;
    r->reads_views   = r->reads_views || fn.uses_views;
    r->reads_samplers = (abi.n_samp_heap > 0u) || fn.uses_samplers;
    r->atomic64 = (bp.plan_flags & BIND_PLAN_F_HAS_ATOMIC64) ? 1u : 0u;
    for (uint32_t b = 0; b < fn.nblock; b++) if (fn.blocks[b].reachable && fn.blocks[b].header) r->loops = 1u;
    memcpy(r->bind_plan_digest, bp.plan_digest, sizeof r->bind_plan_digest);
    r->bind_plan_flags    = bp.plan_flags;
    r->bind_nslots        = (uint16_t)(bp.nslots > UINT16_MAX ? UINT16_MAX : bp.nslots);
    r->bind_n_static_cb   = (uint16_t)(bp.n_static_cb > UINT16_MAX ? UINT16_MAX : bp.n_static_cb);
    r->bind_n_static_view = (uint16_t)(bp.n_static_view > UINT16_MAX ? UINT16_MAX : bp.n_static_view);
    r->bind_n_static_samp = (uint16_t)(bp.n_static_samp > UINT16_MAX ? UINT16_MAX : bp.n_static_samp);
    r->bind_n_static_buf  = (uint16_t)(bp.n_static_buf > UINT16_MAX ? UINT16_MAX : bp.n_static_buf);
    r->bind_n_dynamic     = (uint16_t)(bp.n_dynamic > UINT16_MAX ? UINT16_MAX : bp.n_dynamic);
    r->bind_n_escaped     = (uint16_t)(bp.n_escaped > UINT16_MAX ? UINT16_MAX : bp.n_escaped);
    r->img_wr_static      = gpuc2ImgStaticAbiOk(&bp, &abi) ? 1u : 0u;
  }
  v2FuncFree(&fn);
  if (bp_out) *bp_out = bp;
  else gpuc2BindPlanFree(&bp);

  *out_mlib = mlib;
  *out_mlib_len = mlib_len;
  *out_abi = abi_copy;
  *out_abi_bytes = (uint32_t)sizeof(DxilAbi);
  return GPU2_OK;
}
