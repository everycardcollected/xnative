// alone2.c: may a thread be one console lane that answers the wave's questions for itself?
//
// The console runs 64 lanes in step. A program asks the wave two things: any(m), before most branches, and the first lane's value. A thread that is a single lane can answer any(m) with its
// own m and the first lane's value with its own value, but only where no lane can see the difference. This file proves that question by question, from the program's text alone:
//   first lane  the value is the same in every lane that could be the first one or that uses the answer (alike[], a set of lanes for each value)
//   any(m)      a lane with m false goes round the part that the wave would have taken it through. Nothing it can see may have changed there: every effect is under m, and each value that
//               leaves the part is for this lane the one it had before
//   loop        a lane that is done leaves, where the wave would have carried it along: the same, for all the turns it would have sat out
// What is not proven stays a real question to the wave (ask[]); it is asked where all 128 threads can come by, so not inside a loop. If that is not possible either, the program keeps its usual form.
// Pixel programs: a real question goes to the lanes that are there, by one instruction, so it may stand in a loop; it is right where every lane that could say yes has come (way[]). And the four pixels of a
// quad look at each other, for slopes and picture reads that find their own sharpness: a part with such a read is never left out by a lane, and what the read is given matters in every lane (alMeets).
// A question that lets lanes go apart where somebody has to meet later is asked for real after all, and the proof starts again.
// Nothing here knows a program by its number. A set of lanes is a formula in the function's own truth table (val_bdd), so "for all lanes" is decided, not guessed; without a formula the answer is no.
#include "v2.h"
#include "../compile/gpuc.h"
#include <stdlib.h>
#include <string.h>

int v2AlonePlant;   // only for the unit test: leaves one check of the proof out (1 effects, 2 values at a meeting place, 3 values that leave a loop, 4 first lanes, 5 neighbours in a quad, 6 marks that come round a loop, 7 the address of a read in a loop, 8 no limit for a row of exits)
enum { AL_LOOPS = 64, AL_TRIES = 400, AL_WORK = 400000000 };   // AL_WORK: looks at instructions, a second or two; what is left then is asked for real
struct AlCame;
typedef struct {
  V2Func *fn; BddId *alike, *want; uint8_t *ask, *in, *seen, *turn, *off; V2Val *rep; uint64_t work; uint32_t *q; V2Alone *o;
  uint8_t *body; uint32_t head[AL_LOOPS], back[AL_LOOPS], nloop;   // body[l * nblock + b]: loop l holds block b
} Al;

// Mesh: ds_swizzle that stays inside the group of four (the corner of a tessellated triangle reads the other corners). Threads of a group of four stand side by side in this form too, so the read is the same
// as long as all lanes come to it, each with its value worked out (alWants asks for that).
int gpuc2Corners(void) { const char *t = getenv("XNATIVE_CORNERS"); return t && atoi(t) > 0; }   // in the cache key of the programs it can change (XN_CORNERS, gfx_pso.c)
static int alQuadRead(const V2Func *fn, const V2Inst *in) {
  if (fn->c->p->stage != GPU_MESH || in->kind != V2_OP_LDS_OP || in->aux1 != 1u || !gpuc2Corners()) return 0;
  const unsigned o = instField(&fn->c->op[in->aux0].i, 0, 16);
  if (o >= 0x8000u) return o < 0xc000u;
  return (o & 28u) == 28u && !((o >> 5) & 28u) && !((o >> 10) & 28u);
}
static int alDead(const V2Inst *in) { return (in->flags & V2_F_DEAD) != 0; }
static const V2Inst *alDef(const V2Func *fn, V2Val v) { return v < fn->nval && fn->def_inst[v] < fn->ninst ? &fn->insts[fn->def_inst[v]] : NULL; }
static BddId alSet(const V2Func *fn, V2Val v) { return v < fn->nval ? fn->val_bdd[v] : BDD_NONE; }
static int alWithin(V2Func *fn, BddId a, BddId b) {   // is every lane of a in b?
  if (b == BDD_TRUE || a == BDD_FALSE) return 1;
  return a != BDD_NONE && b != BDD_NONE && bddImplies(&fn->bdd, a, b);
}
static BddId alBoth(V2Func *fn, BddId a, BddId b) {
  if (a == BDD_TRUE) return b;
  if (b == BDD_TRUE) return a;
  if (a == BDD_FALSE || b == BDD_FALSE || a == BDD_NONE || b == BDD_NONE) return BDD_FALSE;
  return bddAnd(&fn->bdd, a, b);
}

static int alPixel(const V2Func *fn) { return fn->c->p->stage == GPU_PIXEL; }
static int alMeets(const V2Func *fn, const V2Inst *in) {   // does it look at other lanes, or need them at its side?
  switch (in->kind) {
    case V2_OP_BALLOT: case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE: case V2_OP_WQM: case V2_OP_MBCNT: case V2_OP_BARRIER: case V2_OP_FENCE: return 1;
    case V2_OP_LDS_OP: return in->aux1 == 1u || in->aux1 == 2u;
    case V2_OP_IMG_OP: {
      const char *n = fn->c->op[in->aux0].i.row->name;
      if (!strcmp(n, "image_get_lod")) return 1;
      return (!strncmp(n, "image_sample", 12) || !strncmp(n, "image_gather", 12)) && !strstr(n + 12, "_l") && !strstr(n + 12, "_d") && !strstr(n + 12, "_cd");
    }
    default: return 0;
  }
}

static BddId alLarger(V2Func *fn, BddId a, BddId b) { return alWithin(fn, a, b) ? b : a; }   // of two sets that both hold, the one that says more

// ---- values that are the same in all lanes of a set ----
static BddId alInput(const V2Func *fn, const V2Inst *in) {
  if (in->reg < 256u || in->reg >= 0x400u) return BDD_TRUE;   // the wave's registers
  const gpuProgram *p = fn->c->p;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *g = &p->init[k];
    if (g->vgpr && in->reg - 256u >= g->reg && in->reg - 256u < (uint32_t)g->reg + g->count)
      return p->stage == GPU_MESH && (g->kind == GPU_IN_VERTEX_ID || g->kind == GPU_IN_CONST) ? BDD_TRUE : BDD_FALSE;   // mesh: the group's number, alike in every lane (gpu.h)
  }
  return BDD_FALSE;
}
static BddId alOf(Al *a, const V2Inst *in) {
  V2Func *fn = a->fn;
  const V2Val *av = fn->args + in->arg_off;
  switch (in->kind) {
    case V2_OP_CONST: case V2_OP_ANY: case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE: return BDD_TRUE;   // one answer for the wave
    case V2_OP_PARAM: return alInput(fn, in);
    case V2_OP_PIXEL_REDUCE: return alPixel(fn) && !(in->aux0 & 0x100u) ? BDD_TRUE : BDD_FALSE;   // smallest, sum and so on over the group: one answer, and all take part (alMeets)
    case V2_OP_MBCNT: case V2_OP_MASK_BIT: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_LDS_OP: case V2_OP_INTERP: case V2_OP_NONHELPER:
    case V2_OP_WQM: case V2_OP_BUF_ATOMIC: case V2_OP_GLOBAL_ATOMIC: case V2_OP_BVH_INTERSECT: return BDD_FALSE;
    case V2_OP_PSEL: case V2_OP_SELECT: {
      if (in->nargs < 3u || av[0] >= fn->nval || av[1] >= fn->nval || av[2] >= fn->nval) return BDD_FALSE;
      if (a->alike[av[0]] == BDD_TRUE) return alBoth(fn, a->alike[av[1]], a->alike[av[2]]);
      const BddId c = alSet(fn, av[0]);
      if (c == BDD_NONE) return BDD_FALSE;
      const BddId one = alBoth(fn, c, a->alike[av[1]]);        // the lanes that take the new value
      return one != BDD_FALSE ? one : alBoth(fn, bddNot(&fn->bdd, c), a->alike[av[2]]);
    }
    case V2_OP_BOOL_AND: case V2_OP_BOOL_ANDN2: {   // among the lanes of one side the answer is the other side's
      if (in->nargs < 2u || av[0] >= fn->nval || av[1] >= fn->nval) return BDD_FALSE;
      const BddId x = a->alike[av[0]], y = a->alike[av[1]];
      if (x == BDD_TRUE && y == BDD_TRUE) return BDD_TRUE;
      const BddId sx = alSet(fn, av[0]), sy = alSet(fn, av[1]);
      BddId r = alBoth(fn, x, y);
      if (y != BDD_FALSE && sx != BDD_NONE) r = alLarger(fn, r, alBoth(fn, sx, y));
      if (x != BDD_FALSE && sy != BDD_NONE) r = alLarger(fn, r, alBoth(fn, in->kind == V2_OP_BOOL_AND ? sy : bddNot(&fn->bdd, sy), x));
      return r;
    }
    default: break;
  }
  uint32_t n = in->nargs;
  BddId s = BDD_TRUE;
  if ((in->flags & V2_F_HAS_EXEC) && n) {   // what a lane that is off gets is not said here
    const V2Val x = av[--n];
    if (x >= fn->nval) return BDD_FALSE;
    if (a->alike[x] != BDD_TRUE) s = alSet(fn, x) == BDD_NONE ? BDD_FALSE : alSet(fn, x);
  }
  for (uint32_t k = 0; k < n && s != BDD_FALSE; k++) s = av[k] < fn->nval ? alBoth(fn, s, a->alike[av[k]]) : BDD_FALSE;
  // A join: all lanes of a wave come the same way, as each branch of the usual form asks the wave. At the top of a loop the formulas speak of the turn before, so only "all" is kept.
  if (in->kind == V2_OP_PHI && s != BDD_TRUE && in->block < fn->nblock && fn->blocks[in->block].header) s = BDD_FALSE;
  return s;
}
static int alAlike(Al *a) {
  V2Func *fn = a->fn;
  for (uint32_t v = 0; v < fn->nval; v++) a->alike[v] = BDD_TRUE;
  for (int turn = 0, more = 1; more; turn++) {
    if (turn > 200) return 0;
    more = 0;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = 0; k < b->nphi + b->ninst; k++) {
        const V2Inst *in = &fn->insts[k < b->nphi ? b->phis[k] : b->insts[k - b->nphi]];
        if (alDead(in) || in->dst >= fn->nval || a->alike[in->dst] == BDD_FALSE) continue;
        BddId s = alOf(a, in);
        if (s == BDD_FALSE && in->type == V2_T_BOOL && alSet(fn, in->dst) != BDD_NONE) s = alSet(fn, in->dst);   // a yes is the same yes for all who have it
        if (s == a->alike[in->dst]) continue;
        if (turn > 40) s = BDD_FALSE;   // no more sets, so there is an end
        a->alike[in->dst] = s; more = 1;
      }
    }
  }
  return 1;
}

// ---- loops ----
static int alLoops(Al *a) {
  const V2Func *fn = a->fn;
  for (uint32_t h = 0; h < fn->nblock; h++) {
    const V2Block *hb = &fn->blocks[h];
    if (!hb->reachable) continue;
    uint8_t *in = NULL; uint32_t t = 0, top = 0;
    for (uint32_t k = 0; k < hb->npred; k++) {
      const uint32_t p = hb->preds[k];
      if (p >= fn->nblock || !fn->blocks[p].reachable || fn->blocks[p].rpo < hb->rpo) continue;
      if (in || a->nloop == AL_LOOPS || !hb->header) return 0;   // one way back, please
      in = a->body + (size_t)a->nloop * fn->nblock; a->head[a->nloop] = h; a->back[a->nloop++] = p;
      in[h] = 1u; if (!in[p]) { in[p] = 1u; a->q[t++] = p; }
    }
    while (top < t) {
      const V2Block *u = &fn->blocks[a->q[top++]];
      for (uint32_t k = 0; k < u->npred; k++) { const uint32_t p = u->preds[k]; if (p < fn->nblock && fn->blocks[p].reachable && !in[p]) { in[p] = 1u; a->q[t++] = p; } }
    }
  }
  return 1;
}
static int alDeeper(const Al *a, uint32_t use, uint32_t def) {   // is the use in a loop that the definition is not in?
  for (uint32_t l = 0; l < a->nloop; l++) { const uint8_t *in = a->body + (size_t)l * a->fn->nblock; if (in[use] && !in[def]) return 1; }
  return 0;
}

// ---- want[v]: the lanes that can notice what v is ----
static int alWant(Al *a, V2Val v, BddId d, uint32_t use) {
  V2Func *fn = a->fn;
  if (v >= fn->nval || a->want[v] == BDD_TRUE || d == BDD_FALSE) return 0;
  const V2Inst *in = alDef(fn, v);
  if (d == BDD_NONE || (in && in->block < fn->nblock && in->kind != V2_OP_CONST && alDeeper(a, use, in->block))) d = BDD_TRUE;   // other turns of that loop have other sets
  BddId n = d == BDD_TRUE ? BDD_TRUE : bddOr(&fn->bdd, a->want[v], d);
  if (n == BDD_NONE) n = BDD_TRUE;
  if (n == a->want[v]) return 0;
  a->want[v] = n;
  return 1;
}
static BddId alAnd(V2Func *fn, BddId a, BddId b) {   // here "not known" means every lane
  if (a == BDD_NONE || a == BDD_TRUE) return b == BDD_NONE ? BDD_TRUE : b;
  if (b == BDD_NONE || b == BDD_TRUE) return a;
  const BddId r = bddAnd(&fn->bdd, a, b);
  return r == BDD_NONE ? BDD_TRUE : r;
}
static void alWants(Al *a) {
  V2Func *fn = a->fn;
  for (uint32_t v = 0; v < fn->nval; v++) a->want[v] = BDD_FALSE;
  for (int turn = 0, more = 1; more; turn++) {
    more = 0;
    for (uint32_t ri = fn->nrpo; ri-- > 0u;) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      for (uint32_t k = b->ninst + b->nphi; k-- > 0u;) {
        const V2Inst *in = &fn->insts[k < b->ninst ? b->insts[k] : b->phis[k - b->ninst]];
        if (alDead(in)) continue;
        const V2Val *av = fn->args + in->arg_off;
        const uint32_t n = in->nargs, at = in->block;
        const int out = in->dst >= fn->nval || (in->flags & V2_F_SIDE_FX) || in->kind == V2_OP_BRANCH;
        BddId d = out ? BDD_TRUE : a->want[in->dst];
        if (turn > 60 && d != BDD_FALSE) d = BDD_TRUE;   // it only grows from here
        if (d == BDD_FALSE) continue;
        if (in->kind == V2_OP_PHI) {
          for (uint32_t j = 0; j < n; j++) more |= alWant(a, av[j], b->header && d != BDD_TRUE ? BDD_TRUE : d, fn->phi_blks[in->arg_off + j] < fn->nblock ? fn->phi_blks[in->arg_off + j] : at);
        } else if ((in->kind == V2_OP_PSEL || in->kind == V2_OP_SELECT) && n == 3u) {
          const BddId c = alSet(fn, av[0]);
          more |= alWant(a, av[0], d, at); more |= alWant(a, av[1], alAnd(fn, d, c), at); more |= alWant(a, av[2], c == BDD_NONE ? d : alAnd(fn, d, bddNot(&fn->bdd, c)), at);
        } else if ((in->kind == V2_OP_EXPORT || in->kind == V2_OP_BUF_STORE || in->kind == V2_OP_BD_STORE || in->kind == V2_OP_GLOBAL_STORE) && (in->flags & V2_F_HAS_EXEC) && n) {   // written by the lanes of its mask only
          const BddId x = alSet(fn, av[n - 1u]);
          for (uint32_t j = 0; j + 1u < n; j++) more |= alWant(a, av[j], x == BDD_NONE ? BDD_TRUE : x, at);
          more |= alWant(a, av[n - 1u], BDD_TRUE, at);
        } else if (in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT || in->kind == V2_OP_READLANE || in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_DPP || in->kind == V2_OP_PERMLANE || in->kind == V2_OP_LDS_OP || in->kind == V2_OP_WQM || (alPixel(fn) && alMeets(fn, in))) {
          for (uint32_t j = 0; j < n; j++) more |= alWant(a, av[j], BDD_TRUE, at);
        } else {
          // A read by a lane that is off has no result in the game's program: what it was given does not matter then.
          const int masked = (in->flags & V2_F_HAS_EXEC) && !out && n;
          const BddId e = masked ? alAnd(fn, d, alSet(fn, av[n - 1u])) : d;
          for (uint32_t j = 0; j < n; j++) more |= alWant(a, av[j], masked && j == n - 1u ? d : e, at);
        }
      }
    }
  }
}

// ---- parts of the program ----
// Pixel programs: what every mark and value in a part of the program is in a lane where m is false, found for all of them at once. It starts with the best guess (every mark off, every join one value) and takes back
// what does not hold until nothing changes; so loops that lie wholly in the part are covered by induction over their turns. m must be fixed all the while: it comes from before the part.
typedef struct { const uint8_t *in; uint32_t from; BddId m; uint8_t *off; V2Val *rep; } AlTab;   // from: the block before the part; joins count only sides that come from it or from the part. UINT32_MAX: all sides count
static int alOffWithout(V2Func *fn, V2Val v, BddId m, const struct AlCame *c, int depth);
static V2Val alWithout(const V2Func *fn, V2Val v, BddId m, const struct AlCame *c);
enum { AL_ON = 1, AL_OFF = 2, AL_OUT = 4 };   // AL_OUT: from outside the part, settled
static int alTabOff(const Al *a, const AlTab *t, V2Val v) {
  V2Func *fn = a->fn;
  if (v >= fn->nval) return 0;
  if (!t->off[v]) {
    const V2Inst *in = alDef(fn, v);
    if (!in) { t->off[v] = AL_ON | AL_OUT; return 0; }
    if (in->block < fn->nblock && t->in[in->block] && in->kind != V2_OP_CONST) t->off[v] = AL_OFF;
    else t->off[v] = (uint8_t)((alOffWithout(fn, v, t->m, NULL, 0) ? AL_OFF : AL_ON) | AL_OUT);
  }
  return t->off[v] & AL_OFF;
}
static V2Val alTabRep(const Al *a, const AlTab *t, V2Val v) {   // V2_VAL_NONE: not looked at yet
  V2Func *fn = a->fn;
  if (v >= fn->nval) return v;
  const V2Inst *in = alDef(fn, v);
  if (t->rep[v] == V2_VAL_NONE && (!in || in->block >= fn->nblock || !t->in[in->block] || in->kind == V2_OP_CONST)) t->rep[v] = alWithout(fn, v, t->m, NULL);
  return t->rep[v];
}
// The values behind v in a lane without m: those a join can hand on, or the one side of a "new value under c" that such a lane gets. 0: v is a value of its own.
static uint32_t alTabFrom(Al *a, const AlTab *t, V2Val v, uint32_t k, V2Val *x) {   // the k-th of them in *x; returns how many places there are (a place may be empty: V2_VAL_NONE)
  V2Func *fn = a->fn;
  const V2Inst *in = alDef(fn, v);
  *x = V2_VAL_NONE;
  if (!in || in->block >= fn->nblock || !t->in[in->block]) return 0;
  const V2Val *av = fn->args + in->arg_off;
  if (in->kind == V2_OP_COPY && in->nargs == 1u) { *x = av[0]; return 1; }
  if ((in->kind == V2_OP_PSEL || in->kind == V2_OP_SELECT) && in->nargs == 3u) {
    const BddId on = alSet(fn, av[0]);
    if (alTabOff(a, t, av[0])) { *x = av[2]; return 1; }
    if (on != BDD_NONE && bddOr(&fn->bdd, on, t->m) == BDD_TRUE) { *x = av[1]; return 1; }
    return 0;
  }
  if (in->kind != V2_OP_PHI) return 0;
  if (k < in->nargs) { const uint32_t f = fn->phi_blks[in->arg_off + k]; if (t->from == UINT32_MAX || f == t->from || (f < fn->nblock && t->in[f])) *x = av[k]; }
  return in->nargs;
}
// Joins that feed each other (a strongly connected group) and take only one value from outside the group are that value. Where a group takes more, those of its joins that take one from outside are values of
// their own, and the rest of the group is looked at again by itself. Tarjan's walk, without recursion; set[v] = the round v takes part in.
typedef struct { V2Val v; uint32_t k; } AlStep;
static int alTabValues(Al *a, AlTab *t) {
  V2Func *fn = a->fn;
  const uint32_t nv = fn->nval;
  uint32_t *set = calloc(nv + 1u, sizeof *set), *num = calloc(nv + 1u, sizeof *num), *low = malloc((nv + 1u) * sizeof *low), nlist = 0, count = 0, round = 1;
  V2Val *list = malloc((nv + 1u) * sizeof *list), *held = malloc((nv + 1u) * sizeof *held), *next = malloc((nv + 1u) * sizeof *next), x;
  AlStep *way = malloc((nv + 1u) * sizeof *way);
  int ok = set && num && low && list && held && next && way;
  if (ok) for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    const V2Block *b = &fn->blocks[fn->rpo[ri]];
    if (!t->in[b->id]) continue;
    for (uint32_t k = 0; k < b->nphi + b->ninst; k++) {
      const V2Inst *in = &fn->insts[k < b->nphi ? b->phis[k] : b->insts[k - b->nphi]];
      if (alDead(in) || in->dst >= nv || in->kind == V2_OP_CONST) continue;
      if (alTabFrom(a, t, in->dst, 0, &x)) { list[nlist++] = in->dst; set[in->dst] = 1u; } else t->rep[in->dst] = in->dst;
    }
  }
  while (ok && nlist) {   // one round: every value of list[], within its set
    uint32_t nnext = 0;
    if ((a->work += fn->ninst) > AL_WORK) { ok = 0; break; }
    for (uint32_t i = 0; i < nlist; i++) {
      if (num[list[i]] || set[list[i]] != round) continue;
      uint32_t nway = 0, nheld = 0;
      way[nway++] = (AlStep){ list[i], 0 }; num[list[i]] = low[list[i]] = ++count; held[nheld++] = list[i];
      while (nway) {
        AlStep *w = &way[nway - 1u];
        const V2Val v = w->v;
        if (w->k < alTabFrom(a, t, v, w->k, &x)) {
          w->k++;
          if (x >= nv || set[x] != round || t->rep[x] != V2_VAL_NONE) continue;
          if (!num[x]) { num[x] = low[x] = ++count; held[nheld++] = x; way[nway++] = (AlStep){ x, 0 }; }
          else if (num[x] < low[v]) low[v] = num[x];
          continue;
        }
        nway--;
        if (nway && low[v] < low[way[nway - 1u].v]) low[way[nway - 1u].v] = low[v];
        if (low[v] != num[v]) continue;
        uint32_t first = nheld;   // held[first..]: the group; everything it takes from outside is settled
        do first--; while (held[first] != v);
        V2Val one = V2_VAL_NONE; int many = 0, waits = 0;
        for (uint32_t h = first; h < nheld; h++) set[held[h]] = UINT32_MAX;
        for (uint32_t h = first; h < nheld; h++) for (uint32_t k = 0; k < alTabFrom(a, t, held[h], k, &x); k++) {
          if (x >= nv || set[x] == UINT32_MAX) continue;
          const V2Val r = alTabRep(a, t, x);
          if (r == V2_VAL_NONE) { waits = 1; continue; }   // of a group that is looked at again: this one too, then
          if (one == V2_VAL_NONE) one = r; else if (one != r) many = 1;
        }
        const uint32_t before = nnext;
        if (waits) for (uint32_t h = first; h < nheld; h++) next[nnext++] = held[h];
        else if (!many) for (uint32_t h = first; h < nheld; h++) t->rep[held[h]] = one != V2_VAL_NONE ? one : held[h];
        else for (uint32_t h = first; h < nheld; h++) {
          int outer = 0;
          for (uint32_t k = 0; k < alTabFrom(a, t, held[h], k, &x); k++) outer |= x < nv && set[x] != UINT32_MAX;
          if (outer) t->rep[held[h]] = held[h]; else next[nnext++] = held[h];
        }
        for (uint32_t h = first; h < nheld; h++) set[held[h]] = 0u;
        for (uint32_t h = before; h < nnext; h++) set[next[h]] = round + 1u, num[next[h]] = 0u;
        nheld = first;
      }
    }
    V2Val *g = list; list = next; next = g; nlist = nnext; round++;
  }
  free(set); free(num); free(low); free(list); free(held); free(next); free(way);
  return ok;
}
static int alTab(Al *a, AlTab *t, const uint8_t *part, uint32_t from, BddId m) {
  V2Func *fn = a->fn;
  t->in = part; t->from = from; t->m = m; t->off = a->off; t->rep = a->rep;
  memset(t->off, 0, fn->nval);
  for (uint32_t v = 0; v < fn->nval; v++) t->rep[v] = V2_VAL_NONE;
  for (int turn = 0, more = 1; more; turn++) {   // the marks
    if (turn > 100 || (a->work += fn->ninst) > AL_WORK) return 0;
    more = 0;
    BddId known = m;   // the lanes for which nothing is claimed: those of m, and as marks at the top of a loop are taken for off, theirs
    for (uint32_t b = 0; b < fn->nblock && known != BDD_NONE; b++) {
      if (!part[b] || !fn->blocks[b].header) continue;
      for (uint32_t k = 0; k < fn->blocks[b].nphi && known != BDD_NONE; k++) {
        const V2Inst *in = &fn->insts[fn->blocks[b].phis[k]];
        if (!alDead(in) && in->type == V2_T_BOOL && alSet(fn, in->dst) != BDD_NONE && alTabOff(a, t, in->dst)) known = bddOr(&fn->bdd, known, alSet(fn, in->dst));
      }
    }
    if (known == BDD_NONE || known == BDD_TRUE) known = m;
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const V2Block *b = &fn->blocks[fn->rpo[ri]];
      if (!part[b->id]) continue;
      for (uint32_t k = 0; k < b->nphi + b->ninst; k++) {
        const V2Inst *in = &fn->insts[k < b->nphi ? b->phis[k] : b->insts[k - b->nphi]];
        if (alDead(in) || in->dst >= fn->nval || in->kind == V2_OP_CONST || in->type != V2_T_BOOL || !alTabOff(a, t, in->dst)) continue;
        const V2Val *av = fn->args + in->arg_off, v = in->dst;
        int off = alWithin(fn, alSet(fn, v), in->kind == V2_OP_PHI ? m : known);
        if (!off) switch (in->kind) {
          case V2_OP_PHI: off = 1; for (uint32_t j = 0; j < in->nargs && off; j++) { const uint32_t f = fn->phi_blks[in->arg_off + j]; if (from == UINT32_MAX || f == from || (f < fn->nblock && part[f])) off = alTabOff(a, t, av[j]) || (v2AlonePlant == 6 && b->header && f < fn->nblock && fn->blocks[f].rpo >= b->rpo); } break;
          case V2_OP_COPY: case V2_OP_BOOL_ANDN2: off = alTabOff(a, t, av[0]); break;
          case V2_OP_BOOL_AND: off = alTabOff(a, t, av[0]) || alTabOff(a, t, av[1]); break;
          case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: off = alTabOff(a, t, av[0]) && alTabOff(a, t, av[1]); break;
          case V2_OP_PSEL: case V2_OP_SELECT: off = alTabOff(a, t, av[2]) && (alTabOff(a, t, av[0]) || alTabOff(a, t, av[1])); break;
          default: break;
        }
        if (!off) { t->off[v] = AL_ON; more = 1; }
      }
    }
  }
  return alTabValues(a, t);
}
static int alSame(Al *a, const AlTab *t, V2Val x, V2Val y) {   // the same in every lane where m is false?
  V2Func *fn = a->fn;
  const V2Val u = alTabRep(a, t, x), w = alTabRep(a, t, y);
  if (u == w) return u != V2_VAL_NONE;
  const V2Inst *p = alDef(fn, u), *q = alDef(fn, w);
  if (!p || !q) return 0;
  if (p->kind == V2_OP_CONST && q->kind == V2_OP_CONST && p->type == q->type && p->imm64 == q->imm64) return 1;
  return p->type == V2_T_BOOL && q->type == V2_T_BOOL && alTabOff(a, t, x) && alTabOff(a, t, y);
}

static int alEffectsUnder(Al *a, uint32_t b, BddId m, const AlTab *t) {   // everything block b does to the outside is done under m
  V2Func *fn = a->fn;
  const V2Block *bk = &fn->blocks[b];
  if (v2AlonePlant == 1) return 1;
  for (uint32_t k = 0; k < bk->ninst; k++) {
    const V2Inst *in = &fn->insts[bk->insts[k]];
    if (!alDead(in) && alPixel(fn) && alMeets(fn, in) && v2AlonePlant != 5) return 0;
    if (alDead(in) || !(in->flags & V2_F_SIDE_FX) || in->kind == V2_OP_FENCE) continue;
    if (in->kind == V2_OP_JUMP || in->kind == V2_OP_BRANCH) continue;
    if (in->kind == V2_OP_SENDMSG || in->kind == V2_OP_KILL || in->kind == V2_OP_END || in->kind == V2_OP_SET_MODE || !(in->flags & V2_F_HAS_EXEC) || !in->nargs) return 0;
    const V2Val x = fn->args[in->arg_off + in->nargs - 1u];
    if ((alSet(fn, x) == BDD_NONE || !alWithin(fn, alSet(fn, x), m)) && (!t || !alTabOff(a, t, x))) return 0;
  }
  return 1;
}
static uint32_t alEnd(const V2Func *fn, uint32_t b) { const V2Block *k = &fn->blocks[b]; return k->ninst ? k->insts[k->ninst - 1u] : UINT32_MAX; }

// The blocks between a branch and the place where both sides meet: in[] = 1. One way in, and out only to the meeting place.
static int alPart(Al *a, uint32_t first, uint32_t meet) {
  const V2Func *fn = a->fn;
  uint32_t h = 0, t = 0;
  memset(a->in, 0, fn->nblock);
  a->in[first] = 1u; a->q[t++] = first;
  while (h < t) {
    const V2Block *b = &fn->blocks[a->q[h++]];
    if (!b->reachable || !b->nsucc || !v2Dominates(fn, first, b->id)) return 0;
    for (unsigned j = 0; j < b->nsucc; j++) {
      const int32_t n = b->succ[j];
      if (n < 0 || (uint32_t)n >= fn->nblock) return 0;
      if ((uint32_t)n != meet && !a->in[n]) { a->in[n] = 1u; a->q[t++] = (uint32_t)n; }
    }
  }
  return 1;
}
static BddId alCare(Al *a, V2Val v, BddId m) {   // the lanes for which a wrong v does not matter: those of m, and those that never notice
  V2Func *fn = a->fn;
  if (v >= fn->nval || a->want[v] == BDD_TRUE) return m;
  const BddId r = bddOr(&fn->bdd, m, bddNot(&fn->bdd, a->want[v]));
  return r == BDD_NONE ? m : r;
}
// What v is in a lane where m is false: past every "new value under c" with c within m, and past a join whose sides are then all one value. It stops at the top of a loop: there the sides belong to different turns.
// came: with it, only ways that passed block b in this very turn count at a join behind b.
typedef struct AlCame { const uint8_t *in; uint32_t b; } AlCame;
static int alPassed(const V2Func *fn, const V2Inst *phi, uint32_t k, const AlCame *c) {
  if (!c || !c->in[phi->block]) return 1;
  const uint32_t from = fn->phi_blks[phi->arg_off + k];
  return from == c->b || (from < fn->nblock && c->in[from]);
}
static V2Val alWithoutN(const V2Func *fn, V2Val v, BddId m, const AlCame *c, int *left) {
  while (v < fn->nval && --*left > 0) {
    const V2Inst *in = &fn->insts[fn->def_inst[v]];
    if (in->kind == V2_OP_COPY && in->nargs == 1u) { v = fn->args[in->arg_off]; continue; }
    if ((in->kind == V2_OP_PSEL || in->kind == V2_OP_SELECT) && in->nargs == 3u) {
      const BddId on = alSet(fn, fn->args[in->arg_off]);
      if (alOffWithout((V2Func *)fn, fn->args[in->arg_off], m, c, 0)) { v = fn->args[in->arg_off + 2u]; continue; }
      if (on != BDD_NONE && bddOr((BddTab *)&fn->bdd, on, m) == BDD_TRUE) { v = fn->args[in->arg_off + 1u]; continue; }
      return v;
    }
    if (in->kind == V2_OP_PHI && in->nargs && in->block < fn->nblock && !fn->blocks[in->block].header) {
      V2Val one = V2_VAL_NONE;
      for (uint32_t a = 0; a < in->nargs; a++) {
        if (!alPassed(fn, in, a, c)) continue;
        const V2Val x = alWithoutN(fn, fn->args[in->arg_off + a], m, c, left);
        if (one != V2_VAL_NONE && x != one) return v;
        one = x;
      }
      if (one >= fn->nval) return v;
      return one;
    }
    return v;
  }
  return v;
}
static V2Val alWithout(const V2Func *fn, V2Val v, BddId m, const AlCame *c) { int left = 4096; return alWithoutN(fn, v, m, c, &left); }
static int alSameWithout(V2Func *fn, V2Val x, V2Val y, BddId m, const AlCame *c) {   // are x and y the same in every lane where m is false?
  const V2Val a = alWithout(fn, x, m, c), b = alWithout(fn, y, m, c);
  if (a == b) return 1;
  const V2Inst *p = alDef(fn, a), *q = alDef(fn, b);
  if (!p || !q) return 0;
  if (p->kind == V2_OP_CONST && q->kind == V2_OP_CONST && p->type == q->type && p->imm64 == q->imm64) return 1;
  if (p->type != V2_T_BOOL || q->type != V2_T_BOOL || alSet(fn, a) == BDD_NONE || alSet(fn, b) == BDD_NONE) return 0;
  return alWithin(fn, bddXor(&fn->bdd, alSet(fn, a), alSet(fn, b)), m);
}

// if (any(m)) { one } else { two }, either side may be empty. A lane with m false goes through "two"; the wave, if one of its lanes has m, takes it through "one". A lane with m true goes the wave's way.
// Nothing outside may tell the difference: both sides do nothing for a lane without m, and leave it the same values. (Called again with a larger set than m where more lanes are known to go the wave's way.)
static int alSides(Al *a, uint32_t b, BddId m, uint32_t one, uint32_t two, uint32_t meet, uint8_t *side) {
  V2Func *fn = a->fn;
  const int px = alPixel(fn);
  memset(side, 0, fn->nblock);
  for (unsigned s = 0; s < 2u; s++) {
    const uint32_t f = s ? two : one;
    if (f == meet) continue;
    if (!alPart(a, f, meet) || a->in[b]) return 0;
    for (uint32_t x = 0; x < fn->nblock; x++) if (a->in[x]) { if (side[x] || (!px && !alEffectsUnder(a, x, m, NULL))) return 0; side[x] = (uint8_t)(s + 1u); }
  }
  AlTab t;
  if (px && !alTab(a, &t, side, b, m)) return 0;
  if (px) for (uint32_t x = 0; x < fn->nblock; x++) if (side[x] && !alEffectsUnder(a, x, m, &t)) return 0;
  const V2Block *mb = &fn->blocks[meet];
  for (uint32_t k = 0; k < mb->nphi; k++) {
    const V2Inst *phi = &fn->insts[mb->phis[k]];
    if (alDead(phi)) continue;
    const BddId w = alCare(a, phi->dst, m);
    if (w == BDD_TRUE) continue;
    V2Val ref = V2_VAL_NONE;
    for (uint32_t j = 0; j < phi->nargs; j++) {
      const uint32_t from = fn->phi_blks[phi->arg_off + j];
      const V2Val x = fn->args[phi->arg_off + j];
      if (from != b && (from >= fn->nblock || !side[from])) continue;
      if (ref == V2_VAL_NONE) ref = x;
      else if (v2AlonePlant != 2 && !alSameWithout(fn, ref, x, w, NULL) && !(px && alSame(a, &t, ref, x))) return 0;
    }
  }
  return 1;
}

static int alOffWithout(V2Func *fn, V2Val v, BddId m, const AlCame *c, int depth) {   // is the mark v false in every lane where m is false?
  const V2Inst *in = alDef(fn, v);
  if (!in || depth > 24) return 0;
  if (alWithin(fn, alSet(fn, v), m)) return 1;
  const V2Val *av = fn->args + in->arg_off;
  if (in->kind == V2_OP_BOOL_AND) return alOffWithout(fn, av[0], m, c, depth + 1) || alOffWithout(fn, av[1], m, c, depth + 1);
  if (in->kind == V2_OP_BOOL_ANDN2) return alOffWithout(fn, av[0], m, c, depth + 1);
  if (in->kind == V2_OP_PSEL || in->kind == V2_OP_SELECT) return (alWithin(fn, alSet(fn, av[0]), m) || alOffWithout(fn, av[1], m, c, depth + 1)) && alOffWithout(fn, av[2], m, c, depth + 1);
  if (in->kind != V2_OP_PHI || in->block >= fn->nblock || fn->blocks[in->block].header || !in->nargs) return 0;
  for (uint32_t k = 0; k < in->nargs; k++) if (alPassed(fn, in, k, c) && !alOffWithout(fn, av[k], m, c, depth + 1)) return 0;
  return 1;
}

// A read of a constant buffer in a loop (or a part of it) whose address comes from before the loop, in a program that writes no memory: every turn reads the same.
static int alConstRead(uint32_t kind) { return kind == V2_OP_SMEM_LOAD || kind == V2_OP_LOAD_WB || kind == V2_OP_WB_LOAD || kind == V2_OP_LOAD_CB || kind == V2_OP_CB_LOAD; }
static int alFrom(const V2Func *fn, V2Val v, const uint8_t *body, int depth) {   // v is from before the loop, a constant, or put together from such numbers and reads
  const V2Inst *d = alDef(fn, v);
  if (!d || depth > 8) return 0;
  if (d->kind == V2_OP_CONST || d->block >= fn->nblock || !body[d->block]) return 1;
  if ((d->kind != V2_OP_RESULT_PART && d->kind != V2_OP_PACK2 && !alConstRead(d->kind)) || (d->flags & (V2_F_HAS_EXEC | V2_F_SIDE_FX))) return v2AlonePlant == 7;
  for (uint32_t k = 0; k < d->nargs; k++) if (!alFrom(fn, fn->args[d->arg_off + k], body, depth + 1)) return 0;
  return 1;
}
static int alSteady(const Al *a, const V2Inst *q, const uint8_t *body) {
  const V2Func *fn = a->fn;
  if ((q->kind != V2_OP_RESULT_PART && !alConstRead(q->kind)) || !alFrom(fn, q->dst, body, 0)) return 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (alDead(in) || !(in->flags & V2_F_SIDE_FX)) continue;
    switch (in->kind) { case V2_OP_JUMP: case V2_OP_BRANCH: case V2_OP_END: case V2_OP_EXPORT: case V2_OP_SENDMSG: case V2_OP_FENCE: case V2_OP_BARRIER: break; default: return 0; }
  }
  return 1;
}
// alLeave for a pixel program: is every value that comes out the one the lane had when it left? It comes out through a join at the meeting place, or is used there or later as it is. later: the table of a further turn.
// What a later turn makes of a value must lead back to the value at the top of the loop (or from before the loop), and what the turn of the leaving hands to the next must be the value the lane left with.
static int alOutcome(Al *a, uint32_t b, BddId m, uint32_t head, uint32_t back, const uint8_t *body, uint32_t meet, uint32_t last, AlTab *later) {
  V2Func *fn = a->fn;
  uint32_t n = 0, cap = 0; int ok = 1;
  typedef struct { V2Val x, y, next, top; uint8_t early; } Pair;   // x: the lane's value; y: the wave's; top: what y is in a later turn; next: what the back edge gives top; early: out by another way in the very turn
  Pair *w = NULL;
  for (uint32_t i = 0; ok && i < fn->ninst; i++) {
    const V2Inst *u = &fn->insts[i];
    if (alDead(u) || u->block >= fn->nblock || !fn->blocks[u->block].reachable || a->in[u->block] || u->block == b) continue;
    const int join = u->kind == V2_OP_PHI && u->block == meet;
    V2Val here = V2_VAL_NONE;
    if (join) for (uint32_t k = 0; k < u->nargs; k++) if (fn->phi_blks[u->arg_off + k] == last) here = fn->args[u->arg_off + k];
    if (join && here == V2_VAL_NONE) ok = 0;
    if (join && a->want[u->dst] == BDD_FALSE) continue;
    for (uint32_t k = 0; ok && k < u->nargs; k++) {
      const uint32_t from = u->kind == V2_OP_PHI ? fn->phi_blks[u->arg_off + k] : u->block;
      const V2Val y = fn->args[u->arg_off + k], x = join ? here : y;
      const V2Inst *d = alDef(fn, y);
      if (join ? from != last && (from >= fn->nblock || !a->in[from]) : !d || d->kind == V2_OP_CONST || d->block >= fn->nblock || !(a->in[d->block] || d->block == b)) continue;
      if (!join && (!body[d->block] || (u->kind == V2_OP_PHI && from < fn->nblock && a->in[from]))) { ok = 0; break; }
      Pair p = { x, y, V2_VAL_NONE, alTabRep(a, later, y), (uint8_t)(join && from != last && from < fn->nblock && a->seen[from]) };
      const V2Inst *q = alDef(fn, p.top);
      if (!q) { ok = 0; break; }
      if (!(q->block >= fn->nblock || q->kind == V2_OP_CONST || (!a->in[q->block] && q->block != b))) {   // not from before the loop
        if (q->kind != V2_OP_PHI || q->block != head) { ok = 0; break; }
        for (uint32_t j = 0; j < q->nargs; j++) if (fn->phi_blks[q->arg_off + j] == back) p.next = fn->args[q->arg_off + j];
        if (p.next == V2_VAL_NONE || !alSame(a, later, p.next, p.top)) { ok = 0; break; }
      }
      if (n == cap) { Pair *g = realloc(w, (cap = cap ? 2u * cap : 64u) * sizeof *w); if (!g) { ok = 0; break; } w = g; }
      w[n++] = p;
    }
  }
  AlTab now;
  ok = ok && alTab(a, &now, a->seen, b, m);
  for (uint32_t k = 0; ok && k < n; k++) ok = alSame(a, &now, w[k].next != V2_VAL_NONE ? w[k].next : w[k].top, w[k].x) && (!w[k].early || alSame(a, &now, w[k].y, w[k].x));
  free(w);
  return ok;
}

// if (!any(m)) break; the lane leaves the loop as soon as its own m is false. Where the wave stays because of others, it is carried along: through the rest of this turn (m is false) and through further
// turns ("still" is false), until the wave leaves too, here or by another way out. All ways meet in one place. The lane may leave early if nothing is done for it meanwhile and each value it can notice later is, whichever way the
// wave comes out, the one it had here.
static int alLeave(Al *a, uint32_t b, BddId m, uint32_t stay, uint32_t out) {
  V2Func *fn = a->fn;
  const int px = alPixel(fn);
  const V2Block *bk = &fn->blocks[b];
  if (bk->ipdom < 0 || (uint32_t)bk->ipdom >= fn->nblock) return 0;
  const uint32_t meet = (uint32_t)bk->ipdom;
  uint32_t last = b;   // where the lane comes to the meeting place from: here, or (pixel) from the end of a chain of empty blocks
  for (uint32_t x = out; x != meet;) {
    const V2Block *e = &fn->blocks[x];
    if (!px || e->nsucc != 1u || e->npred != 1u || e->succ[0] < 0 || (uint32_t)e->succ[0] >= fn->nblock) return 0;
    for (uint32_t k = 0; k < e->nphi + e->ninst; k++) { const V2Inst *in = &fn->insts[k < e->nphi ? e->phis[k] : e->insts[k - e->nphi]]; if (!alDead(in) && in->kind != V2_OP_JUMP) return 0; }
    last = x; x = (uint32_t)e->succ[0];
  }
  uint32_t l = UINT32_MAX;   // the largest loop that holds b and not the meeting place; every loop between them has to pass as well, so only one is taken
  for (uint32_t k = 0; k < a->nloop; k++) { const uint8_t *in = a->body + (size_t)k * fn->nblock; if (in[b] && !in[meet]) { if (l != UINT32_MAX) return 0; l = k; } }
  if (l == UINT32_MAX) return 0;
  const uint8_t *body = a->body + (size_t)l * fn->nblock;
  const uint32_t head = a->head[l], back = a->back[l];
  if (!body[stay]) return 0;
  // in[]: every block the wave can come through before the meeting place. seen[]: those it can reach in this turn already.
  memset(a->in, 0, fn->nblock); memset(a->seen, 0, fn->nblock);
  for (unsigned pass = 0; pass < 2u; pass++) {
    uint8_t *set = pass ? a->in : a->seen; uint32_t t = 0, top = 0;
    if (stay != meet && !(pass == 0 && stay == head)) { set[stay] = 1u; a->q[t++] = stay; }
    while (top < t) {
      const V2Block *u = &fn->blocks[a->q[top++]];
      if (!u->nsucc || !u->reachable) return 0;
      for (unsigned j = 0; j < u->nsucc; j++) {
        const int32_t n = u->succ[j];
        if (n < 0 || (uint32_t)n >= fn->nblock) return 0;
        if ((uint32_t)n != meet && !set[n] && !(pass == 0 && (uint32_t)n == head)) { set[n] = 1u; a->q[t++] = (uint32_t)n; }
      }
    }
  }
  for (uint32_t x = 0; x < fn->nblock; x++) if (a->in[x] && !v2Dominates(fn, head, x)) return 0;
  const AlCame now = { a->seen, b };
  const V2Block *hb = &fn->blocks[head];
  BddId still = BDD_NONE;
  AlTab t;
  if (px) { memcpy(a->turn, a->in, fn->nblock); a->turn[head] = 0u; }
  if (px && !alTab(a, &t, a->seen, b, m)) return 0;   // the rest of this turn
  for (uint32_t x = 0; px && x < fn->nblock; x++) if (a->seen[x] && !alEffectsUnder(a, x, m, &t)) return 0;
  for (uint32_t k = 0; k < hb->nphi && still == BDD_NONE; k++) {
    const V2Inst *phi = &fn->insts[hb->phis[k]];
    if (alDead(phi) || phi->type != V2_T_BOOL) continue;
    const BddId p = alSet(fn, phi->dst);
    V2Val next = V2_VAL_NONE;
    for (uint32_t j = 0; j < phi->nargs; j++) if (fn->phi_blks[phi->arg_off + j] == back) next = fn->args[phi->arg_off + j];
    if (p == BDD_NONE || p == BDD_TRUE || next == V2_VAL_NONE) continue;
    if (alOffWithout(fn, next, m, &now, 0) && alOffWithout(fn, next, p, NULL, 0)) still = p;
    else if (px) {
      if (!alTab(a, &t, a->seen, b, m) || !alTabOff(a, &t, next)) continue;
      if (alTab(a, &t, a->turn, UINT32_MAX, p) && alTabOff(a, &t, next)) still = p;
    }
  }
  if (still == BDD_NONE) return 0;
  if (px) {
    if (!alTab(a, &t, a->turn, UINT32_MAX, still)) return 0;
    for (uint32_t x = 0; x < fn->nblock; x++) if (a->in[x] && !alEffectsUnder(a, x, still, &t)) return 0;
    return v2AlonePlant == 3 || alOutcome(a, b, m, head, back, body, meet, last, &t);
  }
  for (uint32_t x = 0; x < fn->nblock; x++) if (a->in[x] && (!alEffectsUnder(a, x, still, NULL) || (a->seen[x] && !alEffectsUnder(a, x, m, NULL)))) return 0;
  if (v2AlonePlant == 3) return 1;
  // Every value that comes out: through a join at the meeting place, or used there or later as it is.
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *u = &fn->insts[i];
    if (alDead(u) || u->block >= fn->nblock || !fn->blocks[u->block].reachable || a->in[u->block] || u->block == b) continue;
    const int join = u->kind == V2_OP_PHI && u->block == meet;
    V2Val here = V2_VAL_NONE;
    if (join) for (uint32_t k = 0; k < u->nargs; k++) if (fn->phi_blks[u->arg_off + k] == b) here = fn->args[u->arg_off + k];
    if (join && here == V2_VAL_NONE) return 0;
    if (join && a->want[u->dst] == BDD_FALSE) continue;
    for (uint32_t k = 0; k < u->nargs; k++) {
      const uint32_t from = u->kind == V2_OP_PHI ? fn->phi_blks[u->arg_off + k] : u->block;
      const V2Val y = fn->args[u->arg_off + k], x = join ? here : y;
      const V2Inst *d = alDef(fn, y);
      if (join ? from != b && (from >= fn->nblock || !a->in[from]) : !d || d->kind == V2_OP_CONST || d->block >= fn->nblock || !(a->in[d->block] || d->block == b)) continue;
      if (!join && (!body[d->block] || (u->kind == V2_OP_PHI && from < fn->nblock && a->in[from]))) return 0;
      const V2Val top_v = alWithout(fn, y, still, NULL);   // in a later turn
      const V2Inst *q = alDef(fn, top_v);
      if (!q) return 0;
      const int fixed = q->block >= fn->nblock || q->kind == V2_OP_CONST || (!a->in[q->block] && q->block != b) || alSteady(a, q, body);   // from before the loop, or a constant: the same in every turn
      if (!fixed) {
        if (q->kind != V2_OP_PHI || q->block != head) return 0;
        V2Val next = V2_VAL_NONE;
        for (uint32_t j = 0; j < q->nargs; j++) if (fn->phi_blks[q->arg_off + j] == back) next = fn->args[q->arg_off + j];
        if (next == V2_VAL_NONE || !alSameWithout(fn, next, top_v, still, NULL) || !alSameWithout(fn, next, x, m, &now)) return 0;
      } else if (!alSameWithout(fn, x, top_v, m, &now)) return 0;
      if (join && from != b && a->seen[from] && !alSameWithout(fn, y, x, m, &now)) return 0;   // out by another way in this very turn
    }
  }
  return 1;
}

// A row of early exits: many questions, one after another, whose "no" goes to the same place. Answered by the lane they become a nest of switches there, and Apple's compiler copies what follows for
// every way in (8b670735, 24 exits: 799 KB of code instead of 32, 144 s instead of 0.4; 30 Dec 2026). So the questions of a long row stay real ones.
static unsigned alRowMax(void) {
  static int v = -1;
  if (v < 0) { const char *t = getenv("XNATIVE_ALONE_ROW"); v = t ? atoi(t) : 8; }   // for measuring; 0: no limit
  return (unsigned)v;
}
static void alRows(const V2Func *fn, uint32_t *count, uint8_t *real) {
  const unsigned most = alRowMax();
  if (!most || v2AlonePlant == 8) return;
  memset(count, 0, fn->nblock * sizeof *count);
  for (unsigned pass = 0; pass < 2u; pass++)
    for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
      const uint32_t b = fn->rpo[ri], e = alEnd(fn, b);
      const V2Block *bk = &fn->blocks[b];
      const V2Inst *t = e == UINT32_MAX ? NULL : &fn->insts[e];
      if (bk->nsucc != 2u || !t || t->kind != V2_OP_BRANCH || !t->nargs || bk->ipdom < 0 || (uint32_t)bk->ipdom >= fn->nblock) continue;
      const V2Val c = fn->args[t->arg_off];
      const V2Inst *q = alDef(fn, c);
      if (!q || q->kind != V2_OP_ANY) continue;
      int32_t x = bk->succ[t->aux0 ? 0 : 1];
      while (x >= 0 && x != bk->ipdom && (uint32_t)x < fn->nblock && fn->blocks[x].nsucc == 1u && fn->blocks[x].npred == 1u && fn->blocks[x].ninst + fn->blocks[x].nphi <= 1u) x = fn->blocks[x].succ[0];
      if (x != bk->ipdom) continue;
      if (!pass) count[x]++;
      else if (count[x] > most) real[fn->def_inst[c]] = 1u;
    }
}

static int alNo(V2Alone *o, const char *why, uint32_t at) { if (!o->no) o->no = why, o->at = at; return 0; }

int v2Alone(V2Func *fn, uint8_t *ask, V2Alone *o) {
  memset(o, 0, sizeof *o);
  const size_t nb = fn->nblock + 1u;
  Al a = { .fn = fn, .ask = ask, .o = o, .alike = malloc((fn->nval + 1u) * sizeof(BddId)), .want = malloc((fn->nval + 1u) * sizeof(BddId)), .body = calloc((size_t)AL_LOOPS * nb, 1u), .in = calloc(nb, 1u), .seen = calloc(nb, 1u), .turn = calloc(nb, 1u), .off = malloc(fn->nval + 1u), .rep = malloc((fn->nval + 1u) * sizeof(V2Val)), .q = malloc(2u * nb * sizeof(uint32_t)) };
  uint8_t *loop = calloc(nb, 1u), *side = calloc(nb, 1u), *real = calloc(fn->ninst + 1u, 1u);   // real: asked for real because somebody has to meet
  uint32_t *by = malloc(nb * sizeof *by);   // the question that last let lanes go apart at a block
  const int px = alPixel(fn);
  BddId *way = malloc(nb * sizeof *way);   // the lanes that come to a block
  uint8_t **kept = calloc(nb, sizeof *kept);   // pixel: what the question at the end of a block was found to be, once, as it does not depend on the other questions: who comes to each block (1 the lanes of m, 2 those not in m, 3 those of the set, 4 nobody for certain), 9 at the end: a real question
  int ok = a.alike && a.want && a.body && a.in && a.seen && a.turn && a.off && a.rep && a.q && loop && side && way && real && by && kept;
  if (!ok) { alNo(o, "memory", 0); goto done; }
  if (!fn->reducible) { ok = alNo(o, "loops with two ways in", 0); goto done; }
  v2ComputePostDom(fn);
  if (!alLoops(&a)) { ok = alNo(o, "loops", 0); goto done; }
  alWants(&a);
  if (!alAlike(&a)) { ok = alNo(o, "no end in alike", 0); goto done; }
  for (uint32_t l = 0; l < a.nloop; l++) for (uint32_t b = 0; b < fn->nblock; b++) loop[b] |= a.body[(size_t)l * fn->nblock + b];
  if (px) alRows(fn, by, real);
  int quads = 0;
  for (uint32_t i = 0; !px && i < fn->ninst; i++) quads |= !alDead(&fn->insts[i]) && alQuadRead(fn, &fn->insts[i]);
  int tries = 0;
again:
  o->any = o->any_ask = o->first = o->first_ask = o->quads = 0;
  memcpy(ask, real, fn->ninst);
  for (uint32_t b = 0; b < fn->nblock; b++) way[b] = BDD_TRUE, by[b] = UINT32_MAX;
  // 1. the branches
  for (uint32_t ri = 0; ok && ri < fn->nrpo; ri++) {
    const uint32_t b = fn->rpo[ri];
    const V2Block *bk = &fn->blocks[b];
    if (bk->nsucc != 2u) continue;
    const V2Inst *t = alEnd(fn, b) == UINT32_MAX ? NULL : &fn->insts[alEnd(fn, b)];
    if (!t || t->kind != V2_OP_BRANCH || !t->nargs || fn->args[t->arg_off] >= fn->nval) { ok = alNo(o, "branch", b); break; }
    const V2Val c = fn->args[t->arg_off];
    const V2Inst *q = alDef(fn, c);
    if (!q || q->kind != V2_OP_ANY) { if (a.alike[c] != BDD_TRUE) ok = alNo(o, "a lane's own branch", b); continue; }
    const uint32_t qi = fn->def_inst[c], go = (uint32_t)bk->succ[t->aux0 ? 1 : 0], away = (uint32_t)bk->succ[t->aux0 ? 0 : 1];
    if (ask[qi]) continue;
    const BddId m = q->nargs ? alSet(fn, fn->args[q->arg_off]) : BDD_NONE;
    if (m == BDD_NONE) { ask[qi] = 1u; continue; }
    const BddId s = a.alike[fn->args[q->arg_off]];
    if (px) {
      if (m == BDD_FALSE) continue;   // nobody, whoever is asked
      if (!kept[b]) {
        uint8_t *k = kept[b] = calloc(nb, 1u);
        if (!k) { ok = alNo(o, "memory", b); break; }
        const int meet = bk->ipdom >= 0 && (uint32_t)bk->ipdom < fn->nblock;
        if (meet && alSides(&a, b, m, go, away, (uint32_t)bk->ipdom, side)) memcpy(k, side, fn->nblock);
        else if (meet && s == BDD_TRUE) { }
        else if (meet && s != BDD_FALSE && alWithin(fn, m, s) && alSides(&a, b, s, go, away, (uint32_t)bk->ipdom, side)) { for (uint32_t x = 0; x < fn->nblock; x++) k[x] = side[x] ? 3u : 0u; }
        else if (alLeave(&a, b, m, go, away)) { for (uint32_t x = 0; x < fn->nblock; x++) k[x] = a.in[x] ? 4u : 0u; }
        else k[fn->nblock] = 9u;
      }
      const uint8_t *k = kept[b];
      if (k[fn->nblock]) { ask[qi] = 1u; continue; }
      for (uint32_t x = 0; x < fn->nblock; x++) if (k[x]) way[x] = k[x] == 4u ? BDD_FALSE : alBoth(fn, way[x], k[x] == 1u ? m : k[x] == 2u ? bddNot(&fn->bdd, m) : s), by[x] = qi;
      continue;
    }
    if (bk->ipdom >= 0 && (uint32_t)bk->ipdom < fn->nblock && alSides(&a, b, m, go, away, (uint32_t)bk->ipdom, side)) {
      for (uint32_t x = 0; x < fn->nblock; x++) if (side[x]) way[x] = alBoth(fn, way[x], side[x] == 1u ? m : bddNot(&fn->bdd, m)), by[x] = qi;
      continue;
    }
    // All lanes of a set give the same answer, and no lane outside it says yes: then each lane of the set goes the wave's way, also with a no.
    if (s != BDD_FALSE && alWithin(fn, m, s) && bk->ipdom >= 0 && (uint32_t)bk->ipdom < fn->nblock && (s == BDD_TRUE || alSides(&a, b, s, go, away, (uint32_t)bk->ipdom, side))) {
      if (s != BDD_TRUE) for (uint32_t x = 0; x < fn->nblock; x++) if (side[x]) way[x] = alBoth(fn, way[x], s), by[x] = qi;
      continue;
    }
    if (alLeave(&a, b, m, go, away)) { for (uint32_t x = 0; x < fn->nblock; x++) if (a.in[x]) way[x] = BDD_FALSE, by[x] = qi; continue; }   // no real question in there
    ask[qi] = 1u;
  }
  // 2. an any() that is used as a value, the first lane's values, and everything that looks at other lanes in another way
  for (uint32_t i = 0; ok && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (alDead(in) || in->block >= fn->nblock || !fn->blocks[in->block].reachable) continue;
    if (px ? alMeets(fn, in) : quads && alQuadRead(fn, in)) {   // all lanes, or none of this
      if (way[in->block] == BDD_TRUE || v2AlonePlant == 5) { o->quads += !px; goto values; }
      if (by[in->block] == UINT32_MAX || ++tries > AL_TRIES) { ok = alNo(o, "who meets", i); break; }
      real[by[in->block]] = 1u; goto again;
    }
    switch (in->kind) {
      case V2_OP_BALLOT: case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE: case V2_OP_WQM:
        ok = alNo(o, "another lane", in->kind); break;
      case V2_OP_LDS_OP: if ((in->aux1 == 1u || in->aux1 == 2u) && !alQuadRead(fn, in)) ok = alNo(o, "a neighbour", i); break;
      case V2_OP_READFIRSTLANE: {
        o->first++;
        const V2Val v = in->nargs ? fn->args[in->arg_off] : V2_VAL_NONE;
        if (v >= fn->nval) { ok = alNo(o, "first lane", i); break; }
        const BddId s = a.alike[v];
        if (s == BDD_TRUE || v2AlonePlant == 4) break;
        const BddId on = in->nargs > 1u ? alSet(fn, fn->args[in->arg_off + 1u]) : BDD_NONE;
        const BddId use = in->dst < fn->nval ? a.want[in->dst] : BDD_NONE;
        if (on != BDD_NONE && use != BDD_NONE && alWithin(fn, on, s) && alWithin(fn, use, on)) break;
        ask[i] = 1u;
        break;
      }
      default: break;
    }
  values:
    for (uint32_t k = 0; ok && in->kind != V2_OP_BRANCH && k < in->nargs; k++) {
      const V2Inst *q = alDef(fn, fn->args[in->arg_off + k]);
      if (q && q->kind == V2_OP_ANY && !alDead(q)) ask[fn->def_inst[fn->args[in->arg_off + k]]] = 1u;
    }
  }
  // 3. a real question: outside loops, with the mask of those who ask, and none of them may have gone round it
  for (uint32_t i = 0; ok && i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (alDead(in) || in->block >= fn->nblock || !fn->blocks[in->block].reachable) continue;
    if (in->kind == V2_OP_ANY) { o->any++; o->any_ask += ask[i]; }
    if (!ask[i]) continue;
    if (in->kind == V2_OP_READFIRSTLANE) o->first_ask++;
    if (loop[in->block] && !px) { ok = alNo(o, in->kind == V2_OP_ANY ? "any in a loop" : "first lane in a loop", i); break; }
    const uint32_t k = in->kind == V2_OP_ANY ? 0u : 1u;
    const BddId on = in->nargs > k ? alSet(fn, fn->args[in->arg_off + k]) : BDD_NONE;
    if (px && way[in->block] != BDD_TRUE && (on == BDD_NONE || !alWithin(fn, on, way[in->block])) && by[in->block] != UINT32_MAX && ++tries <= AL_TRIES) { real[by[in->block]] = 1u; goto again; }
    if (px && way[in->block] == BDD_TRUE) continue;
    if (on == BDD_NONE || !alWithin(fn, on, way[in->block])) { ok = alNo(o, "who asks", i); break; }
    if (in->kind == V2_OP_READFIRSTLANE) {   // with nobody on the wave reads lane 0, which may have gone another way
      const BddId use = in->dst < fn->nval ? a.want[in->dst] : BDD_NONE;
      if (on != BDD_TRUE && !alWithin(fn, use, on)) { ok = alNo(o, "first lane of nobody", i); break; }
    }
  }
done:
  if (kept) for (uint32_t b = 0; b < fn->nblock; b++) free(kept[b]);
  free(kept);
  free(a.alike); free(a.want); free(a.body); free(a.in); free(a.seen); free(a.turn); free(a.off); free(a.rep); free(a.q); free(loop); free(side); free(way); free(real); free(by);
  return ok;
}
