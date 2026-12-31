// OsMemOps over the runtime's Mem. Title images are host-only memory (gpu = 0).
#include "os_mem_xn.h"
_Static_assert(MEM_LO == OS_MEM_LO && MEM_HI == OS_MEM_HI && MEM_PAGE == OS_MEM_PAGE && MEM_UNIT == OS_MEM_UNIT, "address contract");
_Static_assert(MEM_R == (int)OS_R && MEM_W == (int)OS_W && MEM_X == (int)OS_X && MEM_GUARD == (int)OS_GUARD, "rights");
_Static_assert((int)MEM_FREE_ == (int)OS_FREE && (int)MEM_RESERVED_ == (int)OS_RESERVED && (int)MEM_COMMITTED_ == (int)OS_COMMITTED && (int)MEM_MAPPED_ == (int)OS_MAPPED, "states");
_Static_assert(MEM_OK == 0 && XN_MEM_VERSION == 1, "mem.h version");
static int reserve(void *m, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) { return (int)memReserve(m, va, n, align, lo, hi, out); }
static int release(void *m, uint64_t va, uint64_t n) { return (int)memRelease(m, va, n); }
static int commit(void *m, uint64_t va, uint64_t n, uint32_t rights) {
  int gpu = (rights & OS_GPU) != 0;
  uint32_t r = rights & 15u;
  if (gpu) {
    uint64_t lo = va & ~(MEM_PAGE - 1);
    uint64_t hi = (va + n + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
    va = lo; n = hi - lo;
  }
  return (int)memCommit(m, va, n, r, gpu);
}
static int protect(void *m, uint64_t va, uint64_t n, uint32_t rights, uint32_t *old) { return (int)memProtect(m, va, n, rights, old); }
static void *begin(void *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *bad) { return memHostBegin(m, va, n, access, bad); }
static void end(void *m, uint64_t va, uint64_t n) { memHostEnd(m, va, n); }
static void query(void *m, uint64_t va, OsMemInfo *i) {
  MemInfo x; memQuery(m, va, &x);
  *i = (OsMemInfo){x.base, x.bytes, x.rights, x.state};
}
static int hread(void *m, uint64_t va, void *dst, uint64_t n, uint64_t *bad) { return memHostRead(m, va, dst, n, bad); }
static int hwrite(void *m, uint64_t va, const void *src, uint64_t n, uint64_t *bad) { return memHostWrite(m, va, src, n, bad); }
OsMemOps osMemXn(Mem *m) { return (OsMemOps){m, reserve, release, commit, protect, begin, end, query, hread, hwrite}; }
