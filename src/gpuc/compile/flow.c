// Liveness of the scalar registers, then the form each has at every block's start, then the order of the blocks.
#include "gpuc.h"
static void post(C *c, int b, uint8_t *seen, int *list, int *n) { // a stack of our own: programs are long
  int *stack = malloc(c->nblock * sizeof(int)), *next = calloc(c->nblock, sizeof(int)), top = 0;
  stack[top++] = b, seen[b] = 1;
  while (top) {
    Block *x = &c->block[stack[top - 1]];
    int k = next[stack[top - 1]]++;
    if (k >= x->nnext) { list[(*n)++] = stack[--top]; continue; }
    int t = x->next[k];
    if (!seen[t]) seen[t] = 1, stack[top++] = t;
  }
  free(stack), free(next);
}
static void liveness(C *c) {
  for (int changed = 1; changed;) {
    changed = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      Block *b = &c->block[c->order[k]];
      Regs live = {{0}};
      for (int s = 0; s < b->nnext; s++) for (int w = 0; w < 3; w++) live.w[w] |= c->block[b->next[s]].in.w[w];
      if (c->whole && !b->nnext) for (int r = 0; r < R_COUNT; r++) if (r < R_VCC + 2 || r == R_M0 || r >= R_EXEC) regPut(&live, r);
      b->out = live;
      for (int o = (int)b->count - 1; o >= 0; o--) {
        Op *op = &c->op[b->first + o];
        op->after = live;
        for (int w = 0; w < 3; w++) live.w[w] = (live.w[w] & ~op->def.w[w]) | op->use.w[w];
      }
      for (int w = 0; w < 3; w++) changed |= live.w[w] != b->in.w[w];
      b->in = live;
    }
  }
}
int isPolyMaskOp(const C *c, const Op *o, unsigned *dst, unsigned *s0, unsigned *s1, int *nsrc, int *is_saveexec) {
  int enc = o->i.row->enc;
  if (enc != E_SOP1 && enc != E_SOP2) return 0;
  const char *nm = o->i.row->name;
  size_t len = strlen(nm);
  if (len < 6) return 0;
  int b64 = !strcmp(nm + len - 4, "_b64"), b32 = !strcmp(nm + len - 4, "_b32");
  if ((!b64 && !b32) || b64 != c->wave64) return 0;
  unsigned d = instField(&o->i, 16, 7), a = instField(&o->i, 0, 8), b = enc == E_SOP2 ? instField(&o->i, 8, 8) : 0;
  int sv = 0, ns = 0;
  if (enc == E_SOP1) {
    if (!strncmp(nm, "s_mov_", 6) || !strncmp(nm, "s_not_", 6) || (c->p->stage == GPU_PIXEL && !strncmp(nm, "s_wqm_", 6))) {
      ns = 1;
    } else if (strstr(nm, "_saveexec_")) {
      ns = 1; sv = 1;
    } else if (strstr(nm, "_wrexec_")) {
      ns = 1; sv = 2;
    } else return 0;
  } else {
    if (!strncmp(nm, "s_cselect_", 10) || !strncmp(nm, "s_and_", 6) || !strncmp(nm, "s_or_", 5) || !strncmp(nm, "s_xor_", 6) ||
        !strncmp(nm, "s_andn2_", 8) || !strncmp(nm, "s_orn2_", 7) || !strncmp(nm, "s_nand_", 7) || !strncmp(nm, "s_nor_", 6) ||
        !strncmp(nm, "s_xnor_", 7)) {
      ns = 2;
    } else return 0;
  }
  if (dst) *dst = d;
  if (s0) *s0 = a;
  if (s1) *s1 = b;
  if (nsrc) *nsrc = ns;
  if (is_saveexec) *is_saveexec = sv;
  return 1;
}
static void addRegPair(Regs *set, unsigned r, int w64, int *chg) {
  if (r >= R_SCC || r == R_NULL) return;
  if (!regHas(set, r)) { regPut(set, r); *chg = 1; }
  if (w64 && r + 1 < R_SCC && !regHas(set, r + 1)) { regPut(set, r + 1); *chg = 1; }
}
static int hasRegPair(const Regs *set, unsigned r, int w64) {
  if (r >= R_SCC || r == R_NULL) return 0;
  return regHas(set, r) || (w64 && r + 1 < R_SCC && regHas(set, r + 1));
}
static void computeDemand(C *c) {
  int chg = 0;
  if (c->whole) {
    for (unsigned r = 0; r < R_SCC; r++) { regPut(&c->wantMask, r); regPut(&c->wantNum, r); }
    for (int k = 0; k < c->norder; k++) {
      Block *b = &c->block[c->order[k]];
      for (unsigned r = 0; r < R_SCC; r++) regPut(&b->wantMaskIn, r);
    }
    return;
  }
  addRegPair(&c->wantMask, R_EXEC, c->wave64, &chg);
  // Seed saveexec/wrexec sources into wantMask.
  for (int k = 0; k < c->norder; k++) {
    const Block *b = &c->block[c->order[k]];
    for (uint32_t oi = 0; oi < b->count; oi++) {
      const Op *o = &c->op[b->first + oi];
      unsigned d = 0, a = 0, b2 = 0;
      int ns = 0, sv = 0;
      if (isPolyMaskOp(c, o, &d, &a, &b2, &ns, &sv) && sv) {
        addRegPair(&c->wantMask, a, c->wave64, &chg);
      }
    }
  }
  // Backward fixpoint propagating mask & number demand across wave-width polymorphic scalar ops.
  for (chg = 1; chg;) {
    chg = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      const Block *b = &c->block[c->order[k]];
      for (int oi = (int)b->count - 1; oi >= 0; oi--) {
        const Op *o = &c->op[b->first + oi];
        unsigned d = 0, a = 0, b2 = 0;
        int ns = 0, sv = 0;
        if (!isPolyMaskOp(c, o, &d, &a, &b2, &ns, &sv)) continue;
        int wm = sv ? 1 : hasRegPair(&c->wantMask, d, c->wave64);
        int wn = hasRegPair(&c->wantNum, d, c->wave64);
        if (!sv && !wm && !wn && regHas(&o->after, R_SCC)) wn = 1; // conservative if only SCC is consumed
        if (wm) {
          addRegPair(&c->wantMask, a, c->wave64, &chg);
          if (ns == 2) addRegPair(&c->wantMask, b2, c->wave64, &chg);
        }
        if (wn) {
          if (sv == 1) addRegPair(&c->wantNum, R_EXEC, c->wave64, &chg);
          else if (sv == 2) { addRegPair(&c->wantNum, R_EXEC, c->wave64, &chg); addRegPair(&c->wantNum, a, c->wave64, &chg); }
          else {
            addRegPair(&c->wantNum, a, c->wave64, &chg);
            if (ns == 2) addRegPair(&c->wantNum, b2, c->wave64, &chg);
          }
        }
      }
    }
  }
  // Exact per-block backward mask demand so join(KIND_N, KIND_M) prefers KIND_N when a register
  // is never consumed as a mask reachable from a merge block (eliminates spurious toMask+BALLOT64).
  for (int k = 0; k < c->norder; k++) memset(&c->block[c->order[k]].wantMaskIn, 0, sizeof(Regs));
  for (chg = 1; chg;) {
    chg = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      Block *b = &c->block[c->order[k]];
      Regs live = {{0}};
      for (int s = 0; s < b->nnext; s++)
        for (int w = 0; w < 3; w++) live.w[w] |= c->block[b->next[s]].wantMaskIn.w[w];
      int dummy = 0;
      addRegPair(&live, R_EXEC, c->wave64, &dummy);
      for (int oi = (int)b->count - 1; oi >= 0; oi--) {
        const Op *o = &c->op[b->first + oi];
        unsigned d = 0, a = 0, b2 = 0;
        int ns = 0, sv = 0;
        if (isPolyMaskOp(c, o, &d, &a, &b2, &ns, &sv)) {
          int wm = sv ? 1 : hasRegPair(&live, d, c->wave64);
          for (int w = 0; w < 3; w++) live.w[w] &= ~o->def.w[w];
          if (wm) {
            addRegPair(&live, a, c->wave64, &dummy);
            if (ns == 2) addRegPair(&live, b2, c->wave64, &dummy);
          }
          if (sv) addRegPair(&live, R_EXEC, c->wave64, &dummy);
        } else {
          for (int w = 0; w < 3; w++) live.w[w] = (live.w[w] & ~o->def.w[w]) | o->maskUse.w[w];
        }
        addRegPair(&live, R_EXEC, c->wave64, &dummy);
      }
      for (int w = 0; w < 3; w++) {
        if (live.w[w] != b->wantMaskIn.w[w]) { b->wantMaskIn.w[w] = live.w[w]; chg = 1; }
      }
    }
  }
}
// the form at a block's start: what all ways into it have; where they differ, a mask (a number where a mask could lose bits or is never wanted as a mask)
static int join(const C *c, const Block *blk, int r, int a, int b) {
  if (!a) return b;
  if (!b || a == b) return a;
  if (a == KIND_BOTH) return b;
  if (b == KIND_BOTH) return a;
  return (c->lossy || !regHas(&blk->wantMaskIn, (unsigned)r)) ? KIND_N : KIND_M;
}
static void kinds(C *c) {
  Block *first = &c->block[0];
  for (int changed = 1; changed;) {
    changed = 0;
    for (int k = 0; k < c->norder; k++) {
      Block *b = &c->block[c->order[k]];
      uint8_t kind[R_COUNT] = {0}, full[R_COUNT];
      uint64_t written[4] = {0};
      uint8_t bary[256] = {0};
      int have = b == first;
      if (have && c->p->stage == GPU_PIXEL) for (unsigned i = 0; i < c->p->ninit; i++) {
        const gpuInit *g = &c->p->init[i];
        if (g->kind == GPU_IN_BARY && g->index < 7 && g->index != 3 && g->reg < 255) {
          bary[g->reg] = 1 + 2 * g->index;
          bary[g->reg + 1] = 2 + 2 * g->index;
        }
      }
      memset(full, 1, sizeof full);
      if (b == first) { memset(full, 0, sizeof full); full[R_EXEC] = 1; }
      int mode = -1;
      if (b == first) { for (int r = 0; r < R_COUNT; r++) kind[r] = (c->whole || !regHas(&b->wantMaskIn, r)) ? KIND_N : KIND_BOTH; mode = (int)c->p->float_mode; kind[R_EXEC] = kind[R_EXEC + 1] = KIND_M; }
      for (int p = 0; p < b->nprev; p++) {
        Block *x = &c->block[b->prev[p]];
        for (int r = 0; r < R_COUNT; r++) kind[r] = (uint8_t)join(c, b, r, kind[r], x->exitKind[r]);
        if (x->exitKind[0]) for (int r = 0; r < R_COUNT; r++) full[r] &= x->exitFull[r];
        if (x->exitKind[0]) for (int w = 0; w < 4; w++) written[w] |= x->exitWritten[w];
        if (x->exitKind[0] && c->p->stage == GPU_PIXEL) {
          if (!have) memcpy(bary, x->exitBary, sizeof bary);
          else for (unsigned v = 0; v < 256; v++) if (bary[v] != x->exitBary[v]) bary[v] = 0;
          have = 1;
        }
        if (x->exitMode < 0) continue;
        if (mode < 0) mode = x->exitMode;
        else {
          int unknown = ((mode | x->exitMode) >> 8) | ((mode ^ x->exitMode) & 255);
          mode = (mode & 255 & ~unknown) | unknown << 8;
        }
      }
      for (int r = 0; r < R_COUNT; r++) {
        if (!regHas(&b->in, r)) kind[r] = KIND_N;
        if (c->wave64 && r < R_SCC && (r & 1) && kind[r - 1] != kind[r]) kind[r] = kind[r - 1] = KIND_N; // a mask is a pair
        // only ever towards the rest of the order, so that this ends
        int top = (c->lossy || !regHas(&b->wantMaskIn, (unsigned)r)) ? KIND_N : KIND_M;
        if (b->kind[r] == top && kind[r] != b->kind[r]) kind[r] = b->kind[r];
      }
      if (c->wave64) for (int r = 0; r + 1 < R_SCC; r += 2) if (kind[r] != kind[r + 1]) kind[r] = kind[r + 1] = KIND_N;
      if (memcmp(kind, b->kind, sizeof kind) || memcmp(full, b->full, sizeof full) || memcmp(written, b->written, sizeof written) || memcmp(bary, b->bary, sizeof bary) || mode != b->mode || !b->exitKind[0]) {
        memcpy(b->kind, kind, sizeof kind), memcpy(b->full, full, sizeof full), memcpy(b->written, written, sizeof written), b->mode = mode, changed = 1;
        memcpy(c->kind, kind, sizeof kind), memcpy(c->full, full, sizeof full), memcpy(c->written, written, sizeof written), c->mode = mode;
        memcpy(b->bary, bary, sizeof bary);
        lowerBlock(c, c->order[k]);
        memcpy(b->exitBary, c->bary, sizeof bary);
        branchIf(c, c->order[k]);
        memcpy(b->exitKind, c->kind, sizeof kind), memcpy(b->exitFull, c->full, sizeof full), memcpy(b->exitWritten, c->written, sizeof written), b->exitMode = c->mode;
      }
    }
  }
}
// Forward SGPR + mask + VGPR uniformity analysis:
// - Compute & Mesh: wave-uniform across SIMD32 (entry SGPRs uniform; tail lanes may be inactive so allAct[R_EXEC]=0).
// - Pixel & Vertex (lossy): draw-uniform only (strictly seeded from GPU_IN_USER / GPU_IN_CONST;
//   allAct[R_EXEC]=1 on Vertex entry and on Pixel after s_wqm of unmodified entry EXEC;
//   uniMask[r]=1 tracks masks whose per-lane boolean is identical across all active lanes, kept strictly
//   separate from numeric uni[r] so partial-SIMD ballots never leak into numeric uniformity).
static int simdWaveUniform(const C *c) {
  return !c->whole && (c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH ||
                       c->p->stage == GPU_PIXEL || c->p->stage == GPU_VERTEX);
}
static void opVgprDefMask(const Op *op, uint64_t m[4]) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P) {
    if (!strncmp(nm, "v_movrel", 8)) { m[0] = m[1] = m[2] = m[3] = ~0ull; return; }
    if (!strcmp(nm, "v_swap_b32")) {
      unsigned d = instField(i, 17, 8), s0 = instField(i, 0, 9);
      if (d < 256u) m[d >> 6] |= 1ull << (d & 63u);
      if (s0 >= 256u && s0 < 512u) { unsigned v = s0 - 256u; m[v >> 6] |= 1ull << (v & 63u); }
      return;
    }
    if (!strncmp(nm, "v_cmp", 5) || !strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32") || !strcmp(nm, "v_nop")) return;
    unsigned vd = (e == E_VOP3 || e == E_VOP3P) ? instField(i, 0, 8) : instField(i, 17, 8);
    if (vd < 256u) m[vd >> 6] |= 1ull << (vd & 63u);
    if (vd + 1u < 256u && (strstr(nm, "_f64") || strstr(nm, "_b64") || strstr(nm, "_i64") || strstr(nm, "_u64") || !strcmp(nm, "v_mad_u64_u32")))
      m[(vd + 1u) >> 6] |= 1ull << ((vd + 1u) & 63u);
  } else if (e == E_VINTRP) {
    unsigned vd = instField(i, 18, 8);
    if (vd < 256u) m[vd >> 6] |= 1ull << (vd & 63u);
  } else if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_MIMG || e == E_DS) {
    unsigned nw = gpucMemWriteDwords(i);
    unsigned vd = (e == E_MUBUF || e == E_MTBUF || e == E_MIMG) ? instField(i, 40, 8) : instField(i, 56, 8);
    for (unsigned j = 0; j < nw && vd + j < 256u; j++) m[(vd + j) >> 6] |= 1ull << ((vd + j) & 63u);
  }
}
static int isUniMaskSrc(unsigned k, const uint8_t uniMask[R_COUNT]) {
  return k == 128u || k == 193u || (k < R_SCC && k != R_NULL && uniMask[k]);
}
static int isAllActSrc(unsigned k, const uint8_t allAct[R_COUNT]) {
  return k == 193u || (k < R_SCC && k != R_NULL && allAct[k]);
}
static void setMaskBits(const C *c, unsigned r, uint8_t um, uint8_t aa, uint8_t ee,
                        uint8_t uniMask[R_COUNT], uint8_t allAct[R_COUNT], uint8_t entryExec[R_COUNT]) {
  if (r >= R_SCC || r == R_NULL) return;
  uniMask[r] = um; allAct[r] = aa; entryExec[r] = ee;
  if (c->wave64 && r + 1u < R_SCC) { uniMask[r + 1u] = um; allAct[r + 1u] = aa; entryExec[r + 1u] = ee; }
}
void uniStep(const C *c, const Op *op, uint8_t uni[R_COUNT], uint8_t uniMask[R_COUNT],
             uint8_t allAct[R_COUNT], uint8_t entryExec[R_COUNT], uint8_t vuni[256]) {
  if (!c->hasUniform) return;
  const Inst *i = &op->i;
  int enc = i->row->enc;
  const char *nm = i->row->name;
  int allActExec = allAct[R_EXEC] ? 1 : 0;

  // Special-case v_readfirstlane_b32 before scalar update: uniform VGPR under allAct[R_EXEC] stays UNI_UNIF!
  if (!strcmp(nm, "v_readfirstlane_b32")) {
    int v3 = (enc == E_VOP3);
    unsigned vdst = v3 ? instField(i, 0, 8) : instField(i, 17, 8);
    unsigned s0 = v3 ? instField(i, 32, 9) : instField(i, 0, 9);
    if (vdst < R_SCC && vdst != R_NULL) {
      uniMask[vdst] = 0; allAct[vdst] = 0; entryExec[vdst] = 0;
      if (s0 < 256u) {
        if ((s0 >= 128u && s0 <= 208u) || (s0 >= 240u && s0 <= 248u) || s0 == 255u || s0 == R_NULL) uni[vdst] = UNI_UNIF;
        else if (s0 == 253u) uni[vdst] = uni[R_SCC];
        else if (s0 < R_SCC) uni[vdst] = uni[s0];
        else uni[vdst] = UNI_DIV;
      } else if (s0 < 512u && allActExec && vuni[s0 - 256u] == UNI_UNIF) {
        uni[vdst] = UNI_UNIF;
      } else {
        uni[vdst] = c->lossy ? UNI_DIV : UNI_UNIF;
      }
    }
    return;
  }

  // 1. Numeric SGPR uniformity (existing sound rules).
  uint8_t res = UNI_UNIF;
  if (c->lossy) {
    int scalar_ok = (enc == E_SOP1 || enc == E_SOP2 || enc == E_SOPK || enc == E_SOPC || enc == E_SOPP) &&
                    strncmp(nm, "s_wqm_", 6) != 0 &&
                    strncmp(nm, "s_quadmask_", 11) != 0 &&
                    strncmp(nm, "s_getreg_", 9) != 0;
    int smem_ok = (enc == E_SMEM && !c->coherent &&
                   (!strncmp(nm, "s_load_dword", 12) || !strncmp(nm, "s_buffer_load_dword", 19)) &&
                   !instField(i, 16, 1) && !instField(i, 14, 1));
    if (!scalar_ok && !smem_ok) res = UNI_DIV;
  } else if (!strncmp(nm, "s_getreg_", 9)) {
    res = UNI_DIV;
  }
  if (res == UNI_UNIF) {
    for (unsigned r = 0; r < R_COUNT; r++) {
      if (regHas(&op->use, r) && uni[r] == UNI_DIV) { res = UNI_DIV; break; }
    }
  }
  // Snapshot R_SCC uniformity BEFORE overwriting def regs (used by s_cselect).
  uint8_t preSccUni = uni[R_SCC];
  for (unsigned r = 0; r < R_COUNT; r++) {
    if (regHas(&op->def, r)) {
      // On pixel/vertex, numeric R_EXEC and R_VCC stay UNI_DIV (mask uniformity tracked separately in uniMask[]).
      if (c->lossy && (r == R_EXEC || r == R_EXEC + 1 || r == R_VCC || r == R_VCC + 1)) uni[r] = UNI_DIV;
      else uni[r] = res;
    }
  }

  // 2. Mask-boolean uniformity (uniMask), all-lanes-active proof (allAct), and entry-EXEC tracking (entryExec).
  int handledMask = 0;
  if (enc == E_SOP1 || enc == E_SOP2) {
    size_t nlen = strlen(nm);
    int is64 = (nlen >= 3 && !strcmp(nm + nlen - 3, "b64"));
    int is32 = (nlen >= 3 && !strcmp(nm + nlen - 3, "b32"));
    int lanes = (is64 && c->wave64) || (is32 && !c->wave64);
    if (lanes) {
      unsigned dst = instField(i, 16, 7), a = instField(i, 0, 8);
      if (!strcmp(nm, "s_mov_b32") || !strcmp(nm, "s_mov_b64")) {
        uint8_t um = isUniMaskSrc(a, uniMask) ? 1u : 0u;
        uint8_t aa = isAllActSrc(a, allAct) ? 1u : 0u;
        uint8_t ee = (a < R_SCC && a != R_NULL && entryExec[a]) ? 1u : 0u;
        setMaskBits(c, dst, um, aa, ee, uniMask, allAct, entryExec);
        handledMask = 1;
      } else if (!strcmp(nm, "s_not_b32") || !strcmp(nm, "s_not_b64")) {
        uint8_t um = isUniMaskSrc(a, uniMask) ? 1u : 0u;
        uint8_t aa = (a == 128u) ? 1u : 0u;
        setMaskBits(c, dst, um, aa, 0u, uniMask, allAct, entryExec);
        if (um && regHas(&op->def, R_SCC)) uni[R_SCC] = UNI_UNIF;
        handledMask = 1;
      } else if (!strcmp(nm, "s_wqm_b32") || !strcmp(nm, "s_wqm_b64")) {
        // Every Metal rasterized 2x2 pixel quad has >=1 non-helper pixel, so quad_any(!simd_is_helper_thread()) === true.
        if (c->p->stage == GPU_PIXEL && a < R_SCC && a != R_NULL && (entryExec[a] || allAct[a])) {
          setMaskBits(c, dst, 1u, 1u, 0u, uniMask, allAct, entryExec);
          if (regHas(&op->def, R_SCC)) uni[R_SCC] = UNI_UNIF;
        } else if (isUniMaskSrc(a, uniMask)) {
          setMaskBits(c, dst, 1u, 0u, 0u, uniMask, allAct, entryExec);
          if (regHas(&op->def, R_SCC)) uni[R_SCC] = UNI_UNIF;
        } else {
          setMaskBits(c, dst, 0u, 0u, 0u, uniMask, allAct, entryExec);
        }
        handledMask = 1;
      } else if (!strcmp(nm, "s_cselect_b32") || !strcmp(nm, "s_cselect_b64")) {
        unsigned b = instField(i, 8, 8);
        uint8_t um = (preSccUni == UNI_UNIF && isUniMaskSrc(a, uniMask) && isUniMaskSrc(b, uniMask)) ? 1u : 0u;
        uint8_t aa = (isAllActSrc(a, allAct) && isAllActSrc(b, allAct)) ? 1u : 0u;
        setMaskBits(c, dst, um, aa, 0u, uniMask, allAct, entryExec);
        handledMask = 1;
      } else {
        char lop[16];
        unsigned wide = 0;
        int exec = 0, wrexec = 0;
        if (sscanf(nm, "s_%15[a-z0-9]_saveexec_b%u", lop, &wide) == 2) exec = 1;
        else if (sscanf(nm, "s_%15[a-z0-9]_wrexec_b%u", lop, &wide) == 2) exec = wrexec = 1;
        else if (sscanf(nm, "s_%15[a-z0-9]_b%u", lop, &wide) == 2) { /* normal logical */ }
        else lop[0] = 0;
        if (lop[0] && (!strcmp(lop, "and") || !strcmp(lop, "or") || !strcmp(lop, "xor") ||
                       !strcmp(lop, "andn2") || !strcmp(lop, "orn2") || !strcmp(lop, "nand") ||
                       !strcmp(lop, "nor") || !strcmp(lop, "xnor") ||
                       (exec && (!strcmp(lop, "andn1") || !strcmp(lop, "orn1"))))) {
          unsigned b = exec ? R_EXEC : instField(i, 8, 8);
          uint8_t um = (isUniMaskSrc(a, uniMask) && isUniMaskSrc(b, uniMask)) ? 1u : 0u;
          uint8_t aa = !strcmp(lop, "and") ? ((isAllActSrc(a, allAct) && isAllActSrc(b, allAct)) ? 1u : 0u)
                     : !strcmp(lop, "or")  ? ((isAllActSrc(a, allAct) || isAllActSrc(b, allAct)) ? 1u : 0u) : 0u;
          if (exec && !wrexec) {
            uint8_t oum = uniMask[R_EXEC], oaa = allAct[R_EXEC], oee = entryExec[R_EXEC];
            setMaskBits(c, dst, oum, oaa, oee, uniMask, allAct, entryExec);
            setMaskBits(c, R_EXEC, um, aa, 0u, uniMask, allAct, entryExec);
          } else if (wrexec) {
            setMaskBits(c, R_EXEC, um, aa, 0u, uniMask, allAct, entryExec);
            setMaskBits(c, dst, um, aa, 0u, uniMask, allAct, entryExec);
          } else {
            setMaskBits(c, dst, um, aa, 0u, uniMask, allAct, entryExec);
          }
          if (um && regHas(&op->def, R_SCC)) uni[R_SCC] = UNI_UNIF;
          handledMask = 1;
        }
      }
    }
  }
  if (!handledMask) {
    for (unsigned r = 0; r < R_COUNT; r++) {
      if (regHas(&op->def, r)) { uniMask[r] = 0; allAct[r] = 0; entryExec[r] = 0; }
    }
  }

  // 3. VGPR uniformity & vector-generated masks (v_cmp, carry-out, pure VOP, read-only non-coherent image_load).
  if (enc == E_VOP1 || enc == E_VOP2 || enc == E_VOPC || enc == E_VOP3 || enc == E_VOP3P) {
    vUniStepVector(c, op, allActExec, uni, uniMask, vuni);
    return;
  }
  if (enc == E_MIMG && (!strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip"))) {
    unsigned dim = instField(i, 3, 3), dmask = instField(i, 8, 4), a16 = instField(i, 62, 1), d16 = instField(i, 63, 1);
    unsigned rs = instField(i, 48, 5) * 4u, vd = instField(i, 40, 8), nsa = instField(i, 1, 2), vaddr = instField(i, 32, 8);
    unsigned glc = instField(i, 13, 1), dlc = instField(i, 7, 1);
    unsigned nch = (unsigned)__builtin_popcount(dmask);
    unsigned nw = d16 ? ((nch + 1u) / 2u) : nch;
    int ok = allActExec && !c->coherent && !c->r.stores_memory && !c->r.stores_image &&
             !glc && !dlc && dim <= 5u && rs + 7u < R_SCC;
    if (ok) {
      for (unsigned k = 0; k < 8u; k++) if (uni[rs + k] != UNI_UNIF) { ok = 0; break; }
    }
    if (ok) {
      unsigned nco = (dim == 0u ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u) + (!strcmp(nm, "image_load_mip") ? 1u : 0u);
      unsigned ndw = a16 ? ((nco + 1u) / 2u) : nco;
      for (unsigned k = 0; k < ndw; k++) {
        unsigned vr = (!nsa || k == 0u) ? (vaddr + k) : ((i->word[2u + (k - 1u) / 4u] >> (8u * ((k - 1u) % 4u))) & 255u);
        if (vr >= 256u || vuni[vr] != UNI_UNIF) { ok = 0; break; }
      }
    }
    if (ok) {
      unsigned full_dw = d16 ? (nch / 2u) : nch;
      for (unsigned k = 0; k < full_dw && vd + k < 256u; k++) vuni[vd + k] = UNI_UNIF;
      if (d16 && (nch & 1u) && vd + full_dw < 256u && vuni[vd + full_dw] != UNI_UNIF) vuni[vd + full_dw] = UNI_DIV;
    } else {
      for (unsigned k = 0; k < nw && vd + k < 256u; k++) vuni[vd + k] = UNI_DIV;
    }
    return;
  }
  if (enc == E_VINTRP || enc == E_MUBUF || enc == E_MTBUF || enc == E_FLAT || enc == E_FLAT_GLBL ||
      enc == E_FLAT_SCRATCH || enc == E_MIMG || enc == E_DS) {
    uint64_t vm[4] = {0};
    opVgprDefMask(op, vm);
    for (unsigned v = 0; v < 256u; v++) if (vm[v >> 6] >> (v & 63u) & 1ull) vuni[v] = UNI_DIV;
  }
}
static uint8_t uniJoin(uint8_t a, uint8_t b) {
  if (a == UNI_UNREACH) return b;
  if (b == UNI_UNREACH) return a;
  return (a == UNI_UNIF && b == UNI_UNIF) ? UNI_UNIF : UNI_DIV;
}
static void failClosedUniformity(C *c) {
  c->hasUniform = 0;
  free(c->blkInUniMask); c->blkInUniMask = NULL;
  free(c->blkInAllAct); c->blkInAllAct = NULL;
  free(c->blkInEntryExec); c->blkInEntryExec = NULL;
  free(c->blkInVuni); c->blkInVuni = NULL;
  for (int k = 0; k < c->norder; k++) {
    Block *b = &c->block[c->order[k]];
    memset(b->uni, UNI_DIV, sizeof b->uni);
    memset(b->exitUni, UNI_DIV, sizeof b->exitUni);
    b->divBranch = 1;
    b->exitUniVcc = 0;
    b->exitUniExec = 0;
  }
}
static void uniformity(C *c) {
  int nb = c->nblock;
  size_t snb = (size_t)(nb > 0 ? nb : 1);
  uint8_t *divPath = calloc(snb, 1);
  uint8_t *bvis = calloc(snb, 1);
  uint8_t (*inUM)[R_COUNT]  = calloc(snb, R_COUNT);
  uint8_t (*outUM)[R_COUNT] = calloc(snb, R_COUNT);
  uint8_t (*inAA)[R_COUNT]  = calloc(snb, R_COUNT);
  uint8_t (*outAA)[R_COUNT] = calloc(snb, R_COUNT);
  uint8_t (*inEE)[R_COUNT]  = calloc(snb, R_COUNT);
  uint8_t (*outEE)[R_COUNT] = calloc(snb, R_COUNT);
  uint8_t (*inV)[256]       = malloc(snb * 256u);
  uint8_t (*outV)[256]      = malloc(snb * 256u);
  if (!divPath || !bvis || !inUM || !outUM || !inAA || !outAA || !inEE || !outEE || !inV || !outV) {
    free(divPath); free(bvis); free(inUM); free(outUM); free(inAA); free(outAA); free(inEE); free(outEE); free(inV); free(outV);
    failClosedUniformity(c);
    return;
  }
  memset(inV, UNI_UNREACH, snb * 256u);
  memset(outV, UNI_UNREACH, snb * 256u);
  int needLoopDef = (c->lossy && c->reducible && nb > 0);
  Regs *loopDef = needLoopDef ? calloc((size_t)nb, sizeof(Regs)) : NULL;
  uint64_t (*vLoopDef)[4] = needLoopDef ? calloc((size_t)nb, sizeof *vLoopDef) : NULL;
  uint64_t (*vClobIdom)[4] = needLoopDef ? calloc((size_t)nb, sizeof *vClobIdom) : NULL;
  if (needLoopDef) {
    uint64_t (*bvDef)[4] = calloc((size_t)nb, sizeof *bvDef);
    uint8_t *vis = malloc((size_t)nb);
    int *q = malloc((size_t)nb * sizeof *q);
    if (!loopDef || !vLoopDef || !vClobIdom || !bvDef || !vis || !q) {
      free(bvDef); free(vis); free(q); free(loopDef); free(vLoopDef); free(vClobIdom);
      free(divPath); free(bvis); free(inUM); free(outUM); free(inAA); free(outAA); free(inEE); free(outEE); free(inV); free(outV);
      failClosedUniformity(c);
      return;
    }
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      const Block *bu = &c->block[bi];
      for (uint32_t oi = 0; oi < bu->count; oi++) opVgprDefMask(&c->op[bu->first + oi], bvDef[bi]);
    }
    for (int k = 0; k < c->norder; k++) {
      int h = c->order[k];
      const Block *bh = &c->block[h];
      if (!bh->header) continue;
      memset(vis, 0, (size_t)nb);
      int qh = 0, qt = 0;
      vis[h] = 1;
      for (int p = 0; p < bh->nprev; p++) {
        int pr = bh->prev[p];
        if (c->block[pr].rpo >= bh->rpo && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
      }
      while (qh < qt) {
        int u = q[qh++];
        for (int p = 0; p < c->block[u].nprev; p++) {
          int pr = c->block[u].prev[p];
          if (!vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
        }
      }
      for (int u = 0; u < nb; u++) {
        if (!vis[u]) continue;
        const Block *bu = &c->block[u];
        for (uint32_t oi = 0; oi < bu->count; oi++)
          for (int w = 0; w < 3; w++) loopDef[h].w[w] |= c->op[bu->first + oi].def.w[w];
        for (int w = 0; w < 4; w++) vLoopDef[h][w] |= bvDef[u][w];
      }
    }
    for (int k = 1; k < c->norder; k++) {
      int u = c->order[k], d = c->block[u].idom;
      if (d < 0) continue;
      memset(vis, 0, (size_t)nb);
      int qh = 0, qt = 0;
      for (int p = 0; p < c->block[u].nprev; p++) {
        int pr = c->block[u].prev[p];
        if (pr != d && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
      }
      while (qh < qt) {
        int x = q[qh++];
        for (int w = 0; w < 4; w++) vClobIdom[u][w] |= bvDef[x][w];
        for (int p = 0; p < c->block[x].nprev; p++) {
          int pr = c->block[x].prev[p];
          if (pr != d && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
        }
      }
    }
    free(bvDef); free(vis); free(q);
  }
  for (int k = 0; k < c->norder; k++) {
    Block *b = &c->block[c->order[k]];
    memset(b->uni, UNI_UNREACH, sizeof b->uni);
    memset(b->exitUni, UNI_UNREACH, sizeof b->exitUni);
    b->divBranch = 0;
    b->exitUniVcc = 0;
    b->exitUniExec = 0;
  }
  for (int changed = 1; changed;) {
    changed = 0;
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      Block *b = &c->block[bi];
      uint8_t in[R_COUNT], um[R_COUNT], aa[R_COUNT], ee[R_COUNT], iv[256];
      uint8_t dp = 0;
      if (bi == 0) {
        memset(um, 0, sizeof um);
        memset(aa, 0, sizeof aa);
        memset(ee, 0, sizeof ee);
        memset(iv, UNI_DIV, sizeof iv);
        if (c->p->stage == GPU_VERTEX) {
          setMaskBits(c, R_EXEC, 1u, 1u, 0u, um, aa, ee);
        } else if (c->p->stage == GPU_PIXEL) {
          setMaskBits(c, R_EXEC, 0u, 0u, 1u, um, aa, ee);
        }
        if (!c->lossy) {
          memset(in, UNI_UNIF, sizeof in);
        } else {
          memset(in, UNI_DIV, sizeof in);
          for (uint32_t ik = 0; ik < c->p->ninit; ik++) {
            const gpuInit *gi = &c->p->init[ik];
            if (!gi->vgpr && (gi->kind == GPU_IN_USER || gi->kind == GPU_IN_CONST)) {
              for (unsigned n = 0; n < gi->count; n++)
                if (gi->reg + n < R_VCC) in[gi->reg + n] = UNI_UNIF;
            }
          }
        }
        if (b->nprev > 0) {
          for (int p = 0; p < b->nprev; p++) {
            int pi = b->prev[p];
            if (!bvis[pi]) continue;
            for (unsigned r = 0; r < R_COUNT; r++) {
              um[r] &= outUM[pi][r];
              aa[r] &= outAA[pi][r];
              ee[r] &= outEE[pi][r];
            }
            if (c->block[pi].divBranch || divPath[pi]) dp = 1;
          }
          if (c->lossy) {
            if (c->reducible && b->header && loopDef) {
              for (unsigned r = 0; r < R_COUNT; r++)
                if (regHas(&loopDef[0], r)) { in[r] = UNI_DIV; if (!aa[r]) um[r] = 0; }
            } else if (!c->reducible) {
              memset(in, UNI_DIV, sizeof in);
              for (unsigned r = 0; r < R_COUNT; r++) if (!aa[r]) um[r] = 0;
            }
          }
        }
      } else {
        memset(in, UNI_UNREACH, sizeof in);
        memset(um, 0, sizeof um);
        memset(aa, 0, sizeof aa);
        memset(ee, 0, sizeof ee);
        memset(iv, UNI_UNREACH, sizeof iv);
        int anyPred = 0;
        for (int p = 0; p < b->nprev; p++) {
          int pi = b->prev[p];
          const Block *x = &c->block[pi];
          for (unsigned r = 0; r < R_COUNT; r++) in[r] = uniJoin(in[r], x->exitUni[r]);
          if (x->divBranch || divPath[pi]) dp = 1;
          if (!bvis[pi]) continue;
          if (!anyPred) {
            memcpy(um, outUM[pi], sizeof um);
            memcpy(aa, outAA[pi], sizeof aa);
            memcpy(ee, outEE[pi], sizeof ee);
            memcpy(iv, outV[pi], sizeof iv);
            anyPred = 1;
          } else {
            for (unsigned r = 0; r < R_COUNT; r++) {
              um[r] &= outUM[pi][r];
              aa[r] &= outAA[pi][r];
              ee[r] &= outEE[pi][r];
            }
            for (unsigned v = 0; v < 256u; v++) iv[v] = uniJoin(iv[v], outV[pi][v]);
          }
        }
        if (!anyPred) continue;
        if (c->lossy) {
          // Sound transitive divergent-control taint: any reg/VGPR written on a divergent arm or loop
          // becomes UNI_DIV on merge/header (or any join on irreducible CFGs); untouched draw-uniform regs stay UNI_UNIF.
          int isJoinOrLoop = c->reducible ? (b->merge || b->header) : (b->nprev > 1);
          if (isJoinOrLoop && dp) {
            if (c->reducible) {
              for (unsigned r = 0; r < R_COUNT; r++) {
                if ((b->merge && regHas(&b->clobberFromIdom, r)) || (b->header && loopDef && regHas(&loopDef[bi], r))) {
                  in[r] = UNI_DIV;
                  if (!aa[r]) um[r] = 0;
                }
              }
              for (unsigned v = 0; v < 256u; v++) {
                if ((b->merge && vClobIdom && (vClobIdom[bi][v >> 6] >> (v & 63u) & 1ull)) ||
                    (b->header && vLoopDef && (vLoopDef[bi][v >> 6] >> (v & 63u) & 1ull)))
                  iv[v] = UNI_DIV;
              }
            } else {
              memset(in, UNI_DIV, sizeof in);
              for (unsigned r = 0; r < R_COUNT; r++) if (!aa[r]) um[r] = 0;
              memset(iv, UNI_DIV, sizeof iv);
            }
          }
        } else if (b->merge) {
          int anyDiv = 0;
          for (int p = 0; p < b->nprev; p++) if (c->block[b->prev[p]].divBranch) { anyDiv = 1; break; }
          if (anyDiv) {
            memset(in, UNI_DIV, sizeof in);
            memset(um, 0, sizeof um); memset(aa, 0, sizeof aa); memset(ee, 0, sizeof ee);
            memset(iv, UNI_DIV, sizeof iv);
          }
        }
      }
      uint8_t cur[R_COUNT], cum[R_COUNT], caa[R_COUNT], cee[R_COUNT], cv[256];
      memcpy(cur, in, sizeof cur);
      memcpy(cum, um, sizeof cum);
      memcpy(caa, aa, sizeof caa);
      memcpy(cee, ee, sizeof cee);
      memcpy(cv, iv, sizeof cv);
      for (uint32_t oi = 0; oi < b->count; oi++) {
        const Op *op = &c->op[b->first + oi];
        if (!isBranch(&op->i)) uniStep(c, op, cur, cum, caa, cee, cv);
      }
      uint8_t divBr = 0;
      if (b->count && b->nnext == 2) {
        const Op *br = &c->op[b->first + b->count - 1];
        if (isBranch(&br->i)) {
          unsigned bop = (br->i.row->enc == E_SOPP) ? br->i.row->op : 0u;
          if ((bop == 6u || bop == 7u) && b->exitKind[R_VCC] == KIND_M && cum[R_VCC]) {
            divBr = 0;
          } else if ((bop == 8u || bop == 9u) && b->exitKind[R_EXEC] == KIND_M && cum[R_EXEC]) {
            divBr = 0;
          } else {
            int sawUse = 0;
            for (unsigned r = 0; r < R_COUNT; r++) {
              if (regHas(&br->use, r)) {
                sawUse = 1;
                if (cur[r] == UNI_DIV) { divBr = 1; break; }
              }
            }
            if (c->lossy && !sawUse) divBr = 1;
          }
        }
      }
      uint8_t oldDp = divPath[bi];
      if (!bvis[bi] || memcmp(in, b->uni, sizeof in) || memcmp(cur, b->exitUni, sizeof cur) ||
          memcmp(um, inUM[bi], sizeof um) || memcmp(cum, outUM[bi], sizeof cum) ||
          memcmp(aa, inAA[bi], sizeof aa) || memcmp(caa, outAA[bi], sizeof caa) ||
          memcmp(ee, inEE[bi], sizeof ee) || memcmp(cee, outEE[bi], sizeof cee) ||
          memcmp(iv, inV[bi], sizeof iv) || memcmp(cv, outV[bi], sizeof cv) ||
          divBr != b->divBranch || dp != oldDp) {
        bvis[bi] = 1;
        memcpy(b->uni, in, sizeof in);
        memcpy(b->exitUni, cur, sizeof cur);
        memcpy(inUM[bi], um, sizeof um); memcpy(outUM[bi], cum, sizeof cum);
        memcpy(inAA[bi], aa, sizeof aa); memcpy(outAA[bi], caa, sizeof caa);
        memcpy(inEE[bi], ee, sizeof ee); memcpy(outEE[bi], cee, sizeof cee);
        memcpy(inV[bi], iv, sizeof iv);  memcpy(outV[bi], cv, sizeof cv);
        b->exitUniVcc = cum[R_VCC];
        b->exitUniExec = cum[R_EXEC];
        b->divBranch = divBr;
        divPath[bi] = dp;
        changed = 1;
      }
    }
  }
  c->blkInUniMask = &inUM[0][0];
  c->blkInAllAct = &inAA[0][0];
  c->blkInEntryExec = &inEE[0][0];
  c->blkInVuni = &inV[0][0];
  free(outUM); free(outAA); free(outEE); free(outV);
  free(divPath); free(bvis);
  free(loopDef); free(vLoopDef); free(vClobIdom);
}
static int computeIdomClobber(C *c) {
  if (!c->reducible || c->nblock <= 0) return 1;
  Regs *bdef = calloc((size_t)c->nblock, sizeof(Regs));
  uint8_t *vis = malloc((size_t)c->nblock);
  int *q = malloc((size_t)c->nblock * sizeof(int));
  if (!bdef || !vis || !q) { free(bdef); free(vis); free(q); return 0; }
  for (int k = 0; k < c->norder; k++) {
    int bi = c->order[k];
    const Block *b = &c->block[bi];
    for (uint32_t oi = 0; oi < b->count; oi++)
      for (int w = 0; w < 3; w++) bdef[bi].w[w] |= c->op[b->first + oi].def.w[w];
  }
  for (int k = 1; k < c->norder; k++) {
    int u = c->order[k], d = c->block[u].idom;
    memset(&c->block[u].clobberFromIdom, 0, sizeof(Regs));
    if (d < 0) continue;
    memset(vis, 0, (size_t)c->nblock);
    int qh = 0, qt = 0;
    for (int p = 0; p < c->block[u].nprev; p++) {
      int pr = c->block[u].prev[p];
      if (pr != d && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
    }
    while (qh < qt) {
      int x = q[qh++];
      for (int w = 0; w < 3; w++) c->block[u].clobberFromIdom.w[w] |= bdef[x].w[w];
      for (int p = 0; p < c->block[x].nprev; p++) {
        int pr = c->block[x].prev[p];
        if (pr != d && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
      }
    }
  }
  free(bdef); free(vis); free(q);
  return 1;
}
static int dominates(const C *c, int anc, int node) {
  if (anc < 0 || node < 0) return 0;
  while (node != anc) {
    if (node == 0 || c->block[node].idom < 0 || c->block[node].idom == node) return 0;
    node = c->block[node].idom;
  }
  return 1;
}
static void regSetPair(Regs *r, unsigned k, int val) {
  if (k >= R_SCC || k == R_NULL) return;
  if (val) {
    r->w[k >> 6] |= 1ull << (k & 63);
    if (k + 1 < R_SCC) r->w[(k + 1) >> 6] |= 1ull << ((k + 1) & 63);
  } else {
    r->w[k >> 6] &= ~(1ull << (k & 63));
    if (k + 1 < R_SCC) r->w[(k + 1) >> 6] &= ~(1ull << ((k + 1) & 63));
  }
}
static void regSetMask(const C *c, Regs *r, unsigned k, int val) {
  if (k >= R_SCC || k == R_NULL) return;
  if (c->wave64) { regSetPair(r, k, val); return; }
  if (val) r->w[k >> 6] |= 1ull << (k & 63);
  else r->w[k >> 6] &= ~(1ull << (k & 63));
}
static int regHasMask(const C *c, const Regs *r, unsigned k) {
  if (k >= R_SCC || k == R_NULL) return 0;
  if (c->wave64) return !(k & 1u) && (k + 1u < R_SCC) && regHas(r, k) && regHas(r, k + 1u);
  return regHas(r, k);
}
static int isZeroMaskSrc(const C *c, const Regs *cur, unsigned a) {
  return a == 128u || a == R_NULL || regHasMask(c, cur, a);
}
// What one instruction leaves of the masks that surely hold a lane (zeroExecPreserving).
static void someLeft(const Op *o, Regs *on) {
  const char *nm = o->i.row->name; const int enc = o->i.row->enc;
  const Regs was = *on;
  for (int j = 0; j < 3; j++) on->w[j] &= ~o->def.w[j];
  if (enc != E_SOP1 && enc != E_SOP2) return;
  const unsigned d = instField(&o->i, 16, 7), a = instField(&o->i, 0, 8), b = instField(&o->i, 8, 8);
  const int sa = a == 193u || (a < R_SCC && regHas(&was, a)), sb = b == 193u || (b < R_SCC && regHas(&was, b)), se = regHas(&was, R_EXEC);
  if (d >= R_SCC) return;
  if (!strcmp(nm, "s_mov_b32")) { if (sa) regPut(on, d); }
  else if (enc == E_SOP1 && strstr(nm, "_saveexec_b32")) { if (se) regPut(on, d); if (!strcmp(nm, "s_or_saveexec_b32") && (sa || se)) regPut(on, R_EXEC); }
  else if (!strcmp(nm, "s_or_b32")) { if (sa || sb) regPut(on, d); }
}
// The masks that are the same as EXEC at a block's end, by its own instructions.
static Regs likeExec(const C *c, const Block *b) {
  Regs same = {{0}};
  for (uint32_t oi = 0; oi < b->count; oi++) {
    const Op *o = &c->op[b->first + oi];
    const char *nm = o->i.row->name;
    if (regHas(&o->def, R_EXEC)) same = (Regs){{0}};
    for (int j = 0; j < 3; j++) same.w[j] &= ~o->def.w[j];
    if (o->i.row->enc != E_SOP1) continue;
    const unsigned d = instField(&o->i, 16, 7);
    if (d < R_SCC && d != R_EXEC && d != R_NULL && (!strcmp(nm, "s_andn2_wrexec_b32") || !strcmp(nm, "s_andn1_wrexec_b32") || (!strcmp(nm, "s_mov_b32") && instField(&o->i, 0, 8) == R_EXEC))) regPut(&same, d);
  }
  return same;
}
// Prove that for any lane with EXEC == 0 at entry of nz_tgt, EXEC stays 0 at EVERY op in R and at every exit to zero_tgt.
// ask, dead (native ray text, else NULL): an op that asks the wave about a mask must ask about one that is zero in such a lane, so that its answer is the same without the lane. The text
// of dead blocks never runs: they ask nothing. What stands in their place sets the same masks, each a part of EXEC.
// start (computeLaneLoops, else NULL): the masks that are zero in the lane where R begins; while EXEC is not among them only operations on masks may run. They must be zero again whenever the
// lane comes back there. sets: the masks a walk itself sets in place of its dead blocks, by its first block.
// also: masks that are zero in the lane besides EXEC, as copies of it (likeExec).
// An op that takes the first lane's value (ASK_FIRST) gets the same one without the lane as long as any lane is on: with none on the console takes lane 0, which may be the one that left. `some` holds
// the masks that are surely not empty: EXEC behind a branch that asked, a copy of it, an OR with it.
static int zeroExecPreserving(const C *c, const uint8_t *inR, int nz_tgt, int zero_tgt, const uint8_t *ask, const uint8_t *dead, const Regs *start, const Regs *sets, const Regs *also) {
  Regs *zIn = calloc((size_t)c->nblock, sizeof(Regs));
  Regs *zOut = calloc((size_t)c->nblock, sizeof(Regs));
  uint8_t *init = calloc((size_t)c->nblock, 1);
  Regs *some = ask ? calloc((size_t)c->nblock, sizeof(Regs)) : NULL;
  if (!zIn || !zOut || !init || (ask && !some)) { free(zIn); free(zOut); free(init); free(some); return 0; }
  if (some && !start) {   // whoever comes in through the branch comes in with lanes on; any other way in may bring none
    int ways = 0;
    for (int p = 0; p < c->block[nz_tgt].nprev; p++) ways += !inR[c->block[nz_tgt].prev[p]];
    if (ways <= 1) regPut(&some[nz_tgt], R_EXEC);
  }
  if (start) zIn[nz_tgt] = *start; else { if (also) zIn[nz_tgt] = *also; regSetMask(c, &zIn[nz_tgt], R_EXEC, 1); }
  init[nz_tgt] = 1;
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      int w = c->order[k];
      if (!inR[w] || !init[w]) continue;
      Regs cur = zIn[w];
      if (!regHasMask(c, &cur, R_EXEC) && !start) { free(zIn); free(zOut); free(init); free(some); return 0; }
      Regs on = some ? some[w] : (Regs){{0}};
      const Block *bw = &c->block[w];
      const int walk = sets && dead[w];   // the walk stands here: these instructions never run, and the walk's own masks are parts of EXEC
      if (walk && (sets[w].w[0] | sets[w].w[1] | sets[w].w[2])) {
        if (!regHasMask(c, &cur, R_EXEC)) { free(zIn); free(zOut); free(init); free(some); return 0; }
        for (int j = 0; j < 3; j++) { cur.w[j] |= sets[w].w[j]; on.w[j] &= ~sets[w].w[j]; }
      }
      if (walk) on.w[R_EXEC >> 6] &= ~(1ull << (R_EXEC & 63u));
      for (uint32_t oi = 0; !walk && oi < bw->count; oi++) {
        const Op *o = &c->op[bw->first + oi];
        const int asks = ask && !dead[w] ? ask[o - c->op] : 0;
        if (((asks & ASK_VCC) && !regHasMask(c, &cur, R_VCC)) || ((asks & ASK_FIRST) && !regHas(&on, R_EXEC))) { free(zIn); free(zOut); free(init); free(some); return 0; }
        if (isBranch(&o->i)) continue;
        if (some) someLeft(o, &on);
        int enc = o->i.row->enc, asked = asks & ASK_ANY, quiet = 0;
        const char *nm = o->i.row->name;
        size_t nlen = strlen(nm);
        int lanes = (nlen >= 4) && ((c->wave64 && !strcmp(nm + nlen - 4, "_b64")) ||
                                    (!c->wave64 && !strcmp(nm + nlen - 4, "_b32")));
        if (enc == E_VOPC || (enc == E_VOP3 && !strncmp(nm, "v_cmp", 5))) {
          int ze = regHasMask(c, &cur, R_EXEC);
          for (int j = 0; j < 3; j++) cur.w[j] = ze ? (cur.w[j] | o->def.w[j]) : (cur.w[j] & ~o->def.w[j]);
        } else if (enc == E_SOP1 && lanes && !strncmp(nm, "s_mov_b", 7)) {
          unsigned d = instField(&o->i, 16, 7), a = instField(&o->i, 0, 8);
          regSetMask(c, &cur, d, isZeroMaskSrc(c, &cur, a));
        } else if (enc == E_SOP1 && lanes && strstr(nm, "_saveexec_b")) {
          unsigned d = instField(&o->i, 16, 7), a = instField(&o->i, 0, 8);
          int ze = regHasMask(c, &cur, R_EXEC);
          int za = isZeroMaskSrc(c, &cur, a);
          int nextE = 0;
          if (!strncmp(nm, "s_and_saveexec_", 15)) nextE = ze || za;
          else if (!strncmp(nm, "s_andn1_saveexec_", 17)) nextE = ze;
          else if (!strncmp(nm, "s_andn2_saveexec_", 17)) nextE = za;
          else if (!strncmp(nm, "s_or_saveexec_", 14) || !strncmp(nm, "s_xor_saveexec_", 15)) nextE = ze && za;
          regSetMask(c, &cur, d, ze);
          regSetMask(c, &cur, R_EXEC, nextE);
          quiet = nextE;
          cur.w[R_SCC >> 6] &= ~(1ull << (R_SCC & 63));
        } else if (c->rtOwn && ask && enc == E_SOP1 && lanes && (!strcmp(nm, "s_andn2_wrexec_b32") || !strcmp(nm, "s_andn1_wrexec_b32"))) {   // the lanes still to come of a loop that takes one value after the other
          const int z = nm[6] == '1' ? regHasMask(c, &cur, R_EXEC) : isZeroMaskSrc(c, &cur, instField(&o->i, 0, 8));
          regSetMask(c, &cur, instField(&o->i, 16, 7), z);
          regSetMask(c, &cur, R_EXEC, z);
          quiet = z;
          cur.w[R_SCC >> 6] &= ~(1ull << (R_SCC & 63));
        } else if (enc == E_SOP2 && lanes &&
                   (!strncmp(nm, "s_and_b", 7) || !strncmp(nm, "s_andn2_b", 9) ||
                    !strncmp(nm, "s_or_b", 6) || !strncmp(nm, "s_xor_b", 7) || !strncmp(nm, "s_cselect_b", 11))) {
          unsigned d = instField(&o->i, 16, 7), a = instField(&o->i, 0, 8), b2 = instField(&o->i, 8, 8);
          int za = isZeroMaskSrc(c, &cur, a);
          int zb = isZeroMaskSrc(c, &cur, b2);
          int z = !strncmp(nm, "s_and_b", 7) ? (za || zb)
                : !strncmp(nm, "s_andn2_b", 9) ? za
                : (za && zb);
          regSetMask(c, &cur, d, z);
          quiet = z && strncmp(nm, "s_cselect_b", 11) != 0;
          cur.w[R_SCC >> 6] &= ~(1ull << (R_SCC & 63));
        } else {
          for (int j = 0; j < 3; j++) cur.w[j] &= ~o->def.w[j];
        }
        const int early = start && (enc == E_SOP1 || enc == E_SOP2 || (enc == E_SOPP && (!strcmp(nm, "s_nop") || !strcmp(nm, "s_waitcnt"))));
        if ((asked && !quiet) || (!regHasMask(c, &cur, R_EXEC) && !early)) { free(zIn); free(zOut); free(init); free(some); return 0; }
      }
      zOut[w] = cur;
      const Inst *last = bw->count ? &c->op[bw->first + bw->count - 1u].i : NULL;
      const unsigned asksOf = last && !walk && isBranch(last) && last->row->enc == E_SOPP && bw->nnext == 2 && bw->next[0] != bw->next[1] ? last->row->op : 0u;
      for (int s = 0; s < bw->nnext; s++) {
        int nx = bw->next[s];
        if (!inR[nx]) continue;
        Regs there = on;
        if ((asksOf == 8u && s == 1) || (asksOf == 9u && s == 0)) regPut(&there, R_EXEC);   // this way only with a lane on
        if ((asksOf == 6u && s == 1) || (asksOf == 7u && s == 0)) regPut(&there, R_VCC);
        if (!init[nx]) { zIn[nx] = cur; if (some) some[nx] = there; init[nx] = 1; chg = 1; }
        else {
          for (int j = 0; some && j < 3; j++) if (some[nx].w[j] & ~there.w[j]) { some[nx].w[j] &= there.w[j]; chg = 1; }
          for (int j = 0; j < 3; j++) {
            uint64_t nv = zIn[nx].w[j] & cur.w[j];
            if (nv != zIn[nx].w[j]) { zIn[nx].w[j] = nv; chg = 1; }
          }
        }
      }
    }
  }
  int ok = 1;
  for (int k = 0; k < c->norder && ok; k++) {
    int w = c->order[k];
    if (!inR[w]) continue;
    if (!init[w] || (!start && (!regHasMask(c, &zIn[w], R_EXEC) || !regHasMask(c, &zOut[w], R_EXEC)))) { ok = 0; break; }
    const Block *bw = &c->block[w];
    for (int s = 0; s < bw->nnext; s++) {
      if (!start && bw->next[s] == zero_tgt && !regHasMask(c, &zOut[w], R_EXEC)) { ok = 0; break; }
    }
  }
  for (int j = 0; start && j < 3; j++) if (start->w[j] & ~zIn[nz_tgt].w[j]) ok = 0;
  free(zIn); free(zOut); free(init); free(some);
  return ok;
}
static int isTgUnifSrc(const Regs *unif, unsigned r) {
  return r == 128u || r == 193u || r == R_EXEC ||
         (r + 1u < R_SCC && r != R_NULL && !(r & 1u) && regHas(unif, r));
}
static int isTgSubSrc(const Regs *sub, unsigned r) {
  return r == 128u || r == R_EXEC ||
         (r + 1u < R_SCC && r != R_NULL && !(r & 1u) && regHas(sub, r));
}
static const char *tgUnifExpr(C *c, unsigned r) {
  if (r == 128u) return "false";
  if (r == 193u || r == R_EXEC) return "true";
  regPut(&c->usesU, r);
  return tmp(c, "u%u", r);
}
void tg64StepUnifMask(C *c, const Op *op, Regs *unif, Regs *sub, uint8_t *execNE, int emitText) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e <= E_SOPP) {
    int wr_exec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
    unsigned dst = instField(i, 16, 7);
    int is_saveexec = (e == E_SOP1 && strstr(nm, "_saveexec_b64") != NULL);
    if (is_saveexec && dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) {
      regSetPair(unif, dst, 1);
      regSetPair(sub, dst, 1);
      if (emitText) { regPut(&c->usesU, dst); emit(c, "u%u = true;", dst); }
    }
    if (wr_exec) {
      int shrinks_only = !strcmp(nm, "s_and_saveexec_b64") ||
                         (!strcmp(nm, "s_and_b64") && dst == R_EXEC && (instField(i, 0, 8) == R_EXEC || instField(i, 8, 8) == R_EXEC)) ||
                         (!strcmp(nm, "s_andn2_b64") && dst == R_EXEC && instField(i, 0, 8) == R_EXEC);
      if (shrinks_only) {
        memset(sub, 0, sizeof *sub);
        regSetPair(sub, R_EXEC, 1);
        if (execNE) *execNE = 0;
      } else {
        int sets_all = !strcmp(nm, "s_mov_b64") && dst == R_EXEC && instField(i, 0, 8) == 193u;
        int widens_or = !strcmp(nm, "s_or_b64") && dst == R_EXEC && (instField(i, 0, 8) == R_EXEC || instField(i, 8, 8) == R_EXEC);
        memset(unif, 0, sizeof *unif); regSetPair(unif, R_EXEC, 1);
        memset(sub, 0, sizeof *sub); regSetPair(sub, R_EXEC, 1);
        if (execNE) { if (sets_all) *execNE = 1; else if (!widens_or) *execNE = 0; }
      }
      return;
    }
    if (dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) {
      unsigned a = instField(i, 0, 8), b = (e == E_SOP2) ? instField(i, 8, 8) : 0u;
      if (e == E_SOP1 && !strcmp(nm, "s_mov_b64") && isTgUnifSrc(unif, a)) {
        if (emitText) { const char *ea = tgUnifExpr(c, a); regPut(&c->usesU, dst); emit(c, "u%u = %s;", dst, ea); }
        int sa = isTgSubSrc(sub, a);
        regSetPair(unif, dst, 1); regSetPair(sub, dst, sa);
        return;
      }
      if (e == E_SOP1 && !strcmp(nm, "s_not_b64") && isTgUnifSrc(unif, a)) {
        if (emitText) { const char *ea = tgUnifExpr(c, a); regPut(&c->usesU, dst); emit(c, "u%u = !(%s);", dst, ea); }
        regSetPair(unif, dst, 1); regSetPair(sub, dst, 0);
        return;
      }
      if (e == E_SOP2 && isTgUnifSrc(unif, a) && isTgUnifSrc(unif, b)) {
        int sa = isTgSubSrc(sub, a), sb = isTgSubSrc(sub, b);
        if (!strcmp(nm, "s_cselect_b64")) {
          if (emitText) { const char *ea = tgUnifExpr(c, a), *eb = tgUnifExpr(c, b); regPut(&c->usesU, dst); emit(c, "u%u = (scc ? %s : %s);", dst, ea, eb); }
          regSetPair(unif, dst, 1); regSetPair(sub, dst, sa && sb);
          return;
        }
        if (!strcmp(nm, "s_and_b64")) {
          if (emitText) { const char *ea = tgUnifExpr(c, a), *eb = tgUnifExpr(c, b); regPut(&c->usesU, dst); emit(c, "u%u = (%s && %s);", dst, ea, eb); }
          regSetPair(unif, dst, 1); regSetPair(sub, dst, sa || sb);
          return;
        }
        if (!strcmp(nm, "s_or_b64")) {
          if (emitText) { const char *ea = tgUnifExpr(c, a), *eb = tgUnifExpr(c, b); regPut(&c->usesU, dst); emit(c, "u%u = (%s || %s);", dst, ea, eb); }
          regSetPair(unif, dst, 1); regSetPair(sub, dst, sa && sb);
          return;
        }
        if (!strcmp(nm, "s_andn2_b64")) {
          if (emitText) { const char *ea = tgUnifExpr(c, a), *eb = tgUnifExpr(c, b); regPut(&c->usesU, dst); emit(c, "u%u = (%s && !(%s));", dst, ea, eb); }
          regSetPair(unif, dst, 1); regSetPair(sub, dst, sa);
          return;
        }
        if (!strcmp(nm, "s_xor_b64")) {
          if (emitText) { const char *ea = tgUnifExpr(c, a), *eb = tgUnifExpr(c, b); regPut(&c->usesU, dst); emit(c, "u%u = (%s != %s);", dst, ea, eb); }
          regSetPair(unif, dst, 1); regSetPair(sub, dst, sa && sb);
          return;
        }
      }
    }
  } else if (!strncmp(nm, "v_cmpx_", 7)) {
    memset(sub, 0, sizeof *sub); regSetPair(sub, R_EXEC, 1);
    if (execNE) *execNE = 0;
    return;
  } else if (!strncmp(nm, "v_cmp_", 6)) {
    unsigned to = (e == E_VOP3) ? instField(i, 0, 8) : R_VCC;
    if (e == E_VOP3 && i->form == FORM_PLAIN && instField(i, 32, 9) < 256 && instField(i, 41, 9) < 256 &&
        to + 1u < R_SCC && to != R_NULL && to != R_EXEC && !(to & 1u)) {
      regSetPair(unif, to, 1); regSetPair(sub, to, 1);
      return;
    }
  }
  if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
    memset(unif, 0, sizeof *unif); regSetPair(unif, R_EXEC, 1);
    memset(sub, 0, sizeof *sub); regSetPair(sub, R_EXEC, 1);
    if (execNE) *execNE = 0;
  }
  for (unsigned r = 0; r < R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (regHas(&op->def, r)) { regSetPair(unif, r & ~1u, 0); regSetPair(sub, r & ~1u, 0); }
  }
}
static void tg64StepNe(const Op *op, Regs *neS, uint8_t *execNE) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e <= E_SOPP) {
    int wr_exec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
    unsigned dst = instField(i, 16, 7);
    int is_saveexec = (e == E_SOP1 && strstr(nm, "_saveexec_b64") != NULL);
    int oldNE = *execNE;
    if (is_saveexec && dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) regSetPair(neS, dst, oldNE);
    if (wr_exec) {
      unsigned a = instField(i, 0, 8), b = (e == E_SOP2) ? instField(i, 8, 8) : 0u;
      int na = (a == 193u) || (a == R_EXEC && oldNE) || (a + 1u < R_SCC && a != R_NULL && !(a & 1u) && regHas(neS, a));
      int nb = (b == 193u) || (b == R_EXEC && oldNE) || (b + 1u < R_SCC && b != R_NULL && !(b & 1u) && regHas(neS, b));
      if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) *execNE = (uint8_t)na;
      else if (e == E_SOP2 && !strcmp(nm, "s_or_b64")) *execNE = (uint8_t)(na || nb);
      else if (e == E_SOP1 && !strcmp(nm, "s_or_saveexec_b64")) *execNE = (uint8_t)(oldNE || na);
      else *execNE = 0;
      regSetPair(neS, R_EXEC, *execNE);
      if (e == E_SOP1 && strstr(nm, "_wrexec_b64") && dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u))
        regSetPair(neS, dst, *execNE);
      return;
    }
    if (dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) {
      unsigned a = instField(i, 0, 8), b = (e == E_SOP2) ? instField(i, 8, 8) : 0u;
      int na = (a == 193u) || (a == R_EXEC && oldNE) || (a + 1u < R_SCC && a != R_NULL && !(a & 1u) && regHas(neS, a));
      int nb = (b == 193u) || (b == R_EXEC && oldNE) || (b + 1u < R_SCC && b != R_NULL && !(b & 1u) && regHas(neS, b));
      if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) { regSetPair(neS, dst, na); return; }
      if (e == E_SOP2 && !strcmp(nm, "s_or_b64")) { regSetPair(neS, dst, na || nb); return; }
    }
  } else if (!strncmp(nm, "v_cmpx_", 7)) {
    *execNE = 0;
    regSetPair(neS, R_EXEC, 0);
    return;
  }
  if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
    *execNE = 0;
    regSetPair(neS, R_EXEC, 0);
  }
  for (unsigned r = 0; r < R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (regHas(&op->def, r)) regSetPair(neS, r & ~1u, 0);
  }
}
static void computeTg64UniformMasks(C *c) {
  if (!c->tg64 || c->whole || !c->reducible || c->nblock <= 0) return;
  int nb = c->nblock;
  Regs *outU = calloc((size_t)nb, sizeof(Regs));
  Regs *outSub = calloc((size_t)nb, sizeof(Regs));
  Regs *outNeS = calloc((size_t)nb, sizeof(Regs));
  uint8_t (*outNE)[2] = calloc((size_t)nb, 2);
  uint8_t *vis = calloc((size_t)nb, 1);
  if (!outU || !outSub || !outNeS || !outNE || !vis) { free(outU); free(outSub); free(outNeS); free(outNE); free(vis); return; }
  for (int k = 0; k < c->norder; k++) {
    Block *b = &c->block[c->order[k]];
    memset(&b->unifMaskIn, 0, sizeof b->unifMaskIn);
    memset(&b->subExecIn, 0, sizeof b->subExecIn);
    b->execNonEmptyIn = 0;
    b->localVccBranch = 0;
  }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      Block *b = &c->block[bi];
      Regs inU = {{0}}, inSub = {{0}}, inNeS = {{0}};
      uint8_t inNE = 0;
      if (bi == 0) {
        regSetPair(&inU, R_EXEC, 1);
        regSetPair(&inSub, R_EXEC, 1);
        inNE = 0;
      } else {
        int first = 1;
        for (int p = 0; p < b->nprev; p++) {
          int pr = b->prev[p];
          if (!vis[pr]) continue;
          uint8_t edgeNE = 1;
          int matched = 0;
          const Block *bp = &c->block[pr];
          for (int s = 0; s < bp->nnext; s++) {
            if (bp->next[s] == bi) { edgeNE &= outNE[pr][s]; matched = 1; }
          }
          if (!matched) edgeNE = 0;
          if (first) { inU = outU[pr]; inSub = outSub[pr]; inNeS = outNeS[pr]; inNE = edgeNE; first = 0; }
          else {
            for (int w = 0; w < 3; w++) {
              inU.w[w] &= outU[pr].w[w];
              inSub.w[w] &= outSub[pr].w[w];
              inNeS.w[w] &= outNeS[pr].w[w];
            }
            inNE &= edgeNE;
          }
        }
        regSetPair(&inU, R_EXEC, 1);
        regSetPair(&inSub, R_EXEC, 1);
        regSetPair(&inNeS, R_EXEC, inNE);
      }
      Regs cu = inU, cs = inSub, cnes = inNeS;
      uint8_t cne = inNE;
      for (uint32_t oi = 0; oi < b->count; oi++) {
        const Op *op = &c->op[b->first + oi];
        if (!isBranch(&op->i)) {
          tg64StepUnifMask(c, op, &cu, &cs, NULL, 0);
          tg64StepNe(op, &cnes, &cne);
        }
      }
      uint8_t e0 = cne, e1 = cne;
      uint8_t lvcc = 0;
      if (b->count && b->nnext == 2) {
        const Op *last = &c->op[b->first + b->count - 1];
        if (isBranch(&last->i) && last->i.row->enc == E_SOPP) {
          unsigned op = last->i.row->op;
          if (op == 8) { e0 = 0; e1 = 1; }      // s_cbranch_execz: next[0]=zero, next[1]=non-zero
          else if (op == 9) { e0 = 1; e1 = 0; } // s_cbranch_execnz: next[0]=non-zero, next[1]=zero
          else if ((op == 6 || op == 7) && b->exitKind[R_VCC] == KIND_M &&
                   regHas(&cu, R_VCC) && regHas(&cs, R_VCC)) {
            lvcc = cne ? 1u : 2u;
          }
        }
      }
      if (!vis[bi] || memcmp(&inU, &b->unifMaskIn, sizeof inU) || memcmp(&inSub, &b->subExecIn, sizeof inSub) ||
          inNE != b->execNonEmptyIn || memcmp(&cu, &outU[bi], sizeof cu) || memcmp(&cs, &outSub[bi], sizeof cs) ||
          memcmp(&cnes, &outNeS[bi], sizeof cnes) || e0 != outNE[bi][0] || e1 != outNE[bi][1] || lvcc != b->localVccBranch) {
        vis[bi] = 1;
        b->unifMaskIn = inU; b->subExecIn = inSub; b->execNonEmptyIn = inNE;
        outU[bi] = cu; outSub[bi] = cs; outNeS[bi] = cnes; outNE[bi][0] = e0; outNE[bi][1] = e1;
        b->localVccBranch = lvcc;
        chg = 1;
      }
    }
  }
  c->hasTgLocalVcc = 0;
  for (int k = 0; k < c->norder; k++) {
    if (c->block[c->order[k]].localVccBranch) { c->hasTgLocalVcc = 1; break; }
  }
  free(outU); free(outSub); free(outNeS); free(outNE); free(vis);
}
// Sound CFG proof for tg64: prove which s_cbranch_execz/execnz branches can safely use 1-cycle
// intra-SIMD32 simd_any(m126) instead of threadgroup-wide g_any64_tg (which costs a threadgroup_barrier).
static void computeTg64LocalBranches(C *c) {
  if (!c->tg64 || c->whole || !c->reducible || c->nblock <= 0) return;
  Regs *bdef = calloc((size_t)c->nblock, sizeof(Regs));
  uint8_t *sync = calloc((size_t)c->nblock, 1);
  uint8_t *inR = malloc((size_t)c->nblock);
  int *q = malloc((size_t)c->nblock * sizeof(int));
  if (!bdef || !sync || !inR || !q) { free(bdef); free(sync); free(inR); free(q); return; }
  c->pass = PASS_KIND;
  for (int k = 0; k < c->norder; k++) {
    int bi = c->order[k];
    Block *b = &c->block[bi];
    b->baseSync = 0; b->execBranch = 0; b->localExecBranch = 0;
    for (uint32_t oi = 0; oi < b->count; oi++)
      for (int w = 0; w < 3; w++) bdef[bi].w[w] |= c->op[b->first + oi].def.w[w];
    c->trackSync = 1; c->curHasSync = 0;
    c->ldsPending = b->nprev ? b->inLds : 0;
    memcpy(c->kind, b->kind, sizeof c->kind);
    memcpy(c->full, b->full, sizeof c->full);
    memcpy(c->written, b->written, sizeof c->written);
    c->mode = b->mode;
    lowerBlock(c, bi);
    if (b->nnext == 0) c->curHasSync = 1;
    // Check outgoing edge kind conversions: KIND_M -> !KIND_M triggers BALLOT64.
    for (int s = 0; s < b->nnext && !c->curHasSync; s++) {
      const Block *nx = &c->block[b->next[s]];
      for (unsigned r = 0; r < R_SCC; r++) {
        if (regHas(&nx->in, r) && c->kind[r] == KIND_M && nx->kind[r] != KIND_M) { c->curHasSync = 1; break; }
      }
    }
    if (b->count) {
      const Op *last = &c->op[b->first + b->count - 1];
      if (isBranch(&last->i) && last->i.row->enc == E_SOPP) {
        unsigned op = last->i.row->op;
        if ((op == 6 || op == 7) && c->kind[R_VCC] == KIND_M && b->localVccBranch != 1) c->curHasSync = 1;
        else if ((op == 8 || op == 9) && b->nnext == 2 && b->next[0] != b->next[1] && c->kind[R_EXEC] == KIND_M) b->execBranch = 1;
      }
    }
    b->baseSync = (uint8_t)c->curHasSync;
    b->localExecBranch = b->execBranch;
    sync[bi] = b->baseSync;
    c->trackSync = 0; c->curHasSync = 0;
  }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      Block *b = &c->block[bi];
      if (!b->localExecBranch) continue;
      const Op *last = &c->op[b->first + b->count - 1];
      int is_ez = (last->i.row->op == 8);
      int zero_tgt = is_ez ? b->next[0] : b->next[1];
      int nz_tgt = is_ez ? b->next[1] : b->next[0];
      memset(inR, 0, (size_t)c->nblock);
      int qh = 0, qt = 0;
      inR[nz_tgt] = 1; q[qt++] = nz_tgt;
      int ok = 1;
      Regs defR = {{0}};
      while (qh < qt && ok) {
        int w = q[qh++];
        const Block *bw = &c->block[w];
        if (bw->nnext == 0 || sync[w]) { ok = 0; break; }
        for (int j = 0; j < 3; j++) defR.w[j] |= bdef[w].w[j];
        for (int s = 0; s < bw->nnext; s++) {
          int nx = bw->next[s];
          if (nx == zero_tgt) continue;
          if (!inR[nx]) { inR[nx] = 1; q[qt++] = nx; }
        }
      }
      if (ok) {
        const Block *zt = &c->block[zero_tgt];
        for (unsigned r = 0; r < R_COUNT; r++) {
          if (r == R_EXEC || r == R_EXEC + 1) continue;
          if (regHas(&defR, r) && regHas(&zt->in, r)) { ok = 0; break; }
        }
        if (ok && (regHas(&defR, R_EXEC) || regHas(&defR, R_EXEC + 1)) &&
            (regHas(&zt->in, R_EXEC) || regHas(&zt->in, R_EXEC + 1))) {
          if (!zeroExecPreserving(c, inR, nz_tgt, zero_tgt, NULL, NULL, NULL, NULL, NULL)) ok = 0;
        }
      }
      if (!ok) {
        b->localExecBranch = 0;
        sync[bi] = 1;
        chg = 1;
      }
    }
  }
  free(bdef); free(sync); free(inR); free(q);
}
// The blocks of a native ray text that never run: what the ray unit does instead (rt.c). NULL: no such text, or no memory.
// 2: of a walk in two loops. sets: by a walk's first block, the masks written in its place (rtEmitLoopTop).
// asks, saved: by the same block, the block that asks whether any lane hit, plus one, and the mask of the lanes that asked.
static uint8_t *rtDeadBlocks(C *c, Regs *sets, int *asks, unsigned *saved) {
  uint8_t *dead = calloc((size_t)c->nblock, 1), *in = malloc((size_t)c->nblock);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!dead || !in || !q) { free(dead); free(in); free(q); return NULL; }
  const int label = c->label;
  const uint32_t loops = c->usesHwRt;   // rtAnalyzeLoop counts what it takes; the text's own pass counts them again
  for (int k = 0; k < c->norder; k++) {
    const int b = c->order[k];
    if (!c->block[b].header || dead[b]) continue;
    memset(in, 0, (size_t)c->nblock);
    int h = 0, t = 0;
    in[b] = 1;
    for (int p = 0; p < c->block[b].nprev; p++) { const int y = c->block[b].prev[p]; if (c->block[y].rpo >= c->block[b].rpo && !in[y]) { in[y] = 1; q[t++] = y; } }
    while (h < t) { const int u = q[h++]; for (int p = 0; p < c->block[u].nprev; p++) { const int y = c->block[u].prev[p]; if (!in[y]) { in[y] = 1; q[t++] = y; } } }
    RtLoop rt;
    if (!rtAnalyzeLoop(c, b, in, &rt)) continue;
    if (rt.phase12Blocks) for (int u = 0; u < c->nblock; u++) dead[u] |= rt.phase12Blocks[u] ? (rt.is32 ? 2u : 1u) : 0u;
    if (sets && !rt.is32) { regPut(&sets[b], rt.triEntryM); regPut(&sets[b], rt.savedM); if (rt.hasStateM) regPut(&sets[b], rt.stateM); if (!rt.onlyHit) { asks[b] = rt.phase2Block + 1; saved[b] = rt.savedM; } }
    rtFreeLoop(&rt);
  }
  c->label = label; c->usesHwRt = loops;
  free(in); free(q);
  return dead;
}
// A lane in which the masks in `start` are zero, and which goes from block `from` until it comes to `out` (by the end of block `end` alone, if that isn't -1): 1 when it does nothing there that can be
// seen, neither behind `out` nor by the other lanes, so that it may go to `out` at once. Only for native ray texts.
static int laneWaits(const C *c, int from, int out, int end, const Regs *start, const Regs *bdef, const uint8_t *sync, const uint8_t *ask, const uint8_t *dead, const Regs *sets, uint8_t *inR, int *q) {
  int qh = 0, qt = 0;
  Regs defR = {{0}};
  memset(inR, 0, (size_t)c->nblock);
  inR[from] = 1; q[qt++] = from;
  while (qh < qt) {
    const int w = q[qh++];
    const Block *b = &c->block[w];
    if (w == out || b->nnext == 0 || sync[w] || dead[w] == 2u) return 0;
    for (int x = 0; x < 3; x++) defR.w[x] |= bdef[w].w[x] | sets[w].w[x];
    for (int s = 0; s < b->nnext; s++) { const int nx = b->next[s]; if (nx == out && (end < 0 || w == end)) continue; if (!inR[nx]) { inR[nx] = 1; q[qt++] = nx; } }
  }
  if (end >= 0 && !inR[end]) return 0;
  // Behind it a number or a mask written on the way would be another turn's. A loop's own mask of the lanes left stays zero in a lane that is done.
  for (unsigned r = 0; r < R_COUNT; r++) if (r != R_EXEC && !(end >= 0 && regHas(start, r)) && regHas(&defR, r) && regHas(&c->block[out].in, r)) return 0;
  return zeroExecPreserving(c, inR, from, out, ask, dead, start, sets, NULL);
}
// Sound per-lane CFG proof for ALL non-dual reducible shaders (Wave32, single-lane Wave64, tg64):
// prove which s_cbranch_execz/execnz branches can safely emit `if (m126)` instead of `if (ANY(m126))`
// (dropping simd_any / g_any64_tg barriers AND allowing inner `if (m126)` guard elision on nz_tgt).
static void computeLaneExecBranches(C *c) {
  if (c->whole || c->dual || c->readthrough || c->rawpages || !c->reducible || c->nblock <= 0) return;
  Regs *bdef = calloc((size_t)c->nblock, sizeof(Regs));
  uint8_t *sync = calloc((size_t)c->nblock, 1);
  uint8_t *inR = malloc((size_t)c->nblock);
  int *q = malloc((size_t)c->nblock * sizeof(int));
  if (!bdef || !sync || !inR || !q) { free(bdef); free(sync); free(inR); free(q); return; }
  Regs *sets = c->rtBranch ? calloc((size_t)c->nblock, sizeof *sets) : NULL;
  int *ask2 = sets ? calloc((size_t)c->nblock, sizeof *ask2) : NULL;
  unsigned *ask2Saved = ask2 ? calloc((size_t)c->nblock, sizeof *ask2Saved) : NULL;
  if (!ask2Saved) { free(sets); free(ask2); sets = NULL; ask2 = NULL; }
  // Native ray text: the walk's own blocks are dead, a store to group memory nobody reads goes (rtDropLds), and a question to the wave is judged by its mask (zeroExecPreserving).
  uint8_t *dead = c->rtBranch && !c->wave64 && !c->tg64 ? rtDeadBlocks(c, sets, ask2, ask2Saved) : NULL, *ask = dead ? calloc(c->nop ? c->nop : 1, 1) : NULL, *stores = ask ? calloc((size_t)c->nblock, 1) : NULL;
  if (!stores) { free(dead); free(ask); dead = ask = NULL; }
  int ldsRead = 0;
  if (dead) for (int k = 0; k < c->norder; k++) {
    const Block *b = &c->block[c->order[k]];
    if (!dead[c->order[k]]) for (uint32_t oi = 0; oi < b->count; oi++) { const Inst *i = &c->op[b->first + oi].i; if (i->row->enc == E_DS && strncmp(i->row->name, "ds_write", 8)) ldsRead = 1; }
  }
  c->askOps = ask;
  c->pass = PASS_KIND;
  for (int k = 0; k < c->norder; k++) {
    int bi = c->order[k];
    Block *b = &c->block[bi];
    b->laneExecBranch = 0; b->laneLoopAt = 0; b->laneHitTo = 0;
    int isSync = (b->nnext == 0);
    for (uint32_t oi = 0; oi < b->count; oi++) {
      const Op *o = &c->op[b->first + oi];
      for (int w = 0; w < 3; w++) bdef[bi].w[w] |= o->def.w[w];
      int enc = o->i.row->enc;
      const char *nm = o->i.row->name;
      if (dead && enc == E_DS && !ldsRead) stores[bi] = !dead[bi];
      else if (enc == E_DS || enc == E_EXP || o->i.form == FORM_DPP8 || o->i.form == FORM_DPP16 ||
          !strcmp(nm, "s_barrier") || !strcmp(nm, "s_sendmsg") ||
          !strncmp(nm, "s_wqm_", 6) || !strncmp(nm, "s_quadmask_", 11) || !strncmp(nm, "v_permlane", 10)) {
        isSync = 1;
      } else if (enc == E_MIMG) {
        if (!strcmp(nm, "image_get_lod") ||
            (!strncmp(nm, "image_sample", 12) && !strstr(nm, "_l") && !strstr(nm, "_d"))) {
          isSync = 1;
        }
      }
    }
    c->trackSync = 1; c->curHasSync = 0;
    c->ldsPending = (b->nprev && c->tg64) ? b->inLds : 0;
    memcpy(c->kind, b->kind, sizeof c->kind);
    memcpy(c->full, b->full, sizeof c->full);
    memcpy(c->written, b->written, sizeof c->written);
    c->mode = b->mode;
    lowerBlock(c, bi);
    if (c->curHasSync) isSync = 1;
    for (int s = 0; s < b->nnext && !isSync; s++) {
      const Block *nx = &c->block[b->next[s]];
      for (unsigned r = 0; r < R_SCC; r++) {
        if (regHas(&nx->in, r) && c->kind[r] == KIND_M && nx->kind[r] != KIND_M) { isSync = 1; break; }
      }
    }
    if (b->count) {
      const Op *last = &c->op[b->first + b->count - 1];
      if (isBranch(&last->i) && last->i.row->enc == E_SOPP) {
        unsigned op = last->i.row->op;
        if ((op == 6 || op == 7) && c->kind[R_VCC] == KIND_M) {
          int uniVcc = c->tg64 ? (b->localVccBranch == 1) : (c->hasUniform && b->exitUniVcc);
          if (!uniVcc && ask && c->rtOwn) ask[b->first + b->count - 1u] |= ASK_VCC;   // judged by its mask, as every other question
          else if (!uniVcc) isSync = 1;
        } else if ((op == 8 || op == 9) && b->nnext == 2 && b->next[0] != b->next[1] && c->kind[R_EXEC] == KIND_M) {
          b->laneExecBranch = 1;
        }
      }
    }
    if (dead && dead[bi]) { isSync = 0; b->laneExecBranch = 0; }
    sync[bi] = (uint8_t)isSync;
    c->trackSync = 0; c->curHasSync = 0;
  }
  c->askOps = NULL;
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      Block *b = &c->block[bi];
      if (!b->laneExecBranch) continue;
      const Op *last = &c->op[b->first + b->count - 1];
      int is_ez = (last->i.row->op == 8);
      int zero_tgt = is_ez ? b->next[0] : b->next[1];
      int nz_tgt = is_ez ? b->next[1] : b->next[0];
      memset(inR, 0, (size_t)c->nblock);
      int qh = 0, qt = 0;
      inR[nz_tgt] = 1; q[qt++] = nz_tgt;
      int ok = 1;
      Regs defR = {{0}};
      while (qh < qt && ok) {
        int w = q[qh++];
        const Block *bw = &c->block[w];
        // dead: a walk stands there. Its rays are each lane's own, so one that is off may stay away; what the walk writes in place of its blocks counts as written here (sets).
        if (bw->nnext == 0 || sync[w] || (dead && dead[w] && (!c->rtOwn || !sets || dead[w] == 2u)) || !dominates(c, nz_tgt, w)) { ok = 0; break; }
        for (int j = 0; j < 3; j++) defR.w[j] |= bdef[w].w[j] | (sets ? sets[w].w[j] : 0ull);
        for (int s = 0; s < bw->nnext; s++) {
          int nx = bw->next[s];
          if (nx == zero_tgt) continue;
          if (!inR[nx]) { inR[nx] = 1; q[qt++] = nx; }
        }
      }
      if (ok) {
        const Block *zt = &c->block[zero_tgt];
        for (unsigned r = 0; r < R_COUNT; r++) {
          if (r == R_EXEC || (c->wave64 && r == R_EXEC + 1)) continue;
          if (regHas(&defR, r) && regHas(&zt->in, r)) { ok = 0; break; }
        }
        if (c->rtOwn && dead && regHas(&defR, R_EXEC) && zt->kind[R_EXEC] != KIND_M && regHas(&zt->in, R_EXEC)) ok = 0;   // EXEC as a number read behind: only the lanes that went in would have the new one
        if (ok && (dead || regHas(&defR, R_EXEC) || (c->wave64 && regHas(&defR, R_EXEC + 1)))) {
          const Regs also = ask && c->rtOwn ? likeExec(c, b) : (Regs){{0}};
          if (!zeroExecPreserving(c, inR, nz_tgt, zero_tgt, ask, dead, NULL, c->rtOwn ? sets : NULL, &also)) ok = 0;
        }
      }
      if (!ok) {
        b->laneExecBranch = 0;
        if (!dead && !(!c->tg64 && c->hasUniform && b->exitUniExec)) sync[bi] = 1;   // in a native ray text the question stays, about EXEC, which is zero in a lane that has left
        chg = 1;
      }
    }
  }
  // A loop that lanes leave one by one. At its end the program takes the lanes that are done out of a mask and goes round while any lane is left (s_andn2 or s_and, s_cbranch_scc). A lane that is done
  // then only waits: where nothing it still does in the loop can be seen, neither by itself behind the loop nor by the others, it may leave at once.
  if (dead && sets) for (int k = 0; k < c->norder; k++) {
    const int T = c->order[k];
    Block *b = &c->block[T];
    if (b->nnext != 2 || b->count < 2 || dead[T] || b->next[0] == b->next[1]) continue;
    const uint32_t br = b->first + b->count - 1u;
    const Inst *j = &c->op[br].i, *q0 = &c->op[br - 1u].i;
    if (j->row->enc != E_SOPP || (j->row->op != 4 && j->row->op != 5) || q0->row->enc != E_SOP2 || (strcmp(q0->row->name, "s_andn2_b32") && strcmp(q0->row->name, "s_and_b32")) || !ask[br - 1u]) continue;
    const unsigned left = instField(q0, 16, 7);
    const int stay = b->next[j->row->op == 5 ? 0 : 1], out = b->next[j->row->op == 5 ? 1 : 0];
    if (left >= R_VCC || regHas(&c->block[stay].in, R_SCC) || regHas(&c->block[out].in, R_SCC) || regHas(&c->block[out].in, R_EXEC)) continue;
    Regs start = {{0}};
    regPut(&start, left);
    if (laneWaits(c, stay, out, T, &start, bdef, sync, ask, dead, sets, inR, q)) b->laneLoopAt = br - 1u;
  }
  // Behind a walk's step: "did any lane hit?" The lanes without a hit pass the hit's test by, when waiting through it can't be seen either.
  if (dead && sets) for (int k = 0; k < c->norder; k++) {
    const int H = c->order[k], P = ask2 ? ask2[H] - 1 : -1;
    if (P < 0) continue;
    Block *b = &c->block[P];
    const int out = rtLeaveTarget(c, P);
    if (b->nnext != 2 || out < 0 || b->next[0] == b->next[1] || (out != b->next[0] && out != b->next[1]) || regHas(&c->block[out].in, R_EXEC)) continue;
    const int in = b->next[out == b->next[0]];
    Regs start = sets[H];
    start.w[ask2Saved[H] >> 6] &= ~(1ull << (ask2Saved[H] & 63u));   // the lanes that asked, not those with a hit
    if (laneWaits(c, in, out, -1, &start, bdef, sync, ask, dead, sets, inR, q)) b->laneHitTo = out + 1;
  }
  if (dead) for (int k = 0; k < c->norder; k++) {   // does a proven part hold such a store?
    const Block *b = &c->block[c->order[k]];
    if (!b->laneExecBranch) continue;
    const int nz = c->op[b->first + b->count - 1].i.row->op == 8 ? b->next[1] : b->next[0];
    for (int w = 0; w < c->nblock; w++) if (stores[w] && dominates(c, nz, w)) c->ldsMustGo = 1;
  }
  free(stores); free(ask); free(dead); free(sets); free(ask2); free(ask2Saved);
  free(bdef); free(sync); free(inR); free(q);
}
static inline void vmPut(uint64_t m[4], unsigned v) { if (v < 256u) m[v >> 6] |= 1ull << (v & 63u); }
static inline void vmSrc9(uint64_t m[4], unsigned code) { if (code >= 256u && code < 512u) vmPut(m, code - 256u); }
static inline void vmSrc9_64(uint64_t m[4], unsigned code) { if (code >= 256u && code < 512u) { vmPut(m, code - 256u); vmPut(m, code - 255u); } }
static int vmHas16Dst(const char *n) {
  if (!strncmp(n, "v_cvt_", 6)) {
    const char *t = n + 6;
    return !strncmp(t, "f16_", 4) || !strncmp(t, "u16_", 4) || !strncmp(t, "i16_", 4);
  }
  if (!strncmp(n, "v_fma_mixlo_f16", 15) || !strncmp(n, "v_fma_mixhi_f16", 15)) return 1;
  size_t len = strlen(n);
  return len >= 4 && (!strcmp(n + len - 4, "_f16") || !strcmp(n + len - 4, "_u16") ||
                      !strcmp(n + len - 4, "_i16") || !strcmp(n + len - 4, "_b16"));
}
static void opVgprInactInfo(const Op *op, uint64_t use[4], uint64_t def[4],
                            int *isPure, int *readsInact, int *allInact) {
  memset(use, 0, 32); memset(def, 0, 32);
  *isPure = 0; *readsInact = 0; *allInact = 0;
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *n = i->row->name;
  if (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK || e == E_SOPP || e == E_SMEM) return;
  int hasSdef = (op->def.w[0] | op->def.w[1] | op->def.w[2]) != 0ull;
  if (i->form != FORM_PLAIN) {
    if (e != E_VOP1 && e != E_VOP2 && e != E_VOPC) { *allInact = 1; return; }
    unsigned s0v = i->word[1] & 255u;
    if (i->form == FORM_DPP8 || i->form == FORM_DPP16) {
      vmPut(use, s0v);
      *readsInact = 1;
    } else if (i->form == FORM_SDWA) {
      if (!(i->word[1] >> 23 & 1u)) vmPut(use, s0v);
    } else {
      *allInact = 1; return;
    }
    if (e == E_VOP2 || e == E_VOPC) {
      unsigned s1v = instField(i, 9, 8);
      if (i->form != FORM_SDWA || !(i->word[1] >> 31 & 1u)) vmPut(use, s1v);
    }
    if (e != E_VOPC) {
      unsigned d = instField(i, 17, 8);
      unsigned dstSel = (i->form == FORM_SDWA) ? (i->word[1] >> 8 & 7u) : 0u;
      if (i->form != FORM_SDWA || dstSel != 6u || strstr(n, "mac") || strstr(n, "dot") || vmHas16Dst(n))
        vmPut(use, d);
      vmPut(def, d);
      if (i->form == FORM_SDWA && !hasSdef && (e == E_VOP1 || e == E_VOP2) &&
          strcmp(n, "v_readfirstlane_b32") != 0 && strcmp(n, "v_swap_b32") != 0 && strncmp(n, "v_movrel", 8) != 0)
        *isPure = 1;
    }
    return;
  }
  if (e == E_VOP1) {
    if (!strcmp(n, "v_nop") || !strcmp(n, "v_clrexcp")) return;
    if (!strncmp(n, "v_movrel", 8)) { *allInact = 1; return; }
    unsigned s0 = instField(i, 0, 9), d = instField(i, 17, 8);
    if (!strcmp(n, "v_swap_b32")) {
      vmSrc9(use, s0); vmPut(use, d);
      vmSrc9(def, s0); vmPut(def, d);
      return;
    }
    int is64Src = (strstr(n, "_f64") != NULL && strncmp(n, "v_cvt_f64_", 10) != 0) ||
                  (strstr(n, "_b64") != NULL) || (strstr(n, "_u64") != NULL) || (strstr(n, "_i64") != NULL);
    int is64Dst = (!strncmp(n, "v_cvt_f64_", 10)) ||
                  (strstr(n, "_f64") != NULL && strncmp(n, "v_cvt_", 6) != 0 && strcmp(n, "v_frexp_exp_i32_f64") != 0) ||
                  (strstr(n, "_b64") != NULL) || (strstr(n, "_u64") != NULL) || (strstr(n, "_i64") != NULL);
    if (is64Src) vmSrc9_64(use, s0); else vmSrc9(use, s0);
    if (!strcmp(n, "v_readfirstlane_b32")) { *readsInact = 1; return; }
    vmPut(def, d);
    if (is64Dst) vmPut(def, d + 1u);
    if (vmHas16Dst(n)) vmPut(use, d);
    if (!hasSdef) *isPure = 1;
    return;
  }
  if (e == E_VOP2) {
    unsigned s0 = instField(i, 0, 9), s1 = instField(i, 9, 8), d = instField(i, 17, 8);
    vmSrc9(use, s0); vmPut(use, s1);
    if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot")) vmPut(use, d);
    if (vmHas16Dst(n)) vmPut(use, d);
    vmPut(def, d);
    if (!hasSdef) *isPure = 1;
    return;
  }
  if (e == E_VOPC) {
    unsigned s0 = instField(i, 0, 9), s1 = instField(i, 9, 8);
    int is64 = (strstr(n, "_f64") || strstr(n, "_u64") || strstr(n, "_i64") || strstr(n, "_b64"));
    if (is64) { vmSrc9_64(use, s0); vmPut(use, s1); vmPut(use, s1 + 1u); }
    else { vmSrc9(use, s0); vmPut(use, s1); }
    return;
  }
  if (e == E_VOP3) {
    if (!strncmp(n, "v_movrel", 8) || strstr(n, "qsad")) { *allInact = 1; return; }
    unsigned s0 = instField(i, 32, 9), s1 = instField(i, 41, 9), s2 = instField(i, 50, 9), d = instField(i, 0, 8);
    if (!strncmp(n, "v_interp_", 9)) {
      // p1ll/p1lv emit no MSL (pixel.c); p2_f16 stays guarded (*isPure = 0) like E_VINTRP:
      // unguarding p2_f16 lets LLVM fold trunc(zext(extractelement <4 x i16> stage_in)) to a
      // bare i16 live across spilling code, which M5 Pro AGX3 miscompiles (s47484 152006_pixel).
      if (!strcmp(n, "v_interp_p2_f16")) { vmPut(use, d); vmPut(def, d); }
      return;
    }
    int isShift64 = !strcmp(n, "v_lshlrev_b64") || !strcmp(n, "v_lshrrev_b64") || !strcmp(n, "v_ashrrev_i64");
    int isMad64_32 = !strcmp(n, "v_mad_u64_u32") || !strcmp(n, "v_mad_i64_i32");
    int is64Name = (strstr(n, "_f64") || strstr(n, "_u64") || strstr(n, "_i64") || strstr(n, "_b64"));
    if (isShift64) { vmSrc9(use, s0); vmSrc9_64(use, s1); }
    else if (isMad64_32) { vmSrc9(use, s0); vmSrc9(use, s1); vmSrc9_64(use, s2); }
    else if (!strcmp(n, "v_ldexp_f64") || !strcmp(n, "v_trig_preop_f64")) { vmSrc9_64(use, s0); vmSrc9(use, s1); }
    else if (!strncmp(n, "v_cvt_f64_", 10)) { vmSrc9(use, s0); }
    else if (!strncmp(n, "v_cvt_", 6) && strstr(n, "_f64")) { vmSrc9_64(use, s0); }
    else if (is64Name) { vmSrc9_64(use, s0); vmSrc9_64(use, s1); vmSrc9_64(use, s2); }
    else { vmSrc9(use, s0); vmSrc9(use, s1); vmSrc9(use, s2); }
    if (!strcmp(n, "v_writelane_b32")) {
      vmPut(use, d); vmPut(def, d); *readsInact = 1; return;
    }
    if (!strcmp(n, "v_readlane_b32") || !strcmp(n, "v_readfirstlane_b32")) {
      *readsInact = 1; return;
    }
    if (!strncmp(n, "v_permlane", 10)) {
      vmPut(use, d); vmPut(def, d); *readsInact = 1; return;
    }
    if (!strstr(n, "cmp")) {
      int is64Dst = isShift64 || isMad64_32 || !strncmp(n, "v_cvt_f64_", 10) ||
                    (is64Name && strncmp(n, "v_cvt_", 6) != 0 && strcmp(n, "v_frexp_exp_i32_f64") != 0);
      if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot") || strstr(n, "sad")) vmPut(use, d);
      if (vmHas16Dst(n)) vmPut(use, d);
      vmPut(def, d);
      if (is64Dst) vmPut(def, d + 1u);
      if (!hasSdef && strncmp(n, "v_div_scale", 11) != 0) *isPure = 1;
    }
    return;
  }
  if (e == E_VOP3P) {
    unsigned s0 = instField(i, 32, 9), s1 = instField(i, 41, 9), s2 = instField(i, 50, 9), d = instField(i, 0, 8);
    vmSrc9(use, s0); vmSrc9(use, s1); vmSrc9(use, s2);
    if (strstr(n, "fmac") || strstr(n, "mac") || strstr(n, "dot") || strstr(n, "fma") || vmHas16Dst(n)) vmPut(use, d);
    vmPut(def, d);
    if (!hasSdef) *isPure = 1;
    return;
  }
  if (e == E_VINTRP) {
    unsigned vd = instField(i, 18, 8);
    // v_interp_p1_f32 emits no MSL (pixel.c); p2_f32 and mov_f32 write full vd and stay guarded.
    if (strcmp(n, "v_interp_p1_f32") != 0) vmPut(def, vd);
    return;
  }
  if (e == E_EXP) {
    vmPut(use, instField(i, 32, 8)); vmPut(use, instField(i, 40, 8));
    vmPut(use, instField(i, 48, 8)); vmPut(use, instField(i, 56, 8));
    return;
  }
  if (e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH) {
    unsigned va = instField(i, 32, 8), vs = instField(i, 40, 8);
    int hasSaddr = (e == E_FLAT_GLBL && instField(i, 48, 7) != R_NULL && instField(i, 48, 7) < R_SCC);
    vmPut(use, va);
    if (!hasSaddr && e != E_FLAT_SCRATCH) vmPut(use, va + 1u);
    if (strstr(n, "store") || strstr(n, "atomic")) {
      unsigned nst = strstr(n, "x4") ? 4u : strstr(n, "x3") ? 3u : (strstr(n, "x2") || strstr(n, "b64") || strstr(n, "s64") || strstr(n, "u64") || strstr(n, "f64") || strstr(n, "cmpswap")) ? 2u : 1u;
      for (unsigned k = 0; k < nst; k++) vmPut(use, vs + k);
    }
    opVgprDefMask(op, def);
    if (strstr(n, "d16")) for (int w = 0; w < 4; w++) use[w] |= def[w];
    return;
  }
  if (e == E_MUBUF || e == E_MTBUF) {
    unsigned va = instField(i, 32, 8), vd = instField(i, 40, 8);
    unsigned offen = instField(i, 12, 1), idxen = instField(i, 13, 1);
    if (offen || idxen) {
      vmPut(use, va);
      if (offen && idxen) vmPut(use, va + 1u);
    }
    if (strstr(n, "store") || strstr(n, "atomic")) {
      unsigned nst = strstr(n, "x4") || strstr(n, "xyzw") ? 4u
                   : strstr(n, "x3") || strstr(n, "xyz") ? 3u
                   : (strstr(n, "x2") || strstr(n, "xy") || strstr(n, "cmpswap") || strstr(n, "b64") || strstr(n, "s64") || strstr(n, "u64") || strstr(n, "f64")) ? 2u : 1u;
      for (unsigned k = 0; k < nst; k++) vmPut(use, vd + k);
    }
    if (e != E_MUBUF || !instField(i, 16, 1)) opVgprDefMask(op, def);
    if (strstr(n, "d16")) for (int w = 0; w < 4; w++) use[w] |= def[w];
    return;
  }
  if (e == E_MIMG) {
    unsigned dim = instField(i, 3, 3), dmask = instField(i, 8, 4), a16 = instField(i, 62, 1);
    unsigned vaddr = instField(i, 32, 8), vd = instField(i, 40, 8), nsa = instField(i, 1, 2);
    unsigned nc = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
    unsigned ndw = 12u;
    int isImplicit = 0;
    if (!strncmp(n, "image_bvh64", 11)) {
      ndw = 11u;
    } else if (!strncmp(n, "image_bvh", 9)) {
      ndw = 8u;
    } else if (!strcmp(n, "image_get_resinfo")) {
      ndw = 1u;
    } else if (!strcmp(n, "image_load") || !strcmp(n, "image_load_mip") ||
               !strcmp(n, "image_store") || !strcmp(n, "image_store_mip") ||
               !strncmp(n, "image_atomic_", 13)) {
      unsigned nco = nc + (strstr(n, "_mip") ? 1u : 0u);
      ndw = a16 ? ((nco + 1u) / 2u) : nco;
    } else if (!strcmp(n, "image_get_lod")) {
      ndw = a16 ? ((nc + 1u) / 2u) : nc;
      isImplicit = 1;
    } else if (!strncmp(n, "image_sample", 12) || !strncmp(n, "image_gather4", 13)) {
      int gather = !strncmp(n, "image_gather4", 13);
      const char *s = n + (gather ? 13 : 12);
      int o = 0, b = 0, cmp = 0, d = 0, l = 0, lz = 0, cl = 0;
      for (const char *p = s; *p;) {
        if (!strncmp(p, "_lz", 3)) lz = 1, p += 3;
        else if (!strncmp(p, "_cl", 3)) cl = 1, p += 3;
        else if (!strncmp(p, "_c", 2)) cmp = 1, p += 2;
        else if (!strncmp(p, "_b", 2)) b = 1, p += 2;
        else if (!strncmp(p, "_d", 2)) d = 1, p += 2;
        else if (!strncmp(p, "_l", 2)) l = 1, p += 2;
        else if (!strncmp(p, "_o", 2)) o = 1, p += 2;
        else break;
      }
      unsigned at = (unsigned)o + (unsigned)b + (unsigned)cmp;
      if (d) at += (dim == 0u || dim == 4u) ? 2u : (dim == 2u ? 6u : 4u);
      unsigned nco = nc + ((l || cl) ? 1u : 0u);
      ndw = at + (a16 ? ((nco + 1u) / 2u) : nco);
      isImplicit = (!l && !lz && !d && !gather);
    }
    for (unsigned k = 0; k < ndw; k++) {
      unsigned vr = (!nsa || k == 0u) ? (vaddr + k) : ((i->word[2u + (k - 1u) / 4u] >> (8u * ((k - 1u) % 4u))) & 255u);
      if (nsa && k > 0u && k > (unsigned)i->words * 4u) break;
      vmPut(use, vr);
    }
    if (!strncmp(n, "image_store", 11)) {
      unsigned nst = (unsigned)__builtin_popcount(dmask);
      for (unsigned k = 0; k < nst; k++) vmPut(use, vd + k);
      return;
    } else if (!strncmp(n, "image_atomic_", 13)) {
      unsigned nst = strstr(n, "cmpswap") ? 2u : 1u;
      for (unsigned k = 0; k < nst; k++) vmPut(use, vd + k);
    }
    if (isImplicit) *readsInact = 1;
    opVgprDefMask(op, def);
    if (instField(i, 63, 1)) for (int w = 0; w < 4; w++) use[w] |= def[w];
    return;
  }
  if (e == E_DS) {
    unsigned va = instField(i, 32, 8), d0 = instField(i, 40, 8), d1 = instField(i, 48, 8);
    vmPut(use, va);
    for (unsigned k = 0; k < 4u; k++) { vmPut(use, d0 + k); vmPut(use, d1 + k); }
    if (strstr(n, "swizzle") || strstr(n, "permute")) *readsInact = 1;
    if (!strncmp(n, "ds_read", 7) || strstr(n, "_rtn_") || !strcmp(n, "ds_swizzle_b32") ||
        !strcmp(n, "ds_bpermute_b32") || !strcmp(n, "ds_permute_b32") ||
        !strcmp(n, "ds_append") || !strcmp(n, "ds_consume") || !strcmp(n, "ds_ordered_count"))
      opVgprDefMask(op, def);
    if (!strncmp(n, "ds_read", 7) && strstr(n, "_d16")) for (int w = 0; w < 4; w++) use[w] |= def[w];   // keeps dst's other half
    return;
  }
  *allInact = 1;
}
// Sound ExecId-tree analysis for unguarding pure lane-local ALU ops:
// Every dynamic EXEC mask is a node in a rooted subset tree (EXEC_TOP = all lanes, EXEC_ENTRY = entry EXEC).
// Forward fixpoint maps each op to its exact dynamic ExecId (tracking SGPR save/restore/xor/andn2/or pairs);
// backward fixpoint computes need[v] = upper-bound ExecId of lanes that may later observe v, promoting any
// need inside a node's scope to its parent when crossing the node's creator or block-merge entry backward.
// A pure lane-local ALU op is unguarded iff for every dst VGPR v, need_after[v] is NONE or <= curExec.
enum { EXEC_TOP = 0u, EXEC_ENTRY = 1u, EXEC_NONE = 0xFFFFu };
static inline int execIsAnc(const uint16_t *par, uint32_t nNodes, uint16_t a, uint16_t b) {
  if (a == b) return 1;
  if (a == EXEC_TOP) return 1;
  if (b == EXEC_TOP || a == EXEC_NONE || b == EXEC_NONE) return 0;
  uint16_t x = b;
  for (uint32_t step = 0; step < nNodes && x != EXEC_TOP && x != EXEC_NONE; step++) {
    x = par[x];
    if (x == a) return 1;
  }
  return 0;
}
static inline uint32_t execDepth(const uint16_t *par, uint32_t nNodes, uint16_t x) {
  uint32_t d = 0;
  while (x != EXEC_TOP && x != EXEC_NONE && d < nNodes) { x = par[x]; d++; }
  return d;
}
static uint16_t execLca(const uint16_t *par, uint32_t nNodes, uint16_t a, uint16_t b) {
  if (a == EXEC_NONE) return b;
  if (b == EXEC_NONE) return a;
  if (a == b) return a;
  if (a == EXEC_TOP || b == EXEC_TOP) return EXEC_TOP;
  uint32_t da = execDepth(par, nNodes, a), db = execDepth(par, nNodes, b);
  while (da > db && a != EXEC_TOP) { a = par[a]; da--; }
  while (db > da && b != EXEC_TOP) { b = par[b]; db--; }
  for (uint32_t step = 0; step < nNodes && a != b; step++) {
    a = (a == EXEC_TOP || a == EXEC_NONE) ? EXEC_TOP : par[a];
    b = (b == EXEC_TOP || b == EXEC_NONE) ? EXEC_TOP : par[b];
  }
  return a == b ? a : EXEC_TOP;
}
static int execJoinParent(uint16_t *par, uint32_t nNodes, uint16_t node, uint16_t p) {
  if (p == EXEC_NONE || node == EXEC_TOP || node == EXEC_ENTRY) return 0;
  if (p == node || execIsAnc(par, nNodes, node, p)) p = EXEC_TOP;
  if (par[node] == EXEC_NONE) { par[node] = p; return 1; }
  uint16_t l = execLca(par, nNodes, par[node], p);
  if (l == node || execIsAnc(par, nNodes, node, l)) l = EXEC_TOP;
  if (l != par[node]) { par[node] = l; return 1; }
  return 0;
}
static void execKillReg(const C *c, uint16_t regExec[R_COUNT], uint8_t regPair[R_COUNT], unsigned r) {
  if (r >= R_SCC || r == R_NULL) return;
  regExec[r] = EXEC_NONE;
  regPair[r] = 0;
  if (c->wave64 && r > 0u && regPair[r - 1u]) {
    regExec[r - 1u] = EXEC_NONE;
    regPair[r - 1u] = 0;
  }
}
static void execSetReg(const C *c, uint16_t regExec[R_COUNT], uint8_t regPair[R_COUNT], unsigned r, uint16_t id) {
  if (r >= R_SCC || r == R_NULL) return;
  execKillReg(c, regExec, regPair, r);
  if (c->wave64 && r + 1u < R_SCC) execKillReg(c, regExec, regPair, r + 1u);
  regExec[r] = id;
  regPair[r] = (c->wave64 && id != EXEC_NONE && r + 1u < R_SCC) ? 1u : 0u;
}
static uint16_t execGetReg(const C *c, const uint16_t regExec[R_COUNT], const uint8_t regPair[R_COUNT], uint16_t curExec, unsigned a) {
  if (a == R_EXEC) return curExec;
  if (a < R_SCC && a != R_NULL) {
    if (c->wave64 && !regPair[a]) return EXEC_NONE;
    return regExec[a];
  }
  return EXEC_NONE;
}
static void computePureUnguard(C *c) {
  if (c->whole || c->dual || c->readthrough || (c->usesCode && !c->rtBranch) || c->nop == 0u || c->nblock <= 0) return;
  int nb = c->nblock;
  uint16_t *blkNode = malloc((size_t)nb * sizeof *blkNode);
  uint16_t *opNode = malloc((size_t)c->nop * sizeof *opNode);
  if (!blkNode || !opNode) { free(blkNode); free(opNode); return; }
  uint32_t nNodes = 2u; // 0 = EXEC_TOP, 1 = EXEC_ENTRY
  for (int bi = 0; bi < nb; bi++) {
    int multi = (bi == 0) ? (c->block[bi].nprev > 0) : (c->block[bi].nprev > 1);
    blkNode[bi] = multi ? (uint16_t)(nNodes++) : EXEC_NONE;
  }
  for (uint32_t idx = 0; idx < c->nop; idx++) {
    const Op *op = &c->op[idx];
    int defExec = regHas(&op->def, R_EXEC) || (c->wave64 && regHas(&op->def, R_EXEC + 1));
    opNode[idx] = defExec ? (uint16_t)(nNodes++) : EXEC_NONE;
  }
  if (nNodes >= 65530u) { free(blkNode); free(opNode); return; }

  uint16_t *par = malloc(nNodes * sizeof *par);
  uint16_t *inExec = malloc((size_t)nb * sizeof *inExec);
  uint16_t *exitExec = malloc((size_t)nb * sizeof *exitExec);
  uint8_t *blkVis = calloc((size_t)nb, 1);
  uint8_t *blkUsed = calloc((size_t)nb, 1);
  uint16_t (*inReg)[R_COUNT] = malloc((size_t)nb * sizeof *inReg);
  uint16_t (*outReg)[R_COUNT] = malloc((size_t)nb * sizeof *outReg);
  uint8_t (*inPair)[R_COUNT] = calloc((size_t)nb, sizeof *inPair);
  uint8_t (*outPair)[R_COUNT] = calloc((size_t)nb, sizeof *outPair);
  uint16_t *opExecBefore = malloc((size_t)c->nop * sizeof *opExecBefore);
  uint16_t *opExecAfter = malloc((size_t)c->nop * sizeof *opExecAfter);
  uint8_t *opCreates = calloc((size_t)c->nop, 1);
  uint8_t *opPure = calloc((size_t)c->nop, 1);
  uint16_t (*inNeed)[256] = malloc((size_t)nb * sizeof *inNeed);
  if (!par || !inExec || !exitExec || !blkVis || !blkUsed || !inReg || !outReg || !inPair || !outPair ||
      !opExecBefore || !opExecAfter || !opCreates || !opPure || !inNeed) {
    free(blkNode); free(opNode); free(par); free(inExec); free(exitExec); free(blkVis); free(blkUsed);
    free(inReg); free(outReg); free(inPair); free(outPair); free(opExecBefore); free(opExecAfter);
    free(opCreates); free(opPure); free(inNeed);
    return;
  }
  for (uint32_t i = 0; i < nNodes; i++) par[i] = EXEC_NONE;
  par[EXEC_TOP] = EXEC_TOP;
  par[EXEC_ENTRY] = EXEC_TOP;
  for (int bi = 0; bi < nb; bi++) {
    inExec[bi] = exitExec[bi] = EXEC_NONE;
    for (unsigned r = 0; r < R_COUNT; r++) { inReg[bi][r] = EXEC_NONE; outReg[bi][r] = EXEC_NONE; }
    for (unsigned v = 0; v < 256u; v++) inNeed[bi][v] = EXEC_NONE;
  }

  // 1. Forward fixpoint: exact dynamic ExecId tree & SGPR exec-save tracking.
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = 0; k < c->norder; k++) {
      int bi = c->order[k];
      const Block *b = &c->block[bi];
      uint16_t curExec = EXEC_NONE;
      uint16_t regExec[R_COUNT];
      uint8_t regPair[R_COUNT];
      for (unsigned r = 0; r < R_COUNT; r++) { regExec[r] = EXEC_NONE; regPair[r] = 0; }
      int anyPred = 0, sameExec = 1;
      if (bi == 0) {
        curExec = EXEC_ENTRY;
        anyPred = 1;
      }
      for (int p = 0; p < b->nprev; p++) {
        int pi = b->prev[p];
        if (!blkVis[pi]) continue;
        if (!anyPred) {
          curExec = exitExec[pi];
          memcpy(regExec, outReg[pi], sizeof regExec);
          memcpy(regPair, outPair[pi], sizeof regPair);
          anyPred = 1;
        } else {
          if (exitExec[pi] != curExec) sameExec = 0;
          for (unsigned r = 0; r < R_SCC; r++) {
            if (regExec[r] != outReg[pi][r] || regPair[r] != outPair[pi][r]) {
              regExec[r] = EXEC_NONE; regPair[r] = 0;
            }
          }
        }
      }
      if (!anyPred) continue;
      if (blkUsed[bi] || !sameExec) {
        if (blkNode[bi] == EXEC_NONE) {
          curExec = EXEC_TOP;
        } else {
          if (!blkUsed[bi]) { blkUsed[bi] = 1; chg = 1; }
          uint16_t bn = blkNode[bi];
          if (bi == 0) chg |= execJoinParent(par, nNodes, bn, EXEC_ENTRY);
          for (int p = 0; p < b->nprev; p++) {
            int pi = b->prev[p];
            if (blkVis[pi]) chg |= execJoinParent(par, nNodes, bn, exitExec[pi]);
          }
          curExec = bn;
        }
      }
      uint16_t savedInExec = curExec;
      uint16_t savedInReg[R_COUNT]; uint8_t savedInPair[R_COUNT];
      memcpy(savedInReg, regExec, sizeof savedInReg);
      memcpy(savedInPair, regPair, sizeof savedInPair);

      for (uint32_t oi = 0; oi < b->count; oi++) {
        uint32_t idx = b->first + oi;
        const Op *op = &c->op[idx];
        opExecBefore[idx] = curExec;
        opCreates[idx] = 0;
        const Inst *i = &op->i;
        int e = i->row->enc;
        const char *n = i->row->name;
        int defExec = (opNode[idx] != EXEC_NONE);
        int handled = 0;
        if (e == E_SOP1 || e == E_SOP2) {
          size_t nlen = strlen(n);
          int is64 = (nlen >= 4 && !strcmp(n + nlen - 4, "_b64"));
          int is32 = (nlen >= 4 && !strcmp(n + nlen - 4, "_b32"));
          if ((is64 && c->wave64) || (is32 && !c->wave64)) {
            unsigned d = instField(i, 16, 7), a = instField(i, 0, 8);
            if (!strcmp(n, "s_mov_b32") || !strcmp(n, "s_mov_b64")) {
              uint16_t sid = execGetReg(c, regExec, regPair, curExec, a);
              if (d == R_EXEC) {
                if (sid != EXEC_NONE) { curExec = sid; }
                else { uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, EXEC_TOP); curExec = nn; opCreates[idx] = 1; }
              } else {
                execSetReg(c, regExec, regPair, d, sid);
              }
              handled = 1;
            } else if (e == E_SOP1 && strstr(n, "_saveexec_")) {
              uint16_t oldE = curExec;
              uint16_t sid = execGetReg(c, regExec, regPair, curExec, a);
              execSetReg(c, regExec, regPair, d, oldE);
              if (!strncmp(n, "s_and_saveexec_", 15) || !strncmp(n, "s_andn1_saveexec_", 17)) {
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, oldE); curExec = nn; opCreates[idx] = 1;
              } else if (!strncmp(n, "s_andn2_saveexec_", 17)) {
                uint16_t pnode = (sid != EXEC_NONE) ? sid : EXEC_TOP;
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, pnode); curExec = nn; opCreates[idx] = 1;
              } else if (c->rtBranch && a == 193u && !strncmp(n, "s_or_saveexec_", 14)) {
                curExec = EXEC_TOP;   // all lanes on, as around a sum over the wave (wave_sum.c)
              } else if (!strncmp(n, "s_or_saveexec_", 14) && sid != EXEC_NONE && execIsAnc(par, nNodes, sid, oldE)) {
                curExec = sid;
              } else if (!strncmp(n, "s_or_saveexec_", 14) && sid != EXEC_NONE && execIsAnc(par, nNodes, oldE, sid)) {
                curExec = oldE;
              } else if (!strncmp(n, "s_xor_saveexec_", 15) && sid != EXEC_NONE && execIsAnc(par, nNodes, sid, oldE)) {
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, sid); curExec = nn; opCreates[idx] = 1;
              } else {
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, EXEC_TOP); curExec = nn; opCreates[idx] = 1;
              }
              handled = 1;
            } else if (e == E_SOP2 && d == R_EXEC) {
              unsigned b2 = instField(i, 8, 8);
              uint16_t id0 = execGetReg(c, regExec, regPair, curExec, a);
              uint16_t id1 = execGetReg(c, regExec, regPair, curExec, b2);
              if (!strncmp(n, "s_and_", 6)) {
                uint16_t pnode = (a == R_EXEC || b2 == R_EXEC) ? curExec : (id0 != EXEC_NONE ? id0 : (id1 != EXEC_NONE ? id1 : EXEC_TOP));
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, pnode); curExec = nn; opCreates[idx] = 1;
              } else if (!strncmp(n, "s_andn2_", 8)) {
                uint16_t pnode = (id0 != EXEC_NONE) ? id0 : EXEC_TOP;
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, pnode); curExec = nn; opCreates[idx] = 1;
              } else if (!strncmp(n, "s_or_", 5)) {
                if (id0 != EXEC_NONE && id1 != EXEC_NONE) {
                  if (execIsAnc(par, nNodes, id0, id1)) { curExec = id0; }
                  else if (execIsAnc(par, nNodes, id1, id0)) { curExec = id1; }
                  else { uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, execLca(par, nNodes, id0, id1)); curExec = nn; opCreates[idx] = 1; }
                } else {
                  uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, EXEC_TOP); curExec = nn; opCreates[idx] = 1;
                }
              } else if (!strncmp(n, "s_xor_", 6)) {
                uint16_t pnode = (id0 != EXEC_NONE && id1 != EXEC_NONE) ? execLca(par, nNodes, id0, id1) : EXEC_TOP;
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, pnode); curExec = nn; opCreates[idx] = 1;
              } else {
                uint16_t nn = opNode[idx]; chg |= execJoinParent(par, nNodes, nn, EXEC_TOP); curExec = nn; opCreates[idx] = 1;
              }
              handled = 1;
            }
          }
        }
        if (!handled) {
          for (unsigned r = 0; r < R_SCC; r++) if (regHas(&op->def, r)) execKillReg(c, regExec, regPair, r);
          if (defExec) {
            uint16_t nn = opNode[idx];
            uint16_t pnode = !strncmp(n, "v_cmpx_", 7) ? curExec : EXEC_TOP;
            chg |= execJoinParent(par, nNodes, nn, pnode);
            curExec = nn;
            opCreates[idx] = 1;
          }
        }
        opExecAfter[idx] = curExec;
      }
      if (!blkVis[bi] || inExec[bi] != savedInExec || exitExec[bi] != curExec ||
          memcmp(inReg[bi], savedInReg, sizeof savedInReg) || memcmp(outReg[bi], regExec, sizeof regExec) ||
          memcmp(inPair[bi], savedInPair, sizeof savedInPair) || memcmp(outPair[bi], regPair, sizeof regPair)) {
        blkVis[bi] = 1;
        inExec[bi] = savedInExec;
        exitExec[bi] = curExec;
        memcpy(inReg[bi], savedInReg, sizeof savedInReg);
        memcpy(outReg[bi], regExec, sizeof regExec);
        memcpy(inPair[bi], savedInPair, sizeof savedInPair);
        memcpy(outPair[bi], regPair, sizeof regPair);
        chg = 1;
      }
    }
  }

  if (c->rtBranch) {   // rt_words.c asks which registers are read again behind each instruction, and which writes leave no lane's old value to be read
    c->opLiveV = calloc((size_t)c->nop + 1, sizeof *c->opLiveV);
    c->opKillsV = calloc((size_t)c->nop + 1, 1);
    if (!c->opLiveV || !c->opKillsV) refuse(c, "oom in computePureUnguard");
  }
  // 2. Backward fixpoint: need[v] = upper-bound ExecId of lanes that may later read v.
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      int bi = c->order[k];
      const Block *b = &c->block[bi];
      uint16_t need[256];
      for (unsigned v = 0; v < 256u; v++) need[v] = EXEC_NONE;
      for (int s = 0; s < b->nnext; s++) {
        int nx = b->next[s];
        for (unsigned v = 0; v < 256u; v++) {
          if (inNeed[nx][v] != EXEC_NONE) need[v] = execLca(par, nNodes, need[v], inNeed[nx][v]);
        }
      }
      for (int o = (int)b->count - 1; o >= 0; o--) {
        uint32_t idx = b->first + (uint32_t)o;
        const Op *op = &c->op[idx];
        uint16_t eBefore = opExecBefore[idx], eAfter = opExecAfter[idx];
        if (opCreates[idx]) {
          uint16_t pe = par[eAfter] == EXEC_NONE ? EXEC_TOP : par[eAfter];
          for (unsigned v = 0; v < 256u; v++) {
            if (need[v] != EXEC_NONE && execIsAnc(par, nNodes, eAfter, need[v])) need[v] = pe;
          }
        }
        uint64_t use[4], def[4];
        int isPure = 0, readsInact = 0, allInact = 0;
        opVgprInactInfo(op, use, def, &isPure, &readsInact, &allInact);
        if (c->rtBranch && eBefore == EXEC_TOP) (void)waveSwapWhole(&op->i, use);   // with all lanes on no lane keeps what it had
        if (allInact) {
          for (unsigned v = 0; v < 256u; v++) need[v] = EXEC_TOP;
          if (c->opLiveV) { memset(c->opLiveV[idx], 255, sizeof c->opLiveV[idx]); c->opKillsV[idx] = 0; }
          opPure[idx] = 0;
          continue;
        }
        uint64_t anyDef = def[0] | def[1] | def[2] | def[3];
        if (c->opLiveV) {
          int kills = 1;
          for (int w = 0; w < 4; w++) {
            c->opLiveV[idx][w] = 0;
            for (unsigned j = 0; j < 64u; j++) {
              const uint16_t nv = need[(unsigned)w * 64u + j];
              if (nv != EXEC_NONE) c->opLiveV[idx][w] |= 1ull << j;
              if ((def[w] >> j & 1u) && nv != EXEC_NONE && !execIsAnc(par, nNodes, eBefore, nv)) kills = 0;
            }
          }
          c->opKillsV[idx] = (uint8_t)kills;
        }
        if (isPure && anyDef != 0ull) {
          int ok = 1;
          for (int w = 0; w < 4 && ok; w++) {
            uint64_t m = def[w];
            while (m) {
              unsigned v = (unsigned)(w * 64 + __builtin_ctzll(m));
              m &= m - 1ull;
              if (need[v] != EXEC_NONE && !execIsAnc(par, nNodes, eBefore, need[v])) { ok = 0; break; }
            }
          }
          opPure[idx] = (uint8_t)ok;
        } else {
          opPure[idx] = 0;
        }
        // Def kill: any v whose future readers are all active in eBefore is overwritten by op.
        for (int w = 0; w < 4; w++) {
          uint64_t m = def[w];
          while (m) {
            unsigned v = (unsigned)(w * 64 + __builtin_ctzll(m));
            m &= m - 1ull;
            if (need[v] != EXEC_NONE && execIsAnc(par, nNodes, eBefore, need[v])) need[v] = EXEC_NONE;
          }
        }
        // Use gen: cross-lane / quad ops may observe any lane (EXEC_TOP); lane-local ops observe eBefore.
        uint16_t useNeed = readsInact ? EXEC_TOP : eBefore;
        for (int w = 0; w < 4; w++) {
          uint64_t m = use[w];
          while (m) {
            unsigned v = (unsigned)(w * 64 + __builtin_ctzll(m));
            m &= m - 1ull;
            need[v] = execLca(par, nNodes, need[v], useNeed);
          }
        }
      }
      if (blkUsed[bi] && blkNode[bi] != EXEC_NONE) {
        uint16_t bn = blkNode[bi];
        uint16_t pb = par[bn] == EXEC_NONE ? EXEC_TOP : par[bn];
        for (unsigned v = 0; v < 256u; v++) {
          if (need[v] != EXEC_NONE && execIsAnc(par, nNodes, bn, need[v])) need[v] = pb;
        }
      }
      for (unsigned v = 0; v < 256u; v++) {
        uint16_t merged = execLca(par, nNodes, inNeed[bi][v], need[v]);
        if (merged != inNeed[bi][v]) { inNeed[bi][v] = merged; chg = 1; }
      }
    }
  }
  // 3. Avoid tiny if(m126) splits: when a short run (1..6 ops) of pure-unguard ops is
  //    sandwiched directly between two guarded lane ops in the same basic block with no
  //    intervening scalar/SMEM/branch op, keep them inside the already-open if(m126).
  for (int bi = 0; bi < nb; bi++) {
    const Block *b = &c->block[bi];
    int openG = 0;
    for (uint32_t o = 0; o < b->count; o++) {
      uint32_t idx = b->first + o;
      int e = c->op[idx].i.row->enc;
      int isScalar = (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK || e == E_SOPP || e == E_SMEM);
      if (isScalar) {
        openG = 0;
        continue;
      }
      if (!opPure[idx]) {
        openG = 1;
        continue;
      }
      if (openG) {
        uint32_t runEnd = o;
        while (runEnd < b->count && opPure[b->first + runEnd]) runEnd++;
        uint32_t runLen = runEnd - o;
        if (runLen <= 6u && runEnd < b->count) {
          int ne = c->op[b->first + runEnd].i.row->enc;
          int nextScalar = (ne == E_SOP1 || ne == E_SOP2 || ne == E_SOPC || ne == E_SOPK || ne == E_SOPP || ne == E_SMEM);
          if (!nextScalar && !opPure[b->first + runEnd]) {
            for (uint32_t r = o; r < runEnd; r++) opPure[b->first + r] = 0;
            o = runEnd - 1u;
            continue;
          }
        }
        openG = 0;
        o = runEnd - 1u;
      }
    }
  }
  free(opNode); free(inExec); free(exitExec); free(blkVis);
  free(inReg); free(outReg); free(inPair); free(outPair); free(inNeed);
  if (c->rtBranch) c->lanes = (LaneTree){par, blkNode, opExecBefore, opExecAfter, blkUsed, opCreates, nNodes};   // rtWalkLive asks again
  else { free(par); free(blkNode); free(opExecBefore); free(opExecAfter); free(blkUsed); free(opCreates); }
  if (c->usesCode) { free(opPure); return; }   // only what rt_words.c asks for
  c->opPureUnguard = opPure;
}
void laneTreeFree(C *c) { free(c->lanes.par); free(c->lanes.blkNode); free(c->lanes.before); free(c->lanes.after); free(c->lanes.blkUsed); free(c->lanes.creates); memset(&c->lanes, 0, sizeof c->lanes); }
// computePureUnguard's second step once more, with the ray loops as the text has them: the blocks a walk stands for read and write nothing, and what the walk writes for the lanes it shows a hit is new in
// those lanes at each turn. Many registers of the guest's own walk are free then: its stack, its nodes, the box tests. opLiveV and opKillsV take the closer answer, rtTopLive says what lives at each loop's top.
void rtWalkLive(C *c, const RtLoop *loop, int nl) {
  const LaneTree *t = &c->lanes;
  if (!t->par || !c->opLiveV) return;
  for (int l = 0; l < nl; l++) if (loop[l].is32) return;
  const int nb = c->nblock;
  uint16_t (*in)[256] = malloc((size_t)nb * sizeof *in);
  if (!in) refuse(c, "oom in rtWalkLive");
  memset(in, 255, (size_t)nb * sizeof *in);   // EXEC_NONE
  for (int chg = 1; chg;) {
    chg = 0;
    for (int k = c->norder - 1; k >= 0; k--) {
      const int bi = c->order[k];
      const Block *b = &c->block[bi];
      const int gone = rtBlockGone(loop, nl, bi);
      uint16_t need[256];
      memset(need, 255, sizeof need);
      for (int s = 0; s < b->nnext; s++) if (rtTextGoes(c, loop, nl, bi, b->next[s]))
        for (unsigned v = 0; v < 256u; v++) if (in[b->next[s]][v] != EXEC_NONE) need[v] = execLca(t->par, t->n, need[v], in[b->next[s]][v]);
      for (int l = 0; l < nl; l++) for (int s = 0; s < b->nnext; s++) if (b->next[s] == loop[l].header && b->rpo < c->block[loop[l].header].rpo) {   // the walk starts behind this block
        const uint16_t lanes = c->block[loop[l].header].count ? t->before[c->block[loop[l].header].first] : EXEC_TOP;
        uint64_t asked[4] = {0};
        rtAsked(&loop[l], asked);
        for (unsigned v = 0; v < 256u; v++) if (asked[v >> 6] >> (v & 63u) & 1u) need[v] = execLca(t->par, t->n, need[v], lanes);
      }
      for (uint32_t o = b->count; o-- > 0;) {
        const uint32_t idx = b->first + o;
        const Op *op = &c->op[idx];
        const uint16_t before = t->before[idx], after = t->after[idx];
        for (int l = 0; !o && l < nl; l++) if (rtOnlyHits(c, &loop[l], b)) {
          uint64_t shown[4] = {0};
          rtShown(&loop[l], shown);
          for (unsigned v = 0; v < 256u; v++) if (shown[v >> 6] >> (v & 63u) & 1u && need[v] != EXEC_NONE && execIsAnc(t->par, t->n, after, need[v])) need[v] = EXEC_NONE;
        }
        if (t->creates[idx]) {
          const uint16_t up = t->par[after] == EXEC_NONE ? EXEC_TOP : t->par[after];
          for (unsigned v = 0; v < 256u; v++) if (need[v] != EXEC_NONE && execIsAnc(t->par, t->n, after, need[v])) need[v] = up;
        }
        if (!gone) {
          uint64_t use[4], def[4];
          int pure = 0, others = 0, all = 0, kills = 1;
          opVgprInactInfo(op, use, def, &pure, &others, &all);
          if (before == EXEC_TOP) (void)waveSwapWhole(&op->i, use);
          if (all) { for (unsigned v = 0; v < 256u; v++) need[v] = EXEC_TOP; memset(c->opLiveV[idx], 255, sizeof c->opLiveV[idx]); c->opKillsV[idx] = 0; }
          else {
            memset(c->opLiveV[idx], 0, sizeof c->opLiveV[idx]);
            for (unsigned v = 0; v < 256u; v++) {
              if (need[v] == EXEC_NONE) continue;
              c->opLiveV[idx][v >> 6] |= 1ull << (v & 63u);
              if (!(def[v >> 6] >> (v & 63u) & 1u)) continue;
              if (execIsAnc(t->par, t->n, before, need[v])) need[v] = EXEC_NONE; else kills = 0;
            }
            c->opKillsV[idx] = (uint8_t)kills;
            for (unsigned v = 0; v < 256u; v++) if (use[v >> 6] >> (v & 63u) & 1u) need[v] = execLca(t->par, t->n, need[v], others ? EXEC_TOP : before);
          }
        }
      }
      for (int l = 0; l < nl; l++) if (loop[l].header == bi && b->count) {   // what the walk itself asks at its top
        const uint16_t lanes = t->before[b->first];
        need[loop[l].tmaxV] = execLca(t->par, t->n, need[loop[l].tmaxV], lanes);
      }
      if (t->blkUsed[bi] && t->blkNode[bi] != EXEC_NONE) {
        const uint16_t bn = t->blkNode[bi], up = t->par[bn] == EXEC_NONE ? EXEC_TOP : t->par[bn];
        for (unsigned v = 0; v < 256u; v++) if (need[v] != EXEC_NONE && execIsAnc(t->par, t->n, bn, need[v])) need[v] = up;
      }
      for (unsigned v = 0; v < 256u; v++) {
        const uint16_t both = execLca(t->par, t->n, in[bi][v], need[v]);
        if (both != in[bi][v]) { in[bi][v] = both; chg = 1; }
      }
    }
  }
  for (int l = 0; l < nl; l++) for (unsigned v = 0; v < 256u; v++) if (in[loop[l].header][v] != EXEC_NONE) c->rtTopLive[loop[l].seq][v >> 6] |= 1ull << (v & 63u);
  c->rtTopKnown = 1;
  free(in);
}
// The order of a walk through the program, and each block's place in it.
static int walk(C *c) {
  uint8_t *seen = calloc(c->nblock, 1);
  int *list = malloc(c->nblock * sizeof(int)), n = 0;
  post(c, 0, seen, list, &n);
  free(c->order);
  c->order = malloc(c->nblock * sizeof(int)), c->norder = n;
  for (int b = 0; b < c->nblock; b++) c->block[b].rpo = -1;
  for (int k = 0; k < n; k++) c->order[k] = list[n - 1 - k], c->block[list[n - 1 - k]].rpo = k;
  free(seen), free(list);
  return n;
}
void flow(C *c) {
  const int n = walk(c);
  c->pass = PASS_REGS;
  for (int k = 0; k < n; k++) c->mode = -3, lowerBlock(c, c->order[k]), branchIf(c, c->order[k]);
  while (programUnroll(c)) walk(c);
  liveness(c);
  computeDemand(c);
  c->pass = PASS_KIND;
  kinds(c);
  c->reducible = computeDominators(c);
  if (c->reducible && !computeIdomClobber(c)) refuse(c, "out of memory");
  if (c->tg64) {
    computeLdsFlow(c);
    computeTg64UniformMasks(c);
    computeTg64LocalBranches(c);
  }
  c->hasUniform = simdWaveUniform(c);
  if (c->hasUniform) uniformity(c);
  else failClosedUniformity(c);
  computeLaneExecBranches(c);
  computePureUnguard(c);
}

int readsVector(const Op *op, unsigned v) {   // whether this instruction itself reads it (or its value in lanes that are off)
  uint64_t use[4] = {0}, def[4] = {0}; int pure = 0, off = 0, all = 0;
  opVgprInactInfo(op, use, def, &pure, &off, &all);
  return all || (int)(use[v >> 6] >> (v & 63u) & 1u);
}
