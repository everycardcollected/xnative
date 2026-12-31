// Hash-consed Binary Decision Diagram (BDD) engine for gpuc2 EXEC & mask algebra.
// Inspired by WinMac's Bools design: canonical reduced ordered BDDs allow exact algebraic
// elimination of EXEC-mask save/restore/xor diamonds, psel simplification, and pixel WQM proofs.
#include "v2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  BDD_OP_AND  = 1u,
  BDD_OP_OR   = 2u,
  BDD_OP_XOR  = 3u,
  BDD_OP_NOT  = 4u,
  BDD_OP_REST = 5u,
  BDD_OP_SIMP = 6u,
  BDD_OP_EX   = 7u,
};

static inline uint32_t bddHash3(uint32_t a, uint32_t b, uint32_t c) {
  uint32_t h = a * 0x9e3779b1u ^ b * 0x85ebca77u ^ c * 0xc2b2ae3du;
  h ^= h >> 16;
  h *= 0x7feb352du;
  h ^= h >> 15;
  return h;
}

static inline uint32_t bddHash4(uint32_t op, uint32_t a, uint32_t b, uint32_t c) {
  return bddHash3(op ^ (a * 0x27d4eb2du), b, c);
}

void bddInit(BddTab *t) {
  memset(t, 0, sizeof *t);
  t->cap_nodes = 1024u;
  t->nodes = (BddNode *)malloc((size_t)t->cap_nodes * sizeof *t->nodes);
  t->uniq_mask = 2047u;
  t->uniq_head = (uint32_t *)malloc((size_t)(t->uniq_mask + 1u) * sizeof *t->uniq_head);
  t->memo_mask = 32767u;
  t->memo = malloc((size_t)(t->memo_mask + 1u) * sizeof *t->memo);
  if (!t->nodes || !t->uniq_head || !t->memo) {
    t->oom = 1;
    return;
  }
  memset(t->uniq_head, 0xff, (size_t)(t->uniq_mask + 1u) * sizeof *t->uniq_head);
  memset(t->memo, 0, (size_t)(t->memo_mask + 1u) * sizeof *t->memo);
  // Terminals: 0 = FALSE, 1 = TRUE
  t->nodes[BDD_FALSE] = (BddNode){ .var = UINT32_MAX, .lo = 0, .hi = 0, .next = UINT32_MAX };
  t->nodes[BDD_TRUE]  = (BddNode){ .var = UINT32_MAX, .lo = 1, .hi = 1, .next = UINT32_MAX };
  t->nnodes = 2u;
}

void bddFree(BddTab *t) {
  free(t->nodes);
  free(t->uniq_head);
  free(t->vars);
  free(t->memo);
  memset(t, 0, sizeof *t);
}

static void bddRehash(BddTab *t) {
  uint32_t new_cap = (t->uniq_mask + 1u) * 2u;
  uint32_t *nh = (uint32_t *)malloc((size_t)new_cap * sizeof *nh);
  if (!nh) { t->oom = 1; return; }
  uint32_t nmask = new_cap - 1u;
  memset(nh, 0xff, (size_t)new_cap * sizeof *nh);
  for (uint32_t i = 2u; i < t->nnodes; i++) {
    BddNode *nd = &t->nodes[i];
    uint32_t h = bddHash3(nd->var, nd->lo, nd->hi) & nmask;
    nd->next = nh[h];
    nh[h] = i;
  }
  free(t->uniq_head);
  t->uniq_head = nh;
  t->uniq_mask = nmask;
}

// Guard against pathological exponential BDD blowup (cap nodes & per-op step budget -> saturate to opaque)
enum { BDD_MAX_NODES = 1048576u, BDD_STEP_BUDGET = 2048u };

static BddId bddMk(BddTab *t, uint32_t var, BddId lo, BddId hi) {
  if (t->oom || lo == BDD_NONE || hi == BDD_NONE) return BDD_NONE;
  if (lo == hi) return lo;
  uint32_t h = bddHash3(var, lo, hi) & t->uniq_mask;
  for (uint32_t idx = t->uniq_head[h]; idx != UINT32_MAX; idx = t->nodes[idx].next) {
    const BddNode *nd = &t->nodes[idx];
    if (nd->var == var && nd->lo == lo && nd->hi == hi) return idx;
  }
  if (t->nnodes >= BDD_MAX_NODES) return BDD_NONE;
  if (t->nnodes >= t->cap_nodes) {
    uint32_t nc = t->cap_nodes * 2u;
    BddNode *nn = (BddNode *)realloc(t->nodes, (size_t)nc * sizeof *nn);
    if (!nn) { t->oom = 1; return BDD_NONE; }
    t->nodes = nn;
    t->cap_nodes = nc;
  }
  if (t->nnodes * 2u > t->uniq_mask) {
    bddRehash(t);
    if (t->oom) return BDD_NONE;
    h = bddHash3(var, lo, hi) & t->uniq_mask;
  }
  BddId id = t->nnodes++;
  t->nodes[id] = (BddNode){ .var = var, .lo = lo, .hi = hi, .next = t->uniq_head[h] };
  t->uniq_head[h] = id;
  return id;
}

BddId bddNewVar(BddTab *t, BddVarKind kind, V2Val val) {
  if (t->oom) return BDD_NONE;
  if (t->nvars >= t->cap_vars) {
    uint32_t nc = t->cap_vars ? t->cap_vars * 2u : 64u;
    BddVarInfo *nv = (BddVarInfo *)realloc(t->vars, (size_t)nc * sizeof *nv);
    if (!nv) { t->oom = 1; return BDD_NONE; }
    t->vars = nv;
    t->cap_vars = nc;
  }
  uint32_t v = t->nvars++;
  t->vars[v] = (BddVarInfo){ .kind = (uint8_t)kind, .val = val };
  return bddMk(t, v, BDD_FALSE, BDD_TRUE);
}

static inline int bddMemoGet(const BddTab *t, uint32_t op, BddId a, BddId b, BddId *out) {
  uint32_t idx = bddHash4(op, a, b, 0x517cc1b7u) & t->memo_mask;
  if (t->memo[idx].op == op && t->memo[idx].a == a && t->memo[idx].b == b) {
    *out = t->memo[idx].res;
    return 1;
  }
  return 0;
}

static inline void bddMemoPut(BddTab *t, uint32_t op, BddId a, BddId b, BddId res) {
  if (res == BDD_NONE) return;
  uint32_t idx = bddHash4(op, a, b, 0x517cc1b7u) & t->memo_mask;
  t->memo[idx].op = op;
  t->memo[idx].a = a;
  t->memo[idx].b = b;
  t->memo[idx].res = res;
}

static BddId bddNotRec(BddTab *t, BddId a, uint32_t *budget) {
  if (a == BDD_NONE || t->oom) return BDD_NONE;
  if (a == BDD_FALSE) return BDD_TRUE;
  if (a == BDD_TRUE) return BDD_FALSE;
  BddId cached;
  if (bddMemoGet(t, BDD_OP_NOT, a, 0u, &cached)) return cached;
  if (*budget == 0u) return BDD_NONE;
  (*budget)--;
  uint32_t v = t->nodes[a].var;
  BddId lo = bddNotRec(t, t->nodes[a].lo, budget);
  if (lo == BDD_NONE) return BDD_NONE;
  BddId hi = bddNotRec(t, t->nodes[a].hi, budget);
  if (hi == BDD_NONE) return BDD_NONE;
  BddId r = bddMk(t, v, lo, hi);
  bddMemoPut(t, BDD_OP_NOT, a, 0u, r);
  return r;
}

BddId bddNot(BddTab *t, BddId a) {
  uint32_t budget = BDD_STEP_BUDGET;
  return bddNotRec(t, a, &budget);
}

static BddId bddApplyRec(BddTab *t, uint32_t op, BddId a, BddId b, uint32_t *budget) {
  if (a == BDD_NONE || b == BDD_NONE || t->oom) return BDD_NONE;
  // Terminal short-circuits
  if (op == BDD_OP_AND) {
    if (a == BDD_FALSE || b == BDD_FALSE) return BDD_FALSE;
    if (a == BDD_TRUE) return b;
    if (b == BDD_TRUE) return a;
    if (a == b) return a;
    if (a > b) { BddId tmp = a; a = b; b = tmp; }
  } else if (op == BDD_OP_OR) {
    if (a == BDD_TRUE || b == BDD_TRUE) return BDD_TRUE;
    if (a == BDD_FALSE) return b;
    if (b == BDD_FALSE) return a;
    if (a == b) return a;
    if (a > b) { BddId tmp = a; a = b; b = tmp; }
  } else if (op == BDD_OP_XOR) {
    if (a == BDD_FALSE) return b;
    if (b == BDD_FALSE) return a;
    if (a == BDD_TRUE) return bddNotRec(t, b, budget);
    if (b == BDD_TRUE) return bddNotRec(t, a, budget);
    if (a == b) return BDD_FALSE;
    if (a > b) { BddId tmp = a; a = b; b = tmp; }
  }
  BddId cached;
  if (bddMemoGet(t, op, a, b, &cached)) return cached;
  if (*budget == 0u) return BDD_NONE;
  (*budget)--;
  uint32_t va = t->nodes[a].var;
  uint32_t vb = t->nodes[b].var;
  uint32_t v = va < vb ? va : vb;
  BddId alo = (va == v) ? t->nodes[a].lo : a;
  BddId ahi = (va == v) ? t->nodes[a].hi : a;
  BddId blo = (vb == v) ? t->nodes[b].lo : b;
  BddId bhi = (vb == v) ? t->nodes[b].hi : b;
  BddId lo = bddApplyRec(t, op, alo, blo, budget);
  if (lo == BDD_NONE) return BDD_NONE;
  BddId hi = bddApplyRec(t, op, ahi, bhi, budget);
  if (hi == BDD_NONE) return BDD_NONE;
  BddId r = bddMk(t, v, lo, hi);
  bddMemoPut(t, op, a, b, r);
  return r;
}

BddId bddAnd(BddTab *t, BddId a, BddId b) { uint32_t bg = BDD_STEP_BUDGET; return bddApplyRec(t, BDD_OP_AND, a, b, &bg); }
BddId bddOr(BddTab *t, BddId a, BddId b)  { uint32_t bg = BDD_STEP_BUDGET; return bddApplyRec(t, BDD_OP_OR, a, b, &bg); }
BddId bddXor(BddTab *t, BddId a, BddId b) { uint32_t bg = BDD_STEP_BUDGET; return bddApplyRec(t, BDD_OP_XOR, a, b, &bg); }
BddId bddAndNot(BddTab *t, BddId a, BddId b) { return bddAnd(t, a, bddNot(t, b)); }

BddId bddRestrict(BddTab *t, BddId f, uint32_t var, int val) {
  if (f == BDD_NONE || t->oom) return BDD_NONE;
  if (f <= BDD_TRUE) return f;
  uint32_t fv = t->nodes[f].var;
  if (fv > var) return f;
  if (fv == var) return val ? t->nodes[f].hi : t->nodes[f].lo;
  uint32_t key_b = (var << 1) | (uint32_t)(val ? 1u : 0u);
  BddId cached;
  if (bddMemoGet(t, BDD_OP_REST, f, key_b, &cached)) return cached;
  BddId lo = bddRestrict(t, t->nodes[f].lo, var, val);
  BddId hi = bddRestrict(t, t->nodes[f].hi, var, val);
  BddId r = bddMk(t, fv, lo, hi);
  bddMemoPut(t, BDD_OP_REST, f, key_b, r);
  return r;
}

// Generalized cofactor (Coudert-Madre restrict): returns smallest BDD equal to f wherever ctx is true.
BddId bddSimplify(BddTab *t, BddId f, BddId ctx) {
  if (f == BDD_NONE || ctx == BDD_NONE || t->oom) return f;
  if (ctx == BDD_FALSE || f <= BDD_TRUE) return f;
  if (ctx == BDD_TRUE) return f;
  if (f == ctx) return BDD_TRUE;
  BddId cached;
  if (bddMemoGet(t, BDD_OP_SIMP, f, ctx, &cached)) return cached;
  uint32_t vf = t->nodes[f].var;
  uint32_t vc = t->nodes[ctx].var;
  BddId r;
  if (vc < vf) {
    BddId c_any = bddOr(t, t->nodes[ctx].lo, t->nodes[ctx].hi);
    r = bddSimplify(t, f, c_any);
  } else if (vf < vc) {
    BddId lo = bddSimplify(t, t->nodes[f].lo, ctx);
    BddId hi = bddSimplify(t, t->nodes[f].hi, ctx);
    r = bddMk(t, vf, lo, hi);
  } else {
    if (t->nodes[ctx].lo == BDD_FALSE) {
      r = bddSimplify(t, t->nodes[f].hi, t->nodes[ctx].hi);
    } else if (t->nodes[ctx].hi == BDD_FALSE) {
      r = bddSimplify(t, t->nodes[f].lo, t->nodes[ctx].lo);
    } else {
      BddId lo = bddSimplify(t, t->nodes[f].lo, t->nodes[ctx].lo);
      BddId hi = bddSimplify(t, t->nodes[f].hi, t->nodes[ctx].hi);
      r = bddMk(t, vf, lo, hi);
    }
  }
  bddMemoPut(t, BDD_OP_SIMP, f, ctx, r);
  return r;
}

bool bddImplies(BddTab *t, BddId a, BddId b) {
  if (a == BDD_NONE || b == BDD_NONE) return false;
  if (a == BDD_FALSE || b == BDD_TRUE) return true;
  if (a == b) return true;
  return bddAndNot(t, a, b) == BDD_FALSE;
}

bool bddDisjoint(BddTab *t, BddId a, BddId b) {
  if (a == BDD_NONE || b == BDD_NONE) return false;
  if (a == BDD_FALSE || b == BDD_FALSE) return true;
  return bddAnd(t, a, b) == BDD_FALSE;
}

static BddId bddExistsGeRec(BddTab *t, BddId f, const uint32_t *var_rpo, uint32_t min_rpo, uint32_t *budget) {
  if (f == BDD_NONE || t->oom) return BDD_NONE;
  if (f <= BDD_TRUE) return f;
  BddId cached;
  if (bddMemoGet(t, BDD_OP_EX, f, min_rpo, &cached)) return cached;
  if (*budget == 0u) return BDD_NONE;
  (*budget)--;
  uint32_t v = t->nodes[f].var;
  BddId lo = bddExistsGeRec(t, t->nodes[f].lo, var_rpo, min_rpo, budget);
  if (lo == BDD_NONE) return BDD_NONE;
  BddId hi = bddExistsGeRec(t, t->nodes[f].hi, var_rpo, min_rpo, budget);
  if (hi == BDD_NONE) return BDD_NONE;
  BddId r;
  if (v < t->nvars && var_rpo[v] >= min_rpo) {
    r = bddApplyRec(t, BDD_OP_OR, lo, hi, budget);
  } else {
    r = bddMk(t, v, lo, hi);
  }
  bddMemoPut(t, BDD_OP_EX, f, min_rpo, r);
  return r;
}

BddId bddExistsGe(BddTab *t, BddId f, const uint32_t *var_rpo, uint32_t min_rpo) {
  if (f == BDD_NONE || f <= BDD_TRUE) return f;
  uint32_t bg = BDD_STEP_BUDGET;
  BddId r = bddExistsGeRec(t, f, var_rpo, min_rpo, &bg);
  return (r == BDD_NONE) ? BDD_TRUE : r;
}

// Sound monotone widening: keeps the top `max_depth` outer BDD decisions (preserving outer EXEC masks
// like v14_ & v110_ & v552_) and weakens any deeper non-FALSE subtree to BDD_TRUE!
// Invariant: f => bddWidenDepth(t, f, max_depth) ALWAYS holds, with <= 2^max_depth nodes.
BddId bddWidenDepth(BddTab *t, BddId f, int max_depth) {
  if (f == BDD_NONE || f <= BDD_TRUE) return f;
  if (max_depth <= 0) return BDD_TRUE;
  uint32_t v = t->nodes[f].var;
  BddId lo = bddWidenDepth(t, t->nodes[f].lo, max_depth - 1);
  BddId hi = bddWidenDepth(t, t->nodes[f].hi, max_depth - 1);
  BddId r = bddMk(t, v, lo, hi);
  return (r == BDD_NONE) ? BDD_TRUE : r;
}

int gpuc2BddSelfTest(char *err, size_t err_sz) {
  BddTab t;
  bddInit(&t);
  BddId e0 = bddNewVar(&t, BDD_VAR_UNIFORM, 0u);
  BddId c1 = bddNewVar(&t, BDD_VAR_LANE, 1u);
  BddId c2 = bddNewVar(&t, BDD_VAR_LANE, 2u);
  // 1. Complementary laws
  if (bddAnd(&t, c1, bddNot(&t, c1)) != BDD_FALSE || bddOr(&t, c1, bddNot(&t, c1)) != BDD_TRUE) {
    snprintf(err, err_sz, "complement law failed"); bddFree(&t); return 1;
  }
  // 2. Classic RDNA2 if/else diamond:
  //    saved = e0; exec_then = e0 & c1; exec_else = saved ^ exec_then (= e0 & ~c1); exec_join = exec_else | saved (= e0)
  BddId e_then = bddAnd(&t, e0, c1);
  BddId e_else = bddXor(&t, e0, e_then);
  if (e_else != bddAndNot(&t, e0, c1)) {
    snprintf(err, err_sz, "if/else xor identity failed"); bddFree(&t); return 2;
  }
  BddId e_join = bddOr(&t, e_else, e0);
  if (e_join != e0) {
    snprintf(err, err_sz, "if/else restore identity failed"); bddFree(&t); return 3;
  }
  // 3. Disjointness & implication
  if (!bddDisjoint(&t, e_then, e_else) || !bddImplies(&t, e_then, e0) || !bddImplies(&t, e_then, c1)) {
    snprintf(err, err_sz, "disjoint/implies failed"); bddFree(&t); return 4;
  }
  // 4. Nested simplify under path condition
  BddId nested = bddAnd(&t, e_then, c2);
  if (bddSimplify(&t, nested, e_then) != c2) {
    snprintf(err, err_sz, "simplify(e0&c1&c2, e0&c1) != c2"); bddFree(&t); return 5;
  }
  if (bddSimplify(&t, e_then, e_else) != BDD_FALSE) {
    snprintf(err, err_sz, "simplify(then, else) != FALSE"); bddFree(&t); return 6;
  }
  bddFree(&t);
  return 0;
}
