// first2.c: SHADER_FORM_FIRST, compute programs on the Metal text route. The console asks "which lane is the first one that is on?" where the answer is known beforehand.
//
// The lanes a wave starts with (E) are its thread's place inside the group and inside the dispatch. A wave holds the threads of its group in a row from a multiple of its size on, so lane 0 is the one with
// the smallest place on every axis, for the group sizes firstStarts() has counted through: if any lane of E is on, lane 0 is. From that, each rule exact for every lane and also for a wave with no lane on:
//   the first lane's value over E, or over E and a condition the whole wave shares: lane 0's value (with no lane on, the console and v2_rfl take lane 0 as well)
//   E && lane == first(E): E && lane == 0; with no lane on both are false
//   the first lane's value over a set of at most one lane (S && lane == something the wave shares): where only lanes of that set read it, the lane's own value; no question is left
// Which SIMD group holds which lanes is asked of the GPU at the start (laneOrderOk, gfx_pso.c), as for every row of the list.
#include "v2.h"
#include "tables2.h"
#include "../compile/gpuc.h"
#include "../../../include/shader.h"
#include <stdlib.h>
#include <string.h>

int v2FirstPlant;   // only for the unit test: leaves one check out (1 layout, 2 the condition is shared, 3 the set of E, 4 the lane's number, 5 who reads)

static const V2Inst *fiDef(const V2Func *fn, V2Val v) { return v < fn->nval && fn->def_inst[v] < fn->ninst ? &fn->insts[fn->def_inst[v]] : NULL; }
static V2Val fiArg(const V2Func *fn, const V2Inst *in, unsigned k) { return k < in->nargs ? fn->args[in->arg_off + k] : V2_VAL_NONE; }
static int fiConst(const V2Func *fn, V2Val v, uint64_t want) { const V2Inst *in = fiDef(fn, v); return in && in->kind == V2_OP_CONST && in->imm64 == want; }

// Lane 0 of every wave is nowhere behind another lane of it.
static int firstStarts(const V2Func *fn) {
  const gpuProgram *p = fn->c->p;
  const unsigned x = p->group[0] ? p->group[0] : 1u, y = p->group[1] ? p->group[1] : 1u, z = p->group[2] ? p->group[2] : 1u, w = fn->wave64 ? 64u : 32u;
  if (x > 1024u || y > 1024u || z > 1024u || x * y > 4096u || x * y * z > 4096u) return 0;
  const int q = fn->uses_quads && x % 2u == 0u && y % 2u == 0u;   // e2EmitPlace's order: four threads next to each other
  for (unsigned i = 0; i < x * y * z; i++) {
    const unsigned f = i - i % w;
    const unsigned fx = q ? (f / 4u % (x / 2u)) * 2u + (f & 1u) : f % x, ix = q ? (i / 4u % (x / 2u)) * 2u + (i & 1u) : i % x;
    const unsigned fy = q ? (f / (x * 2u) % (y / 2u)) * 2u + ((f >> 1) & 1u) : f / x % y, iy = q ? (i / (x * 2u) % (y / 2u)) * 2u + ((i >> 1) & 1u) : i / x % y;
    if (fx > ix || fy > iy || f / (x * y) > i / (x * y)) return v2FirstPlant == 1;
  }
  return 1;
}

typedef struct { V2Func *fn; V2Val start; V2Val yes, zero; } First;

// Is m the starting lanes, all of them or, as the whole wave decides, none?
static int fiStart(const First *f, V2Val m, int depth) {
  const V2Inst *in = fiDef(f->fn, m);
  if (!in || depth > 6) return 0;
  if (m == f->start) return 1;
  if (in->kind != V2_OP_BOOL_AND) return 0;
  for (unsigned k = 0; k < 2u; k++) {
    const V2Inst *o = fiDef(f->fn, fiArg(f->fn, in, 1u - k));
    if (o && (o->uni >= V2_UNI_WAVE || v2FirstPlant == 2) && fiStart(f, fiArg(f->fn, in, k), depth + 1)) return 1;
  }
  return 0;
}
// Is every lane of m one of set s? Asked of the function's table of sets.
static int fiWithin(const First *f, V2Val m, V2Val s) {
  V2Func *fn = f->fn;
  if (m == s || v2FirstPlant == 3) return 1;
  if (m >= fn->nval || s >= fn->nval || fn->val_bdd[m] == BDD_NONE || fn->val_bdd[s] == BDD_NONE) return 0;
  return bddImplies(&fn->bdd, fn->val_bdd[m], fn->val_bdd[s]);
}
// Is v the lane's number, for the lanes of m? The console counts the lanes below: v_mbcnt_lo, then v_mbcnt_hi on top.
static int fiLane(const First *f, V2Val v, V2Val m, int hi, int depth) {
  const V2Func *fn = f->fn; const V2Inst *in = fiDef(fn, v);
  if (!in || depth > 8) return 0;
  if (v2FirstPlant == 4 && in->kind == V2_OP_PARAM) return 1;
  if (in->kind == V2_OP_PSEL) return fiWithin(f, m, fiArg(fn, in, 0)) && fiLane(f, fiArg(fn, in, 1), m, hi, depth + 1);
  if (in->kind != V2_OP_MBCNT || !(in->aux0 & 2u) || (in->aux0 & 1u) != (unsigned)hi) return 0;
  return hi ? fiLane(f, fiArg(fn, in, 1), m, 0, depth + 1) : fiConst(fn, fiArg(fn, in, 1), 0u);
}
// The other side of "lane == other", or none.
static V2Val fiOneLane(const First *f, V2Val c, V2Val m) {
  const V2Func *fn = f->fn; const V2Inst *in = fiDef(fn, c);
  if (!in || in->kind != V2_OP_CMP || in->aux0 != V2_CMP_EQ || in->nargs < 2u || (in->flags & V2_F_HAS_EXEC) || (in->aux1 != (0xc3000u | 'i') && in->aux1 != (0xc3000u | 'u'))) return V2_VAL_NONE;
  for (unsigned k = 0; k < 2u; k++) if (fiLane(f, fiArg(fn, in, k), m, fn->wave64, 0)) return fiArg(fn, in, 1u - k);
  return V2_VAL_NONE;
}
// m = S && lane == other: S goes to *set, the place of "lane == other" to *cmp.
static V2Val fiSingle(const First *f, V2Val m, V2Val *set, V2Val *cmp) {
  const V2Func *fn = f->fn; const V2Inst *in = fiDef(fn, m);
  if (!in || in->kind != V2_OP_BOOL_AND || in->nargs != 2u) return V2_VAL_NONE;
  for (unsigned k = 0; k < 2u; k++) {
    const V2Val s = fiArg(fn, in, k), c = fiArg(fn, in, 1u - k), o = fiOneLane(f, c, s);
    if (o != V2_VAL_NONE) { *set = s; *cmp = c; return o; }
  }
  return V2_VAL_NONE;
}

// A constant is put before the end of its block; here it goes to the front of block 0, before every reader.
static V2Val fiFront(V2Func *fn, V2Val v) {
  V2Block *b = &fn->blocks[0];
  if (v == V2_VAL_NONE) return v;
  const uint32_t id = fn->def_inst[v]; uint32_t at = 0;
  while (at < b->ninst && b->insts[at] != id) at++;
  if (at >= b->ninst) return V2_VAL_NONE;
  for (; at > 0u; at--) b->insts[at] = b->insts[at - 1u];
  b->insts[0] = id;
  return v;
}

unsigned gpuc2FirstLane(V2Func *fn) {
  if (!fn || !fn->c || fn->c->p->stage != GPU_COMPUTE || fn->oom) return 0;
  First f = { fn, V2_VAL_NONE, V2_VAL_NONE, V2_VAL_NONE };
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_NONHELPER && in->block == 0u) { f.start = in->dst; break; }
  }
  const int starts = f.start != V2_VAL_NONE && firstStarts(fn);
  unsigned n = 0;
  const uint32_t ninst = fn->ninst;
  v2ComputeUseCounts(fn);
  // lane == first(E)
  for (uint32_t i = 0; starts && i < ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_BOOL_AND || in->dst == V2_VAL_NONE) continue;
    V2Val set, cmp; const V2Val o = fiSingle(&f, in->dst, &set, &cmp);
    const V2Inst *ff = fiDef(fn, o), *bal = ff && ff->kind == V2_OP_SALU ? fiDef(fn, fiArg(fn, ff, 0)) : NULL;
    if (!bal || bal->kind != V2_OP_BALLOT || strcmp(v2ScalarRows[ff->aux0].name, fn->wave64 ? "s_ff1_i32_b64" : "s_ff1_i32_b32") || fn->use_cnt[cmp] != 1u) continue;
    const V2Val m = fiArg(fn, bal, 0);
    if (!fiStart(&f, m, 0) || !fiWithin(&f, set, m)) continue;   // the lanes that look at the comparison are lanes of the set that was counted
    if (f.zero == V2_VAL_NONE) f.zero = fiFront(fn, v2ConstU32(fn, 0u, 0u));
    if (f.zero == V2_VAL_NONE) return n;
    const V2Inst *c = fiDef(fn, cmp);
    for (unsigned k = 0; k < 2u; k++) if (fn->args[c->arg_off + k] == o) { fn->args[c->arg_off + k] = f.zero; n++; }
    v2ComputeUseCounts(fn);
  }
  for (uint32_t i = 0; i < ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_READFIRSTLANE || in->nargs != 2u) continue;
    const V2Val m = fiArg(fn, in, 1); V2Val set, cmp;
    if (m >= fn->nval || fn->val_bdd[m] == BDD_TRUE) continue;
    const V2Val o = fiSingle(&f, m, &set, &cmp); const V2Inst *od = fiDef(fn, o);
    const BddId who = in->dst < fn->nval_demand && fn->val_demand ? fn->val_demand[in->dst] : BDD_NONE;
    if (od && od->uni >= V2_UNI_WAVE && who != BDD_NONE && fn->val_bdd[m] != BDD_NONE && (bddImplies(&fn->bdd, who, fn->val_bdd[m]) || v2FirstPlant == 5)) {
      in->kind = V2_OP_COPY; in->nargs = 1u; in->uni = V2_UNI_DIV; in->flags &= (uint16_t)~V2_F_UNIFORM_OP; n++;
    } else if (starts && (fiStart(&f, m, 0) || (od && fiConst(fn, o, 0u) && fiStart(&f, set, 0)))) {
      if (f.yes == V2_VAL_NONE) f.yes = fiFront(fn, v2ConstBool(fn, 0u, true));
      if (f.yes == V2_VAL_NONE) return n;
      in = &fn->insts[i];
      fn->args[in->arg_off + 1u] = f.yes; n++;
    }
  }
  v2ComputeUseCounts(fn);
  return n;
}
