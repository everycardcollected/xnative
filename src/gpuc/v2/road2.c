// road2.c: SHADER_FORM_ROAD, the menu's row "Smooth road near cars" (SMOOTH_ROAD, xn_shader_alt.inc) in the program that blends this picture's bounced and rough reflected light with the pictures
// before (compute program aadfa55d). Our own addition, not the exact picture. Where a pixel has little older light behind it and is no vehicle (stencil bit 0x40), its light is taken from a 7 x 7
// neighbourhood on the same plane:
//   the new bounced light and the new reflected light: their mean, as far as enough neighbours lie on the plane;
//   the older bounced light: its mean around the place it is read from, only from pixels with this pixel's stencil value there, and then up to 80% of the way to the mean of the new light: road out from
//   under a car otherwise keeps its old dark light with a jagged edge.
// What the program's values are is found by the shape of its blend, not by a place in it; a program that differs is refused. The loop goes behind the join where the blended light is ready (block `at`):
//   at -> S, or at -> G -> L (49 rounds) -> F -> S, and everything that stood in `at` moves to S.
#include "v2.h"
#include "tables2.h"
#include "decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RADIUS = 3 };
#define NONE V2_VAL_NONE
#define NO(...) do { snprintf(why, 160, "road form: " __VA_ARGS__); return 0; } while (0)

typedef struct {
  V2Func *fn; uint32_t blk; uint16_t pure; int bad;
  int add, sub, mul, fma, max, min, rcp, sqrt, floor, tof, toi, addi, and_, sel;
  V2Val was[256], is[256]; uint32_t n;   // copies made for `at`
} R;

static V2Inst *def(const V2Func *fn, V2Val v) { return v < fn->nval && fn->def_inst[v] < fn->ninst ? &fn->insts[fn->def_inst[v]] : NULL; }
static V2Val arg(const V2Func *fn, const V2Inst *in, uint32_t k) { return in && k < in->nargs ? fn->args[in->arg_off + k] : NONE; }
static V2Inst *is(const V2Func *fn, V2Val v, V2Kind kind, int row) { V2Inst *in = def(fn, v); return in && in->kind == (uint8_t)kind && (row < 0 || in->aux0 == (uint32_t)row) ? in : NULL; }
static int number(const V2Func *fn, V2Val v, uint32_t bits) { const V2Inst *in = is(fn, v, V2_OP_CONST, -1); return in && (uint32_t)in->imm64 == bits; }
static int alive(const V2Func *fn, const V2Inst *in) { return !(in->flags & V2_F_DEAD) && in->block < fn->nblock && fn->blocks[in->block].reachable; }
static int row(R *r, const char *nm) { for (uint32_t k = 0; k < (uint32_t)V2_NVECTOR_ROWS; k++) if (!strcmp(v2VectorRows[k].name, nm)) return (int)k; r->bad = 1; return -1; }
// An image read of a flat picture: its channels, 0 for anything else.
static unsigned reads(const V2Func *fn, const V2Inst *in, const char *op) {
  if (in->kind != V2_OP_IMG_OP || in->aux0 >= fn->c->nop) return 0u;
  const Inst *g = &fn->c->op[in->aux0].i;
  return !strcmp(g->row->name, op) && instField(g, 3, 3) == 1u && !instField(g, 62, 2) ? instField(g, 8, 4) : 0u;
}

static V2Val put(R *r, V2Kind kind, V2Type type, uint32_t aux0, uint32_t aux1, uint16_t flags, const V2Val *a, unsigned n) {
  for (unsigned k = 0; k < n; k++) if (a[k] == NONE) r->bad = 1;
  if (r->bad) return NONE;
  const uint32_t id = v2EmitInst(r->fn, r->blk, UINT32_MAX, kind, type, flags, 0u, a, (uint8_t)n);
  if (id == UINT32_MAX) { r->bad = 1; return NONE; }
  r->fn->insts[id].aux0 = aux0; r->fn->insts[id].aux1 = aux1;
  return r->fn->insts[id].dst;
}
static uint32_t plain(unsigned n) { uint32_t m = 0; for (unsigned k = 0; k < n; k++) m |= v2PackMod(0, 0, 0, 6) << (6u * k); return m; }
static V2Val op(R *r, int rw, uint32_t mods, int sat, V2Val a, V2Val b, V2Val c) {
  const V2Val v[3] = {a, b, c};
  return put(r, V2_OP_VALU, V2_T_U32, (uint32_t)rw, plain(3) | mods, (uint16_t)(r->pure | (sat ? V2_F_CLAMP : 0)), v, c != NONE ? 3u : b != NONE ? 2u : 1u);
}
static V2Val K(R *r, uint32_t bits) { const V2Val v = r->bad ? NONE : v2ConstU32(r->fn, r->blk, bits); if (v == NONE) r->bad = 1; return v; }
static V2Val F(R *r, float f) { uint32_t b; memcpy(&b, &f, 4); return K(r, b); }
static V2Val add(R *r, V2Val a, V2Val b) { return op(r, r->add, 0, 0, a, b, NONE); }
static V2Val sub(R *r, V2Val a, V2Val b) { return op(r, r->sub, 0, 0, a, b, NONE); }
static V2Val mul(R *r, V2Val a, V2Val b) { return op(r, r->mul, 0, 0, a, b, NONE); }
static V2Val fma3(R *r, V2Val a, V2Val b, V2Val c) { return op(r, r->fma, 0, 0, a, b, c); }
static V2Val sat3(R *r, V2Val a, V2Val b, V2Val c) { return op(r, r->fma, 0, 1, a, b, c); }   // a * b + c between 0 and 1
static V2Val cmp(R *r, unsigned how, char type, uint32_t mods, V2Val a, V2Val b) { const V2Val v[2] = {a, b}; return put(r, V2_OP_CMP, V2_T_BOOL, how, (uint32_t)(uint8_t)type | (plain(2) | mods) << 8, r->pure, v, 2u); }
static V2Val both(R *r, V2Val a, V2Val b) { const V2Val v[2] = {a, b}; return put(r, V2_OP_BOOL_AND, V2_T_BOOL, 0, 0, r->pure, v, 2u); }
static V2Val pick(R *r, V2Val on, V2Val a, V2Val b) { return op(r, r->sel, 0, 0, b, a, on); }   // v_cndmask_b32: the second where the condition holds
static V2Val lerp(R *r, V2Val from, V2Val to, V2Val w) { return fma3(r, sub(r, to, from), w, from); }

// `v` for block r->blk: itself where its block is on every way there, else a copy of what makes it, as long as that only computes or reads constants.
static V2Val here(R *r, V2Val v, unsigned depth) {
  V2Func *fn = r->fn; const V2Inst *in = def(fn, v);
  if (r->bad || !in || !depth) { r->bad = 1; return NONE; }
  if (in->block != r->blk && v2Dominates(fn, in->block, r->blk)) return v;
  for (uint32_t k = 0; k < r->n; k++) if (r->was[k] == v) return r->is[k];
  if (in->block == r->blk) return v;
  switch (in->kind) {
    case V2_OP_CONST: case V2_OP_VALU: case V2_OP_SALU: case V2_OP_MUL_LEGACY: case V2_OP_CB_LOAD: case V2_OP_LOAD_CB: case V2_OP_SMEM_LOAD: case V2_OP_RESULT_PART: case V2_OP_RESOLVE_VIEW: break;
    default: r->bad = 1; return NONE;
  }
  V2Val a[16];
  const uint32_t n = in->nargs, id0 = in->id;
  if (n > 16u) { r->bad = 1; return NONE; }
  for (uint32_t k = 0; k < n; k++) if ((a[k] = here(r, fn->args[fn->insts[id0].arg_off + k], depth - 1u)) == NONE) return NONE;
  const V2Inst was = fn->insts[id0];
  const uint32_t id = v2EmitInst(fn, r->blk, was.src_op, (V2Kind)was.kind, (V2Type)was.type, was.flags, was.reg, a, (uint8_t)n);
  if (id == UINT32_MAX || r->n >= 256u) { r->bad = 1; return NONE; }
  V2Inst *c = &fn->insts[id];
  c->aux0 = was.aux0; c->aux1 = was.aux1; c->imm64 = was.imm64; c->uni = was.uni;
  fn->val_prov[c->dst] = fn->val_prov[v]; fn->val_bdd[c->dst] = fn->val_bdd[v];
  r->was[r->n] = v; r->is[r->n++] = c->dst;
  return c->dst;
}
// The read `like` once more, from `view` at (x, y); its first channel, the others through part().
static V2Val texel(R *r, V2Val like, V2Val view, V2Val x, V2Val y, V2Val on) {
  if (r->bad) return NONE;
  const V2Inst was = *def(r->fn, like); const V2Val a[4] = {view, x, y, on};
  const V2Val v = put(r, V2_OP_IMG_OP, (V2Type)was.type, was.aux0, was.aux1, was.flags, a, 4u);
  if (v != NONE) r->fn->insts[r->fn->def_inst[v]].src_op = was.src_op;
  return v;
}
static V2Val part(R *r, V2Val of, unsigned k) { return k ? put(r, V2_OP_RESULT_PART, V2_T_U32, k, 0, 0, &of, 1u) : of; }
static V2Val phi(R *r, uint32_t blk, V2Val a, uint32_t from_a, V2Val b, uint32_t from_b) {
  const V2Val v[2] = {a, b}; const uint32_t p[2] = {from_a, from_b};
  if (r->bad || a == NONE) { r->bad = 1; return NONE; }
  const uint32_t id = v2EmitPhi(r->fn, blk, V2_T_U32, 0u, v, p, 2u);
  if (id == UINT32_MAX) { r->bad = 1; return NONE; }
  return r->fn->insts[id].dst;
}
static void feed(R *r, V2Val ph, V2Val v) { if (r->bad || v == NONE) { r->bad = 1; return; } r->fn->args[def(r->fn, ph)->arg_off + 1u] = v; }   // the value a loop's phi takes from its own round
static void end(R *r, V2Kind kind, V2Val on) { (void)put(r, kind, V2_T_VOID, 0, 0, 0, &on, on == NONE ? 0u : 1u); }
static int link_(V2Func *fn, uint32_t from, uint32_t to) {
  V2Block *b = &fn->blocks[to];
  uint32_t *p = (uint32_t *)realloc(b->preds, (size_t)(b->npred + 1u) * sizeof *p);
  if (!p) { fn->oom = 1; return 0; }
  b->preds = p; p[b->npred++] = from; b->cap_pred = b->npred;
  fn->blocks[from].succ[fn->blocks[from].nsucc++] = (int32_t)to;
  return 1;
}
// Follows a value through joins that it reaches from one side to the last of them.
static V2Val joined(const V2Func *fn, V2Val v) {
  for (unsigned guard = 0; guard < 8u; guard++) {
    V2Val next = NONE;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if (in->kind == V2_OP_PHI && alive(fn, in)) for (uint32_t k = 0; k < in->nargs; k++) if (arg(fn, in, k) == v) { if (next != NONE && next != in->dst) return NONE; next = in->dst; }
    }
    if (next == NONE) return v;
    v = next;
  }
  return NONE;
}
// The same way once more for `v`, 0 from every side it does not come from.
static V2Val along(R *r, V2Val like, V2Val v, V2Val zero) {
  V2Func *fn = r->fn;
  for (unsigned guard = 0; guard < 8u; guard++) {
    const V2Inst *ph = NULL; uint32_t at = 0;
    for (uint32_t i = 0; i < fn->ninst && !ph; i++) { const V2Inst *in = &fn->insts[i]; if (in->kind == V2_OP_PHI && alive(fn, in)) for (uint32_t k = 0; k < in->nargs; k++) if (arg(fn, in, k) == like) { ph = in; at = k; break; } }
    if (!ph) return v;
    if (ph->nargs > 8u) break;
    V2Val a[8]; uint32_t p[8]; const uint32_t n = ph->nargs, blk = ph->block, off = ph->arg_off; like = ph->dst;
    for (uint32_t k = 0; k < n; k++) { a[k] = k == at ? v : zero; p[k] = fn->phi_blks[off + k]; }
    const uint32_t id = v2EmitPhi(fn, blk, V2_T_U32, 0u, a, p, n);
    if (id == UINT32_MAX) break;
    v = fn->insts[id].dst;
  }
  return NONE;
}

// What the form needs of the program, one of three channels where there are three.
typedef struct {
  V2Val share, now[3], raw[3], old[3], out[3], light;        // share of the older light; the new light with and without the exposure; the older light; the blend; the exposure
  V2Val x, y, depth, stencil, ratio, prev[2], hist, was_st;  // the pixel; its depth and stencil value; exposure then to now; where it was, in pixels less a half; views of the older light and of the other stencil
  V2Val refl[3], bright, keep; uint32_t at, rblk;            // the new reflected light and the two factors that make its share of older light from `share`
} Road;

// sqrt(v) where v > 1, else v: gives v.
static V2Val unroot(const V2Func *fn, const R *r, V2Val v) {
  const V2Inst *s = is(fn, v, V2_OP_VALU, r->sel), *q = s ? is(fn, arg(fn, s, 1), V2_OP_VALU, r->sqrt) : NULL;
  return q && arg(fn, q, 0) == arg(fn, s, 0) ? arg(fn, s, 0) : NONE;
}
static int find(R *r, Road *p, char why[160]) {
  V2Func *fn = r->fn;
  const int fmac = row(r, "v_fmac_f32"), inv = row(r, "v_rcp_iflag_f32");
  if (r->bad) NO("an operation has no row");
  // share = 1 - 1 / pictures
  const V2Inst *q = NULL, *one = NULL;
  for (uint32_t i = 0; i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; if (in->kind == V2_OP_VALU && in->aux0 == (uint32_t)inv && alive(fn, in)) { if (q) NO("two counts of pictures"); q = in; } }
  if (!q) NO("no count of pictures");
  for (uint32_t i = 0; i < fn->ninst && !one; i++) { const V2Inst *in = &fn->insts[i]; if (in->kind == V2_OP_VALU && in->aux0 == (uint32_t)r->sub && alive(fn, in) && number(fn, arg(fn, in, 0), 0x3f800000u) && arg(fn, in, 1) == q->dst) one = in; }
  for (uint32_t i = 0; one && i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; if (in->kind == V2_OP_PSEL && alive(fn, in) && arg(fn, in, 1) == one->dst) p->share = in->dst; }
  if (p->share == NONE) NO("no share of older light");
  // the three blends: base + (root(old) - root(new)) * share
  unsigned got = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->kind != V2_OP_VALU || in->aux0 != (uint32_t)fmac || !alive(fn, in) || arg(fn, in, 1) != p->share) continue;
    const V2Inst *d = is(fn, arg(fn, in, 0), V2_OP_VALU, r->sub);
    if (!d || arg(fn, d, 1) != arg(fn, in, 2)) continue;
    const V2Val old = unroot(fn, r, arg(fn, d, 0)), now = unroot(fn, r, arg(fn, d, 1));
    const V2Inst *m = is(fn, now, V2_OP_MUL_LEGACY, -1), *t = m ? def(fn, arg(fn, m, 1)) : NULL;
    if (!t || old == NONE) continue;
    const unsigned c = t->kind == V2_OP_RESULT_PART ? t->aux0 : 0u;
    const V2Inst *read = c ? def(fn, arg(fn, t, 0)) : t;
    if (c > 2u || (got & 1u << c) || !read || reads(fn, read, "image_load") != 7u) NO("a blend of something else");
    V2Val res = NONE;
    for (uint32_t k = 0; k < fn->ninst; k++) {
      const V2Inst *o = &fn->insts[k], *s = o->kind == V2_OP_PSEL && alive(fn, o) && arg(fn, o, 2) == now ? is(fn, arg(fn, o, 1), V2_OP_VALU, r->sel) : NULL;
      if (s && arg(fn, s, 0) == in->dst) res = o->dst;
    }
    if (res == NONE || (got && (arg(fn, m, 0) != p->light || arg(fn, read, 1) != p->x || arg(fn, read, 2) != p->y))) NO("a blend without its end");
    p->light = arg(fn, m, 0); p->x = arg(fn, read, 1); p->y = arg(fn, read, 2);
    p->now[c] = now; p->raw[c] = t->dst; p->old[c] = old; p->out[c] = joined(fn, res); got |= 1u << c;
    if (p->out[c] == NONE) NO("the blend goes several ways");
  }
  if (got != 7u) NO("not three blends");
  p->at = def(fn, p->out[0])->block;
  for (unsigned c = 0; c < 3; c++) { const V2Inst *e = def(fn, p->out[c]); if (e->kind != V2_OP_PHI || e->block != p->at) NO("the blends end in different blocks"); }
  // the older light: gathers of one view, with the exposure's ratio in front
  const uint32_t ob = def(fn, p->old[0])->block, nb = def(fn, p->raw[0])->block;
  for (unsigned c = 0; c < 3; c++) { const V2Inst *m = is(fn, p->old[c], V2_OP_MUL_LEGACY, -1); if (!m || m->block != ob || (c && arg(fn, m, 0) != p->ratio)) NO("no older light"); p->ratio = arg(fn, m, 0); }
  const V2Inst *g = NULL;
  for (uint32_t i = 0; i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; if (in->block == ob && alive(fn, in) && reads(fn, in, "image_gather4_lz") == 4u) { if (g) NO("two older pictures"); g = in; } }
  if (!g) NO("no read of the older light");
  p->hist = arg(fn, g, 0);
  for (unsigned k = 0; k < 2; k++) {   // its place: (floor(p) + 1) / size
    const V2Inst *m = is(fn, arg(fn, g, 2u + k), V2_OP_MUL_LEGACY, -1), *a = m ? is(fn, arg(fn, m, 1), V2_OP_VALU, r->add) : NULL, *f = a && number(fn, arg(fn, a, 0), 0x3f800000u) ? is(fn, arg(fn, a, 1), V2_OP_VALU, r->floor) : NULL;
    if (!f) NO("the older light is read elsewhere");
    p->prev[k] = arg(fn, f, 0);
  }
  // the reads at the pixel itself: depth first of all, the stencil beside the new light, the other stencil behind the join, the reflected light after that
  uint32_t depth_at = UINT32_MAX;
  const V2Inst *refl = NULL;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!alive(fn, in) || in->kind != V2_OP_IMG_OP || arg(fn, in, 1) != p->x || arg(fn, in, 2) != p->y) continue;
    const unsigned ch = reads(fn, in, "image_load"); const uint32_t o = (uint32_t)fn->blocks[in->block].rpo;
    if (ch == 1u && o < depth_at) { p->depth = in->dst; depth_at = o; }
    if (ch == 2u && in->block == nb) { if (p->stencil != NONE) NO("two stencils"); p->stencil = in->dst; }
    if (ch == 2u && in->block == p->at) { if (p->was_st != NONE) NO("two other stencils"); p->was_st = arg(fn, in, 0); }
    if (ch == 7u && o > (uint32_t)fn->blocks[p->at].rpo && (!refl || o < (uint32_t)fn->blocks[refl->block].rpo)) refl = in;
  }
  if (p->depth == NONE || p->stencil == NONE || p->was_st == NONE || !refl) NO("a read at the pixel is missing");
  p->rblk = refl->block;
  if (!v2Dominates(fn, p->at, p->rblk) || !v2Dominates(fn, def(fn, p->depth)->block, p->at) || !v2Dominates(fn, nb, p->at)) NO("a read is on another way");
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!alive(fn, in) || in->block != p->rblk || in->kind != V2_OP_MUL_LEGACY || arg(fn, in, 0) != p->light) continue;
    const V2Inst *t = def(fn, arg(fn, in, 1)); const unsigned c = t->kind == V2_OP_RESULT_PART ? t->aux0 : 0u;
    if (c < 3u && (c ? arg(fn, t, 0) : t->dst) == refl->dst) p->refl[c] = t->dst;
  }
  if (p->refl[0] == NONE || p->refl[1] == NONE || p->refl[2] == NONE) NO("the reflected light is used otherwise");
  // its share: share * a * b, in the block behind it
  const V2Val sh = joined(fn, p->share);
  if (sh == NONE || def(fn, sh)->block != p->at) NO("the share ends elsewhere");
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i], *m = alive(fn, in) && in->kind == V2_OP_MUL_LEGACY ? is(fn, arg(fn, in, 0), V2_OP_MUL_LEGACY, -1) : NULL;
    if (!m || arg(fn, m, 0) != sh || fn->blocks[in->block].idom != (int32_t)p->rblk) continue;
    if (p->bright != NONE) NO("two shares of older reflected light");
    p->bright = arg(fn, m, 1); p->keep = arg(fn, in, 1);
  }
  if (p->bright == NONE) NO("no share of older reflected light");
  return 1;
}

static int moreBlocks(V2Func *fn, uint32_t n) {
  V2Block *b = (V2Block *)realloc(fn->blocks, (size_t)(fn->nblock + n) * sizeof *b);
  if (b) fn->blocks = b;
  uint32_t *o = (uint32_t *)realloc(fn->rpo, (size_t)(fn->nrpo + n) * sizeof *o);
  if (o) fn->rpo = o;
  if (!b || !o) { fn->oom = 1; return 0; }
  for (uint32_t k = 0; k < n; k++) {
    V2Block *v = &fn->blocks[fn->nblock + k];
    memset(v, 0, sizeof *v);
    v->id = fn->nblock + k; v->ipdom = -1; v->succ[0] = v->succ[1] = -1; v->reachable = 1; v->path_bdd = BDD_TRUE; v->entry_exec = BDD_NONE;
  }
  fn->nblock += n;
  return 1;
}

// 1: done. 0: the program is not the one described above, `why` says where; `fn` is then of no use.
int v2RoadForm(V2Func *fn, char why[160]) {
  R rr = {.fn = fn, .pure = V2_F_PURE_ALU}, *const r = &rr;
  r->add = row(r, "v_add_f32"); r->sub = row(r, "v_sub_f32"); r->mul = row(r, "v_mul_f32"); r->fma = row(r, "v_fma_f32"); r->max = row(r, "v_max_f32"); r->min = row(r, "v_min_f32");
  r->rcp = row(r, "v_rcp_f32"); r->sqrt = row(r, "v_sqrt_f32"); r->floor = row(r, "v_floor_f32"); r->tof = row(r, "v_cvt_f32_i32"); r->toi = row(r, "v_cvt_i32_f32"); r->addi = row(r, "v_add_nc_u32");
  r->and_ = row(r, "v_and_b32"); r->sel = row(r, "v_cndmask_b32");
  Road p; memset(&p, 0xff, sizeof p);
  if (!fn->c || !find(r, &p, why)) return 0;
  const uint32_t was_uses = fn->ninst, at = p.at;
  const V2Val none = v2ConstU32(fn, fn->rpo[0], 0u);   // zero for every join, at the end of the first block
  if (none == NONE) NO("no memory");
  V2Val old[3];
  for (unsigned c = 0; c < 3; c++) if ((old[c] = along(r, p.share, p.old[c], none)) == NONE || def(fn, old[c])->block != at) NO("the older light does not reach the join");
  const V2Val share = joined(fn, p.share);
  if (!moreBlocks(fn, 4u)) NO("no memory");
  const uint32_t S = fn->nblock - 4u, G = S + 1u, L = S + 2u, E = S + 3u;

  // Everything in `at` behind its joins goes to S.
  V2Block *A = &fn->blocks[at], *B = &fn->blocks[S];
  B->insts = A->insts; B->ninst = A->ninst; B->cap_inst = A->cap_inst; A->insts = NULL; A->ninst = A->cap_inst = 0;
  B->nsucc = A->nsucc; B->succ[0] = A->succ[0]; B->succ[1] = A->succ[1]; A->nsucc = 0; A->succ[0] = A->succ[1] = -1;
  for (uint32_t k = 0; k < B->ninst; k++) fn->insts[B->insts[k]].block = S;
  for (uint32_t s = 0; s < B->nsucc; s++) {
    V2Block *t = &fn->blocks[B->succ[s]];
    for (uint32_t k = 0; k < t->npred; k++) if (t->preds[k] == at) t->preds[k] = S;
    for (uint32_t k = 0; k < t->nphi; k++) { const V2Inst *in = &fn->insts[t->phis[k]]; for (uint32_t a = 0; a < in->nargs; a++) if (fn->phi_blks[in->arg_off + a] == at) fn->phi_blks[in->arg_off + a] = S; }
  }
  for (uint32_t b = 0; b < S; b++) if (fn->blocks[b].idom == (int32_t)at && b != at) fn->blocks[b].idom = (int32_t)S;
  // The loop comes last in the order of writing: the table of bindings is numbered by first use and must stay the usual program's.
  uint32_t w = 0;
  for (uint32_t k = 0; k < fn->nrpo; k++) if (fn->rpo[k] == at) w = k + 1u;
  memmove(fn->rpo + w + 1u, fn->rpo + w, (size_t)(fn->nrpo - w) * sizeof *fn->rpo);
  fn->rpo[w] = S; fn->rpo[fn->nrpo + 1u] = G; fn->rpo[fn->nrpo + 2u] = L; fn->rpo[fn->nrpo + 3u] = E; fn->nrpo += 4u;
  for (uint32_t k = 0; k < fn->nrpo; k++) fn->blocks[fn->rpo[k]].rpo = (int32_t)k;
  fn->blocks[S].idom = fn->blocks[G].idom = (int32_t)at; fn->blocks[L].idom = (int32_t)G; fn->blocks[E].idom = (int32_t)L; fn->blocks[L].header = 1;
  if (!link_(fn, at, G) || !link_(fn, at, S) || !link_(fn, G, L) || !link_(fn, L, E) || !link_(fn, L, L) || !link_(fn, E, S)) NO("no memory");

  const V2Inst *read = def(fn, p.raw[0]);
  const V2Val like1 = p.depth, like3 = read->dst, on = arg(fn, read, read->nargs - 1u), views[3] = {arg(fn, def(fn, p.depth), 0), arg(fn, read, 0), arg(fn, def(fn, p.refl[0]), 0)};

  // at: is there anything to do? Full weight up to half older light, none from 7/8 on. Not within the first few thousandths of depth's start (the hands, the car's own cabin and the sky).
  r->blk = at;
  const V2Val zero = K(r, 0u), slope = F(r, -1.0f / 0.375f), top = F(r, 0.875f / 0.375f), z = here(r, p.depth, 8u);
  const V2Val near_ = sat3(r, z, F(r, 500.0f), F(r, -0.002f * 500.0f));
  const V2Val rshare = mul(r, mul(r, share, here(r, p.bright, 24u)), here(r, p.keep, 24u));
  const V2Val wb = sat3(r, share, slope, top), wr = sat3(r, rshare, slope, top);
  const V2Val some = cmp(r, V2_CMP_GT, 'f', 0, mul(r, near_, op(r, r->max, 0, 0, wb, wr, NONE)), zero);
  const V2Val still = cmp(r, V2_CMP_EQ, 'u', 0, op(r, r->and_, 0, 0, K(r, 0x40u), p.stencil, NONE), zero);
  const V2Val go = both(r, both(r, on, still), some);   // of the lanes that read the light at all
  const V2Val any = put(r, V2_OP_ANY, V2_T_BOOL, 0, 0, 0, &go, 1u);
  end(r, V2_OP_BRANCH, any);

  // G: the plane through the pixel (the smaller of the two steps on each axis) and how far from it still counts
  r->blk = G; r->n = 0;
  const V2Val yes = v2ConstBool(fn, G, true);
  const V2Val vz = here(r, views[0], 8u), vb = here(r, views[1], 8u), vst = here(r, p.was_st, 8u), vh = here(r, p.hist, 8u), vr = here(r, views[2], 8u);
  V2Val step[2], hp[2];
  for (unsigned k = 0; k < 2 && !r->bad; k++) {
    const V2Val m1 = K(r, 0xffffffffu), p1 = K(r, 1u);
    const V2Val hi = texel(r, like1, vz, k ? p.x : op(r, r->addi, 0, 0, p.x, p1, NONE), k ? op(r, r->addi, 0, 0, p.y, p1, NONE) : p.y, yes);
    const V2Val lo = texel(r, like1, vz, k ? p.x : op(r, r->addi, 0, 0, p.x, m1, NONE), k ? op(r, r->addi, 0, 0, p.y, m1, NONE) : p.y, yes);
    const V2Val up = sub(r, hi, z), dn = sub(r, z, lo);
    step[k] = pick(r, cmp(r, V2_CMP_LT, 'f', v2PackMod(0, 1, 0, 0) | v2PackMod(0, 1, 0, 0) << 6, up, dn), up, dn);
    hp[k] = op(r, r->toi, 0, 0, op(r, r->floor, 0, 0, add(r, here(r, p.prev[k], 8u), F(r, 0.5f)), NONE, NONE), NONE, NONE);
  }
  const V2Val tol = op(r, r->max, 0, 0, op(r, r->min, 0, 0, mul(r, mul(r, z, F(r, 1.33f)), z), mul(r, z, F(r, 0.02f)), NONE), F(r, 1e-9f), NONE), itol = op(r, r->rcp, 0, 0, tol, NONE, NONE);
  const V2Val gz = K(r, 0u), first = K(r, (uint32_t)-RADIUS);
  end(r, V2_OP_JUMP, NONE);

  // L: one neighbour a round
  r->blk = L; r->n = 0;
  const V2Val ox = phi(r, L, first, G, first, L), oy = phi(r, L, first, G, first, L);
  V2Val s[11], a[11];   // new bounced light, new reflected light, older bounced light, and the weights of the first two and of the third
  for (unsigned k = 0; k < 11; k++) s[k] = phi(r, L, gz, G, gz, L);
  const V2Val qx = op(r, r->addi, 0, 0, p.x, ox, NONE), qy = op(r, r->addi, 0, 0, p.y, oy, NONE), hx = op(r, r->addi, 0, 0, hp[0], ox, NONE), hy = op(r, r->addi, 0, 0, hp[1], oy, NONE);
  const V2Val d = texel(r, like1, vz, qx, qy, yes);
  const V2Val flat = fma3(r, step[1], op(r, r->tof, 0, 0, oy, NONE, NONE), fma3(r, step[0], op(r, r->tof, 0, 0, ox, NONE, NONE), z));
  const V2Val lz = K(r, 0u), l1 = F(r, 1.0f);
  const V2Val near1 = op(r, r->fma, v2PackMod(1, 1, 0, 0), 1, sub(r, d, flat), itol, l1);   // 1 - |distance| / tolerance
  const V2Val wn = pick(r, cmp(r, V2_CMP_GT, 'f', 0, d, lz), near1, lz);
  const V2Val st = part(r, texel(r, like3, vst, hx, hy, yes), 1u);
  const V2Val wo = pick(r, cmp(r, V2_CMP_EQ, 'u', 0, st, p.stencil), wn, lz);
  const V2Val t[3] = {texel(r, like3, vb, qx, qy, yes), texel(r, like3, vr, qx, qy, yes), texel(r, like3, vh, hx, hy, yes)};
  for (unsigned k = 0; k < 9; k++) a[k] = fma3(r, part(r, t[k / 3u], k % 3u), k < 6u ? wn : wo, s[k]);
  a[9] = add(r, s[9], wn); a[10] = add(r, s[10], wo);
  for (unsigned k = 0; k < 11; k++) feed(r, s[k], a[k]);
  const V2Val i1 = K(r, 1u), full = K(r, RADIUS), nx = op(r, r->addi, 0, 0, ox, i1, NONE), wrap = cmp(r, V2_CMP_EQ, 'u', 0, ox, full);
  feed(r, ox, pick(r, wrap, first, nx));
  feed(r, oy, pick(r, wrap, op(r, r->addi, 0, 0, oy, i1, NONE), oy));
  end(r, V2_OP_BRANCH, both(r, wrap, cmp(r, V2_CMP_EQ, 'u', 0, oy, full)));

  // E: the means, how far to trust them, and the program's blend once more
  r->blk = E; r->n = 0;
  const V2Val e0 = K(r, 0u), e1 = F(r, 1.0f), fifth = F(r, 0.2f), tenth = F(r, 0.1f);
  const V2Val has = cmp(r, V2_CMP_GT, 'f', 0, a[9], tenth), in = pick(r, has, op(r, r->rcp, 0, 0, a[9], NONE, NONE), e1), io = op(r, r->rcp, 0, 0, op(r, r->max, 0, 0, a[10], tenth, NONE), NONE, NONE);
  const V2Val sure = pick(r, has, mul(r, sat3(r, a[9], fifth, F(r, -6.0f * 0.2f)), near_), e0), osure = mul(r, sat3(r, a[10], fifth, F(r, -3.0f * 0.2f)), near_);
  const V2Val fb = mul(r, wb, sure), fo = mul(r, wb, osure), fp = mul(r, fb, F(r, 0.8f)), fr = pick(r, go, mul(r, wr, sure), e0), ratio = here(r, p.ratio, 8u), past = cmp(r, V2_CMP_GT, 'f', 0, share, e0);
  V2Val got[7];
  for (unsigned c = 0; c < 3; c++) {
    const V2Val mean = mul(r, a[c], in), now = mul(r, p.light, lerp(r, p.raw[c], mean, fb));
    const V2Val calm = lerp(r, old[c], mul(r, mul(r, a[6u + c], io), ratio), fo), pulled = lerp(r, calm, mul(r, mean, p.light), fp);
    const V2Val nr = pick(r, cmp(r, V2_CMP_GT, 'f', 0, now, e1), op(r, r->sqrt, 0, 0, now, NONE, NONE), now), hr = pick(r, cmp(r, V2_CMP_GT, 'f', 0, pulled, e1), op(r, r->sqrt, 0, 0, pulled, NONE, NONE), pulled);
    const V2Val m = lerp(r, nr, hr, share), sq = pick(r, cmp(r, V2_CMP_GT, 'f', 0, m, e1), mul(r, m, m), m);
    got[c] = pick(r, go, pick(r, past, sq, now), p.out[c]);
    got[3u + c] = mul(r, a[3u + c], in);
  }
  got[6] = fr;
  end(r, V2_OP_JUMP, NONE);

  // S: the blend from either side, and the reflected light where the program takes it up
  V2Val end_[7];
  for (unsigned k = 0; k < 7; k++) end_[k] = phi(r, S, k < 3u ? p.out[k] : zero, at, got[k], E);
  if (r->bad) NO("no memory, or a value that does not reach the join");
  for (uint32_t i = 0; i < was_uses; i++) {   // the program's own instructions
    const V2Inst *u = &fn->insts[i];
    if (!alive(fn, u) || (u->kind == V2_OP_PHI && u->block == at)) continue;
    for (uint32_t k = 0; k < u->nargs; k++) for (unsigned c = 0; c < 3; c++) if (arg(fn, u, k) == p.out[c]) fn->args[u->arg_off + k] = end_[c];
  }
  r->blk = p.rblk == at ? S : p.rblk; r->n = 0;
  V2Block *Q = &fn->blocks[r->blk];
  const uint32_t before = Q->ninst;
  const V2Val takes = cmp(r, V2_CMP_GT, 'f', 0, end_[6], zero);
  V2Val mixed[3];
  for (unsigned c = 0; c < 3; c++) mixed[c] = pick(r, takes, lerp(r, p.refl[c], end_[3u + c], end_[6]), p.refl[c]);
  if (r->bad) NO("no memory");
  // They were put before the block's last instruction; their place is right behind the reads.
  uint32_t last = 0;
  for (uint32_t k = 0; k < before; k++) for (unsigned c = 0; c < 3; c++) if (Q->insts[k] == fn->def_inst[p.refl[c]] && k + 1u > last) last = k + 1u;
  const uint32_t made = Q->ninst - before;
  uint32_t *mine = (uint32_t *)malloc((size_t)(made + 1u) * sizeof *mine);
  if (!mine || !last || last >= before) { free(mine); NO("no place for the reflected light"); }
  memcpy(mine, Q->insts + before - 1u, (size_t)made * sizeof *mine);
  memmove(Q->insts + last + made, Q->insts + last, (size_t)(before - 1u - last) * sizeof *mine);
  memcpy(Q->insts + last, mine, (size_t)made * sizeof *mine);
  free(mine);
  for (uint32_t i = 0; i < was_uses; i++) {
    const V2Inst *u = &fn->insts[i];
    if (!alive(fn, u) || u->kind == V2_OP_RESULT_PART) continue;
    for (uint32_t k = 0; k < u->nargs; k++) for (unsigned c = 0; c < 3; c++) if (arg(fn, u, k) == p.refl[c]) fn->args[u->arg_off + k] = mixed[c];
  }
  return fn->oom ? 0 : 1;
}
