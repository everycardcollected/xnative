// airconst.h: what constmem.h does to a compute library's text, done to the bitcode itself (airlib.h), for a Mac without Apple's Metal tools: the game's constant buffers are read from Metal's constant
// memory. constmem.h says which pointers and why. No instruction comes or goes, so no value gets another number: the cast in front of the pointer's load, the load and the casts behind it name other types.
// A pointer that needs more than that (its place is cast for something else too) stays device memory, and so does whatever is not understood. No Metal, no files: tests/unit/test_airconst.c.
#pragma once
#include "aircut.h"
enum { ACON_BIT = 11, ACON_SEXT = 2, ACON_ADD = 0, ACON_MUL = 2, ACON_OR = 11 };
typedef struct { ACut *c; ACutIns **in; AirItem **rec; int32_t *def; uint32_t *at, *use, n; uint8_t *turn; } ACon;   // by instruction: it, its record, whether it loads a pointer that changes; by value: who makes it, who uses it
static const ACutIns *aConMade(const ACon *k, uint32_t v, uint32_t code) { return v < k->c->nv && k->def[v] >= 0 && k->in[k->def[v]]->code == code ? k->in[k->def[v]] : NULL; }
static uint32_t aConType(const ACon *k, uint32_t v) { return v < k->c->nv ? k->c->v[v].type : ACUT_NONE; }
static int aConPtr(const ACon *k, uint32_t t, uint64_t space, uint32_t *to) { const AirItem *r = aCutTy(k->c, t); if (r->id != 8u || r->op[1] != space) return 0; *to = (uint32_t)r->op[0]; return 1; }
static int aConInt(const ACon *k, uint32_t t, uint32_t bits) { const AirItem *r = aCutTy(k->c, t); return r->id == 7u && r->op[0] == bits; }
static int aConNumber(const ACon *k, uint32_t v, uint64_t *x) {   // a whole number from 0 on
  if (v >= k->c->nv || !k->c->v[v].isconst || aCutTy(k->c, k->c->v[v].ctype)->id != 7u) return 0;
  const AirItem *r = k->c->v[v].c;
  if (r->id == 2u) { *x = 0; return 1; }
  if (r->id != 4u || r->n != 1u || r->op[0] & 1u || r->op[0] >> 31) return 0;
  *x = r->op[0] >> 1; return 1;
}
static int aConPlain(const ACon *k, uint32_t t, uint32_t deep) {   // numbers, and vectors, arrays and nameless structures of them: no pointer in it
  const AirItem *r = aCutTy(k->c, t);
  if (r->id == 11u || r->id == 12u) return deep < 8u && aConPlain(k, (uint32_t)r->op[1], deep + 1u);
  if (r->id == 18u) { for (uint32_t i = 1; i < r->n; i++) if (deep >= 8u || !aConPlain(k, (uint32_t)r->op[i], deep + 1u)) return 0; return 1; }
  return r->id == 3u || r->id == 4u || r->id == 7u || r->id == 10u;
}
static int aConStep(const ACon *k, uint32_t of, uint32_t op, uint32_t op2, uint32_t *v, uint64_t *x) {   // of = v op x
  const ACutIns *q = aConMade(k, of, 2); if (!q || q->nt < 3u || (q->t[2].v != op && q->t[2].v != op2) || !aConInt(k, aConType(k, of), 32) || !aConNumber(k, (uint32_t)q->t[1].v, x)) return 0;
  *v = (uint32_t)q->t[0].v; return 1;
}
static int aConGep(const ACon *k, uint32_t v, const ACutIns **out) {   // one step of bytes in constant memory
  const ACutIns *q = aConMade(k, v, 43); uint32_t to;
  if (!q || q->nt != 4u || !aConInt(k, (uint32_t)q->t[1].v, 8) || !aConPtr(k, aConType(k, (uint32_t)q->t[2].v), 2, &to) || !aConInt(k, to, 8) || !aConInt(k, aConType(k, (uint32_t)q->t[3].v), 64)) return 0;
  *out = q; return 1;
}
// Heap entry a pointer comes from, or -1: as cmEntry.
static int aConEntry(const ACon *k, uint32_t v) {
  const ACut *c = k->c; uint64_t off = 0, x; uint32_t dyn = ACUT_NONE; const ACutIns *q;
  for (int turn = 0; turn < 9 && v < c->nv && k->def[v] >= 0; turn++) {
    if ((q = aConMade(k, v, 3))) { if (q->t[2].v != ACON_BIT) return -1; v = (uint32_t)q->t[0].v; continue; }
    if (!aConGep(k, v, &q)) return -1;
    v = (uint32_t)q->t[2].v; const uint32_t i = (uint32_t)q->t[3].v;
    if (aConNumber(k, i, &x)) off += x; else if (dyn == ACUT_NONE && i < c->nv && k->def[i] >= 0) dyn = i; else return -1;
  }
  if (v < c->base || v >= c->base + c->nargs) return -1;
  if (dyn != ACUT_NONE) {
    uint32_t a, b;
    if (!(q = aConMade(k, dyn, 3)) || q->t[2].v != ACON_SEXT) return -1;
    a = (uint32_t)q->t[0].v; if (!aConInt(k, aConType(k, a), 32)) return -1;
    if (aConStep(k, a, ACON_ADD, ACON_OR, &b, &x)) { off += x; a = b; }
    if (!aConStep(k, a, ACON_MUL, ACON_MUL, &b, &x) || x != 24u) return -1;
    if (!(q = aConMade(k, b, 20)) || !aConInt(k, (uint32_t)q->t[1].v, 32) || !aConPtr(k, aConType(k, (uint32_t)q->t[0].v), 2, &a)) return -1;
    if (!(q = aConMade(k, (uint32_t)q->t[0].v, 3)) || q->t[2].v != ACON_BIT || !aConGep(k, (uint32_t)q->t[0].v, &q) || q->t[0].v || !aConNumber(k, (uint32_t)q->t[3].v, &x) || x != 428u) return -1;
  }
  return off % 24u || off / 24u > 0xffffu ? -1 : (int)(off / 24u);
}
// Everything made of pointer v is a read, at a fixed place? Lists the instructions, counts the reads.
static int aConReads(const ACon *k, uint32_t v, uint8_t *mark, uint32_t *list, uint32_t *n, uint32_t *reads, int depth) {
  if (depth > 12) return 0;
  for (uint32_t u = k->at[v]; u < k->at[v + 1u]; u++) {
    const uint32_t i = k->use[u]; const ACutIns *q = k->in[i]; uint64_t x; uint32_t to;
    if ((int64_t)i <= k->def[v]) return 0;   // stands before what makes the pointer: its record names the type too
    if (q->code == 20u) { if (q->nt != 4u || q->t[3].v) return 0; if (!mark[i]) { mark[i] = 1; list[(*n)++] = i; ++*reads; } continue; }
    if (q->code == 3u) { if (q->t[2].v != ACON_BIT || !aConPtr(k, (uint32_t)q->t[1].v, 1, &to) || !aConPlain(k, to, 0)) return 0; }
    else if (q->code == 43u) { if (q->t[2].v != v) return 0; for (uint32_t j = 3; j < q->nt; j++) if (!aConNumber(k, (uint32_t)q->t[j].v, &x)) return 0; }   // a place worked out at run time
    else return 0;
    if (mark[i]) continue;
    mark[i] = 1; list[(*n)++] = i;
    if (q->def == ACUT_NONE || !aConReads(k, q->def, mark, list, n, reads, depth + 1)) return 0;
  }
  return 1;
}
static int aConLoad(ACon *k) {   // who makes and who uses what
  ACut *c = k->c; Air *a = c->a; const uint32_t ni = c->nins; uint32_t n = 0;
  k->n = ni; k->in = airGet(a, (ni + 1u) * sizeof *k->in); k->rec = airGet(a, (ni + 1u) * sizeof *k->rec); k->def = airGet(a, (c->nv + 1u) * 4u); k->at = airGet(a, (c->nv + 3u) * 4u); k->turn = airGet(a, ni + 1u);
  if (a->bad) return 0;
  for (uint32_t i = 0; i < c->body->nin; i++) { AirItem *r = &c->body->in[i]; if (r->kind == AIR_REC && r->id != 1u) { if (n == ni) return 0; k->rec[n++] = r; } }
  if (n != ni) return 0;
  memset(k->def, 0xff, (c->nv + 1u) * 4u);
  for (uint32_t b = 0; b < c->nb; b++) for (uint32_t j = 0; j < c->b[b].n; j++) { ACutIns *q = c->b[b].in[j]; k->in[q->was] = q; if (q->def != ACUT_NONE) k->def[q->def] = (int32_t)q->was; }
#define ACON_REFS for (uint32_t i = 0; i < ni; i++) for (uint32_t j = 0; j < k->in[i]->nt; j++) if (k->in[i]->t[j].k != ACT_LIT && k->in[i]->t[j].k != ACT_BB)
  ACON_REFS { const uint64_t v = k->in[i]->t[j].v; if (v >= c->nv) return 0; k->at[v + 2u]++; }
  uint64_t all = 0; for (uint32_t v = 0; v < c->nv + 2u; v++) all += k->at[v];
  if (all > 0x7fffffffu || !(k->use = airGet(a, (all + 1u) * 4u))) return 0;
  for (uint32_t v = 2; v < c->nv + 2u; v++) k->at[v] += k->at[v - 1u];
  ACON_REFS k->use[k->at[k->in[i]->t[j].v + 1u]++] = i;   // now at[v] is where the uses of v begin
#undef ACON_REFS
  return 1;
}
static void aConFinish(ACut *c) { for (uint32_t i = 0; i < c->types->nin; i++) if (c->types->in[i].kind == AIR_REC && c->types->in[i].id == 1u && c->types->in[i].n) c->types->in[i].op[0] = c->nty; }
// kinds: may the heap entry be constant memory? 1: *lib is changed, *pointers and *reads say how much. 0: untouched (*why).
static int airConst(uint8_t **lib, size_t *size, const uint8_t *kinds, uint32_t nkinds, uint32_t *pointers, uint32_t *reads, const char **why) {
  ACut c = {.a = airRead(*lib, *size)}; ACon k = {.c = &c}; int done = 0; *pointers = *reads = 0; *why = "the library can't be read"; if (!c.a) return 0;
  *why = "something in the function isn't understood"; if (!aCutLoad(&c) || !aConLoad(&k)) goto end;
  uint8_t *mark = airGet(c.a, k.n + 1u); uint32_t *list = airGet(c.a, (k.n + 1u) * 4u), *own = airGet(c.a, (k.n + 1u) * 4u), *nr = airGet(c.a, (k.n + 1u) * 4u); if (c.a->bad) goto end;
  for (uint32_t i = 0; i < k.n; i++) {   // own: the load of the pointer that a line belongs to
    const ACutIns *q = k.in[i]; uint32_t from, to, got = 0, r = 0;
    if (q->code != 20u || q->nt != 4u || q->t[3].v || !aConPtr(&k, (uint32_t)q->t[1].v, 1, &to) || !aConPlain(&k, to, 0) || !aConPtr(&k, aConType(&k, (uint32_t)q->t[0].v), 2, &from)) continue;
    const int e = aConEntry(&k, (uint32_t)q->t[0].v), made = k.def[q->t[0].v]; if (e < 0 || (uint32_t)e >= nkinds || !kinds[e] || made < 0 || (uint32_t)made >= i || k.in[made]->code != 3u) continue;
    const int ok = aConReads(&k, q->def, mark, list, &got, &r, 0);
    for (uint32_t j = 0; j < got; j++) { mark[list[j]] = 0; if (ok && r) own[list[j]] = i + 1u; }
    if (ok && r) { k.turn[i] = 1; nr[i] = r; }
  }
  for (uint32_t i = 0; i < k.n; i++) {   // the place's cast can only change if all that use it do
    if (!k.turn[i]) continue;
    const uint32_t v = (uint32_t)k.in[i]->t[0].v; int all = 1;
    for (uint32_t u = k.at[v]; u < k.at[v + 1u]; u++) all &= k.turn[k.use[u]] && k.in[k.use[u]]->t[0].v == v;
    if (!all) for (uint32_t u = k.at[v]; u < k.at[v + 1u]; u++) k.turn[k.use[u]] = 0;
  }
  *why = "the new types couldn't be made";
  for (uint32_t i = 0; i < k.n && !c.bad; i++) {
    const uint32_t l = k.turn[i] ? i + 1u : own[i]; if (!l || !k.turn[l - 1u] || (k.in[i]->code == 20u && !k.turn[i]) || k.in[i]->code == 43u) continue;
    const uint64_t p[2] = {aCutTy(&c, (uint32_t)k.in[i]->t[1].v)->op[0], 2}; const uint32_t t = aCutType(&c, 8, p, 2); AirItem *r = k.rec[i]; if (r->n < 3u || r->op[1] != k.in[i]->t[1].v) { c.bad = 1; break; }
    r->op[1] = t;
    if (k.turn[i]) { const uint64_t pp[2] = {t, 2}; const int32_t d = k.def[k.in[i]->t[0].v]; r = k.rec[d]; if (r->n < 3u || (r->op[1] != k.in[d]->t[1].v && r->op[1] != aCutType(&c, 8, pp, 2))) { c.bad = 1; break; } r->op[1] = aCutType(&c, 8, pp, 2); ++*pointers; *reads += nr[i]; }
  }
  if (c.bad) goto end;
  *why = "no pointer"; if (!*pointers) goto end;
  aConFinish(&c); *why = "it can't be written";
  size_t n = 0; uint8_t *o = airWrite(c.a, *lib, *size, &n); if (!o) goto end;
  free(*lib); *lib = o; *size = n; *why = ""; done = 1;
end:
  if (!done) *pointers = *reads = 0;
  airFree(c.a); return done;
}
