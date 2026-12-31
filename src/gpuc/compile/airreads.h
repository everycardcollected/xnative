// A pixel shader that marks a picture writes device memory. Apple's compiler then reads the tables again at every pixel.
// Cast at each plain read so it can read them once per draw. In 60 alternating runs, 110 ground draws went from 2.921 ms to 2.204.
// The caller checked the game's instructions. Check the whole library too, including the functions left out of line.
#pragma once
#include "airconst.h"

enum { AR_USELIST = 18, AR_SPACECAST = 12 };
typedef struct {
  ACutIns **ins;   // by record in the body, NULL for everything but instructions
  uint32_t *index; // old instruction number to new
} AReads;

static int arModule(ACut *c) {
  if (!aCutModule(c)) return 0;
  int version = 0, count = 0;
  for (uint32_t i = 0; i < c->mod->nin; i++) {
    const AirItem *r = &c->mod->in[i];
    if (r->kind == AIR_REC && r->id == 1u) {
      if (r->n != 1u || r->op[0] != 2u) return 0;
      version++;
    }
  }
  for (uint32_t i = 0; i < c->types->nin; i++) {
    const AirItem *r = &c->types->in[i];
    if (r->kind != AIR_REC) continue;
    if (r->id == 1u) {
      if (r->n != 1u || r->op[0] != c->nty) return 0;
      count++;
    } else if (r->id == 8u && r->op[0] >= c->nty) return 0;
  }
  return version == 1 && count == 1;
}
// A step into an array or a structure keeps the pointer's address space. The first index steps by whole objects.
static uint32_t arGep(ACut *c, const ACutIns *q, const AirItem *r) {
  uint32_t v = (uint32_t)q->t[2].v, t = (uint32_t)q->t[1].v;
  const AirItem *p = aCutTy(c, v < c->nv ? c->v[v].type : (uint32_t)r->op[3]);
  if (p->id != 8u || p->op[0] != t) return ACUT_NONE;
  for (uint32_t i = 4; i < q->nt; i++) {
    const AirItem *s = aCutTy(c, t);
    if (s->id == 11u || s->id == 12u) t = (uint32_t)s->op[1];
    else {
      uint64_t k;
      if ((s->id != 18u && s->id != 20u) || !aConNumber(&(ACon){.c = c}, (uint32_t)q->t[i].v, &k) || k + 1u >= s->n) return ACUT_NONE;
      t = (uint32_t)s->op[k + 1u];
    }
  }
  return aCutPtr(c, t, p->op[1]);
}
static int arBody(ACut *c, AReads *b, AirItem *body, const AirItem *fn) {
  const AirItem *ft = aCutTy(c, (uint32_t)fn->op[2]);
  if (ft->id != 21u || ft->op[0]) return 0;
  c->body = body; c->nv = c->base; c->nb = c->nins = 0;
  for (uint32_t i = 2; i < ft->n; i++) { aCutVal(c, (uint32_t)ft->op[i]); if (c->bad) return 0; }
  c->nargs = ft->n - 2u;
  b->ins = airGet(c->a, (body->nin + 1u) * sizeof *b->ins);
  b->index = airGet(c->a, (body->nin + 1u) * sizeof *b->index);
  if (c->a->bad) return 0;
  uint32_t ends = 0;
  for (uint32_t i = 0; i < body->nin; i++) {
    AirItem *r = &body->in[i];
    if (r->kind == AIR_BLOCK) {
      if (r->id == AIR_B_CONST && (c->nins || !aCutConsts(c, r))) return 0;
      continue;
    }
    if (r->kind == AIR_ABBREV || r->id == 33u || r->id == 35u) continue;   // source lines
    if (r->id == 1u) {
      if (c->nb || r->n != 1u || !r->op[0] || r->op[0] > body->nin) return 0;
      c->nb = (uint32_t)r->op[0]; continue;
    }
    if (ends >= c->nb) return 0;
    if (!c->nins) c->nlocal = c->nv;
    uint32_t type; int ok, makes;
    ACutIns *q = aCutRead(c, r, c->nv, &type, &ok, &makes);
    if (!q || c->bad) return 0;
    b->ins[i] = q; q->was = c->nins++;
    if (q->code == 43u) type = arGep(c, q, r);
    if (q->code == 3u && (q->nt != 3u || q->t[1].v >= c->nty)) return 0;
    if (q->code == 11u && q->nt != 1u && q->nt != 3u) return 0;
    if (q->code == 16u && (q->nt < 3u || q->t[0].v >= c->nty)) return 0;
    if ((q->code == 7u || q->code == 29u) && q->t[0].v >= c->nv) type = (uint32_t)r->op[1];
    if (makes) { q->def = aCutVal(c, type); if (c->bad) return 0; }
    ends += aCutEnds(q->code);
  }
  return c->nb && ends == c->nb;
}
// Calls have an explicit function type, preceded by flags and sometimes floating point flags too.
static int arCall(const ACut *c, const ACutIns *q, int text, int *mark) {
  const uint32_t at = 3u + (q->t[1].v >> 17 & 1u);
  const uint64_t v = q->t[at].v;
  if (v >= c->nglob) return 0;
  const AirItem *r = c->glob[v];
  if (r->id != 8u || r->op[2] != q->t[at - 1u].v) return 0;
  if (!r->op[4]) return 1;   // its body is checked too
  const uint64_t off = r->op[0], n = r->op[1];
  if (off > c->strtab->nblob || n > c->strtab->nblob - off) return 0;
  const uint8_t *s = c->strtab->blob + off;
#define AR_NAME(p) (n >= sizeof(p) - 1u && !memcmp(s, p, sizeof(p) - 1u))
#define AR_IS(p) (n == sizeof(p) - 1u && AR_NAME(p))
  if (AR_IS("air.atomic.global.or.u.i32") || AR_IS("air.atomic.global.or.s.i32")) *mark = 1;
  else if (AR_NAME("air.atomic.global.")) return text && AR_IS("air.atomic.global.load.i32");
  else if (AR_NAME("llvm.mem") || AR_NAME("llvm.masked.store") || AR_NAME("llvm.masked.scatter") ||
           (!AR_NAME("air.") && !AR_NAME("llvm.") && !AR_IS("irconverter_discard"))) return 0;
#undef AR_IS
#undef AR_NAME
  return 1;
}
// The order of uses stays the same. Each use by a load is replaced by one use by its cast, in the same place.
static int arNotes(ACut *c, AReads *b, AirItem *block) {
  if (block->id == AIR_B_CONST) return 1;
  for (uint32_t i = 0; i < block->nin; i++) {
    AirItem *r = &block->in[i]; uint32_t at = 0;
    if (r->kind == AIR_ABBREV) continue;
    if (r->kind != AIR_REC) return 0;
    switch (block->id) {
      case AIR_B_ATTACH:
        if (r->id != 11u || r->n < 2u) return 0;
        if (r->n & 1u) { if (r->op[0] >= c->nins) return 0; r->op[0] = b->index[r->op[0]]; }
        continue;
      case AIR_B_META:
        if (r->id == 1u || r->id == 3u || r->id == 5u || r->id == 35u || r->id == 38u || r->id == 39u) continue;
        if (r->id != 2u || r->n != 2u) return 0;
        at = 1; break;
      case AR_USELIST:
        if (r->n < 2u) return 0;
        at = r->n - 1u;
        if (r->id == 2u) { if (r->op[at] >= c->nb) return 0; continue; }
        if (r->id != 1u) return 0;
        break;
      case AIR_B_VST:
        if (!r->n) return 0;
        if (r->id == 2u) { if (r->op[0] >= c->nb) return 0; continue; }
        if (r->id != 1u) return 0;
        break;
      default: return 0;
    }
    if (r->op[at] >= c->nv) return 0;
    r->op[at] = aCutTo(c, r->op[at]);
  }
  return !c->bad;
}
// Change just the numbers. Forward references are still forward, with their original type word.
static int arNumbers(ACut *c, ACutIns *q, AirItem *r, uint32_t old, uint32_t cur) {
  uint32_t k = 0;
  for (uint32_t i = 0; i < q->nt; i++, k++) {
    const ACutTok t = q->t[i];
    if (k >= r->n) return 0;
    if (t.k == ACT_LIT) continue;
    if (t.k == ACT_BB) { if (t.v >= c->nb) return 0; continue; }
    if (t.v >= c->nv) return 0;
    const uint32_t v = (uint32_t)aCutTo(c, t.v);
    if (t.k == ACT_ABS) r->op[k] = v;
    else if (t.k == ACT_PHI) r->op[k] = cur >= v ? 2ull * (cur - v) : 2ull * (v - cur) + 1u;
    else {
      r->op[k] = (uint32_t)(cur - v);
      if (t.k == ACT_VALT && t.v >= old) {
        if (++k >= r->n || r->op[k] >= c->nty || (c->v[t.v].type != ACUT_NONE && r->op[k] != c->v[t.v].type)) return 0;
      }
    }
  }
  return !c->bad && k == r->n;
}
static const char *arTurn(ACut *c, AReads *b, int text, int *mark, uint32_t *total) {
  AirItem *f = c->body;
  uint32_t n = 0;
  for (uint32_t i = c->base; i < c->nlocal; i++) c->v[i].to = i;
  for (uint32_t i = 0; i < f->nin; i++) {
    ACutIns *q = b->ins[i]; if (!q) continue;
    if (q->code == 34u && !arCall(c, q, text, mark)) return "device atomic or unknown call";
    if (q->code == 20u || q->code == 44u) {
      if (q->nt != 4u || q->t[0].v >= c->nv || q->t[3].v > 1u) return "unknown load or store";
      const AirItem *p = aCutTy(c, c->v[q->t[0].v].type);
      if (p->id != 8u) return "unknown pointer";
      if (q->code == 44u && p->op[1] == 1u) return "store to device memory";
      if (q->code == 20u && p->op[0] != q->t[1].v) return "load type";
      if (q->code == 20u && p->op[1] == 1u && !q->t[3].v) n++;
    } else if (q->code == 41u || q->code == 45u || q->code == 46u || q->code == 59u) return "atomic instruction";
    b->index[q->was] = q->was + n;
    if (q->def != ACUT_NONE) c->v[q->def].to = q->def + n;
  }
  AirItem *out = airGet(c->a, (f->nin + n) * sizeof *out);
  if (!out) return "memory";
  uint32_t k = 0, old = c->nlocal, cur = old;
  for (uint32_t i = 0; i < f->nin; i++) {
    AirItem r = f->in[i]; ACutIns *q = b->ins[i];
    if (r.kind == AIR_BLOCK && !arNotes(c, b, &r)) return "function metadata";
    if (q) {
      if (!arNumbers(c, q, &r, old, cur)) return "operand number";
      if (q->code == 20u && c->v[q->def].to != cur) {
        const uint64_t ptr[] = {q->t[1].v, 2};
        const uint32_t ty = aCutType(c, 8, ptr, 2);
        // A forward pointer carries its type over to the cast. The load now names the preceding value.
        uint64_t cast[] = {r.op[0], 0, 0, 0}; const uint32_t at = r.n - 3u;
        if (at == 2u) cast[1] = r.op[1];
        cast[at] = ty; cast[at + 1u] = AR_SPACECAST;
        out[k++] = aCutRec(c, 3, cast, at + 2u);
        if (c->bad) return "cast type";
        r.op += at - 1u; r.op[0] = 1; r.n = 4; cur++;
      }
      if (q->def != ACUT_NONE) { old++; cur++; }
    }
    out[k++] = r;
  }
  f->in = out; f->room = f->nin = k; *total += n;
  return NULL;
}
static const char *arChange(ACut *c, int text, uint32_t *total) {
  if (!arModule(c)) return "module or types";
  uint32_t g = 0; int mark = 0;
  for (uint32_t i = 0; i < c->mod->nin; i++) {
    AirItem *body = &c->mod->in[i]; if (body->kind != AIR_BLOCK || body->id != AIR_B_FUNC) continue;
    while (g < c->nglob && (c->glob[g]->id != 8u || c->glob[g]->op[4])) g++;
    AReads b;
    if (g == c->nglob || !arBody(c, &b, body, c->glob[g++])) return "function or instruction";
    const char *why = arTurn(c, &b, text, &mark, total); if (why) return why;
  }
  for (; g < c->nglob; g++) if (c->glob[g]->id == 8u && !c->glob[g]->op[4]) return "missing function";
  if (!mark) return "no mark";
  if (!*total) return "no plain device load";
  aConFinish(c);
  return NULL;
}
// Keep the library's own header and the reflection data behind the code. HDYN and RLST give their file offsets.
static uint8_t *arPack(Air *a, const uint8_t *b, size_t n, size_t *size) {
  AirPlace w;
  if (!airFind(b, n, &w) || airU16(w.tag[1] + 4) != 1 || w.tag[1][6] != 1 || airU16(w.tag[3] + 4) != 8) return NULL;
  const uint64_t at = w.bits - 20u, old = airU64(b + 80), end = 92u + airU64(b + 32);
  const uint16_t name = airU16(w.tag[0] + 4);
  if (!name || w.tag[0][5u + name] || at < end + 20u || airU32(b + 92) != end - 92u || memcmp(b + end - 4u, "ENDT", 4) ||
      airU64(b + 40) != at - 16u || airU64(b + 48) != 8 || airU64(b + 56) != at - 8u || airU64(b + 64) != 8 ||
      memcmp(b + at - 20u, "ENDT", 4) || memcmp(b + at - 12u, "ENDT", 4) || memcmp(b + at - 4u, "ENDT", 4)) return NULL;
  const uint64_t code = airEncode(a), len = n - old + code;
  uint8_t *o = code ? calloc(1, len) : NULL; if (!o) return NULL;
  memcpy(o, b, at); memcpy(o + at + code, b + at + old, n - at - old);
  uint64_t next = at + old;
  for (size_t i = end; i < at - 20u; i += 22u) {
    if (at - 20u - i < 22u || airU16(b + i + 4) != 16u) goto bad;
    if (!memcmp(b + i, "UUID", 4)) continue;
    if (memcmp(b + i, "HDYN", 4) && memcmp(b + i, "RLST", 4)) goto bad;
    const uint64_t m = airU64(b + i + 14), off = next - old + code;
    if (airU64(b + i + 6) != next || m > n - next) goto bad;
    memcpy(o + i + 6, &off, 8); next += m;
  }
  if (next != n) goto bad;
  airWrap(a, o + at, w.cpu);
  memcpy(o + 16, &len, 8); memcpy(o + 80, &code, 8); memcpy(o + (w.size - b), &code, 8);
  CC_SHA256(o + at, (CC_LONG)code, o + (w.hash - b));
  *size = len; return o;
bad:
  free(o); return NULL;
}
static uint32_t airReads(uint8_t **lib, size_t *size, int text, const char **why) {
  ACut c = {.a = airRead(*lib, *size)}; uint32_t n = 0; size_t z;
  *why = "library or hash";
  if (!c.a) return 0;
  *why = arChange(&c, text, &n);
  uint8_t *o = *why ? NULL : arPack(c.a, *lib, *size, &z);
  airFree(c.a);
  if (!o) { if (!*why) *why = "cannot write library"; return 0; }
  free(*lib); *lib = o; *size = z; *why = ""; return n;
}
