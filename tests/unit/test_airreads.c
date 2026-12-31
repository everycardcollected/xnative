// The program of test_airreads.py, CPU only. IN OUT KIND writes what airreads.h makes of a library (KIND 1: from our Metal text, 0: from the converter); it ends with 3 if that is the library itself.
// FOLDER compares a whole set: was/ against new/, leave/ must stay as it is, LIST.txt names them (runs/research/last-2ms/onepass/reads: 39 real libraries, too large for here).
#ifndef AIRREADS
#define AIRREADS "../../src/gpuc/compile/airreads.h"
#endif
#include AIRREADS

static uint8_t *file(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  if (!f || fseek(f, 0, SEEK_END) || ftell(f) < 0) { perror(path); exit(2); }
  *size = (size_t)ftell(f); rewind(f);
  uint8_t *p = malloc(*size + 1u);
  if (!p || fread(p, 1, *size, f) != *size || fclose(f)) exit(2);
  return p;
}
typedef struct {
  ACut c; AReads b;
  uint32_t body, fn, at, casts, left, ins, functions;
} Lib;

static int record(const AirItem *x, const AirItem *y) {
  return x && y && x->id == y->id && x->n == y->n && !memcmp(x->op, y->op, x->n * 8u);
}
// Type numbers move. Compare the full type, including the names of opaque types.
static int type(const ACut *a, uint64_t x, const ACut *b, uint64_t y, int depth) {
  if (x >= a->nty || y >= b->nty || depth > 20) return 0;
  const AirItem *p = a->ty[x], *q = b->ty[y];
  if (p->id != q->id || p->n != q->n) return 0;
  if ((p->id == 6u || p->id == 20u) && !record(p - 1, q - 1)) return 0;
  if (p->id == 8u) return p->op[1] == q->op[1] && type(a, p->op[0], b, q->op[0], depth + 1);
  if (p->id != 11u && p->id != 12u && p->id != 18u && p->id != 20u && p->id != 21u) return record(p, q);
  if (p->op[0] != q->op[0]) return 0;
  for (uint32_t i = 1; i < p->n; i++) if (!type(a, p->op[i], b, q->op[i], depth + 1)) return 0;
  return 1;
}
// Functions and globals by name, arguments and results by position, constants by their contents (also when nested).
static int value(const ACut *a, uint64_t x, const ACut *b, uint64_t y, int depth) {
  if (x >= a->nv || y >= b->nv || depth > 20) return 0;
  if (x < a->nglob || y < b->nglob) {
    if (x >= a->nglob || y >= b->nglob) return 0;
    const AirItem *p = a->glob[x], *q = b->glob[y];
    return p->id == q->id && type(a, p->op[2], b, q->op[2], 0) && p->op[1] == q->op[1] &&
      !memcmp(a->strtab->blob + p->op[0], b->strtab->blob + q->op[0], p->op[1]);
  }
  if (x >= a->nlocal || y >= b->nlocal) return x >= a->nlocal && y >= b->nlocal && x - a->nlocal == y - b->nlocal;
  const ACutVal *u = &a->v[x], *v = &b->v[y];
  if (!type(a, u->type, b, v->type, 0) || u->isconst != v->isconst) return 0;
  if (!u->isconst) return x - a->base == y - b->base;
  const AirItem *p = u->c, *q = v->c;
  if (p->id != q->id || p->n != q->n) return 0;
  for (uint32_t i = 0; i < p->n; i++) {
    const uint64_t l = p->op[i], r = q->op[i];
    if (p->id == 7u || (p->id == 11u && i == 2u) || (p->id == 20u && i && (i & 1u) != (p->n & 1u))) {
      if (!value(a, l, b, r, depth + 1)) return 0;
    } else if ((p->id == 11u && i == 1u) || p->id == 20u) {
      if (!type(a, l, b, r, 0)) return 0;
    } else if (l != r) return 0;
  }
  return 1;
}
static int isType(const ACutIns *q, uint32_t j) {
  switch (q->code) {
    case 3: case 20: case 43: return j == 1;
    case 12: case 16: return j == 0;
    case 19: return j < 2;
    case 34: return j == 2u + (q->t[1].v >> 17 & 1u);
    default: return 0;
  }
}
static int same(const ACut *a, const ACutIns *p, const ACut *b, const ACutIns *q) {
  if (p->code != q->code || p->nt != q->nt) return 0;
  for (uint32_t i = 0; i < p->nt; i++) {
    const ACutTok x = p->t[i], y = q->t[i];
    if (x.k != y.k) return 0;
    if (x.k == ACT_ABS || aCutIsVal(x.k)) {
      if (!value(a, x.v, b, y.v, 0)) return 0;
    } else if (isType(p, i)) {
      if (!type(a, x.v, b, y.v, 0)) return 0;
    } else if (x.v != y.v) return 0;
  }
  return 1;
}
static int body(Lib *l) {
  ACut *c = &l->c;
  while (l->fn < c->nglob && (c->glob[l->fn]->id != 8u || c->glob[l->fn]->op[4])) l->fn++;
  while (l->body < c->mod->nin) {
    AirItem *r = &c->mod->in[l->body++];
    if (r->kind != AIR_BLOCK || r->id != AIR_B_FUNC) continue;
    l->at = 0; l->functions++;
    if (l->fn == c->nglob || !arBody(c, &l->b, r, c->glob[l->fn++])) return -1;
    return 1;
  }
  return l->fn == c->nglob ? 0 : -1;
}
static ACutIns *next(Lib *l) {
  ACut *c = &l->c;
  while (l->at < c->body->nin) {
    ACutIns *q = l->b.ins[l->at++]; if (!q) continue;
    l->ins++;
    if (q->code == 20u) {
      const AirItem *t = aCutTy(c, aCutTypeOf(c, (uint32_t)q->t[0].v));
      if (t->id != 8u) exit(2);
      l->left += t->op[1] == 1u;
    }
    if (q->code == 3u && q->t[2].v == 12u) {
      const AirItem *from = aCutTy(c, aCutTypeOf(c, (uint32_t)q->t[0].v)), *to = aCutTy(c, (uint32_t)q->t[1].v);
      if (from->id == 8u && from->op[1] == 1u && to->id == 8u && to->op[1] == 2u && from->op[0] == to->op[0]) l->casts++;
    }
    return q;
  }
  return NULL;
}
static const AirItem *note(const AirItem *m, uint32_t *i) {
  while (m && *i < m->nin) {
    const AirItem *r = &m->in[(*i)++];
    if (r->kind == AIR_REC && r->id != 38u && r->id != 39u) return r;
  }
  return NULL;
}
static int notes(const ACut *a, const ACut *b, uint32_t id) {
  uint32_t i = 0, j = 0;
  for (;;) {
    const AirItem *p = note(aCutIn(a->body, id), &i), *q = note(aCutIn(b->body, id), &j);
    if (!p || !q) return p == q;
    if (id == AIR_B_META && p->id == 2u) {
      if (q->id != 2u || !type(a, p->op[0], b, q->op[0], 0) || !value(a, p->op[1], b, q->op[1], 0)) return 0;
    } else if (!record(p, q) || p->nblob != q->nblob || (p->nblob && memcmp(p->blob, q->blob, p->nblob))) return 0;
  }
}
// Plant faults in the decoded instructions, after counting. Only the operand comparison can catch the last two.
static int plant, caught;
static int compare(Lib *a, Lib *b) {
  if (!a->c.a || !b->c.a || !arModule(&a->c) || !arModule(&b->c)) return 0;
  for (;;) {
    const int f = body(a);
    if (f < 0 || f != body(b)) return 0;
    if (!f) return a->functions && a->ins && a->casts == b->casts && a->left == b->left;
    if (!value(&a->c, a->fn - 1u, &b->c, b->fn - 1u, 0) || a->c.nb != b->c.nb) return 0;
    uint32_t cast = ACUT_NONE;
    for (;;) {
      ACutIns *p = next(a), *q = next(b);
      if (!p && !q) break;
      if (plant && p && p->code == 3u && p->t[2].v == 12u) {
        cast = p->def;
        if (plant == 1) {   // the load is still through the old pointer, without the cast
          ACutTok ptr = p->t[0]; p = next(a);
          if (!p || p->code != 20u) exit(2);
          p->t[0] = ptr; caught = 1;
        }
      }
      if (plant == 2 && cast != ACUT_NONE && p && p->code == 34u) {
        const uint32_t k = 3u + (p->t[1].v >> 17 & 1u);
        const AirItem *fn = a->c.glob[p->t[k].v];
        if (fn->op[1] >= 23 && !memcmp(a->c.strtab->blob + fn->op[0], "air.atomic.global.load.", 23)) {
          p->t[k + 1u].v = cast; caught = 1;   // the atomic reads through a constant pointer too
        }
      }
      if (plant == 3 && p && p->code == 2u && p->t[0].v > a->c.nlocal) { p->t[0].v--; caught = 1; }
      if (!p || !q || !same(&a->c, p, &b->c, q)) {
        if (caught) return 0;
        printf("function %u instruction %u code %u vs %u ", a->functions, p ? p->was : 0, p ? p->code : 0, q ? q->code : 0);
        return 0;
      }
    }
    if (!notes(&a->c, &b->c, AIR_B_ATTACH) || !notes(&a->c, &b->c, AIR_B_META)) return 0;
  }
}
// Exercise the short container from airOnly, a volatile load, a local name and the order of uses.
static int special(const uint8_t *in, size_t size, uint32_t loads) {
  Lib a = {.c.a = airRead(in, size)}; ACut *c = &a.c;
  if (!c->a || !arModule(c) || body(&a) != 1) return 0;
  ACutIns *q; uint32_t id = 0;
  while ((q = next(&a))) if (q->code == 20u && aCutTy(c, c->v[q->t[0].v].type)->op[1] == 1u) {
    if (a.left == 1u) {
      AirItem *r = &c->body->in[a.at - 1u]; r->op[r->n - 1u] = 1;
    } else { id = q->def; break; }
  }
  if (!id) return 0;
  AirItem *sym = airAdd(c->a, c->body);
  *sym = (AirItem){.kind = AIR_BLOCK, .id = AIR_B_VST, .ab = 4};
  *airAdd(c->a, sym) = aCutRec(c, 1, (uint64_t[]){id, 'x'}, 2);
  AirItem *use = airAdd(c->a, c->body);
  *use = (AirItem){.kind = AIR_BLOCK, .id = AR_USELIST, .ab = 3};
  *airAdd(c->a, use) = aCutRec(c, 1, (uint64_t[]){1, 0, id}, 3);
  size_t n; uint8_t *p = airWrite(c->a, in, size, &n); const char *why;
  if (!p || airReads(&p, &n, 1, &why) != loads - 1u) return 0;
  Lib b = {.c.a = airRead(p, n)};
  if (!b.c.a || !arModule(&b.c) || body(&b) != 1) return 0;
  while (next(&b)) {}
  sym = aCutIn(b.c.body, AIR_B_VST); use = aCutIn(b.c.body, AR_USELIST);
  if (b.left != 1u || !sym || !use || sym->in[0].op[0] != id + 1u || use->in[0].op[2] != id + 1u) return 0;
  airFree(b.c.a); free(p);
  // A load without an or isn't a mark. A different atomic rules out the whole library.
  uint8_t *names = airGet(c->a, c->strtab->nblob);
  memcpy(names, c->strtab->blob, c->strtab->nblob); c->strtab->blob = names;
  uint8_t *mark = memmem(names, c->strtab->nblob, "air.atomic.global.or.u.", 23);
  if (!mark) return 0;
  for (int i = 0; i < 2; i++) {
    memcpy(mark + 18, i ? "nand." : "load.", 5);
    p = airWrite(c->a, in, size, &n); if (!p) return 0;
    size_t z = n; uint8_t *old = malloc(n); memcpy(old, p, n);
    if (airReads(&p, &n, 1, &why) || strcmp(why, i ? "device atomic or unknown call" : "no mark") || n != z || memcmp(old, p, n)) return 0;
    free(old); free(p);
  }
  airFree(c->a); return 1;
}
static int damage(const uint8_t *in, size_t size) {
  uint32_t rejected = 0, readable = 0, changed = 0;
  AirPlace w; if (!airFind(in, size, &w)) return 0;
  const size_t at = w.bits - 20u, len = airU64(in + 80);
  for (unsigned i = 0; i < 512; i++) {
    size_t n = i < 96 ? i : i < 128 ? size - (i - 95) : i < 160 ? at + (i - 128) * (len / 32) : size;
    uint8_t *x = malloc(n + 1u); memcpy(x, in, n);
    if (i >= 160) x[i < 192 ? (size_t)(w.hash - in) + i - 160 : at + (i * 2654435761u) % len] ^= 1u << (i & 7);
    const char *why; size_t z = n; uint8_t *p = malloc(n + 1u); memcpy(p, x, n);
    if (airReads(&p, &z, 1, &why) || !*why || n != z || memcmp(p, x, n)) exit(1);
    rejected++; free(p);
    if (i >= 448) {   // also get past the hash and exercise the parser
      CC_SHA256(x + at, (CC_LONG)len, x + (w.hash - in));
      Air *a = airRead(x, n); readable += a != NULL; airFree(a);
      p = malloc(n); memcpy(p, x, n);
      if (airReads(&p, &z, 1, &why)) {
        changed++; a = airRead(p, z); if (!a) exit(1); airFree(a);
        if (airReads(&p, &z, 1, &why) || strcmp(why, "no plain device load")) exit(1);
      } else if (!*why || n != z || memcmp(p, x, n)) exit(1);
      free(p);
    }
    free(x);
  }
  printf("%u damaged files refused. With the hash recomputed, %u trees read, %u results read back\n", rejected, readable, changed);
  return readable && changed;
}
int main(int argc, char **argv) {
  if (argc == 4) {
    size_t z; uint8_t *p = file(argv[1], &z); const char *why;
    uint32_t n = airReads(&p, &z, atoi(argv[3]), &why);
    FILE *f = fopen(argv[2], "wb");
    if (!f || fwrite(p, 1, z, f) != z || fclose(f)) { perror(argv[2]); free(p); return 2; }
    free(p); printf("%u loads %s\n", n, why); return n ? 0 : 3;
  }
  if (argc != 2) return 2;
  char line[256], id[17], set[16], path[1024];
  snprintf(path, sizeof path, "%s/LIST.txt", argv[1]); FILE *list = fopen(path, "r"); if (!list) return 2;
  unsigned bad = 0, count = 0, leave = 0, zero = 0, loads = 0, left = 0, funcs = 0, ins = 0;
  while (fgets(line, sizeof line, list)) {
    if (sscanf(line, "%16s %15s", id, set) != 2) return 2;
    const int skip = !strcmp(set, "leave");
    snprintf(path, sizeof path, "%s/%s/%s.metallib", argv[1], skip ? "leave" : "was", id);
    size_t z; uint8_t *p = file(path, &z); const size_t was = z; uint8_t *old = malloc(z); memcpy(old, p, z);
    const char *why; uint32_t n = airReads(&p, &z, !strstr(line, " conv "), &why);
    const int unchanged = !n && *why && z == was && !memcmp(p, old, z);
    if (skip) {
      printf("%s %s\n", id, why); leave++;
      if (!unchanged || !strstr(why, "store")) bad++;
    } else {
      snprintf(path, sizeof path, "%s/new/%s.metallib", argv[1], id);
      size_t m; uint8_t *ref = file(path, &m);
      Lib a = {.c.a = airRead(p, z)}, b = {.c.a = airRead(ref, m)};
      int empty = !strcmp(id, "29eba7d2d3e5e6d6") || !strcmp(id, "a3d12f42d167a40d") || !strcmp(id, "c7e9d4b5201f028a");
      if (!compare(&a, &b) || a.casts != n || a.left || (empty ? (!unchanged || strcmp(why, "no plain device load")) : !n)) {
        printf("FAIL %s %u vs %u, %u left, %s\n", id, n, b.casts, a.left, why); bad++;
      }
      if (!strcmp(id, "a037920cd5c4e8fc")) {
        for (plant = 1; plant <= 3; plant++) {
          Lib x = {.c.a = airRead(p, z)}, y = {.c.a = airRead(ref, m)}; caught = 0;
          if (compare(&x, &y) || !caught) { printf("missed fault %d\n", plant); bad++; }
          else printf("caught fault %d\n", plant);
          airFree(x.c.a); airFree(y.c.a);
        }
        plant = caught = 0;
        if (!special(old, was, n)) { puts("FAIL special cases"); bad++; }
        if (!damage(old, was)) bad++;
      }
      funcs += a.functions; ins += a.ins; count++; zero += !n; loads += n; left += a.left;
      airFree(a.c.a); airFree(b.c.a); free(ref);
    }
    free(old); free(p);
  }
  fclose(list);
  printf("%u libraries, %u functions, %u instructions, %u casts, %u device loads left, %u with no change, %u excluded, %u differences\n", count, funcs, ins, loads, left, zero, leave, bad);
  return bad || count != 39 || leave != 3 || zero != 3 || loads != 9476;
}
