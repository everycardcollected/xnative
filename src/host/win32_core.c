// Win32 core over POSIX: memory, files, modules, time, strings, unwinding queries, and bcrypt's random numbers.
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "host_int.h"
#include "xn_hunt.h"
#include "xn_fixed_step.h"
void setWinErr(HostCall *c, uint32_t e) { c->t->last_error = e; }
uint32_t winErr(int e) {
  switch (e) { case 0: return 0; case ENOENT: return 2; case ENOTDIR: return 3; case EACCES: case EPERM: case EROFS: case EISDIR: return 5; case EMFILE: case ENFILE: return 4; case ENOMEM: return 8;
    case EEXIST: return 183; case ENOTEMPTY: return 145; case ENOSPC: case EDQUOT: return 112; case EBADF: return 6; case EINVAL: return 87; case ENAMETOOLONG: return 206; }
  return 31; // ERROR_GEN_FAILURE
}
static void lose(HostCall *c, uint32_t e) { setWinErr(c, e); ret(c, 0); }
static void sys(HostCall *c, bool good) { if (!good) setWinErr(c, winErr(errno)); ret32(c, good); }

// Memory
static int rightsOf(uint32_t p, uint32_t *r) {
  switch (p & 0xff) { case 0: if (!(p & 0x00ff8000u)) return 0; *r = OS_R | OS_W; break; case 1: *r = 0; break; case 2: *r = OS_R; break; case 4: case 8: *r = OS_R | OS_W; break; case 0x10: *r = OS_X; break; case 0x20: *r = OS_R | OS_X; break; case 0x40: case 0x80: *r = OS_R | OS_W | OS_X; break; default: return 0; }
  if (p & 0x100) *r |= OS_GUARD;
  // Allow standard PAGE_NOCACHE(0x200), PAGE_WRITECOMBINE(0x400), and console PAGE_GRAPHICS_*(0x800..0x800000).
  return !(p & ~0x00ffffffu);
}
static uint32_t protOf(uint32_t r) {
  uint32_t p = r & OS_W ? (r & OS_X ? 0x40 : 4) : r & OS_R ? (r & OS_X ? 0x20 : 2) : r & OS_X ? 0x10 : 1;
  return r & OS_GUARD ? p | 0x100 : p;
}
HostRegion *hostRegionAt(HostRt *rt, uint64_t va) { for (uint32_t i = 0; i < rt->nregion; i++) if (va >= rt->region[i].base && va - rt->region[i].base < rt->region[i].bytes) return &rt->region[i]; return NULL; }
bool hostRegionAdd(HostRt *rt, uint64_t base, uint64_t n, uint32_t r, int phys) {
  if (rt->nregion == rt->cregion) { rt->cregion = rt->cregion ? rt->cregion * 2 : 64; rt->region = realloc(rt->region, rt->cregion * sizeof *rt->region); }
  rt->region[rt->nregion++] = (HostRegion){base, n, r, phys}; return true;
}
uint64_t hostVirtualAlloc(HostCall *c, uint64_t va, uint64_t n, uint32_t type, uint32_t prot) {
  const OsMemOps *m = &c->rt->o.mem; uint32_t r; uint64_t at = 0;
  // Allow Win32 + console allocation flags: COMMIT(0x1000), RESERVE(0x2000), REPLACE_PLACEHOLDER(0x4000),
  // PLACEHOLDER(0x40000), RESET(0x80000), TOP_DOWN(0x100000), WRITE_WATCH(0x200000), PHYSICAL(0x400000),
  // 64K(0x4000000), GRAPHICS(0x10000000), LARGE_PAGES(0x20000000), TITLE/16MB(0x40000000), 4MB_PAGES(0x80000000).
  if (type & ~0xf47c7000u) { hostTrap(c, "allocation type 0x%x", type); return 0; }
  if (!n || !(type & 0x7000) || !rightsOf(prot, &r) || n > OS_MEM_HI - OS_MEM_LO) { setWinErr(c, 87); return 0; }
  if (va && (va < OS_MEM_LO || va >= OS_MEM_HI || n > OS_MEM_HI - va)) { setWinErr(c, 487); return 0; }
  uint64_t align = (type & 0x80000000u) ? (4ull << 20) : (type & 0x20000000u) ? (2ull << 20) : OS_MEM_PAGE;
  int want_gpu = ((type & 0x10000000u) != 0) || ((prot & 0x007ff000u) != 0);
  uint32_t commit_r = want_gpu ? (r | OS_GPU) : r;
  pthread_mutex_lock(&c->rt->region_mu);
  uint32_t err = 0;
  HostRegion *existing = va ? hostRegionAt(c->rt, va) : NULL;
  if ((type & 0x4000u) && va && existing) {
    // MEM_REPLACE_PLACEHOLDER on an already-reserved placeholder region: reuse underlying mem reservation.
    existing->rights = r;
    if (type & 0x00400000u) existing->phys = 1;
    at = va;
  } else if (!va || type & 0x2000) {
    uint64_t lo = va & ~(OS_MEM_PAGE - 1), size = ((va ? va + n - lo : n) + OS_MEM_PAGE - 1) & ~(OS_MEM_PAGE - 1);
    int e = m->reserve(m->ctx, lo, size, align, 0, 0, &at);
    if (e) err = va ? 487 : 8; else hostRegionAdd(c->rt, at, size, r, (type & 0x00400000u) ? 1 : 0);
    if (!e && !va) va = at;
  } else if (!existing) err = 487;
  uint64_t unit = want_gpu ? OS_MEM_PAGE : OS_MEM_UNIT;
  uint64_t lo = va & ~(unit - 1), hi = (va + n + unit - 1) & ~(unit - 1);
  if (!err) { HostRegion *g = hostRegionAt(c->rt, va); if (!g || hi - g->base > g->bytes) err = 487; }
  if (!err && (type & 0x1000) && m->commit(m->ctx, lo, hi - lo, commit_r)) {
    err = 1455;
    if (at && !(type & 0x4000u)) { m->release(m->ctx, at, c->rt->region[c->rt->nregion - 1].bytes); c->rt->nregion--; }
  }
  pthread_mutex_unlock(&c->rt->region_mu);
  if (err) { setWinErr(c, err); return 0; }
  return (type & 0x6000) && at ? at : lo;
}
bool hostVirtualFree(HostCall *c, uint64_t va, uint64_t n, uint32_t type) {
  const OsMemOps *m = &c->rt->o.mem; uint32_t err = 0; bool trap = false;
  pthread_mutex_lock(&c->rt->region_mu);
  HostRegion *g = hostRegionAt(c->rt, va);
  if (type == 0x8002u || type == 0x8001u) {
    // MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER (0x8002) or MEM_COALESCE_PLACEHOLDERS (0x8001):
    // split/preserve placeholder sub-range while keeping the underlying VA reservation live.
    if (!n || !g || va < g->base || n > g->bytes || (va - g->base) + n > g->bytes) err = 487;
  } else if (type == 0x8000) {
    if (n) err = 87; else if (!g || g->base != va) err = 487;
    else if (m->release(m->ctx, g->base, g->bytes)) err = 487; else *g = c->rt->region[--c->rt->nregion];
  } else if (type == 0x4000) {
    if (!g || (!n && g->base != va)) err = 487;
    else {
      uint64_t lo = va & ~(OS_MEM_UNIT - 1), hi = n ? (va + n + OS_MEM_UNIT - 1) & ~(OS_MEM_UNIT - 1) : g->base + g->bytes;
      if (n > g->bytes || hi - g->base > g->bytes) err = 487;
      else if (!c->rt->o.phys.decommit) trap = true;
      else if (c->rt->o.phys.decommit(c->rt->o.phys.ctx, lo, hi - lo)) err = 487;
    }
  } else err = 87;
  pthread_mutex_unlock(&c->rt->region_mu);
  if (trap) { hostTrap(c, "HostPhysOps.decommit is not set"); return false; }
  if (err) setWinErr(c, err);
  return !err;
}
typedef struct { uint64_t base, abase; uint32_t aprot; uint16_t part, pad; uint64_t size; uint32_t state, prot, type, pad2; } Mbi;
_Static_assert(sizeof(Mbi) == 48 && offsetof(Mbi, size) == 24 && offsetof(Mbi, type) == 40, "MEMORY_BASIC_INFORMATION64 as the x64 one");
uint64_t hostVirtualQuery(HostCall *c, uint64_t va, uint64_t out, uint64_t n) {
  if (n < sizeof(Mbi)) { setWinErr(c, 24); return 0; }
  if (va >= HOST_VA_HI) { setWinErr(c, 87); return 0; }
  OsMemInfo i; c->rt->o.mem.query(c->rt->o.mem.ctx, va, &i);
  Mbi b = {.base = va & ~(OS_MEM_UNIT - 1)}; uint64_t end = i.base + i.bytes;
  const OsModule *mod = c->rt->o.space ? osModuleAt(c->rt->o.space, va) : NULL;
  pthread_mutex_lock(&c->rt->region_mu); HostRegion *g = hostRegionAt(c->rt, va);
  if (g) { b.abase = g->base; b.aprot = protOf(g->rights); if (end > g->base + g->bytes) end = g->base + g->bytes; }
  pthread_mutex_unlock(&c->rt->region_mu);
  if (mod) { b.abase = mod->base; b.aprot = 0x80; }
  b.size = end > b.base ? end - b.base : OS_MEM_UNIT;
  b.state = i.state >= OS_COMMITTED ? 0x1000 : i.state == OS_RESERVED ? 0x2000 : 0x10000;
  b.prot = i.state >= OS_COMMITTED ? protOf(i.rights) : i.state == OS_FREE ? 1 : 0;
  b.type = i.state == OS_FREE ? 0 : mod ? 0x1000000 : 0x20000;
  return gwrite(c, out, &b, sizeof b) ? sizeof b : 0;
}
static void vAlloc(HostCall *c) { ret(c, hostVirtualAlloc(c, hostArg(c, 0), hostArg(c, 1), argU(c, 2), argU(c, 3))); }
static void vFree(HostCall *c) { ret32(c, hostVirtualFree(c, hostArg(c, 0), hostArg(c, 1), argU(c, 2))); }
static void vQuery(HostCall *c) { ret(c, hostVirtualQuery(c, hostArg(c, 0), hostArg(c, 1), hostArg(c, 2))); }
static void vQueryEx(HostCall *c) { if (hostArg(c, 0) != ~0ull) { lose(c, 6); return; } ret(c, hostVirtualQuery(c, hostArg(c, 1), hostArg(c, 2), hostArg(c, 3))); }
static void vProtect(HostCall *c) {
  uint64_t va = hostArg(c, 0), n = hostArg(c, 1), out = hostArg(c, 3); uint32_t r, old = 0;
  if (!n || !rightsOf(argU(c, 2), &r) || va + n < va) { lose(c, 87); return; }
  uint64_t lo = va & ~(OS_MEM_UNIT - 1), hi = (va + n + OS_MEM_UNIT - 1) & ~(OS_MEM_UNIT - 1);
  if (!out) { lose(c, 998); return; }
  if (c->rt->o.mem.protect(c->rt->o.mem.ctx, lo, hi - lo, r, &old)) { lose(c, 487); return; }
  p32(c, out, protOf(old)); ret32(c, 1);
}
static void heapFree(HostCall *c) { uint64_t v = hostArg(c, 0); if (v && hostSize(c->rt, v) < 0) { setWinErr(c, 6); ret(c, v); return; } hostFree(c->rt, v); ret(c, 0); }
static void memStatus(HostCall *c) {
  uint64_t s[8] = {0}, total = 0; size_t z = sizeof total; uint64_t v = hostArg(c, 0);
  if (g32(c, v) != 64) { lose(c, 87); return; }
  sysctlbyname("hw.memsize", &total, &z, NULL, 0);
  unsigned long long freepages = 0; { unsigned int f = 0; size_t fz = sizeof f; if (!sysctlbyname("vm.page_free_count", &f, &fz, NULL, 0)) freepages = f; }
  uint64_t avail = freepages * (uint64_t)getpagesize();
  uint32_t head[2] = {64, total ? (uint32_t)(100 - avail * 100 / total) : 0};
  memcpy(s, head, 8); s[1] = total; s[2] = avail; s[3] = total; s[4] = avail; s[5] = OS_MEM_HI - OS_MEM_LO; s[6] = OS_MEM_HI - OS_MEM_LO;
  if (gwrite(c, v, s, 64)) ret32(c, 1);
}

// Paths: every drive letter is fs_root. A ".." or a second colon is refused.
char *hostPath(HostCall *c, const char *p) {
  if (!c->rt->o.fs_root) { hostTrap(c, "path \"%s\" and HostOptions.fs_root is not set", p); return NULL; }
  if (!strncmp(p, "\\\\?\\", 4) || !strncmp(p, "\\\\.\\", 4)) p += 4;
  // T: and C: are other folders for CreateFile
  if (p[0] && p[1] == ':' && strchr("TtCc", p[0]) && xnHuntCase(XN_HUNT_A37, (unsigned char)p[0], 0) < XN_HUNT_TOLD) fprintf(stderr, "[HUNT_PATH] %s\n", p);
  if (isalpha((unsigned char)p[0]) && p[1] == ':') p += 2;
  size_t n = strlen(c->rt->o.fs_root); char *o = malloc(n + strlen(p) + 2); memcpy(o, c->rt->o.fs_root, n); o[n++] = '/';
  size_t start = n; bool bad = false;
  while (*p == '/' || *p == '\\') p++;
  for (; *p; p++) { if (*p == ':') bad = true; o[n++] = *p == '\\' ? '/' : *p; }
  o[n] = 0;
  for (const char *q = o + start; q; q = strchr(q, '/'), q = q ? q + 1 : NULL) if (!strncmp(q, "..", 2) && (q[2] == '/' || !q[2])) bad = true;
  if (bad) { free(o); errno = ENOENT; return NULL; }
  return o;
}
char *hostPathA(HostCall *c, uint64_t va) { if (!va) { errno = ENOENT; return NULL; } const char *s = gstr(c, 3, va, 4096, NULL); return ok(c) ? hostPath(c, s) : NULL; }
char *hostPathW(HostCall *c, uint64_t va) {
  uint64_t n; if (!va) { errno = ENOENT; return NULL; }
  const uint16_t *w = gwstr(c, 3, va, 4096, &n); char b[16384]; bool bad = false;
  if (!ok(c)) return NULL;
  size_t k = utf16to8(w, n, b, sizeof b - 1, &bad); b[k] = 0;
  if (bad) { errno = ENOENT; return NULL; }
  return hostPath(c, b);
}

// Files
#define PATH(name, get) char *name = get; if (!name) { if (ok(c)) lose(c, winErr(errno)); return; }
static void openAs(HostCall *c, char *p, uint32_t access, uint32_t disp, uint32_t flags) {
  if (flags & 0x40000000u) { free(p); hostTrap(c, "overlapped file"); return; }
  const bool rd = access & 0x80000001u || access & 0x10000000u, wr = access & 0x40000002u || access & 0x10000000u, app = access & 4 && !wr;
  static const int how[6] = {0, O_CREAT | O_EXCL, O_CREAT | O_TRUNC, 0, O_CREAT, O_TRUNC};
  if (disp < 1 || disp > 5) { free(p); setWinErr(c, 87); ret(c, ~0ull); return; }
  struct stat st; const bool was = !stat(p, &st);
  int fl = (wr || app ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY) | (app ? O_APPEND : 0) | how[disp] | O_CLOEXEC;
  if (was && S_ISDIR(st.st_mode)) { free(p); setWinErr(c, 5); ret(c, ~0ull); return; }
  if (!(wr || app) && fl & O_TRUNC) fl = (fl & ~O_ACCMODE) | O_RDWR;
  int fd = open(p, fl, 0666), e = errno; free(p);
  if (fd < 0) { setWinErr(c, disp == 1 && e == EEXIST ? 80 : winErr(e)); ret(c, ~0ull); return; }
  HostObj *o = hostObjNew(c->rt, OBJ_FILE); o->fd = fd; o->manual = rd; o->count = wr || app; o->append = app;
  uint64_t h = hostObjAdd(c->rt, o); if (!h) { hostObjPut(o); setWinErr(c, 4); ret(c, ~0ull); return; }
  setWinErr(c, was && (disp == 2 || disp == 4) ? 183 : 0); ret(c, h);
}
#define OPENPATH(get) char *p = get; if (!p) { if (ok(c)) { setWinErr(c, winErr(errno)); ret(c, ~0ull); } return; }
static void createW(HostCall *c) { uint32_t d = argU(c, 4), f = argU(c, 5); OPENPATH(hostPathW(c, hostArg(c, 0))) openAs(c, p, argU(c, 1), d, f); }
static void createA(HostCall *c) { uint32_t d = argU(c, 4), f = argU(c, 5); OPENPATH(hostPathA(c, hostArg(c, 0))) openAs(c, p, argU(c, 1), d, f); }
static void create2(HostCall *c) { uint64_t x = hostArg(c, 4); uint32_t f = x ? g32(c, x + 8) : 0; OPENPATH(hostPathW(c, hostArg(c, 0))) openAs(c, p, argU(c, 1), argU(c, 3), f); }
static void io(HostCall *c, bool w) {
  uint64_t va = hostArg(c, 1), out = hostArg(c, 3), n = argU(c, 2), k = 0;
  if (hostArg(c, 4)) { hostTrap(c, "OVERLAPPED"); return; }
  if (!ok(c)) return;
  if (out) p32(c, out, 0);
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_FILE); if (!o) { ret32(c, 0); return; }
  if (!(w ? o->count : o->manual)) { hostObjPut(o); lose(c, 5); return; }
  char b[65536]; uint32_t err = 0;
  while (k < n && ok(c)) {
    size_t m = n - k < sizeof b ? n - k : sizeof b;
    if (w && !gread(c, va + k, b, m)) break;
    ssize_t g = w ? write(o->fd, b, m) : read(o->fd, b, m);
    if (g < 0 && errno == EINTR) continue;
    if (g < 0) { err = winErr(errno); break; }
    if (!g) break;
    if (!w && !gwrite(c, va + k, b, (uint64_t)g)) break;
    k += (uint64_t)g;
  }
  hostObjPut(o);
  if (out) p32(c, out, (uint32_t)k);
  if (err) lose(c, err); else ret32(c, 1);
}
static void readFile(HostCall *c) { io(c, false); }
static void writeFile(HostCall *c) { io(c, true); }
static void seekFile(HostCall *c) { // SetFilePointerEx(h, distance, new *, method)
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_FILE); if (!o) { ret32(c, 0); return; }
  uint32_t m = argU(c, 3); off_t at = m > 2 ? (errno = EINVAL, -1) : lseek(o->fd, (off_t)hostArg(c, 1), (int)m); int e = errno; hostObjPut(o);
  if (at < 0) { lose(c, e == EINVAL && m <= 2 ? 131 : winErr(e)); return; }
  if (hostArg(c, 2)) p64(c, hostArg(c, 2), (uint64_t)at);
  ret32(c, 1);
}
static void seekFile32(HostCall *c) { // SetFilePointer(h, low, high *, method) -> low
  uint64_t hi = hostArg(c, 2); int64_t d = hi ? (int64_t)((uint64_t)g32(c, hi) << 32 | argU(c, 1)) : argI(c, 1); uint32_t m = argU(c, 3);
  HostObj *o = hostObj(c, hostArg(c, 0), OBJ_FILE); if (!o) { ret32(c, 0xffffffffu); return; }
  off_t at = m > 2 ? -1 : lseek(o->fd, d, (int)m); hostObjPut(o);
  if (at < 0) { setWinErr(c, m > 2 ? 87 : 131); ret32(c, 0xffffffffu); return; }
  if (hi) p32(c, hi, (uint32_t)(at >> 32)); else if (at >> 32) { setWinErr(c, 87); ret32(c, 0xffffffffu); return; }
  setWinErr(c, 0); ret32(c, (uint32_t)at);
}
#define WITHFILE HostObj *o = hostObj(c, hostArg(c, 0), OBJ_FILE); if (!o) { ret32(c, 0); return; }
static void sizeFile(HostCall *c) { WITHFILE struct stat st; bool g = !fstat(o->fd, &st); hostObjPut(o); if (g) p64(c, hostArg(c, 1), (uint64_t)st.st_size); sys(c, g); }
static void endFile(HostCall *c) { WITHFILE bool g = !ftruncate(o->fd, lseek(o->fd, 0, SEEK_CUR)); int e = errno; hostObjPut(o); errno = e; sys(c, g); }
static void flushFile(HostCall *c) { WITHFILE bool g = !fsync(o->fd); int e = errno; hostObjPut(o); errno = e; sys(c, g); }
static uint64_t ft(struct timespec t) { return (uint64_t)t.tv_sec * 10000000 + (uint64_t)t.tv_nsec / 100 + 116444736000000000ull; }
static struct timespec unft(uint64_t f) { int64_t v = (int64_t)(f - 116444736000000000ull); int64_t s = v / 10000000, r = v % 10000000; if (r < 0) r += 10000000, s--; return (struct timespec){(time_t)s, (long)(r * 100)}; }
static uint32_t attrs(const struct stat *s) { uint32_t a = S_ISDIR(s->st_mode) ? 0x10 : 0x80; return s->st_mode & S_IWUSR ? a : (a & ~0x80u) | 1; }
static void fileTime(HostCall *c) { WITHFILE struct stat s; bool g = !fstat(o->fd, &s); hostObjPut(o); struct timespec t[3] = {s.st_birthtimespec, s.st_atimespec, s.st_mtimespec}; for (int i = 0; g && i < 3; i++) if (hostArg(c, i + 1)) p64(c, hostArg(c, i + 1), ft(t[i])); sys(c, g); }
static void setFileTime(HostCall *c) {
  if (hostArg(c, 1)) { hostTrap(c, "setting a creation time"); return; }
  WITHFILE struct timespec t[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
  for (int i = 0; i < 2; i++) if (hostArg(c, i + 2)) t[i] = unft(g64(c, hostArg(c, i + 2)));
  bool g = ok(c) && !futimens(o->fd, t); int e = errno; hostObjPut(o); errno = e; sys(c, g);
}
static void attrsOf(HostCall *c, char *p) { struct stat s; int e = stat(p, &s); free(p); if (e) { setWinErr(c, winErr(errno)); ret32(c, 0xffffffffu); } else ret32(c, attrs(&s)); }
static void attrsW(HostCall *c) { char *p = hostPathW(c, hostArg(c, 0)); if (p) attrsOf(c, p); else if (ok(c)) { setWinErr(c, 2); ret32(c, 0xffffffffu); } }
static void attrsA(HostCall *c) { char *p = hostPathA(c, hostArg(c, 0)); if (p) attrsOf(c, p); else if (ok(c)) { setWinErr(c, 2); ret32(c, 0xffffffffu); } }
typedef struct { uint32_t attr, ct[2], at[2], mt[2], hi, lo; } AttrData;
_Static_assert(sizeof(AttrData) == 36, "WIN32_FILE_ATTRIBUTE_DATA");
static void attrsEx(HostCall *c) {
  if (argU(c, 1)) { lose(c, 87); return; }
  PATH(p, hostPathW(c, hostArg(c, 0))) struct stat s; int e = stat(p, &s); free(p); if (e) { sys(c, false); return; }
  uint64_t t[3] = {ft(s.st_birthtimespec), ft(s.st_atimespec), ft(s.st_mtimespec)}; AttrData d = {.attr = attrs(&s), .hi = (uint32_t)((uint64_t)s.st_size >> 32), .lo = (uint32_t)s.st_size};
  memcpy(d.ct, &t[0], 8); memcpy(d.at, &t[1], 8); memcpy(d.mt, &t[2], 8);
  if (gwrite(c, hostArg(c, 2), &d, 36)) ret32(c, 1);
}
static void setAttrs(HostCall *c) {
  uint32_t a = argU(c, 1); if (a & ~0x81u) { hostTrap(c, "file attributes 0x%x", a); return; }
  PATH(p, hostPathW(c, hostArg(c, 0))) struct stat s; bool g = !stat(p, &s) && !chmod(p, (mode_t)(a & 1 ? s.st_mode & 07777 & ~0222 : (s.st_mode & 07777) | 0200)); free(p); sys(c, g);
}
static void mkDir(HostCall *c) { PATH(p, hostPathW(c, hostArg(c, 0))) bool g = !mkdir(p, 0777); int e = errno; if (!g && e == ENOENT) e = ENOTDIR; free(p); errno = e; sys(c, g); }
static void rmDir(HostCall *c) { PATH(p, hostPathW(c, hostArg(c, 0))) bool g = !rmdir(p); int e = errno; free(p); errno = e; sys(c, g); }
static void delFile(HostCall *c) { PATH(p, hostPathW(c, hostArg(c, 0))) struct stat s; bool g = false; int e; if (!stat(p, &s) && S_ISDIR(s.st_mode)) e = EACCES; else { g = !unlink(p); e = errno; } free(p); errno = e; sys(c, g); }
static void moveFile(HostCall *c) {
  uint32_t f = argU(c, 2); if (f & ~0xbu || !hostArg(c, 1)) { hostTrap(c, "MoveFileEx flags 0x%x", f); return; }
  PATH(a, hostPathW(c, hostArg(c, 0))) char *b = hostPathW(c, hostArg(c, 1)); if (!b) { free(a); if (ok(c)) lose(c, 3); return; }
  bool g = !(f & 1 ? rename(a, b) : renamex_np(a, b, RENAME_EXCL)); int e = errno; free(a); free(b); errno = e; sys(c, g);
}

// Modules. A title module's handle is its base; a host DLL's is in [HOST_MODULE_VA, 1 TiB), one per DLL name of the registry.
static uint64_t hostModule(HostCall *c, const char *name) {
  char low[96], low2[96]; if (strlen(name) > 80) return 0;
  const char *f = hostFamily(name, low);
  for (int pass = 0; pass < 2; pass++)
    for (uint32_t i = 0; i < hostCount(c->rt->reg); i++) { const char *g = hostFamily(hostEntry(c->rt->reg, i)->dll, low2); if (pass ? !strcmp(f, g) : !strcmp(low, low2)) return HOST_MODULE_VA + (uint64_t)i * OS_MEM_PAGE; }
  return 0;
}
static const char *moduleName(HostCall *c, uint64_t h) {
  if (h >= HOST_MODULE_VA && h < HOST_VA_HI && h % OS_MEM_PAGE == 0) { const HostThunkEntry *e = hostEntry(c->rt->reg, (uint32_t)((h - HOST_MODULE_VA) / OS_MEM_PAGE)); return e ? e->dll : NULL; }
  const OsSpace *s = c->rt->o.space;
  for (uint32_t i = 0; s && i < s->nmodules; i++) if (s->module[i]->base == h) return s->module[i]->name;
  return NULL;
}
static uint64_t title(HostCall *c) { const OsSpace *s = c->rt->o.space; return s && s->nmodules ? s->module[0]->base : 0; }
static uint64_t findModule(HostCall *c, const char *n) {
  const char *b = n; for (const char *p = n; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
  const OsModule *m = c->rt->o.space ? osFindModule(c->rt->o.space, b) : NULL;
  return m ? m->base : hostModule(c, b);
}
static const char *name8(HostCall *c, uint64_t va, bool wide, char b[1024]) {
  if (!wide) { snprintf(b, 1024, "%s", gstr(c, 0, va, 1000, NULL)); return b; }
  uint64_t n; const uint16_t *w = gwstr(c, 0, va, 300, &n); b[utf16to8(w, n, b, 1023, NULL)] = 0; return b;
}
static void handleOf(HostCall *c, bool wide) {
  uint64_t v = hostArg(c, 0), h; char b[1024];
  if (!v) { if (!(h = title(c))) hostTrap(c, "HostOptions.space has no title module"); ret(c, h); return; }
  h = findModule(c, name8(c, v, wide, b)); if (!h && ok(c)) setWinErr(c, 126);
  ret(c, h);
}
static void load(HostCall *c, bool wide) {
  uint64_t h = hostArg(c, 0) ? 0 : ~0ull; char b[1024];
  if (h) { lose(c, 87); return; }
  h = findModule(c, name8(c, hostArg(c, 0), wide, b));
  if (!h && ok(c)) {
    if (c->rt->o.fs_root) { char *p = hostPath(c, b); bool there = p && !access(p, F_OK); free(p); if (there) { hostTrap(c, "loading %s at run time", b); return; } }
    setWinErr(c, 126);
  }
  ret(c, h);
}
static void handleA(HostCall *c) { handleOf(c, false); } static void handleW(HostCall *c) { handleOf(c, true); }
static void loadA(HostCall *c) { load(c, false); } static void loadW(HostCall *c) { load(c, true); }
static void freeLib(HostCall *c) { if (moduleName(c, hostArg(c, 0))) ret32(c, 1); else lose(c, 6); } // modules stay loaded: a reference is only ever given back
static void noThreadCalls(HostCall *c) { if (!moduleName(c, hostArg(c, 0))) { lose(c, 126); return; } c->rt->disabled_thread_calls++; ret32(c, 1); }
static void procAddr(HostCall *c) {
  const uint64_t n = hostArg(c, 1); const char *m = moduleName(c, hostArg(c, 0)); uint64_t va = 0; uint32_t which; OsDiag d;
  if (!m) { lose(c, hostArg(c, 0) ? 126 : 127); return; }
  const char *s = n >> 16 ? gstr(c, 0, n, 4096, NULL) : NULL; if (!ok(c)) return;
  if (hostArg(c, 0) >= HOST_MODULE_VA || !c->rt->o.space) { if (!hostResolve(c->rt->reg, m, s, s ? 0 : (uint32_t)n, &va)) va = 0; }
  else { OsResolver r = hostResolver(c->rt); if (osExportResolve(c->rt->o.space, &r, m, s, s ? 0 : (uint32_t)n, &va, &which, &d)) va = 0; }
  if (!va) setWinErr(c, 127);
  ret(c, va);
}
static void fileName(HostCall *c, bool wide) {
  uint64_t h = hostArg(c, 0) ? hostArg(c, 0) : title(c), out = hostArg(c, 1); uint32_t cap = argU(c, 2); const char *m = moduleName(c, h); char p[300]; uint16_t w[300];
  if (!m) { lose(c, 126); return; }
  int n = snprintf(p, sizeof p, "G:\\%s", m); if (!cap) { lose(c, 122); return; }
  uint32_t k = (uint32_t)n < cap ? (uint32_t)n : cap - 1; for (int i = 0; i < n; i++) w[i] = (uint8_t)p[i];
  if (wide) { gwrite(c, out, w, 2ull * k); p16(c, out + 2ull * k, 0); } else { gwrite(c, out, p, k); p8(c, out + k, 0); }
  if ((uint32_t)n >= cap) { setWinErr(c, 122); ret32(c, cap); } else { setWinErr(c, 0); ret32(c, (uint32_t)n); }
}
static void fileNameA(HostCall *c) { fileName(c, false); } static void fileNameW(HostCall *c) { fileName(c, true); }

// Process
static void pid(HostCall *c) { ret32(c, 4 * ((uint32_t)getpid() & 0xffffff)); }
static void pidOf(HostCall *c) { if (hostArg(c, 0) == ~0ull) pid(c); else lose(c, 6); }
static void startup(HostCall *c) { uint32_t s[26] = {104}; gwrite(c, hostArg(c, 0), s, 104); } // STARTUPINFOW: no title, no window hints
static void killSelf(HostCall *c) { if (hostArg(c, 0) != ~0ull && hostArg(c, 0)) { lose(c, 6); return; } hostExit(c, "TerminateProcess", argI(c, 1), NULL); }
static void feature(HostCall *c) { uint32_t f = argU(c, 0); ret32(c, f < 64 && c->rt->o.cpu_features >> f & 1); }
static int prioOf(HostCall *c, uint64_t h, HostObj **o) { *o = NULL; if (h == ~1ull) return 1; *o = hostObj(c, h, OBJ_THREAD); return *o != NULL; }
#ifdef __APPLE__
static qos_class_t winPrioToQos(int p) {
  if (p >= 1) return QOS_CLASS_USER_INTERACTIVE; // THREAD_PRIORITY_ABOVE_NORMAL(1), HIGHEST(2), TIME_CRITICAL(15)
  if (p == 0) return QOS_CLASS_USER_INITIATED;   // THREAD_PRIORITY_NORMAL(0)
  if (p >= -2) return QOS_CLASS_UTILITY;         // THREAD_PRIORITY_BELOW_NORMAL(-1), LOWEST(-2)
  return QOS_CLASS_BACKGROUND;                   // THREAD_PRIORITY_IDLE(-15)
}
#endif
static void setPrio(HostCall *c) {
  HostObj *o; int p = argI(c, 1); if (!prioOf(c, hostArg(c, 0), &o)) { ret32(c, 0); return; }
  if (p != 15 && p != -15 && (p < -2 || p > 2)) { if (o) hostObjPut(o); lose(c, 87); return; }
  pthread_t self = pthread_self(), th = self; bool live = true;
  if (o) { pthread_mutex_lock(&c->rt->wait_mu); o->prio = p; live = !o->signaled; th = o->th; }
#ifdef __APPLE__
  // avoid pthread_setschedparam, which opts the thread out of QoS scheduling on Apple Silicon.
  const bool apply_self = live && (!o || pthread_equal(th, self));
  if (o) { pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o); } else c->t->handle = (uint64_t)(uint32_t)p;
  if (apply_self) pthread_set_qos_class_self_np(winPrioToQos(p), 0);
  ret32(c, 1);
#else
  struct sched_param s; int policy;
  if (live && !pthread_getschedparam(th, &policy, &s)) { // the host's range for the policy, the middle being THREAD_PRIORITY_NORMAL
    int lo = sched_get_priority_min(policy), hi = sched_get_priority_max(policy), mid = (lo + hi) / 2, q = p > 2 ? hi : p < -2 ? lo : mid + p * (hi - lo) / 8;
    s.sched_priority = q; pthread_setschedparam(th, policy, &s);
  }
  if (o) { pthread_mutex_unlock(&c->rt->wait_mu); hostObjPut(o); } else c->t->handle = (uint64_t)(uint32_t)p;
  ret32(c, 1);
#endif
}
static void getPrio(HostCall *c) { HostObj *o; if (!prioOf(c, hostArg(c, 0), &o)) { ret32(c, 0x7fffffff); return; } ret32(c, o ? (uint32_t)o->prio : (uint32_t)c->t->handle); if (o) hostObjPut(o); }
static void cmdLine(HostCall *c) { HostRt *rt = c->rt; pthread_mutex_lock(&rt->mu); if (!rt->cmd_va) rt->cmd_va = gdup(c, rt->o.command_line, strlen(rt->o.command_line) + 1); pthread_mutex_unlock(&rt->mu); ret(c, rt->cmd_va); }
static void debugger(HostCall *c) { ret32(c, 0); } // no debugger is attached to the title's process
static void say(HostCall *c, const char *s) { if (c->rt->o.log) c->rt->o.log(c->rt->o.log_ctx, s); else fprintf(stderr, "title: %s", s); }
static void debugA(HostCall *c) { const char *s = gstr(c, 0, hostArg(c, 0), 1 << 20, NULL); if (ok(c)) say(c, s); }
static void debugW(HostCall *c) { uint64_t n; const uint16_t *w = gwstr(c, 0, hostArg(c, 0), 1 << 20, &n); char *b = hostScratch(c->t, 1, n * 3 + 1); b[utf16to8(w, n, b, n * 3, NULL)] = 0; if (ok(c)) say(c, b); }
static void setFilter(HostCall *c) { uint64_t o = c->rt->unhandled_filter; c->rt->unhandled_filter = hostArg(c, 0); ret(c, o); } // for the dispatcher of HostEhOps
static void addVeh(HostCall *c) {
  HostRt *rt = c->rt; uint64_t h = 0; pthread_mutex_lock(&rt->mu);
  if (rt->nveh < 64) { if (argU(c, 0)) { memmove(rt->veh + 1, rt->veh, rt->nveh * 8); rt->veh[0] = hostArg(c, 1); } else rt->veh[rt->nveh] = hostArg(c, 1); rt->nveh++; h = hostArg(c, 1); }
  pthread_mutex_unlock(&rt->mu); ret(c, h);
}
static void delVeh(HostCall *c) {
  HostRt *rt = c->rt; uint32_t i = 0; pthread_mutex_lock(&rt->mu); while (i < rt->nveh && rt->veh[i] != hostArg(c, 0)) i++;
  bool g = i < rt->nveh; if (g) { memmove(rt->veh + i, rt->veh + i + 1, (rt->nveh - i - 1) * 8); rt->nveh--; } pthread_mutex_unlock(&rt->mu); ret32(c, g);
}
static void raise_(HostCall *c) {
  uint64_t p[15]; uint32_t n = argU(c, 2); if (n > 15) n = 15;
  if (n && hostArg(c, 3) && !gread(c, hostArg(c, 3), p, 8ull * n)) return;
  hostRaise(c, argU(c, 0), argU(c, 1), hostArg(c, 3) ? n : 0, p);
}

// Time
uint64_t hostQpc(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 100; }
uint64_t hostFiletime(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return ft(t); }
static XnFixedStep g_fixed; static _Atomic uint64_t g_fixed_base; static _Atomic int g_fixed_on;
void hostFixedStep(uint64_t title_base, int step_on) { atomic_store_explicit(&g_fixed_on, step_on, memory_order_relaxed); atomic_store_explicit(&g_fixed_base, title_base, memory_order_release); }
void hostFixedStepReport(char *out, uint64_t cap) {
  uint64_t at = 0; if (cap) out[0] = 0;
  for (int i = 0; i < XN_FIXED_SEEDS && at < cap; i++) { int w = snprintf(out + at, cap - at, " %x:%u", xn_fixed_seed_rva[i], g_fixed.seed_hits[i]); if (w < 0) return; at += (uint64_t)w; }
}
static void qpc(HostCall *c) {
  uint64_t t = hostQpc(); const uint64_t base = atomic_load_explicit(&g_fixed_base, memory_order_acquire);
  if (__builtin_expect(base != 0, 0)) t = xnFixedQpc(&g_fixed, g64(c, c->r->gpr[OS_RSP]) - base, t, atomic_load_explicit(&g_fixed_on, memory_order_relaxed) != 0);
  p64(c, hostArg(c, 0), t); ret32(c, 1);
}
static void qpf(HostCall *c) { p64(c, hostArg(c, 0), 10000000); ret32(c, 1); }
static void fileTimeNow(HostCall *c) { p64(c, hostArg(c, 0), hostFiletime()); }
static void tick(HostCall *c) { ret(c, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }
typedef struct { uint16_t y, mon, dow, d, h, m, s, ms; } SysTime;
static SysTime st(const struct tm *t, uint32_t ms) { return (SysTime){(uint16_t)(t->tm_year + 1900), (uint16_t)(t->tm_mon + 1), (uint16_t)t->tm_wday, (uint16_t)t->tm_mday, (uint16_t)t->tm_hour, (uint16_t)t->tm_min, (uint16_t)t->tm_sec, (uint16_t)ms}; }
static void now(HostCall *c, bool local) { struct timespec t; struct tm m; clock_gettime(CLOCK_REALTIME, &t); if (local) localtime_r(&t.tv_sec, &m); else gmtime_r(&t.tv_sec, &m); SysTime s = st(&m, (uint32_t)(t.tv_nsec / 1000000)); gwrite(c, hostArg(c, 0), &s, 16); }
static void sysTime(HostCall *c) { now(c, false); } static void localTime(HostCall *c) { now(c, true); }
static void ftToSys(HostCall *c) { uint64_t f = g64(c, hostArg(c, 0)); if (f >> 63) { lose(c, 87); return; } struct timespec t = unft(f); struct tm m; gmtime_r(&t.tv_sec, &m); SysTime s = st(&m, (uint32_t)(t.tv_nsec / 1000000)); if (gwrite(c, hostArg(c, 1), &s, 16)) ret32(c, 1); }
static void sysToFt(HostCall *c) {
  SysTime s; if (!gread(c, hostArg(c, 0), &s, 16)) return;
  static const int days[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}; bool leap = s.y % 4 == 0 && (s.y % 100 || s.y % 400 == 0);
  if (s.y < 1601 || s.y > 30827 || s.mon < 1 || s.mon > 12 || s.d < 1 || s.d > (s.mon == 2 && !leap ? 28 : days[s.mon - 1]) || s.h > 23 || s.m > 59 || s.s > 59 || s.ms > 999) { lose(c, 87); return; }
  struct tm m = {.tm_year = s.y - 1900, .tm_mon = s.mon - 1, .tm_mday = s.d, .tm_hour = s.h, .tm_min = s.m, .tm_sec = s.s};
  p64(c, hostArg(c, 1), ft((struct timespec){timegm(&m), (long)s.ms * 1000000})); ret32(c, 1);
}
static int64_t bias(void) { time_t t = time(NULL); struct tm m; localtime_r(&t, &m); return (int64_t)m.tm_gmtoff * 10000000; } // today's offset, as documented
static void ftLocal(HostCall *c) { uint64_t f = g64(c, hostArg(c, 0)); p64(c, hostArg(c, 1), f + (uint64_t)bias()); ret32(c, 1); }
static void ftUtc(HostCall *c) { uint64_t f = g64(c, hostArg(c, 0)); p64(c, hostArg(c, 1), f - (uint64_t)bias()); ret32(c, 1); }

// Text
static bool codePage(HostCall *c, uint32_t *cp) { if (*cp == 0 || *cp == 3 || *cp == 1) *cp = c->rt->o.acp; if (*cp == 65001 || *cp == 20127) return true; hostTrap(c, "code page %u", *cp); return false; }
static void mbToWc(HostCall *c) { // (cp, flags, src, n, dst, cap)
  uint32_t cp = argU(c, 0), fl = argU(c, 1); int64_t n = argI(c, 3); uint64_t dst = hostArg(c, 4), len; int cap = argI(c, 5); bool bad = false; if (!codePage(c, &cp)) return;
  if (!n || n < -1 || cap < 0 || !hostArg(c, 2) || (cap && !dst)) { lose(c, 87); return; }
  const char *s; if (n < 0) { s = gstr(c, 0, hostArg(c, 2), 1 << 30, &len); len++; } else { len = (uint64_t)n; char *b = hostScratch(c->t, 0, len); gread(c, hostArg(c, 2), b, len); s = b; }
  if (!ok(c)) return;
  if (cp == 20127) for (uint64_t i = 0; i < len; i++) if (s[i] & 0x80) bad = true;
  uint16_t *o = hostScratch(c->t, 1, len * 2 + 2); size_t k = utf8to16(s, len, o, len, &bad);
  if (bad && cp == 20127) { hostTrap(c, "non-ASCII text in code page 20127"); return; }
  if (bad && fl & 8) { lose(c, 1113); return; }
  if (!cap) { ret32(c, (uint32_t)k); return; }
  if (k > (size_t)cap) { lose(c, 122); return; }
  if (gwrite(c, dst, o, k * 2)) ret32(c, (uint32_t)k);
}
static void wcToMb(HostCall *c) { // (cp, flags, src, n, dst, cap, default, used)
  uint32_t cp = argU(c, 0), fl = argU(c, 1); int64_t n = argI(c, 3); uint64_t dst = hostArg(c, 4), len; int cap = argI(c, 5); bool bad = false; if (!codePage(c, &cp)) return;
  if (!n || n < -1 || cap < 0 || !hostArg(c, 2) || (cap && !dst) || (cp == 65001 && (hostArg(c, 6) || hostArg(c, 7)))) { lose(c, 87); return; }
  const uint16_t *s; if (n < 0) { s = gwstr(c, 0, hostArg(c, 2), 1 << 30, &len); len++; } else { len = (uint64_t)n; uint16_t *b = hostScratch(c->t, 0, len * 2); gread(c, hostArg(c, 2), b, len * 2); s = b; }
  if (!ok(c)) return;
  if (cp == 20127) for (uint64_t i = 0; i < len; i++) if (s[i] > 127) { hostTrap(c, "non-ASCII text in code page 20127"); return; }
  char *o = hostScratch(c->t, 1, len * 3 + 1); size_t k = utf16to8(s, len, o, len * 3, &bad);
  if (bad && fl & 0x80) { lose(c, 1113); return; }
  if (!cap) { ret32(c, (uint32_t)k); return; }
  if (k > (size_t)cap) { lose(c, 122); return; }
  if (gwrite(c, dst, o, k)) ret32(c, (uint32_t)k);
}
static void ascii16(HostCall *c, uint64_t va, int cap, const char *s) { uint16_t w[64]; size_t n = strlen(s) + 1; for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i]; if (cap < (int)n) { lose(c, 122); return; } if (gwrite(c, va, w, n * 2)) ret32(c, (uint32_t)n); }
static void userLocale(HostCall *c) { ascii16(c, hostArg(c, 0), argI(c, 1), "en-US"); }
static void userGeo(HostCall *c) { if (!argI(c, 1)) { ret32(c, 3); return; } ascii16(c, hostArg(c, 0), argI(c, 1), "US"); }
static void lcid(HostCall *c) { char b[1024]; if (!hostArg(c, 0)) { ret32(c, 0x409); return; } name8(c, hostArg(c, 0), true, b); if (!strcasecmp(b, "en-US")) ret32(c, 0x409); else if (!b[0]) ret32(c, 0x7f); else hostTrap(c, "locale %s", b); }
// COM's small helpers
static void guidNew(HostCall *c) { uint8_t g[16]; arc4random_buf(g, 16); g[7] = (uint8_t)((g[7] & 15) | 0x40); g[8] = (uint8_t)((g[8] & 63) | 128); if (gwrite(c, hostArg(c, 0), g, 16)) ret32(c, 0); }
static void guidText(HostCall *c) {
  uint8_t g[16]; char b[48]; if (!gread(c, hostArg(c, 0), g, 16)) return; if (argI(c, 2) < 39) { ret32(c, 0); return; }
  snprintf(b, sizeof b, "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
  ascii16(c, hostArg(c, 1), 39, b);
}
static void taskFree(HostCall *c) { uint64_t v = hostArg(c, 0); if (v && hostSize(c->rt, v) < 0) { hostTrap(c, "0x%llx is not an allocation", (unsigned long long)v); return; } hostFree(c->rt, v); }
static void comInit(HostCall *c) { // S_OK first, S_FALSE again, RPC_E_CHANGED_MODE for the other apartment
  uint32_t m = argU(c, 1) & 2 ? 2 : 0; if (c->t->com && (c->t->com & 3) != m + 1) { ret32(c, 0x80010106u); return; }
  uint32_t was = c->t->com >> 2; c->t->com = (was + 1) << 2 | (m + 1); ret32(c, was ? 1 : 0);
}
static void comDone(HostCall *c) { uint32_t n = c->t->com >> 2; if (!n) return; c->t->com = n == 1 ? 0 : (n - 1) << 2 | (c->t->com & 3); }

// Unwinding, over the unwinder of os_pe.h. CONTEXT: flags 0x30, rax 0x78 in hardware order, rip 0xf8, xmm0 0x1a0; 0x4d0 bytes
enum { CX_FLAGS = 0x30, CX_MXCSR = 0x34, CX_GPR = 0x78, CX_RIP = 0xf8, CX_XMM = 0x1a0, CX_BYTES = 0x4d0 };
static void capture(HostCall *c) {
  uint8_t x[CX_BYTES] = {0}; uint32_t fl = 0x10000b, mx = 0x1f80; uint64_t g[16], rip; memcpy(g, c->r->gpr, 128);
  rip = g64(c, g[OS_RSP]); g[OS_RSP] += 8;
  memcpy(x + CX_FLAGS, &fl, 4); memcpy(x + CX_MXCSR, &mx, 4); memcpy(x + CX_GPR, g, 128); memcpy(x + CX_RIP, &rip, 8); memcpy(x + CX_XMM, c->r->xmm, 256);
  gwrite(c, hostArg(c, 0), x, sizeof x);
}
static void lookup(HostCall *c) {
  const OsSpace *s = c->rt->o.space; uint64_t pc = hostArg(c, 0); if (!s) { hostTrap(c, "HostOptions.space is not set"); return; }
  const OsModule *m = osModuleAt(s, pc); ret(c, 0); if (!m) { if (hostArg(c, 1)) p64(c, hostArg(c, 1), 0); return; }
  if (hostArg(c, 1)) p64(c, hostArg(c, 1), m->base);
  OsDir d = m->img.dir[OS_DIR_EXCEPTION]; uint32_t rva = (uint32_t)(pc - m->base), lo = 0, hi = d.size / 12; const uint8_t *t = osPePtr(&m->img, d.rva, d.size);
  if (!t) return;
  while (lo < hi) { uint32_t k = (lo + hi) / 2, e[2]; memcpy(e, t + 12ull * k, 8); if (rva < e[0]) hi = k; else if (rva >= e[1]) lo = k + 1; else { ret(c, m->base + d.rva + 12ull * k); return; } }
}
static void unwind(HostCall *c) { // (type, image, pc, entry, context, handler data **, establisher *, pointers)
  const OsSpace *s = c->rt->o.space; uint64_t cx = hostArg(c, 4), hd = hostArg(c, 5), est = hostArg(c, 6); uint8_t x[CX_BYTES]; OsX64Context u; OsUnwindResult r; OsDiag d;
  if (!s) { hostTrap(c, "HostOptions.space is not set"); return; }
  if (hostArg(c, 7)) { hostTrap(c, "context pointers"); return; }
  if (!gread(c, cx, x, sizeof x)) return;
  memcpy(u.gpr, x + CX_GPR, 128); u.rip = hostArg(c, 2); memcpy(u.xmm, x + CX_XMM, 256);
  if (osSehUnwind(s, &u, &r, &d)) { hostTrap(c, "%s", d.text); return; }
  memcpy(x + CX_GPR, u.gpr, 128); memcpy(x + CX_RIP, &u.rip, 8); memcpy(x + CX_XMM, u.xmm, 256);
  if (!gwrite(c, cx, x, sizeof x)) return;
  const bool has = !r.leaf && !r.epilog && r.handler_rva && r.flags & argU(c, 0); uint64_t base = s->module[r.module]->base;
  if (hd) p64(c, hd, has ? base + r.handler_data_rva : 0);
  if (est) p64(c, est, r.establisher);
  ret(c, has ? base + r.handler_rva : 0);
}
// bcrypt: the system generator only
static void algOpen(HostCall *c) {
  uint64_t n; const uint16_t *w = gwstr(c, 0, hostArg(c, 1), 64, &n); char b[200]; b[utf16to8(w, n, b, 199, NULL)] = 0; if (!ok(c)) return;
  if (strcmp(b, "RNG")) { hostTrap(c, "algorithm %s", b); return; }
  uint64_t h = hostObjAdd(c->rt, hostObjNew(c->rt, OBJ_ALG)); p64(c, hostArg(c, 0), h); ret32(c, 0);
}
static bool isAlg(HostCall *c, uint64_t h) { HostObj *o = hostObj(c, h, OBJ_ALG); if (o) hostObjPut(o); return o; }
static void algClose(HostCall *c) { bool g = isAlg(c, hostArg(c, 0)) && hostObjClose(c->rt, hostArg(c, 0)); ret32(c, g ? 0 : 0xc0000008u); }
static void genRandom(HostCall *c) {
  if (hostArg(c, 0) ? !isAlg(c, hostArg(c, 0)) : !(argU(c, 3) & 2)) { ret32(c, 0xc0000008u); return; }
  uint32_t n = argU(c, 2); char b[4096]; for (uint32_t at = 0, k; at < n; at += k) { k = n - at < sizeof b ? n - at : sizeof b; arc4random_buf(b, k); if (!gwrite(c, hostArg(c, 1) + at, b, k)) return; } ret32(c, 0);
}
#define K(n, f) D("kernel32", n, f)
const HostDef host_win32_defs[] = {
  K("VirtualAlloc", vAlloc), K("VirtualFree", vFree), K("VirtualQuery", vQuery), K("VirtualQueryEx", vQueryEx), K("VirtualProtect", vProtect), K("LocalFree", heapFree), K("GlobalFree", heapFree), K("GlobalMemoryStatusEx", memStatus),
  K("CreateFileW", createW), K("CreateFileA", createA), K("CreateFile2", create2), K("ReadFile", readFile), K("WriteFile", writeFile), K("SetFilePointerEx", seekFile), K("SetFilePointer", seekFile32), K("GetFileSizeEx", sizeFile),
  K("SetEndOfFile", endFile), K("FlushFileBuffers", flushFile), K("GetFileTime", fileTime), K("SetFileTime", setFileTime), K("GetFileAttributesW", attrsW), K("GetFileAttributesA", attrsA), K("GetFileAttributesExW", attrsEx), K("SetFileAttributesW", setAttrs),
  K("CreateDirectoryW", mkDir), K("RemoveDirectoryW", rmDir), K("DeleteFileW", delFile), K("MoveFileExW", moveFile),
  K("GetModuleHandleA", handleA), K("GetModuleHandleW", handleW), K("LoadLibraryA", loadA), K("LoadLibraryW", loadW), K("LoadLibraryExA", loadA), K("LoadLibraryExW", loadW), K("FreeLibrary", freeLib), K("GetProcAddress", procAddr),
  K("GetModuleFileNameA", fileNameA), K("GetModuleFileNameW", fileNameW), K("DisableThreadLibraryCalls", noThreadCalls),
  K("GetCurrentProcessId", pid), K("GetProcessId", pidOf), K("GetStartupInfoW", startup), K("TerminateProcess", killSelf), K("IsProcessorFeaturePresent", feature), K("SetThreadPriority", setPrio), K("GetThreadPriority", getPrio),
  K("GetCommandLineA", cmdLine), K("IsDebuggerPresent", debugger), K("OutputDebugStringA", debugA), K("OutputDebugStringW", debugW), K("SetUnhandledExceptionFilter", setFilter), K("AddVectoredExceptionHandler", addVeh), K("RemoveVectoredExceptionHandler", delVeh),
  {"kernel32", "RaiseException", raise_, HOST_F_HOOK, "M3.1 exception dispatcher"},
  K("QueryPerformanceCounter", qpc), K("QueryPerformanceFrequency", qpf), K("GetSystemTimeAsFileTime", fileTimeNow), K("GetSystemTimePreciseAsFileTime", fileTimeNow), K("GetTickCount64", tick), K("GetSystemTime", sysTime), K("GetLocalTime", localTime),
  K("FileTimeToSystemTime", ftToSys), K("SystemTimeToFileTime", sysToFt), K("FileTimeToLocalFileTime", ftLocal), K("LocalFileTimeToFileTime", ftUtc),
  K("MultiByteToWideChar", mbToWc), K("WideCharToMultiByte", wcToMb), K("GetUserDefaultLocaleName", userLocale), K("GetUserDefaultGeoName", userGeo), K("LocaleNameToLCID", lcid),
  K("CoCreateGuid", guidNew), K("StringFromGUID2", guidText), K("CoTaskMemFree", taskFree), K("CoInitializeEx", comInit), K("CoUninitialize", comDone),
  K("RtlCaptureContext", capture), K("RtlLookupFunctionEntry", lookup), K("RtlVirtualUnwind", unwind),
  D("bcrypt.dll", "BCryptOpenAlgorithmProvider", algOpen), D("bcrypt.dll", "BCryptCloseAlgorithmProvider", algClose), D("bcrypt.dll", "BCryptGenRandom", genRandom), {0}};
