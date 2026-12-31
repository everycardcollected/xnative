// Exports, imports, delay imports, binding.
#include "os_internal.h"
#define LL(x) ((unsigned long long)(x))
enum { MAX_NAME = 4096 };

// Exports
typedef struct { OsDir dir; uint32_t base, nf, nn; const uint8_t *fn, *names, *ords; const char *dll; } Exports;
static OsErr exports(const OsImage *m, Exports *x, OsDiag *d) {
  memset(x, 0, sizeof *x); x->dir = m->dir[OS_DIR_EXPORT];
  if (!x->dir.size) return OS_OK;
  const uint8_t *p = osPePtr(m, x->dir.rva, 40);
  if (!p) return osFail(d, OS_E_EXPORT_DIR, x->dir.rva, 40, "export directory 0x%x is not file-backed", x->dir.rva);
  if (rd32(p + 12) && !(x->dll = osPeStr(m, rd32(p + 12)))) return osFail(d, OS_E_EXPORT_DIR, rd32(p + 12), 0, "export module name 0x%x is not a string in the image", rd32(p + 12));
  x->base = rd32(p + 16); x->nf = rd32(p + 20); x->nn = rd32(p + 24);
  if (x->nf > 65536 || x->nn > 65536) return osFail(d, OS_E_EXPORT_DIR, x->dir.rva, x->nf, "%u exported functions, %u names: more than 65536", x->nf, x->nn);
  if (x->nf && !(x->fn = osPePtr(m, rd32(p + 28), x->nf * 4))) return osFail(d, OS_E_EXPORT_DIR, rd32(p + 28), x->nf, "export address table 0x%x is not file-backed", rd32(p + 28));
  if (x->nn && (!(x->names = osPePtr(m, rd32(p + 32), x->nn * 4)) || !(x->ords = osPePtr(m, rd32(p + 36), x->nn * 2))))
    return osFail(d, OS_E_EXPORT_DIR, rd32(p + 32), x->nn, "export name or ordinal table is not file-backed");
  return OS_OK;
}
static OsErr entry(const OsImage *m, const Exports *x, uint32_t i, OsExport *e, OsDiag *d) {
  uint32_t rva = rd32(x->fn + 4 * i);
  *e = (OsExport){.ordinal = x->base + i, .rva = rva};
  if (!rva) return osFail(d, OS_E_EXPORT_MISSING, x->base + i, 0, "export ordinal %u is an unused slot", x->base + i);
  if (rva - x->dir.rva < x->dir.size) { // inside the directory: the text of a forwarder
    e->forward = osPeStr(m, rva);
    const char *dot = e->forward ? strrchr(e->forward, '.') : NULL;
    if (!dot || dot == e->forward || !dot[1] || strlen(e->forward) > MAX_NAME) return osFail(d, OS_E_FORWARDER, rva, 0, "forwarder of ordinal %u at 0x%x is malformed", x->base + i, rva);
    if (dot[1] == '#') {
      uint32_t v = 0; const char *c = dot + 2;
      for (; *c >= '0' && *c <= '9' && v < 65536; c++) v = v * 10 + (uint32_t)(*c - '0');
      if (*c || c == dot + 2 || v > 65535) return osFail(d, OS_E_FORWARDER, rva, 0, "forwarder ordinal in '%.100s' is malformed", e->forward);
    }
  } else if (!osPeSection(m, rva)) return osFail(d, OS_E_EXPORT_DIR, rva, 0, "export ordinal %u at RVA 0x%x is outside every section", x->base + i, rva);
  return OS_OK;
}
OsErr osExportCount(const OsImage *m, uint32_t *nf, uint32_t *nn, const char **dll, OsDiag *d) {
  Exports x; OsErr e = exports(m, &x, d);
  if (e) return e;
  for (uint32_t i = 0; i < x.nf; i++) { OsExport t; if (rd32(x.fn + 4 * i) && (e = entry(m, &x, i, &t, d))) return e; }
  const char *before = NULL;
  for (uint32_t i = 0; i < x.nn; i++) {
    const char *s = osPeStr(m, rd32(x.names + 4 * i));
    if (!s) return osFail(d, OS_E_EXPORT_DIR, rd32(x.names + 4 * i), i, "export name %u is not a string in the image", i);
    if (before && strcmp(before, s) >= 0) return osFail(d, OS_E_EXPORT_DIR, rd32(x.names + 4 * i), i, "export names are not sorted at '%.100s'", s);
    if (rd16(x.ords + 2 * i) >= x.nf) return osFail(d, OS_E_EXPORT_DIR, i, rd16(x.ords + 2 * i), "export '%.100s' names function %u of %u", s, rd16(x.ords + 2 * i), x.nf);
    before = s;
  }
  if (nf) *nf = x.nf;
  if (nn) *nn = x.nn;
  if (dll) *dll = x.dll;
  return osOkay(d);
}
OsErr osExportByName(const OsImage *m, const char *name, OsExport *out, OsDiag *d) {
  Exports x; OsErr e = exports(m, &x, d);
  if (e) return e;
  for (uint32_t lo = 0, hi = x.nn; lo < hi;) {
    uint32_t i = lo + (hi - lo) / 2; const char *s = osPeStr(m, rd32(x.names + 4 * i));
    if (!s) return osFail(d, OS_E_EXPORT_DIR, i, 0, "export name %u is not a string in the image", i);
    int c = strcmp(name, s);
    if (!c) { uint32_t k = rd16(x.ords + 2 * i); return k < x.nf ? entry(m, &x, k, out, d) : osFail(d, OS_E_EXPORT_DIR, i, k, "export '%.100s' names function %u of %u", s, k, x.nf); }
    if (c < 0) hi = i; else lo = i + 1;
  }
  return osFail(d, OS_E_EXPORT_MISSING, 0, 0, "no export named '%.160s'", name);
}
OsErr osExportByOrdinal(const OsImage *m, uint32_t ord, OsExport *out, OsDiag *d) {
  Exports x; OsErr e = exports(m, &x, d);
  if (e) return e;
  if (ord < x.base || ord - x.base >= x.nf) return osFail(d, OS_E_EXPORT_MISSING, ord, 0, "no export ordinal %u", ord);
  return entry(m, &x, ord - x.base, out, d);
}
static OsErr resolve(const OsSpace *s, const OsResolver *host, const char *dll, const char *name, uint32_t ord, uint64_t *va, uint32_t *mod, int depth, OsDiag *d) {
  OsModule *m = osFindModule(s, dll);
  if (!m) {
    uint64_t v = 0;
    if (host && host->resolve && host->resolve(host->ctx, dll, name, ord, &v)) {
      if (!v) return osFail(d, OS_E_EXPORT_MISSING, 0, 0, "the host registry answered %.80s with a null address", dll);
      *va = v; *mod = UINT32_MAX;
      return osOkay(d);
    }
    return name ? osFail(d, OS_E_EXPORT_MISSING, 0, 0, "%.80s!%.120s: no such module loaded, not in the host registry", dll, name)
                : osFail(d, OS_E_EXPORT_MISSING, ord, 0, "%.80s!#%u: no such module loaded, not in the host registry", dll, ord);
  }
  OsExport x; OsErr e = name ? osExportByName(&m->img, name, &x, d) : osExportByOrdinal(&m->img, ord, &x, d);
  if (e) return e;
  if (!x.forward) {
    *va = m->base + x.rva;
    for (uint32_t i = 0; i < s->nmodules; i++) if (s->module[i] == m) *mod = i;
    return osOkay(d);
  }
  if (depth >= 16) return osFail(d, OS_E_FORWARD_CYCLE, x.rva, 0, "forwarder '%.100s' is in a cycle or a chain of more than 16", x.forward);
  const char *dot = strrchr(x.forward, '.'); char target[128]; size_t n = (size_t)(dot - x.forward);
  if (n + 5 > sizeof target) return osFail(d, OS_E_FORWARDER, x.rva, 0, "forwarder module name in '%.100s' is too long", x.forward);
  memcpy(target, x.forward, n); memcpy(target + n, ".dll", 5); // a forwarder names its module without the extension
  if (n > 4 && osNameEq(target + n - 4, ".dll.dll")) target[n] = 0; // unless it does
  return dot[1] == '#' ? resolve(s, host, target, NULL, (uint32_t)strtoul(dot + 2, NULL, 10), va, mod, depth + 1, d)
                       : resolve(s, host, target, dot + 1, 0, va, mod, depth + 1, d);
}
OsErr osExportResolve(const OsSpace *s, const OsResolver *host, const char *dll, const char *name, uint32_t ord, uint64_t *va, uint32_t *mod, OsDiag *d) {
  return resolve(s, host, dll, name, ord, va, mod, 0, d);
}

// Imports
void osImportFree(OsImportTable *t) { free(t->rows); memset(t, 0, sizeof *t); }
static OsErr add(OsImportTable *t, OsImport r, OsDiag *d) {
  if (t->n == t->cap) {
    uint32_t cap = t->cap ? t->cap * 2 : 256; OsImport *p = realloc(t->rows, cap * sizeof *p);
    if (!p) return osFail(d, OS_E_NOMEM, 0, cap, "out of memory");
    t->rows = p; t->cap = cap;
  }
  t->rows[t->n++] = r;
  return OS_OK;
}
static int dllName(const OsImage *m, uint32_t rva) { // printable and short, and not a piece of the headers (RVA 0 reads "MZ")
  size_t n = 0; const char *s = rva >= m->header_size ? osPeStr(m, rva) : NULL;
  if (!s) return 0;
  for (; s[n]; n++) if (s[n] <= ' ' || s[n] > '~' || n >= 127) return 0;
  return n > 0;
}
// One import name table and its address table. `seen`: a bit for each slot of the IAT directory.
static OsErr thunks(const OsImage *m, uint32_t mod, OsImportSource src, const char *dll, uint32_t names, uint32_t iat, uint8_t *seen, OsImportTable *t, OsDiag *d) {
  OsDir a = m->dir[OS_DIR_IAT];
  for (uint32_t i = 0;; i++) {
    uint64_t nr = (uint64_t)names + 8ull * i, ar = (uint64_t)iat + 8ull * i;
    const uint8_t *p = nr <= UINT32_MAX ? osPePtr(m, (uint32_t)nr, 8) : NULL;
    if (!p) return osFail(d, OS_E_IMPORT_DIR, nr, i, "%.80s: import name table runs out of the file-backed image at 0x%llx", dll, LL(nr));
    uint64_t v = rd64(p);
    if (!v) return OS_OK;
    const OsSection *s = ar <= UINT32_MAX ? osPeSection(m, (uint32_t)ar) : NULL;
    if (!s || ar + 8 > (uint64_t)s->va + s->map_size) return osFail(d, OS_E_IMPORT_DIR, ar, i, "%.80s: address slot %u at 0x%llx is outside every section", dll, i, LL(ar));
    OsImport r = {.module = mod, .source = src, .dll = dll, .iat_rva = (uint32_t)ar, .target_module = UINT32_MAX};
    if (v >> 63) {
      if (v & 0x7fffffffffff0000ull) return osFail(d, OS_E_IMPORT_DIR, nr, v, "%.80s: ordinal thunk 0x%llx has reserved bits set", dll, LL(v));
      r.ordinal = (uint32_t)(v & 0xffff);
    } else {
      const uint8_t *h = v < 0x80000000ull ? osPePtr(m, (uint32_t)v, 2) : NULL;
      r.name = h ? osPeStr(m, (uint32_t)v + 2) : NULL;
      if (!r.name || !*r.name || strlen(r.name) > MAX_NAME) return osFail(d, OS_E_IMPORT_DIR, nr, v, "%.80s: name thunk 0x%llx is not a hint and name in the image", dll, LL(v));
      r.hint = rd16(h);
    }
    if (ar >= a.rva && ar - a.rva < a.size) {
      uint32_t k = (uint32_t)(ar - a.rva);
      if (k & 7) return osFail(d, OS_E_IMPORT_DIR, ar, 0, "%.80s: address slot 0x%llx is not aligned in the IAT", dll, LL(ar));
      if (seen[k / 64] >> (k / 8 % 8) & 1) return osFail(d, OS_E_IMPORT_DIR, ar, 0, "%.80s: address slot 0x%llx has two imports", dll, LL(ar));
      seen[k / 64] |= (uint8_t)(1u << (k / 8 % 8));
    }
    OsErr e = add(t, r, d);
    if (e) return e;
  }
}
static OsErr descriptor(const OsImage *m, uint32_t mod, OsImportSource src, const uint8_t *p, uint32_t rva, uint8_t *seen, OsImportTable *t, OsDiag *d) {
  uint32_t ilt = rd32(p), stamp = rd32(p + 4), name = rd32(p + 12), iat = rd32(p + 16); const char *dll = osPeStr(m, name);
  if (!dllName(m, name)) return osFail(d, OS_E_IMPORT_DIR, rva, name, "import descriptor 0x%x: module name 0x%x is not a name", rva, name);
  if (!iat) return osFail(d, OS_E_IMPORT_DIR, rva, 0, "import descriptor 0x%x (%.80s) has no address table", rva, dll);
  if (!ilt && stamp) return osFail(d, OS_E_IMPORT_DIR, rva, stamp, "import descriptor 0x%x (%.80s) is bound and has no name table", rva, dll);
  t->descriptors++;
  return thunks(m, mod, src, dll, ilt ? ilt : iat, iat, seen, t, d);
}
static int plausible(const OsImage *m, uint32_t rva) {
  const uint8_t *p = osPePtr(m, rva, 20);
  if (!p || !rd32(p) || rd32(p + 4) || rd32(p + 8) || !dllName(m, rd32(p + 12))) return 0;
  const uint8_t *n = osPePtr(m, rd32(p), 8), *a = osPePtr(m, rd32(p + 16), 8);
  OsDir t = m->dir[OS_DIR_IAT];
  return n && a && rd64(n) == rd64(a) && rd32(p + 16) - t.rva < t.size; // unbound, and in the IAT the header names
}
static OsErr collect(const OsImage *m, uint32_t mod, uint32_t flags, uint8_t *seen, OsImportTable *t, OsDiag *d) {
  OsDir im = m->dir[OS_DIR_IMPORT], a = m->dir[OS_DIR_IAT], dl = m->dir[OS_DIR_DELAY]; OsErr e; uint32_t found = 0;
  const uint8_t *iat = a.size ? osPePtr(m, a.rva, a.size) : NULL;
  if (a.size && (!iat || a.size & 7)) return osFail(d, OS_E_IMPORT_DIR, a.rva, a.size, "IAT 0x%x + 0x%x is not file-backed or not whole slots", a.rva, a.size);
  if (im.rva) for (;; found++) {
    uint64_t rva = (uint64_t)im.rva + 20ull * found; const uint8_t *p = rva <= UINT32_MAX ? osPePtr(m, (uint32_t)rva, 20) : NULL;
    static const uint8_t end[20];
    if (!p) return osFail(d, OS_E_IMPORT_DIR, rva, 0, "import directory has no terminator before 0x%llx", LL(rva));
    if (!memcmp(p, end, 20)) break;
    if ((e = descriptor(m, mod, OS_IMPORT_DIRECTORY, p, (uint32_t)rva, seen, t, d))) return e;
  }
  if (!found && im.rva && a.size && flags & OS_IMPORT_RECOVER) {
    uint32_t first = im.rva;
    while (first >= 20 && plausible(m, first - 20)) first -= 20;
    for (uint32_t r = first; r < im.rva; r += 20) if ((e = descriptor(m, mod, OS_IMPORT_RECOVERED, osPePtr(m, r, 20), r, seen, t, d))) return e;
  }
  for (uint32_t k = 0, missing = 0, at = 0; k <= a.size / 8; k++) {
    if (k == a.size / 8) { if (missing) return osFail(d, OS_E_IMPORT_SCRUBBED, at, missing, "%u IAT slots belong to no import descriptor (first 0x%x): the import directory was scrubbed", missing, at); break; }
    if (rd64(iat + 8 * k) && !(seen[k / 8] >> (k % 8) & 1) && !missing++) at = a.rva + 8 * k;
  }
  if (dl.rva) for (uint32_t i = 0;; i++) {
    uint64_t rva = (uint64_t)dl.rva + 32ull * i; const uint8_t *p = rva <= UINT32_MAX ? osPePtr(m, (uint32_t)rva, 32) : NULL;
    if (!p) return osFail(d, OS_E_IMPORT_DIR, rva, 0, "delay-import directory has no terminator before 0x%llx", LL(rva));
    if (!rd32(p + 4)) break;
    if (rd32(p) != 1) return osFail(d, OS_E_DELAY_ATTR, rva, rd32(p), "delay-import descriptor 0x%llx has attributes 0x%x, only 1 (addresses are RVAs) is supported", LL(rva), rd32(p));
    const char *dll = osPeStr(m, rd32(p + 4));
    if (!dllName(m, rd32(p + 4)) || !rd32(p + 12) || !rd32(p + 16)) return osFail(d, OS_E_IMPORT_DIR, rva, rd32(p + 4), "delay-import descriptor 0x%llx is malformed", LL(rva));
    t->delay_descriptors++;
    if ((e = thunks(m, mod, OS_IMPORT_DELAY, dll, rd32(p + 16), rd32(p + 12), seen, t, d))) return e;
  }
  return osOkay(d);
}
OsErr osImportCollect(const OsImage *m, uint32_t mod, uint32_t flags, OsImportTable *t, OsDiag *d) {
  uint8_t *seen = calloc(1, m->dir[OS_DIR_IAT].size / 64 + 1);
  if (!seen) return osFail(d, OS_E_NOMEM, 0, 0, "out of memory");
  OsErr e = collect(m, mod, flags, seen, t, d);
  free(seen);
  return e;
}

// Makes the 4 KiB units under a module's slots writable, writes them, and puts every unit's section rights back.
static OsErr writeSlots(OsSpace *s, uint32_t mod, const OsImportTable *t, int delay, OsDiag *d) {
  OsModule *m = s->module[mod]; const OsMemOps *o = &s->mem; uint32_t units = (uint32_t)(m->img.image_size / OS_MEM_UNIT), done = 0;
  uint8_t *touch = calloc(1, units + 1); OsErr e = OS_OK;
  if (!touch) return osFail(d, OS_E_NOMEM, 0, units, "out of memory");
  for (uint32_t i = 0; i < t->n; i++) if (t->rows[i].module == mod && (delay || t->rows[i].source != OS_IMPORT_DELAY))
    touch[t->rows[i].iat_rva / OS_MEM_UNIT] = touch[(t->rows[i].iat_rva + 7) / OS_MEM_UNIT] = 1;
  for (; !e && done < units; done++) if (touch[done]) {
    int me = o->protect(o->ctx, m->base + done * OS_MEM_UNIT, OS_MEM_UNIT, OS_R | OS_W, NULL);
    if (me) { e = osFail(d, OS_E_MEM, m->base + done * OS_MEM_UNIT, (uint64_t)me, "%s: IAT unit cannot be made writable: error %d", m->name, me); break; }
  }
  for (uint32_t i = 0; !e && i < t->n; i++) if (t->rows[i].module == mod && (delay || t->rows[i].source != OS_IMPORT_DELAY))
    e = osGuestWrite(o, m->base + t->rows[i].iat_rva, &t->rows[i].target, 8, d);
  for (uint32_t u = 0; u < done; u++) if (touch[u]) {
    const OsSection *sec = osPeSection(&m->img, u * (uint32_t)OS_MEM_UNIT);
    int me = o->protect(o->ctx, m->base + u * OS_MEM_UNIT, OS_MEM_UNIT, sec->rights, NULL);
    if (me && !e) e = osFail(d, OS_E_MEM, m->base + u * OS_MEM_UNIT, (uint64_t)me, "%s: IAT unit's rights cannot be put back: error %d", m->name, me);
  }
  free(touch);
  return e;
}
OsErr osBind(OsSpace *s, const OsBindOpts *opt, OsImportTable *t, OsDiag *d) {
  if (!s || !opt || !t) return osFail(d, OS_E_ARG, 0, 0, "osBind: null argument");
  memset(t, 0, sizeof *t); OsErr e; const OsImport *first = NULL;
  for (uint32_t i = 0; i < s->nmodules; i++) if (!s->module[i]->bound && (e = osImportCollect(&s->module[i]->img, i, opt->import_flags, t, d))) return e;
  for (uint32_t i = 0; i < t->n; i++) {
    OsImport *r = &t->rows[i]; uint64_t va = 0; uint32_t mod = UINT32_MAX;
    if (r->source == OS_IMPORT_DELAY && !opt->bind_delay) continue;
    e = osExportResolve(s, &opt->host, r->dll, r->name, r->ordinal, &va, &mod, NULL);
    if (!e) { r->target = va; r->target_module = mod; r->provider = mod == UINT32_MAX ? OS_BY_HOST : OS_BY_MODULE; continue; }
    r->why = e;
    if (opt->diagnostic.resolve && opt->diagnostic.resolve(opt->diagnostic.ctx, r->dll, r->name, r->ordinal, &va) && va) { r->target = va; r->provider = OS_BY_DIAGNOSTIC; continue; }
    if (!t->unresolved++) first = r;
  }
  if (t->unresolved) {
    char what[32]; snprintf(what, sizeof what, "#%u", first->ordinal);
    return osFail(d, OS_E_IMPORT_UNRESOLVED, first->iat_rva, t->unresolved, "%u imports unresolved; first: %.60s wants %.60s!%.80s (%s)", t->unresolved, s->module[first->module]->name, first->dll, first->name ? first->name : what, osErrName(first->why));
  }
  for (uint32_t i = 0; i < s->nmodules; i++) if (!s->module[i]->bound) { if ((e = writeSlots(s, i, t, opt->bind_delay, d))) return e; s->module[i]->bound = 1; }
  return osOkay(d);
}
