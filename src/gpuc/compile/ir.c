// L3b-0 zero-behavior-change typed SSA IR shadow builder & verifier.
// Builds a verifiable scalar-SSA + typed-op IR over gpuc's CFG (Op[] + Block[] + domtree)
// using Braun-style on-the-fly SSA construction over RPO with unreachable-predecessor pruning.
#include "gpuc.h"
#include "ir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  GpucIr   *ir;
  const C  *c;
  uint32_t  nblk;
  // cur_def[b * R_COUNT + r] = latest SSA value of scalar register r in block b (IR_VAL_NONE = unset)
  IrVal    *cur_def;
  // Per-block dynamic lists before flattening into blk_insts[]
  uint32_t **b_phis;
  uint32_t  *b_nphi, *b_cphi;
  uint32_t **b_body;
  uint32_t  *b_nbody, *b_cbody;
  uint8_t   *sealed;
  uint8_t   *filled;
  // Incomplete Phis awaiting back-edge sealing: (inst_id, block, reg)
  struct { uint32_t inst, blk; uint16_t reg; } *inc_phi;
  uint32_t  n_inc, cap_inc;
  // Value forwarding table for trivial Phi elimination (fwd[v] == v means canonical)
  IrVal    *fwd;
  uint32_t  cap_fwd;
  int       oom;
} IrBld;

static int growU32(uint32_t **p, uint32_t *cap, uint32_t need) {
  if (need <= *cap) return 1;
  uint32_t nc = *cap ? *cap * 2u : 16u;
  while (nc < need) nc *= 2u;
  uint32_t *np = realloc(*p, (size_t)nc * sizeof *np);
  if (!np) return 0;
  *p = np; *cap = nc;
  return 1;
}

static IrVal allocVal(IrBld *b, uint32_t def_inst_id) {
  GpucIr *ir = b->ir;
  if (ir->nval >= ir->cap_val) {
    uint32_t nc = ir->cap_val ? ir->cap_val * 2u : 256u;
    uint32_t *nd = realloc(ir->def_inst, (size_t)nc * sizeof *nd);
    if (!nd) { b->oom = 1; return IR_VAL_NONE; }
    ir->def_inst = nd; ir->cap_val = nc;
  }
  if (ir->nval >= b->cap_fwd) {
    uint32_t nc = b->cap_fwd ? b->cap_fwd * 2u : 256u;
    IrVal *nf = realloc(b->fwd, (size_t)nc * sizeof *nf);
    if (!nf) { b->oom = 1; return IR_VAL_NONE; }
    b->fwd = nf; b->cap_fwd = nc;
  }
  IrVal v = ir->nval++;
  ir->def_inst[v] = def_inst_id;
  b->fwd[v] = v;
  return v;
}

static IrVal resolveVal(IrBld *b, IrVal v) {
  if (v == IR_VAL_NONE || v >= b->ir->nval) return v;
  IrVal r = v;
  while (b->fwd[r] != r) r = b->fwd[r];
  while (b->fwd[v] != r) { IrVal nxt = b->fwd[v]; b->fwd[v] = r; v = nxt; }
  return r;
}

static uint32_t allocInst(IrBld *b, uint32_t blk, uint32_t src_op, uint8_t kind, uint8_t type, uint16_t flags, uint16_t reg) {
  GpucIr *ir = b->ir;
  if (ir->ninst >= ir->cap_inst) {
    uint32_t nc = ir->cap_inst ? ir->cap_inst * 2u : 256u;
    IrInst *ni = realloc(ir->insts, (size_t)nc * sizeof *ni);
    if (!ni) { b->oom = 1; return UINT32_MAX; }
    ir->insts = ni; ir->cap_inst = nc;
  }
  uint32_t id = ir->ninst++;
  IrInst *in = &ir->insts[id];
  memset(in, 0, sizeof *in);
  in->id = id;
  in->block = blk;
  in->src_op = src_op;
  in->kind = kind;
  in->type = type;
  in->flags = flags;
  in->reg = reg;
  in->dst = (type != IR_T_VOID) ? allocVal(b, id) : IR_VAL_NONE;
  return id;
}

static uint32_t allocArgs(IrBld *b, uint32_t n) {
  if (!n) return 0u;
  GpucIr *ir = b->ir;
  if (ir->narg + n > ir->cap_arg) {
    uint32_t nc = ir->cap_arg ? ir->cap_arg * 2u : 512u;
    while (nc < ir->narg + n) nc *= 2u;
    IrVal *na = realloc(ir->arg_pool, (size_t)nc * sizeof *na);
    if (!na) { b->oom = 1; return 0u; }
    ir->arg_pool = na;
    uint32_t *nb = realloc(ir->phi_blk_pool, (size_t)nc * sizeof *nb);
    if (!nb) { b->oom = 1; return 0u; }
    ir->phi_blk_pool = nb;
    ir->cap_arg = nc;
  }
  uint32_t off = ir->narg;
  ir->narg += n;
  return off;
}

static void pushBlkPhi(IrBld *b, uint32_t blk, uint32_t inst_id) {
  if (!growU32(&b->b_phis[blk], &b->b_cphi[blk], b->b_nphi[blk] + 1u)) { b->oom = 1; return; }
  b->b_phis[blk][b->b_nphi[blk]++] = inst_id;
}

static void pushBlkBody(IrBld *b, uint32_t blk, uint32_t inst_id) {
  if (!growU32(&b->b_body[blk], &b->b_cbody[blk], b->b_nbody[blk] + 1u)) { b->oom = 1; return; }
  b->b_body[blk][b->b_nbody[blk]++] = inst_id;
}

static void writeVar(IrBld *b, uint32_t blk, unsigned r, IrVal v) {
  if (r < R_COUNT && blk < b->nblk) b->cur_def[(size_t)blk * R_COUNT + r] = v;
}

static IrVal readVarIter(IrBld *b, uint32_t start_blk, unsigned r, uint32_t init_phi_id) {
  if (r >= R_COUNT || start_blk >= b->nblk || b->oom) return IR_VAL_NONE;
  typedef struct {
    uint32_t blk;
    uint32_t phi_id;   // UINT32_MAX = lookup/forward frame; else active Phi frame
    uint32_t pred_idx;
    uint32_t vals_off;
    uint32_t npred;
  } Frame;
  Frame s_frames[64];
  Frame *stk = s_frames;
  uint32_t cap_stk = 64u, top = 0u;
  IrVal s_vals[128];
  IrVal *vstk = s_vals;
  uint32_t cap_vstk = 128u, nvstk = 0u;

  if (init_phi_id != UINT32_MAX) {
    const IrBlock *ib0 = &b->ir->blocks[start_blk];
    uint32_t np = ib0->npred;
    if (np > cap_vstk) {
      uint32_t nc = cap_vstk;
      while (nc < np) nc *= 2u;
      IrVal *nv = malloc((size_t)nc * sizeof *nv);
      if (!nv) { b->oom = 1; return IR_VAL_NONE; }
      vstk = nv; cap_vstk = nc;
    }
    nvstk = np;
    stk[top++] = (Frame){start_blk, init_phi_id, 0u, 0u, np};
  } else {
    stk[top++] = (Frame){start_blk, UINT32_MAX, 0u, 0u, 0u};
  }

  IrVal ret_val = IR_VAL_NONE;
  int have_ret = 0;

  while (top > 0u && !b->oom) {
    Frame *f = &stk[top - 1u];
    if (have_ret) {
      if (f->phi_id == UINT32_MAX) {
        writeVar(b, f->blk, r, ret_val);
        top--;
        continue;
      }
      vstk[f->vals_off + f->pred_idx - 1u] = ret_val;
      have_ret = 0;
    }
    if (f->phi_id != UINT32_MAX) {
      const IrBlock *ib = &b->ir->blocks[f->blk];
      if (f->pred_idx < f->npred) {
        uint32_t p = (uint32_t)b->ir->pred_pool[ib->pred_off + f->pred_idx];
        f->pred_idx++;
        if (top >= cap_stk) {
          uint32_t nc = cap_stk * 2u;
          Frame *ns = (stk == s_frames) ? malloc((size_t)nc * sizeof *ns) : realloc(stk, (size_t)nc * sizeof *ns);
          if (!ns) { b->oom = 1; break; }
          if (stk == s_frames) memcpy(ns, s_frames, (size_t)top * sizeof *ns);
          stk = ns; cap_stk = nc;
        }
        stk[top++] = (Frame){p, UINT32_MAX, 0u, 0u, 0u};
        continue;
      }
      // All predecessors collected for f->phi_id -> finalize Phi and check trivial folding
      uint32_t np = f->npred;
      uint32_t off = allocArgs(b, np);
      if (b->oom) break;
      uint32_t pid = f->phi_id;
      IrVal self_val = b->ir->insts[pid].dst;
      IrInst *phi = &b->ir->insts[pid];
      phi->arg_off = off;
      phi->nargs = (uint16_t)np;
      IrVal same = IR_VAL_NONE;
      int trivial = 1;
      for (uint32_t i = 0; i < np; i++) {
        IrVal v = resolveVal(b, vstk[f->vals_off + i]);
        b->ir->arg_pool[off + i] = v;
        b->ir->phi_blk_pool[off + i] = (uint32_t)b->ir->pred_pool[ib->pred_off + i];
        if (v == self_val || v == same) continue;
        if (same == IR_VAL_NONE) same = v;
        else trivial = 0;
      }
      nvstk = f->vals_off;
      IrVal res = self_val;
      if (trivial && same != IR_VAL_NONE) {
        b->fwd[self_val] = resolveVal(b, same);
        b->ir->insts[pid].kind = IR_CONST;
        b->ir->insts[pid].dst = IR_VAL_NONE;
        res = b->fwd[self_val];
      }
      if (b->cur_def[(size_t)f->blk * R_COUNT + r] == self_val) writeVar(b, f->blk, r, res);
      ret_val = res;
      have_ret = 1;
      top--;
      continue;
    }

    uint32_t blk = f->blk;
    IrVal v = b->cur_def[(size_t)blk * R_COUNT + r];
    if (v != IR_VAL_NONE) {
      ret_val = resolveVal(b, v);
      have_ret = 1;
      top--;
      continue;
    }
    const IrBlock *ib = &b->ir->blocks[blk];
    if (blk == 0u || ib->npred == 0u) {
      uint8_t ty = (r == R_SCC) ? IR_T_BOOL : IR_T_U32;
      uint16_t fl = (b->c->hasUniform && b->c->block[0].uni[r] == UNI_UNIF) ? IR_F_UNIFORM : 0u;
      uint32_t pid = allocInst(b, 0u, UINT32_MAX, IR_PARAM, ty, fl, (uint16_t)r);
      if (b->oom) break;
      pushBlkPhi(b, 0u, pid);
      IrVal pv = b->ir->insts[pid].dst;
      writeVar(b, 0u, r, pv);
      ret_val = pv;
      have_ret = 1;
      top--;
      continue;
    }
    if (!b->sealed[blk]) {
      uint8_t ty = (r == R_SCC) ? IR_T_BOOL : IR_T_U32;
      uint32_t pid = allocInst(b, blk, UINT32_MAX, IR_PHI, ty, 0u, (uint16_t)r);
      if (b->oom) break;
      pushBlkPhi(b, blk, pid);
      IrVal pv = b->ir->insts[pid].dst;
      writeVar(b, blk, r, pv);
      if (b->n_inc >= b->cap_inc) {
        uint32_t nc = b->cap_inc ? b->cap_inc * 2u : 32u;
        void *np = realloc(b->inc_phi, (size_t)nc * sizeof *b->inc_phi);
        if (!np) { b->oom = 1; break; }
        b->inc_phi = np; b->cap_inc = nc;
      }
      b->inc_phi[b->n_inc].inst = pid;
      b->inc_phi[b->n_inc].blk = blk;
      b->inc_phi[b->n_inc].reg = (uint16_t)r;
      b->n_inc++;
      ret_val = pv;
      have_ret = 1;
      top--;
      continue;
    }
    if (ib->npred == 1u) {
      uint32_t p = (uint32_t)b->ir->pred_pool[ib->pred_off];
      if (top >= cap_stk) {
        uint32_t nc = cap_stk * 2u;
        Frame *ns = (stk == s_frames) ? malloc((size_t)nc * sizeof *ns) : realloc(stk, (size_t)nc * sizeof *ns);
        if (!ns) { b->oom = 1; break; }
        if (stk == s_frames) memcpy(ns, s_frames, (size_t)top * sizeof *ns);
        stk = ns; cap_stk = nc;
      }
      stk[top++] = (Frame){p, UINT32_MAX, 0u, 0u, 0u};
      continue;
    }
    uint8_t ty = (r == R_SCC) ? IR_T_BOOL : IR_T_U32;
    uint32_t pid = allocInst(b, blk, UINT32_MAX, IR_PHI, ty, 0u, (uint16_t)r);
    if (b->oom) break;
    pushBlkPhi(b, blk, pid);
    IrVal pv = b->ir->insts[pid].dst;
    writeVar(b, blk, r, pv); // Break cyclic lookups before descending into predecessors
    uint32_t np = ib->npred;
    if (nvstk + np > cap_vstk) {
      uint32_t nc = cap_vstk;
      while (nc < nvstk + np) nc *= 2u;
      IrVal *nv = (vstk == s_vals) ? malloc((size_t)nc * sizeof *nv) : realloc(vstk, (size_t)nc * sizeof *nv);
      if (!nv) { b->oom = 1; break; }
      if (vstk == s_vals) memcpy(nv, s_vals, (size_t)nvstk * sizeof *nv);
      vstk = nv; cap_vstk = nc;
    }
    f->phi_id = pid;
    f->pred_idx = 0u;
    f->vals_off = nvstk;
    f->npred = np;
    nvstk += np;
  }

  if (stk != s_frames) free(stk);
  if (vstk != s_vals) free(vstk);
  return b->oom ? IR_VAL_NONE : ret_val;
}

static IrVal addPhiOperands(IrBld *b, uint32_t phi_id, uint32_t blk, unsigned r) {
  return readVarIter(b, blk, r, phi_id);
}

static IrVal readVar(IrBld *b, uint32_t blk, unsigned r) {
  return readVarIter(b, blk, r, UINT32_MAX);
}

static uint8_t classifyOp(const Inst *i, uint16_t *out_flags) {
  int e = i->row->enc;
  const char *nm = i->row->name;
  uint16_t f = 0;
  if (e == E_SOPP) {
    if (!strcmp(nm, "s_endpgm")) return IR_END;
    if (!strcmp(nm, "s_branch")) return IR_JUMP;
    if (isBranch(i)) return IR_BRANCH;
    if (!strcmp(nm, "s_barrier") || !strcmp(nm, "s_waitcnt") || !strcmp(nm, "s_waitcnt_vscnt") || !strcmp(nm, "s_sendmsg")) {
      *out_flags = IR_F_SIDE_FX;
      return IR_BARRIER;
    }
    return IR_SALU;
  }
  if (e == E_SOP1 || e == E_SOP2 || e == E_SOPK || e == E_SOPC) return IR_SALU;
  if (e == E_SMEM) {
    if (!strcmp(nm, "s_dcache_inv") || !strcmp(nm, "s_gl1_inv")) { *out_flags = IR_F_SIDE_FX | IR_F_COHERENT; return IR_BARRIER; }
    if (instField(i, 16, 1) || instField(i, 14, 1)) f |= IR_F_COHERENT;
    *out_flags = f;
    return IR_SMEM;
  }
  if (e == E_VOP1 || e == E_VOP2 || e == E_VOPC || e == E_VOP3 || e == E_VOP3P) {
    if (strstr(nm, "_legacy_f32") != NULL) f |= IR_F_MULLEG;
    *out_flags = f;
    return IR_VALU;
  }
  if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH) {
    if (strstr(nm, "store") || strstr(nm, "atomic")) f |= IR_F_SIDE_FX;
    *out_flags = f;
    return IR_VMEM;
  }
  if (e == E_MIMG) {
    if (strstr(nm, "store") || strstr(nm, "atomic")) f |= IR_F_SIDE_FX;
    *out_flags = f;
    return IR_IMG;
  }
  if (e == E_DS) { *out_flags = IR_F_SIDE_FX; return IR_LDS; }
  if (e == E_VINTRP) return IR_INTERP;
  if (e == E_EXP) { *out_flags = IR_F_SIDE_FX; return IR_EXPORT; }
  return IR_SALU;
}

int gpucIrBuild(const void *c_ctx, GpucIr *ir) {
  const C *c = (const C *)c_ctx;
  memset(ir, 0, sizeof *ir);
  if (!c || c->nblock <= 0 || c->norder <= 0) return -1;

  // Detect whether entry block 0 has any reachable backedge (loop header at block 0).
  // If so, prepend a synthetic entry pre-header block 0 -> 1 so block 1 gets real loop-carried Phis.
  uint8_t *orig_reach = calloc((size_t)c->nblock, 1);
  if (!orig_reach) return -1;
  for (int k = 0; k < c->norder; k++) {
    int bi = c->order[k];
    if (bi < 0 || bi >= c->nblock) { free(orig_reach); return -1; }
    orig_reach[bi] = 1;
  }
  uint32_t shift = 0u;
  for (int p = 0; p < c->block[0].nprev; p++) {
    int pr = c->block[0].prev[p];
    if (pr >= 0 && pr < c->nblock && orig_reach[pr]) { shift = 1u; break; }
  }
  free(orig_reach);

  uint32_t nb = (uint32_t)c->nblock + shift;
  ir->nblock = nb;
  ir->reducible = c->reducible;
  ir->blocks = calloc(nb, sizeof *ir->blocks);
  ir->rpo_order = calloc((size_t)c->norder + shift, sizeof *ir->rpo_order);
  if (!ir->blocks || !ir->rpo_order) { gpucIrFree(ir); return -1; }

  for (uint32_t bi = 0; bi < nb; bi++) {
    ir->blocks[bi].id = bi;
    ir->blocks[bi].idom = -1;
    ir->blocks[bi].rpo = -1;
    ir->blocks[bi].succ[0] = -1;
    ir->blocks[bi].succ[1] = -1;
  }
  ir->nrpo = (uint32_t)c->norder + shift;
  if (shift) {
    ir->rpo_order[0] = 0u;
    ir->blocks[0].reachable = 1;
    ir->blocks[0].rpo = 0;
    ir->blocks[0].idom = 0;
    ir->blocks[0].header = 0;
    ir->blocks[0].nsucc = 1;
    ir->blocks[0].succ[0] = 1;
  }
  for (int k = 0; k < c->norder; k++) {
    int cbi = c->order[k];
    uint32_t bi = (uint32_t)cbi + shift;
    ir->rpo_order[(uint32_t)k + shift] = bi;
    ir->blocks[bi].reachable = 1;
    ir->blocks[bi].rpo = k + (int)shift;
    if (c->reducible) {
      ir->blocks[bi].idom = (shift && cbi == 0) ? 0 : (c->block[cbi].idom >= 0 ? c->block[cbi].idom + (int)shift : -1);
    } else {
      ir->blocks[bi].idom = -1;
    }
    ir->blocks[bi].header = (uint8_t)((c->block[cbi].header || (shift && cbi == 0)) ? 1 : 0);
  }
  // Build pruned predecessor pool containing ONLY reachable predecessors!
  uint32_t total_preds = shift ? 1u : 0u;
  for (int k = 0; k < c->norder; k++) {
    int cbi = c->order[k];
    const Block *bk = &c->block[cbi];
    for (int p = 0; p < bk->nprev; p++) {
      int pr = bk->prev[p];
      if (pr >= 0 && pr < c->nblock && ir->blocks[(uint32_t)pr + shift].reachable) total_preds++;
    }
  }
  if (total_preds) {
    ir->pred_pool = calloc(total_preds, sizeof *ir->pred_pool);
    if (!ir->pred_pool) { gpucIrFree(ir); return -1; }
  }
  uint32_t pcur = 0;
  for (int k = 0; k < c->norder; k++) {
    int cbi = c->order[k];
    uint32_t bi = (uint32_t)cbi + shift;
    const Block *bk = &c->block[cbi];
    IrBlock *ib = &ir->blocks[bi];
    ib->pred_off = pcur;
    if (shift && cbi == 0) {
      ir->pred_pool[pcur++] = 0;
      ib->npred++;
    }
    for (int p = 0; p < bk->nprev; p++) {
      int pr = bk->prev[p];
      if (pr >= 0 && pr < c->nblock && ir->blocks[(uint32_t)pr + shift].reachable) {
        ir->pred_pool[pcur++] = pr + (int)shift;
        ib->npred++;
      }
    }
    uint8_t ns = 0;
    for (int s = 0; s < bk->nnext && s < 2; s++) {
      int nx = bk->next[s];
      if (nx >= 0 && nx < c->nblock && ir->blocks[(uint32_t)nx + shift].reachable) ib->succ[ns++] = nx + (int)shift;
    }
    ib->nsucc = ns;
  }
  ir->npred_pool = pcur;

  IrBld b;
  memset(&b, 0, sizeof b);
  b.ir = ir; b.c = c; b.nblk = nb;
  b.cur_def = malloc((size_t)nb * R_COUNT * sizeof *b.cur_def);
  b.b_phis = calloc(nb, sizeof *b.b_phis);
  b.b_nphi = calloc(nb, sizeof *b.b_nphi);
  b.b_cphi = calloc(nb, sizeof *b.b_cphi);
  b.b_body = calloc(nb, sizeof *b.b_body);
  b.b_nbody = calloc(nb, sizeof *b.b_nbody);
  b.b_cbody = calloc(nb, sizeof *b.b_cbody);
  b.sealed = calloc(nb, 1);
  b.filled = calloc(nb, 1);
  if (!b.cur_def || !b.b_phis || !b.b_nphi || !b.b_cphi || !b.b_body || !b.b_nbody || !b.b_cbody || !b.sealed || !b.filled) {
    b.oom = 1;
    goto cleanup;
  }
  memset(b.cur_def, 0xff, (size_t)nb * R_COUNT * sizeof *b.cur_def);

  // Build SSA in RPO order: a non-header block whose predecessors all have smaller RPO is already sealed!
  for (uint32_t oi = 0; oi < ir->nrpo && !b.oom; oi++) {
    uint32_t bi = ir->rpo_order[oi];
    if (shift && bi == 0u) {
      b.sealed[0] = 1;
      uint32_t tid = allocInst(&b, 0u, UINT32_MAX, IR_JUMP, IR_T_VOID, 0u, 0u);
      if (!b.oom) pushBlkBody(&b, 0u, tid);
      b.filled[0] = 1;
      continue;
    }
    const Block *bk = &c->block[bi - shift];
    const IrBlock *ib = &ir->blocks[bi];
    int all_preds_filled = 1;
    for (uint32_t p = 0; p < ib->npred; p++) {
      if (!b.filled[ir->pred_pool[ib->pred_off + p]]) { all_preds_filled = 0; break; }
    }
    if (all_preds_filled) b.sealed[bi] = 1;

    int has_term = 0;
    for (uint32_t k = 0; k < bk->count && !b.oom; k++) {
      uint32_t op_idx = bk->first + k;
      const Op *op = &c->op[op_idx];
      uint16_t flags = 0;
      uint8_t kind = classifyOp(&op->i, &flags);
      if (c->opSmemDesc32 && c->opSmemDesc32[op_idx]) { flags |= IR_F_DESC32; ir->n_desc32++; }
      if (flags & IR_F_MULLEG) ir->n_mulleg++;
      if (kind == IR_SALU && c->hasUniform) {
        int all_u = 1;
        for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->use, r) && bk->uni[r] != UNI_UNIF) { all_u = 0; break; }
        if (all_u) { flags |= IR_F_UNIFORM; ir->n_uniform_salu++; }
      }
      // Terminators are emitted explicitly after body ops (normalize CFG terminators cleanly!)
      if (kind == IR_END || kind == IR_JUMP || kind == IR_BRANCH) {
        // Only treat last op as block terminator; skip dead trailing markers if any
        if (k + 1u == bk->count) {
          uint32_t u_list[16];
          uint32_t nu = 0;
          for (unsigned r = 0; r < R_COUNT && nu < 16u; r++) {
            if (regHas(&op->use, r)) u_list[nu++] = r;
          }
          IrVal u_vals[16];
          for (uint32_t ui = 0; ui < nu && !b.oom; ui++) u_vals[ui] = readVar(&b, bi, u_list[ui]);
          uint8_t tkind = (ib->nsucc == 0) ? IR_END : (ib->nsucc == 1 ? IR_JUMP : IR_BRANCH);
          uint32_t tid = allocInst(&b, bi, op_idx, tkind, IR_T_VOID, flags, 0u);
          if (!b.oom && nu) {
            uint32_t aoff = allocArgs(&b, nu);
            if (!b.oom) {
              ir->insts[tid].arg_off = aoff;
              ir->insts[tid].nargs = (uint16_t)nu;
              for (uint32_t ui = 0; ui < nu; ui++) ir->arg_pool[aoff + ui] = resolveVal(&b, u_vals[ui]);
            }
          }
          if (!b.oom) pushBlkBody(&b, bi, tid);
          has_term = 1;
          break;
        }
      }
      // Collect scalar register uses first (readVar before writing defs!)
      unsigned u_regs[32];
      uint32_t nu = 0;
      for (unsigned r = 0; r < R_COUNT && nu < 32u; r++) {
        if (regHas(&op->use, r)) u_regs[nu++] = r;
      }
      IrVal u_vals[32];
      for (uint32_t ui = 0; ui < nu && !b.oom; ui++) u_vals[ui] = readVar(&b, bi, u_regs[ui]);

      // Count scalar register defs; emit one primary IrInst (+ extra defs for multi-SGPR ops like s_load_dwordx4)
      unsigned d_regs[32];
      uint32_t nd = 0;
      for (unsigned r = 0; r < R_COUNT && nd < 32u; r++) {
        if (regHas(&op->def, r)) d_regs[nd++] = r;
      }
      if (nd == 0u) {
        uint32_t iid = allocInst(&b, bi, op_idx, kind, IR_T_VOID, flags, 0u);
        if (!b.oom && nu) {
          uint32_t aoff = allocArgs(&b, nu);
          if (!b.oom) {
            ir->insts[iid].arg_off = aoff;
            ir->insts[iid].nargs = (uint16_t)nu;
            for (uint32_t ui = 0; ui < nu; ui++) ir->arg_pool[aoff + ui] = resolveVal(&b, u_vals[ui]);
          }
        }
        if (!b.oom) pushBlkBody(&b, bi, iid);
      } else {
        for (uint32_t di = 0; di < nd && !b.oom; di++) {
          uint8_t ty = (d_regs[di] == R_SCC) ? IR_T_BOOL : IR_T_U32;
          uint32_t iid = allocInst(&b, bi, op_idx, kind, ty, flags, (uint16_t)d_regs[di]);
          if (b.oom) break;
          if (di == 0u && nu) {
            uint32_t aoff = allocArgs(&b, nu);
            if (!b.oom) {
              ir->insts[iid].arg_off = aoff;
              ir->insts[iid].nargs = (uint16_t)nu;
              for (uint32_t ui = 0; ui < nu; ui++) ir->arg_pool[aoff + ui] = resolveVal(&b, u_vals[ui]);
            }
          }
          if (!b.oom) {
            pushBlkBody(&b, bi, iid);
            writeVar(&b, bi, d_regs[di], ir->insts[iid].dst);
          }
        }
      }
    }
    if (!has_term && !b.oom) {
      uint8_t tkind = (ib->nsucc == 0) ? IR_END : (ib->nsucc == 1 ? IR_JUMP : IR_BRANCH);
      uint32_t tid = allocInst(&b, bi, UINT32_MAX, tkind, IR_T_VOID, 0u, 0u);
      if (!b.oom) pushBlkBody(&b, bi, tid);
    }
    b.filled[bi] = 1;
  }

  // Seal remaining unsealed blocks (loop headers / irreducible merges) in fixed-point order!
  for (uint32_t i = 0; i < b.n_inc && !b.oom; i++) {
    b.sealed[b.inc_phi[i].blk] = 1;
  }
  for (uint32_t i = 0; i < b.n_inc && !b.oom; i++) {
    uint32_t pid = b.inc_phi[i].inst;
    uint32_t blk = b.inc_phi[i].blk;
    unsigned reg = b.inc_phi[i].reg;
    IrVal res = addPhiOperands(&b, pid, blk, reg);
    if (!b.oom && b.cur_def[(size_t)blk * R_COUNT + reg] == ir->insts[pid].dst) {
      b.cur_def[(size_t)blk * R_COUNT + reg] = res;
    }
  }

  // Final pass: resolve all value-forwarding pointers after trivial Phi folding and flatten per-block lists
  if (!b.oom) {
    for (uint32_t i = 0; i < ir->narg; i++) ir->arg_pool[i] = resolveVal(&b, ir->arg_pool[i]);
    uint32_t total_bi = 0;
    for (uint32_t oi = 0; oi < ir->nrpo; oi++) {
      uint32_t bi = ir->rpo_order[oi];
      for (uint32_t k = 0; k < b.b_nphi[bi]; k++) {
        uint32_t id = b.b_phis[bi][k];
        if (ir->insts[id].dst != IR_VAL_NONE) total_bi++;
      }
      total_bi += b.b_nbody[bi];
    }
    ir->blk_insts = calloc(total_bi ? total_bi : 1u, sizeof *ir->blk_insts);
    if (!ir->blk_insts) { b.oom = 1; goto cleanup; }
    uint32_t cur = 0;
    for (uint32_t oi = 0; oi < ir->nrpo; oi++) {
      uint32_t bi = ir->rpo_order[oi];
      IrBlock *ib = &ir->blocks[bi];
      ib->inst_off = cur;
      ib->first_phi = cur;
      uint32_t pos = 0;
      for (uint32_t k = 0; k < b.b_nphi[bi]; k++) {
        uint32_t id = b.b_phis[bi][k];
        if (ir->insts[id].dst == IR_VAL_NONE) continue; // Skip folded trivial Phi
        ir->insts[id].pos = pos++;
        ir->blk_insts[cur++] = id;
        if (ir->insts[id].kind == IR_PHI) { ib->nphi++; ir->n_phi++; }
      }
      for (uint32_t k = 0; k < b.b_nbody[bi]; k++) {
        uint32_t id = b.b_body[bi][k];
        ir->insts[id].pos = pos++;
        ir->blk_insts[cur++] = id;
      }
      ib->ninst = pos;
    }
    ir->nblk_insts = cur;
  }

cleanup:
  if (b.b_phis) { for (uint32_t i = 0; i < nb; i++) free(b.b_phis[i]); }
  if (b.b_body) { for (uint32_t i = 0; i < nb; i++) free(b.b_body[i]); }
  free(b.b_phis); free(b.b_nphi); free(b.b_cphi);
  free(b.b_body); free(b.b_nbody); free(b.b_cbody);
  free(b.cur_def); free(b.sealed); free(b.filled); free(b.inc_phi); free(b.fwd);
  if (b.oom) { gpucIrFree(ir); return -1; }
  return 0;
}

static int dominatesTree(const int32_t *idom, uint32_t nblock, uint32_t a, uint32_t b) {
  if (a == b) return 1;
  if (a >= nblock || b >= nblock) return 0;
  int32_t cur = (int32_t)b;
  uint32_t steps = 0;
  while (cur >= 0 && (uint32_t)cur < nblock && steps <= nblock) {
    if ((uint32_t)cur == a) return 1;
    int32_t nxt = idom[cur];
    if (nxt == cur) break;
    cur = nxt;
    steps++;
  }
  return 0;
}

static int isTermKind(uint8_t k) { return k == IR_JUMP || k == IR_BRANCH || k == IR_END; }

int gpucIrVerify(const GpucIr *ir, char *err, size_t err_sz) {
  if (!ir || !ir->blocks || !ir->rpo_order || ir->nblock == 0 || ir->nrpo == 0 || ir->nrpo > ir->nblock) {
    snprintf(err, err_sz, "ir_verify: empty/invalid IR header");
    return -1;
  }
  if (ir->rpo_order[0] != 0u) {
    snprintf(err, err_sz, "ir_verify: rpo_order[0]=%u must be entry block 0", ir->rpo_order[0]);
    return -1;
  }
  uint8_t *seen_blk = calloc(ir->nblock, 1);
  uint32_t *succ_in_deg = calloc(ir->nblock, sizeof *succ_in_deg);
  int32_t *v_rpo = malloc((size_t)ir->nblock * sizeof *v_rpo);
  uint32_t *dfs_rpo = malloc((size_t)ir->nblock * sizeof *dfs_rpo);
  int32_t *v_idom = malloc((size_t)ir->nblock * sizeof *v_idom);
  uint8_t *seen_val = calloc(ir->nval ? ir->nval : 1u, 1);
  if (!seen_blk || !succ_in_deg || !v_rpo || !dfs_rpo || !v_idom || !seen_val) {
    free(seen_blk); free(succ_in_deg); free(v_rpo); free(dfs_rpo); free(v_idom); free(seen_val);
    snprintf(err, err_sz, "ir_verify: oom");
    return -1;
  }
  for (uint32_t i = 0; i < ir->nblock; i++) { v_rpo[i] = -1; v_idom[i] = -1; }
  int rc = 0;

  // Pass 0: Validate RPO order, block slices (inst_off/ninst, pred_off/npred, succ).
  for (uint32_t oi = 0; oi < ir->nrpo && !rc; oi++) {
    uint32_t bi = ir->rpo_order[oi];
    if (bi >= ir->nblock || !ir->blocks[bi].reachable) {
      snprintf(err, err_sz, "ir_verify: rpo[%u]=%u out of range/unreachable", oi, bi);
      rc = -1; break;
    }
    if (seen_blk[bi]) {
      snprintf(err, err_sz, "ir_verify: duplicate block %u in rpo_order", bi);
      rc = -1; break;
    }
    seen_blk[bi] = 1;
    const IrBlock *ib = &ir->blocks[bi];
    if (ib->nsucc > 2u) {
      snprintf(err, err_sz, "ir_verify: block %u nsucc=%u > 2", bi, ib->nsucc);
      rc = -1; break;
    }
    for (uint8_t s = 0; s < ib->nsucc; s++) {
      if (ib->succ[s] < 0 || (uint32_t)ib->succ[s] >= ir->nblock || !ir->blocks[ib->succ[s]].reachable) {
        snprintf(err, err_sz, "ir_verify: block %u bad succ[%u]=%d", bi, s, ib->succ[s]);
        rc = -1; break;
      }
      succ_in_deg[ib->succ[s]]++;
    }
    if (rc) break;
    if (ib->npred > 0u && (!ir->pred_pool || (uint64_t)ib->pred_off + ib->npred > ir->npred_pool)) {
      snprintf(err, err_sz, "ir_verify: block %u pred slice [%u+%u) OOB (npred_pool=%u)", bi, ib->pred_off, ib->npred, ir->npred_pool);
      rc = -1; break;
    }
    for (uint32_t p = 0; p < ib->npred; p++) {
      int32_t pr = ir->pred_pool[ib->pred_off + p];
      if (pr < 0 || (uint32_t)pr >= ir->nblock || !ir->blocks[pr].reachable) {
        snprintf(err, err_sz, "ir_verify: block %u bad pred[%u]=%d", bi, p, pr);
        rc = -1; break;
      }
    }
    if (rc) break;
    if (ib->ninst == 0u) {
      snprintf(err, err_sz, "ir_verify: block %u has 0 instructions", bi);
      rc = -1; break;
    }
    if (!ir->blk_insts || !ir->insts || (uint64_t)ib->inst_off + ib->ninst > ir->nblk_insts) {
      snprintf(err, err_sz, "ir_verify: block %u inst slice [%u+%u) OOB (nblk_insts=%u)", bi, ib->inst_off, ib->ninst, ir->nblk_insts);
      rc = -1; break;
    }
  }

  // Pass 0b: Enforce exact pred <-> succ edge multiset agreement and derive true entry-reachable RPO via DFS from block 0!
  if (!rc) {
    for (uint32_t oi = 0; oi < ir->nrpo && !rc; oi++) {
      uint32_t u = ir->rpo_order[oi];
      const IrBlock *bu = &ir->blocks[u];
      if (bu->npred != succ_in_deg[u]) {
        snprintf(err, err_sz, "ir_verify: block %u pred/succ in-degree mismatch (npred=%u vs succ_in=%u)", u, bu->npred, succ_in_deg[u]);
        rc = -1; break;
      }
      for (uint8_t s = 0; s < bu->nsucc; s++) {
        uint32_t v = (uint32_t)bu->succ[s];
        if (!seen_blk[v]) {
          snprintf(err, err_sz, "ir_verify: block %u succ %u missing from rpo_order", u, v);
          rc = -1; break;
        }
        uint32_t sc = 0, pc = 0;
        for (uint8_t s2 = 0; s2 < bu->nsucc; s2++) if ((uint32_t)bu->succ[s2] == v) sc++;
        const IrBlock *bv = &ir->blocks[v];
        for (uint32_t p = 0; p < bv->npred; p++) if ((uint32_t)ir->pred_pool[bv->pred_off + p] == u) pc++;
        if (sc != pc) {
          snprintf(err, err_sz, "ir_verify: pred/succ edge mismatch (%u->%u: succ_cnt=%u pred_cnt=%u)", u, v, sc, pc);
          rc = -1; break;
        }
      }
    }
  }
  uint32_t dfs_n = 0;
  if (!rc) {
    uint8_t *vis = calloc(ir->nblock, 1);
    uint32_t *stk_b = malloc((size_t)ir->nblock * sizeof *stk_b);
    uint8_t *stk_s = calloc(ir->nblock, 1);
    uint32_t *post_o = malloc((size_t)ir->nblock * sizeof *post_o);
    if (!vis || !stk_b || !stk_s || !post_o) {
      free(vis); free(stk_b); free(stk_s); free(post_o);
      free(seen_blk); free(succ_in_deg); free(v_rpo); free(dfs_rpo); free(v_idom); free(seen_val);
      snprintf(err, err_sz, "ir_verify: oom");
      return -1;
    }
    uint32_t top = 0, np = 0;
    vis[0] = 1; stk_b[top] = 0; stk_s[top] = 0; top++;
    while (top > 0u) {
      uint32_t u = stk_b[top - 1u];
      uint8_t si = stk_s[top - 1u]++;
      const IrBlock *bu = &ir->blocks[u];
      if (si < bu->nsucc) {
        uint32_t v = (uint32_t)bu->succ[si];
        if (!vis[v]) { vis[v] = 1; stk_b[top] = v; stk_s[top] = 0; top++; }
      } else {
        post_o[np++] = u;
        top--;
      }
    }
    if (np != ir->nrpo) {
      snprintf(err, err_sz, "ir_verify: entry-reachable count %u != nrpo %u", np, ir->nrpo);
      rc = -1;
    } else {
      dfs_n = np;
      for (uint32_t i = 0; i < np; i++) {
        uint32_t bi = post_o[np - 1u - i];
        dfs_rpo[i] = bi;
        v_rpo[bi] = (int32_t)i;
      }
    }
    free(vis); free(stk_b); free(stk_s); free(post_o);
  }

  // Cooper-Harvey-Kennedy dominator tree over validated DFS-derived RPO graph (reducible + irreducible!)
  if (!rc) {
    v_idom[0] = 0;
    for (int chg = 1; chg;) {
      chg = 0;
      for (uint32_t oi = 1; oi < dfs_n; oi++) {
        uint32_t bi = dfs_rpo[oi];
        const IrBlock *ib = &ir->blocks[bi];
        int32_t d = -1;
        for (uint32_t p = 0; p < ib->npred; p++) {
          int32_t x = ir->pred_pool[ib->pred_off + p];
          if (v_idom[x] < 0) continue;
          if (d < 0) { d = x; continue; }
          uint32_t steps = 0;
          while (x != d && steps <= ir->nblock) {
            while (v_rpo[x] > v_rpo[d] && steps <= ir->nblock) { x = v_idom[x]; steps++; }
            while (v_rpo[d] > v_rpo[x] && steps <= ir->nblock) { d = v_idom[d]; steps++; }
          }
          if (x != d) { rc = -1; snprintf(err, err_sz, "ir_verify: dominator intersect failed"); break; }
        }
        if (rc) break;
        if (d != v_idom[bi]) { v_idom[bi] = d; chg = 1; }
      }
      if (rc) break;
    }
  }

  for (uint32_t oi = 0; oi < ir->nrpo && !rc; oi++) {
    uint32_t bi = ir->rpo_order[oi];
    const IrBlock *ib = &ir->blocks[bi];

    int seen_non_phi = 0;
    for (uint32_t k = 0; k < ib->ninst && !rc; k++) {
      uint32_t iid = ir->blk_insts[ib->inst_off + k];
      if (iid >= ir->ninst) {
        snprintf(err, err_sz, "ir_verify: block %u inst[%u]=%u OOB", bi, k, iid);
        rc = -1; break;
      }
      const IrInst *in = &ir->insts[iid];
      if (in->block != bi || in->pos != k) {
        snprintf(err, err_sz, "ir_verify: inst %u block/pos mismatch (%u/%u vs %u/%u)", iid, in->block, in->pos, bi, k);
        rc = -1; break;
      }
      // Check 1: Terminator placement
      int term = isTermKind(in->kind);
      if (term && k + 1u != ib->ninst) {
        snprintf(err, err_sz, "ir_verify: mid-block terminator inst %u in block %u", iid, bi);
        rc = -1; break;
      }
      if (!term && k + 1u == ib->ninst) {
        snprintf(err, err_sz, "ir_verify: block %u missing terminator (last kind=%u)", bi, in->kind);
        rc = -1; break;
      }
      if (term) {
        if ((in->kind == IR_END && ib->nsucc != 0) || (in->kind == IR_JUMP && ib->nsucc != 1) || (in->kind == IR_BRANCH && ib->nsucc != 2)) {
          snprintf(err, err_sz, "ir_verify: block %u term kind=%u mismatches nsucc=%u", bi, in->kind, ib->nsucc);
          rc = -1; break;
        }
        if (in->type != IR_T_VOID || in->dst != IR_VAL_NONE) {
          snprintf(err, err_sz, "ir_verify: terminator inst %u must be VOID", iid);
          rc = -1; break;
        }
      }
      // Check 2: Phi placement & arity
      if (in->kind == IR_PHI) {
        if (seen_non_phi) {
          snprintf(err, err_sz, "ir_verify: phi inst %u after non-phi in block %u", iid, bi);
          rc = -1; break;
        }
        if (in->nargs != ib->npred) {
          snprintf(err, err_sz, "ir_verify: phi inst %u nargs=%u != npred=%u in block %u", iid, in->nargs, ib->npred, bi);
          rc = -1; break;
        }
      } else if (in->kind != IR_PARAM) {
        seen_non_phi = 1;
      }
      // Check 3: Single unique def
      if (in->dst != IR_VAL_NONE) {
        if (!ir->def_inst || in->dst >= ir->nval || ir->def_inst[in->dst] != iid) {
          snprintf(err, err_sz, "ir_verify: bad def_inst for val %u at inst %u", in->dst, iid);
          rc = -1; break;
        }
        if (seen_val[in->dst]) {
          snprintf(err, err_sz, "ir_verify: duplicate def of val %u", in->dst);
          rc = -1; break;
        }
        seen_val[in->dst] = 1;
      }
      // Check 4: Operand validity & SSA dominance (enforced on BOTH reducible and irreducible CFGs!)
      if (in->nargs > 0u && (!ir->arg_pool || (uint64_t)in->arg_off + in->nargs > ir->narg)) {
        snprintf(err, err_sz, "ir_verify: inst %u arg_pool OOB", iid);
        rc = -1; break;
      }
      if (in->kind == IR_PHI && in->nargs > 0u && !ir->phi_blk_pool) {
        snprintf(err, err_sz, "ir_verify: phi inst %u missing phi_blk_pool", iid);
        rc = -1; break;
      }
      for (uint32_t a = 0; a < in->nargs; a++) {
        IrVal v = ir->arg_pool[in->arg_off + a];
        if (v == IR_VAL_NONE || v >= ir->nval || !ir->def_inst) {
          snprintf(err, err_sz, "ir_verify: inst %u arg[%u] dangling val %u", iid, a, v);
          rc = -1; break;
        }
        uint32_t di = ir->def_inst[v];
        if (di >= ir->ninst) {
          snprintf(err, err_sz, "ir_verify: inst %u arg[%u] val %u has bad def_inst %u", iid, a, v, di);
          rc = -1; break;
        }
        const IrInst *def = &ir->insts[di];
        if (def->dst != v || def->block >= ir->nblock || !ir->blocks[def->block].reachable) {
          snprintf(err, err_sz, "ir_verify: inst %u arg[%u] val %u points to dead/bad inst %u", iid, a, v, di);
          rc = -1; break;
        }
        if (in->kind == IR_PHI) {
          uint32_t pblk = ir->phi_blk_pool[in->arg_off + a];
          if ((int32_t)pblk != ir->pred_pool[ib->pred_off + a]) {
            snprintf(err, err_sz, "ir_verify: phi inst %u arg[%u] pred %u != expected %d", iid, a, pblk, ir->pred_pool[ib->pred_off + a]);
            rc = -1; break;
          }
          if (!dominatesTree(v_idom, ir->nblock, def->block, pblk)) {
            snprintf(err, err_sz, "ir_verify: phi inst %u arg[%u] val %u (blk %u) does not dominate pred %u", iid, a, v, def->block, pblk);
            rc = -1; break;
          }
        } else {
          if (def->block == bi) {
            if (def->pos >= in->pos) {
              snprintf(err, err_sz, "ir_verify: inst %u (pos %u) uses same-block val %u defined at pos %u", iid, in->pos, v, def->pos);
              rc = -1; break;
            }
          } else if (!dominatesTree(v_idom, ir->nblock, def->block, bi)) {
            snprintf(err, err_sz, "ir_verify: inst %u (blk %u) uses val %u (blk %u) not dominating use", iid, bi, v, def->block);
            rc = -1; break;
          }
        }
      }
    }
  }
  free(seen_blk); free(succ_in_deg); free(v_rpo); free(dfs_rpo); free(v_idom); free(seen_val);
  return rc;
}

static uint64_t fnvMix(uint64_t h, uint64_t x) {
  h ^= x;
  h *= 1099511628211ull;
  return h;
}

uint64_t gpucIrHash(const GpucIr *ir) {
  uint64_t h = 14695981039346656037ull;
  if (!ir) return h;
  h = fnvMix(h, ir->nblock);
  h = fnvMix(h, ir->nrpo);
  for (uint32_t oi = 0; oi < ir->nrpo; oi++) {
    uint32_t bi = ir->rpo_order[oi];
    const IrBlock *ib = &ir->blocks[bi];
    h = fnvMix(h, bi);
    h = fnvMix(h, ib->nsucc);
    for (uint8_t s = 0; s < ib->nsucc; s++) h = fnvMix(h, (uint64_t)(uint32_t)ib->succ[s]);
    h = fnvMix(h, ib->ninst);
    for (uint32_t k = 0; k < ib->ninst; k++) {
      const IrInst *in = &ir->insts[ir->blk_insts[ib->inst_off + k]];
      h = fnvMix(h, ((uint64_t)in->kind << 24) | ((uint64_t)in->type << 16) | in->flags);
      h = fnvMix(h, ((uint64_t)in->reg << 16) | in->nargs);
      h = fnvMix(h, in->dst);
      for (uint32_t a = 0; a < in->nargs; a++) h = fnvMix(h, ir->arg_pool[in->arg_off + a]);
    }
  }
  return h;
}

void gpucIrFree(GpucIr *ir) {
  if (!ir) return;
  free(ir->blocks);
  free(ir->rpo_order);
  free(ir->insts);
  free(ir->def_inst);
  free(ir->arg_pool);
  free(ir->phi_blk_pool);
  free(ir->pred_pool);
  free(ir->blk_insts);
  memset(ir, 0, sizeof *ir);
}
