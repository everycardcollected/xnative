// The registry: every import of the title, plus vtable slots and extras, behind two hash tables (exact DLL, and API-set family).
#include <ctype.h>
#include <stdarg.h>
#include "host_int.h"
struct HostRegistry { HostRt *rt; HostThunkEntry *e; uint32_t n, cap, census, mask; uint32_t *exact, *family; char (*low)[96]; const char **fam; };

// The API sets that ntdll/kernelbase/combase implement are one family: api-ms-win-core-synch-l1-1-0.dll and KERNEL32.dll are the same code.
const char *hostFamily(const char *dll, char low[96]) {
  size_t i = 0;
  for (; dll[i] && i < 95; i++) low[i] = (char)tolower((unsigned char)dll[i]);
  low[i] = 0;
  if (i < 4 || strcmp(low + i - 4, ".dll")) { if (i + 4 < 96) strcpy(low + i, ".dll"); }
  if (!strncmp(low, "api-ms-win-crt-", 15) || !strcmp(low, "ucrtbase.dll")) return "ucrt";
  if (!strncmp(low, "api-ms-win-core-", 16) || !strcmp(low, "kernel32.dll") || !strcmp(low, "kernelbase.dll")) return "kernel32";
  if (!strncmp(low, "ext-ms-win-rtcore-ntuser", 24) || !strcmp(low, "user32.dll")) return "user32";
  if (!strcmp(low, "vcruntime140.dll") || !strcmp(low, "vcruntime140_1.dll")) return "vcruntime";
  if (!strcmp(low, "msvcp140.dll")) return "msvcp";
  return low;
}
static uint32_t hash(const char *d, const char *n, uint32_t ord) {
  uint32_t h = 2166136261u;
  for (; *d; d++) h = (h ^ (uint8_t)*d) * 16777619u;
  h = (h ^ 0xff) * 16777619u;
  if (n) for (; *n; n++) h = (h ^ (uint8_t)*n) * 16777619u;
  else h = (h ^ (ord + 0x10000u)) * 16777619u;
  return h ^ h >> 15;
}
static uint32_t find(const HostRegistry *g, const uint32_t *tab, int fam, const char *d, const char *n, uint32_t ord, uint32_t *slot) {
  for (uint32_t i = hash(d, n, ord) & g->mask;; i = (i + 1) & g->mask) {
    if (!tab[i]) { if (slot) *slot = i; return 0; }
    const HostThunkEntry *e = &g->e[tab[i] - 1];
    if (!strcmp(fam ? g->fam[tab[i] - 1] : g->low[tab[i] - 1], d) && (n ? e->name && !strcmp(e->name, n) : !e->name && e->ordinal == ord)) return tab[i];
  }
}
static HostThunkEntry *add(HostRegistry *g, const char *dll, const char *name, uint32_t ord, uint32_t flags) {
  uint32_t slot, i = g->n;
  if (i == g->cap) return NULL;
  const char *f = hostFamily(dll, g->low[i]);
  g->fam[i] = f;
  if (find(g, g->exact, 0, g->low[i], name, ord, &slot)) return NULL;
  HostThunkEntry *e = &g->e[g->n++];
  g->exact[slot] = g->n;
  if (!find(g, g->family, 1, f, name, ord, &slot)) g->family[slot] = g->n;
  const struct HostTier *t = hostTierOf(g->low[i]);
  e->dll = dll; e->name = name; e->ordinal = ord; e->tier = t->tier; e->milestone = t->milestone;
  e->flags = flags; e->fn = hostTrapFn; e->status = HOST_TRAP_UNIMPL; e->va = HOST_THUNK_VA + HOST_STRIDE * i;
  return e;
}
static const HostDef *const tables[] = {host_xmem_defs, host_xg_defs, host_ucrt_defs, host_stdio_defs, host_vcrt_defs, host_msvcp_defs, host_win32_defs, host_sync_defs};
static const char *dllOf(const char *fam) {
  return !strcmp(fam, "ucrt") ? "ucrtbase.dll" : !strcmp(fam, "kernel32") ? "KERNEL32.dll" : !strcmp(fam, "vcruntime") ? "VCRUNTIME140.dll" :
         !strcmp(fam, "msvcp") ? "MSVCP140.dll" : !strcmp(fam, "user32") ? "USER32.dll" : fam;
}
static void apply(HostRegistry *g, HostThunkEntry *e, const HostDef *d, int assume) {
  (void)g;
  e->flags |= d->flags;
  if (d->milestone) e->milestone = d->milestone;
  const int hook = !!(d->flags & HOST_F_HOOK), gated = (d->flags & HOST_F_ASSUMED_ABI) && !assume;
  if (d->fn && !gated) e->fn = d->fn;
  if ((d->fn && !gated && !hook) || d->flags & HOST_F_DATA) e->status = HOST_IMPL;
}
static HostRegistry *build(HostRt *rt) {
  HostRegistry *g = calloc(1, sizeof *g);
  uint32_t defs = 0;
  for (size_t t = 0; t < sizeof tables / sizeof *tables; t++) for (const HostDef *d = tables[t]; d->dll; d++) defs++;
  g->rt = rt; g->cap = host_census_n + defs + 16;
  for (g->mask = 1; g->mask < 2 * g->cap; g->mask *= 2) {}
  g->e = calloc(g->cap, sizeof *g->e); g->low = calloc(g->cap, sizeof *g->low); g->fam = calloc(g->cap, sizeof *g->fam);
  g->exact = calloc(g->mask, 4); g->family = calloc(g->mask, 4); g->mask--;
  for (uint32_t i = 0; i < host_census_n; i++) {
    if (!add(g, host_census[i].dll, host_census[i].name, host_census[i].ordinal, 0)) { fprintf(stderr, "host_rt: census row %u repeats\n", i); abort(); }
  }
  g->census = g->n;
  for (size_t t = 0; t < sizeof tables / sizeof *tables; t++)
    for (const HostDef *d = tables[t]; d->dll; d++) {
      int hit = 0;
      for (uint32_t i = 0; i < g->census; i++)
        if (g->e[i].name && !strcmp(g->fam[i], d->dll) && !strcmp(g->e[i].name, d->name)) { apply(g, &g->e[i], d, rt->o.assume_abi); hit = 1; }
      if (!hit) {
        HostThunkEntry *e = add(g, dllOf(d->dll), d->name, 0, HOST_F_INTERNAL);
        if (!e) { fprintf(stderr, "host_rt: %s!%s is defined twice\n", d->dll, d->name); abort(); }
        apply(g, e, d, rt->o.assume_abi);
      }
    }
  return g;
}
OsErr hostLookup(HostRegistry *g, const char *dll, const char *name, uint32_t ord, const HostThunkEntry **out) {
  char low[96]; uint32_t i;
  *out = NULL;
  if (!dll || strlen(dll) > 90) return OS_E_EXPORT_MISSING;
  const char *f = hostFamily(dll, low);
  i = find(g, g->exact, 0, low, name, ord, NULL);
  if (!i) i = find(g, g->family, 1, f, name, ord, NULL);
  if (!i) return OS_E_EXPORT_MISSING;
  *out = &g->e[i - 1];
  return OS_OK;
}
int hostResolve(void *reg, const char *dll, const char *name, uint32_t ord, uint64_t *va) {
  const HostThunkEntry *e;
  if (hostLookup(reg, dll, name, ord, &e)) return 0;
  *va = e->va;
  return 1;
}
uint64_t hostThunk(HostRt *rt, const char *family, const char *name) {
  uint32_t i = find(rt->reg, rt->reg->family, 1, family, name, 0, NULL);
  if (!i) { fprintf(stderr, "host_rt: no thunk %s!%s\n", family, name); abort(); }
  return rt->reg->e[i - 1].va;
}
const HostThunkEntry *hostAt(HostRegistry *g, uint64_t va) {
  uint64_t d = va - HOST_THUNK_VA;
  return d % HOST_STRIDE || d / HOST_STRIDE >= g->n || g->e[d / HOST_STRIDE].flags & HOST_F_DATA ? NULL : &g->e[d / HOST_STRIDE];
}
OsResolver hostResolver(HostRt *rt) { return (OsResolver){rt->reg, hostResolve}; }
HostRegistry *hostRegistry(HostRt *rt) { return rt->reg; }
uint32_t hostCount(const HostRegistry *g) { return g->n; }
uint32_t hostCensusCount(const HostRegistry *g) { return g->census; }
const HostThunkEntry *hostEntry(const HostRegistry *g, uint32_t i) { return i < g->n ? &g->e[i] : NULL; }
const HostThunkEntry *hostCallEntry(const HostCall *c) { return c->e; }
HostRegs *hostCallRegs(HostCall *c) { return c->r; }

// Calls
static _Atomic uint64_t generation;
HostOutcome hostInvokeEntrySyncErr(HostRt *rt, const HostThunkEntry *e, HostRegs *r, uint32_t *io_last_error, int *err_changed) {
  if (!e) return HOST_NO_THUNK;
  HostThread *t = hostSelf(rt);
  uint32_t prev = io_last_error ? *io_last_error : 0u;
  if (io_last_error) t->last_error = prev;
  HostCall c = {rt, t, r, e, HOST_RET, NULL};
  e->fn(&c);
  if (io_last_error) {
    uint32_t cur = t->last_error;
    if (cur != prev) {
      *io_last_error = cur;
      if (err_changed) *err_changed = 1;
    } else if (err_changed) {
      *err_changed = 0;
    }
  }
  return c.st;
}
uint64_t hostCallGuest(HostCall *c, uint64_t va, const uint64_t *args, int n) {
  if (!ok(c)) return 0;
  const HostThunkEntry *e = hostAt(c->rt->reg, va);
  if (e) {
    HostRegs r = *c->r; const int at[4] = {OS_RCX, OS_RDX, 8, 9};
    for (int i = 0; i < n && i < 4; i++) r.gpr[at[i]] = args[i];
    HostCall k = {c->rt, c->t, &r, e, HOST_RET, args};
    e->fn(&k);
    if (k.st == HOST_JUMP) *c->r = r;
    c->st = k.st;
    return ok(c) ? r.gpr[0] : 0;
  }
  uint64_t out = 0;
  if (!va) { hostTrap(c, "calls a null function pointer"); return 0; }
  if (!c->rt->o.cpu.call) { hostTrap(c, "must call title code at 0x%llx and HostCpuOps.call is not set", (unsigned long long)va); return 0; }
  if (c->rt->o.cpu.call(c->rt->o.cpu.ctx, c->rt, va, args, n, &out)) { c->st = HOST_TRAPPED; return 0; }
  return out;
}
uint64_t hostArg(HostCall *c, int i) {
  static const int at[4] = {OS_RCX, OS_RDX, 8, 9};
  if (i < 4) return c->r->gpr[at[i]];
  return c->spill ? c->spill[i] : g64(c, c->r->gpr[OS_RSP] + 8 + 8 * (uint64_t)i);
}
double hostArgD(HostCall *c, int i) { double d; memcpy(&d, &c->r->xmm[i][0], 8); return d; }
float hostArgF(HostCall *c, int i) { float f; memcpy(&f, &c->r->xmm[i][0], 4); return f; }
static void stop(HostCall *c, HostOutcome o, const char *detail) {
  if (!ok(c)) return; // one report a call
  c->st = o;
  char what[300];
  if (c->e->name) snprintf(what, sizeof what, "%s!%.200s", c->e->dll, c->e->name); else snprintf(what, sizeof what, "%s!#%u", c->e->dll, c->e->ordinal);
  fprintf(stderr, "HOST %s: %s (ordinal %u, tier %s, %s): %s\n", o == HOST_FAULT ? "FAULT" : "TRAP", what, c->e->ordinal, c->e->tier, c->e->milestone, detail);
  fflush(stderr);
  if (!c->rt->o.trap || !c->rt->o.trap(c->rt->o.trap_ctx, c->e, detail)) abort();
}
void hostTrap(HostCall *c, const char *fmt, ...) {
  char s[400]; va_list v; va_start(v, fmt); vsnprintf(s, sizeof s, fmt, v); va_end(v);
  stop(c, HOST_TRAPPED, s);
}
void hostTrapFn(HostCall *c) {
  if (c->e->flags & HOST_F_ASSUMED_ABI) hostTrap(c, "no public document gives this prototype; HostOptions.assume_abi is off");
  else hostTrap(c, "unimplemented");
}
void hostFaultAt(HostCall *c, uint64_t va, uint64_t n, int write) {
  char s[160]; snprintf(s, sizeof s, "%s of %llu bytes at 0x%llx is not allowed", write ? "write" : "read", (unsigned long long)n, (unsigned long long)va);
  stop(c, HOST_FAULT, s);
}
void hostExit(HostCall *c, const char *kind, int code, const char *detail) {
  if (!ok(c)) return;
  c->st = HOST_EXITED;
  if (c->rt->o.exit) { c->rt->o.exit(c->rt->o.exit_ctx, kind, code, detail); return; }
  fprintf(stderr, "HOST EXIT: %s(%d) by %s!%s: %s\n", kind, code, c->e->dll, c->e->name ? c->e->name : "#", detail ? detail : "");
  fflush(NULL);
  if (!strcmp(kind, "abort") || !strcmp(kind, "terminate") || !strcmp(kind, "fastfail")) abort();
  _Exit(code);
}

// Threads
static void threadGone(void *p) {
  HostThread *t = p; HostRt *rt = t->rt;
  pthread_mutex_lock(&rt->mu);
  for (HostThread **l = &rt->threads; *l; l = &(*l)->next) if (*l == t) { *l = t->next; break; }
  pthread_mutex_unlock(&rt->mu);
  hostFree(rt, t->block);
  for (int i = 0; i < 4; i++) free(t->scratch[i]);
  free(t);
}
HostThread *hostSelf(HostRt *rt) {
  HostThread *t = pthread_getspecific(rt->key);
  if (t) return t;
  t = calloc(1, sizeof *t);
  t->rt = rt; t->tid = 4 * (atomic_fetch_add(&rt->next_tid, 1) + 1); t->rand = 1;
  t->block = hostMalloc(rt, HT_BLOCK);
  char z[HT_BLOCK] = {0};
  if (!t->block || hostWrite(rt, t->block, z, sizeof z)) { fprintf(stderr, "host_rt: no title memory for a thread\n"); abort(); }
  pthread_mutex_lock(&rt->mu); t->next = rt->threads; rt->threads = t; pthread_mutex_unlock(&rt->mu);
  pthread_setspecific(rt->key, t);
  return t;
}
void hostThreadDetach(HostRt *rt) {
  HostThread *t = pthread_getspecific(rt->key);
  if (t) { pthread_setspecific(rt->key, NULL); threadGone(t); }
}
void hostSetEh(HostRt *rt, const HostEhOps *e) { rt->o.eh = e ? *e : (HostEhOps){0}; }
uint64_t hostData(HostRt *rt, uint64_t n, uint64_t align) {
  uint64_t at = (rt->data_used + align - 1) & ~(align - 1);
  if (at + n > rt->data_bytes) { fprintf(stderr, "host_rt: the data exports do not fit\n"); abort(); }
  rt->data_used = at + n;
  return rt->data + at;
}
HostRt *hostCreate(const HostOptions *o, OsErr *why) {
  OsErr x; if (!why) why = &x;
  *why = OS_E_ARG;
  if (!o || !o->mem.reserve || !o->mem.release || !o->mem.commit || !o->mem.protect || !o->mem.hostBegin || !o->mem.hostEnd || !o->mem.query) return NULL;
  HostRt *rt = calloc(1, sizeof *rt);
  if (!rt) { *why = OS_E_NOMEM; return NULL; }
  rt->o = *o;
  if (!rt->o.acp) rt->o.acp = 65001;
  if (!rt->o.command_line) rt->o.command_line = "game";
  if (!rt->o.cpu_features) // PF_*: CMPXCHG8B MMX SSE RDTSC SSE2 SSE3 CMPXCHG16B XSAVE FASTFAIL SSSE3 SSE4.1 SSE4.2 AVX AVX2
    rt->o.cpu_features = 1ull << 2 | 1ull << 3 | 1ull << 6 | 1ull << 8 | 1ull << 10 | 1ull << 13 | 1ull << 14 | 1ull << 17 | 1ull << 23 | 31ull << 36;
  atomic_fetch_add(&generation, 1);
  pthread_mutex_init(&rt->mu, NULL); pthread_mutex_init(&rt->heap_mu, NULL); pthread_mutex_init(&rt->region_mu, NULL);
  pthread_key_create(&rt->key, threadGone);
  rt->data_bytes = 4 * OS_MEM_PAGE;
  *why = OS_E_MEM;
  if (rt->o.mem.reserve(rt->o.mem.ctx, 0, rt->data_bytes, OS_MEM_PAGE, 0, 0, &rt->data) ) goto bad;
  if (rt->o.mem.commit(rt->o.mem.ctx, rt->data, rt->data_bytes, OS_R | OS_W)) { rt->o.mem.release(rt->o.mem.ctx, rt->data, rt->data_bytes); goto bad; }
  { char *z = calloc(1, rt->data_bytes); int e = hostWrite(rt, rt->data, z, rt->data_bytes); free(z); if (e) { rt->o.mem.release(rt->o.mem.ctx, rt->data, rt->data_bytes); goto bad; } }
  hostData(rt, 64, 64); // offset 0 is the null RVA
  hostHeapInit(rt); hostSyncInit(rt); hostCrtInit(rt);
  rt->reg = build(rt);
  hostMsvcInit(rt);
  for (uint32_t i = 0; i < rt->reg->n; i++) {
    HostThunkEntry *e = &rt->reg->e[i];
    if (!(e->flags & HOST_F_DATA)) continue;
    if (!hostData_resolve(rt, e->name, &e->va)) { fprintf(stderr, "host_rt: no data for %s\n", e->name); abort(); }
  }
  *why = OS_OK;
  return rt;
bad:
  pthread_key_delete(rt->key); free(rt);
  return NULL;
}
void hostDestroy(HostRt *rt) {
  if (!rt) return;
  hostThreadDetach(rt);
  pthread_key_delete(rt->key);
  while (rt->threads) { HostThread *t = rt->threads; rt->threads = t->next; for (int i = 0; i < 4; i++) free(t->scratch[i]); free(t); }
  hostCrtDone(rt); hostSyncDone(rt); hostMsvcDone(rt); hostHeapDone(rt);
  for (uint32_t i = 0; i < rt->nregion; i++) rt->o.mem.release(rt->o.mem.ctx, rt->region[i].base, rt->region[i].bytes);
  free(rt->region);
  rt->o.mem.release(rt->o.mem.ctx, rt->data, rt->data_bytes);
  free(rt->reg->e); free(rt->reg->low); free(rt->reg->fam); free(rt->reg->exact); free(rt->reg->family); free(rt->reg);
  free(rt);
}
void hostThreadSetStack(HostRt *rt, uint64_t lo, uint64_t hi) { HostThread *t = hostSelf(rt); t->stack_lo = lo; t->stack_hi = hi; }
int hostThreadGetStack(HostRt *rt, uint64_t *lo, uint64_t *hi) { HostThread *t = hostSelf(rt); *lo = t->stack_lo; *hi = t->stack_hi; return t->stack_hi != 0; }
