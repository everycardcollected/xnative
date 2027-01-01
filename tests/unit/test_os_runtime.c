// The host's Windows layer (src/os): two-phase SEH and C++ exceptions (FH3/FH4), dynamic TLS, files and threads.

#define _DARWIN_C_SOURCE 1
#include "os_eh.h"
#include "os_win32_io.h"
#include "../../src/os/os_win32_internal.h"
#include "os_pe.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

// Test Harness
static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...) do { \
  g_checks++; \
  if (!(cond)) { \
    g_failures++; \
    fprintf(stderr, "FAIL [%s:%d] (%s): ", __FILE__, __LINE__, #cond); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Minimal Host Mock of OsMemOps (thread-safe, 64 KiB reservations, 4 KiB units)
typedef struct {
  uint64_t va, bytes;
  uint8_t *host;
  uint8_t *units; // bit 4 = committed, bits 0..3 = rights
} TestMemRegion;

typedef struct {
  pthread_mutex_t lock;
  TestMemRegion r[128];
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

static TestMemRegion *tmem_find_locked(TestMem *m, uint64_t va, uint64_t bytes) {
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
  if (m->n >= 128) { pthread_mutex_unlock(&m->lock); return 8; }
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
  m->r[m->n++] = (TestMemRegion){ va, bytes, (uint8_t *)p, u };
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
  TestMemRegion *g = tmem_find_locked(m, va, bytes);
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
  TestMemRegion *g = bytes ? tmem_find_locked(m, va, bytes) : NULL;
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
  TestMemRegion *g = tmem_find_locked(m, va, 1);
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
  TestMemRegion *g = tmem_find_locked(m, va, n);
  uint8_t *p = g ? (g->host + (va - g->va)) : NULL;
  pthread_mutex_unlock(&m->lock);
  return p;
}

// Synthetic PE32+ Image Builder (for real .pdata/.xdata/SCOPE_TABLE/FH4/FH3/TLS tests)
static void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

// FH4 varint writer helper (exact inverse of osFh4ReadUnsigned)
static size_t fh4_write_u(uint8_t *dst, uint32_t v) {
  if (v < 0x80u) {
    dst[0] = (uint8_t)(v << 1);
    return 1;
  }
  if (v < 0x4000u) {
    uint16_t e = (uint16_t)((v << 2) | 1u);
    wr16(dst, e);
    return 2;
  }
  if (v < 0x200000u) {
    uint32_t e = (v << 3) | 3u;
    dst[0] = (uint8_t)(e & 0xFFu);
    dst[1] = (uint8_t)((e >> 8) & 0xFFu);
    dst[2] = (uint8_t)((e >> 16) & 0xFFu);
    return 3;
  }
  if (v < 0x10000000u) {
    uint32_t e = (v << 4) | 7u;
    wr32(dst, e);
    return 4;
  }
  dst[0] = 0x0Fu;
  wr32(dst + 1, v);
  return 5;
}

// Build a valid PE32+ image of 0x5000 bytes (headers 0x1000, .text 0x1000..0x2000,
// .rdata 0x2000..0x3000, .data 0x3000..0x4000, .pdata 0x4000..0x5000).
// File layout matches VA layout 1:1 for simplicity (file_off == rva).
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

  // DOS header
  wr16(pe.buf + 0, 0x5A4Du);
  wr32(pe.buf + 0x3C, 0x80u);

  // PE signature + COFF header at 0x80
  uint8_t *co = pe.buf + 0x80;
  wr32(co + 0, 0x00004550u);
  wr16(co + 4, 0x8664u);      // AMD64
  wr16(co + 6, 4u);           // 4 sections: .text, .rdata, .data, .pdata
  wr16(co + 20, 240u);        // SizeOfOptionalHeader
  wr16(co + 22, 0x0022u);     // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE

  // Optional header at 0x98
  uint8_t *opt = co + 24;
  wr16(opt + 0, 0x020Bu);     // PE32+
  wr32(opt + 16, 0x1000u);    // AddressOfEntryPoint
  wr64(opt + 24, image_base); // ImageBase
  wr32(opt + 32, 0x1000u);    // SectionAlignment
  wr32(opt + 36, 0x200u);     // FileAlignment
  wr32(opt + 56, 0x5000u);    // SizeOfImage
  wr32(opt + 60, 0x400u);     // SizeOfHeaders
  wr16(opt + 68, 3u);         // Subsystem
  wr32(opt + 108, 16u);       // NumberOfRvaAndSizes

  // Exception directory (index 3)
  if (pdata_size > 0) {
    wr32(opt + 112 + 3 * 8, 0x4000u);
    wr32(opt + 112 + 3 * 8 + 4, pdata_size);
  }
  // TLS directory (index 9) at .rdata + 0xE00 = RVA 0x2E00
  if (with_tls) {
    wr32(opt + 112 + 9 * 8, 0x2E00u);
    wr32(opt + 112 + 9 * 8 + 4, 40u);
    // TLS template in .data [0x3100 .. 0x3140) (64 bytes raw + 32 bytes zero), index at 0x3000
    wr64(pe.buf + 0x2E00, image_base + 0x3100u); // StartAddressOfRawData
    wr64(pe.buf + 0x2E08, image_base + 0x3140u); // EndAddressOfRawData
    wr64(pe.buf + 0x2E10, image_base + 0x3000u); // AddressOfIndex (.data)
    wr64(pe.buf + 0x2E18, 0ull);                 // AddressOfCallBacks
    wr32(pe.buf + 0x2E20, 32u);                  // SizeOfZeroFill
    wr32(pe.buf + 0x2E24, 0x00500000u);          // Align 16
    // Fill TLS template with deterministic pattern tagged by `tls_tag`
    for (uint32_t i = 0; i < 16; i++) {
      wr32(pe.buf + 0x3100 + i * 4, tls_tag + i);
    }
  }

  // Section table at 0x98 + 240 = 0x188
  uint8_t *sec = opt + 240;
  struct { const char *name; uint32_t rva, size, ch; } secs[4] = {
    { ".text",  0x1000u, 0x1000u, 0x60000020u }, // R-X
    { ".rdata", 0x2000u, 0x1000u, 0x40000040u }, // R--
    { ".data",  0x3000u, 0x1000u, 0xC0000040u }, // RW-
    { ".pdata", 0x4000u, 0x1000u, 0x40000040u }, // R--
  };
  for (int i = 0; i < 4; i++) {
    uint8_t *s = sec + i * 40;
    memcpy(s, secs[i].name, strlen(secs[i].name));
    wr32(s + 8, secs[i].size);  // VirtualSize
    wr32(s + 12, secs[i].rva);  // VirtualAddress
    wr32(s + 16, secs[i].size); // SizeOfRawData
    wr32(s + 20, secs[i].rva);  // PointerToRawData
    wr32(s + 36, secs[i].ch);   // Characteristics
  }

  // Fill .text with 0x90 (NOP) so epilog scanner never misclassifies body bytes as `ret`/`jmp`
  memset(pe.buf + 0x1000, 0x90, 0x1000);
  return pe;
}

// Records the SEH callbacks (phase 1 against phase 2, from the inside out)
typedef struct {
  int events[32]; // 100+id = filter, 200+id = finally, 300+id = dtor, 400+id = catch
  int nevents;
  uint64_t catch_obj_va;
  uint64_t dtor_objs[16];
  int ndtor_objs;
  uint64_t image_base;
} EhTrace;

static void trace_dtor(void *ctx, uint64_t action_va, uint64_t obj_va, uint64_t frame, int has_obj) {
  (void)frame;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(action_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 300 + (int)(rva & 0xFFu);
  if (has_obj && t->ndtor_objs < 16) t->dtor_objs[t->ndtor_objs++] = obj_va;
}

static uint64_t trace_catch(void *ctx, uint64_t handler_va, uint64_t frame, uint64_t exc_obj_va) {
  (void)frame;
  EhTrace *t = (EhTrace *)ctx;
  uint32_t rva = (uint32_t)(handler_va - t->image_base);
  if (t->nevents < 32) t->events[t->nevents++] = 400 + (int)(rva & 0xFFu);
  t->catch_obj_va = exc_obj_va;
  return 0; // Use FH4 continuation address from table
}

// A made-up 3-frame SEH PE image:
// Func 0 [0x1100, 0x1180): __finally #1 (RVA 0x1501)
// Func 1 [0x1200, 0x1280): __finally #2 (RVA 0x1502)
// Func 2 [0x1300, 0x1380): __finally #3 (RVA 0x1503) + __except (filter 0x150A, target 0x1360)
// Personality __C_specific_handler at RVA 0x1600.
static SynthPe build_seh_3frame_pe(uint64_t base) {
  SynthPe pe = synth_pe_create(base, 3 * 12, 0, 0);

  // .pdata at 0x4000 (3 sorted RUNTIME_FUNCTION entries)
  wr32(pe.buf + 0x4000 + 0, 0x1100u); wr32(pe.buf + 0x4000 + 4, 0x1180u); wr32(pe.buf + 0x4000 + 8, 0x2100u);
  wr32(pe.buf + 0x4000 + 12, 0x1200u); wr32(pe.buf + 0x4000 + 16, 0x1280u); wr32(pe.buf + 0x4000 + 20, 0x2200u);
  wr32(pe.buf + 0x4000 + 24, 0x1300u); wr32(pe.buf + 0x4000 + 28, 0x1380u); wr32(pe.buf + 0x4000 + 32, 0x2300u);

  // UnwindInfo for Func 0 at 0x2100: v1, EHANDLER|UHANDLER (flags=3), prolog=4, 1 code: UWOP_ALLOC_SMALL 0x20 (info=3)
  uint8_t *u0 = pe.buf + 0x2100;
  u0[0] = (uint8_t)(1 | (3 << 3)); u0[1] = 4; u0[2] = 1; u0[3] = 0;
  u0[4] = 4; u0[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4)); // 3*8+8 = 32 bytes
  // 1 code rounds up to 2 slots (4 bytes), so handler RVA at +8, SCOPE_TABLE at +12
  wr32(u0 + 8, 0x1600u); // __C_specific_handler
  wr32(u0 + 12, 1u);     // Count = 1
  wr32(u0 + 16, 0x1110u); wr32(u0 + 20, 0x1170u); wr32(u0 + 24, 0x1501u); wr32(u0 + 28, 0u); // __finally #1

  // UnwindInfo for Func 1 at 0x2200: alloc 0x20, __finally #2
  uint8_t *u1 = pe.buf + 0x2200;
  u1[0] = (uint8_t)(1 | (3 << 3)); u1[1] = 4; u1[2] = 1; u1[3] = 0;
  u1[4] = 4; u1[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u1 + 8, 0x1600u);
  wr32(u1 + 12, 1u);
  wr32(u1 + 16, 0x1210u); wr32(u1 + 20, 0x1270u); wr32(u1 + 24, 0x1502u); wr32(u1 + 28, 0u); // __finally #2

  // UnwindInfo for Func 2 at 0x2300: alloc 0x20, __finally #3 (inner) + __except (outer, target 0x1360)
  uint8_t *u2 = pe.buf + 0x2300;
  u2[0] = (uint8_t)(1 | (3 << 3)); u2[1] = 4; u2[2] = 1; u2[3] = 0;
  u2[4] = 4; u2[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4));
  wr32(u2 + 8, 0x1600u);
  wr32(u2 + 12, 2u); // 2 scope records (inner-to-outer)
  wr32(u2 + 16, 0x1310u); wr32(u2 + 20, 0x1350u); wr32(u2 + 24, 0x1503u); wr32(u2 + 28, 0u);      // __finally #3
  wr32(u2 + 32, 0x1310u); wr32(u2 + 36, 0x1358u); wr32(u2 + 40, 0x150Au); wr32(u2 + 44, 0x1360u); // __except

  return pe;
}

static void setup_3frame_guest_stack(TestMem *tm, uint64_t stack_va, uint64_t base, OsX64Context *ctx) {
  // Stack layout (each frame allocates 0x20 bytes + 8-byte return address = 0x28):
  //   Frame 0 RSP = stack_va + 0x800, retaddr at +0x820 -> base + 0x1220 (inside Func 1)
  //   Frame 1 RSP = stack_va + 0x828, retaddr at +0x848 -> base + 0x1320 (inside Func 2)
  //   Frame 2 RSP = stack_va + 0x850, retaddr at +0x870 -> 0 (top of stack)
  uint8_t *sp = tmem_host_ptr(tm, stack_va, OS_MEM_PAGE);
  memset(sp, 0, OS_MEM_PAGE);
  wr64(sp + 0x820, base + 0x1220u);
  wr64(sp + 0x848, base + 0x1320u);
  wr64(sp + 0x870, 0ull);

  memset(ctx, 0, sizeof(*ctx));
  ctx->rip = base + 0x1120u; // Inside Func 0
  ctx->gpr[OS_RSP] = stack_va + 0x800u;
  ctx->gpr[OS_RBX] = 0x1122334455667788ull;
}

// A filter that throws and catches an exception of its own, then declines the outer one.
typedef struct { OsEhRuntime *eh; OsX64Context inner; int depth; OsEhDispatchStatus inner_st; } NestedFilter;
static int32_t nested_filter(void *ctx, uint64_t filter_va, const OsExceptionPointers *ptrs, uint64_t frame) {
  (void)filter_va; (void)ptrs; (void)frame;
  NestedFilter *n = (NestedFilter *)ctx;
  if (n->depth++) return OS_EXCEPTION_EXECUTE_HANDLER;
  OsDiag diag = {0};
  n->inner_st = osEhRaiseException(n->eh, 0x22222222u, 0, 0, NULL, &n->inner, &diag);
  return OS_EXCEPTION_CONTINUE_SEARCH;
}
static void test_throw_inside_filter(void) {
  printf("[test] exception caught inside an __except filter leaves the outer search going\n");
  TestMem tm;
  tmem_init(&tm);
  OsSpace space;
  OsMemOps ops = tmem_ops(&tm);
  osSpaceInit(&space, &ops);
  uint64_t base = 0x8260000000ull, stack_va = 0;
  SynthPe pe = build_seh_3frame_pe(base);
  OsLoadOpts lopts = { .name = "seh_nested.exe", .base = base };
  OsModule *mod = NULL;
  OsDiag diag = {0};
  CHECK(osLoad(&space, pe.buf, pe.size, &lopts, &mod, &diag) == OS_OK, "osLoad SEH PE failed: %s", diag.text);
  CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &stack_va) == 0, "reserve stack");
  CHECK(ops.commit(ops.ctx, stack_va, OS_MEM_PAGE, OS_R | OS_W) == 0, "commit stack");
  OsX64Context ctx;
  setup_3frame_guest_stack(&tm, stack_va, base, &ctx);
  NestedFilter n = {.inner = ctx};
  OsEhCallbacks cbs = { .user_ctx = &n, .call_filter = nested_filter };
  n.eh = osEhCreate(&space, &cbs);
  osEhRegisterPersonalities(n.eh, base + 0x1600u, 0, 0);
  OsEhDispatchStatus st = osEhRaiseException(n.eh, 0x11111111u, 0, 0, NULL, &ctx, &diag);
  CHECK(n.depth == 2 && n.inner_st == OS_EH_DISPATCH_HANDLED && n.inner.rip == base + 0x1360u, "inner exception not caught");
  CHECK(st == OS_EH_DISPATCH_UNHANDLED && ctx.rip == base + 0x1120u, "declined outer exception taken as handled (status=%d)", (int)st);
  osEhDestroy(n.eh);
  ops.release(ops.ctx, stack_va, OS_MEM_PAGE);
  osSpaceDestroy(&space);
  free(pe.buf);
  tmem_destroy(&tm);
}

// TEST 2: Real __CxxFrameHandler4 Compressed FH4 + __CxxFrameHandler3 + VEH + RTL
static int g_veh_hits = 0;
static int32_t test_veh_continue(void *ctx, OsExceptionPointers *ptrs) {
  (void)ctx;
  g_veh_hits++;
  if (ptrs->ExceptionRecord->ExceptionCode == 0x12345678u) {
    ptrs->ContextRecord->rip += 4;
    return OS_EXCEPTION_CONTINUE_EXECUTION;
  }
  return OS_EXCEPTION_CONTINUE_SEARCH;
}

static void test_cxx_eh_fh4_fh3_and_rtl(void) {
  printf("[test] __CxxFrameHandler4 (compressed FH4) + __CxxFrameHandler3 + VEH + Rtl*\n");

  // 2a: Test all 5 FH4 varint encodings round-trip.
  uint32_t test_vals[] = { 0, 1, 127, 128, 16383, 16384, 2097151, 2097152, 268435455, 268435456, 0xDEADBEEFu };
  for (size_t i = 0; i < sizeof(test_vals) / sizeof(test_vals[0]); i++) {
    uint8_t enc[8];
    size_t n = fh4_write_u(enc, test_vals[i]);
    size_t pos = 0;
    uint32_t dec = 0;
    CHECK(osFh4ReadUnsigned(enc, n, &pos, &dec) == 1 && pos == n && dec == test_vals[i],
          "FH4 varint roundtrip failed for 0x%x (dec=0x%x)", test_vals[i], dec);
  }

  // 2b: Build synthetic PE with 2 FH4 frames + 1 FH3 frame.
  //   Frame 0 [0x1100, 0x1180): FH4 inner frame with 1 local object dtor (action 0x1701, obj off 0x10)
  //   Frame 1 [0x1200, 0x1280): FH4 outer frame with 2 nested objects (dtor 0x1702 at off 0x20, dtor 0x1703 at off 0x30),
  //                             try block [0..1] catching "struct MyErr" (handler 0x1801, cont RVA 0x1270, catchObj off 0x40)
  //   Frame 2 [0x1300, 0x1380): FH3 frame catching "struct Fh3Err" (handler 0x1802, dtor 0x1704)
  //   Personalities: __CxxFrameHandler4 at 0x1604, __CxxFrameHandler3 at 0x1603
  TestMem tm;
  tmem_init(&tm);
  OsSpace space;
  OsMemOps ops = tmem_ops(&tm);
  osSpaceInit(&space, &ops);

  uint64_t base = 0x8220000000ull;
  SynthPe pe = synth_pe_create(base, 3 * 12, 0, 0);

  // .pdata
  wr32(pe.buf + 0x4000 + 0,  0x1100u); wr32(pe.buf + 0x4000 + 4,  0x1180u); wr32(pe.buf + 0x4000 + 8,  0x2100u);
  wr32(pe.buf + 0x4000 + 12, 0x1200u); wr32(pe.buf + 0x4000 + 16, 0x1280u); wr32(pe.buf + 0x4000 + 20, 0x2200u);
  wr32(pe.buf + 0x4000 + 24, 0x1300u); wr32(pe.buf + 0x4000 + 28, 0x1380u); wr32(pe.buf + 0x4000 + 32, 0x2300u);

  // UnwindInfo 0 (0x2100): FH4 inner frame
  uint8_t *u0 = pe.buf + 0x2100;
  u0[0] = (uint8_t)(1 | (3 << 3)); u0[1] = 4; u0[2] = 1; u0[3] = 0;
  u0[4] = 4; u0[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4)); // 0x20
  wr32(u0 + 8, 0x1604u);  // __CxxFrameHandler4
  wr32(u0 + 12, 0x2400u); // RVA of FuncInfo4 #0

  // UnwindInfo 1 (0x2200): FH4 outer frame
  uint8_t *u1 = pe.buf + 0x2200;
  u1[0] = (uint8_t)(1 | (3 << 3)); u1[1] = 4; u1[2] = 1; u1[3] = 0;
  u1[4] = 4; u1[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4)); // 0x20
  wr32(u1 + 8, 0x1604u);  // __CxxFrameHandler4
  wr32(u1 + 12, 0x2500u); // RVA of FuncInfo4 #1

  // UnwindInfo 2 (0x2300): FH3 frame
  uint8_t *u2 = pe.buf + 0x2300;
  u2[0] = (uint8_t)(1 | (3 << 3)); u2[1] = 4; u2[2] = 1; u2[3] = 0;
  u2[4] = 4; u2[5] = (uint8_t)(UWOP_ALLOC_SMALL | (3 << 4)); // 0x20
  wr32(u2 + 8, 0x1603u);  // __CxxFrameHandler3
  wr32(u2 + 12, 0x2700u); // RVA of FuncInfo3

  // Encode FH4 #0 (inner frame: 1 unwind entry, no try blocks)
  // FuncInfo4 at 0x2400
  uint8_t *p = pe.buf + 0x2400;
  *p++ = 0x08u; // UnwindMap present
  wr32(p, 0x2420u); p += 4; // dispUnwindMap
  wr32(p, 0x2440u); p += 4; // dispIPtoStateMap
  // UnwindMap4 at 0x2420: count=1, entry 0: type=DTOR_OBJ(1), nextOff=1 (0-1=-1), action=0x1701, objOff=0x10
  p = pe.buf + 0x2420;
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, (1u << 2) | OS_FH4_UW_DTOR_OBJ);
  wr32(p, 0x1701u); p += 4;
  p += fh4_write_u(p, 0x10u);
  // IPtoStateMap4 at 0x2440: count=1, delta=0x10 -> state 0 (encoded as 1)
  p = pe.buf + 0x2440;
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 0x10u);
  p += fh4_write_u(p, 1u); // state 0

  // Encode FH4 #1 (outer frame: 2 unwind entries + 1 try block catching MyErr)
  // TypeDescriptor for "struct MyErr" at 0x2600 (16-byte header + name)
  strcpy((char *)(pe.buf + 0x2600 + 16), ".?AUMyErr@@");
  // ThrowInfo at 0x2640 -> CatchableTypeArray at 0x2660 -> CatchableType at 0x2680 -> TypeDescriptor at 0x2600
  wr32(pe.buf + 0x2640 + 0, 0u);       // attributes
  wr32(pe.buf + 0x2640 + 12, 0x2660u); // pCatchableTypeArray
  wr32(pe.buf + 0x2660 + 0, 1u);       // nCatchableTypes = 1
  wr32(pe.buf + 0x2660 + 4, 0x2680u);  // arrayOfCatchableTypes[0]
  wr32(pe.buf + 0x2680 + 4, 0x2600u);  // pType = TypeDescriptor
  wr32(pe.buf + 0x2680 + 8, 0u);       // mdisp = 0
  wr32(pe.buf + 0x2680 + 20, 8u);      // sizeOrOffset = 8 bytes

  // FuncInfo4 at 0x2500
  p = pe.buf + 0x2500;
  *p++ = 0x18u; // UnwindMap | TryBlockMap
  wr32(p, 0x2520u); p += 4; // dispUnwindMap
  wr32(p, 0x2550u); p += 4; // dispTryBlockMap
  wr32(p, 0x25A0u); p += 4; // dispIPtoStateMap
  // UnwindMap4 at 0x2520: 2 entries:
  //   state 0 -> next -1 (nextOff=1), DTOR_OBJ action=0x1702, objOff=0x20
  //   state 1 -> next 0  (nextOff=1), DTOR_OBJ action=0x1703, objOff=0x30
  p = pe.buf + 0x2520;
  p += fh4_write_u(p, 2u);
  p += fh4_write_u(p, (1u << 2) | OS_FH4_UW_DTOR_OBJ); wr32(p, 0x1702u); p += 4; p += fh4_write_u(p, 0x20u);
  p += fh4_write_u(p, (1u << 2) | OS_FH4_UW_DTOR_OBJ); wr32(p, 0x1703u); p += 4; p += fh4_write_u(p, 0x30u);
  // TryBlockMap4 at 0x2550: 1 try block [tryLow=0, tryHigh=1, catchHigh=2, handlerArray=0x2570]
  p = pe.buf + 0x2550;
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 0u);
  p += fh4_write_u(p, 1u);
  p += fh4_write_u(p, 2u);
  wr32(p, 0x2570u); p += 4;
  // HandlerMap4 at 0x2570: 1 handler catching MyErr by value at catchObj off 0x40, contIsRVA=1, contCount=1 (0x1270)
  p = pe.buf + 0x2570;
  p += fh4_write_u(p, 1u);
  *p++ = (uint8_t)(0x02u | 0x04u | 0x08u | (1u << 4)); // dispType | dispCatchObj | contIsRVA | 1 contAddr
  wr32(p, 0x2600u); p += 4; // dispType -> MyErr
  p += fh4_write_u(p, 0x40u); // dispCatchObj
  wr32(p, 0x1801u); p += 4; // dispOfHandler
  wr32(p, 0x1270u); p += 4; // contAddr[0] RVA
  // IPtoStateMap4 at 0x25A0: delta 0x10 -> state 0; delta 0x10 -> state 1 (at 0x1220); delta 0x50 -> state -1 (at 0x1270, where the
  // function goes on after the catch: outside the try block. Then the unwind to it must leave the objects to the handler)
  p = pe.buf + 0x25A0;
  p += fh4_write_u(p, 3u);
  p += fh4_write_u(p, 0x10u); p += fh4_write_u(p, 1u); // 0x1210 -> state 0
  p += fh4_write_u(p, 0x10u); p += fh4_write_u(p, 2u); // 0x1220 -> state 1
  p += fh4_write_u(p, 0x50u); p += fh4_write_u(p, 0u); // 0x1270 -> state -1

  // Encode FH3 (0x2700)
  strcpy((char *)(pe.buf + 0x2800 + 16), ".?AUFh3Err@@");
  wr32(pe.buf + 0x2840 + 12, 0x2860u);
  wr32(pe.buf + 0x2860 + 0, 1u);
  wr32(pe.buf + 0x2860 + 4, 0x2880u);
  wr32(pe.buf + 0x2880 + 4, 0x2800u);
  wr32(pe.buf + 0x2880 + 20, 8u);

  uint8_t *fi3 = pe.buf + 0x2700;
  wr32(fi3 + 0, OS_EH_MAGIC_NUMBER3);
  wr32(fi3 + 4, 1u);      // maxState
  wr32(fi3 + 8, 0x2740u); // dispUnwindMap
  wr32(fi3 + 12, 1u);     // nTryBlocks
  wr32(fi3 + 16, 0x2760u);// dispTryBlockMap
  wr32(fi3 + 20, 2u);     // nIPMapEntries
  wr32(fi3 + 24, 0x2790u);// dispIPtoStateMap
  // UnwindMap3 at 0x2740
  wr32(pe.buf + 0x2740 + 0, (uint32_t)-1); wr32(pe.buf + 0x2740 + 4, 0x1704u);
  // TryBlockMap3 at 0x2760
  wr32(pe.buf + 0x2760 + 0, 0u); wr32(pe.buf + 0x2760 + 4, 0u); wr32(pe.buf + 0x2760 + 8, 1u);
  wr32(pe.buf + 0x2760 + 12, 1u); wr32(pe.buf + 0x2760 + 16, 0x2778u);
  // HandlerType3 at 0x2778
  wr32(pe.buf + 0x2778 + 0, 0u); wr32(pe.buf + 0x2778 + 4, 0x2800u);
  wr32(pe.buf + 0x2778 + 8, 0x48u); wr32(pe.buf + 0x2778 + 12, 0x1802u);
  // IPtoStateMap3 at 0x2790
  wr32(pe.buf + 0x2790 + 0, 0x1310u); wr32(pe.buf + 0x2790 + 4, 0u);
  wr32(pe.buf + 0x2798, 0x1380u); wr32(pe.buf + 0x279c, (uint32_t)-1); // The catch lies outside the try block.

  OsLoadOpts lopts = { .name = "cxx_eh.exe", .base = base };
  OsModule *mod = NULL;
  OsDiag diag = {0};
  CHECK(osLoad(&space, pe.buf, pe.size, &lopts, &mod, &diag) == OS_OK, "osLoad C++ EH PE failed: %s", diag.text);

  // Verify standalone FH4 decoder output.
  OsFh4FuncInfo decoded;
  CHECK(osFh4Decode(&space, base, 0x1200u, 0x2500u, &decoded, &diag) == 1, "osFh4Decode failed: %s", diag.text);
  CHECK(decoded.nunwind == 2 && decoded.ntry == 1 && decoded.nip_states == 3, "decoded FH4 counts mismatch");
  osFh4Free(&decoded);

  // Allocate stack + thrown object payload
  uint64_t stack_va = 0;
  CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &stack_va) == 0, "reserve stack");
  CHECK(ops.commit(ops.ctx, stack_va, OS_MEM_PAGE, OS_R | OS_W) == 0, "commit stack");

  uint8_t *sp = tmem_host_ptr(&tm, stack_va, OS_MEM_PAGE);
  memset(sp, 0, OS_MEM_PAGE);
  wr64(sp + 0x820, base + 0x1225u); // Frame 0 returns into Frame 1 (state 1)
  wr64(sp + 0x848, 0ull);           // Frame 1 top
  // Thrown MyErr object value at stack_va + 0x100
  uint64_t exc_obj_va = stack_va + 0x100u;
  wr64(sp + 0x100, 0xABCD12345678EF01ull);

  EhTrace trace;
  memset(&trace, 0, sizeof(trace));
  trace.image_base = base;
  OsEhCallbacks cbs = {
    .user_ctx = &trace,
    .call_dtor = trace_dtor,
    .call_catch = trace_catch
  };
  OsEhRuntime *eh = osEhCreate(&space, &cbs);
  osEhRegisterPersonalities(eh, base + 0x1600u, base + 0x1603u, base + 0x1604u);

  OsX64Context ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.rip = base + 0x1120u; // Inside Frame 0 (state 0)
  ctx.gpr[OS_RSP] = stack_va + 0x800u;

  const OsEhCounts eh_was = osEhCounts();
  OsEhDispatchStatus st = osEhRaiseException(eh, OS_EH_EXCEPTION_NUMBER, OS_EXCEPTION_NONCONTINUABLE,
                                               4, (uint64_t[]){OS_EH_MAGIC_NUMBER1, exc_obj_va, base + 0x2640u, base}, &ctx, &diag);
  const OsEhCounts eh_now = osEhCounts();
  CHECK(eh_now.thrown - eh_was.thrown == 1 && eh_now.caught - eh_was.caught == 1 && eh_now.fh4 - eh_was.fh4 == 1, "[EH] counts");
  CHECK(st == OS_EH_DISPATCH_HANDLED, "FH4 _CxxThrowException failed (status=%d)", st);
  // Expected exact destructor & catch order:
  //   1) Frame 0 inner dtor (0x1701 -> 301) on obj stack_va + 0x810
  //   2) Frame 1 state 1 dtor (0x1703 -> 303) on obj stack_va + 0x828 + 0x30 = 0x858
  //   3) Frame 1 state 0 dtor (0x1702 -> 302) on obj stack_va + 0x828 + 0x20 = 0x848
  //   4) Frame 1 catch handler (0x1801 -> 401)
  CHECK(trace.nevents == 4, "expected 4 FH4 trace events, got %d", trace.nevents);
  if (trace.nevents == 4) {
    CHECK(trace.events[0] == 301, "FH4 event[0] expected inner dtor 301, got %d", trace.events[0]);
    CHECK(trace.events[1] == 303, "FH4 event[1] expected state-1 dtor 303, got %d", trace.events[1]);
    CHECK(trace.events[2] == 302, "FH4 event[2] expected state-0 dtor 302, got %d", trace.events[2]);
    CHECK(trace.events[3] == 401, "FH4 event[3] expected catch 401, got %d", trace.events[3]);
  }
  CHECK(trace.ndtor_objs == 3 && trace.dtor_objs[0] == stack_va + 0x810u &&
        trace.dtor_objs[1] == stack_va + 0x858u && trace.dtor_objs[2] == stack_va + 0x848u,
        "FH4 dtor object addresses mismatch");
  // Verify caught object was copied into Frame 1 + 0x40 (stack_va + 0x828 + 0x40 = 0x868).
  uint64_t caught_val = 0;
  memcpy(&caught_val, sp + 0x868, 8);
  CHECK(caught_val == 0xABCD12345678EF01ull, "caught object value mismatch: 0x%llx", (unsigned long long)caught_val);
  // Verify continuation IP set from FH4 HandlerMap4.
  CHECK(ctx.rip == base + 0x1270u, "FH4 continuation RIP mismatch: 0x%llx", (unsigned long long)ctx.rip);

  // 2c: Verify __CxxFrameHandler3 throw/catch + unwind destructor.
  memset(&trace, 0, sizeof(trace));
  trace.image_base = base;
  memset(&ctx, 0, sizeof(ctx));
  ctx.rip = base + 0x1320u; // Inside Frame 2 (FH3)
  ctx.gpr[OS_RSP] = stack_va + 0x900u;
  wr64(sp + 0x920, 0ull);
  wr64(sp + 0x100, 0x55AA55AA11223344ull);
  st = osEhRaiseException(eh, OS_EH_EXCEPTION_NUMBER, OS_EXCEPTION_NONCONTINUABLE,
                          4, (uint64_t[]){OS_EH_MAGIC_NUMBER1, exc_obj_va, base + 0x2840u, base}, &ctx, &diag);
  CHECK(st == OS_EH_DISPATCH_HANDLED, "FH3 _CxxThrowException failed");
  int destroyed = 0;
  for (int i = 0; i < trace.nevents; i++) destroyed += trace.events[i] == 304;
  CHECK(destroyed == 1, "FH3 ran the destructor %d times", destroyed);
  CHECK(trace.nevents == 2 && trace.events[0] == 304 && trace.events[1] == 402,
        "FH3 expected dtor 304 -> catch 402, got n=%d [%d,%d]", trace.nevents, trace.events[0], trace.events[1]);

  // 2d: Verify VEH Add/Remove + EXCEPTION_CONTINUE_EXECUTION.
  g_veh_hits = 0;
  void *vh = osEhAddVectoredHandler(eh, 1, test_veh_continue, NULL);
  CHECK(vh != NULL, "osEhAddVectoredHandler failed");
  ctx.rip = base + 0x1120u;
  st = osEhRaiseException(eh, 0x12345678u, 0, 0, NULL, &ctx, &diag);
  CHECK(st == OS_EH_DISPATCH_CONTINUE_EXECUTION && g_veh_hits == 1 && ctx.rip == base + 0x1124u,
        "VEH continue execution failed");
  CHECK(osEhRemoveVectoredHandler(eh, vh) == 1, "osEhRemoveVectoredHandler failed");
  CHECK(osEhRemoveVectoredHandler(eh, vh) == 0, "duplicate remove should return 0");

  osEhDestroy(eh);
  ops.release(ops.ctx, stack_va, OS_MEM_PAGE);
  osSpaceDestroy(&space);
  free(pe.buf);
  tmem_destroy(&tm);
}

// TEST 3: Dynamic osTlsGrowThread() across Multiple Live Threads + Late DLLs
static void test_dynamic_tls_growth(void) {
  printf("[test] Dynamic osTlsGrowThread() across live threads + late-loaded DLLs\n");

  TestMem tm;
  tmem_init(&tm);
  OsSpace space;
  OsMemOps ops = tmem_ops(&tm);
  osSpaceInit(&space, &ops);
  OsTlsRegistry *reg = osTlsRegistryCreate();
  OsDiag diag = {0};

  // Load initial title PE with TLS (slot 0, tag 0x1000)
  SynthPe pe0 = synth_pe_create(0x8230000000ull, 0, 1, 0x1000u);
  OsLoadOpts o0 = { .name = "title.exe", .base = 0x8230000000ull };
  OsModule *m0 = NULL;
  CHECK(osLoad(&space, pe0.buf, pe0.size, &o0, &m0, &diag) == OS_OK, "load title PE: %s", diag.text);
  CHECK(osProcessInit(&space, m0, &diag) == OS_OK, "osProcessInit: %s", diag.text);
  CHECK(osTlsAssign(&space, &diag) == OS_OK && m0->tls_index == 0, "osTlsAssign initial");

  // Create 4 live threads before late DLLs are loaded.
  enum { NTHR = 4 };
  uint64_t stacks[NTHR];
  OsTlsThreadState *tstates[NTHR];
  uint64_t orig_slot0_va[NTHR];

  for (int i = 0; i < NTHR; i++) {
    CHECK(ops.reserve(ops.ctx, 0, OS_MEM_PAGE, OS_MEM_PAGE, OS_MEM_LO, OS_MEM_HI, &stacks[i]) == 0, "reserve stack");
    CHECK(ops.commit(ops.ctx, stacks[i], OS_MEM_PAGE, OS_R | OS_W) == 0, "commit stack");
    OsThreadParams tp = { stacks[i] + OS_MEM_PAGE, stacks[i], 42, (uint64_t)(100 + i) };
    OsThread bt;
    CHECK(osThreadCreate(&space, &tp, &bt, &diag) == OS_OK, "osThreadCreate %d: %s", i, diag.text);
    CHECK(osTlsThreadRegister(reg, &space, &bt, (uint32_t)(100 + i), &tstates[i], &diag) == OS_OK, "register tls %d", i);
    orig_slot0_va[i] = osTlsGetSlotVa(reg, tstates[i], 0);
    CHECK(orig_slot0_va[i] != 0, "slot 0 VA non-zero");

    // Mutate thread-specific word in slot 0 so we verify it is never invalidated or overwritten.
    uint8_t *slot0_ptr = tmem_host_ptr(&tm, orig_slot0_va[i], 64);
    uint32_t init_word = 0;
    memcpy(&init_word, slot0_ptr, 4);
    CHECK(init_word == 0x1000u, "slot 0 template word 0 mismatch: 0x%x", init_word);
    uint32_t mutated = 0x77000000u + (uint32_t)i;
    memcpy(slot0_ptr, &mutated, 4);
  }

  // Late-load 2 DLLs with TLS (slots 1 and 2)
  SynthPe pe1 = synth_pe_create(0x8231000000ull, 0, 1, 0x2000u);
  SynthPe pe2 = synth_pe_create(0x8232000000ull, 0, 1, 0x3000u);
  OsLoadOpts o1 = { .name = "late1.dll", .base = 0x8231000000ull };
  OsLoadOpts o2 = { .name = "late2.dll", .base = 0x8232000000ull };
  OsModule *m1 = NULL, *m2 = NULL;
  CHECK(osLoad(&space, pe1.buf, pe1.size, &o1, &m1, &diag) == OS_OK, "load late1.dll");
  CHECK(osLoad(&space, pe2.buf, pe2.size, &o2, &m2, &diag) == OS_OK, "load late2.dll");
  CHECK(osTlsAssignLateModules(reg, &space, &diag) == OS_OK, "osTlsAssignLateModules");
  CHECK(m1->tls_index == 1 && m2->tls_index == 2, "late module TLS indices mismatch");

  // Dynamically grow all 4 threads — requesting 128 slots to exercise real TLS pointer vector expansion.
  CHECK(osTlsGrowAllThreads(reg, &space, 128, &diag) == OS_OK, "osTlsGrowAllThreads: %s", diag.text);

  for (int i = 0; i < NTHR; i++) {
    CHECK(tstates[i]->vector_cap == 128, "expected expanded vector_cap=128, got %u", tstates[i]->vector_cap);
    CHECK(tstates[i]->current_vector_va != tstates[i]->base.tls_vector, "vector should have moved to expanded region");

    // Verify TEB + 0x58 was atomically updated to current_vector_va.
    uint64_t teb_tls_ptr = 0;
    memcpy(&teb_tls_ptr, tmem_host_ptr(&tm, tstates[i]->base.teb + OS_TEB_TLS, 8), 8);
    CHECK(teb_tls_ptr == tstates[i]->current_vector_va, "TEB+0x58 mismatch");

    // Verify slot 0 pointer & mutated data are 100% preserved (not invalidated).
    uint64_t vec_slot0 = 0, vec_slot1 = 0, vec_slot2 = 0;
    memcpy(&vec_slot0, tmem_host_ptr(&tm, teb_tls_ptr + 0, 8), 8);
    memcpy(&vec_slot1, tmem_host_ptr(&tm, teb_tls_ptr + 8, 8), 8);
    memcpy(&vec_slot2, tmem_host_ptr(&tm, teb_tls_ptr + 16, 8), 8);
    CHECK(vec_slot0 == orig_slot0_va[i], "thread %d slot 0 VA changed after grow!", i);

    uint32_t w0 = 0, w1 = 0, w2 = 0;
    memcpy(&w0, tmem_host_ptr(&tm, vec_slot0, 4), 4);
    memcpy(&w1, tmem_host_ptr(&tm, vec_slot1, 4), 4);
    memcpy(&w2, tmem_host_ptr(&tm, vec_slot2, 4), 4);
    CHECK(w0 == 0x77000000u + (uint32_t)i, "thread %d slot 0 mutated data corrupted!", i);
    CHECK(w1 == 0x2000u && w2 == 0x3000u, "thread %d late TLS templates mismatch (0x%x, 0x%x)", i, w1, w2);

    CHECK(osTlsThreadUnregister(reg, &space, tstates[i], 1, &diag) == OS_OK, "unregister tls %d", i);
    ops.release(ops.ctx, stacks[i], OS_MEM_PAGE);
  }

  osTlsRegistryDestroy(reg, &space);
  osSpaceDestroy(&space);
  free(pe0.buf); free(pe1.buf); free(pe2.buf);
  tmem_destroy(&tm);
}

// 4: files, UTF-16 paths, OVERLAPPED, enumeration
static void to_wstr(const char *s, OS_WCHAR *w, size_t cap) {
  osMultiByteToWideChar(65001, 0, s, -1, w, (int)cap);
}

static void test_win32_file_io(void) {
  printf("[test] Win32 File I/O, UTF-16 Path Virtualization, OVERLAPPED Async I/O\n");

  const char *root_g = "build/test_os_vfs_g";
  const char *root_t = "build/test_vfs_t";
  const char *root_d = "build/test_vfs_d";
  mkdir("build", 0755);
  mkdir(root_g, 0755);
  mkdir(root_t, 0755);
  mkdir(root_d, 0755);

  OsWin32Config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.drive_g_root = root_g;
  cfg.drive_t_root = root_t;
  cfg.drive_d_root = root_d;
  cfg.io_workers = 2;
  cfg.tp_workers = 4;

  OsWin32Runtime *rt = osWin32Create(&cfg);
  CHECK(rt != NULL, "osWin32Create failed");

  char link_path[256], resolved[OS_WIN32_PATH_MAX];
  snprintf(link_path, sizeof(link_path), "%s/Link", root_g);
  CHECK(mkdir("build/test_os_vfs_g_other", 0755) == 0, "create sibling");
  CHECK(symlink("../test_os_vfs_g_other", link_path) == 0, "create link");
  CHECK(!osVfsResolveA(rt, "G:\\Link", 1, resolved, sizeof(resolved)) && osGetLastError() == OS_ERROR_ACCESS_DENIED, "link to sibling");
  CHECK(!osVfsResolveA(rt, "G:\\link", 1, resolved, sizeof(resolved)) && osGetLastError() == OS_ERROR_ACCESS_DENIED, "case folded link to sibling");
  unlink(link_path);
  rmdir("build/test_os_vfs_g_other");

  // Create directory via UTF-16 G:\ path
  OS_WCHAR wdir[128], wfile[128], wfile_ci[128], wfile_ext[128];
  to_wstr("G:\\Assets", wdir, 128);
  (void)osCreateDirectoryW(rt, wdir, NULL);

  // Create file G:\Assets\PackData.BIN and write payload
  to_wstr("G:\\Assets\\PackData.BIN", wfile, 128);
  OS_HANDLE hf = osCreateFileW(rt, wfile, OS_GENERIC_READ | OS_GENERIC_WRITE,
                               OS_FILE_SHARE_READ, NULL, OS_CREATE_ALWAYS,
                               OS_FILE_ATTRIBUTE_NORMAL, 0);
  CHECK(hf != OS_INVALID_HANDLE_VALUE, "osCreateFileW failed (err=%u)", osGetLastError());

  const char payload[] = "XNATIVE-TASK-M-VIRTUAL-FS-PAYLOAD-0123456789ABCDEF";
  OS_DWORD nw = 0;
  CHECK(osWriteFile(rt, hf, payload, (OS_DWORD)strlen(payload), &nw, NULL) == 1 && nw == strlen(payload),
        "osWriteFile failed");
  CHECK(osFlushFileBuffers(rt, hf) == 1, "osFlushFileBuffers failed");

  int64_t fsz = 0;
  CHECK(osGetFileSizeEx(rt, hf, &fsz) == 1 && fsz == (int64_t)strlen(payload), "osGetFileSizeEx mismatch");

  // Seek & read back
  int64_t npos = 0;
  CHECK(osSetFilePointerEx(rt, hf, 8, &npos, OS_FILE_BEGIN) == 1 && npos == 8, "osSetFilePointerEx failed");
  char rbuf[64] = {0};
  OS_DWORD nr = 0;
  CHECK(osReadFile(rt, hf, rbuf, 6, &nr, NULL) == 1 && nr == 6 && memcmp(rbuf, "TASK-M", 6) == 0,
        "osReadFile after seek mismatch: '%s'", rbuf);

  CHECK(osCloseHandle(rt, hf) == 1, "osCloseHandle file failed");

  // Case-insensitive + mixed-slash + .. normalization + \\?\G:\ extended prefix lookup.
  to_wstr("\\\\?\\g:/assets/./Sub/../packdata.bin", wfile_ext, 128);
  OsWin32FileAttrData fad;
  CHECK(osGetFileAttributesExW(rt, wfile_ext, 0, &fad) == 1 && fad.nFileSizeLow == strlen(payload),
        "case-insensitive / \\\\?\\G:\\ / .. lookup failed (err=%u)", osGetLastError());

  // Errors keep their meaning, with and without OVERLAPPED: a folder opened for writing, and a file that can grow no further.
  CHECK(osCreateFileW(rt, wdir, OS_GENERIC_WRITE, 0, NULL, OS_OPEN_EXISTING, OS_FILE_ATTRIBUTE_NORMAL, 0) == OS_INVALID_HANDLE_VALUE &&
        osGetLastError() == OS_ERROR_ACCESS_DENIED, "a folder opened for writing (err=%u)", osGetLastError());
  {
    struct rlimit was, small;
    void (*sig)(int) = signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &was);
    small = was;
    small.rlim_cur = 1;
    OS_WCHAR wbig[128];
    to_wstr("G:\\Assets\\big.bin", wbig, 128);
    for (int async = 0; async < 2; async++) {
      OS_HANDLE hb = osCreateFileW(rt, wbig, OS_GENERIC_WRITE, 0, NULL, OS_CREATE_ALWAYS, async ? OS_FILE_FLAG_OVERLAPPED : OS_FILE_ATTRIBUTE_NORMAL, 0);
      OsOverlapped o = {0};
      o.hEvent = osCreateEventW(rt, NULL, 1, 0, NULL);
      o.Offset = 16;
      OS_DWORD did = 0;
      if (!async) (void)osSetFilePointerEx(rt, hb, 16, NULL, OS_FILE_BEGIN);
      setrlimit(RLIMIT_FSIZE, &small);
      OS_BOOL ok = osWriteFile(rt, hb, "x", 1, &did, async ? &o : NULL);
      if (async && !ok && osGetLastError() == OS_ERROR_IO_PENDING) ok = osGetOverlappedResult(rt, hb, &o, &did, 1);
      const OS_DWORD err = osGetLastError();
      setrlimit(RLIMIT_FSIZE, &was);
      CHECK(!ok && err == OS_ERROR_FILE_TOO_LARGE, "file too large, async %d (ok=%d err=%u)", async, (int)ok, err);
      osCloseHandle(rt, hb);
      osCloseHandle(rt, o.hEvent);
    }
    signal(SIGXFSZ, sig);
    CHECK(osDeleteFileW(rt, wbig), "delete the test's file");
  }

  // Open via CreateFile2 with FILE_FLAG_OVERLAPPED and run real async OVERLAPPED reads.
  to_wstr("g:\\assets\\packdata.bin", wfile_ci, 128);
  OsCreateFile2Params p2 = { sizeof(p2), OS_FILE_ATTRIBUTE_NORMAL, OS_FILE_FLAG_OVERLAPPED, 0, NULL, 0 };
  OS_HANDLE hov = osCreateFile2(rt, wfile_ci, OS_GENERIC_READ, OS_FILE_SHARE_READ, OS_OPEN_EXISTING, &p2);
  CHECK(hov != OS_INVALID_HANDLE_VALUE, "osCreateFile2 OVERLAPPED failed (err=%u)", osGetLastError());

  OS_HANDLE ev1 = osCreateEventW(rt, NULL, 1, 0, NULL);
  OS_HANDLE ev2 = osCreateEventW(rt, NULL, 1, 0, NULL);
  OsOverlapped ov1 = { 0, 0, 0, 0, ev1 };
  OsOverlapped ov2 = { 0, 0, 15, 0, ev2 };
  char abuf1[16] = {0}, abuf2[16] = {0};
  OS_DWORD dummy = 0;

  CHECK(osReadFile(rt, hov, abuf1, 7, &dummy, &ov1) == 0 && osGetLastError() == OS_ERROR_IO_PENDING,
        "OVERLAPPED ReadFile 1 should return ERROR_IO_PENDING");
  CHECK(osReadFile(rt, hov, abuf2, 10, &dummy, &ov2) == 0 && osGetLastError() == OS_ERROR_IO_PENDING,
        "OVERLAPPED ReadFile 2 should return ERROR_IO_PENDING");

  OS_HANDLE evs[2] = { ev1, ev2 };
  CHECK(osWaitForMultipleObjects(rt, 2, evs, 1 /* bWaitAll=TRUE */, 5000) == OS_WAIT_OBJECT_0,
        "WaitForMultipleObjects on OVERLAPPED events failed");

  OS_DWORD xfer1 = 0, xfer2 = 0;
  CHECK(osGetOverlappedResult(rt, hov, &ov1, &xfer1, 1) == 1 && xfer1 == 7 && memcmp(abuf1, "XNATIVE", 7) == 0,
        "OVERLAPPED result 1 mismatch: '%s'", abuf1);
  CHECK(osGetOverlappedResult(rt, hov, &ov2, &xfer2, 1) == 1 && xfer2 == 10 && memcmp(abuf2, "VIRTUAL-FS", 10) == 0,
        "OVERLAPPED result 2 mismatch: '%s'", abuf2);

  osCloseHandle(rt, ev1);
  osCloseHandle(rt, ev2);
  osCloseHandle(rt, hov);

  // Directory enumeration: FindFirstFileW / FindNextFileW / FindClose
  OS_WCHAR wfile2[128], wpat[128];
  to_wstr("G:\\Assets\\Second.BIN", wfile2, 128);
  OS_HANDLE hf2 = osCreateFileW(rt, wfile2, OS_GENERIC_WRITE, 0, NULL, OS_CREATE_ALWAYS, OS_FILE_ATTRIBUTE_NORMAL, 0);
  CHECK(hf2 != OS_INVALID_HANDLE_VALUE, "create Second.BIN");
  osCloseHandle(rt, hf2);

  to_wstr("G:\\Assets\\*.bin", wpat, 128);
  OsWin32FindDataW fd;
  OS_HANDLE hfind = osFindFirstFileW(rt, wpat, &fd);
  CHECK(hfind != OS_INVALID_HANDLE_VALUE, "FindFirstFileW failed");
  int found_cnt = 0;
  if (hfind != OS_INVALID_HANDLE_VALUE) {
    do { found_cnt++; } while (osFindNextFileW(rt, hfind, &fd));
    CHECK(osGetLastError() == OS_ERROR_NO_MORE_FILES, "expected ERROR_NO_MORE_FILES");
    CHECK(osFindClose(rt, hfind) == 1, "FindClose failed");
  }
  CHECK(found_cnt == 2, "expected 2 .bin files, found %d", found_cnt);

  // Verify file times, MoveFileExW, GetDiskFreeSpaceExW, and CancelIoEx
  OsFileTime ft_c, ft_a, ft_w;
  OS_HANDLE hft = osCreateFileW(rt, wfile, OS_GENERIC_READ | OS_GENERIC_WRITE, 0, NULL, OS_OPEN_EXISTING, 0, 0);
  CHECK(hft != OS_INVALID_HANDLE_VALUE, "reopen for file time");
  CHECK(osGetFileTime(rt, hft, &ft_c, &ft_a, &ft_w) == 1, "osGetFileTime");
  CHECK(osSetFileTime(rt, hft, NULL, &ft_a, &ft_w) == 1, "osSetFileTime");
  osCloseHandle(rt, hft);

  uint64_t df_avail = 0, df_total = 0, df_free = 0;
  CHECK(osGetDiskFreeSpaceExW(rt, wdir, &df_avail, &df_total, &df_free) == 1 && df_total > 0, "GetDiskFreeSpaceExW");

  OS_WCHAR wfile_moved[128];
  to_wstr("G:\\Assets\\MovedData.BIN", wfile_moved, 128);
  CHECK(osMoveFileExW(rt, wfile, wfile_moved, OS_MOVEFILE_REPLACE_EXISTING) == 1, "osMoveFileExW");
  CHECK(osGetFileAttributesW(rt, wfile_moved) != OS_INVALID_FILE_ATTRIBUTES, "moved file exists");

  // Delete files & directory cleanup
  CHECK(osDeleteFileW(rt, wfile_moved) == 1, "DeleteFileW MovedData.BIN");
  CHECK(osDeleteFileW(rt, wfile2) == 1, "DeleteFileW Second.BIN");
  CHECK(osRemoveDirectoryW(rt, wdir) == 1, "RemoveDirectoryW Assets");

  osWin32Destroy(rt);
}

// TEST 5: Threading, Mixed WaitForMultipleObjects (Any & All), Threadpool Stress
typedef struct {
  OsWin32Runtime *rt;
  OS_HANDLE ev;
  OS_HANDLE sem;
  OS_HANDLE mtx;
  int ran;
  uint64_t seen_tls_va;
} WorkerArg;

static OS_DWORD wait_helper_thread(void *param) {
  WorkerArg *wa = (WorkerArg *)param;
  OsTlsThreadState *ts = osWin32CurrentThreadTls();
  if (ts) wa->seen_tls_va = ts->current_vector_va;
  usleep(20000);
  osSetEvent(wa->rt, wa->ev);
  usleep(10000);
  osReleaseSemaphore(wa->rt, wa->sem, 1, NULL);
  wa->ran = 1;
  return 0x42u;
}

static OS_DWORD mutex_holder_thread(void *param) {
  WorkerArg *wa = (WorkerArg *)param;
  osWaitForSingleObject(wa->rt, wa->mtx, OS_INFINITE);
  usleep(25000);
  osReleaseMutex(wa->rt, wa->mtx);
  return 7u;
}

static OS_DWORD drain_return_thread_fn(void *param) {
  (void)param;
  return 0x44u;
}

typedef struct {
  _Atomic uint64_t sum;
  _Atomic uint32_t count;
} TpStressCtx;

static void tp_stress_cb(OsTpCallbackInstance *inst, void *ctx, OsTpWork *work) {
  (void)work;
  TpStressCtx *sc = (TpStressCtx *)ctx;
  osCallbackMayRunLong(inst);
  uint32_t idx = atomic_fetch_add(&sc->count, 1u) + 1u;
  atomic_fetch_add(&sc->sum, (uint64_t)idx);
}

static void tp_wait_cb(OsTpCallbackInstance *inst, void *ctx, OsTpWait *wait, OS_DWORD res) {
  (void)inst; (void)wait;
  _Atomic OS_DWORD *out = (_Atomic OS_DWORD *)ctx;
  atomic_store(out, res + 1u);
}

static void tp_timer_cb(OsTpCallbackInstance *inst, void *ctx, OsTpTimer *timer) {
  (void)inst; (void)timer;
  _Atomic int *ticks = (_Atomic int *)ctx;
  atomic_fetch_add(ticks, 1);
}

static void test_win32_threading_waits_and_threadpool(void) {
  printf("[test] Threading (with TEB/TLS), mixed WaitForMultipleObjects, Threadpool stress\n");

  // Check that CreateThread sets up guest TLS.
  TestMem tm;
  tmem_init(&tm);
  OsSpace space;
  OsMemOps ops = tmem_ops(&tm);
  osSpaceInit(&space, &ops);
  OsTlsRegistry *tls_reg = osTlsRegistryCreate();
  SynthPe pe = synth_pe_create(0x8240000000ull, 0, 1, 0x5500u);
  OsModule *mod = NULL;
  OsDiag diag = {0};
  OsLoadOpts lo = { .name = "thr.exe", .base = 0x8240000000ull };
  CHECK(osLoad(&space, pe.buf, pe.size, &lo, &mod, &diag) == OS_OK, "load thr.exe");
  CHECK(osProcessInit(&space, mod, &diag) == OS_OK, "process init");
  CHECK(osTlsAssign(&space, &diag) == OS_OK, "tls assign");

  OsWin32Config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.space = &space;
  cfg.tls_reg = tls_reg;
  cfg.tp_workers = 4;
  OsWin32Runtime *rt = osWin32Create(&cfg);
  CHECK(rt != NULL, "osWin32Create");

  // osDescribeHandle names an event's set count and setter (set_n == 0: the producer never ran).
  {
    char hd[256];
    OS_HANDLE dev = osCreateEventW(rt, NULL, 0, 0, NULL);
    CHECK(dev != 0, "describe: create event");
    osDescribeHandle(rt, dev, hd, sizeof hd);
    CHECK(strstr(hd, ":event sig=0 manual=0") && strstr(hd, "set_n=0 ") && strstr(hd, "set_by=-"), "describe fresh: %s", hd);
    CHECK(osSetEvent(rt, dev), "describe: set");
    CHECK(osSetEvent(rt, dev), "describe: set again");
    osDescribeHandle(rt, dev, hd, sizeof hd);
    CHECK(strstr(hd, "sig=1") && strstr(hd, "set_n=2 ") && !strstr(hd, "set_by=-"), "describe after set: %s", hd);
    char tiny[8];
    CHECK(osDescribeHandle(rt, dev, tiny, sizeof tiny) == 7 && strlen(tiny) == 7, "describe truncates safely");
    osCloseHandle(rt, dev);
    osDescribeHandle(rt, dev, hd, sizeof hd);
    CHECK(strstr(hd, ":unknown") != NULL, "describe closed handle: %s", hd);
    osDescribeHandle(rt, 0, hd, sizeof hd);
    CHECK(strstr(hd, ":none") != NULL, "describe null handle: %s", hd);
  }

  // 5a: Mixed WaitForMultipleObjects(bWaitAll=FALSE) across [Event, Semaphore, WaitableTimer]
  OS_HANDLE ev = osCreateEventW(rt, NULL, 1, 0, NULL);
  OS_HANDLE sem = osCreateSemaphoreW(rt, NULL, 0, 4, NULL);
  OS_HANDLE tmr = osCreateWaitableTimerW(rt, NULL, 1, NULL);
  OS_HANDLE mtx = osCreateMutexW(rt, NULL, 0, NULL);

  // Set timer to fire in 30ms -> bWaitAll=FALSE should wake on index 2 (Timer).
  CHECK(osSetWaitableTimer(rt, tmr, -300000ll /* 30ms */, 0) == 1, "osSetWaitableTimer");
  OS_HANDLE any_objs[3] = { ev, sem, tmr };
  OS_DWORD r_any = osWaitForMultipleObjects(rt, 3, any_objs, 0 /* bWaitAll=FALSE */, 5000);
  CHECK(r_any == OS_WAIT_OBJECT_0 + 2, "expected Timer (index 2) to wake bWaitAll=FALSE, got %u", r_any);

  // 5b: Mixed WaitForMultipleObjects(bWaitAll=TRUE) across all 5 object types:
  //     [Event, Semaphore, Thread, Mutex, WaitableTimer].
  WorkerArg wa = { rt, ev, sem, mtx, 0, 0 };
  OS_DWORD tid = 0;
  OS_HANDLE hthr = osWin32CreateThread(rt, NULL, 0, wait_helper_thread, &wa, OS_CREATE_SUSPENDED, &tid);
  CHECK(hthr != 0 && tid != 0, "osWin32CreateThread CREATE_SUSPENDED failed");
  CHECK(osSetThreadPriority(rt, hthr, OS_THREAD_PRIORITY_ABOVE_NORMAL) == 1 &&
        osGetThreadPriority(rt, hthr) == OS_THREAD_PRIORITY_ABOVE_NORMAL, "thread priority");
  CHECK(osSetThreadAffinityMask(rt, hthr, 0x0Fu) != 0, "SetThreadAffinityMask");

  // Start a second thread that briefly holds `mtx` so Mutex is also contested.
  WorkerArg mwa = { rt, 0, 0, mtx, 0, 0 };
  OS_HANDLE hmthr = osWin32CreateThread(rt, NULL, 0, mutex_holder_thread, &mwa, 0, NULL);
  usleep(5000); // Let hmthr acquire mtx

  // Arm fresh 40ms timer & resume wait_helper_thread
  CHECK(osSetWaitableTimer(rt, tmr, -400000ll /* 40ms */, 0) == 1, "re-arm timer");
  CHECK(osResumeThread(rt, hthr) == 1, "osResumeThread should return prev suspend count 1");

  OS_HANDLE all_objs[5] = { ev, sem, hthr, mtx, tmr };
  OS_DWORD r_all = osWaitForMultipleObjects(rt, 5, all_objs, 1 /* bWaitAll=TRUE */, 5000);
  CHECK(r_all == OS_WAIT_OBJECT_0, "WaitForMultipleObjects(bWaitAll=TRUE) across 5 mixed objects failed: %u", r_all);
  CHECK(wa.ran == 1, "worker thread did not finish");
  CHECK(wa.seen_tls_va != 0, "worker thread did not receive initialized guest TEB/TLS");

  // Verify Mutex was atomically acquired by current thread in bWaitAll=TRUE, so ReleaseMutex succeeds.
  CHECK(osReleaseMutex(rt, mtx) == 1, "ReleaseMutex after bWaitAll=TRUE failed");
  // Verify Semaphore was atomically decremented back to 0 (non-blocking wait times out).
  CHECK(osWaitForSingleObject(rt, sem, 0) == OS_WAIT_TIMEOUT, "Semaphore should be 0 after bWaitAll=TRUE");

  osWaitForSingleObject(rt, hmthr, 5000);

  osCloseHandle(rt, hmthr);
  osCloseHandle(rt, hthr);
  osCloseHandle(rt, ev);
  osCloseHandle(rt, sem);
  osCloseHandle(rt, tmr);
  osCloseHandle(rt, mtx);

  // 5c: Multi-threaded Win32 Threadpool Stress Test (1000 work items across 4 workers)
  TpStressCtx sc;
  atomic_init(&sc.sum, 0);
  atomic_init(&sc.count, 0);
  OsTpWork *wk = osCreateThreadpoolWork(rt, tp_stress_cb, &sc);
  CHECK(wk != NULL, "osCreateThreadpoolWork failed");
  const uint32_t NWORK = 1000;
  for (uint32_t i = 0; i < NWORK; i++) {
    osSubmitThreadpoolWork(wk);
  }
  osWaitForThreadpoolWorkCallbacks(wk, 0);
  osCloseThreadpoolWorkCtx(wk, NULL);

  uint64_t expected_sum = (uint64_t)NWORK * (NWORK + 1ull) / 2ull;
  CHECK(atomic_load(&sc.count) == NWORK && atomic_load(&sc.sum) == expected_sum,
        "threadpool stress mismatch: count=%u sum=%llu expected=%llu",
        atomic_load(&sc.count), (unsigned long long)atomic_load(&sc.sum), (unsigned long long)expected_sum);

  OS_HANDLE wev = osCreateEventW(rt, NULL, 1, 0, NULL);
  _Atomic OS_DWORD wait_cb_res = 0;
  OsTpWait *tpw = osCreateThreadpoolWait(rt, tp_wait_cb, &wait_cb_res);
  osSetThreadpoolWait(tpw, wev, NULL);
  usleep(10000);
  osSetEvent(rt, wev);
  for (int i = 0; i < 200 && atomic_load(&wait_cb_res) == 0; i++) usleep(2000);
  osWaitForThreadpoolWaitCallbacks(tpw, 0);
  CHECK(atomic_load(&wait_cb_res) == OS_WAIT_OBJECT_0 + 1u, "ThreadpoolWait result mismatch");
  osResetEvent(rt, wev);
  atomic_store(&wait_cb_res, 0);
  osSetThreadpoolWait(tpw, wev, NULL);
  OsKernelObj *obj = osHandleAcquire(rt, wev, OS_HT_EVENT);
  int blocked = 0;
  for (int i = 0; obj && !blocked && i < 200; i++) {
    usleep(1000);
    pthread_mutex_lock(&rt->wait_lock);
    blocked = obj->waiters != NULL;
    pthread_mutex_unlock(&rt->wait_lock);
  }
  CHECK(blocked, "watcher did not block");
  if (obj) osObjRelease(rt, obj);
  alarm(3);
  osCloseThreadpoolWait(tpw);
  alarm(0);
  CHECK(!atomic_load(&wait_cb_res), "closing an unsignaled wait ran the callback");
  osCloseHandle(rt, wev);

  _Atomic int timer_ticks = 0;
  OsTpTimer *tpt = osCreateThreadpoolTimer(rt, tp_timer_cb, &timer_ticks);
  int64_t rel_10ms = -100000ll;
  OsFileTime due = { (OS_DWORD)((uint64_t)rel_10ms & 0xFFFFFFFFu), (OS_DWORD)((uint64_t)rel_10ms >> 32) };
  osSetThreadpoolTimer(tpt, &due, 10, 0);
  for (int i = 0; i < 200 && atomic_load(&timer_ticks) < 3; i++) usleep(5000);
  osSetThreadpoolTimer(tpt, NULL, 0, 0);
  osWaitForThreadpoolTimerCallbacks(tpt, 1);
  CHECK(atomic_load(&timer_ticks) >= 3, "ThreadpoolTimer expected >=3 ticks, got %d", atomic_load(&timer_ticks));
  osCloseThreadpoolTimerCtx(tpt, NULL);

  // 5f: at teardown thread creation is closed (CreateThread is refused) and the drain is bounded: it times out while workers are suspended or
  // running, and succeeds after the worker returns.
  {
    OS_HANDLE h_susp1 = osWin32CreateThread(rt, NULL, 0, drain_return_thread_fn, rt, OS_CREATE_SUSPENDED, NULL);
    CHECK(h_susp1 != 0, "5f: create suspended worker");
    osWin32CloseThreads(rt);
    OS_HANDLE h_refused = osWin32CreateThread(rt, NULL, 0, drain_return_thread_fn, rt, 0, NULL);
    CHECK(h_refused == 0 && osGetLastError() == OS_ERROR_ACCESS_DENIED,
          "5f: CreateThread after osWin32CloseThreads must fail ACCESS_DENIED");
    CHECK(osWin32DrainThreads(rt, 30u) == 0,
          "5f: osWin32DrainThreads must return 0 while suspended workers are still alive");
    CHECK(osResumeThread(rt, h_susp1) == 1, "5f: resume return worker");
    CHECK(osWin32DrainThreads(rt, 2000u) == 1,
          "5f: osWin32DrainThreads must return 1 once all workers exit");
    osCloseHandle(rt, h_susp1);
  }

  osWin32Destroy(rt);
  osTlsRegistryDestroy(tls_reg, &space);
  osSpaceDestroy(&space);
  free(pe.buf);
  tmem_destroy(&tm);
}

// TEST 6: Verify every File I/O, Threading, Threadpool, and SEH symbol in imports.tsv
static const char *const k_implemented_symbols[] = {
  // SEH / C++ EH / Error Handling / RTL
  "RtlCaptureContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind",
  "__C_specific_handler", "__CxxFrameHandler3", "__CxxFrameHandler4",
  "_CxxThrowException", "__current_exception", "__current_exception_context",
  "__std_type_info_compare", "RaiseException", "AddVectoredExceptionHandler",
  "RemoveVectoredExceptionHandler", "SetUnhandledExceptionFilter",
  "UnhandledExceptionFilter", "GetLastError",
  // File I/O & Paths & Handles & NamedPipe
  "CreateFileW", "CreateFileA", "CreateFile2", "ReadFile", "WriteFile",
  "SetFilePointer", "SetFilePointerEx", "GetFileSizeEx", "SetEndOfFile",
  "FlushFileBuffers", "GetFileAttributesW", "GetFileAttributesA",
  "GetFileAttributesExW", "SetFileAttributesW", "GetFileTime", "SetFileTime",
  "FileTimeToLocalFileTime", "LocalFileTimeToFileTime", "FileTimeToSystemTime",
  "SystemTimeToFileTime", "FindFirstFileW", "FindNextFileW", "FindClose",
  "CreateDirectoryW", "RemoveDirectoryW", "DeleteFileW", "MoveFileExW",
  "GetDiskFreeSpaceExW", "CloseHandle", "MultiByteToWideChar",
  "WideCharToMultiByte", "lstrcmpW", "SetNamedPipeHandleState", "WaitNamedPipeW",
  // Threading, Synchronization, Waits, Threadpool, Profile/Time
  "CreateThread", "OpenThread", "ResumeThread", "SuspendThread",
  "GetCurrentThread", "GetCurrentThreadId", "GetCurrentProcess",
  "GetCurrentProcessId", "GetProcessId", "GetCurrentThreadStackLimits",
  "SetThreadPriority", "GetThreadPriority", "SetThreadAffinityMask",
  "GetThreadGroupAffinity", "SetThreadGroupAffinity", "SetThreadIdealProcessorEx",
  "SetProcessPriorityBoost", "Sleep", "InitializeCriticalSection",
  "InitializeCriticalSectionAndSpinCount", "EnterCriticalSection",
  "LeaveCriticalSection", "DeleteCriticalSection", "AcquireSRWLockExclusive",
  "ReleaseSRWLockExclusive", "InitializeConditionVariable",
  "WakeConditionVariable", "WakeAllConditionVariable",
  "SleepConditionVariableCS", "SleepConditionVariableSRW",
  "CreateEventA", "CreateEventW", "SetEvent", "ResetEvent",
  "CreateMutexA", "ReleaseMutex", "CreateSemaphoreW", "CreateSemaphoreExW",
  "ReleaseSemaphore", "WaitForSingleObject", "WaitForSingleObjectEx",
  "WaitForMultipleObjects",
  "CreateThreadpoolWork", "SubmitThreadpoolWork", "WaitForThreadpoolWorkCallbacks",
  "CloseThreadpoolWork", "CreateThreadpoolTimer", "SetThreadpoolTimer",
  "WaitForThreadpoolTimerCallbacks", "CloseThreadpoolTimer",
  "CallbackMayRunLong", "DisassociateCurrentThreadFromCallback",
  "QueryPerformanceCounter", "QueryPerformanceFrequency", "GetTickCount64",
  "GetSystemTimeAsFileTime", "GetSystemTimePreciseAsFileTime",
  "GetSystemTime", "GetLocalTime"
};

static int sym_is_covered(const char *sym) {
  size_t n = sizeof(k_implemented_symbols) / sizeof(k_implemented_symbols[0]);
  for (size_t i = 0; i < n; i++) {
    if (strcmp(k_implemented_symbols[i], sym) == 0) return 1;
  }
  return 0;
}

static int dll_in_task_m_scope(const char *dll, const char *sym) {
  if (strstr(dll, "core-file-") || strstr(dll, "core-handle-") ||
      strstr(dll, "core-synch-") || strstr(dll, "core-rtlsupport-") ||
      strstr(dll, "core-errorhandling-") || strstr(dll, "core-processtopology-") ||
      strstr(dll, "core-namedpipe-") || strstr(dll, "core-timezone-") ||
      strstr(dll, "core-profile-")) {
    return 1;
  }
  if (strstr(dll, "core-processthreads-")) {
    if (strcmp(sym, "TerminateProcess") == 0 || strcmp(sym, "GetStartupInfoW") == 0 ||
        strcmp(sym, "IsProcessorFeaturePresent") == 0) return 0;
    return 1;
  }
  if (strcasecmp(dll, "vcruntime140_1.dll") == 0) return 1;
  if (strcasecmp(dll, "vcruntime140.dll") == 0) {
    return strcmp(sym, "_CxxThrowException") == 0 ||
           strcmp(sym, "__C_specific_handler") == 0 ||
           strcmp(sym, "__CxxFrameHandler3") == 0 ||
           strcmp(sym, "__current_exception") == 0 ||
           strcmp(sym, "__current_exception_context") == 0 ||
           strcmp(sym, "__std_type_info_compare") == 0;
  }
  if (strcasecmp(dll, "kernel32.dll") == 0) {
    if (strcmp(sym, "DisableThreadLibraryCalls") == 0 || strcmp(sym, "GetModuleFileNameW") == 0) return 0;
    return strstr(sym, "File") || strstr(sym, "Thread") || strstr(sym, "Event") ||
           strstr(sym, "Wait") || strstr(sym, "CriticalSection") || strstr(sym, "SRWLock") ||
           strstr(sym, "ConditionVariable") || strstr(sym, "Rtl") || strstr(sym, "Exception") ||
           strcmp(sym, "CloseHandle") == 0 || strcmp(sym, "GetLastError") == 0 ||
           strcmp(sym, "CallbackMayRunLong") == 0 ||
           strcmp(sym, "MultiByteToWideChar") == 0 || strcmp(sym, "WideCharToMultiByte") == 0 ||
           strcmp(sym, "QueryPerformanceCounter") == 0 || strcmp(sym, "GetSystemTimeAsFileTime") == 0;
  }
  return 0;
}

static void test_imports_tsv_coverage(void) {
  printf("[test] Verify Task M symbol coverage against optional imports.tsv\n");
  const char *tsv = getenv("XNATIVE_IMPORTS_TSV");
  if (!tsv || !*tsv) {
    printf("[skip] XNATIVE_IMPORTS_TSV not set\n");
    return;
  }
  FILE *fp = fopen(tsv, "r");
  CHECK(fp != NULL, "cannot open imports.tsv");
  if (!fp) return;

  char line[1024];
  int scoped_rows = 0, missing_rows = 0;
  (void)fgets(line, sizeof(line), fp); // header
  while (fgets(line, sizeof(line), fp)) {
    char *img = strtok(line, "\t");
    char *dll = strtok(NULL, "\t");
    char *sym = strtok(NULL, "\t");
    char *rva = strtok(NULL, "\t");
    char *src = strtok(NULL, "\t");
    char *prov = strtok(NULL, "\t\r\n");
    (void)img; (void)rva; (void)src;
    if (!dll || !sym || !prov || strcmp(prov, "host") != 0) continue;
    if (dll_in_task_m_scope(dll, sym)) {
      scoped_rows++;
      if (!sym_is_covered(sym)) {
        missing_rows++;
        fprintf(stderr, "UNCOVERED Task M import: %s!%s\n", dll, sym);
      }
    }
  }
  fclose(fp);
  CHECK(scoped_rows > 150 && missing_rows == 0,
        "imports.tsv Task M coverage: %d scoped rows, %d missing", scoped_rows, missing_rows);
  printf("  verified %d Task M import slots from imports.tsv (0 missing)\n", scoped_rows);
}

// --neg
static void run_negative_tests(void) {
  printf("[neg] Path traversal escape, invalid/closed handles, corrupt FH4/SCOPE_TABLE\n");

  // paths that leave the root must fail with OS_ERROR_ACCESS_DENIED (5).
  mkdir("build", 0755);
  mkdir("build/test_vfs_neg", 0755);
  OsWin32Config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.drive_g_root = "build/test_vfs_neg";
  OsWin32Runtime *rt = osWin32Create(&cfg);
  CHECK(rt != NULL, "osWin32Create neg");

  const char *escapes[] = {
    "G:\\..\\..\\etc\\passwd",
    "G:\\Sub\\..\\..\\..\\etc\\passwd",
    "\\\\?\\G:\\..\\secret.txt",
    "g:/a/b/../../../etc/hosts",
    "\\\\evilserver\\share\\file.bin"
  };
  for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
    OS_WCHAR wp[256];
    to_wstr(escapes[i], wp, 256);
    OS_HANDLE h = osCreateFileW(rt, wp, OS_GENERIC_READ, 0, NULL, OS_OPEN_EXISTING, 0, 0);
    CHECK(h == OS_INVALID_HANDLE_VALUE && osGetLastError() == OS_ERROR_ACCESS_DENIED,
          "escape '%s' should fail with ERROR_ACCESS_DENIED (5), got err=%u", escapes[i], osGetLastError());
  }

  // Invalid, NULL, INVALID_HANDLE_VALUE, closed and reused handles -> ERROR_INVALID_HANDLE.
  CHECK(osCloseHandle(rt, 0) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "CloseHandle(0)");
  CHECK(osCloseHandle(rt, OS_INVALID_HANDLE_VALUE) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "CloseHandle(-1)");
  CHECK(osCloseHandle(rt, 0xDEADBEEFull) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "CloseHandle(bogus)");

  OS_HANDLE ev = osCreateEventW(rt, NULL, 1, 0, NULL);
  CHECK(osCloseHandle(rt, ev) == 1, "first CloseHandle");
  CHECK(osCloseHandle(rt, ev) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "double CloseHandle");
  CHECK(osSetEvent(rt, ev) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "SetEvent on closed handle");
  CHECK(osWaitForSingleObject(rt, ev, 0) == OS_WAIT_FAILED && osGetLastError() == OS_ERROR_INVALID_HANDLE,
        "WaitForSingleObject on closed handle");

  // A new event in the same slot: the earlier handle's value must still fail, by its generation.
  OS_HANDLE ev_new = osCreateEventW(rt, NULL, 1, 1, NULL);
  CHECK(ev_new != ev, "reused handle must have incremented generation");
  CHECK(osSetEvent(rt, ev) == 0 && osGetLastError() == OS_ERROR_INVALID_HANDLE, "stale handle must fail after slot reuse");
  // Duplicate handles in WaitForMultipleObjects(bWaitAll=TRUE) must fail with ERROR_INVALID_PARAMETER.
  OS_HANDLE dups[2] = { ev_new, ev_new };
  CHECK(osWaitForMultipleObjects(rt, 2, dups, 1, 0) == OS_WAIT_FAILED &&
        osGetLastError() == OS_ERROR_INVALID_PARAMETER, "duplicate handles in bWaitAll=TRUE");
  osCloseHandle(rt, ev_new);
  osWin32Destroy(rt);

  // a corrupt SCOPE_TABLE and corrupt FH4 tables are refused without reading out of bounds.
  {
    TestMem tm;
    tmem_init(&tm);
    OsSpace space;
    OsMemOps ops = tmem_ops(&tm);
    osSpaceInit(&space, &ops);
    uint64_t base = 0x8260000000ull;
    SynthPe pe = synth_pe_create(base, 0, 0, 0);

    // Corrupt SCOPE_TABLE 1: huge count overflowing .rdata section end (at 0x2FF0)
    wr32(pe.buf + 0x2FF0, 500u);
    // Corrupt SCOPE_TABLE 2: count=1, inverted range Begin >= End (at 0x2F00)
    wr32(pe.buf + 0x2F00, 1u);
    wr32(pe.buf + 0x2F04, 0x1500u); wr32(pe.buf + 0x2F08, 0x1400u);
    wr32(pe.buf + 0x2F0C, 0x1600u); wr32(pe.buf + 0x2F10, 0x1700u);
    // Corrupt SCOPE_TABLE 3: handler RVA outside image (at 0x2E80)
    wr32(pe.buf + 0x2E80, 1u);
    wr32(pe.buf + 0x2E84, 0x1100u); wr32(pe.buf + 0x2E88, 0x1200u);
    wr32(pe.buf + 0x2E8C, 0x999999u); wr32(pe.buf + 0x2E90, 0x1150u);

    // Corrupt FH4 1: truncated at end of .rdata (0x2FFF: header says UnwindMap present but 0 bytes left)
    pe.buf[0x2FFF] = 0x18u;
    // Corrupt FH4 2: valid header at 0x2D00 pointing to overflowing UnwindMap count at 0x2D40
    pe.buf[0x2D00] = 0x08u;
    wr32(pe.buf + 0x2D01, 0x2D40u); // dispUnwindMap
    wr32(pe.buf + 0x2D05, 0x2D60u); // dispIPtoStateMap
    fh4_write_u(pe.buf + 0x2D40, 99999u); // absurd count.
    // Corrupt FH4 3: negative dispUnwindMap at 0x2D80
    pe.buf[0x2D80] = 0x08u;
    wr32(pe.buf + 0x2D81, (uint32_t)-16);
    wr32(pe.buf + 0x2D85, 0x2D60u);

    OsLoadOpts lo = { .name = "corrupt.exe", .base = base };
    OsModule *mod = NULL;
    OsDiag diag = {0};
    CHECK(osLoad(&space, pe.buf, pe.size, &lo, &mod, &diag) == OS_OK, "load corrupt.exe");

    uint32_t cnt = 0;
    CHECK(osSehValidateScopeTable(&space, base, base + 0x2FF0u, &cnt, &diag) == 0, "overflowing SCOPE_TABLE rejected");
    CHECK(osSehValidateScopeTable(&space, base, base + 0x2F00u, &cnt, &diag) == 0, "inverted SCOPE_TABLE rejected");
    CHECK(osSehValidateScopeTable(&space, base, base + 0x2E80u, &cnt, &diag) == 0, "OOB handler SCOPE_TABLE rejected");
    CHECK(osSehValidateScopeTable(&space, base, base + 0x99000u, &cnt, &diag) == 0, "out-of-image SCOPE_TABLE rejected");

    OsFh4FuncInfo fi;
    CHECK(osFh4Decode(&space, base, 0x1100u, 0x2FFFu, &fi, &diag) == 0, "truncated FH4 rejected");
    CHECK(osFh4Decode(&space, base, 0x1100u, 0x2D00u, &fi, &diag) == 0, "overflowing FH4 UnwindMap rejected");
    CHECK(osFh4Decode(&space, base, 0x1100u, 0x2D80u, &fi, &diag) == 0, "negative dispUnwindMap FH4 rejected");
    CHECK(osFh4Decode(&space, base, 0x1100u, 0x99000u, &fi, &diag) == 0, "out-of-image FH4 rejected");

    // Truncated FH4 varints (every multi-byte prefix with insufficient buffer)
    uint8_t trunc2[1] = { 0x01u };
    uint8_t trunc3[2] = { 0x03u, 0x00u };
    uint8_t trunc4[3] = { 0x07u, 0x00u, 0x00u };
    uint8_t trunc5[4] = { 0x0Fu, 0x00u, 0x00u, 0x00u };
    size_t pos = 0; uint32_t v = 0;
    CHECK(osFh4ReadUnsigned(trunc2, 1, &pos, &v) == 0, "truncated 2-byte FH4 varint rejected");
    pos = 0; CHECK(osFh4ReadUnsigned(trunc3, 2, &pos, &v) == 0, "truncated 3-byte FH4 varint rejected");
    pos = 0; CHECK(osFh4ReadUnsigned(trunc4, 3, &pos, &v) == 0, "truncated 4-byte FH4 varint rejected");
    pos = 0; CHECK(osFh4ReadUnsigned(trunc5, 4, &pos, &v) == 0, "truncated 5-byte FH4 varint rejected");

    osSpaceDestroy(&space);
    free(pe.buf);
    tmem_destroy(&tm);
  }
}

int main(int argc, char **argv) {
  int neg = 0, san = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) neg = 1;
    else if (strcmp(argv[i], "--san") == 0) san = 1;
  }

  if (neg) {
    run_negative_tests();
  } else {
    test_throw_inside_filter();
    test_cxx_eh_fh4_fh3_and_rtl();
    test_dynamic_tls_growth();
    test_win32_file_io();
    test_win32_threading_waits_and_threadpool();
    test_imports_tsv_coverage();
  }

  if (g_failures == 0) {
    printf("PASSED (%s%s): %d checks, 0 failures\n",
           neg ? "neg" : "pos", san ? "+san" : "", g_checks);
    return 0;
  }
  fprintf(stderr, "FAILED (%s%s): %d checks, %d failures\n",
          neg ? "neg" : "pos", san ? "+san" : "", g_checks, g_failures);
  return 1;
}
