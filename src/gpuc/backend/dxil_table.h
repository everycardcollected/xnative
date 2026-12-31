// dxil_table.h: a stretch of a program that only sorts one small number becomes a table.
//
//     if (x == 0) r = 0; else if (x == 1) r = 1; else if (x == 2) r = 4; ...   (30 of them: what kind of material a pixel has)
//
// Where every thread is one console lane and asks only itself, such a stretch is a function of x and nothing else. It is worked out here for every value x can have, by running the program's own
// instructions, and what comes out of it is written as bits: bit x of a constant says what the answer for x is. The branches go. A chain of thirty also kept Apple's compiler busy for minutes.
//
// When it is taken, all of this has to hold (any other shape stays as it is):
//   - one block leads in (head), one block is behind (join: the next one that every way passes), and nothing jumps into the middle or back;
//   - in between there is only arithmetic on masks and numbers: no reads, no writes, no questions to other lanes;
//   - x is a whole number between 0 and 31 for certain (dxil_range.h);
//   - every branch, and every value the join takes from the stretch, can be worked out from x alone, for each of those numbers;
//   - nothing behind the stretch reads a value from inside it except through the join.
// Behind it stands a ladder: "is it one of these? then this piece of work; is it one of those? then that one...". Each piece ends at a join where the next test follows, and the lanes that come from there know
// its answer already: only certain numbers got into the piece. Where that is so for every way in, and the join does nothing that could not be done before it, the ways go straight to where the test would have sent them (dxTableAhead,
// dxTablePast), and the values the join made are made where the ways really meet. The same with joins that only lead to another join. Apple's compiler does neither, and thirty joins with thirty values each cost.
//
// The program itself is not touched: the writer goes on with a copy. Part of dxil_emit.c.
#pragma once
#include "dxil_range.h"

enum { DX_TABLE_X = 32, DX_TABLE_STEPS = 6 };   // values of x; the fewest blocks between head and join that are worth it: two or three tests are cheaper as they are
typedef struct {
  V2Func fn;            // the copy; what isn't named below still belongs to the first program
  uint32_t (*val)[DX_TABLE_X]; uint32_t nval;   // V2_OP_TABLE: aux0 is the row, column x the answer (0 or 1 for masks)
  uint32_t taken, blocks;   // stretches, and blocks that went with them
  uint32_t past;        // joins the ways are led past
  void **mem; uint32_t nmem, room_inst, room_val, room_arg;
  // for the work itself
  uint8_t *keep; uint8_t *in; uint32_t *stamp, *num; uint8_t *known; uint32_t now;
  V2Val x; uint32_t xv;
} DxTables;

// A row as sums of single bits: for each part, bit x of `word` says whether `mask` is in the answer for x; `always` is in all of them. Gives the number of parts.
typedef struct { uint32_t word, mask; } DxTablePart;
static unsigned dxTableParts(const uint32_t row[DX_TABLE_X], DxTablePart part[32], uint32_t *always) {
  uint32_t word[32] = {0}; unsigned n = 0;
  *always = UINT32_MAX;
  for (uint32_t x = 0; x < (uint32_t)DX_TABLE_X; x++) { *always &= row[x]; for (uint32_t b = 0; b < 32u; b++) word[b] |= (row[x] >> b & 1u) << x; }
  for (uint32_t b = 0; b < 32u; b++) {
    if (!word[b] || (*always >> b & 1u)) continue;
    unsigned k = 0;
    while (k < n && part[k].word != word[b]) k++;
    if (k == n) part[n++] = (DxTablePart){word[b], 0u};
    part[k].mask |= 1u << b;
  }
  return n;
}

static void dxTablesFree(DxTables **t) {
  if (!*t) return;
  V2Func *fn = &(*t)->fn;
  free(fn->insts); free(fn->blocks); free(fn->args); free(fn->rpo); free(fn->use_cnt); free(fn->phi_blks); free(fn->def_inst); free(fn->val_bdd); free(fn->val_prov);   // a join's new list of instructions lies in args
  free((*t)->val); free((*t)->in); free((*t)->stamp); free((*t)->num); free((*t)->known); free((*t)->keep);
  for (uint32_t i = 0; i < (*t)->nmem; i++) free((*t)->mem[i]);
  free((*t)->mem); free(*t); *t = NULL;
}

// Two whole numbers compared: 0, 1, or -1 for a compare that is not followed here.
static int dxTableCmp(const V2Inst *c, uint32_t a, uint32_t b) {
  const uint32_t mods = (c->aux1 >> 8) & 0xfffu; const char type = (char)(c->aux1 & 0xffu);
  if ((mods && mods != 0xc30u) || (type != 'u' && type != 'i')) return -1;
  const int64_t l = type == 'i' ? (int64_t)(int32_t)a : (int64_t)a, r = type == 'i' ? (int64_t)(int32_t)b : (int64_t)b;
  switch (c->aux0) {
    case V2_CMP_LT: return l < r;
    case V2_CMP_LE: return l <= r;
    case V2_CMP_GT: return l > r;
    case V2_CMP_GE: return l >= r;
    case V2_CMP_EQ: return l == r;
    case V2_CMP_LG: case V2_CMP_NE: case V2_CMP_NEQ: return l != r;
    default: return -1;
  }
}

// The value v for the x of the moment; 0: not known. Joins inside the stretch are filled in on the way (dxTableWalk).
static int dxTableVal(DxTables *t, V2Val v, unsigned depth, uint32_t *out) {
  const V2Func *fn = &t->fn;
  if (v >= fn->nval) return 0;
  if (v == t->x) { *out = t->xv; return 1; }
  if (t->stamp[v] == t->now) { *out = t->num[v]; return t->known[v]; }
  const uint32_t i = fn->def_inst[v];
  if (i >= fn->ninst || depth > 200u) return 0;
  const V2Inst *in = &fn->insts[i]; const V2Val *a = fn->args + in->arg_off;
  uint32_t p = 0, q = 0, r = 0; int ok = 0;
  const int mask = in->type == V2_T_BOOL;
  if (mask && fn->val_bdd && (fn->val_bdd[v] == BDD_TRUE || fn->val_bdd[v] == BDD_FALSE)) { r = fn->val_bdd[v] == BDD_TRUE; ok = 1; }
  else if (!mask && in->type != V2_T_U32 && in->type != V2_T_I32) ok = 0;
  else switch (in->kind) {
    case V2_OP_CONST: r = mask ? in->imm64 != 0 : (uint32_t)in->imm64; ok = 1; break;
    case V2_OP_TABLE: ok = dxTableVal(t, a[0], depth + 1u, &p) && p < (uint32_t)DX_TABLE_X; r = ok ? t->val[in->aux0][p] : 0u; break;
    case V2_OP_NONHELPER: ok = fn->c->p->stage == GPU_COMPUTE; r = 1u; break;
    case V2_OP_WQM: ok = dxTableVal(t, a[0], depth + 1u, &p) && p; r = 1u; break;   // on in this lane: on in its group of four
    case V2_OP_VALU: {
      const char *nm = in->aux0 < (uint32_t)V2_NVECTOR_ROWS && !(in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) ? v2VectorRows[in->aux0].name : "";
      for (unsigned k = 0; k < 2u && k < in->nargs; k++) if ((in->aux1 >> (6u * k) & 63u) != 0x30u) nm = "";   // the plain whole word
      if (!strcmp(nm, "v_mov_b32")) ok = dxTableVal(t, a[0], depth + 1u, &r);
      else if (in->nargs == 2u && (!strcmp(nm, "v_and_b32") || !strcmp(nm, "v_or_b32") || !strcmp(nm, "v_lshrrev_b32"))) {
        ok = dxTableVal(t, a[0], depth + 1u, &p) && dxTableVal(t, a[1], depth + 1u, &q); r = nm[2] == 'a' ? p & q : nm[2] == 'o' ? p | q : q >> (p & 31u);
      }
      else if (!strcmp(nm, "v_cndmask_b32") && in->nargs == 3u && dxTableVal(t, a[2], depth + 1u, &p)) ok = dxTableVal(t, a[p ? 1 : 0], depth + 1u, &r);
      break;
    }
    case V2_OP_SALU: ok = !in->aux1 && in->aux0 < (uint32_t)V2_NSCALAR_ROWS && !strcmp(v2ScalarRows[in->aux0].name, "s_mov_b32") && dxTableVal(t, a[0], depth + 1u, &r); break;
    case V2_OP_CMP: if (in->nargs == 2u && dxTableVal(t, a[0], depth + 1u, &p) && dxTableVal(t, a[1], depth + 1u, &q)) { const int c = dxTableCmp(in, p, q); ok = c >= 0; r = c == 1; } break;
    case V2_OP_ANY: ok = !t->keep[i] && dxTableVal(t, a[0], depth + 1u, &r); break;   // the lane's own answer
    case V2_OP_PSEL: case V2_OP_SELECT:
      if (dxTableVal(t, a[0], depth + 1u, &p)) ok = dxTableVal(t, a[p ? 1 : 2], depth + 1u, &r);
      else if (dxTableVal(t, a[1], depth + 1u, &p) && dxTableVal(t, a[2], depth + 1u, &q) && p == q) { r = p; ok = 1; }
      break;
    case V2_OP_BOOL_NOT: ok = dxTableVal(t, a[0], depth + 1u, &p); r = !p; break;
    case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR: {
      const int kp = dxTableVal(t, a[0], depth + 1u, &p), kq = dxTableVal(t, a[1], depth + 1u, &q); uint32_t got[2] = {0, 0};   // which answers are possible
      for (uint32_t n = 0; n < 4u; n++) {
        const uint32_t l = n & 1u, m = n >> 1;
        if ((kp && l != p) || (kq && m != q)) continue;
        got[in->kind == V2_OP_BOOL_AND ? l & m : in->kind == V2_OP_BOOL_OR ? l | m : in->kind == V2_OP_BOOL_XOR ? l ^ m : in->kind == V2_OP_BOOL_ANDN2 ? l & !m : in->kind == V2_OP_BOOL_ORN2 ? l | !m :
            in->kind == V2_OP_BOOL_NAND ? !(l & m) : in->kind == V2_OP_BOOL_NOR ? !(l | m) : l == m] = 1u;
      }
      ok = got[0] != got[1]; r = got[1];
      break;
    }
    default: break;
  }
  t->stamp[v] = t->now; t->known[v] = (uint8_t)ok; t->num[v] = r; *out = r;
  return ok;
}

// From head to join for the x of the moment. Gives the block the join is entered from, UINT32_MAX: the way is not known.
static uint32_t dxTableWalk(DxTables *t, uint32_t head, uint32_t join) {
  const V2Func *fn = &t->fn;
  for (uint32_t b = head, n = 0; n <= fn->nblock; n++) {
    const V2Block *bk = &fn->blocks[b];
    const V2Inst *br = &fn->insts[bk->insts[bk->ninst - 1u]];
    uint32_t c = 0, to = (uint32_t)bk->succ[0];
    if (br->kind == V2_OP_BRANCH) {
      if (!dxTableVal(t, fn->args[br->arg_off], 0, &c)) return UINT32_MAX;
      to = (uint32_t)bk->succ[(c != 0u) == (br->aux0 != 0u)];
    }
    if (to == join) return b;
    const V2Block *nx = &fn->blocks[to];
    for (uint32_t k = 0; k < nx->nphi; k++) {   // no join of the stretch hangs on another one of its own block: that would need a way back
      const V2Inst *ph = &fn->insts[nx->phis[k]]; uint32_t v = 0; int ok = 0;
      if (ph->dst >= fn->nval) continue;
      for (uint32_t j = 0; j < ph->nargs; j++) if (fn->phi_blks[ph->arg_off + j] == b) ok = dxTableVal(t, fn->args[ph->arg_off + j], 0, &v);
      t->stamp[ph->dst] = t->now; t->known[ph->dst] = (uint8_t)ok; t->num[ph->dst] = v;
    }
    b = to;
  }
  return UINT32_MAX;
}

// The stretch behind head: its blocks into t->in (1). Gives how many, 0: not of the shape.
static uint32_t dxTableStretch(DxTables *t, uint32_t head, uint32_t join) {
  const V2Func *fn = &t->fn; uint32_t n = 0;
  memset(t->in, 0, fn->nblock);
  for (uint32_t r = 0, on = 0; r < fn->nrpo; r++) {   // each block after all that lead to it, as nothing jumps back
    const uint32_t b = fn->rpo[r]; const V2Block *bk = &fn->blocks[b];
    if (b == head) { on = 1; continue; }
    if (b == join) break;
    if (!on) continue;
    uint32_t from = 0, live = 0;
    for (uint32_t k = 0; k < bk->npred; k++) if (fn->blocks[bk->preds[k]].reachable) { live++; from += bk->preds[k] == head || t->in[bk->preds[k]]; }
    if (!from) continue;
    if (from != live || bk->header || !bk->ninst) return 0;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      if (in->flags & V2_F_DEAD) continue;
      if (in->flags & V2_F_SIDE_FX) return 0;
      switch (in->kind) {
        case V2_OP_NOP: case V2_OP_CONST: case V2_OP_CMP: case V2_OP_PSEL: case V2_OP_SELECT: case V2_OP_BITCAST: case V2_OP_SALU: case V2_OP_VALU: case V2_OP_JUMP: case V2_OP_BRANCH:
        case V2_OP_BOOL_NOT: case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR: case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR: break;
        case V2_OP_ANY: if (t->keep[in->id]) return 0; break;
        default: return 0;
      }
    }
    const uint8_t last = fn->insts[bk->insts[bk->ninst - 1u]].kind;
    if (last != V2_OP_JUMP && last != V2_OP_BRANCH) return 0;
    t->in[b] = 1u; n++;
  }
  const V2Block *jb = &fn->blocks[join];
  for (uint32_t k = 0; n && k < jb->npred; k++) if (fn->blocks[jb->preds[k]].reachable && jb->preds[k] != head && !t->in[jb->preds[k]]) return 0;
  return n;
}

// A number the way out of head hangs on: the side of one of its compares that isn't a constant. nth: the first, the second one that is found...
static V2Val dxTableAsk(const V2Func *fn, V2Val v, unsigned depth, unsigned *nth) {
  if (v >= fn->nval || fn->def_inst[v] >= fn->ninst || depth > 12u) return V2_VAL_NONE;
  const V2Inst *in = &fn->insts[fn->def_inst[v]]; const V2Val *a = fn->args + in->arg_off;
  if (in->kind == V2_OP_CMP && in->nargs == 2u) {
    const int l = fn->insts[fn->def_inst[a[0]]].kind == V2_OP_CONST, r = fn->insts[fn->def_inst[a[1]]].kind == V2_OP_CONST;
    return l == r || (*nth)-- ? V2_VAL_NONE : a[l ? 1 : 0];
  }
  if (in->kind != V2_OP_ANY && (in->kind < V2_OP_BOOL_NOT || in->kind > V2_OP_BOOL_XNOR)) return V2_VAL_NONE;
  for (uint32_t k = 0; k < in->nargs; k++) { const V2Val g = dxTableAsk(fn, a[k], depth + 1u, nth); if (g != V2_VAL_NONE) return g; if (*nth == UINT32_MAX) return V2_VAL_NONE; }
  return V2_VAL_NONE;
}

// Is a value of the stretch read behind it, other than by the join's own joins?
static int dxTableLeaks(const DxTables *t, uint32_t join) {
  const V2Func *fn = &t->fn;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *u = &fn->insts[i];
    if ((u->flags & V2_F_DEAD) || u->block >= fn->nblock || !fn->blocks[u->block].reachable || t->in[u->block] || (u->kind == V2_OP_PHI && u->block == join)) continue;
    for (uint32_t k = 0; k < u->nargs; k++) { const V2Val v = fn->args[u->arg_off + k]; if (v < fn->nval && fn->def_inst[v] < fn->ninst && t->in[fn->insts[fn->def_inst[v]].block]) return 1; }
  }
  return 0;
}

static int dxTableTake(DxTables *t, uint32_t head, uint32_t join, uint32_t gone, char no[96]) {
  V2Func *fn = &t->fn; V2Block *jb = &fn->blocks[join], *hb = &fn->blocks[head];
  uint32_t row = t->nval, live = 0, lo = 0, hi = 0;
  for (uint32_t k = 0; k < jb->nphi; k++) live += !(fn->insts[jb->phis[k]].flags & V2_F_DEAD) && fn->use_cnt[fn->insts[jb->phis[k]].dst];
  if (!live) { snprintf(no, 96, "nothing comes out"); return 0; }
  void *more = realloc(t->val, (size_t)(row + live) * sizeof *t->val);
  if (!more) return 0;
  t->val = more;
  V2Val x = V2_VAL_NONE;
  for (unsigned c = 0; c < 4u && x == V2_VAL_NONE; c++) {
    unsigned nth = c;
    const V2Val v = dxTableAsk(fn, fn->args[fn->insts[hb->insts[hb->ninst - 1u]].arg_off], 0, &nth);
    if (v == V2_VAL_NONE) break;
    const uint8_t ty = fn->insts[fn->def_inst[v]].type;
    const DxRange r = dxRange(fn, v);
    if (r.hi >= (uint32_t)DX_TABLE_X || (ty != V2_T_U32 && ty != V2_T_I32)) { snprintf(no, 96, "number up to %u", r.hi); continue; }
    t->x = v; lo = r.lo; hi = r.hi; x = v;
    for (uint32_t n = lo; n <= hi && x != V2_VAL_NONE; n++) {
      t->now++; t->xv = n;
      const uint32_t from = dxTableWalk(t, head, join);
      if (from == UINT32_MAX) { snprintf(no, 96, "way not known for %u", n); x = V2_VAL_NONE; break; }
      for (uint32_t k = 0, q = 0; k < jb->nphi; k++) {
        const V2Inst *ph = &fn->insts[jb->phis[k]]; uint32_t out = 0; int ok = 0;
        if ((ph->flags & V2_F_DEAD) || !fn->use_cnt[ph->dst]) continue;
        for (uint32_t j = 0; j < ph->nargs; j++) if (fn->phi_blks[ph->arg_off + j] == from) ok = dxTableVal(t, fn->args[ph->arg_off + j], 0, &out);
        if (!ok) { snprintf(no, 96, "value %u not known for %u", ph->dst, n); x = V2_VAL_NONE; break; }
        t->val[row + q++][n] = out;
      }
    }
  }
  if (x == V2_VAL_NONE) return 0;
  for (uint32_t q = 0; q < live; q++) for (uint32_t n = 0; n < (uint32_t)DX_TABLE_X; n++) if (n < lo || n > hi) t->val[row + q][n] = t->val[row + q][lo];   // never asked for

  // The join's values are now instructions of its own that read x; `args` has room for one operand each, the block's list is written anew.
  uint32_t *insts = fn->args + fn->narg + live, n = 0;
  for (uint32_t k = 0; k < jb->nphi; k++) {
    V2Inst *ph = &fn->insts[jb->phis[k]];
    if ((ph->flags & V2_F_DEAD) || !fn->use_cnt[ph->dst]) { ph->flags |= V2_F_DEAD; continue; }
    ph->kind = V2_OP_TABLE; ph->aux0 = row + n; ph->aux1 = 0; ph->imm64 = 0; ph->nargs = 1u; ph->arg_off = fn->narg + n; fn->args[ph->arg_off] = x; insts[n++] = jb->phis[k];
  }
  memcpy(insts + n, jb->insts, (size_t)jb->ninst * sizeof *insts);
  fn->narg += live + n + jb->ninst; t->nval += live;
  jb->insts = insts; jb->ninst += n; jb->nphi = 0;
  for (uint32_t k = 0; k < jb->npred; k++) if (jb->preds[k] == head) { jb->preds += k; break; }
  jb->npred = 1u;
  V2Inst *br = &fn->insts[hb->insts[hb->ninst - 1u]];
  br->kind = V2_OP_JUMP; br->nargs = 0; br->aux0 = 0; hb->nsucc = 1u; hb->succ[0] = (int32_t)join; hb->succ[1] = -1;
  uint32_t w = 0;
  for (uint32_t r = 0; r < fn->nrpo; r++) {
    const uint32_t b = fn->rpo[r]; V2Block *bk = &fn->blocks[b];
    if (!t->in[b]) { bk->rpo = (int32_t)w; fn->rpo[w++] = b; continue; }
    bk->reachable = 0; bk->rpo = -1;
    for (uint32_t k = 0; k < bk->ninst; k++) fn->insts[bk->insts[k]].flags |= V2_F_DEAD;
    for (uint32_t k = 0; k < bk->nphi; k++) fn->insts[bk->phis[k]].flags |= V2_F_DEAD;
  }
  fn->nrpo = w; t->taken++; t->blocks += gone;
  v2ComputeUseCounts(fn);
  return 1;
}

static void *dxTableMem(DxTables *t, size_t size) {   // lives as long as the copy
  void **m = realloc(t->mem, (size_t)(t->nmem + 1u) * sizeof *m);
  if (!m) return NULL;
  t->mem = m; m[t->nmem] = calloc(1, size ? size : 1u);
  return m[t->nmem] ? m[t->nmem++] : NULL;
}

// For every value of the number of the first table: which blocks can a lane with it come to, and which way do the branches there send it? can[block]: the numbers that come here, those that go on to succ[0], and
// to succ[1]. Programs without loops only: there the number is one and the same all the way. NULL: nothing known.
static uint32_t (*dxTableAhead(DxTables *t))[3] {
  const V2Func *fn = &t->fn; const uint32_t nb = fn->nblock; uint32_t tab = UINT32_MAX;
  for (uint32_t i = 0; i < fn->ninst && tab == UINT32_MAX; i++) if (fn->insts[i].kind == V2_OP_TABLE && !(fn->insts[i].flags & V2_F_DEAD)) tab = i;
  if (tab == UINT32_MAX || !fn->nrpo) return NULL;
  t->x = fn->args[fn->insts[tab].arg_off];
  const uint32_t from = fn->insts[fn->def_inst[t->x]].block; const DxRange range = dxRange(fn, t->x);
  uint32_t (*can)[3] = dxTableMem(t, nb * sizeof *can);
  for (uint32_t x = range.lo; can && x <= range.hi && x < (uint32_t)DX_TABLE_X; x++) {
    const uint32_t bit = 1u << x;
    t->now++; t->xv = x; can[fn->rpo[0]][0] |= bit;
    for (uint32_t r = 0; r < fn->nrpo; r++) {
      const uint32_t b = fn->rpo[r]; const V2Block *bk = &fn->blocks[b];
      if (!(can[b][0] & bit) || !bk->ninst) continue;
      const V2Inst *br = &fn->insts[bk->insts[bk->ninst - 1u]]; uint32_t c = 0; int says = -1;
      if (br->kind == V2_OP_BRANCH && br->nargs && v2Dominates(fn, from, b) && dxTableVal(t, fn->args[br->arg_off], 0, &c)) says = (c != 0u) == (br->aux0 != 0u);
      for (int k = 0; k < (int)bk->nsucc; k++) if (says < 0 || says == k) { can[bk->succ[k]][0] |= bit; can[b][1 + k] |= bit; }
    }
  }
  return can;
}

// One value of a join that goes away: arm[block] is what it is at the end of each block that led in; got[block] what it is at the beginning of a block behind it.
typedef struct { DxTables *t; const V2Val *arm; const uint8_t *way; V2Val *got; V2Val was; int bad; } DxTablePhi;
static V2Val dxTableAt(DxTablePhi *w, uint32_t b);
static V2Val dxTableEnd(DxTablePhi *w, uint32_t b) { return w->way[b] ? w->arm[b] : dxTableAt(w, b); }
static V2Val dxTableAt(DxTablePhi *w, uint32_t b) {
  DxTables *t = w->t; V2Func *fn = &t->fn;
  if (w->got[b] != V2_VAL_NONE || w->bad) return w->got[b];
  uint32_t n = 0; int alike = 1; V2Val one = V2_VAL_NONE;
  V2Block *bk = &fn->blocks[b];
  V2Val *v = dxTableMem(t, (size_t)(bk->npred + 1u) * sizeof *v);
  if (!v) { w->bad = 1; return V2_VAL_NONE; }
  for (uint32_t k = 0; k < bk->npred; k++) {
    if (!fn->blocks[bk->preds[k]].reachable) continue;
    v[k] = dxTableEnd(w, bk->preds[k]);
    if (v[k] == V2_VAL_NONE) { w->bad = 1; return V2_VAL_NONE; }
    if (!n++) one = v[k]; else alike &= v[k] == one;
  }
  if (!n) { w->bad = 1; return V2_VAL_NONE; }
  if (alike) return w->got[b] = one;
  if (fn->ninst >= t->room_inst || fn->nval >= t->room_val || fn->narg + n > t->room_arg) { w->bad = 1; return V2_VAL_NONE; }
  uint32_t *phis = dxTableMem(t, (size_t)(bk->nphi + 1u) * sizeof *phis);
  if (!phis) { w->bad = 1; return V2_VAL_NONE; }
  // The same value as before in every lane, only made elsewhere: all that is known of it stays true.
  const uint32_t i = fn->ninst++, d = fn->nval++; V2Inst *in = &fn->insts[i];
  *in = fn->insts[fn->def_inst[w->was]];
  in->id = i; in->block = b; in->kind = V2_OP_PHI; in->aux0 = in->aux1 = 0; in->dst = d; in->nargs = (uint16_t)n; in->arg_off = fn->narg; in->flags &= (uint16_t)~V2_F_DEAD;
  for (uint32_t k = 0; k < bk->npred; k++) if (fn->blocks[bk->preds[k]].reachable) { fn->args[fn->narg] = v[k]; fn->phi_blks[fn->narg++] = bk->preds[k]; }
  fn->def_inst[d] = i; if (fn->val_bdd) fn->val_bdd[d] = fn->val_bdd[w->was]; if (fn->val_prov) fn->val_prov[d] = fn->val_prov[w->was];
  if (bk->nphi) memcpy(phis, bk->phis, bk->nphi * sizeof *phis);
  phis[bk->nphi] = i; bk->phis = phis; bk->nphi++;
  return w->got[b] = d;
}

// Can the ways in go past join j? It has values and a way on, nothing else that anybody needs. to[k]: where way in k goes then.
static int dxTableEmpty(DxTables *t, uint32_t (*can)[3], uint32_t j, uint32_t *to) {
  const V2Func *fn = &t->fn; const V2Block *bk = &fn->blocks[j];
  if (!bk->reachable || bk->header || bk->npred < 2u || !bk->nphi || !bk->ninst || (bk->nsucc != 1u && bk->nsucc != 2u) || (bk->nsucc == 2u && (can[j][1] & can[j][2]))) return 0;
  for (uint32_t k = 0; k < bk->nphi; k++) {   // numbers only: a join of textures or buffers is looked up by what leads to it
    const V2Inst *ph = &fn->insts[bk->phis[k]];
    if (!(ph->flags & V2_F_DEAD) && ph->type != V2_T_BOOL && ph->type != V2_T_U32 && ph->type != V2_T_F32 && ph->type != V2_T_I32 && ph->type != V2_T_U64) return 0;
  }
  for (uint32_t k = 0; k + 1u < bk->ninst; k++) {   // what is worked out here must be the same wherever it is worked out: dxTableCarry does it at the end of each way in
    const V2Inst *in = &fn->insts[bk->insts[k]];
    if (in->flags & V2_F_DEAD) continue;
    if ((in->flags & V2_F_SIDE_FX) || in->dst >= fn->nval || t->keep[in->id]) return 0;
    switch (in->kind) {
      case V2_OP_CONST: case V2_OP_CMP: case V2_OP_PSEL: case V2_OP_SELECT: case V2_OP_BITCAST: case V2_OP_ANY: case V2_OP_BOOL_NOT: case V2_OP_BOOL_AND: case V2_OP_BOOL_OR: case V2_OP_BOOL_XOR:
      case V2_OP_BOOL_ANDN2: case V2_OP_BOOL_ORN2: case V2_OP_BOOL_NAND: case V2_OP_BOOL_NOR: case V2_OP_BOOL_XNOR: break;
      default: return 0;
    }
  }
  for (uint32_t k = 0; k < bk->npred; k++) {
    const uint32_t q = bk->preds[k]; const V2Block *bq = &fn->blocks[q];
    if (!bq->reachable) { to[k] = UINT32_MAX; continue; }
    if (bq->nsucc == 2u && bq->succ[0] == bq->succ[1]) return 0;
    uint32_t side = 0;
    if (bk->nsucc == 2u) {
      const uint32_t come = can[j][0] & (bq->nsucc == 2u ? can[q][bq->succ[0] == (int32_t)j ? 1 : 2] : can[q][0]);
      if (!come || ((come & can[j][1]) && (come & can[j][2]))) return 0;
      side = (come & can[j][2]) != 0u;
    }
    to[k] = (uint32_t)bk->succ[side];
    if (bq->nsucc == 2u && (bq->succ[0] == (int32_t)to[k] || bq->succ[1] == (int32_t)to[k])) return 0;   // two ways from one block to another
  }
  return 1;
}

// The value a lane that comes by way of block q (in k) finds in v at the join: the join's own values are what q brings, what the join works out is worked out at the end of q (made[], by the join's instructions).
static V2Val dxTableCarry(DxTables *t, uint32_t j, uint32_t k, V2Val v, V2Val *made, uint32_t *extra, uint32_t *n) {
  V2Func *fn = &t->fn; const V2Block *jb = &fn->blocks[j]; const uint32_t q = jb->preds[k];
  if (v >= fn->nval) return v;
  const V2Inst d = fn->insts[fn->def_inst[v]];
  if (d.block != j || (d.flags & V2_F_DEAD)) return v;
  if (d.kind == V2_OP_PHI) { for (uint32_t c = 0; c < d.nargs; c++) if (fn->phi_blks[d.arg_off + c] == q) return fn->args[d.arg_off + c]; return V2_VAL_NONE; }
  uint32_t at = 0; while (at < jb->ninst && jb->insts[at] != d.id) at++;
  if (at == jb->ninst) return V2_VAL_NONE;
  if (made[at] != V2_VAL_NONE || !extra) return made[at];
  V2Val arg[4];
  if (d.nargs > 4u) return V2_VAL_NONE;
  for (uint32_t c = 0; c < d.nargs; c++) if ((arg[c] = dxTableCarry(t, j, k, fn->args[d.arg_off + c], made, extra, n)) == V2_VAL_NONE) return V2_VAL_NONE;
  if (fn->ninst >= t->room_inst || fn->nval >= t->room_val || fn->narg + d.nargs > t->room_arg) return V2_VAL_NONE;
  const uint32_t i = fn->ninst++, w = fn->nval++;
  fn->insts[i] = d; fn->insts[i].id = i; fn->insts[i].block = q; fn->insts[i].dst = w; fn->insts[i].arg_off = fn->narg;
  for (uint32_t c = 0; c < d.nargs; c++) fn->args[fn->narg++] = arg[c];
  fn->def_inst[w] = i; if (fn->val_bdd) fn->val_bdd[w] = fn->val_bdd[v]; if (fn->val_prov) fn->val_prov[w] = fn->val_prov[v];
  extra[(*n)++] = i;
  return made[at] = w;
}

static int dxTableReadBehind(const V2Func *fn, uint32_t j, V2Val v) {
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *u = &fn->insts[i];
    if ((u->flags & V2_F_DEAD) || u->block >= fn->nblock || u->block == j || !fn->blocks[u->block].reachable) continue;
    for (uint32_t a = 0; a < u->nargs; a++) if (fn->args[u->arg_off + a] == v) return 1;
  }
  return 0;
}

static int dxTablePast(DxTables *t, uint32_t (*can)[3], uint32_t j, const uint32_t *to) {
  V2Func *fn = &t->fn; V2Block *jb = &fn->blocks[j]; const uint32_t nb = fn->nblock;
  uint8_t *way = dxTableMem(t, nb); V2Val *arm = dxTableMem(t, nb * sizeof *arm), *got = dxTableMem(t, nb * sizeof *got);
  if (!way || !arm || !got) return 0;
  for (uint32_t k = 0; k < jb->npred; k++) if (to[k] != UINT32_MAX) way[jb->preds[k]] = 1u;
  // First what the join itself works out and somebody behind it reads: at the end of each way in.
  V2Val *made = dxTableMem(t, (size_t)(jb->npred * jb->ninst + 1u) * sizeof *made); uint8_t *read = dxTableMem(t, jb->ninst + 1u);
  if (!made || !read) return 0;
  for (uint32_t k = 0; k < jb->npred * jb->ninst; k++) made[k] = V2_VAL_NONE;
  for (uint32_t c = 0; c + 1u < jb->ninst; c++) { const V2Inst *in = &fn->insts[jb->insts[c]]; read[c] = !(in->flags & V2_F_DEAD) && dxTableReadBehind(fn, j, in->dst); }
  for (uint32_t k = 0; k < jb->npred; k++) {
    if (to[k] == UINT32_MAX) continue;
    V2Block *q = &fn->blocks[jb->preds[k]]; uint32_t n = 0;
    uint32_t *extra = dxTableMem(t, (size_t)(jb->ninst + 1u) * sizeof *extra), *all;
    if (!extra) return 0;
    for (uint32_t c = 0; c + 1u < jb->ninst; c++) if (read[c] && dxTableCarry(t, j, k, fn->insts[jb->insts[c]].dst, made + k * jb->ninst, extra, &n) == V2_VAL_NONE) return 0;
    if (!n) continue;
    if (!q->ninst || !(all = dxTableMem(t, (size_t)(q->ninst + n) * sizeof *all))) return 0;
    memcpy(all, q->insts, (size_t)(q->ninst - 1u) * sizeof *all); memcpy(all + q->ninst - 1u, extra, (size_t)n * sizeof *all); all[q->ninst - 1u + n] = q->insts[q->ninst - 1u];
    q->insts = all; q->ninst += n;
  }
  // Then the ways: each block behind the join gets the ways in that are its own, in the place of the join.
  for (unsigned s = 0; s < jb->nsucc; s++) {
    const uint32_t m = (uint32_t)jb->succ[s]; V2Block *mb = &fn->blocks[m]; uint32_t n = 0;
    uint32_t *preds = dxTableMem(t, (size_t)(mb->npred + jb->npred) * sizeof *preds);
    if (!preds) return 0;
    for (uint32_t k = 0; k < mb->npred; k++) {
      if (mb->preds[k] != j) { if (fn->blocks[mb->preds[k]].reachable) preds[n++] = mb->preds[k]; continue; }
      for (uint32_t q = 0; q < jb->npred; q++) if (to[q] == m) preds[n++] = jb->preds[q];
    }
    for (uint32_t k = 0; k < mb->nphi; k++) {
      V2Inst *ph = &fn->insts[mb->phis[k]]; const uint32_t at = fn->narg;
      if (ph->flags & V2_F_DEAD) continue;
      if (at + n + ph->nargs > t->room_arg) return 0;
      for (uint32_t a = 0; a < ph->nargs; a++) {
        const V2Val v = fn->args[ph->arg_off + a]; const uint32_t from = fn->phi_blks[ph->arg_off + a];
        if (from != j) { fn->args[fn->narg] = v; fn->phi_blks[fn->narg++] = from; continue; }
        for (uint32_t q = 0; q < jb->npred; q++) {
          if (to[q] != m) continue;
          uint32_t none = 0; const V2Val w = dxTableCarry(t, j, q, v, made + q * jb->ninst, NULL, &none);   // worked out already: a join's value that comes from here is read behind
          if (w == V2_VAL_NONE) return 0;
          fn->args[fn->narg] = w; fn->phi_blks[fn->narg++] = jb->preds[q];
        }
      }
      ph->arg_off = at; ph->nargs = (uint16_t)(fn->narg - at);
    }
    mb->preds = preds; mb->npred = n;
  }
  for (uint32_t k = 0; k < jb->npred; k++) {
    if (to[k] == UINT32_MAX) continue;
    V2Block *q = &fn->blocks[jb->preds[k]];
    const unsigned side = q->succ[0] == (int32_t)j ? 0u : 1u;
    can[to[k]][0] |= can[j][0] & (q->nsucc == 2u ? can[jb->preds[k]][1 + side] : can[jb->preds[k]][0]);
    q->succ[side] = (int32_t)to[k];
  }
  jb->reachable = 0;
  // Then the values: whoever read one of the join's reads what it is at that place now.
  const uint32_t ninst = fn->ninst;
  for (uint32_t p = 0; p < jb->nphi + jb->ninst; p++) {
    const uint32_t c = p - jb->nphi; const V2Inst *ph = &fn->insts[p < jb->nphi ? jb->phis[p] : jb->insts[c]]; const V2Val was = ph->dst;
    if ((ph->flags & V2_F_DEAD) || (p >= jb->nphi && !read[c])) continue;
    for (uint32_t b = 0; b < nb; b++) got[b] = arm[b] = V2_VAL_NONE;
    if (p < jb->nphi) for (uint32_t a = 0; a < ph->nargs; a++) arm[fn->phi_blks[ph->arg_off + a]] = fn->args[ph->arg_off + a];
    else for (uint32_t k = 0; k < jb->npred; k++) if (to[k] != UINT32_MAX) arm[jb->preds[k]] = made[k * jb->ninst + c];
    DxTablePhi w = {.t = t, .arm = arm, .way = way, .got = got, .was = was};
    for (uint32_t i = 0; i < ninst; i++) {
      const V2Inst *u = &fn->insts[i];
      if ((u->flags & V2_F_DEAD) || u->block >= nb || !fn->blocks[u->block].reachable) continue;
      for (uint32_t a = 0; a < u->nargs; a++) {
        if (fn->args[u->arg_off + a] != was) continue;
        const V2Val v = u->kind == V2_OP_PHI ? dxTableEnd(&w, fn->phi_blks[u->arg_off + a]) : dxTableAt(&w, u->block);
        if (w.bad) return 0;
        fn->args[fn->insts[i].arg_off + a] = v;
      }
    }
  }
  for (uint32_t k = 0; k < jb->nphi; k++) fn->insts[jb->phis[k]].flags |= V2_F_DEAD;
  for (uint32_t k = 0; k < jb->ninst; k++) fn->insts[jb->insts[k]].flags |= V2_F_DEAD;
  t->past++;
  return 1;
}

// The order of the blocks, and who stands before and behind whom, after ways have changed. Without loops one pass each is enough: every block still comes after all that lead to it.
static void dxTableOrder(V2Func *fn) {
  uint32_t w = 0;
  for (uint32_t r = 0; r < fn->nrpo; r++) { const uint32_t b = fn->rpo[r]; if (!fn->blocks[b].reachable) { fn->blocks[b].rpo = -1; continue; } fn->blocks[b].rpo = (int32_t)w; fn->rpo[w++] = b; }
  fn->nrpo = w;
  for (uint32_t r = 0; r < w; r++) {
    V2Block *bk = &fn->blocks[fn->rpo[r]]; int32_t d = -1;
    for (uint32_t k = 0; k < bk->npred; k++) {
      int32_t q = (int32_t)bk->preds[k];
      if (!fn->blocks[q].reachable) continue;
      if (d < 0) { d = q; continue; }
      while (d != q && d >= 0 && q >= 0) { if (fn->blocks[d].rpo > fn->blocks[q].rpo) d = fn->blocks[d].idom; else q = fn->blocks[q].idom; }
    }
    if (r) bk->idom = d;
  }
  for (uint32_t r = w; r-- > 0;) {
    V2Block *bk = &fn->blocks[fn->rpo[r]]; int32_t d = bk->nsucc ? bk->succ[0] : -1, q = bk->nsucc == 2u ? bk->succ[1] : d;
    while (d != q && d >= 0 && q >= 0) { if (fn->blocks[d].rpo < fn->blocks[q].rpo) d = fn->blocks[d].ipdom; else q = fn->blocks[q].ipdom; }
    bk->ipdom = d == q ? d : -1;
  }
}

static int dxTableStraight(DxTables *t) {
  V2Func *fn = &t->fn;
  for (uint32_t b = 0; b < fn->nblock; b++) if (fn->blocks[b].reachable && fn->blocks[b].header) return 1;
  uint32_t (*can)[3] = dxTableAhead(t);
  if (!can) return 1;
  uint32_t *to = NULL;
  for (uint32_t r = 0; r < fn->nrpo; r++) {
    const uint32_t b = fn->rpo[r];
    if (!(to = dxTableMem(t, (size_t)(fn->blocks[b].npred + 1u) * sizeof *to))) return 0;
    if (dxTableEmpty(t, can, b, to) && !dxTablePast(t, can, b, to)) return 0;   // half done: the whole copy is given up
  }
  dxTableOrder(fn);
  v2ComputeUseCounts(fn);
  return 1;
}

// NULL: nothing of the kind in this program, or no memory; then it is written as it is. keep[instruction]: a question that still goes to the wave.
static DxTables *dxTables(const V2Func *was, const uint8_t *keep) {
  __attribute__((cleanup(dxTablesFree))) DxTables *t = NULL;
  uint32_t can = 0, room = 0;
  for (uint32_t b = 0; b < was->nblock; b++) {
    const V2Block *bk = &was->blocks[b];
    if (bk->reachable && bk->nsucc == 2u && bk->ipdom >= 0) can++;
    room += bk->ninst + 2u * bk->nphi;
  }
  if (!can || !(t = calloc(1, sizeof *t))) return NULL;
  t->fn = *was; t->room_inst = was->ninst + 4096u; t->room_val = was->nval + 4096u; t->room_arg = was->narg + room + 131072u;
  V2Func *fn = &t->fn; const size_t nv = (size_t)t->room_val + 1u;
  fn->insts = malloc((size_t)(t->room_inst + 1u) * sizeof *fn->insts); fn->blocks = malloc((size_t)was->nblock * sizeof *fn->blocks); fn->rpo = malloc((size_t)(was->nrpo + 1u) * sizeof *fn->rpo);
  fn->args = malloc((size_t)(t->room_arg + 1u) * sizeof *fn->args); fn->phi_blks = malloc((size_t)(t->room_arg + 1u) * sizeof *fn->phi_blks); fn->def_inst = malloc(nv * sizeof *fn->def_inst);
  fn->val_bdd = was->val_bdd ? malloc(nv * sizeof *fn->val_bdd) : NULL; fn->val_prov = was->val_prov ? malloc(nv * sizeof *fn->val_prov) : NULL; t->keep = calloc(t->room_inst + 1u, 1u);
  fn->use_cnt = calloc(nv, sizeof *fn->use_cnt);
  t->in = calloc(was->nblock + 1u, 1u); t->stamp = calloc(nv, sizeof *t->stamp); t->num = calloc(nv, sizeof *t->num); t->known = calloc(nv, 1u);
  if (!fn->insts || !fn->blocks || !fn->rpo || !fn->args || !fn->phi_blks || !fn->def_inst || (was->val_bdd && !fn->val_bdd) || (was->val_prov && !fn->val_prov) || !t->keep || !fn->use_cnt || !t->in || !t->stamp || !t->num || !t->known) return NULL;
  memcpy(fn->insts, was->insts, (size_t)was->ninst * sizeof *fn->insts); memcpy(fn->blocks, was->blocks, (size_t)was->nblock * sizeof *fn->blocks);
  memcpy(fn->rpo, was->rpo, (size_t)was->nrpo * sizeof *fn->rpo); memcpy(fn->args, was->args, (size_t)was->narg * sizeof *fn->args);
  memcpy(fn->phi_blks, was->phi_blks, (size_t)was->narg * sizeof *fn->phi_blks); memcpy(fn->def_inst, was->def_inst, (size_t)was->nval * sizeof *fn->def_inst); memcpy(t->keep, keep, was->ninst);
  if (fn->val_bdd) memcpy(fn->val_bdd, was->val_bdd, (size_t)was->nval * sizeof *fn->val_bdd);
  if (fn->val_prov) memcpy(fn->val_prov, was->val_prov, (size_t)was->nval * sizeof *fn->val_prov);
  v2ComputeUseCounts(fn);
  const int tell = getenv("XNATIVE_TABLE_TELL") != NULL;
  for (uint32_t r = 0; r < fn->nrpo; r++) {   // outer stretches come before those inside them
    const uint32_t head = fn->rpo[r]; const V2Block *bk = &fn->blocks[head];
    if (bk->nsucc != 2u || bk->ipdom < 0 || (uint32_t)bk->ipdom >= fn->nblock || !bk->ninst || !fn->blocks[bk->ipdom].reachable || fn->blocks[bk->ipdom].header || fn->blocks[bk->ipdom].rpo <= bk->rpo) continue;
    const V2Inst *br = &fn->insts[bk->insts[bk->ninst - 1u]];
    const uint32_t join = (uint32_t)bk->ipdom, n = br->kind == V2_OP_BRANCH && br->nargs ? dxTableStretch(t, head, join) : 0;
    if (n < (uint32_t)DX_TABLE_STEPS) continue;
    char no[96] = "read from behind";
    const int took = !dxTableLeaks(t, join) && dxTableTake(t, head, join, n, no);
    if (tell) fprintf(stderr, "[TABLE] blocks %u to %u, %u between: %s\n", head, join, n, took ? "a table" : no);
  }
  if (!t->taken) return NULL;
  if (!dxTableStraight(t)) return NULL;
  if (tell) fprintf(stderr, "[TABLE] past %u joins\n", t->past);
  DxTables *out = t; t = NULL;
  return out;
}
