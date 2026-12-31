// gpuc2 IR lifecycle helpers, 6-invariant SSA/CFG/dominance verifier, and deterministic hash.
#include "v2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int v2GrowU32(uint32_t **p, uint32_t *cap, uint32_t need) {
  if (need <= *cap) return 1;
  uint32_t nc = *cap ? *cap * 2u : 16u;
  while (nc < need) nc *= 2u;
  uint32_t *np = (uint32_t *)realloc(*p, (size_t)nc * sizeof *np);
  if (!np) return 0;
  *p = np;
  *cap = nc;
  return 1;
}

void v2FuncInit(V2Func *fn, const C *c) {
  memset(fn, 0, sizeof *fn);
  fn->c = c;
  fn->wave64 = c ? c->wave64 : 0;
  bddInit(&fn->bdd);
  if (fn->bdd.oom) fn->oom = 1;
  // Provenance entry 0 = UNKNOWN
  v2AddProv(fn, (V2Prov){ .kind = V2_PROV_UNKNOWN, .dyn_val = V2_VAL_NONE });
}

void v2FuncFree(V2Func *fn) {
  if (!fn) return;
  for (uint32_t b = 0; b < fn->nblock; b++) {
    free(fn->blocks[b].preds);
    free(fn->blocks[b].phis);
    free(fn->blocks[b].insts);
  }
  free(fn->blocks);
  free(fn->rpo);
  free(fn->insts);
  free(fn->def_inst);
  free(fn->val_bdd);
  free(fn->val_demand);
  free(fn->val_prov);
  free(fn->use_cnt);
  free(fn->args);
  free(fn->phi_blks);
  free(fn->provs);
  bddFree(&fn->bdd);
  memset(fn, 0, sizeof *fn);
}

static V2Val v2AllocVal(V2Func *fn, uint32_t def_id) {
  if (fn->nval >= fn->cap_val) {
    uint32_t nc = fn->cap_val ? fn->cap_val * 2u : 256u;
    uint32_t *nd = (uint32_t *)realloc(fn->def_inst, (size_t)nc * sizeof *nd);
    BddId    *nb = (BddId *)realloc(fn->val_bdd, (size_t)nc * sizeof *nb);
    uint32_t *np = (uint32_t *)realloc(fn->val_prov, (size_t)nc * sizeof *np);
    uint32_t *nu = (uint32_t *)realloc(fn->use_cnt, (size_t)nc * sizeof *nu);
    if (!nd || !nb || !np || !nu) {
      if (nd) fn->def_inst = nd;
      if (nb) fn->val_bdd = nb;
      if (np) fn->val_prov = np;
      if (nu) fn->use_cnt = nu;
      fn->oom = 1;
      return V2_VAL_NONE;
    }
    fn->def_inst = nd;
    fn->val_bdd  = nb;
    fn->val_prov = np;
    fn->use_cnt  = nu;
    fn->cap_val  = nc;
  }
  V2Val v = fn->nval++;
  fn->def_inst[v] = def_id;
  fn->val_bdd[v]  = BDD_NONE;
  fn->val_prov[v] = 0u;
  fn->use_cnt[v]  = 0u;
  return v;
}

static uint32_t v2AllocArgs(V2Func *fn, uint32_t n) {
  if (!n) return 0u;
  if (fn->narg + n > fn->cap_arg) {
    uint32_t nc = fn->cap_arg ? fn->cap_arg * 2u : 512u;
    while (nc < fn->narg + n) nc *= 2u;
    V2Val    *na = (V2Val *)realloc(fn->args, (size_t)nc * sizeof *na);
    uint32_t *nb = (uint32_t *)realloc(fn->phi_blks, (size_t)nc * sizeof *nb);
    if (!na || !nb) {
      if (na) fn->args = na;
      if (nb) fn->phi_blks = nb;
      fn->oom = 1;
      return 0u;
    }
    fn->args     = na;
    fn->phi_blks = nb;
    fn->cap_arg  = nc;
  }
  uint32_t off = fn->narg;
  fn->narg += n;
  return off;
}

static uint32_t v2AllocInstRaw(V2Func *fn, uint32_t blk, uint32_t src_op, V2Kind kind,
                               V2Type type, uint16_t flags, uint16_t reg) {
  if (fn->ninst >= fn->cap_inst) {
    uint32_t nc = fn->cap_inst ? fn->cap_inst * 2u : 256u;
    V2Inst *ni = (V2Inst *)realloc(fn->insts, (size_t)nc * sizeof *ni);
    if (!ni) { fn->oom = 1; return UINT32_MAX; }
    fn->insts = ni;
    fn->cap_inst = nc;
  }
  uint32_t id = fn->ninst++;
  V2Inst *in = &fn->insts[id];
  memset(in, 0, sizeof *in);
  in->id = id;
  in->block = blk;
  in->src_op = src_op;
  in->kind = (uint8_t)kind;
  in->type = (uint8_t)type;
  in->flags = flags;
  in->reg = reg;
  in->dst = (type != V2_T_VOID) ? v2AllocVal(fn, id) : V2_VAL_NONE;
  return id;
}

uint32_t v2EmitInst(V2Func *fn, uint32_t blk, uint32_t src_op, V2Kind kind, V2Type type,
                    uint16_t flags, uint16_t reg, const V2Val *args, uint8_t nargs) {
  uint32_t id = v2AllocInstRaw(fn, blk, src_op, kind, type, flags, reg);
  if (id == UINT32_MAX || fn->oom) return UINT32_MAX;
  uint32_t off = v2AllocArgs(fn, nargs);
  if (fn->oom) return UINT32_MAX;
  V2Inst *in = &fn->insts[id];
  in->arg_off = off;
  in->nargs = nargs;
  for (uint8_t k = 0; k < nargs; k++) {
    fn->args[off + k] = args[k];
    fn->phi_blks[off + k] = UINT32_MAX;
  }
  V2Block *bk = &fn->blocks[blk];
  if (!v2GrowU32(&bk->insts, &bk->cap_inst, bk->ninst + 1u)) { fn->oom = 1; return UINT32_MAX; }
  // If emitting a synthetic non-terminator (e.g. lazy entry PARAM/CONST) into a block that already
  // ends in a terminator, insert immediately before the terminator to preserve block invariant!
  if (bk->ninst > 0u && kind != V2_OP_JUMP && kind != V2_OP_BRANCH && kind != V2_OP_END) {
    uint8_t lk = fn->insts[bk->insts[bk->ninst - 1u]].kind;
    if (lk == V2_OP_JUMP || lk == V2_OP_BRANCH || lk == V2_OP_END) {
      uint32_t term_id = bk->insts[bk->ninst - 1u];
      bk->insts[bk->ninst - 1u] = id;
      bk->insts[bk->ninst++] = term_id;
      return id;
    }
  }
  bk->insts[bk->ninst++] = id;
  return id;
}

uint32_t v2EmitPhi(V2Func *fn, uint32_t blk, V2Type type, uint16_t reg,
                   const V2Val *args, const uint32_t *preds, uint32_t npred) {
  if (npred > 65535u) { fn->oom = 1; return UINT32_MAX; }
  uint32_t id = v2AllocInstRaw(fn, blk, UINT32_MAX, V2_OP_PHI, type, 0u, reg);
  if (id == UINT32_MAX || fn->oom) return UINT32_MAX;
  uint32_t off = v2AllocArgs(fn, npred);
  if (fn->oom) return UINT32_MAX;
  V2Inst *in = &fn->insts[id];
  in->arg_off = off;
  in->nargs = (uint16_t)npred;
  for (uint32_t k = 0; k < npred; k++) {
    fn->args[off + k] = args ? args[k] : V2_VAL_NONE;
    fn->phi_blks[off + k] = preds ? preds[k] : UINT32_MAX;
  }
  V2Block *bk = &fn->blocks[blk];
  if (!v2GrowU32(&bk->phis, &bk->cap_phi, bk->nphi + 1u)) { fn->oom = 1; return UINT32_MAX; }
  bk->phis[bk->nphi++] = id;
  return id;
}

V2Val v2ConstU32(V2Func *fn, uint32_t blk, uint32_t v) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, V2_OP_CONST, V2_T_U32, V2_F_UNIFORM_OP, 0u, NULL, 0u);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].uni = V2_UNI_CONST;
  fn->insts[id].imm64 = v;
  return fn->insts[id].dst;
}

V2Val v2ConstU64(V2Func *fn, uint32_t blk, uint64_t v) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, V2_OP_CONST, V2_T_U64, V2_F_UNIFORM_OP, 0u, NULL, 0u);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].uni = V2_UNI_CONST;
  fn->insts[id].imm64 = v;
  return fn->insts[id].dst;
}

V2Val v2ConstBool(V2Func *fn, uint32_t blk, bool v) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, V2_OP_CONST, V2_T_BOOL, V2_F_UNIFORM_OP, 0u, NULL, 0u);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].uni = V2_UNI_CONST;
  fn->insts[id].imm64 = v ? 1ull : 0ull;
  V2Val dst = fn->insts[id].dst;
  if (dst != V2_VAL_NONE) fn->val_bdd[dst] = v ? BDD_TRUE : BDD_FALSE;
  return dst;
}

uint32_t v2AddProv(V2Func *fn, V2Prov p) {
  if (fn->nprov >= fn->cap_prov) {
    uint32_t nc = fn->cap_prov ? fn->cap_prov * 2u : 64u;
    V2Prov *np = (V2Prov *)realloc(fn->provs, (size_t)nc * sizeof *np);
    if (!np) { fn->oom = 1; return 0u; }
    fn->provs = np;
    fn->cap_prov = nc;
  }
  uint32_t id = fn->nprov++;
  fn->provs[id] = p;
  return id;
}

int v2AppendArg(V2Func *fn, uint32_t inst_id, V2Val v) {
  if (inst_id >= fn->ninst || fn->oom) return 0;
  uint32_t old_n = fn->insts[inst_id].nargs;
  uint32_t old_off = fn->insts[inst_id].arg_off;
  uint32_t new_off = v2AllocArgs(fn, old_n + 1u);
  if (fn->oom) return 0;
  for (uint32_t k = 0; k < old_n; k++) {
    fn->args[new_off + k] = fn->args[old_off + k];
    fn->phi_blks[new_off + k] = fn->phi_blks[old_off + k];
  }
  fn->args[new_off + old_n] = v;
  fn->phi_blks[new_off + old_n] = UINT32_MAX;
  fn->insts[inst_id].arg_off = new_off;
  fn->insts[inst_id].nargs = (uint16_t)(old_n + 1u);
  return 1;
}

void v2ComputeUseCounts(V2Func *fn) {
  if (!fn->use_cnt) return;
  memset(fn->use_cnt, 0, (size_t)fn->nval * sizeof *fn->use_cnt);
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable) continue;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v < fn->nval) fn->use_cnt[v]++;
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v < fn->nval) fn->use_cnt[v]++;
      }
    }
  }
}

int v2Dominates(const V2Func *fn, uint32_t a, uint32_t b) {
  if (a >= fn->nblock || b >= fn->nblock) return 0;
  if (!fn->blocks[a].reachable || !fn->blocks[b].reachable) return 0;
  int32_t cur = (int32_t)b;
  uint32_t guard = fn->nblock + 1u;
  while (cur >= 0 && guard--) {
    if ((uint32_t)cur == a) return 1;
    int32_t next = fn->blocks[cur].idom;
    if (next == cur) break;
    cur = next;
  }
  return 0;
}

uint32_t v2DomLca(const V2Func *fn, uint32_t a, uint32_t b) {
  if (a >= fn->nblock || b >= fn->nblock) return 0u;
  uint32_t guard = fn->nblock * 2u + 2u;
  while (a != b && guard--) {
    int32_t ra = fn->blocks[a].rpo, rb = fn->blocks[b].rpo;
    if (ra > rb) {
      int32_t pa = fn->blocks[a].idom;
      if (pa < 0 || (uint32_t)pa == a) return 0u;
      a = (uint32_t)pa;
    } else if (rb > ra) {
      int32_t pb = fn->blocks[b].idom;
      if (pb < 0 || (uint32_t)pb == b) return 0u;
      b = (uint32_t)pb;
    } else {
      return 0u;
    }
  }
  return a;
}

static int v2IsTerminator(uint8_t kind) {
  return kind == V2_OP_JUMP || kind == V2_OP_BRANCH || kind == V2_OP_END;
}

int gpuc2Verify(const V2Func *fn, char *err, size_t err_sz) {
  if (!fn || fn->oom) {
    snprintf(err, err_sz, "v2: null or oom function");
    return 1;
  }
  if (fn->nblock == 0u || !fn->blocks[0].reachable) {
    snprintf(err, err_sz, "v2: empty CFG or unreachable entry block 0");
    return 2;
  }
  // Map every live instruction id -> ordinal within its block for intra-block dominance checks
  uint32_t *ord = (uint32_t *)malloc((size_t)(fn->ninst ? fn->ninst : 1u) * sizeof *ord);
  if (!ord) { snprintf(err, err_sz, "v2: verify oom"); return 3; }
  memset(ord, 0xff, (size_t)(fn->ninst ? fn->ninst : 1u) * sizeof *ord);

  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable) continue;
    uint32_t pos = 0u;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      uint32_t id = bk->phis[k];
      if (id >= fn->ninst) { snprintf(err, err_sz, "v2: b%u phi id %u oob", b, id); free(ord); return 4; }
      const V2Inst *in = &fn->insts[id];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind != V2_OP_PHI || in->block != b) {
        snprintf(err, err_sz, "v2: b%u non-phi in phi list (id=%u)", b, id);
        free(ord); return 5;
      }
      if (in->nargs != bk->npred) {
        snprintf(err, err_sz, "v2: b%u phi %u nargs=%u != npred=%u", b, id, in->nargs, bk->npred);
        free(ord); return 6;
      }
      ord[id] = pos++;
    }
    int saw_term = 0;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      uint32_t id = bk->insts[k];
      if (id >= fn->ninst) { snprintf(err, err_sz, "v2: b%u inst id %u oob", b, id); free(ord); return 7; }
      const V2Inst *in = &fn->insts[id];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_PHI) {
        snprintf(err, err_sz, "v2: b%u phi %u inside body", b, id);
        free(ord); return 8;
      }
      if (in->block != b) {
        snprintf(err, err_sz, "v2: b%u inst %u wrong block %u", b, id, in->block);
        free(ord); return 9;
      }
      if (saw_term) {
        snprintf(err, err_sz, "v2: b%u inst %u after terminator", b, id);
        free(ord); return 10;
      }
      if (v2IsTerminator(in->kind)) saw_term = 1;
      ord[id] = pos++;
    }
    if (!saw_term) {
      snprintf(err, err_sz, "v2: b%u missing terminator", b);
      free(ord); return 11;
    }
  }

  // Strict SSA dominance + PSEL type invariant
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable) continue;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        uint32_t pb = fn->phi_blks[in->arg_off + a];
        if (v >= fn->nval) { snprintf(err, err_sz, "v2: b%u phi %u bad arg %u", b, in->id, v); free(ord); return 12; }
        uint32_t di = fn->def_inst[v];
        if (di >= fn->ninst || (fn->insts[di].flags & V2_F_DEAD)) {
          snprintf(err, err_sz, "v2: b%u phi %u dead/missing def for v%u", b, in->id, v);
          free(ord); return 13;
        }
        uint32_t db = fn->insts[di].block;
        if (!v2Dominates(fn, db, pb)) {
          snprintf(err, err_sz, "v2: b%u phi %u arg v%u (def b%u) does not dominate pred b%u", b, in->id, v, db, pb);
          free(ord); return 14;
        }
      }
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      if (in->kind == V2_OP_PSEL) {
        if (in->nargs != 3u) { snprintf(err, err_sz, "v2: psel %u nargs=%u", in->id, in->nargs); free(ord); return 15; }
        V2Val pv = fn->args[in->arg_off];
        if (pv >= fn->nval || fn->insts[fn->def_inst[pv]].type != V2_T_BOOL) {
          snprintf(err, err_sz, "v2: psel %u predicate v%u not BOOL", in->id, pv);
          free(ord); return 16;
        }
      }
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v >= fn->nval) { snprintf(err, err_sz, "v2: b%u inst %u bad arg %u", b, in->id, v); free(ord); return 17; }
        uint32_t di = fn->def_inst[v];
        if (di >= fn->ninst || (fn->insts[di].flags & V2_F_DEAD)) {
          snprintf(err, err_sz, "v2: b%u inst %u dead/missing def for v%u", b, in->id, v);
          free(ord); return 18;
        }
        uint32_t db = fn->insts[di].block;
        if (db == b) {
          if (ord[di] >= ord[in->id]) {
            snprintf(err, err_sz, "v2: b%u inst %u uses later intra-block def %u", b, in->id, di);
            free(ord); return 19;
          }
        } else if (!v2Dominates(fn, db, b)) {
          snprintf(err, err_sz, "v2: b%u inst %u use v%u (def b%u) not dominating", b, in->id, v, db);
          free(ord); return 20;
        }
      }
    }
  }
  free(ord);
  return 0;
}

static inline uint64_t fnvMix(uint64_t h, uint64_t x) {
  h ^= x;
  return h * 1099511628211ull;
}

uint64_t gpuc2Hash(const V2Func *fn) {
  uint64_t h = 14695981039346656037ull;
  h = fnvMix(h, fn->nblock);
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable) continue;
    h = fnvMix(h, b);
    h = fnvMix(h, bk->nsucc);
    for (uint8_t s = 0; s < bk->nsucc; s++) h = fnvMix(h, (uint64_t)(uint32_t)bk->succ[s]);
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *in = &fn->insts[bk->phis[k]];
      if (in->flags & V2_F_DEAD) continue;
      h = fnvMix(h, ((uint64_t)in->kind << 32) | ((uint64_t)in->type << 24) | in->nargs);
      for (uint32_t a = 0; a < in->nargs; a++) h = fnvMix(h, fn->args[in->arg_off + a]);
    }
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      h = fnvMix(h, ((uint64_t)in->kind << 32) | ((uint64_t)in->type << 24) | ((uint64_t)in->flags << 8) | in->nargs);
      h = fnvMix(h, ((uint64_t)in->aux0 << 32) | in->aux1);
      h = fnvMix(h, in->imm64);
      for (uint32_t a = 0; a < in->nargs; a++) h = fnvMix(h, fn->args[in->arg_off + a]);
    }
  }
  return h;
}
