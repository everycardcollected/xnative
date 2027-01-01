// Parser, mapper, module table.
#include <stdarg.h>
#include "os_internal.h"

static const char *const NAMES[] = {
#define X(n) #n,
  OS_ERRORS(X)
#undef X
};
const char *osErrName(OsErr e) { return (unsigned)e < OS_E_COUNT ? NAMES[e] : "UNKNOWN"; }
OsErr osFail(OsDiag *d, OsErr e, uint64_t at, uint64_t aux, const char *fmt, ...) {
  if (d) {
    d->code = e; d->at = at; d->aux = aux;
    va_list a; va_start(a, fmt); vsnprintf(d->text, sizeof d->text, fmt, a); va_end(a);
  }
  return e;
}
OsErr osOkay(OsDiag *d) { if (d) memset(d, 0, sizeof *d); return OS_OK; }

#define LL(x) ((unsigned long long)(x))

// Image view
const OsSection *osPeSection(const OsImage *m, uint32_t rva) {
  for (uint32_t i = 0; i < m->nsections; i++) if (rva >= m->section[i].va && rva - m->section[i].va < m->section[i].map_size) return &m->section[i];
  return NULL;
}
const uint8_t *osPePtr(const OsImage *m, uint32_t rva, uint32_t bytes) {
  if (rva < m->header_size) return bytes <= m->header_size - rva ? m->file + rva : NULL;
  const OsSection *s = osPeSection(m, rva);
  if (!s) return NULL;
  uint32_t off = rva - s->va;
  return off <= s->file_size && bytes <= s->file_size - off ? m->file + s->raw_off + off : NULL;
}
const char *osPeStr(const OsImage *m, uint32_t rva) {
  const uint8_t *p = osPePtr(m, rva, 1);
  if (!p) return NULL;
  const OsSection *s = rva < m->header_size ? NULL : osPeSection(m, rva);
  uint32_t left = s ? s->file_size - (rva - s->va) : m->header_size - rva;
  return memchr(p, 0, left) ? (const char *)p : NULL;
}
int osExecutable(const OsImage *m, uint32_t rva) { const OsSection *s = osPeSection(m, rva); return s && s->rights & OS_X; }

OsErr osPeParse(const void *file, uint64_t bytes, uint32_t pflags, OsImage *m, OsDiag *d) {
  if (!file || !m) return osFail(d, OS_E_ARG, 0, 0, "osPeParse: null argument");
  memset(m, 0, sizeof *m);
  const uint8_t *f = file;
  if (bytes < 64) return osFail(d, OS_E_TRUNCATED, bytes, 64, "file has %llu bytes, the DOS header needs 64", LL(bytes));
  if (rd16(f) != 0x5a4d) return osFail(d, OS_E_DOS_MAGIC, 0, rd16(f), "DOS magic 0x%04x, expected 0x5a4d", rd16(f));
  uint64_t lf = rd32(f + 0x3c);
  if (lf & 3 || lf < 64) return osFail(d, OS_E_HEADER, 0x3c, lf, "e_lfanew 0x%llx overlaps the DOS header or is not 4-aligned", LL(lf));
  if (lf + 24 > bytes) return osFail(d, OS_E_TRUNCATED, lf, bytes, "PE header at 0x%llx is past the end of the file", LL(lf));
  if (rd32(f + lf) != 0x4550) return osFail(d, OS_E_PE_MAGIC, lf, rd32(f + lf), "PE signature 0x%08x, expected 0x00004550", rd32(f + lf));
  const uint8_t *c = f + lf + 4, *o = c + 20;
  uint32_t machine = rd16(c), nsec = rd16(c + 2), osize = rd16(c + 16);
  if (machine != 0x8664) return osFail(d, OS_E_MACHINE, lf + 4, machine, "machine 0x%04x, expected AMD64 0x8664", machine);
  if (lf + 24 + 2 > bytes) return osFail(d, OS_E_TRUNCATED, lf + 24, bytes, "optional header is past the end of the file");
  if (osize >= 2 && rd16(o) != 0x20b) return osFail(d, OS_E_OPT_MAGIC, lf + 24, rd16(o), "optional header magic 0x%04x, expected PE32+ 0x020b", rd16(o));
  if (osize < 112) return osFail(d, OS_E_OPT_SIZE, lf + 20, osize, "SizeOfOptionalHeader %u, PE32+ needs at least 112", osize);
  uint64_t table = lf + 24 + osize, table_end = table + nsec * 40ull;
  if (table_end > bytes) return osFail(d, OS_E_TRUNCATED, table, bytes, "optional header and section table end at 0x%llx, the file at 0x%llx", LL(table_end), LL(bytes));
  m->ndirs = rd32(o + 108);
  if (m->ndirs > 16 || 112 + 8ull * m->ndirs > osize) return osFail(d, OS_E_OPT_SIZE, lf + 24 + 108, m->ndirs, "%u data directories do not fit an optional header of %u bytes", m->ndirs, osize);
  m->file = f; m->file_bytes = bytes; m->timestamp = rd32(c + 4); m->coff_flags = rd16(c + 18);
  m->entry_rva = rd32(o + 16); m->image_base = rd64(o + 24); m->image_size = rd32(o + 56); m->header_size = rd32(o + 60);
  m->subsystem = rd16(o + 68); m->dll_flags = rd16(o + 70);
  uint32_t sa = rd32(o + 32), fa = rd32(o + 36);
  if (!pow2(sa) || sa < OS_MEM_UNIT) return osFail(d, OS_E_ALIGNMENT, lf + 24 + 32, sa, "SectionAlignment 0x%x is not a power of two of at least 4096", sa);
  if (!pow2(fa) || fa < 512 || fa > 65536 || fa > sa) return osFail(d, OS_E_ALIGNMENT, lf + 24 + 36, fa, "FileAlignment 0x%x is not a power of two in 512..65536 and at most SectionAlignment", fa);
  if (m->image_base % OS_MEM_PAGE) return osFail(d, OS_E_ALIGNMENT, lf + 24 + 24, m->image_base, "ImageBase 0x%llx is not 64 KiB aligned", LL(m->image_base));
  if (!m->image_size || m->image_size % sa) return osFail(d, OS_E_IMAGE_SIZE, lf + 24 + 56, m->image_size, "SizeOfImage 0x%x is zero or not a multiple of SectionAlignment 0x%x", m->image_size, sa);
  if (m->image_base + m->image_size < m->image_base) return osFail(d, OS_E_IMAGE_SIZE, lf + 24 + 56, m->image_size, "ImageBase + SizeOfImage overflows");
  if (m->header_size > bytes) return osFail(d, OS_E_TRUNCATED, lf + 24 + 60, m->header_size, "SizeOfHeaders 0x%x is past the end of the file", m->header_size);
  if (m->header_size < table_end || m->header_size > m->image_size || m->header_size % fa)
    return osFail(d, OS_E_HEADER, lf + 24 + 60, m->header_size, "SizeOfHeaders 0x%x does not cover the section table (0x%llx), exceeds the image, or is not file-aligned", m->header_size, LL(table_end));
  if (!nsec || nsec > OS_MAX_SECTIONS) return osFail(d, OS_E_HEADER, lf + 6, nsec, "%u sections, supported 1..%u", nsec, OS_MAX_SECTIONS);
  uint64_t next = up(m->header_size, sa);
  for (uint32_t i = 0; i < nsec; i++) {
    const uint8_t *p = f + table + 40ull * i;
    OsSection *s = &m->section[i];
    memcpy(s->name, p, 8);
    s->vsize = rd32(p + 8); s->va = rd32(p + 12); s->raw_size = rd32(p + 16); s->raw_off = rd32(p + 20); s->flags = rd32(p + 36);
    uint64_t size = s->vsize ? s->vsize : s->raw_size, map = up(size, OS_MEM_UNIT), at = table + 40ull * i;
    if (!size) return osFail(d, OS_E_SECTION_BOUNDS, at, 0, "section %u '%s' is empty", i, s->name);
    if (s->va % sa) return osFail(d, OS_E_ALIGNMENT, at + 12, s->va, "section %u '%s' RVA 0x%x is not section-aligned", i, s->name, s->va);
    if (s->va + map > m->image_size) return osFail(d, OS_E_SECTION_BOUNDS, at + 8, s->va, "section %u '%s' [0x%x, 0x%llx) exceeds SizeOfImage 0x%x", i, s->name, s->va, LL(s->va + map), m->image_size);
    if (s->va < next) return osFail(d, OS_E_SECTION_OVERLAP, at + 12, s->va, "section %u '%s' RVA 0x%x overlaps what ends at 0x%llx", i, s->name, s->va, LL(next));
    if (s->raw_size) {
      if (s->raw_off % fa) return osFail(d, OS_E_ALIGNMENT, at + 20, s->raw_off, "section %u '%s' file offset 0x%x is not file-aligned", i, s->name, s->raw_off);
      if (s->raw_off < m->header_size || (uint64_t)s->raw_off + s->raw_size > bytes)
        return osFail(d, OS_E_SECTION_BOUNDS, at + 16, s->raw_off, "section %u '%s' raw bytes [0x%x, 0x%llx) are inside the headers or past the file (0x%llx)", i, s->name, s->raw_off, LL((uint64_t)s->raw_off + s->raw_size), LL(bytes));
    }
    s->map_size = (uint32_t)map; s->file_size = s->raw_size < map ? s->raw_size : (uint32_t)map;
    s->rights = (s->flags & 0x40000000u ? OS_R : 0) | (s->flags & 0x80000000u ? OS_W | OS_R : 0) | (s->flags & 0x20000000u ? OS_X : 0); // writable implies readable, as in mem.h
    if (s->flags & 0x10000000u) return osFail(d, OS_E_PROTECTION, at + 36, s->flags, "section %u '%s' is shared between processes: unsupported", i, s->name);
    if ((s->rights & (OS_W | OS_X)) == (OS_W | OS_X) && !(pflags & OS_PARSE_ALLOW_WX))
      return osFail(d, OS_E_PROTECTION, at + 36, s->flags, "section %u '%s' is writable and executable", i, s->name);
    next = up(s->va + map, sa); m->nsections = i + 1;
  }
  for (uint32_t i = 0; i < m->ndirs; i++) {
    OsDir v = {rd32(o + 112 + 8 * i), rd32(o + 116 + 8 * i)};
    m->dir[i] = v;
    if (!v.rva && !v.size) continue;
    uint64_t limit = i == OS_DIR_SECURITY ? bytes : m->image_size; // the certificate table alone is given by file offset
    if (i == 15 || !v.rva || (uint64_t)v.rva + v.size > limit)
      return osFail(d, OS_E_DIRECTORY, lf + 24 + 112 + 8 * i, v.rva, "data directory %u (0x%x, 0x%x bytes) is reserved, without address or outside 0x%llx", i, v.rva, v.size, LL(limit));
  }
  if (m->entry_rva && !osExecutable(m, m->entry_rva)) return osFail(d, OS_E_HEADER, lf + 24 + 16, m->entry_rva, "entry point 0x%x is not in an executable section", m->entry_rva);
  return osOkay(d);
}

// Guest bytes
enum { CHUNK = 1 << 20 };
OsErr osGuestRead(const OsMemOps *o, uint64_t va, void *to, uint64_t n, OsDiag *d) {
  uint64_t bad = va; const void *p = o->hostBegin(o->ctx, va, n, OS_R, &bad);
  if (!p) return osFail(d, OS_E_MEM, bad, 0, "cannot read %llu bytes at 0x%llx (bad 0x%llx)", LL(n), LL(va), LL(bad));
  memcpy(to, p, n); o->hostEnd(o->ctx, va, n);
  return OS_OK;
}
OsErr osGuestWriteSpan(const OsMemOps *o, uint64_t va, const void *from, uint64_t n, OsDiag *d) {
  uint64_t bad = va;
  void *p = o->hostBegin(o->ctx, va, n, OS_W, &bad);
  if (!p) return osFail(d, OS_E_MEM, bad, 0, "cannot write %llu bytes at 0x%llx (bad 0x%llx)", LL(n), LL(va), LL(bad));
  if (from) memcpy(p, from, n); else memset(p, 0, n);
  o->hostEnd(o->ctx, va, n);
  return OS_OK;
}
OsErr osGuestWrite(const OsMemOps *o, uint64_t va, const void *from, uint64_t n, OsDiag *d) {
  for (uint64_t k = 0; k < n; k += CHUNK) { // short brackets
    uint64_t m = n - k < CHUNK ? n - k : CHUNK;
    OsErr e = osGuestWriteSpan(o, va + k, from ? (const uint8_t *)from + k : NULL, m, d);
    if (e) return e;
  }
  return OS_OK;
}

// Modules
void osSpaceInit(OsSpace *s, const OsMemOps *o) { memset(s, 0, sizeof *s); s->mem = *o; }
void osSpaceDestroy(OsSpace *s) {
  while (s->nmodules) if (osUnload(s, s->module[s->nmodules - 1], NULL)) { fprintf(stderr, "os_pe: cannot release module %s\n", s->module[s->nmodules - 1]->name); abort(); }
  if (s->peb && s->mem.release(s->mem.ctx, s->peb, OS_MEM_PAGE)) { fprintf(stderr, "os_pe: cannot release the PEB\n"); abort(); }
  s->peb = 0;
}
int osNameEq(const char *a, const char *b) {
  for (;; a++, b++) {
    int x = *a, y = *b;
    if (x >= 'A' && x <= 'Z') x += 32;
    if (y >= 'A' && y <= 'Z') y += 32;
    if (x != y) return 0;
    if (!x) return 1;
  }
}
OsModule *osFindModule(const OsSpace *s, const char *name) {
  char full[160];
  for (uint32_t i = 0; i < s->nmodules; i++) if (osNameEq(s->module[i]->name, name)) return s->module[i];
  int n = snprintf(full, sizeof full, "%s.dll", name);
  if (n < 0 || n >= (int)sizeof full) return NULL;
  for (uint32_t i = 0; i < s->nmodules; i++) if (osNameEq(s->module[i]->name, full)) return s->module[i];
  return NULL;
}
OsModule *osModuleAt(const OsSpace *s, uint64_t va) {
  for (uint32_t i = 0; i < s->nmodules; i++) if (va - s->module[i]->base < s->module[i]->img.image_size) return s->module[i];
  return NULL;
}
static int placeable(uint64_t base, uint64_t bytes) {
  return base % OS_MEM_PAGE == 0 && base >= OS_MEM_LO && base < OS_MEM_HI && bytes <= OS_MEM_HI - base && (bytes > 1ull << 32 || base >> 32 == (base + bytes - 1) >> 32);
}
static OsErr place(OsSpace *s, OsModule *m, const OsLoadOpts *opt, OsDiag *d) {
  const OsMemOps *o = &s->mem; uint64_t n = m->reserved_bytes, at = 0; int e;
  if (opt->base) {
    if (!placeable(opt->base, n)) return osFail(d, OS_E_PLACEMENT, opt->base, n, "requested base 0x%llx is unaligned, outside [MEM_LO, MEM_HI) or crosses a 4 GiB line", LL(opt->base));
    if ((e = o->reserve(o->ctx, opt->base, n, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &at)) || at != opt->base) return osFail(d, OS_E_PLACEMENT, opt->base, (uint64_t)e, "requested base 0x%llx: reserve error %d", LL(opt->base), e);
  } else {
    if (!opt->force_relocate && placeable(m->img.image_base, n) && !o->reserve(o->ctx, m->img.image_base, n, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &at)) { m->base = at; return OS_OK; }
    if ((e = o->reserve(o->ctx, 0, n, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &at))) return osFail(d, OS_E_PLACEMENT, 0, (uint64_t)e, "no room for 0x%llx bytes: reserve error %d", LL(n), e);
    if (!placeable(at, n)) { o->release(o->ctx, at, n); return osFail(d, OS_E_PLACEMENT, at, n, "the memory adapter chose 0x%llx, which breaks its contract", LL(at)); }
  }
  m->base = at;
  return OS_OK;
}
static OsErr fill(const OsMemOps *o, const OsModule *m, OsDiag *d) {
  OsErr e; int me;
  const OsImage *g = &m->img;
  uint64_t head = up(g->header_size, OS_MEM_UNIT);
  if ((me = o->commit(o->ctx, m->base, head, OS_R | OS_W))) return osFail(d, OS_E_MEM, m->base, (uint64_t)me, "commit of the headers: error %d", me);
  if ((e = osGuestWrite(o, m->base, g->file, g->header_size, d))) return e;
  if (head > g->header_size && (e = osGuestWrite(o, m->base + g->header_size, NULL, head - g->header_size, d))) return e;
  for (uint32_t i = 0; i < g->nsections; i++) {
    const OsSection *s = &g->section[i];
    if ((me = o->commit(o->ctx, m->base + s->va, s->map_size, OS_R | OS_W))) return osFail(d, OS_E_MEM, m->base + s->va, (uint64_t)me, "commit of section '%s': error %d", s->name, me);
    if (s->file_size && (e = osGuestWrite(o, m->base + s->va, g->file + s->raw_off, s->file_size, d))) return e;
    if (s->map_size > s->file_size && (e = osGuestWrite(o, m->base + s->va + s->file_size, NULL, s->map_size - s->file_size, d))) return e;
  }
  if (m->delta && (e = osRelocApply(o, m, d))) return e;
  if ((me = o->protect(o->ctx, m->base, head, OS_R, NULL))) return osFail(d, OS_E_MEM, m->base, (uint64_t)me, "protect of the headers: error %d", me);
  for (uint32_t i = 0; i < g->nsections; i++)
    if ((me = o->protect(o->ctx, m->base + g->section[i].va, g->section[i].map_size, g->section[i].rights, NULL)))
      return osFail(d, OS_E_MEM, m->base + g->section[i].va, (uint64_t)me, "protect of section '%s': error %d", g->section[i].name, me);
  return OS_OK;
}
OsErr osLoad(OsSpace *s, const void *file, uint64_t bytes, const OsLoadOpts *opt, OsModule **out, OsDiag *d) {
  static const OsLoadOpts none;
  if (!s || !file) return osFail(d, OS_E_ARG, 0, 0, "osLoad: null argument");
  if (!opt) opt = &none;
  if (s->nmodules == OS_MAX_MODULES) return osFail(d, OS_E_MODULE_LIMIT, 0, OS_MAX_MODULES, "more than %d modules", OS_MAX_MODULES);
  OsModule *m = calloc(1, sizeof *m); OsErr e;
  if (!m) return osFail(d, OS_E_NOMEM, 0, sizeof *m, "out of memory");
  if ((e = osPeParse(file, bytes, opt->parse_flags, &m->img, d))) goto fail;
  // Everything that can be wrong with the metadata is found before any address is taken.
  uint32_t nf, nn, npd; const char *name = NULL;
  if ((e = osExportCount(&m->img, &nf, &nn, &name, d)) || (e = osRelocScan(&m->img, &m->reloc, d)) || (e = osSehTable(&m->img, &npd, d)) || (e = osTlsParse(&m->img, &m->tls, d))) goto fail;
  if (opt->name) name = opt->name;
  if (!name || !*name || strlen(name) >= sizeof m->name) { e = osFail(d, OS_E_ARG, 0, 0, "the module has no name or one that is too long: pass one in OsLoadOpts"); goto fail; }
  strcpy(m->name, name);
  if (osFindModule(s, name)) { e = osFail(d, OS_E_MODULE_DUP, 0, 0, "module '%s' is already loaded", name); goto fail; }
  m->reserved_bytes = up(m->img.image_size, OS_MEM_PAGE);
  int fixed = m->img.coff_flags & 1 || !m->img.dir[OS_DIR_RELOC].size;
  if ((e = place(s, m, opt, d))) goto fail;
  m->delta = m->base - m->img.image_base;
  if (m->delta && fixed) e = osFail(d, OS_E_RELOC_STRIPPED, m->img.image_base, m->base, "image must move from 0x%llx to 0x%llx but has no relocations", LL(m->img.image_base), LL(m->base));
  if (e || (e = fill(&s->mem, m, d))) {
    if (s->mem.release(s->mem.ctx, m->base, m->reserved_bytes)) osFail(d, OS_E_MEM, m->base, 0, "load failed (%s) and its reservation could not be released", osErrName(e));
    goto fail;
  }
  s->module[s->nmodules++] = m;
  if (out) *out = m;
  return osOkay(d);
fail:
  free(m);
  return e;
}
OsErr osUnload(OsSpace *s, OsModule *m, OsDiag *d) {
  uint32_t i = 0;
  while (i < s->nmodules && s->module[i] != m) i++;
  if (i == s->nmodules) return osFail(d, OS_E_ARG, 0, 0, "osUnload: not a loaded module");
  int e = s->mem.release(s->mem.ctx, m->base, m->reserved_bytes);
  if (e) return osFail(d, OS_E_MEM, m->base, (uint64_t)e, "release of '%s': error %d", m->name, e);
  memmove(&s->module[i], &s->module[i + 1], (s->nmodules - i - 1) * sizeof *s->module);
  s->nmodules--; free(m);
  return osOkay(d);
}
