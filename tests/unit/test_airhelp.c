// Run on a folder of converter libraries. No Metal device or tools.
#include "airhelp.h"
#include <math.h>

static const char *file;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s line %d failed %s\n", file, __LINE__, #expr); exit(1); } } while (0)

// Stop at the first barrier or return on each path. Every visited block must
// have a way to the expected stop, including those with an edge back into a loop.
static int paths(AH *h, uint32_t first, uint32_t stop) {
  uint8_t seen[AH_LIMIT] = {0}, good[AH_LIMIT] = {0};
  seen[first] = 1;
  int changed;
  do {
    changed = 0;
    for (uint32_t b = 0; b < h->c.nb; b++) if (seen[b] && !good[b]) {
      ACutIns *q = ahEnd(h, b);
      if (b == h->wait || b == h->finish || q->code == 10) {
        if ((q->code == 10 ? AH_NONE : b) != stop) return 0;
        good[b] = 1; changed = 1;
      } else for (uint32_t i = 0; i < q->nt; i++) if (q->t[i].k == ACT_BB) {
        uint32_t to = ahArg(q, i);
        if (!seen[to]) { seen[to] = 1; changed = 1; }
        if (good[to]) { good[b] = 1; changed = 1; }
      }
    }
  } while (changed);
  return !memcmp(seen, good, sizeof seen);
}
static int barriers(AH *h) {
  ACut *c = &h->c;
  uint32_t fn = ahFind(c, "air.wg.barrier"), sites[2], n = 0;
  for (uint32_t b = 0; b < c->nb; b++) for (uint32_t i = 0; i < c->b[b].n; i++) {
    ACutIns *q = c->b[b].in[i];
    if (ahCall(q, fn)) {
      if (n == 2 || i != ahPhis(c->b + b) || !ahIs(c, ahArg(q, 4), 2) || !ahIs(c, ahArg(q, 5), 1)) return 0;
      sites[n++] = b;
    }
  }
  if (n != 2) return 0;
  h->wait = sites[0]; h->finish = sites[1];
  ACutIns *a = ahEnd(h, h->wait), *b = ahEnd(h, h->finish);
  ACutBlock *p = c->b + h->wait;
  ACutIns *load = p->in[ahPhis(p) + 1], *cmp = p->in[ahPhis(p) + 3];
  if (a->nt != 3 || b->nt != 3 || load->code != 20 || ahArg(load, 3) != 1 || cmp->code != 28 ||
      ahArg(cmp, 0) != load->def || !ahIs(c, ahArg(cmp, 1), 0) || ahArg(cmp, 2) != 33 || ahArg(a, 2) != cmp->def) return 0;
  uint32_t gate = ahArg(load, 0), writers = 0;
  for (uint32_t j = 0; j < c->nb; j++) for (uint32_t i = 0; i < c->b[j].n; i++) {
    ACutIns *q = c->b[j].in[i];
    if (q->def == gate && (q->code != 43 || ahArg(q, 2) != ahFind(c, "tg") || !ahIs(c, ahArg(q, 4), 1024))) return 0;
    if (q->code == 44 && ahArg(q, 0) == gate) writers++;
  }
  return writers == 1 && paths(h, 0, h->wait) && paths(h, ahArg(a, 0), h->finish) && paths(h, ahArg(a, 1), AH_NONE) &&
         paths(h, ahArg(b, 0), h->wait) && paths(h, ahArg(b, 1), h->wait);
}

// Match the on-disk instructions to the ones we execute, including all flags and phi edges.
static void encoded(ACut *c, ACut *disk) {
  CHECK(c->nb == disk->nb);
  for (uint32_t b = 0; b < c->nb; b++) {
    ACutBlock *p = c->b + b, *r = disk->b + p->to;
    CHECK(p->n == r->n);
    for (uint32_t i = 0; i < p->n; i++) {
      ACutIns *q = p->in[i], *s = r->in[i];
      CHECK(q->code == s->code && q->nt == s->nt && (q->def == AH_NONE ? AH_NONE : c->v[q->def].to) == s->def);
      for (uint32_t j = 0; j < q->nt; j++) {
        ACutTok t = q->t[j];
        if (ahRef(t) && t.v >= c->base) t.v = c->v[t.v].to;
        if (t.k == ACT_BB) t.v = c->b[t.v].to;
        CHECK(t.k == s->t[j].k && t.v == s->t[j].v);
      }
    }
  }
}

static void faults(AH *h, AH *disk) {
  ACut *c = &disk->c;
  ACutBlock *p = c->b + disk->finish;
  uint32_t n = ahPhis(p), idle = h->c.b[h->idle].to;
  CHECK(n && idle != AH_NONE);
  ACutIns *phi = p->in[0];
  ACutTok save = phi->t[2];
  phi->t[2] = phi->t[4];
  CHECK(!ahGraph(c));
  phi->t[2] = save;
  ACutIns *use = ahEnd(disk, disk->wait);
  save = use->t[2];
  use->t[2].v = ahCond(disk, h->c.b[h->send].to);
  CHECK(!ahGraph(c));
  use->t[2] = save;
  CHECK(ahGraph(c));
  // Let helpers return without the second barrier. Repair the phis too,
  // so this is a valid graph and only the barrier check catches the fault.
  CHECK(ahEdges(disk, idle, disk->finish, AH_NONE));
  ahEnd(disk, idle)->t[0].v = h->c.b[h->quit].to;
  for (uint32_t i = 0; i < n; i++) {
    ACutIns *q = p->in[i];
    CHECK(ahArg(q, 4) == idle);
    q->t[3] = q->t[5]; q->t[4] = q->t[6]; q->nt -= 2;
  }
  CHECK(ahGraph(c) && !barriers(disk));
}

static void changed(ACut *c, uint8_t *lib, size_t size) {
  // Change a floating point flag, then write a library with a valid checksum.
  AirItem *f = c->body;
  for (uint32_t i = 0; i < f->nin; i++) {
    AirItem *r = f->in + i;
    if (r->kind != AIR_REC || r->id != 2 || r->n != 4 || r->op[2] != 2 || !(r->op[3] & 8u)) continue;
    r->op[3] ^= 8u;
    size_t n;
    uint8_t *p = airWrite(c->a, lib, size, &n);
    CHECK(p && n);
    ACut other = {.a = airRead(p, n)};
    CHECK(other.a && aCutLoad(&other) && ahGraph(&other));
    airFree(other.a);
    uint8_t *old = malloc(n), *ptr = p;
    CHECK(old); memcpy(old, p, n);
    size_t was = n;
    CHECK(!airHelp(&p, &n) && p == ptr && n == was && !memcmp(old, p, n));
    free(old); free(p);
    return;
  }
  CHECK(0);
}

static uint32_t swapIds(uint32_t x, uint32_t a, uint32_t b) { return x == a ? b : x == b ? a : x; }
static void renumber(uint8_t *lib, size_t size) {
  ACut c = {.a = airRead(lib, size)};
  CHECK(c.a && aCutLoad(&c));
  // Exchange two local constants and all their references.
  uint32_t a = 0, b = 0, type = ahInt(&c, 32);
  for (uint32_t i = c.base + c.nargs; i < c.nv && c.v[i].isconst; i++) {
    if (c.v[i].type != type || c.v[i].c->id != 4) continue;
    if (!a) a = i;
    else { b = i; break; }
  }
  CHECK(a && b);
  ACutVal tmp = c.v[a]; c.v[a] = c.v[b]; c.v[b] = tmp;
  for (uint32_t i = c.base + c.nargs; i < c.nv && c.v[i].isconst; i++) {
    const AirItem *r = c.v[i].c;
    if (r->id == 7) for (uint32_t j = 0; j < r->n; j++) r->op[j] = swapIds((uint32_t)r->op[j], a, b);
  }
  ACutBlock *order[AH_LIMIT]; uint32_t id[AH_LIMIT], args[8];
  CHECK(c.nb < AH_LIMIT && c.nargs == 8);
  for (uint32_t i = 0; i < c.nb; i++) {
    id[i] = i; order[i] = c.b + i;
    for (uint32_t j = 0; j < c.b[i].n; j++) {
      ACutIns *q = c.b[i].in[j];
      for (uint32_t k = 0; k < q->nt; k++) if (ahRef(q->t[k])) q->t[k].v = swapIds(ahArg(q, k), a, b);
    }
  }
  for (uint32_t i = 0; i < 8; i++) args[i] = c.base + i;
  *c.body = aCutWrite(&c, order, id, c.nb, args, 8, AH_NONE, c.base, NULL);
  size_t n;
  uint8_t *p = airWrite(c.a, lib, size, &n);
  CHECK(!c.bad && p && airHelp(&p, &n));
  free(p); airFree(c.a);
}

#include "test_airhelp_run.h"

static void one(const char *path, int neg) {
  file = path;
  FILE *f = fopen(path, "rb");
  CHECK(f && !fseek(f, 0, SEEK_END));
  long len = ftell(f); CHECK(len > 0); rewind(f);
  size_t n = (size_t)len;
  uint8_t *lib = malloc(n);
  CHECK(lib && fread(lib, 1, n, f) == n); fclose(f);
  AH old = {.c = {.a = airRead(lib, n)}}, h = {.c = {.a = airRead(lib, n)}};
  CHECK(old.c.a && aCutLoad(&old.c) && ahGraph(&old.c));
  old.any = ahFind(&old.c, "air.simd_any"); CHECK(ahMatch(&old));
  if (neg) changed(&old.c, lib, n);
  else renumber(lib, n);
  CHECK(h.c.a && aCutLoad(&h.c) && ahKnown(&h.c) && ahModule(&h) && ahMatch(&h) && ahBuild(&h));
  // The input trees borrow the library's string table until the comparison is done.
  uint8_t *input = lib;
  lib = malloc(n); CHECK(lib); memcpy(lib, input, n);
  CHECK(airHelp(&lib, &n));
  AH disk = {.c = {.a = airRead(lib, n)}};
  ACut *c = &disk.c;
  CHECK(c->a && aCutLoad(c) && ahGraph(c) && barriers(&disk));
  encoded(&h.c, c);
  AirMesh m = {.a = c->a}; uint32_t count, max;
  CHECK(airMeshRead(&m));
  AirItem *size = airFirst(&m, "air.max_work_group_size", &count);
  CHECK(count == 1 && size->n == 2 && airNumber(&m, size->op[1], &max) && max == 96);
  uint32_t tg = ahFind(c, "tg"); CHECK(tg < c->nglob);
  const AirItem *ptr = aCutTy(c, c->v[tg].type), *array = aCutTy(c, (uint32_t)ptr->op[0]);
  CHECK(ptr->id == 8 && ptr->op[1] == 3 && array->id == 11 && array->op[0] == 1028 && array->op[1] == ahInt(c, 32));
  simulate(&old, &h, neg);
  if (neg) faults(&h, &disk);
  airFree(c->a); airFree(h.c.a); airFree(old.c.a); free(lib); free(input);
}

int main(int argc, char **argv) {
  static const char *ids[] = {"1ca4c7a4fa90f48c", "3a44bf34d708be5e", "4550aed63c171eb4", "8c5ee526c2fa2b61", "f42c20a6a97c21bb"};
  const char *dir = NULL; int neg = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!dir) dir = argv[i];
    else return 2;
  }
  if (!dir || !*dir) { puts("SKIP test_airhelp needs a folder of cloud libraries"); return 0; }
  for (unsigned i = 0; i < sizeof ids / sizeof *ids; i++) for (int j = 0; j < 2; j++) {
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s.%s.metallib", dir, ids[i], j ? "general" : "fixed") >= (int)sizeof path) return 2;
    one(path, neg);
  }
  puts(neg ? "10 cloud libraries passed with planted faults" : "10 cloud libraries passed");
  return 0;
}
