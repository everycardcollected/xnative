// xmem.dll. ASSUMED ABI: no public document gives these prototypes. Each takes the prototype of the public Win32 call it parallels (VirtualAlloc,
// VirtualQuery, AllocateUserPhysicalPages, MapUserPhysicalPages[Scatter]) with 64 KiB pages. Off (and trapping) unless HostOptions.assume_abi; what
// is behind the prototypes is real and tested.
#include "host_int.h"
static void alloc(HostCall *c) { // (bytes, attributes) -> pointer or NULL
  uint64_t n = hostArg(c, 0), v = n && n <= OS_MEM_HI - OS_MEM_LO ? hostMalloc(c->rt, n) : 0;
  if (!v) setWinErr(c, n ? 8 : 87);
  ret(c, v);
}
static void xfree(HostCall *c) { // (pointer, attributes)
  uint64_t v = hostArg(c, 0);
  if (v && hostSize(c->rt, v) < 0) { hostTrap(c, "0x%llx is not an allocation", (unsigned long long)v); return; }
  hostFree(c->rt, v);
}
static const HostPhysOps *phys(HostCall *c) {
  const HostPhysOps *p = &c->rt->o.phys;
  if (!p->pages || !p->free || !p->map || !p->scatter) { hostTrap(c, "HostPhysOps is not set"); return NULL; }
  return p;
}
enum { MAX_PAGES = 1 << 20 };
static uint64_t *list(HostCall *c, uint64_t va, uint64_t n) { uint64_t *l = malloc(n * 8 + 8); if (!gread(c, va, l, n * 8)) { free(l); return NULL; } return l; }
static void fail(HostCall *c, uint32_t e) { setWinErr(c, e); ret32(c, 0); }
static uint64_t encodePfn(uint32_t page64k) {
  // console physical page frame numbers are 4 KiB PFNs (physical_addr >> 12),
  // so 64 KiB pages are strided by 16 (<< 4) and PFN 0 is reserved/unmapped.
  return ((uint64_t)page64k + 1ull) << 4;
}
static bool decodePfn(uint64_t pfn, uint32_t *out) {
  if ((pfn & 0xfull) != 0ull) return false;
  uint64_t idx = pfn >> 4;
  if (idx == 0ull || idx > (uint64_t)HOST_PAGE_NONE) return false;
  *out = (uint32_t)(idx - 1ull);
  return true;
}
static void allocPages(HostCall *c) { // (flags_or_proc, SIZE_T *count, ULONG_PTR *pages) -> BOOL; count becomes what was given
  const HostPhysOps *p = phys(c); if (!p) return;
  uint64_t flags = hostArg(c, 0), n = g64(c, hostArg(c, 1)), out = hostArg(c, 2), k = 0;
  if (!ok(c)) return;
  (void)flags;
  if (!n || n > MAX_PAGES) { fail(c, 87); return; }
  uint64_t *l = malloc(n * 8); uint32_t first = 0;
  if (!p->pages(p->ctx, (uint32_t)n, 1, &first)) for (; k < n; k++) l[k] = encodePfn(first + (uint32_t)k);
  else for (; k < n && !p->pages(p->ctx, 1, 1, &first); k++) l[k] = encodePfn(first);
  if (k && gwrite(c, out, l, k * 8)) p64(c, hostArg(c, 1), k);
  if (!ok(c)) {
    for (uint64_t i = 0; i < k; i++) { uint32_t pg = 0; if (decodePfn(l[i], &pg)) p->free(p->ctx, pg, 1); }
    free(l); return;
  }
  free(l); atomic_fetch_add(&c->rt->phys_pages, k);
  if (!k) { p64(c, hostArg(c, 1), 0); fail(c, 8); } else ret32(c, 1);
}
static void freePages(HostCall *c) {
  // Console ABI: XMemFreePhysicalPages(ULONG_PTR count, PULONG_PTR pages) -> BOOL. Synthetic 3-arg fallback: (flags_or_proc, SIZE_T *count, ULONG_PTR
  // *pages) -> BOOL
  const HostPhysOps *p = phys(c); if (!p) return;
  uint64_t a0 = hostArg(c, 0), a1 = hostArg(c, 1), a2 = hostArg(c, 2), n = 0, pages_va = 0, k = 0;
  int two_arg = (!a2 && a0 <= MAX_PAGES && a1 >= OS_MEM_LO);
  if (two_arg) {
    n = a0; pages_va = a1;
  } else {
    n = g64(c, a1); pages_va = a2;
    if (!ok(c)) return;
  }
  if (!n || n > MAX_PAGES) { fail(c, 87); return; }
  uint64_t *l = list(c, pages_va, n); if (!l) return;
  while (k < n) {
    uint32_t pg = 0;
    if (!decodePfn(l[k], &pg) || p->free(p->ctx, pg, 1)) break;
    k++;
  }
  free(l); atomic_fetch_sub(&c->rt->phys_pages, k);
  if (!two_arg) p64(c, a1, k);
  if (k < n) fail(c, 487); else ret32(c, 1);
}
static bool inside(HostCall *c, uint64_t va, uint64_t n) { // all of it one reservation made through this runtime
  pthread_mutex_lock(&c->rt->region_mu);
  HostRegion *r = hostRegionAt(c->rt, va); const bool good = r && n <= r->bytes - (va - r->base);
  pthread_mutex_unlock(&c->rt->region_mu);
  return good;
}
// Physical pages here are 64 KiB; a 4 KiB view (a PFN that is not a multiple of 16, or a VA that is not 64 KiB aligned) is refused with error 87. The
// first few are logged.
static _Atomic uint32_t g_small_view;
static void smallView(const char *what, uint64_t v) {
  if (atomic_fetch_add(&g_small_view, 1) < 8)
    fprintf(stderr, "xmem: MapUserPhysicalPages refused a 4 KiB view (%s 0x%llx; pages here are 64 KiB): error 87\n", what, (unsigned long long)v);
}
static uint32_t *narrow(HostCall *c, uint64_t va, uint64_t n, bool *bad) { // NULL list or PFN 0: unmap
  uint64_t *l = va ? list(c, va, n) : NULL; uint32_t *o = malloc(n * 4 + 4);
  if (!ok(c)) { free(o); return NULL; }
  for (uint64_t i = 0; i < n; i++) {
    if (!l || l[i] == 0ull) { o[i] = HOST_PAGE_NONE; continue; }
    uint32_t pg = 0;
    if (!decodePfn(l[i], &pg)) { *bad = true; o[i] = HOST_PAGE_NONE; smallView("PFN", l[i]); }
    else o[i] = pg;
  }
  free(l);
  return o;
}
static void mapPages(HostCall *c) { // (address, count, ULONG_PTR *pages or NULL) -> BOOL
  const HostPhysOps *p = phys(c); if (!p) return;
  uint64_t va = hostArg(c, 0), n = hostArg(c, 1); bool bad = false;
  if (n && n <= MAX_PAGES && va % OS_MEM_PAGE) smallView("VA", va);
  if (!n || n > MAX_PAGES || va % OS_MEM_PAGE) { fail(c, 87); return; }
  if (!inside(c, va, n * OS_MEM_PAGE)) { fail(c, 487); return; }
  uint32_t *l = narrow(c, hostArg(c, 2), n, &bad); if (!l) return;
  int e = bad || p->map(p->ctx, va, l, (uint32_t)n, OS_R | OS_W);
  free(l);
  if (e) fail(c, 87); else ret(c, va);
}
static void scatter(HostCall *c) { // (void **addresses, count, ULONG_PTR *pages or NULL) -> BOOL
  const HostPhysOps *p = phys(c); if (!p) return;
  uint64_t n = hostArg(c, 1); bool bad = false; uint32_t err = 0;
  if (!n || n > MAX_PAGES) { fail(c, 87); return; }
  uint64_t *v = list(c, hostArg(c, 0), n); if (!v) return;
  uint32_t *l = narrow(c, hostArg(c, 2), n, &bad); if (!l) { free(v); return; }
  for (uint64_t i = 0; i < n && !err; i++) {
    if (v[i] % OS_MEM_PAGE) smallView("VA", v[i]);
    err = v[i] % OS_MEM_PAGE ? 87 : !inside(c, v[i], OS_MEM_PAGE) ? 487 : 0;
  }
  if (!err && (bad || p->scatter(p->ctx, v, l, (uint32_t)n, OS_R | OS_W))) err = 87;
  free(v); free(l);
  if (err) fail(c, err); else ret32(c, 1);
}
static void vmAlloc(HostCall *c) {
  // Console XMemVirtualAlloc(addr, bytes, type, attributes/partition, protect) takes 5 args; fallback to arg 3 if arg 4 is 0 (for 4-arg synthetic
  // callers).
  uint32_t prot = argU(c, 4);
  if (!prot) prot = argU(c, 3);
  ret(c, hostVirtualAlloc(c, hostArg(c, 0), hostArg(c, 1), argU(c, 2), prot));
}
static void vfree(HostCall *c) { ret32(c, hostVirtualFree(c, hostArg(c, 0), hostArg(c, 1), argU(c, 2))); }
static void vquery(HostCall *c) { ret(c, hostVirtualQuery(c, hostArg(c, 0), hostArg(c, 1), hostArg(c, 2))); } // (address, info, bytes)
static void transfer(HostCall *c) { (void)c; ret32(c, 0); } // HRESULT S_OK: memory partition transfer is a no-op on unified RAM
static void stats(HostCall *c) { // BOOL XMemGetWorkingSetStatistics(DWORD sel /* 0x20000001 */, UINT64 out[15])
  uint32_t sel = argU(c, 0);
  uint64_t out_va = hostArg(c, 1);
  if (!out_va || sel != 0x20000001u) { fail(c, out_va ? 50 : 87); return; }
  uint64_t out[15] = {0};
  uint64_t used = atomic_load(&c->rt->phys_pages) * OS_MEM_PAGE;
  pthread_mutex_lock(&c->rt->region_mu);
  for (uint32_t i = 0; i < c->rt->nregion; i++)
    for (uint64_t at = c->rt->region[i].base, end = at + c->rt->region[i].bytes; at < end;) {
      OsMemInfo m; c->rt->o.mem.query(c->rt->o.mem.ctx, at, &m);
      uint64_t next = m.base + m.bytes < end ? m.base + m.bytes : end;
      if (m.state >= OS_COMMITTED) used += next - at;
      if (next <= at) break;
      at = next;
    }
  pthread_mutex_unlock(&c->rt->region_mu);
  // Report a Series X title's memory budget, 13.5 GiB.
  const uint64_t budget = 13824ull * 1024ull * 1024ull;
  out[0] = budget; out[1] = used;
  out[5] = budget; out[6] = used;
  out[11] = used;
  if (gwrite(c, out_va, out, sizeof out)) ret32(c, 1);
}
static void tools(HostCall *c) { ret32(c, 0); } // no development-kit memory: this is the true answer here
#define X(n, f) {"xmem.dll", n, f, HOST_F_ASSUMED_ABI, "M3.2 memory: confirm the prototype"}
const HostDef host_xmem_defs[] = {X("XMemAlloc", alloc), X("XMemAllocDefault", alloc), X("XMemFree", xfree), X("XMemFreeDefault", xfree), X("XMemAllocatePhysicalPages", allocPages), X("XMemFreePhysicalPages", freePages),
  X("XMemMapPhysicalPages", mapPages), X("XMemMapPhysicalPagesScatter", scatter), X("XMemVirtualAlloc", vmAlloc), X("XMemVirtualFree", vfree), X("XMemVirtualQuery", vquery), X("XMemTransferMemory", transfer),
  X("XMemGetWorkingSetStatistics", stats), X("XMemIsToolsMemAvailable", tools), {0}};
