// A mock of Mem, shaderCompile and ExecDev, CPU only, for the real src/gfx, src/tex/tex_store.c, src/exec/exec.c and libxnative_ra.a.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "storm_mock_dev.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "gfx_internal.h"
#include "../../src/gpuc/v2/access2.h"
#include "gpu_abi.h"
#include "mem.h"
#include "shader.h"
#include "tex.h"
#include "xn_ledger.h"
#include "../unit/pso_engine_stubs.h"

// Deterministic xorshift64* PRNG
static uint64_t rng_next(uint64_t *s) {
  uint64_t x = *s;
  if (!x) x = 0x9e3779b97f4a7c15ull;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return x * 0x2545f4914f6cdd1dull;
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Synthetic DXBC + XBCH + FSSM shader builder & mock shaderCompile
enum { STORM_SHADER_MAGIC = 0x53545348u }; // 'STSH'

typedef struct {
  uint32_t magic;
  uint32_t id;
  uint32_t stage;
  uint32_t user_words;
} StormShaderTag;

static void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

uint8_t *stormMakeShaderBlob(uint32_t id, ShaderStage stage, uint32_t user_words, size_t *out_len) {
  uint32_t fssm_stage_id = 0;
  switch (stage) {
    case SHADER_STAGE_COMPUTE: fssm_stage_id = 0x20306u; break;
    case SHADER_STAGE_VERTEX:  fssm_stage_id = 0x20004u; break;
    case SHADER_STAGE_PIXEL:   fssm_stage_id = 0x20105u; break;
    case SHADER_STAGE_MESH:    fssm_stage_id = 0x20607u; break;
    default: return NULL;
  }
  uint8_t fssm[0x200];
  memset(fssm, 0, sizeof fssm);
  memcpy(fssm, "FSSM", 4);
  wr_u64(fssm + 8, sizeof(fssm) - 0x10u);
  uint8_t *payload = fssm + 0x10u;
  uint64_t stage_start = 0x80u;
  wr_u64(payload + 0x08u, stage_start);
  uint8_t *h = fssm + stage_start;
  uint8_t *rec = payload + stage_start;
  wr_u64(rec + 0x00u, 0x100u);
  wr_u64(rec + 0x08u, 0x10u);
  wr_u32(h + 0x50u, fssm_stage_id);
  wr_u32(h + 0x24u, user_words << 16);
  if (user_words >= 2u) {
    // Root layout: param 0 = DESCRIPTOR_TABLE (ud=0, 1 sgpr), param 1 = CONSTANTS (ud=1, 1 sgpr)
    wr_u64(rec + 0x28u, 0x120u);
    wr_u32(rec + 0x38u, 2u);
    uint8_t *e0 = payload + 0x120u;
    wr_u32(e0 + 0u, 3u);  // FSSM_RT_DESC_TABLE
    wr_u32(e0 + 8u, 1u);  // sgprs
    wr_u32(e0 + 12u, 0u); // reg
    e0[16] = 0u;          // user_data
    e0[17] = 0u;          // slot (root param 0)
    uint8_t *e1 = payload + 0x134u;
    wr_u32(e1 + 0u, 0u);  // FSSM_RT_CONSTANTS
    wr_u32(e1 + 8u, 1u);  // sgprs
    wr_u32(e1 + 12u, 0u); // reg
    e1[16] = 1u;          // user_data
    e1[17] = 1u;          // slot (root param 1)
  } else {
    wr_u32(rec + 0x38u, 0u);
  }
  wr_u32(payload + 0x100u, STORM_SHADER_MAGIC);
  wr_u32(payload + 0x104u, id);
  wr_u32(payload + 0x108u, (uint32_t)stage);
  wr_u32(payload + 0x10cu, 0xbf810000u);

  uLongf comp_cap = compressBound(sizeof fssm);
  uint8_t *comp = malloc(comp_cap);
  if (!comp) abort();
  if (compress2(comp, &comp_cap, fssm, sizeof fssm, Z_BEST_SPEED) != Z_OK) abort();

  uint32_t p0_sz = 24u + (uint32_t)comp_cap;
  uint32_t p1_sz = (uint32_t)sizeof(StormShaderTag);
  uint32_t hdr_sz = 32u + 8u;
  uint32_t p0_off = hdr_sz;
  uint32_t p1_off = p0_off + 8u + p0_sz;
  uint32_t total = p1_off + 8u + p1_sz;

  uint8_t *buf = calloc(1, total);
  if (!buf) abort();
  memcpy(buf, "DXBC", 4);
  wr_u32(buf + 20u, 1u);
  wr_u32(buf + 24u, total);
  wr_u32(buf + 28u, 2u);
  wr_u32(buf + 32u, p0_off);
  wr_u32(buf + 36u, p1_off);

  memcpy(buf + p0_off, "SHDR", 4);
  wr_u32(buf + p0_off + 4u, p0_sz);
  uint8_t *xb = buf + p0_off + 8u;
  memcpy(xb, "XBCH", 4);
  wr_u32(xb + 4u, 3u);
  wr_u32(xb + 8u, (uint32_t)comp_cap);
  wr_u32(xb + 16u, (uint32_t)sizeof fssm);
  memcpy(xb + 24u, comp, comp_cap);
  free(comp);

  memcpy(buf + p1_off, "TSHD", 4);
  wr_u32(buf + p1_off + 4u, p1_sz);
  StormShaderTag tag = {STORM_SHADER_MAGIC, id, (uint32_t)stage, user_words};
  memcpy(buf + p1_off + 8u, &tag, sizeof tag);

  *out_len = total;
  return buf;
}

static int parse_storm_tag(const uint8_t *g, size_t n, StormShaderTag *out) {
  if (!g || n < 40u || memcmp(g, "DXBC", 4) != 0) return 0;
  uint32_t parts = 0;
  memcpy(&parts, g + 28u, 4);
  for (uint32_t i = 0; i < parts && 32u + 4u * i + 4u <= n; i++) {
    uint32_t off = 0, sz = 0;
    memcpy(&off, g + 32u + 4u * i, 4);
    if ((size_t)off + 8u > n) continue;
    memcpy(&sz, g + off + 4u, 4);
    if (memcmp(g + off, "TSHD", 4) == 0 && sz == sizeof(StormShaderTag) && (size_t)off + 8u + sz <= n) {
      memcpy(out, g + off + 8u, sizeof *out);
      return out->magic == STORM_SHADER_MAGIC;
    }
  }
  return 0;
}

void shaderMetallibCounters(uint64_t out[4]) {
  if (out) memset(out, 0, 4 * sizeof(uint64_t));
}
ShaderErr shaderCompile(const uint8_t *g, size_t n, const ShaderCompileOpts *opt, ShaderOutput *o) {
  memset(o, 0, sizeof *o);
  StormShaderTag tag;
  if (!parse_storm_tag(g, n, &tag)) {
    snprintf(o->why, sizeof o->why, "unknown storm shader");
    return SHADER_BAD_INPUT;
  }
  o->reflect.stage = (ShaderStage)tag.stage;
  o->reflect.simd_width = 32;
  if (tag.stage == SHADER_STAGE_COMPUTE || tag.stage == SHADER_STAGE_MESH) {
    o->reflect.group[0] = 32; o->reflect.group[1] = 1; o->reflect.group[2] = 1;
    o->reflect.guest_group[0] = 32; o->reflect.guest_group[1] = 1; o->reflect.guest_group[2] = 1;
  }
  o->reflect.user_words = tag.user_words;
  o->ir_len = 32;
  o->ir_bytes = calloc(1, 32);
  if (!o->ir_bytes) abort();
  snprintf((char *)o->ir_bytes, 32, "storm_ir_%u_%u", tag.id, tag.stage);
  return SHADER_OK;
}
void shaderFree(ShaderOutput *o) { free(o->ir_bytes); o->ir_bytes = NULL; }

// These shaders have no native slots. The real PSO workers are linked without a Metal backend, and it is an error if a test asks for a
// specialization.
ShaderErr shaderCompileBound(const uint8_t *g, size_t n, const ShaderCompileOpts *opt,
                             const void *proof, ShaderOutput *o) {
  if (proof) abort();
  return shaderCompile(g, n, opt, o);
}
void gpuc2VariantProofDigest(const BindPlan *plan, const VariantProof *proof, uint8_t out[32]) {
  abort();
}
void execSetNativeBindHooks(Exec *e, ExecNbFallbackFn fb, ExecNbSpecReqFn spec, void *ud) {}
void execInstallSpecializedPipe(Exec *e, ExecHandle base, ExecHandle spec, const void *proof) { abort(); }
void execInstallFallbackPipe(Exec *e, ExecHandle base, ExecHandle fallback) { abort(); }
unsigned execPackClassSpecKeepMask(Exec *e, ExecHandle base, int is_compute) { return 0u; }

// With "" from shaderToolchainVersion(), scInit() in src/gfx/gfx_pso.c returns at once and neither reads nor writes the stage cache of the
// repository.
const char *shaderToolchainVersion(void) { return ""; }
uint32_t shaderEnvFlags(void) { return 0u; }
uint32_t shaderResolveFlags(uint32_t flags) { return flags; }
uint32_t shaderGpucR61KeyMask(void) { return 0u; }
uint32_t shaderGpucR69OffMask(void) { return 0u; }

// Thread-safe CPU-only mock Mem with separate CPU state and GPU sparse page table
enum {
  STORM_ARENA_PAGES = 1024, // 64 MiB of 64 KiB pages
  STORM_MAX_PENDING_MAPS = 2048,
};
#define STORM_GUEST_BASE  (MEM_LO + (1ull << 30))
#define STORM_ARENA_BYTES ((uint64_t)STORM_ARENA_PAGES * MEM_PAGE)

typedef struct {
  uint32_t va_page;
  uint32_t phys_page;
} PendingMapEdit;

struct Mem {
  pthread_mutex_t mu;
  uint8_t *backing;
  uint8_t page_state[STORM_ARENA_PAGES];          // 0=free, 1=reserved, 2=committed
  _Atomic uint32_t gpu_page[STORM_ARENA_PAGES];   // MEM_NONE if unmapped on GPU, else physical page index
  PendingMapEdit edits[STORM_MAX_PENDING_MAPS];
  uint32_t nedits;
  uint64_t committed_ticket;
  uint64_t frontier;
  uint8_t ended_ring[EXEC_FLIGHT];
  MemTouch touch;
  void *touch_ctx;
  uint64_t map_edits_applied;
};

static _Thread_local uint64_t tl_touch_va = 0;
static _Thread_local uint32_t tl_touch_bytes = 0;
static _Thread_local int tl_touch_by_hand = 0;

static int va_to_off(uint64_t va, uint64_t bytes, uint64_t *off) {
  if (va < STORM_GUEST_BASE || va - STORM_GUEST_BASE > STORM_ARENA_BYTES) return 0;
  uint64_t d = va - STORM_GUEST_BASE;
  if (bytes > STORM_ARENA_BYTES - d) return 0;
  *off = d;
  return 1;
}

static struct Mem g_mem;
static int g_mem_active = 0;

Mem *memCreate(void *device, MemErr *why) {
  if (g_mem_active) { if (why) *why = MEM_BUSY; return NULL; }
  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.mu, NULL);
  g_mem.backing = calloc(1, STORM_ARENA_BYTES);
  if (!g_mem.backing) {
    pthread_mutex_destroy(&g_mem.mu);
    if (why) *why = MEM_FULL;
    return NULL;
  }
  for (uint32_t i = 0; i < STORM_ARENA_PAGES; i++) {
    atomic_store_explicit(&g_mem.gpu_page[i], MEM_NONE, memory_order_relaxed);
  }
  g_mem_active = 1;
  if (why) *why = MEM_OK;
  return &g_mem;
}

void memDestroy(Mem *m) {
  if (!m || !g_mem_active) return;
  free(m->backing);
  m->backing = NULL;
  pthread_mutex_destroy(&m->mu);
  g_mem_active = 0;
}

MemErr memReserve(Mem *m, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  if (!n || (n % MEM_PAGE) != 0) return MEM_ALIGN;
  uint32_t need = (uint32_t)(n / MEM_PAGE);
  if (need > STORM_ARENA_PAGES) return MEM_FULL;
  uint64_t eff_align = align > MEM_PAGE ? align : MEM_PAGE;
  pthread_mutex_lock(&m->mu);
  uint32_t run = 0;
  for (uint32_t i = 0; i < STORM_ARENA_PAGES; i++) {
    uint64_t addr = STORM_GUEST_BASE + (uint64_t)i * MEM_PAGE;
    if (run == 0 && (addr % eff_align) != 0) continue;
    if (lo && addr < lo) { run = 0; continue; }
    if (hi && addr + MEM_PAGE > hi) { run = 0; continue; }
    run = (m->page_state[i] == 0) ? (run + 1u) : 0u;
    if (run == need) {
      uint32_t first = i + 1u - need;
      memset(m->page_state + first, 1, need);
      for (uint32_t k = 0; k < need; k++) {
        atomic_store_explicit(&m->gpu_page[first + k], MEM_NONE, memory_order_release);
      }
      *out = STORM_GUEST_BASE + (uint64_t)first * MEM_PAGE;
      pthread_mutex_unlock(&m->mu);
      return MEM_OK;
    }
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_FULL;
}

MemErr memRelease(Mem *m, uint64_t va, uint64_t n) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off) || (n % MEM_PAGE) != 0) return MEM_RANGE;
  uint32_t first = (uint32_t)(off / MEM_PAGE);
  uint32_t cnt = (uint32_t)(n / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + first, 0, cnt);
  for (uint32_t k = 0; k < cnt; k++) {
    atomic_store_explicit(&m->gpu_page[first + k], MEM_NONE, memory_order_release);
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

MemErr memCommit(Mem *m, uint64_t va, uint64_t n, uint32_t rights, int gpu) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off) || (n % MEM_PAGE) != 0) return MEM_RANGE;
  uint32_t first = (uint32_t)(off / MEM_PAGE);
  uint32_t cnt = (uint32_t)(n / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + first, 2, cnt);
  memset(m->backing + off, 0, (size_t)n);
  for (uint32_t k = 0; k < cnt; k++) {
    atomic_store_explicit(&m->gpu_page[first + k], gpu ? (first + k) : MEM_NONE, memory_order_release);
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

MemErr memDecommit(Mem *m, uint64_t va, uint64_t n) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off) || (n % MEM_PAGE) != 0) return MEM_RANGE;
  uint32_t first = (uint32_t)(off / MEM_PAGE);
  uint32_t cnt = (uint32_t)(n / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + first, 1, cnt);
  for (uint32_t k = 0; k < cnt; k++) {
    atomic_store_explicit(&m->gpu_page[first + k], MEM_NONE, memory_order_release);
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

uint32_t memPageAt(Mem *m, uint64_t va) {
  uint64_t off = 0;
  if (!va_to_off(va, 1, &off)) return MEM_NONE;
  pthread_mutex_lock(&m->mu);
  uint32_t pg = (uint32_t)(off / MEM_PAGE);
  uint32_t r = m->page_state[pg] == 2 ? pg : MEM_NONE;
  pthread_mutex_unlock(&m->mu);
  return r;
}

uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  uint64_t off = 0;
  if (!va_to_off(va, 1, &off)) return MEM_NONE;
  uint32_t pg = (uint32_t)(off / MEM_PAGE);
  return atomic_load_explicit(&m->gpu_page[pg], memory_order_acquire);
}

uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  uint64_t off = 0;
  return va_to_off(va, bytes, &off) ? va : 0;
}

const void *memPageBytes(Mem *m, uint32_t page) {
  if (!m || !m->backing || page >= STORM_ARENA_PAGES) return NULL;
  return m->backing + (uint64_t)page * MEM_PAGE;
}

const void *memPagePin(Mem *m, uint32_t page) { return memPageBytes(m, page); }
#include "../unit/mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) {}
int memGpuFailed(Mem *m) { (void)m; return 0; }   // Tex_store META_FAULT after a GPU failure

MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  uint64_t off = 0;
  if (!va_to_off(va, (uint64_t)n * MEM_PAGE, &off)) return MEM_RANGE;
  uint32_t first = (uint32_t)(off / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  for (uint32_t k = 0; k < n; k++) {
    uint32_t phys = pages ? pages[k] : MEM_NONE;
    if (phys != MEM_NONE && phys >= STORM_ARENA_PAGES) phys = first + k;
    if (m->nedits < STORM_MAX_PENDING_MAPS) {
      m->edits[m->nedits++] = (PendingMapEdit){first + k, phys};
    }
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)hw0;
  return memGpuSubmit(m, queue, ticket, barrier);
}
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  pthread_mutex_lock(&m->mu);
  int had = (ticket == 1 || m->nedits > 0) ? 1 : 0;
  for (uint32_t i = 0; i < m->nedits; i++) {
    atomic_store_explicit(&m->gpu_page[m->edits[i].va_page], m->edits[i].phys_page, memory_order_release);
  }
  m->map_edits_applied += m->nedits;
  m->nedits = 0;
  m->committed_ticket = ticket;
  if (barrier) *barrier = had;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}

void memGpuEnded(Mem *m, uint64_t ticket, int failed) {
  pthread_mutex_lock(&m->mu);
  m->ended_ring[ticket % EXEC_FLIGHT] = 1;
  while (m->frontier < m->committed_ticket && m->ended_ring[(m->frontier + 1u) % EXEC_FLIGHT]) {
    m->frontier++;
    m->ended_ring[m->frontier % EXEC_FLIGHT] = 0;
  }
  pthread_mutex_unlock(&m->mu);
}

uint64_t memGpuFrontier(Mem *m) {
  pthread_mutex_lock(&m->mu);
  uint64_t f = m->frontier;
  pthread_mutex_unlock(&m->mu);
  return f;
}

int memZeroClean(Mem *m) { return 1; }
uint32_t memGpuRangeRbAlias(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)va; (void)bytes; return 0; }   // no physical aliases
MemErr memProtect(Mem *m, uint64_t va, uint64_t n, uint32_t r, uint32_t *old) { if (old) *old = r; return MEM_OK; }
MemErr memMark(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts, uint32_t rights) { return MEM_OK; }
MemErr memMarkRevokeRead(Mem *m, const uint32_t *pages, uint32_t n, uint32_t parts) { return MEM_OK; }
void memSetTouch(Mem *m, MemTouch fn, void *ctx) {
  pthread_mutex_lock(&m->mu);
  m->touch = fn;
  m->touch_ctx = ctx;
  pthread_mutex_unlock(&m->mu);
}
uint64_t memLastTouchRange(uint32_t *bytes, int *allow_by_hand) {
  if (bytes) *bytes = tl_touch_bytes;
  if (allow_by_hand) *allow_by_hand = tl_touch_by_hand;
  return tl_touch_va;
}
uint32_t memLastTouchSrc(void) { return MEM_SRC_CPU; }

void memQuery(Mem *m, uint64_t va, MemInfo *o) {
  memset(o, 0, sizeof *o);
  uint64_t off = 0;
  if (!va_to_off(va, 1, &off)) return;
  pthread_mutex_lock(&m->mu);
  uint32_t pg = (uint32_t)(off / MEM_PAGE);
  o->base = STORM_GUEST_BASE + (uint64_t)pg * MEM_PAGE;
  o->bytes = MEM_PAGE;
  o->rights = MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R;
  o->state = m->page_state[pg] == 2 ? MEM_COMMITTED_ : m->page_state[pg] ? MEM_RESERVED_ : MEM_FREE_;
  o->gpu = 1;
  pthread_mutex_unlock(&m->mu);
}

void *memHostBegin(Mem *m, uint64_t va, uint64_t n, uint32_t access, uint64_t *where) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off)) { if (where) *where = va; return NULL; }
  return m->backing + off;
}
void memHostEnd(Mem *m, uint64_t va, uint64_t n) {}
int memHostRead(Mem *m, uint64_t va, void *dst, uint64_t n, uint64_t *where) {
  void *p = memHostBegin(m, va, n, MEM_R, where);
  if (!p) return 0;
  memcpy(dst, p, (size_t)n);
  return 1;
}
int memHostWrite(Mem *m, uint64_t va, const void *src, uint64_t n, uint64_t *where) {
  void *p = memHostBegin(m, va, n, MEM_W, where);
  if (!p) return 0;
  memcpy(p, src, (size_t)n);
  return 1;
}
const char *memText(MemErr e) { return "ok"; }

// Mock ExecDev + Seeded Completion Scheduler + Live Always-On Invariants
enum { STORM_MAX_PENDING_TICKETS = 1024 };

typedef struct {
  int live;
  uint32_t gen;
  ExecHandle read_h;
  ExecHandle write_h;
  uint64_t last_used_ticket;
} StormRowSlot;

typedef struct {
  _Atomic uint64_t adds;
  _Atomic uint64_t removes;
  _Atomic uint64_t commits;
  _Atomic uint64_t reqs;
  _Atomic uint64_t destroys;
} StormLedgerBackend;

#define STORM_DUMMY_ALLOC ((const void *)(uintptr_t)0xD0000001ull)

static void sl_add(void *ctx, uint32_t bucket, const void *a) { (void)bucket; (void)a; atomic_fetch_add(&((StormLedgerBackend *)ctx)->adds, 1); }
static void sl_rem(void *ctx, uint32_t bucket, const void *a) { (void)bucket; (void)a; atomic_fetch_add(&((StormLedgerBackend *)ctx)->removes, 1); }
static void sl_com(void *ctx, uint32_t bucket) { (void)bucket; atomic_fetch_add(&((StormLedgerBackend *)ctx)->commits, 1); }
static void sl_req(void *ctx) { atomic_fetch_add(&((StormLedgerBackend *)ctx)->reqs, 1); }
static void sl_des(void *ctx) { atomic_fetch_add(&((StormLedgerBackend *)ctx)->destroys, 1); }

typedef struct {
  Exec *e;
  Mem *mem;
  Tex *tex;
  StormLedgerBackend ledger_be;
  XnLedger *ledger;
  StormMockEnv *_Atomic env;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int active_finish;
  uint64_t cur_ticket;
  StormScheduleMode sched;
  uint32_t max_lag;
  uint64_t rng;
  int fail_next_ticket;
  int expect_exec_fault;
  char last_fault[256];

  uint64_t pending[STORM_MAX_PENDING_TICKETS];
  uint32_t npending;

  uint64_t p2_frame_no[EXEC_PRESENTS2];
  uint8_t  p2_busy[EXEC_PRESENTS2];
  uint64_t p2_dropped;

  StormRowSlot *rows;
  uint32_t nrows;
  StormInvariants inv;
  _Atomic int fail_next_view_row_after_take;
  void (*jobs_hook)(void *);
  void *jobs_hook_ctx;
} StormDev;

typedef struct {
  StormMockEnv *env;
  ExecFence *fence;
  uint64_t cell;
  _Atomic uint64_t pending_seq;
} StormPaceSlotFence;

struct StormMockEnv {
  StormMockConfig cfg;
  Mem *mem;
  Tex *tex;
  Exec *exec;
  StormDev *sdev;
  ID3D12Device2 *dev;
  GfxFramePacer pacer;
  StormPaceSlotFence pace_fences[GFX_PACER_RING_CAP];
  StormPaceSlotFence neg_unpaced_fence;
  pthread_mutex_t present_submit_mu;
  _Atomic uint64_t present_count;
  _Atomic uint64_t exec_frames_submitted;
  _Atomic uint64_t exec_frames_completed;
  _Atomic uint64_t max_exec_frame_lag;
  _Atomic int stopping;
  pthread_mutex_t ticker_mu;
  pthread_t ticker_thr;
  int ticker_refs;
  _Atomic int ticker_run;
  _Atomic uint32_t ticker_interval_us;
};

static StormDev *g_sdev = NULL;

XnLedger *memLedger(Mem *m) {
  (void)m;
  return g_sdev ? g_sdev->ledger : NULL;
}

static void storm_verify_ledger_locked(StormDev *d) {
  if (!d || !d->ledger) return;
  XnLedgerStats st;
  xnLedgerSnapshot(d->ledger, &st);
  if (!xnLedgerVerify(d->ledger) ||
      st.cls_bytes[XN_LEDGER_TEX_STORAGE] != d->inv.ledger_bytes_live ||
      st.live_bytes != d->inv.ledger_bytes_live ||
      st.double_adds != 0 || st.unknown_removes != 0) {
    d->inv.dead_handles++;
    snprintf(d->last_fault, sizeof d->last_fault,
             "ledger-mismatch: verify=%d live=%llu tex_bytes=%llu inv_bytes=%llu dup=%llu unk=%llu",
             xnLedgerVerify(d->ledger), (unsigned long long)st.live_count,
             (unsigned long long)st.cls_bytes[XN_LEDGER_TEX_STORAGE],
             (unsigned long long)d->inv.ledger_bytes_live,
             (unsigned long long)st.double_adds, (unsigned long long)st.unknown_removes);
  }
}

static uint64_t est_tex_bytes(const ExecObject *o) {
  if (!o || o->kind != EXEC_TEXTURE) return 0;
  uint64_t b = (uint64_t)(o->width ? o->width : 1u) * (uint64_t)(o->height ? o->height : 1u) *
               (uint64_t)(o->depth ? o->depth : 1u) * (uint64_t)(o->slices ? o->slices : 1u) * 4ull;
  if (b < 4096ull) b = 4096ull;
  return b;
}

static void record_ledger_add_locked(StormDev *d, uint64_t bytes) {
  d->inv.ledger_bytes_live += bytes;
  if (d->inv.ledger_bytes_live > d->inv.ledger_bytes_peak) {
    d->inv.ledger_bytes_peak = d->inv.ledger_bytes_live;
  }
}

static void record_ledger_sub_locked(StormDev *d, uint64_t bytes) {
  if (bytes <= d->inv.ledger_bytes_live) d->inv.ledger_bytes_live -= bytes;
  else d->inv.ledger_bytes_live = 0;
}

static void materialize_locked(StormDev *d, ExecObject *o) {
  if (!o || o->kind != EXEC_TEXTURE) return;
  if (__atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE)) {
    uint64_t bytes = est_tex_bytes(o);
    o->object = (void *)(uintptr_t)bytes;
    record_ledger_add_locked(d, bytes);
    if (d->ledger && o->self_handle) {
      if (!xnLedgerAdd(d->ledger, (const void *)(uintptr_t)o->self_handle,
                       XN_LEDGER_TEX_STORAGE, bytes, (uintptr_t)d->e)) {
        d->inv.dead_handles++;
      }
      // New texture storage goes on the residency list before a lazy clear or a shader can use it.
      (void)xnLedgerCommit(d->ledger, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
    }
    __atomic_store_n(&o->lazy, 0, __ATOMIC_RELEASE);
  }
}

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->sdev) return;
  StormDev *d = env->sdev;
  pthread_mutex_lock(&d->mu);
  snprintf(d->last_fault, sizeof d->last_fault, "exec:%s: %s", name ? name : "?", detail ? detail : "");
  if (!d->expect_exec_fault) {
    d->inv.exec_faults++;
  }
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  if (!env->exec || execIsDead(env->exec)) {
    gfxFramePacerShutdown(&env->pacer);
  }
}

static void on_gfx_set_event(void *ctx, HANDLE ev) {
  (void)ctx;
  _Atomic int *sig = (_Atomic int *)ev;
  if (sig) atomic_fetch_add_explicit(sig, 1, memory_order_acq_rel);
}

static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->sdev) return;
  StormDev *d = env->sdev;
  pthread_mutex_lock(&d->mu);
  snprintf(d->last_fault, sizeof d->last_fault, "gfx:%s: %s", name ? name : "?", detail ? detail : "");
  if (!d->expect_exec_fault) {
    d->inv.gfx_faults++;
  }
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}

static void on_exec_ended(void *ctx, uint64_t ticket, int failed) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env) return;
  if (env->dev) {
    gfxEnded(env->dev, ticket, failed);
  } else if (env->tex) {
    GpuConvertJob jobs[64];
    (void)texEnded(env->tex, ticket, jobs, 64);
  }
  if (env->sdev) {
    pthread_mutex_lock(&env->sdev->mu);
    env->sdev->inv.tickets_completed++;
    pthread_cond_broadcast(&env->sdev->cv);
    pthread_mutex_unlock(&env->sdev->mu);
  }
}

static uint32_t on_exec_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                               GpuConvertJob *jobs, uint32_t max) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->tex) return 0;
  return texMapped(env->tex, va, pages, n, jobs, max);
}

static void on_exec_presented(void *ctx, uint64_t token, uint64_t host_ns) {
  (void)token; (void)host_ns;
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->sdev) return;
  pthread_mutex_lock(&env->sdev->mu);
  env->sdev->inv.presents_completed++;
  pthread_cond_broadcast(&env->sdev->cv);
  pthread_mutex_unlock(&env->sdev->mu);
}

static void on_tex_gone(void *ctx, uint32_t exec_handle, uint32_t exec_stencil, uint64_t after_ticket) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->exec) return;
  if (exec_handle && execObject(exec_handle)) {
    if (after_ticket) execRelease(env->exec, exec_handle, after_ticket);
    else execReleaseAfterQueued(env->exec, exec_handle);
  }
  if (exec_stencil && execObject(exec_stencil)) {
    if (after_ticket) execRelease(env->exec, exec_stencil, after_ticket);
    else execReleaseAfterQueued(env->exec, exec_stencil);
  }
}

static void ed_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  d->cur_ticket = ticket;
  pthread_mutex_unlock(&d->mu);
}

static int ed_jobs(void *self, const ExecConvert *jobs, uint32_t n) {
  StormDev *d = (StormDev *)self;
  int ok = 1;
  void (*hook)(void *) = NULL;
  void *hook_ctx = NULL;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  d->inv.converts_executed += n;
  for (uint32_t i = 0; i < n; i++) {
    ExecHandle h = jobs[i].texture;
    ExecObject *o = execObject(h);
    if (!o) {
      d->inv.dead_handle_converts++;
      d->inv.dead_handles++;
      ok = 0;
      continue;
    }
    atomic_store_explicit(&o->last_used_ticket, t, memory_order_release);
    materialize_locked(d, o);
  }
  hook = d->jobs_hook;
  hook_ctx = d->jobs_hook_ctx;
  d->jobs_hook = NULL;
  d->jobs_hook_ctx = NULL;
  pthread_mutex_unlock(&d->mu);
  if (hook) hook(hook_ctx);
  return ok;
}

static void inspect_bind_locked(StormDev *d, const ExecStream *s, const ExecBind *b, uint64_t ticket) {
  if (!b->view_heap || !b->nviews) return;
  uint32_t start = 0;
  uint32_t count = 0;
  if (b->compute.user_words >= 2u && s->upload &&
      (uint64_t)b->compute.user_at + 8ull <= (uint64_t)s->upload_bytes) {
    uint32_t u[2] = {0, 0};
    memcpy(u, s->upload + b->compute.user_at, sizeof u);
    uint64_t tbl_va = (b->view_heap & ~0xffffffffull) | (uint64_t)u[0];
    if (tbl_va >= b->view_heap && ((tbl_va - b->view_heap) % 32ull) == 0ull) {
      uint64_t idx = (tbl_va - b->view_heap) / 32ull;
      if (idx < b->nviews) {
        start = (uint32_t)idx;
        count = u[1];
        if (count > b->nviews - start) count = b->nviews - start;
      }
    }
  } else {
    count = b->nviews < 64u ? b->nviews : 64u;
  }
  for (uint32_t off = 0; off < count; off++) {
    uint32_t i = start + off;
    uint32_t w[8] = {0};
    uint64_t bad = 0;
    if (!memHostRead(d->mem, b->view_heap + (uint64_t)i * 32ull, w, 32, &bad)) continue;
    if (w[0] != XN_DESC_IMAGE_W0 || w[7] != XN_DESC_IMAGE_W7 || w[6] != ~w[4]) continue;
    uint32_t row = w[4];
    uint32_t gen = w[5];
    if (!row || row >= d->nrows || !d->rows[row].live || d->rows[row].gen != gen) {
      d->inv.rows_retired_under_queued_work++;
      continue;
    }
    d->rows[row].last_used_ticket = ticket;
    ExecHandle rh = d->rows[row].read_h ? d->rows[row].read_h : d->rows[row].write_h;
    ExecObject *ro = execObject(rh);
    if (!ro) {
      d->inv.dead_handles++;
      continue;
    }
    atomic_store_explicit(&ro->last_used_ticket, ticket, memory_order_release);
    if (d->ledger && ro->view && !xnLedgerIsCommitted(d->ledger, (const void *)(uintptr_t)rh)) {
      d->inv.dummy_bound_rows++;
    }
    if (ro->parent) {
      ExecObject *po = execObject(ro->parent);
      if (!po) {
        d->inv.dead_handles++;
      } else {
        atomic_store_explicit(&po->last_used_ticket, ticket, memory_order_release);
        if (__atomic_load_n(&po->lazy, __ATOMIC_ACQUIRE)) d->inv.dummy_bound_rows++;
        else if (d->ledger && !xnLedgerIsCommitted(d->ledger, (const void *)(uintptr_t)ro->parent)) {
          d->inv.dummy_bound_rows++;
        }
      }
    } else if (__atomic_load_n(&ro->lazy, __ATOMIC_ACQUIRE)) {
      d->inv.dummy_bound_rows++;
    } else if (d->ledger && !xnLedgerIsCommitted(d->ledger, (const void *)(uintptr_t)rh)) {
      d->inv.dummy_bound_rows++;
    }
  }
}

static void ed_ops(void *self, const ExecStream *s, const ExecEncoder *plan, uint32_t nenc,
                   uint32_t from, uint32_t to, uint32_t queue, uint64_t submission) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  d->inv.ops_batches_executed++;
  for (uint32_t i = from; i < to; i++) {
    ExecOp o = s->ops[i];
    if (o.op == EXEC_OP_PASS) {
      const ExecPass *pa = &s->passes[o.at];
      for (uint32_t c = 0; c < 8; c++) {
        if (pa->color[c].texture) {
          ExecObject *tobj = execObject(pa->color[c].texture);
          if (!tobj) d->inv.dead_handles++;
          else {
            atomic_store_explicit(&tobj->last_used_ticket, t, memory_order_release);
            materialize_locked(d, tobj);
          }
        }
      }
      if (pa->depth.texture) {
        ExecObject *dobj = execObject(pa->depth.texture);
        if (!dobj) d->inv.dead_handles++;
        else {
          atomic_store_explicit(&dobj->last_used_ticket, t, memory_order_release);
          materialize_locked(d, dobj);
        }
      }
      for (uint32_t k = pa->first_draw; k < pa->first_draw + pa->draws; k++) {
        d->inv.draws_executed++;
        ExecObject *po = execObject(s->draws[k].pipeline);
        if (!po) d->inv.dead_handles++;
        else atomic_store_explicit(&po->last_used_ticket, t, memory_order_release);
        if (s->draws[k].bind < s->nbinds) inspect_bind_locked(d, s, &s->binds[s->draws[k].bind], t);
      }
    } else if (o.op == EXEC_OP_DISPATCH) {
      const ExecDispatch *dp = &s->dispatches[o.at];
      d->inv.dispatches_executed++;
      ExecObject *po = execObject(dp->pipeline);
      if (!po) d->inv.dead_handles++;
      else atomic_store_explicit(&po->last_used_ticket, t, memory_order_release);
      if (dp->bind < s->nbinds) inspect_bind_locked(d, s, &s->binds[dp->bind], t);
    } else if (o.op == EXEC_OP_CLEAR) {
      const ExecClear *cl = &s->clears[o.at];
      if (cl->to_va && cl->bytes && d->mem) {
        uint64_t bad = 0;
        uint8_t *dst = (uint8_t *)memHostBegin(d->mem, cl->to_va, (size_t)cl->bytes, MEM_W, &bad);
        if (dst) {
          for (uint64_t off = 0; off < cl->bytes; off += 16u) {
            size_t chunk = (size_t)((cl->bytes - off) < 16u ? (cl->bytes - off) : 16u);
            memcpy(dst + off, cl->words, chunk);
          }
          memHostEnd(d->mem, cl->to_va, (size_t)cl->bytes);
        }
      }
    } else if (o.op == EXEC_OP_LABEL) {
      const ExecLabel *l = &s->labels[o.at];
      uint64_t bad = 0;
      memHostWrite(d->mem, l->va, &l->value, l->bytes, &bad);
    } else if (o.op == EXEC_OP_COPY) {
      const ExecCopy *cp = &s->copies[o.at];
      if (cp->kind == EXEC_COPY_MEMORY) {
        void *dst = memHostBegin(d->mem, cp->to_va, cp->bytes, MEM_W, NULL);
        void *src = memHostBegin(d->mem, cp->from_va, cp->bytes, MEM_R, NULL);
        if (dst && src) memcpy(dst, src, (size_t)cp->bytes);
      }
      if (cp->from_texture) {
        ExecObject *fo = execObject(cp->from_texture);
        if (!fo) d->inv.dead_handles++;
        else atomic_store_explicit(&fo->last_used_ticket, t, memory_order_release);
      }
      if (cp->to_texture) {
        ExecObject *tobj = execObject(cp->to_texture);
        if (!tobj) d->inv.dead_handles++;
        else {
          atomic_store_explicit(&tobj->last_used_ticket, t, memory_order_release);
          materialize_locked(d, tobj);
        }
      }
    }
  }
  pthread_mutex_unlock(&d->mu);
}

static int ed_present(void *self, ExecHandle h, const int32_t src[4], uint32_t iv, uint64_t tok, uint32_t slot) {
  StormDev *d = (StormDev *)self;
  int ok = 1;
  pthread_mutex_lock(&d->mu);
  ExecObject *o = execObject(h);
  if (!o) { d->inv.dead_handles++; ok = 0; }
  else atomic_store_explicit(&o->last_used_ticket, d->cur_ticket, memory_order_release);
  pthread_mutex_unlock(&d->mu);
  return ok;
}
static void ed_cancel_maps(void *self, uint64_t before) {
  StormDev *d = (StormDev *)self;
  (void)before;
  if (!d || !d->mem) return;
  pthread_mutex_lock(&d->mem->mu);
  d->mem->nedits = 0;
  pthread_mutex_unlock(&d->mem->mu);
}

// Pop up to `limit` pending tickets in seeded random order and complete them outside d->mu.
static void complete_pending(StormDev *d, uint32_t count) {
  uint64_t batch[64];
  while (count > 0) {
    uint32_t take = 0;
    pthread_mutex_lock(&d->mu);
    while (take < 64u && take < count && d->npending > 0) {
      uint32_t idx = (d->sched == STORM_SCHED_ZERO_LAG) ? 0u : (uint32_t)(rng_next(&d->rng) % d->npending);
      batch[take++] = d->pending[idx];
      d->pending[idx] = d->pending[--d->npending];
    }
    pthread_mutex_unlock(&d->mu);
    if (!take) break;
    for (uint32_t i = 0; i < take; i++) {
      execTicketEnded(d->e, batch[i], 0, NULL, 0, 0);
    }
    count -= take;
  }
}

static uint64_t pop_oldest_pending_locked(StormDev *d) {
  uint32_t best = 0;
  for (uint32_t i = 1; i < d->npending; i++) {
    if (d->pending[i] < d->pending[best]) best = i;
  }
  uint64_t tk = d->pending[best];
  d->pending[best] = d->pending[--d->npending];
  return tk;
}

static void ed_commit(void *self) {
  StormDev *d = (StormDev *)self;
  uint64_t to_complete_now[64];
  uint32_t nnow = 0;
  int fail_now = 0;
  uint64_t fail_ticket = 0;
  int sync_frontier = 0;

  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  d->inv.tickets_committed++;
  if (d->ledger) {
    (void)xnLedgerCommit(d->ledger, XN_LEDGER_COMMIT_TICKET);
    storm_verify_ledger_locked(d);
  }
  uint64_t ended = execEnded(d->e);
  uint64_t lag = t > ended ? (t - ended) : 0;
  if (lag > d->inv.max_observed_lag) d->inv.max_observed_lag = lag;

  if (d->fail_next_ticket) {
    d->fail_next_ticket = 0;
    fail_now = 1;
    fail_ticket = t;
  } else if (d->sched == STORM_SCHED_ZERO_LAG || d->max_lag == 0) {
    to_complete_now[nnow++] = t;
  } else {
    if (d->npending < STORM_MAX_PENDING_TICKETS) {
      d->pending[d->npending++] = t;
    } else {
      to_complete_now[nnow++] = t;
    }
    if (d->sched == STORM_SCHED_RANDOM_LAG) {
      uint32_t cap = d->max_lag < STORM_MAX_PENDING_TICKETS ? d->max_lag : STORM_MAX_PENDING_TICKETS;
      // Randomly complete 0..3 tickets (or drain oldest + shuffled when reaching cap).
      if (lag >= cap || d->npending >= cap) {
        while (nnow < 32u && d->npending > 0) to_complete_now[nnow++] = pop_oldest_pending_locked(d);
        sync_frontier = 1;
      } else {
        uint32_t want = (uint32_t)(rng_next(&d->rng) % 3u);
        while (want > 0 && nnow < 64u && d->npending > 0) {
          uint32_t idx = (uint32_t)(rng_next(&d->rng) % d->npending);
          to_complete_now[nnow++] = d->pending[idx];
          d->pending[idx] = d->pending[--d->npending];
          want--;
        }
      }
    } else if (d->sched == STORM_SCHED_BURST) {
      uint32_t cap = d->max_lag < STORM_MAX_PENDING_TICKETS ? d->max_lag : STORM_MAX_PENDING_TICKETS;
      if (lag >= cap || d->npending >= cap) {
        // Complete oldest 32 (advancing in-order frontier) + 32 shuffled out-of-order tickets.
        while (nnow < 32u && d->npending > 0) to_complete_now[nnow++] = pop_oldest_pending_locked(d);
        while (nnow < 64u && d->npending > 0) {
          uint32_t idx = (uint32_t)(rng_next(&d->rng) % d->npending);
          to_complete_now[nnow++] = d->pending[idx];
          d->pending[idx] = d->pending[--d->npending];
        }
        sync_frontier = 1;
      }
    }
  }
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);

  if (fail_now) {
    execTicketEnded(d->e, fail_ticket, 1, "storm injected GPU error", 0, 0);
    return;
  }
  for (uint32_t i = 0; i < nnow; i++) {
    execTicketEnded(d->e, to_complete_now[i], 0, NULL, 0, 0);
  }
  if (sync_frontier) {
    uint64_t target_end = ended + 1u;
    uint64_t deadline = now_ns() + 100000000ull; // up to 100 ms for finish thread to advance frontier
    while (execEnded(d->e) < target_end && !execIsDead(d->e) && now_ns() < deadline) {
      struct timespec sl = {0, 200000};
      nanosleep(&sl, NULL);
    }
  }
}

static void *ed_finish_thr(void *ctx) {
  StormDev *d = (StormDev *)ctx;
  execFinish(d->e);
  pthread_mutex_lock(&d->mu);
  d->active_finish--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return NULL;
}

static void ed_post(void *self) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  d->active_finish++;
  pthread_mutex_unlock(&d->mu);
  pthread_t th;
  if (pthread_create(&th, NULL, ed_finish_thr, d) == 0) {
    pthread_detach(th);
  } else {
    pthread_mutex_lock(&d->mu);
    d->active_finish--;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
  }
}

static void ed_show(void *self, uint32_t slot) { (void)self; (void)slot; }

static int ed_present2(void *self, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no, uint32_t flags) {
  (void)flags;
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  if (plane0) {
    ExecObject *o0 = execObject(plane0);
    if (!o0) d->inv.dead_handles++;
    else atomic_store_explicit(&o0->last_used_ticket, t, memory_order_release);
  }
  if (plane1) {
    ExecObject *o1 = execObject(plane1);
    if (!o1) d->inv.dead_handles++;
    else atomic_store_explicit(&o1->last_used_ticket, t, memory_order_release);
  }
  int chosen = -1;
  for (uint32_t i = 0; i < EXEC_PRESENTS2; i++) {
    if (!d->p2_busy[i]) {
      d->p2_busy[i] = 1u;
      d->p2_frame_no[i] = frame_no;
      chosen = (int)i;
      break;
    }
  }
  if (chosen < 0) d->p2_dropped++;
  pthread_mutex_unlock(&d->mu);
  return chosen;
}

static void ed_show2(void *self, uint32_t slot) {
  StormDev *d = (StormDev *)self;
  uint64_t frame_no = 0;
  pthread_mutex_lock(&d->mu);
  if (slot < EXEC_PRESENTS2 && d->p2_busy[slot]) {
    frame_no = d->p2_frame_no[slot];
    d->p2_busy[slot] = 0u;
    d->p2_frame_no[slot] = 0ull;
  }
  d->inv.presents_completed++;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  StormMockEnv *env = atomic_load_explicit(&d->env, memory_order_acquire);
  if (env && frame_no) {
    gfxFramePacerMarkPresented(&env->pacer, frame_no);
  }
}

static uint64_t ed_present2_dropped(void *self) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t v = d->p2_dropped;
  pthread_mutex_unlock(&d->mu);
  return v;
}

static void ed_wake_shutdown(void *self) {
  StormDev *d = (StormDev *)self;
  StormMockEnv *env = atomic_load_explicit(&d->env, memory_order_acquire);
  if (env) {
    gfxFramePacerShutdown(&env->pacer);
  }
}

static void ed_quiesce(void *self) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
}

static void ed_drop(void *self, ExecObject *o) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  uint64_t used = atomic_load_explicit(&o->last_used_ticket, memory_order_acquire);
  uint64_t ended = execEnded(d->e);
  if (used > ended) {
    d->inv.alloc_young_drops++;
    d->inv.dead_handles++;
  }
  int tracked = (o->kind == EXEC_PIPE_COMPUTE || o->kind == EXEC_PIPE_GRAPHICS ||
                 o->view || o->object != NULL);
  if (o->object) {
    record_ledger_sub_locked(d, (uint64_t)(uintptr_t)o->object);
    o->object = NULL;
  }
  if (tracked && d->ledger && o->self_handle) {
    if (!xnLedgerRemove(d->ledger, (const void *)(uintptr_t)o->self_handle)) {
      d->inv.dead_handles++;
    }
  }
  if (d->inv.live_handles > 0) d->inv.live_handles--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}

static void ed_row(void *self, uint32_t row) {
  StormDev *d = (StormDev *)self;
  pthread_mutex_lock(&d->mu);
  if (row && row < d->nrows) {
    uint64_t ended = execEnded(d->e);
    if (d->rows[row].last_used_ticket > ended) {
      d->inv.rows_retired_under_queued_work++;
    }
    if (d->rows[row].live) {
      d->rows[row].live = 0;
      if (d->inv.live_rows > 0) d->inv.live_rows--;
    }
  }
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
}

static int ed_read(void *self, ExecHandle h, uint32_t lv, uint32_t sl, const uint32_t r[6], size_t b) { return 1; }
static void ed_read_out(void *self, void *out, size_t b) { memset(out, 0, b); }
static void ed_faults(void *self) {}

static void ed_flush_retired(void *self) {
  StormDev *d = (StormDev *)self;
  if (!d || !d->ledger) return;
  pthread_mutex_lock(&d->mu);
  uint64_t sim_mtl = d->inv.ledger_bytes_live;
  pthread_mutex_unlock(&d->mu);
  XnLedgerStats st;
  xnLedgerSnapshot(d->ledger, &st);
  if (st.live_bytes >= st.budget_bytes || sim_mtl >= st.budget_bytes) {
    (void)xnLedgerFlushRemovals(d->ledger);
  }
}

static void ed_destroy(void *self) {
  StormDev *d = (StormDev *)self;
  ed_quiesce(self);
  if (d->ledger) {
    if (xnLedgerContains(d->ledger, STORM_DUMMY_ALLOC)) {
      (void)xnLedgerRemove(d->ledger, STORM_DUMMY_ALLOC);
    }
    (void)xnLedgerCommit(d->ledger, XN_LEDGER_COMMIT_SHUTDOWN);
    XnLedgerStats st;
    xnLedgerSnapshot(d->ledger, &st);
    int v_ok = xnLedgerVerify(d->ledger);
    if (!v_ok || st.live_count != 0 || st.live_bytes != 0 ||
        st.double_adds != 0 || st.unknown_removes != 0) {
      fprintf(stderr,
              "[RED] storm_mock_dev: XnLedger teardown leak/mismatch: verify=%d live=%llu bytes=%llu dup=%llu unk=%llu\n",
              v_ok, (unsigned long long)st.live_count, (unsigned long long)st.live_bytes,
              (unsigned long long)st.double_adds, (unsigned long long)st.unknown_removes);
      abort();
    }
    xnLedgerDestroy(d->ledger);
    d->ledger = NULL;
  }
  free(d->rows);
  d->rows = NULL;
  pthread_cond_destroy(&d->cv);
  pthread_mutex_destroy(&d->mu);
  if (g_sdev == d) g_sdev = NULL;
  free(d);
}

// Exec device API surface (matches exec_metal.m exports for gfx + exec)
Exec *execCreate(void *device, Mem *mem, const ExecConfig *c, ExecErr *why) {
  StormDev *d = calloc(1, sizeof *d);
  if (!d) { if (why) *why = EXEC_E_DEVICE; return NULL; }
  pthread_mutex_init(&d->mu, NULL);
  pthread_cond_init(&d->cv, NULL);
  d->mem = mem;
  d->nrows = c->view_rows ? c->view_rows : 256u;
  d->rows = calloc(d->nrows, sizeof(StormRowSlot));
  if (!d->rows) {
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
    if (why) *why = EXEC_E_DEVICE;
    return NULL;
  }
  d->sched = STORM_SCHED_ZERO_LAG;
  d->max_lag = 0;
  d->rng = 0x123456789abcdef0ull;
  XnLedgerBackend lbe = { &d->ledger_be, sl_add, sl_rem, sl_com, sl_req, sl_des, NULL, NULL };
  d->ledger = xnLedgerCreate(&lbe, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  if (!d->ledger) {
    free(d->rows);
    pthread_cond_destroy(&d->cv);
    pthread_mutex_destroy(&d->mu);
    free(d);
    if (why) *why = EXEC_E_DEVICE;
    return NULL;
  }
  (void)xnLedgerAdd(d->ledger, STORM_DUMMY_ALLOC, XN_LEDGER_TEX_STORAGE, 0, 1u);
  (void)xnLedgerCommit(d->ledger, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
  g_sdev = d;

  ExecDev dev;
  memset(&dev, 0, sizeof dev);
  dev.self = d;
  dev.hw_queues = (device && (uintptr_t)device <= EXEC_HW_QUEUES) ? (uint32_t)(uintptr_t)device : 1u;
  dev.begin = ed_begin;
  dev.jobs = ed_jobs;
  dev.ops = ed_ops;
  dev.present = ed_present;
  dev.cancel_maps = ed_cancel_maps;
  dev.flush_retired = ed_flush_retired;
  dev.read = ed_read;
  dev.read_out = ed_read_out;
  dev.commit = ed_commit;
  dev.post = ed_post;
  dev.show = ed_show;
  dev.present2 = ed_present2;
  dev.show2 = ed_show2;
  dev.present2_dropped = ed_present2_dropped;
  dev.wake_shutdown = ed_wake_shutdown;
  dev.quiesce = ed_quiesce;
  dev.drop = ed_drop;
  dev.row = ed_row;
  dev.faults = ed_faults;
  dev.destroy = ed_destroy;

  d->e = execMake(&dev, mem, c, why);
  if (!d->e) { ed_destroy(d); return NULL; }
  return d->e;
}

int execHasPackedShader(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }
void execWireShader(Exec *e, const void *lib, size_t bytes, uint64_t plan) { (void)e; (void)lib; (void)bytes; (void)plan; }
int execPackHasMasked(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }   // no shader pack here
ExecHandle execPipelineEx(Exec *e, const ExecPipelineDesc *desc, ExecPipeOutcome *out_outcome, char why[160]) {
  (void)why;
  if (out_outcome) *out_outcome = EXEC_PIPE_OUTCOME_FAIL;
  ExecObject o;
  memset(&o, 0, sizeof o);
  o.kind = desc->compute_bytes ? EXEC_PIPE_COMPUTE : EXEC_PIPE_GRAPHICS;
  o.mesh = desc->mesh;
  memcpy(o.group, desc->group, sizeof o.group);
  o.strip_cut = desc->strip_cut;
  o.depth_write = desc->depth[0] && desc->depth[1];
  o.stencil_write = desc->depth[3] && desc->depth[5];
  o.targets = desc->targets;
  for (uint32_t i = 0; i < desc->targets && i < 8; i++) o.color[i] = desc->format[i];
  ExecHandle h = execAdd(e, &o);
  if (h) {
    execObject(h)->self_handle = h;
    StormDev *sd = (StormDev *)execDevOf(e);
    if (sd) {
      pthread_mutex_lock(&sd->mu);
      sd->inv.live_handles++;
      if (sd->ledger && !xnLedgerAdd(sd->ledger, (const void *)(uintptr_t)h,
                                     XN_LEDGER_PIPELINE, 0, (uintptr_t)e)) {
        sd->inv.dead_handles++;
      }
      pthread_mutex_unlock(&sd->mu);
    }
    if (out_outcome) *out_outcome = EXEC_PIPE_OUTCOME_COMPILED;
  }
  return h;
}
ExecHandle execPipeline(Exec *e, const ExecPipelineDesc *desc, char why[160]) {
  return execPipelineEx(e, desc, NULL, why);
}

static ExecHandle add_tex_common(Exec *e, const ExecTextureDesc *d, int lazy) {
  ExecObject o;
  memset(&o, 0, sizeof o);
  o.kind = EXEC_TEXTURE;
  o.format = d->format; o.type = d->type; o.width = d->width; o.height = d->height;
  o.depth = d->depth; o.levels = d->levels; o.slices = d->slices; o.samples = d->samples;
  o.usage = d->usage;
  o.lazy = (uint8_t)(lazy ? 1 : 0);
  uint64_t bytes = lazy ? 0ull : est_tex_bytes(&o);
  o.object = (void *)(uintptr_t)bytes;
  ExecHandle h = execAdd(e, &o);
  if (h) {
    execObject(h)->self_handle = h;
    StormDev *sd = (StormDev *)execDevOf(e);
    if (sd) {
      pthread_mutex_lock(&sd->mu);
      sd->inv.live_handles++;
      if (bytes) {
        record_ledger_add_locked(sd, bytes);
        if (sd->ledger && !xnLedgerAdd(sd->ledger, (const void *)(uintptr_t)h,
                                       XN_LEDGER_TEX_STORAGE, bytes, (uintptr_t)e)) {
          sd->inv.dead_handles++;
        }
      }
      pthread_mutex_unlock(&sd->mu);
    }
  }
  return h;
}

// A read-only texture has no storage before its first conversion, as xn_tm_game.c makes them: only so can the storms see a draw that comes before it.
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) { return add_tex_common(e, d, !(d->usage & 6u /* write, target */)); }
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return add_tex_common(e, d, 1); }
// Shared heaps: this device has none.
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }

int execTextureIsLazy(ExecHandle h) {
  ExecObject *o = execObject(h);
  return o && __atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE) != 0;
}

int execTextureMaterialize(Exec *e, ExecHandle h) {
  ExecObject *o = execObject(h);
  if (!o) return 0;
  StormDev *sd = (StormDev *)execDevOf(e);
  if (sd) {
    pthread_mutex_lock(&sd->mu);
    materialize_locked(sd, o);
    pthread_mutex_unlock(&sd->mu);
  }
  return 1;
}

int execTextureEnsureUsage(Exec *e, ExecHandle h, uint32_t add_usage) {
  ExecObject *o = execObject(h);
  if (!o) return 0;
  __atomic_fetch_or(&o->usage, add_usage, __ATOMIC_RELAXED);
  return 1;
}

ExecHandle execTextureView(Exec *e, ExecHandle of, uint32_t f, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  ExecObject *p = execObject(of);
  if (!p) return 0;
  // Copy only immutable geometry fields to avoid racing with concurrent materialize_locked() on p->lazy/object.
  ExecObject o;
  memset(&o, 0, sizeof o);
  o.kind = p->kind;
  o.type = p->type;
  o.width = p->width;
  o.height = p->height;
  o.depth = p->depth;
  o.samples = p->samples;
  o.usage = __atomic_load_n(&p->usage, __ATOMIC_RELAXED);
  o.format = f; o.levels = nl; o.slices = ns;
  o.parent = of; o.view = 1; o.base_level = l; o.base_slice = s;
  o.object = NULL; // view does not double-count parent's ledger bytes
  ExecHandle h = execAdd(e, &o);
  if (h) {
    execObject(h)->self_handle = h;
    StormDev *sd = (StormDev *)execDevOf(e);
    if (sd) {
      pthread_mutex_lock(&sd->mu);
      sd->inv.live_handles++;
      if (sd->ledger && !xnLedgerAdd(sd->ledger, (const void *)(uintptr_t)h,
                                     XN_LEDGER_TEX_STORAGE, 0, (uintptr_t)e)) {
        sd->inv.dead_handles++;
      }
      pthread_mutex_unlock(&sd->mu);
    }
  }
  return h;
}

ExecHandle execTextureViewTyped(Exec *e, ExecHandle of, uint32_t f, uint32_t ty, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  ExecHandle h = execTextureView(e, of, f, l, nl, s, ns);
  if (h && ty != ~0u) execObject(h)->type = ty;
  return h;
}

void execStageOwnWrites(Exec *e, int on) { (void)e; (void)on; }
void execTextureGameWrites(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execLevelsStats(Exec *e, ExecLevelsStats *out) { (void)e; memset(out, 0, sizeof *out); }
int execRowChanging(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowSettled(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 1; }
int execRowLate(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowLateBlack(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, int how) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)how; return 0; }
void execRowLateNote(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, uint64_t slot) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)slot; }
int execViewRow(Exec *e, uint32_t row, uint32_t gen, ExecHandle r, ExecHandle w, uint32_t w1, uint32_t w3) {
  if (!execRowTake(e, row)) return 0;
  StormDev *sd = (StormDev *)execDevOf(e);
  if (sd && atomic_exchange_explicit(&sd->fail_next_view_row_after_take, 0, memory_order_acq_rel)) {
    return 0;
  }
  if (sd && row < sd->nrows) {
    pthread_mutex_lock(&sd->mu);
    if ((r && !execObject(r)) || (w && !execObject(w))) {
      sd->inv.dead_handles++;
    }
    // Commit only if the texture, view or parent that is published is not committed yet.
    if (sd->ledger) {
      ExecObject *ro = r ? execObject(r) : NULL;
      ExecObject *wo = w ? execObject(w) : NULL;
      const void *ptrs[4] = {
        r ? (const void *)(uintptr_t)r : NULL,
        (ro && ro->parent) ? (const void *)(uintptr_t)ro->parent : NULL,
        w ? (const void *)(uintptr_t)w : NULL,
        (wo && wo->parent) ? (const void *)(uintptr_t)wo->parent : NULL,
      };
      (void)xnLedgerEnsureCommitted(sd->ledger, ptrs, 4u, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
    }
    if (!sd->rows[row].live) sd->inv.live_rows++;
    sd->rows[row] = (StormRowSlot){
      .live = 1, .gen = gen, .read_h = r, .write_h = w, .last_used_ticket = 0,
    };
    pthread_mutex_unlock(&sd->mu);
  }
  return 1;
}

ExecErr execSamplerRow(Exec *e, uint32_t row, const uint32_t w[4], char why[96]) { return EXEC_OK; }
void execCacheFlush(Exec *e) {}
int execCacheCounters(Exec *e, uint64_t out[7]) { if (out) memset(out, 0, 7 * sizeof *out); return 0; }
void execKernels(Exec *e, const char *src) {}
void execResetScalers(void) {}
void execSetScaleFlags(Exec *e, uint32_t f) {}
void execSetPresentSink(Exec *e, ExecPresentSinkFn s, ExecPresentSizeFn sz, void *c) {}
void execSetPresentPairSink(Exec *e, ExecPresentPairSinkFn s, void *c) {}
int execPassDumpBegin(Exec *e) { return 0; }
int execPassDumpActive(void) { return 0; }
void execPassDumpEnd(Exec *e, ExecPassSnapFn f, void *c) {}
int execPassDumpReadTexture(Exec *e, ExecHandle h, const char *t, ExecPassSnapFn f, void *c) { return 0; }
void execMemStats(Exec *e, ExecBreakdown *o) { if (o) memset(o, 0, sizeof *o); }
void execTripwires(Exec *e, ExecTripwires *o) { if (o) memset(o, 0, sizeof *o); }

static void on_pace_slot_gpu_done_ex(void *ctx, int err) {
  StormPaceSlotFence *pf = (StormPaceSlotFence *)ctx;
  if (!pf || !pf->env) return;
  StormMockEnv *env = pf->env;
  if (err) {
    uint64_t pseq = atomic_load_explicit(&pf->pending_seq, memory_order_acquire);
    if (pseq) gfxFramePacerCancelPresent(&env->pacer, pseq);
    return;
  }
  uint64_t done_seq = __atomic_load_n(&pf->cell, __ATOMIC_ACQUIRE);
  atomic_fetch_add_explicit(&env->exec_frames_completed, 1ull, memory_order_release);
  gfxFramePacerMarkGpuDone(&env->pacer, done_seq);
}

static void on_neg_unpaced_gpu_done(void *ctx) {
  StormPaceSlotFence *pf = (StormPaceSlotFence *)ctx;
  if (!pf || !pf->env) return;
  atomic_fetch_add_explicit(&pf->env->exec_frames_completed, 1ull, memory_order_release);
}

static void record_exec_frame_submitted(StormMockEnv *env) {
  uint64_t sub = atomic_fetch_add_explicit(&env->exec_frames_submitted, 1ull, memory_order_acq_rel) + 1ull;
  uint64_t comp = atomic_load_explicit(&env->exec_frames_completed, memory_order_acquire);
  uint64_t lag = (sub > comp) ? (sub - comp) : 0ull;
  uint64_t cur = atomic_load_explicit(&env->max_exec_frame_lag, memory_order_relaxed);
  while (lag > cur && !atomic_compare_exchange_weak_explicit(
                          &env->max_exec_frame_lag, &cur, lag,
                          memory_order_release, memory_order_relaxed)) {
  }
}

static void *storm_ticker_thr(void *ctx) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  uint64_t rng = (env->cfg.rng_seed ^ 0x71c4e4a55a5a1234ull) | 1ull;
  while (atomic_load_explicit(&env->ticker_run, memory_order_acquire)) {
    if (!env->exec || execIsDead(env->exec)) break;
    stormMockTickCompletions(env, 1u);
    uint32_t base_us = atomic_load_explicit(&env->ticker_interval_us, memory_order_relaxed);
    if (base_us < 100u) base_us = 100u;
    uint32_t jitter_us = (base_us / 2u) + (uint32_t)(rng_next(&rng) % (base_us + 1u));
    struct timespec sl = {
      .tv_sec = (time_t)(jitter_us / 1000000u),
      .tv_nsec = (long)((jitter_us % 1000000u) * 1000u),
    };
    nanosleep(&sl, NULL);
  }
  return NULL;
}

void stormMockStartAsyncTicker(StormMockEnv *env, uint32_t interval_us) {
  if (!env) return;
  pthread_mutex_lock(&env->ticker_mu);
  if (interval_us > 0u) {
    atomic_store_explicit(&env->ticker_interval_us, interval_us, memory_order_relaxed);
  }
  if (env->ticker_refs == 0) {
    atomic_store_explicit(&env->ticker_run, 1, memory_order_release);
    if (pthread_create(&env->ticker_thr, NULL, storm_ticker_thr, env) == 0) {
      env->ticker_refs = 1;
    } else {
      atomic_store_explicit(&env->ticker_run, 0, memory_order_release);
    }
  } else {
    env->ticker_refs++;
  }
  pthread_mutex_unlock(&env->ticker_mu);
}

void stormMockStopAsyncTicker(StormMockEnv *env) {
  if (!env) return;
  pthread_mutex_lock(&env->ticker_mu);
  if (env->ticker_refs > 0) {
    env->ticker_refs--;
    if (env->ticker_refs == 0) {
      atomic_store_explicit(&env->ticker_run, 0, memory_order_release);
      pthread_join(env->ticker_thr, NULL);
    }
  }
  pthread_mutex_unlock(&env->ticker_mu);
}

static void storm_stop_all_tickers(StormMockEnv *env) {
  if (!env) return;
  pthread_mutex_lock(&env->ticker_mu);
  if (env->ticker_refs > 0) {
    env->ticker_refs = 0;
    atomic_store_explicit(&env->ticker_run, 0, memory_order_release);
    pthread_join(env->ticker_thr, NULL);
  }
  pthread_mutex_unlock(&env->ticker_mu);
}

// Environment lifecycle & helpers
static uint64_t on_storm_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  uint64_t t = execConvertSync(env->exec, jobs, n);
  uint64_t ended = execEnded(env->exec);
  return t > ended ? t : ended;
}

StormMockEnv *stormMockCreate(const StormMockConfig *cfg) {
  StormMockEnv *env = calloc(1, sizeof *env);
  if (!env) return NULL;
  env->cfg = *cfg;
  if (!env->cfg.queues) env->cfg.queues = 4;
  if (!env->cfg.view_rows) env->cfg.view_rows = 256;
  if (!env->cfg.sampler_rows) env->cfg.sampler_rows = 256;

  pthread_mutex_init(&env->present_submit_mu, NULL);
  pthread_mutex_init(&env->ticker_mu, NULL);
  atomic_store_explicit(&env->present_count, 0ull, memory_order_relaxed);
  atomic_store_explicit(&env->exec_frames_submitted, 0ull, memory_order_relaxed);
  atomic_store_explicit(&env->exec_frames_completed, 0ull, memory_order_relaxed);
  atomic_store_explicit(&env->max_exec_frame_lag, 0ull, memory_order_relaxed);
  atomic_store_explicit(&env->stopping, 0, memory_order_relaxed);
  atomic_store_explicit(&env->ticker_run, 0, memory_order_relaxed);
  atomic_store_explicit(&env->ticker_interval_us, 300u, memory_order_relaxed);

  // GfxFramePacer is made before execCreate, as in xnative_run.m.
  if (gfxFramePacerInit(&env->pacer, env->cfg.has_window ? 1 : 0) != 0) {
    pthread_mutex_destroy(&env->ticker_mu);
    pthread_mutex_destroy(&env->present_submit_mu);
    free(env);
    return NULL;
  }

  MemErr me = MEM_OK;
  env->mem = memCreate(NULL, &me);
  if (!env->mem) {
    gfxFramePacerDestroy(&env->pacer);
    pthread_mutex_destroy(&env->ticker_mu);
    pthread_mutex_destroy(&env->present_submit_mu);
    free(env);
    return NULL;
  }

  env->tex = texCreate(env->mem);
  if (!env->tex) {
    memDestroy(env->mem);
    gfxFramePacerDestroy(&env->pacer);
    pthread_mutex_destroy(&env->ticker_mu);
    pthread_mutex_destroy(&env->present_submit_mu);
    free(env);
    return NULL;
  }
  texSetGone(env->tex, on_tex_gone, env);

  ExecConfig ec;
  memset(&ec, 0, sizeof ec);
  ec.flags = EXEC_CHECK_FATAL;
  ec.queues = env->cfg.queues;
  ec.view_rows = env->cfg.view_rows;
  ec.sampler_rows = env->cfg.sampler_rows;
  ec.fault = on_exec_fault;
  ec.ended = on_exec_ended;
  ec.mapped = on_exec_mapped;
  ec.presented = on_exec_presented;
  ec.ctx = env;

  ExecErr ee = EXEC_OK;
  uint32_t hwq = env->cfg.hw_queues ? env->cfg.hw_queues : 1u;
  env->exec = execCreate((void *)(uintptr_t)hwq, env->mem, &ec, &ee);
  if (!env->exec || !g_sdev) {
    texDestroy(env->tex);
    memDestroy(env->mem);
    gfxFramePacerDestroy(&env->pacer);
    pthread_mutex_destroy(&env->ticker_mu);
    pthread_mutex_destroy(&env->present_submit_mu);
    free(env);
    return NULL;
  }
  env->sdev = g_sdev;
  env->sdev->tex = env->tex;
  atomic_store_explicit(&env->sdev->env, env, memory_order_release);
  env->sdev->sched = env->cfg.sched;
  env->sdev->max_lag = env->cfg.max_lag;
  env->sdev->rng = env->cfg.rng_seed ? env->cfg.rng_seed : 0x5eed123456789abfull;
  env->sdev->expect_exec_fault = env->cfg.expect_exec_fault;

  for (uint32_t q = 0; q < env->cfg.queues && q < EXEC_MAPS_QUEUE; q++) {
    ExecQueueType qt = (q == 0) ? EXEC_QUEUE_DIRECT : (q == 1) ? EXEC_QUEUE_COMPUTE : EXEC_QUEUE_COPY;
    execSetQueueType(env->exec, q, qt);
  }
  texSetRun(env->tex, on_storm_tex_run, env);
  texSetWaitTicket(env->tex, (void (*)(void *, uint64_t))execWaitTicket, env->exec);

  int fences_ok = 1;
  for (uint32_t i = 0; i < GFX_PACER_RING_CAP; i++) {
    env->pace_fences[i].env = env;
    env->pace_fences[i].cell = 0ull;
    env->pace_fences[i].fence = execFence(env->exec, &env->pace_fences[i].cell);
    if (!env->pace_fences[i].fence) fences_ok = 0;
  }
  env->neg_unpaced_fence.env = env;
  env->neg_unpaced_fence.cell = 0ull;
  env->neg_unpaced_fence.fence = execFence(env->exec, &env->neg_unpaced_fence.cell);
  if (!env->neg_unpaced_fence.fence) fences_ok = 0;
  if (!fences_ok) {
    stormMockDestroy(env);
    return NULL;
  }

  GfxConfig gc;
  memset(&gc, 0, sizeof gc);
  gc.fault = on_gfx_fault;
  gc.set_event = on_gfx_set_event;
  gc.ctx = env;
  gc.queues = env->cfg.queues;
  gc.view_rows = env->cfg.view_rows;
  gc.sampler_rows = env->cfg.sampler_rows;
  gc.timestamp_hz = 1000000000ull;
  gc.lazy_pso = 0;

  HRESULT hr = gfxCreateDevice(env->mem, env->tex, env->exec, &gc, &IID_ID3D12Device2, (void **)&env->dev);
  if (hr != S_OK || !env->dev) {
    stormMockDestroy(env);
    return NULL;
  }
  return env;
}

void stormMockDestroy(StormMockEnv *env) {
  if (!env) return;
  atomic_store_explicit(&env->stopping, 1, memory_order_release);
  gfxFramePacerShutdown(&env->pacer);
  storm_stop_all_tickers(env);
  stormMockDrainCompletions(env);
  if (env->exec && !execIsDead(env->exec)) {
    (void)stormMockWaitIdleTimeoutMs(env, 2000);
  }
  if (env->dev) {
    env->dev->v->Release(env->dev);
    env->dev = NULL;
  }
  for (uint32_t i = 0; i < GFX_PACER_RING_CAP; i++) {
    env->pace_fences[i].fence = NULL; // freed by execDestroy(env->exec)
  }
  env->neg_unpaced_fence.fence = NULL;
  stormMockDrainCompletions(env);
  if (env->tex) {
    texSetRun(env->tex, NULL, NULL);
    texSetWaitTicket(env->tex, NULL, NULL);
  }
  if (env->exec) {
    if (!execIsDead(env->exec)) execDrain(env->exec);
    execDestroy(env->exec);
    env->exec = NULL;
    env->sdev = NULL;
  }
  // and destroyed after execDestroy, when no fence or show2 callback can come any more.
  gfxFramePacerDestroy(&env->pacer);
  pthread_mutex_destroy(&env->ticker_mu);
  pthread_mutex_destroy(&env->present_submit_mu);
  if (env->tex) {
    texDestroy(env->tex);
    env->tex = NULL;
  }
  if (env->mem) {
    memDestroy(env->mem);
    env->mem = NULL;
  }
  free(env);
}

Mem *stormMockMem(StormMockEnv *env) { return env ? env->mem : NULL; }
Tex *stormMockTex(StormMockEnv *env) { return env ? env->tex : NULL; }
Exec *stormMockExec(StormMockEnv *env) { return env ? env->exec : NULL; }
ID3D12Device2 *stormMockDevice(StormMockEnv *env) { return env ? env->dev : NULL; }
GfxFramePacer *stormMockPacer(StormMockEnv *env) { return env ? &env->pacer : NULL; }
void stormMockGetPacerStats(StormMockEnv *env, GfxFramePacerStats *out) {
  if (!out) return;
  if (!env) { memset(out, 0, sizeof *out); return; }
  gfxFramePacerGetStats(&env->pacer, out);
}
uint64_t stormMockMaxExecFrameLag(StormMockEnv *env) {
  return env ? atomic_load_explicit(&env->max_exec_frame_lag, memory_order_acquire) : 0ull;
}

void stormMockGetInvariants(StormMockEnv *env, StormInvariants *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!env || !env->sdev) return;
  pthread_mutex_lock(&env->sdev->mu);
  *out = env->sdev->inv;
  pthread_mutex_unlock(&env->sdev->mu);
  if (env->mem) {
    pthread_mutex_lock(&env->mem->mu);
    out->map_edits_applied = env->mem->map_edits_applied;
    pthread_mutex_unlock(&env->mem->mu);
  }
}

int stormMockAllocVaSlot(StormMockEnv *env, uint32_t pages, int gpu_mapped, uint64_t *out_va) {
  if (!env || !env->mem || !pages || !out_va) return 0;
  uint64_t bytes = (uint64_t)pages * MEM_PAGE;
  uint64_t va = 0;
  if (memReserve(env->mem, 0, bytes, MEM_PAGE, 0, 0, &va) != MEM_OK) return 0;
  if (memCommit(env->mem, va, bytes, MEM_R | MEM_W | MEM_GPU_R, gpu_mapped) != MEM_OK) {
    memRelease(env->mem, va, bytes);
    return 0;
  }
  *out_va = va;
  return 1;
}

void stormMockFreeVaSlot(StormMockEnv *env, uint64_t va, uint32_t pages) {
  if (!env || !env->mem || !va || !pages) return;
  uint64_t bytes = (uint64_t)pages * MEM_PAGE;
  memDecommit(env->mem, va, bytes);
  memRelease(env->mem, va, bytes);
}

void stormMockSetSchedule(StormMockEnv *env, StormScheduleMode sched, uint32_t max_lag) {
  if (!env || !env->sdev) return;
  pthread_mutex_lock(&env->sdev->mu);
  env->sdev->sched = sched;
  env->sdev->max_lag = max_lag;
  pthread_mutex_unlock(&env->sdev->mu);
}

void stormMockTickCompletions(StormMockEnv *env, uint32_t max_to_complete) {
  if (!env || !env->sdev) return;
  complete_pending(env->sdev, max_to_complete);
}

void stormMockDrainCompletions(StormMockEnv *env) {
  if (!env || !env->sdev) return;
  complete_pending(env->sdev, STORM_MAX_PENDING_TICKETS);
}

int stormMockWaitIdleTimeoutMs(StormMockEnv *env, uint32_t timeout_ms) {
  if (!env || !env->exec || !env->sdev) return 0;
  uint64_t deadline = now_ns() + (uint64_t)timeout_ms * 1000000ull;
  for (;;) {
    stormMockDrainCompletions(env);
    if (execIsDead(env->exec)) return 0;
    if (execWaitIdleNoFault(env->exec, 5000000ull)) { // 5 ms slice
      // Ensure any async finish threads have also finished
      pthread_mutex_lock(&env->sdev->mu);
      uint32_t np = env->sdev->npending;
      int af = env->sdev->active_finish;
      pthread_mutex_unlock(&env->sdev->mu);
      if (np == 0 && af == 0) return 1;
    }
    if (now_ns() >= deadline) return 0;
    struct timespec sl = {0, 1000000}; // 1 ms
    nanosleep(&sl, NULL);
  }
}

void stormMockArmFailNextTicket(StormMockEnv *env, int enable) {
  if (!env || !env->sdev) return;
  pthread_mutex_lock(&env->sdev->mu);
  env->sdev->fail_next_ticket = enable ? 1 : 0;
  pthread_mutex_unlock(&env->sdev->mu);
}

uint64_t stormMockCommittedTickets(StormMockEnv *env) {
  if (!env || !env->sdev) return 0;
  pthread_mutex_lock(&env->sdev->mu);
  uint64_t v = env->sdev->inv.tickets_committed;
  pthread_mutex_unlock(&env->sdev->mu);
  return v;
}

uint64_t stormMockCompletedTickets(StormMockEnv *env) {
  if (!env || !env->sdev) return 0;
  pthread_mutex_lock(&env->sdev->mu);
  uint64_t v = env->sdev->inv.tickets_completed;
  pthread_mutex_unlock(&env->sdev->mu);
  return v;
}

int stormMockLastFault(StormMockEnv *env, char out[256]) {
  if (!env || !env->sdev || !out) return 0;
  pthread_mutex_lock(&env->sdev->mu);
  snprintf(out, 256, "%s", env->sdev->last_fault);
  int has = env->sdev->last_fault[0] != '\0';
  pthread_mutex_unlock(&env->sdev->mu);
  return has;
}

void stormMockInjectRowRetireNow(StormMockEnv *env, uint32_t row) {
  if (!env || !env->sdev) return;
  ed_row(env->sdev, row);
}

static int on_storm_demat(void *ctx, uint32_t exec_handle, int flags) {
  StormMockEnv *env = (StormMockEnv *)ctx;
  if (!env || !env->sdev || !exec_handle) return 0;
  ExecObject *o = execObject(exec_handle);
  if (!o || o->kind != EXEC_TEXTURE || o->view) return 0;
  if ((flags & EXEC_DEMAT_REQUIRE_IDLE) &&
      atomic_load_explicit(&o->last_used_ticket, memory_order_acquire) > execEnded(env->exec)) {
    return 0;
  }
  StormDev *d = env->sdev;
  pthread_mutex_lock(&d->mu);
  if (__atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&d->mu);
    return 0;
  }
  uint64_t bytes = (uint64_t)(uintptr_t)o->object;
  o->object = NULL;
  __atomic_store_n(&o->lazy, 1, __ATOMIC_RELEASE);
  if (bytes) {
    record_ledger_sub_locked(d, bytes);
    if (d->ledger && o->self_handle) {
      if (!xnLedgerRemove(d->ledger, (const void *)(uintptr_t)o->self_handle)) {
        d->inv.dead_handles++;
      }
    }
  }
  pthread_mutex_unlock(&d->mu);
  return 1;
}

void stormMockEnableDemat(StormMockEnv *env) {
  if (!env || !env->tex) return;
  texSetDematerialize(env->tex, on_storm_demat, env);
}

void stormMockArmFailNextViewRowAfterTake(StormMockEnv *env, int enable) {
  if (!env || !env->sdev) return;
  atomic_store_explicit(&env->sdev->fail_next_view_row_after_take, enable ? 1 : 0, memory_order_release);
}

void stormMockSetJobsHook(StormMockEnv *env, void (*fn)(void *), void *ctx) {
  if (!env || !env->sdev) return;
  pthread_mutex_lock(&env->sdev->mu);
  env->sdev->jobs_hook = fn;
  env->sdev->jobs_hook_ctx = ctx;
  pthread_mutex_unlock(&env->sdev->mu);
}

int stormMockTouch(StormMockEnv *env, uint64_t va, uint64_t bytes, uint32_t access) {
  if (!env || !env->mem || !bytes) return 0;
  Mem *m = env->mem;
  uint64_t off = 0;
  if (!va_to_off(va, bytes, &off)) return 0;
  uint32_t p0 = (uint32_t)(off / MEM_PAGE);
  uint32_t p1 = (uint32_t)((off + bytes - 1u) / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  MemTouch fn = m->touch;
  void *ctx = m->touch_ctx;
  pthread_mutex_unlock(&m->mu);
  if (!fn) return 1;
  for (uint32_t pg = p0; pg <= p1; pg++) {
    uint32_t phys = memPageAt(m, STORM_GUEST_BASE + (uint64_t)pg * MEM_PAGE);
    if (phys == MEM_NONE) return 0;
    uint64_t p_lo = (uint64_t)pg * MEM_PAGE;
    uint64_t r_lo = off > p_lo ? off - p_lo : 0u;
    uint64_t r_hi = (off + bytes) < (p_lo + MEM_PAGE) ? (off + bytes - p_lo) : MEM_PAGE;
    uint32_t part0 = (uint32_t)(r_lo / 16384u);
    uint32_t part1 = (uint32_t)((r_hi - 1u) / 16384u);
    for (uint32_t part = part0; part <= part1; part++) {
      uint64_t part_va = STORM_GUEST_BASE + p_lo + (uint64_t)part * 16384u;
      tl_touch_va = part_va;
      tl_touch_bytes = 16384u;
      tl_touch_by_hand = 0;
      if (!fn(ctx, phys, part, access)) return 0;
    }
  }
  return 1;
}

// The frame pacer of the game (gfx_front.h, gfx_queue.c), connected to exec.c
HRESULT stormPacerSetInterval(StormMockEnv *env, uint32_t interval_us, uint32_t period, uint32_t flags) {
  if (!env) return E_INVALIDARG;
  char unimpl[256] = "";
  return (HRESULT)gfxFramePacerSetInterval(&env->pacer, interval_us, period, flags, 0, unimpl, sizeof unimpl);
}

HRESULT stormPacerScheduleEvent(StormMockEnv *env, uint32_t event_type, uint32_t offset_us, uint32_t flags) {
  if (!env) return E_INVALIDARG;
  char unimpl[256] = "";
  return (HRESULT)gfxFramePacerScheduleEvent(&env->pacer, event_type, offset_us, 0, 0, flags, unimpl, sizeof unimpl);
}

HRESULT stormPacerWaitEvent(StormMockEnv *env, uint32_t event_type, uint32_t timeout_ms, uint32_t flags,
                            uint64_t *in_out_token, int *out_token_written) {
  if (!env || !env->exec) return E_INVALIDARG;
  if (execIsDead(env->exec) || atomic_load_explicit(&env->stopping, memory_order_acquire)) {
    gfxFramePacerShutdown(&env->pacer);
    if (out_token_written) *out_token_written = 0;
    return E_FAIL;
  }

  // Cap infinite/huge waits to a 2s safety deadline so stalled queues fail closed instead of hanging CI.
  uint32_t eff_timeout = (timeout_ms == GFX_PACER_TIMEOUT_INFINITE || timeout_ms > 2000u) ? 2000u : timeout_ms;
  int need_ticker = 0;
  if (eff_timeout > 0u) {
    GfxFramePacerStats st;
    gfxFramePacerGetStats(&env->pacer, &st);
    if (event_type == GFX_FRAME_EVENT_DISPLAY_FLIP || st.current_in_flight >= GFX_PACER_MAX_IN_FLIGHT) {
      need_ticker = 1;
      stormMockStartAsyncTicker(env, 250u);
    }
  }

  char unimpl[256] = "";
  uint32_t hr = gfxFramePacerWaitEvent(&env->pacer, event_type, eff_timeout, 0, 0, flags,
                                       in_out_token != NULL, in_out_token, out_token_written,
                                       unimpl, sizeof unimpl);
  if (need_ticker) stormMockStopAsyncTicker(env);

  if (execIsDead(env->exec)) return E_FAIL;
  if (timeout_ms == GFX_PACER_TIMEOUT_INFINITE && hr == GFX_PACER_HR_S_FALSE) {
    // Safety deadline hit on an infinite wait -> stalled queue -> fail closed.
    return E_FAIL;
  }
  return (HRESULT)hr;
}

HRESULT stormPacerWaitOrigin(StormMockEnv *env, uint32_t timeout_ms, uint64_t *out_token) {
  uint64_t tok = 0;
  int written = 0;
  HRESULT hr = stormPacerWaitEvent(env, GFX_FRAME_EVENT_ORIGIN, timeout_ms, 0u, &tok, &written);
  if (out_token) *out_token = written ? tok : 0ull;
  return hr;
}

int stormPacerPresent(StormMockEnv *env, uint32_t queue, ExecHandle tex_h, uint64_t token, uint32_t flags) {
  if (!env || !env->exec || execIsDead(env->exec)) return -1;
  int do_not_wait = (flags & GFX_PRESENT_FLAG_DO_NOT_WAIT) != 0u;
  int submit_iter = 0;

  for (;;) {
    if (atomic_load_explicit(&env->stopping, memory_order_acquire) || execIsDead(env->exec)) {
      gfxFramePacerShutdown(&env->pacer);
      return -1;
    }

    int need_ticker = 0;
    if (!do_not_wait) {
      GfxFramePacerStats st;
      gfxFramePacerGetStats(&env->pacer, &st);
      if (st.current_in_flight >= GFX_PACER_MAX_IN_FLIGHT) {
        need_ticker = 1;
        stormMockStartAsyncTicker(env, 250u);
      }
    }

    char unimpl[256] = "";
    uint32_t wflags = (submit_iter == 0) ? flags : (flags & GFX_PRESENT_FLAG_DO_NOT_WAIT);
    uint32_t whr = gfxFramePacerWaitPresentCapacity(&env->pacer, wflags, unimpl, sizeof unimpl);
    if (need_ticker) stormMockStopAsyncTicker(env);

    if (whr == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING) return 0;
    if (whr != GFX_PACER_HR_S_OK) return -1;
    submit_iter++;

    if (do_not_wait) {
      if (pthread_mutex_trylock(&env->present_submit_mu) != 0) {
        gfxFramePacerNoteDoNotWaitDrop(&env->pacer);
        return 0;
      }
    } else {
      pthread_mutex_lock(&env->present_submit_mu);
    }

    if (atomic_load_explicit(&env->stopping, memory_order_acquire) || execIsDead(env->exec)) {
      pthread_mutex_unlock(&env->present_submit_mu);
      gfxFramePacerShutdown(&env->pacer);
      return -1;
    }

    int need_handoff = (env->cfg.has_window && tex_h != 0) ? 1 : 0;
    uint64_t fno_cand = atomic_load_explicit(&env->present_count, memory_order_relaxed) + 1ull;
    uint64_t pace_seq = 0ull;
    uint32_t pace_slot = 0u;
    unimpl[0] = '\0';
    uint32_t thr = gfxFramePacerTryBeginPresent(&env->pacer, token, fno_cand, flags, need_handoff,
                                                &pace_seq, &pace_slot, unimpl, sizeof unimpl);
    if (thr == GFX_PACER_HR_RETRY) {
      pthread_mutex_unlock(&env->present_submit_mu);
      continue;
    }
    if (thr == GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING) {
      pthread_mutex_unlock(&env->present_submit_mu);
      return 0;
    }
    if (thr != GFX_PACER_HR_S_OK) {
      pthread_mutex_unlock(&env->present_submit_mu);
      return -1;
    }

    StormPaceSlotFence *pf = (pace_slot < GFX_PACER_RING_CAP) ? &env->pace_fences[pace_slot] : NULL;
    if (atomic_load_explicit(&env->stopping, memory_order_acquire) ||
        !pf || !pf->fence || execIsDead(env->exec)) {
      gfxFramePacerCancelPresent(&env->pacer, pace_seq);
      gfxFramePacerShutdown(&env->pacer);
      pthread_mutex_unlock(&env->present_submit_mu);
      return -1;
    }

    uint64_t fno = atomic_fetch_add_explicit(&env->present_count, 1ull, memory_order_relaxed) + 1ull;
    record_exec_frame_submitted(env);

    if (need_handoff) {
      uint32_t p2_flags = do_not_wait ? EXEC_PRESENT2_DO_NOT_WAIT : 0u;
      execPresentPlanesEx(env->exec, queue, tex_h, 0, fno, p2_flags);
    } else if (tex_h) {
      int32_t src[4] = {0, 0, 64, 64};
      execPresent(env->exec, queue, tex_h, src, 33333u, token);
    }
    atomic_store_explicit(&pf->pending_seq, pace_seq, memory_order_release);
    execSignal(env->exec, queue, pf->fence, pace_seq);
    execFenceNotifyEx(pf->fence, pace_seq, on_pace_slot_gpu_done_ex, pf);
    pthread_mutex_unlock(&env->present_submit_mu);
    return 1;
  }
}

int stormPacerInjectUnpacedPresent(StormMockEnv *env, uint32_t queue, ExecHandle tex_h, uint64_t token) {
  if (!env || !env->exec || execIsDead(env->exec) || !env->neg_unpaced_fence.fence) return -1;
  pthread_mutex_lock(&env->present_submit_mu);
  if (execIsDead(env->exec)) {
    pthread_mutex_unlock(&env->present_submit_mu);
    return -1;
  }
  uint64_t fno = atomic_fetch_add_explicit(&env->present_count, 1ull, memory_order_relaxed) + 1ull;
  record_exec_frame_submitted(env);
  if (tex_h) {
    int32_t src[4] = {0, 0, 64, 64};
    execPresent(env->exec, queue, tex_h, src, 33333u, token);
  }
  execSignal(env->exec, queue, env->neg_unpaced_fence.fence, fno);
  execFenceNotify(env->neg_unpaced_fence.fence, fno, on_neg_unpaced_gpu_done, &env->neg_unpaced_fence);
  pthread_mutex_unlock(&env->present_submit_mu);
  return 1;
}

void stormPacerInjectTokenInflation(StormMockEnv *env) {
  if (!env || !atomic_load_explicit(&env->pacer.initialized, memory_order_acquire)) return;
  pthread_mutex_lock(&env->pacer.mu);
  env->pacer.pending_token = 0ull;
  pthread_mutex_unlock(&env->pacer.mu);
}

// AS_CHECK (src/exec/exec_as_check.inc) is off here: gfx_queue.c only names these.
uint32_t g_xn_as_check;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n) { (void)j; (void)n; }
