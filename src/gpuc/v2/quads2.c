// quads2.c: is it needed to ask whether a pixel's quad is still alive?
//
// After a hole test a console program works on in "whole quad mode": W = wqm(L), a lane goes on if any of the four lanes of its quad is still wanted (L). That costs four reads of the neighbours, and every
// value made under W has to be merged with the one before. But a quad with no wanted lane left (a dead quad) writes nothing: whatever its lanes work out goes nowhere. So W may be "yes" for everybody,
// if no lane of a living quad can tell the difference. This file proves that from the program's text, question by question:
//   effects     every export, kill and store with something that hangs on W is masked so that no lane of a dead quad takes part, before and after the change
//   questions   any(), ballot and the first lane's value hear lanes of other quads. Where a dead lane could now answer, W (or L, if that says the same) stays in the question
//   first lane  if nobody is there it gives lane 0's value, which may be a dead lane's: only behind a branch that says somebody is there
//   neighbours  only reads inside the quad
// A value that hangs on W may then differ in dead quads, and only there. What can't be shown keeps W. Nothing here knows a program by its number.
// The sets of lanes are formulas in a truth table of their own, made fresh from the instructions as they are now (val_bdd may be older than the last change).
#include "v2.h"
#include "../compile/gpuc.h"
#include <stdlib.h>
#include <string.h>

int v2QuadsPlant;   // only for the unit test: leaves one check out (1 effects, 2 questions, 3 first lane with nobody there, 4 reads outside the quad)
typedef struct {
  V2Func *fn; BddTab t; BddId *f, *own; uint32_t *var; uint8_t *top, *hang, *loop; V2Quads *o;   // f: a mask's formula, own and var: its own variable, top: this loop mask is within its first value
  BddId no_helper; int helpers; uint8_t *after; uint32_t wb;   // after: the blocks behind w's block wb
  uint32_t nh;   // the variable "no helper", UINT32_MAX if there is none
} Qd;

static int qdDead(const V2Inst *in) { return (in->flags & V2_F_DEAD) != 0; }
static BddId qdF(const Qd *q, V2Val v) { return v < q->fn->nval ? q->f[v] : BDD_NONE; }
static BddId qdNew(Qd *q, V2Val v, BddVarKind k) { if (q->var[v] == UINT32_MAX) { q->var[v] = q->t.nvars; q->own[v] = bddNewVar(&q->t, k, v); } return q->own[v]; }
static BddId qdNot(Qd *q, BddId a) { return a == BDD_NONE ? BDD_NONE : bddNot(&q->t, a); }
static BddId qdAnd(Qd *q, BddId a, BddId b) { return a == BDD_FALSE || b == BDD_FALSE ? BDD_FALSE : a == BDD_NONE || b == BDD_NONE ? BDD_NONE : bddAnd(&q->t, a, b); }
static BddId qdOr(Qd *q, BddId a, BddId b) { return a == BDD_TRUE || b == BDD_TRUE ? BDD_TRUE : a == BDD_NONE || b == BDD_NONE ? BDD_NONE : bddOr(&q->t, a, b); }
static int qdIn(Qd *q, BddId a, BddId b) { return a == BDD_FALSE || b == BDD_TRUE || (a != BDD_NONE && b != BDD_NONE && bddImplies(&q->t, a, b)); }

static BddId qdOf(Qd *q, const V2Inst *in) {
  const V2Val *a = q->fn->args + in->arg_off;
  switch (in->kind) {
    case V2_OP_CONST: return in->imm64 ? BDD_TRUE : BDD_FALSE;
    case V2_OP_COPY: return qdF(q, a[0]);
    case V2_OP_BOOL_NOT: return qdNot(q, qdF(q, a[0]));
    case V2_OP_BOOL_AND: return qdAnd(q, qdF(q, a[0]), qdF(q, a[1]));
    case V2_OP_BOOL_ANDN2: return qdAnd(q, qdF(q, a[0]), qdNot(q, qdF(q, a[1])));
    case V2_OP_BOOL_NOR: return qdAnd(q, qdNot(q, qdF(q, a[0])), qdNot(q, qdF(q, a[1])));
    case V2_OP_BOOL_OR: return qdOr(q, qdF(q, a[0]), qdF(q, a[1]));
    case V2_OP_BOOL_ORN2: return qdOr(q, qdF(q, a[0]), qdNot(q, qdF(q, a[1])));
    case V2_OP_BOOL_NAND: return qdOr(q, qdNot(q, qdF(q, a[0])), qdNot(q, qdF(q, a[1])));
    case V2_OP_BOOL_XOR: case V2_OP_BOOL_XNOR: {
      const BddId x = qdF(q, a[0]), y = qdF(q, a[1]);
      if (x == BDD_NONE || y == BDD_NONE) return BDD_NONE;
      const BddId r = bddXor(&q->t, x, y);
      return in->kind == V2_OP_BOOL_XOR ? r : qdNot(q, r);
    }
    case V2_OP_PSEL: case V2_OP_SELECT: {
      const BddId c = qdF(q, a[0]);
      return qdOr(q, qdAnd(q, c, qdF(q, a[1])), qdAnd(q, qdNot(q, c), qdF(q, a[2])));
    }
    case V2_OP_WQM: {
      const BddId l = qdF(q, a[0]);
      if (l <= BDD_TRUE) return l;
      const V2Inst *from = a[0] < q->fn->nval ? &q->fn->insts[q->fn->def_inst[a[0]]] : NULL;
      if (from && from->kind == V2_OP_NONHELPER) return BDD_TRUE;   // no quad is drawn for helper pixels alone (as v2GetBdd, opt2.c)
      return qdOr(q, l, qdNew(q, in->dst, BDD_VAR_QUAD));   // a wanted lane is in a living quad
    }
    case V2_OP_ANY: return qdNew(q, in->dst, BDD_VAR_UNIFORM);   // one answer for the group, or at least for the quad
    case V2_OP_NONHELPER: { const BddId r = qdNew(q, in->dst, BDD_VAR_NONHELP); q->nh = q->var[in->dst]; q->no_helper = r; return r; }
    default: return qdNew(q, in->dst, in->uni >= V2_UNI_SIMD32 ? BDD_VAR_UNIFORM : BDD_VAR_LANE);
  }
}
// What a mask is that comes in over one way: behind if (any(x)) on the side of "no", no lane has x (any() may not hear helper pixels, so only the others are known).
static BddId qdArm(Qd *q, const V2Inst *phi, uint32_t a) {
  const V2Func *fn = q->fn;
  const V2Block *p = &fn->blocks[fn->phi_blks[phi->arg_off + a]];
  const BddId f = qdF(q, fn->args[phi->arg_off + a]);
  if (p->nsucc != 2u || p->succ[0] == p->succ[1] || !p->ninst || f <= BDD_TRUE) return f;
  const V2Inst *br = &fn->insts[p->insts[p->ninst - 1u]];
  if (br->kind != V2_OP_BRANCH || !br->nargs || (uint32_t)p->succ[br->aux0 ? 1 : 0] == phi->block || fn->args[br->arg_off] >= fn->nval) return f;
  const V2Inst *ask = &fn->insts[fn->def_inst[fn->args[br->arg_off]]];
  if (ask->kind != V2_OP_ANY || (!q->helpers && q->nh == UINT32_MAX)) return f;
  const BddId x = qdF(q, fn->args[ask->arg_off]), heard = q->helpers ? x : qdAnd(q, x, q->no_helper), r = qdAnd(q, f, qdNot(q, heard));
  return r == BDD_NONE ? f : r;
}
// Can this way into a join have been taken by a lane that went through w's block? All other lanes never asked for W: nothing changes for them.
static int qdWay(const Qd *q, uint32_t join, uint32_t from) {
  if (from >= q->fn->nblock || !q->fn->blocks[from].reachable) return 0;
  return !q->after[join] || from == q->wb || q->after[from];
}
static void qdAfter(Qd *q, uint32_t wb) {
  const V2Func *fn = q->fn;
  memset(q->after, 0, fn->nblock); q->wb = wb;
  for (int more = 1; more;) {
    more = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const uint32_t b = fn->rpo[ri];
      if (b == wb || q->after[b]) for (unsigned s = 0; s < fn->blocks[b].nsucc; s++) { const int32_t n = fn->blocks[b].succ[s]; if (n >= 0 && (uint32_t)n < fn->nblock && !q->after[n]) { q->after[n] = 1; more = 1; } }
    }
  }
}
// The formulas of all masks, for lanes that went through w's block. A mask that comes together from several ways lies between what all of them have and what any has. At the top of a loop: within its first value, if every turn keeps it there
// (first taken for given, then checked; what fails is dropped and all is made again).
static int qdForms(Qd *q) {
  V2Func *fn = q->fn;
  memset(q->top, 1, fn->nval);
  for (int turn = 0;; turn++) {
    if (turn > 40) return 0;
    for (uint32_t v = 0; v < fn->nval; v++) q->f[v] = BDD_NONE;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = 0; k < b->nphi; k++) {
        const V2Inst *in = &fn->insts[b->phis[k]];
        if (qdDead(in) || in->type != V2_T_BOOL || in->dst >= fn->nval) continue;
        const BddId x = qdNew(q, in->dst, BDD_VAR_PHI);
        BddId lo = BDD_TRUE, hi = BDD_FALSE;
        for (uint32_t a = 0; a < in->nargs; a++) {
          const uint32_t from = fn->phi_blks[in->arg_off + a];
          if (!qdWay(q, b->id, from)) continue;
          const V2Val y = fn->args[in->arg_off + a];
          if (fn->blocks[from].rpo >= b->rpo) { if (y != in->dst) { lo = BDD_FALSE; if (!q->top[in->dst]) hi = BDD_TRUE; } continue; }
          const BddId fy = qdArm(q, in, a);
          lo = fy == BDD_NONE ? BDD_FALSE : qdAnd(q, lo, fy); hi = fy == BDD_NONE ? BDD_TRUE : qdOr(q, hi, fy);
        }
        q->f[in->dst] = qdOr(q, lo, qdAnd(q, x, hi));
      }
      for (uint32_t k = 0; k < b->ninst; k++) {
        const V2Inst *in = &fn->insts[b->insts[k]];
        if (!qdDead(in) && in->type == V2_T_BOOL && in->dst < fn->nval) q->f[in->dst] = qdOf(q, in);
      }
      if (q->t.oom || q->t.nnodes > 400000u) return 0;
    }
    int again = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = 0; k < b->nphi; k++) {
        const V2Inst *in = &fn->insts[b->phis[k]];
        if (qdDead(in) || in->type != V2_T_BOOL || in->dst >= fn->nval || !q->top[in->dst]) continue;
        BddId hi = BDD_FALSE;
        for (int back = 0; back < 2; back++) for (uint32_t a = 0; a < in->nargs; a++) {
          const uint32_t from = fn->phi_blks[in->arg_off + a];
          if (!qdWay(q, b->id, from) || (fn->blocks[from].rpo >= b->rpo) != back) continue;
          const V2Val y = fn->args[in->arg_off + a];
          if (!back) hi = qdOr(q, hi, qdArm(q, in, a));
          else if (y != in->dst && !qdIn(q, qdArm(q, in, a), hi)) { q->top[in->dst] = 0; again = 1; }
        }
      }
    }
    if (q->t.oom) return 0;
    if (!again) return 1;
  }
}
static void qdLoops(Qd *q) {   // the blocks that can come back to themselves
  const V2Func *fn = q->fn;
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    const uint32_t b = fn->rpo[ri];
    for (unsigned s = 0; s < fn->blocks[b].nsucc; s++) {
      const int32_t h = fn->blocks[b].succ[s];
      if (h < 0 || (uint32_t)h >= fn->nblock || fn->blocks[h].rpo > fn->blocks[b].rpo) continue;
      for (int32_t r = fn->blocks[h].rpo; r <= fn->blocks[b].rpo; r++) q->loop[fn->rpo[r]] = 1;   // everything between is taken for part of it: too much, never too little
    }
  }
}

static BddId qdCut(Qd *q, BddId f, uint32_t var, int on) { return f == BDD_NONE ? BDD_NONE : f <= BDD_TRUE ? f : bddRestrict(&q->t, f, var, on); }
static V2Val qdMask(const V2Func *fn, const V2Inst *in) {   // the lanes an instruction works for
  if (!in->nargs) return V2_VAL_NONE;
  if (in->kind == V2_OP_KILL) return fn->args[in->arg_off];
  return (in->flags & V2_F_HAS_EXEC) ? fn->args[in->arg_off + in->nargs - 1u] : V2_VAL_NONE;
}
static int qdSomebody(Qd *q, uint32_t b, BddId e) {   // is the block only reached if any(y) said yes, with every lane of y in e?
  const V2Func *fn = q->fn;
  for (int32_t s = (int32_t)b, n = 0; s >= 0 && n <= (int32_t)fn->nblock; n++) {
    const int32_t d = fn->blocks[s].idom;
    if (d < 0 || d == s) return 0;
    const V2Block *bk = &fn->blocks[d];
    if (bk->nsucc == 2u && bk->ninst && fn->blocks[s].npred == 1u && bk->succ[0] != bk->succ[1]) {
      const V2Inst *br = &fn->insts[bk->insts[bk->ninst - 1u]];
      if (br->kind == V2_OP_BRANCH && br->nargs && bk->succ[br->aux0 ? 1 : 0] == s) {
        const V2Val c = fn->args[br->arg_off];
        const V2Inst *ask = c < fn->nval ? &fn->insts[fn->def_inst[c]] : NULL;
        if (ask && ask->kind == V2_OP_ANY && qdIn(q, qdF(q, fn->args[ask->arg_off]), e) && qdF(q, fn->args[ask->arg_off]) != BDD_NONE) return 1;
      }
    }
    s = d;
  }
  return 0;
}
static int qdUniform(Qd *q, BddId f) {   // is the formula made only of what is the same in all lanes?
  if (f <= BDD_TRUE) return 1;
  if (f == BDD_NONE) return 0;
  uint32_t todo[256], n = 0, left = 4000;
  todo[n++] = f;
  while (n) {
    const BddNode x = q->t.nodes[todo[--n]];
    if (q->t.vars[x.var].kind != BDD_VAR_UNIFORM || !--left || n + 2u > 256u) return 0;
    if (x.lo > BDD_TRUE) todo[n++] = x.lo;
    if (x.hi > BDD_TRUE) todo[n++] = x.hi;
  }
  return 1;
}
static int qdQuadRead(const V2Func *fn, const V2Inst *in) {   // a read that stays in the quad
  if (v2QuadsPlant == 4) return 1;
  if (in->kind == V2_OP_DPP || in->kind == V2_OP_DPP_VALID) return !(in->aux1 & 9u) && ((in->aux0 >> 8) & 511u) < 0x100u;
  if (in->kind != V2_OP_LDS_OP || in->aux1 != 1u) return 0;
  const unsigned o = instField(&fn->c->op[in->aux0].i, 0, 16);
  return o < 0xc000u && ((o & 0x8000u) || !((((o & 31u) | ~28u) != ~0u) || ((o >> 5) & 28u) || ((o >> 10) & 28u)));
}

// One W. ask[] gets the instructions whose question has to keep it: 1 with W, 2 with L. NULL: it may go; else why not.
static const char *qdTry(Qd *q, const V2Inst *w, uint8_t *ask) {
  V2Func *fn = q->fn;
  qdAfter(q, w->block);
  if (!qdForms(q)) return "too large";
  const V2Val L = fn->args[w->arg_off];
  const uint32_t var = q->var[w->dst];
  const BddId fl = qdF(q, L);
  if (fl == BDD_NONE || fl <= BDD_TRUE || var == UINT32_MAX || q->f[w->dst] <= BDD_TRUE) return "the wanted lanes are not known";
  if (q->loop[w->block]) return "asked in a loop";
  const int alone = q->helpers || (q->nh != UINT32_MAX && qdCut(q, fl, q->nh, 0) == BDD_FALSE);   // no helper pixel in L: any(L) is any(W), though any() does not hear helper pixels
  // what hangs on W
  memset(q->hang, 0, fn->nval);
  q->hang[w->dst] = 1;
  for (int more = 1; more;) {
    more = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = 0; k < b->nphi + b->ninst; k++) {
        const V2Inst *in = &fn->insts[k < b->nphi ? b->phis[k] : b->insts[k - b->nphi]];
        if (qdDead(in) || in->dst >= fn->nval || q->hang[in->dst]) continue;
        if (in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT || in->kind == V2_OP_READFIRSTLANE) continue;   // these are made to give the same answer
        for (uint32_t a = 0; a < in->nargs; a++) { if (in->kind == V2_OP_PHI && !qdWay(q, b->id, fn->phi_blks[in->arg_off + a])) continue; const V2Val x = fn->args[in->arg_off + a]; if (x < fn->nval && q->hang[x]) { q->hang[in->dst] = 1; more = 1; break; } }
      }
    }
  }
  // a lane of a dead quad: not in L, and in no other quad mask whose wanted lanes are all in L. [1] with W said to be yes, [0] as it is
  BddId dead[2] = {qdNot(q, fl), qdNot(q, fl)};
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *o = &fn->insts[i];
    if (qdDead(o) || o->kind != V2_OP_WQM || o == w || o->dst >= fn->nval || q->var[o->dst] == UINT32_MAX || !fn->blocks[o->block].reachable) continue;
    for (int on = 0; on < 2; on++)
      if (qdAnd(q, qdCut(q, qdF(q, fn->args[o->arg_off]), var, on), dead[on]) == BDD_FALSE) dead[on] = qdAnd(q, dead[on], qdNot(q, q->own[o->dst]));
  }
  if (dead[0] == BDD_NONE || dead[1] == BDD_NONE) return "too large";
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    const V2Block *b = &fn->blocks[fn->rpo[ri]];
    for (uint32_t k = 0; k < b->ninst; k++) {
      const uint32_t id = b->insts[k];
      const V2Inst *in = &fn->insts[id];
      if (qdDead(in)) continue;
      const V2Val *av = fn->args + in->arg_off;
      int any = 0, all_but_mask = 0;
      const V2Val m = qdMask(fn, in);
      for (uint32_t a = 0; a < in->nargs; a++) if (av[a] < fn->nval && q->hang[av[a]]) { any = 1; if (!(m != V2_VAL_NONE && a + 1u == in->nargs)) all_but_mask = 1; }
      if (!any) continue;
      switch (in->kind) {
        case V2_OP_BRANCH: return "a branch hangs on it";
        case V2_OP_JUMP: case V2_OP_FENCE: case V2_OP_END: break;
        case V2_OP_ANY: case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: {
          const int first = in->kind == V2_OP_READFIRSTLANE;
          if (first && in->nargs < 2u) return "a first lane without a mask";
          const V2Val x = av[first ? 1 : 0];
          const BddId f = qdF(q, x);
          if (f == BDD_NONE) return "a question without a formula";
          const int off0 = qdAnd(q, qdCut(q, f, var, 0), dead[0]) == BDD_FALSE, off1 = qdAnd(q, qdCut(q, f, var, 1), dead[1]) == BDD_FALSE;
          if (!off0) return first ? "the first lane may be a dead one" : "a dead lane answers already";
          if (!off1 && v2QuadsPlant != 2) {
            if (w->block != in->block && !v2Dominates(fn, w->block, in->block)) return "a question where W is not known";
            ask[id] = in->kind == V2_OP_ANY && alone && qdUniform(q, qdCut(q, f, var, 1)) ? 2u : 1u;
          }
          if (first && q->hang[av[0]] && v2QuadsPlant != 3 && !qdSomebody(q, in->block, f)) return "a first lane with perhaps nobody there";
          break;
        }
        case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_LDS_OP: if (!qdQuadRead(fn, in)) return "a read outside the quad"; break;
        case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_MBCNT: case V2_OP_MASK_BIT: case V2_OP_PIXEL_REDUCE: case V2_OP_BARRIER: case V2_OP_SENDMSG: case V2_OP_SET_MODE: case V2_OP_BVH_INTERSECT:
          return "an operation between lanes";
        default: break;
      }
      if (in->uni >= V2_UNI_SIMD32 && in->dst < fn->nval && in->kind != V2_OP_ANY && in->kind != V2_OP_BALLOT && in->kind != V2_OP_READFIRSTLANE && all_but_mask) return "a value of the whole wave hangs on it";
      if (((in->flags & V2_F_SIDE_FX) && in->kind != V2_OP_FENCE && in->kind != V2_OP_JUMP && in->kind != V2_OP_END) || (in->kind == V2_OP_GLOBAL_LOAD && all_but_mask)) {   // an address is only right for the lanes that wanted it
        const BddId f = qdF(q, m);
        if (m == V2_VAL_NONE || f == BDD_NONE) return "an effect without a mask";
        if (v2QuadsPlant != 1 && (qdAnd(q, qdCut(q, f, var, 0), dead[0]) != BDD_FALSE || qdAnd(q, qdCut(q, f, var, 1), dead[1]) != BDD_FALSE)) return "an effect of a dead quad";
      }
    }
  }
  return q->t.oom ? "too large" : NULL;
}

static int qdApply(Qd *q, uint32_t wid, const uint8_t *ask, uint32_t n0) {
  V2Func *fn = q->fn;
  const V2Val W = fn->insts[wid].dst, L = fn->args[fn->insts[wid].arg_off];
  const uint32_t wb = fn->insts[wid].block;
  const V2Val yes = v2ConstBool(fn, wb, true);   // put before the end of the block; it goes to where W is
  if (fn->oom || yes == V2_VAL_NONE) return 0;
  V2Block *bk = &fn->blocks[wb];
  uint32_t at = 0, from = 0;
  for (uint32_t k = 0; k < bk->ninst; k++) { if (bk->insts[k] == wid) at = k; if (bk->insts[k] == fn->def_inst[yes]) from = k; }
  for (const uint32_t c = fn->def_inst[yes]; from > at; from--) { bk->insts[from] = bk->insts[from - 1u]; if (from == at + 1u) bk->insts[at] = c; }
  for (uint32_t i = 0; i < fn->narg; i++) if (fn->args[i] == W) fn->args[i] = yes;
  for (uint32_t id = 0; id < n0; id++) if (ask[id]) {
    const unsigned slot = fn->insts[id].kind == V2_OP_READFIRSTLANE ? 1u : 0u;
    const V2Val old = fn->args[fn->insts[id].arg_off + slot], keep = ask[id] == 2u ? L : W;
    V2Val now = keep;
    if (old != yes) {
      const V2Val two[2] = {old, keep};
      const uint32_t b = fn->insts[id].block, nid = v2EmitInst(fn, b, UINT32_MAX, V2_OP_BOOL_AND, V2_T_BOOL, 0u, 0u, two, 2u);
      if (nid == UINT32_MAX || fn->oom) { fn->oom = 1; return 0; }
      V2Block *qb = &fn->blocks[b];
      uint32_t p = qb->ninst;
      while (p-- > 0u && qb->insts[p] != nid) {}
      for (; p > 0u && qb->insts[p - 1u] != id; p--) qb->insts[p] = qb->insts[p - 1u];
      qb->insts[p] = id; qb->insts[p - 1u] = nid;
      now = fn->insts[nid].dst;
    }
    fn->args[fn->insts[id].arg_off + slot] = now;
  }
  return 1;
}

// Every W of the program that is not needed is taken out. Returns how many. The formulas in val_bdd are gone afterwards: the usual passes have to run again.
unsigned v2QuadsDead(V2Func *fn, int helpers, V2Quads *o) {
  V2Quads none;
  if (!o) o = &none;
  memset(o, 0, sizeof *o);
  if (fn->c->p->stage != GPU_PIXEL || fn->oom) return 0;
  uint8_t *left = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  const uint32_t n0 = fn->ninst;
  for (uint32_t i = 0; left && i < n0; i++) if (!qdDead(&fn->insts[i]) && fn->insts[i].kind == V2_OP_WQM && fn->insts[i].nargs == 1u && fn->insts[i].dst < fn->nval && fn->blocks[fn->insts[i].block].reachable) { left[i] = 1; o->all++; }
  for (int turn = 0; left && o->all && turn < 64; turn++) {
    const uint32_t nv = fn->nval, ni = fn->ninst;
    Qd q = {.fn = fn, .o = o, .nh = UINT32_MAX, .helpers = helpers};
    q.f = (BddId *)malloc(nv * sizeof *q.f); q.own = (BddId *)malloc(nv * sizeof *q.own); q.var = (uint32_t *)malloc(nv * sizeof *q.var); q.top = (uint8_t *)malloc(nv); q.hang = (uint8_t *)malloc(nv); q.loop = (uint8_t *)calloc(fn->nblock, 1u); q.after = (uint8_t *)malloc(fn->nblock);
    uint8_t *ask = (uint8_t *)malloc(ni);
    bddInit(&q.t);
    int did = 0;
    if (q.f && q.own && q.var && q.top && q.hang && q.loop && q.after && ask) {
      memset(q.var, 0xff, nv * sizeof *q.var);
      qdLoops(&q);
      for (uint32_t ri = 0; ri < fn->nrpo && !did; ri++) {
        const V2Block *b = &fn->blocks[fn->rpo[ri]];
        for (uint32_t k = 0; k < b->ninst && !did; k++) {
          const uint32_t id = b->insts[k];
          if (id >= n0 || !left[id]) continue;
          left[id] = 0;
          memset(ask, 0, ni);
          const char *no = qdTry(&q, &fn->insts[id], ask);
          if (no) { o->why = no; continue; }
          unsigned kept = 0;
          for (uint32_t i = 0; i < ni; i++) kept += ask[i] == 1u;
          if (!qdApply(&q, id, ask, ni)) break;
          o->gone++; o->kept += kept; did = 1;
        }
      }
    }
    bddFree(&q.t); free(q.f); free(q.own); free(q.var); free(q.top); free(q.hang); free(q.loop); free(q.after); free(ask);
    if (!did) break;
  }
  free(left);
  if (o->gone && fn->val_bdd) for (uint32_t v = 0; v < fn->nval; v++) fn->val_bdd[v] = BDD_NONE;   // made with W still in them: with the old ones the optimizer took "x and W" for the x it had known with W
  return o->gone;
}
