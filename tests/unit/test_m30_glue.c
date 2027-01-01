// The host libraries together: address space, loader, C runtime, exceptions, files, threads, audio, input.

#define _DARWIN_C_SOURCE 1
#include "m30_glue.h"
#include "../../src/host/host_int.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Test Harness
static _Atomic int g_checks = 0;
static _Atomic int g_failures = 0;

#define CHECK(cond, ...) do { \
  atomic_fetch_add(&g_checks, 1); \
  if (!(cond)) { \
    atomic_fetch_add(&g_failures, 1); \
    fprintf(stderr, "FAIL [%s:%d] (%s): ", __FILE__, __LINE__, #cond); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Thread-Safe Guest Memory Adapter (OsMemOps)
typedef struct {
  uint64_t va, bytes;
  uint8_t *host;
  uint8_t *units; // bit 4 = committed, bits 0..3 = rights
} TMemReg;

typedef struct {
  pthread_mutex_t lock;
  TMemReg r[256];
  uint32_t n;
  uint64_t auto_lo;
} TestMem;

static void tmem_init(TestMem *m) {
  memset(m, 0, sizeof(*m));
  pthread_mutex_init(&m->lock, NULL);
  m->auto_lo = 0x8200000000ull;
}

static void tmem_destroy(TestMem *m) {
  for (uint32_t i = 0; i < m->n; i++) {
    munmap(m->r[i].host, m->r[i].bytes);
    free(m->r[i].units);
  }
  m->n = 0;
  pthread_mutex_destroy(&m->lock);
}

static TMemReg *tmem_find_locked(TestMem *m, uint64_t va, uint64_t bytes) {
  for (uint32_t i = 0; i < m->n; i++) {
    if (va >= m->r[i].va && va - m->r[i].va < m->r[i].bytes) {
      if (bytes <= m->r[i].bytes - (va - m->r[i].va)) return &m->r[i];
      return NULL;
    }
  }
  return NULL;
}

static int tmem_reserve(void *ctx, uint64_t va, uint64_t bytes, uint64_t align,
                        uint64_t lo, uint64_t hi, uint64_t *out) {
  TestMem *m = (TestMem *)ctx;
  if (!align) align = OS_MEM_PAGE;
  if (!bytes || (bytes % OS_MEM_PAGE) || (va % OS_MEM_PAGE)) return 1;
  if (lo < OS_MEM_LO) lo = OS_MEM_LO;
  if (!hi || hi > OS_MEM_HI) hi = OS_MEM_HI;
  pthread_mutex_lock(&m->lock);
  if (m->n >= 256) { pthread_mutex_unlock(&m->lock); return 8; }
  if (!va) {
    uint64_t at = lo > m->auto_lo ? lo : m->auto_lo;
    for (;;) {
      at = (at + align - 1) & ~(align - 1);
      if (at >= hi || bytes > hi - at) { pthread_mutex_unlock(&m->lock); return 3; }
      int overlap = 0;
      for (uint32_t i = 0; i < m->n; i++) {
        if (at < m->r[i].va + m->r[i].bytes && m->r[i].va < at + bytes) {
          at = m->r[i].va + m->r[i].bytes;
          overlap = 1;
          break;
        }
      }
      if (!overlap) break;
    }
    va = at;
  } else {
    for (uint32_t i = 0; i < m->n; i++) {
      if (va < m->r[i].va + m->r[i].bytes && m->r[i].va < va + bytes) {
        pthread_mutex_unlock(&m->lock);
        return 3;
      }
    }
  }
  void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  uint8_t *u = (uint8_t *)calloc(1, bytes / OS_MEM_UNIT);
  if (p == MAP_FAILED || !u) {
    if (p != MAP_FAILED) munmap(p, bytes);
    free(u);
    pthread_mutex_unlock(&m->lock);
    return 8;
  }
  m->r[m->n++] = (TMemReg){ va, bytes, (uint8_t *)p, u };
  *out = va;
  pthread_mutex_unlock(&m->lock);
  return 0;
}

static int tmem_release(void *ctx, uint64_t va, uint64_t bytes) {
  TestMem *m = (TestMem *)ctx;
  pthread_mutex_lock(&m->lock);
  for (uint32_t i = 0; i < m->n; i++) {
    if (m->r[i].va == va && m->r[i].bytes == bytes) {
      munmap(m->r[i].host, bytes);
      free(m->r[i].units);
      m->r[i] = m->r[--m->n];
      pthread_mutex_unlock(&m->lock);
      return 0;
    }
  }
  pthread_mutex_unlock(&m->lock);
  return 4;
}

static int tmem_rights(TestMem *m, uint64_t va, uint64_t bytes, uint32_t r, int is_commit, uint32_t *old) {
  pthread_mutex_lock(&m->lock);
  TMemReg *g = tmem_find_locked(m, va, bytes);
  if (!g) { pthread_mutex_unlock(&m->lock); return 4; }
  uint64_t u = (va - g->va) / OS_MEM_UNIT;
  uint64_t k = bytes / OS_MEM_UNIT;
  if (r & OS_W) r |= OS_R;
  if (old) *old = g->units[u] & 15u;
  for (uint64_t i = 0; i < k; i++) {
    if (!is_commit && !(g->units[u + i] & 16u)) { pthread_mutex_unlock(&m->lock); return 5; }
    g->units[u + i] = (uint8_t)(r | 16u);
  }
  pthread_mutex_unlock(&m->lock);
  return 0;
}

static int tmem_commit(void *ctx, uint64_t va, uint64_t bytes, uint32_t r) {
  return tmem_rights((TestMem *)ctx, va, bytes, r, 1, NULL);
}

static int tmem_protect(void *ctx, uint64_t va, uint64_t bytes, uint32_t r, uint32_t *old) {
  return tmem_rights((TestMem *)ctx, va, bytes, r, 0, old);
}

static void *tmem_begin(void *ctx, uint64_t va, uint64_t bytes, uint32_t access, uint64_t *bad) {
  TestMem *m = (TestMem *)ctx;
  pthread_mutex_lock(&m->lock);
  TMemReg *g = bytes ? tmem_find_locked(m, va, bytes) : NULL;
  if (!g) {
    if (bad) *bad = va;
    pthread_mutex_unlock(&m->lock);
    return NULL;
  }
  uint64_t u0 = (va - g->va) / OS_MEM_UNIT;
  uint64_t u1 = (va + bytes - 1 - g->va) / OS_MEM_UNIT;
  for (uint64_t u = u0; u <= u1; u++) {
    if (!(g->units[u] & 16u) || !(g->units[u] & access)) {
      if (bad) *bad = g->va + u * OS_MEM_UNIT;
      pthread_mutex_unlock(&m->lock);
      return NULL;
    }
  }
  void *ptr = g->host + (va - g->va);
  pthread_mutex_unlock(&m->lock);
  return ptr;
}

static void tmem_end(void *ctx, uint64_t va, uint64_t bytes) {
  (void)ctx; (void)va; (void)bytes;
}

static void tmem_query(void *ctx, uint64_t va, OsMemInfo *info) {
  TestMem *m = (TestMem *)ctx;
  pthread_mutex_lock(&m->lock);
  TMemReg *g = tmem_find_locked(m, va, 1);
  if (!g) {
    *info = (OsMemInfo){ va & ~(OS_MEM_PAGE - 1), OS_MEM_PAGE, 0, OS_FREE };
    pthread_mutex_unlock(&m->lock);
    return;
  }
  uint64_t u = (va - g->va) / OS_MEM_UNIT;
  uint64_t a = u, b = u + 1, n = g->bytes / OS_MEM_UNIT;
  while (a && g->units[a - 1] == g->units[u]) a--;
  while (b < n && g->units[b] == g->units[u]) b++;
  *info = (OsMemInfo){ g->va + a * OS_MEM_UNIT, (b - a) * OS_MEM_UNIT,
                       g->units[u] & 15u, (g->units[u] & 16u) ? OS_COMMITTED : OS_RESERVED };
  pthread_mutex_unlock(&m->lock);
}

static OsMemOps tmem_ops(TestMem *m) {
  return (OsMemOps){ m, tmem_reserve, tmem_release, tmem_commit, tmem_protect, tmem_begin, tmem_end, tmem_query, NULL, NULL };
}

static uint8_t *tmem_host_ptr(TestMem *m, uint64_t va, uint64_t n) {
  pthread_mutex_lock(&m->lock);
  TMemReg *g = tmem_find_locked(m, va, n);
  uint8_t *p = g ? (g->host + (va - g->va)) : NULL;
  pthread_mutex_unlock(&m->lock);
  return p;
}

// Trap Recorder
typedef struct {
  _Atomic int count;
  char last_dll[96];
  char last_sym[160];
  uint32_t last_ord;
  char last_detail[256];
} TrapRec;

static int trap_hook_cb(void *ctx, const HostThunkEntry *e, const char *detail) {
  TrapRec *tr = (TrapRec *)ctx;
  atomic_fetch_add(&tr->count, 1);
  snprintf(tr->last_dll, sizeof(tr->last_dll), "%s", e && e->dll ? e->dll : "");
  snprintf(tr->last_sym, sizeof(tr->last_sym), "%s", e && e->name ? e->name : "");
  tr->last_ord = e ? e->ordinal : 0;
  snprintf(tr->last_detail, sizeof(tr->last_detail), "%s", detail ? detail : "");
  return 1; // Do not abort in tests
}

// Thunk Invocation Helpers
static HostOutcome call_thunk(M30Glue *g, const char *dll, const char *name, uint32_t ord,
                              int nargs, const uint64_t *args, uint64_t *rax_out) {
  uint64_t va = 0;
  OsErr err = m30GlueLookup(g, dll, name, ord, &va, NULL, NULL);
  if (err != OS_OK) return HOST_NO_THUNK;

  HostRt *hrt = m30GlueHostRt(g);
  uint64_t stk = hostMalloc(hrt, 4096);
  uint64_t rsp = stk + 2048;
  uint64_t ret_addr = 0x81deadbeef00ull;
  (void)hostWrite(hrt, rsp, &ret_addr, 8);
  for (int i = 4; i < nargs; i++) {
    (void)hostWrite(hrt, rsp + 8ull + 8ull * (uint64_t)i, &args[i], 8);
  }

  HostRegs r;
  memset(&r, 0, sizeof(r));
  r.gpr[OS_RSP] = rsp;
  static const int reg_idx[4] = { OS_RCX, OS_RDX, 8, 9 };
  for (int i = 0; i < nargs && i < 4; i++) r.gpr[reg_idx[i]] = args[i];

  HostOutcome o = m30GlueInvoke(g, va, &r);
  if (rax_out) *rax_out = r.gpr[OS_RAX];
  hostFree(hrt, stk);
  return o;
}

static uint64_t guest_wstr(HostRt *hrt, const char *ascii) {
  size_t n = strlen(ascii) + 1;
  OS_WCHAR *w = (OS_WCHAR *)calloc(n, sizeof(OS_WCHAR));
  for (size_t i = 0; i < n; i++) w[i] = (uint8_t)ascii[i];
  uint64_t va = hostMalloc(hrt, n * 2);
  (void)hostWrite(hrt, va, w, n * 2);
  free(w);
  return va;
}

static uint64_t guest_cstr(HostRt *hrt, const char *s) {
  size_t n = strlen(s) + 1;
  uint64_t va = hostMalloc(hrt, n);
  (void)hostWrite(hrt, va, s, n);
  return va;
}

// Little-Endian + FH4 Varint Writers (for Synthetic PE32+ EH Tests)
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static size_t fh4_write_u(uint8_t *dst, uint32_t v) {
  if (v < 0x80u) { dst[0] = (uint8_t)(v << 1); return 1; }
  if (v < 0x4000u) { wr16(dst, (uint16_t)((v << 2) | 1u)); return 2; }
  if (v < 0x200000u) {
    uint32_t e = (v << 3) | 3u;
    dst[0] = (uint8_t)(e & 0xFFu);
    dst[1] = (uint8_t)((e >> 8) & 0xFFu);
    dst[2] = (uint8_t)((e >> 16) & 0xFFu);
    return 3;
  }
  if (v < 0x10000000u) { wr32(dst, (v << 4) | 7u); return 4; }
  dst[0] = 0x0Fu;
  wr32(dst + 1, v);
  return 5;
}

typedef struct {
  uint8_t *buf;
  size_t size;
  uint64_t image_base;
} SynthPe;

static SynthPe synth_pe_create(uint64_t image_base, uint32_t pdata_size, int with_tls, uint32_t tls_tag) {
  SynthPe pe;
  pe.size = 0x5000;
  pe.image_base = image_base;
  pe.buf = (uint8_t *)calloc(1, pe.size);

  wr16(pe.buf + 0, 0x5A4Du);
  wr32(pe.buf + 0x3C, 0x80u);

  uint8_t *co = pe.buf + 0x80;
  wr32(co + 0, 0x00004550u);
  wr16(co + 4, 0x8664u);
  wr16(co + 6, 4u);
  wr16(co + 20, 240u);
  wr16(co + 22, 0x0022u);

  uint8_t *opt = co + 24;
  wr16(opt + 0, 0x020Bu);
  wr32(opt + 16, 0x1000u);
  wr64(opt + 24, image_base);
  wr32(opt + 32, 0x1000u);
  wr32(opt + 36, 0x200u);
  wr32(opt + 56, 0x5000u);
  wr32(opt + 60, 0x400u);
  wr16(opt + 68, 3u);
  wr32(opt + 108, 16u);

  if (pdata_size > 0) {
    wr32(opt + 112 + 3 * 8, 0x4000u);
    wr32(opt + 112 + 3 * 8 + 4, pdata_size);
  }
  if (with_tls) {
    wr32(opt + 112 + 9 * 8, 0x2E00u);
    wr32(opt + 112 + 9 * 8 + 4, 40u);
    wr64(pe.buf + 0x2E00, image_base + 0x3100u);
    wr64(pe.buf + 0x2E08, image_base + 0x3140u);
    wr64(pe.buf + 0x2E10, image_base + 0x3000u);
    wr64(pe.buf + 0x2E18, 0ull);
    wr32(pe.buf + 0x2E20, 32u);
    wr32(pe.buf + 0x2E24, 0x00500000u);
    for (uint32_t i = 0; i < 16; i++) wr32(pe.buf + 0x3100 + i * 4, tls_tag + i);
  }

  uint8_t *sec = opt + 240;
  struct { const char *name; uint32_t rva, size, ch; } secs[4] = {
    { ".text",  0x1000u, 0x1000u, 0x60000020u },
    { ".rdata", 0x2000u, 0x1000u, 0x40000040u },
    { ".data",  0x3000u, 0x1000u, 0xC0000040u },
    { ".pdata", 0x4000u, 0x1000u, 0x40000040u },
  };
  for (int i = 0; i < 4; i++) {
    uint8_t *s = sec + i * 40;
    memcpy(s, secs[i].name, strlen(secs[i].name));
    wr32(s + 8, secs[i].size);
    wr32(s + 12, secs[i].rva);
    wr32(s + 16, secs[i].size);
    wr32(s + 20, secs[i].rva);
    wr32(s + 36, secs[i].ch);
  }
  memset(pe.buf + 0x1000, 0x90, 0x1000);
  return pe;
}

static void write_file_bytes(const char *path, const void *data, size_t len) {
  FILE *f = fopen(path, "wb");
  CHECK(f != NULL, "fopen(%s) failed: %s", path, strerror(errno));
  if (!f) return;
  CHECK(fwrite(data, 1, len, f) == len, "fwrite(%s) short", path);
  fclose(f);
}

static void ensure_dir(const char *path) {
  (void)mkdir(path, 0755);
}

// 1: five real PE files loaded, 924 slots bound
#define CORPUS_PE_DIR "data/game/"
static const struct { const char *path; const char *name; uint32_t expected_imports; } g_corpus[5] = {
  { CORPUS_PE_DIR "game_scarlett_master.exe", "game_scarlett_master.exe", 587 },
  { CORPUS_PE_DIR "XboxBvhBuilder.dll", "XboxBvhBuilder.dll", 57 },
  { CORPUS_PE_DIR "libHttpClient.GDK.dll", "libHttpClient.GDK.dll", 198 },
  { CORPUS_PE_DIR "Bink2Scarlett.dll", "Bink2Scarlett.dll", 60 },
  { CORPUS_PE_DIR "amd_fidelityfx_loader_xbox.dll", "amd_fidelityfx_loader_xbox.dll", 22 },
};

static void test_real_5pe_bind(void) {
  printf("[pos 1] Real 5-PE corpus load + unified 924-slot bind (G + L + M + O)\n");

  TestMem tm;
  tmem_init(&tm);
  OsMemOps ops = tmem_ops(&tm);
  OsSpace space;
  osSpaceInit(&space, &ops);

  TrapRec tr;
  memset(&tr, 0, sizeof(tr));

  M30GlueConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mem = ops;
  cfg.space = &space;
  cfg.trap = trap_hook_cb;
  cfg.trap_ctx = &tr;
  cfg.drive_g_root = "build/test_vfs_g";
  cfg.drive_t_root = "build/test_vfs_t";
  cfg.assume_abi = 1;

  OsErr err = OS_OK;
  M30Glue *g = m30GlueCreate(&cfg, &err);
  CHECK(g != NULL && err == OS_OK, "m30GlueCreate failed: %s", osErrName(err));
  if (!g) { osSpaceDestroy(&space); tmem_destroy(&tm); return; }

  // Map and load all 5 real PE32+ corpus images
  void *mapped[5] = {0};
  size_t mapped_sz[5] = {0};
  OsModule *mods[5] = {0};
  OsDiag diag;

  for (int i = 0; i < 5; i++) {
    int fd = open(g_corpus[i].path, O_RDONLY);
    CHECK(fd >= 0, "open %s failed", g_corpus[i].path);
    if (fd < 0) continue;
    struct stat st;
    CHECK(fstat(fd, &st) == 0, "fstat %s failed", g_corpus[i].path);
    mapped_sz[i] = (size_t)st.st_size;
    mapped[i] = mmap(NULL, mapped_sz[i], PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    CHECK(mapped[i] != MAP_FAILED, "mmap %s failed", g_corpus[i].path);

    OsLoadOpts lo;
    memset(&lo, 0, sizeof(lo));
    lo.name = g_corpus[i].name;
    err = osLoad(&space, mapped[i], (uint64_t)mapped_sz[i], &lo, &mods[i], &diag);
    CHECK(err == OS_OK && mods[i] != NULL, "osLoad(%s) failed: %s", g_corpus[i].name, diag.text);
  }

  // Bind all 924 import slots via unified M30Glue resolver
  OsImportTable tbl;
  memset(&tbl, 0, sizeof(tbl));
  OsBindOpts bo;
  memset(&bo, 0, sizeof(bo));
  bo.import_flags = OS_IMPORT_RECOVER;
  bo.host = m30GlueResolver(g);
  bo.bind_delay = 1;

  err = osBind(&space, &bo, &tbl, &diag);
  CHECK(err == OS_OK, "osBind failed: %s", diag.text);
  CHECK(tbl.unresolved == 0, "expected 0 unresolved imports, got %u", tbl.unresolved);
  CHECK(tbl.n == 924, "expected 924 import slots, got %u", tbl.n);

  uint32_t dll_slots = 0, host_slots = 0;
  uint32_t l_impl_slots = 0, m30_impl_slots = 0, m30_trap_slots = 0;
  uint32_t per_mod[5] = {0};
  HostRt *hrt = m30GlueHostRt(g);
  HostRegistry *reg = hostRegistry(hrt);

  for (uint32_t i = 0; i < tbl.n; i++) {
    const OsImport *row = &tbl.rows[i];
    if (row->module < 5) per_mod[row->module]++;
    uint64_t iat_val = 0;
    CHECK(hostRead(hrt, space.module[row->module]->base + row->iat_rva, &iat_val, 8) == 0,
          "IAT reread failed for slot %u", i);
    CHECK(iat_val == row->target, "IAT mismatch on slot %u", i);

    if (row->provider == OS_BY_MODULE) {
      dll_slots++;
    } else {
      CHECK(row->provider == OS_BY_HOST, "unexpected provider %d on slot %u", (int)row->provider, i);
      host_slots++;
      const HostThunkEntry *he = NULL;
      CHECK(hostLookup(reg, row->dll, row->name, row->ordinal, &he) == OS_OK && he != NULL,
            "hostLookup failed for %s!%s", row->dll, row->name ? row->name : "#");
      if (he && he->status == HOST_IMPL) l_impl_slots++;

      HostStatus comb_st = HOST_TRAP_UNIMPL;
      M30Provider prov = M30_PROV_TASK_L;
      CHECK(m30GlueLookup(g, row->dll, row->name, row->ordinal, NULL, &comb_st, &prov) == OS_OK,
            "m30GlueLookup failed for %s!%s", row->dll, row->name ? row->name : "#");
      if (comb_st == HOST_IMPL) m30_impl_slots++;
      else m30_trap_slots++;
    }
  }
  for (int i = 0; i < 5; i++) {
    CHECK(per_mod[i] == g_corpus[i].expected_imports, "mod %s imports %u != %u",
          g_corpus[i].name, per_mod[i], g_corpus[i].expected_imports);
  }
  CHECK(dll_slots == 72 && host_slots == 852, "slots: dll=%u host=%u", dll_slots, host_slots);

  // Verify exact distinct symbol upgrade counts across all 635 host census symbols
  M30GlueStats st_abi1;
  m30GlueGetStats(g, &st_abi1);
  CHECK(st_abi1.census_total == 635, "census_total=%u", st_abi1.census_total);
  CHECK(st_abi1.task_l_impl == 492 && st_abi1.task_l_trap == 143,
        "Task L (assume_abi=1): impl=%u trap=%u", st_abi1.task_l_impl, st_abi1.task_l_trap);
  CHECK(st_abi1.m30_eh_upgraded == 15, "m30_eh_upgraded=%u", st_abi1.m30_eh_upgraded);
  CHECK(st_abi1.m30_win32_upgraded == 23, "m30_win32_upgraded=%u", st_abi1.m30_win32_upgraded);
  CHECK(st_abi1.m30_app_io_upgraded == 9, "m30_app_io_upgraded=%u", st_abi1.m30_app_io_upgraded);
  CHECK(st_abi1.combined_impl == 539 && st_abi1.combined_trap == 96,
        "G+L+M+O (assume_abi=1): impl=%u trap=%u", st_abi1.combined_impl, st_abi1.combined_trap);

  printf("  924/924 slots bound (0 unresolved): 72 DLL + 852 host\n");
  printf("  Host slots: Task L=%u IMPL -> G+L+M+O=%u IMPL, %u TRAP_UNIMPL (+%u slots)\n",
         l_impl_slots, m30_impl_slots, m30_trap_slots, m30_impl_slots - l_impl_slots);
  printf("  Distinct 635 census symbols (assume_abi=1): Task L=%u IMPL / %u TRAP -> G+L+M+O=%u IMPL / %u TRAP (+%u EH, +%u Win32/TP, +%u AppIO; %u existing Win32 rerouted to Task M)\n",
         st_abi1.task_l_impl, st_abi1.task_l_trap, st_abi1.combined_impl, st_abi1.combined_trap,
         st_abi1.m30_eh_upgraded, st_abi1.m30_win32_upgraded, st_abi1.m30_app_io_upgraded,
         st_abi1.win32_rerouted_existing);

  // Inspect real corpus .pdata/.xdata personality handlers (verify FF 25 / real handler seam)
  uint32_t real_eh_funcs = 0, real_ff25_personality = 0;
  for (int mi = 0; mi < 5; mi++) {
    OsModule *m = mods[mi];
    if (!m) continue;
    uint32_t nf = m->img.dir[OS_DIR_EXCEPTION].size / 12;
    const uint8_t *pt = osPePtr(&m->img, m->img.dir[OS_DIR_EXCEPTION].rva, nf * 12);
    if (!pt) continue;
    for (uint32_t k = 0; k < nf; k += 7) {
      OsRuntimeFunction rf;
      memcpy(&rf, pt + 12ull * k, 12);
      OsUnwindInfo ui;
      if (osSehDecode(&m->img, rf.unwind, &ui, &diag) != OS_OK) continue;
      if ((ui.flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) && ui.handler_rva) {
        real_eh_funcs++;
        uint8_t stub[6] = {0};
        if (hostRead(hrt, m->base + ui.handler_rva, stub, 6) == 0 &&
            stub[0] == 0xFFu && stub[1] == 0x25u) {
          int32_t disp = 0;
          memcpy(&disp, stub + 2, 4);
          uint64_t iat_va = (uint64_t)((int64_t)(m->base + ui.handler_rva + 6ull) + (int64_t)disp);
          uint64_t target = 0;
          if (hostRead(hrt, iat_va, &target, 8) == 0) {
            const HostThunkEntry *he = hostAt(reg, target);
            if (he && he->name &&
                (!strcmp(he->name, "__C_specific_handler") ||
                 !strcmp(he->name, "__CxxFrameHandler3") ||
                 !strcmp(he->name, "__CxxFrameHandler4"))) {
              real_ff25_personality++;
            }
          }
        }
      }
    }
  }
  printf("  Corpus .xdata personality audit: sampled %u EH/UH functions, %u use FF 25 IAT jump stubs to bound personality thunks\n",
         real_eh_funcs, real_ff25_personality);
  CHECK(real_eh_funcs > 0 && real_ff25_personality > 0,
        "expected real corpus FF 25 personality stubs (funcs=%u, ff25=%u)",
        real_eh_funcs, real_ff25_personality);

  CHECK(osProcessInit(&space, mods[0], &diag) == OS_OK, "osProcessInit: %s", diag.text);
  CHECK(osTlsAssign(&space, &diag) == OS_OK, "osTlsAssign: %s", diag.text);
  CHECK(space.ntls == 3, "expected 3 corpus TLS modules, got %u", space.ntls);

  uint64_t stk_va = 0;
  CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, 0, 0, &stk_va) == 0, "stack reserve");
  CHECK(ops.commit(ops.ctx, stk_va, OS_MEM_PAGE, OS_R | OS_W) == 0, "stack commit");
  OsThreadParams tp = { stk_va + OS_MEM_PAGE, stk_va, 100, 1001 };
  OsThread th = {0};
  CHECK(osThreadCreate(&space, &tp, &th, &diag) == OS_OK, "osThreadCreate: %s", diag.text);
  OsTlsThreadState *ts = NULL;
  CHECK(osTlsThreadRegister(m30GlueTls(g), &space, &th, 1001, &ts, &diag) == OS_OK && ts != NULL,
        "osTlsThreadRegister: %s", diag.text);
  uint64_t slot0_before = osTlsGetSlotVa(m30GlueTls(g), ts, 0);
  CHECK(slot0_before != 0, "corpus title TLS slot 0 missing");
  CHECK(osTlsGrowThread(m30GlueTls(g), &space, ts, 128, &diag) == OS_OK, "osTlsGrowThread: %s", diag.text);
  CHECK(osTlsGetSlotVa(m30GlueTls(g), ts, 0) == slot0_before, "TLS slot 0 moved on grow!");
  CHECK(ts->vector_cap >= 128, "TLS vector_cap=%u", ts->vector_cap);
  CHECK(osTlsThreadUnregister(m30GlueTls(g), &space, ts, 1, &diag) == OS_OK, "osTlsThreadUnregister");
  CHECK(ops.release(ops.ctx, stk_va, OS_MEM_PAGE) == 0, "stack release");

  // Also check assume_abi=0 stats (477 -> 523) on a quick secondary config
  osImportFree(&tbl);
  m30GlueDestroy(g);
  osSpaceDestroy(&space);
  for (int i = 0; i < 5; i++) {
    if (mapped[i] && mapped[i] != MAP_FAILED) munmap(mapped[i], mapped_sz[i]);
  }
  tmem_destroy(&tm);

  // Verify default assume_abi=0 stats cleanly
  {
    TestMem tm0;
    tmem_init(&tm0);
    OsMemOps ops0 = tmem_ops(&tm0);
    OsSpace sp0;
    osSpaceInit(&sp0, &ops0);
    M30GlueConfig c0;
    memset(&c0, 0, sizeof(c0));
    c0.mem = ops0;
    c0.space = &sp0;
    c0.assume_abi = 0;
    M30Glue *g0 = m30GlueCreate(&c0, &err);
    CHECK(g0 != NULL, "m30GlueCreate(assume_abi=0) failed");
    if (g0) {
      M30GlueStats st0;
      m30GlueGetStats(g0, &st0);
      CHECK(st0.task_l_impl == 477 && st0.task_l_trap == 158,
            "Task L (assume_abi=0): impl=%u trap=%u", st0.task_l_impl, st0.task_l_trap);
      CHECK(st0.combined_impl == 524 && st0.combined_trap == 111,
            "G+L+M+O (assume_abi=0): impl=%u trap=%u", st0.combined_impl, st0.combined_trap);
      printf("  Distinct 635 census symbols (assume_abi=0): Task L=%u IMPL / %u TRAP -> G+L+M+O=%u IMPL / %u TRAP\n",
             st0.task_l_impl, st0.task_l_trap, st0.combined_impl, st0.combined_trap);
      m30GlueDestroy(g0);
    }
    osSpaceDestroy(&sp0);
    tmem_destroy(&tm0);
  }
}

// 2: thrown in the C runtime, caught by the exception handlers of the OS layer
typedef struct {
  int events[32]; // 100+id=filter, 200+id=finally, 300+id=dtor, 400+id=catch
  int nevents;
  uint64_t image_base;
  uint64_t caught_obj_va;
  uint32_t filter_code;
} EhTrace;

static int32_t eh_trace_filter(void *ctx, uint64_t filter_va, const OsExceptionPointers *ptrs, uint64_t frame) {
  (void)frame;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(filter_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 100 + (int)(rva & 0xFFu);
  t->filter_code = ptrs->ExceptionRecord->ExceptionCode;
  return OS_EXCEPTION_EXECUTE_HANDLER;
}

static void eh_trace_finally(void *ctx, uint64_t finally_va, int abnormal, uint64_t frame) {
  (void)abnormal; (void)frame;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(finally_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 200 + (int)(rva & 0xFFu);
}

static void eh_trace_dtor(void *ctx, uint64_t action_va, uint64_t obj_va, uint64_t frame, int has_obj) {
  (void)obj_va; (void)frame; (void)has_obj;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(action_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 300 + (int)(rva & 0xFFu);
}

static uint64_t eh_trace_catch(void *ctx, uint64_t handler_va, uint64_t frame, uint64_t exc_obj_va) {
  (void)frame;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(handler_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 400 + (int)(rva & 0xFFu);
  t->caught_obj_va = exc_obj_va;
  return 0; // Use FH4 continuation address from table
}

// Build a synthetic PE image with real `FF 25 <disp32>` import jump stubs in.text pointing to
//.data IAT slots holding the C runtime's bound personality thunk VAs.
// Func 0 [0x1100, 0x1180): SEH __finally #1 (RVA 0x1501), personality via FF 25 stub at 0x1600 -> IAT 0x3200
// Func 1 [0x1200, 0x1280): FH4 try {... } catch(const std::out_of_range&) + 2 local dtors (0x1511, 0x1512),
// personality via FF 25 stub at 0x1610 -> IAT 0x3208
// Func 2 [0x1300, 0x1380): SEH __except (filter 0x150A, target 0x1360), personality via FF 25 stub at 0x1600
// Func 3 [0x1400, 0x1480): FH4 try {... } catch(const std::exception&) for testing base-class catch on _Xbad_alloc/_Xlength_error
static SynthPe build_throw_catch_pe(uint64_t base, uint64_t va_c_specific, uint64_t va_cxx_fh4) {
  SynthPe pe = synth_pe_create(base, 4 * 12, 0, 0);

  // Place real bound IAT slots in .data (0x3200 = __C_specific_handler, 0x3208 = __CxxFrameHandler4)
  wr64(pe.buf + 0x3200, va_c_specific);
  wr64(pe.buf + 0x3208, va_cxx_fh4);

  // Place real x64 `FF 25 <disp32>` jump stubs in .text:
  //   0x1600: jmp qword ptr [rip + (0x3200 - 0x1606)]
  pe.buf[0x1600] = 0xFFu; pe.buf[0x1601] = 0x25u;
  wr32(pe.buf + 0x1602, (uint32_t)(0x3200u - 0x1606u));
  //   0x1610: jmp qword ptr [rip + (0x3208 - 0x1616)]
  pe.buf[0x1610] = 0xFFu; pe.buf[0x1611] = 0x25u;
  wr32(pe.buf + 0x1612, (uint32_t)(0x3208u - 0x1616u));

  // .pdata (4 sorted RUNTIME_FUNCTION entries)
  wr32(pe.buf + 0x4000 + 0,  0x1100u); wr32(pe.buf + 0x4000 + 4,  0x1180u); wr32(pe.buf + 0x4000 + 8,  0x2100u);
  wr32(pe.buf + 0x4000 + 12, 0x1200u); wr32(pe.buf + 0x4000 + 16, 0x1280u); wr32(pe.buf + 0x4000 + 20, 0x2200u);
  wr32(pe.buf + 0x4000 + 24, 0x1300u); wr32(pe.buf + 0x4000 + 28, 0x1380u); wr32(pe.buf + 0x4000 + 32, 0x2300u);
  wr32(pe.buf + 0x4000 + 36, 0x1400u); wr32(pe.buf + 0x4000 + 40, 0x1480u); wr32(pe.buf + 0x4000 + 44, 0x2400u);

  // Func 0 UnwindInfo at 0x2100: alloc 0x20, SEH __finally #1 (0x1501)
  uint8_t *u0 = pe.buf + 0x2100;
  u0[0] = (uint8_t)(1 | (3 << 3)); u0[1] = 4; u0[2] = 1; u0[3] = 0;
  u0[4] = 4; u0[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u0 + 8, 0x1600u); // FF 25 stub -> __C_specific_handler
  wr32(u0 + 12, 1u);
  wr32(u0 + 16, 0x1110u); wr32(u0 + 20, 0x1170u); wr32(u0 + 24, 0x1501u); wr32(u0 + 28, 0u);

  // Func 1 UnwindInfo at 0x2200: alloc 0x20, FH4 catching .?AVout_of_range@std@@
  uint8_t *u1 = pe.buf + 0x2200;
  u1[0] = (uint8_t)(1 | (3 << 3)); u1[1] = 4; u1[2] = 1; u1[3] = 0;
  u1[4] = 4; u1[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u1 + 8, 0x1610u); // FF 25 stub -> __CxxFrameHandler4
  wr32(u1 + 12, 0x2500u); // FuncInfo4 RVA

  // TypeDescriptor for .?AVout_of_range@std@@ at 0x2700
  memset(pe.buf + 0x2700, 0, 16);
  strcpy((char *)(pe.buf + 0x2710), ".?AVout_of_range@std@@");

  // TypeDescriptor for .?AVexception@std@@ at 0x2780
  memset(pe.buf + 0x2780, 0, 16);
  strcpy((char *)(pe.buf + 0x2790), ".?AVexception@std@@");

  // Encode FuncInfo4 for Func 1 at 0x2500:
  //   UnwindMap4 at 0x2520:
  //     state 0: NoUW (next_offset = 1 -> -1)
  //     state 1: DtorWithObj (action 0x1511, obj_off 0x10, next_offset = 1 -> state 0)
  //     state 2: DtorWithObj (action 0x1512, obj_off 0x18, next_offset = 1 -> state 1)
  //   HandlerMap4 at 0x2560:
  //     1 handler: adjectives=0x09 (const ref), dispType=0x2700, dispCatchObj=0x08,
  //                dispOfHandler=0x1550, contAddr[0]=0x60 (offset from func begin -> 0x1260)
  //   TryBlockMap4 at 0x25A0:
  //     1 try block: tryLow=0, tryHigh=2, catchHigh=3, dispHandlerArray=0x2560
  //   IPtoStateMap4 at 0x25D0:
  //     2 entries: delta 0x10 -> state 1 (raw=2), delta 0x10 -> state 2 (raw=3)
  uint8_t *fi = pe.buf + 0x2500;
  fi[0] = 0x18u; // UNWIND_MAP (0x08) | TRY_BLOCK_MAP (0x10)
  wr32(fi + 1, 0x2520u); // dispUnwindMap
  wr32(fi + 5, 0x25A0u); // dispTryBlockMap
  wr32(fi + 9, 0x25D0u); // dispIPtoStateMap

  uint8_t *p = pe.buf + 0x2520;
  p += fh4_write_u(p, 3u); // 3 unwind entries
  // entry 0: NoUW, next_offset=1 => (1 << 2) | 0 = 4
  p += fh4_write_u(p, (1u << 2) | 0u);
  // entry 1: DtorWithObj (1), next_offset=1 => (1 << 2) | 1 = 5
  p += fh4_write_u(p, (1u << 2) | 1u);
  wr32(p, 0x1511u); p += 4;
  p += fh4_write_u(p, 0x10u);
  // entry 2: DtorWithObj (1), next_offset=1 => (1 << 2) | 1 = 5
  p += fh4_write_u(p, (1u << 2) | 1u);
  wr32(p, 0x1512u); p += 4;
  p += fh4_write_u(p, 0x18u);

  // HandlerMap4 at 0x2560
  p = pe.buf + 0x2560;
  p += fh4_write_u(p, 1u); // 1 handler
  *p++ = (uint8_t)(0x01u | 0x02u | 0x04u | (1u << 4)); // adj + type + catchObj + 1 cont addr (func offset)
  p += fh4_write_u(p, 0x09u); // const reference
  wr32(p, 0x2700u); p += 4;   // TypeDescriptor RVA (.?AVout_of_range@std@@)
  p += fh4_write_u(p, 0x08u); // dispCatchObj
  wr32(p, 0x1550u); p += 4;   // dispOfHandler
  p += fh4_write_u(p, 0x60u); // continuation offset -> 0x1200 + 0x60 = 0x1260

  // TryBlockMap4 at 0x25A0
  p = pe.buf + 0x25A0;
  p += fh4_write_u(p, 1u); // 1 try block
  p += fh4_write_u(p, 0u); // tryLow
  p += fh4_write_u(p, 2u); // tryHigh
  p += fh4_write_u(p, 3u); // catchHigh
  wr32(p, 0x2560u); p += 4;

  // IPtoStateMap4 at 0x25D0 (Func 1 begin = 0x1200; RVA 0x1220 -> state 2)
  p = pe.buf + 0x25D0;
  p += fh4_write_u(p, 2u);
  p += fh4_write_u(p, 0x10u); p += fh4_write_u(p, 2u); // 0x1210 -> state 1
  p += fh4_write_u(p, 0x10u); p += fh4_write_u(p, 3u); // 0x1220 -> state 2

  // Func 2 UnwindInfo at 0x2300: SEH __except (filter 0x150A, target 0x1360)
  uint8_t *u2 = pe.buf + 0x2300;
  u2[0] = (uint8_t)(1 | (3 << 3)); u2[1] = 4; u2[2] = 1; u2[3] = 0;
  u2[4] = 4; u2[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u2 + 8, 0x1600u);
  wr32(u2 + 12, 1u);
  wr32(u2 + 16, 0x1310u); wr32(u2 + 20, 0x1358u); wr32(u2 + 24, 0x150Au); wr32(u2 + 28, 0x1360u);

  // Func 3 UnwindInfo at 0x2400: FH4 catching base class .?AVexception@std@@
  uint8_t *u3 = pe.buf + 0x2400;
  u3[0] = (uint8_t)(1 | (3 << 3)); u3[1] = 4; u3[2] = 1; u3[3] = 0;
  u3[4] = 4; u3[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u3 + 8, 0x1610u);
  wr32(u3 + 12, 0x2600u);

  fi = pe.buf + 0x2600;
  fi[0] = 0x10u; // TRY_BLOCK_MAP only
  wr32(fi + 1, 0x2660u);
  wr32(fi + 5, 0x2690u);

  p = pe.buf + 0x2630; // HandlerMap4
  p += fh4_write_u(p, 1u);
  *p++ = (uint8_t)(0x01u | 0x02u | 0x04u | (1u << 4));
  p += fh4_write_u(p, 0x09u);
  wr32(p, 0x2780u); p += 4; // .?AVexception@std@@
  p += fh4_write_u(p, 0x08u);
  wr32(p, 0x1560u); p += 4;
  p += fh4_write_u(p, 0x60u); // cont -> 0x1460

  p = pe.buf + 0x2660; // TryBlockMap4
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 0u);
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 2u);
  wr32(p, 0x2630u); p += 4;

  p = pe.buf + 0x2690; // IPtoStateMap4 (Func 3 begin = 0x1400)
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 0x10u); p += fh4_write_u(p, 1u); // 0x1410 -> state 0

  return pe;
}

static void test_live_throw_catch(void) {
  printf("[pos 2] Live Throw -> Catch cross-library (Task L -> HostEhOps -> Task M FH4/SEH)\n");

  TestMem tm;
  tmem_init(&tm);
  OsMemOps ops = tmem_ops(&tm);
  OsSpace space;
  osSpaceInit(&space, &ops);

  TrapRec tr;
  memset(&tr, 0, sizeof(tr));

  EhTrace trace;
  memset(&trace, 0, sizeof(trace));
  uint64_t pe_base = 0x8210000000ull;
  trace.image_base = pe_base;

  M30GlueConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mem = ops;
  cfg.space = &space;
  cfg.trap = trap_hook_cb;
  cfg.trap_ctx = &tr;
  cfg.eh_cbs.user_ctx = &trace;
  cfg.eh_cbs.call_filter = eh_trace_filter;
  cfg.eh_cbs.call_finally = eh_trace_finally;
  cfg.eh_cbs.call_dtor = eh_trace_dtor;
  cfg.eh_cbs.call_catch = eh_trace_catch;

  OsErr err = OS_OK;
  M30Glue *g = m30GlueCreate(&cfg, &err);
  CHECK(g != NULL && err == OS_OK, "m30GlueCreate failed");
  if (!g) { osSpaceDestroy(&space); tmem_destroy(&tm); return; }

  uint64_t va_cspec = 0, va_fh4 = 0, va_xoor = 0, va_xbad = 0, va_raise = 0;
  CHECK(m30GlueLookup(g, "VCRUNTIME140.dll", "__C_specific_handler", 0, &va_cspec, NULL, NULL) == OS_OK, "lookup cspec");
  CHECK(m30GlueLookup(g, "VCRUNTIME140_1.dll", "__CxxFrameHandler4", 0, &va_fh4, NULL, NULL) == OS_OK, "lookup fh4");
  CHECK(m30GlueLookup(g, "MSVCP140.dll", "?_Xout_of_range@std@@YAXPEBD@Z", 0, &va_xoor, NULL, NULL) == OS_OK, "lookup _Xout_of_range");
  CHECK(m30GlueLookup(g, "MSVCP140.dll", "?_Xbad_alloc@std@@YAXXZ", 0, &va_xbad, NULL, NULL) == OS_OK, "lookup _Xbad_alloc");
  CHECK(m30GlueLookup(g, "api-ms-win-core-errorhandling-l1-1-0.dll", "RaiseException", 0, &va_raise, NULL, NULL) == OS_OK, "lookup RaiseException");

  SynthPe pe = build_throw_catch_pe(pe_base, va_cspec, va_fh4);
  OsModule *mod = NULL;
  OsDiag diag;
  OsLoadOpts lo = { .name = "eh_test.exe", .base = pe_base };
  CHECK(osLoad(&space, pe.buf, pe.size, &lo, &mod, &diag) == OS_OK, "osLoad synth: %s", diag.text);

  uint64_t stk_va = 0;
  CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, 0, 0, &stk_va) == 0, "stack reserve");
  CHECK(ops.commit(ops.ctx, stk_va, OS_MEM_PAGE, OS_R | OS_W) == 0, "stack commit");
  uint8_t *sp = tmem_host_ptr(&tm, stk_va, OS_MEM_PAGE);

  HostRt *hrt = m30GlueHostRt(g);

  // (2a) _Xout_of_range("index 99 out of bounds") is called from inside Func 0 -> unwinds Func 0 (__finally #1) -> unwinds Func 1's destructors (#2
  // then #1) -> is caught in Func 1 (FH4).
  memset(sp, 0, OS_MEM_PAGE);
  // Thunk call stack:
  //   [RSP + 0x00] (stk + 0x7F8) = return address inside Func 0 (pe_base + 0x1120)
  //   Func 0 frame RSP = stk + 0x800, alloc 0x20 -> retaddr at stk + 0x820 = pe_base + 0x1220 (Func 1, state 2)
  //   Func 1 frame RSP = stk + 0x828, alloc 0x20 -> retaddr at stk + 0x848 = 0
  wr64(sp + 0x7F8, pe_base + 0x1120u);
  wr64(sp + 0x820, pe_base + 0x1220u);
  wr64(sp + 0x848, 0ull);

  uint64_t msg_va = guest_cstr(hrt, "index 99 out of bounds");
  HostRegs r;
  memset(&r, 0, sizeof(r));
  r.gpr[OS_RCX] = msg_va;
  r.gpr[OS_RSP] = stk_va + 0x7F8u;
  r.rip = va_xoor; // Inside host thunk range -> m30_eh_raise pops [RSP] = Func 0

  HostOutcome o = m30GlueInvoke(g, va_xoor, &r);
  CHECK(o == HOST_JUMP, "_Xout_of_range outcome=%d (expected HOST_JUMP), trap=%s", (int)o, tr.last_detail);
  CHECK(r.rip == pe_base + 0x1260u, "caught RIP 0x%llx != 0x%llx",
        (unsigned long long)r.rip, (unsigned long long)(pe_base + 0x1260u));
  // Verify exact inner-to-outer order: __finally #1 (201) -> dtor #2 (318) -> dtor #1 (317) -> catch (480)
  CHECK(trace.nevents == 4, "expected 4 EH events, got %d", trace.nevents);
  if (trace.nevents == 4) {
    CHECK(trace.events[0] == 200 + 0x01, "ev[0]=%d expected __finally #1 (201)", trace.events[0]);
    CHECK(trace.events[1] == 300 + 0x12, "ev[1]=%d expected dtor #2 (318)", trace.events[1]);
    CHECK(trace.events[2] == 300 + 0x11, "ev[2]=%d expected dtor #1 (317)", trace.events[2]);
    CHECK(trace.events[3] == 400 + 0x50, "ev[3]=%d expected catch (480)", trace.events[3]);
  }
  // Verify caught std::out_of_range object's what() string in guest memory.
  CHECK(trace.caught_obj_va != 0, "caught_obj_va is 0");
  if (trace.caught_obj_va) {
    uint64_t what_va = 0;
    char what_buf[64] = {0};
    CHECK(hostRead(hrt, trace.caught_obj_va + 8, &what_va, 8) == 0, "read exc.what");
    CHECK(hostRead(hrt, what_va, what_buf, 23) == 0, "read what str");
    CHECK(strcmp(what_buf, "index 99 out of bounds") == 0, "what='%s'", what_buf);
  }
  hostFree(hrt, msg_va);

  memset(&trace, 0, sizeof(trace));
  trace.image_base = pe_base;
  memset(sp, 0, OS_MEM_PAGE);
  wr64(sp + 0x7F8, pe_base + 0x1120u); // Func 0 (__finally #1)
  wr64(sp + 0x820, pe_base + 0x1420u); // Func 3 (FH4 catch std::exception&)
  wr64(sp + 0x848, 0ull);

  memset(&r, 0, sizeof(r));
  r.gpr[OS_RSP] = stk_va + 0x7F8u;
  r.rip = va_xbad;
  o = m30GlueInvoke(g, va_xbad, &r);
  CHECK(o == HOST_JUMP, "_Xbad_alloc outcome=%d", (int)o);
  CHECK(r.rip == pe_base + 0x1460u, "_Xbad_alloc cont RIP=0x%llx", (unsigned long long)r.rip);
  CHECK(trace.nevents == 2 && trace.events[0] == 201 && trace.events[1] == 400 + 0x60,
        "_Xbad_alloc trace: n=%d e0=%d e1=%d", trace.nevents, trace.events[0], trace.events[1]);

  // (2c) Invoke RaiseException(0xE1234567) via thunk -> caught by SEH __except in Func 2.
  memset(&trace, 0, sizeof(trace));
  trace.image_base = pe_base;
  memset(sp, 0, OS_MEM_PAGE);
  wr64(sp + 0x7F8, pe_base + 0x1120u); // Func 0 (__finally #1)
  wr64(sp + 0x820, pe_base + 0x1320u); // Func 2 (SEH __except)
  wr64(sp + 0x848, 0ull);

  memset(&r, 0, sizeof(r));
  r.gpr[OS_RCX] = 0xE1234567u;
  r.gpr[OS_RDX] = 0;
  r.gpr[8] = 0;
  r.gpr[9] = 0;
  r.gpr[OS_RSP] = stk_va + 0x7F8u;
  r.rip = va_raise;
  o = m30GlueInvoke(g, va_raise, &r);
  CHECK(o == HOST_JUMP, "RaiseException outcome=%d", (int)o);
  CHECK(r.rip == pe_base + 0x1360u, "SEH target RIP=0x%llx", (unsigned long long)r.rip);
  CHECK(r.gpr[OS_RAX] == 0xE1234567u, "SEH RAX=0x%llx", (unsigned long long)r.gpr[OS_RAX]);
  CHECK(trace.nevents == 2 && trace.events[0] == 100 + 0x0A && trace.events[1] == 201,
        "SEH two-phase order (filter before finally!): n=%d e0=%d e1=%d",
        trace.nevents, trace.events[0], trace.events[1]);

  // (2d) Direct personality thunk invocation (__C_specific_handler via HostEhOps.personality)
  uint64_t rec_va = hostMalloc(hrt, sizeof(OsExceptionRecord));
  uint64_t ctx_va = hostMalloc(hrt, 0x4D0);
  uint64_t dc_va = hostMalloc(hrt, 0x80);
  OsExceptionRecord rec = { .ExceptionCode = 0xC0000005u };
  (void)hostWrite(hrt, rec_va, &rec, sizeof(rec));
  uint64_t dc_words[10] = { pe_base + 0x1120u, pe_base, 0, stk_va + 0x800u, 0, ctx_va, va_cspec, pe_base + 0x210Cu, 0, 0 };
  (void)hostWrite(hrt, dc_va, dc_words, sizeof(dc_words));
  uint64_t pers_args[4] = { rec_va, stk_va + 0x800u, ctx_va, dc_va };
  uint64_t disp_out = 99;
  o = call_thunk(g, "VCRUNTIME140.dll", "__C_specific_handler", 0, 4, pers_args, &disp_out);
  CHECK(o == HOST_RET && disp_out == OS_DISP_CONTINUE_SEARCH,
        "direct __C_specific_handler thunk: o=%d disp=%llu", (int)o, (unsigned long long)disp_out);
  hostFree(hrt, rec_va);
  hostFree(hrt, ctx_va);
  hostFree(hrt, dc_va);

  CHECK(ops.release(ops.ctx, stk_va, OS_MEM_PAGE) == 0, "release stack");
  free(pe.buf);
  m30GlueDestroy(g);
  osSpaceDestroy(&space);
  tmem_destroy(&tm);
}

// 4 and 5: OVERLAPPED files, CreateThread, DirectStorage into guest memory, GameInput, XAudio2, AcpHal's Apu calls, 200 items in the thread pool
typedef struct {
  _Atomic uint64_t fence_val;
  _Atomic uint32_t fence_calls;
} TestFence;

static HRESULT test_ds_signal_fence(void *ctx, void *fence, uint64_t value) {
  (void)ctx;
  TestFence *f = (TestFence *)fence;
  atomic_store_explicit(&f->fence_val, value, memory_order_release);
  atomic_fetch_add_explicit(&f->fence_calls, 1u, memory_order_acq_rel);
  return S_OK;
}

typedef struct {
  M30Glue *g;
  _Atomic int tls_ok;
} ThreadTestCtx;

static OS_DWORD test_create_thread_fn(void *param) {
  ThreadTestCtx *tc = (ThreadTestCtx *)param;
  OsTlsThreadState *ts = osWin32CurrentThreadTls();
  if (ts) {
    OsDiag diag = {0};
    if (osTlsGrowThread(m30GlueTls(tc->g), m30GlueSpace(tc->g), ts, 128, &diag) == OS_OK &&
        ts->vector_cap >= 128) {
      atomic_store(&tc->tls_ok, 1);
    }
  }
  return 0x42u;
}

typedef struct { OsSpace *space; uint64_t low, high; int below, bottom, touched; } StackCtx;
static OS_DWORD stack_fn(void *param) {
  StackCtx *c = param;
  OsMemInfo i;
  osGetCurrentThreadStackLimits(&c->low, &c->high);
  c->space->mem.query(c->space->mem.ctx, c->low, &i); c->bottom = i.state;
  c->space->mem.query(c->space->mem.ctx, c->low - 0x1000, &i); c->below = i.state;
  uint64_t bad = 0, *p = c->space->mem.hostBegin(c->space->mem.ctx, c->low, 8, OS_R | OS_W, &bad);   // the deepest place is there
  if (p) { *p = 7; c->touched = *p == 7; c->space->mem.hostEnd(c->space->mem.ctx, c->low, 8); }
  return 0;
}

typedef struct {
  M30Glue *g;
  OsSpace *space;
  OsTlsThreadState *tls_states[200];
  _Atomic uint32_t next_idx;
  _Atomic uint32_t completed;
  _Atomic uint32_t errors;
} TpStressCtx;

static void tp_stress_work_cb(OsTpCallbackInstance *inst, void *ctx, OsTpWork *work) {
  (void)inst; (void)work;
  TpStressCtx *sc = (TpStressCtx *)ctx;
  uint32_t idx = atomic_fetch_add(&sc->next_idx, 1u);

  // 1) Exercise osTlsGrowThread on this work item's registered thread state (every 25th item)
  if (idx < 8 && sc->tls_states[idx]) {
    OsDiag diag = {0};
    uint64_t s0 = osTlsGetSlotVa(m30GlueTls(sc->g), sc->tls_states[idx], 0);
    if (osTlsGrowThread(m30GlueTls(sc->g), sc->space, sc->tls_states[idx], 128 + idx * 8, &diag) != OS_OK ||
        osTlsGetSlotVa(m30GlueTls(sc->g), sc->tls_states[idx], 0) != s0) {
      atomic_fetch_add(&sc->errors, 1u);
    }
  }

  HostRt *hrt = m30GlueHostRt(sc->g);
  uint64_t pow_va = 0, strlen_va = 0, strcmp_va = 0;
  m30GlueLookup(sc->g, "api-ms-win-crt-math-l1-1-0.dll", "pow", 0, &pow_va, NULL, NULL);
  m30GlueLookup(sc->g, "api-ms-win-crt-string-l1-1-0.dll", "strlen", 0, &strlen_va, NULL, NULL);
  m30GlueLookup(sc->g, "api-ms-win-crt-string-l1-1-0.dll", "strcmp", 0, &strcmp_va, NULL, NULL);

  HostRegs r;
  memset(&r, 0, sizeof(r));
  double base = 2.0, expv = (double)((idx % 8) + 1);
  memcpy(&r.xmm[0][0], &base, 8);
  memcpy(&r.xmm[1][0], &expv, 8);
  if (m30GlueInvoke(sc->g, pow_va, &r) != HOST_RET) {
    atomic_fetch_add(&sc->errors, 1u);
  } else {
    double res = 0.0;
    memcpy(&res, &r.xmm[0][0], 8);
    double expected = (double)(1u << ((idx % 8) + 1));
    if (fabs(res - expected) > 1e-9) atomic_fetch_add(&sc->errors, 1u);
  }

  char tag[32];
  snprintf(tag, sizeof(tag), "item_%03u", idx);
  uint64_t s1 = guest_cstr(hrt, tag);
  uint64_t s2 = guest_cstr(hrt, tag);
  uint64_t slen = 0, scmp = 99;
  uint64_t a1[1] = { s1 };
  uint64_t a2[2] = { s1, s2 };
  if (call_thunk(sc->g, "api-ms-win-crt-string-l1-1-0.dll", "strlen", 0, 1, a1, &slen) != HOST_RET ||
      slen != strlen(tag)) {
    atomic_fetch_add(&sc->errors, 1u);
  }
  if (call_thunk(sc->g, "api-ms-win-crt-string-l1-1-0.dll", "strcmp", 0, 2, a2, &scmp) != HOST_RET ||
      scmp != 0) {
    atomic_fetch_add(&sc->errors, 1u);
  }
  hostFree(hrt, s1);
  hostFree(hrt, s2);

  atomic_fetch_add(&sc->completed, 1u);
}

static void test_vfs_overlapped_dstorage_input_audio_tp(void) {
  printf("[pos 4] Live Win32 OVERLAPPED/VFS/CreateThread + DirectStorage -> Guest Mem + GameInput + XAudio2 + Apu + 200-Item Threadpool\n");

  ensure_dir("build/test_vfs_g");
  ensure_dir("build/test_vfs_g/data");
  ensure_dir("build/test_vfs_g/assets");
  ensure_dir("build/test_vfs_t");

  // Prepare deterministic binary payloads in G:\ VFS
  uint8_t payload_io[4096];
  uint8_t payload_ds[8192];
  for (size_t i = 0; i < sizeof(payload_io); i++) payload_io[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
  for (size_t i = 0; i < sizeof(payload_ds); i++) payload_ds[i] = (uint8_t)((i * 53u + 7u) & 0xFFu);
  write_file_bytes("build/test_vfs_g/data/async_payload.bin", payload_io, sizeof(payload_io));
  write_file_bytes("build/test_vfs_g/assets/mesh.bin", payload_ds, sizeof(payload_ds));

  TestMem tm;
  tmem_init(&tm);
  OsMemOps ops = tmem_ops(&tm);
  OsSpace space;
  osSpaceInit(&space, &ops);

  // Load a synthetic PE with TLS so CreateThread & osTlsGrowThread have a real TLS template.
  SynthPe pe = synth_pe_create(0x8230000000ull, 0, 1, 0xCAFE0000u);
  OsModule *mod = NULL;
  OsDiag diag;
  OsLoadOpts lo = { .name = "title_io.exe", .base = 0x8230000000ull };
  CHECK(osLoad(&space, pe.buf, pe.size, &lo, &mod, &diag) == OS_OK, "osLoad title_io: %s", diag.text);
  CHECK(osProcessInit(&space, mod, &diag) == OS_OK, "osProcessInit");
  CHECK(osTlsAssign(&space, &diag) == OS_OK, "osTlsAssign");

  TrapRec tr;
  memset(&tr, 0, sizeof(tr));
  M30GlueConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mem = ops;
  cfg.space = &space;
  cfg.trap = trap_hook_cb;
  cfg.trap_ctx = &tr;
  cfg.drive_g_root = "build/test_vfs_g";
  cfg.drive_t_root = "build/test_vfs_t";
  cfg.ds_signal_fence = test_ds_signal_fence;
  cfg.tp_workers = 4;

  OsErr err = OS_OK;
  M30Glue *g = m30GlueCreate(&cfg, &err);
  CHECK(g != NULL && err == OS_OK, "m30GlueCreate failed");
  if (!g) { free(pe.buf); osSpaceDestroy(&space); tmem_destroy(&tm); return; }
  HostRt *hrt = m30GlueHostRt(g);
  uint64_t released = hostMalloc(hrt, 16);
  hostFree(hrt, released);
  CHECK(released && !hostRealloc(hrt, released, 32), "realloc accepted a freed block");

  // (4a) Win32 OVERLAPPED Async ReadFile + CreateThread + Mixed WaitForMultipleObjects
  uint64_t wpath = guest_wstr(hrt, "G:\\data\\async_payload.bin");
  uint64_t cf_args[7] = { wpath, OS_GENERIC_READ, OS_FILE_SHARE_READ, 0, OS_OPEN_EXISTING, OS_FILE_FLAG_OVERLAPPED, 0 };
  uint64_t h_file = 0;
  CHECK(call_thunk(g, "KERNEL32.dll", "CreateFileW", 0, 7, cf_args, &h_file) == HOST_RET &&
        h_file != OS_INVALID_HANDLE_VALUE, "CreateFileW(OVERLAPPED) failed");
  hostFree(hrt, wpath);

  uint64_t ev_args[4] = { 0, 1, 0, 0 }; // manual_reset=1, initial=0
  uint64_t h_ev = 0;
  CHECK(call_thunk(g, "KERNEL32.dll", "CreateEventW", 0, 4, ev_args, &h_ev) == HOST_RET && h_ev != 0,
        "CreateEventW failed");

  uint64_t guest_dst = hostMalloc(hrt, sizeof(payload_io));
  uint64_t ov_va = hostMalloc(hrt, sizeof(OsOverlapped));
  OsOverlapped init_ov;
  memset(&init_ov, 0, sizeof(init_ov));
  init_ov.Offset = 512; // Read 2048 bytes starting at offset 512.
  init_ov.hEvent = h_ev;
  (void)hostWrite(hrt, ov_va, &init_ov, sizeof(init_ov));

  uint64_t rf_args[5] = { h_file, guest_dst, 2048, 0, ov_va };
  uint64_t rf_ok = 0;
  CHECK(call_thunk(g, "KERNEL32.dll", "ReadFile", 0, 5, rf_args, &rf_ok) == HOST_RET, "ReadFile thunk");
  if (!rf_ok) {
    uint64_t gle = 0;
    CHECK(call_thunk(g, "KERNEL32.dll", "GetLastError", 0, 0, NULL, &gle) == HOST_RET &&
          gle == OS_ERROR_IO_PENDING, "expected ERROR_IO_PENDING, got %llu", (unsigned long long)gle);
  }

  ThreadTestCtx ttc = { .g = g, .tls_ok = 0 };
  uint64_t tid_va = hostMalloc(hrt, 4);
  uint64_t ct_args[6] = { 0, 0, (uint64_t)(uintptr_t)test_create_thread_fn, (uint64_t)(uintptr_t)&ttc, 0, tid_va };
  uint64_t h_thread = 0;
  CHECK(call_thunk(g, "api-ms-win-core-processthreads-l1-1-0.dll", "CreateThread", 0, 6, ct_args, &h_thread) == HOST_RET &&
        h_thread != 0, "CreateThread thunk failed");

  // An error's text, as the game's network code asks for it: none, and no trap.
  uint64_t fm[7] = {0x1200, 0, 10051, 0, 0, 0, 0}, fm_got = 1, fm_gle = 0;
  CHECK(call_thunk(g, "api-ms-win-core-localization-l1-2-0.dll", "FormatMessageA", 0, 7, fm, &fm_got) == HOST_RET && !fm_got &&
        call_thunk(g, "KERNEL32.dll", "GetLastError", 0, 0, NULL, &fm_gle) == HOST_RET && fm_gle == 317, "FormatMessageA: %llu, error %llu", (unsigned long long)fm_got, (unsigned long long)fm_gle);

  // A thread's stack: at least 1 MiB unless the flag says that the size is all, and a gap below it that is held but not there.
  static const struct { uint32_t ask, flags; uint64_t least, most; } STACKS[] = {
    {0, 0, 0xF0000, 0x100000}, {0x8000, 0, 0xF0000, 0x100000}, {0x57800, 0, 0xF0000, 0x100000}, {0x8000, 0x10000, 0x10000, 0x10000}, {0x200000, 0, 0x200000, 0x210000}};
  for (size_t k = 0; k < sizeof STACKS / sizeof *STACKS; k++) {
    StackCtx sc = {.space = m30GlueSpace(g)};
    uint64_t a[6] = {0, STACKS[k].ask, (uint64_t)(uintptr_t)stack_fn, (uint64_t)(uintptr_t)&sc, STACKS[k].flags, 0}, h = 0, got = 1;
    CHECK(call_thunk(g, "api-ms-win-core-processthreads-l1-1-0.dll", "CreateThread", 0, 6, a, &h) == HOST_RET && h, "CreateThread, stack %zu", k);
    uint64_t w[2] = {h, 5000}, c[1] = {h};
    CHECK(call_thunk(g, "KERNEL32.dll", "WaitForSingleObject", 0, 2, w, &got) == HOST_RET && got == OS_WAIT_OBJECT_0, "stack thread %zu ends", k);
    call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, c, NULL);
    CHECK(sc.high - sc.low >= STACKS[k].least && sc.high - sc.low <= STACKS[k].most, "stack %zu has 0x%llx bytes", k, (unsigned long long)(sc.high - sc.low));
    CHECK(sc.touched && sc.bottom == OS_COMMITTED && sc.below == OS_RESERVED, "stack %zu: touched %d, bottom %d, below %d", k, sc.touched, sc.bottom, sc.below);
  }

  // Mixed WaitForMultipleObjects(bWaitAll=TRUE) across [OVERLAPPED hEvent, Win32 Thread].
  uint64_t handles_va = hostMalloc(hrt, 16);
  OS_HANDLE wait_handles[2] = { h_ev, h_thread };
  (void)hostWrite(hrt, handles_va, wait_handles, sizeof(wait_handles));
  uint64_t wm_args[4] = { 2, handles_va, 1, 5000 };
  uint64_t wres = 0;
  CHECK(call_thunk(g, "api-ms-win-core-synch-l1-2-1.dll", "WaitForMultipleObjects", 0, 4, wm_args, &wres) == HOST_RET &&
        wres == OS_WAIT_OBJECT_0, "WaitForMultipleObjects failed: 0x%llx", (unsigned long long)wres);

  // Verify OVERLAPPED read bytes + thread TLS growth.
  uint8_t got_io[2048] = {0};
  CHECK(hostRead(hrt, guest_dst, got_io, sizeof(got_io)) == 0, "read guest_dst");
  CHECK(memcmp(got_io, payload_io + 512, sizeof(got_io)) == 0, "OVERLAPPED payload mismatch");
  OsOverlapped done_ov;
  CHECK(hostRead(hrt, ov_va, &done_ov, sizeof(done_ov)) == 0 && done_ov.InternalHigh == 2048,
        "OVERLAPPED InternalHigh=%llu", (unsigned long long)done_ov.InternalHigh);
  CHECK(atomic_load(&ttc.tls_ok) == 1, "CreateThread TEB/TLS + osTlsGrowThread check failed");

  uint64_t ch_a[1];
  ch_a[0] = h_file; call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, ch_a, NULL);
  ch_a[0] = h_ev;   call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, ch_a, NULL);
  ch_a[0] = h_thread; call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, ch_a, NULL);
  hostFree(hrt, guest_dst);
  hostFree(hrt, ov_va);
  hostFree(hrt, tid_va);
  hostFree(hrt, handles_va);

  // Also test FindFirstFileW / FindClose + GetDiskFreeSpaceExW + lstrcmpW thunks
  uint64_t pat_va = guest_wstr(hrt, "G:\\data\\*.bin");
  uint64_t fdata_va = hostMalloc(hrt, sizeof(OsWin32FindDataW));
  uint64_t ff_args[2] = { pat_va, fdata_va };
  uint64_t h_find = 0;
  CHECK(call_thunk(g, "api-ms-win-core-file-l1-1-0.dll", "FindFirstFileW", 0, 2, ff_args, &h_find) == HOST_RET &&
        h_find != OS_INVALID_HANDLE_VALUE, "FindFirstFileW thunk failed");
  uint64_t fc_args[1] = { h_find };
  uint64_t fc_ok = 0;
  CHECK(call_thunk(g, "api-ms-win-core-file-l1-1-0.dll", "FindClose", 0, 1, fc_args, &fc_ok) == HOST_RET && fc_ok == 1,
        "FindClose thunk failed");
  hostFree(hrt, pat_va);
  hostFree(hrt, fdata_va);

  uint64_t w1 = guest_wstr(hrt, "Xbox"), w2 = guest_wstr(hrt, "Xbox");
  uint64_t lc_args[2] = { w1, w2 };
  uint64_t lc_res = 99;
  CHECK(call_thunk(g, "api-ms-win-core-string-obsolete-l1-1-0.dll", "lstrcmpW", 0, 2, lc_args, &lc_res) == HOST_RET &&
        lc_res == 0, "lstrcmpW thunk failed");
  hostFree(hrt, w1);
  hostFree(hrt, w2);

  uint64_t iid_va = hostMalloc(hrt, sizeof(GUID));
  uint64_t ppv_va = hostMalloc(hrt, 8);
  (void)hostWrite(hrt, iid_va, &IID_IDStorageFactory, sizeof(GUID));
  uint64_t ds_args[2] = { iid_va, ppv_va };
  uint64_t ds_hr = 1;
  CHECK(call_thunk(g, "XCRDAPI.dll", "DStorageGetFactory", 0, 2, ds_args, &ds_hr) == HOST_RET &&
        (HRESULT)ds_hr == S_OK, "DStorageGetFactory thunk failed: hr=0x%x", (uint32_t)ds_hr);
  uint64_t fac_ptr = 0;
  (void)hostRead(hrt, ppv_va, &fac_ptr, 8);
  IDStorageFactory *factory = (IDStorageFactory *)(uintptr_t)fac_ptr;
  CHECK(factory != NULL, "DStorage factory NULL");
  hostFree(hrt, iid_va);
  hostFree(hrt, ppv_va);

  if (factory) {
    OS_WCHAR ds_path[64];
    const char *pstr = "G:\\assets\\mesh.bin";
    for (size_t i = 0; i <= strlen(pstr); i++) ds_path[i] = (uint8_t)pstr[i];
    IDStorageFile *ds_file = NULL;
    CHECK(factory->v->OpenFile(factory, (const WCHAR *)ds_path, &IID_IDStorageFile, (void **)&ds_file) == S_OK &&
          ds_file != NULL, "DirectStorage OpenFile(G:\\assets\\mesh.bin) failed");

    DSTORAGE_QUEUE_DESC qdesc;
    memset(&qdesc, 0, sizeof(qdesc));
    qdesc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    qdesc.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
    qdesc.Priority = DSTORAGE_PRIORITY_NORMAL;
    qdesc.Name = "m30_ds_queue";
    IDStorageQueue *ds_q = NULL;
    CHECK(factory->v->CreateQueue(factory, &qdesc, &IID_IDStorageQueue1, (void **)&ds_q) == S_OK &&
          ds_q != NULL, "DirectStorage CreateQueue failed");

    // Reserve and commit a page of the guest address space as DirectStorage's target.
    uint64_t guest_target_va = 0;
    CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, 0, 0, &guest_target_va) == 0, "DS guest reserve");
    CHECK(ops.commit(ops.ctx, guest_target_va, OS_MEM_PAGE, OS_R | OS_W) == 0, "DS guest commit");

    uint64_t ds_ev = 0;
    CHECK(call_thunk(g, "KERNEL32.dll", "CreateEventW", 0, 4, ev_args, &ds_ev) == HOST_RET && ds_ev != 0,
          "DS CreateEventW");

    TestFence fence = { .fence_val = 0, .fence_calls = 0 };
    DSTORAGE_REQUEST req;
    memset(&req, 0, sizeof(req));
    req.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
    req.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
    req.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    req.Source.File.Source = ds_file;
    req.Source.File.Offset = 0;
    req.Source.File.Size = sizeof(payload_ds);
    req.Destination.Memory.Buffer = (void *)(uintptr_t)guest_target_va;
    req.Destination.Memory.Size = sizeof(payload_ds);
    req.UncompressedSize = sizeof(payload_ds);

    ds_q->v->EnqueueRequest(ds_q, &req);
    ds_q->v->EnqueueSignal(ds_q, &fence, 0x4242ull);
    ds_q->v->EnqueueSetEvent(ds_q, (HANDLE)(uintptr_t)ds_ev);
    ds_q->v->Submit(ds_q);

    uint64_t ws_args[2] = { ds_ev, 5000 };
    uint64_t ws_res = 0;
    CHECK(call_thunk(g, "KERNEL32.dll", "WaitForSingleObject", 0, 2, ws_args, &ws_res) == HOST_RET &&
          ws_res == OS_WAIT_OBJECT_0, "DS WaitForSingleObject failed: 0x%llx", (unsigned long long)ws_res);

    uint8_t got_ds[sizeof(payload_ds)] = {0};
    CHECK(hostRead(hrt, guest_target_va, got_ds, sizeof(got_ds)) == 0, "DS guest readback");
    CHECK(memcmp(got_ds, payload_ds, sizeof(payload_ds)) == 0, "DirectStorage guest memory payload mismatch!");
    CHECK(atomic_load(&fence.fence_val) == 0x4242ull && atomic_load(&fence.fence_calls) == 1,
          "DirectStorage fence: val=0x%llx calls=%u",
          (unsigned long long)atomic_load(&fence.fence_val), atomic_load(&fence.fence_calls));

    ch_a[0] = ds_ev; call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, ch_a, NULL);
    ds_q->v->Close(ds_q);
    ds_q->v->Release(ds_q);
    ds_file->v->Close(ds_file);
    ds_file->v->Release(ds_file);
    factory->v->Release(factory);
    CHECK(ops.release(ops.ctx, guest_target_va, OS_MEM_PAGE) == 0, "DS guest release");
  }

  // (4c) Live GameInput via GameInput.dll!#1 thunk
  uint64_t gi_pp_va = hostMalloc(hrt, 8);
  uint64_t gi_args[1] = { gi_pp_va };
  uint64_t gi_hr = 1;
  CHECK(call_thunk(g, "GameInput.dll", NULL, 1, 1, gi_args, &gi_hr) == HOST_RET &&
        (HRESULT)gi_hr == S_OK, "GameInput.dll!#1 thunk failed: hr=0x%x", (uint32_t)gi_hr);
  uint64_t gi_ptr = 0;
  (void)hostRead(hrt, gi_pp_va, &gi_ptr, 8);
  hostFree(hrt, gi_pp_va);
  IGameInput *gi = (IGameInput *)(uintptr_t)gi_ptr;
  CHECK(gi != NULL, "IGameInput NULL");
  if (gi) {
    GameInputGamepadState push = {
      .buttons = GameInputGamepadA | GameInputGamepadRightShoulder,
      .leftTrigger = 0.75f,
      .rightTrigger = 0.25f,
      .leftThumbstickX = -0.5f,
      .leftThumbstickY = 0.5f,
      .rightThumbstickX = 0.125f,
      .rightThumbstickY = -0.25f
    };
    CHECK(xnativeGameInputPushGamepad(gi, 0, &push, 0) == S_OK, "PushGamepad");
    IGameInputReading *reading = NULL;
    CHECK(gi->v->GetCurrentReading(gi, GameInputKindGamepad, NULL, &reading) == S_OK && reading != NULL,
          "GetCurrentReading");
    if (reading) {
      GameInputGamepadState got;
      memset(&got, 0, sizeof(got));
      CHECK(reading->v->GetGamepadState(reading, &got) == 1, "GetGamepadState");
      CHECK(got.buttons == push.buttons && fabsf(got.leftTrigger - 0.75f) < 1e-6f &&
            fabsf(got.leftThumbstickX + 0.5f) < 1e-6f, "Gamepad state mismatch");
      reading->v->Release(reading);
    }
    gi->v->Release(gi);
  }

  // (4d) Live XAudio2 via XAudio2_9.dll!#1 + AcpHal.dll!Apu* thunks
  uint64_t xa_pp_va = hostMalloc(hrt, 8);
  uint64_t xa_args[3] = { xa_pp_va, 0, 0 };
  uint64_t xa_hr = 1;
  CHECK(call_thunk(g, "XAudio2_9.dll", NULL, 1, 3, xa_args, &xa_hr) == HOST_RET &&
        (HRESULT)xa_hr == S_OK, "XAudio2_9.dll!#1 thunk failed: hr=0x%x", (uint32_t)xa_hr);
  uint64_t xa_ptr = 0;
  (void)hostRead(hrt, xa_pp_va, &xa_ptr, 8);
  hostFree(hrt, xa_pp_va);
  IXAudio2 *xa = (IXAudio2 *)(uintptr_t)xa_ptr;
  CHECK(xa != NULL, "IXAudio2 NULL");
  if (xa) {
    IXAudio2MasteringVoice *mv = NULL;
    CHECK(xa->v->CreateMasteringVoice(xa, &mv, 2, 48000, 0, NULL, NULL, 0) == S_OK && mv != NULL,
          "CreateMasteringVoice");
    XnWaveFormatEx fmt = { XN_WAVE_FORMAT_IEEE_FLOAT, 2, 48000, 48000 * 8, 8, 32, 0 };
    IXAudio2SourceVoice *v1 = NULL, *v2 = NULL;
    CHECK(xa->v->CreateSourceVoice(xa, &v1, &fmt, 0, 2.0f, NULL, NULL, NULL) == S_OK && v1 != NULL, "v1");
    CHECK(xa->v->CreateSourceVoice(xa, &v2, &fmt, 0, 2.0f, NULL, NULL, NULL) == S_OK && v2 != NULL, "v2");

    float b1[128 * 2], b2[128 * 2];
    for (int i = 0; i < 256; i++) { b1[i] = 0.25f; b2[i] = 0.50f; }
    XAUDIO2_BUFFER xb1 = { .AudioBytes = sizeof(b1), .pAudioData = (const uint8_t *)b1 };
    XAUDIO2_BUFFER xb2 = { .AudioBytes = sizeof(b2), .pAudioData = (const uint8_t *)b2 };
    CHECK(v1->v->SubmitSourceBuffer(v1, &xb1, NULL) == S_OK && v1->v->Start(v1, 0, 0) == S_OK, "v1 start");
    CHECK(v2->v->SubmitSourceBuffer(v2, &xb2, NULL) == S_OK && v2->v->Start(v2, 0, 0) == S_OK, "v2 start");

    v1->v->DestroyVoice(v1);
    v2->v->DestroyVoice(v2);
    mv->v->DestroyVoice(mv);
    xa->v->Release(xa);
  }

  // AcpHal.dll!Apu* thunks round-trip
  uint64_t apu_heap_args[2] = { 1024 * 1024, 1024 * 1024 };
  uint64_t apu_hr = 1;
  CHECK(call_thunk(g, "AcpHal.dll", "ApuCreateHeap", 0, 2, apu_heap_args, &apu_hr) == HOST_RET &&
        (HRESULT)apu_hr == S_OK, "ApuCreateHeap thunk");
  uint64_t apu_va_out = hostMalloc(hrt, 8);
  uint64_t apu_addr_out = hostMalloc(hrt, 4);
  uint64_t apu_alloc_args[5] = { apu_va_out, apu_addr_out, 4096, 64, 0 };
  CHECK(call_thunk(g, "AcpHal.dll", "ApuAlloc", 0, 5, apu_alloc_args, &apu_hr) == HOST_RET &&
        (HRESULT)apu_hr == S_OK, "ApuAlloc thunk");
  uint64_t apu_host_va = 0;
  uint32_t apu_addr = 0;
  (void)hostRead(hrt, apu_va_out, &apu_host_va, 8);
  (void)hostRead(hrt, apu_addr_out, &apu_addr, 4);
  hostFree(hrt, apu_va_out);
  hostFree(hrt, apu_addr_out);
  CHECK(apu_host_va != 0 && apu_addr != 0, "ApuAlloc returned zero");
  uint64_t v_args[2] = { apu_host_va, 64 };
  uint64_t v_ok = 0, mapped_apu = 0, mapped_va = 0;
  CHECK(call_thunk(g, "AcpHal.dll", "ApuIsVirtualAddressValid", 0, 2, v_args, &v_ok) == HOST_RET && v_ok == 1, "ApuIsValid");
  CHECK(call_thunk(g, "AcpHal.dll", "ApuMapVirtualAddress", 0, 1, v_args, &mapped_apu) == HOST_RET && mapped_apu == apu_addr, "ApuMapVA");
  uint64_t ma_args[1] = { apu_addr };
  CHECK(call_thunk(g, "AcpHal.dll", "ApuMapApuAddress", 0, 1, ma_args, &mapped_va) == HOST_RET && mapped_va == apu_host_va, "ApuMapApu");
  CHECK(call_thunk(g, "AcpHal.dll", "ApuFree", 0, 1, v_args, &apu_hr) == HOST_RET && (HRESULT)apu_hr == S_OK, "ApuFree");

  // (4e) 200 Concurrent Threadpool Work Items (osTlsGrowThread + ucrt math/string thunks)
  TpStressCtx sc;
  memset(&sc, 0, sizeof(sc));
  sc.g = g;
  sc.space = &space;

  // Create 8 guest threads' TLS states for concurrent osTlsGrowThread stress inside the threadpool
  uint64_t tp_stacks[8] = {0};
  for (int i = 0; i < 8; i++) {
    CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, 0, 0, &tp_stacks[i]) == 0, "tp stk reserve");
    CHECK(ops.commit(ops.ctx, tp_stacks[i], OS_MEM_PAGE, OS_R | OS_W) == 0, "tp stk commit");
    OsThreadParams tp = { tp_stacks[i] + OS_MEM_PAGE, tp_stacks[i], 100, (uint64_t)(2000 + i) };
    OsThread th = {0};
    CHECK(osThreadCreate(&space, &tp, &th, &diag) == OS_OK, "tp osThreadCreate");
    CHECK(osTlsThreadRegister(m30GlueTls(g), &space, &th, (uint32_t)(2000 + i), &sc.tls_states[i], &diag) == OS_OK,
          "tp osTlsThreadRegister");
  }

  uint64_t ctw_args[3] = { (uint64_t)(uintptr_t)tp_stress_work_cb, (uint64_t)(uintptr_t)&sc, 0 };
  uint64_t tp_work = 0;
  CHECK(call_thunk(g, "KERNEL32.dll", "CreateThreadpoolWork", 0, 3, ctw_args, &tp_work) == HOST_RET && tp_work != 0,
        "CreateThreadpoolWork thunk failed");
  uint64_t stw_args[1] = { tp_work };
  for (int i = 0; i < 200; i++) {
    CHECK(call_thunk(g, "KERNEL32.dll", "SubmitThreadpoolWork", 0, 1, stw_args, NULL) == HOST_RET,
          "SubmitThreadpoolWork #%d", i);
  }
  uint64_t wtw_args[2] = { tp_work, 0 };
  CHECK(call_thunk(g, "KERNEL32.dll", "WaitForThreadpoolWorkCallbacks", 0, 2, wtw_args, NULL) == HOST_RET,
        "WaitForThreadpoolWorkCallbacks");
  CHECK(call_thunk(g, "KERNEL32.dll", "CloseThreadpoolWork", 0, 1, stw_args, NULL) == HOST_RET,
        "CloseThreadpoolWork");

  CHECK(atomic_load(&sc.completed) == 200, "Threadpool completed=%u (expected 200)", atomic_load(&sc.completed));
  CHECK(atomic_load(&sc.errors) == 0, "Threadpool errors=%u", atomic_load(&sc.errors));

  for (int i = 0; i < 8; i++) {
    CHECK(osTlsThreadUnregister(m30GlueTls(g), &space, sc.tls_states[i], 1, &diag) == OS_OK, "tp tls unreg");
    CHECK(ops.release(ops.ctx, tp_stacks[i], OS_MEM_PAGE) == 0, "tp stk release");
  }

  CHECK(atomic_load(&tr.count) == 0, "unexpected traps during positive test: %d (%s!%s: %s)",
        atomic_load(&tr.count), tr.last_dll, tr.last_sym, tr.last_detail);

  m30GlueDestroy(g);
  factory = NULL;
  CHECK(DStorageGetFactory(&IID_IDStorageFactory, (void **)&factory) == S_OK, "default factory after teardown");
  if (factory) {
    IDStorageFile *file = NULL;
    CHECK(factory->v->OpenFile(factory, (const WCHAR *)u"build/test_vfs_g/assets/mesh.bin", &IID_IDStorageFile,
                               (void **)&file) == S_OK, "default factory still uses the guest drive");
    if (file) file->v->Release(file);
    factory->v->Release(factory);
  }
  osSpaceDestroy(&space);
  free(pe.buf);
  tmem_destroy(&tm);
}

// --neg
static void test_negative_suite(void) {
  printf("[neg] Tier-4 loud traps, path traversal -> ERROR_ACCESS_DENIED, corrupt PE, missing symbol\n");

  ensure_dir("build/test_vfs_neg");

  TestMem tm;
  tmem_init(&tm);
  OsMemOps ops = tmem_ops(&tm);
  OsSpace space;
  osSpaceInit(&space, &ops);

  TrapRec tr;
  memset(&tr, 0, sizeof(tr));
  M30GlueConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mem = ops;
  cfg.space = &space;
  cfg.trap = trap_hook_cb;
  cfg.trap_ctx = &tr;
  cfg.drive_g_root = "build/test_vfs_neg";

  OsErr err = OS_OK;
  M30Glue *g = m30GlueCreate(&cfg, &err);
  CHECK(g != NULL && err == OS_OK, "neg m30GlueCreate failed");
  if (!g) { osSpaceDestroy(&space); tmem_destroy(&tm); return; }
  HostRt *hrt = m30GlueHostRt(g);

  // (neg 1) Still-unimplemented Tier-4 symbols must trigger loud trap (zero silent no-ops)
  const struct { const char *dll; const char *name; uint32_t ord; } tier4[] = {
    { "WS2_32.dll", "getaddrinfo", 0 },
    { "WS2_32.dll", NULL, 1 },
    { "WINHTTP.dll", "WinHttpOpen", 0 },
    { "MFPlat.DLL", "MFStartup", 0 },
    { "MFReadWrite.dll", "MFCreateSourceReaderFromMediaSource", 0 },
    { "CRYPT32.dll", "CertOpenSystemStoreW", 0 },
    { "ADVAPI32.dll", "EventRegister", 0 },
    { "d3d12_xs.dll", "D3D12XboxCreateDevice", 0 },
    { "ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll", "CreateWindowExA", 0 },
  };
  for (size_t i = 0; i < sizeof(tier4) / sizeof(tier4[0]); i++) {
    int before = atomic_load(&tr.count);
    HostStatus st = HOST_IMPL;
    uint64_t va = 0;
    CHECK(m30GlueLookup(g, tier4[i].dll, tier4[i].name, tier4[i].ord, &va, &st, NULL) == OS_OK,
          "lookup tier4 %s", tier4[i].dll);
    CHECK(st == HOST_TRAP_UNIMPL, "tier4 %s!%s must be TRAP_UNIMPL",
          tier4[i].dll, tier4[i].name ? tier4[i].name : "#");
    HostOutcome o = call_thunk(g, tier4[i].dll, tier4[i].name, tier4[i].ord, 0, NULL, NULL);
    CHECK(o == HOST_TRAPPED, "tier4 %s!%s outcome=%d (expected HOST_TRAPPED)",
          tier4[i].dll, tier4[i].name ? tier4[i].name : "#", (int)o);
    CHECK(atomic_load(&tr.count) == before + 1, "tier4 trap hook did not fire for %s", tier4[i].dll);
    CHECK(strcasecmp(tr.last_dll, tier4[i].dll) == 0, "trap dll='%s' expected '%s'", tr.last_dll, tier4[i].dll);
  }

  // (neg 2) Path traversal escape through both unified CreateFileW AND DirectStorage -> ERROR_ACCESS_DENIED.
  const char *escapes[] = {
    "G:\\..\\..\\etc\\passwd",
    "G:\\assets\\..\\..\\..\\etc\\hosts",
    "\\\\?\\G:\\..\\..\\etc\\passwd",
  };
  for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
    uint64_t wp = guest_wstr(hrt, escapes[i]);
    uint64_t cf_args[7] = { wp, OS_GENERIC_READ, OS_FILE_SHARE_READ, 0, OS_OPEN_EXISTING, 0, 0 };
    uint64_t h = 0, gle = 0;
    CHECK(call_thunk(g, "KERNEL32.dll", "CreateFileW", 0, 7, cf_args, &h) == HOST_RET &&
          h == OS_INVALID_HANDLE_VALUE, "CreateFileW allowed traversal: %s", escapes[i]);
    CHECK(call_thunk(g, "KERNEL32.dll", "GetLastError", 0, 0, NULL, &gle) == HOST_RET &&
          gle == OS_ERROR_ACCESS_DENIED, "CreateFileW traversal LastError=%llu (expected 5)", (unsigned long long)gle);
    hostFree(hrt, wp);
  }

  // Path traversal through unified DirectStorage factory -> E_ACCESSDENIED (0x80070005).
  uint64_t iid_va = hostMalloc(hrt, sizeof(GUID));
  uint64_t ppv_va = hostMalloc(hrt, 8);
  (void)hostWrite(hrt, iid_va, &IID_IDStorageFactory, sizeof(GUID));
  uint64_t ds_args[2] = { iid_va, ppv_va };
  uint64_t ds_hr = 1;
  CHECK(call_thunk(g, "XCRDAPI.dll", "DStorageGetFactory", 0, 2, ds_args, &ds_hr) == HOST_RET &&
        (HRESULT)ds_hr == S_OK, "neg DStorageGetFactory");
  uint64_t fac_ptr = 0;
  (void)hostRead(hrt, ppv_va, &fac_ptr, 8);
  hostFree(hrt, iid_va);
  hostFree(hrt, ppv_va);
  IDStorageFactory *factory = (IDStorageFactory *)(uintptr_t)fac_ptr;
  CHECK(factory != NULL, "neg DS factory NULL");
  if (factory) {
    for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
      OS_WCHAR w[128];
      for (size_t k = 0; k <= strlen(escapes[i]); k++) w[k] = (uint8_t)escapes[i][k];
      IDStorageFile *f = (IDStorageFile *)0x1;
      HRESULT hr = factory->v->OpenFile(factory, (const WCHAR *)w, &IID_IDStorageFile, (void **)&f);
      CHECK(hr == E_ACCESSDENIED && f == NULL,
            "DirectStorage traversal '%s' returned hr=0x%08x (expected E_ACCESSDENIED 0x80070005)",
            escapes[i], (uint32_t)hr);
    }
    factory->v->Release(factory);
  }

  // (neg 3) Corrupt PE + missing symbol -> OS_E_DOS_MAGIC / OS_E_TRUNCATED / OS_E_EXPORT_MISSING
  OsDiag diag;
  OsModule *bad_mod = NULL;
  uint8_t trunc_pe[16] = { 'M', 'Z' };
  CHECK(osLoad(&space, trunc_pe, sizeof(trunc_pe), NULL, &bad_mod, &diag) == OS_E_TRUNCATED,
        "expected OS_E_TRUNCATED, got %s", osErrName(diag.code));
  uint8_t bad_magic[128];
  memset(bad_magic, 0, sizeof(bad_magic));
  bad_magic[0] = 'X'; bad_magic[1] = 'Z';
  CHECK(osLoad(&space, bad_magic, sizeof(bad_magic), NULL, &bad_mod, &diag) == OS_E_DOS_MAGIC,
        "expected OS_E_DOS_MAGIC, got %s", osErrName(diag.code));

  uint64_t miss_va = 0;
  uint32_t miss_mod = 0;
  CHECK(m30GlueLookup(g, "KERNEL32.dll", "DefinitelyNotARealExport_XYZ", 0, &miss_va, NULL, NULL) == OS_E_EXPORT_MISSING,
        "m30GlueLookup missing symbol");
  OsResolver res = m30GlueResolver(g);
  CHECK(osExportResolve(&space, &res, "nonexistent_mod.dll", "NoSuchFunc", 0, &miss_va, &miss_mod, &diag) == OS_E_EXPORT_MISSING,
        "osExportResolve missing symbol: %s", osErrName(diag.code));

  // (neg 4) Unhandled C++ exception -> deterministic HOST_TRAPPED
  {
    int before = atomic_load(&tr.count);
    uint64_t msg = guest_cstr(hrt, "unhandled boom");
    uint64_t args[1] = { msg };
    HostOutcome o = call_thunk(g, "MSVCP140.dll", "?_Xruntime_error@std@@YAXPEBD@Z", 0, 1, args, NULL);
    CHECK(o == HOST_TRAPPED && atomic_load(&tr.count) == before + 1,
          "unhandled _Xruntime_error should trap cleanly (o=%d)", (int)o);
    hostFree(hrt, msg);
  }

  m30GlueDestroy(g);
  osSpaceDestroy(&space);
  tmem_destroy(&tm);
}

// GetCurrentThreadStackLimits: the stack the title runs on, on every kind of thread
typedef struct { M30Glue *g; uint64_t lo, hi, teb_lo, teb_hi; int ok; } StackTestCtx;

static int ask_stack_limits(M30Glue *g, uint64_t *lo, uint64_t *hi) {
  HostRt *hrt = m30GlueHostRt(g);
  uint64_t va = hostMalloc(hrt, 16), v[2] = { 0, 0 }, a[2] = { va, va + 8 };
  int ok = va && hostWrite(hrt, va, v, 16) == 0 &&
           call_thunk(g, "api-ms-win-core-processthreads-l1-1-1.dll", "GetCurrentThreadStackLimits", 0, 2, a, NULL) == HOST_RET &&
           hostRead(hrt, va, v, 16) == 0;
  hostFree(hrt, va);
  *lo = v[0]; *hi = v[1];
  return ok;
}

static OS_DWORD stack_created_fn(void *param) {
  StackTestCtx *c = (StackTestCtx *)param;
  OsTlsThreadState *ts = osWin32CurrentThreadTls();
  c->ok = ts && hostRead(m30GlueHostRt(c->g), ts->base.teb + OS_TEB_STACK_BASE, &c->teb_hi, 8) == 0 &&
          hostRead(m30GlueHostRt(c->g), ts->base.teb + OS_TEB_STACK_LIMIT, &c->teb_lo, 8) == 0 &&
          ask_stack_limits(c->g, &c->lo, &c->hi);
  return 0;
}

// The main thread and a callback's thread: made outside CreateThread, their stack told to the runtime as xnative_run.m does.
static void *stack_told_fn(void *param) {
  StackTestCtx *c = (StackTestCtx *)param;
  hostThreadSetStack(m30GlueHostRt(c->g), c->teb_lo, c->teb_hi);
  c->ok = ask_stack_limits(c->g, &c->lo, &c->hi);
  hostThreadSetStack(m30GlueHostRt(c->g), 0, 0);   // the callback is over, its stack is given back
  uint64_t lo = 0, hi = 0;
  c->ok = c->ok && ask_stack_limits(c->g, &lo, &hi) && lo != c->teb_lo && hi != c->teb_hi;
  return NULL;
}

static void test_stack_limits(void) {
  printf("[pos 5] GetCurrentThreadStackLimits on a created thread, the main thread and a callback's thread\n");
  TestMem tm;
  tmem_init(&tm);
  OsMemOps ops = tmem_ops(&tm);
  OsSpace space;
  osSpaceInit(&space, &ops);
  SynthPe pe = synth_pe_create(0x8230000000ull, 0, 1, 0xCAFE0000u);
  OsModule *mod = NULL;
  OsDiag diag;
  OsLoadOpts lo = { .name = "title_stack.exe", .base = 0x8230000000ull };
  CHECK(osLoad(&space, pe.buf, pe.size, &lo, &mod, &diag) == OS_OK, "osLoad title_stack: %s", diag.text);
  CHECK(osProcessInit(&space, mod, &diag) == OS_OK, "osProcessInit");
  CHECK(osTlsAssign(&space, &diag) == OS_OK, "osTlsAssign");
  TrapRec tr;
  memset(&tr, 0, sizeof(tr));
  M30GlueConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.mem = ops;
  cfg.space = &space;
  cfg.trap = trap_hook_cb;
  cfg.trap_ctx = &tr;
  cfg.tp_workers = 1;
  OsErr err = OS_OK;
  M30Glue *g = m30GlueCreate(&cfg, &err);
  CHECK(g != NULL && err == OS_OK, "m30GlueCreate failed");
  if (g) {
    StackTestCtx c = { .g = g };
    uint64_t ct[6] = { 0, 0x40000, (uint64_t)(uintptr_t)stack_created_fn, (uint64_t)(uintptr_t)&c, 0, 0 }, h = 0;
    CHECK(call_thunk(g, "api-ms-win-core-processthreads-l1-1-0.dll", "CreateThread", 0, 6, ct, &h) == HOST_RET && h, "CreateThread");
    uint64_t w[2] = { h, 5000 }, wr = 1;
    CHECK(call_thunk(g, "KERNEL32.dll", "WaitForSingleObject", 0, 2, w, &wr) == HOST_RET && wr == 0, "wait for the thread");
    call_thunk(g, "KERNEL32.dll", "CloseHandle", 0, 1, &h, NULL);
    CHECK(c.ok && c.teb_hi - c.teb_lo == 0xFC000,   // the 1 MiB of a new program without the gap; 0x40000 is only what is there from the start
          "created thread: TEB %llx..%llx", (unsigned long long)c.teb_lo, (unsigned long long)c.teb_hi);
    CHECK(c.lo == c.teb_lo && c.hi == c.teb_hi, "created thread: limits %llx..%llx, TEB %llx..%llx", (unsigned long long)c.lo,
          (unsigned long long)c.hi, (unsigned long long)c.teb_lo, (unsigned long long)c.teb_hi);

    StackTestCtx d = { .g = g, .teb_lo = 0x8e00000000ull, .teb_hi = 0x8e00100000ull };
    pthread_t t;
    CHECK(pthread_create(&t, NULL, stack_told_fn, &d) == 0 && pthread_join(t, NULL) == 0, "thread");
    CHECK(d.ok, "main thread or callback: the call, or limits of a stack that is given back");
    CHECK(d.lo == d.teb_lo && d.hi == d.teb_hi, "main thread or callback: limits %llx..%llx, its stack is %llx..%llx",
          (unsigned long long)d.lo, (unsigned long long)d.hi, (unsigned long long)d.teb_lo, (unsigned long long)d.teb_hi);
    CHECK(atomic_load(&tr.count) == 0, "unexpected traps: %d (%s)", atomic_load(&tr.count), tr.last_detail);
    m30GlueDestroy(g);
  }
  osSpaceDestroy(&space);
  free(pe.buf);
  tmem_destroy(&tm);
}

int main(int argc, char **argv) {
  int neg = 0, stack = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!strcmp(argv[i], "--stack")) stack = 1;
  }

  if (stack) {
    test_stack_limits();
  } else if (neg) {
    test_negative_suite();
  } else {
    test_real_5pe_bind();
    test_live_throw_catch();
    test_vfs_overlapped_dstorage_input_audio_tp();
    test_stack_limits();
  }

  int checks = atomic_load(&g_checks);
  int failures = atomic_load(&g_failures);
  printf("%s: %d checks, %d failures\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
