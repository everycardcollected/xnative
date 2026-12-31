// Base relocations: one walker validates everything, then applies, so a bad table changes nothing.
#include "os_internal.h"
enum { ABSOLUTE = 0, HIGH = 1, LOW = 2, HIGHLOW = 3, DIR64 = 10 };

// Width in bytes of a type's field, 0 for ABSOLUTE, -1 unknown.
static int width(uint32_t t) { return t == ABSOLUTE ? 0 : t == HIGH || t == LOW ? 2 : t == HIGHLOW ? 4 : t == DIR64 ? 8 : -1; }

OsErr osRelocScan(const OsImage *m, OsRelocStats *st, OsDiag *d) {
  memset(st, 0, sizeof *st);
  OsDir r = m->dir[OS_DIR_RELOC];
  if (!r.size) return osOkay(d);
  const uint8_t *p = osPePtr(m, r.rva, r.size);
  if (!p) return osFail(d, OS_E_RELOC_BLOCK, r.rva, r.size, "relocation table 0x%x + 0x%x is not file-backed", r.rva, r.size);
  for (uint32_t off = 0; off < r.size;) {
    if (r.size - off < 8) return osFail(d, OS_E_RELOC_BLOCK, r.rva + off, r.size - off, "%u stray bytes after the last relocation block", r.size - off);
    uint32_t page = rd32(p + off), n = rd32(p + off + 4);
    if (n < 8 || n & 3 || n > r.size - off) return osFail(d, OS_E_RELOC_BLOCK, r.rva + off, n, "relocation block at 0x%x has size 0x%x (table has 0x%x left)", r.rva + off, n, r.size - off);
    if (page % OS_MEM_UNIT) return osFail(d, OS_E_RELOC_BLOCK, r.rva + off, page, "relocation block page 0x%x is not 4 KiB aligned", page);
    const OsSection *s = osPeSection(m, page);
    uint32_t count = (n - 8) / 2;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t w = rd16(p + off + 8 + 2 * i), t = w >> 12; int k = width(t);
      uint64_t rva = (uint64_t)page + (w & 0xfff);
      if (k < 0) return osFail(d, OS_E_RELOC_TYPE, rva, t, "relocation type %u at RVA 0x%llx is not supported", t, (unsigned long long)rva);
      if (!k) { st->absolute++; if (i + 1 < count) { if (!st->interior_absolute++) st->interior_page = page; } continue; }
      if (!s || rva + (uint32_t)k > (uint64_t)s->va + s->map_size)
        return osFail(d, OS_E_RELOC_RANGE, rva, t, "relocation type %u at RVA 0x%llx is outside the image's sections", t, (unsigned long long)rva);
      if (t == DIR64) st->dir64++; else if (t == HIGHLOW) st->highlow++; else if (t == HIGH) st->high++; else st->low++;
    }
    st->blocks++; off += n;
  }
  return osOkay(d);
}
int osRelocCovers(const OsImage *m, uint32_t rva) {
  OsDir r = m->dir[OS_DIR_RELOC]; const uint8_t *p = r.size ? osPePtr(m, r.rva, r.size) : NULL;
  for (uint32_t off = 0, n; p && r.size - off >= 8; off += n) {
    n = rd32(p + off + 4);
    if (n < 8 || n > r.size - off) return 0;
    if (rd32(p + off) != (rva & ~0xfffu)) continue;
    for (uint32_t i = 0; i < (n - 8) / 2; i++) if (rd16(p + off + 8 + 2 * i) == (DIR64 << 12 | (rva & 0xfff))) return 1;
  }
  return 0;
}
OsErr osRelocApply(const OsMemOps *o, const OsModule *m, OsDiag *d) {
  OsDir r = m->img.dir[OS_DIR_RELOC]; const uint8_t *p = osPePtr(&m->img, r.rva, r.size);
  for (uint32_t off = 0, n; off < r.size; off += n) {
    uint32_t page = rd32(p + off), count; n = rd32(p + off + 4); count = (n - 8) / 2;
    const OsSection *s = osPeSection(&m->img, page);
    if (!s) continue; // the scan allowed only ABSOLUTE entries here
    uint64_t at = m->base + page, span = OS_MEM_UNIT + 8, left = s->va + (uint64_t)s->map_size - page, bad = at;
    if (span > left) span = left;
    uint8_t *q = o->hostBegin(o->ctx, at, span, OS_W, &bad);
    if (!q) return osFail(d, OS_E_MEM, bad, 0, "relocation page 0x%x cannot be written", page);
    for (uint32_t i = 0; i < count; i++) {
      uint32_t w = rd16(p + off + 8 + 2 * i), t = w >> 12; uint8_t *x = q + (w & 0xfff);
      // HIGH, LOW and HIGHLOW are the format's modular 16- and 32-bit sums
      if (t == DIR64) { uint64_t v = rd64(x) + m->delta; memcpy(x, &v, 8); }
      else if (t == HIGHLOW) { uint32_t v = rd32(x) + (uint32_t)m->delta; memcpy(x, &v, 4); }
      else if (t == HIGH) { uint16_t v = (uint16_t)(rd16(x) + (uint16_t)(m->delta >> 16)); memcpy(x, &v, 2); }
      else if (t == LOW) { uint16_t v = (uint16_t)(rd16(x) + (uint16_t)m->delta); memcpy(x, &v, 2); }
    }
    o->hostEnd(o->ctx, at, span);
  }
  return OS_OK;
}
