// halves2.c: may the two halves of a 64-lane wave run apart? A compute program that asks "does any lane still need this" normally needs the answer of
// all 64 lanes, and two SIMD groups of 32 can give it only through group memory. The answer of a half's own 32 lanes is as good when a half with no
// such lane sees no difference between leaving out the work and going along with it. v2HalvesApart proves that for every question of the program, or says no.
//
// The half in thought has no lane in the question's mask c; the other half has one, so on the console both do the work.
//  - Work that is skipped (blk -> region -> m, or done only when no lane asks): nothing in the region with an effect may act for a lane outside c, and every value that joins at m must
//    be the one of the direct way for such a lane.
//  - A loop that is left (blk in loop L, no lane left -> X): the rest of this turn and all later turns must have no effect for the half, and X must get
//    the same values. F = the masks at the head of the loop that are false from now on (greatest set that proves itself). A value that X reads must be
//    false, from outside the loop, or a head value that stays as it is and has the value of this turn's end.
// A program that looks at other lanes in any other way, or uses an answer as a value, is refused.
#include "v2.h"
#include <stdlib.h>
#include <string.h>

#define H_FALSE 0xfffffffeu
#define H_WILD  0xfffffffdu
enum { H_STEPS = 200000 };

typedef struct {
  V2Func *fn;
  uint8_t *in;        // blocks of the region or loop: only their PHIs are looked through
  uint8_t *busy;      // PHIs being looked through, for cycles of inner loops
  uint8_t *known;     // values known to be false
  int32_t head;       // head of the loop (its PHIs are left alone), -1 for skipped work
  BddId m;            // whatever implies this is false
  BddId facts;        // holds for every lane where the question is asked: a loop's mask that only shrinks lies in the mask the loop began with
  uint32_t *lane;     // per variable of a mask: 0 = the same for all 64 lanes, ~0 = a lane's own
  int steps;
} Half;

static int hFalse(Half *h, V2Val v) {
  V2Func *fn = h->fn;
  if (v >= fn->nval || --h->steps < 0) return 0;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->type != V2_T_BOOL) return 0;
  if (h->known[v]) return 1;
  BddId b = fn->val_bdd[v];
  if (b == BDD_FALSE || (b != BDD_NONE && h->m != BDD_FALSE && bddImplies(&fn->bdd, b, h->m))) return 1;
  const V2Val *a = &fn->args[in->arg_off];
  switch (in->kind) {
    case V2_OP_CONST: return in->imm64 == 0u;
    case V2_OP_COPY: return hFalse(h, a[0]);
    case V2_OP_BOOL_AND: return hFalse(h, a[0]) || hFalse(h, a[1]);
    case V2_OP_BOOL_ANDN2: return hFalse(h, a[0]);
    case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: return hFalse(h, a[0]) && hFalse(h, a[1]);
    case V2_OP_SELECT: return in->nargs == 3u && hFalse(h, a[1]) && hFalse(h, a[2]);
    case V2_OP_PSEL: return in->nargs == 3u && hFalse(h, a[2]) && (hFalse(h, a[0]) || hFalse(h, a[1]));
    case V2_OP_PHI: {
      if (!h->in[in->block] || (int32_t)in->block == h->head || in->nargs == 0u) return 0;
      if (h->busy[v]) return 1;  // round an inner loop: false as long as every way in is
      int ok = 1;
      h->busy[v] = 1u;
      for (uint32_t k = 0; k < in->nargs && ok; k++) ok = hFalse(h, fn->args[in->arg_off + k]);
      h->busy[v] = 0u;
      return ok;
    }
    default: return 0;
  }
}

// The value v has for a lane of the half: another value's id, H_FALSE, or H_WILD while an inner loop is gone round
static V2Val hVal(Half *h, V2Val v) {
  V2Func *fn = h->fn;
  if (v >= fn->nval || --h->steps < 0) return v;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (h->busy[v]) return H_WILD;
  if (hFalse(h, v)) return H_FALSE;
  if (in->kind == V2_OP_COPY) return hVal(h, fn->args[in->arg_off]);
  if (in->kind == V2_OP_PSEL && in->nargs == 3u && hFalse(h, fn->args[in->arg_off])) return hVal(h, fn->args[in->arg_off + 2u]);
  if (in->kind == V2_OP_PHI && h->in[in->block] && (int32_t)in->block != h->head && in->nargs) {
    V2Val same = H_WILD;
    h->busy[v] = 1u;
    for (uint32_t k = 0; k < in->nargs; k++) {
      V2Val e = hVal(h, fn->args[in->arg_off + k]);
      if (e == H_WILD) continue;
      if (same == H_WILD) same = e;
      else if (same != e) { same = v; break; }
    }
    h->busy[v] = 0u;
    return same == H_WILD ? v : same;
  }
  return v;
}

// Nothing in block b acts for a lane of the half, and the program does not end there
static int hQuiet(Half *h, uint32_t b) {
  const V2Block *bk = &h->fn->blocks[b];
  for (uint32_t k = 0; k < bk->ninst; k++) {
    const V2Inst *in = &h->fn->insts[bk->insts[k]];
    if (in->flags & V2_F_DEAD) continue;
    if (in->kind == V2_OP_END) return 0;
    if (!(in->flags & V2_F_SIDE_FX) || in->kind == V2_OP_FENCE || in->kind == V2_OP_BRANCH || in->kind == V2_OP_JUMP) continue;
    if (!(in->flags & V2_F_HAS_EXEC) || in->nargs == 0u || !hFalse(h, h->fn->args[in->arg_off + in->nargs - 1u])) return 0;
  }
  return 1;
}

// A lane of the half has c false while some lane of the other half has it true. So conditions all 64 lanes share are such that c can be true at all: with c = active & !U
// and U the same for everybody, U is false and the half has no active lane.
static void hAssume(Half *h, V2Val c) {
  BddTab *t = &h->fn->bdd;
  memset(h->known, 0, h->fn->nval);
  h->known[c] = 1u;
  BddId b = h->fn->val_bdd[c];
  h->m = b == BDD_NONE ? BDD_FALSE : b;
  if (b == BDD_NONE) return;
  BddId can = bddAnd(t, b, h->facts);
  if (can == BDD_NONE) return;
  can = bddExistsGe(t, can, h->lane, 0x7ffffff0u);
  BddId here = bddAnd(t, bddAndNot(t, h->facts, b), can);
  BddId not = here == BDD_NONE ? BDD_NONE : bddNot(t, here);
  if (not != BDD_NONE) h->m = not;
}

static void hFacts(Half *h, uint32_t blk) {
  V2Func *fn = h->fn;
  h->facts = BDD_TRUE;
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable || !bk->header || !v2Dominates(fn, b, blk)) continue;
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *phi = &fn->insts[bk->phis[k]];
      if ((phi->flags & V2_F_DEAD) || phi->type != V2_T_BOOL || fn->val_bdd[phi->dst] == BDD_NONE) continue;
      BddId self = fn->val_bdd[phi->dst], first = BDD_FALSE;
      int ok = 1;
      for (uint32_t a = 0; a < phi->nargs && ok; a++) {
        V2Val v = fn->args[phi->arg_off + a];
        BddId e = v < fn->nval ? fn->val_bdd[v] : BDD_NONE;
        if (e == BDD_NONE) ok = 0;
        else if (v2Dominates(fn, b, fn->phi_blks[phi->arg_off + a])) ok = bddImplies(&fn->bdd, e, self);
        else first = bddOr(&fn->bdd, first, e);
      }
      if (!ok || first == BDD_NONE) continue;
      BddId f = bddAnd(&fn->bdd, h->facts, bddOr(&fn->bdd, first, bddNot(&fn->bdd, self)));
      if (f != BDD_NONE) h->facts = f;
    }
  }
}

static V2Val hArg(const V2Func *fn, const V2Inst *phi, uint32_t from) {
  for (uint32_t a = 0; a < phi->nargs; a++) if (fn->phi_blks[phi->arg_off + a] == from) return fn->args[phi->arg_off + a];
  return V2_VAL_NONE;
}

// blk -> region -> m, or straight to m. Whether the region is for "some lane" or for "none" is the same here: the console and the half take different ways
// only where the half has no lane in c, and then both ways must be the same to it.
static int hSkip(Half *h, uint32_t blk, int32_t act, int32_t none, V2Val c, uint32_t *q) {
  V2Func *fn = h->fn;
  int32_t m = fn->blocks[blk].ipdom;
  if (act == m) { int32_t x = act; act = none; none = x; }
  if (m < 0 || m != none || act == m || act < 0) return 0;
  memset(h->in, 0, fn->nblock);
  h->head = -1;
  uint32_t n = 0;
  h->in[act] = 1u; q[n++] = (uint32_t)act;
  for (uint32_t i = 0; i < n; i++) {
    const V2Block *b = &fn->blocks[q[i]];
    if (!b->reachable || !b->nsucc || q[i] == blk || !v2Dominates(fn, blk, q[i])) return 0;
    for (uint8_t s = 0; s < b->nsucc; s++) {
      int32_t x = b->succ[s];
      if (x == m) continue;
      if (x < 0 || (uint32_t)x >= fn->nblock) return 0;
      if (!h->in[x]) { h->in[x] = 1u; q[n++] = (uint32_t)x; }
    }
  }
  hAssume(h, c);
  for (uint32_t i = 0; i < n; i++) if (!hQuiet(h, q[i])) return 0;
  const V2Block *mb = &fn->blocks[m];
  for (uint32_t k = 0; k < mb->nphi; k++) {
    const V2Inst *phi = &fn->insts[mb->phis[k]];
    if (phi->flags & V2_F_DEAD) continue;
    BddId used = phi->dst < fn->nval_demand && fn->val_demand ? fn->val_demand[phi->dst] : BDD_NONE;
    if (used != BDD_NONE && bddImplies(&fn->bdd, used, h->m)) continue;      // nobody reads it for such a lane
    V2Val d = hArg(fn, phi, blk);
    if (d == V2_VAL_NONE) return 0;
    d = hVal(h, d);
    for (uint32_t a = 0; a < phi->nargs; a++) {
      uint32_t p = fn->phi_blks[phi->arg_off + a];
      if (p < fn->nblock && h->in[p] && hVal(h, fn->args[phi->arg_off + a]) != d) return 0;
    }
  }
  return h->steps > 0;
}

// The blocks of the loop with this head
static void hLoop(const V2Func *fn, uint32_t head, uint8_t *in, uint32_t *q) {
  uint32_t n = 0;
  memset(in, 0, fn->nblock);
  in[head] = 1u;
  const V2Block *hb = &fn->blocks[head];
  for (uint32_t i = 0; i < hb->npred; i++) {
    uint32_t p = hb->preds[i];
    if (fn->blocks[p].reachable && v2Dominates(fn, head, p) && !in[p]) { in[p] = 1u; q[n++] = p; }
  }
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0; k < fn->blocks[q[i]].npred; k++) {
      uint32_t p = fn->blocks[q[i]].preds[k];
      if (fn->blocks[p].reachable && !in[p]) { in[p] = 1u; q[n++] = p; }
    }
}

typedef struct { V2Val now, later; } HPair;   // what X gets when the half leaves here, and what a later leaving would hand over

static int hLeave(Half *h, uint32_t blk, int32_t act, int32_t X, V2Val c, uint32_t *q) {
  V2Func *fn = h->fn;
  const V2Block *hb = &fn->blocks[h->head];
  if (act < 0 || !h->in[act]) return 0;
  for (uint32_t b = 0; b < fn->nblock; b++) {
    if (!h->in[b]) continue;
    if (!fn->blocks[b].nsucc || !v2Dominates(fn, (uint32_t)h->head, b)) return 0;
    for (uint8_t s = 0; s < fn->blocks[b].nsucc; s++) if (!h->in[fn->blocks[b].succ[s]] && fn->blocks[b].succ[s] != X) return 0;
  }
  int ok = 0;
  uint32_t n = 0, npair = 0;
  uint8_t *after = (uint8_t *)calloc(fn->nblock + 1u, 1u), *F = (uint8_t *)calloc(fn->nval + 1u, 1u);
  V2Val *end = (V2Val *)malloc((size_t)(hb->nphi + 1u) * sizeof *end);           // each head value at the end of this turn, H_WILD = not one value
  HPair *pair = NULL;
  if (!after || !F || !end) goto out;
  // This turn, c false
  hAssume(h, c);
  if (act != h->head) { after[act] = 1u; q[n++] = (uint32_t)act; }
  for (uint32_t i = 0; i < n; i++) {
    if (!hQuiet(h, q[i])) goto out;
    for (uint8_t s = 0; s < fn->blocks[q[i]].nsucc; s++) {
      int32_t x = fn->blocks[q[i]].succ[s];
      if (h->in[x] && x != h->head && !after[x]) { after[x] = 1u; q[n++] = (uint32_t)x; }
    }
  }
  if (after[blk]) goto out;
  after[blk] = 1u;
  for (uint32_t k = 0; k < hb->nphi; k++) {
    const V2Inst *phi = &fn->insts[hb->phis[k]];
    int first = 1;
    end[k] = H_WILD;
    if (phi->flags & V2_F_DEAD) continue;
    for (uint32_t a = 0; a < phi->nargs; a++) {
      uint32_t p = fn->phi_blks[phi->arg_off + a];
      if (!h->in[p] || !after[p]) continue;
      V2Val e = hVal(h, fn->args[phi->arg_off + a]);
      if (first) end[k] = e, first = 0;
      else if (end[k] != e) { end[k] = H_WILD; break; }
    }
    if (end[k] == H_FALSE) F[phi->dst] = 1u;
  }
  // What the program reads after the loop: one pair a way out and value
  const V2Block *xb = &fn->blocks[X];
  for (int pass = 0; pass < 2; pass++) {
    uint32_t at = 0;
    for (uint32_t k = 0; k < xb->nphi; k++) {
      const V2Inst *phi = &fn->insts[xb->phis[k]];
      if (phi->flags & V2_F_DEAD) continue;
      V2Val d = hArg(fn, phi, blk);
      if (d == V2_VAL_NONE) goto out;
      for (uint32_t a = 0; a < phi->nargs; a++) {
        uint32_t p = fn->phi_blks[phi->arg_off + a];
        if (!h->in[p]) continue;
        if (pass) {
          pair[at].now = hVal(h, d); pair[at].later = fn->args[phi->arg_off + a];
          if (p != blk && after[p] && hVal(h, pair[at].later) != pair[at].now) goto out;  // left later in the same turn
        }
        at++;
      }
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->block >= fn->nblock || !fn->blocks[in->block].reachable || (h->in[in->block] && in->kind != V2_OP_PHI)) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        V2Val v = fn->args[in->arg_off + a];
        if (v >= fn->nval || !h->in[fn->insts[fn->def_inst[v]].block]) continue;
        if (in->kind == V2_OP_PHI && (h->in[in->block] || ((int32_t)in->block == X && h->in[fn->phi_blks[in->arg_off + a]]))) continue;
        if (pass) pair[at].now = hVal(h, v), pair[at].later = v;
        at++;
      }
    }
    if (!pass && !(pair = (HPair *)malloc((size_t)(at + 1u) * sizeof *pair))) goto out;
    npair = at;
  }
  // From now on: the masks that prove each other false
  for (int ch = 1; ch;) {
    ch = 0;
    memcpy(h->known, F, fn->nval);
    h->m = BDD_FALSE;
    for (uint32_t k = 0; k < hb->nphi; k++) {
      const V2Inst *phi = &fn->insts[hb->phis[k]];
      if (!(phi->flags & V2_F_DEAD) && F[phi->dst] && fn->val_bdd[phi->dst] != BDD_NONE) h->m = bddOr(&fn->bdd, h->m, fn->val_bdd[phi->dst]);
    }
    if (h->m == BDD_NONE || h->m == BDD_TRUE) goto out;
    BddId wide = bddOr(&fn->bdd, h->m, bddNot(&fn->bdd, h->facts));
    if (wide != BDD_NONE) h->m = wide;
    for (uint32_t k = 0; k < hb->nphi && !ch; k++) {
      const V2Inst *phi = &fn->insts[hb->phis[k]];
      if ((phi->flags & V2_F_DEAD) || !F[phi->dst]) continue;
      for (uint32_t a = 0; a < phi->nargs; a++)
        if (h->in[fn->phi_blks[phi->arg_off + a]] && !hFalse(h, fn->args[phi->arg_off + a])) { F[phi->dst] = 0u; ch = 1; break; }
    }
  }
  for (uint32_t b = 0; b < fn->nblock; b++) if (h->in[b] && !hQuiet(h, b)) goto out;
  for (uint32_t i = 0; i < npair; i++) {
    V2Val l = hVal(h, pair[i].later);
    if (l == H_FALSE) { if (pair[i].now != H_FALSE) goto out; continue; }
    if (l >= fn->nval) goto out;
    const V2Inst *d = &fn->insts[fn->def_inst[l]];
    if (!h->in[d->block]) { if (pair[i].now != l) goto out; continue; }
    if (d->kind != V2_OP_PHI || (int32_t)d->block != h->head) goto out;
    uint32_t k = 0;
    while (k < hb->nphi && fn->insts[hb->phis[k]].dst != l) k++;
    if (k == hb->nphi || end[k] == H_WILD || end[k] != pair[i].now) goto out;
    for (uint32_t a = 0; a < d->nargs; a++)
      if (h->in[fn->phi_blks[d->arg_off + a]] && hVal(h, fn->args[d->arg_off + a]) != l) goto out;
  }
  ok = h->steps > 0;
out:
  free(after); free(F); free(end); free(pair);
  return ok;
}

int v2HalvesApart(V2Func *fn, const char **why) {
  const char *w = NULL;
  uint32_t nb = fn->nblock;
  Half h = {.fn = fn};
  h.in = (uint8_t *)malloc(nb + 1u); h.busy = (uint8_t *)calloc(fn->nval + 1u, 1u); h.known = (uint8_t *)malloc(fn->nval + 1u);
  uint8_t *in2 = (uint8_t *)malloc(nb + 1u);
  uint32_t *q = (uint32_t *)malloc((size_t)(nb + 1u) * sizeof *q);
  h.lane = (uint32_t *)malloc((size_t)(fn->bdd.nvars + 1u) * sizeof *h.lane);
  for (uint32_t k = 0; h.lane && k < fn->bdd.nvars; k++) {
    V2Val v = fn->bdd.vars[k].val;
    h.lane[k] = v < fn->nval && fn->insts[fn->def_inst[v]].uni >= V2_UNI_WAVE ? 0u : 0xffffffffu;
  }
  if (!h.lane || !h.in || !h.busy || !h.known || !in2 || !q) w = "memory";
  else if (!fn->reducible) w = "not reducible";
  else if (!fn->val_bdd) w = "no masks";
  for (uint32_t i = 0; i < fn->ninst && !w; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->block >= nb || !fn->blocks[in->block].reachable) continue;
    switch (in->kind) {
      case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID:
      case V2_OP_PIXEL_REDUCE: case V2_OP_MBCNT: case V2_OP_WQM: case V2_OP_BARRIER: case V2_OP_KILL: case V2_OP_SENDMSG: case V2_OP_LDS_OP: w = "looks at other lanes"; break;
      case V2_OP_ANY: if (in->aux0 != 0u || in->nargs != 1u) w = "another kind of question"; break;
      default: break;
    }
    if (!w && (in->flags & V2_F_SIDE_FX) && !(in->flags & V2_F_HAS_EXEC) && in->kind != V2_OP_FENCE && in->kind != V2_OP_END && in->kind != V2_OP_BRANCH && in->kind != V2_OP_JUMP) w = "an effect of the whole wave";
    for (uint32_t a = 0; a < in->nargs && !w; a++) {
      V2Val v = fn->args[in->arg_off + a];
      if (v < fn->nval && fn->insts[fn->def_inst[v]].kind == V2_OP_ANY && in->kind != V2_OP_BRANCH) w = "an answer used as a value";
    }
  }
  for (uint32_t ri = 0; ri < fn->nrpo && !w; ri++) {
    uint32_t blk = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[blk];
    if (bk->nsucc != 2u || !bk->ninst) continue;
    const V2Inst *t = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (t->kind != V2_OP_BRANCH || !t->nargs || fn->args[t->arg_off] >= fn->nval) { w = "a branch without a question"; break; }
    const V2Inst *any = &fn->insts[fn->def_inst[fn->args[t->arg_off]]];
    if (any->kind != V2_OP_ANY) {   // must be the same number for both halves
      if (any->uni < V2_UNI_WAVE) w = "a branch the halves may answer differently";
      continue;
    }
    V2Val c = fn->args[any->arg_off];
    int32_t act = t->aux0 ? bk->succ[1] : bk->succ[0], none = t->aux0 ? bk->succ[0] : bk->succ[1];
    if (c >= fn->nval || none < 0) { w = "a mask without a value"; break; }
    h.steps = H_STEPS;
    hFacts(&h, blk);
    int32_t head = -1;
    int left = 0, inner = 0;
    for (uint32_t b = 0; b < nb; b++) {
      if (!fn->blocks[b].reachable || !fn->blocks[b].header || !v2Dominates(fn, b, blk)) continue;
      hLoop(fn, b, h.in, q);
      if (h.in[blk] && !h.in[none]) left++, head = (int32_t)b;
    }
    if (left > 1) w = "leaves two loops";
    else if (left) {
      hLoop(fn, (uint32_t)head, h.in, q);
      h.head = head;
      for (uint32_t b = 0; b < nb; b++) if (h.in[b] && (int32_t)b != head && fn->blocks[b].header) { hLoop(fn, b, in2, q); inner |= in2[blk]; }
      if (inner || !hLeave(&h, blk, act, none, c, q)) w = "leaving a loop";   // the question must be asked once a turn
    } else if (!hSkip(&h, blk, act, none, c, q)) w = "skipped work";
  }
  free(h.in); free(h.busy); free(h.known); free(in2); free(q); free(h.lane);
  if (why) *why = w;
  return !w;
}
