// cut.h: moves large plain parts of a compute shader's main function into functions of their own, marked noinline, in the text that metal-objdump prints of a converter library.
// Why: where Apple's compiler runs out of registers it keeps values in memory; a part that is called keeps its own values apart. No arithmetic changes: every instruction stays, in the same order.
// The converter flattens all functions, so this can only be done after it. The rule is that of helper light (runs/pack-free/wide/light/outline.py), and the text is byte for byte the same as that tool's.
// A part: blocks with one way in (E) and one block X they all go on to, no loop back, only plain maths, choices and buffer reads; no write, picture, group memory, barrier, atomic or question to other lanes.
// CUT_MIN instructions or more, at most CUT_ARGS values in. Whatever is not understood is left alone: the part stays where it is, or cutText returns NULL and the library stays uncut.
// Text in, text out, no Metal, no files: tests/unit/test_cut.c.
#pragma once
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { CUT_SMALL = 200000 };   // bytes of a library that can't hold CUT_WORTH instructions: the smallest with that many had 267,540
enum { CUT_MIN = 400, CUT_ARGS = 40, CUT_BLOCKS = 41, CUT_WORTH = 35000 };   // CUT_WORTH: the smallest main function worth it, in instructions: stands in for the spill figure of Apple's offline compiler, which a game can't ask.
// Of 300 shaders tried nothing up to 31,394 instructions gains, and all 174 that gain have 38,313 or more; of the larger ones 21 gain nothing and lose at most 64 bytes of spill (runs/pack-free/wide/cut/rule.py).
typedef struct { const char *p; uint32_t n; } CutS;
typedef struct { char *p; size_t n, room; int bad; } CutB;
typedef struct CutChunk { struct CutChunk *next; } CutChunk;
typedef struct { CutS *l; uint32_t n, room; uint32_t name; int32_t succ[64]; uint32_t nsucc, *pred, npred, predroom; uint8_t ok, taken, gone; } CutBlock;
typedef struct { CutS name; int32_t def, block; CutS rhs, type; uint32_t stamp; uint8_t typed; } CutName;   // def: the block that makes the value, block: the block of this name; -1 none
typedef struct {
  CutChunk *mem; char *cur; size_t left; int bad;
  CutName *nm; uint32_t nnm, nmroom, *hash, hashn;
  CutBlock *b; uint32_t nb, broom;
} Cut;
static void *cutGet(Cut *c, size_t n) {
  n = (n + 15u) & ~(size_t)15;
  if (n > c->left) {
    const size_t z = n > (1u << 20) ? n : (1u << 20);
    CutChunk *k = malloc(z + 16u);
    if (!k) { c->bad = 1; return NULL; }
    k->next = c->mem; c->mem = k; c->cur = (char *)k + 16; c->left = z;
  }
  void *p = c->cur; c->cur += n; c->left -= n;
  return p;
}
static void cutAdd(CutB *b, const char *p, size_t n) {
  if (b->bad) return;
  if (b->n + n + 1u > b->room) {
    size_t r = b->room ? b->room * 2u : 4096u;
    while (r < b->n + n + 1u) r *= 2u;
    char *q = realloc(b->p, r);
    if (!q) { b->bad = 1; return; }
    b->p = q; b->room = r;
  }
  memcpy(b->p + b->n, p, n); b->n += n; b->p[b->n] = 0;
}
static void cutS(CutB *b, CutS s) { cutAdd(b, s.p, s.n); }
__attribute__((format(printf, 2, 3))) static void cutF(CutB *b, const char *f, ...) {
  char t[256]; va_list a; va_start(a, f); const int n = vsnprintf(t, sizeof t, f, a); va_end(a);
  if (n < 0 || (size_t)n >= sizeof t) b->bad = 1; else cutAdd(b, t, (size_t)n);
}
static CutS cutKeep(Cut *c, CutB *b) {   // what b holds, for good; b is empty again
  char *p = b->bad ? NULL : cutGet(c, b->n + 1u);
  if (!p) { c->bad = 1; return (CutS){"", 0}; }
  if (b->n) memcpy(p, b->p, b->n);
  p[b->n] = 0;
  const CutS s = {p, (uint32_t)b->n}; b->n = 0;
  return s;
}
static int cutW(char x) { return isalnum((unsigned char)x) || x == '_'; }
static int cutN(char x) { return cutW(x) || x == '.' || x == '$' || x == '-'; }
static int cutIs(CutS s, const char *t) { const size_t n = strlen(t); return s.n >= n && !memcmp(s.p, t, n); }
static CutS cutFrom(CutS s, uint32_t i) { return i >= s.n ? (CutS){s.p + s.n, 0} : (CutS){s.p + i, s.n - i}; }
static int64_t cutFind(CutS s, uint32_t at, const char *t) {
  const uint32_t n = (uint32_t)strlen(t);
  for (uint32_t i = at; i + n <= s.n; i++) if (s.p[i] == t[0] && !memcmp(s.p + i, t, n)) return i;
  return -1;
}
static CutS cutBare(CutS s) { const int64_t i = cutFind(s, 0, ", !"); if (i >= 0) s.n = (uint32_t)i; return s; }   // without "!..." notes
static uint32_t cutName(Cut *c, CutS s) {   // number of a name (without %), made when new
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < s.n; i++) h = (h ^ (uint8_t)s.p[i]) * 1099511628211ull;
  if (c->nnm * 2u + 2u > c->hashn) {
    const uint32_t n = c->hashn ? c->hashn * 2u : 1u << 16;
    uint32_t *t = calloc(n, sizeof *t);
    if (!t) { c->bad = 1; return 0; }
    for (uint32_t i = 0; i < c->nnm; i++) {
      uint64_t g = 1469598103934665603ull;
      for (uint32_t k = 0; k < c->nm[i].name.n; k++) g = (g ^ (uint8_t)c->nm[i].name.p[k]) * 1099511628211ull;
      uint32_t j = (uint32_t)(g & (n - 1u)); while (t[j]) j = (j + 1u) & (n - 1u);
      t[j] = i + 1u;
    }
    free(c->hash); c->hash = t; c->hashn = n;
  }
  uint32_t j = (uint32_t)(h & (c->hashn - 1u));
  for (; c->hash[j]; j = (j + 1u) & (c->hashn - 1u)) { const CutName *q = &c->nm[c->hash[j] - 1u]; if (q->name.n == s.n && !memcmp(q->name.p, s.p, s.n)) return c->hash[j] - 1u; }
  if (c->nnm == c->nmroom) {
    const uint32_t n = c->nmroom ? c->nmroom * 2u : 1u << 15;
    CutName *t = realloc(c->nm, n * sizeof *t);
    if (!t) { c->bad = 1; return 0; }
    c->nm = t; c->nmroom = n;
  }
  char *p = cutGet(c, s.n + 1u);
  if (!p) return 0;
  memcpy(p, s.p, s.n); p[s.n] = 0;
  c->nm[c->nnm] = (CutName){.name = {p, s.n}, .def = -1, .block = -1};
  c->hash[j] = c->nnm + 1u;
  return c->nnm++;
}
// The next %name from *at on that is not a type; 0 at the end. s gets it without the %.
static int cutValue(CutS l, uint32_t *at, CutS *s, uint32_t *where) {
  for (uint32_t i = *at; i < l.n; i++) {
    if (l.p[i] != '%') continue;
    const CutS r = cutFrom(l, i + 1u);
    if (cutIs(r, "struct.") || cutIs(r, "class.") || cutIs(r, "union.") || cutIs(r, "dx.types.") || !r.n || !cutN(r.p[0])) continue;
    uint32_t k = 0; while (k < r.n && cutN(r.p[k])) k++;
    *s = (CutS){r.p, k}; *where = i; *at = i + 1u + k;
    return 1;
  }
  return 0;
}
static CutS cutRename(Cut *c, CutB *b, CutS l) {   // %12 -> %v12
  for (uint32_t i = 0; i < l.n; i++) {
    cutAdd(b, l.p + i, 1);
    if (l.p[i] != '%') continue;
    uint32_t k = i + 1u; while (k < l.n && isdigit((unsigned char)l.p[k])) k++;
    if (k > i + 1u && (k == l.n || !cutW(l.p[k]))) cutAdd(b, "v", 1);
  }
  return cutKeep(c, b);
}
static void cutLine(Cut *c, CutBlock *b, CutS s) {
  if (b->n == b->room) {
    const uint32_t n = b->room ? b->room * 2u : 16u;
    CutS *t = realloc(b->l, n * sizeof *t);
    if (!t) { c->bad = 1; return; }
    b->l = t; b->room = n;
  }
  b->l[b->n++] = s;
}
static CutBlock *cutBlock(Cut *c, CutS name) {
  if (c->nb == c->broom) {
    const uint32_t n = c->broom ? c->broom * 2u : 256u;
    CutBlock *t = realloc(c->b, n * sizeof *t);
    if (!t) { c->bad = 1; return NULL; }
    c->b = t; c->broom = n;
  }
  CutBlock *b = &c->b[c->nb]; memset(b, 0, sizeof *b);
  const uint32_t k = cutName(c, name);
  if (c->bad || c->nm[k].block >= 0) { c->bad = 1; return NULL; }
  b->name = k; c->nm[k].block = (int32_t)c->nb++;
  return b;
}
// A type at the start of s: { .. }, < .. > or a word, then an address space and stars. 0: none.
static uint32_t cutType(CutS s) {
  uint32_t i = 0;
  if (s.n && (s.p[0] == '{' || s.p[0] == '<')) {
    const char z = s.p[0] == '{' ? '}' : '>';
    while (i < s.n && s.p[i] != z) i++;
    if (i == s.n) return 0;
    i++;
  } else while (i < s.n && (cutW(s.p[i]) || s.p[i] == '.' || s.p[i] == '%')) i++;
  if (!i) return 0;
  if (cutIs(cutFrom(s, i), " addrspace(")) { uint32_t k = i + 11u; while (k < s.n && isdigit((unsigned char)s.p[k])) k++; if (k > i + 11u && k < s.n && s.p[k] == ')') i = k + 1u; }
  while (i < s.n && s.p[i] == '*') i++;
  return i;
}
static CutS cutWord(CutS *s) {   // takes the first word and the blank behind it
  uint32_t i = 0; while (i < s->n && s->p[i] != ' ') i++;
  const CutS w = {s->p, i}; *s = cutFrom(*s, i + (i < s->n));
  return w;
}
static int cutOne(CutS w, const char *list) {   // " a b c "
  char t[40]; if (!w.n || w.n > sizeof t - 3u) return 0;
  t[0] = ' '; memcpy(t + 1, w.p, w.n); t[w.n + 1u] = ' '; t[w.n + 2u] = 0;
  return strstr(list, t) != NULL;
}
static const char kCutFlags[] = " nuw nsw exact reassoc nsz arcp contract afn fast nnan ninf fastcc ";
static void cutSkipFlags(CutS *s) { for (;;) { CutS r = *s; if (!cutOne(cutWord(&r), kCutFlags)) return; *s = r; } }
static CutS cutText0(const char *t) { return (CutS){t, (uint32_t)strlen(t)}; }
static CutS cutTypeOf(Cut *c, CutB *tmp, CutS e) {   // the type of the value that instruction e makes; empty: not known, then the part is left out
  const CutS none = {"", 0}; CutS r = e, w = cutWord(&r); uint32_t n;
  if (cutOne(w, " tail musttail notail ")) w = cutWord(&r);
  if (cutOne(w, " call ")) { cutSkipFlags(&r); n = cutType(r); return n && cutIs(cutFrom(r, n), " @") ? (CutS){r.p, n} : none; }
  if (cutOne(w, " phi ")) { cutSkipFlags(&r); n = cutType(r); return n && cutIs(cutFrom(r, n), " [") ? (CutS){r.p, n} : none; }
  if (cutOne(w, " icmp fcmp ")) {
    cutSkipFlags(&r); cutWord(&r);
    if (!r.n || r.p[0] != '<') return cutText0("i1");
    uint32_t k = 1; while (k < r.n && isdigit((unsigned char)r.p[k])) k++;
    tmp->n = 0; cutAdd(tmp, r.p, k); cutAdd(tmp, " x i1>", 6);
    return cutKeep(c, tmp);
  }
  if (cutOne(w, " bitcast inttoptr ptrtoint trunc zext sext fptrunc fpext uitofp sitofp fptoui fptosi ")) {
    const CutS b = cutBare(r); int64_t i = cutFind(b, 0, " to "), k;
    while (i >= 0 && (k = cutFind(b, (uint32_t)i + 1u, " to ")) >= 0) i = k;
    if (i < 0) return none;
    const CutS t = cutFrom(b, (uint32_t)i + 4u); n = cutType(t);
    return n && n == t.n ? t : none;
  }
  if (cutOne(w, " select ")) {
    cutSkipFlags(&r);
    if (!cutIs(r, "i1 ")) return none;
    const int64_t i = cutFind(r, 0, ", "); if (i < 0) return none;
    r = cutFrom(r, (uint32_t)i + 2u); n = cutType(r);
    return n && n < r.n && r.p[n] == ' ' ? (CutS){r.p, n} : none;
  }
  if (cutOne(w, " load ")) { const int64_t i = cutFind(r, 0, ","); n = cutType(r); return i > 0 && n == (uint32_t)i ? (CutS){r.p, n} : none; }
  if (cutOne(w, " getelementptr ")) {   // one index only: the pointer keeps its element type
    if (cutIs(r, "inbounds ")) r = cutFrom(r, 9);
    const int64_t i = cutFind(r, 0, ", "); if (i < 0) return none;
    const CutS t = {r.p, (uint32_t)i}; int deep = 0;
    for (uint32_t k = 0; k < t.n; k++) deep += (t.p[k] == '{' || t.p[k] == '[' || t.p[k] == '<') - (t.p[k] == '}' || t.p[k] == ']' || t.p[k] == '>');
    const CutS q = cutFrom(r, (uint32_t)i + 2u); const int64_t z = cutFind(q, 0, "* %");
    if (deep || z < 0) return none;
    uint32_t commas = 0; for (uint32_t k = (uint32_t)z + 1u; k < q.n; k++) commas += q.p[k] == ',';
    if (commas != 1u) return none;
    uint32_t a = (uint32_t)z;   // " addrspace(n)" in front of the star
    if (a && q.p[a - 1u] == ')') { while (a && q.p[a] != ' ') a--; if (!cutIs(cutFrom(q, a), " addrspace(")) a = (uint32_t)z; }
    tmp->n = 0; cutS(tmp, t); cutAdd(tmp, q.p + a, (uint32_t)z + 1u - a);
    return cutKeep(c, tmp);
  }
  if (cutOne(w, " extractelement ")) {
    uint32_t k = 0; while (k < r.n && r.p[k] != 'x') k++;
    if (!cutIs(r, "<") || k + 2u >= r.n) return none;
    r = cutFrom(r, k + 2u); n = 0; while (n < r.n && cutW(r.p[n])) n++;
    return n && n < r.n && r.p[n] == '>' ? (CutS){r.p, n} : none;
  }
  if (cutOne(w, " insertelement ")) { n = cutType(r); return n && r.p[0] == '<' ? (CutS){r.p, n} : none; }
  if (cutOne(w, " add sub mul shl lshr ashr and or xor fadd fsub fmul fdiv fneg udiv urem sdiv srem freeze ")) { cutSkipFlags(&r); n = cutType(r); return n && n < r.n && r.p[n] == ' ' ? (CutS){r.p, n} : none; }
  return none;
}
static CutS cutTypeName(Cut *c, CutB *tmp, uint32_t v) {
  if (!c->nm[v].typed) { const CutS t = c->nm[v].rhs.n ? cutTypeOf(c, tmp, c->nm[v].rhs) : (CutS){"", 0}; c->nm[v].type = t; c->nm[v].typed = 1; }
  return c->nm[v].type;
}
static CutS cutRhs(CutS l) {   // what stands behind "  %x = "; else the line without its blanks
  uint32_t i = 0; while (i < l.n && l.p[i] == ' ') i++;
  l = cutFrom(l, i);
  if (l.n && l.p[0] == '%') { const int64_t k = cutFind(l, 0, " = "); if (k >= 0) return cutFrom(l, (uint32_t)k + 3u); }
  return l;
}
static int cutPure(CutS l) {
  CutS r = cutRhs(l), w = cutWord(&r);
  if (cutOne(w, " br ")) return 1;
  if (cutOne(w, " tail ")) w = cutWord(&r);
  if (cutOne(w, " call ")) {
    const int64_t i = cutFind(r, 0, "@"); if (i < 0) return 0;
    CutS f = cutFrom(r, (uint32_t)i + 1u);
    if (cutIs(f, "llvm.")) return !cutIs(f, "llvm.mem") && !cutIs(f, "llvm.lifetime");   // those two write
    if (!cutIs(f, "air.")) return 0;
    f = cutFrom(f, 4); uint32_t k = 0; while (k < f.n && cutW(f.p[k])) k++;
    f.n = k;
    return cutIs(f, "fast_") ? f.n > 5u : cutOne(f, " fma fmin fmax min max sqrt rsqrt extract_bits insert_bits ctz clz popcount reverse_bits convert saturate clamp abs mul_hi rotate ");
  }
  if (cutOne(w, " load ") && (cutIs(r, "volatile ") || cutIs(r, "atomic "))) return 0;
  return cutOne(w, " bitcast trunc zext sext fptrunc fpext uitofp sitofp fptoui fptosi select extractelement insertelement shufflevector add sub mul shl lshr ashr and or xor fadd fsub fmul fdiv fneg icmp fcmp freeze phi getelementptr load ");
}
static int cutPhi(CutS l) { const CutS r = cutRhs(l); return cutIs(l, "  %") && cutIs(r, "phi"); }
static uint32_t cutLeft(Cut *c, CutS l) { uint32_t at = 0, w; CutS s = {0}; return cutIs(l, "  %") && cutValue(l, &at, &s, &w) ? cutName(c, s) : UINT32_MAX; }
// The next "[ value, %block ]" of a phi from *at on; first and last: its brackets.
static int cutArm(Cut *c, CutS l, uint32_t *at, CutS *v, uint32_t *block, uint32_t *first, uint32_t *last) {
  const int64_t i = cutFind(l, *at, "[ "); if (i < 0) return 0;
  const int64_t z = cutFind(l, (uint32_t)i, " ]"); if (z < 0) { c->bad = 1; return 0; }
  int64_t k = -1; for (int64_t j = i; (j = cutFind(l, (uint32_t)j + 1u, ", %")) >= 0 && j < z;) k = j;
  if (k < 0) { c->bad = 1; return 0; }
  *v = (CutS){l.p + i + 2, (uint32_t)(k - i - 2)}; *block = cutName(c, (CutS){l.p + k + 3, (uint32_t)(z - k - 3)});
  *first = (uint32_t)i; *last = (uint32_t)z + 2u; *at = *last;
  return 1;
}
typedef struct { uint32_t size, e, x, n, r[CUT_BLOCKS]; } CutPart;
static int cutRegion(const Cut *c, uint32_t e, CutPart *best) {   // blocks from e to one exit, all plain, entered only through e
  uint32_t r[CUT_BLOCKS + 1u], n = 1, size = c->b[e].n; int found = 0; r[0] = e;
#define CUT_IN(b) ({ int y_ = 0; for (uint32_t q_ = 0; q_ < n; q_++) y_ |= r[q_] == (uint32_t)(b); y_; })
  for (;;) {
    int64_t next = -1, only = -1; int many = 0;
    for (uint32_t i = 0; i < n; i++) for (uint32_t k = 0; k < c->b[r[i]].nsucc; k++) {
      const uint32_t s = (uint32_t)c->b[r[i]].succ[k];
      if (CUT_IN(s)) continue;
      if (only >= 0 && only != (int64_t)s) many = 1;
      only = s;
      if (!c->b[s].ok || (next >= 0 && (uint32_t)next <= s)) continue;
      int all = 1; for (uint32_t p = 0; p < c->b[s].npred; p++) all &= CUT_IN(c->b[s].pred[p]);
      if (all) next = s;
    }
    if (only >= 0 && !many) { found = 1; best->size = size; best->e = e; best->x = (uint32_t)only; best->n = n; memcpy(best->r, r, n * sizeof *r); }
    if (next < 0 || n >= CUT_BLOCKS) return found;
    r[n++] = (uint32_t)next; size += c->b[next].n;
  }
#undef CUT_IN
}
static int cutBySize(const void *a, const void *b) { const CutPart *x = a, *y = b; return x->size != y->size ? (x->size < y->size ? 1 : -1) : x->e < y->e ? -1 : x->e > y->e; }
typedef struct { uint64_t k; uint32_t v; } CutOut;
static int cutByNumber(const void *a, const void *b) { const CutOut *x = a, *y = b; return x->k != y->k ? (x->k < y->k ? -1 : 1) : x->v < y->v ? -1 : x->v > y->v; }
typedef struct { uint32_t v[CUT_ARGS + 1u], n; } CutList;
static void cutPut(CutList *l, uint32_t v) { for (uint32_t i = 0; i < l->n; i++) if (l->v[i] == v) return; if (l->n <= CUT_ARGS) l->v[l->n++] = v; }
enum { CUT_OUTS = 256 };
static CutS cutNm(const Cut *c, uint32_t v) { return c->nm[v].name; }
static int cutPartOut(Cut *c, const CutPart *q, CutB *fns, uint32_t mark) {   // moves one part; 0: left where it is
  uint8_t *in = calloc(c->nb, 1); CutB t = {0}, f = {0}; int done = 0;
  CutBlock *const E = &c->b[q->e], *const X = &c->b[q->x]; const CutS en = cutNm(c, E->name), xn = cutNm(c, X->name);
  CutList arg = {.n = 0}; CutOut out[CUT_OUTS]; uint32_t nout = 0, nph = 0, xin[CUT_BLOCKS], nxin = 0, nxph = 0;
  struct { CutS type, v[CUT_BLOCKS]; } *px = NULL; CutS *type = NULL, *val = NULL;
  if (!in) { c->bad = 1; return 0; }
  for (uint32_t i = 0; i < q->n; i++) in[q->r[i]] = 1;
  while (nph < E->n && cutPhi(E->l[nph])) nph++;
  while (nxph < X->n && cutPhi(X->l[nxph])) nxph++;
  for (uint32_t i = nph; i < E->n; i++) if (cutPhi(E->l[i])) goto end;
  for (uint32_t i = 0; i < X->npred; i++) if (in[X->pred[i]]) xin[nxin++] = X->pred[i];
  for (uint32_t i = 0; i < nxin; i++) {   // a block that goes to X twice would need its arm twice
    const CutS l = c->b[xin[i]].l[c->b[xin[i]].n - 1u]; uint32_t at = 0, w, n = 0; CutS s;
    while (cutValue(l, &at, &s, &w)) n += s.n == xn.n && !memcmp(s.p, xn.p, s.n);
    if (n != 1u) goto end;
  }
#define CUT_PH(v) ({ int y_ = 0; for (uint32_t q_ = 0; q_ < nph; q_++) y_ |= cutLeft(c, E->l[q_]) == (v); y_; })
  for (uint32_t i = 0; i < q->n; i++) for (uint32_t k = i ? 0u : nph; k < c->b[q->r[i]].n; k++) {   // what comes in
    const CutS l = cutBare(cutRhs(c->b[q->r[i]].l[k])); uint32_t at = 0, w; CutS s;
    while (cutValue(l, &at, &s, &w)) {
      if (w >= 6u && !memcmp(l.p + w - 6u, "label ", 6)) continue;
      if (w >= 2u && !memcmp(l.p + w - 2u, ", ", 2) && cutIs(cutFrom(l, at), " ]")) continue;   // the block of a phi's arm
      const uint32_t v = cutName(c, s); const int32_t d = c->nm[v].def;
      if (!(d >= 0 && in[d] && !(d == (int32_t)q->e && CUT_PH(v)))) cutPut(&arg, v);
    }
  }
#define CUT_MINE(v) (c->nm[v].def >= 0 && in[c->nm[v].def] && !(c->nm[v].def == (int32_t)q->e && CUT_PH(v)))
  for (uint32_t b = 0; b < c->nb; b++) {   // values used outside
    if (c->b[b].gone || (in[b] && b != q->e)) continue;
    for (uint32_t k = 0; k < (b == q->e ? nph : c->b[b].n); k++) {
      const CutS l = c->b[b].l[k], r = cutIs(l, "  %") ? cutRhs(l) : l; const int join = b == q->x && k < nxph;
      uint32_t at = 0, w, aat = 0, bl = 0, a = 0, z = 0; CutS s, v; int arm = join && cutArm(c, r, &aat, &v, &bl, &a, &z);
      while (cutValue(r, &at, &s, &w)) {
        while (arm && w >= z) arm = cutArm(c, r, &aat, &v, &bl, &a, &z);
        if (arm && w >= a && c->nm[bl].block >= 0 && in[c->nm[bl].block]) continue;
        const uint32_t m = cutName(c, s);
        if (c->nm[m].stamp == mark || !CUT_MINE(m)) continue;
        c->nm[m].stamp = mark;
        if (nout == CUT_OUTS) goto end;
        uint64_t n = 0; for (uint32_t j = 0; j < s.n; j++) if (isdigit((unsigned char)s.p[j])) n = n * 10u + (uint64_t)(s.p[j] - '0');
        out[nout++] = (CutOut){n, m};
      }
    }
  }
  if (c->bad) goto end;
  qsort(out, nout, sizeof *out, cutByNumber);
  if (!(px = calloc(nxph + 1u, sizeof *px)) || !(type = calloc(nout + nxph + 1u, sizeof *type)) || !(val = calloc(nout + nxph + 1u, sizeof *val))) { c->bad = 1; goto end; }
  for (uint32_t i = 0; i < nxph; i++) {   // the joins at X that this part feeds
    px[i].type = cutTypeName(c, &t, cutLeft(c, X->l[i]));
    uint32_t at = 0, bl, a, z; CutS v;
    while (cutArm(c, X->l[i], &at, &v, &bl, &a, &z)) for (uint32_t k = 0; k < nxin; k++) if (c->b[xin[k]].name == bl) px[i].v[k] = v;
    for (uint32_t k = 0; k < nxin; k++) {
      if (!px[i].v[k].n) { c->bad = 1; goto end; }
      if (px[i].v[k].p[0] == '%') { const uint32_t v1 = cutName(c, cutFrom(px[i].v[k], 1)); if (!CUT_MINE(v1)) cutPut(&arg, v1); }
    }
  }
  if (arg.n > CUT_ARGS || nout + nxph == 0u) goto end;
  for (uint32_t i = 0; i < arg.n; i++) if (!cutTypeName(c, &t, arg.v[i]).n) goto end;
  for (uint32_t i = 0; i < nout; i++) { if (nxin > 1u && c->nm[out[i].v].def != (int32_t)q->e) goto end; if (!(type[i] = cutTypeName(c, &t, out[i].v)).n) goto end; }
  for (uint32_t i = 0; i < nxph; i++) if (!(type[nout + i] = px[i].type).n) goto end;
  const uint32_t nr = nout + nxph; if (c->bad) goto end;
  t.n = 0; cutF(&t, "{ "); for (uint32_t i = 0; i < nr; i++) { if (i) cutF(&t, ", "); cutS(&t, type[i]); } cutF(&t, " }");
  const CutS T = cutKeep(c, &t);
  for (uint32_t i = 0; i < arg.n; i++) { if (i) cutF(&t, ", "); cutS(&t, c->nm[arg.v[i]].type); cutF(&t, " %%"); cutS(&t, cutNm(c, arg.v[i])); }
  const CutS A = cutKeep(c, &t);
  // the function
  cutF(&f, "define internal fastcc "); cutS(&f, T); cutF(&f, " @part_"); cutS(&f, en); cutF(&f, "("); cutS(&f, A); cutF(&f, ") noinline {\n");
  for (uint32_t i = 0; i < q->n; i++) {
    const CutBlock *b = &c->b[q->r[i]]; cutS(&f, cutNm(c, b->name)); cutF(&f, ":\n");
    for (uint32_t k = i ? 0u : nph; k < b->n; k++) {
      const CutS l = cutBare(b->l[k]); uint32_t at = 0, w, from = 0; CutS s;
      while (cutValue(l, &at, &s, &w)) if (w >= 6u && !memcmp(l.p + w - 6u, "label ", 6) && s.n == xn.n && !memcmp(s.p, xn.p, s.n)) { cutAdd(&f, l.p + from, w - from); cutF(&f, "%%leave"); from = at; }
      cutAdd(&f, l.p + from, l.n - from); cutF(&f, "\n");
    }
  }
  cutF(&f, "leave:\n");
  for (uint32_t i = 0; i < nout; i++) { cutF(&t, "%%"); cutS(&t, cutNm(c, out[i].v)); val[i] = cutKeep(c, &t); }
  for (uint32_t i = 0; i < nxph; i++) {
    if (nxin == 1u) { val[nout + i] = px[i].v[0]; continue; }
    cutF(&f, "  %%out%u = phi ", i); cutS(&f, px[i].type); cutF(&f, " ");
    for (uint32_t k = 0; k < nxin; k++) { cutF(&f, k ? ", [ " : "[ "); cutS(&f, px[i].v[k]); cutF(&f, ", %%"); cutS(&f, cutNm(c, c->b[xin[k]].name)); cutF(&f, " ]"); }
    cutF(&f, "\n"); cutF(&t, "%%out%u", i); val[nout + i] = cutKeep(c, &t);
  }
  for (uint32_t i = 0; i < nr; i++) {
    cutF(&f, "  %%r%u = insertvalue ", i); cutS(&f, T); if (i) cutF(&f, " %%r%u, ", i - 1u); else cutF(&f, " undef, ");
    cutS(&f, type[i]); cutF(&f, " "); cutS(&f, val[i]); cutF(&f, ", %u\n", i);
  }
  cutF(&f, "  ret "); cutS(&f, T); cutF(&f, " %%r%u\n}\n", nr - 1u);
  // the call in its place
  CutS *line = cutGet(c, (nout + nxph + 2u) * sizeof *line); uint32_t nl = 0;
  if (!line || f.bad || t.bad) { c->bad = 1; goto end; }
  cutF(&t, "  %%part_"); cutS(&t, en); cutF(&t, ".r = call fastcc "); cutS(&t, T); cutF(&t, " @part_"); cutS(&t, en); cutF(&t, "("); cutS(&t, A); cutF(&t, ")"); line[nl++] = cutKeep(c, &t);
  for (uint32_t i = 0; i < nr; i++) {
    if (i < nout) { cutF(&t, "  "); cutS(&t, val[i]); } else { cutF(&t, "  %%part_"); cutS(&t, en); cutF(&t, ".x%u", i - nout); }
    cutF(&t, " = extractvalue "); cutS(&t, T); cutF(&t, " %%part_"); cutS(&t, en); cutF(&t, ".r, %u", i); line[nl++] = cutKeep(c, &t);
  }
  cutF(&t, "  br label %%"); cutS(&t, xn); line[nl++] = cutKeep(c, &t);
  for (uint32_t i = 0; i < nxph; i++) {   // one arm at X instead of those of the part
    const CutS l = X->l[i]; uint32_t at = 0, bl, a, z, end = 0; CutS v; int first = 1, put = 0;
    while (cutArm(c, l, &at, &v, &bl, &a, &z)) {
      if (first) { cutAdd(&t, l.p, a); first = 0; }
      end = z; const int own = c->nm[bl].block >= 0 && in[c->nm[bl].block];
      if (own && put == 2) continue;
      if (put) cutF(&t, ", ");
      if (own) { cutF(&t, "[ %%part_"); cutS(&t, en); cutF(&t, ".x%u, %%", i); cutS(&t, en); cutF(&t, " ]"); put = 2; }
      else { cutAdd(&t, l.p + a, z - a); if (!put) put = 1; }
    }
    cutS(&t, cutFrom(l, end)); X->l[i] = cutKeep(c, &t);
  }
  E->n = nph; for (uint32_t i = 0; i < nl; i++) cutLine(c, E, line[i]);
  for (uint32_t i = 1; i < q->n; i++) c->b[q->r[i]].gone = 1;
  for (uint32_t i = 0; i < q->n; i++) c->b[q->r[i]].taken = 1;
  if (fns->n) cutF(fns, "\n");
  cutAdd(fns, f.p, f.n); done = !c->bad;
end:
  free(in); free(t.p); free(f.p); free(px); free(type); free(val);
  return done;
#undef CUT_PH
#undef CUT_MINE
}
// The cut text of a library's text (from "source_filename" on), or NULL: too small (fewer than `worth` instructions), no part, or something not understood. *parts and *instructions, also when NULL.
static char *cutText(const char *text, uint32_t worth, size_t *size, uint32_t *parts, uint32_t *instructions) {
  Cut c = {0}; CutB t = {0}, fns = {0}, o = {0}; CutPart *cand = NULL; uint32_t ncand = 0; char *result = NULL;
  *parts = *instructions = 0;
  const char *head = NULL, *body, *tail = NULL;
  for (const char *p = text; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : p) {
    const char *z = strchr(p, '\n'); if (!z) break;
    if (!strncmp(p, "define ", 7) && !memmem(p, (size_t)(z - p), "internal", 8)) { head = p; break; }
  }
  if (!head) return NULL;
  body = strchr(head, '\n') + 1;
  for (const char *p = body; p; p = strchr(p, '\n'), p = p ? p + 1 : p) if (p[0] == '}' && (p[1] == '\n' || !p[1])) { tail = p; break; }
  if (!tail) return NULL;
  CutS h = {head, (uint32_t)(body - 1 - head)};
  uint32_t np = 0, close = h.n; while (close && h.p[close - 1u] != ')') close--;
  if (memchr(h.p + close, '#', h.n - close)) return NULL;   // attributes: the new functions would not have them
  for (const char *p = head; p < tail; p++) {   // names like %v12 would mix with ours
    if ((*p == '%' || (*p == '\n' && p + 1 < tail)) && p[1] == 'v' && isdigit((unsigned char)p[2])) {
      const char *q = p + 2; while (isdigit((unsigned char)*q)) q++;
      if (*p == '%' ? !cutW(*q) : *q == ':') return NULL;
    }
  }
  for (uint32_t i = 0; i < h.n; i++) if (h.p[i] == '%') { uint32_t k = i + 1u; while (k < h.n && isdigit((unsigned char)h.p[k])) k++; np += k > i + 1u && k < h.n && (h.p[k] == ',' || h.p[k] == ')'); }
  h = cutRename(&c, &t, h);
  CutBlock *b = NULL; int open = 0;   // open: a switch that goes on on the next line
  for (const char *p = body; p < tail && !c.bad;) {
    const char *z = strchr(p, '\n'); CutS l = {p, (uint32_t)(z - p)}; p = z + 1;
    int64_t i = cutFind(l, 0, "; preds"); if (i >= 0) { while (i && isspace((unsigned char)l.p[i - 1])) i--; l.n = (uint32_t)i; }
    uint32_t k = 0; while (k < l.n && cutN(l.p[k])) k++;
    if (k && k < l.n && l.p[k] == ':') {
      int digits = 1; for (uint32_t j = 0; j < k; j++) digits &= isdigit((unsigned char)l.p[j]) != 0;
      t.n = 0; if (digits) cutF(&t, "v"); cutAdd(&t, l.p, k); b = cutBlock(&c, cutKeep(&c, &t)); open = 0; continue;
    }
    k = 0; while (k < l.n && isspace((unsigned char)l.p[k])) k++;
    if (k == l.n) continue;
    if (!b) { cutF(&t, "v%u", np); b = cutBlock(&c, cutKeep(&c, &t)); if (!b) break; }
    l = cutRename(&c, &t, l);
    if (open) {
      CutS *q = &b->l[b->n - 1u]; uint32_t e = l.n; k = 0;
      while (k < l.n && isspace((unsigned char)l.p[k])) k++;
      while (e > k && isspace((unsigned char)l.p[e - 1u])) e--;
      cutS(&t, *q); cutF(&t, " "); cutAdd(&t, l.p + k, e - k); *q = cutKeep(&c, &t); open = !memchr(l.p, ']', l.n);
    } else { cutLine(&c, b, l); open = cutIs(l, "  switch") && !memchr(l.p, ']', l.n); }
  }
  if (c.bad || !c.nb) goto end;
  for (uint32_t i = 0; i < c.nb; i++) {
    b = &c.b[i]; *instructions += b->n; b->ok = b->n != 0;
    if (!b->n) goto end;
    for (uint32_t k = 0; k < b->n; k++) {
      b->ok &= cutPure(b->l[k]);
      const uint32_t v = cutLeft(&c, b->l[k]); if (v != UINT32_MAX) { c.nm[v].def = (int32_t)i; c.nm[v].rhs = cutRhs(b->l[k]); }
    }
  }
  if (*instructions < worth) goto end;
  for (uint32_t i = 0; i < c.nb; i++) {   // the ways from block to block
    b = &c.b[i]; const CutS l = b->l[b->n - 1u]; uint32_t at = 0, w; CutS s;
    while (cutValue(l, &at, &s, &w)) {
      if (w < 6u || memcmp(l.p + w - 6u, "label ", 6)) continue;
      const int32_t to = c.nm[cutName(&c, s)].block; int have = 0;
      if (to < 0) goto end;
      for (uint32_t k = 0; k < b->nsucc; k++) have |= b->succ[k] == to;
      if (have) continue;
      if (b->nsucc == sizeof b->succ / sizeof *b->succ) goto end;
      b->succ[b->nsucc++] = to;
      CutBlock *g = &c.b[to];
      if (g->npred == g->predroom) { const uint32_t n = g->predroom ? g->predroom * 2u : 4u; uint32_t *q = realloc(g->pred, n * sizeof *q); if (!q) goto end; g->pred = q; g->predroom = n; }
      g->pred[g->npred++] = i;
    }
  }
  {   // the types of main's own values
    uint32_t i = 0; while (i < h.n && h.p[i] != '(') i++;
    uint32_t z = h.n; while (z && h.p[z - 1u] != ')') z--;
    int deep = 0, quote = 0;
    for (uint32_t from = ++i; i < z; i++) {
      const char x = h.p[i];
      if (x == '"') quote ^= 1;
      if (quote) continue;
      if ((x == ',' && !deep) || i + 1u == z) {
        CutS a = {h.p + from, i - from}; while (a.n && a.p[0] == ' ') a = cutFrom(a, 1);
        uint32_t k = a.n; while (k && cutN(a.p[k - 1u])) k--;
        const uint32_t n = cutType(a);
        if (n && n < a.n && a.p[n] == ' ' && k && a.p[k - 1u] == '%') { const uint32_t v = cutName(&c, cutFrom(a, k)); c.nm[v].type = (CutS){a.p, n}; c.nm[v].typed = 1; }
        from = i + 1u;
      }
      deep += (x == '<' || x == '{' || x == '(' || x == '[') - (x == '>' || x == '}' || x == ')' || x == ']');
    }
  }
  if (!(cand = malloc(c.nb * sizeof *cand))) goto end;
  for (uint32_t i = 0; i < c.nb; i++) if (c.b[i].ok && cutRegion(&c, i, &cand[ncand]) && cand[ncand].size >= CUT_MIN) ncand++;
  qsort(cand, ncand, sizeof *cand, cutBySize);
  for (uint32_t i = 0; i < ncand && !c.bad; i++) {
    int no = 0;
    for (uint32_t k = 0; k < cand[i].n; k++) { const CutBlock *q = &c.b[cand[i].r[k]]; no |= q->taken; for (uint32_t j = 0; j < q->nsucc; j++) no |= q->succ[j] == (int32_t)cand[i].e; }
    if (!no) *parts += (uint32_t)cutPartOut(&c, &cand[i], &fns, i + 1u);
  }
  if (c.bad || !*parts) goto end;
  cutAdd(&o, text, (size_t)(head - text)); cutS(&o, h); cutF(&o, "\n");
  for (uint32_t i = 0; i < c.nb; i++) if (!c.b[i].gone) { cutS(&o, cutNm(&c, c.b[i].name)); cutF(&o, ":\n"); for (uint32_t k = 0; k < c.b[i].n; k++) { cutS(&o, c.b[i].l[k]); cutF(&o, "\n"); } }
  cutF(&o, "}\n\n"); cutAdd(&o, fns.p, fns.n);
  if (tail[1]) { cutF(&o, "\n"); cutAdd(&o, tail + 2, strlen(tail + 2)); }
  if (!o.bad && !fns.bad && !t.bad) { result = o.p; *size = o.n; o.p = NULL; }
end:
  if (!result) *parts = 0;
  for (uint32_t i = 0; i < c.nb; i++) { free(c.b[i].l); free(c.b[i].pred); }
  for (CutChunk *k = c.mem, *n; k; k = n) { n = k->next; free(k); }
  free(c.b); free(c.nm); free(c.hash); free(cand); free(t.p); free(fns.p); free(o.p);
  return result;
}
