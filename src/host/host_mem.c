// Title memory: checked access, strings, and the title's heap (size classes in 64 KiB spans; the metadata is the host's).
#include "host_int.h"
int hostAcc(HostRt *rt, uint64_t va, void *buf, uint64_t n, int write, uint64_t *bad) {
  uint64_t x; if (!bad) bad = &x;
  if (write ? (rt->o.mem.hostWrite != NULL) : (rt->o.mem.hostRead != NULL)) {
    return (write ? rt->o.mem.hostWrite(rt->o.mem.ctx, va, buf, n, bad)
                  : rt->o.mem.hostRead(rt->o.mem.ctx, va, buf, n, bad)) ? 0 : 1;
  }
  for (uint64_t at = 0, k; at < n; at += k) {
    if (va + at < va) { *bad = va; return 1; }
    k = 65536ull - ((va + at) & 65535ull);
    if (k > n - at) k = n - at;
    void *p = rt->o.mem.hostBegin(rt->o.mem.ctx, va + at, k, write ? OS_W : OS_R, bad);
    if (!p) return 1;
    if (write) memcpy(p, (char *)buf + at, k); else memcpy((char *)buf + at, p, k);
    rt->o.mem.hostEnd(rt->o.mem.ctx, va + at, k);
  }
  return 0;
}
int hostRead(HostRt *rt, uint64_t va, void *b, uint64_t n) { return hostAcc(rt, va, b, n, 0, NULL); }
int hostWrite(HostRt *rt, uint64_t va, const void *b, uint64_t n) { return hostAcc(rt, va, (void *)(uintptr_t)b, n, 1, NULL); }
bool gread(HostCall *c, uint64_t va, void *b, uint64_t n) {
  if (n && (!ok(c) || hostRead(c->rt, va, b, n))) { memset(b, 0, n); hostFaultAt(c, va, n, 0); return false; }
  return true;
}
bool gwrite(HostCall *c, uint64_t va, const void *b, uint64_t n) {
  if (n && (!ok(c) || hostWrite(c->rt, va, b, n))) { hostFaultAt(c, va, n, 1); return false; }
  return true;
}
#define GET(name, type) type name(HostCall *c, uint64_t va) { type v; gread(c, va, &v, sizeof v); return v; }
GET(g8, uint8_t) GET(g16, uint16_t) GET(g32, uint32_t) GET(g64, uint64_t)
#define PUT(name, type) void name(HostCall *c, uint64_t va, type v) { gwrite(c, va, &v, sizeof v); }
PUT(p8, uint8_t) PUT(p16, uint16_t) PUT(p32, uint32_t) PUT(p64, uint64_t)
bool gcopy(HostCall *c, uint64_t d, uint64_t s, uint64_t n) {
  if (n && n <= 4096 && ok(c) && c->rt->o.try_move &&
      c->rt->o.try_move(c->rt->o.mem.ctx, d, s, n)) return true;
  char b[16384];
  const bool back = d > s && d - s < n;
  for (uint64_t at = 0, k; at < n; at += k) {
    k = n - at > sizeof b ? sizeof b : n - at;
    uint64_t o = back ? n - at - k : at;
    if (!gread(c, s + o, b, k) || !gwrite(c, d + o, b, k)) return false;
  }
  return true;
}
bool gfill(HostCall *c, uint64_t va, uint8_t v, uint64_t n) {
  if (n && n <= 4096 && ok(c) && c->rt->o.try_fill &&
      c->rt->o.try_fill(c->rt->o.mem.ctx, va, v, n)) return true;
  char b[16384]; memset(b, v, n < sizeof b ? (size_t)n : sizeof b);
  for (uint64_t at = 0, k; at < n; at += k) { k = n - at > sizeof b ? sizeof b : n - at; if (!gwrite(c, va + at, b, k)) return false; }
  return true;
}
void *hostScratch(HostThread *t, int i, size_t n) {
  if (n > t->scratch_n[i]) {
    size_t m = n < 512 ? 1024 : n * 2;
    void *p = realloc(t->scratch[i], m);
    if (!p) { fprintf(stderr, "host_rt: out of memory\n"); abort(); }
    t->scratch[i] = p; t->scratch_n[i] = m;
  }
  return t->scratch[i];
}
static void *str(HostCall *c, int slot, uint64_t va, uint64_t max, uint64_t *n, unsigned w) {
  uint64_t have = 0, len = 0; char *b = hostScratch(c->t, slot, 512);
  while (len < max) {
    uint64_t at = va + len * w, k = (4096 - at % 4096) / w; // never past the 4 KiB unit that holds the next character
    if (!k) k = 1;
    if (k > 256) k = 256;
    if (k > max - len) k = max - len;
    b = hostScratch(c->t, slot, (have + k + 1) * w);
    if (!gread(c, at, b + len * w, k * w)) break;
    uint64_t i = 0;
    if (w == 1) { char *e = memchr(b + len, 0, k); i = e ? (uint64_t)(e - (b + len)) : k; }
    else while (i < k && ((uint16_t *)(void *)b)[len + i]) i++;
    len += i; have = len;
    if (i < k) break;
  }
  memset(b + len * w, 0, w);
  if (n) *n = len;
  return b;
}
const char *gstr(HostCall *c, int s, uint64_t va, uint64_t max, uint64_t *n) { return str(c, s, va, max, n, 1); }
const uint16_t *gwstr(HostCall *c, int s, uint64_t va, uint64_t max, uint64_t *n) { return str(c, s, va, max, n, 2); }
uint64_t gdup(HostCall *c, const void *p, uint64_t n) {
  uint64_t v = hostMalloc(c->rt, n ? n : 1);
  if (v) gwrite(c, v, p, n);
  return v;
}

// UTF. Unpaired surrogates and malformed bytes become U+FFFD and set *bad.
size_t utf8to16(const char *p, size_t n, uint16_t *out, size_t cap, bool *bad) {
  size_t k = 0;
  for (size_t i = 0; i < n;) {
    uint32_t b = (uint8_t)p[i], u = 0xfffd; int more = b < 0x80 ? 0 : b >= 0xc2 && b < 0xe0 ? 1 : b >= 0xe0 && b < 0xf0 ? 2 : b >= 0xf0 && b < 0xf5 ? 3 : -1, j = 0;
    if (more >= 0) {
      u = more ? b & (0x3fu >> more) : b;
      while (j < more && i + 1 + (size_t)j < n && ((uint8_t)p[i + 1 + (size_t)j] & 0xc0) == 0x80) u = u << 6 | ((uint8_t)p[i + 1 + (size_t)j++] & 0x3f);
      if (j < more || (more == 2 && (u < 0x800 || (u >= 0xd800 && u < 0xe000))) || (more == 3 && (u < 0x10000 || u > 0x10ffff))) { u = 0xfffd; if (bad) *bad = true; if (j == more) j = 0; }
    } else if (bad) *bad = true;
    i += 1 + (size_t)j;
    if (u >= 0x10000) { if (k + 1 < cap) out[k] = (uint16_t)(0xd7c0 + (u >> 10)), out[k + 1] = (uint16_t)(0xdc00 | (u & 0x3ff)); k += 2; }
    else { if (k < cap) out[k] = (uint16_t)u; k++; }
  }
  return k;
}
size_t utf16to8(const uint16_t *p, size_t n, char *out, size_t cap, bool *bad) {
  size_t k = 0;
  for (size_t i = 0; i < n; i++) {
    uint32_t u = p[i];
    if (u >= 0xd800 && u < 0xdc00 && i + 1 < n && p[i + 1] >= 0xdc00 && p[i + 1] < 0xe000) u = 0x10000 + ((u & 0x3ff) << 10) + (p[++i] & 0x3ff);
    else if (u >= 0xd800 && u < 0xe000) { u = 0xfffd; if (bad) *bad = true; }
    char b[4]; size_t m = u < 0x80 ? 1 : u < 0x800 ? 2 : u < 0x10000 ? 3 : 4;
    if (m == 1) b[0] = (char)u; else { for (size_t j = m; j-- > 1; u >>= 6) b[j] = (char)(0x80 | (u & 0x3f)); b[0] = (char)((0xf00 >> m & 0xff) | u); }
    if (k + m <= cap) memcpy(out + k, b, m);
    k += m;
  }
  return k;
}

// Heap
enum { SPAN = 65536, ARENA = 1 << 20 };
static uint32_t classSize(uint32_t k) { return k < 8 ? 16 * (k + 1) : (uint32_t)((4 + k % 4) << (5 + (k - 8) / 4)) + (uint32_t)(1u << (5 + (k - 8) / 4)); }
static uint32_t classOf(uint64_t n) { uint32_t k = 0; while (k < HOST_CLASSES && classSize(k) < n) k++; return k; }
static uint32_t slotOf(const HostRt *rt, uint64_t page) { uint32_t i = (uint32_t)(page * 0x9e3779b97f4a7c15ull >> 40) & (rt->cmap - 1); while (rt->spanmap[i].key && rt->spanmap[i].key != page) i = (i + 1) & (rt->cmap - 1); return i; }
static HostSpan *spanAt(HostRt *rt, uint64_t va) { HostKV *k = &rt->spanmap[slotOf(rt, va / SPAN)]; return k->key ? &rt->span[k->val] : NULL; }
static HostSpan *spanAdd(HostRt *rt, uint64_t base, uint64_t bytes, uint32_t cls, uint32_t slots) {
  if (rt->nspan == rt->cspan) { rt->cspan = rt->cspan ? rt->cspan * 2 : 64; rt->span = realloc(rt->span, rt->cspan * sizeof *rt->span); }
  HostKV *k = &rt->spanmap[slotOf(rt, base / SPAN)];
  uint32_t i;
  if (k->key) i = (uint32_t)k->val; // a freed large block's address again
  else {
    if (2 * (rt->nmap + 1) > rt->cmap) {
      HostKV *old = rt->spanmap; uint32_t c = rt->cmap; rt->cmap *= 2; rt->spanmap = calloc(rt->cmap, sizeof *old);
      for (uint32_t j = 0; j < c; j++) if (old[j].key) rt->spanmap[slotOf(rt, old[j].key)] = old[j];
      free(old); k = &rt->spanmap[slotOf(rt, base / SPAN)];
    }
    i = rt->nspan++; rt->nmap++; *k = (HostKV){base / SPAN, i};
  }
  rt->span[i] = (HostSpan){base, bytes, cls, 0, slots, calloc(1, slots ? (slots + 7) / 8 : 1)};
  return &rt->span[i];
}
int hostHeapInit(HostRt *rt) { rt->cmap = 1024; rt->spanmap = calloc(rt->cmap, sizeof *rt->spanmap); return 0; }
void hostHeapDone(HostRt *rt) {
  for (uint32_t i = 0; i < rt->nspan; i++) { if (rt->span[i].cls == HOST_CLASSES && rt->span[i].bytes) rt->o.mem.release(rt->o.mem.ctx, rt->span[i].base, rt->span[i].bytes); free(rt->span[i].live); }
  for (uint32_t i = 0; i < rt->narenas; i++) rt->o.mem.release(rt->o.mem.ctx, rt->arenas[i], ARENA);
  for (int i = 0; i < HOST_CLASSES; i++) free(rt->freelist[i]);
  free(rt->arenas); free(rt->span); free(rt->spanmap);
}
static void pushFree(HostRt *rt, uint32_t k, uint64_t va) {
  if (rt->nfree[k] == rt->cfree[k]) { rt->cfree[k] = rt->cfree[k] ? rt->cfree[k] * 2 : 64; rt->freelist[k] = realloc(rt->freelist[k], rt->cfree[k] * 8ull); }
  rt->freelist[k][rt->nfree[k]++] = va;
}
uint64_t hostMalloc(HostRt *rt, uint64_t n) {
  const OsMemOps *m = &rt->o.mem; uint64_t va = 0;
  if (!n) n = 1;
  if (n > OS_MEM_HI - OS_MEM_LO) return 0;
  uint32_t k = classOf(n);
  pthread_mutex_lock(&rt->heap_mu);
  if (k == HOST_CLASSES || classSize(k) > SPAN / 2) {
    uint64_t b = (n + SPAN - 1) & ~(uint64_t)(SPAN - 1);
    if (m->reserve(m->ctx, 0, b, SPAN, 0, 0, &va)) va = 0;
    else if (m->commit(m->ctx, va, b, OS_R | OS_W)) { m->release(m->ctx, va, b); va = 0; }
    else { HostSpan *s = spanAdd(rt, va, b, HOST_CLASSES, 1); s->live[0] = 1; }
    pthread_mutex_unlock(&rt->heap_mu);
    return va;
  }
  if (!rt->nfree[k]) {
    if (rt->arena == rt->arena_end) {
      uint64_t a;
      if (m->reserve(m->ctx, 0, ARENA, SPAN, 0, 0, &a)) goto out;
      if (m->commit(m->ctx, a, ARENA, OS_R | OS_W)) { m->release(m->ctx, a, ARENA); goto out; }
      if (rt->narenas == rt->carenas) { rt->carenas = rt->carenas ? rt->carenas * 2 : 16; rt->arenas = realloc(rt->arenas, rt->carenas * 8ull); }
      rt->arenas[rt->narenas++] = a; rt->arena = a; rt->arena_end = a + ARENA;
    }
    uint32_t z = classSize(k), c = SPAN / z;
    uint64_t b = rt->arena; rt->arena += SPAN;
    spanAdd(rt, b, SPAN, k, c);
    for (uint32_t i = c; i-- > 0;) pushFree(rt, k, b + (uint64_t)i * z);
  }
  va = rt->freelist[k][--rt->nfree[k]];
  { HostSpan *s = spanAt(rt, va); uint32_t i = (uint32_t)((va - s->base) / classSize(k)); s->live[i / 8] |= (uint8_t)(1 << i % 8); s->used++; }
out:
  pthread_mutex_unlock(&rt->heap_mu);
  return va;
}
static HostSpan *liveBlock(HostRt *rt, uint64_t va, uint32_t *i) {
  HostSpan *s = spanAt(rt, va);
  if (!s || !s->bytes) return NULL;
  uint64_t z = s->cls == HOST_CLASSES ? s->bytes : classSize(s->cls);
  if ((va - s->base) % z || (va - s->base) / z >= s->slots) return NULL;
  *i = (uint32_t)((va - s->base) / z);
  return s->live[*i / 8] >> *i % 8 & 1 ? s : NULL;
}
int64_t hostSize(HostRt *rt, uint64_t va) {
  uint32_t i; pthread_mutex_lock(&rt->heap_mu);
  HostSpan *s = liveBlock(rt, va, &i); int64_t n = s ? (int64_t)(s->cls == HOST_CLASSES ? s->bytes : classSize(s->cls)) : -1;
  pthread_mutex_unlock(&rt->heap_mu);
  return n;
}
void hostFree(HostRt *rt, uint64_t va) { // a block that is not live is left alone; the title's free() traps on it first
  if (!va) return;
  uint32_t i; pthread_mutex_lock(&rt->heap_mu);
  HostSpan *s = liveBlock(rt, va, &i);
  if (s && s->cls == HOST_CLASSES) { rt->o.mem.release(rt->o.mem.ctx, va, s->bytes); s->bytes = 0; free(s->live); s->live = NULL; }
  else if (s) { s->live[i / 8] &= (uint8_t)~(1 << i % 8); s->used--; pushFree(rt, s->cls, va); }
  pthread_mutex_unlock(&rt->heap_mu);
}
uint64_t hostRealloc(HostRt *rt, uint64_t va, uint64_t n) {
  int64_t old = hostSize(rt, va);
  if (old >= 0 && n <= (uint64_t)old && n * 2 >= (uint64_t)old) return va;
  uint64_t to = hostMalloc(rt, n), k = n < (uint64_t)old ? n : (uint64_t)old;
  if (!to) return 0;
  char b[16384];
  for (uint64_t at = 0, j; at < k; at += j) { j = k - at > sizeof b ? sizeof b : k - at; if (hostRead(rt, va + at, b, j) || hostWrite(rt, to + at, b, j)) break; }
  hostFree(rt, va);
  return to;
}
