// Is a console lane that runs alone the same lane? dxAlone looks for a proof that every lane of a compute program ends with the same results and the same writes when any(m) is its own m and
// "the first lane's value" is its own value, as when it runs with its 63 neighbours. Then a thread can be one lane and asks nobody (LEAN_ONE_LANE, dxil_emit.c).
//
// A lane that is not in m goes through a part only because a neighbour is ("dead" there). It is the same lane if that part does nothing for it:
//   if (any(m)) R     every write in R happens only for lanes of m, and every value that leaves R is for the others the value from before R.
//   loop while any(m) the same for the rest of that turn and for all later turns: the masks at the head of the loop stay false for a lane that has left, and what leaves the loop stays as it was.
//   neighbour read    a lane reads from its own group of four (quad permutation), outside loops. A thread's group of four is the console's: lane = place in the group. Every question that decides
//                     about such a read goes to the four (keep 2): they come there together or not at all. If none of the four is in the mask the part does nothing for them, as above; if one is,
//                     all four are there, and what they read is right because the rest of the proof says each lane's values are the same.
//   first lane        the value is the same in all lanes that can be the first; or the loop goes through different values one after the other ("waterfall"): a lane waits, its state untouched,
//                     until the first lane has its value, does its turn, and leaves. Alone it does that turn at once.
// Anything else that looks at other lanes, an any() used as a number, and group memory written and read without a barrier in between (the console's lanes run in step, ours need not) end the proof.
// All of it works on the finished program with its masks as truth tables (val_bdd): "m1 is part of m2" is bddImplies.
#pragma once
#include "dxil_range.h"

// The yes or no of instruction i is "is any lane in the mask" said with a count: a ballot compared with 0, or the carry of its bit count. Gives the ballot, *none: yes means no lane.
static const V2Inst *dxBallotAsk(const V2Func *fn, const V2Inst *in, int *none) {
  *none = 0;
  if (in->kind == V2_OP_SALU && in->aux1 == 1u && in->nargs && in->aux0 < (uint32_t)V2_NSCALAR_ROWS && !strncmp(v2ScalarRows[in->aux0].name, "s_bcnt1_", 8)) {
    const V2Inst *b = &fn->insts[fn->def_inst[fn->args[in->arg_off]]];
    return b->kind == V2_OP_BALLOT ? b : NULL;
  }
  if (in->kind != V2_OP_CMP || in->nargs != 2u || (in->aux0 != V2_CMP_EQ && in->aux0 != V2_CMP_NE && in->aux0 != V2_CMP_NEQ && in->aux0 != V2_CMP_LG)) return NULL;
  const char tc = (char)(in->aux1 & 0xffu);
  if (tc == 'f' || tc == 'h' || tc == 'd') return NULL;
  const V2Inst *x = &fn->insts[fn->def_inst[fn->args[in->arg_off]]], *y = &fn->insts[fn->def_inst[fn->args[in->arg_off + 1u]]];
  if (x->kind != V2_OP_BALLOT) { const V2Inst *t = x; x = y; y = t; }
  if (x->kind != V2_OP_BALLOT || y->kind != V2_OP_CONST || y->imm64) return NULL;
  *none = in->aux0 == V2_CMP_EQ;
  return x;
}
static int dxAsksLanes(const V2Func *fn, uint32_t i) { int n; return dxBallotAsk(fn, &fn->insts[i], &n) != NULL; }
// Instruction i counts the lanes of a ballot, and nobody looks at the number: only the yes or no of the same count hangs on it.
static int dxCountUnread(const V2Func *fn, uint32_t i) {
  const V2Inst *in = &fn->insts[i];
  if (in->kind != V2_OP_SALU || in->aux1 || in->aux0 >= (uint32_t)V2_NSCALAR_ROWS || strncmp(v2ScalarRows[in->aux0].name, "s_bcnt1_", 8)) return 0;
  for (uint32_t k = 0; k < fn->ninst; k++) {
    const V2Inst *u = &fn->insts[k];
    if (u->flags & V2_F_DEAD) continue;
    for (uint32_t j = 0; j < u->nargs; j++) if (fn->args[u->arg_off + j] == in->dst && !(j == 1u && u->aux0 == in->aux0 && dxAsksLanes(fn, k) && fn->args[u->arg_off] == fn->args[in->arg_off])) return 0;
  }
  return 1;
}

// Block x of a program is come by by every lane or by none, given that this holds for the blocks in must[] whose way in is still to be looked at: each branch that decides
// whether x is reached must be the same for all lanes. An any() before such a branch keeps its question to the group (keep[]), and its own block joins must[].
// level 2: the same for the lanes of a group of four; there a count of lanes compared with none can ask too (its ballot is marked).
static int dxOneLaneWayIn(const V2Func *fn, uint32_t x, uint8_t *must, uint8_t *keep, uint8_t *seen, uint32_t *q, uint8_t level, int again) {
  for (uint32_t a = 0; a < fn->nblock; a++) {
    const V2Block *bk = &fn->blocks[a];
    if (!bk->reachable || bk->nsucc != 2u || !bk->ninst || (a == x && !again)) continue;
    int reach = 0;
    for (unsigned j = 0; j < 2u && !reach; j++) {   // can x be reached from this side before both sides meet again?
      uint32_t h = 0, t = 0;
      if (bk->succ[j] < 0 || bk->succ[j] == bk->ipdom) continue;
      memset(seen, 0, fn->nblock);
      seen[bk->succ[j]] = 1u; q[t++] = (uint32_t)bk->succ[j];
      while (h < t && !reach) {
        const V2Block *u = &fn->blocks[q[h++]];
        if (u->id == x) { reach = 1; break; }
        for (unsigned k = 0; k < u->nsucc; k++) {
          const int32_t n = u->succ[k];
          if (n >= 0 && (uint32_t)n < fn->nblock && n != bk->ipdom && !seen[n]) { seen[n] = 1u; q[t++] = (uint32_t)n; }
        }
      }
    }
    if (!reach) continue;
    const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind != V2_OP_BRANCH || !term->nargs || fn->args[term->arg_off] >= fn->nval) return 0;
    const uint32_t ci = fn->def_inst[fn->args[term->arg_off]];
    if (ci >= fn->ninst) return 0;
    int none;
    const V2Inst *ask = fn->insts[ci].kind == V2_OP_ANY ? &fn->insts[ci] : level == 2u ? dxBallotAsk(fn, &fn->insts[ci], &none) : NULL;
    if (ask) { if (keep[ask->id] != 1u) keep[ask->id] = level; must[ask->block] |= 1u; }
    else if (fn->insts[ci].uni < V2_UNI_WAVE || dxAsksLanes(fn, ci)) return 0;
    must[a] |= 1u;
  }
  return 1;
}

// Nothing in the program looks at another lane but any() and the first lane's value, and every lane comes by every barrier, or none does; no loop comes back to one.
// keep[instruction]: an any() that decides about a barrier, which still asks the whole group. NULL: the program needs its other lanes.
// proven: dxAlone looks at the program afterwards; it can take a count of lanes that is only compared with none.
// A read from the lane's own group of four, all of them there: lane = (lane & ~3) | two bits of the instruction.
static int dxQuadRead(const V2Func *fn, const V2Inst *in) {
  const gpuProgram *p = fn->c->p;
  const uint32_t threads = (p->group[0] ? p->group[0] : 1u) * (p->group[1] ? p->group[1] : 1u) * (p->group[2] ? p->group[2] : 1u);
  if (p->stage != GPU_COMPUTE || !threads || (threads & 63u)) return 0;
  return in->kind == V2_OP_WQM || (in->kind == V2_OP_DPP && !(in->aux1 & 1u) && ((in->aux0 >> 8) & 511u) < 0x100u);
}

static uint8_t *dxOneLane(const V2Func *fn, int proven) {
  const size_t nb = fn->nblock + 1u;
  uint8_t *must = (uint8_t *)calloc(nb, 4u), *keep = (uint8_t *)calloc(fn->ninst + 1u, 1u), *loop = must ? must + nb : NULL, *seen = must ? must + 2u * nb : NULL, *four = must ? must + 3u * nb : NULL;
  uint32_t *q = (uint32_t *)malloc(nb * sizeof *q);
  int ok = must && keep && q;
  for (uint32_t ri = 0; ok && ri < fn->nrpo; ri++) {   // a loop: from the block it comes back to, to the one it comes back from
    const V2Block *bk = &fn->blocks[fn->rpo[ri]];
    for (unsigned j = 0; j < bk->nsucc; j++) {
      const int32_t to = bk->succ[j];
      if (to >= 0 && (uint32_t)to < fn->nblock && fn->blocks[to].rpo <= bk->rpo)
        for (int32_t k = fn->blocks[to].rpo; k >= 0 && k <= bk->rpo && (uint32_t)k < fn->nrpo; k++) loop[fn->rpo[k]] = 1u;
    }
  }
  for (uint32_t i = 0; ok && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->flags & V2_F_DEAD) continue;
    switch (in->kind) {
      case V2_OP_BALLOT: ok = proven; break;
      case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE:
      case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE: ok = 0; break;
      case V2_OP_WQM: ok = proven && dxQuadRead(fn, in); break;   // of all lanes: asks nobody
      case V2_OP_DPP: ok = proven && dxQuadRead(fn, in) && in->block < fn->nblock; if (ok) four[in->block] |= 1u; break;
      case V2_OP_LDS_OP: if (in->aux1 == 1u || in->aux1 == 2u) ok = 0; break;
      case V2_OP_BARRIER: if (fn->c->p->stage == GPU_MESH) break;   // those of a mesh shader stand in dxMeshFinish
        if (in->block >= fn->nblock) ok = 0; else must[in->block] |= 1u; break;
      default: break;
    }
  }
  for (uint8_t level = 1; level <= 2u; level++) for (int more = 1; ok && more;) {
    uint8_t *set = level == 1u ? must : four;
    more = 0;
    for (uint32_t b = 0; ok && b < fn->nblock; b++) {
      if (set[b] != 1u) continue;
      set[b] = 3u; more = 1;   // looked at
      if ((loop[b] && !(proven && level == 1u)) || !dxOneLaneWayIn(fn, b, set, keep, seen, q, level, loop[b])) ok = 0;   // in a loop: each branch that decides about another turn is one that decides about b
    }
  }
  free(must); free(q);
  if (!ok) { free(keep); keep = NULL; }
  return keep;
}

typedef struct {
  V2Func *fn;
  uint32_t nb;
  uint8_t *body, *rest, *q8;     // blocks of the loop or part looked at; of the rest of a turn
  uint32_t *q;
  uint8_t *fine;                 // [value] a first lane's value that a waterfall loop explains
  uint8_t *seen;                 // [value] aloneEqual is at it
  uint8_t *same;                 // [value] alike in every lane of the wave (aloneAlike)
  uint8_t *busy;                 // [value] aloneStrip is at this join: coming back to it round a loop, it is itself
  const uint8_t *idle; int32_t turn;   // aloneStrip: the blocks in which the lanes looked at are dead all the time; the head of the loop whose earlier turns they may have taken
  const uint8_t *way; uint32_t from;   // aloneIf: the blocks between the question and the join, and the block that asks: a join in there that others come to as well has only the arms from there
  const uint8_t *keep;           // [instruction] questions that still go to the group or to the four: there a lane comes along without being in the mask
  BddId *head;                   // [block] of a loop's head: masks every lane is in that comes there alone (aloneHeads)
  int group;                     // dxOwnAsks: a first lane's value is always asked of the whole group, and every lane of it comes there: alike whatever it is made of
  int four;                      // aloneIf: the question goes to the group of four, neighbour reads are fine
  uint32_t *first, *who;         // [value] .. [value + 1]: the instructions that read a value
  BddId *asked;                  // [value] lanes for which aloneUnread has looked at it
  uint32_t sure[5], nsure;       // questions whose answer is yes in every lane of a compute program: is the lane on at the start, and is one of its four in a mask of all; every mask is read with that answer
  struct DxPicks *picks;         // truth tables already written out by aloneSure, or NULL: it leaves a chosen truth value as one unknown
  char *why;
} DxAlone;
enum { ALONE_PICKS = 1 << 14 };
typedef struct DxPicks { BddId of[ALONE_PICKS], is[ALONE_PICKS]; uint32_t on[16], deep; } DxPicks;   // on: the unknowns being written out right now

static int aloneNo(DxAlone *a, const char *t, uint32_t at) { if (a->why && !a->why[0]) snprintf(a->why, 96, "%s %u", t, at); return 0; }
static const V2Inst *aloneDef(const DxAlone *a, V2Val v) { return v < a->fn->nval ? &a->fn->insts[a->fn->def_inst[v]] : NULL; }
static int aloneLive(const DxAlone *a, const V2Inst *in) { return !(in->flags & V2_F_DEAD) && in->block < a->nb && a->fn->blocks[in->block].reachable; }
static BddId aloneSure(const DxAlone *a, BddId x);
static BddId aloneBdd(const DxAlone *a, V2Val v) { return v < a->fn->nval ? aloneSure(a, a->fn->val_bdd[v]) : BDD_NONE; }
// Truth table x with the answers that are sure put in, and a truth value chosen by another one (c ? p : q, one unknown in the builder's tables: "the mask if the number is small, else no lane") written out as (c and p) or (not c and q).
static BddId aloneSure(const DxAlone *a, BddId x) {
  V2Func *fn = a->fn;
  const BddId asked = x;
  if (x == BDD_NONE || x <= BDD_TRUE) return x;
  const uint32_t at = (x * 2654435761u) >> 18;   // 14 bits
  if (a->picks && a->picks->of[at] == x) return a->picks->is[at];
  for (uint32_t i = 0; i < a->nsure && x != BDD_NONE; i++) x = bddRestrict(&fn->bdd, x, a->sure[i], 1);
  if (!a->picks || x == BDD_NONE) return x;
  BddId todo[64];
  uint32_t t = 0, done = 0, pick[8], np = 0;
  if (x > BDD_TRUE) todo[t++] = x;
  while (done < t) {
    const BddNode k = fn->bdd.nodes[todo[done++]];
    const V2Val q = k.var < fn->bdd.nvars ? fn->bdd.vars[k.var].val : V2_VAL_NONE;
    const V2Inst *in = q == V2_VAL_NONE ? NULL : aloneDef(a, q);
    const BddId side[2] = {k.lo, k.hi};
    uint32_t e = 0;
    while (e < np && pick[e] != k.var) e++;
    if (e == np && np < 8u && in && in->kind == V2_OP_SELECT && in->type == V2_T_BOOL && in->nargs == 3u) pick[np++] = k.var;
    for (unsigned j = 0; j < 2u; j++) {
      uint32_t h = 0;
      if (side[j] <= BDD_TRUE) continue;
      while (h < t && todo[h] != side[j]) h++;
      if (h == t && t < 64u) todo[t++] = side[j];
    }
  }
  for (uint32_t e = 0; e < np; e++) {
    DxPicks *now = a->picks;
    uint32_t h = 0;
    while (h < now->deep && now->on[h] != pick[e]) h++;
    if (h < now->deep || h == 16u) continue;   // made of itself round a loop, or too deep: stays an unknown
    now->on[now->deep++] = pick[e];
    const V2Val *av = fn->args + aloneDef(a, fn->bdd.vars[pick[e]].val)->arg_off;
    const BddId c = aloneBdd(a, av[0]), p = aloneBdd(a, av[1]), q = aloneBdd(a, av[2]);
    now->deep--;
    if (c == BDD_NONE || p == BDD_NONE || q == BDD_NONE) continue;
    const BddId v = bddOr(&fn->bdd, bddAnd(&fn->bdd, c, p), bddAndNot(&fn->bdd, q, c)), on = bddRestrict(&fn->bdd, x, pick[e], 1), off = bddRestrict(&fn->bdd, x, pick[e], 0);
    if (v == BDD_NONE || on == BDD_NONE || off == BDD_NONE || fn->bdd.oom) continue;
    const BddId y = bddOr(&fn->bdd, bddAnd(&fn->bdd, v, on), bddAndNot(&fn->bdd, off, v));
    if (y != BDD_NONE && !fn->bdd.oom) x = y;
  }
  a->picks->of[at] = asked; a->picks->is[at] = x;
  return x;
}
static int aloneIn(const DxAlone *a, V2Val v, BddId m) { const BddId b = aloneBdd(a, v); return b != BDD_NONE && m != BDD_NONE && !a->fn->bdd.oom && bddImplies(&a->fn->bdd, b, m); }

// Is value v the answer to "is any lane in mask m"? *none: a yes means there is none.
static int aloneAsk(const DxAlone *a, V2Val v, V2Val *m, int *none) {
  const V2Inst *in = aloneDef(a, v);
  *none = 0;
  if (!in) return 0;
  if (in->kind != V2_OP_ANY && !(in = dxBallotAsk(a->fn, in, none))) return 0;
  *m = a->fn->args[in->arg_off];
  return 1;
}

// Masks that are false for a dead lane: m, and every join in set[] whose sources all are (from: only joins at the head of a loop, their value from before the loop does not count).
static int aloneArm(const DxAlone *a, const V2Inst *phi, uint32_t j) {
  const uint32_t f = a->fn->phi_blks[phi->arg_off + j];
  return !a->way || !a->way[phi->block] || f == a->from || (f < a->nb && a->way[f]);
}
static BddId aloneGrow(DxAlone *a, BddId m, const uint8_t *set, int32_t head, BddId head_m) {
  V2Func *fn = a->fn;
  uint8_t *out = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  BddId all = BDD_NONE;
  if (!out) return BDD_NONE;
  for (int more = 1; more;) {
    more = 0;
    all = m;
    for (uint32_t b = 0; b < a->nb; b++) if (set[b]) for (uint32_t k = 0; k < fn->blocks[b].nphi; k++) {
      const uint32_t id = fn->blocks[b].phis[k];
      const V2Inst *in = &fn->insts[id];
      if (out[id] || in->type != V2_T_BOOL || (in->flags & V2_F_DEAD)) continue;
      const BddId pb = aloneBdd(a, in->dst);
      if (pb == BDD_NONE) { out[id] = 1u; continue; }
      all = bddOr(&fn->bdd, all, pb);
      if (all == BDD_NONE || fn->bdd.oom) { free(out); return BDD_NONE; }
    }
    for (uint32_t b = 0; b < a->nb; b++) if (set[b]) for (uint32_t k = 0; k < fn->blocks[b].nphi; k++) {
      const uint32_t id = fn->blocks[b].phis[k];
      const V2Inst *in = &fn->insts[id];
      if (out[id] || in->type != V2_T_BOOL || (in->flags & V2_F_DEAD)) continue;
      int ok = 1;
      for (uint32_t j = 0; ok && j < in->nargs; j++) {
        const V2Val v = fn->args[in->arg_off + j];
        const uint32_t from = fn->phi_blks[in->arg_off + j];
        if ((int32_t)b == head) { if (from < a->nb && set[from]) ok = aloneIn(a, v, all) && aloneIn(a, v, head_m); }
        else ok = !aloneArm(a, in, j) || aloneIn(a, v, all);
      }
      if (!ok) { out[id] = 1u; more = 1; }
    }
  }
  free(out);
  return all;
}

// What a value is for a dead lane: writes that happen only for lanes of m fall away. The join at the head of a loop holds what earlier turns made of it, and m speaks of this turn:
// it is looked through only where the lane was dead in all of them.
enum { ALONE_STEPS = 20000 };   // joins inside joins are walked once a way; when it runs out the value stays as it is

static V2Val aloneStrip(const DxAlone *a, V2Val v, BddId m, int *steps) {
  while (v < a->fn->nval && (*steps)-- > 0) {
    const V2Inst *in = aloneDef(a, v);
    if (in->kind == V2_OP_COPY) { v = a->fn->args[in->arg_off]; continue; }
    if (in->kind == V2_OP_PSEL && in->nargs == 3u && aloneIn(a, a->fn->args[in->arg_off], m)) { v = a->fn->args[in->arg_off + 2u]; continue; }
    if (in->kind != V2_OP_PHI || (a->fn->blocks[in->block].header && (!a->idle || !a->idle[in->block] || (int32_t)in->block == a->turn))) return v;
    if (a->busy[v]) { a->busy[a->fn->nval] = 1u; return v; }
    V2Val one = V2_VAL_NONE;
    int two = 0;
    const uint8_t was = a->busy[a->fn->nval];   // the last place says whether a loop was closed
    a->busy[v] = 1u; a->busy[a->fn->nval] = 0u;
    for (uint32_t j = 0; j < in->nargs; j++) {
      if (!aloneArm(a, in, j)) continue;
      const V2Val w = aloneStrip(a, a->fn->args[in->arg_off + j], m, steps);
      if (w == v) continue;
      if (one == V2_VAL_NONE) one = w; else if (one != w) { two = 1; break; }
    }
    const uint8_t round = a->busy[a->fn->nval];
    a->busy[v] = 0u; a->busy[a->fn->nval] = round | was;
    if (two || one == V2_VAL_NONE) return v;
    if (!round) return one;
    v = one;   // it can be a join of the same loop, which now gives way too
  }
  return v;
}
static int aloneSame(const DxAlone *a, V2Val x, V2Val y) {
  if (x == y) return 1;
  const V2Inst *p = aloneDef(a, x), *r = aloneDef(a, y);
  return p && r && p->kind == V2_OP_CONST && r->kind == V2_OP_CONST && p->type == r->type && p->imm64 == r->imm64;
}

static int alonePlainWord(const V2Inst *in) {   // a compare of two whole words as they are
  const uint32_t mods = in->aux1 >> 8;
  const char tc = (char)(in->aux1 & 0xffu);
  if (in->kind != V2_OP_CMP || in->nargs != 2u || (tc != 'u' && tc != 'i')) return 0;
  return !mods || (!v2ModNeg(mods, 0) && !v2ModAbs(mods, 0) && !v2ModSext(mods, 0) && v2ModSel(mods, 0) == 6 && !v2ModNeg(mods, 1) && !v2ModAbs(mods, 1) && !v2ModSext(mods, 1) && v2ModSel(mods, 1) == 6);
}
static int alonePlainEq(const V2Inst *in) { return in->aux0 == V2_CMP_EQ && alonePlainWord(in); }

// The question went to a group of four and none of the four is in the mask, but others are: value v is 0 (false) in all four. dead: masks that are false for each of them.
// The console runs the four through the part all the same; a write there that hangs on what they read from each other does nothing if this is 0 (a group of four in the sky beside a house).
static int aloneZero(const DxAlone *a, V2Val v, BddId dead, unsigned depth, int *work) {
  const V2Func *fn = a->fn;
  if (!depth || (*work)-- <= 0) return 0;
  int steps = ALONE_STEPS;
  v = aloneStrip(a, v, dead, &steps);
  const V2Inst *in = aloneDef(a, v);
  if (!in) return 0;
  const V2Val *av = fn->args + in->arg_off;
#define Z(k) ((uint32_t)(k) < in->nargs && aloneZero(a, av[k], dead, depth - 1u, work))
  if (in->type == V2_T_BOOL && aloneIn(a, v, dead)) return 1;
  switch (in->kind) {
    case V2_OP_CONST: return in->imm64 == 0u;
    case V2_OP_COPY: return Z(0);
    case V2_OP_BOOL_AND: return Z(0) || Z(1);
    case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: return Z(0) && Z(1);
    case V2_OP_PSEL: { const BddId p = aloneBdd(a, av[0]); return p == BDD_TRUE ? Z(1) : p == BDD_FALSE ? Z(2) : Z(1) && Z(2); }
    case V2_OP_PHI: if (!in->nargs || fn->blocks[in->block].header) return 0; for (uint32_t j = 0; j < in->nargs; j++) if (aloneArm(a, in, j) && !Z(j)) return 0; return 1;
    case V2_OP_DPP: return dxQuadRead(fn, in) && Z(0);   // from one of the four, or 0
    case V2_OP_CMP: return (in->aux0 == V2_CMP_NE || in->aux0 == V2_CMP_NEQ || in->aux0 == V2_CMP_LG) && alonePlainWord(in) && Z(0) && Z(1);
    case V2_OP_VALU: {
      if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS || in->type == V2_T_BOOL) return 0;
      for (unsigned k = 0; k < 3u && k < in->nargs; k++) if (((in->aux1 >> (6u * k)) & 63u) != 0x30u) return 0;
      const char *nm = v2VectorRows[in->aux0].name;
      if (!strcmp(nm, "v_mov_b32")) return Z(0);
      if (!strcmp(nm, "v_and_b32")) return Z(0) || Z(1);
      if (!strcmp(nm, "v_or_b32")) return Z(0) && Z(1);
      if (!strcmp(nm, "v_or3_b32")) return Z(0) && Z(1) && Z(2);
      if (!strcmp(nm, "v_lshlrev_b32") || !strcmp(nm, "v_lshrrev_b32")) return Z(1);
      if (!strcmp(nm, "v_and_or_b32")) return (Z(0) || Z(1)) && Z(2);
      return 0;
    }
    default: return 0;
  }
#undef Z
}

static int aloneWrites(DxAlone *a, const uint8_t *set, BddId m, int ends) {
  V2Func *fn = a->fn;
  int work = 4000;
  if (a->four) a->idle = NULL;
  for (uint32_t b = 0; b < a->nb; b++) if (set[b]) for (uint32_t k = 0; k < fn->blocks[b].ninst; k++) {
    const V2Inst *in = &fn->insts[fn->blocks[b].insts[k]];
    if (!(in->flags & V2_F_DEAD) && !a->four && in->kind == V2_OP_DPP) return aloneNo(a, "neighbour read where not every lane comes", b);
    if ((in->flags & V2_F_DEAD) || !(in->flags & V2_F_SIDE_FX) || in->kind == V2_OP_FENCE || in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH) continue;
    if (in->kind == V2_OP_BARRIER) return aloneNo(a, "barrier for others", b);
    if (in->kind == V2_OP_END) { if (ends) continue; return aloneNo(a, "end for others", b); }
    if (!(in->flags & V2_F_HAS_EXEC) || !in->nargs || (!aloneIn(a, fn->args[in->arg_off + in->nargs - 1u], m) && !(a->four && aloneZero(a, fn->args[in->arg_off + in->nargs - 1u], m, 24u, &work)))) return aloneNo(a, "write for others", b);
  }
  return 1;
}

// No lane of d ever looks at value v. The optimiser keeps such sets too (val_demand), but joined and made coarser; here each reader is followed by itself and the set gets smaller at each choice.
static int aloneUnread(DxAlone *a, V2Val v, BddId d, unsigned depth, int *work) {
  V2Func *fn = a->fn;
  if (d == BDD_FALSE) return 1;
  if (d == BDD_NONE || !depth || v >= fn->nval) return 0;
  if (a->asked[v] != BDD_NONE) {
    if (bddImplies(&fn->bdd, d, a->asked[v])) return 1;   // looked at before, or being looked at
    d = bddOr(&fn->bdd, d, a->asked[v]);
    if (d == BDD_NONE) return 0;
  }
  a->asked[v] = d;
  for (uint32_t i = a->first[v]; i < a->first[v + 1u]; i++) {
    const V2Inst *u = &fn->insts[a->who[i]];
    const V2Val *av = fn->args + u->arg_off;
    if (!aloneLive(a, u)) continue;
    if ((*work)-- <= 0) return 0;
    const int nb = u->kind == V2_OP_DPP || u->kind == V2_OP_WQM;
    if (nb || (u->flags & V2_F_SIDE_FX && !(u->flags & V2_F_HAS_EXEC))) return 0;
    switch (u->kind) {
      case V2_OP_PSEL: {
        const BddId p = aloneBdd(a, av[0]);
        if (p == BDD_NONE) return 0;
        if (av[0] == v && !aloneUnread(a, u->dst, d, depth - 1u, work)) return 0;
        if (av[1] == v && !aloneUnread(a, u->dst, bddAnd(&fn->bdd, d, p), depth - 1u, work)) return 0;
        if (av[2] == v && !aloneUnread(a, u->dst, bddAndNot(&fn->bdd, d, p), depth - 1u, work)) return 0;
        break;
      }
      case V2_OP_BOOL_AND: {
        const V2Val o = av[0] == v ? av[1] : av[0];
        const BddId p = aloneBdd(a, o);
        if (!aloneUnread(a, u->dst, o == v || p == BDD_NONE ? d : bddAnd(&fn->bdd, d, p), depth - 1u, work)) return 0;
        break;
      }
      case V2_OP_PHI: {
        const V2Block *b = &fn->blocks[u->block];
        if (b->header) return 0;
        for (uint32_t k = 0; k < u->nargs; k++) {
          if (av[k] != v) continue;
          const uint32_t from = fn->phi_blks[u->arg_off + k];
          BddId e = d;
          if (from >= a->nb) return 0;
          const V2Block *f = &fn->blocks[from];
          const V2Inst *t = f->ninst ? &fn->insts[f->insts[f->ninst - 1u]] : NULL;
          V2Val m = V2_VAL_NONE;
          int none = 0;
          // the short way past if (any(m)): no lane is in m
          if (t && t->kind == V2_OP_BRANCH && f->nsucc == 2u && f->succ[0] != f->succ[1] && aloneAsk(a, fn->args[t->arg_off], &m, &none) && f->succ[(t->aux0 != 0u) ^ none ^ 1] == (int32_t)u->block) {
            const BddId x = aloneBdd(a, m);
            if (x != BDD_NONE) e = bddAndNot(&fn->bdd, d, x);
          }
          if (!aloneUnread(a, u->dst, e, depth - 1u, work)) return 0;
        }
        break;
      }
      case V2_OP_SELECT: case V2_OP_COPY: case V2_OP_BITCAST: case V2_OP_EXTRACT_LO: case V2_OP_EXTRACT_HI: case V2_OP_RESULT_PART: case V2_OP_BOOL_NOT: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR:
      case V2_OP_VALU: case V2_OP_MUL_LEGACY: case V2_OP_MAD_LEGACY: case V2_OP_CMP:
        if (u->dst >= fn->nval || !aloneUnread(a, u->dst, d, depth - 1u, work)) return 0;
        break;
      case V2_OP_IMG_OP: case V2_OP_BUF_LOAD: case V2_OP_BUF_STORE: case V2_OP_BD_LOAD: case V2_OP_BD_STORE: case V2_OP_LDS_OP: {   // read or written only for the lanes of its mask, the last word
        const char *nm = u->kind == V2_OP_IMG_OP ? fn->c->op[u->aux0].i.row->name : "";
        if (!(u->flags & V2_F_HAS_EXEC) || av[u->nargs - 1u] == v) return 0;
        if (u->kind == V2_OP_IMG_OP && (!strcmp(nm, "image_get_lod") || (!strncmp(nm, "image_sample", 12) && !strstr(nm, "_l") && !strstr(nm, "_d")))) return 0;   // its neighbours count
        const BddId x = aloneBdd(a, av[u->nargs - 1u]);
        if (x == BDD_NONE || !bddDisjoint(&fn->bdd, d, x)) return 0;
        break;
      }
      default: return 0;
    }
  }
  return 1;
}
// What holds in every lane once one lane says yes to m: a condition that is alike in all of them (aloneAlike) and that m takes for granted. any(lanes AND scalar condition): nobody goes there unless the condition holds.
static BddId aloneTold(DxAlone *a, BddId m) {
  BddTab *t = &a->fn->bdd;
  BddId all = BDD_TRUE;
  const uint32_t n = t->nvars;
  for (uint32_t i = 0; a->same && i < n && all != BDD_NONE; i++) {
    const V2Val v = t->vars[i].val;
    if (v >= a->fn->nval || a->fn->val_bdd[v] == BDD_NONE) continue;
    const BddId x = a->fn->val_bdd[v];
    if (!a->same[v]) {   // choice(scalar condition, these lanes, those lanes): a lane in m whose answer is not that of the second side shows that the condition holds, and then every lane has the first side; and the other way round
      const V2Inst *d = &a->fn->insts[a->fn->def_inst[v]];
      const V2Val *av = a->fn->args + d->arg_off;
      if (d->kind != V2_OP_SELECT || d->nargs != 3u || av[0] >= a->fn->nval || !a->same[av[0]]) continue;
      for (unsigned k = 0; k < 2u && all != BDD_NONE; k++) {
        const BddId here = aloneBdd(a, av[1u + k]), there = aloneBdd(a, av[2u - k]);
        const BddId apart = here == BDD_NONE || there == BDD_NONE ? BDD_NONE : bddXor(t, x, there), off = apart == BDD_NONE ? BDD_NONE : bddXor(t, x, here);
        if (off != BDD_NONE && bddImplies(t, m, apart)) all = bddAndNot(t, all, off);
      }
      continue;
    }
    if (bddImplies(t, m, x)) all = bddAnd(t, all, x);
    else { const BddId no = bddNot(t, x); if (no != BDD_NONE && bddImplies(t, m, no)) all = bddAnd(t, all, no); }
  }
  return all;
}
// Lanes that are not in m do not look at v.
static int aloneOthers(DxAlone *a, V2Val v, BddId m) {
  const V2Func *fn = a->fn;
  int work = 20000;
  if (!a->first) {
    a->first = (uint32_t *)calloc(fn->nval + 2u, sizeof *a->first);
    if (!a->first) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < fn->ninst; i++) if (aloneLive(a, &fn->insts[i])) for (uint32_t k = 0; k < fn->insts[i].nargs; k++) { const V2Val x = fn->args[fn->insts[i].arg_off + k]; if (x < fn->nval) a->first[x + 2u]++, n++; }
    a->who = (uint32_t *)malloc((n + 1u) * sizeof *a->who); a->asked = (BddId *)malloc((fn->nval + 1u) * sizeof *a->asked);
    if (!a->who || !a->asked) { free(a->who); free(a->asked); free(a->first); a->first = a->who = NULL; a->asked = NULL; return 0; }
    for (uint32_t x = 2; x <= fn->nval + 1u; x++) a->first[x] += a->first[x - 1u];
    for (uint32_t i = 0; i < fn->ninst; i++) if (aloneLive(a, &fn->insts[i])) for (uint32_t k = 0; k < fn->insts[i].nargs; k++) { const V2Val x = fn->args[fn->insts[i].arg_off + k]; if (x < fn->nval) a->who[a->first[x + 1u]++] = i; }
  }
  for (uint32_t x = 0; x < fn->nval; x++) a->asked[x] = BDD_NONE;
  const BddId told = aloneTold(a, m), not = bddNot(&a->fn->bdd, m);
  return aloneUnread(a, v, told == BDD_NONE || not == BDD_NONE ? not : bddAnd(&a->fn->bdd, not, told), 300u, &work);
}

// What looks at other lanes or ends the program.
static int aloneCrosses(const V2Inst *in) {
  switch (in->kind) {
    case V2_OP_ANY: case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE:
    case V2_OP_WQM: case V2_OP_MBCNT: case V2_OP_BARRIER: case V2_OP_LDS_OP: case V2_OP_KILL: case V2_OP_SENDMSG: case V2_OP_END: case V2_OP_SET_MODE: return 1;
    default: return 0;
  }
}
// if (any(m)) R else S, block b, where m is E and C and C is made only of conditions alike in all lanes. A lane of E gets the answer C, alone or in the group: it is one of those asked. Any other lane now always goes
// through S: so neither side may do anything for it, S has no loop it could stay in and asks nobody, and it never reads what comes out where both meet.
static int aloneFork(DxAlone *a, uint32_t b, int turned, BddId m, const uint8_t *own) {
  V2Func *fn = a->fn;
  BddTab *t = &fn->bdd;
  const V2Block *bk = &fn->blocks[b];
  const int32_t join = bk->ipdom;
  if (!a->same || (uint32_t)join >= a->nb || bk->succ[0] < 0 || bk->succ[1] < 0 || bk->succ[0] == join || bk->succ[1] == join) return aloneNo(a, "fork without a join", b);
  // A mask picked by a condition alike in all lanes, "scalar condition ? these lanes : those", says itself what it is made of: in its place stands that, so that the condition is seen.
  for (uint32_t i = 0, nv = t->nvars; i < nv && m != BDD_NONE; i++) {
    const V2Inst *d = aloneDef(a, t->vars[i].val);
    if (!d || d->kind != V2_OP_SELECT || d->type != V2_T_BOOL || d->nargs != 3u || !a->same[fn->args[d->arg_off]]) continue;
    const BddId no = bddRestrict(t, m, i, 0), yes = bddRestrict(t, m, i, 1);
    if (no == yes) continue;
    const BddId x = aloneBdd(a, fn->args[d->arg_off]), these = aloneBdd(a, fn->args[d->arg_off + 1u]), those = aloneBdd(a, fn->args[d->arg_off + 2u]);
    if (x == BDD_NONE || these == BDD_NONE || those == BDD_NONE) continue;
    const BddId is = bddOr(t, bddAnd(t, x, these), bddAndNot(t, those, x));
    m = is == BDD_NONE || no == BDD_NONE || yes == BDD_NONE ? BDD_NONE : bddOr(t, bddAnd(t, yes, is), bddAndNot(t, no, is));
  }
  if (m == BDD_NONE || t->oom) return aloneNo(a, "truth table", b);
  BddId e = m, c = m;   // m without the conditions alike in all lanes, and m without the others (either value will do). Not by bddExistsGe: that one remembers its answers by m and the limit alone, whatever the list says
  for (uint32_t i = 0, nv = t->nvars; i < nv && e != BDD_NONE && c != BDD_NONE; i++) {
    BddId *x = t->vars[i].val < fn->nval && a->same[t->vars[i].val] ? &e : &c;
    const BddId no = bddRestrict(t, *x, i, 0), yes = bddRestrict(t, *x, i, 1);
    *x = no == BDD_NONE || yes == BDD_NONE ? BDD_NONE : bddOr(t, no, yes);
  }
  const BddId both = e == BDD_NONE || c == BDD_NONE ? BDD_NONE : bddAnd(t, e, c);
  if (both == BDD_NONE || t->oom || !bddImplies(t, both, m) || !bddImplies(t, m, both)) return aloneNo(a, "fork: not lanes and a common condition", b);
  const BddId no = bddNot(t, c), fine = no == BDD_NONE ? BDD_NONE : bddOr(t, e, no);   // without C the answer is no for all and for each: only lanes outside E, with C, go another way than before
  if (fine == BDD_NONE || t->oom) return aloneNo(a, "truth table", b);
  BddId dead = fine;   // lanes that do nothing on either side are those outside this
  for (int side = 0; side < 2; side++) {
    const int32_t in = bk->succ[side ? turned : !turned];
    uint32_t h = 0, n = 0;
    memset(a->body, 0, a->nb);
    a->body[in] = 1u; a->q[n++] = (uint32_t)in;
    while (h < n) {
      const V2Block *u = &fn->blocks[a->q[h++]];
      if (!u->reachable || !u->nsucc || !v2Dominates(fn, (uint32_t)in, u->id) || (!side && u->header)) return aloneNo(a, "fork with another way in or out", b);
      for (unsigned j = 0; j < u->nsucc; j++) { const int32_t x = u->succ[j]; if (x < 0) return 0; if (x != join && !a->body[x]) { a->body[x] = 1u; a->q[n++] = (uint32_t)x; } }
    }
    if (!side) for (uint32_t i = 0; i < fn->ninst; i++) if (aloneLive(a, &fn->insts[i]) && a->body[fn->insts[i].block] && !own[i] && aloneCrosses(&fn->insts[i])) return aloneNo(a, "fork: the other side asks", fn->insts[i].src_op);
    a->way = a->body; a->from = b;
    const BddId on = aloneGrow(a, fine, a->body, -1, BDD_NONE);
    if (on == BDD_NONE || !aloneWrites(a, a->body, on, 0)) return aloneNo(a, "fork: a side does something", b);
    dead = bddOr(t, dead, on);
    if (dead == BDD_NONE || t->oom) return aloneNo(a, "truth table", b);
  }
  const V2Block *j = &fn->blocks[join];
  for (uint32_t k = 0; k < j->nphi; k++) {
    const V2Inst *phi = &fn->insts[j->phis[k]];
    if (phi->flags & V2_F_DEAD) continue;
    if (phi->dst < fn->nval_demand && fn->val_demand[phi->dst] != BDD_NONE && bddImplies(t, aloneSure(a, fn->val_demand[phi->dst]), fine)) continue;
    if (phi->type == V2_T_BOOL) { const BddId x = aloneBdd(a, phi->dst); if (x != BDD_NONE && bddImplies(t, x, fine)) continue; }   // no for such a lane, either way
    V2Val one = V2_VAL_NONE;   // or such a lane gets the same value whichever way it comes
    int same = 1;
    a->way = a->idle = NULL; a->turn = -1;
    for (uint32_t i = 0; same && i < phi->nargs; i++) {
      int steps = ALONE_STEPS;
      const V2Val v = aloneStrip(a, fn->args[phi->arg_off + i], dead, &steps);
      if (!i) one = v; else same = aloneSame(a, v, one);
    }
    if (same && phi->nargs) continue;
    if (!aloneOthers(a, phi->dst, fine)) return aloneNo(a, "fork: value for others", phi->dst);
  }
  return 1;
}

// if (any(m)) R, block b
static int aloneIfIn(DxAlone *a, uint32_t b, int turned, BddId m) {
  V2Func *fn = a->fn;
  const V2Block *bk = &fn->blocks[b];
  const int32_t join = bk->ipdom, act = bk->succ[turned], skip = bk->succ[!turned];
  if (act < 0 || skip < 0) return aloneNo(a, "if without a side", b);
  int ends = fn->blocks[skip].nsucc == 0u;   // the other side is the end of the program and nothing else: R may go on to the end
  for (uint32_t k = 0; ends && k < fn->blocks[skip].ninst; k++) { const V2Inst *in = &fn->insts[fn->blocks[skip].insts[k]]; if (!(in->flags & V2_F_DEAD) && (in->flags & V2_F_SIDE_FX) && in->kind != V2_OP_END && in->kind != V2_OP_FENCE) ends = 0; }
  if (!ends && ((uint32_t)join >= a->nb || skip != join || act == join)) return aloneNo(a, "if with two sides", b);
  uint32_t h = 0, t = 0;
  memset(a->body, 0, a->nb);
  a->body[act] = 1u; a->q[t++] = (uint32_t)act;
  while (h < t) {
    const V2Block *u = &fn->blocks[a->q[h++]];
    if (!u->reachable || (!u->nsucc && !ends) || (!v2Dominates(fn, (uint32_t)act, u->id) && (u->header || u->rpo <= bk->rpo || !fn->reducible))) return aloneNo(a, "if with another way in or out", b);
    for (unsigned j = 0; j < u->nsucc; j++) { const int32_t n = u->succ[j]; if (n != (ends ? skip : join) && !a->body[n]) { a->body[n] = 1u; a->q[t++] = (uint32_t)n; } }
  }
  a->way = a->body; a->from = b;
  const BddId dead = aloneGrow(a, m, a->body, -1, BDD_NONE);
  if (dead == BDD_NONE) return aloneNo(a, "truth table", b);
  if (!aloneWrites(a, a->body, dead, ends)) return 0;
  a->idle = a->body; a->turn = -1;
  if (ends) return 1;
  const V2Block *j = &fn->blocks[join];
  for (uint32_t k = 0; k < j->nphi; k++) {
    const V2Inst *phi = &fn->insts[j->phis[k]];
    if (phi->flags & V2_F_DEAD) continue;
    if (phi->dst < fn->nval_demand && fn->val_demand[phi->dst] != BDD_NONE && bddImplies(&fn->bdd, aloneSure(a, fn->val_demand[phi->dst]), m)) continue;
    V2Val old = V2_VAL_NONE;
    for (uint32_t i = 0; i < phi->nargs; i++) if (fn->phi_blks[phi->arg_off + i] == b) old = fn->args[phi->arg_off + i];
    if (old == V2_VAL_NONE) return aloneNo(a, "join without the short way", b);
    const int isbool = phi->type == V2_T_BOOL;
    int steps = ALONE_STEPS;
    const V2Val so = aloneStrip(a, old, dead, &steps);
    for (uint32_t i = 0; i < phi->nargs; i++) {
      const uint32_t from = fn->phi_blks[phi->arg_off + i];
      const V2Val v = fn->args[phi->arg_off + i];
      if (from >= a->nb || !a->body[from]) continue;
      if (isbool) {   // the same truth value for a dead lane
        const BddId x = aloneBdd(a, v), y = aloneBdd(a, old);
        if (x != BDD_NONE && y != BDD_NONE) { const BddId d = bddXor(&fn->bdd, x, y); if (d != BDD_NONE && bddImplies(&fn->bdd, d, dead)) continue; }
      }
      steps = ALONE_STEPS;
      if (!aloneSame(a, aloneStrip(a, v, dead, &steps), so)) { if (aloneOthers(a, phi->dst, m)) break; return aloneNo(a, "value for others", phi->dst); }
    }
  }
  return 1;
}

static int aloneIf(DxAlone *a, uint32_t b, int turned, BddId m) { const int ok = aloneIfIn(a, b, turned, m); a->way = NULL; return ok; }
static int aloneForked(DxAlone *a, uint32_t b, int turned, BddId m, const uint8_t *own) { const int ok = aloneFork(a, b, turned, m, own); a->way = NULL; return ok; }

// What leaves the loop, for a lane that left at block e of turn k (its value there: ve) while the others go on and leave later from block x (value vx).
static V2Val aloneThen(DxAlone *a, uint32_t head, V2Val v, BddId m, int later) { int s = ALONE_STEPS; a->idle = later ? a->body : a->rest; a->turn = (int32_t)head; return aloneStrip(a, v, m, &s); }
static int aloneStays(DxAlone *a, uint32_t head, V2Val ve, V2Val vx, int in_rest, BddId now, BddId later) {
  const V2Func *fn = a->fn;
  const V2Val at = aloneThen(a, head, ve, now, 0);
  if (in_rest && !aloneSame(a, aloneThen(a, head, vx, now, 0), at)) return 0;
  const V2Val l = aloneThen(a, head, vx, later, 1);
  const V2Inst *d = aloneDef(a, l);
  if (!d) return 0;
  if (d->kind == V2_OP_CONST || !a->body[d->block]) return aloneSame(a, l, at);
  if (d->kind != V2_OP_PHI || d->block != head) return 0;
  for (uint32_t i = 0; i < d->nargs; i++) {
    const uint32_t from = fn->phi_blks[d->arg_off + i];
    if (from >= a->nb || !a->body[from]) continue;
    const V2Val back = fn->args[d->arg_off + i];
    const V2Val first = aloneThen(a, head, back, now, 0);
    const V2Val then = aloneThen(a, head, back, later, 1);
    if (!aloneSame(a, first, at) || then != l) return 0;
  }
  return 1;
}

static int aloneBody(DxAlone *a, uint32_t head) {   // the blocks of the loop; 0: not one head
  const V2Func *fn = a->fn;
  uint32_t t = 0;
  memset(a->body, 0, a->nb);
  a->body[head] = 1u;
  for (uint32_t k = 0; k < fn->blocks[head].npred; k++) { const uint32_t p = fn->blocks[head].preds[k]; if (fn->blocks[p].reachable && v2Dominates(fn, head, p) && !a->body[p]) { a->body[p] = 1u; a->q[t++] = p; } }
  while (t) { const V2Block *u = &fn->blocks[a->q[--t]]; for (uint32_t k = 0; k < u->npred; k++) { const uint32_t p = u->preds[k]; if (fn->blocks[p].reachable && !a->body[p]) { a->body[p] = 1u; a->q[t++] = p; } } }
  return 1;
}

// Leave the loop at head unless any(m), block e
static int aloneLeave(DxAlone *a, uint32_t head, uint32_t e, int turned, BddId m) {
  V2Func *fn = a->fn;
  const V2Block *bk = &fn->blocks[e];
  const int32_t on = bk->succ[turned], out = bk->succ[!turned];
  if (on < 0 || out < 0 || !a->body[on] || a->body[out]) return aloneNo(a, "leaves when any wants to", e);
  uint32_t t = 0;
  memset(a->rest, 0, a->nb);
  if ((uint32_t)on != head) { a->rest[on] = 1u; a->q[t++] = (uint32_t)on; }
  while (t) { const V2Block *u = &fn->blocks[a->q[--t]]; for (unsigned j = 0; j < u->nsucc; j++) { const int32_t n = u->succ[j]; if (a->body[n] && (uint32_t)n != head && !a->rest[n]) { a->rest[n] = 1u; a->q[t++] = (uint32_t)n; } } }
  const BddId now = aloneGrow(a, m, a->rest, -1, BDD_NONE);
  const BddId later = now == BDD_NONE ? BDD_NONE : aloneGrow(a, BDD_FALSE, a->body, (int32_t)head, now);
  if (later == BDD_NONE) return aloneNo(a, "truth table", e);
  if (!aloneWrites(a, a->rest, now, 0) || !aloneWrites(a, a->body, later, 0)) return 0;
  for (uint32_t x = 0; x < a->nb; x++) {   // every way out of the loop leads to the same block
    if (!a->body[x]) continue;
    for (unsigned j = 0; j < fn->blocks[x].nsucc; j++) { const int32_t n = fn->blocks[x].succ[j]; if (!a->body[n] && n != out) return aloneNo(a, "loop with two ends", x); }
  }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!aloneLive(a, in) || a->body[in->block]) continue;
    if (in->kind == V2_OP_PHI && in->block == (uint32_t)out) {
      V2Val ve = V2_VAL_NONE;
      if (in->dst < fn->nval_demand && fn->val_demand[in->dst] == BDD_FALSE) continue;
      for (uint32_t j = 0; j < in->nargs; j++) if (fn->phi_blks[in->arg_off + j] == e) ve = fn->args[in->arg_off + j];
      for (uint32_t j = 0; j < in->nargs; j++) {
        const uint32_t x = fn->phi_blks[in->arg_off + j];
        if (x < a->nb && a->body[x] && (ve == V2_VAL_NONE || !aloneStays(a, head, ve, fn->args[in->arg_off + j], x != e && a->rest[x], now, later))) return aloneNo(a, "value after the loop", e);
      }
      continue;
    }
    for (uint32_t j = 0; j < in->nargs; j++) {
      const V2Val v = fn->args[in->arg_off + j];
      const V2Inst *d = aloneDef(a, v);
      if (!d || !a->body[d->block] || d->kind == V2_OP_CONST) continue;
      if (v < fn->nval_demand && fn->val_demand[v] == BDD_FALSE) continue;
      int others = 0;   // another way out in the rest of the turn
      for (uint32_t x = 0; x < a->nb; x++) if (a->rest[x]) for (unsigned s = 0; s < fn->blocks[x].nsucc; s++) others |= !a->body[fn->blocks[x].succ[s]];
      if (!aloneStays(a, head, v, v, others, now, later)) return aloneNo(a, "value used after the loop", e);
    }
  }
  return 1;
}

// Masks a lane that runs alone is in at block b: those of every if (any(m)) it went into on the way there.
// The question of a branch, when the lane answers it for itself.
static int aloneOwn(const DxAlone *a, const V2Inst *term, V2Val *mask, int *none) {
  int no = 0;
  if (term->kind != V2_OP_BRANCH || !term->nargs || !aloneAsk(a, a->fn->args[term->arg_off], mask, none)) return 0;
  const V2Inst *who = aloneDef(a, a->fn->args[term->arg_off]);
  if (who && who->kind != V2_OP_ANY) who = dxBallotAsk(a->fn, who, &no);
  return who && (!a->keep || !a->keep[who->id]);
}
static BddId aloneHere(DxAlone *a, uint32_t b) {
  V2Func *fn = a->fn;
  BddId all = a->head[b];
  for (int32_t d = fn->blocks[b].idom, n = 0; d >= 0 && (uint32_t)d < a->nb && n < 4096; n++) {
    const V2Block *bk = &fn->blocks[d];
    if (bk->nsucc == 2u && bk->ninst && (uint32_t)d != b) {
      const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
      V2Val mask = V2_VAL_NONE;
      int none = 0;
      const int ask = aloneOwn(a, term, &mask, &none);
      const int32_t in = bk->succ[(term->aux0 != 0u) ^ none];
      if (ask && bk->succ[0] != bk->succ[1] && in >= 0 && fn->blocks[in].npred == 1u && v2Dominates(fn, (uint32_t)in, b)) {
        const BddId m = aloneBdd(a, mask), x = m == BDD_NONE ? BDD_NONE : bddAnd(&fn->bdd, all, m);
        if (x != BDD_NONE) all = x;
      }
    }
    if (bk->header && (uint32_t)d != b) { const BddId x = bddAnd(&fn->bdd, all, a->head[d]); if (x != BDD_NONE) all = x; }
    if (bk->idom == d) break;
    d = bk->idom;
  }
  return all;
}
// Masks joined at the head of a loop that are true for every lane that comes there alone: true on each way in, and true on each way back if all of them were true before. All loops together, the largest such set.
static int aloneHeads(DxAlone *a) {
  V2Func *fn = a->fn;
  uint8_t *out = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  int more = 1;
  if (!out) return 0;
  while (more) {
    more = 0;
    for (uint32_t b = 0; b < a->nb; b++) {   // taken for granted in this round
      const V2Block *bk = &fn->blocks[b];
      BddId all = BDD_TRUE;
      for (uint32_t k = 0; bk->header && bk->reachable && k < bk->nphi; k++) {
        const V2Inst *phi = &fn->insts[bk->phis[k]];
        if (out[phi->id]) continue;
        const BddId x = phi->type == V2_T_BOOL && !(phi->flags & V2_F_DEAD) && phi->nargs ? aloneBdd(a, phi->dst) : BDD_NONE, y = x == BDD_NONE ? BDD_NONE : bddAnd(&fn->bdd, all, x);
        if (y == BDD_NONE || y == BDD_FALSE) out[phi->id] = 1u; else all = y;
      }
      a->head[b] = all;
    }
    for (uint32_t b = 0; b < a->nb; b++) {
      const V2Block *bk = &fn->blocks[b];
      for (uint32_t k = 0; bk->header && bk->reachable && k < bk->nphi; k++) {
        const V2Inst *phi = &fn->insts[bk->phis[k]];
        for (uint32_t j = 0; !out[phi->id] && j < phi->nargs; j++) {
          const uint32_t from = fn->phi_blks[phi->arg_off + j];
          const BddId v = aloneBdd(a, fn->args[phi->arg_off + j]);
          if (v == BDD_TRUE) continue;
          BddId here = v != BDD_NONE && from < a->nb && fn->blocks[from].ninst ? aloneHere(a, from) : BDD_NONE;
          if (here == BDD_NONE) { out[phi->id] = 1u; more = 1; continue; }
          const V2Block *f = &fn->blocks[from];
          const V2Inst *term = &fn->insts[f->insts[f->ninst - 1u]];
          V2Val m = V2_VAL_NONE;
          int none = 0;
          if (f->nsucc == 2u && f->succ[0] != f->succ[1] && aloneOwn(a, term, &m, &none)) {   // the answer that leads here
            const BddId x = aloneBdd(a, m), y = x == BDD_NONE ? BDD_NONE : f->succ[(term->aux0 != 0u) ^ none] == (int32_t)b ? x : bddNot(&fn->bdd, x), z = y == BDD_NONE ? BDD_NONE : bddAnd(&fn->bdd, here, y);
            if (z != BDD_NONE) here = z;
          }
          if (!bddImplies(&fn->bdd, here, v)) { out[phi->id] = 1u; more = 1; }
        }
      }
    }
  }
  free(out);
  return 1;
}

// Values every lane of the wave holds alike, in the program as it is and just as well where each lane answers its own questions: made of numbers, of what the group is given and of reads at the same place, by
// the same steps. A question counts if its mask is alike (its answer is then the mask itself, whoever is asked), a first lane's value if the value and the mask are. A join counts if everything that comes in
// is alike and so is every branch that decides from where it is come to. The largest such set, loops included: of the values that differ between two lanes, the first one to do so would need a step, a read or
// a way that is not alike, and has none.
static uint8_t *aloneAlike(const DxAlone *a) {
  const V2Func *fn = a->fn;
  uint8_t *same = (uint8_t *)malloc(fn->nval + 1u);
  if (!same) return NULL;
  memset(same, 1, fn->nval + 1u);
  const uint32_t nb = fn->nblock;
  uint8_t *steer = (uint8_t *)calloc((size_t)nb * nb + 1u, 1u);   // [a * nb + x]: the branch at a's end decides from where, or whether, x is come to
  uint32_t *q = (uint32_t *)malloc((nb + 1u) * sizeof *q);
  if (!steer || !q) { free(steer); free(q); free(same); return NULL; }
  for (uint32_t b = 0; b < nb; b++) {
    const V2Block *bk = &fn->blocks[b];
    uint8_t *to = steer + (size_t)b * nb;
    uint32_t h = 0, t = 0;
    if (!bk->reachable || bk->nsucc < 2u) continue;
    for (unsigned k = 0; k < bk->nsucc; k++) { const int32_t n = bk->succ[k]; if (n >= 0 && (uint32_t)n < nb && !to[n]) { to[n] = 1u; if (n != bk->ipdom) q[t++] = (uint32_t)n; } }
    while (h < t) {
      const V2Block *u = &fn->blocks[q[h++]];
      for (unsigned k = 0; k < u->nsucc; k++) { const int32_t n = u->succ[k]; if (n >= 0 && (uint32_t)n < nb && !to[n]) { to[n] = 1u; if (n != bk->ipdom) q[t++] = (uint32_t)n; } }
    }
  }
  free(q);
  for (int more = 1; more;) {
    more = 0;
    for (uint32_t v = 0; v < fn->nval; v++) {
      const V2Inst *in = &fn->insts[fn->def_inst[v]];
      if (!same[v]) continue;
      const V2Val *av = fn->args + in->arg_off;
      int ok = 0, all = 0;
      switch (in->kind) {
        case V2_OP_CONST: case V2_OP_NONHELPER: case V2_OP_USER_PTR: case V2_OP_RODATA_ADDR: ok = 1; break;
        case V2_OP_PARAM: ok = in->uni >= V2_UNI_WAVE; break;
        case V2_OP_PSEL: { const BddId p = aloneBdd(a, av[0]); if (p == BDD_TRUE) ok = same[av[1]]; else if (p == BDD_FALSE) ok = same[av[2]]; else all = 1; break; }
        case V2_OP_BD_LOAD: case V2_OP_BUF_LOAD: case V2_OP_GLOBAL_LOAD: case V2_OP_SMEM_LOAD: case V2_OP_IMG_OP:
          if (in->flags & (V2_F_SIDE_FX | V2_F_COHERENT)) break;
          if (in->kind == V2_OP_IMG_OP) {
            const char *nm = fn->c->op[in->aux0].i.row->name;
            if (strncmp(nm, "image_load", 10) && !(!strncmp(nm, "image_sample", 12) && strstr(nm, "_lz")) && !(!strncmp(nm, "image_gather4", 13) && strstr(nm, "_lz"))) break;
          }
          all = (in->flags & V2_F_HAS_EXEC) || in->kind == V2_OP_SMEM_LOAD; break;
        case V2_OP_PHI:
          all = 1;
          for (uint32_t b = 0; all && b < nb; b++) if (steer[(size_t)b * nb + in->block]) {
            const V2Block *bk = &fn->blocks[b];
            const V2Inst *term = bk->ninst ? &fn->insts[bk->insts[bk->ninst - 1u]] : NULL;
            if (!term || term->kind != V2_OP_BRANCH || !term->nargs || fn->args[term->arg_off] >= fn->nval || !same[fn->args[term->arg_off]]) all = 0;
          }
          break;
        case V2_OP_ANY: all = 1; break;
        case V2_OP_READFIRSTLANE: ok = a->group; all = !ok; break;
        case V2_OP_SELECT: case V2_OP_COPY: case V2_OP_BITCAST: case V2_OP_PACK2: case V2_OP_EXTRACT_LO: case V2_OP_EXTRACT_HI: case V2_OP_RESULT_PART: case V2_OP_SALU: case V2_OP_VALU:
        case V2_OP_BOOL_NOT: case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR:
        case V2_OP_MUL_LEGACY: case V2_OP_MAD_LEGACY: case V2_OP_CMP: case V2_OP_CARRY_ADD: case V2_OP_CARRY_SUB: case V2_OP_CARRY_OUT:
        case V2_OP_LOAD_CB: case V2_OP_CB_LOAD: case V2_OP_LOAD_BD: case V2_OP_LOAD_WB: case V2_OP_WB_LOAD: case V2_OP_RESOLVE_VIEW: case V2_OP_RESOLVE_SAMP: all = !(in->flags & V2_F_SIDE_FX); break;
        default: break;
      }
      if (all) { ok = in->nargs > 0u; for (uint32_t j = 0; ok && j < in->nargs; j++) ok = av[j] < fn->nval && same[av[j]]; }
      if (!ok) { same[v] = 0u; more = 1; }
    }
  }
  free(steer);
  return same;
}

static int aloneEqual(DxAlone *a, V2Val v, BddId m);
// Truth table f is the same in all lanes of m: each question it is made of is. 2: v itself is such a question.
static int aloneEqualBdd(DxAlone *a, BddId f, V2Val v, BddId m) {
  V2Func *fn = a->fn;
  BddId todo[64];
  uint32_t t = 0, done = 0;
  if (f == BDD_TRUE || f == BDD_FALSE) return 1;
  todo[t++] = f;
  while (done < t) {
    const BddNode x = fn->bdd.nodes[todo[done++]];   // a copy: the table can move while it grows
    const V2Val q = x.var < fn->bdd.nvars ? fn->bdd.vars[x.var].val : V2_VAL_NONE;
    const BddId side[2] = {x.lo, x.hi};
    if (q == V2_VAL_NONE) return 0;
    if (q == v) return 2;
    if (!aloneEqual(a, q, m)) return 0;
    for (unsigned j = 0; j < 2u; j++) {
      uint32_t k = 0;
      if (side[j] <= BDD_TRUE) continue;
      while (k < t && todo[k] != side[j]) k++;
      if (k < t) continue;
      if (t == 64u) return 0;
      todo[t++] = side[j];
    }
  }
  return 1;
}

// The value is the same in all lanes of m (they come by the same way: every branch asks the group or a value that is the same for all).
// Have all lanes of m worked out v? A read under a mask is "the same in every lane" (uni) only for the lanes that were in the mask; the others have nothing there. Followed back through everything v is made of.
// The first lane's value is looked at where it is made. A value from an earlier turn of a loop is followed like any other: then its mask has to cover m as well.
static int aloneHasIn(DxAlone *a, V2Val v, BddId m, uint8_t *done) {
  const V2Inst *in = aloneDef(a, v);
  if (!in || m == BDD_NONE) return 0;
  if (done[v] || in->kind == V2_OP_CONST || in->kind == V2_OP_PARAM || in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT) return 1;
  done[v] = 1u;
  if ((in->flags & V2_F_HAS_EXEC) && in->nargs) {
    const BddId x = aloneBdd(a, a->fn->args[in->arg_off + in->nargs - 1u]);
    if (x == BDD_NONE || !bddImplies(&a->fn->bdd, m, x)) return 0;
  }
  for (uint32_t j = 0; j < in->nargs; j++) if (!aloneHasIn(a, a->fn->args[in->arg_off + j], m, done)) return 0;
  return 1;
}
static int aloneHas(DxAlone *a, V2Val v, BddId m) {
  uint8_t *done = (uint8_t *)calloc(a->fn->nval + 1u, 1u);
  const int ok = done && aloneHasIn(a, v, m, done);
  free(done); return ok;
}
// Mask m is made of nothing from inside the loop with head h: it stays what it is while the loop turns.
static int aloneOutside(DxAlone *a, BddId m, uint32_t h) {
  V2Func *fn = a->fn;
  uint8_t *was = (uint8_t *)malloc(a->nb + 1u);
  BddId todo[128];
  uint32_t t = 0, done = 0;
  int ok = was != NULL && m != BDD_NONE;
  if (!was) return 0;
  memcpy(was, a->body, a->nb);   // a caller may be using it
  aloneBody(a, h);
  if (m > BDD_TRUE) todo[t++] = m;
  while (ok && done < t) {
    const BddNode x = fn->bdd.nodes[todo[done++]];
    const V2Val q = x.var < fn->bdd.nvars ? fn->bdd.vars[x.var].val : V2_VAL_NONE;
    const BddId side[2] = {x.lo, x.hi};
    if (q == V2_VAL_NONE || a->body[aloneDef(a, q)->block]) { ok = 0; break; }
    for (unsigned j = 0; ok && j < 2u; j++) {
      uint32_t k = 0;
      if (side[j] <= BDD_TRUE) continue;
      while (k < t && todo[k] != side[j]) k++;
      if (k < t) continue;
      if (t == 128u) ok = 0; else todo[t++] = side[j];
    }
  }
  memcpy(a->body, was, a->nb);
  free(was);
  return ok;
}
static int aloneEqual(DxAlone *a, V2Val v, BddId m) {
  V2Func *fn = a->fn;
  const V2Inst *in = aloneDef(a, v);
  if (!in || m == BDD_NONE) return 0;
  if (in->kind == V2_OP_CONST || (a->same && a->same[v]) || (in->uni >= V2_UNI_WAVE && aloneHas(a, v, m))) return 1;
  if (a->seen[v]) return a->seen[v] == 1u;   // 1: a value that hangs on itself through a loop differs only if something else in it does
  a->seen[v] = 1u;
  int ok = 0;
  const V2Val *av = fn->args + in->arg_off;
  uint32_t n = in->nargs;
  if (in->type == V2_T_BOOL && in->kind != V2_OP_PHI && aloneBdd(a, v) != BDD_NONE) {
    const BddId f = bddSimplify(&fn->bdd, aloneBdd(a, v), m);   // as v wherever m
    if (f == BDD_TRUE || f == BDD_FALSE) ok = 1;
    else if (f != BDD_NONE && in->kind != V2_OP_CMP) {          // each question it is made of
      ok = aloneEqualBdd(a, f, v, m);
    }
    if (ok == 1 || (!ok && in->kind != V2_OP_CMP)) { a->seen[v] = ok ? 0u : 2u; return ok; }
    ok = 0;
  }
  if (in->type == V2_T_U32 || in->type == V2_T_I32) { const DxRange r = dxRange(fn, v); if (r.lo == r.hi) { a->seen[v] = 0u; return 1; } }
  switch (in->kind) {
    case V2_OP_PSEL: {
      const BddId p = aloneBdd(a, av[0]);
      if (p != BDD_NONE && bddImplies(&fn->bdd, m, p)) ok = aloneEqual(a, av[1], m);
      else if (p != BDD_NONE && bddDisjoint(&fn->bdd, m, p)) ok = aloneEqual(a, av[2], m);
      else ok = aloneEqual(a, av[0], m) && aloneEqual(a, av[1], m) && aloneEqual(a, av[2], m);
      break;
    }
    case V2_OP_PHI: {
      const int turns = a->picks && fn->blocks[in->block].header && aloneOutside(a, m, in->block);
      ok = 1;
      for (uint32_t j = 0; ok && j < n; j++) {
        const uint32_t from = fn->phi_blks[in->arg_off + j];
        const int back = from >= a->nb || fn->blocks[from].rpo >= fn->blocks[in->block].rpo;   // the masks of an earlier turn are not those of now
        // At the head of a loop: the lanes of m are the same ones in every turn if m is from before the loop, and a value they come in with alike and that each turn makes alike stays so.
        ok = (!back && !fn->blocks[in->block].header) || turns ? aloneEqual(a, av[j], m) : fn->insts[fn->def_inst[av[j]]].uni >= V2_UNI_WAVE;
      }
      break;
    }
    case V2_OP_BD_LOAD: case V2_OP_BUF_LOAD: case V2_OP_GLOBAL_LOAD: case V2_OP_SMEM_LOAD: case V2_OP_IMG_OP: case V2_OP_LDS_OP: {
      if (in->flags & (V2_F_SIDE_FX | V2_F_COHERENT)) break;
      if (in->kind == V2_OP_LDS_OP && (in->aux1 == 1u || in->aux1 == 2u)) break;
      if (in->kind == V2_OP_IMG_OP) {
        const char *nm = fn->c->op[in->aux0].i.row->name;
        if (strncmp(nm, "image_load", 10) && !(!strncmp(nm, "image_sample", 12) && strstr(nm, "_lz")) && !(!strncmp(nm, "image_gather4", 13) && strstr(nm, "_lz"))) break;
      }
      if (in->flags & V2_F_HAS_EXEC) { if (!n || !bddImplies(&fn->bdd, m, aloneBdd(a, av[n - 1u]) == BDD_NONE ? BDD_FALSE : aloneBdd(a, av[n - 1u]))) break; n--; }
      else if (in->kind != V2_OP_SMEM_LOAD) break;
      ok = 1;
      for (uint32_t j = 0; ok && j < n; j++) ok = aloneEqual(a, av[j], m);
      break;
    }
    case V2_OP_NONHELPER: ok = 1; break;   // on from the start
    case V2_OP_BOOL_NOT: case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR:
    case V2_OP_SELECT: case V2_OP_COPY: case V2_OP_BITCAST: case V2_OP_PACK2: case V2_OP_EXTRACT_LO: case V2_OP_EXTRACT_HI: case V2_OP_RESULT_PART: case V2_OP_SALU: case V2_OP_VALU:
    case V2_OP_MUL_LEGACY: case V2_OP_MAD_LEGACY: case V2_OP_CMP: case V2_OP_CARRY_ADD: case V2_OP_CARRY_SUB: case V2_OP_CARRY_OUT:
    case V2_OP_LOAD_CB: case V2_OP_CB_LOAD: case V2_OP_LOAD_BD: case V2_OP_LOAD_WB: case V2_OP_WB_LOAD:
      if (in->flags & (V2_F_SIDE_FX | V2_F_HAS_EXEC)) break;
      ok = n > 0u;
      for (uint32_t j = 0; ok && j < n; j++) ok = aloneEqual(a, av[j], m);
      break;
    default: break;
  }
  a->seen[v] = 0u;
  return ok;
}

// A loop that goes through the different values of its lanes one after the other. Marks its first-lane reads in fine[]. a->body holds the loop.
static int aloneWaterfall(DxAlone *a, uint32_t head) {
  V2Func *fn = a->fn;
  V2Val rem = V2_VAL_NONE, keys[8];
  uint32_t nkeys = 0, latch = UINT32_MAX;
  for (uint32_t k = 0; k < fn->blocks[head].npred; k++) { const uint32_t p = fn->blocks[head].preds[k]; if (a->body[p]) { if (latch != UINT32_MAX) return 0; latch = p; } }
  if (latch == UINT32_MAX) return 0;
  BddId sel = BDD_TRUE;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!aloneLive(a, in) || !a->body[in->block] || in->kind != V2_OP_READFIRSTLANE || in->nargs < 2u) continue;
    const V2Val v = fn->args[in->arg_off], ex = fn->args[in->arg_off + 1u];
    const V2Inst *d = aloneDef(a, v), *r = aloneDef(a, ex);
    if (!d || !r || a->body[d->block] || r->kind != V2_OP_PHI || r->block != head) continue;
    if (rem == V2_VAL_NONE) rem = ex;
    if (rem != ex) { const BddId x = aloneBdd(a, rem), y = aloneBdd(a, ex); if (x == BDD_NONE || x != y) return 0; }
    BddId eq = BDD_NONE;
    for (uint32_t j = 0; j < fn->ninst; j++) {
      const V2Inst *c = &fn->insts[j];
      if (!aloneLive(a, c) || !a->body[c->block] || !alonePlainEq(c)) continue;
      const V2Val x = fn->args[c->arg_off], y = fn->args[c->arg_off + 1u];
      if ((x == in->dst && y == v) || (x == v && y == in->dst)) { eq = aloneBdd(a, c->dst); if (eq != BDD_NONE) break; }
    }
    if (eq == BDD_NONE || nkeys == 8u) return 0;
    sel = bddAnd(&fn->bdd, sel, eq);
    if (sel == BDD_NONE) return 0;
    keys[nkeys++] = in->dst;
  }
  if (!nkeys) return 0;
  sel = bddAnd(&fn->bdd, sel, aloneBdd(a, rem));
  if (sel == BDD_NONE || fn->bdd.oom) return 0;
  // Joins inside the loop; those at its head are a waiting lane's state and are looked at below.
  memcpy(a->rest, a->body, a->nb); a->rest[head] = 0u;
  const BddId wait = aloneGrow(a, sel, a->rest, -1, BDD_NONE);
  if (wait == BDD_NONE || !aloneWrites(a, a->body, wait, 0)) return 0;
  const V2Block *hb = &fn->blocks[head];
  a->idle = a->body; a->turn = (int32_t)head;
  for (uint32_t k = 0; k < hb->nphi; k++) {
    const V2Inst *phi = &fn->insts[hb->phis[k]];
    if (phi->flags & V2_F_DEAD) continue;
    V2Val back = V2_VAL_NONE;
    for (uint32_t i = 0; i < phi->nargs; i++) if (fn->phi_blks[phi->arg_off + i] == latch) back = fn->args[phi->arg_off + i];
    if (back == V2_VAL_NONE) return 0;
    const BddId pb = aloneBdd(a, phi->dst), bb = aloneBdd(a, back);
    if (phi->type == V2_T_BOOL && pb != BDD_NONE && bb != BDD_NONE) {
      const BddId d = bddXor(&fn->bdd, pb, bb);   // changes only for a lane whose turn it is
      if (d == BDD_NONE || !bddImplies(&fn->bdd, d, wait)) return 0;
      if (pb == aloneBdd(a, rem) && !bddDisjoint(&fn->bdd, bb, sel)) return 0;   // and that lane has then had its turn
      continue;
    }
    int s = ALONE_STEPS;
    if (aloneStrip(a, back, wait, &s) != phi->dst) return 0;
  }
  // The loop goes on exactly while a lane waits.
  for (uint32_t b = 0; b < a->nb; b++) if (a->body[b]) for (unsigned j = 0; j < fn->blocks[b].nsucc; j++) if (!a->body[fn->blocks[b].succ[j]] && b != latch) return 0;
  const V2Block *lb = &fn->blocks[latch];
  const V2Inst *term = &fn->insts[lb->insts[lb->ninst - 1u]];
  V2Val left = V2_VAL_NONE;
  int none = 0;
  if (term->kind != V2_OP_BRANCH || !aloneAsk(a, fn->args[term->arg_off], &left, &none) || lb->nsucc != 2u || !a->body[lb->succ[(term->aux0 != 0u) ^ none]]) return 0;
  const BddId go = aloneBdd(a, left);
  BddId want = bddAndNot(&fn->bdd, aloneBdd(a, rem), sel);
  if (go == BDD_NONE || want == BDD_NONE || go != want) return 0;
  for (uint32_t i = 0; i < nkeys; i++) a->fine[keys[i]] = 1u;
  return 1;
}

// The lane's place in the group along x (0) or y (1), or -1. ALONE_LANE stands for its number: x + y * width, 0 .. N-1, another one for each lane; ALONE_TURNED for y + x * height, just as good.
#define ALONE_LANE (V2_VAL_NONE - 1u)
#define ALONE_TURNED (V2_VAL_NONE - 2u)
static int aloneAxis(const V2Func *fn, V2Val v) {
  const gpuProgram *p = fn->c->p;
  if (v >= fn->nval || p->stage != GPU_COMPUTE || p->group[2] > 1u) return -1;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->kind != V2_OP_PARAM || in->reg < 256u) return -1;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *t = &p->init[k];
    if (!t->vgpr || in->reg - 256u < t->reg || in->reg - 256u >= (uint32_t)t->reg + t->count) continue;
    const uint32_t axis = t->index + (in->reg - 256u - t->reg);
    return t->kind == GPU_IN_LOCAL_ID && axis < 2u ? (int)axis : -1;
  }
  return -1;
}

// The largest signed number v can be for a lane in x, as a compare says: x holds only where it says so. INT32_MAX: nothing says so. Below a number without a sign bit v has none either, so a compare without signs says the same.
static int32_t aloneMost(DxAlone *a, BddId x, V2Val v) {
  V2Func *fn = a->fn;
  int32_t most = INT32_MAX;
  if (x == BDD_NONE) return most;
  for (uint32_t i = 0; i < fn->bdd.nvars; i++) {
    const V2Val q = fn->bdd.vars[i].val;
    const V2Inst *in = q == V2_VAL_NONE ? NULL : aloneDef(a, q);
    if (!in || in->kind != V2_OP_CMP || in->type != V2_T_BOOL || in->nargs < 2u || (fn->args[in->arg_off] != v && fn->args[in->arg_off + 1u] != v)) continue;
    const int right = fn->args[in->arg_off + 1u] == v;   // number ? v, else v ? number
    const V2Inst *n = aloneDef(a, fn->args[in->arg_off + (right ? 0u : 1u)]);
    if (n->kind != V2_OP_CONST || ((in->aux1 & 0xffu) != 'i' && ((in->aux1 & 0xffu) != 'u' || (uint32_t)n->imm64 >> 31)) || ((in->aux1 >> 8) & 0xfffu) % 0xc30u || in->aux1 >> 20) continue;
    const int64_t c = (int32_t)(uint32_t)n->imm64;
    for (int yes = 0; yes < 2; yes++) {
      if (bddRestrict(&fn->bdd, x, i, !yes) != BDD_FALSE) continue;   // x needs this answer
      unsigned op = in->aux0;   // of v ? c
      if (right) op = op == V2_CMP_LT ? V2_CMP_GT : op == V2_CMP_GT ? V2_CMP_LT : op == V2_CMP_LE ? V2_CMP_GE : op == V2_CMP_GE ? V2_CMP_LE : op;
      if (!yes) op = op == V2_CMP_LT ? V2_CMP_GE : op == V2_CMP_GE ? V2_CMP_LT : op == V2_CMP_LE ? V2_CMP_GT : op == V2_CMP_GT ? V2_CMP_LE : V2_CMP_NE;
      const int64_t to = op == V2_CMP_LT ? c - 1 : op == V2_CMP_LE ? c : INT32_MAX;
      if (to < most) most = (int32_t)(to < INT32_MIN ? INT32_MIN : to);
    }
  }
  return most;
}

// Where a group memory access can go: up to two pieces of a fixed length behind mul * x + add, that number between lo and hi without a wrap. x is the value of, or not known (NONE). own: two lanes never have the same x, in no turn of a loop.
typedef struct { uint32_t lo, hi, at[2], len; unsigned n; uint32_t mul, add; V2Val of; int own; V2Val v; } DxSpot;   // v: the address, without the offsets
static void aloneLine(const V2Func *fn, V2Val v, unsigned depth, uint32_t *mul, uint32_t *add, V2Val *of) {
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  const V2Val *av = fn->args + in->arg_off;
  *mul = 1u; *add = 0u; *of = v;
  if (!depth) return;
  if (fn->c->p->group[1] <= 1u && aloneAxis(fn, v) == 0) { *of = ALONE_LANE; return; }
  if (in->kind == V2_OP_CONST) { *mul = 0u; *of = V2_VAL_NONE; *add = (uint32_t)in->imm64; return; }
  if (in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST) { aloneLine(fn, av[0], depth - 1u, mul, add, of); return; }
  if (in->kind == V2_OP_PSEL && fn->c->p->stage == GPU_COMPUTE && fn->insts[fn->def_inst[av[0]]].kind == V2_OP_NONHELPER) { aloneLine(fn, av[1], depth - 1u, mul, add, of); return; }
  if (in->kind != V2_OP_VALU || in->aux0 >= (uint32_t)V2_NVECTOR_ROWS || (in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK))) return;
  for (unsigned k = 0; k < 3u && k < in->nargs; k++) if (((in->aux1 >> (6u * k)) & 63u) != 0x30u) return;
  const char *nm = v2VectorRows[in->aux0].name;
  if (!strcmp(nm, "v_mov_b32")) { aloneLine(fn, av[0], depth - 1u, mul, add, of); return; }
  int val = -1, more = -1;   // (av[val] + av[more]) << by, or (av[val] << by) + av[more]
  DxRange by = {0u, 0u, 0u};
  const int late = !strcmp(nm, "v_lshl_add_u32");
  if (!strcmp(nm, "v_lshlrev_b32")) { by = dxRange(fn, av[0]); val = 1; }
  else if (!strcmp(nm, "v_add_nc_u32")) { val = 0; more = 1; }
  else if (!strcmp(nm, "v_add_lshl_u32")) { by = dxRange(fn, av[2]); val = 0; more = 1; }
  else if (late) { by = dxRange(fn, av[1]); val = 0; more = 2; }
  if (val < 0 || by.lo != by.hi) return;
  uint32_t m, a, m2 = 0u, a2 = 0u;
  V2Val x = V2_VAL_NONE, y = V2_VAL_NONE;
  aloneLine(fn, av[val], depth - 1u, &m, &a, &x);
  if (more >= 0) aloneLine(fn, av[more], depth - 1u, &m2, &a2, &y);
  const unsigned k = by.lo & 31u;
  if (late) { m <<= k; a <<= k; }
  // m * x + m2 * y: of two different numbers some multiple of what m and m2 have in common
  uint32_t g = m, h = m2;
  if (m && m2 && x == y && x != V2_VAL_NONE) { g = m + m2; h = 0u; }
  while (h) { const uint32_t r = g % h; g = h; h = r; }
  *of = !m ? y : !m2 || x == y ? x : V2_VAL_NONE;
  const int ax = aloneAxis(fn, x), ay = aloneAxis(fn, y);
  const uint32_t width = fn->c->p->group[0] ? fn->c->p->group[0] : 1u, height = fn->c->p->group[1] ? fn->c->p->group[1] : 1u;
  if (m && m2 && ax >= 0 && ay == 1 - ax) {
    const uint32_t mx = ax ? m2 : m, my = ax ? m : m2;
    if (my == mx * width) *of = ALONE_LANE; else if (mx == my * height) *of = ALONE_TURNED;
  }
  *mul = late ? g : g << k; *add = late ? a + a2 : (a + a2) << k;
}
// Value p at the head of a loop: it comes in small and grows by step, for the lanes of a mask that holds only up to a number. *lo, *hi: where p lies for the lanes of x. *step, *in: how it grows and from where.
// The mask q at the same loop head holds only where p <= most: so it is on the way in, and so it is after each turn. Lanes that are not in q don't grow, so nothing wraps.
static int aloneTurn(DxAlone *a, V2Val p, BddId x, uint32_t *lo, uint32_t *hi, uint32_t *step, V2Val *in) {
  V2Func *fn = a->fn;
  const V2Inst *phi = aloneDef(a, p);
  if (phi->kind != V2_OP_PHI || phi->nargs != 2u || !fn->blocks[phi->block].header || x == BDD_NONE) return 0;
  const V2Block *hb = &fn->blocks[phi->block];
  aloneBody(a, phi->block);
  const unsigned b = a->body[fn->phi_blks[phi->arg_off]] ? 0u : 1u;   // the way back
  if (!a->body[fn->phi_blks[phi->arg_off + b]] || a->body[fn->phi_blks[phi->arg_off + 1u - b]]) return 0;
  const V2Val start = fn->args[phi->arg_off + 1u - b], back = fn->args[phi->arg_off + b];
  const V2Inst *way = aloneDef(a, back);
  if (way->kind != V2_OP_PSEL || fn->args[way->arg_off + 2u] != p) return 0;
  const BddId m = aloneBdd(a, fn->args[way->arg_off]);
  uint32_t mul, add;
  V2Val of;
  aloneLine(fn, fn->args[way->arg_off + 1u], 4u, &mul, &add, &of);
  const DxRange r = dxRange(fn, start);
  if (of != p || mul != 1u || !add || add > 1u << 20 || r.hi > 1u << 20 || m == BDD_NONE) return 0;
  for (uint32_t k = 0; k < hb->nphi; k++) {
    const V2Inst *q = &fn->insts[hb->phis[k]];
    if ((q->flags & V2_F_DEAD) || q->type != V2_T_BOOL || q->nargs != 2u || fn->phi_blks[q->arg_off + b] != fn->phi_blks[phi->arg_off + b]) continue;
    const BddId on = aloneBdd(a, q->dst);
    if (on == BDD_NONE || !bddImplies(&fn->bdd, m, on)) continue;
    int32_t first = aloneMost(a, aloneBdd(a, fn->args[q->arg_off + 1u - b]), start);
    const int32_t next = aloneMost(a, aloneBdd(a, fn->args[q->arg_off + b]), back);
    if (first > (int32_t)r.hi) first = (int32_t)r.hi;
    const int32_t most = first > next ? first : next;
    if (most < (int32_t)r.lo || most > 1 << 24) continue;
    *lo = r.lo; *step = add; *in = start;
    *hi = bddImplies(&fn->bdd, x, on) ? (uint32_t)most : (uint32_t)most + add > r.hi ? (uint32_t)most + add : r.hi;
    return 1;
  }
  return 0;
}
// How many lanes have v as their number; 0: v is something else.
static uint32_t aloneNumber(const V2Func *fn, V2Val v) {
  const uint32_t *g = fn->c->p->group;
  uint32_t mul, add;
  V2Val of;
  aloneLine(fn, v, 8u, &mul, &add, &of);
  return (of == ALONE_LANE || of == ALONE_TURNED) && mul == 1u && !add ? (g[0] ? g[0] : 1u) * (g[1] ? g[1] : 1u) : 0u;
}
static int aloneSpot(DxAlone *a, const V2Inst *in, DxSpot *s) {
  V2Func *fn = a->fn;
  const Inst *op = &fn->c->op[in->aux0].i;
  const char *rest = op->row->name + 3;
  const size_t n = strlen(rest);
  const int pair = !strncmp(rest, "read2", 5) || !strncmp(rest, "write2", 6), wide = n > 2u && !strcmp(rest + n - 2u, "64");
  const uint32_t unit = (wide ? 8u : 4u) * (strstr(rest, "st64") ? 64u : 1u);
  s->n = pair ? 2u : 1u; s->len = wide ? 8u : 4u;
  s->at[0] = pair ? instField(op, 0, 8) * unit : instField(op, 0, 16); s->at[1] = pair ? instField(op, 8, 8) * unit : 0u;
  if (strstr(rest, "b96") || strstr(rest, "b128")) { s->n = 0; return 0; }
  V2Val v = fn->args[in->arg_off];
  const BddId on = (in->flags & V2_F_HAS_EXEC) ? aloneBdd(a, fn->args[in->arg_off + in->nargs - 1u]) : BDD_NONE;
  for (const V2Inst *d = aloneDef(a, v); on != BDD_NONE && d->kind == V2_OP_PSEL; d = aloneDef(a, v)) {   // the lanes that come here all have the first choice
    const BddId c = aloneBdd(a, fn->args[d->arg_off]);
    if (c == BDD_NONE || !bddImplies(&fn->bdd, on, c)) break;
    v = fn->args[d->arg_off + 1u];
  }
  s->v = v;
  aloneLine(fn, v, 8u, &s->mul, &s->add, &s->of);
  s->own = 0;
  const DxRange r = dxRange(fn, v);
  s->lo = r.lo; s->hi = r.hi;
  if (s->of == V2_VAL_NONE) return r.hi < 0x10000000u;
  uint32_t lo, hi, step;
  V2Val start;
  if (s->of >= ALONE_TURNED && r.hi >= 0x10000000u) return 0;
  if (r.hi < 0x10000000u) { s->own = s->of == ALONE_LANE || s->of == ALONE_TURNED; return 1; }
  if (!aloneTurn(a, s->of, on, &lo, &hi, &step, &start) || (uint64_t)s->mul * hi + s->add >= 0x10000000u) return 0;
  s->lo = s->mul * lo + s->add; s->hi = s->mul * hi + s->add;
  const uint32_t lanes = aloneNumber(fn, start);
  s->own = lanes && step % lanes == 0u;
  return 1;
}
// No lane's place in the one can be another lane's place in the other. Whole words, as that is how they are read and written.
static int aloneApartLine(DxSpot a, DxSpot b) {
  uint32_t g = a.mul, h = b.mul;
  while (h) { const uint32_t r = g % h; g = h; h = r; }
  for (unsigned i = 0; i < a.n; i++) for (unsigned j = 0; j < b.n; j++) {
    const uint32_t a0 = (a.lo + a.at[i]) & ~3u, a1 = (a.hi + a.at[i] + a.len - 1u) | 3u, b0 = (b.lo + b.at[j]) & ~3u, b1 = (b.hi + b.at[j] + b.len - 1u) | 3u;
    if (a1 < b0 || b1 < a0) continue;
    // both are a fixed step away from a multiple of g: apart if the pieces are, seen on a ring of length g
    const uint32_t p = a.add + a.at[i], q = b.add + b.at[j];
    if (!g || ((g | p | q) & 3u)) return 0;
    const uint32_t gap = p > q ? p - q : q - p;
    if (a.own && b.own && a.of == b.of && a.mul == b.mul && (uint64_t)gap + (a.len > b.len ? a.len : b.len) <= a.mul) continue;   // they meet only with the same x: in the same lane, which keeps its order
    const uint32_t d = (q % g + g - p % g) % g;
    if (d < a.len || g - d < b.len) return 0;
  }
  return 1;
}
// Value v in the lane at place (x, y) of the group, if nothing but that place and fixed numbers goes into it.
static int aloneAt(const V2Func *fn, V2Val v, uint32_t x, uint32_t y, unsigned depth, uint32_t *out) {
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  const V2Val *av = fn->args + in->arg_off;
  const int axis = aloneAxis(fn, v);
  if (axis >= 0) { *out = axis ? y : x; return 1; }
  if (in->kind == V2_OP_CONST && in->type == V2_T_U32) { *out = (uint32_t)in->imm64; return 1; }
  if (!depth) return 0;
  if (in->kind == V2_OP_COPY || in->kind == V2_OP_BITCAST) return aloneAt(fn, av[0], x, y, depth - 1u, out);
  if (in->kind == V2_OP_PSEL && fn->insts[fn->def_inst[av[0]]].kind == V2_OP_NONHELPER) return aloneAt(fn, av[1], x, y, depth - 1u, out);
  if (in->kind != V2_OP_VALU || in->aux0 >= (uint32_t)V2_NVECTOR_ROWS || (in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) || !in->nargs || in->nargs > 3u) return 0;
  uint32_t n[3] = {0u, 0u, 0u};
  for (unsigned k = 0; k < in->nargs; k++) if (((in->aux1 >> (6u * k)) & 63u) != 0x30u) return 0;
  static const struct { const char *name; unsigned args; } kRow[] = {{"v_mov_b32", 1}, {"v_lshlrev_b32", 2}, {"v_lshrrev_b32", 2}, {"v_add_nc_u32", 2}, {"v_or_b32", 2}, {"v_and_b32", 2}, {"v_xor_b32", 2},
                                                                     {"v_add_lshl_u32", 3}, {"v_lshl_add_u32", 3}, {"v_lshl_or_b32", 3}, {"v_and_or_b32", 3}, {"v_add3_u32", 3}, {"v_or3_b32", 3}};
  unsigned r = 0;
  while (r < sizeof kRow / sizeof *kRow && strcmp(v2VectorRows[in->aux0].name, kRow[r].name)) r++;
  if (r == sizeof kRow / sizeof *kRow || in->nargs < kRow[r].args) return 0;
  for (unsigned k = 0; k < kRow[r].args; k++) if (!aloneAt(fn, av[k], x, y, depth - 1u, &n[k])) return 0;
  switch (r) {
    case 0: *out = n[0]; break;
    case 1: *out = n[1] << (n[0] & 31u); break;
    case 2: *out = n[1] >> (n[0] & 31u); break;
    case 3: *out = n[0] + n[1]; break;
    case 4: *out = n[0] | n[1]; break;
    case 5: *out = n[0] & n[1]; break;
    case 6: *out = n[0] ^ n[1]; break;
    case 7: *out = (n[0] + n[1]) << (n[2] & 31u); break;
    case 8: *out = (n[0] << (n[1] & 31u)) + n[2]; break;
    case 9: *out = (n[0] << (n[1] & 31u)) | n[2]; break;
    case 10: *out = (n[0] & n[1]) | n[2]; break;
    case 11: *out = n[0] + n[1] + n[2]; break;
    default: *out = n[0] | n[1] | n[2]; break;
  }
  return 1;
}
// The same question with the places worked out for every lane of the group: an exact answer where the place in the group alone makes the addresses, also with gaps between the lanes' places.
static int aloneApartLanes(const V2Func *fn, const DxSpot *a, const DxSpot *b) {
  const uint32_t w = fn->c->p->group[0], h = fn->c->p->group[1] ? fn->c->p->group[1] : 1u, words = 8192u;   // group memory has 32 KiB at most
  uint32_t at;
  if (!w || (uint64_t)w * h > 1024u || fn->c->p->group[2] > 1u || !aloneAt(fn, a->v, 0u, 0u, 8u, &at) || !aloneAt(fn, b->v, 0u, 0u, 8u, &at)) return 0;
  uint16_t *who = (uint16_t *)calloc(words, sizeof *who);   // [word] the lane that comes here with a, plus one; 65535: more than one
  int ok = who != NULL;
  for (uint32_t side = 0; ok && side < 2u; side++) for (uint32_t l = 0; ok && l < w * h; l++) {
    const DxSpot *s = side ? b : a;
    ok = aloneAt(fn, s->v, l % w, l / w, 8u, &at);
    for (unsigned i = 0; ok && i < s->n; i++) {
      const uint64_t from = (uint64_t)at + s->at[i], to = from + s->len - 1u;
      if (to / 4u >= words) { ok = 0; break; }
      for (uint32_t k = (uint32_t)from / 4u; k <= to / 4u; k++) {
        if (!side) who[k] = !who[k] || who[k] == l + 1u ? (uint16_t)(l + 1u) : 65535u;
        else if (who[k] && who[k] != l + 1u) { ok = 0; break; }
      }
    }
  }
  free(who);
  return ok;
}
static int aloneApart(DxAlone *al, const V2Inst *x, const V2Inst *y) {
  DxSpot a, b;
  const int known = aloneSpot(al, x, &a) & aloneSpot(al, y, &b);
  return (known && aloneApartLine(a, b)) || (a.n && b.n && aloneApartLanes(al->fn, &a, &b));
}

// Group memory: two accesses, one reached from the other without a barrier in between, of which one writes, at places that can meet (aloneApart). The wave does the first for all its lanes before the second; lanes that run alone don't.
// Two atomic ones of the same kind may stay: their order was never given.
static int aloneShared(DxAlone *a) {
  V2Func *fn = a->fn;
  uint32_t *q = (uint32_t *)malloc(((size_t)a->nb + 1u) * sizeof *q);   // aloneApart uses a->q
  uint8_t *seen = (uint8_t *)malloc(a->nb);
  int ok = q && seen;
  for (uint32_t b0 = 0; ok && b0 < a->nb; b0++) {
    if (!fn->blocks[b0].reachable) continue;
    for (uint32_t k0 = 0; ok && k0 < fn->blocks[b0].ninst; k0++) {
      const V2Inst *w = &fn->insts[fn->blocks[b0].insts[k0]];
      if ((w->flags & V2_F_DEAD) || w->kind != V2_OP_LDS_OP) continue;
      const int wrote = (w->flags & V2_F_SIDE_FX) != 0;
      const int watom = wrote && (w->dst < fn->nval || !strstr(fn->c->op[w->aux0].i.row->name, "write"));
      uint32_t t = 0;
      memset(seen, 0, a->nb);
      q[t++] = b0;
      for (int first = 1; ok && t; first = 0) {
        const uint32_t b = q[--t];
        int stop = 0;
        for (uint32_t k = first ? k0 + 1u : 0u; ok && !stop && k < fn->blocks[b].ninst; k++) {
          const V2Inst *in = &fn->insts[fn->blocks[b].insts[k]];
          if (in->flags & V2_F_DEAD) continue;
          if (in->kind == V2_OP_BARRIER) stop = 1;
          if (in->kind != V2_OP_LDS_OP) continue;
          const int atom = (in->flags & V2_F_SIDE_FX) && (in->dst < fn->nval || !strstr(fn->c->op[in->aux0].i.row->name, "write"));
          if (!wrote && !(in->flags & V2_F_SIDE_FX)) continue;
          if (watom && atom && fn->c->op[w->aux0].i.row == fn->c->op[in->aux0].i.row) continue;
          if (aloneApart(a, w, in)) continue;
          ok = aloneNo(a, "group memory used twice without a barrier", b);
        }
        if (stop) continue;
        for (unsigned j = 0; j < fn->blocks[b].nsucc; j++) { const int32_t n = fn->blocks[b].succ[j]; if (!seen[n]) { seen[n] = 1u; q[t++] = (uint32_t)n; } }
      }
    }
  }
  free(q); free(seen);
  return ok;
}

// Mask m in block b with what is known of the loops around b: a mask that comes in at the head of a loop as p and goes back only for lanes that were in p (or in p's value from before the loop, B) is part of
// B in every turn. B is made before the loop, so it doesn't change inside. All masks of one loop together: what goes back may use what is taken for granted of the others, the largest such set.
static BddId aloneKept(DxAlone *a, BddId m, uint32_t b) {
  V2Func *fn = a->fn;
  BddId all = m;
  uint8_t *in = (uint8_t *)malloc(a->nb + 1u);
  if (!in) return m;
  memcpy(in, a->body, a->nb);   // aloneBody writes there, and a caller may be using it
  for (uint32_t h = 0; h < a->nb; h++) {
    const V2Block *bk = &fn->blocks[h];
    BddId was[32], is[32], know = BDD_TRUE;
    uint32_t n = 0, out = 0;
    if (!bk->reachable || !bk->header || !v2Dominates(fn, h, b)) continue;
    aloneBody(a, h);
    if (!a->body[b]) continue;
    for (uint32_t k = 0; k < bk->nphi && k < 32u; k++, n++) {
      const V2Inst *phi = &fn->insts[bk->phis[k]];
      is[k] = phi->type == V2_T_BOOL && !(phi->flags & V2_F_DEAD) && phi->nargs ? aloneBdd(a, phi->dst) : BDD_NONE; was[k] = BDD_FALSE;
      for (uint32_t i = 0; is[k] != BDD_NONE && was[k] != BDD_NONE && i < phi->nargs; i++) {
        const uint32_t from = fn->phi_blks[phi->arg_off + i];
        if (from >= a->nb) { was[k] = BDD_NONE; break; }
        if (a->body[from]) continue;
        const BddId x = aloneBdd(a, fn->args[phi->arg_off + i]);
        was[k] = x == BDD_NONE ? BDD_NONE : bddOr(&fn->bdd, was[k], x);
      }
      if (is[k] == BDD_NONE || was[k] == BDD_NONE) out |= 1u << k;
    }
    for (int more = 1; more;) {
      more = 0; know = BDD_TRUE;
      for (uint32_t k = 0; k < n && know != BDD_NONE; k++) if (!(out >> k & 1u)) { const BddId no = bddAndNot(&fn->bdd, is[k], was[k]); know = no == BDD_NONE ? BDD_NONE : bddAndNot(&fn->bdd, know, no); }
      if (know == BDD_NONE) break;
      for (uint32_t k = 0; k < n; k++) {
        const V2Inst *phi = &fn->insts[bk->phis[k]];
        for (uint32_t i = 0; !(out >> k & 1u) && i < phi->nargs; i++) {
          if (!a->body[fn->phi_blks[phi->arg_off + i]]) continue;
          const BddId x = aloneBdd(a, fn->args[phi->arg_off + i]), y = x == BDD_NONE ? BDD_NONE : bddAnd(&fn->bdd, x, know);
          if (y == BDD_NONE || !bddImplies(&fn->bdd, y, was[k])) { out |= 1u << k; more = 1; }
        }
      }
    }
    const BddId x = know == BDD_NONE ? BDD_NONE : bddAnd(&fn->bdd, all, know);
    if (x != BDD_NONE) all = x;
  }
  memcpy(a->body, in, a->nb);
  free(in);
  return all;
}

// The mask of a question asked in block b says the same for every lane that is there, and no other lane is in it: the lane's own answer is the group's.
static int aloneAgree(DxAlone *a, V2Val mask, uint32_t b) {
  if (a->same && mask < a->fn->nval && a->same[mask]) return 1;
  const BddId here = aloneHere(a, b);
  memset(a->seen, 0, a->fn->nval);
  if (aloneEqual(a, mask, BDD_TRUE)) return 1;   // all lanes give one answer, also those that are not there
  if (here == BDD_NONE) return 0;
  memset(a->seen, 0, a->fn->nval);
  if (aloneIn(a, mask, here) && aloneEqual(a, mask, here)) return 1;
  // For the lanes that are there the mask is one condition c, the same in all 64; whoever else is in the mask has c too. So c no: nobody is in it; c yes: the lanes that are there are.
  const BddId m = aloneBdd(a, mask), c = m == BDD_NONE ? BDD_NONE : bddSimplify(&a->fn->bdd, m, aloneKept(a, here, b));
  if (c == BDD_NONE || !bddImplies(&a->fn->bdd, aloneKept(a, m, b), c)) return 0;
  memset(a->seen, 0, a->fn->nval);
  return aloneEqualBdd(a, c, V2_VAL_NONE, BDD_TRUE) == 1;
}

// keep[instruction]: an any() that still asks the whole group (dxOneLane): a lane goes there with its neighbours, nothing to prove. 1: proven. why: 96 bytes, the first thing that ended the proof.
// more: also the two longer rules (a mask chosen by a number, aloneSure; a value a loop hands round, aloneOutside).
static int dxAlone(const V2Func *cfn, const uint8_t *keep, int more, char *why) {
  V2Func *fn = (V2Func *)cfn;   // the truth tables grow, nothing else is written
  DxAlone a = {.fn = fn, .nb = fn->nblock, .why = why, .keep = keep};
  const size_t nb = fn->nblock + 1u;
  if (why) why[0] = 0;
  if (!fn->reducible) return aloneNo(&a, "tangled", 0);
  a.body = (uint8_t *)calloc(nb, 2u); a.rest = a.body ? a.body + nb : NULL;
  a.q = (uint32_t *)malloc(nb * sizeof *a.q); a.fine = (uint8_t *)calloc(fn->nval + 1u, 1u); a.seen = (uint8_t *)calloc(fn->nval + 1u, 1u); a.busy = (uint8_t *)calloc(fn->nval + 1u, 1u);
  a.head = (BddId *)malloc(nb * sizeof *a.head);
  int ok = a.body && a.q && a.fine && a.seen && a.busy && a.head;
  for (size_t i = 0; a.head && i < nb; i++) a.head[i] = BDD_TRUE;
  for (uint32_t i = 0; ok && fn->c->p->stage == GPU_COMPUTE && i < fn->bdd.nvars; i++) if (fn->bdd.vars[i].kind == BDD_VAR_NONHELP && a.nsure < 1u) a.sure[a.nsure++] = i;
  for (uint32_t i = 0; ok && fn->c->p->stage == GPU_COMPUTE && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!aloneLive(&a, in) || in->kind != V2_OP_WQM || a.nsure == 5u || aloneBdd(&a, fn->args[in->arg_off]) != BDD_TRUE) continue;
    for (uint32_t k = 0; k < fn->bdd.nvars; k++) if (fn->bdd.vars[k].kind == BDD_VAR_QUAD && fn->bdd.vars[k].val == in->dst) { a.sure[a.nsure++] = k; break; }
  }
  if (more) a.picks = (DxPicks *)calloc(1, sizeof *a.picks);
  if (ok) a.same = aloneAlike(&a);
  for (uint32_t b = 0; ok && b < fn->nblock; b++) if (fn->blocks[b].reachable && fn->blocks[b].header) { aloneBody(&a, b); (void)aloneWaterfall(&a, b); }
  ok = ok && aloneHeads(&a);
  if (why) why[0] = 0;
  for (uint32_t i = 0; ok && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!aloneLive(&a, in)) continue;
    switch (in->kind) {
      case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE: case V2_OP_KILL:
      case V2_OP_SENDMSG: case V2_OP_EXPORT: case V2_OP_SET_MODE: ok = aloneNo(&a, "asks its neighbours, kind", in->kind); break;
      case V2_OP_WQM: if (!dxQuadRead(fn, in) || aloneBdd(&a, in->dst) != BDD_TRUE) ok = aloneNo(&a, "group of four in a mask", i); break;
      case V2_OP_DPP: if (!dxQuadRead(fn, in)) ok = aloneNo(&a, "asks its neighbours, kind", in->kind); break;   // where: aloneWrites
      case V2_OP_LDS_OP: if (in->aux1 == 1u || in->aux1 == 2u || strstr(fn->c->op[in->aux0].i.row->name, "append") || strstr(fn->c->op[in->aux0].i.row->name, "consume")) ok = aloneNo(&a, "group memory swap", i); break;
      case V2_OP_MBCNT: if (!(in->aux0 & 2u)) ok = aloneNo(&a, "counts lanes", i); break;
      case V2_OP_MASK_BIT: for (uint32_t j = 0; ok && j < in->nargs; j++) if (aloneDef(&a, fn->args[in->arg_off + j])->uni < V2_UNI_WAVE) ok = aloneNo(&a, "bit of a mask", i); break;
      case V2_OP_READFIRSTLANE: {
        const V2Val v = fn->args[in->arg_off];
        const V2Inst *d = aloneDef(&a, v);
        if (a.fine[in->dst]) break;
        const BddId ex = in->nargs >= 2u ? aloneBdd(&a, fn->args[in->arg_off + 1u]) : BDD_NONE, here = aloneHere(&a, in->block);
        // Only lanes among which the first is looked for come here: their value counts. Otherwise the value must be the same in all.
        const int only = ex != BDD_NONE && bddImplies(&fn->bdd, here, ex);
        if (d && d->uni >= V2_UNI_WAVE && aloneHas(&a, v, here)) break;
        memset(a.seen, 0, fn->nval);
        if (aloneEqual(&a, v, only ? ex : BDD_TRUE)) break;
        ok = aloneNo(&a, only ? "first lane" : "first lane, others look", i); break;
      }
      default: break;
    }
    for (uint32_t j = 0; ok && j < in->nargs; j++) {   // answers of the group are for branches; as a number only where every lane has the same answer
      const V2Val v = fn->args[in->arg_off + j];
      const V2Inst *d = aloneDef(&a, v);
      V2Val mask = V2_VAL_NONE;
      int none = 0;
      if (!d || (keep && keep[fn->def_inst[v]] == 1u)) continue;
      if (d->kind == V2_OP_BALLOT) { if (!dxAsksLanes(fn, i) && !dxCountUnread(fn, i)) ok = aloneNo(&a, "count of lanes", i); continue; }
      if (in->kind != V2_OP_BRANCH && aloneAsk(&a, v, &mask, &none) && !aloneAgree(&a, mask, d->block)) ok = aloneNo(&a, "any as a number", i);
    }
  }
  if (ok) ok = aloneShared(&a);
  for (uint32_t b = 0; ok && b < fn->nblock; b++) {
    const V2Block *bk = &fn->blocks[b];
    if (!bk->reachable || bk->nsucc != 2u || !bk->ninst || bk->succ[0] == bk->succ[1]) continue;
    const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (term->kind != V2_OP_BRANCH) { ok = aloneNo(&a, "branch", b); break; }
    const V2Val ask = fn->args[term->arg_off];
    V2Val mask = V2_VAL_NONE;
    int none = 0;
    if (!aloneAsk(&a, ask, &mask, &none)) {   // a branch on a value: every lane that comes here must have it
      if (!aloneHas(&a, ask, aloneHere(&a, b))) ok = aloneNo(&a, "branch on a value only some lanes have", b);
      continue;
    }
    if ((keep && keep[fn->def_inst[ask]] == 1u) || aloneAgree(&a, mask, aloneDef(&a, ask)->block)) continue;
    const BddId m = aloneBdd(&a, mask);
    if (m == BDD_NONE) { ok = aloneNo(&a, "mask", b); break; }
    const int turned = (term->aux0 != 0u) ^ none;   // 1: the second way is the one of any(m)
    int32_t head = -1;   // the innermost loop around b
    for (uint32_t h = 0; h < fn->nblock; h++) if (fn->blocks[h].reachable && fn->blocks[h].header && v2Dominates(fn, h, b)) { aloneBody(&a, h); if (a.body[b] && (head < 0 || v2Dominates(fn, (uint32_t)head, h))) head = (int32_t)h; }
    if (head >= 0) aloneBody(&a, (uint32_t)head);
    if (head >= 0 && (!a.body[bk->succ[0]] || !a.body[bk->succ[1]])) ok = aloneLeave(&a, (uint32_t)head, b, turned, m);
    else if (bk->succ[0] == head || bk->succ[1] == head) ok = aloneNo(&a, "next turn from the middle", b);
    else {
      int no;
      const V2Inst *who = aloneDef(&a, ask);
      if (who->kind != V2_OP_ANY) who = dxBallotAsk(fn, who, &no);
      a.four = keep && who && keep[who->id] == 2u;
      ok = aloneIf(&a, b, turned, m);
      a.four = 0;
    }
  }
  if (ok && fn->bdd.oom) ok = aloneNo(&a, "truth table", 0);
  free(a.body); free(a.q); free(a.fine); free(a.seen); free(a.busy); free(a.head); free(a.first); free(a.who); free(a.asked); free(a.same); free(a.picks);
  return ok;
}

static uint64_t dxCodeHash(const gpuProgram *p) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (uint32_t i = 0; i < p->words; i++) { h ^= p->code[i]; h *= 0x100000001b3ull; }
  return h;
}
// Programs for which the proof may use its longer rules, and a wave of 32 may keep questions. A list, as only a timing tells whether the form pays: eight more recorded programs would take it, none of them timed.
static const uint64_t kDxMore[] = {
  0x1d260e61c225540dull,   // e9e132dd600c03e7: by hand .097 -> .090 ms, in a disturbed run (gap-lane-12)
};

// The form of LEAN_ONE_LANE for a program that dxAlone proves, NULL otherwise. A question that decides about a barrier still goes to the group, through group memory with room for 64 answers:
// such a question is only right, and only worth it, in a group of one wave where fewer than half of them are left.
__attribute__((unused)) static uint8_t *dxProvenLane(const V2Func *fn, uint32_t threads) {
  unsigned asks = 0, left = 0;
  uint8_t *keep = NULL;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->block < fn->nblock && fn->blocks[in->block].reachable) asks += in->kind == V2_OP_ANY || in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_BALLOT;
  }
  if (!asks || !(keep = dxOneLane(fn, 1))) return NULL;
  {   // a question about a mask that is alike in every lane need not go to the group: all of them have the same answer, so they still come to the barrier together
    DxAlone a = {.fn = (V2Func *)fn, .nb = fn->nblock};
    for (uint32_t i = 0; i < fn->bdd.nvars && a.nsure < 1u; i++) if (fn->bdd.vars[i].kind == BDD_VAR_NONHELP) a.sure[a.nsure++] = i;
    uint8_t *same = aloneAlike(&a);
    for (uint32_t i = 0; same && i < fn->ninst; i++) if (keep[i] == 1u && fn->insts[i].kind == V2_OP_ANY && same[fn->args[fn->insts[i].arg_off]]) keep[i] = 0u;
    free(same);
  }
  for (uint32_t i = 0; i < fn->ninst; i++) left += keep[i] == 1u;
  // Questions that are left (they decide about a barrier) go to the group of 64 for a wave of 64, or to Metal's own 32 lanes for a wave of 32.
  const uint64_t h = dxCodeHash(fn->c->p);
  int more = 0;
  for (unsigned i = 0; i < sizeof kDxMore / sizeof *kDxMore; i++) more |= kDxMore[i] == h;
  const int can = fn->wave64 ? fn->c->tg64 && threads == 64u : more && threads && !(threads & 31u);
  if ((left && (!can || left * 2u >= asks)) || !(dxAlone(fn, keep, 0, NULL) || (more && dxAlone(fn, keep, 1, NULL)))) { free(keep); keep = NULL; }
  return keep;
}

// The wave's lanes stay together (64 threads, answers through group memory), but a question need not go to the group where nobody can tell: if (any(m)) R, or a loop that goes on while any(m), with
// nothing in R or in the loop that looks at another lane, waits for one or uses group memory, and aloneIf or aloneLeave shows that it does nothing for a lane that is not in m. Then each lane goes by
// its own m. Inner parts first: a question that has become the lane's own no longer counts as one. own[instruction]: such an any(). Returns how many.
static unsigned dxOwnAsks(const V2Func *cfn, uint8_t *own) {
  V2Func *fn = (V2Func *)cfn;
  uint8_t *keep = (uint8_t *)malloc(fn->ninst + 1u), *use = (uint8_t *)calloc(fn->ninst + 1u, 1u), *part = (uint8_t *)malloc(fn->nblock + 1u), *shown = (uint8_t *)calloc(fn->nblock + 1u, 1u);
  DxAlone a = {.fn = fn, .nb = fn->nblock, .keep = keep, .group = 1};
  const size_t nb = fn->nblock + 1u;
  unsigned n = 0;
  a.body = (uint8_t *)calloc(nb, 2u); a.rest = a.body ? a.body + nb : NULL;
  a.q = (uint32_t *)malloc(nb * sizeof *a.q); a.fine = (uint8_t *)calloc(fn->nval + 1u, 1u); a.seen = (uint8_t *)calloc(fn->nval + 1u, 1u); a.busy = (uint8_t *)calloc(fn->nval + 1u, 1u);
  a.head = (BddId *)malloc(nb * sizeof *a.head);
  if (keep && use && part && shown && a.body && a.q && a.fine && a.seen && a.busy && a.head && fn->reducible && fn->c->p->stage == GPU_COMPUTE) {
    memset(keep, 1, fn->ninst + 1u);
    for (size_t i = 0; i < nb; i++) a.head[i] = BDD_TRUE;
    for (uint32_t i = 0; i < fn->bdd.nvars; i++) if (fn->bdd.vars[i].kind == BDD_VAR_NONHELP && a.nsure < 1u) a.sure[a.nsure++] = i;
    a.same = aloneAlike(&a);
    for (uint32_t i = 0; i < fn->ninst; i++) if (aloneLive(&a, &fn->insts[i])) for (uint32_t k = 0; k < fn->insts[i].nargs; k++) {   // 1: decides about branches and nothing else, 2: anything else
      const V2Val v = fn->args[fn->insts[i].arg_off + k];
      if (v < fn->nval) use[fn->def_inst[v]] = fn->insts[i].kind == V2_OP_BRANCH && use[fn->def_inst[v]] != 2u ? 1u : 2u;
    }
    for (int more = 1; more && !fn->bdd.oom;) {
      more = 0;
      for (uint32_t b = 0; b < fn->nblock; b++) {
        const V2Block *bk = &fn->blocks[b];
        if (!bk->reachable || bk->nsucc != 2u || !bk->ninst || bk->succ[0] == bk->succ[1]) continue;
        const V2Inst *term = &fn->insts[bk->insts[bk->ninst - 1u]];
        if (term->kind != V2_OP_BRANCH || !term->nargs || fn->args[term->arg_off] >= fn->nval) continue;
        const uint32_t id = fn->def_inst[fn->args[term->arg_off]];
        if (fn->insts[id].kind != V2_OP_ANY || own[id] || shown[b] || use[id] != 1u) continue;
        const BddId m = aloneBdd(&a, fn->args[fn->insts[id].arg_off]);
        if (m == BDD_NONE) continue;
        int32_t head = -1;
        for (uint32_t h = 0; h < fn->nblock; h++) if (fn->blocks[h].reachable && fn->blocks[h].header && v2Dominates(fn, h, b)) { aloneBody(&a, h); if (a.body[b] && (head < 0 || v2Dominates(fn, (uint32_t)head, h))) head = (int32_t)h; }
        if (head >= 0) aloneBody(&a, (uint32_t)head);
        const int leaves = head >= 0 && (!a.body[bk->succ[0]] || !a.body[bk->succ[1]]), turned = term->aux0 != 0u;
        if (!leaves && (bk->succ[0] == head || bk->succ[1] == head)) continue;
        if (leaves) memcpy(part, a.body, fn->nblock);
        else {   // the blocks between the question and the place where both ways meet
          uint32_t h = 0, t = 0;
          memset(part, 0, fn->nblock);
          if (bk->ipdom < 0 || bk->succ[turned] < 0 || bk->succ[turned] == bk->ipdom) continue;
          part[bk->succ[turned]] = 1u; a.q[t++] = (uint32_t)bk->succ[turned];
          while (h < t) { const V2Block *u = &fn->blocks[a.q[h++]]; for (unsigned j = 0; j < u->nsucc; j++) { const int32_t x = u->succ[j]; if (x >= 0 && x != bk->ipdom && !part[x]) { part[x] = 1u; a.q[t++] = (uint32_t)x; } } }
          if (part[b]) continue;
        }
        int alone = 1;
        for (uint32_t i = 0; alone && i < fn->ninst; i++) {
          const V2Inst *in = &fn->insts[i];
          if (!aloneLive(&a, in) || !part[in->block] || i == id || own[i]) continue;
          if (aloneCrosses(in)) alone = 0;
        }
        if (!alone || !(leaves ? aloneLeave(&a, (uint32_t)head, b, turned, m) : aloneIf(&a, b, turned, m) || aloneForked(&a, b, turned, m, own))) continue;
        // one question can decide about several branches: it is the lane's own once that is shown at each of them. Each is shown with the others as they were, and leaving out what does nothing changes no value
        // that the next one looks at.
        shown[b] = 1u; more = 1;
        int all = 1;
        for (uint32_t c = 0; all && c < fn->nblock; c++) {
          const V2Block *o = &fn->blocks[c];
          const V2Inst *t = o->reachable && o->ninst ? &fn->insts[o->insts[o->ninst - 1u]] : NULL;
          if (t && t->kind == V2_OP_BRANCH && t->nargs && fn->args[t->arg_off] == fn->insts[id].dst) all = shown[c];
        }
        if (all) { own[id] = 1u; keep[id] = 0u; n++; }
      }
    }
    if (fn->bdd.oom) { memset(own, 0, fn->ninst + 1u); n = 0; }
  }
  free(a.body); free(a.q); free(a.fine); free(a.seen); free(a.busy); free(a.head); free(a.first); free(a.who); free(a.asked); free(a.same); free(keep); free(use); free(part); free(shown);
  return n;
}
// Programs that take the form with 64 threads and their own questions: a list, as only a timing tells whether it pays (each question that is left makes all 64 wait), and as Apple's compiler has no end with some:
// 70c869c95007a30d ran for over three minutes without an answer. The number is dxCodeHash, printed by test_dxil_alone with DXIL_ALONE_SAY=1; a program that comes out changed is no longer in the list and takes the usual form.
// Before a line is added: the timing, the same bytes on a recording, and an answer from Apple's compiler.
static const uint64_t kDxOwn[] = {
  0x2eee893b80accf9cull,   // 58f54c270046607e: 150 of 244 questions, job .266 -> .166 ms (gap-const-1)
  0xba038ce797bbc9f2ull,   // fd9a10c342378285: 6 of 9 questions, three jobs .0479 -> .0365 ms, pack .0399 (gap-hair-d1)
  0x4aa2b614e0f3d1f5ull,   // e5e3e25d9630981d: 12 of 13 questions, job .0807 -> .0438 ms (gap-eleven-3); the other one looked at, 022d37ad55ad7d61, 18 of 29, takes .1518 instead of .1440
};
// own[] for a program of the list where at least half of the questions are the lane's own, or NULL: then the usual form.
__attribute__((unused)) static uint8_t *dxOwnForm(const V2Func *fn) {
  const uint64_t h = dxCodeHash(fn->c->p);
  unsigned in = 0, asks = 0;
  for (unsigned i = 0; i < sizeof kDxOwn / sizeof *kDxOwn; i++) in |= kDxOwn[i] == h;
  if (!in) return NULL;
  uint8_t *own = (uint8_t *)calloc(fn->ninst + 1u, 1u);
  for (uint32_t i = 0; i < fn->ninst; i++) asks += !(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_ANY;
  if (own && asks && dxOwnAsks(fn, own) * 2u >= asks) return own;
  free(own);
  return NULL;
}
