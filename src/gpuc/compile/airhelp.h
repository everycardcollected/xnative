// Split a cloud step between three waves. Keep the old light loop for counts outside 1..8.
#pragma once
#include "aircut.h"
#include "airmesh.h"

enum { AH_WORDS = 1028, AH_LIMIT = 384, AH_NONE = ACUT_NONE };
typedef struct {
  ACut c;
  uint32_t i1, i32, i64, vec, array, ptr, tg, barrier, any, join, zero, one, two, three, eight;
  uint32_t nb, nv, cut, setup, ready, outer, decide, stop, publish, vote, write, wait, leave, quit, split, ownerTest, middle, post, finish;
  uint32_t receive, side, work, begin, loop, send, idle, factor[12], fold[4];
  uint32_t gate, initial, march, back, done, out, densityBlock, before, count, init, light, last, check, latch, exit, late;
  uint32_t density, voted, raw, n, idx, live, prev, dist, xyz[3], exp[3], factorIn[3], product[3], sample, rgb, factorEnd, foldAt;
  uint32_t lane, owner, role, command, go, job[4];
  ACutIns **def;
  uint8_t region[AH_LIMIT];
} AH;
static uint32_t ahArg(const ACutIns *q, uint32_t i) { return q && i < q->nt ? (uint32_t)q->t[i].v : AH_NONE; }
static ACutIns *ahEnd(AH *h, uint32_t b) { ACutBlock *p = h->c.b + b; return p->in[p->n - 1]; }
static uint32_t ahPhis(const ACutBlock *p) { uint32_t i = 0; while (i < p->n && p->in[i]->code == 16) i++; return i; }
static uint32_t ahFrom(const ACutIns *q, uint32_t b) {
  if (q && q->code == 16) for (uint32_t i = 2; i < q->nt; i += 2) if (ahArg(q, i) == b) return ahArg(q, i - 1);
  return AH_NONE;
}
static int ahRef(ACutTok t) { return aCutIsVal(t.k) || t.k == ACT_ABS; }
static int ahName(ACut *c, uint32_t v, const char *s) {
  const AirItem *r = v < c->nglob ? c->glob[v] : NULL;
  return r && r->op[1] == strlen(s) && r->op[0] + r->op[1] <= c->strtab->nblob && !memcmp(c->strtab->blob + r->op[0], s, strlen(s));
}
static uint32_t ahFind(ACut *c, const char *s) {
  for (uint32_t v = 0; v < c->nglob; v++) if (ahName(c, v, s)) return v;
  return AH_NONE;
}
static int ahCall(const ACutIns *q, uint32_t f) {
  return q && q->code == 34 && f != AH_NONE && ahArg(q, 3 + ((ahArg(q, 1) >> 17) & 1)) == f;
}
static int ahIs(ACut *c, uint32_t v, uint32_t n) {
  const AirItem *r = v < c->nv ? c->v[v].c : NULL;
  return r && ((!n && r->id == 2) || (r->id == 4 && r->n == 1 && airWord(r->op[0]) == n));
}

// Check reachability, predecessor sets and dominance, including phi uses on incoming edges.
static int ahGraph(ACut *c) {
  enum { W = AH_LIMIT / 64 };
  uint64_t pred[AH_LIMIT][W] = {{0}}, dom[AH_LIMIT][W], seen[W] = {1};
  uint32_t *at = airGet(c->a, c->nv * sizeof *at);
  if (!at || !c->nb || c->nb > AH_LIMIT) return 0;
#define AH_BIT(b) (1ull << ((b) % 64))
#define AH_HAS(a,b) ((a)[(b) / 64] & AH_BIT(b))
  for (uint32_t b = 0; b < c->nb; b++) {
    ACutBlock *p = c->b + b;
    if (!p->n) return 0;
    uint32_t ph = ahPhis(p);
    for (uint32_t i = 0; i < p->n; i++) {
      ACutIns *q = p->in[i];
      if ((q->code == 16 && i >= ph) || aCutEnds(q->code) != (i + 1 == p->n)) return 0;
      if (q->def != AH_NONE) {
        if (q->def >= c->nv || at[q->def]) return 0;
        at[q->def] = i + 1; c->v[q->def].def = (int32_t)b;
      }
    }
    ACutIns *t = p->in[p->n - 1];
    if (t->code != 10 && t->code != 11 && t->code != 12) return 0;
    for (uint32_t j = 0; j < t->nt; j++) if (t->t[j].k == ACT_BB) {
      const uint32_t d = ahArg(t, j);
      if (!d || d >= c->nb || AH_HAS(pred[d], b)) return 0;
      pred[d][b / 64] |= AH_BIT(b);
    }
  }
  memset(dom, 255, sizeof dom); memcpy(dom[0], seen, sizeof seen);
  int change;
  do {
    change = 0;
    for (uint32_t b = 1; b < c->nb; b++) {
      uint64_t row[W]; memset(row, 255, sizeof row);
      for (uint32_t i = 0; i < W; i++) for (uint64_t bits = pred[b][i]; bits; bits &= bits - 1) {
        uint32_t p = i * 64 + (uint32_t)__builtin_ctzll(bits);
        if (AH_HAS(seen, p) && !AH_HAS(seen, b)) { seen[b / 64] |= AH_BIT(b); change = 1; }
        for (uint32_t w = 0; w < W; w++) row[w] &= dom[p][w];
      }
      row[b / 64] |= AH_BIT(b);
      if (memcmp(row, dom[b], sizeof row)) { memcpy(dom[b], row, sizeof row); change = 1; }
    }
  } while (change);
  for (uint32_t b = 0; b < c->nb; b++) {
    if (!AH_HAS(seen, b)) return 0;
    for (uint32_t i = 0; i < c->b[b].n; i++) {
      ACutIns *q = c->b[b].in[i]; uint64_t edges[W] = {0};
      for (uint32_t j = 0; j < q->nt; j++) if (ahRef(q->t[j])) {
        uint32_t v = ahArg(q, j), use = b;
        if (v >= c->nv) return 0;
        if (q->code == 16) {
          use = ahArg(q, j + 1);
          if (use >= c->nb || AH_HAS(edges, use) || c->v[v].type != ahArg(q, 0)) return 0;
          edges[use / 64] |= AH_BIT(use);
        }
        if (v < c->base + c->nargs || c->v[v].isconst) continue;
        uint32_t d = (uint32_t)c->v[v].def;
        if (!at[v] || d >= c->nb || !AH_HAS(dom[use], d) || (q->code != 16 && d == b && at[v] > i)) return 0;
      }
      if (q->code == 16 && memcmp(edges, pred[b], sizeof edges)) return 0;
    }
  }
#undef AH_HAS
#undef AH_BIT
  return 1;
}

// A live sample overwrites old scratch on every path. Voted paths agree for
// the same local inputs, and a shuffle broadcasts a uniform buffer value.
// Restrict these assumptions to the graphs for which they were checked.
// Hash operations, flags, edges and their inputs. Local names and value numbers are immaterial.
// A local input names the operation that made it. Constants are read by value.
static void ahHash(CC_SHA256_CTX *s, uint64_t v) { CC_SHA256_Update(s, &v, sizeof v); }
static void ahRecord(CC_SHA256_CTX *s, const AirItem *r) {
  ahHash(s, r->kind); ahHash(s, r->id); ahHash(s, r->n);
  if (r->n) CC_SHA256_Update(s, r->op, r->n * 8);
  ahHash(s, r->nblob);
  if (r->nblob) CC_SHA256_Update(s, r->blob, r->nblob);
  for (uint32_t i = 0; i < r->nin; i++) {
    const AirItem *p = r->in + i;
    if (p->kind == AIR_ABBREV || (p->kind == AIR_BLOCK && (p->id == AIR_B_FUNC || p->id == AIR_B_VST || p->id == AIR_B_INFO))) continue;
    if (p->kind == AIR_REC && ((r->id == AIR_B_MODULE && p->id == 13) || (r->id == AIR_B_META && (p->id == 38 || p->id == 39)))) continue;
    ahRecord(s, p);
  }
  ahHash(s, UINT64_MAX);
}
static int ahInput(ACut *c, CC_SHA256_CTX *s, uint32_t v, unsigned depth) {
  if (v >= c->nv || depth > 2) return 0;
  ACutVal *x = c->v + v;
  if (v < c->base + c->nargs) { ahHash(s, 0); ahHash(s, v); }
  else if (!x->isconst) { ahHash(s, 1); ahHash(s, x->key); }
  else {
    const AirItem *r = x->c; ahHash(s, 2); ahHash(s, x->type);
    if (r->id != 7) ahRecord(s, r);
    else {
      ahHash(s, 7); ahHash(s, r->n);
      for (uint32_t i = 0; i < r->n; i++) if (!ahInput(c, s, (uint32_t)r->op[i], depth + 1)) return 0;
    }
  }
  return 1;
}
static int ahShape(ACut *c, uint64_t key[2]) {
  CC_SHA256_CTX s; CC_SHA256_Init(&s);
  ahRecord(&s, c->mod); ahRecord(&s, c->strtab);
  if (aCutIn(c->body, AIR_B_ATTACH) || !ahGraph(c)) return 0;
  for (uint32_t b = 0; b < c->nb; b++) for (uint32_t i = 0; i < c->b[b].n; i++) {
    ACutIns *q = c->b[b].in[i];
    if (q->def != AH_NONE) c->v[q->def].key = (uint64_t)b << 32 | i;
  }
  for (uint32_t b = 0; b < c->nb; b++) {
    ahHash(&s, c->b[b].n);
    for (uint32_t i = 0; i < c->b[b].n; i++) {
      ACutIns *q = c->b[b].in[i];
      ahHash(&s, q->code); ahHash(&s, q->nt);
      for (uint32_t j = 0; j < q->nt; j++) {
        ahHash(&s, q->t[j].k);
        if (!ahRef(q->t[j])) ahHash(&s, q->t[j].v);
        else if (!ahInput(c, &s, ahArg(q, j), 0)) return 0;
      }
    }
  }
  uint8_t d[32]; CC_SHA256_Final(d, &s); memcpy(key, d, 16);
  return 1;
}
static int ahKnown(ACut *c) {
  // Fixed and general, in pairs for classes 3, 7, 23, 19 and 6.
  static const uint64_t shapes[][2] = {
    {0x4f86044a06eb60dcull, 0x66a75c3b59678c30ull}, {0xe9d1a839a0a5ec0aull, 0x3f898b22bb931f02ull},
    {0xef575976a7b743daull, 0x52205e03906e918aull}, {0x3a3246a3bd5673bbull, 0x96db8c3cdb48c19full},
    {0xae309212147e0820ull, 0xf1800e4a3d91b6e9ull}, {0xae9b9e6bc87285fdull, 0xbb72a667d969c544ull},
    {0x56926630b20c492eull, 0x810d8594eb7fe023ull}, {0xc179eeb5bb996cd3ull, 0x9c894e39652b407bull},
    {0x220c5b2096fcc440ull, 0x6104875e341c09aeull}, {0x448bf299256b1631ull, 0x46cac7e6ee2d495eull}
  };
  uint64_t key[2];
  if (c->nargs != 8 || c->nv > 20000 || c->nb > AH_LIMIT - 48 || !ahShape(c, key)) return 0;
  for (unsigned i = 0; i < sizeof shapes / sizeof *shapes; i++) if (!memcmp(shapes[i], key, sizeof key)) return 1;
  return 0;
}
static uint32_t ahInt(ACut *c, uint64_t bits) { return aCutFind(c, 7, &bits, 1); }
static uint32_t ahPtr(ACut *c, uint32_t type, uint32_t space) { return aCutType(c, 8, (uint64_t[]){type, space}, 2); }
static int ahAppend(ACut *c, AirItem *b, uint32_t code, uint64_t v) {
  AirItem *r = airAdd(c->a, b); if (!r) return 0;
  *r = aCutRec(c, code, &v, code == 3 ? 0 : 1); return !c->bad;
}

// Put the new declarations before the constants. Move the old constant references
// in metadata, aggregate constants, initializers and instructions together.
static int ahModule(AH *h) {
  ACut *c = &h->c; Air *a = c->a;
  AirMesh m = {.a = a}; uint32_t count, max;
  if (!airMeshRead(&m)) return 0;
  AirItem *size = airFirst(&m, "air.max_work_group_size", &count);
  if (count != 1 || size->n != 2 || !airNumber(&m, size->op[1], &max) || max != 32) return 0;
  AirItem *limit = m.note[size->op[1] - 1], *k = aCutIn(c->mod, AIR_B_CONST);
  h->any = ahFind(c, "air.simd_any"); h->join = ahFind(c, "air.simd_or.u.i32");
  if (!k || h->any == AH_NONE || !ahName(c, 0, "air_rodata") || !ahName(c, 1, "main")) return 0;
  uint32_t old = c->nglob, add = h->join == AH_NONE ? 3 : 2, shift = add + 2;
  h->i1 = ahInt(c, 1); h->i32 = ahInt(c, 32); h->i64 = ahInt(c, 64);
  uint32_t word = h->i32, nil = aCutFind(c, 2, (uint64_t[]){0}, 0);
  if (nil == AH_NONE || h->i1 == AH_NONE || word == AH_NONE || h->i64 == AH_NONE) return 0;
  h->vec = aCutType(c, 12, (uint64_t[]){4, word}, 2);
  if (c->bad) return 0;
  h->array = aCutType(c, 11, (uint64_t[]){AH_WORDS, word}, 2);
  if (c->bad) return 0;
  h->ptr = ahPtr(c, word, 3);
  if (c->bad) return 0;
  uint32_t types[3] = {h->array, aCutType(c, 21, (uint64_t[]){0, nil, word, word}, 4)};
  if (c->bad) return 0;
  h->tg = old; h->barrier = old + 1;
  if (add == 3) {
    h->join = old + 2;
    types[2] = aCutType(c, 21, (uint64_t[]){0, word, word}, 3);
    if (c->bad) return 0;
  }
  uint32_t room = 2 * (c->nv + shift);
  ACutVal *v = airGet(a, room * sizeof *v);
  const AirItem **glob = airGet(a, (c->base + shift) * sizeof *glob);
  uint8_t *names = airGet(a, c->strtab->nblob + 64);
  AirItem *all = airGet(a, (c->mod->nin + add) * sizeof *all);
  if (a->bad) return 0;
  memcpy(names, c->strtab->blob, c->strtab->nblob); c->strtab->blob = names;
  memcpy(glob, c->glob, old * sizeof *glob);
  memcpy(v, c->v, old * sizeof *v);
  memcpy(v + old + add, c->v + old, (c->base - old) * sizeof *v);
  memcpy(v + c->base + shift, c->v + c->base, (c->nv - c->base) * sizeof *v);
  for (uint32_t i = 0; i < m.nnote; i++) {
    AirItem *r = m.note[i];
    if (r && r->id == 2 && r->op[1] >= old) r->op[1] += add;
  }
  limit->op[1] = c->base + add + 1;
  if (!ahAppend(c, k, 1, h->array) || !ahAppend(c, k, 3, 0) || !ahAppend(c, k, 1, word) || !ahAppend(c, k, 4, 96 * 2)) return 0;
  c->glob[0]->op[4] += add;
  const char *name[] = {"tg", "air.wg.barrier", "air.simd_or.u.i32"};
  for (uint32_t j = 0; j < add && !c->bad; j++) v[old + j] = (ACutVal){.type = ahPtr(c, types[j], j ? 0 : 3), .def = -1};
  if (c->bad) return 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < c->mod->nin; i++) {
    AirItem *r = &c->mod->in[i];
    if (r == k) for (uint32_t j = 0; j < add; j++) {
      uint32_t len = (uint32_t)strlen(name[j]), off = c->strtab->nblob;
      memcpy(names + off, name[j], len); c->strtab->nblob += len;
      uint64_t tg[] = {off,len,h->array,14,c->base + add + 1,3,3,0,0,0,1,0,0,0,0,1,len,0};
      const AirItem *vote = c->glob[h->any];
      AirItem item = j ? aCutRec(c, 8, vote->op, vote->n) : aCutRec(c, 7, tg, 18);
      if (c->bad) return 0;
      item.op[0] = off; item.op[1] = len; item.op[2] = types[j];
      if (j) item.op[19] = len;
      all[n] = item; glob[old + j] = &all[n++];
    }
    all[n++] = *r;
  }
  if (c->bad) return 0;
  c->mod->in = all; c->mod->room = c->mod->nin = n;
  c->body = aCutIn(c->mod, AIR_B_FUNC); c->types = aCutIn(c->mod, AIR_B_TYPE);
  for (uint32_t i = 0; i < c->types->nin; i++) if (c->types->in[i].kind == AIR_REC && c->types->in[i].id == 1) c->types->in[i].op[0] = c->nty;
  for (uint32_t i = c->base + 8; i < c->nv && c->v[i].isconst; i++) {
    const AirItem *r = c->v[i].c;
    if (r->id == 7) for (uint32_t j = 0; j < r->n; j++) {
      if (r->op[j] >= i) return 0;
      if (r->op[j] >= old) r->op[j] += r->op[j] >= c->base ? shift : add;
    }
  }
  for (uint32_t b = 0; b < c->nb; b++) for (uint32_t i = 0; i < c->b[b].n; i++) {
    ACutIns *q = c->b[b].in[i]; if (q->def != AH_NONE) q->def += shift;
    for (uint32_t j = 0; j < q->nt; j++) if (ahRef(q->t[j]) && q->t[j].v >= old) q->t[j].v += q->t[j].v >= c->base ? shift : add;
  }
  c->v = v; c->nv += shift; c->vroom = room; c->base += shift; c->nglob += add; c->glob = glob;
  // The optional symbol table contains offsets into the old module.
  uint32_t o = 0;
  for (uint32_t i = 0; i < a->top.nin; i++) if (a->top.in[i].kind != AIR_BLOCK || a->top.in[i].id != 25) a->top.in[o++] = a->top.in[i];
  a->top.nin = o;
  return 1;
}
static int ahEdges(AH *h, uint32_t b, uint32_t yes, uint32_t no) {
  ACutIns *q = ahEnd(h, b);
  return q->code == 11 && q->nt == (no == AH_NONE ? 1u : 3u) && ahArg(q, 0) == yes && ahArg(q, 1) == no;
}
static uint32_t ahCond(AH *h, uint32_t b) { return ahArg(ahEnd(h, b), 2); }
static uint32_t ahVote(AH *h, uint32_t b) {
  uint32_t v = ahCond(h, b);
  return v < h->nv && ahCall(h->def[v], h->any) ? ahArg(h->def[v], 4) : AH_NONE;
}
static int ahRegion(AH *h, uint32_t b, uint32_t end, uint8_t part) {
  if (h->region[b]) return h->region[b] == part;
  h->region[b] = part;
  if (b == end) return 1;
  ACutIns *q = ahEnd(h, b);
  if (q->code != 11 && q->code != 12) return 0;
  for (uint32_t j = 0; j < q->nt; j++) if (q->t[j].k == ACT_BB && !ahRegion(h, ahArg(q, j), end, part)) return 0;
  return 1;
}
// The directions are three checked buffer reads. Their offsets identify X, Y and Z.
static int ahDirection(AH *h, uint32_t v) {
  ACut *c = &h->c;
  for (int i = 0; i < 8 && v < h->nv; i++) {
    ACutIns *q = h->def[v]; if (!q) break;
    if (q->code == 43) {
      for (int j = 0; j < 3; j++) if (ahIs(c, ahArg(q, 3), 1184 + 4 * j)) return j;
      break;
    }
    if (q->code != 3 && q->code != 29 && q->code != 20) break;
    v = ahArg(q, 0);
  }
  return -1;
}
static int ahMatch(AH *h) {
  ACut *c = &h->c; ACutBlock *p = c->b;
  h->nb = c->nb; h->nv = c->nv;
  h->def = airGet(c->a, h->nv * sizeof *h->def); if (!h->def) return 0;
  for (uint32_t b = 0; b < h->nb; b++) for (uint32_t i = 0; i < p[b].n; i++) {
    ACutIns *q = p[b].in[i]; if (q->def != AH_NONE) h->def[q->def] = q;
  }
  while (h->cut < p->n) {
    ACutIns *q = p->in[h->cut];
    if (q->code == 43 && aCutTy(c, c->v[ahArg(q, 2)].type)->op[1] == 1) break;
    if (q->code != 43 && q->code != 20 && q->code != 3) return 0;
    h->cut++;
  }
  if (!h->cut || h->cut >= p->n) return 0;
  // Find the light loop by the zero-based induction and the cast that begins its distance.
  for (uint32_t b = 1; b < h->nb; b++) {
    if (ahPhis(p + b) != 13) continue;
    ACutIns *q = p[b].in[13], *idx = p[b].in[0];
    if (q->code != 3 || ahArg(q, 2) != 6 || ahArg(q, 0) != idx->def || !ahIs(c, ahArg(idx, 1), 0)) continue;
    if (h->light) return 0;
    h->light = b; h->idx = idx->def; h->init = ahArg(idx, 2); h->latch = ahArg(idx, 4);
  }
  if (!h->light || !ahEdges(h, h->init, h->light, AH_NONE) || !ahEdges(h, h->latch, h->light, AH_NONE)) return 0;
  ACutIns **ph = p[h->light].in;
  h->live = ph[1]->def;
  uint32_t start = ahFrom(ph[1], h->init), inc = ahFrom(ph[0], h->latch);
  ACutIns *step = h->def[inc], *mask = h->def[start];
  if (step->code != 2 || ahArg(step, 2) != 0 || ahArg(step, 0) != h->idx || !ahIs(c, ahArg(step, 1), 1) || mask->code != 2 || ahArg(mask, 2) != 10) return 0;
  h->check = c->v[inc].def; h->count = c->v[start].def; h->density = ahArg(mask, 0);
  h->n = ahArg(h->def[ahArg(mask, 1)], 0); h->raw = ahArg(h->def[h->n], 0);
  if (h->def[h->n]->code != 29 || ahArg(h->def[h->n], 2) != h->density || ahVote(h, h->count) != start) return 0;
  h->exit = ahArg(ahEnd(h, h->count), 1); h->late = ahArg(ahEnd(h, h->exit), 0);
  for (uint32_t b = 0; b < h->nb; b++) {
    if (ahEdges(h, b, h->count, h->late)) h->before = b;
    if (ahEdges(h, b, h->check, h->exit)) h->last = b;
  }
  if (!h->before || h->last != h->light + 11 || !ahEdges(h, h->count, h->init, h->exit) ||
      !ahEdges(h, h->check, h->latch, h->exit) || ahVote(h, h->before) != h->density || ahPhis(p + h->exit) != 10) return 0;
  h->voted = ahCond(h, h->before);
  ACutIns *density = h->def[h->density], *test = h->def[ahArg(density, 1)], *cast = h->def[ahArg(test, 0)];
  if (density->code != 2 || ahArg(density, 2) != 10 || test->code != 28 || ahArg(test, 2) != 2 || cast->code != 3) return 0;
  h->densityBlock = c->v[ahArg(cast, 0)].def;
  ACutIns *march = h->def[ahArg(density, 0)];
  if (march->code != 16 || march->nt != 5 || h->def[ahArg(cast, 0)]->code != 16) return 0;
  h->march = c->v[march->def].def; h->initial = ahArg(march, 2); h->back = ahArg(march, 4);
  h->gate = c->v[ahArg(march, 1)].def; h->out = ahArg(ahEnd(h, h->gate), 1);
  for (uint32_t b = 0; b < h->nb; b++) if (ahArg(ahEnd(h, b), 0) == h->back && ahEnd(h, b)->code == 11) {
    if (ahVote(h, b) != ahArg(h->def[ahArg(march, 3)], 1)) return 0;
    h->done = ahArg(ahEnd(h, b), 1);
  }
  if (!h->done || ahVote(h, h->gate) != ahArg(march, 1) || !ahEdges(h, h->initial, h->march, AH_NONE) ||
      !ahEdges(h, h->back, h->march, AH_NONE) || !ahEdges(h, h->done, h->out, AH_NONE) || !ahPhis(p + h->out)) return 0;
  // General formats have an extra switch between the entry vote and the preheader.
  if (!ahRegion(h, 0, h->gate, 1) || !ahRegion(h, ahArg(ahEnd(h, h->gate), 0), h->initial, 2) ||
      !ahRegion(h, h->march, h->densityBlock, 3)) return 0;
  ACutIns *d = ahEnd(h, h->densityBlock);
  for (uint32_t i = 0; i < d->nt; i++) if (d->t[i].k == ACT_BB && !ahRegion(h, ahArg(d, i), h->before, 4)) return 0;
  if (h->region[h->before] != 4 || h->region[c->v[h->voted].def] != 4) return 0;

  ACutBlock *f = p + h->last;
  uint32_t i = ahPhis(f);
  h->prev = ahArg(f->in[i], 0); h->dist = ahArg(f->in[i + 1], 0);
  if (h->prev != ph[8]->def || c->v[h->dist].def != (int)h->light || ahArg(f->in[i + 1], 1) != f->in[i]->def) return 0;
  uint32_t fma = ahFind(c, "air.fma.f32"), exp = ahFind(c, "air.fast_exp2.f32"), tex = ahFind(c, "air.sample_texture_2d.v4f32");
  for (i = 13; i < p[h->light].n; i++) {
    ACutIns *q = ph[i];
    if (!ahCall(q, fma) || ahArg(q, q->nt - 2) != h->dist) continue;
    int axis = ahDirection(h, ahArg(q, q->nt - 3)); if (axis < 0 || h->xyz[axis]) return 0;
    uint32_t v = ahArg(h->def[ahArg(q, q->nt - 1)], 0);
    if (v >= h->nv || c->v[v].def != (int)h->march || h->def[v]->code != 29 || ahArg(h->def[v], 2) != march->def) return 0;
    h->xyz[axis] = v;
  }
  for (i = 0; i < f->n && !ahCall(f->in[i], exp); i++) {}
  for (uint32_t j = 0; j < 3; j++) {
    if (!h->xyz[j] || i + 2 >= f->n || !ahCall(f->in[i], exp)) return 0;
    h->factorIn[j] = h->exp[j] = f->in[i++]->def;
    h->factorEnd = i;
    if (f->in[i]->code == 3) {
      ACutIns *s = f->in[i + 1];
      if (s->code != 29 || ahArg(s, 2) != h->live || ahArg(s, 0) != f->in[i]->def || ahArg(f->in[i], 0) != h->exp[j]) return 0;
      h->factorIn[j] = s->def; i += 2;
    }
    h->product[j] = ahFrom(ph[j + 9], h->latch);
    if (ahFrom(p[h->exit].in[j], h->last) != h->product[j] || ahFrom(p[h->exit].in[j], h->check) != h->product[j]) return 0;
  }
  h->foldAt = i;
  for (i = 0; i + 1 < p[h->late].n; i++) if (ahCall(p[h->late].in[i], tex)) {
    if (h->sample) return 0;
    h->sample = p[h->late].in[i]->def; h->rgb = p[h->late].in[i + 1]->def;
  }
  return h->sample && h->def[h->rgb]->code == 26 && ahArg(h->def[h->rgb], 0) == h->sample;
}

// Build instructions with absolute references. aCutWrite numbers the blocks and values at the end.
static uint32_t ahConst(AH *h, uint32_t t, uint32_t bits, int undef) {
  ACut *c = &h->c;
  if (c->bad) return 0;
  uint32_t code = undef ? 3 : bits ? 4 : 2;
  uint64_t value = t == h->i1 && bits ? 3 : (uint64_t)bits * 2;
  for (uint32_t i = c->nglob; i < c->nv; i++) {
    const AirItem *r = c->v[i].c;
    if (r && c->v[i].type == t && r->id == code && (code != 4 || r->op[0] == value)) return i;
  }
  AirItem *r = airGet(c->a, sizeof *r); if (!r || t == AH_NONE) { c->bad = 1; return 0; }
  *r = aCutRec(c, code, &value, code == 4);
  uint32_t v = aCutVal(c, t); if (c->bad) return 0;
  c->v[v].isconst = 1; c->v[v].c = r; c->v[v].ctype = t;
  return v;
}
static uint32_t ahC(AH *h, uint32_t n) { return ahConst(h, h->i32, n, 0); }
static uint32_t ahUndef(AH *h, uint32_t t) { return ahConst(h, t, 0, 1); }
static void ahPush(AH *h, uint32_t b, ACutIns *q) {
  if (!h->c.bad) aCutPush(&h->c, &h->c.b[b], q);
}
static uint32_t ahIns(AH *h, uint32_t b, uint32_t code, uint32_t type, const char *fmt, const uint32_t *v) {
  ACut *c = &h->c; uint32_t n = (uint32_t)strlen(fmt);
  ACutIns *q = aCutNew(c, code, n); if (c->bad) return 0;
  for (uint32_t i = 0; i < n; i++) {
    uint8_t k = fmt[i] == 'b' ? ACT_BB : fmt[i] == 't' ? ACT_VALT : fmt[i] == 'v' ? ACT_VAL : ACT_LIT;
    ACUT_T(q, v[i], k);
  }
  if (type != AH_NONE) q->def = aCutVal(c, type);
  ahPush(h, b, q); return q->def;
}
#define AH_INS(h,b,op,t,fmt,...) ahIns(h,b,op,t,fmt,(uint32_t[]){__VA_ARGS__})
static uint32_t ahBin(AH *h, uint32_t b, uint32_t op, uint32_t x, uint32_t y) { return AH_INS(h,b,2,h->i32,"tvl",x,y,op); }
static uint32_t ahCmp(AH *h, uint32_t b, uint32_t op, uint32_t x, uint32_t y) { return AH_INS(h,b,28,h->i1,"tvl",x,y,op); }
static uint32_t ahCast(AH *h, uint32_t b, uint32_t x, uint32_t t) { return AH_INS(h,b,3,t,"tll",x,t,11); }
static uint32_t ahSelect(AH *h, uint32_t b, uint32_t cond, uint32_t x, uint32_t y) { return AH_INS(h,b,29,h->i32,"tvt",x,y,cond); }
static uint32_t ahSimd(AH *h, uint32_t b, uint32_t fn, uint32_t x) {
  return AH_INS(h,b,34,fn == h->any ? h->i1 : h->i32,"llltv",0,32768,(uint32_t)h->c.glob[fn]->op[2],fn,x);
}
static void ahBarrier(AH *h, uint32_t b) {
  AH_INS(h,b,34,AH_NONE,"llltvv",0,32768,(uint32_t)h->c.glob[h->barrier]->op[2],h->barrier,h->two,h->one);
}
static void ahJump(AH *h, uint32_t b, uint32_t to) { AH_INS(h,b,11,AH_NONE,"b",to); }
static void ahBranch(AH *h, uint32_t b, uint32_t cond, uint32_t yes, uint32_t no) { AH_INS(h,b,11,AH_NONE,"bbv",yes,no,cond); }
static uint32_t ahAddr(AH *h, uint32_t b, uint32_t base, uint32_t offset) {
  uint32_t i = offset ? ahBin(h, b, 0, base, ahC(h, offset)) : base;
  return AH_INS(h,b,43,h->ptr,"llttt",1,h->array,h->tg,h->zero,i);
}
static void ahStore(AH *h, uint32_t b, uint32_t addr, uint32_t value) { AH_INS(h,b,44,AH_NONE,"ttll",addr,value,3,1); }
static uint32_t ahLoad(AH *h, uint32_t b, uint32_t addr) { return AH_INS(h,b,20,h->i32,"tlll",addr,h->i32,3,1); }
static ACutIns *ahPhi(AH *h, uint32_t v, uint32_t n, const uint32_t *pairs) {
  ACut *c = &h->c;
  ACutIns *q = aCutNew(c, 16, n + 1); if (c->bad) return NULL;
  q->def = v; ACUT_T(q, c->v[v].type, ACT_LIT);
  for (uint32_t i = 0; i < n; i++) ACUT_T(q, pairs[i], i & 1 ? ACT_BB : ACT_PHI);
  return q;
}
#define AH_PHI(h,v,...) ahPhi(h,v,sizeof((uint32_t[]){__VA_ARGS__})/4,(uint32_t[]){__VA_ARGS__})
static uint32_t *ahMap(AH *h) {
  uint32_t *map = airGet(h->c.a, h->nv * 4u);
  if (!map) return NULL;
  for (uint32_t i = 0; i < h->nv; i++) map[i] = i;
  return map;
}
static void ahCopy(AH *h, uint32_t b, const ACutIns *q, uint32_t *map, const uint32_t *blocks) {
  ACut *c = &h->c;
  ACutIns *r = aCutNew(c, q->code, q->nt); if (c->bad) return;
  if (q->def != AH_NONE) {
    if (map[q->def] == q->def) map[q->def] = aCutVal(c, c->v[q->def].type);
    r->def = map[q->def];
  }
  for (uint32_t i = 0; i < q->nt; i++) {
    ACutTok t = q->t[i];
    if (ahRef(t)) t.v = map[t.v];
    else if (t.k == ACT_BB && blocks) t.v = blocks[t.v];
    r->t[r->nt++] = t;
  }
  ahPush(h, b, r);
}
// Copy just the dependencies of a helper input, stopping at the common descriptor loads and the job.
static int ahSlice(AH *h, uint32_t b, uint32_t x, uint32_t *map, unsigned depth) {
  if (map[x] != x || !h->def[x] || h->def[x]->was < h->cut) return 1;
  ACutIns *q = h->def[x];
  if (depth > 64 || q->code == 16 || (x != h->sample && x != h->rgb && q->code != 43 && !aCutPure(&h->c, q))) return 0;
  for (uint32_t i = 0; i < q->nt; i++) if (ahRef(q->t[i]) && !ahSlice(h, b, ahArg(q, i), map, depth + 1)) return 0;
  ahCopy(h, b, q, map, NULL); return !h->c.bad;
}
static int ahSide(AH *h) {
  ACut *c = &h->c;
  uint32_t *map = ahMap(h); if (!map) return 0;
  for (int i = 0; i < 3; i++) map[h->xyz[i]] = h->job[i];
  if (!ahSlice(h, h->side, h->rgb, map, 0)) return 0;
  uint32_t bits = ahCast(h, h->side, map[h->rgb], h->vec);
  ACutBlock *p = c->b + h->late, old = *p; *p = (ACutBlock){0};
  uint32_t vec = ahUndef(h, h->vec);
  for (uint32_t i = 0; i < old.n; i++) {
    ACutIns *q = old.in[i];
    if (q->def == h->sample) continue;
    if (q->def != h->rgb) { ahPush(h, h->late, q); continue; }
    for (uint32_t j = 0; j < 3; j++) {
      uint32_t index = ahConst(h, h->i64, j, 0), offset = 928 + j * 32;
      uint32_t word = AH_INS(h,h->side,6,h->i32,"tt",bits,index);
      ahStore(h, h->side, ahAddr(h, h->side, h->lane, offset), word);
      uint32_t in = ahLoad(h, h->late, ahAddr(h, h->late, h->lane, offset));
      vec = AH_INS(h,h->late,7,h->vec,"tvt",vec,in,index);
    }
    if (c->bad) return 0;
    q->code = 3; q->ab = 3; q->nt = 3; q->t = airGet(c->a, 3 * sizeof *q->t); if (!q->t) return 0;
    q->t[0] = (ACutTok){vec, ACT_VALT}; q->t[1] = (ACutTok){c->v[q->def].type, ACT_LIT}; q->t[2] = (ACutTok){11, ACT_LIT};
    ahPush(h, h->late, q);
  }
  ahJump(h, h->side, h->work);
  return !c->bad;
}
static uint32_t ahBase(AH *h, uint32_t b, uint32_t index) {
  uint32_t mul = ahBin(h, b, 2, index, ahC(h, 96));
  return ahBin(h, b, 0, mul, h->lane);
}
static int ahFactors(AH *h) {
  ACut *c = &h->c;
  uint32_t *map = ahMap(h), blocks[AH_LIMIT] = {0}; if (!map) return 0;
  for (uint32_t i = 0; i < 4; i++) h->job[i] = ahLoad(h, h->receive, ahAddr(h, h->receive, h->lane, 32 + i * 32));
  uint32_t odd = ahCmp(h, h->receive, 32, h->role, h->two);
  uint32_t present = ahCmp(h, h->receive, 33, h->command, h->zero);
  uint32_t run = AH_INS(h,h->receive,2,h->i1,"tvl",odd,present,10);
  ahBranch(h, h->receive, run, h->side, h->work);
  if (c->bad || !ahSide(h)) return 0;
  ahBranch(h, h->work, h->go, h->begin, h->idle);
  uint32_t first = ahBin(h, h->begin, 1, h->role, h->one);
  uint32_t index = aCutVal(c, h->i32);
  ACutIns *counter = AH_PHI(h,index,first,h->begin,h->zero,h->send);
  ahPush(h, h->loop, counter);
  uint32_t live = ahCmp(h, h->loop, 40, index, h->job[3]);
  map[h->live] = live; map[h->n] = ahSelect(h, h->loop, live, h->job[3], h->one);
  for (int i = 0; i < 3; i++) map[h->xyz[i]] = h->job[i];
  ACutIns **head = c->b[h->light].in;
  for (int i = 2; i <= 7; i++) map[head[i]->def] = h->zero;
  // The previous distance has exactly the same arithmetic, with index reduced by one.
  map[h->idx] = ahBin(h, h->loop, 1, index, h->one);
  uint32_t bits = ahArg(c->b[h->latch].in[1], 0);
  if (bits >= h->nv || ahArg(h->def[bits], 0) != h->dist || !ahSlice(h, h->loop, bits, map, 0)) return 0;
  uint32_t zero = ahCmp(h, h->loop, 32, index, h->zero);
  map[h->prev] = ahSelect(h, h->loop, zero, h->zero, map[bits]);
  map[h->idx] = index;
  for (uint32_t b = h->light; b <= h->last; b++) {
    blocks[b] = h->factor[b - h->light];
    ACutBlock *p = c->b + b;
    for (uint32_t i = b == h->light ? 13 : 0; i < (b == h->last ? h->factorEnd : p->n); i++) {
      ACutIns *q = p->in[i];
      if (q->def != AH_NONE) map[q->def] = aCutVal(c, c->v[q->def].type);
      if (c->bad) return 0;
    }
  }
  ahJump(h, h->loop, blocks[h->light]);
  for (uint32_t b = h->light; b <= h->last; b++) {
    ACutBlock *p = c->b + b;
    for (uint32_t i = b == h->light ? 13 : 0; i < (b == h->last ? h->factorEnd : p->n); i++) {
      ACutIns *q = p->in[i];
      for (uint32_t j = 0; j < q->nt; j++) if (ahRef(q->t[j]) && !ahSlice(h, h->begin, ahArg(q, j), map, 0)) return 0;
      ahCopy(h, blocks[b], q, map, blocks);
    }
  }
  ahJump(h, h->begin, h->loop); ahJump(h, blocks[h->last], h->send);
  uint32_t base = ahBase(h, h->send, index);
  for (uint32_t i = 0; i < 3; i++) {
    uint32_t bits = ahCast(h, h->send, map[h->exp[i]], h->i32);
    uint32_t word = ahSelect(h, h->send, live, bits, ahC(h, 1065353216));
    ahStore(h, h->send, ahAddr(h, h->send, base, 160 + i * 32), word);
  }
  uint32_t next = ahBin(h, h->send, 0, index, h->two);
  if (c->bad) return 0;
  counter->t[3].v = next;
  uint32_t more = ahCmp(h, h->send, 36, next, h->eight);
  ahBranch(h, h->send, more, h->loop, h->idle); ahJump(h, h->idle, h->finish);
  return !c->bad;
}
// Keep both termination votes and every multiply and zero test in their original order.
static int ahFold(AH *h) {
  ACut *c = &h->c;
  uint32_t *map = ahMap(h), blocks[AH_LIMIT]; if (!map) return 0;
  for (uint32_t b = 0; b < h->nb; b++) blocks[b] = b;
  const uint32_t orig[] = {h->light, h->last, h->check, h->latch};
  for (uint32_t j = 0; j < 4; j++) blocks[orig[j]] = h->fold[j];
  ACutBlock *p = c->b;
  // The header needs the index, live masks and products. Skip the scratch and distance phis.
  const uint32_t part[] = {0, 0, 1, 2, 3}, from[] = {0, 9, h->foldAt, 0, 0}, to[] = {2, 13, p[h->last].n, p[h->check].n, 1};
  for (uint32_t j = 0; j < 5; j++) for (uint32_t i = from[j]; i < to[j]; i++) {
    ACutIns *q = p[orig[part[j]]].in[i];
    if (q->def != AH_NONE) map[q->def] = aCutVal(c, c->v[q->def].type);
    if (c->bad) return 0;
  }
  uint32_t f = h->fold[1], base = ahBase(h, f, map[h->idx]);
  for (uint32_t i = 0; i < 3; i++) {
    uint32_t word = ahLoad(h, f, ahAddr(h, f, base, 160 + 32 * i));
    uint32_t v = h->factorIn[i];
    map[v] = v == h->exp[i] ? ahCast(h, f, word, c->v[v].type) : word;
  }
  if (c->bad) return 0;
  for (uint32_t j = 0; j < 5; j++) for (uint32_t i = from[j]; i < to[j]; i++)
    ahCopy(h, h->fold[part[j]], p[orig[part[j]]].in[i], map, blocks);
  ahJump(h, h->fold[0], f); ahJump(h, h->fold[3], h->fold[0]);
  p[h->init].n--; ahBranch(h, h->init, h->go, h->fold[0], h->light);
  // Five scratch words are used only for lanes without density. The last two circulate
  // through masked selects. A live lane overwrites them before they can affect a result.
  for (uint32_t i = 0; i < 10; i++) {
    ACutIns *q = p[h->exit].in[i];
    uint32_t seed = ahFrom(q, h->count), value = ahFrom(q, h->last), folded = i < 3 ? map[h->product[i]] : seed;
    p[h->exit].in[i] = AH_PHI(h,q->def,seed,h->count,value,h->last,value,h->check,folded,f,folded,h->fold[2]);
  }
  return !c->bad;
}
static void ahTail(AH *h, uint32_t from, uint32_t at, uint32_t to) {
  ACutBlock *p = h->c.b + from;
  for (uint32_t i = at; i < p->n; i++) ahPush(h, to, p->in[i]);
  p->n = at;
}
static int ahSetup(AH *h) {
  ACut *c = &h->c; ACutBlock *p = c->b;
  h->zero = ahC(h, 0); h->one = ahC(h, 1); h->two = ahC(h, 2); h->three = ahC(h, 3); h->eight = ahC(h, 8);
  uint32_t yes = ahConst(h, h->i1, 1, 0), no = ahConst(h, h->i1, 0, 0);
  ACutBlock entry = *p; *p = (ACutBlock){0};
  h->role = ahBin(h, 0, 8, c->base, ahC(h, 5));
  h->lane = ahBin(h, 0, 10, c->base, ahC(h, 31));
  h->owner = ahCmp(h, 0, 32, h->role, h->zero);
  for (uint32_t i = 0; i < entry.n; i++) ahPush(h, i < h->cut ? 0 : h->setup, entry.in[i]);
  h->region[0] = 0; h->region[h->setup] = 1; h->region[h->middle] = 4;
  if (c->bad) return 0;
  for (uint32_t b = 1; b < c->nb; b++) for (uint32_t i = 0; i < p[b].n; i++) {
    ACutIns *q = p[b].in[i];
    for (uint32_t j = 0; j < q->nt; j++) {
      ACutTok *t = q->t + j;
      if (ahRef(*t) && t->v == c->base) t->v = h->lane;
      if (q->code == 16 && t->k == ACT_BB) {
        if (!t->v) t->v = h->setup;
        else if (t->v == h->densityBlock) t->v = h->middle;
        else if (t->v == h->before) t->v = h->post;
      }
    }
  }
  ahEnd(h, h->gate)->t[1].v = h->ready;
  ahEnd(h, h->initial)->t[0].v = h->ready;
  ahEnd(h, h->back)->t[0].v = h->outer;
  ahEnd(h, h->done)->t[0].v = h->outer;
  uint32_t firstStop = aCutVal(c, h->i1), stopped = aCutVal(c, h->i1);
  ahPush(h, h->ready, AH_PHI(h,firstStop,no,0,yes,h->gate,no,h->initial));
  ahJump(h, h->ready, h->outer);
  ahPush(h, h->outer, AH_PHI(h,stopped,firstStop,h->ready,no,h->back,yes,h->done,yes,h->finish));
  for (int exit = 0; exit < 2; exit++) {
    ACutBlock *b = p + (exit ? h->out : h->march); uint32_t n = ahPhis(b);
    for (uint32_t i = 0; i < n; i++) {
      ACutIns *q = b->in[i]; uint32_t x = q->def, u = ahUndef(h, ahArg(q, 0));
      uint32_t init = ahFrom(q, exit ? h->gate : h->initial), step = ahFrom(q, exit ? h->done : h->back);
      if (init == AH_NONE || step == AH_NONE) return 0;
      ahPush(h, h->outer, AH_PHI(h,x,init,h->ready,exit ? u : step,h->back,exit ? step : u,h->done,exit ? x : u,h->finish));
    }
    memmove(b->in, b->in + n, (b->n - n) * sizeof *b->in); b->n -= n;
  }
  ahBranch(h, h->outer, h->owner, h->decide, h->publish);
  ahBranch(h, h->decide, stopped, h->stop, h->march);
  return !c->bad;
}
// Parked owners keep their exit values and publish zero. All paths meet at A,
// even on an empty tile. Only lane zero writes the gate. Everyone reads it after A
// and either leaves together or reaches B before the next command can be written.
// Words 0..31 hold commands, 32..159 hold XYZ and count, 160..927 hold
// eight RGB factors, 928..1023 hold the extra texture sample and 1024 is the gate.
static int ahGate(AH *h) {
  ACut *c = &h->c; ACutBlock *p = c->b;
  uint32_t d = h->densityBlock, a = h->wait, b = h->finish;
  ahTail(h, d, ahPhis(p + d), h->middle);
  uint32_t test = ahArg(h->def[h->density], 1), bits = ahArg(h->def[test], 0);
  const uint32_t move[] = {bits, test, h->density, h->voted};
  for (int j = 0; j < 4; j++) {
    ACutBlock *block = p + c->v[move[j]].def; uint32_t n = 0;
    for (uint32_t i = 0; i < block->n; i++) if (block->in[i]->def != move[j]) block->in[n++] = block->in[i];
    if (n + 1 != block->n) return 0;
    block->n = n; ahPush(h, d, h->def[move[j]]);
  }
  // Move the actual count computation, including the saturating conversion.
  ACutBlock *q = p + h->count; uint32_t n = 0;
  while (n < q->n && q->in[n]->def != h->raw) n++;
  if (n == q->n) return 0;
  for (uint32_t i = 0; i <= n; i++) ahPush(h, d, q->in[i]);
  q->n -= n + 1; memmove(q->in, q->in + n + 1, q->n * sizeof *q->in);
  uint32_t cmd = ahAddr(h, 0, h->lane, 0), gate = ahAddr(h, 0, ahC(h, 1024), 0);
  if (c->bad) return 0;
  ahBranch(h, 0, h->owner, h->setup, h->ready);
  uint32_t count = ahSelect(h, d, h->density, h->raw, h->zero), less = ahBin(h, d, 1, h->raw, h->one);
  uint32_t outside = ahCmp(h, d, 35, less, h->eight), no = ahConst(h, h->i1, 0, 0);
  uint32_t bad = AH_INS(h,d,29,h->i1,"tvt",outside,no,h->density);
  uint32_t exceptional = ahSimd(h, d, h->any, bad);
  uint32_t mode = ahSelect(h, d, exceptional, h->two, h->three);
  uint32_t value = ahSelect(h, d, h->voted, mode, h->one);
  ahStore(h, d, cmd, value); ahStore(h, h->stop, cmd, h->zero);
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t off = 32 + 32 * i;
    ahStore(h, d, ahAddr(h, d, h->lane, off), i == 3 ? count : h->xyz[i]);
    ahStore(h, h->stop, ahAddr(h, h->stop, h->lane, off), h->zero);
  }
  ahJump(h, d, h->publish); ahJump(h, h->stop, h->publish);
  ahBranch(h, h->publish, h->owner, h->vote, a);
  uint32_t v = h->vote, mine = ahLoad(h, v, cmd);
  uint32_t on = ahCmp(h, v, 33, mine, h->zero), work = ahCmp(h, v, 32, mine, h->three);
  uint32_t low = ahSelect(h, v, on, h->one, h->zero), high = ahSelect(h, v, work, h->two, h->zero);
  uint32_t all = ahSimd(h, v, h->join, ahBin(h, v, 11, low, high));
  ahBranch(h, v, ahCmp(h, v, 32, h->lane, h->zero), h->write, a);
  ahStore(h, h->write, gate, all); ahJump(h, h->write, a);
  ahBarrier(h, a);
  uint32_t shared = ahLoad(h, a, gate); h->command = ahLoad(h, a, cmd);
  uint32_t running = ahCmp(h, a, 33, shared, h->zero);
  h->go = ahCmp(h, a, 32, shared, h->three);
  uint32_t active = ahCmp(h, a, 33, h->command, h->zero);
  uint32_t marching = AH_INS(h,a,2,h->i1,"tvl",h->owner,active,10);
  ahBranch(h, a, running, h->split, h->leave);
  ahBranch(h, h->leave, h->owner, h->out, h->quit);
  ahIns(h, h->quit, 10, AH_NONE, "", NULL);
  ahBranch(h, h->split, h->owner, h->ownerTest, h->receive);
  ahBranch(h, h->ownerTest, active, h->middle, b);
  ahTail(h, h->before, p[h->before].n - 1, h->post);
  ahJump(h, h->before, b);
  ahBarrier(h, b); ahBranch(h, b, marching, h->post, h->outer);
  return !c->bad;
}
// Values that cross a new join need a phi. Only the original paths use the real value.
static int ahBridge(AH *h, uint8_t part, uint32_t join, uint32_t from, uint32_t skip, uint32_t other) {
  ACut *c = &h->c;
  uint8_t *where = airGet(c->a, c->nv); uint32_t *map = airGet(c->a, c->nv * 4u);
  if (!where || !map) return 0;
  uint32_t nv = c->nv;
  for (uint32_t b = 0; b < c->nb; b++) for (uint32_t i = 0; i < c->b[b].n; i++) {
    uint32_t v = c->b[b].in[i]->def;
    if (v != AH_NONE) where[v] = h->region[b];
  }
  ACutBlock old = c->b[join]; c->b[join] = (ACutBlock){0};
  for (uint32_t b = 0; b < c->nb; b++) {
    if (h->region[b] == part || (part == 1 && h->region[b] == 2)) continue;
    ACutBlock *p = b == join ? &old : c->b + b;
    for (uint32_t i = 0; i < p->n; i++) {
      ACutIns *q = p->in[i];
      for (uint32_t j = 0; j < q->nt; j++) if (ahRef(q->t[j])) {
        uint32_t v = ahArg(q, j);
        if (v >= nv) return 0;
        if (where[v] != part && !(part == 1 && where[v] == 2)) continue;
        if (!map[v]) {
          uint32_t t = c->v[v].type, u = ahUndef(h, t);
          map[v] = aCutVal(c, t);
          if (c->bad) return 0;
          ahPush(h, join, AH_PHI(h,map[v],v,from,u,skip,part == 1 && where[v] == 1 ? v : u,other));
        }
        q->t[j].v = map[v];
      }
    }
  }
  for (uint32_t i = 0; i < old.n; i++) ahPush(h, join, old.in[i]);
  return !c->bad;
}
static int ahBuild(AH *h) {
  ACut *c = &h->c;
  ACutBlock *p = airGet(c->a, AH_LIMIT * sizeof *p); if (!p) return 0;
  memcpy(p, c->b, c->nb * sizeof *p); c->b = p;
  uint32_t *extra[] = {&h->setup,&h->ready,&h->outer,&h->decide,&h->stop,&h->publish,&h->vote,&h->write,&h->wait,&h->leave,
    &h->quit,&h->split,&h->ownerTest,&h->middle,&h->post,&h->finish,&h->receive,&h->side,&h->work,&h->begin,&h->loop,&h->send,&h->idle};
  for (unsigned i = 0; i < sizeof extra / sizeof *extra; i++) *extra[i] = c->nb++;
  for (int i = 0; i < 12; i++) h->factor[i] = c->nb++;
  for (int i = 0; i < 4; i++) h->fold[i] = c->nb++;
  if (!ahSetup(h) || !ahGate(h) || !ahFactors(h) || !ahFold(h) ||
      !ahBridge(h, 1, h->ready, h->initial, 0, h->gate) ||
      !ahBridge(h, 3, h->publish, h->densityBlock, h->outer, h->stop) ||
      !ahBridge(h, 4, h->finish, h->before, h->idle, h->ownerTest) || !ahGraph(c)) return 0;
  // Keep ordinary definitions before their uses. Only loop phis need forward references.
  uint32_t id[AH_LIMIT], n = 0, args[8]; ACutBlock *order[AH_LIMIT];
  for (uint32_t i = 0; i < h->nb; i++) {
    id[n++] = i;
    if (!i) id[n++] = h->setup;
    if (i == h->initial) for (uint32_t b = h->ready; b <= h->stop; b++) id[n++] = b;
    if (i == h->densityBlock) for (uint32_t b = h->publish; b <= h->middle; b++) id[n++] = b;
    if (i == h->before) {
      for (uint32_t b = h->receive; b <= h->loop; b++) id[n++] = b;
      for (int j = 0; j < 12; j++) id[n++] = h->factor[j];
      id[n++] = h->send; id[n++] = h->idle; id[n++] = h->finish; id[n++] = h->post;
    }
    if (i == h->init) for (int j = 0; j < 4; j++) id[n++] = h->fold[j];
  }
  if (n != c->nb) return 0;
  for (uint32_t i = 0; i < n; i++) order[i] = p + id[i];
  for (uint32_t i = 0; i < 8; i++) args[i] = c->base + i;
  *c->body = aCutWrite(c, order, id, n, args, 8, AH_NONE, c->base, NULL);
  return !c->bad && !c->a->bad;
}
#undef AH_INS
#undef AH_PHI

static int airHelp(uint8_t **lib, size_t *size) {
  AH h = {.c = {.a = airRead(*lib, *size)}};
  ACut *c = &h.c; size_t bytes = 0; uint8_t *result = NULL;
  if (c->a && aCutLoad(c) && ahKnown(c) && ahModule(&h) && ahMatch(&h) && ahBuild(&h))
    result = airWrite(c->a, *lib, *size, &bytes);
  airFree(c->a);
  if (!result) return 0;
  free(*lib); *lib = result; *size = bytes; return 1;
}
