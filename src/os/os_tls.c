// TLS directory, PEB, TEB and per-thread blocks.
#include "os_internal.h"
#define LL(x) ((unsigned long long)(x))
enum { MAX_ALIGN = 8192, VECTOR = 64 };
#define MAX_BLOCK (256u << 20)

static int inImage(const OsImage *m, uint64_t va, uint32_t *rva) { // a VA of the image as linked
  if (va < m->image_base || va - m->image_base > m->image_size) return 0;
  *rva = (uint32_t)(va - m->image_base);
  return 1;
}
OsErr osTlsParse(const OsImage *m, OsTlsInfo *t, OsDiag *d) {
  memset(t, 0, sizeof *t);
  OsDir x = m->dir[OS_DIR_TLS];
  if (!x.rva && !x.size) return osOkay(d);
  const uint8_t *p = x.size >= 40 ? osPePtr(m, x.rva, 40) : NULL;
  if (!p) return osFail(d, OS_E_TLS_RANGE, x.rva, x.size, "TLS directory 0x%x + 0x%x is short or not file-backed", x.rva, x.size);
  uint64_t start = rd64(p), end = rd64(p + 8), index = rd64(p + 16), list = rd64(p + 24); uint32_t flags = rd32(p + 36), stop = 0;
  t->zero_bytes = rd32(p + 32);
  if (start || end) {
    if (!inImage(m, start, &t->start_rva) || !inImage(m, end, &stop) || stop < t->start_rva)
      return osFail(d, OS_E_TLS_RANGE, start, end, "TLS template [0x%llx, 0x%llx) is reversed or outside the image", LL(start), LL(end));
    t->raw_bytes = stop - t->start_rva;
    const OsSection *s = osPeSection(m, t->start_rva);
    if (t->raw_bytes && (!s || t->raw_bytes > s->map_size - (t->start_rva - s->va))) return osFail(d, OS_E_TLS_RANGE, start, end, "TLS template [0x%llx, 0x%llx) is not inside one section", LL(start), LL(end));
  }
  if ((uint64_t)t->raw_bytes + t->zero_bytes > MAX_BLOCK) return osFail(d, OS_E_TLS_RANGE, t->raw_bytes, t->zero_bytes, "TLS block of 0x%llx bytes is over the 256 MiB limit", LL((uint64_t)t->raw_bytes + t->zero_bytes));
  uint32_t a = flags >> 20 & 15;
  if (a == 15 || flags & ~0x00f00000u) return osFail(d, OS_E_TLS_ALIGN, x.rva + 36, flags, "TLS characteristics 0x%x are not an alignment", flags);
  t->align = a ? 1u << (a - 1) : 16;
  const OsSection *s = inImage(m, index, &t->index_rva) ? osPeSection(m, t->index_rva) : NULL;
  if (!s || !(s->rights & OS_W) || t->index_rva + 4ull > (uint64_t)s->va + s->map_size) return osFail(d, OS_E_TLS_INDEX, index, 0, "AddressOfIndex 0x%llx is not in a writable section", LL(index));
  uint32_t rva;
  if (!list) {
    // Rebasing would turn this null into a wild pointer: a fixup here contradicts it.
    if (osRelocCovers(m, x.rva + 24)) return osFail(d, OS_E_TLS_CALLBACK, x.rva + 24, 0, "AddressOfCallBacks is null but has a base relocation");
  } else for (uint32_t i = 0;; i++) {
    const uint8_t *q = inImage(m, list, &rva) && m->image_size - rva >= 8 * (i + 1) ? osPePtr(m, rva + 8 * i, 8) : NULL;
    if (!q) return osFail(d, OS_E_TLS_CALLBACK, list, i, "TLS callback array 0x%llx is not file-backed at entry %u", LL(list), i);
    uint64_t v = rd64(q);
    if (!v) break;
    if (i == OS_MAX_TLS_CALLBACKS) return osFail(d, OS_E_TLS_LIMIT, list, i, "more than %d TLS callbacks", OS_MAX_TLS_CALLBACKS);
    if (!inImage(m, v, &t->callback_rva[i]) || !osExecutable(m, t->callback_rva[i])) return osFail(d, OS_E_TLS_CALLBACK, v, i, "TLS callback %u, 0x%llx, is not executable code of the image", i, LL(v));
    t->ncallbacks = i + 1;
  }
  t->present = 1;
  return osOkay(d);
}
OsErr osTlsAssign(OsSpace *s, OsDiag *d) {
  OsErr e = osTlsAssignSlots(s, VECTOR, d);
  return e ? e : osOkay(d);
}
OsErr osTlsAssignSlots(OsSpace *s, uint32_t limit, OsDiag *d) {
  for (uint32_t i = 0; i < s->nmodules; i++) {
    OsModule *m = s->module[i]; OsErr e;
    if (!m || !m->tls.present || m->tls_assigned) continue;
    if (s->ntls >= limit) return osFail(d, OS_E_TLS_LIMIT, 0, s->ntls, "more than %u modules with TLS", limit);
    uint32_t index = s->ntls;
    if ((e = osGuestWrite(&s->mem, m->base + m->tls.index_rva, &index, 4, d))) return e;
    m->tls_index = index; m->tls_assigned = 1; s->ntls++;
  }
  return OS_OK;
}
OsErr osTlsRegion(OsSpace *s, uint64_t bytes, uint64_t *at, int late, OsDiag *d) {
  const OsMemOps *o = &s->mem; OsErr e; int me = o->reserve(o->ctx, 0, bytes, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, at);
  if (me) return osFail(d, OS_E_PLACEMENT, 0, (uint64_t)me, "no room for 0x%llx bytes: reserve error %d", LL(bytes), me);
  if ((me = o->commit(o->ctx, *at, bytes, OS_R | OS_W))) e = osFail(d, OS_E_MEM, *at, (uint64_t)me, "commit at 0x%llx: error %d", LL(*at), me);
  else if (late) e = osGuestWriteSpan(o, *at, NULL, bytes, d);
  else e = osGuestWrite(o, *at, NULL, bytes, d);
  if (e && o->release(o->ctx, *at, bytes)) return osFail(d, OS_E_MEM, *at, 0, "reservation 0x%llx could not be released after a failure", LL(*at));
  return e;
}
OsErr osProcessInit(OsSpace *s, const OsModule *title, OsDiag *d) {
  if (s->peb || !title) return osFail(d, OS_E_ARG, s->peb, 0, "osProcessInit: already done, or no title");
  uint64_t at; OsErr e = osTlsRegion(s, OS_MEM_PAGE, &at, 0, d);
  if (e) return e;
  if ((e = osGuestWrite(&s->mem, at + OS_PEB_IMAGE_BASE, &title->base, 8, d)) == OS_OK) { s->peb = at; return osOkay(d); }
  s->mem.release(s->mem.ctx, at, OS_MEM_PAGE);
  return e;
}
OsErr osThreadCreate(OsSpace *s, const OsThreadParams *p, OsThread *t, OsDiag *d) {
  memset(t, 0, sizeof *t);
  if (!s->peb) return osFail(d, OS_E_ARG, 0, 0, "osThreadCreate before osProcessInit");
  if (p->stack_base & 15 || p->stack_limit & (OS_MEM_UNIT - 1) || p->stack_base <= p->stack_limit || p->stack_limit < OS_MEM_LO || p->stack_base > OS_MEM_HI)
    return osFail(d, OS_E_THREAD_STACK, p->stack_base, p->stack_limit, "stack [0x%llx, 0x%llx) is unaligned, reversed or outside the title range", LL(p->stack_limit), LL(p->stack_base));
  for (uint64_t va = p->stack_limit; va < p->stack_base;) {
    OsMemInfo i; s->mem.query(s->mem.ctx, va, &i);
    if (i.state < OS_COMMITTED || (i.rights & (OS_R | OS_W | OS_GUARD)) != (OS_R | OS_W) || i.base + i.bytes <= va) return osFail(d, OS_E_THREAD_STACK, va, i.rights, "stack page 0x%llx is not committed read-write", LL(va));
    va = i.base + i.bytes;
  }
  uint64_t n = OS_TEB_BYTES + VECTOR * 8, off[OS_MAX_MODULES] = {0}; OsErr e;
  for (uint32_t i = 0; i < s->nmodules; i++) {
    const OsTlsInfo *x = &s->module[i]->tls;
    if (!x->present) continue;
    if (!s->module[i]->tls_assigned) return osFail(d, OS_E_TLS_INDEX, i, 0, "%s has TLS but no index: osTlsAssign first", s->module[i]->name);
    off[i] = n = up(n, x->align < 16 ? 16 : x->align); n += (uint64_t)x->raw_bytes + x->zero_bytes;
    if (x->align > MAX_ALIGN) return osFail(d, OS_E_TLS_ALIGN, x->align, 0, "TLS alignment %u", x->align);
  }
  t->reserved_bytes = up(n, OS_MEM_PAGE);
  if ((e = osTlsRegion(s, t->reserved_bytes, &t->reservation, 0, d))) return e;
  uint64_t teb = t->teb = t->reservation; t->tls_vector = teb + OS_TEB_BYTES;
  uint8_t head[0x70] = {0};
  memcpy(head + OS_TEB_STACK_BASE, &p->stack_base, 8); memcpy(head + OS_TEB_STACK_LIMIT, &p->stack_limit, 8);
  memcpy(head + OS_TEB_SELF, &teb, 8); memcpy(head + OS_TEB_PID, &p->pid, 8); memcpy(head + OS_TEB_TID, &p->tid, 8);
  memcpy(head + OS_TEB_TLS, &t->tls_vector, 8); memcpy(head + OS_TEB_PEB, &s->peb, 8); // LastErrorValue is 0
  e = osGuestWrite(&s->mem, teb, head, sizeof head, d);
  for (uint32_t i = 0; !e && i < s->nmodules; i++) {
    const OsModule *m = s->module[i]; const OsTlsInfo *x = &m->tls;
    if (!x->present) continue;
    uint64_t block = teb + off[i]; t->tls_block[m->tls_index] = block;
    // From the loaded image and not the file: pointers in a template are relocated there.
    uint8_t *copy = malloc(x->raw_bytes + 1u);
    if (!copy) { e = osFail(d, OS_E_NOMEM, 0, x->raw_bytes, "out of memory"); break; }
    if (x->raw_bytes && !(e = osGuestRead(&s->mem, m->base + x->start_rva, copy, x->raw_bytes, d))) e = osGuestWrite(&s->mem, block, copy, x->raw_bytes, d);
    free(copy);
    if (!e) e = osGuestWrite(&s->mem, t->tls_vector + 8ull * m->tls_index, &block, 8, d);
  }
  if (!e) return osOkay(d);
  s->mem.release(s->mem.ctx, t->reservation, t->reserved_bytes); memset(t, 0, sizeof *t);
  return e;
}
OsErr osThreadDestroy(OsSpace *s, OsThread *t, OsDiag *d) {
  int e = t->reservation ? s->mem.release(s->mem.ctx, t->reservation, t->reserved_bytes) : -1;
  if (e) return osFail(d, OS_E_MEM, t->reservation, (uint64_t)e, "release of a thread block: error %d", e);
  memset(t, 0, sizeof *t);
  return osOkay(d);
}
