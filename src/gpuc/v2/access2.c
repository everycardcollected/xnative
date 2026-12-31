// access2.c: Rank 1 Phase 1 — symbolic resource-access program recovery on post-opt V2Func.
#include "v2.h"
#include "access2.h"
#include "tables2.h"
#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>
#include <string.h>

void gpuc2BindPlanInit(BindPlan *p) {
  if (!p) return;
  memset(p, 0, sizeof *p);
}

void gpuc2BindPlanFree(BindPlan *p) {
  if (!p) return;
  free(p->uses);
  memset(p, 0, sizeof *p);
}

int gpuc2BindPlanCopy(BindPlan *dst, const BindPlan *src) {
  if (!dst || !src) return 0;
  gpuc2BindPlanInit(dst);
  *dst = *src;
  dst->uses = NULL;
  dst->cap_uses = 0u;
  if (src->nuses > 0u) {
    dst->uses = (BindUse *)malloc((size_t)src->nuses * sizeof *dst->uses);
    if (!dst->uses) {
      gpuc2BindPlanInit(dst);
      return 0;
    }
    memcpy(dst->uses, src->uses, (size_t)src->nuses * sizeof *dst->uses);
    dst->cap_uses = src->nuses;
  }
  return 1;
}

// ---- Affine 32-bit address expression tracer ----

typedef struct {
  int      ok;
  int      has_user;
  uint16_t user_word;
  int64_t  const_off;
  int      has_dyn;
  V2Val    dyn_val;
  uint32_t dyn_stride;
  uint32_t dyn_bound; // 0 = unbounded; >0 = exclusive max index count
  int      may_wrap;
  int      uniform;
} AddrExpr;

static AddrExpr addrFail(void) {
  return (AddrExpr){ .ok = 0, .user_word = 0xffffu, .dyn_val = V2_VAL_NONE };
}

static AddrExpr addrConst(uint32_t c) {
  return (AddrExpr){
    .ok = 1, .has_user = 0, .user_word = 0xffffu, .const_off = (int64_t)(uint64_t)c,
    .has_dyn = 0, .dyn_val = V2_VAL_NONE, .dyn_stride = 0u, .dyn_bound = 0u, .may_wrap = 0, .uniform = 1
  };
}

static AddrExpr addrDyn(V2Val v, int uniform, uint32_t bound) {
  return (AddrExpr){
    .ok = 1, .has_user = 0, .user_word = 0xffffu, .const_off = 0,
    .has_dyn = 1, .dyn_val = v, .dyn_stride = 1u, .dyn_bound = bound, .may_wrap = 0, .uniform = uniform
  };
}

static AddrExpr addrScale(AddrExpr x, uint32_t factor) {
  if (!x.ok || x.has_user || factor == 0u) return addrFail();
  if (factor > (1u << 20)) return addrFail();
  if (x.has_dyn) {
    uint64_t ns = (uint64_t)x.dyn_stride * (uint64_t)factor;
    if (ns > (1ull << 24)) return addrFail();
    x.dyn_stride = (uint32_t)ns;
  }
  int64_t nc = x.const_off * (int64_t)factor;
  if (nc < -(1ll << 31) || nc > (1ll << 31)) x.may_wrap = 1;
  x.const_off = nc;
  return x;
}

static AddrExpr addrAdd(AddrExpr a, AddrExpr b) {
  if (!a.ok || !b.ok) return addrFail();
  if (a.has_user && b.has_user) return addrFail();
  AddrExpr r = {0};
  r.ok = 1;
  r.uniform = a.uniform && b.uniform;
  r.may_wrap = a.may_wrap || b.may_wrap;
  if (a.has_user) { r.has_user = 1; r.user_word = a.user_word; }
  else if (b.has_user) { r.has_user = 1; r.user_word = b.user_word; }
  else { r.has_user = 0; r.user_word = 0xffffu; }

  int64_t nc = a.const_off + b.const_off;
  if (nc < 0 || nc > 0x7fffffffll) r.may_wrap = 1;
  r.const_off = nc;

  if (a.has_dyn && b.has_dyn) {
    if (a.dyn_val == b.dyn_val) {
      uint64_t ns = (uint64_t)a.dyn_stride + (uint64_t)b.dyn_stride;
      if (ns > (1ull << 24)) return addrFail();
      r.has_dyn = 1;
      r.dyn_val = a.dyn_val;
      r.dyn_stride = (uint32_t)ns;
      r.dyn_bound = (a.dyn_bound && b.dyn_bound) ? (a.dyn_bound < b.dyn_bound ? a.dyn_bound : b.dyn_bound)
                                                 : (a.dyn_bound ? a.dyn_bound : b.dyn_bound);
    } else {
      // Two independent dynamic terms: preserve root if present, but mark as unstrided dynamic/escaped.
      r.has_dyn = 1;
      r.dyn_val = V2_VAL_NONE;
      r.dyn_stride = 0u;
      r.dyn_bound = 0u;
      r.may_wrap = 1;
    }
  } else if (a.has_dyn) {
    r.has_dyn = 1; r.dyn_val = a.dyn_val; r.dyn_stride = a.dyn_stride; r.dyn_bound = a.dyn_bound;
  } else if (b.has_dyn) {
    r.has_dyn = 1; r.dyn_val = b.dyn_val; r.dyn_stride = b.dyn_stride; r.dyn_bound = b.dyn_bound;
  } else {
    r.has_dyn = 0; r.dyn_val = V2_VAL_NONE; r.dyn_stride = 0u; r.dyn_bound = 0u;
  }
  return r;
}

static V2Val unwrapVal(const V2Func *fn, V2Val v) {
  for (int d = 0; d < 16 && v < fn->nval; d++) {
    uint32_t di = fn->def_inst[v];
    if (di >= fn->ninst) break;
    const V2Inst *in = &fn->insts[di];
    if ((in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST) && in->nargs >= 1u) {
      v = fn->args[in->arg_off];
      continue;
    }
    break;
  }
  return v;
}

static int isUserParam(const V2Func *fn, V2Val v, uint16_t *out_word) {
  v = unwrapVal(fn, v);
  if (v >= fn->nval) return 0;
  uint32_t pid = fn->val_prov ? fn->val_prov[v] : 0u;
  if (pid > 0u && pid < fn->nprov && fn->provs[pid].kind == V2_PROV_USER_PTR) {
    if (out_word) *out_word = fn->provs[pid].slot;
    return 1;
  }
  return 0;
}

static V2Val unwrapVal(const V2Func *fn, V2Val v);

static int a2IsConstU32(const V2Func *fn, V2Val v, uint32_t *out) {
  v = unwrapVal(fn, v);
  if (v >= fn->nval) return 0;
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  if (in->kind != V2_OP_CONST || in->type == V2_T_BOOL || in->type == V2_T_U64) return 0;
  if (out) *out = (uint32_t)in->imm64;
  return 1;
}

static AddrExpr traceAddrRec(const V2Func *fn, V2Val v, int depth) {
  if (depth > 16 || v >= fn->nval) return addrFail();
  v = unwrapVal(fn, v);
  if (v >= fn->nval) return addrFail();
  uint32_t di = fn->def_inst[v];
  if (di >= fn->ninst) return addrFail();
  const V2Inst *in = &fn->insts[di];
  int uni = (in->uni >= V2_UNI_SIMD32) ? 1 : 0;

  if (in->kind == V2_OP_CONST) {
    return addrConst((uint32_t)in->imm64);
  }
  uint16_t uw = 0xffffu;
  if (isUserParam(fn, v, &uw)) {
    return (AddrExpr){
      .ok = 1, .has_user = 1, .user_word = uw, .const_off = 0,
      .has_dyn = 0, .dyn_val = V2_VAL_NONE, .dyn_stride = 0u, .dyn_bound = 0u, .may_wrap = 0, .uniform = 1
    };
  }
  if (in->kind == V2_OP_READFIRSTLANE && in->nargs >= 1u) {
    AddrExpr inner = traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
    if (inner.ok && inner.has_user) {
      inner.uniform = 1;
      return inner;
    }
    return addrDyn(v, 1, 0u);
  }
  if (in->kind == V2_OP_SALU && in->aux0 < (uint32_t)V2_NSCALAR_ROWS) {
    const char *sn = v2ScalarRows[in->aux0].name;
    if ((!strcmp(sn, "s_add_u32") || !strcmp(sn, "s_add_i32") || !strcmp(sn, "s_addk_i32")) && in->nargs == 2u) {
      AddrExpr a = traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
      AddrExpr b = traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1);
      // Treat small negative s_addk_i32 or 32-bit wrap conservatively via addrAdd.
      return addrAdd(a, b);
    }
    if (!strcmp(sn, "s_lshl_b32") && in->nargs == 2u) {
      uint32_t sh = 0u;
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &sh) && (sh & 31u) <= 20u) {
        AddrExpr a = traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
        return addrScale(a, 1u << (sh & 31u));
      }
    }
    if ((!strcmp(sn, "s_lshl1_add_u32") || !strcmp(sn, "s_lshl2_add_u32") ||
         !strcmp(sn, "s_lshl3_add_u32") || !strcmp(sn, "s_lshl4_add_u32")) && in->nargs == 2u) {
      uint32_t sh = (uint32_t)(sn[6] - '0');
      AddrExpr a = addrScale(traceAddrRec(fn, fn->args[in->arg_off], depth + 1), 1u << sh);
      AddrExpr b = traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1);
      return addrAdd(a, b);
    }
    if ((!strcmp(sn, "s_mul_i32") || !strcmp(sn, "s_mulk_i32")) && in->nargs == 2u) {
      uint32_t c = 0u;
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &c) && c > 0u && c <= (1u << 20)) {
        return addrScale(traceAddrRec(fn, fn->args[in->arg_off], depth + 1), c);
      }
      if (a2IsConstU32(fn, fn->args[in->arg_off], &c) && c > 0u && c <= (1u << 20)) {
        return addrScale(traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1), c);
      }
    }
    if (!strcmp(sn, "s_and_b32") && in->nargs == 2u) {
      uint32_t m = 0u;
      V2Val other = V2_VAL_NONE;
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &m)) other = fn->args[in->arg_off];
      else if (a2IsConstU32(fn, fn->args[in->arg_off], &m)) other = fn->args[in->arg_off + 1u];
      if (other != V2_VAL_NONE) {
        if ((m == 0xfffffffcu || m == 0xfffffff0u) && other != V2_VAL_NONE) {
          AddrExpr x = traceAddrRec(fn, other, depth + 1);
          if (x.ok && x.has_user && !x.has_dyn && x.const_off >= 0 && ((uint32_t)x.const_off & ~m) == 0u) {
            return x;
          }
        }
        if (m > 0u && m < 0x1000000u && ((m & (m + 1u)) == 0u)) {
          return addrDyn(v, uni, m + 1u);
        }
      }
    }
    if (!strcmp(sn, "s_or_b32") && in->nargs == 2u) {
      uint32_t c = 0u;
      V2Val other = V2_VAL_NONE;
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &c)) other = fn->args[in->arg_off];
      else if (a2IsConstU32(fn, fn->args[in->arg_off], &c)) other = fn->args[in->arg_off + 1u];
      if (other != V2_VAL_NONE && c > 0u && c < 4096u) {
        AddrExpr x = traceAddrRec(fn, other, depth + 1);
        if (x.ok && !x.has_user && x.has_dyn && x.dyn_stride > c && (x.dyn_stride & (x.dyn_stride - 1u)) == 0u &&
            ((uint32_t)x.const_off & c) == 0u) {
          x.const_off += (int64_t)c;
          return x;
        }
      }
    }
    if (!strcmp(sn, "s_mov_b32") && in->nargs >= 1u) {
      return traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
    }
  }
  if (in->kind == V2_OP_VALU && in->aux0 < (uint32_t)V2_NVECTOR_ROWS && in->aux1 == 0u) {
    const char *vn = v2VectorRows[in->aux0].name;
    if ((!strcmp(vn, "v_add_nc_u32") || !strcmp(vn, "v_add_u32")) && in->nargs == 2u) {
      AddrExpr a = traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
      AddrExpr b = traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1);
      AddrExpr r = addrAdd(a, b);
      r.uniform = r.uniform && uni;
      return r;
    }
    if (!strcmp(vn, "v_lshlrev_b32") && in->nargs == 2u) {
      uint32_t sh = 0u;
      if (a2IsConstU32(fn, fn->args[in->arg_off], &sh) && (sh & 31u) <= 20u) {
        AddrExpr x = addrScale(traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1), 1u << (sh & 31u));
        x.uniform = x.uniform && uni;
        return x;
      }
    }
    if (!strcmp(vn, "v_lshl_add_u32") && in->nargs == 3u) {
      uint32_t sh = 0u;
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &sh) && (sh & 31u) <= 20u) {
        AddrExpr a = addrScale(traceAddrRec(fn, fn->args[in->arg_off], depth + 1), 1u << (sh & 31u));
        AddrExpr b = traceAddrRec(fn, fn->args[in->arg_off + 2u], depth + 1);
        AddrExpr r = addrAdd(a, b);
        r.uniform = r.uniform && uni;
        return r;
      }
    }
    if ((!strcmp(vn, "v_mad_u32_u24") || !strcmp(vn, "v_mad_u32_u16")) && in->nargs == 3u) {
      uint32_t c = 0u;
      AddrExpr prod = addrFail();
      if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &c) && c > 0u && c <= (1u << 20)) {
        prod = addrScale(traceAddrRec(fn, fn->args[in->arg_off], depth + 1), c);
      } else if (a2IsConstU32(fn, fn->args[in->arg_off], &c) && c > 0u && c <= (1u << 20)) {
        prod = addrScale(traceAddrRec(fn, fn->args[in->arg_off + 1u], depth + 1), c);
      }
      if (prod.ok) {
        AddrExpr r = addrAdd(prod, traceAddrRec(fn, fn->args[in->arg_off + 2u], depth + 1));
        r.uniform = r.uniform && uni;
        return r;
      }
    }
    if (!strcmp(vn, "v_and_b32") && in->nargs == 2u) {
      uint32_t m = 0u;
      if ((a2IsConstU32(fn, fn->args[in->arg_off + 1u], &m) || a2IsConstU32(fn, fn->args[in->arg_off], &m)) &&
          m > 0u && m < 0x1000000u && ((m & (m + 1u)) == 0u)) {
        return addrDyn(v, uni, m + 1u);
      }
    }
    if (!strcmp(vn, "v_mov_b32") && in->nargs >= 1u) {
      AddrExpr x = traceAddrRec(fn, fn->args[in->arg_off], depth + 1);
      x.uniform = x.uniform && uni;
      return x;
    }
  }
  return addrDyn(v, uni, 0u);
}

// ---- Descriptor origin tracing ----

typedef struct {
  int       ok;
  int       is_static;
  int       is_dynamic;
  int       is_bounded;
  int       is_pure_desc;
  int       is_uniform;
  uint16_t  user_word;
  uint16_t  space;
  uint32_t  first_byte;
  uint32_t  last_exclusive;
  uint32_t  stride;
  uint32_t  dyn_bound;
  uint32_t  smem_insts[8];
  uint32_t  nsmem_insts;
} DescTrace;

static int traceWordOrigin(const V2Func *fn, V2Val wv, uint16_t hint_space,
                           uint16_t *out_uw, uint16_t *out_space, int64_t *out_off,
                           int *out_has_dyn, V2Val *out_dyn_val, uint32_t *out_stride,
                           uint32_t *out_bound, int *out_wrap, int *out_uni, uint32_t *out_smem_id) {
  wv = unwrapVal(fn, wv);
  if (wv >= fn->nval) return 0;
  uint32_t di = fn->def_inst[wv];
  if (di >= fn->ninst) return 0;
  const V2Inst *in = &fn->insts[di];
  uint32_t part = 0u;
  if (in->kind == V2_OP_RESULT_PART && in->nargs >= 1u) {
    part = in->aux0;
    V2Val base = unwrapVal(fn, fn->args[in->arg_off]);
    if (base >= fn->nval) return 0;
    di = fn->def_inst[base];
    if (di >= fn->ninst) return 0;
    in = &fn->insts[di];
  }

  // Inline user SGPR word (no SMEM load needed)
  uint16_t direct_uw = 0xffffu;
  if (part == 0u && isUserParam(fn, wv, &direct_uw)) {
    *out_uw = direct_uw;
    *out_space = BIND_SPACE_USER;
    *out_off = 0;
    *out_has_dyn = 0;
    *out_dyn_val = V2_VAL_NONE;
    *out_stride = 0u;
    *out_bound = 0u;
    *out_wrap = 0;
    *out_uni = 1;
    *out_smem_id = UINT32_MAX;
    return 1;
  }

  if (in->kind != V2_OP_SMEM_LOAD || (in->aux0 & 0x100u) || (in->flags & V2_F_COHERENT) || in->nargs < 3u) return 0;
  V2Val lo = fn->args[in->arg_off];
  V2Val hi = fn->args[in->arg_off + 1u];
  V2Val so = fn->args[in->arg_off + 2u];
  uint32_t hi_c = 0u;
  int64_t imm = (int64_t)in->imm64;
  int uni = (in->uni >= V2_UNI_SIMD32) && ((in->flags & V2_F_UNIFORM_OP) != 0u);

  if (a2IsConstU32(fn, hi, &hi_c)) {
    if ((hi_c >> 8) == 0xc5u) return 0; // .rodata, not descriptor heap
    if (hi_c != 0u) return 0;           // non-zero constant hi -> not 32-bit descriptor aperture
    AddrExpr a = traceAddrRec(fn, lo, 0);
    if (!a.ok) return 0;
    if (in->aux1 == 0u) {
      AddrExpr sb = traceAddrRec(fn, so, 0);
      a = addrAdd(a, sb);
    }
    if (!a.ok || !a.has_user) return 0;
    int64_t off = a.const_off + imm;
    if (off < 0 || off > 0x7fffffffll) a.may_wrap = 1;
    // Match v2_xlate_d32((base + off) & ~3u)
    int64_t aligned = (off >= 0) ? ((off & ~3ll) + (int64_t)part * 4ll) : (off + (int64_t)part * 4ll);
    *out_uw = a.user_word;
    *out_space = (hint_space == BIND_SPACE_SAMPLER) ? BIND_SPACE_SAMPLER : BIND_SPACE_RESOURCE;
    *out_off = aligned;
    *out_has_dyn = a.has_dyn;
    *out_dyn_val = a.dyn_val;
    *out_stride = a.dyn_stride;
    *out_bound = a.dyn_bound;
    *out_wrap = a.may_wrap;
    *out_uni = uni && a.uniform;
    *out_smem_id = di;
    return 1;
  }

  // Direct 64-bit guest VA root pair (user[k], user[k+1])
  uint16_t lo_u = 0xffffu, hi_u = 0xffffu;
  if (isUserParam(fn, lo, &lo_u) && isUserParam(fn, hi, &hi_u) && hi_u == (uint16_t)(lo_u + 1u)) {
    AddrExpr sb = (in->aux1 == 0u) ? traceAddrRec(fn, so, 0) : addrConst(0u);
    if (!sb.ok || sb.has_user) return 0;
    int64_t off = sb.const_off + imm;
    int64_t aligned = (off >= 0) ? ((off & ~3ll) + (int64_t)part * 4ll) : (off + (int64_t)part * 4ll);
    *out_uw = lo_u;
    *out_space = BIND_SPACE_RAW64;
    *out_off = aligned;
    *out_has_dyn = sb.has_dyn;
    *out_dyn_val = sb.dyn_val;
    *out_stride = sb.dyn_stride;
    *out_bound = sb.dyn_bound;
    *out_wrap = sb.may_wrap || (off < 0);
    *out_uni = uni && sb.uniform;
    *out_smem_id = di;
    return 1;
  }

  return 0;
}

static DescTrace traceDescWords(const V2Func *fn, const V2Val *words, uint32_t nw,
                                uint16_t hint_space, const uint8_t *smem_leaked) {
  DescTrace dt;
  memset(&dt, 0, sizeof dt);
  dt.user_word = 0xffffu;
  dt.space = BIND_SPACE_UNKNOWN;
  if (nw == 0u || nw > 8u) return dt;

  // Special case 1: compile-time constant / .rodata static sampler descriptor (already constexpr in emit2)
  {
    int all_const = 1;
    for (uint32_t j = 0u; j < nw; j++) {
      uint32_t dummy = 0u;
      if (a2IsConstU32(fn, words[j], &dummy)) continue;
      V2Val wv = unwrapVal(fn, words[j]);
      if (wv < fn->nval) {
        const V2Inst *wi = &fn->insts[fn->def_inst[wv]];
        if (wi->kind == V2_OP_RESULT_PART && wi->nargs >= 1u) {
          V2Val bv = unwrapVal(fn, fn->args[wi->arg_off]);
          if (bv < fn->nval) wi = &fn->insts[fn->def_inst[bv]];
        }
        uint32_t hc = 0u;
        if (wi->kind == V2_OP_SMEM_LOAD && !(wi->aux0 & 0x100u) && wi->nargs >= 2u &&
            a2IsConstU32(fn, fn->args[wi->arg_off + 1u], &hc) && (hc >> 8) == 0xc5u) {
          continue;
        }
      }
      all_const = 0;
      break;
    }
    if (all_const) {
      dt.ok = 1;
      dt.is_static = 1;
      dt.is_pure_desc = 1;
      dt.is_uniform = 1;
      dt.user_word = 0xffffu;
      dt.space = BIND_SPACE_CONST;
      dt.first_byte = 0u;
      dt.last_exclusive = nw * 4u;
      return dt;
    }
  }

  // Special case 2: inline contiguous user SGPRs user[k .. k+nw-1]
  uint16_t u0 = 0xffffu;
  if (isUserParam(fn, words[0], &u0)) {
    int all_inline = 1;
    for (uint32_t j = 1u; j < nw; j++) {
      uint16_t uj = 0xffffu;
      if (!isUserParam(fn, words[j], &uj) || uj != (uint16_t)(u0 + j)) { all_inline = 0; break; }
    }
    if (all_inline) {
      dt.ok = 1;
      dt.is_static = 1;
      dt.is_pure_desc = 1;
      dt.is_uniform = 1;
      dt.user_word = u0;
      dt.space = BIND_SPACE_USER;
      dt.first_byte = 0u;
      dt.last_exclusive = nw * 4u;
      return dt;
    }
  }

  uint16_t uw0 = 0xffffu, sp0 = BIND_SPACE_UNKNOWN;
  int64_t off0 = 0;
  int hd0 = 0, wrap0 = 0, uni0 = 1;
  V2Val dv0 = V2_VAL_NONE;
  uint32_t st0 = 0u, bnd0 = 0u, sid0 = UINT32_MAX;
  if (!traceWordOrigin(fn, words[0], hint_space, &uw0, &sp0, &off0, &hd0, &dv0, &st0, &bnd0, &wrap0, &uni0, &sid0)) {
    return dt;
  }
  if (sp0 == BIND_SPACE_USER) return dt; // partial inline user words (e.g. root ptr + consts) -> check below

  int pure = 1;
  if (sid0 != UINT32_MAX) {
    dt.smem_insts[dt.nsmem_insts++] = sid0;
    if (smem_leaked && smem_leaked[sid0]) pure = 0;
  }

  for (uint32_t j = 1u; j < nw; j++) {
    uint16_t uwj = 0xffffu, spj = BIND_SPACE_UNKNOWN;
    int64_t offj = 0;
    int hdj = 0, wrapj = 0, unij = 1;
    V2Val dvj = V2_VAL_NONE;
    uint32_t stj = 0u, bndj = 0u, sidj = UINT32_MAX;
    if (!traceWordOrigin(fn, words[j], hint_space, &uwj, &spj, &offj, &hdj, &dvj, &stj, &bndj, &wrapj, &unij, &sidj)) {
      return dt;
    }
    if (uwj != uw0 || spj != sp0 || hdj != hd0 || dvj != dv0 || stj != st0 ||
        offj != off0 + (int64_t)j * 4ll) {
      return dt;
    }
    wrap0 |= wrapj;
    uni0 &= unij;
    if (bndj && (!bnd0 || bndj < bnd0)) bnd0 = bndj;
    if (sidj != UINT32_MAX) {
      int seen = 0;
      for (uint32_t k = 0; k < dt.nsmem_insts; k++) if (dt.smem_insts[k] == sidj) { seen = 1; break; }
      if (!seen && dt.nsmem_insts < 8u) dt.smem_insts[dt.nsmem_insts++] = sidj;
      if (smem_leaked && smem_leaked[sidj]) pure = 0;
    }
  }

  if (wrap0 || off0 < 0 || off0 > 0x7ffffff0ll) return dt;
  dt.ok = 1;
  dt.user_word = uw0;
  dt.space = sp0;
  dt.first_byte = (uint32_t)off0;
  dt.last_exclusive = (uint32_t)off0 + nw * 4u;
  dt.is_uniform = uni0;
  dt.is_pure_desc = pure;
  if (!hd0) {
    dt.is_static = 1;
  } else if (dv0 != V2_VAL_NONE && st0 > 0u) {
    dt.is_dynamic = 1;
    dt.stride = st0;
    dt.dyn_bound = bnd0;
    dt.is_bounded = (bnd0 > 0u);
    if (dt.is_bounded) {
      uint64_t end = (uint64_t)dt.first_byte + (uint64_t)(bnd0 - 1u) * (uint64_t)st0 + (uint64_t)nw * 4ull;
      if (end <= 0x7fffffffu) dt.last_exclusive = (uint32_t)end;
    }
  } else {
    // Dynamic with unstrided/multi-variable offset -> treat as escaped
    dt.ok = 0;
  }
  return dt;
}

static uint16_t mapImgDimFmt(unsigned dim) {
  switch (dim) {
    case 0u: return BIND_FMT_IMG_1D;
    case 1u: return BIND_FMT_IMG_2D;
    case 2u: return BIND_FMT_IMG_3D;
    case 3u: return BIND_FMT_IMG_CUBE;
    case 4u: return BIND_FMT_IMG_1DA;
    case 5u: return BIND_FMT_IMG_2DA;
    case 6u: return BIND_FMT_IMG_2DMS;
    case 7u: return BIND_FMT_IMG_2DMSA;
    default: return BIND_FMT_ANY;
  }
}

static int pushBindUse(BindPlan *p, const BindUse *u) {
  if (p->nuses >= p->cap_uses) {
    uint32_t nc = p->cap_uses ? p->cap_uses * 2u : 32u;
    BindUse *np = (BindUse *)realloc(p->uses, (size_t)nc * sizeof *np);
    if (!np) return 0;
    p->uses = np;
    p->cap_uses = nc;
  }
  p->uses[p->nuses++] = *u;
  return 1;
}

static int cmpBindUse(const void *pa, const void *pb) {
  const BindUse *a = (const BindUse *)pa, *b = (const BindUse *)pb;
  if (a->user_word != b->user_word) return (a->user_word > b->user_word) - (a->user_word < b->user_word);
  if (a->space != b->space) return (a->space > b->space) - (a->space < b->space);
  if (a->first_byte != b->first_byte) return (a->first_byte > b->first_byte) - (a->first_byte < b->first_byte);
  if (a->last_exclusive != b->last_exclusive) return (a->last_exclusive > b->last_exclusive) - (a->last_exclusive < b->last_exclusive);
  if (a->opcode_class != b->opcode_class) return (a->opcode_class > b->opcode_class) - (a->opcode_class < b->opcode_class);
  if (a->stride != b->stride) return (a->stride > b->stride) - (a->stride < b->stride);
  if (a->format_class != b->format_class) return (a->format_class > b->format_class) - (a->format_class < b->format_class);
  return (a->effect_id > b->effect_id) - (a->effect_id < b->effect_id);
}

static int cmpRootSum(const void *pa, const void *pb) {
  const BindRootSummary *a = (const BindRootSummary *)pa, *b = (const BindRootSummary *)pb;
  if (a->user_word != b->user_word) return (a->user_word > b->user_word) - (a->user_word < b->user_word);
  return (a->space > b->space) - (a->space < b->space);
}

static void shaUpdateU16(CC_SHA256_CTX *c, uint16_t v) {
  uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
  CC_SHA256_Update(c, b, 2);
}

static void shaUpdateU32(CC_SHA256_CTX *c, uint32_t v) {
  uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
  CC_SHA256_Update(c, b, 4);
}

// Mark whether a value `v` (a descriptor word from SMEM_LOAD or RESULT_PART) is consumed ONLY by
// resource descriptor operands (CB/BD/BUF/VIEW/SAMP/s_buffer_load).
static int isDescConsumerArg(const V2Inst *u, uint32_t arg_idx) {
  switch (u->kind) {
    case V2_OP_LOAD_CB:
    case V2_OP_LOAD_BD:
    case V2_OP_RESOLVE_SAMP:
      return arg_idx < 4u;
    case V2_OP_RESOLVE_VIEW:
      return arg_idx < 8u;
    case V2_OP_BUF_LOAD:
    case V2_OP_BUF_STORE:
    case V2_OP_BUF_ATOMIC:
      return arg_idx < 4u;
    case V2_OP_SMEM_LOAD:
      return ((u->aux0 & 0x100u) != 0u) && arg_idx < 4u;
    case V2_OP_RESULT_PART:
    case V2_OP_COPY:
      return arg_idx == 0u;
    default:
      return 0;
  }
}

// R86-24b (L2): BindPlan.img_wr_static (see access2.h). Positive-only: anything not recognised gives 0. The view
// operand must be defined directly by a live V2_OP_RESOLVE_VIEW (a phi of views, a select, anything else: 0), and that
// definition's BindUse must be static, slotted and not dynamic / escaped.
static uint32_t a2ImgWritesStatic(const V2Func *fn, const BindPlan *bp) {
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_IMG_OP) continue;
    if (!fn->c || in->aux0 >= fn->c->nop || in->nargs < 1u) return 0u;
    const char *nm = fn->c->op[in->aux0].i.row->name;
    if (strncmp(nm, "image_store", 11) && strncmp(nm, "image_atomic", 12)) continue;
    const V2Val vv = fn->args[in->arg_off];
    if (vv >= fn->nval) return 0u;
    const uint32_t di = fn->def_inst[vv];
    if (di >= fn->ninst) return 0u;
    const V2Inst *dv = &fn->insts[di];
    if (dv->kind != V2_OP_RESOLVE_VIEW || (dv->flags & V2_F_DEAD)) return 0u;
    int ok = 0;
    for (uint32_t k = 0; k < bp->nuses; k++) {
      const BindUse *u = &bp->uses[k];
      if (u->effect_id != di || u->opcode_class != BIND_OP_VIEW) continue;
      ok = (u->flags & BIND_F_STATIC) && !(u->flags & (BIND_F_DYNAMIC | BIND_F_ESCAPED)) && (u->flags & BIND_F_WRITE) &&
           u->slot != UINT32_MAX && u->slot < bp->nslots;
      break;
    }
    if (!ok) return 0u;
  }
  return 1u;
}

int gpuc2PlanBindings(const V2Func *fn, BindPlan *out) {
  if (!fn || !out) return 0;
  gpuc2BindPlanInit(out);
  out->user_words = fn->c && fn->c->p ? fn->c->p->user_words : 0u;

  if (fn->uses_lds) out->plan_flags |= BIND_PLAN_F_HAS_LDS;
  if (fn->uses_barriers) out->plan_flags |= BIND_PLAN_F_HAS_BARRIER;
  if (fn->c) {
    if (fn->c->coherent) out->plan_flags |= BIND_PLAN_F_HAS_COHERENT;
    if (fn->c->wave64) out->plan_flags |= BIND_PLAN_F_WAVE64;
    if (fn->c->dual) out->plan_flags |= BIND_PLAN_F_DUAL;
    if (fn->c->tg64) out->plan_flags |= BIND_PLAN_F_TG64;
    if (fn->c->p && fn->c->p->scratch_bytes_per_lane > 0u) out->plan_flags |= BIND_PLAN_F_HAS_SCRATCH;
  }

  uint32_t ni = fn->ninst ? fn->ninst : 1u;
  uint32_t nv = fn->nval ? fn->nval : 1u;
  uint8_t *smem_leaked = (uint8_t *)calloc(ni, 1u);
  uint8_t *smem_consumed = (uint8_t *)calloc(ni, 1u);
  uint32_t *res_use_cnt = (uint32_t *)calloc(nv, sizeof *res_use_cnt);
  uint32_t *res_flags = (uint32_t *)calloc(nv, sizeof *res_flags);
  uint16_t *res_fmt = (uint16_t *)calloc(nv, sizeof *res_fmt);
  uint32_t *cb_max_end = (uint32_t *)calloc(nv, sizeof *cb_max_end);
  if (!smem_leaked || !smem_consumed || !res_use_cnt || !res_flags || !res_fmt || !cb_max_end) {
    free(smem_leaked); free(smem_consumed); free(res_use_cnt); free(res_flags); free(res_fmt); free(cb_max_end);
    return 0;
  }

  // Pass 1: Gather global shader effects, descriptor-word purity, and per-resource consumer stats.
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    if (in->flags & V2_F_COHERENT) out->plan_flags |= BIND_PLAN_F_HAS_COHERENT;
    if (in->kind == V2_OP_BARRIER) out->plan_flags |= BIND_PLAN_F_HAS_BARRIER;
    if (in->kind == V2_OP_BVH_INTERSECT) out->plan_flags |= BIND_PLAN_F_HAS_BVH;
    if (in->kind == V2_OP_BUF_ATOMIC || in->kind == V2_OP_GLOBAL_ATOMIC) out->plan_flags |= BIND_PLAN_F_HAS_ATOMIC;
    if (in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_GLOBAL_STORE) {
      out->plan_flags |= BIND_PLAN_F_HAS_UAV_WR;
    }

    // Track if any SMEM_LOAD word is consumed by a non-descriptor instruction.
    for (uint32_t a = 0; a < in->nargs; a++) {
      if (isDescConsumerArg(in, a)) continue;
      V2Val av = unwrapVal(fn, fn->args[in->arg_off + a]);
      if (av >= fn->nval) continue;
      uint32_t di = fn->def_inst[av];
      if (di >= fn->ninst) continue;
      const V2Inst *def = &fn->insts[di];
      if (def->kind == V2_OP_RESULT_PART && def->nargs >= 1u) {
        V2Val bv = unwrapVal(fn, fn->args[def->arg_off]);
        if (bv < fn->nval) {
          di = fn->def_inst[bv];
          if (di < fn->ninst) def = &fn->insts[di];
        }
      }
      if (def->kind == V2_OP_SMEM_LOAD && !(def->aux0 & 0x100u)) {
        smem_leaked[di] = 1u;
      }
    }

    // Aggregate consumer stats for CB_LOAD, BD_LOAD/STORE, and IMG_OP.
    if (in->kind == V2_OP_CB_LOAD && in->nargs >= 2u) {
      V2Val cbv = fn->args[in->arg_off];
      if (cbv < fn->nval) {
        res_use_cnt[cbv]++;
        res_flags[cbv] |= BIND_F_READ | ((in->flags & V2_F_CONST_SPACE) ? BIND_F_CONST_CB : 0u);
        uint32_t ndw = in->aux0 & 0xffu;
        if (cb_max_end[cbv] != 0xffffffffu) {
          uint32_t off_c = 0u;
          int64_t imm = (int64_t)in->imm64;
          if (in->aux1 == 1u && imm >= 0) {
            uint64_t end = (uint64_t)imm + (uint64_t)ndw * 4ull;
            if (end < 0xffffffffull && (uint32_t)end > cb_max_end[cbv]) cb_max_end[cbv] = (uint32_t)end;
          } else if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &off_c) && imm >= 0) {
            uint64_t end = (uint64_t)off_c + (uint64_t)imm + (uint64_t)ndw * 4ull;
            if (end < 0xffffffffull && (uint32_t)end > cb_max_end[cbv]) cb_max_end[cbv] = (uint32_t)end;
          } else {
            cb_max_end[cbv] = 0xffffffffu;
          }
        }
      }
    } else if ((in->kind == V2_OP_BD_LOAD || in->kind == V2_OP_BD_STORE) && in->nargs >= 1u) {
      V2Val bdv = fn->args[in->arg_off];
      if (bdv < fn->nval) {
        res_use_cnt[bdv]++;
        res_flags[bdv] |= (in->kind == V2_OP_BD_LOAD) ? BIND_F_READ : BIND_F_WRITE;
        if (in->flags & V2_F_COHERENT) res_flags[bdv] |= BIND_F_COHERENT;
        res_fmt[bdv] = BIND_FMT_BUF_RAW;
      }
    } else if (in->kind == V2_OP_IMG_OP && in->nargs >= 1u && fn->c && in->aux0 < fn->c->nop) {
      const Inst *inst = &fn->c->op[in->aux0].i;
      const char *nm = inst->row->name;
      unsigned dim = instField(inst, 3, 3);
      unsigned d16 = instField(inst, 15, 1);
      unsigned tfe = instField(inst, 21, 1);
      unsigned lwe = instField(inst, 22, 1);
      int is_store = !strncmp(nm, "image_store", 11);
      int is_atom  = !strncmp(nm, "image_atomic", 12);
      int is_load  = !strncmp(nm, "image_load", 10);
      int is_gath  = !strncmp(nm, "image_gather4", 13);
      int is_samp  = !strncmp(nm, "image_sample", 12);
      int is_lod   = !strcmp(nm, "image_get_lod");
      int is_info  = !strcmp(nm, "image_get_resinfo");
      int is_deriv = is_lod || (is_samp && !strstr(nm, "_lz") && !strstr(nm, "_l") && !strstr(nm, "_d"));

      if (is_store || is_atom) out->plan_flags |= BIND_PLAN_F_HAS_UAV_WR;
      if (is_atom) out->plan_flags |= BIND_PLAN_F_HAS_ATOMIC;
      int is_atom64 = is_atom && V2_IMG_IS_ATOM64(nm, in->aux1);
      if (is_atom64) out->plan_flags |= BIND_PLAN_F_HAS_ATOMIC64;
      if (is_deriv) out->plan_flags |= BIND_PLAN_F_HAS_DERIV;
      if (tfe || lwe) out->plan_flags |= BIND_PLAN_F_HAS_FEEDBACK;

      V2Val vv = fn->args[in->arg_off];
      if (vv < fn->nval) {
        res_use_cnt[vv]++;
        if (is_store) res_flags[vv] |= BIND_F_WRITE;
        else if (is_atom) res_flags[vv] |= BIND_F_READ | BIND_F_WRITE | BIND_F_ATOMIC | (is_atom64 ? BIND_F_ATOMIC64 : 0u);
        else res_flags[vv] |= BIND_F_READ;
        if (is_deriv) res_flags[vv] |= BIND_F_DERIVATIVE;
        if (tfe || lwe) res_flags[vv] |= BIND_F_FEEDBACK;
        if (d16) res_flags[vv] |= BIND_F_D16;
        if (is_load || is_store || is_gath || (is_info && d16)) res_flags[vv] |= BIND_F_NEED_CLS;
        uint16_t df = mapImgDimFmt(dim);
        if (res_fmt[vv] == BIND_FMT_ANY) res_fmt[vv] = df;
        else if (res_fmt[vv] != df) res_fmt[vv] = BIND_FMT_ANY;
      }
      if ((in->aux1 & 0x100u) && in->nargs >= 2u) {
        V2Val sv = fn->args[in->arg_off + 1u];
        if (sv < fn->nval) {
          res_use_cnt[sv]++;
          res_flags[sv] |= BIND_F_READ;
          if (is_deriv) res_flags[sv] |= BIND_F_DERIVATIVE;
        }
      }
    }
  }

  // Pass 2: Emit BindUse records for every resource definition / access op.
  int oom = 0;
  for (uint32_t ri = 0; ri < fn->nrpo && !oom; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->ninst && !oom; k++) {
      uint32_t iid = bk->insts[k];
      const V2Inst *in = &fn->insts[iid];
      if (in->flags & V2_F_DEAD) continue;

      uint16_t op_cls = BIND_OP_UNKNOWN;
      uint16_t fmt_cls = BIND_FMT_ANY;
      uint16_t hint_space = BIND_SPACE_RESOURCE;
      uint32_t nw = 0u;
      uint32_t fl = 0u;
      uint32_t ucnt = 1u;
      uint32_t max_end = 0u;

      if (in->kind == V2_OP_LOAD_CB && in->nargs >= 4u) {
        op_cls = BIND_OP_CB;
        nw = 4u;
        fl = BIND_F_READ | ((in->flags & V2_F_CONST_SPACE) ? BIND_F_CONST_CB : 0u);
        if (in->dst < fn->nval) {
          fl |= res_flags[in->dst];
          ucnt = res_use_cnt[in->dst] ? res_use_cnt[in->dst] : 1u;
          max_end = cb_max_end[in->dst];
        }
      } else if (in->kind == V2_OP_RESOLVE_VIEW && in->nargs >= 8u) {
        op_cls = BIND_OP_VIEW;
        nw = 8u;
        fl = in->aux0 ? BIND_F_NEED_CLS : 0u;
        if (in->dst < fn->nval) {
          fl |= res_flags[in->dst];
          fmt_cls = res_fmt[in->dst];
          ucnt = res_use_cnt[in->dst] ? res_use_cnt[in->dst] : 1u;
        }
        if (!(fl & (BIND_F_READ | BIND_F_WRITE))) fl |= BIND_F_READ;
      } else if (in->kind == V2_OP_RESOLVE_SAMP && in->nargs >= 4u) {
        op_cls = BIND_OP_SAMPLER;
        hint_space = BIND_SPACE_SAMPLER;
        nw = 4u;
        fmt_cls = in->aux0 ? BIND_FMT_SAMP_CMP : BIND_FMT_SAMP_NORM;
        fl = BIND_F_READ;
        if (in->dst < fn->nval) {
          fl |= res_flags[in->dst];
          ucnt = res_use_cnt[in->dst] ? res_use_cnt[in->dst] : 1u;
        }
      } else if (in->kind == V2_OP_LOAD_BD && in->nargs >= 4u) {
        op_cls = BIND_OP_BUFFER;
        nw = 4u;
        fmt_cls = BIND_FMT_BUF_RAW;
        if (in->dst < fn->nval) {
          fl |= res_flags[in->dst];
          ucnt = res_use_cnt[in->dst] ? res_use_cnt[in->dst] : 1u;
        }
        if (!(fl & (BIND_F_READ | BIND_F_WRITE))) fl |= BIND_F_READ;
      } else if ((in->kind == V2_OP_BUF_LOAD || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BUF_ATOMIC) &&
                 in->nargs >= 4u) {
        op_cls = BIND_OP_BUFFER;
        nw = 4u;
        int is_fmt = 0;
        if (fn->c && in->aux0 < fn->c->nop) {
          const char *nm = fn->c->op[in->aux0].i.row->name;
          if (strstr(nm, "format") || !strncmp(nm, "tbuffer_", 8)) is_fmt = 1;
        }
        fmt_cls = is_fmt ? BIND_FMT_BUF_TYPED : BIND_FMT_BUF_RAW;
        if (in->kind == V2_OP_BUF_LOAD) fl |= BIND_F_READ;
        else if (in->kind == V2_OP_BUF_STORE) fl |= BIND_F_WRITE;
        else fl |= BIND_F_READ | BIND_F_WRITE | BIND_F_ATOMIC;
        if (in->flags & V2_F_COHERENT) fl |= BIND_F_COHERENT;
      } else if (in->kind == V2_OP_SMEM_LOAD && (in->aux0 & 0x100u) && in->nargs >= 4u) {
        op_cls = BIND_OP_CB;
        nw = 4u;
        fl = BIND_F_READ | ((in->flags & V2_F_COHERENT) ? BIND_F_COHERENT : 0u) |
             ((in->flags & V2_F_CONST_SPACE) ? BIND_F_CONST_CB : 0u);
        uint32_t ndw = in->aux0 & 0xffu;
        int64_t imm = (int64_t)in->imm64;
        if (in->aux1 == 1u && imm >= 0) max_end = (uint32_t)((uint64_t)imm + (uint64_t)ndw * 4ull);
        else max_end = 0xffffffffu;
      }

      if (op_cls != BIND_OP_UNKNOWN) {
        DescTrace dt = traceDescWords(fn, &fn->args[in->arg_off], nw, hint_space, smem_leaked);
        BindUse u;
        memset(&u, 0, sizeof u);
        u.opcode_class = op_cls;
        u.format_class = fmt_cls;
        u.effect_id = iid;
        u.slot = UINT32_MAX;
        u.use_count = ucnt;
        u.max_access_end = max_end;
        u.flags = fl;
        if (dt.ok) {
          u.user_word = dt.user_word;
          u.space = dt.space;
          u.first_byte = dt.first_byte;
          u.last_exclusive = dt.last_exclusive;
          u.stride = dt.stride;
          if (dt.is_uniform) u.flags |= BIND_F_UNIFORM;
          if (dt.is_pure_desc) u.flags |= BIND_F_PURE_DESC;
          if (dt.is_static) u.flags |= BIND_F_STATIC;
          else if (dt.is_dynamic) {
            u.flags |= BIND_F_DYNAMIC | (dt.is_bounded ? BIND_F_BOUNDED : 0u);
            if (op_cls != BIND_OP_CB) u.max_access_end = dt.dyn_bound;
          }
          for (uint32_t s = 0; s < dt.nsmem_insts; s++) smem_consumed[dt.smem_insts[s]] = 1u;
        } else {
          u.user_word = 0xffffu;
          u.space = BIND_SPACE_UNKNOWN;
          u.flags |= BIND_F_ESCAPED;
          if (in->uni >= V2_UNI_SIMD32) u.flags |= BIND_F_UNIFORM;
        }
        if (!pushBindUse(out, &u)) oom = 1;
      }
    }
  }

  // Pass 3: Capture remaining non-descriptor SMEM / WinBase / Global accesses for complete coverage accounting.
  for (uint32_t ri = 0; ri < fn->nrpo && !oom; ri++) {
    uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->ninst && !oom; k++) {
      uint32_t iid = bk->insts[k];
      const V2Inst *in = &fn->insts[iid];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_SMEM_LOAD && !(in->aux0 & 0x100u) && !smem_consumed[iid] && in->nargs >= 3u) {
        uint32_t hi_c = 0u;
        if (a2IsConstU32(fn, fn->args[in->arg_off + 1u], &hi_c) && (hi_c >> 8) == 0xc5u) continue; // .rodata
        uint32_t ndw = in->aux0 & 0xffu;
        uint16_t uw = 0xffffu, sp = BIND_SPACE_UNKNOWN;
        int64_t off = 0;
        int hd = 0, wrap = 0, uni = 1;
        V2Val dv = V2_VAL_NONE;
        uint32_t st = 0u, bnd = 0u, sid = UINT32_MAX;
        BindUse u;
        memset(&u, 0, sizeof u);
        u.opcode_class = BIND_OP_SMEM;
        u.effect_id = iid;
        u.slot = UINT32_MAX;
        u.use_count = 1u;
        u.flags = BIND_F_READ | ((in->flags & V2_F_COHERENT) ? BIND_F_COHERENT : 0u) |
                  ((in->flags & V2_F_CONST_SPACE) ? BIND_F_CONST_CB : 0u);
        if (traceWordOrigin(fn, in->dst, BIND_SPACE_RESOURCE, &uw, &sp, &off, &hd, &dv, &st, &bnd, &wrap, &uni, &sid) &&
            !wrap && off >= 0 && off <= 0x7ffffff0ll && sp != BIND_SPACE_USER) {
          u.user_word = uw;
          u.space = sp;
          u.first_byte = (uint32_t)off;
          u.last_exclusive = (uint32_t)off + ndw * 4u;
          u.stride = st;
          if (uni) u.flags |= BIND_F_UNIFORM;
          if (!hd) u.flags |= BIND_F_STATIC;
          else if (dv != V2_VAL_NONE && st > 0u) {
            u.flags |= BIND_F_DYNAMIC | (bnd ? BIND_F_BOUNDED : 0u);
            u.max_access_end = bnd;
          } else {
            u.user_word = 0xffffu;
            u.space = BIND_SPACE_UNKNOWN;
            u.flags |= BIND_F_ESCAPED;
          }
        } else {
          u.user_word = 0xffffu;
          u.space = BIND_SPACE_UNKNOWN;
          u.flags |= BIND_F_ESCAPED | ((in->uni >= V2_UNI_SIMD32) ? BIND_F_UNIFORM : 0u);
        }
        if (!pushBindUse(out, &u)) oom = 1;
      } else if (in->kind == V2_OP_LOAD_WB && in->nargs >= 2u) {
        BindUse u;
        memset(&u, 0, sizeof u);
        u.opcode_class = BIND_OP_GLOBAL;
        u.effect_id = iid;
        u.slot = UINT32_MAX;
        u.use_count = 1u;
        u.flags = BIND_F_READ | BIND_F_UNIFORM;
        uint16_t lo_u = 0xffffu, hi_u = 0xffffu;
        if (isUserParam(fn, fn->args[in->arg_off], &lo_u) &&
            isUserParam(fn, fn->args[in->arg_off + 1u], &hi_u) &&
            hi_u == (uint16_t)(lo_u + 1u)) {
          u.user_word = lo_u;
          u.space = BIND_SPACE_RAW64;
          u.flags |= BIND_F_STATIC;
        } else {
          u.user_word = 0xffffu;
          u.space = BIND_SPACE_UNKNOWN;
          u.flags |= BIND_F_ESCAPED;
        }
        if (!pushBindUse(out, &u)) oom = 1;
      } else if (in->kind == V2_OP_GLOBAL_LOAD || in->kind == V2_OP_GLOBAL_STORE || in->kind == V2_OP_GLOBAL_ATOMIC) {
        BindUse u;
        memset(&u, 0, sizeof u);
        u.opcode_class = BIND_OP_GLOBAL;
        u.effect_id = iid;
        u.slot = UINT32_MAX;
        u.use_count = 1u;
        u.user_word = 0xffffu;
        u.space = BIND_SPACE_UNKNOWN;
        u.flags = BIND_F_ESCAPED |
                  (in->kind == V2_OP_GLOBAL_LOAD ? BIND_F_READ :
                   in->kind == V2_OP_GLOBAL_STORE ? BIND_F_WRITE : (BIND_F_READ | BIND_F_WRITE | BIND_F_ATOMIC)) |
                  ((in->flags & V2_F_COHERENT) ? BIND_F_COHERENT : 0u);
        if (!pushBindUse(out, &u)) oom = 1;
      }
    }
  }

  free(smem_leaked);
  free(smem_consumed);
  free(res_use_cnt);
  free(res_flags);
  free(res_fmt);
  free(cb_max_end);

  if (oom) {
    gpuc2BindPlanFree(out);
    return 0;
  }

  // Pass 4: Sort deterministically, assign deduplicated static NativeSlot IDs, summarize roots, digest!
  if (out->nuses > 1u) qsort(out->uses, out->nuses, sizeof *out->uses, cmpBindUse);

  uint32_t next_slot = 0u;
  for (uint32_t i = 0; i < out->nuses; i++) {
    BindUse *u = &out->uses[i];
    if (u->flags & BIND_F_STATIC) {
      if (u->opcode_class == BIND_OP_CB) out->n_static_cb++;
      else if (u->opcode_class == BIND_OP_VIEW) out->n_static_view++;
      else if (u->opcode_class == BIND_OP_SAMPLER) out->n_static_samp++;
      else if (u->opcode_class == BIND_OP_BUFFER) out->n_static_buf++;
      else if (u->opcode_class == BIND_OP_SMEM) out->n_static_smem++;

      // Assign logical NativeSlot only for descriptor defs actually consumed by emit2.c via ns_[].
      uint8_t ek = (u->effect_id < fn->ninst) ? fn->insts[u->effect_id].kind : 0u;
      if ((u->space == BIND_SPACE_RESOURCE || u->space == BIND_SPACE_SAMPLER) &&
          (ek == V2_OP_LOAD_CB || ek == V2_OP_RESOLVE_VIEW ||
           ek == V2_OP_RESOLVE_SAMP || ek == V2_OP_LOAD_BD)) {
        uint32_t matched = UINT32_MAX;
        for (uint32_t p = 0; p < i; p++) {
          const BindUse *pu = &out->uses[p];
          if (pu->slot != UINT32_MAX &&
              pu->user_word == u->user_word &&
              pu->space == u->space &&
              pu->first_byte == u->first_byte &&
              pu->last_exclusive == u->last_exclusive &&
              pu->opcode_class == u->opcode_class) {
            matched = pu->slot;
            break;
          }
        }
        u->slot = (matched != UINT32_MAX) ? matched : next_slot++;
      }
    } else if (u->flags & BIND_F_DYNAMIC) {
      out->n_dynamic++;
    } else {
      out->n_escaped++;
      out->plan_flags |= BIND_PLAN_F_HAS_ESCAPED;
    }

    // Aggregate per-root summary.
    if (u->user_word != 0xffffu) {
      int ridx = -1;
      for (uint32_t r = 0; r < out->nroots; r++) {
        if (out->roots[r].user_word == u->user_word && out->roots[r].space == u->space) {
          ridx = (int)r;
          break;
        }
      }
      if (ridx < 0 && out->nroots < BIND_PLAN_MAX_ROOTS) {
        ridx = (int)out->nroots++;
        out->roots[ridx] = (BindRootSummary){
          .user_word = u->user_word,
          .space = u->space,
          .min_byte = UINT32_MAX,
          .max_byte_excl = 0u,
          .flags = 0u,
        };
      }
      if (ridx >= 0) {
        BindRootSummary *rs = &out->roots[ridx];
        rs->flags |= (u->flags & (BIND_F_STATIC | BIND_F_DYNAMIC | BIND_F_ESCAPED));
        if (u->flags & BIND_F_STATIC) {
          rs->n_static++;
          if (u->first_byte < rs->min_byte) rs->min_byte = u->first_byte;
          if (u->last_exclusive > rs->max_byte_excl) rs->max_byte_excl = u->last_exclusive;
        } else if (u->flags & BIND_F_DYNAMIC) {
          rs->n_dynamic++;
          if (u->first_byte < rs->min_byte) rs->min_byte = u->first_byte;
          if ((u->flags & BIND_F_BOUNDED) && u->last_exclusive > rs->max_byte_excl) {
            rs->max_byte_excl = u->last_exclusive;
          }
        }
      }
    }
  }
  out->nslots = next_slot;
  for (uint32_t r = 0; r < out->nroots; r++) {
    if (out->roots[r].min_byte == UINT32_MAX) out->roots[r].min_byte = 0u;
  }
  if (out->nroots > 1u) qsort(out->roots, out->nroots, sizeof out->roots[0], cmpRootSum);
  if (out->nuses > 0u && out->n_dynamic == 0u && out->n_escaped == 0u) {
    out->plan_flags |= BIND_PLAN_F_ALL_STATIC;
  }
  out->img_wr_static = a2ImgWritesStatic(fn, out);

  // Canonical SHA-256 structural plan digest (excludes unstable inst IDs; hashes exact binding semantics!).
  CC_SHA256_CTX sha;
  CC_SHA256_Init(&sha);
  const char tag[] = "XN_BINDPLAN_V1";
  CC_SHA256_Update(&sha, tag, (CC_LONG)(sizeof(tag) - 1u));
  shaUpdateU32(&sha, out->user_words);
  shaUpdateU32(&sha, out->plan_flags);
  shaUpdateU32(&sha, out->nslots);
  // Later turns of a loop written out name the slots its first turn names: left out, so the hash, which the recorded facts go by, is that of the program with its loop.
  const uint32_t own = fn->c ? fn->c->ownOps : 0u;
  #define A2_LATER(u) (own && (u)->effect_id < fn->ninst && fn->insts[(u)->effect_id].src_op != UINT32_MAX && fn->insts[(u)->effect_id].src_op >= own)
  uint32_t nown = 0;
  for (uint32_t i = 0; i < out->nuses; i++) nown += !A2_LATER(&out->uses[i]);
  shaUpdateU32(&sha, nown);
  for (uint32_t i = 0; i < out->nuses; i++) {
    const BindUse *u = &out->uses[i];
    if (A2_LATER(u)) continue;
    shaUpdateU16(&sha, u->user_word);
    shaUpdateU16(&sha, u->space);
    shaUpdateU32(&sha, u->first_byte);
    shaUpdateU32(&sha, u->last_exclusive);
    shaUpdateU32(&sha, u->stride);
    shaUpdateU16(&sha, u->opcode_class);
    shaUpdateU16(&sha, u->format_class);
    shaUpdateU32(&sha, u->flags);
    shaUpdateU32(&sha, u->slot);
    shaUpdateU32(&sha, u->max_access_end);
  }
  CC_SHA256_Final(out->plan_digest, &sha);
  uint64_t h64 = 0ull;
  memcpy(&h64, out->plan_digest, sizeof h64);
  out->plan_hash64 = h64;
  return 1;
}

static const char *spaceName(uint16_t s) {
  switch (s) {
    case BIND_SPACE_RESOURCE: return "res";
    case BIND_SPACE_SAMPLER:  return "smp";
    case BIND_SPACE_RAW64:    return "raw64";
    case BIND_SPACE_USER:     return "user";
    case BIND_SPACE_CONST:    return "const";
    default:                  return "unk";
  }
}

static const char *opName(uint16_t op) {
  switch (op) {
    case BIND_OP_CB:      return "CB";
    case BIND_OP_VIEW:    return "VIEW";
    case BIND_OP_SAMPLER: return "SAMP";
    case BIND_OP_BUFFER:  return "BUF";
    case BIND_OP_SMEM:    return "SMEM";
    case BIND_OP_GLOBAL:  return "GLOB";
    default:              return "UNK";
  }
}

uint32_t gpuc2BindPlanExtractSlots(const BindPlan *p, BindSlotDesc *out, uint32_t max_slots) {
  if (!p || !out || p->nslots == 0u) return 0u;
  uint32_t n = p->nslots < max_slots ? p->nslots : max_slots;
  memset(out, 0, (size_t)n * sizeof *out);
  for (uint32_t i = 0; i < p->nuses; i++) {
    const BindUse *u = &p->uses[i];
    if (u->slot >= n) continue;
    BindSlotDesc *d = &out[u->slot];
    if (d->opcode_class == 0u) {
      d->user_word = u->user_word;
      d->space = (uint8_t)u->space;
      d->opcode_class = (uint8_t)u->opcode_class;
      d->first_byte = u->first_byte;
      d->flags = u->flags;
    } else {
      d->flags |= u->flags;
    }
  }
  return n;
}

void gpuc2VariantProofDigest(const BindPlan *p, const VariantProof *vp, uint8_t out_sha256[32]) {
  CC_SHA256_CTX sha;
  CC_SHA256_Init(&sha);
  const char tag[] = "XN_VPROOF_V1";
  CC_SHA256_Update(&sha, tag, (CC_LONG)(sizeof(tag) - 1u));
  if (p) CC_SHA256_Update(&sha, p->plan_digest, 32);
  if (vp) {
    shaUpdateU32(&sha, vp->enabled);
    shaUpdateU32(&sha, vp->specialize);
    const uint64_t *masks[6] = {
      vp->null_mask, vp->nonnull_mask, vp->float_view_mask,
      vp->uint_view_mask, vp->sint_view_mask, vp->linear_buf_mask
    };
    for (int m = 0; m < 6; m++) {
      for (int w = 0; w < 4; w++) {
        uint64_t v = masks[m][w];
        shaUpdateU32(&sha, (uint32_t)v);
        shaUpdateU32(&sha, (uint32_t)(v >> 32));
      }
    }
    if (vp->msc_float_mask || vp->msc_uint_mask || vp->msc_sint_mask) {
      uint64_t mm[3] = { vp->msc_float_mask, vp->msc_uint_mask, vp->msc_sint_mask };
      for (int k = 0; k < 3; k++) {
        shaUpdateU32(&sha, (uint32_t)mm[k]);
        shaUpdateU32(&sha, (uint32_t)(mm[k] >> 32));
      }
    }
    if (vp->n_tb_specs > 0u) {
      uint32_t n = vp->n_tb_specs < VARIANT_MAX_TB ? vp->n_tb_specs : VARIANT_MAX_TB;
      VariantTbSpec sorted[VARIANT_MAX_TB];
      uint32_t ns = 0u;
      for (uint32_t i = 0; i < n; i++) {
        if (vp->tb_specs[i].mode >= 1u && vp->tb_specs[i].mode <= 31u) sorted[ns++] = vp->tb_specs[i];
      }
      for (uint32_t i = 1; i < ns; i++) {
        VariantTbSpec key = sorted[i];
        uint32_t j = i;
        while (j > 0u &&
               (sorted[j - 1u].bp_slot > key.bp_slot ||
                (sorted[j - 1u].bp_slot == key.bp_slot && sorted[j - 1u].user_word > key.user_word) ||
                (sorted[j - 1u].bp_slot == key.bp_slot && sorted[j - 1u].user_word == key.user_word && sorted[j - 1u].first_byte > key.first_byte))) {
          sorted[j] = sorted[j - 1u];
          j--;
        }
        sorted[j] = key;
      }
      if (ns > 0u) {
        shaUpdateU32(&sha, 0x54425350u); // "TBSP"
        shaUpdateU32(&sha, ns);
        for (uint32_t i = 0; i < ns; i++) {
          shaUpdateU32(&sha, ((uint32_t)sorted[i].bp_slot << 16) | sorted[i].user_word);
          shaUpdateU32(&sha, sorted[i].first_byte);
          shaUpdateU32(&sha, sorted[i].mode);
        }
      }
    }
    if (vp->unorm_view_mask[0] || vp->unorm_view_mask[1] || vp->unorm_view_mask[2] || vp->unorm_view_mask[3] ||
        vp->snorm_view_mask[0] || vp->snorm_view_mask[1] || vp->snorm_view_mask[2] || vp->snorm_view_mask[3]) {
      shaUpdateU32(&sha, 0x4E4F524Du); // "NORM"
      for (int w = 0; w < 4; w++) {
        shaUpdateU32(&sha, (uint32_t)vp->unorm_view_mask[w]);
        shaUpdateU32(&sha, (uint32_t)(vp->unorm_view_mask[w] >> 32));
        shaUpdateU32(&sha, (uint32_t)vp->snorm_view_mask[w]);
        shaUpdateU32(&sha, (uint32_t)(vp->snorm_view_mask[w] >> 32));
      }
    }
    if (vp->guess) { shaUpdateU32(&sha, 0x47554553u); shaUpdateU32(&sha, vp->guess); } // "GUES"
    if (vp->n_min_bufs > 0u) {
      uint32_t n = vp->n_min_bufs < VARIANT_MAX_MINBUF ? vp->n_min_bufs : VARIANT_MAX_MINBUF;
      VariantMinBuf sorted[VARIANT_MAX_MINBUF];
      uint32_t ns = 0u;
      for (uint32_t i = 0; i < n; i++) if (vp->min_bufs[i].min_bytes > 0u) sorted[ns++] = vp->min_bufs[i];
      for (uint32_t i = 1; i < ns; i++) {
        VariantMinBuf key = sorted[i];
        uint32_t j = i;
        while (j > 0u &&
               (sorted[j - 1u].bp_slot > key.bp_slot ||
                (sorted[j - 1u].bp_slot == key.bp_slot && sorted[j - 1u].user_word > key.user_word) ||
                (sorted[j - 1u].bp_slot == key.bp_slot && sorted[j - 1u].user_word == key.user_word && sorted[j - 1u].first_byte > key.first_byte))) {
          sorted[j] = sorted[j - 1u];
          j--;
        }
        sorted[j] = key;
      }
      if (ns > 0u) {
        shaUpdateU32(&sha, 0x4D425546u); // "MBUF"
        shaUpdateU32(&sha, ns);
        for (uint32_t i = 0; i < ns; i++) {
          shaUpdateU32(&sha, ((uint32_t)sorted[i].bp_slot << 16) | sorted[i].user_word);
          shaUpdateU32(&sha, sorted[i].first_byte);
          shaUpdateU32(&sha, sorted[i].min_bytes);
        }
      }
    }
  }
  CC_SHA256_Final(out_sha256, &sha);
}

void gpuc2BindPlanDump(const BindPlan *p, FILE *fp, const char *label) {
  if (!p || !fp) return;
  fprintf(fp,
          "[BINDPLAN %s] hash=%016llx uw=%u slots=%u uses=%u (st: cb=%u view=%u samp=%u buf=%u smem=%u | dyn=%u esc=%u) flags=0x%x\n",
          label ? label : "-", (unsigned long long)p->plan_hash64, p->user_words, p->nslots, p->nuses,
          p->n_static_cb, p->n_static_view, p->n_static_samp, p->n_static_buf, p->n_static_smem,
          p->n_dynamic, p->n_escaped, p->plan_flags);
  for (uint32_t r = 0; r < p->nroots; r++) {
    const BindRootSummary *rs = &p->roots[r];
    fprintf(fp, "  root u[%u] space=%s range=[%u..%u) static=%u dyn=%u flags=0x%x\n",
            rs->user_word, spaceName(rs->space), rs->min_byte, rs->max_byte_excl,
            rs->n_static, rs->n_dynamic, rs->flags);
  }
  for (uint32_t i = 0; i < p->nuses; i++) {
    const BindUse *u = &p->uses[i];
    fprintf(fp, "  use[%2u] %-4s fmt=%2u slot=%3d u[%3d] %-5s [%5u..%5u) st=%u max=%u cnt=%u fl=0x%x%s%s%s%s\n",
            i, opName(u->opcode_class), u->format_class,
            u->slot == UINT32_MAX ? -1 : (int)u->slot,
            u->user_word == 0xffffu ? -1 : (int)u->user_word,
            spaceName(u->space), u->first_byte, u->last_exclusive, u->stride, u->max_access_end, u->use_count,
            u->flags,
            (u->flags & BIND_F_STATIC) ? " STATIC" : (u->flags & BIND_F_DYNAMIC) ? " DYN" : " ESC",
            (u->flags & BIND_F_PURE_DESC) ? " PURE" : "",
            (u->flags & BIND_F_WRITE) ? " WR" : "",
            (u->flags & BIND_F_NEED_CLS) ? " CLS" : "");
  }
}
