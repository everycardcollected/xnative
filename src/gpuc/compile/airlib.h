// airlib.h: reads and writes a Metal library (one function) without Apple's Metal tools, which a player's Mac doesn't have. Our own code, from LLVM's published description of its
// bitcode file format and from what stands in the libraries that Apple's converter hands us.
// A library: a header, a list with the function's entry (name, SHA-256 and size of its code, ...), and the code: LLVM bitcode in a wrapper of 20 bytes. Bitcode is a tree of blocks with records of numbers.
// airRead takes the tree apart, airWrite puts it together again with the same abbreviations. Offsets into the file, there for lazy reading only, are left out: a reader then goes through in order.
// Whatever is not understood: NULL or 0, and the caller goes today's way. Text and files are not used, and no Metal: tests/unit/test_airlib.c.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include "../gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { AIR_B_INFO = 0, AIR_B_MODULE = 8, AIR_B_CONST = 11, AIR_B_FUNC = 12, AIR_B_VST = 14, AIR_B_META = 15, AIR_B_ATTACH = 16, AIR_B_TYPE = 17, AIR_B_STRTAB = 23, AIR_TOP = 0x7fffffff };
enum { AIR_REC, AIR_BLOCK, AIR_ABBREV };
typedef struct { uint8_t kind; uint64_t v; } AirOp;   // kind: 0 a fixed value, 1 fixed width, 2 vbr, 3 array, 4 six-bit letter, 5 blob
typedef struct { uint32_t n; AirOp *op; } AirAb;
typedef struct AirItem {
  uint8_t kind; uint32_t id;   // block: its number; record: its code
  uint32_t ab;                 // record: the abbreviation it is written with (3: none); block: width of the numbers in it
  uint64_t *op; uint32_t n;
  const uint8_t *blob; uint32_t nblob;
  struct AirItem *in; uint32_t nin, room;
  AirAb *def;                  // AIR_ABBREV
} AirItem;
typedef struct AirChunk { struct AirChunk *next; } AirChunk;
typedef struct { uint32_t id, n, room; AirAb **ab; } AirInfo;
typedef struct {
  AirChunk *mem; char *cur; size_t left; int bad;
  const uint8_t *b; size_t p, end;   // reader, in bits
  uint8_t *o; size_t no, oroom; uint64_t acc; uint32_t nacc;   // writer
  AirInfo info[32]; uint32_t ninfo;
  AirItem top;
} Air;
static void *airGet(Air *a, size_t n) {
  n = (n + 15u) & ~(size_t)15;
  if (n > a->left) {
    const size_t z = n > (1u << 19) ? n : (1u << 19); AirChunk *k = malloc(z + 16u);
    if (!k) { a->bad = 1; return NULL; }
    k->next = a->mem; a->mem = k; a->cur = (char *)k + 16; a->left = z;
  }
  void *p = a->cur; a->cur += n; a->left -= n; memset(p, 0, n);
  return p;
}
static void airFree(Air *a) { if (!a) return; while (a->mem) { AirChunk *n = a->mem->next; free(a->mem); a->mem = n; } free(a->o); free(a); }
static uint64_t airBits(Air *a, uint32_t w) {
  if (w > 64u || a->end - a->p < w) { a->bad = 1; a->p = a->end; return 0; }
  uint64_t r = 0; uint32_t k = 0;
  while (k < w) {
    const uint32_t at = (uint32_t)(a->p & 7u), take = 8u - at < w - k ? 8u - at : w - k;
    r |= (uint64_t)((a->b[a->p >> 3] >> at) & ((1u << take) - 1u)) << k; k += take; a->p += take;
  }
  return r;
}
static uint64_t airVbr(Air *a, uint32_t w) {
  if (w < 2u || w > 32u) { a->bad = 1; return 0; }
  const uint64_t h = 1ull << (w - 1u); uint64_t r = 0;
  for (uint32_t k = 0; !a->bad; k += w - 1u) {
    const uint64_t x = airBits(a, w);
    if (k >= 64u) { a->bad = 1; break; }
    r |= (x & (h - 1u)) << k;
    if (!(x & h)) return r;
  }
  return 0;
}
static void airAlign(Air *a) { a->p = (a->p + 31u) & ~(size_t)31; if (a->p > a->end) { a->p = a->end; a->bad = 1; } }
static AirItem *airAdd(Air *a, AirItem *to) {
  if (to->nin == to->room) {
    const uint32_t r = to->room ? to->room * 2u : 8u; AirItem *n = airGet(a, r * sizeof *n);
    if (!n) return NULL;
    if (to->nin) memcpy(n, to->in, to->nin * sizeof *n);
    to->in = n; to->room = r;
  }
  return &to->in[to->nin++];   // good until the next airAdd to the same block
}
static AirInfo *airInfo(Air *a, uint32_t id) {
  for (uint32_t i = 0; i < a->ninfo; i++) if (a->info[i].id == id) return &a->info[i];
  if (a->ninfo == sizeof a->info / sizeof *a->info) { a->bad = 1; return NULL; }
  a->info[a->ninfo].id = id;
  return &a->info[a->ninfo++];
}
static void airInfoAdd(Air *a, AirInfo *i, AirAb *d) {
  if (!i || !d) { a->bad = 1; return; }
  if (i->n == i->room) { const uint32_t r = i->room ? i->room * 2u : 16u; AirAb **n = airGet(a, r * sizeof *n); if (!n) return; if (i->n) memcpy(n, i->ab, i->n * sizeof *n); i->ab = n; i->room = r; }
  i->ab[i->n++] = d;
}
static AirAb *airAbRead(Air *a) {
  const uint64_t n = airVbr(a, 5); AirAb *d = airGet(a, sizeof *d);
  if (!d || !n || n > 256u) { a->bad = 1; return NULL; }
  d->op = airGet(a, n * sizeof *d->op); d->n = (uint32_t)n;
  for (uint32_t i = 0; d->op && i < n && !a->bad; i++) {
    if (airBits(a, 1)) d->op[i] = (AirOp){0, airVbr(a, 8)};
    else {
      const uint8_t k = (uint8_t)airBits(a, 3); if (k < 1u || k > 5u) a->bad = 1;
      d->op[i] = (AirOp){k, k < 3u ? airVbr(a, 5) : 0u};
      if (k < 3u && d->op[i].v > 64u) a->bad = 1;
      if (k == 2u && d->op[i].v == 1u) a->bad = 1;
    }
  }
  for (uint32_t i = 0; !a->bad && i < n; i++) {   // an array is the last but one, what it is made of the last; a blob is the last
    if ((d->op[i].kind == 3u && (i + 2u != n || d->op[i + 1u].kind == 3u || d->op[i + 1u].kind == 5u)) || (d->op[i].kind == 5u && i + 1u != n)) a->bad = 1;
  }
  return a->bad ? NULL : d;
}
static const char kAirLetters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
static uint64_t airOne(Air *a, AirOp o) { return o.kind == 0u ? o.v : o.kind == 1u ? (o.v ? airBits(a, (uint32_t)o.v) : 0u) : o.kind == 2u ? (o.v ? airVbr(a, (uint32_t)o.v) : 0u) : (uint8_t)kAirLetters[airBits(a, 6)]; }
static void airBlock(Air *a, AirItem *me, uint32_t w, uint32_t deep) {
  AirAb *ab[128]; uint32_t nab = 0; AirInfo *cur = NULL, *known = me->id == AIR_TOP ? NULL : airInfo(a, me->id);
  if (deep > 16u) a->bad = 1;
  for (uint32_t i = 0; known && i < known->n; i++) { if (nab == 128u) { a->bad = 1; return; } ab[nab++] = known->ab[i]; }
  while (!a->bad) {
    if (me->id == AIR_TOP && a->end - a->p < 32u) return;
    const uint32_t i = (uint32_t)airBits(a, w);
    if (i == 0u) { airAlign(a); return; }   // at the top: filling at the end of the file
    if (i == 1u) {
      AirItem *k = airAdd(a, me); if (!k) return;
      k->kind = AIR_BLOCK; k->id = (uint32_t)airVbr(a, 8); k->ab = (uint32_t)airVbr(a, 4); airAlign(a);
      const uint64_t words = airBits(a, 32), end = a->p + words * 32u;
      if (end > a->end || k->ab < 2u || k->ab > 32u || k->id >= AIR_TOP) a->bad = 1; else airBlock(a, k, k->ab, deep + 1u);
      if (a->p != end) a->bad = 1;
      continue;
    }
    if (i == 2u) {
      AirAb *d = airAbRead(a); AirItem *k = d ? airAdd(a, me) : NULL; if (!k) { a->bad = 1; return; }
      k->kind = AIR_ABBREV; k->def = d;
      if (me->id == AIR_B_INFO) airInfoAdd(a, cur, d); else if (nab == 128u) a->bad = 1; else ab[nab++] = d;
      continue;
    }
    AirItem r = {.kind = AIR_REC, .ab = i};
    if (i == 3u) {
      r.id = (uint32_t)airVbr(a, 6); const uint64_t n = airVbr(a, 6); if (n >= UINT32_MAX || n > (a->end - a->p) / 6u) { a->bad = 1; return; }
      r.n = (uint32_t)n; r.op = airGet(a, (n + 1u) * 8u); for (uint32_t k = 0; r.op && k < n; k++) r.op[k] = airVbr(a, 6);
      if (!r.op) return;
      if (me->id == AIR_B_INFO && r.id == 1u && n) cur = airInfo(a, (uint32_t)r.op[0]);
    } else {
      if (i - 4u >= nab) { a->bad = 1; return; }
      const AirAb *d = ab[i - 4u]; uint32_t k = 0; int first = 1; uint64_t n = d->n;
      if (d->n >= 2u && d->op[d->n - 2u].kind == 3u) {   // how long the array is stands behind what comes before it: look ahead
        const size_t at = a->p; for (uint32_t j = 0; j + 2u < d->n; j++) (void)airOne(a, d->op[j]);
        const uint64_t count = airVbr(a, 6); a->p = at;
        if (count > UINT32_MAX - d->n) { a->bad = 1; return; }
        n = d->n - 2u + count;
      }
      if (n > a->end - a->p + 256u) { a->bad = 1; return; }
      uint64_t *v = airGet(a, (n + 1u) * 8u); if (!v) return;
      for (uint32_t j = 0; j < d->n && !a->bad; j++) {
        if (d->op[j].kind == 3u) { const uint64_t m = airVbr(a, 6); for (uint64_t q = 0; q < m && k < n && !a->bad; q++) v[k++] = airOne(a, d->op[j + 1u]); break; }
        if (d->op[j].kind == 5u) {
          const uint64_t m = airVbr(a, 6); airAlign(a); if (a->bad || m > (a->end - a->p) / 8u) { a->bad = 1; return; }
          r.blob = a->b + (a->p >> 3); r.nblob = (uint32_t)m; a->p += m * 8u; airAlign(a); break;
        }
        v[k++] = airOne(a, d->op[j]);
      }
      if (!k) a->bad = 1;
      (void)first; r.id = (uint32_t)v[0]; r.op = v + 1; r.n = k ? k - 1u : 0u;
    }
    AirItem *to = airAdd(a, me); if (to) *to = r;
  }
}

static void airOut(Air *a, uint64_t v, uint32_t w) {
  while (w) {
    const uint32_t t = w < 8u - a->nacc ? w : 8u - a->nacc;
    a->acc |= (v & ((1ull << t) - 1u)) << a->nacc; a->nacc += t; v >>= t; w -= t;
    if (a->nacc == 8u) {
      if (a->no == a->oroom) { const size_t r = a->oroom ? a->oroom * 2u : 65536u; uint8_t *n = realloc(a->o, r); if (!n) { a->bad = 1; return; } a->o = n; a->oroom = r; }
      a->o[a->no++] = (uint8_t)a->acc; a->acc = 0; a->nacc = 0;
    }
  }
}
static void airOutVbr(Air *a, uint64_t v, uint32_t w) { const uint64_t h = 1ull << (w - 1u); while (v >= h && !a->bad) { airOut(a, (v & (h - 1u)) | h, w); v >>= w - 1u; } airOut(a, v, w); }
static void airOutAlign(Air *a) { while ((a->nacc || (a->no & 3u)) && !a->bad) airOut(a, 0, 8u - a->nacc); }
static int airFits(AirOp o, uint64_t v) { return o.kind == 0u ? v == o.v : o.kind == 1u ? (o.v >= 64u || !(v >> o.v)) : o.kind == 2u ? (o.v || !v) : v && v < 128u && strchr(kAirLetters, (int)v) != NULL; }
static void airOutOne(Air *a, AirOp o, uint64_t v) {
  if (o.kind == 1u) airOut(a, v, (uint32_t)o.v);
  else if (o.kind == 2u) { if (o.v) airOutVbr(a, v, (uint32_t)o.v); }
  else if (o.kind == 4u) airOut(a, (uint64_t)(strchr(kAirLetters, (int)v) - kAirLetters), 6);
}
static int airRecFits(const AirAb *d, const AirItem *r) {
  uint32_t k = 0; const uint32_t n = r->n + 1u;
#define AIR_V(i) ((i) ? r->op[(i) - 1u] : (uint64_t)r->id)
  for (uint32_t j = 0; j < d->n; j++) {
    if (d->op[j].kind == 3u) { for (; k < n; k++) if (!airFits(d->op[j + 1u], AIR_V(k))) return 0; return r->blob == NULL; }
    if (d->op[j].kind == 5u) return k == n && r->blob != NULL;
    if (k == n || !airFits(d->op[j], AIR_V(k))) return 0;
    k++;
  }
  return k == n && !r->blob;
}
static void airPut(Air *a, const AirItem *me, uint32_t w) {
  AirAb *ab[128]; uint32_t nab = 0; AirInfo *cur = NULL, *known = me->id == AIR_TOP ? NULL : airInfo(a, me->id);
  for (uint32_t i = 0; known && i < known->n; i++) ab[nab++] = known->ab[i];
  for (uint32_t x = 0; x < me->nin && !a->bad; x++) {
    const AirItem *r = &me->in[x];
    if (r->kind == AIR_BLOCK) {
      airOut(a, 1, w); airOutVbr(a, r->id, 8); airOutVbr(a, r->ab, 4); airOutAlign(a); const size_t at = a->no; airOut(a, 0, 32);
      airPut(a, r, r->ab); airOut(a, 0, r->ab); airOutAlign(a); if (a->bad) return;
      const uint32_t len = (uint32_t)((a->no - at - 4u) / 4u); memcpy(a->o + at, &len, 4);
    } else if (r->kind == AIR_ABBREV) {
      const AirAb *d = r->def; airOut(a, 2, w); airOutVbr(a, d->n, 5);
      for (uint32_t j = 0; j < d->n; j++) {
        airOut(a, d->op[j].kind == 0u, 1);
        if (!d->op[j].kind) airOutVbr(a, d->op[j].v, 8); else { airOut(a, d->op[j].kind, 3); if (d->op[j].kind < 3u) airOutVbr(a, d->op[j].v, 5); }
      }
      if (me->id == AIR_B_INFO) airInfoAdd(a, cur, r->def); else if (nab == 128u) a->bad = 1; else ab[nab++] = r->def;
    } else {
      const AirAb *d = r->ab > 3u && r->ab - 4u < nab ? ab[r->ab - 4u] : NULL;
      if (d && airRecFits(d, r)) {
        uint32_t k = 0; const uint32_t n = r->n + 1u; airOut(a, r->ab, w);
        for (uint32_t j = 0; j < d->n; j++) {
          if (d->op[j].kind == 3u) { airOutVbr(a, n - k, 6); for (; k < n; k++) airOutOne(a, d->op[j + 1u], AIR_V(k)); break; }
          if (d->op[j].kind == 5u) { airOutVbr(a, r->nblob, 6); airOutAlign(a); for (uint32_t q = 0; q < r->nblob; q++) airOut(a, r->blob[q], 8); airOutAlign(a); break; }
          airOutOne(a, d->op[j], AIR_V(k)); k++;
        }
      } else if (r->blob) a->bad = 1;
      else { airOut(a, 3, w); airOutVbr(a, r->id, 6); airOutVbr(a, r->n, 6); for (uint32_t k = 0; k < r->n; k++) airOutVbr(a, r->op[k], 6); }
      if (me->id == AIR_B_INFO && r->id == 1u && r->n) cur = airInfo(a, (uint32_t)r->op[0]);
    }
  }
}
#undef AIR_V

static uint16_t airU16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline AirItem *aCutIn(AirItem *me, uint32_t id) { for (uint32_t i = 0; i < me->nin; i++) if (me->in[i].kind == AIR_BLOCK && me->in[i].id == id) return &me->in[i]; return NULL; }
typedef struct { size_t bits, nbits; const uint8_t *tag[4], *hash, *size; uint32_t cpu; } AirPlace;   // where in the library: the bitcode, and the contents of the entry's tags that go over
static const char kAirTag[4][5] = {"NAME", "TYPE", "OFFT", "VERS"};
static int airFind(const uint8_t *b, size_t n, AirPlace *w) {
  memset(w, 0, sizeof *w);
  if (n < 96u || memcmp(b, "MTLB", 4) || airU64(b + 16) != n || airU64(b + 24) != 88u || airU32(b + 88) != 1u || airU64(b + 32) > n - 92u) return 0;   // one function, its entry straight behind the header
  const uint64_t code = airU64(b + 72), len = airU64(b + 80); const uint8_t *hash = NULL, *size = NULL;
  const size_t end = 92u + airU64(b + 32); size_t p = 96;   // the tags of the entry: four letters, a length of two bytes, the content
  while (p + 4u <= end && memcmp(b + p, "ENDT", 4)) {
    if (p + 6u > end) return 0;
    uint16_t z; memcpy(&z, b + p + 4, 2); if (z > end - p - 6u) return 0;
    const uint8_t *q = b + p + 6;
    if (!memcmp(b + p, "HASH", 4) && z == 32u) hash = q;
    if (!memcmp(b + p, "MDSZ", 4) && z == 8u) size = q;
    for (uint32_t i = 0; i < 4u; i++) if (!memcmp(b + p, kAirTag[i], 4)) w->tag[i] = b + p;
    p += 6u + z;
  }
  for (uint32_t i = 0; i < 4u; i++) if (!w->tag[i]) return 0;
  uint16_t z; memcpy(&z, w->tag[2] + 4, 2); if (z != 24u) return 0;
  for (uint32_t i = 0; i < 24u; i++) if (w->tag[2][6u + i]) return 0;   // the only function stands at 0
  if (!hash || !size || code > n || len > n - code || len < 28u || len > UINT32_MAX || airU64(size) != len || airU32(b + code) != 0x0b17c0deu) return 0;
  const uint64_t off = airU32(b + code + 8), bits = airU32(b + code + 12); uint8_t h[32]; w->cpu = airU32(b + code + 16);
  if (off != 20u || bits > len - 20u || bits < 8u || (bits & 3u) || airU32(b + code + 20) != 0xdec04342u) return 0;
  CC_SHA256(b + code, (CC_LONG)len, h); if (memcmp(h, hash, 32)) return 0;
  w->bits = code + 20u; w->nbits = bits; w->hash = hash; w->size = size;
  return 1;
}
static Air *airRead(const uint8_t *b, size_t n) {
  AirPlace w; if (!airFind(b, n, &w)) return NULL;
  Air *a = calloc(1, sizeof *a); if (!a) return NULL;
  a->b = b + w.bits; a->p = 32; a->end = w.nbits * 8u; a->top = (AirItem){.kind = AIR_BLOCK, .id = AIR_TOP};
  airBlock(a, &a->top, 2, 0);
  if (a->bad) { airFree(a); return NULL; }
  return a;
}
static void airNoOffsets(AirItem *me) {
  uint32_t o = 0;
  for (uint32_t i = 0; i < me->nin; i++) {
    AirItem *r = &me->in[i];
    if (r->kind == AIR_REC && ((me->id == AIR_B_MODULE && r->id == 13u) || (me->id == AIR_B_META && (r->id == 38u || r->id == 39u)))) continue;   // where the names stand; where each note stands
    if (r->kind == AIR_BLOCK && r->id == AIR_B_VST && me->id == AIR_B_MODULE) continue;   // where each function stands; the names themselves are in the string table
    if (r->kind == AIR_BLOCK) airNoOffsets(r);
    me->in[o++] = *r;
  }
  me->nin = o;
}
static size_t airEncode(Air *a) {
  airNoOffsets(&a->top); a->ninfo = 0; memset(a->info, 0, sizeof a->info); a->no = 0; a->acc = 0; a->nacc = 0;
  airOut(a, 0xdec04342u, 32); airPut(a, &a->top, 2); airOutAlign(a);
  const size_t code = (20u + a->no + 15u) & ~(size_t)15;
  return a->bad || code > UINT32_MAX ? 0 : code;
}
static void airWrap(const Air *a, uint8_t *to, uint32_t cpu) {
  const uint32_t wrap[5] = {0x0b17c0deu, 0, 20, (uint32_t)a->no, cpu}; memcpy(to, wrap, 20); memcpy(to + 20u, a->o, a->no);
}
// The library `b` with the tree of `a` for its code: a new block of memory, or NULL. The form is that of Apple's metallib tool: the converter's own list for reflection is left out, as there.
static uint8_t *airWrite(Air *a, const uint8_t *b, size_t n, size_t *len) {
  AirPlace w; if (!airFind(b, n, &w)) return NULL;
  uint16_t z[4]; size_t entry = 4u + 38u + 14u + 4u; for (uint32_t i = 0; i < 4u; i++) { memcpy(&z[i], w.tag[i] + 4, 2); entry += 6u + z[i]; }
  const size_t code = airEncode(a), at = 92u + entry + 4u + 16u;
  uint8_t *o = code ? calloc(1, at + code) : NULL; if (!o) return NULL;
  airWrap(a, o + at, w.cpu);
  const uint64_t head[9] = {at + code, 88, entry, 92u + entry + 4u, 8, 92u + entry + 12u, 8, at, code};
  memcpy(o, b, 16); memcpy(o + 16, head, sizeof head); const uint32_t one[2] = {1, (uint32_t)entry}; memcpy(o + 88, one, 8);
  uint8_t *p = o + 96;
#define AIR_TAG(i) (memcpy(p, w.tag[i], 6u + z[i]), p += 6u + z[i])
  AIR_TAG(0); AIR_TAG(1);
  memcpy(p, "HASH\x20\0", 6); CC_SHA256(o + at, (CC_LONG)code, p + 6); p += 38;
  memcpy(p, "MDSZ\x08\0", 6); memcpy(p + 6, &head[8], 8); p += 14;
  AIR_TAG(2); AIR_TAG(3);
#undef AIR_TAG
  memcpy(p, "ENDTENDT\x04\0\0\0ENDT\x04\0\0\0ENDT", 24);
  *len = at + code; return o;
}
// The function `name` out of a library with any number of them (the system's compiler gives one, or one beside its partner: src/exec/xn_runtime_metal.m), as a library of its own in the form of Apple's
// metallib tool: a new block of memory, or NULL. The code isn't looked into.
static uint8_t *airOnly(const uint8_t *b, size_t n, const char *name, size_t *len) {
  if (n < 96u || memcmp(b, "MTLB", 4) || airU64(b + 16) != n) return NULL;
  const uint64_t list = airU64(b + 24), codes = airU64(b + 72), room = airU64(b + 80); if (list > n - 4u || codes > n || room > n - codes) return NULL;
  size_t p = (size_t)list + 4u;
  for (uint32_t k = airU32(b + list); k; k--) {
    if (p > n - 4u) return NULL;
    const size_t end = p + airU32(b + p); size_t q = p + 4u; if (end > n || end < q) return NULL;
    const uint8_t *tag[4] = {0}, *size = NULL, *hash = NULL;
    while (q + 6u <= end && memcmp(b + q, "ENDT", 4)) {
      const uint32_t z = airU16(b + q + 4); if (q + 6u + z > end) return NULL;
      for (int i = 0; i < 4; i++) if (!memcmp(b + q, kAirTag[i], 4)) tag[i] = b + q;
      if (!memcmp(b + q, "MDSZ", 4) && z == 8u) size = b + q + 6u;
      if (!memcmp(b + q, "HASH", 4) && z == 32u) hash = b + q + 6u;
      q += 6u + z;
    }
    p = end;
    if (!tag[0] || !tag[1] || !tag[2] || !tag[3] || !size || !hash || airU16(tag[2] + 4) != 24u) return NULL;
    const size_t nn = strlen(name) + 1u; if (airU16(tag[0] + 4) != nn || memcmp(tag[0] + 6, name, nn)) continue;
    const uint64_t from = airU64(tag[2] + 6 + 16), code = airU64(size); if (from > room || code > room - from || code < 24u) return NULL;
    const uint8_t *c = b + codes + from; uint8_t h[32]; CC_SHA256(c, (CC_LONG)code, h); if (memcmp(h, hash, 32)) return NULL;
    size_t entry = 4u + 38u + 14u + 4u; for (int i = 0; i < 4; i++) entry += 6u + airU16(tag[i] + 4);
    const size_t at = 92u + entry + 4u + 16u; uint8_t *o = calloc(1, at + code), *w = o; if (!o) return NULL;
    const uint64_t head[9] = {at + code, 88, entry, 92u + entry + 4u, 8, 92u + entry + 12u, 8, at, code}; const uint32_t one[2] = {1, (uint32_t)entry};
    memcpy(o, b, 16); memcpy(o + 16, head, sizeof head); memcpy(o + 88, one, 8); w += 96;
    for (int i = 0; i < 4; i++) {
      const size_t z = 6u + airU16(tag[i] + 4); memcpy(w, tag[i], z); if (i == 2) memset(w + 6, 0, 24); w += z;
      if (i == 1) { memcpy(w, "HASH\x20\0", 6); memcpy(w + 6, h, 32); w += 38; memcpy(w, "MDSZ\x08\0", 6); memcpy(w + 6, &code, 8); w += 14; }
    }
    memcpy(w, "ENDTENDT\x04\0\0\0ENDT\x04\0\0\0ENDT", 24); memcpy(o + at, c, code); *len = at + code; return o;
  }
  return NULL;
}
