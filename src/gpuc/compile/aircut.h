// aircut.h: what cut.h does to a compute library's text, done to the bitcode itself (airlib.h), for a Mac without Apple's Metal tools: large plain parts of the main function become functions
// of their own, marked noinline. The same rule, the same parts, the same order of what goes in and comes out; cut.h says why. The names of values inside functions are left out: nobody reads them.
// Whatever is not understood: the library stays uncut. No Metal, no files: tests/unit/test_aircut.c; compared with cut.h by runs/pack-free/wide/notools/cutb/cmp.py.
#pragma once
#include "airlib.h"
enum { ACUT_MIN = 400, ACUT_ARGS = 40, ACUT_BLOCKS = 41, ACUT_OUTS = 256, ACUT_NONE = 0xffffffffu };
enum { ACT_LIT, ACT_VAL, ACT_VALT, ACT_PHI, ACT_BB, ACT_ABS, ACT_PART };   // a number; a value; a value with its type when it comes later; a value with a sign; a block; a value by its own number; a part's function
typedef struct { uint64_t v; uint8_t k; } ACutTok;
typedef struct { uint32_t code, ab, def, nt, was, nwas; ACutTok *t; } ACutIns;   // def: the value it makes; was: its number among all instructions; nwas: numbers of its record
typedef struct { uint32_t type; int32_t def; uint64_t key; uint8_t ok, isconst; const AirItem *c; uint32_t ctype, to; } ACutVal;   // ok: cut.h knows the type; to: the number in the function being written
typedef struct { ACutIns **in; uint32_t n, room, slot, succ[64], nsucc, *pred, npred, predroom; uint8_t ok, taken, gone; uint32_t to; } ACutBlock;
typedef struct { uint32_t size, e, x, n, r[ACUT_BLOCKS]; } ACutPart;
typedef struct { ACutBlock *b[ACUT_BLOCKS + 1u]; uint32_t id[ACUT_BLOCKS + 1u], nb, arg[ACUT_ARGS], narg, undef, fty, slot; } ACutFn;
typedef struct {
  Air *a; AirItem *mod, *types, *body, *strtab; AirItem **ty; uint32_t nty, tyroom;
  ACutVal *v; uint32_t nv, vroom, base, nargs, nlocal;   // base: the module's own values; nlocal: where those that instructions make begin
  uint32_t *fty, nglob; const AirItem **glob;             // function type and record of each of the module's values, 0 where none
  ACutBlock *b; uint32_t nb, nins; int bad;
  ACutFn *fn; uint32_t nfn, fnroom;
} ACut;
static AirItem *aCutIn(AirItem *me, uint32_t id) { for (uint32_t i = 0; i < me->nin; i++) if (me->in[i].kind == AIR_BLOCK && me->in[i].id == id) return &me->in[i]; return NULL; }
static void *aCutGrow(ACut *c, void *p, uint32_t *room, uint32_t n, size_t each) {
  if (n < *room) return p;
  const uint32_t r = *room ? *room * 2u : 16u; void *q = airGet(c->a, r * each); if (!q) { c->bad = 1; return NULL; }
  if (*room) memcpy(q, p, *room * each);
  *room = r; return q;
}
static uint32_t aCutVal(ACut *c, uint32_t type) {
  c->v = aCutGrow(c, c->v, &c->vroom, c->nv, sizeof *c->v); if (c->bad) return 0;
  c->v[c->nv] = (ACutVal){.type = type, .def = -1}; return c->nv++;
}
// Types
static const AirItem *aCutTy(const ACut *c, uint32_t t) { static const AirItem none = {.id = ACUT_NONE}; return t < c->nty ? c->ty[t] : &none; }
static uint32_t aCutFind(const ACut *c, uint32_t code, const uint64_t *op, uint32_t n) {
  for (uint32_t i = 0; i < c->nty; i++) if (c->ty[i]->id == code && c->ty[i]->n == n && !memcmp(c->ty[i]->op, op, n * 8u)) return i;
  return ACUT_NONE;
}
static uint32_t aCutPtr(const ACut *c, uint32_t to, uint64_t space) { const uint64_t op[2] = {to, space}; return aCutFind(c, 8, op, 2); }
static AirItem aCutRec(ACut *c, uint32_t id, const uint64_t *op, uint32_t n) {
  AirItem r = {.kind = AIR_REC, .id = id, .ab = 3, .n = n, .op = airGet(c->a, (n + 1u) * 8u)};
  if (!r.op) c->bad = 1; else if (n) memcpy(r.op, op, n * 8u);
  return r;
}
static uint32_t aCutType(ACut *c, uint32_t code, const uint64_t *op, uint32_t n) {   // found or made at the end, so no number moves
  const uint32_t f = aCutFind(c, code, op, n); if (f != ACUT_NONE) return f;
  AirItem *keep = airGet(c->a, sizeof *keep), *k = airAdd(c->a, c->types); if (!keep || !k) { c->bad = 1; return 0; }
  *k = *keep = aCutRec(c, code, op, n);
  c->ty = aCutGrow(c, c->ty, &c->tyroom, c->nty, sizeof *c->ty); if (c->bad) return 0;
  c->ty[c->nty] = keep; return c->nty++;
}
static int aCutPlainIn(const ACut *c, uint32_t t, uint32_t deep) {   // the types whose text cut.h reads to the end
  const AirItem *r = aCutTy(c, t);
  if (r->id == 8u) return deep < 8u && !(r->op[1] && aCutTy(c, (uint32_t)r->op[0])->id == 8u) && aCutPlainIn(c, (uint32_t)r->op[0], deep + 1u);
  if (r->id == 18u) { for (uint32_t i = 1; i < r->n; i++) if (aCutTy(c, (uint32_t)r->op[i])->id == 18u) return 0; return !r->op[0]; }
  return r->id == 3u || r->id == 4u || r->id == 7u || r->id == 10u || r->id == 12u || r->id == 20u || r->id == 6u;
}
static int aCutPlain(const ACut *c, uint32_t t) { return aCutPlainIn(c, t, 0); }
// Reading
typedef struct { const uint64_t *op; uint32_t n, at, cur; ACutTok *t; uint32_t nt; } ACutRd;
static void aCutLit(ACut *c, ACutRd *r) { if (r->at >= r->n) c->bad = 1; else r->t[r->nt++] = (ACutTok){r->op[r->at++], ACT_LIT}; }
static void aCutAs(ACut *c, ACutRd *r, uint8_t k) { if (r->at >= r->n) c->bad = 1; else r->t[r->nt++] = (ACutTok){r->op[r->at++], k}; }
static uint32_t aCutRef(ACut *c, ACutRd *r, int typed) {   // forward: the value isn't known yet, but its number is
  if (r->at >= r->n) { c->bad = 1; return 0; }
  const uint32_t id = r->cur - (uint32_t)r->op[r->at++]; r->t[r->nt++] = (ACutTok){id, typed ? ACT_VALT : ACT_VAL};
  if (typed && id >= r->cur) { if (r->at >= r->n) c->bad = 1; else r->at++; }   // the type that stands with it: known again when all are read
  if (id >= 0x7fffffffu) c->bad = 1;
  return id;
}
static uint32_t aCutTypeOf(const ACut *c, uint32_t id) { return id < c->nv ? c->v[id].type : ACUT_NONE; }
static uint32_t aCutShape(const ACut *c, uint32_t like, uint32_t elt) {   // elt, or as many of them as `like` has
  const AirItem *r = aCutTy(c, like); if (r->id != 12u) return elt;
  const uint64_t op[2] = {r->op[0], elt}; return aCutFind(c, 12, op, 2);
}
// One instruction. *type: that of the value it makes (0: none), *ok: cut.h knows it too.
static ACutIns *aCutRead(ACut *c, const AirItem *r, uint32_t cur, uint32_t *type, int *ok, int *makes) {
  if ((r->id == 2u || r->id == 3u) && r->n < 3u) return NULL;
  ACutIns *q = airGet(c->a, sizeof *q); ACutRd d = {r->op, r->n, 0, cur, airGet(c->a, (r->n + 2u) * sizeof *d.t), 0};
  if (!q || !d.t) { c->bad = 1; return NULL; }
  uint32_t x = 0, y; uint64_t t = ACUT_NONE; const uint64_t bit = 1; int good = 0; *makes = 1;
  switch (r->id) {
    case 2: x = aCutRef(c, &d, 1); aCutRef(c, &d, 0); t = aCutTypeOf(c, x); aCutLit(c, &d); good = !(d.t[d.nt - 1u].v == 6u && aCutTy(c, (uint32_t)t)->id != 7u && !(aCutTy(c, (uint32_t)t)->id == 12u && aCutTy(c, (uint32_t)aCutTy(c, (uint32_t)t)->op[1])->id == 7u)); break;
    case 56: case 58: x = aCutRef(c, &d, 1); t = aCutTypeOf(c, x); good = 1; break;
    case 3: aCutRef(c, &d, 1); if (d.at < d.n) t = d.op[d.at]; aCutLit(c, &d); aCutLit(c, &d); good = d.t[d.nt - 1u].v != 12u; break;
    case 6: x = aCutRef(c, &d, 1); aCutRef(c, &d, 1); t = aCutTypeOf(c, x); if (aCutTy(c, (uint32_t)t)->id != 12u) c->bad = 1; else { t = aCutTy(c, (uint32_t)t)->op[1]; good = aCutTy(c, (uint32_t)t)->id != 8u; } break;
    case 7: x = aCutRef(c, &d, 1); aCutRef(c, &d, 0); aCutRef(c, &d, 1); t = aCutTypeOf(c, x); good = 1; break;
    case 8: x = aCutRef(c, &d, 1); aCutRef(c, &d, 0); y = aCutRef(c, &d, 1); { const AirItem *v = aCutTy(c, aCutTypeOf(c, x)); if (v->id != 12u) c->bad = 1; else t = aCutShape(c, aCutTypeOf(c, y), (uint32_t)v->op[1]); } break;
    case 10: *makes = 0; if (d.n) aCutRef(c, &d, 1); break;
    case 11: *makes = 0; aCutAs(c, &d, ACT_BB); if (d.n == 3u) { aCutAs(c, &d, ACT_BB); aCutRef(c, &d, 0); } break;
    case 12: *makes = 0; aCutLit(c, &d); aCutRef(c, &d, 0); aCutAs(c, &d, ACT_BB); while (d.at + 1u < d.n) { aCutAs(c, &d, ACT_ABS); aCutAs(c, &d, ACT_BB); } break;
    case 15: *makes = 0; break;
    case 16:
      if (d.n) t = d.op[0];
      aCutLit(c, &d);
      while (d.at + 1u < d.n) { const uint64_t s = d.op[d.at++]; d.t[d.nt++] = (ACutTok){(uint32_t)(cur - (uint32_t)(s & 1u ? 0u - (uint32_t)(s >> 1) : (uint32_t)(s >> 1))), ACT_PHI}; if (d.t[d.nt - 1u].v >= 0x7fffffffu) c->bad = 1; aCutAs(c, &d, ACT_BB); }
      good = 1; break;
    case 19: if (d.n) t = aCutPtr(c, (uint32_t)d.op[0], 0); aCutLit(c, &d); aCutLit(c, &d); aCutAs(c, &d, ACT_ABS); break;
    case 20: aCutRef(c, &d, 1); if (d.at < d.n) t = d.op[d.at]; good = !(aCutTy(c, (uint32_t)t)->id == 18u && aCutTy(c, (uint32_t)t)->n > 2u); break;
    case 41: aCutRef(c, &d, 1); if (d.at < d.n) t = d.op[d.at]; break;
    case 26:
      t = aCutTypeOf(c, aCutRef(c, &d, 1));
      while (d.at < d.n && !c->bad) { const AirItem *s = aCutTy(c, (uint32_t)t); const uint64_t i = d.op[d.at]; if ((s->id == 18u || s->id == 20u) && i + 1u < s->n) t = s->op[i + 1u]; else if (s->id == 11u) t = s->op[1]; else c->bad = 1; aCutLit(c, &d); }
      break;
    case 27: t = aCutTypeOf(c, aCutRef(c, &d, 1)); aCutRef(c, &d, 1); break;
    case 28: x = aCutRef(c, &d, 1); aCutRef(c, &d, 0); t = aCutShape(c, aCutTypeOf(c, x), aCutFind(c, 7, &bit, 1)); good = 1; break;
    case 29: x = aCutRef(c, &d, 1); aCutRef(c, &d, 0); y = aCutRef(c, &d, 1); t = aCutTypeOf(c, x); good = aCutTy(c, aCutTypeOf(c, y))->id == 7u; break;
    case 34: {
      aCutLit(c, &d); aCutLit(c, &d); if (c->bad) break;
      const uint64_t cc = d.op[1]; if (!(cc >> 15 & 1u)) { c->bad = 1; break; }
      if (cc >> 17 & 1u) aCutLit(c, &d);
      const AirItem *f = d.at < d.n ? aCutTy(c, (uint32_t)d.op[d.at]) : aCutTy(c, ACUT_NONE); aCutLit(c, &d); if (f->id != 21u) { c->bad = 1; break; }
      x = aCutRef(c, &d, 1); t = f->op[1]; good = x < c->base; *makes = aCutTy(c, (uint32_t)t)->id != 2u;
      for (uint32_t i = 2; i < f->n; i++) { const uint32_t p = aCutTy(c, (uint32_t)f->op[i])->id; if (p == 5u || p == 16u || p == 22u) c->bad = 1; aCutRef(c, &d, 0); }
      while (f->op[0] && d.at < d.n && !c->bad) aCutRef(c, &d, 1);
      if (d.at < d.n) c->bad = 1;
      break; }
    case 36: *makes = 0; break;
    case 43:
      if (d.n > 1u) t = d.op[1];
      aCutLit(c, &d); aCutLit(c, &d); x = aCutRef(c, &d, 1); y = 0; while (d.at < d.n && !c->bad) { aCutRef(c, &d, 1); y++; }
      { const AirItem *e = aCutTy(c, (uint32_t)t), *p = aCutTy(c, aCutTypeOf(c, x)); good = y == 1u && p->id == 8u && x >= c->base && !(x < c->nv && c->v[x].isconst) && !(e->id == 18u && e->n > 2u) && e->id != 21u; t = y == 1u && p->id == 8u ? aCutPtr(c, (uint32_t)t, p->op[1]) : ACUT_NONE; }
      break;
    case 44: case 45: *makes = 0; aCutRef(c, &d, 1); aCutRef(c, &d, 1); break;
    case 46: aCutRef(c, &d, 1); aCutRef(c, &d, 1); aCutRef(c, &d, 0); break;
    case 59: aCutRef(c, &d, 1); t = aCutTypeOf(c, aCutRef(c, &d, 1)); break;
    default: c->bad = 1; return NULL;
  }
  while (d.at < d.n && !c->bad) aCutLit(c, &d);
  if (c->bad) return NULL;
  *type = (uint32_t)t; *ok = good && (r->id == 43u ? t != ACUT_NONE : aCutPlain(c, (uint32_t)t));
  *q = (ACutIns){.code = r->id, .ab = r->ab, .def = ACUT_NONE, .nt = d.nt, .t = d.t, .nwas = r->n};
  return q;
}
static const char kACutCalls[] = " fma fmin fmax min max sqrt rsqrt extract_bits insert_bits ctz clz popcount reverse_bits convert saturate clamp abs mul_hi rotate ";
static int aCutPure(const ACut *c, const ACutIns *q) {
  switch (q->code) {
    case 2: { const uint32_t t = aCutTypeOf(c, (uint32_t)q->t[0].v); const AirItem *r = aCutTy(c, t); if (r->id == 12u) r = aCutTy(c, (uint32_t)r->op[1]); return !(q->t[2].v == 6u && r->id != 7u); }
    case 3: { const uint64_t o = q->t[2].v; return o != 9u && o != 10u && o != 12u; }
    case 6: case 7: case 8: case 11: case 16: case 28: case 29: case 43: case 56: case 58: return 1;
    case 20: return q->nt == 4u && !q->t[3].v;
    case 34: {
      if (q->t[1].v >> 14 & 1u || q->t[1].v >> 16 & 1u) return 0;
      const uint64_t f = q->t[q->t[1].v >> 17 & 1u ? 4 : 3].v; const AirItem *r = f < c->base ? c->glob[f] : NULL; if (!r || r->id != 8u || r->n < 2u) return 0;
      const uint64_t from = r->op[0], n = r->op[1]; if (from > c->strtab->nblob || n > c->strtab->nblob - from) return 0;
      const char *s = (const char *)c->strtab->blob + from;
#define ACUT_IS(p, m, w) ((m) >= sizeof(w) - 1u && !memcmp(p, w, sizeof(w) - 1u))
      if (ACUT_IS(s, n, "llvm.")) return !ACUT_IS(s, n, "llvm.mem") && !ACUT_IS(s, n, "llvm.lifetime");
      if (!ACUT_IS(s, n, "air.")) return 0;
      s += 4; uint32_t k = 0; while (k < n - 4u && (s[k] == '_' || (s[k] >= '0' && s[k] <= '9') || ((s[k] | 32) >= 'a' && (s[k] | 32) <= 'z'))) k++;
      if (ACUT_IS(s, k, "fast_")) return k > 5u;
      char w[40]; if (!k || k > 36u) return 0;
      w[0] = ' '; memcpy(w + 1, s, k); w[k + 1u] = ' '; w[k + 2u] = 0; return strstr(kACutCalls, w) != NULL; }
    default: return 0;
  }
}
static void aCutPush(ACut *c, ACutBlock *b, ACutIns *q) { b->in = aCutGrow(c, b->in, &b->room, b->n, sizeof *b->in); if (!c->bad) b->in[b->n++] = q; }
static int aCutConsts(ACut *c, const AirItem *k) {   // numbers the constants of a block
  uint32_t t = ACUT_NONE;
  for (uint32_t i = 0; i < k->nin; i++) {
    const AirItem *r = &k->in[i]; if (r->kind == AIR_ABBREV) continue; if (r->kind != AIR_REC) return 0;
    if (r->id == 1u) { t = r->n ? (uint32_t)r->op[0] : ACUT_NONE; continue; }
    const uint32_t v = aCutVal(c, t); if (c->bad) return 0;
    c->v[v].isconst = 1; c->v[v].c = r; c->v[v].ctype = t;
  }
  return 1;
}
static int aCutEnds(uint32_t code) { return code == 10u || code == 11u || code == 12u || code == 15u; }
// The type table and the values common to all function bodies.
static int aCutModule(ACut *c) {
  AirItem *top = &c->a->top; AirItem *mod = NULL, *str = NULL;
  for (uint32_t i = 0; i < top->nin; i++) if (top->in[i].kind == AIR_BLOCK) { if (top->in[i].id == AIR_B_MODULE) { if (mod) return 0; mod = &top->in[i]; } else if (top->in[i].id == AIR_B_STRTAB) str = &top->in[i]; }
  if (!mod || !str || !(c->types = aCutIn(mod, AIR_B_TYPE))) return 0;
  c->mod = mod; for (uint32_t i = 0; i < str->nin; i++) if (str->in[i].kind == AIR_REC && str->in[i].blob) c->strtab = &str->in[i];
  if (!c->strtab) return 0;
  const uint32_t room = c->types->nin; AirItem *all = airGet(c->a, (room + 1u) * sizeof *all); if (!all) return 0;   // a copy: the block's own list may move when types are added
  for (uint32_t i = 0; i < room; i++) {
    all[i] = c->types->in[i]; const AirItem *r = &all[i]; if (r->kind != AIR_REC || r->id == 1u || r->id == 19u) continue;
    if (r->id == 25u || (r->id == 8u && r->n != 2u) || (r->id == 12u && r->n != 2u) || (r->id == 11u && r->n != 2u) || (r->id == 21u && r->n < 2u) || (r->id == 7u && !r->n) || ((r->id == 18u || r->id == 20u) && !r->n)) return 0;
    c->ty = aCutGrow(c, c->ty, &c->tyroom, c->nty, sizeof *c->ty); if (c->bad) return 0;
    c->ty[c->nty++] = &all[i];
  }
  c->glob = airGet(c->a, (mod->nin + 1u) * sizeof *c->glob); if (!c->glob) return 0;
  uint32_t nr = 0;
  for (uint32_t i = 0; i < mod->nin; i++) {
    AirItem *r = &mod->in[i];
    if (r->kind == AIR_BLOCK && r->id == AIR_B_CONST) { if (!aCutConsts(c, r)) return 0; }
    else if (r->kind == AIR_REC && (r->id == 9u || r->id == 14u || r->id == 15u)) return 0;
    else if (r->kind == AIR_REC && (r->id == 7u || r->id == 8u)) {
      if (nr != c->nv || r->n < 7u) return 0;   // these come before the constants
      c->glob[nr++] = r; (void)aCutVal(c, r->id == 7u ? (r->op[3] >> 1 & 1u ? aCutPtr(c, (uint32_t)r->op[2], r->op[3] >> 2) : ACUT_NONE) : aCutPtr(c, (uint32_t)r->op[2], 0)); if (c->bad) return 0;
    }
  }
  const AirItem **g = airGet(c->a, (c->nv + 1u) * sizeof *g); if (!g) return 0;
  memcpy(g, c->glob, nr * sizeof *g); c->glob = g; c->base = c->nv; c->nglob = nr;
  return 1;
}
static int aCutLoad(ACut *c) {
  if (!aCutModule(c)) return 0;
  AirItem *mod = c->mod; const AirItem *me = NULL;
  for (uint32_t i = 0; i < mod->nin; i++) {
    AirItem *r = &mod->in[i];
    if (r->kind == AIR_BLOCK && r->id == AIR_B_FUNC) { if (c->body) return 0; c->body = r; }
    if (r->kind == AIR_REC && r->id == 8u && !r->op[4]) { if (me) return 0; me = r; }
  }
  if (!c->body || !me) return 0;
  const AirItem *ft = aCutTy(c, (uint32_t)me->op[2]); if (ft->id != 21u || ft->op[0]) return 0;
  if (me->op[6]) {   // attributes of the function itself: the parts would not have them
    AirItem *pa = aCutIn(mod, 9), *pg = aCutIn(mod, 10); if (!pa || !pg) return 0;
    const AirItem *l = NULL; uint64_t k = 0; for (uint32_t i = 0; i < pa->nin; i++) if (pa->in[i].kind == AIR_REC && pa->in[i].id == 2u && ++k == me->op[6]) l = &pa->in[i];
    if (!l) return 0;
    for (uint32_t i = 0; i < l->n; i++) for (uint32_t j = 0; j < pg->nin; j++) if (pg->in[j].kind == AIR_REC && pg->in[j].n > 1u && pg->in[j].op[0] == l->op[i] && pg->in[j].op[1] == 0xffffffffu) return 0;
  }
  for (uint32_t i = 2; i < ft->n; i++) { const uint32_t v = aCutVal(c, (uint32_t)ft->op[i]); if (c->bad) return 0; c->v[v].ok = (uint8_t)aCutPlain(c, (uint32_t)ft->op[i]); }
  c->nargs = c->nv - c->base;
  uint32_t at = 0; const AirItem *f = c->body;
  for (uint32_t i = 0; i < f->nin; i++) {
    const AirItem *r = &f->in[i];
    if (r->kind == AIR_BLOCK) { if (r->id == AIR_B_CONST) { if (c->nins || !aCutConsts(c, r)) return 0; } else if (r->id != AIR_B_VST && r->id != AIR_B_ATTACH) return 0; continue; }
    if (r->kind != AIR_REC) return 0;
    if (r->id == 1u) { if (c->b || !r->n || !r->op[0] || r->op[0] > f->nin || !(c->b = airGet(c->a, r->op[0] * sizeof *c->b))) return 0; c->nb = (uint32_t)r->op[0]; continue; }
    if (at >= c->nb) return 0;
    uint32_t t = ACUT_NONE; int ok = 0, makes = 0; ACutIns *q = aCutRead(c, r, c->nv, &t, &ok, &makes); if (!q) return 0;
    q->was = c->nins++; aCutPush(c, &c->b[at], q); if (c->bad) return 0;
    if (makes) { const uint32_t v = aCutVal(c, t); if (c->bad) return 0; c->v[v].def = (int32_t)at; c->v[v].ok = (uint8_t)ok; q->def = v; }
    if (aCutEnds(q->code)) at++;
  }
  return c->nb && at == c->nb;
}
static void aCutNames(ACut *c) {   // the number that cut.h finds in a value's name, by which it sorts; and the block's
  const AirItem *t = aCutIn(c->body, AIR_B_VST); uint8_t *has = airGet(c->a, c->nv + c->nb + 1u); if (!has) { c->bad = 1; return; }
  for (uint32_t i = 0; t && i < t->nin; i++) {
    const AirItem *r = &t->in[i]; if (r->kind != AIR_REC || (r->id != 1u && r->id != 2u) || !r->n) continue;
    uint64_t k = 0; for (uint32_t j = 1; j < r->n; j++) if (r->op[j] >= '0' && r->op[j] <= '9') k = k * 10u + (r->op[j] - '0');
    if (r->id == 1u) { if (r->op[0] >= c->nv) { c->bad = 1; return; } has[r->op[0]] = 1; c->v[r->op[0]].key = k; }
    else { if (r->op[0] >= c->nb) { c->bad = 1; return; } has[c->nv + r->op[0]] = 1; c->b[r->op[0]].slot = ACUT_NONE; }
  }
  uint32_t s = 0;
  for (uint32_t i = 0; i < c->nargs; i++) if (!has[c->base + i]) c->v[c->base + i].key = s++;
  for (uint32_t i = 0; i < c->nb; i++) {
    if (!has[c->nv + i]) c->b[i].slot = s++;
    for (uint32_t k = 0; k < c->b[i].n; k++) { const uint32_t d = c->b[i].in[k]->def; if (d != ACUT_NONE && !has[d]) c->v[d].key = s++; }
  }
}
static int aCutRegion(const ACut *c, uint32_t e, ACutPart *best) {   // cutRegion of cut.h
  uint32_t r[ACUT_BLOCKS + 1u], n = 1, size = c->b[e].n; int found = 0; r[0] = e;
#define ACUT_IN(b) ({ int y_ = 0; for (uint32_t q_ = 0; q_ < n; q_++) y_ |= r[q_] == (uint32_t)(b); y_; })
  for (;;) {
    int64_t next = -1, only = -1; int many = 0;
    for (uint32_t i = 0; i < n; i++) for (uint32_t k = 0; k < c->b[r[i]].nsucc; k++) {
      const uint32_t s = c->b[r[i]].succ[k]; if (ACUT_IN(s)) continue;
      if (only >= 0 && only != (int64_t)s) many = 1;
      only = s;
      if (!c->b[s].ok || (next >= 0 && (uint32_t)next <= s)) continue;
      int all = 1; for (uint32_t p = 0; p < c->b[s].npred; p++) all &= ACUT_IN(c->b[s].pred[p]);
      if (all) next = s;
    }
    if (only >= 0 && !many) { found = 1; best->size = size; best->e = e; best->x = (uint32_t)only; best->n = n; memcpy(best->r, r, n * sizeof *r); }
    if (next < 0 || n >= ACUT_BLOCKS) return found;
    r[n++] = (uint32_t)next; size += c->b[next].n;
  }
#undef ACUT_IN
}
static int aCutBySize(const void *a, const void *b) { const ACutPart *x = a, *y = b; return x->size != y->size ? (x->size < y->size ? 1 : -1) : x->e < y->e ? -1 : x->e > y->e; }
typedef struct { uint64_t k; uint32_t v; } ACutOut;
static int aCutByNumber(const void *a, const void *b) { const ACutOut *x = a, *y = b; return x->k != y->k ? (x->k < y->k ? -1 : 1) : x->v < y->v ? -1 : x->v > y->v; }
static int aCutIsVal(uint8_t k) { return k == ACT_VAL || k == ACT_VALT || k == ACT_PHI; }
static uint32_t aCutOrder(const ACutIns *q, uint32_t i) { return q->code == 29u && i < 3u ? (i + 2u) % 3u : i; }   // the text of a choice begins with the question
// Writing: a function from blocks of instructions; id: their numbers in main, which jumps name (ACUT_NONE: the last block, `leave`); undef: a type of which an undefined value is needed (ACUT_UNDEF in the tokens), or none.
enum { ACUT_UNDEF = 0x7ffffffeu };
static void aCutUse(ACut *c, uint8_t *use, uint32_t id) {   // a constant and what it is made of
  if (id < c->base || id >= c->nv || !c->v[id].isconst || use[id]) return;
  use[id] = 1; const AirItem *r = c->v[id].c;
  if (r->id == 7u) for (uint32_t i = 0; i < r->n; i++) aCutUse(c, use, (uint32_t)r->op[i]);
  if (r->id == 11u && r->n == 3u) aCutUse(c, use, (uint32_t)r->op[2]);
  if (r->id == 10u && r->n >= 3u) { aCutUse(c, use, (uint32_t)r->op[1]); aCutUse(c, use, (uint32_t)r->op[2]); }
  if (r->id == 12u || r->id == 20u) for (uint32_t i = (r->n & 1u) + 1u; i < r->n; i += 2u) aCutUse(c, use, (uint32_t)r->op[i]);
}
static uint64_t aCutTo(ACut *c, uint64_t id) { if (id < c->base) return id; if (id >= c->nv || c->v[id].to == ACUT_NONE) { c->bad = 1; return 0; } return c->v[id].to; }
static AirItem aCutConst(ACut *c, const AirItem *r) {   // with the new numbers of what it is made of
  AirItem o = *r; if (r->id != 7u && r->id != 10u && r->id != 11u && r->id != 12u && r->id != 20u) { if (r->id > 6u && r->id != 8u && r->id != 9u && r->id != 22u && r->id != 26u) c->bad = 1; return o; }
  o = aCutRec(c, r->id, r->op, r->n); if (c->bad) return o;
  if (r->id == 7u) for (uint32_t i = 0; i < r->n; i++) o.op[i] = aCutTo(c, r->op[i]);
  if (r->id == 11u) { if (r->n != 3u) c->bad = 1; else o.op[2] = aCutTo(c, r->op[2]); }
  if (r->id == 10u) { if (r->n < 3u) c->bad = 1; else { o.op[1] = aCutTo(c, r->op[1]); o.op[2] = aCutTo(c, r->op[2]); } }
  if (r->id == 12u || r->id == 20u) for (uint32_t i = (r->n & 1u) + 1u; i < r->n; i += 2u) o.op[i] = aCutTo(c, r->op[i]);
  return o;
}
static AirItem aCutWrite(ACut *c, ACutBlock *const *b, const uint32_t *id, uint32_t nb, const uint32_t *arg, uint32_t narg, uint32_t undef, uint32_t base, const AirItem *notes) {
  Air *a = c->a; AirItem f = {.kind = AIR_BLOCK, .id = AIR_B_FUNC, .ab = c->body->ab}, k = {.kind = AIR_BLOCK, .id = AIR_B_CONST, .ab = 4}, *p;
  uint8_t *use = airGet(a, c->nv + 1u); uint32_t next = base, un = 0; if (!use) { c->bad = 1; return f; }
#define ACUT_ADD(to, what) do { const AirItem w_ = (what); p = airAdd(a, to); if (!p) { c->bad = 1; return f; } *p = w_; } while (0)
  for (uint32_t i = 0; i < c->nv; i++) c->v[i].to = ACUT_NONE;
  for (uint32_t i = 0; i < narg; i++) c->v[arg[i]].to = next++;
  const uint64_t count = nb; ACUT_ADD(&f, aCutRec(c, 1, &count, 1));
  for (uint32_t i = 0; i < c->nb; i++) c->b[i].to = ACUT_NONE;
  for (uint32_t i = 0; i < nb; i++) { if (id[i] != ACUT_NONE) c->b[id[i]].to = i; for (uint32_t j = 0; j < b[i]->n; j++) for (uint32_t q = 0; q < b[i]->in[j]->nt; q++) if (b[i]->in[j]->t[q].k == ACT_ABS || aCutIsVal(b[i]->in[j]->t[q].k)) aCutUse(c, use, (uint32_t)b[i]->in[j]->t[q].v); }
  for (uint32_t i = c->base; i < c->nv; i++) if (use[i]) c->v[i].to = next++;
  uint64_t t = ACUT_NONE;
  for (uint32_t i = c->base; i < c->nv; i++) if (use[i]) { if (c->v[i].ctype != t) { t = c->v[i].ctype; ACUT_ADD(&k, aCutRec(c, 1, &t, 1)); } ACUT_ADD(&k, aCutConst(c, c->v[i].c)); if (c->bad) return f; p->ab = 3; }
  if (undef != ACUT_NONE) { t = undef; un = next++; ACUT_ADD(&k, aCutRec(c, 1, &t, 1)); ACUT_ADD(&k, aCutRec(c, 3, &t, 0)); }
  if (k.nin) ACUT_ADD(&f, k);
  uint32_t cur = next; for (uint32_t i = 0; i < nb; i++) for (uint32_t j = 0; j < b[i]->n; j++) if (b[i]->in[j]->def != ACUT_NONE) c->v[b[i]->in[j]->def].to = next++;
  uint32_t *num = airGet(a, (c->nins + 1u) * 4u), at = 0; if (!num) { c->bad = 1; return f; }
  memset(num, 0xff, (c->nins + 1u) * 4u);
  for (uint32_t i = 0; i < nb && !c->bad; i++) for (uint32_t j = 0; j < b[i]->n && !c->bad; j++, at++) {
    const ACutIns *q = b[i]->in[j]; uint64_t *o = airGet(a, (q->nt * 2u + 1u) * 8u); uint32_t n = 0; if (!o) { c->bad = 1; return f; }
    if (q->was != ACUT_NONE) num[q->was] = at;
    for (uint32_t x = 0; x < q->nt; x++) {
      const ACutTok s = q->t[x];
      if (s.k == ACT_LIT) { o[n++] = s.v; continue; }
      if (s.k == ACT_BB) { if (s.v == ACUT_UNDEF) o[n++] = nb - 1u; else if (s.v >= c->nb || c->b[s.v].to >= nb) c->bad = 1; else o[n++] = c->b[s.v].to; continue; }
      if (s.k == ACT_PART) { o[n++] = (uint32_t)(cur - (c->base + (uint32_t)s.v)); continue; }
      const uint32_t w = s.v == ACUT_UNDEF ? un : (uint32_t)aCutTo(c, s.v); if (c->bad) return f;
      if (s.k == ACT_ABS) { o[n++] = w; continue; }
      if (s.k == ACT_PHI) { const int64_t z = (int64_t)cur - (int64_t)w; o[n++] = z < 0 ? (uint64_t)-z << 1 | 1u : (uint64_t)z << 1; continue; }
      o[n++] = (uint32_t)(cur - w);
      if (s.k == ACT_VALT && w >= cur) { if (c->v[s.v].type == ACUT_NONE) { c->bad = 1; return f; } o[n++] = c->v[s.v].type; }
    }
    ACUT_ADD(&f, ((AirItem){.kind = AIR_REC, .id = q->code, .ab = n == q->nwas ? q->ab : 3u, .op = o, .n = n}));
    if (q->def != ACUT_NONE) cur++;
  }
  if (notes) {   // the notes on instructions that are still here
    AirItem w = {.kind = AIR_BLOCK, .id = AIR_B_ATTACH, .ab = notes->ab};
    for (uint32_t i = 0; i < notes->nin; i++) {
      const AirItem *r = &notes->in[i]; if (r->kind != AIR_REC || r->id != 11u) { c->bad = 1; return f; }
      if (!(r->n & 1u)) { ACUT_ADD(&w, *r); continue; }
      if (r->op[0] >= c->nins) { c->bad = 1; return f; }
      if (num[r->op[0]] == ACUT_NONE) continue;
      ACUT_ADD(&w, aCutRec(c, 11, r->op, r->n)); if (p->op) p->op[0] = num[r->op[0]];
    }
    if (w.nin) ACUT_ADD(&f, w);
  }
  return f;
}
static ACutIns *aCutNew(ACut *c, uint32_t code, uint32_t room) { ACutIns *q = airGet(c->a, sizeof *q); if (!q) { c->bad = 1; return NULL; } *q = (ACutIns){.code = code, .ab = 3, .def = ACUT_NONE, .was = ACUT_NONE, .t = airGet(c->a, (room + 1u) * sizeof *q->t)}; if (!q->t) c->bad = 1; return q; }
#define ACUT_T(q, val, kind) ((q)->t[(q)->nt++] = (ACutTok){(val), (kind)})
typedef struct { uint32_t v[ACUT_ARGS + 1u], n; } ACutList;
static void aCutPut(ACutList *l, uint32_t v) { for (uint32_t i = 0; i < l->n; i++) if (l->v[i] == v) return; if (l->n <= ACUT_ARGS) l->v[l->n++] = v; }
static int aCutPartOut(ACut *c, const ACutPart *q, uint8_t *in, uint8_t *seen) {   // cutPartOut of cut.h; 0: left where it is
  ACutBlock *const E = &c->b[q->e], *const X = &c->b[q->x]; ACutList arg = {.n = 0}; ACutOut out[ACUT_OUTS]; uint32_t nout = 0, nph = 0, xin[ACUT_BLOCKS], nxin = 0, nxph = 0;
  if (E->slot == ACUT_NONE) return 0;   // a named first block does not happen here
  memset(in, 0, c->nb); for (uint32_t i = 0; i < q->n; i++) in[q->r[i]] = 1;
  while (nph < E->n && E->in[nph]->code == 16u) nph++;
  while (nxph < X->n && X->in[nxph]->code == 16u) nxph++;
  for (uint32_t i = nph; i < E->n; i++) if (E->in[i]->code == 16u) return 0;
  for (uint32_t i = 0; i < X->npred; i++) if (in[X->pred[i]]) xin[nxin++] = X->pred[i];
  for (uint32_t i = 0; i < nxin; i++) { const ACutIns *l = c->b[xin[i]].in[c->b[xin[i]].n - 1u]; uint32_t n = 0; for (uint32_t k = 0; k < l->nt; k++) n += l->t[k].k == ACT_BB && l->t[k].v == q->x; if (n != 1u) return 0; }
#define ACUT_PH(d) ({ int y_ = 0; for (uint32_t q_ = 0; q_ < nph; q_++) y_ |= E->in[q_]->def == (d); y_; })
#define ACUT_LOCAL(d) ((d) >= c->base && ((d) >= c->nv || !c->v[d].isconst))
#define ACUT_MINE(d) (ACUT_LOCAL(d) && c->v[d].def >= 0 && in[c->v[d].def] && !(c->v[d].def == (int32_t)q->e && ACUT_PH(d)))
  for (uint32_t i = 0; i < q->n; i++) for (uint32_t k = i ? 0u : nph; k < c->b[q->r[i]].n; k++) {
    const ACutIns *l = c->b[q->r[i]].in[k];
    for (uint32_t j = 0; j < l->nt; j++) { const ACutTok *t = &l->t[aCutOrder(l, j)]; if (aCutIsVal(t->k) && ACUT_LOCAL(t->v) && !ACUT_MINE(t->v)) aCutPut(&arg, (uint32_t)t->v); }
  }
  for (uint32_t b = 0; b < c->nb; b++) {   // values used outside
    if (c->b[b].gone || (in[b] && b != q->e)) continue;
    for (uint32_t k = 0; k < (b == q->e ? nph : c->b[b].n); k++) {
      const ACutIns *l = c->b[b].in[k]; const int join = b == q->x && k < nxph;
      for (uint32_t j = 0; j < l->nt; j++) {
        if (!aCutIsVal(l->t[j].k) || !ACUT_LOCAL(l->t[j].v)) continue;
        if (join && l->t[j + 1u].v < c->nb && in[l->t[j + 1u].v]) continue;
        const uint32_t m = (uint32_t)l->t[j].v; if (!ACUT_MINE(m) || seen[m]) continue;
        seen[m] = 1; if (nout == ACUT_OUTS) { for (uint32_t w = 0; w < nout; w++) seen[out[w].v] = 0; seen[m] = 0; return 0; }
        out[nout++] = (ACutOut){c->v[m].key, m};
      }
    }
  }
  for (uint32_t i = 0; i < nout; i++) seen[out[i].v] = 0;
  qsort(out, nout, sizeof *out, aCutByNumber);
  const uint32_t nr = nout + nxph; uint32_t *pv = airGet(c->a, (nxph * nxin + 1u) * 4u); uint64_t *rt = airGet(c->a, (nr + 2u) * 8u); if (!pv || !rt) { c->bad = 1; return 0; }
  for (uint32_t i = 0; i < nxph; i++) {   // the joins at X that this part feeds
    const ACutIns *l = X->in[i]; memset(&pv[i * nxin], 0xff, nxin * 4u);
    for (uint32_t j = 1; j + 1u < l->nt; j += 2u) if (l->t[j].k == ACT_PHI) for (uint32_t k = 0; k < nxin; k++) if (l->t[j + 1u].v == xin[k]) pv[i * nxin + k] = (uint32_t)l->t[j].v;
    for (uint32_t k = 0; k < nxin; k++) { const uint32_t v = pv[i * nxin + k]; if (v == ACUT_NONE) { c->bad = 1; return 0; } if (ACUT_LOCAL(v) && !ACUT_MINE(v)) aCutPut(&arg, v); }
  }
  if (arg.n > ACUT_ARGS || !nr) return 0;
  for (uint32_t i = 0; i < arg.n; i++) if (!c->v[arg.v[i]].ok) return 0;
  for (uint32_t i = 0; i < nout; i++) { if ((nxin > 1u && c->v[out[i].v].def != (int32_t)q->e) || !c->v[out[i].v].ok) return 0; rt[1u + i] = c->v[out[i].v].type; }
  for (uint32_t i = 0; i < nxph; i++) { if (!c->v[X->in[i]->def].ok) return 0; rt[1u + nout + i] = c->v[X->in[i]->def].type; }
  const uint32_t T = aCutType(c, 18, rt, nr + 1u); uint64_t ft[ACUT_ARGS + 2u] = {0, T}; for (uint32_t i = 0; i < arg.n; i++) ft[2u + i] = c->v[arg.v[i]].type;
  // the function
  c->fn = aCutGrow(c, c->fn, &c->fnroom, c->nfn, sizeof *c->fn); if (c->bad) return 0;
  ACutFn *fn = &c->fn[c->nfn]; *fn = (ACutFn){.nb = q->n + 1u, .narg = arg.n, .undef = T, .slot = E->slot, .fty = aCutType(c, 21, ft, arg.n + 2u)}; memcpy(fn->arg, arg.v, arg.n * 4u);
  ACutBlock *e = airGet(c->a, sizeof *e), *z = airGet(c->a, sizeof *z); if (!e || !z) { c->bad = 1; return 0; }   // E without its joins, and `leave`
  for (uint32_t k = nph; k < E->n; k++) aCutPush(c, e, E->in[k]);
  if (c->bad) return 0;
  for (uint32_t i = 0; i < q->n; i++) { fn->b[i] = i ? &c->b[q->r[i]] : e; fn->id[i] = q->r[i]; }
  fn->b[q->n] = z; fn->id[q->n] = ACUT_NONE;
  for (uint32_t i = 0; i < nxin; i++) { ACutIns *l = c->b[xin[i]].in[c->b[xin[i]].n - 1u]; for (uint32_t k = 0; k < l->nt; k++) if (l->t[k].k == ACT_BB && l->t[k].v == q->x) l->t[k].v = ACUT_UNDEF; }
  uint32_t last = ACUT_UNDEF, *val = airGet(c->a, (nr + 1u) * 4u); if (!val) { c->bad = 1; return 0; }
  for (uint32_t i = 0; i < nout; i++) val[i] = out[i].v;
  for (uint32_t i = 0; i < nxph; i++) {
    if (nxin == 1u) { val[nout + i] = pv[i]; continue; }
    ACutIns *l = aCutNew(c, 16, 2u * nxin + 1u); if (c->bad) return 0;
    ACUT_T(l, rt[1u + nout + i], ACT_LIT); for (uint32_t k = 0; k < nxin; k++) { ACUT_T(l, pv[i * nxin + k], ACT_PHI); ACUT_T(l, xin[k], ACT_BB); }
    l->def = val[nout + i] = aCutVal(c, (uint32_t)rt[1u + nout + i]); aCutPush(c, z, l); if (c->bad) return 0;
  }
  for (uint32_t i = 0; i < nr; i++) { ACutIns *l = aCutNew(c, 27, 3); if (c->bad) return 0; ACUT_T(l, last, ACT_VALT); ACUT_T(l, val[i], ACT_VALT); ACUT_T(l, i, ACT_LIT); l->def = last = aCutVal(c, T); aCutPush(c, z, l); if (c->bad) return 0; }
  ACutIns *l = aCutNew(c, 10, 1); if (c->bad) return 0;
  ACUT_T(l, last, ACT_VALT); aCutPush(c, z, l);
  // the call in its place. A value that comes out has the same number in both functions here; each function counts anew when it is written
  if (!(l = aCutNew(c, 34, arg.n + 4u)) || c->bad) return 0;
  ACUT_T(l, 0, ACT_LIT); ACUT_T(l, 8u << 1 | 1u << 15, ACT_LIT); ACUT_T(l, fn->fty, ACT_LIT); ACUT_T(l, c->nfn, ACT_PART); for (uint32_t i = 0; i < arg.n; i++) ACUT_T(l, arg.v[i], ACT_VAL);
  const uint32_t whole = l->def = aCutVal(c, T); if (c->bad) return 0;
  E->n = nph; aCutPush(c, E, l);
  for (uint32_t i = 0; i < nr; i++) {
    if (!(l = aCutNew(c, 26, 2)) || c->bad) return 0;
    ACUT_T(l, whole, ACT_VALT); ACUT_T(l, i, ACT_LIT); l->def = i < nout ? out[i].v : (val[i] = aCutVal(c, (uint32_t)rt[1u + i])); aCutPush(c, E, l); if (c->bad) return 0;
  }
  if (!(l = aCutNew(c, 11, 1)) || c->bad) return 0;
  ACUT_T(l, q->x, ACT_BB); aCutPush(c, E, l);
  for (uint32_t i = 0; i < nxph; i++) {   // one arm at X instead of those of the part
    ACutIns *p = X->in[i]; uint32_t n = 1; int put = 0;
    for (uint32_t j = 1; j < p->nt; j++) {
      if (p->t[j].k != ACT_PHI) { p->t[n++] = p->t[j]; continue; }
      const uint64_t b = p->t[j + 1u].v; const int own = b < c->nb && in[b];
      if (!own) { p->t[n++] = p->t[j]; p->t[n++] = p->t[j + 1u]; } else if (!put) { put = 1; p->t[n++] = (ACutTok){val[nout + i], ACT_PHI}; p->t[n++] = (ACutTok){q->e, ACT_BB}; }
      j++;
    }
    p->nt = n;
  }
  for (uint32_t i = 0; i < q->n; i++) { ACutBlock *b = &c->b[q->r[i]]; b->taken = 1; if (i) b->gone = 1; }
  c->nfn++; return !c->bad;
#undef ACUT_PH
#undef ACUT_LOCAL
#undef ACUT_MINE
}
static uint32_t aCutNoinline(ACut *c) {   // the number of an attribute list that says only that
  AirItem *l = aCutIn(c->mod, 9), *g = aCutIn(c->mod, 10), *p; uint64_t most = 0, k = 1; if (!l || !g) { c->bad = 1; return 0; }
  for (uint32_t i = 0; i < g->nin; i++) if (g->in[i].kind == AIR_REC && g->in[i].id == 3u && g->in[i].n && g->in[i].op[0] > most) most = g->in[i].op[0];
  for (uint32_t i = 0; i < l->nin; i++) k += l->in[i].kind == AIR_REC && l->in[i].id == 2u;
  const uint64_t op[4] = {++most, 0xffffffffu, 0, 14}; const AirItem r = aCutRec(c, 3, op, 4), s = aCutRec(c, 2, &most, 1);
  if (!(p = airAdd(c->a, g))) { c->bad = 1; return 0; } *p = r;
  if (!(p = airAdd(c->a, l))) { c->bad = 1; return 0; } *p = s;
  return (uint32_t)k;
}
static int aCutFinish(ACut *c) {   // the module with main and its parts
  Air *a = c->a; const uint32_t base = c->base + c->nfn, list = aCutNoinline(c); if (c->bad) return 0;
  const AirItem *notes = aCutIn(c->body, AIR_B_ATTACH); AirItem *fs = airGet(a, (c->nfn + 1u) * sizeof *fs), *recs = airGet(a, (c->nfn + 1u) * sizeof *recs); ACutBlock **b = airGet(a, c->nb * sizeof *b); uint32_t *id = airGet(a, c->nb * 4u), *arg = airGet(a, (c->nargs + 1u) * 4u), n = 0;
  uint8_t *names = airGet(a, c->strtab->nblob + c->nfn * 24u + 1u); uint32_t nn = c->strtab->nblob; if (!fs || !recs || !b || !id || !arg || !names) return 0;
  memcpy(names, c->strtab->blob, nn);
  for (uint32_t i = 0; i < c->nb; i++) if (!c->b[i].gone) { b[n] = &c->b[i]; id[n++] = i; }
  for (uint32_t i = 0; i < c->nargs; i++) arg[i] = c->base + i;
  fs[0] = aCutWrite(c, b, id, n, arg, c->nargs, ACUT_NONE, base, notes);
  for (uint32_t i = 0; i < c->nfn && !c->bad; i++) {
    const ACutFn *f = &c->fn[i]; fs[i + 1u] = aCutWrite(c, f->b, f->id, f->nb, f->arg, f->narg, f->undef, base, NULL);
    char t[24]; const int z = snprintf(t, sizeof t, "part_v%u", f->slot); const uint64_t op[21] = {nn, (uint64_t)z, f->fty, 8, 0, 3, list, [17] = 1}; memcpy(names + nn, t, (size_t)z); nn += (uint32_t)z; recs[i] = aCutRec(c, 8, op, 21);
  }
  if (c->bad) return 0;
  c->strtab->blob = names; c->strtab->nblob = nn;
  for (uint32_t i = 0; i < c->types->nin; i++) if (c->types->in[i].kind == AIR_REC && c->types->in[i].id == 1u && c->types->in[i].n) c->types->in[i].op[0] = c->nty;
  AirItem *all = airGet(a, (c->mod->nin + 2u * c->nfn) * sizeof *all); uint32_t o = 0; if (!all) return 0;
  for (uint32_t i = 0; i < c->mod->nin; i++) {
    const AirItem *r = &c->mod->in[i]; if (r != c->body) { all[o++] = *r; continue; }
    memcpy(&all[o], recs, c->nfn * sizeof *all); o += c->nfn; memcpy(&all[o], fs, (c->nfn + 1u) * sizeof *all); o += c->nfn + 1u;   // read in this order the parts get the numbers behind all others
  }
  c->mod->in = all; c->mod->nin = c->mod->room = o;
  AirItem *top = &a->top; o = 0;   // the list of names for linkers: it would lack the parts, and nobody needs it
  for (uint32_t i = 0; i < top->nin; i++) if (top->in[i].kind != AIR_BLOCK || top->in[i].id != 25u) top->in[o++] = top->in[i];
  top->nin = o; return !a->bad;
}
// 1: *lib is the cut library. 0: untouched: too small (fewer than `worth` instructions), no part, or something not understood (*why).
static int airCut(uint8_t **lib, size_t *size, uint32_t worth, uint32_t *parts, uint32_t *instructions, const char **why) {
  ACut c = {.a = airRead(*lib, *size)}; ACutPart *cand = NULL; uint32_t ncand = 0; int done = 0; *parts = *instructions = 0; *why = "the library can't be read"; if (!c.a) return 0;
  *why = "something in the function isn't understood";
  if (!aCutLoad(&c)) goto end;
  *instructions = c.nins; *why = "too small"; if (c.nins < worth) goto end;
  *why = "out of memory or an odd jump"; aCutNames(&c); if (c.bad) goto end;
  for (uint32_t i = 0; i < c.nb; i++) {
    ACutBlock *b = &c.b[i]; b->ok = 1; for (uint32_t k = 0; k < b->n; k++) b->ok &= (uint8_t)aCutPure(&c, b->in[k]);
    const ACutIns *l = b->in[b->n - 1u];
    for (uint32_t j = 0; j < l->nt; j++) {
      if (l->t[j].k != ACT_BB) continue;
      const uint64_t to = l->t[j].v; int have = 0; if (to >= c.nb) goto end;
      for (uint32_t k = 0; k < b->nsucc; k++) have |= b->succ[k] == to;
      if (have) continue;
      if (b->nsucc == 64u) goto end;
      b->succ[b->nsucc++] = (uint32_t)to; ACutBlock *g = &c.b[to];
      g->pred = aCutGrow(&c, g->pred, &g->predroom, g->npred, sizeof *g->pred); if (c.bad) goto end;
      g->pred[g->npred++] = i;
    }
  }
  cand = airGet(c.a, c.nb * sizeof *cand); uint8_t *in = airGet(c.a, c.nb), *seen = airGet(c.a, c.nv); if (!cand || !in || !seen) goto end;
  for (uint32_t i = 0; i < c.nb; i++) if (c.b[i].ok && aCutRegion(&c, i, &cand[ncand]) && cand[ncand].size >= ACUT_MIN) ncand++;
  qsort(cand, ncand, sizeof *cand, aCutBySize);
  for (uint32_t i = 0; i < ncand && !c.bad; i++) {
    int no = 0; for (uint32_t k = 0; k < cand[i].n; k++) { const ACutBlock *q = &c.b[cand[i].r[k]]; no |= q->taken; for (uint32_t j = 0; j < q->nsucc; j++) no |= q->succ[j] == cand[i].e; }
    if (!no) *parts += (uint32_t)aCutPartOut(&c, &cand[i], in, seen);
  }
  *why = "a part couldn't be written"; if (c.bad) goto end;
  *why = "no part"; if (!*parts) goto end;
  *why = "the parts couldn't be written"; if (!aCutFinish(&c)) goto end;
  size_t n = 0; uint8_t *o = airWrite(c.a, *lib, *size, &n); if (!o) goto end;
  free(*lib); *lib = o; *size = n; *why = ""; done = 1;
end:
  if (!done) *parts = 0;
  airFree(c.a); return done;
}
