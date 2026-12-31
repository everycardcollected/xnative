// How ExecuteCommandLists waits for pipelines that are not built yet, and who builds what when. The real src/gfx/*.c, exec.c, exec_check.c and
// xn_prof.c with mocks for mem, tex, the shader compiler and the device, CPU only. (a) A pipeline that is not ready holds ExecuteCommandLists before
// texActivate, texSync and execSubmit; the finished compile wakes it. (b) It holds no lock while it waits: another thread makes a pipeline and
// submits on another queue. (c) A pipeline that is waited for goes ahead of the queued background compiles. (d) A failed compile refuses the whole
// submission, counts and calls gfxFault. (e) exec.c refuses pipeline==0 and dead handles with execFault. (f) --neg: the checks of the order must fail
// when a broken gate is played.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "gfx.h"
#include "gfx_internal.h"
#include <dirent.h>
#include "xn_prof.h"
#include "gfx_front.h"
int gfxNativeBindEnabled(void);   // gfx_native_bind.h; its access2.h clashes with the mocks below
#include "exec_dev.h"
#include "fssm_reflect.h"
#include "gpuc_build_id.h"
#include "exec_rt_prebuild.h"
#include "xn_rt_shaders.h"
#include "xn_heavy_on.h"
static XnHwRtMode g_test_hw_rt = XN_HW_RT_OFF;
XnHwRtMode xnHwRtMode(void) { return g_test_hw_rt; }   // over gfx_pso.c's weak one

static unsigned g_checks = 0;
static unsigned g_fails  = 0;

#define CHECK(cond, ...) do { \
  g_checks++; \
  if (!(cond)) { \
    g_fails++; \
    fprintf(stderr, "FAIL [%s:%d]: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); \
  } \
} while (0)

// Synthetic DXBC + XBCH + FSSM shader builder + controllable mock shaderCompile

enum { TEST_SHADER_MAGIC = 0x54534844u }; // 'TSHD'

typedef struct {
  uint32_t magic;
  uint32_t id;
  uint32_t stage;   // ShaderStage
  uint32_t pad;
} TestShaderTag;

static void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

// A small valid DXBC container: an XBCH kind-3 part, which passes fssm_reflect_parse, and a "TSHD" part with the TestShaderTag for our mock
// shaderCompile.
static uint8_t *make_fssm_shader(uint32_t id, ShaderStage stage, size_t *out_len) {
  uint32_t fssm_stage_id = 0;
  switch (stage) {
    case SHADER_STAGE_COMPUTE: fssm_stage_id = 0x20306u; break;
    case SHADER_STAGE_VERTEX:  fssm_stage_id = 0x20004u; break;
    case SHADER_STAGE_PIXEL:   fssm_stage_id = 0x20105u; break;
    case SHADER_STAGE_MESH:    fssm_stage_id = 0x20607u; break;
    default: return NULL;
  }

  // Inflated FSSM with space for the real register layout
  uint8_t fssm[0x400];
  memset(fssm, 0, sizeof fssm);
  memcpy(fssm, "FSSM", 4);
  wr_u64(fssm + 8, sizeof(fssm) - 0x10u);
  uint8_t *payload = fssm + 0x10u;
  uint64_t stage_start = 0xb0u;
  wr_u64(payload + 0x08u, stage_start);
  uint8_t *h   = fssm + stage_start;
  uint8_t *rec = payload + stage_start;
  wr_u64(rec + 0x00u, 0x380u); // code_rel
  wr_u64(rec + 0x08u, 0x10u);  // code_sz = 16 bytes
  wr_u32(h + 0x50u, fssm_stage_id);
  wr_u32(h + 0x24u, 0u);       // user_words = 0
  wr_u32(rec + 0x38u, 0u);     // lcnt = 0
  // A real nop / nop / nop / endpgm. Both stages are tried with a store, an atomic, an image store, an unknown opcode, and LDS atomics against GDS /
  // GWS / ordered_count.
  uint32_t op = id == 123 ? 0xe0700000u : id == 125 ? 0xe0c80000u :
                id == 126 ? 0xf0200100u : id == 127 ? 0xffffffffu :
                id == 128 ? 0xd8800000u : /* ds_add_rtn_u32, gds=0 (threadgroup-local LDS) */
                id == 129 ? 0xd8020000u : /* ds_add_u32, gds=1 (global GDS) */
                id == 130 ? 0xd8740000u : /* ds_gws_barrier, gds=0 (global GWS) */
                id == 131 ? 0xd8fc0000u : /* ds_ordered_count, gds=0 (GDS-backed counter) */
                id == 148 ? 0xf19c0001u : /* image_bvh64_intersect_ray (E_MIMG op 231, inline RT) */
                id == 149 ? 0xf0000001u : /* image_msaa_load (E_MIMG op 128, read-only) */
                id == 150 ? 0xf0280100u : /* image_store_pck (E_MIMG op 10, scene PS UAV) */
                id == 164 ? 0xbe842104u : /* s_swappc_b64 (SOP1 op 33: VS fetch shader) */
                0xbf800000u;
  if (id == 162) {
    /* Trailing inline constant pool after s_endpgm (as in the game's G-buffer shaders):
       pc=0: s_nop; pc=1: s_endpgm; pc=2..3: undecodable const pool words (0x00000020, 0x3e633333). */
    wr_u32(payload + 0x380u, 0xbf800000u);
    wr_u32(payload + 0x384u, 0xbf810000u);
    wr_u32(payload + 0x388u, 0x00000020u);
    wr_u32(payload + 0x38cu, 0x3e633333u);
  } else if (id == 163) {
    /* Adversarial mid-instruction branch: pc=0 s_cbranch_scc0 +1 -> target pc=2 (interior word of 2-word s_load at pc=1). */
    wr_u32(payload + 0x380u, 0xbf840001u);
    wr_u32(payload + 0x384u, 0xf4080104u);
    wr_u32(payload + 0x388u, 0xfa000000u);
    wr_u32(payload + 0x38cu, 0xbf810000u);
  } else {
    wr_u32(payload + 0x380u, op);
    wr_u32(payload + 0x384u, (op == 0xbf800000u || op == 0xbe842104u) ? 0xbf800000u : 0u);
    wr_u32(payload + 0x388u, 0xbf800000u | id);
    wr_u32(payload + 0x38cu, id == 151 ? 0xbf9e0000u : 0xbf810000u); /* 151: s_endpgm_ordered_ps_done */
  }

  uLongf comp_cap = compressBound(sizeof fssm);
  uint8_t *comp = malloc(comp_cap);
  if (!comp) abort();
  int zrc = compress2(comp, &comp_cap, fssm, sizeof fssm, Z_BEST_SPEED);
  if (zrc != Z_OK) abort();

  // Part 0: "SHDR" containing XBCH header (24B) + comp
  uint32_t p0_sz = 24u + (uint32_t)comp_cap;
  // Part 1: "TSHD" containing TestShaderTag (16B)
  uint32_t p1_sz = (uint32_t)sizeof(TestShaderTag);
  uint32_t hdr_sz = 32u + 8u; // DXBC header + 2 part offsets
  uint32_t p0_off = hdr_sz;
  uint32_t p1_off = p0_off + 8u + p0_sz;
  uint32_t total  = p1_off + 8u + p1_sz;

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
  TestShaderTag tag = {TEST_SHADER_MAGIC, id, (uint32_t)stage, 0};
  memcpy(buf + p1_off + 8u, &tag, sizeof tag);

  *out_len = total;
  return buf;
}

static int parse_test_tag(const uint8_t *g, size_t n, TestShaderTag *out) {
  if (!g || n < 40u || memcmp(g, "DXBC", 4) != 0) return 0;
  uint32_t parts = 0;
  memcpy(&parts, g + 28u, 4);
  for (uint32_t i = 0; i < parts && 32u + 4u * i + 4u <= n; i++) {
    uint32_t off = 0, sz = 0;
    memcpy(&off, g + 32u + 4u * i, 4);
    if ((size_t)off + 8u > n) continue;
    memcpy(&sz, g + off + 4u, 4);
    if (memcmp(g + off, "TSHD", 4) == 0 && sz == sizeof(TestShaderTag) && (size_t)off + 8u + sz <= n) {
      memcpy(out, g + off + 8u, sizeof *out);
      return out->magic == TEST_SHADER_MAGIC;
    }
  }
  return 0;
}

// Per-shader-ID compile control table (mutex + condvar, zero sleep synchronization)
enum { MAX_TEST_SHADERS = 200 };
typedef struct {
  int hold;            // if 1, shaderCompile blocks on cv until hold becomes 0
  int hold_rect;       // if 1, shaderCompile blocks on cv only when SHADER_OPT_RECT is set
  int fail;            // if 1, shaderCompile returns deterministic SHADER_REFUSED
  int fail_host_limit; // if 1, shaderCompile returns SHADER_REFUSED with "host-limit:" prefix; if 2, prefixed "0x0040 ds_read_b128: host-limit: ..."
  int transient_rem;   // remaining transient compiler-service failures (XPC interrupted)
  int emit_msc_abi;    // If 1, shaderCompile emits a non-NULL dummy msc_abi so need_class=1
  int started;         // set to 1 once shaderCompile enters
  int finished;        // set to 1 once shaderCompile is about to return
  int rect_started;    // set to 1 once a SHADER_OPT_RECT compile enters
  int rect_finished;   // set to 1 once a SHADER_OPT_RECT compile finishes
  uint32_t attempts;   // total shaderCompile calls for this shader id
  uint64_t start_seq;  // monotonic global event sequence when compile started
  uint64_t done_seq;   // monotonic global event sequence when compile finished
  uint64_t rect_done_seq; // sequence when SHADER_OPT_RECT compile finished
  int qos_cls, qos_rel;   // the QoS that the thread in shaderCompile had asked for (last attempt)
} ShaderCtrl;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  ShaderCtrl sh[MAX_TEST_SHADERS];
  uint64_t seq;
  uint32_t finish_order[MAX_TEST_SHADERS];
  uint32_t nfinished;
} MockCompiler;

static MockCompiler g_comp = {
  .mu = PTHREAD_MUTEX_INITIALIZER,
  .cv = PTHREAD_COND_INITIALIZER,
};

static uint64_t next_seq(void) {
  pthread_mutex_lock(&g_comp.mu);
  uint64_t s = ++g_comp.seq;
  pthread_mutex_unlock(&g_comp.mu);
  return s;
}

static void comp_reset(void) {
  pthread_mutex_lock(&g_comp.mu);
  memset(g_comp.sh, 0, sizeof g_comp.sh);
  g_comp.seq = 0;
  g_comp.nfinished = 0;
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_hold(uint32_t id, int hold) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) {
    g_comp.sh[id].hold = hold;
    pthread_cond_broadcast(&g_comp.cv);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_hold_rect(uint32_t id, int hold_rect) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) {
    g_comp.sh[id].hold_rect = hold_rect;
    pthread_cond_broadcast(&g_comp.cv);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_fail(uint32_t id, int fail) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) g_comp.sh[id].fail = fail;
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_fail_host_limit(uint32_t id, int fail_hl) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) g_comp.sh[id].fail_host_limit = fail_hl;
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_transient(uint32_t id, int count) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) g_comp.sh[id].transient_rem = count;
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_set_msc_abi(uint32_t id, int on) {
  pthread_mutex_lock(&g_comp.mu);
  if (id < MAX_TEST_SHADERS) g_comp.sh[id].emit_msc_abi = on ? 1 : 0;
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_wait_started(uint32_t id) {
  pthread_mutex_lock(&g_comp.mu);
  while (id < MAX_TEST_SHADERS && !g_comp.sh[id].started) {
    pthread_cond_wait(&g_comp.cv, &g_comp.mu);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_wait_rect_started(uint32_t id) {
  pthread_mutex_lock(&g_comp.mu);
  while (id < MAX_TEST_SHADERS && !g_comp.sh[id].rect_started) {
    pthread_cond_wait(&g_comp.cv, &g_comp.mu);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_wait_n_started(uint32_t first_id, uint32_t count) {
  pthread_mutex_lock(&g_comp.mu);
  for (;;) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < count; i++) {
      if (first_id + i < MAX_TEST_SHADERS && g_comp.sh[first_id + i].started) s++;
    }
    if (s >= count) break;
    pthread_cond_wait(&g_comp.cv, &g_comp.mu);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

static void comp_wait_n_finished(uint32_t first_id, uint32_t count) {
  pthread_mutex_lock(&g_comp.mu);
  for (;;) {
    uint32_t f = 0;
    for (uint32_t i = 0; i < count; i++) {
      if (first_id + i < MAX_TEST_SHADERS && g_comp.sh[first_id + i].finished) f++;
    }
    if (f >= count) break;
    pthread_cond_wait(&g_comp.cv, &g_comp.mu);
  }
  pthread_mutex_unlock(&g_comp.mu);
}

// Save the real registry callback so the test can simulate an encoder miss.
static _Atomic(ExecNbFallbackFn) mock_fallback;
void execSetNativeBindHooks(Exec *e, ExecNbFallbackFn fb_fn, ExecNbSpecReqFn spec_fn, void *ud) {
  (void)e; (void)spec_fn; (void)ud;
  atomic_store(&mock_fallback, fb_fn);
}
void execInstallSpecializedPipe(Exec *e, ExecHandle base_pipe, ExecHandle spec_pipe, const void *proof_pair) { (void)e; (void)base_pipe; (void)spec_pipe; (void)proof_pair; }
static _Atomic uint32_t mock_fallback_base;   // the last normal pipeline that got its general form
void execInstallFallbackPipe(Exec *e, ExecHandle base_pipe, ExecHandle fallback_pipe) { (void)e; (void)fallback_pipe; atomic_store(&mock_fallback_base, base_pipe); }
unsigned execPackClassSpecKeepMask(Exec *e, ExecHandle base, int is_compute) { (void)e; (void)base; (void)is_compute; return 0u; }
ShaderErr shaderCompileBound(const uint8_t *guest_bytes, size_t guest_len, const ShaderCompileOpts *opts, const void *variant_proof, ShaderOutput *out) {
  (void)variant_proof;
  return shaderCompile(guest_bytes, guest_len, opts, out);
}
void gpuc2VariantProofDigest(const void *p, const void *vp, uint8_t out_sha256[32]) {
  (void)p; (void)vp;
  if (out_sha256) memset(out_sha256, 0, 32);
}

ShaderErr shaderCompile(const uint8_t *g, size_t n, const ShaderCompileOpts *opt, ShaderOutput *o) {
  memset(o, 0, sizeof *o);
  TestShaderTag tag;
  if (!g && !n && opt && (opt->flags & SHADER_OPT_STIPPLE)) {
    // A depth-only guest pipeline gets a synthetic coverage fragment.
    o->reflect.stage = SHADER_STAGE_PIXEL;
    o->reflect.simd_width = 32;
    o->ir_len = 32;
    o->ir_bytes = calloc(1, o->ir_len);
    if (!o->ir_bytes) abort();
    return SHADER_OK;
  }
  if (!parse_test_tag(g, n, &tag) || tag.id >= MAX_TEST_SHADERS) {
    snprintf(o->why, sizeof o->why, "unknown test shader");
    return SHADER_BAD_INPUT;
  }
  int is_rect = opt && ((opt->flags & SHADER_OPT_RECT) != 0);
  qos_class_t qc = QOS_CLASS_UNSPECIFIED;
  int qrel = 0;
  (void)pthread_get_qos_class_np(pthread_self(), &qc, &qrel);
  pthread_mutex_lock(&g_comp.mu);
  ShaderCtrl *sc = &g_comp.sh[tag.id];
  sc->attempts++;
  sc->qos_cls = (int)qc;
  sc->qos_rel = qrel;
  sc->started = 1;
  sc->start_seq = ++g_comp.seq;
  if (is_rect) sc->rect_started = 1;
  pthread_cond_broadcast(&g_comp.cv);
  while (sc->hold || (is_rect && sc->hold_rect)) {
    pthread_cond_wait(&g_comp.cv, &g_comp.mu);
  }
  int transient_fail = 0;
  if (sc->transient_rem > 0) {
    sc->transient_rem--;
    transient_fail = 1;
  }
  int should_fail = sc->fail;
  int should_fail_hl = sc->fail_host_limit;
  int want_msc_abi = sc->emit_msc_abi;
  sc->finished = 1;
  sc->done_seq = ++g_comp.seq;
  if (is_rect) { sc->rect_finished = 1; sc->rect_done_seq = sc->done_seq; }
  if (g_comp.nfinished < MAX_TEST_SHADERS) g_comp.finish_order[g_comp.nfinished++] = tag.id;
  pthread_cond_broadcast(&g_comp.cv);
  pthread_mutex_unlock(&g_comp.mu);

  if (transient_fail) {
    snprintf(o->why, sizeof o->why, "XPC connection to MTLCompilerService interrupted");
    return SHADER_REFUSED;
  }
  if (should_fail_hl == 1) {
    snprintf(o->why, sizeof o->why, "host-limit: simulated metal limit for shader %u", tag.id);
    return SHADER_REFUSED;
  }
  if (should_fail_hl == 2) {
    snprintf(o->why, sizeof o->why, "0x0040 ds_read_b128: host-limit: simulated LDS limit for shader %u", tag.id);
    return SHADER_REFUSED;
  }
  if (should_fail) {
    snprintf(o->why, sizeof o->why, "injected compile failure for shader %u", tag.id);
    return SHADER_REFUSED;
  }
  o->reflect.stage = (ShaderStage)tag.stage;
  o->reflect.simd_width = 32;
  if (tag.stage == SHADER_STAGE_COMPUTE || tag.stage == SHADER_STAGE_MESH) {
    o->reflect.group[0] = 32; o->reflect.group[1] = 1; o->reflect.group[2] = 1;
    o->reflect.guest_group[0] = 32; o->reflect.guest_group[1] = 1; o->reflect.guest_group[2] = 1;
  }
  o->reflect.user_words = 0;
  o->ir_len = 32;
  o->ir_bytes = calloc(1, 32);
  if (!o->ir_bytes) abort();
  snprintf((char *)o->ir_bytes, 32, "mock_ir_%u_%u_%d", tag.id, tag.stage, is_rect);
  if (want_msc_abi) {
    o->msc_abi = calloc(1, 64);
    if (!o->msc_abi) abort();
    o->msc_abi_bytes = 64;
  }
  return SHADER_OK;
}
void shaderFree(ShaderOutput *o) {
  free(o->ir_bytes); o->ir_bytes = NULL;
  free(o->msc_abi); o->msc_abi = NULL; o->msc_abi_bytes = 0;
}

// A mock mem for many threads (guest VA in [MEM_LO, MEM_LO + ARENA_BYTES), an ordinary calloc buffer).

enum { MOCK_ARENA_PAGES = 512 }; // 32 MiB of 64 KiB pages
#define MOCK_GUEST_BASE  (MEM_LO + (1ull << 30))
#define MOCK_ARENA_BYTES ((uint64_t)MOCK_ARENA_PAGES * MEM_PAGE)

struct Mem {
  pthread_mutex_t mu;
  uint8_t *backing;
  uint8_t page_state[MOCK_ARENA_PAGES]; // 0=free, 1=reserved, 2=committed
  uint64_t committed_ticket;
  uint64_t frontier;
  uint8_t ended_ring[EXEC_FLIGHT];
  uint64_t map_calls;
  uint64_t last_map_seq;
};

static struct Mem g_mem;

static int va_to_off(uint64_t va, uint64_t bytes, uint64_t *off) {
  if (va < MOCK_GUEST_BASE || va - MOCK_GUEST_BASE > MOCK_ARENA_BYTES) return 0;
  uint64_t d = va - MOCK_GUEST_BASE;
  if (bytes > MOCK_ARENA_BYTES - d) return 0;
  *off = d;
  return 1;
}

Mem *memCreate(void *device, MemErr *why) {
  pthread_mutex_init(&g_mem.mu, NULL);
  g_mem.backing = calloc(1, MOCK_ARENA_BYTES);
  memset(g_mem.page_state, 0, sizeof g_mem.page_state);
  g_mem.committed_ticket = 0;
  g_mem.frontier = 0;
  g_mem.map_calls = 0;
  g_mem.last_map_seq = 0;
  memset(g_mem.ended_ring, 0, sizeof g_mem.ended_ring);
  if (why) *why = g_mem.backing ? MEM_OK : MEM_FULL;
  return g_mem.backing ? &g_mem : NULL;
}
void memDestroy(Mem *m) {
  if (!m) return;
  free(m->backing);
  m->backing = NULL;
  pthread_mutex_destroy(&m->mu);
}
MemErr memReserve(Mem *m, uint64_t va, uint64_t n, uint64_t align, uint64_t lo, uint64_t hi, uint64_t *out) {
  if (!n || (n % MEM_PAGE) != 0) return MEM_ALIGN;
  uint32_t need = (uint32_t)(n / MEM_PAGE);
  pthread_mutex_lock(&m->mu);
  uint32_t run = 0;
  for (uint32_t i = 0; i < MOCK_ARENA_PAGES; i++) {
    run = m->page_state[i] == 0 ? run + 1 : 0;
    if (run == need) {
      uint32_t first = i + 1 - need;
      memset(m->page_state + first, 1, need);
      *out = MOCK_GUEST_BASE + (uint64_t)first * MEM_PAGE;
      pthread_mutex_unlock(&m->mu);
      return MEM_OK;
    }
  }
  pthread_mutex_unlock(&m->mu);
  return MEM_FULL;
}
MemErr memRelease(Mem *m, uint64_t va, uint64_t n) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off)) return MEM_RANGE;
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + off / MEM_PAGE, 0, (size_t)(n / MEM_PAGE));
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memCommit(Mem *m, uint64_t va, uint64_t n, uint32_t rights, int gpu) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off)) return MEM_RANGE;
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + off / MEM_PAGE, 2, (size_t)(n / MEM_PAGE));
  memset(m->backing + off, 0, (size_t)n);
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memDecommit(Mem *m, uint64_t va, uint64_t n) {
  uint64_t off = 0;
  if (!va_to_off(va, n, &off)) return MEM_RANGE;
  pthread_mutex_lock(&m->mu);
  memset(m->page_state + off / MEM_PAGE, 1, (size_t)(n / MEM_PAGE));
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
uint32_t memGpuRangeRbAlias(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)va; (void)bytes; return 0; }  // no aliases in this mock
uint32_t memGpuPageAt(Mem *m, uint64_t va) { return memPageAt(m, va); }
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  uint64_t off = 0;
  return va_to_off(va, bytes, &off) ? va : 0;
}
const void *memPagePin(Mem *m, uint32_t page) {
  if (page >= MOCK_ARENA_PAGES) return NULL;
  return m->backing + (uint64_t)page * MEM_PAGE;
}
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) {}
MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  uint64_t sq = next_seq();
  pthread_mutex_lock(&m->mu);
  m->map_calls++;
  m->last_map_seq = sq;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)hw0;
  return memGpuSubmit(m, queue, ticket, barrier);
}
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  pthread_mutex_lock(&m->mu);
  m->committed_ticket = ticket;
  if (barrier) *barrier = 0;
  pthread_mutex_unlock(&m->mu);
  return MEM_OK;
}
void memGpuEnded(Mem *m, uint64_t ticket, int failed) {
  pthread_mutex_lock(&m->mu);
  m->ended_ring[ticket % EXEC_FLIGHT] = 1;
  while (m->frontier < m->committed_ticket && m->ended_ring[(m->frontier + 1) % EXEC_FLIGHT]) {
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
int gpuc2Corners(void) { return 0; }   // XNATIVE_CORNERS stays off in this mock
int shaderReadsCorners(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
int memHasPendingPromote(const Mem *m) { (void)m; return 0; }
int memHasPendingDecoupleOps(const Mem *m) { (void)m; return 0; }
MemErr memProtect(Mem *m, uint64_t va, uint64_t n, uint32_t r, uint32_t *old) {
  if (old) *old = r;
  return MEM_OK;
}
void memQuery(Mem *m, uint64_t va, MemInfo *o) {
  memset(o, 0, sizeof *o);
  uint64_t off = 0;
  if (!va_to_off(va, 1, &off)) return;
  pthread_mutex_lock(&m->mu);
  uint32_t pg = (uint32_t)(off / MEM_PAGE);
  o->base = MOCK_GUEST_BASE + (uint64_t)pg * MEM_PAGE;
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

// Thread-safe CPU-only mock Tex (records texActivate & texSync event sequences)

enum { MOCK_NTEX = 128 };
typedef struct { int live, dirty; uint64_t va; uint32_t h, s; } MockTexRec;
struct Tex {
  pthread_mutex_t mu;
  MockTexRec t[MOCK_NTEX];
  void (*gone)(void *, uint32_t, uint32_t, uint64_t);
  void *ctx;
  uint64_t activate_calls;
  uint64_t first_activate_seq;
  uint64_t last_activate_seq;
  uint64_t sync_calls;
  uint64_t first_sync_seq;
  uint64_t last_sync_seq;
};
static struct Tex g_tex;

static void tex_reset_counters(void) {
  pthread_mutex_lock(&g_tex.mu);
  g_tex.activate_calls = 0;
  g_tex.first_activate_seq = 0;
  g_tex.last_activate_seq = 0;
  g_tex.sync_calls = 0;
  g_tex.first_sync_seq = 0;
  g_tex.last_sync_seq = 0;
  pthread_mutex_unlock(&g_tex.mu);
}

Tex *texCreate(Mem *m) {
  memset(&g_tex, 0, sizeof g_tex);
  pthread_mutex_init(&g_tex.mu, NULL);
  return &g_tex;
}
void texDestroy(Tex *t) { if (t) pthread_mutex_destroy(&t->mu); }
TexErr texFormat(uint32_t f, TexFormat *o, char why[96]) {
  memset(o, 0, sizeof *o);
  if (f == 115) { *o = (TexFormat){42, 0, 0, 2, 1, 1, 4, 0, 0, 1, 0}; return TEX_OK; }
  if (f == 24 || f == 26) { *o = (TexFormat){f == 24 ? 90u : 92u, 53, 0, 4, 1, 1, 4, 0, 0, 1, 0}; return TEX_OK; }
  if (f == 28 || f == 87) { *o = (TexFormat){70, 73, 0, 4, 1, 1, 4, 0, 0, 1, 0}; return TEX_OK; }
  if (f == 41 || f == 42) { *o = (TexFormat){55, 53, 0, 4, 1, 1, 1, 0, 0, 1, 0}; return TEX_OK; }
  if (f == 45 || f == 20)  { *o = (TexFormat){260, 0, 0, 8, 1, 1, 1, 1, 1, 2, 0}; return TEX_OK; }
  if (f == 40)            { *o = (TexFormat){252, 0, 0, 4, 1, 1, 1, 1, 0, 1, 0}; return TEX_OK; }
  if (f == 55)            { *o = (TexFormat){250, 0, 0, 2, 1, 1, 1, 1, 0, 1, 0}; return TEX_OK; }
  if (why) snprintf(why, 96, "unsupported mock format %u", f);
  return TEX_REFUSED;
}
TexErr texClearWords(uint32_t f, const uint32_t v[4], uint32_t w[4], char why[96]) { memcpy(w, v, 16); return TEX_OK; }
TexErr texClearBits(uint32_t f, const uint32_t v[4], uint32_t w[4], char why[96]) { memcpy(w, v, 16); return TEX_OK; }
// gfx_resource.c calls it only for the trace recorder, off here: no mips to record.
TexErr texSub(const TexDesc *d, const TexLayout *l, uint32_t plane, uint32_t sub, TexSub *out) { (void)d; (void)l; (void)plane; (void)sub; (void)out; return TEX_REFUSED; }
TexErr texLayout(const TexDesc *d, TexLayout *o, char why[96]) {
  TexFormat f;
  memset(o, 0, sizeof *o);
  if (texFormat(d->format, &f, why) != TEX_OK) return TEX_REFUSED;
  o->bytes = MEM_PAGE;
  o->align = MEM_PAGE;
  o->nsub = d->levels * d->slices;
  o->plane_count = f.planes;
  o->block_bytes = f.bytes;
  return TEX_OK;
}
TexErr texAdd(Tex *t, const TexDesc *d, uint64_t va, uint32_t h, uint32_t s, int w, TexId *out) {
  pthread_mutex_lock(&t->mu);
  for (uint32_t i = 0; i < MOCK_NTEX; i++) {
    if (!t->t[i].live) {
      t->t[i] = (MockTexRec){1, 1, va, h, s};
      *out = i;
      pthread_mutex_unlock(&t->mu);
      return TEX_OK;
    }
  }
  pthread_mutex_unlock(&t->mu);
  return TEX_E_FULL;
}
void texRemove(Tex *t, TexId i, uint64_t after) {
  void (*g)(void *, uint32_t, uint32_t, uint64_t) = NULL;
  void *ctx = NULL;
  uint32_t h = 0, s = 0;
  pthread_mutex_lock(&t->mu);
  if (i < MOCK_NTEX && t->t[i].live) {
    t->t[i].live = 0; h = t->t[i].h; s = t->t[i].s; g = t->gone; ctx = t->ctx;
  }
  pthread_mutex_unlock(&t->mu);
  if (g) g(ctx, h, s, after);
}
TexErr texJoin(Tex *t, const TexDesc *d, uint64_t va, int wr, TexId *out, uint32_t *h, uint32_t *st) { return TEX_E_DESC; }
TexErr texAddOrJoin(Tex *t, const TexDesc *d, uint64_t va, uint32_t *io_h, uint32_t *io_s, int wr, TexId *out) {
  return texAdd(t, d, va, io_h ? *io_h : 0, io_s ? *io_s : 0, wr, out);
}
void texInvalidateRawRange(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; }
void texRawWrote(Tex *t, const TexRawWrite *w, int held) { (void)t; (void)w; (void)held; }
int texSurfaceNewer(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; return 0; }
uint32_t texRawUploads(Tex *t, uint64_t va, uint64_t bytes, int how, const struct XnCohWrote *drawn, uint32_t ndrawn, GpuConvertJob *out, uint32_t max) { (void)t; (void)va; (void)bytes; (void)how; (void)drawn; (void)ndrawn; (void)out; (void)max; return 0; }
uint32_t texExportGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max) {
  (void)t; (void)va; (void)bytes; (void)out; (void)max; return 0;
}
uint32_t texSnapshotGpuRawRange(Tex *t, uint64_t va, uint64_t bytes, struct XnCohRawCommitItem *out, uint32_t max) {
  (void)t; (void)va; (void)bytes; (void)out; (void)max; return 0;
}
void texCommitGpuRawItems(Tex *t, const struct XnCohRawCommitItem *items, uint32_t nitems) {
  (void)t; (void)items; (void)nitems;
}
void texCommitGpuRawRange(Tex *t, uint64_t va, uint64_t bytes) { (void)t; (void)va; (void)bytes; }
void texRecordGpuRawExportJobs(Tex *t, uint64_t count, uint64_t bytes) { (void)t; (void)count; (void)bytes; }
int texHasMappedCpu(Tex *t, TexId id) { (void)t; (void)id; return 0; }
uint32_t texJobsRange(Tex *t, TexId id, uint64_t lo, uint64_t hi, int to_title, GpuConvertJob *out, uint32_t max) {
  (void)t; (void)id; (void)lo; (void)hi; (void)to_title; (void)out; (void)max; return 0;
}
void texRetire(Tex *t, uint64_t va, uint64_t bytes) {}
void texSetGone(Tex *t, void (*g)(void *, uint32_t, uint32_t, uint64_t), void *ctx) {
  pthread_mutex_lock(&t->mu); t->gone = g; t->ctx = ctx; pthread_mutex_unlock(&t->mu);
}
uint32_t texSync(Tex *t, GpuConvertJob *j, uint32_t max) {
  uint64_t sq = next_seq();
  pthread_mutex_lock(&t->mu);
  t->sync_calls++;
  if (!t->first_sync_seq) t->first_sync_seq = sq;
  t->last_sync_seq = sq;
  uint32_t n = 0;
  for (uint32_t i = 0; i < MOCK_NTEX && n < max; i++) {
    if (t->t[i].live && t->t[i].dirty) {
      t->t[i].dirty = 0;
      memset(&j[n], 0, sizeof j[n]);
      j[n].texture = t->t[i].h;
      j[n].va = t->t[i].va;
      j[n].bytes = 4;
      n++;
    }
  }
  pthread_mutex_unlock(&t->mu);
  return n;
}
void texHanded(Tex *t) {}
uint32_t texEnded(Tex *t, uint64_t ticket, GpuConvertJob *j, uint32_t max) { return 0; }
uint32_t texEndedEmit(Tex *t, uint64_t ticket, void (*emit)(void *, const ExecConvert *, uint32_t), void *ctx) {
  (void)t; (void)ticket; (void)emit; (void)ctx; return 0;
}
void texSetWaitTicket(Tex *t, void (*wait_ticket)(void *ctx, uint64_t ticket), void *ctx) {}
void texSetExplicitWrite(Tex *t, int enable) {}
void texActivate(Tex *t, TexId i) {
  uint64_t sq = next_seq();
  pthread_mutex_lock(&t->mu);
  t->activate_calls++;
  if (!t->first_activate_seq) t->first_activate_seq = sq;
  t->last_activate_seq = sq;
  pthread_mutex_unlock(&t->mu);
}
void *texRa(Tex *t) { return NULL; }
void texRevive(Tex *t, TexId i) {}
uint32_t texSyncOneMipsCause(Tex *t, TexId i, uint32_t mip_mask, TexReviveCause cause, void (*emit)(void *ctx, const GpuConvertJob *jobs, uint32_t n), void *ctx) { return 0; }
int texProbeVa(Tex *t, uint64_t va, TexProbeInfo *out) { if (out) memset(out, 0, sizeof *out); return 0; }
// As tests/unit/gfx_mock_backend.c has them: linear memory is never shared, every texture has storage of its own.
TexErr texAddOrJoinEx(Tex *t, const TexDesc *d, uint64_t va, uint32_t *h, uint32_t *s, int w, uint32_t flags, TexId *out) {
  (void)flags; return texAddOrJoin(t, d, va, h, s, w, out);
}
int texIsSharedLinear(Tex *t, TexId i) { (void)t; (void)i; return 0; }
int texLinearPlan(const TexDesc *d, uint64_t va, uint32_t *metal_out, uint64_t *pitch, uint64_t *bytes, uint32_t *reason) {
  (void)d; (void)va; (void)metal_out; (void)pitch; (void)bytes; if (reason) *reason = 1; return 0;
}
int texSharedLinearReady(Tex *t) { (void)t; return 0; }
int texGpuWroteDoneSl(Tex *t, TexId i, uint64_t epoch, int failed) { (void)t; (void)i; (void)epoch; (void)failed; return 0; }
uint32_t texSlNoteFailed(Tex *t, uint64_t lo) { (void)t; (void)lo; return 0; }
void texGpuWroteArea(Tex *t, TexId i, const struct XnCohArea *a, uint8_t tag, uint64_t stamp) {}
int texGpuWroteEnded(Tex *t, TexId i, const struct XnCohArea *a, uint8_t tag, uint64_t stamp, uint64_t ticket) { (void)ticket; texGpuWroteArea(t, i, a, tag, stamp); return 1; }
uint32_t texJobsRangeArea(Tex *t, TexId id, const struct XnCohArea *a, uint64_t lo, uint64_t hi, int to_title, GpuConvertJob *out, uint32_t max) {
  (void)a; return texJobsRange(t, id, lo, hi, to_title, out, max);
}
void texSetConvCoalesce(Tex *t, uint32_t f) { (void)t; (void)f; }
void texConvNote(Tex *t, TexConvSrc src, const GpuConvertJob *jobs, uint32_t n) { (void)t; (void)src; (void)jobs; (void)n; }

// Thread-safe CPU-only mock ExecDev (drives real src/exec/exec.c.)

typedef struct {
  Exec *e;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int active_finish;
  uint64_t cur_ticket;
  uint64_t total_commits;
  uint64_t ops_calls;
  uint64_t first_ops_seq;
  uint64_t last_ops_seq;
  uint64_t draws_executed;
  uint64_t dispatches_executed;
  uint64_t labels_executed;
  uint64_t converts_executed;
  ExecHandle last_draw_pipe;
  uint64_t cache_compiled;
  uint64_t cache_sealed;
  uint64_t cache_unpersisted;
  int hold_clock_commit;
  int clock_held;
  uint64_t held_clock_ticket;
  uint64_t held_clock_va;
  uint32_t held_clock_bytes;
  char *qtrace;             // test_visibility_queries: what ran, in order (256 bytes)
} MockExecDev;

static MockExecDev *g_edev = NULL;
static _Atomic int g_mock_cache_fail_persist = 0; // 1 = unpersisted>0, 2 = sealed_shards==0 with unpersisted==0
static _Atomic int g_mock_cache_disabled = 0;
static _Atomic int g_mock_pipe_outcome = EXEC_PIPE_OUTCOME_COMPILED;

static void ed_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  MockExecDev *d = (MockExecDev *)self;
  pthread_mutex_lock(&d->mu);
  d->cur_ticket = ticket;
  pthread_mutex_unlock(&d->mu);
}
static void ed_ops(void *self, const ExecStream *s, const ExecEncoder *enc, uint32_t nenc,
                   uint32_t from, uint32_t to, uint32_t queue, uint64_t submission) {
  MockExecDev *d = (MockExecDev *)self;
  uint64_t sq = next_seq();
  uint64_t draws = 0, disps = 0, labels = 0;
  ExecHandle draw_pipe = 0;
  for (uint32_t i = from; i < to; i++) {
    ExecOp o = s->ops[i];
    if (o.op == EXEC_OP_PASS) {
      const ExecPass *pa = &s->passes[o.at];
      draws += pa->draws;
      if (pa->draws && s->draws) draw_pipe = s->draws[pa->first_draw + pa->draws - 1].pipeline;
    } else if (o.op == EXEC_OP_DISPATCH) disps++;
    else if (o.op == EXEC_OP_LABEL) {
      labels++;
      const ExecLabel *l = &s->labels[o.at];
      int defer_clk = 0;
      if (l->clock) {
        pthread_mutex_lock(&d->mu);
        if (d->hold_clock_commit && !d->clock_held) {
          d->clock_held = 1;
          d->held_clock_va = l->va;
          d->held_clock_bytes = l->bytes;
          defer_clk = 1;
        }
        pthread_mutex_unlock(&d->mu);
      }
      if (!defer_clk) {
        uint64_t bad = 0;
        memHostWrite(&g_mem, l->va, &l->value, l->bytes, &bad);
      }
    }
  }
  pthread_mutex_lock(&d->mu);
  if (d->qtrace) for (uint32_t i = from; i < to; i++) {   // P = pass, digit = draw's slot + 1, B = barrier, R = resolve, Z = slots to zero
    ExecOp o = s->ops[i];
    size_t at = strlen(d->qtrace), left = 256 - at;
    if (o.op == EXEC_OP_PASS) {
      at += (size_t)snprintf(d->qtrace + at, left, "P");
      for (uint32_t k = 0; k < s->passes[o.at].draws && at < 240; k++)
        at += (size_t)snprintf(d->qtrace + at, 256 - at, "%u", s->draws[s->passes[o.at].first_draw + k].query);
    } else if (o.op == EXEC_OP_BARRIER) snprintf(d->qtrace + at, left, "B%s", s->barriers[o.at].after & EXEC_STAGE_COMPUTE ? "c" : "");
    else if (o.op == EXEC_OP_QUERY_ZERO) snprintf(d->qtrace + at, left, "Z%u+%u", o.at & 0xffffu, (o.at >> 16) + 1u);
    else if (o.op == EXEC_OP_RESOLVE) snprintf(d->qtrace + at, left, "R%u+%u%s%.*u", s->resolves[o.at].first, s->resolves[o.at].count,
                                               s->resolves[o.at].binary ? "b" : s->resolves[o.at].inside ? "i" : "", s->resolves[o.at].inside ? 1 : 0, s->resolves[o.at].inside);
  }
  d->ops_calls++;
  if (!d->first_ops_seq) d->first_ops_seq = sq;
  d->last_ops_seq = sq;
  d->draws_executed += draws;
  d->dispatches_executed += disps;
  d->labels_executed += labels;
  if (draw_pipe) d->last_draw_pipe = draw_pipe;
  pthread_mutex_unlock(&d->mu);
}
static int ed_jobs(void *self, const ExecConvert *j, uint32_t n) {
  MockExecDev *d = (MockExecDev *)self;
  pthread_mutex_lock(&d->mu);
  d->converts_executed += n;
  pthread_mutex_unlock(&d->mu);
  return 1;
}
static int ed_present(void *self, ExecHandle h, const int32_t s[4], uint32_t iv, uint64_t tok, uint32_t slot) { return 1; }
static int  ed_read(void *self, ExecHandle h, uint32_t lv, uint32_t sl, const uint32_t r[6], size_t b) { return 0; }
static void ed_read_out(void *self, void *out, size_t b) {}
static void ed_commit(void *self) {
  MockExecDev *d = (MockExecDev *)self;
  int held = 0;
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->cur_ticket;
  d->total_commits++;
  if (d->clock_held && !d->held_clock_ticket) {
    d->held_clock_ticket = t;
    held = 1;
    pthread_cond_broadcast(&d->cv);
  }
  pthread_mutex_unlock(&d->mu);
  if (!held) execTicketEnded(d->e, t, 0, NULL, 0, 0);
}
static int ed_wait_clock_held(MockExecDev *d, uint64_t timeout_ns) {
  uint64_t dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ns;
  pthread_mutex_lock(&d->mu);
  while (!d->held_clock_ticket) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= dl) { pthread_mutex_unlock(&d->mu); return 0; }
    uint64_t rem = dl - now;
    struct timespec rel = { (time_t)(rem / 1000000000ull), (long)(rem % 1000000000ull) };
    (void)pthread_cond_timedwait_relative_np(&d->cv, &d->mu, &rel);
  }
  pthread_mutex_unlock(&d->mu);
  return 1;
}
static void ed_release_held_clock(MockExecDev *d, uint64_t clock_value) {
  pthread_mutex_lock(&d->mu);
  uint64_t t = d->held_clock_ticket;
  uint64_t va = d->held_clock_va;
  uint32_t bytes = d->held_clock_bytes;
  d->hold_clock_commit = 0;
  d->clock_held = 0;
  d->held_clock_ticket = 0;
  pthread_mutex_unlock(&d->mu);
  if (va && bytes) {
    uint64_t bad = 0;
    memHostWrite(&g_mem, va, &clock_value, bytes, &bad);
  }
  if (t) execTicketEnded(d->e, t, 0, NULL, 0, 0);
}
static void *ed_finish_thr(void *ctx) {
  MockExecDev *d = (MockExecDev *)ctx;
  execFinish(d->e);
  pthread_mutex_lock(&d->mu);
  d->active_finish--;
  pthread_cond_broadcast(&d->cv);
  pthread_mutex_unlock(&d->mu);
  return NULL;
}
static void ed_post(void *self) {
  MockExecDev *d = (MockExecDev *)self;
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
static void ed_show(void *self, uint32_t slot) {}
static void ed_drop(void *self, ExecObject *o) {}
static void ed_row(void *self, uint32_t r) {}
static void ed_faults(void *self) {}
static void ed_destroy(void *self) {
  MockExecDev *d = (MockExecDev *)self;
  pthread_mutex_lock(&d->mu);
  while (d->active_finish > 0) pthread_cond_wait(&d->cv, &d->mu);
  pthread_mutex_unlock(&d->mu);
  pthread_cond_destroy(&d->cv);
  pthread_mutex_destroy(&d->mu);
  if (g_edev == d) g_edev = NULL;
  free(d);
}

Exec *execCreate(void *device, Mem *mem, const ExecConfig *c, ExecErr *why) {
  MockExecDev *d = calloc(1, sizeof *d);
  if (!d) { if (why) *why = EXEC_E_DEVICE; return NULL; }
  pthread_mutex_init(&d->mu, NULL);
  pthread_cond_init(&d->cv, NULL);
  g_edev = d;
  ExecDev dev;
  memset(&dev, 0, sizeof dev);
  dev.self = d;
  dev.hw_queues = 1;
  dev.begin = ed_begin;
  dev.ops = ed_ops;
  dev.jobs = ed_jobs;
  dev.present = ed_present;
  dev.read = ed_read;
  dev.read_out = ed_read_out;
  dev.commit = ed_commit;
  dev.post = ed_post;
  dev.show = ed_show;
  dev.drop = ed_drop;
  dev.row = ed_row;
  dev.faults = ed_faults;
  dev.destroy = ed_destroy;
  d->e = execMake(&dev, mem, c, why);
  if (!d->e) { ed_destroy(d); return NULL; }
  return d->e;
}

int execPackHasMasked(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }   // no shader pack here
int execPipelineSecondForm(Exec *e, ExecHandle h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { (void)e; (void)h; (void)guest; (void)lib; (void)bytes; (void)group; (void)simd; (void)why; return 0; }
ExecHandle execPipelineEx(Exec *e, const ExecPipelineDesc *d, ExecPipeOutcome *out_outcome, char why[160]) {
  if (out_outcome) *out_outcome = EXEC_PIPE_OUTCOME_FAIL;
  if (d->targets == 9u) {
    // With quotes, a backslash, a valid UTF-8 dash (E2 80 94), a cut one (E2 80), and an invalid byte (FF).
    if (why) snprintf(why, 160, "mock execPipeline \"error\" \\ path \xE2\x80\x94 trunc\xE2\x80" "bad\xFF");
    return 0;
  }
  ExecObject o;
  memset(&o, 0, sizeof o);
  o.kind = d->compute_bytes ? EXEC_PIPE_COMPUTE : EXEC_PIPE_GRAPHICS;
  o.mesh = d->mesh;
  memcpy(o.group, d->group, sizeof o.group);
  o.strip_cut = d->strip_cut;
  o.depth_write = d->depth[0] && d->depth[1];
  o.stencil_write = d->depth[3] && d->depth[5];
  for (uint32_t i = 0; i < d->targets && i < 8; i++) o.color[i] = d->format[i];
  ExecHandle h = execAdd(e, &o);
  if (h) {
    ExecPipeOutcome po = (ExecPipeOutcome)atomic_load_explicit(&g_mock_pipe_outcome, memory_order_acquire);
    if (out_outcome) *out_outcome = po;
    if (g_edev) {
      pthread_mutex_lock(&g_edev->mu);
      if (po == EXEC_PIPE_OUTCOME_COMPILED) g_edev->cache_compiled++;
      pthread_mutex_unlock(&g_edev->mu);
    }
  }
  return h;
}
ExecHandle execPipeline(Exec *e, const ExecPipelineDesc *d, char why[160]) {
  return execPipelineEx(e, d, NULL, why);
}
ExecHandle execTexture(Exec *e, const ExecTextureDesc *d) {
  ExecObject o;
  memset(&o, 0, sizeof o);
  o.kind = EXEC_TEXTURE;
  o.format = d->format; o.type = d->type; o.width = d->width; o.height = d->height;
  o.depth = d->depth; o.levels = d->levels; o.slices = d->slices; o.samples = d->samples;
  o.usage = d->usage;
  return execAdd(e, &o);
}
ExecHandle execTextureLazy(Exec *e, const ExecTextureDesc *d) { return execTexture(e, d); }
// Shared heaps: this device has none.
int execPlacesStart(Exec *e) { (void)e; return 0; }
void execTexturePlace(ExecHandle h) { (void)h; }
uint32_t execTextureHeld(ExecHandle h) { (void)h; return UINT32_MAX; }
ExecHandle execTextureLazyByLevel(Exec *e, const ExecTextureDesc *d) { (void)e; (void)d; return 0; }
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx);
void execTextureId(ExecHandle h, uint32_t id);
void execLevelsDue(Exec *e, uint32_t (*fn)(void *, uint32_t), void *ctx) { (void)e; (void)fn; (void)ctx; }
void execTextureId(ExecHandle h, uint32_t id) { (void)h; (void)id; }
uint32_t g_xn_levels_check;
void execTextureTellPlace(Exec *e, ExecHandle h);
void execTextureTellPlace(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execTextureFirst(Exec *e, ExecHandle h, uint32_t first, int raise) { (void)e; (void)h; (void)first; (void)raise; }
void execPlacesLook(Exec *e) { (void)e; }
int execStorageRelease(Exec *e, ExecHandle h) { (void)e; (void)h; return 0; }
int execTextureIsLazy(ExecHandle h) { return 0; }
int execTextureMaterialize(Exec *e, ExecHandle h) { return 1; }
int execTextureDematerializeEx(Exec *e, ExecHandle h, uint32_t f) { return 0; }
int execTextureEnsureUsage(Exec *e, ExecHandle h, uint32_t u) { return 1; }
ExecHandle execTextureView(Exec *e, ExecHandle of, uint32_t f, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  ExecObject *p = execObject(of);
  if (!p) return 0;
  ExecObject o = *p;
  o.format = f; o.levels = nl; o.slices = ns;
  return execAdd(e, &o);
}
ExecHandle execTextureViewTyped(Exec *e, ExecHandle of, uint32_t f, uint32_t ty, uint32_t l, uint32_t nl, uint32_t s, uint32_t ns) {
  return execTextureView(e, of, f, l, nl, s, ns);
}
void execStageOwnWrites(Exec *e, int on) { (void)e; (void)on; }
void execTextureGameWrites(Exec *e, ExecHandle h) { (void)e; (void)h; }
void execLevelsStats(Exec *e, ExecLevelsStats *out) { (void)e; memset(out, 0, sizeof *out); }
int execRowChanging(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowSettled(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 1; }
int execRowLate(Exec *e, uint32_t row, uint32_t gen) { (void)e; (void)row; (void)gen; return 0; }
int execRowLateBlack(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, int how) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)how; return 0; }
void execRowLateNote(Exec *e, uint32_t row, uint32_t gen, uint32_t old_row, uint32_t old_gen, uint64_t slot) { (void)e; (void)row; (void)gen; (void)old_row; (void)old_gen; (void)slot; }
int execViewRow(Exec *e, uint32_t row, uint32_t gen, ExecHandle r, ExecHandle w, uint32_t w1, uint32_t w3) { return 1; }
ExecErr execSamplerRow(Exec *e, uint32_t row, const uint32_t w[4], char why[96]) { return EXEC_OK; }
void execCacheFlush(Exec *e) {
  (void)e;
  if (!g_edev) return;
  pthread_mutex_lock(&g_edev->mu);
  int mode = atomic_load(&g_mock_cache_fail_persist);
  if (mode == 1) {
    g_edev->cache_unpersisted = g_edev->cache_compiled;
    g_edev->cache_sealed = 0;
  } else if (mode == 2) {
    g_edev->cache_unpersisted = 0;
    g_edev->cache_sealed = 0;
  } else {
    // Model realistic cache.m shards: multiple pipelines seal into 1 shard (up to 64 pipelines/shard).
    g_edev->cache_sealed = g_edev->cache_compiled ? ((g_edev->cache_compiled + 63u) / 64u) : 0u;
    g_edev->cache_unpersisted = 0;
  }
  pthread_mutex_unlock(&g_edev->mu);
}
int execCacheCounters(Exec *e, uint64_t out[7]) {
  (void)e;
  if (!out || !g_edev || atomic_load(&g_mock_cache_disabled)) return 0;
  memset(out, 0, 7 * sizeof *out);
  pthread_mutex_lock(&g_edev->mu);
  out[0] = g_edev->cache_compiled;
  out[3] = g_edev->cache_compiled;
  out[5] = g_edev->cache_sealed;
  out[6] = g_edev->cache_unpersisted;
  pthread_mutex_unlock(&g_edev->mu);
  return 1;
}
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
int execHasPackedShader(Exec *e, uint64_t guest_hash) { (void)e; (void)guest_hash; return 0; }
int execRoadLater(ExecHandle h, void (*run)(void *), void *arg) { (void)h; (void)run; (void)arg; return 0; }
int execRoadForm(Exec *e, ExecHandle h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]) { (void)e; (void)h; (void)lib; (void)bytes; (void)group; (void)simd; (void)why; return 0; }
void execWireShader(Exec *e, const void *lib, size_t bytes, uint64_t plan) { (void)e; (void)lib; (void)bytes; (void)plan; }

// Test Harness Helpers

typedef struct {
  Mem *mem;
  Tex *tex;
  Exec *exec;
  ID3D12Device2 *dev;
  ID3D12RootSignature *rs;
  pthread_mutex_t fault_mu;
  uint32_t gfx_faults;
  char last_gfx_fault_name[64];
  char last_gfx_fault_detail[256];
  uint32_t exec_faults;
  char last_exec_fault_name[64];
  char last_exec_fault_detail[256];
} Env;

static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  Env *e = (Env *)ctx;
  pthread_mutex_lock(&e->fault_mu);
  e->gfx_faults++;
  snprintf(e->last_gfx_fault_name, sizeof e->last_gfx_fault_name, "%s", name ? name : "");
  snprintf(e->last_gfx_fault_detail, sizeof e->last_gfx_fault_detail, "%s", detail ? detail : "");
  pthread_mutex_unlock(&e->fault_mu);
}

static void on_gfx_set_event(void *ctx, HANDLE ev) {
  (void)ctx;
  _Atomic int *sig = (_Atomic int *)ev;
  if (sig) atomic_fetch_add_explicit(sig, 1, memory_order_acq_rel);
}

static void on_gfx_log(void *ctx, const char *line) {
  (void)ctx; (void)line;
}

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  Env *e = (Env *)ctx;
  pthread_mutex_lock(&e->fault_mu);
  e->exec_faults++;
  snprintf(e->last_exec_fault_name, sizeof e->last_exec_fault_name, "%s", name ? name : "");
  snprintf(e->last_exec_fault_detail, sizeof e->last_exec_fault_detail, "%s", detail ? detail : "");
  pthread_mutex_unlock(&e->fault_mu);
}

static void on_exec_ended(void *ctx, uint64_t ticket, int failed) {
  Env *e = (Env *)ctx;
  if (e->dev) gfxEnded(e->dev, ticket, failed);
}

static int g_kept_draws;   // 0: draws without a depth test may be left out, as most tests here expect; the game's 2 has a block of its own
static int env_init(Env *e, uint32_t exec_flags) {
  memset(e, 0, sizeof *e);
  pthread_mutex_init(&e->fault_mu, NULL);
  comp_reset();
  gfxPsoRectVsResetForTest();   // rectangle forms made ahead: what one test's rectangle draws taught must not reach the next
  MemErr me = MEM_OK;
  e->mem = memCreate(NULL, &me);
  if (!e->mem) return 0;
  e->tex = texCreate(e->mem);
  if (!e->tex) return 0;
  ExecConfig ec = {
    .flags = exec_flags,
    .queues = 4,
    .view_rows = 64,
    .sampler_rows = 32,
    .ended = on_exec_ended,
    .fault = on_exec_fault,
    .ctx = e,
    .clock_hz = 100000000ull,
  };
  ExecErr ee = EXEC_OK;
  e->exec = execCreate(NULL, e->mem, &ec, &ee);
  if (!e->exec) return 0;

  GfxConfig gc = {
    .fault = on_gfx_fault,
    .log = on_gfx_log,
    .set_event = on_gfx_set_event,
    .ctx = e,
    .queues = 4,
    .view_rows = 64,
    .sampler_rows = 32,
    .timestamp_hz = 100000000ull,
    .lazy_pso = 1,
  };
  void *dev = NULL;
  if (gfxCreateDevice(e->mem, e->tex, e->exec, &gc, &IID_ID3D12Device2, &dev) != S_OK) return 0;
  e->dev = (ID3D12Device2 *)dev;
  ((GfxDevice *)dev)->kept_draws = g_kept_draws;

  D3D12_ROOT_SIGNATURE_DESC rsd = {0};
  void *rs_blob = NULL;
  size_t rs_len = 0;
  if (gfxSerializeRootSignature(&rsd, &rs_blob, &rs_len) != S_OK) return 0;
  void *rs = NULL;
  HRESULT hr = e->dev->v->CreateRootSignature(e->dev, 0, rs_blob, rs_len, &IID_ID3D12RootSignature, &rs);
  free(rs_blob);
  if (hr != S_OK) return 0;
  e->rs = (ID3D12RootSignature *)rs;
  return 1;
}

static void env_destroy(Env *e) {
  // Ensure no test shader remains held on teardown
  for (uint32_t i = 0; i < MAX_TEST_SHADERS; i++) {
    comp_set_hold(i, 0);
    comp_set_hold_rect(i, 0);
  }
  if (e->rs) { e->rs->v->Release(e->rs); e->rs = NULL; }
  if (e->dev) {
    // Drain all background PSO workers for this device via condvar before checking leak count.
    gfxBgPsoStop((GfxDevice *)e->dev);
    uint32_t live = gfxLiveObjects(e->dev);
    CHECK(live == 0, "leaked live COM objects: %u", live);
    e->dev->v->Release(e->dev);
    e->dev = NULL;
  }
  if (e->exec) { execDrain(e->exec); execDestroy(e->exec); e->exec = NULL; }
  if (e->tex)  { texDestroy(e->tex); e->tex = NULL; }
  if (e->mem)  { memDestroy(e->mem); e->mem = NULL; }
  pthread_mutex_destroy(&e->fault_mu);
}

static ID3D12PipelineState *make_cs_pso(Env *e, uint32_t shader_id) {
  size_t len = 0;
  uint8_t *blob = make_fssm_shader(shader_id, SHADER_STAGE_COMPUTE, &len);
  D3D12_COMPUTE_PIPELINE_STATE_DESC d = {
    .pRootSignature = e->rs,
    .CS = { blob, len },
  };
  void *pso = NULL;
  HRESULT hr = e->dev->v->CreateComputePipelineState(e->dev, &d, &IID_ID3D12PipelineState, &pso);
  free(blob);
  return hr == S_OK ? (ID3D12PipelineState *)pso : NULL;
}

enum { TEST_DSV = 1, TEST_STENCIL = 2, TEST_DEPTH_DISABLED = 4 };
static ID3D12PipelineState *make_gfx_pso_format(Env *e, uint32_t vs_id, uint32_t ps_id, uint32_t topo_type, int depth, int write, uint32_t format) {
  size_t vlen = 0, plen = 0;
  uint8_t *vblob = make_fssm_shader(vs_id, SHADER_STAGE_VERTEX, &vlen);
  uint8_t *pblob = ps_id ? make_fssm_shader(ps_id, SHADER_STAGE_PIXEL, &plen) : NULL;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
  memset(&d, 0, sizeof d);
  d.pRootSignature = e->rs;
  d.VS = (D3D12_SHADER_BYTECODE){ vblob, vlen };
  d.PS = (D3D12_SHADER_BYTECODE){ pblob, plen };
  d.SampleMask = 0xffffffffu;
  d.RasterizerState = (D3D12_RASTERIZER_DESC){ .FillMode = 3, .CullMode = 1, .DepthClipEnable = 1 };
  d.PrimitiveTopologyType = topo_type;
  if (depth) {
    d.DSVFormat = (depth & TEST_STENCIL) ? 45 : 40;
    d.DepthStencilState.DepthEnable = !(depth & TEST_DEPTH_DISABLED);
    if (depth & TEST_STENCIL) {
      d.DepthStencilState.StencilEnable = 1;
      d.DepthStencilState.StencilWriteMask = 255;
      d.DepthStencilState.FrontFace = (D3D12_DEPTH_STENCILOP_DESC){1, 1, 3, 8};
      d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
    }
    d.DepthStencilState.DepthFunc = 4;
    d.DepthStencilState.DepthWriteMask = write;
  }
  d.NumRenderTargets = ps_id != 0;
  d.RTVFormats[0] = ps_id ? format : 0;
  d.SampleDesc.Count = 1;
  d.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
  void *pso = NULL;
  HRESULT hr = e->dev->v->CreateGraphicsPipelineState(e->dev, &d, &IID_ID3D12PipelineState, &pso);
  free(vblob);
  free(pblob);
  return hr == S_OK ? (ID3D12PipelineState *)pso : NULL;
}

static ID3D12PipelineState *make_gfx_pso_depth(Env *e, uint32_t vs_id, uint32_t ps_id, uint32_t topo_type, int depth, int write) {
  return make_gfx_pso_format(e, vs_id, ps_id, topo_type, depth, write, 28);
}

static ID3D12PipelineState *make_gfx_pso_topo(Env *e, uint32_t vs_id, uint32_t ps_id, uint32_t topo_type) {
  return make_gfx_pso_depth(e, vs_id, ps_id, topo_type, 0, 0);
}

static ID3D12PipelineState *make_gfx_pso(Env *e, uint32_t vs_id, uint32_t ps_id) {
  return make_gfx_pso_topo(e, vs_id, ps_id, 3u); // triangle
}

static ID3D12CommandQueue *make_queue(Env *e, UINT type) {
  D3D12_COMMAND_QUEUE_DESC qd = { .Type = type };
  void *q = NULL;
  HRESULT hr = e->dev->v->CreateCommandQueue(e->dev, &qd, &IID_ID3D12CommandQueue, &q);
  return hr == S_OK ? (ID3D12CommandQueue *)q : NULL;
}

static ID3D12Resource *make_tex2d_format(Env *e, int depth, UINT format) {
  D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
  D3D12_RESOURCE_DESC rd = {
    .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
    .Width = 64, .Height = 64, .DepthOrArraySize = 1, .MipLevels = 1,
    .Format = format, .SampleDesc = {1, 0},
    .Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
  };
  void *res = NULL;
  HRESULT hr = e->dev->v->CreateCommittedResource(e->dev, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &res);
  return hr == S_OK ? (ID3D12Resource *)res : NULL;
}

static ID3D12Resource *make_tex2d_target(Env *e, int depth) {
  return make_tex2d_format(e, depth, depth ? 40 : 28);
}

static ID3D12Resource *make_tex2d_rtv(Env *e) {
  return make_tex2d_target(e, 0);
}

// Shared invariant checker (used by both positive tests and --neg control)

static int verify_gate_ordering_invariant(const char *tag,
                                          uint64_t pso_done_seq,
                                          uint64_t activate_calls,
                                          uint64_t first_activate_seq,
                                          uint64_t sync_calls,
                                          uint64_t first_sync_seq,
                                          uint64_t ops_calls,
                                          uint64_t first_ops_seq) {
  int ok = 1;
  if (pso_done_seq == 0) {
    fprintf(stderr, "FAIL [%s]: PSO compile never completed\n", tag);
    ok = 0;
  }
  if (activate_calls == 0 || first_activate_seq <= pso_done_seq) {
    fprintf(stderr, "FAIL [%s]: texActivate ran BEFORE PSO compile completed (act_calls=%llu act_seq=%llu <= pso_done=%llu)\n",
            tag, (unsigned long long)activate_calls, (unsigned long long)first_activate_seq, (unsigned long long)pso_done_seq);
    ok = 0;
  }
  if (sync_calls == 0 || first_sync_seq <= pso_done_seq) {
    fprintf(stderr, "FAIL [%s]: texSync ran BEFORE PSO compile completed (sync_calls=%llu sync_seq=%llu <= pso_done=%llu)\n",
            tag, (unsigned long long)sync_calls, (unsigned long long)first_sync_seq, (unsigned long long)pso_done_seq);
    ok = 0;
  }
  if (ops_calls == 0 || first_ops_seq <= pso_done_seq) {
    fprintf(stderr, "FAIL [%s]: execSubmit/ops ran BEFORE PSO compile completed (ops_calls=%llu ops_seq=%llu <= pso_done=%llu)\n",
            tag, (unsigned long long)ops_calls, (unsigned long long)first_ops_seq, (unsigned long long)pso_done_seq);
    ok = 0;
  }
  return ok;
}

// (a) and (b): a pipeline that is not ready holds ExecuteCommandLists before texActivate/texSync/execSubmit, without a device or queue lock

static void wait_pso_waiters(Env *e, uint32_t want) {
  GfxDevice *d = (GfxDevice *)e->dev;
  uint64_t dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 5000000000ull;
  while (atomic_load_explicit(&d->pso_waiters, memory_order_acquire) < want) {
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= dl) {
      CHECK(0, "wait_pso_waiters timed out waiting for %u waiters (got %u)",
            want, atomic_load_explicit(&d->pso_waiters, memory_order_acquire));
      return;
    }
    sched_yield();
  }
}

typedef struct {
  ID3D12CommandQueue *q;
  ID3D12GraphicsCommandList6 *cl;
  _Atomic int entered;
  _Atomic int returned;
  _Atomic uint64_t return_seq;
} SubmitArgs;

static void *submit_thread_fn(void *arg) {
  SubmitArgs *a = (SubmitArgs *)arg;
  atomic_store_explicit(&a->entered, 1, memory_order_release);
  void *lists[1] = { a->cl };
  a->q->v->ExecuteCommandLists(a->q, 1, lists);
  atomic_store_explicit(&a->return_seq, next_seq(), memory_order_release);
  atomic_store_explicit(&a->returned, 1, memory_order_release);
  return NULL;
}

static void test_a_and_b_cold_gate_and_unlocked_wait(void) {
  unsigned f0 = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init failed");
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12Resource *texA = make_tex2d_rtv(&e);
  CHECK(q0 && q1 && texA, "queue/resource creation failed");

  // Hold shader 1 (cold CS PSO) until we verify ExecuteCommandLists is blocked before texActivate/texSync/execSubmit.
  comp_set_hold(1, 1);
  ID3D12PipelineState *pso_cold = make_cs_pso(&e, 1);
  CHECK(pso_cold != NULL, "make_cs_pso(1) failed");

  void *alloc0 = NULL, *cl0_v = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &alloc0) == S_OK, "alloc0");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc0, NULL, &IID_ID3D12GraphicsCommandList6, &cl0_v) == S_OK, "cl0");
  ID3D12CommandAllocator *ca0 = (ID3D12CommandAllocator *)alloc0;
  ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)cl0_v;

  // Record an aliasing barrier (triggers texActivate on submit!) before Dispatch(pso_cold).
  D3D12_RESOURCE_BARRIER ab = {
    .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
    .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = texA },
  };
  cl0->v->ResourceBarrier(cl0, 1, &ab);
  cl0->v->SetComputeRootSignature(cl0, e.rs);
  cl0->v->SetPipelineState(cl0, pso_cold);
  cl0->v->Dispatch(cl0, 1, 1, 1);
  CHECK(cl0->v->Close(cl0) == S_OK, "cl0 Close failed");

  // Wait until bg worker has picked up shader 1 and is parked on our hold condvar.
  comp_wait_started(1);
  tex_reset_counters();

  // Launch Thread 1: ExecuteCommandLists(q0, [cl0]) must block on pso_cold inside gfxPsoWaitAll.
  SubmitArgs sa = { .q = q0, .cl = cl0 };
  pthread_t t1;
  CHECK(pthread_create(&t1, NULL, submit_thread_fn, &sa) == 0, "pthread_create t1");
  // Thread 1 must be asleep in gfxPsoWaitAll on pso_wait_cv before the rest is tried.
  wait_pso_waiters(&e, 1);
  CHECK(atomic_load_explicit(&((GfxDevice *)e.dev)->pso_waiters, memory_order_acquire) == 1,
        "M1: expected pso_waiters == 1 while t1 is gated");

  // (b): while thread 1 waits in ExecuteCommandLists(q0, [cl0]), the main thread makes another PSO (shader 2, not held), takes the device and queue
  // locks, records a list on q1 and runs it to the end. If thread 1 held gfxLock(d) or d->queue_mu, this would deadlock.
  ID3D12PipelineState *pso_other = make_cs_pso(&e, 2);
  CHECK(pso_other != NULL, "concurrent make_cs_pso(2) failed");
  void *alloc1 = NULL, *cl1_v = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alloc1) == S_OK, "alloc1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc1, pso_other, &IID_ID3D12GraphicsCommandList6, &cl1_v) == S_OK, "cl1");
  ID3D12CommandAllocator *ca1 = (ID3D12CommandAllocator *)alloc1;
  ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)cl1_v;
  cl1->v->SetComputeRootSignature(cl1, e.rs);
  cl1->v->SetPipelineState(cl1, pso_other);
  cl1->v->Dispatch(cl1, 2, 1, 1);
  CHECK(cl1->v->Close(cl1) == S_OK, "cl1 Close failed");
  void *lists1[1] = { cl1 };
  q1->v->ExecuteCommandLists(q1, 1, lists1);
  // A bounded wait: q0 waits in ExecuteCommandLists and not in exec, so q1 finishes at once; if exec held q0 back, this check would fail.
  int q1_drained = execWaitIdleNoFault(e.exec, 500000000ull);
  CHECK(q1_drained != 0, "Test (b): exec stalled while q0 awaited cold PSO (pre-fix PSO_HOLD leak into exec!)");

  // Verify q1's dispatch executed while Thread 1 is still blocked (and texActivate for cl0 has not run yet!).
  pthread_mutex_lock(&g_tex.mu);
  uint64_t act_while_held = g_tex.activate_calls;
  pthread_mutex_unlock(&g_tex.mu);
  pthread_mutex_lock(&g_edev->mu);
  uint64_t disp_while_held = g_edev->dispatches_executed;
  pthread_mutex_unlock(&g_edev->mu);

  CHECK(atomic_load_explicit(&sa.returned, memory_order_acquire) == 0,
        "Test (a): ExecuteCommandLists returned prematurely while PSO 1 was still compiling!");
  CHECK(act_while_held == 0,
        "Test (a): texActivate ran %llu times BEFORE cold PSO 1 finished compiling!", (unsigned long long)act_while_held);
  CHECK(disp_while_held == 1,
        "Test (b): concurrent ready submission on q1 did not complete while q0 waited (disps=%llu)", (unsigned long long)disp_while_held);

  // The counters start anew just before PSO 1 is let go, so that cl0's texActivate, texSync and execSubmit are seen to come after its compile.
  tex_reset_counters();
  pthread_mutex_lock(&g_edev->mu);
  g_edev->first_ops_seq = 0;
  g_edev->ops_calls = 0;
  pthread_mutex_unlock(&g_edev->mu);

  // The caller's COM reference to pso_cold is released while thread 1 waits (gfxLifeAdd by the blob and by the wait keeps it).
  pso_cold->v->Release(pso_cold);
  pso_cold = NULL;

  // Release PSO 1 compile hold -> worker finishes & broadcasts condvar -> Thread 1 wakes and finishes.
  comp_set_hold(1, 0);
  pthread_join(t1, NULL);
  execDrain(e.exec);

  pthread_mutex_lock(&g_comp.mu);
  uint64_t pso1_done_seq = g_comp.sh[1].done_seq;
  pthread_mutex_unlock(&g_comp.mu);
  pthread_mutex_lock(&g_tex.mu);
  uint64_t act_calls = g_tex.activate_calls, first_act = g_tex.first_activate_seq;
  uint64_t sync_calls = g_tex.sync_calls, first_sync = g_tex.first_sync_seq;
  pthread_mutex_unlock(&g_tex.mu);
  pthread_mutex_lock(&g_edev->mu);
  uint64_t ops_calls = g_edev->ops_calls, first_ops = g_edev->first_ops_seq;
  uint64_t total_disps = g_edev->dispatches_executed;
  pthread_mutex_unlock(&g_edev->mu);

  CHECK(verify_gate_ordering_invariant("test_a_cold_gate", pso1_done_seq,
                                       act_calls, first_act, sync_calls, first_sync, ops_calls, first_ops),
        "Test (a) gate ordering invariant violated");
  CHECK(total_disps == 2, "expected 2 total dispatches executed (q1 + q0), got %llu", (unsigned long long)total_disps);
  CHECK(e.gfx_faults == 0 && e.exec_faults == 0, "unexpected faults: gfx=%u exec=%u", e.gfx_faults, e.exec_faults);

  cl1->v->Release(cl1);
  ca1->v->Release(ca1);
  pso_other->v->Release(pso_other);
  cl0->v->Release(cl0);
  ca0->v->Release(ca0);
  texA->v->Release(texA);
  q1->v->Release(q1);
  q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0) printf("PASS test_a_and_b_cold_gate_and_unlocked_wait\n");
}

// Test (c): Urgent promotion — awaited PSO jumps ahead of queued background compiles

static void test_c_urgent_promotion(void) {
  unsigned f0 = g_fails;
  // This test fills all 8 general workers with compiles nobody waits for, which only works without the cap; test_bg_normal_cap covers the cap.
  gfxBgPsoNormalMaxForTest(16);
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init failed");
  ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  void *alloc_bg = NULL, *cl_bg_v = NULL;
  void *alloc_u  = NULL, *cl_u_v  = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alloc_bg) == S_OK, "alloc_bg");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc_bg, NULL, &IID_ID3D12GraphicsCommandList6, &cl_bg_v) == S_OK, "cl_bg");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alloc_u) == S_OK, "alloc_u");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc_u, NULL, &IID_ID3D12GraphicsCommandList6, &cl_u_v) == S_OK, "cl_u");
  ID3D12CommandAllocator *ca_bg = (ID3D12CommandAllocator *)alloc_bg;
  ID3D12GraphicsCommandList6 *cl_bg = (ID3D12GraphicsCommandList6 *)cl_bg_v;
  ID3D12CommandAllocator *ca_u = (ID3D12CommandAllocator *)alloc_u;
  ID3D12GraphicsCommandList6 *cl_u = (ID3D12GraphicsCommandList6 *)cl_u_v;

  // Fill all 8 general compute workers (BG_PSO_WORKERS=10, BG_PSO_URGENT_RESERVE=2) with held background compiles (shader ids 10..17), and queue 16
  // more (18..33) behind them.
  enum { GEN_WORKERS = 8, QUEUED_BG = 16, BG_FIRST = 10, URG_ID = 50 };
  ID3D12PipelineState *bg_psos[GEN_WORKERS + QUEUED_BG];
  for (uint32_t i = 0; i < GEN_WORKERS; i++) comp_set_hold(BG_FIRST + i, 1);
  for (uint32_t i = 0; i < GEN_WORKERS + QUEUED_BG; i++) {
    bg_psos[i] = make_cs_pso(&e, BG_FIRST + i);
    CHECK(bg_psos[i] != NULL, "bg_pso %u", i);
    cl_bg->v->SetPipelineState(cl_bg, bg_psos[i]); // enqueues to background queue
  }
  // Wait until all 8 general workers are actively stuck inside shaders 10..17.
  comp_wait_n_started(BG_FIRST, GEN_WORKERS);

  // URG_ID goes to the end of the background queue through SetPipelineState; a list with a dispatch of it is submitted.
  ID3D12PipelineState *pso_urg = make_cs_pso(&e, URG_ID);
  CHECK(pso_urg != NULL, "pso_urg");
  cl_u->v->SetComputeRootSignature(cl_u, e.rs);
  cl_u->v->SetPipelineState(cl_u, pso_urg);
  cl_u->v->Dispatch(cl_u, 1, 1, 1);
  CHECK(cl_u->v->Close(cl_u) == S_OK, "cl_u Close");

  // While 10..17 are held and 18..33 wait, ExecuteCommandLists must move URG_ID to the urgent queue, where the reserved worker compiles it at once.
  void *lists[1] = { cl_u };
  q->v->ExecuteCommandLists(q, 1, lists);
  execDrain(e.exec);

  pthread_mutex_lock(&g_comp.mu);
  int urg_done = g_comp.sh[URG_ID].finished;
  int queued_bg_started = 0;
  for (uint32_t i = 0; i < QUEUED_BG; i++) {
    if (g_comp.sh[BG_FIRST + GEN_WORKERS + i].started) queued_bg_started++;
  }
  pthread_mutex_unlock(&g_comp.mu);

  CHECK(urg_done == 1, "Test (c): urgent PSO %u did not finish!", URG_ID);
  CHECK(queued_bg_started == 0,
        "Test (c): queued background shaders started (%d) before urgent PSO finished (urgent did not jump ahead!)",
        queued_bg_started);

  // Let the 8 workers go and the queue finish before gfxLiveObjects()==0 is checked (a worker keeps the PSO alive until its compile is complete).
  for (uint32_t i = 0; i < GEN_WORKERS; i++) comp_set_hold(BG_FIRST + i, 0);
  comp_wait_n_finished(BG_FIRST, GEN_WORKERS + QUEUED_BG);

  CHECK(cl_bg->v->Close(cl_bg) == S_OK, "cl_bg Close");
  cl_u->v->Release(cl_u);
  ca_u->v->Release(ca_u);
  cl_bg->v->Release(cl_bg);
  ca_bg->v->Release(ca_bg);
  pso_urg->v->Release(pso_urg);
  for (uint32_t i = 0; i < GEN_WORKERS + QUEUED_BG; i++) bg_psos[i]->v->Release(bg_psos[i]);
  q->v->Release(q);
  // Give the workers a moment to drop their last reference after shaderCompile has returned (env_destroy's dev->Release calls gfxBgPsoStop, which
  // joins them).
  env_destroy(&e);
  gfxBgPsoNormalMaxForTest(0);   // back to the default of 2
  if (g_fails == f0) printf("PASS test_c_urgent_promotion\n");
}

// g_bg_normal_max caps how many compiles that nobody waits for run at once, over both background pools (compute g_bg, graphics g_bgg); they run at
// USER_INITIATED -8; a promoted one ignores the cap; promoting a PSO that is being compiled raises that worker once; every slot comes back.

static uint32_t comp_count_started(uint32_t first_id, uint32_t count) {
  uint32_t s = 0;
  pthread_mutex_lock(&g_comp.mu);
  for (uint32_t i = 0; i < count; i++) s += (first_id + i < MAX_TEST_SHADERS && g_comp.sh[first_id + i].started) ? 1u : 0u;
  pthread_mutex_unlock(&g_comp.mu);
  return s;
}

static void test_bg_normal_cap(void) {
  unsigned f0 = g_fails;
  enum { CAP = 2, NCS = 6, CS_FIRST = 182, URG_ID = 190, GFX_VS = 191, GFX_PS = 192 };
  gfxBgPsoNormalMaxForTest(CAP);
  GfxBgPsoNormalCapStats st0;
  gfxBgPsoNormalCapStats(&st0);
  CHECK(st0.normal_max == CAP && !st0.legacy, "cap forced to %u (got %u legacy=%d)", CAP, st0.normal_max,
        st0.legacy);
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init");
  ID3D12CommandQueue *qc = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
  CHECK(qc && rtv_res, "queue/rtv");
  D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
  void *dheap_v = NULL;
  CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &dheap_v) == S_OK, "rtv heap");
  ID3D12DescriptorHeap *dheap = (ID3D12DescriptorHeap *)dheap_v;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
  dheap->v->GetCPUDescriptorHandleForHeapStart(dheap, &rtv_h);
  e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);

  void *a_bg = NULL, *l_bg = NULL, *a_u = NULL, *l_u = NULL, *a_g = NULL, *l_g = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_bg) == S_OK &&
        e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_bg, NULL,
                                    &IID_ID3D12GraphicsCommandList6, &l_bg) == S_OK &&
        e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_u) == S_OK &&
        e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_u, NULL,
                                    &IID_ID3D12GraphicsCommandList6, &l_u) == S_OK &&
        e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a_g) == S_OK &&
        e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_g, NULL,
                                    &IID_ID3D12GraphicsCommandList6, &l_g) == S_OK,
        "allocators/lists");
  ID3D12GraphicsCommandList6 *cl_bg = l_bg, *cl_u = l_u, *cl_g = l_g;

  // 1) NCS held compute PSOs, all non-urgent (recording-time SetPipelineState): exactly CAP may start.
  ID3D12PipelineState *cs[NCS];
  for (uint32_t i = 0; i < NCS; i++) {
    comp_set_hold(CS_FIRST + i, 1);
    cs[i] = make_cs_pso(&e, CS_FIRST + i);
    CHECK(cs[i] != NULL, "cs pso %u", i);
    cl_bg->v->SetPipelineState(cl_bg, cs[i]);
  }
  comp_wait_n_started(CS_FIRST, CAP);

  // 2) A graphics PSO recorded now goes to the other pool (g_bgg) and must wait for the shared cap too.
  ID3D12PipelineState *gp = make_gfx_pso(&e, GFX_VS, GFX_PS);
  CHECK(gp != NULL, "gfx pso");
  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  cl_g->v->RSSetViewports(cl_g, 1, &vp);
  cl_g->v->RSSetScissorRects(cl_g, 1, &sc);
  cl_g->v->OMSetRenderTargets(cl_g, 1, &rtv_h, 0, NULL);
  cl_g->v->IASetPrimitiveTopology(cl_g, 4);
  cl_g->v->SetGraphicsRootSignature(cl_g, e.rs);
  cl_g->v->SetPipelineState(cl_g, gp);
  cl_g->v->DrawInstanced(cl_g, 3, 1, 0, 0);
  CHECK(cl_g->v->Close(cl_g) == S_OK, "gfx list Close");
  usleep(150 * 1000);   // ample time for any uncapped general worker (8 + 6 idle) to pick the queued items up

  GfxBgPsoNormalCapStats st1;
  gfxBgPsoNormalCapStats(&st1);
  CHECK(comp_count_started(CS_FIRST, NCS) == CAP, "exactly %u non-urgent compute compiles run (got %u)", CAP,
        comp_count_started(CS_FIRST, NCS));
  CHECK(atomic_load(&((GfxPso *)gp)->bg_queued) == 1 && comp_count_started(GFX_VS, 2) == 0,
        "the queued graphics PSO (g_bgg) is held by the shared cap (bg_queued=%d started=%u)",
        atomic_load(&((GfxPso *)gp)->bg_queued), comp_count_started(GFX_VS, 2));
  CHECK(st1.normal_active == CAP, "normal_active=%u (want %u)", st1.normal_active, CAP);
  CHECK(st1.capped > st0.capped, "capped pops counted (%llu -> %llu)", (unsigned long long)st0.capped,
        (unsigned long long)st1.capped);
  pthread_mutex_lock(&g_comp.mu);
  const int q0 = g_comp.sh[CS_FIRST].qos_cls, r0 = g_comp.sh[CS_FIRST].qos_rel;
  pthread_mutex_unlock(&g_comp.mu);
  CHECK(q0 == (int)QOS_CLASS_USER_INITIATED && r0 == -8,
        "a non-urgent job compiles at USER_INITIATED -8 (got qos=0x%x rel=%d)", q0, r0);

  // 3) An awaited PSO is promoted to the urgent deque and compiles although the cap is full.
  ID3D12PipelineState *urg = make_cs_pso(&e, URG_ID);
  CHECK(urg != NULL, "urgent pso");
  cl_u->v->SetComputeRootSignature(cl_u, e.rs);
  cl_u->v->SetPipelineState(cl_u, urg);
  cl_u->v->Dispatch(cl_u, 1, 1, 1);
  CHECK(cl_u->v->Close(cl_u) == S_OK, "urgent list Close");
  void *lists[1] = { cl_u };
  qc->v->ExecuteCommandLists(qc, 1, lists);
  execDrain(e.exec);
  pthread_mutex_lock(&g_comp.mu);
  const int urg_done = g_comp.sh[URG_ID].finished;
  const int uq = g_comp.sh[URG_ID].qos_cls, ur = g_comp.sh[URG_ID].qos_rel;
  pthread_mutex_unlock(&g_comp.mu);
  CHECK(urg_done == 1, "the promoted (urgent) PSO compiled past the full non-urgent cap");
  CHECK(!(uq == (int)QOS_CLASS_USER_INITIATED && ur < 0),
        "an urgent job never runs demoted (got qos=0x%x rel=%d)", uq, ur);
  CHECK(comp_count_started(CS_FIRST, NCS) == CAP && comp_count_started(GFX_VS, 2) == 0,
        "the urgent compile took no non-urgent slot (cs started=%u gfx started=%u)",
        comp_count_started(CS_FIRST, NCS), comp_count_started(GFX_VS, 2));

  // 4) Promoting a PSO a general worker is compiling overrides that worker to USER_INTERACTIVE once per job.
  gfxBgPsoMarkUrgent((GfxPso *)cs[0], 0);
  GfxBgPsoNormalCapStats st2;
  gfxBgPsoNormalCapStats(&st2);
  CHECK(st2.boosts == st1.boosts + 1u, "in-flight promoted compile boosted once (%llu -> %llu)",
        (unsigned long long)st1.boosts, (unsigned long long)st2.boosts);
  CHECK(atomic_load(&((GfxPso *)cs[0])->bg_urgent) == 1, "promoted in-flight PSO marked bg_urgent");
  gfxBgPsoMarkUrgent((GfxPso *)cs[0], 0);
  gfxBgPsoMarkUrgent((GfxPso *)cs[NCS - 1], 0);   // queued, not compiling: nothing to boost
  gfxBgPsoNormalCapStats(&st2);
  CHECK(st2.boosts == st1.boosts + 1u, "no second override for the same job, none for a queued PSO (%llu)",
        (unsigned long long)st2.boosts);

  // 5) Release: everything compiles, every slot is returned.
  for (uint32_t i = 0; i < NCS; i++) comp_set_hold(CS_FIRST + i, 0);
  comp_wait_n_finished(CS_FIRST, NCS);
  comp_wait_n_finished(GFX_VS, 2);
  GfxBgPsoNormalCapStats st3 = {0};
  for (int k = 0; k < 2000; k++) {
    gfxBgPsoNormalCapStats(&st3);
    if (st3.normal_active == 0u) break;
    usleep(1000);
  }
  CHECK(st3.normal_active == 0u, "all non-urgent slots returned (active=%u)", st3.normal_active);

  CHECK(cl_bg->v->Close(cl_bg) == S_OK, "bg list Close");
  cl_g->v->Release(cl_g); ((ID3D12CommandAllocator *)a_g)->v->Release((ID3D12CommandAllocator *)a_g);
  cl_u->v->Release(cl_u); ((ID3D12CommandAllocator *)a_u)->v->Release((ID3D12CommandAllocator *)a_u);
  cl_bg->v->Release(cl_bg); ((ID3D12CommandAllocator *)a_bg)->v->Release((ID3D12CommandAllocator *)a_bg);
  urg->v->Release(urg);
  gp->v->Release(gp);
  for (uint32_t i = 0; i < NCS; i++) cs[i]->v->Release(cs[i]);
  dheap->v->Release(dheap);
  rtv_res->v->Release(rtv_res);
  qc->v->Release(qc);
  env_destroy(&e);
  gfxBgPsoNormalMaxForTest(0);
  if (g_fails == f0) printf("PASS test_bg_normal_cap\n");
}

// (d): a failed PSO refuses the whole submission with execFault, nothing after it runs, and a passing failure of the compiler service gets one retry
// after 50 ms. d1) a compute PSO fails after Close (while ExecuteCommandLists waits) d2) an already failed one recorded into a new list d3) a
// graphics PSO d4) two lists [L0 (good, with an aliasing barrier), L1 (failed PSO)]: texActivate==0, texSync==0, L0 not submitted, execFault d5) one
// passing failure succeeds, two fail

static void test_d_k3_fail_loud(void) {
  unsigned f0 = g_fails;

  // d1: Compute PSO fails after Close (while ExecuteCommandLists awaits it)
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d1 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    uint64_t label_va = 0, bad_va = 0;
    CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "reserve label d1");
    CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "commit label d1");
    uint32_t zero = 0;
    CHECK(memHostWrite(e.mem, label_va, &zero, 4, &bad_va), "zero label d1");

    comp_set_hold(60, 1);
    comp_set_fail(60, 1);
    ID3D12PipelineState *pso_bad_cs = make_cs_pso(&e, 60);
    ID3D12PipelineState *pso_good_cs = make_cs_pso(&e, 61);
    CHECK(pso_bad_cs && pso_good_cs, "make CS PSOs d1");

    void *a1 = NULL, *l1_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a1) == S_OK, "a1");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a1, NULL, &IID_ID3D12GraphicsCommandList6, &l1_v) == S_OK, "l1");
    ID3D12CommandAllocator *ca1 = (ID3D12CommandAllocator *)a1;
    ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)l1_v;
    cl1->v->SetComputeRootSignature(cl1, e.rs);
    cl1->v->SetPipelineState(cl1, pso_bad_cs);
    cl1->v->Dispatch(cl1, 1, 1, 1);
    cl1->v->SetPipelineState(cl1, pso_good_cs);
    cl1->v->Dispatch(cl1, 1, 1, 1);
    CHECK(gfxListWriteLabel(cl1, label_va, 4, 0xCAFEBABEu) == S_OK, "write label d1");
    CHECK(cl1->v->Close(cl1) == S_OK, "cl1 Close");

    comp_wait_started(60);
    tex_reset_counters();
    SubmitArgs sa = { .q = q, .cl = cl1 };
    pthread_t t;
    CHECK(pthread_create(&t, NULL, submit_thread_fn, &sa) == 0, "create t d1");
    wait_pso_waiters(&e, 1);
    comp_set_hold(60, 0);
    pthread_join(t, NULL);
    execDrain(e.exec);

    uint32_t label_val = 0;
    CHECK(memHostRead(e.mem, label_va, &label_val, 4, &bad_va), "read label d1");
    GfxDropCounts dc1 = gfxDropCounts(e.dev);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps1 = g_edev->dispatches_executed;
    uint64_t labels1 = g_edev->labels_executed;
    pthread_mutex_unlock(&g_edev->mu);
    pthread_mutex_lock(&e.fault_mu);
    uint32_t gf = e.gfx_faults, ef = e.exec_faults;
    char gname[64], ename[64];
    snprintf(gname, sizeof gname, "%s", e.last_gfx_fault_name);
    snprintf(ename, sizeof ename, "%s", e.last_exec_fault_name);
    pthread_mutex_unlock(&e.fault_mu);

    CHECK(label_val == 0 && labels1 == 0, "Test (d1) K3: downstream label ran despite failed PSO (val=0x%x)", label_val);
    CHECK(disps1 == 0, "Test (d1) K3: downstream dispatch ran despite failed PSO (disps=%llu)", (unsigned long long)disps1);
    CHECK(dc1.failed_disp >= 1, "Test (d1) K3: failed_disp did not increment");
    CHECK(gf >= 1 && strcmp(gname, "pso-failed") == 0, "Test (d1) K3: gfxFault pso-failed expected (gf=%u '%s')", gf, gname);
    CHECK(ef >= 1 && strcmp(ename, "pso-failed") == 0, "Test (d1) H1: execFault pso-failed expected (ef=%u '%s')", ef, ename);
    ExecFaultCounts fc1 = execFaultCounts(e.exec);
    CHECK(execIsDead(e.exec) == 0 && fc1.pso_failed >= 1 && fc1.device_lost == 0,
          "Test (d1) D11: pso-failed must be scoped (dead=%d pso_failed=%llu dev_lost=%llu)",
          execIsDead(e.exec), (unsigned long long)fc1.pso_failed, (unsigned long long)fc1.device_lost);
    // A later Signal on the failed queue must fail the fence, while exec stays alive for other queues.
    void *f_after_v = NULL;
    CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f_after_v) == S_OK, "d1 fence");
    ID3D12Fence *f_after = (ID3D12Fence *)f_after_v;
    q->v->Signal(q, f_after, 1);
    execDrain(e.exec);
    CHECK(f_after->v->GetCompletedValue(f_after) == UINT64_MAX,
          "Test (d1) D11: Signal after failed PSO batch must report UINT64_MAX (B1/C5)");
    CHECK(f_after->v->SetEventOnCompletion(f_after, 1, NULL) == (HRESULT)0x887A0005u,
          "Test (d1) D11: CPU wait on failed PSO fence must return DXGI_ERROR_DEVICE_REMOVED");
    f_after->v->Release(f_after);

    cl1->v->Release(cl1); ca1->v->Release(ca1);
    pso_good_cs->v->Release(pso_good_cs); pso_bad_cs->v->Release(pso_bad_cs);
    memDecommit(e.mem, label_va, MEM_PAGE); memRelease(e.mem, label_va, MEM_PAGE);
    q->v->Release(q);
    env_destroy(&e);
  }

  // d2: Already-failed CS PSO recorded into a NEW list -> still fails terminally
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d2 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    uint64_t label_va = 0, bad_va = 0;
    CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "reserve label d2");
    CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "commit label d2");

    comp_set_fail(60, 1);
    ID3D12PipelineState *pso_bad_cs = make_cs_pso(&e, 60);
    ID3D12PipelineState *pso_good_cs = make_cs_pso(&e, 61);
    CHECK(pso_bad_cs && pso_good_cs, "make CS PSOs d2");
    // Force PSO 60 to finish failing before recording cl2.
    (void)gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)pso_bad_cs, "d2_pre");
    (void)gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)pso_good_cs, "d2_pre");

    void *a2 = NULL, *l2_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a2) == S_OK, "a2");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2, NULL, &IID_ID3D12GraphicsCommandList6, &l2_v) == S_OK, "l2");
    ID3D12CommandAllocator *ca2 = (ID3D12CommandAllocator *)a2;
    ID3D12GraphicsCommandList6 *cl2 = (ID3D12GraphicsCommandList6 *)l2_v;
    cl2->v->SetComputeRootSignature(cl2, e.rs);
    cl2->v->SetPipelineState(cl2, pso_bad_cs);
    cl2->v->Dispatch(cl2, 1, 1, 1);
    cl2->v->SetPipelineState(cl2, pso_good_cs);
    cl2->v->Dispatch(cl2, 1, 1, 1);
    CHECK(gfxListWriteLabel(cl2, label_va, 4, 0xDEADBEEFu) == S_OK, "write label d2");
    CHECK(cl2->v->Close(cl2) == S_OK, "cl2 Close");

    void *lists2[1] = { cl2 };
    q->v->ExecuteCommandLists(q, 1, lists2);
    execDrain(e.exec);
    uint32_t label_val = 0;
    CHECK(memHostRead(e.mem, label_va, &label_val, 4, &bad_va), "read label d2");
    CHECK(label_val == 0, "Test (d2) K3: already-failed PSO ran downstream label (0x%x)", label_val);
    CHECK(gfxDropCounts(e.dev).failed_disp >= 1, "Test (d2) K3: failed_disp did not increment");
    CHECK(e.gfx_faults >= 1 && e.exec_faults >= 1 && execFaultCounts(e.exec).pso_failed >= 1 && !execIsDead(e.exec),
          "Test (d2) D11: expected scoped gfx+exec pso-failed (gf=%u ef=%u dead=%d)",
          e.gfx_faults, e.exec_faults, execIsDead(e.exec));

    cl2->v->Release(cl2); ca2->v->Release(ca2);
    pso_good_cs->v->Release(pso_good_cs); pso_bad_cs->v->Release(pso_bad_cs);
    memDecommit(e.mem, label_va, MEM_PAGE); memRelease(e.mem, label_va, MEM_PAGE);
    q->v->Release(q);
    env_destroy(&e);
  }

  // d3: Graphics PSO compile failure refuses whole submission & faults terminally
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d3 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    uint64_t label_va = 0, bad_va = 0;
    CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "reserve label d3");
    CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "commit label d3");

    comp_set_fail(62, 1);
    ID3D12PipelineState *pso_bad_gfx = make_gfx_pso(&e, 62, 63);
    ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
    CHECK(pso_bad_gfx && rtv_res, "make_gfx_pso / rtv_res d3");
    D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
    void *dheap_v = NULL;
    CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &dheap_v) == S_OK, "rtv heap d3");
    ID3D12DescriptorHeap *dheap = (ID3D12DescriptorHeap *)dheap_v;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
    dheap->v->GetCPUDescriptorHandleForHeapStart(dheap, &rtv_h);
    e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);

    void *a3 = NULL, *l3_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a3) == S_OK, "a3");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a3, NULL, &IID_ID3D12GraphicsCommandList6, &l3_v) == S_OK, "l3");
    ID3D12CommandAllocator *ca3 = (ID3D12CommandAllocator *)a3;
    ID3D12GraphicsCommandList6 *cl3 = (ID3D12GraphicsCommandList6 *)l3_v;
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl3->v->RSSetViewports(cl3, 1, &vp);
    cl3->v->RSSetScissorRects(cl3, 1, &sc);
    cl3->v->OMSetRenderTargets(cl3, 1, &rtv_h, 0, NULL);
    cl3->v->IASetPrimitiveTopology(cl3, 4);
    cl3->v->SetGraphicsRootSignature(cl3, e.rs);
    cl3->v->SetPipelineState(cl3, pso_bad_gfx);
    cl3->v->DrawInstanced(cl3, 3, 1, 0, 0);
    CHECK(gfxListWriteLabel(cl3, label_va, 4, 0x12345678u) == S_OK, "write label d3");
    CHECK(cl3->v->Close(cl3) == S_OK, "cl3 Close");

    void *lists3[1] = { cl3 };
    q->v->ExecuteCommandLists(q, 1, lists3);
    execDrain(e.exec);
    uint32_t label_val = 0;
    CHECK(memHostRead(e.mem, label_va, &label_val, 4, &bad_va), "read label d3");
    CHECK(label_val == 0, "Test (d3) K3: failed graphics PSO ran downstream label (0x%x)", label_val);
    CHECK(gfxDropCounts(e.dev).failed_draw >= 1, "Test (d3) K3: failed_draw did not increment");
    CHECK(e.gfx_faults >= 1 && e.exec_faults >= 1 && execFaultCounts(e.exec).pso_failed >= 1 && !execIsDead(e.exec),
          "Test (d3) D11: expected scoped gfx+exec pso-failed for graphics PSO");

    cl3->v->Release(cl3); ca3->v->Release(ca3);
    dheap->v->Release(dheap); rtv_res->v->Release(rtv_res); pso_bad_gfx->v->Release(pso_bad_gfx);
    memDecommit(e.mem, label_va, MEM_PAGE); memRelease(e.mem, label_va, MEM_PAGE);
    q->v->Release(q);
    env_destroy(&e);
  }

  // d4: two lists [L0 (good, with an aliasing barrier), L1 (failed PSO)]: texActivate == 0, texSync == 0, L0 not submitted, execFault.
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d4 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Resource *texA = make_tex2d_rtv(&e);
    ID3D12PipelineState *pso_ok = make_cs_pso(&e, 64);
    comp_set_fail(65, 1);
    ID3D12PipelineState *pso_fail = make_cs_pso(&e, 65);
    CHECK(q && texA && pso_ok && pso_fail, "d4 objects");
    (void)gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)pso_ok, "d4_ok");

    void *a0_v = NULL, *l0_v = NULL, *a1_v = NULL, *l1_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a0_v) == S_OK, "d4 a0");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a0_v, NULL, &IID_ID3D12GraphicsCommandList6, &l0_v) == S_OK, "d4 l0");
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a1_v) == S_OK, "d4 a1");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a1_v, NULL, &IID_ID3D12GraphicsCommandList6, &l1_v) == S_OK, "d4 l1");
    ID3D12CommandAllocator *ca0 = (ID3D12CommandAllocator *)a0_v, *ca1 = (ID3D12CommandAllocator *)a1_v;
    ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)l0_v, *cl1 = (ID3D12GraphicsCommandList6 *)l1_v;

    D3D12_RESOURCE_BARRIER ab = {
      .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
      .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = texA },
    };
    cl0->v->ResourceBarrier(cl0, 1, &ab);
    cl0->v->SetComputeRootSignature(cl0, e.rs);
    cl0->v->SetPipelineState(cl0, pso_ok);
    cl0->v->Dispatch(cl0, 1, 1, 1);
    CHECK(cl0->v->Close(cl0) == S_OK, "d4 cl0 Close");

    cl1->v->SetComputeRootSignature(cl1, e.rs);
    cl1->v->SetPipelineState(cl1, pso_fail);
    cl1->v->Dispatch(cl1, 1, 1, 1);
    CHECK(cl1->v->Close(cl1) == S_OK, "d4 cl1 Close");

    tex_reset_counters();
    void *batch[2] = { cl0, cl1 };
    q->v->ExecuteCommandLists(q, 2, batch);
    execDrain(e.exec);

    pthread_mutex_lock(&g_tex.mu);
    uint64_t act = g_tex.activate_calls, syncs = g_tex.sync_calls;
    pthread_mutex_unlock(&g_tex.mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(act == 0, "Test (d4) H1: L0 texActivate ran (%llu) despite L1 PSO failure!", (unsigned long long)act);
    CHECK(syncs == 0, "Test (d4) H1: L0 texSync ran (%llu) despite L1 PSO failure!", (unsigned long long)syncs);
    CHECK(disps == 0, "Test (d4) H1: L0 dispatch ran (%llu) despite L1 PSO failure!", (unsigned long long)disps);
    CHECK(e.gfx_faults >= 1 && e.exec_faults >= 1 && execFaultCounts(e.exec).pso_failed >= 1 && !execIsDead(e.exec),
          "Test (d4) D11: expected scoped pso-failed on two-list batch (gf=%u ef=%u dead=%d)",
          e.gfx_faults, e.exec_faults, execIsDead(e.exec));

    cl1->v->Release(cl1); ca1->v->Release(ca1);
    cl0->v->Release(cl0); ca0->v->Release(ca0);
    pso_fail->v->Release(pso_fail); pso_ok->v->Release(pso_ok);
    texA->v->Release(texA); q->v->Release(q);
    env_destroy(&e);
  }

  // d5: a passing failure of the compiler service: one is tried again after 50 ms and succeeds; two in a row fail.
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d5a failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    comp_set_transient(66, 1); // fail once with XPC interrupted, succeed on retry
    ID3D12PipelineState *pso = make_cs_pso(&e, 66);
    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "d5a a");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "d5a l");
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "d5a Close");

    void *lists[1] = { cl };
    q->v->ExecuteCommandLists(q, 1, lists);
    execDrain(e.exec);

    pthread_mutex_lock(&g_comp.mu);
    uint32_t att = g_comp.sh[66].attempts;
    pthread_mutex_unlock(&g_comp.mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(att == 2, "Test (d5a) H1 retry: expected 2 compile attempts (1 + 1 retry), got %u", att);
    CHECK(disps == 1, "Test (d5a) H1 retry: dispatch should succeed after 1 transient retry (disps=%llu)", (unsigned long long)disps);
    CHECK(e.gfx_faults == 0 && e.exec_faults == 0 && !execIsDead(e.exec), "Test (d5a) H1 retry: unexpected fault");

    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso); q->v->Release(q);
    env_destroy(&e);
  }
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init d5b failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    comp_set_transient(67, 2); // fail both initial attempt AND the single 50ms retry
    ID3D12PipelineState *pso = make_cs_pso(&e, 67);
    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "d5b a");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "d5b l");
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "d5b Close");

    void *lists[1] = { cl };
    q->v->ExecuteCommandLists(q, 1, lists);
    execDrain(e.exec);

    pthread_mutex_lock(&g_comp.mu);
    uint32_t att = g_comp.sh[67].attempts;
    pthread_mutex_unlock(&g_comp.mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(att == 2, "Test (d5b) H1 retry cap: expected exactly 2 attempts (1 + 1 retry), got %u", att);
    CHECK(disps == 0, "Test (d5b) H1 retry cap: failed dispatch must not run");
    CHECK(e.gfx_faults >= 1 && e.exec_faults >= 1 && execFaultCounts(e.exec).pso_failed >= 1 && !execIsDead(e.exec),
          "Test (d5b) D11 retry cap: scoped pso-failed expected after 1 failed retry");

    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso); q->v->Release(q);
    env_destroy(&e);
  }
  if (g_fails == f0) printf("PASS test_d_k3_fail_loud\n");
}

// (e): exec.c refuses pipeline==0 and dead handles also without EXEC_CHECK_FATAL, and never holds queue 0.

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int done;
} DoneWait;

static void on_stream_done(ExecStream *s, void *ctx) {
  DoneWait *w = (DoneWait *)ctx;
  pthread_mutex_lock(&w->mu);
  w->done = 1;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
}

static void test_e_q2_exec_fail_loud(void) {
  unsigned f0 = g_fails;
  // e1: pipeline == 0 (unready handle reaching exec.c) with flags == 0 (not EXEC_CHECK_FATAL)
  {
    Env e;
    CHECK(env_init(&e, 0u /* flags=0 */), "env_init e1 failed");
    DoneWait dw = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    ExecOp op = { EXEC_OP_DISPATCH, 0 };
    ExecBind bind = {0};
    ExecDispatch disp = { .pipeline = 0, .bind = 0, .count = {1, 1, 1} };
    ExecStream s = {
      .version = EXEC_VERSION,
      .nops = 1, .ops = &op,
      .ndispatches = 1, .dispatches = &disp,
      .nbinds = 1, .binds = &bind,
      .done = on_stream_done, .ctx = &dw,
    };
    CHECK(execSubmit(e.exec, 0, &s) != 0, "execSubmit e1");
    pthread_mutex_lock(&dw.mu);
    while (!dw.done) pthread_cond_wait(&dw.cv, &dw.mu);
    pthread_mutex_unlock(&dw.mu);
    execDrain(e.exec);

    pthread_mutex_lock(&e.fault_mu);
    uint32_t ef = e.exec_faults;
    char ename[64], edet[256];
    snprintf(ename, sizeof ename, "%s", e.last_exec_fault_name);
    snprintf(edet, sizeof edet, "%s", e.last_exec_fault_detail);
    pthread_mutex_unlock(&e.fault_mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(ef >= 1, "Test (e1) Q-2: unready pipeline==0 did NOT fire execFault when flags==0!");
    CHECK(strstr(ename, "refused-stream") != NULL || strstr(ename, "dead-handle") != NULL,
          "Test (e1) Q-2: unexpected fault name '%s' (%s)", ename, edet);
    CHECK(disps == 0, "Test (e1) Q-2: unready pipeline dispatch executed (%llu)!", (unsigned long long)disps);
    CHECK(execFaultCounts(e.exec).refused_stream >= 1 && !execIsDead(e.exec),
          "Test (e1) D11: refused-stream must be counted & scoped (dead=%d)", execIsDead(e.exec));

    pthread_mutex_destroy(&dw.mu);
    pthread_cond_destroy(&dw.cv);
    env_destroy(&e);
  }

  // e2: invalid/bogus pipeline handle reaching exec.c with flags == 0
  {
    Env e;
    CHECK(env_init(&e, 0u /* flags=0 */), "env_init e2 failed");
    DoneWait dw = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    ExecOp op = { EXEC_OP_DISPATCH, 0 };
    ExecBind bind = {0};
    ExecDispatch disp = { .pipeline = 0x00DEADu, .bind = 0, .count = {1, 1, 1} };
    ExecStream s = {
      .version = EXEC_VERSION,
      .nops = 1, .ops = &op,
      .ndispatches = 1, .dispatches = &disp,
      .nbinds = 1, .binds = &bind,
      .done = on_stream_done, .ctx = &dw,
    };
    CHECK(execSubmit(e.exec, 0, &s) != 0, "execSubmit e2");
    pthread_mutex_lock(&dw.mu);
    while (!dw.done) pthread_cond_wait(&dw.cv, &dw.mu);
    pthread_mutex_unlock(&dw.mu);
    execDrain(e.exec);

    pthread_mutex_lock(&e.fault_mu);
    uint32_t ef = e.exec_faults;
    char ename[64];
    snprintf(ename, sizeof ename, "%s", e.last_exec_fault_name);
    pthread_mutex_unlock(&e.fault_mu);

    CHECK(ef >= 1 && strcmp(ename, "dead-handle") == 0,
          "Test (e2) Q-2: invalid pipeline handle must fault dead-handle (ef=%u name='%s')", ef, ename);

    pthread_mutex_destroy(&dw.mu);
    pthread_cond_destroy(&dw.cv);
    env_destroy(&e);
  }

  // e3 & e4: graphics & mesh EXEC_OP_PASS with pipeline == 0 reaching exec.c with flags == 0
  for (int is_mesh = 0; is_mesh <= 1; is_mesh++) {
    Env e;
    CHECK(env_init(&e, 0u /* flags=0 */), "env_init e3/e4 failed");
    DoneWait dw = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    ExecOp op = { EXEC_OP_PASS, 0 };
    ExecPass pass = { .width = 64, .height = 64, .layers = 1, .first_draw = 0, .draws = 1 };
    ExecDraw draw = {
      .pipeline = 0,
      .flags = is_mesh ? EXEC_DRAW_MESH : 0u,
      .raster = 0, .bind = 0,
      .count = {3, 1, 1}, .instances = 1,
    };
    ExecRaster rast = { .viewport = {0, 0, 64, 64, 0, 1}, .scissor = {0, 0, 64, 64}, .topology = 3 };
    ExecBind bind = {0};
    ExecStream s = {
      .version = EXEC_VERSION,
      .nops = 1, .ops = &op,
      .npasses = 1, .passes = &pass,
      .ndraws = 1, .draws = &draw,
      .nrasters = 1, .rasters = &rast,
      .nbinds = 1, .binds = &bind,
      .done = on_stream_done, .ctx = &dw,
    };
    CHECK(execSubmit(e.exec, 0, &s) != 0, "execSubmit e%d", is_mesh ? 4 : 3);
    pthread_mutex_lock(&dw.mu);
    while (!dw.done) pthread_cond_wait(&dw.cv, &dw.mu);
    pthread_mutex_unlock(&dw.mu);
    execDrain(e.exec);

    pthread_mutex_lock(&e.fault_mu);
    uint32_t ef = e.exec_faults;
    char ename[64];
    snprintf(ename, sizeof ename, "%s", e.last_exec_fault_name);
    pthread_mutex_unlock(&e.fault_mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t draws = g_edev->draws_executed;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(ef >= 1 && strcmp(ename, "refused-stream") == 0,
          "Test (e%d) Q-2: %s EXEC_OP_PASS pipeline==0 must fault refused-stream (ef=%u '%s')",
          is_mesh ? 4 : 3, is_mesh ? "mesh" : "graphics", ef, ename);
    CHECK(draws == 0, "Test (e%d) Q-2: draw executed despite pipeline==0", is_mesh ? 4 : 3);
    CHECK(execFaultCounts(e.exec).refused_stream >= 1 && !execIsDead(e.exec),
          "Test (e%d) D11: refused-stream must be counted & scoped (dead=%d)", is_mesh ? 4 : 3, execIsDead(e.exec));

    pthread_mutex_destroy(&dw.mu);
    pthread_cond_destroy(&dw.cv);
    env_destroy(&e);
  }
  if (g_fails == f0) printf("PASS test_e_q2_exec_fail_loud\n");
}

// Test (g): Multi-thread concurrent wait on same cold graphics PSO + resubmission

static void test_g_shared_cold_gfx_pso_and_resubmit(void) {
  unsigned f0 = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init g failed");
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
  CHECK(q0 && q1 && rtv_res, "queues/rtv");

  D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
  void *dheap_v = NULL;
  CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &dheap_v) == S_OK, "rtv heap");
  ID3D12DescriptorHeap *dheap = (ID3D12DescriptorHeap *)dheap_v;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
  dheap->v->GetCPUDescriptorHandleForHeapStart(dheap, &rtv_h);
  e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);

  // Hold VS 70 (graphics PSO: VS 70 + PS 71).
  comp_set_hold(70, 1);
  ID3D12PipelineState *pso_gfx = make_gfx_pso(&e, 70, 71);
  CHECK(pso_gfx != NULL, "make_gfx_pso(70, 71)");

  // Record TWO independent command lists both referencing the same cold graphics PSO.
  void *a0_v = NULL, *l0_v = NULL, *a1_v = NULL, *l1_v = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a0_v) == S_OK, "a0");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a0_v, NULL, &IID_ID3D12GraphicsCommandList6, &l0_v) == S_OK, "l0");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a1_v) == S_OK, "a1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a1_v, NULL, &IID_ID3D12GraphicsCommandList6, &l1_v) == S_OK, "l1");
  ID3D12CommandAllocator *ca0 = (ID3D12CommandAllocator *)a0_v;
  ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)l0_v;
  ID3D12CommandAllocator *ca1 = (ID3D12CommandAllocator *)a1_v;
  ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)l1_v;

  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  D3D12_RESOURCE_BARRIER ab = {
    .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
    .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = rtv_res },
  };
  ID3D12GraphicsCommandList6 *cls[2] = { cl0, cl1 };
  for (int i = 0; i < 2; i++) {
    cls[i]->v->ResourceBarrier(cls[i], 1, &ab);
    cls[i]->v->RSSetViewports(cls[i], 1, &vp);
    cls[i]->v->RSSetScissorRects(cls[i], 1, &sc);
    cls[i]->v->OMSetRenderTargets(cls[i], 1, &rtv_h, 0, NULL);
    cls[i]->v->IASetPrimitiveTopology(cls[i], 4);
    cls[i]->v->SetGraphicsRootSignature(cls[i], e.rs);
    cls[i]->v->SetPipelineState(cls[i], pso_gfx);
    cls[i]->v->DrawInstanced(cls[i], 3, 1, 0, 0);
    CHECK(cls[i]->v->Close(cls[i]) == S_OK, "cl%d Close", i);
  }

  comp_wait_started(70);
  tex_reset_counters();
  pthread_mutex_lock(&g_edev->mu);
  g_edev->first_ops_seq = 0; g_edev->ops_calls = 0; g_edev->draws_executed = 0;
  pthread_mutex_unlock(&g_edev->mu);

  // Two threads simultaneously call ExecuteCommandLists on the same cold graphics PSO.
  SubmitArgs s0 = { .q = q0, .cl = cl0 };
  SubmitArgs s1 = { .q = q1, .cl = cl1 };
  pthread_t t0, t1;
  CHECK(pthread_create(&t0, NULL, submit_thread_fn, &s0) == 0, "t0");
  CHECK(pthread_create(&t1, NULL, submit_thread_fn, &s1) == 0, "t1");
  wait_pso_waiters(&e, 2);

  // Drop caller's COM ref to pso_gfx while both threads are waiting.
  pso_gfx->v->Release(pso_gfx);
  pso_gfx = NULL;

  // Release VS 70 -> broadcast wakes both t0 and t1 cleanly.
  comp_set_hold(70, 0);
  pthread_join(t0, NULL);
  pthread_join(t1, NULL);
  execDrain(e.exec);

  pthread_mutex_lock(&g_comp.mu);
  uint64_t vs_done = g_comp.sh[70].done_seq;
  pthread_mutex_unlock(&g_comp.mu);
  pthread_mutex_lock(&g_tex.mu);
  uint64_t act_calls = g_tex.activate_calls, first_act = g_tex.first_activate_seq;
  uint64_t sync_calls = g_tex.sync_calls, first_sync = g_tex.first_sync_seq;
  pthread_mutex_unlock(&g_tex.mu);
  pthread_mutex_lock(&g_edev->mu);
  uint64_t ops_calls = g_edev->ops_calls, first_ops = g_edev->first_ops_seq;
  uint64_t draws2 = g_edev->draws_executed;
  pthread_mutex_unlock(&g_edev->mu);

  CHECK(verify_gate_ordering_invariant("test_g_shared_gfx", vs_done,
                                       act_calls, first_act, sync_calls, first_sync, ops_calls, first_ops),
        "Test (g) shared graphics PSO gate ordering violated");
  CHECK(draws2 == 2, "Test (g): expected 2 draws from 2 concurrent waiters, got %llu", (unsigned long long)draws2);

  // The same command list (cl0) from 2 threads at once: the blob is never written, each submission patches its own copy (patchSubmitPso).
  SubmitArgs sc0 = { .q = q0, .cl = cl0 };
  SubmitArgs sc1 = { .q = q1, .cl = cl0 };
  pthread_t tc0, tc1;
  CHECK(pthread_create(&tc0, NULL, submit_thread_fn, &sc0) == 0, "tc0");
  CHECK(pthread_create(&tc1, NULL, submit_thread_fn, &sc1) == 0, "tc1");
  pthread_join(tc0, NULL);
  pthread_join(tc1, NULL);
  execDrain(e.exec);
  pthread_mutex_lock(&g_edev->mu);
  uint64_t draws4 = g_edev->draws_executed;
  pthread_mutex_unlock(&g_edev->mu);
  CHECK(draws4 == 4, "Test (g) concurrent same-list submit: expected 4 total draws, got %llu", (unsigned long long)draws4);
  CHECK(e.gfx_faults == 0 && e.exec_faults == 0, "Test (g): unexpected faults gfx=%u exec=%u", e.gfx_faults, e.exec_faults);

  cl1->v->Release(cl1); ca1->v->Release(ca1);
  cl0->v->Release(cl0); ca0->v->Release(ca0);
  dheap->v->Release(dheap); rtv_res->v->Release(rtv_res);
  q1->v->Release(q1); q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0) printf("PASS test_g_shared_cold_gfx_pso_and_resubmit\n");
}

// (h): rectangle lists (topology 17). h1) the rectangle form that is not ready holds ExecuteCommandLists until SHADER_OPT_RECT is built, then h_rect
// is used (!= p->h) h2) one that failed while it was pending at recording, h3) one that had failed before: both refuse the submission and never fall
// back to p->h

static void test_h_rect_variant_consistency(void) {
  unsigned f0 = g_fails;

  // h1: Cold rect variant succeeds
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init h1 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
    D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
    void *dh_v = NULL;
    CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &dh_v) == S_OK, "h1 dheap");
    ID3D12DescriptorHeap *dh = (ID3D12DescriptorHeap *)dh_v;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
    dh->v->GetCPUDescriptorHandleForHeapStart(dh, &rtv_h);
    e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);

    // Hold only the SHADER_OPT_RECT compile of VS 75; base VS+PS compiles immediately.
    comp_set_hold_rect(75, 1);
    ID3D12PipelineState *pso = make_gfx_pso(&e, 75, 76);
    CHECK(pso != NULL, "h1 pso");
    CHECK(gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)pso, "h1_base") == S_OK, "h1 base ensure");
    ExecHandle base_h = ((GfxPso *)pso)->h;
    CHECK(base_h != 0, "h1 base_h non-zero");

    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "h1 a");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "h1 l");
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    D3D12_RESOURCE_BARRIER ab = {
      .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
      .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = rtv_res },
    };
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl->v->ResourceBarrier(cl, 1, &ab);
    cl->v->RSSetViewports(cl, 1, &vp);
    cl->v->RSSetScissorRects(cl, 1, &sc);
    cl->v->OMSetRenderTargets(cl, 1, &rtv_h, 0, NULL);
    cl->v->IASetPrimitiveTopology(cl, 17); // D3D_PRIMITIVE_TOPOLOGY_RECTLIST
    cl->v->SetGraphicsRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    CHECK(cl->v->Close(cl) == S_OK, "h1 Close");

    comp_wait_rect_started(75);
    tex_reset_counters();
    pthread_mutex_lock(&g_edev->mu);
    g_edev->first_ops_seq = 0; g_edev->ops_calls = 0; g_edev->draws_executed = 0; g_edev->last_draw_pipe = 0;
    pthread_mutex_unlock(&g_edev->mu);

    SubmitArgs sa = { .q = q, .cl = cl };
    pthread_t t;
    CHECK(pthread_create(&t, NULL, submit_thread_fn, &sa) == 0, "h1 t");
    wait_pso_waiters(&e, 1);

    pthread_mutex_lock(&g_tex.mu);
    uint64_t act_held = g_tex.activate_calls;
    pthread_mutex_unlock(&g_tex.mu);
    CHECK(act_held == 0 && atomic_load_explicit(&sa.returned, memory_order_acquire) == 0,
          "Test (h1) H2: cold rect variant did not block ExecuteCommandLists before texActivate");

    comp_set_hold_rect(75, 0);
    pthread_join(t, NULL);
    execDrain(e.exec);

    pthread_mutex_lock(&g_comp.mu);
    uint64_t rect_done_seq = g_comp.sh[75].rect_done_seq;
    pthread_mutex_unlock(&g_comp.mu);
    pthread_mutex_lock(&g_tex.mu);
    uint64_t act = g_tex.activate_calls, first_act = g_tex.first_activate_seq;
    uint64_t syncs = g_tex.sync_calls, first_sync = g_tex.first_sync_seq;
    pthread_mutex_unlock(&g_tex.mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t ops = g_edev->ops_calls, first_ops = g_edev->first_ops_seq;
    uint64_t draws = g_edev->draws_executed;
    ExecHandle used_pipe = g_edev->last_draw_pipe;
    pthread_mutex_unlock(&g_edev->mu);

    CHECK(verify_gate_ordering_invariant("test_h1_cold_rect", rect_done_seq,
                                         act, first_act, syncs, first_sync, ops, first_ops),
          "Test (h1) H2: cold rect gate ordering violated");
    CHECK(draws == 1 && used_pipe != 0 && used_pipe != base_h,
          "Test (h1) H2: expected rect draw using distinct h_rect (draws=%llu pipe=%u base=%u)",
          (unsigned long long)draws, used_pipe, base_h);
    CHECK(e.gfx_faults == 0 && e.exec_faults == 0, "Test (h1) H2: unexpected faults");

    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso);
    dh->v->Release(dh); rtv_res->v->Release(rtv_res); q->v->Release(q);
    env_destroy(&e);
  }

  // h2 and h3: the triangle form p->h is good, the rectangle form fails (p->h_rect == 0). Neither path may fall back to p->h.
  for (int ready_at_record = 0; ready_at_record <= 1; ready_at_record++) {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init h2/h3 failed");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
    D3D12_DESCRIPTOR_HEAP_DESC hd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
    void *dh_v = NULL;
    CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &dh_v) == S_OK, "h23 dheap");
    ID3D12DescriptorHeap *dh = (ID3D12DescriptorHeap *)dh_v;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
    dh->v->GetCPUDescriptorHandleForHeapStart(dh, &rtv_h);
    e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);

    uint32_t vs_id = ready_at_record ? 79u : 77u;
    uint32_t ps_id = ready_at_record ? 80u : 78u;
    ID3D12PipelineState *pso = make_gfx_pso(&e, vs_id, ps_id);
    CHECK(pso != NULL, "h23 pso");
    // Ensure base triangle variant SUCCEEDS first so p->h != 0.
    CHECK(gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)pso, "h23_base") == S_OK, "h23 base ensure");
    CHECK(((GfxPso *)pso)->h != 0, "h23 base p->h must be non-zero");

    // Now the rectangle form fails to compile.
    comp_set_fail(vs_id, 1);
    if (ready_at_record) {
      // Pre-run rect compile so rect_done == 1 && h_rect == 0 before DrawInstanced records.
      ExecHandle rh = gfxPsoHandle((GfxDevice *)e.dev, (GfxPso *)pso, 1, "h3_pre");
      CHECK(rh == 0, "Test (h3) H2: gfxPsoHandle(want_rect=1) MUST return 0 on failed rect, NOT base p->h (%u)!", rh);
    }

    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "h23 a");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "h23 l");
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl->v->RSSetViewports(cl, 1, &vp);
    cl->v->RSSetScissorRects(cl, 1, &sc);
    cl->v->OMSetRenderTargets(cl, 1, &rtv_h, 0, NULL);
    cl->v->IASetPrimitiveTopology(cl, 17); // RECTLIST
    cl->v->SetGraphicsRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    CHECK(cl->v->Close(cl) == S_OK, "h23 Close");

    void *lists[1] = { cl };
    q->v->ExecuteCommandLists(q, 1, lists);
    execDrain(e.exec);

    pthread_mutex_lock(&g_edev->mu);
    uint64_t draws = g_edev->draws_executed;
    pthread_mutex_unlock(&g_edev->mu);

    const char *lbl = ready_at_record ? "h3_ready_at_record" : "h2_pending_at_record";
    CHECK(draws == 0, "Test (%s) H2: failed rect variant silently fell back and executed draw!", lbl);
    CHECK(gfxDropCounts(e.dev).failed_draw >= 1, "Test (%s) H2: failed_draw did not increment", lbl);
    CHECK(e.gfx_faults >= 1 && e.exec_faults >= 1 && execFaultCounts(e.exec).pso_failed >= 1 && !execIsDead(e.exec),
          "Test (%s) D11: expected scoped K3 pso-failed fault (gf=%u ef=%u dead=%d)",
          lbl, e.gfx_faults, e.exec_faults, execIsDead(e.exec));

    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso);
    dh->v->Release(dh); rtv_res->v->Release(rtv_res); q->v->Release(q);
    env_destroy(&e);
  }
  if (g_fails == f0) printf("PASS test_h_rect_variant_consistency\n");
}

// (i): a pipeline that is finished only after a remap. While submission A (an aliasing barrier and a PSO that is not ready) sleeps in gfxPsoWaitAll,
// an execMapAsync remap and a ready submission B on q1 complete and see nothing of A's texActivate; then A activates and runs.

static void on_map_done(void *ctx) {
  DoneWait *w = (DoneWait *)ctx;
  pthread_mutex_lock(&w->mu);
  w->done = 1;
  pthread_cond_broadcast(&w->cv);
  pthread_mutex_unlock(&w->mu);
}

static void test_i_remap_ordering_while_gated(void) {
  unsigned f0 = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "env_init i failed");
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12Resource *texA = make_tex2d_rtv(&e);
  CHECK(q0 && q1 && texA, "i objects");

  uint64_t label_va = 0, remap_va = 0, bad_va = 0;
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "i reserve label");
  CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "i commit label");
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &remap_va) == MEM_OK, "i reserve remap");
  CHECK(memCommit(e.mem, remap_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "i commit remap");

  comp_set_hold(85, 1);
  ID3D12PipelineState *psoA = make_cs_pso(&e, 85);
  ID3D12PipelineState *psoB = make_cs_pso(&e, 86);
  CHECK(psoA && psoB, "i psos");

  void *a0_v = NULL, *l0_v = NULL, *a1_v = NULL, *l1_v = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a0_v) == S_OK, "i a0");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a0_v, NULL, &IID_ID3D12GraphicsCommandList6, &l0_v) == S_OK, "i l0");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a1_v) == S_OK, "i a1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a1_v, NULL, &IID_ID3D12GraphicsCommandList6, &l1_v) == S_OK, "i l1");
  ID3D12CommandAllocator *ca0 = (ID3D12CommandAllocator *)a0_v, *ca1 = (ID3D12CommandAllocator *)a1_v;
  ID3D12GraphicsCommandList6 *clA = (ID3D12GraphicsCommandList6 *)l0_v, *clB = (ID3D12GraphicsCommandList6 *)l1_v;

  // Submission A: aliasing barrier (texActivate(texA)) + cold PSO 85 + labelA
  D3D12_RESOURCE_BARRIER ab = {
    .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
    .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = texA },
  };
  clA->v->ResourceBarrier(clA, 1, &ab);
  clA->v->SetComputeRootSignature(clA, e.rs);
  clA->v->SetPipelineState(clA, psoA);
  clA->v->Dispatch(clA, 1, 1, 1);
  CHECK(gfxListWriteLabel(clA, label_va, 4, 0xAAAAAAAAu) == S_OK, "i labelA");
  CHECK(clA->v->Close(clA) == S_OK, "i clA Close");

  // Submission B: ready PSO 86 + labelB
  clB->v->SetComputeRootSignature(clB, e.rs);
  clB->v->SetPipelineState(clB, psoB);
  clB->v->Dispatch(clB, 1, 1, 1);
  CHECK(gfxListWriteLabel(clB, label_va + 4, 4, 0xBBBBBBBBu) == S_OK, "i labelB");
  CHECK(clB->v->Close(clB) == S_OK, "i clB Close");

  comp_wait_started(85);
  tex_reset_counters();

  // Thread 1 runs submission A, which must be asleep inside gfxPsoWaitAll.
  SubmitArgs sa = { .q = q0, .cl = clA };
  pthread_t t1;
  CHECK(pthread_create(&t1, NULL, submit_thread_fn, &sa) == 0, "i t1");
  wait_pso_waiters(&e, 1);

  // While A is gated on cold PSO 85, execute a concurrent GPU VA remap (execMapAsync) AND q1 submission B.
  DoneWait mw = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
  uint32_t pg = memPageAt(e.mem, remap_va);
  ExecMap em = { .va = remap_va, .first_page = 0, .pages = 1 };
  CHECK(execMapAsync(e.exec, &em, 1, &pg, 1, on_map_done, &mw) != 0, "i execMapAsync");
  pthread_mutex_lock(&mw.mu);
  while (!mw.done) pthread_cond_wait(&mw.cv, &mw.mu);
  pthread_mutex_unlock(&mw.mu);

  void *listsB[1] = { clB };
  q1->v->ExecuteCommandLists(q1, 1, listsB);
  CHECK(execWaitIdleNoFault(e.exec, 500000000ull) != 0, "Test (i) M3: remap/q1 stalled while A was gated");

  uint32_t valA = 0, valB = 0;
  CHECK(memHostRead(e.mem, label_va, &valA, 4, &bad_va), "i read valA");
  CHECK(memHostRead(e.mem, label_va + 4, &valB, 4, &bad_va), "i read valB");
  pthread_mutex_lock(&g_tex.mu);
  uint64_t act_during_remap = g_tex.activate_calls;
  pthread_mutex_unlock(&g_tex.mu);
  pthread_mutex_lock(&g_mem.mu);
  uint64_t map_calls = g_mem.map_calls, remap_seq = g_mem.last_map_seq;
  pthread_mutex_unlock(&g_mem.mu);

  CHECK(map_calls >= 1 && remap_seq > 0, "Test (i) M3: execMapAsync did not run memGpuMap");
  CHECK(act_during_remap == 0, "Test (i) M3: A's texActivate leaked BEFORE remap completed (%llu)!", (unsigned long long)act_during_remap);
  CHECK(valB == 0xBBBBBBBBu && valA == 0, "Test (i) M3: expected B done (0x%x) and A still gated (0x%x)", valB, valA);

  // Now PSO 85 is let go -> A activates and runs after the remap.
  comp_set_hold(85, 0);
  pthread_join(t1, NULL);
  execDrain(e.exec);

  CHECK(memHostRead(e.mem, label_va, &valA, 4, &bad_va), "i read valA after");
  pthread_mutex_lock(&g_comp.mu);
  uint64_t psoA_done_seq = g_comp.sh[85].done_seq;
  pthread_mutex_unlock(&g_comp.mu);
  pthread_mutex_lock(&g_tex.mu);
  uint64_t act_after = g_tex.activate_calls, first_act = g_tex.first_activate_seq;
  pthread_mutex_unlock(&g_tex.mu);

  CHECK(valA == 0xAAAAAAAAu, "Test (i) M3: A did not complete after PSO 85 finished (0x%x)", valA);
  CHECK(act_after == 1 && first_act > remap_seq && first_act > psoA_done_seq,
        "Test (i) M3: A's texActivate (seq=%llu) must strictly follow BOTH remap (seq=%llu) and PSO compile (seq=%llu)",
        (unsigned long long)first_act, (unsigned long long)remap_seq, (unsigned long long)psoA_done_seq);
  CHECK(e.gfx_faults == 0 && e.exec_faults == 0, "Test (i) M3: unexpected faults");

  pthread_mutex_destroy(&mw.mu); pthread_cond_destroy(&mw.cv);
  clB->v->Release(clB); ca1->v->Release(ca1);
  clA->v->Release(clA); ca0->v->Release(ca0);
  psoB->v->Release(psoB); psoA->v->Release(psoA);
  memDecommit(e.mem, remap_va, MEM_PAGE); memRelease(e.mem, remap_va, MEM_PAGE);
  memDecommit(e.mem, label_va, MEM_PAGE); memRelease(e.mem, label_va, MEM_PAGE);
  texA->v->Release(texA); q1->v->Release(q1); q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0) printf("PASS test_i_remap_ordering_while_gated\n");
}

// (f): --neg. 1) A stream with pipeline==0 goes straight to exec.c (flags=0), as if the gate were missing. 2) An ExecuteCommandLists waits while
// texActivate is called too early on g_tex; verify_gate_ordering_invariant must see it. Returns 1 when both are caught, else 0.

static int run_neg_control(void) {
  int caught_exec = 0;
  int caught_order = 0;

  // Fault 1: without the gate pipeline==0 reaches the real exec.c, and the submission must not count as healthy.
  {
    Env e;
    if (!env_init(&e, 0u)) return 0;
    DoneWait dw = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    ExecOp op = { EXEC_OP_DISPATCH, 0 };
    ExecBind bind = {0};
    ExecDispatch disp = { .pipeline = 0, .bind = 0, .count = {1, 1, 1} };
    ExecStream s = {
      .version = EXEC_VERSION,
      .nops = 1, .ops = &op,
      .ndispatches = 1, .dispatches = &disp,
      .nbinds = 1, .binds = &bind,
      .done = on_stream_done, .ctx = &dw,
    };
    if (execSubmit(e.exec, 0, &s) != 0) {
      pthread_mutex_lock(&dw.mu);
      while (!dw.done) pthread_cond_wait(&dw.cv, &dw.mu);
      pthread_mutex_unlock(&dw.mu);
      execDrain(e.exec);
    }
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);
    int healthy = (e.exec_faults == 0 && !execIsDead(e.exec) && disps == 1);
    if (!healthy) caught_exec = 1;
    pthread_mutex_destroy(&dw.mu);
    pthread_cond_destroy(&dw.cv);
    env_destroy(&e);
  }

  // 2: texActivate comes while the submission waits -> verify_gate_ordering_invariant must fail on the recorded order.
  {
    Env e;
    if (!env_init(&e, EXEC_CHECK_FATAL)) return 0;
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
    ID3D12Resource *texA = make_tex2d_rtv(&e);
    comp_set_hold(90, 1);
    ID3D12PipelineState *pso = make_cs_pso(&e, 90);
    void *a_v = NULL, *l_v = NULL;
    e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &a_v);
    e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v);
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    D3D12_RESOURCE_BARRIER ab = {
      .Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING,
      .Aliasing = { .pResourceBefore = NULL, .pResourceAfter = texA },
    };
    cl->v->ResourceBarrier(cl, 1, &ab);
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);

    comp_wait_started(90);
    tex_reset_counters();
    SubmitArgs sa = { .q = q, .cl = cl };
    pthread_t t;
    pthread_create(&t, NULL, submit_thread_fn, &sa);
    wait_pso_waiters(&e, 1);

    // Inject a premature texActivate on real g_tex while PSO 90 is still compiling (simulates broken gate).
    texActivate(e.tex, 0);

    comp_set_hold(90, 0);
    pthread_join(t, NULL);
    execDrain(e.exec);

    pthread_mutex_lock(&g_comp.mu);
    uint64_t pso_done = g_comp.sh[90].done_seq;
    pthread_mutex_unlock(&g_comp.mu);
    pthread_mutex_lock(&g_tex.mu);
    uint64_t act = g_tex.activate_calls, first_act = g_tex.first_activate_seq;
    uint64_t syncs = g_tex.sync_calls, first_sync = g_tex.first_sync_seq;
    pthread_mutex_unlock(&g_tex.mu);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t ops = g_edev->ops_calls, first_ops = g_edev->first_ops_seq;
    pthread_mutex_unlock(&g_edev->mu);

    if (!verify_gate_ordering_invariant("neg_real_premature_activate", pso_done,
                                        act, first_act, syncs, first_sync, ops, first_ops)) {
      caught_order = 1;
    }

    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso);
    texA->v->Release(texA); q->v->Release(q);
    env_destroy(&e);
  }

  // 3: a compile that hangs must run into the time limit, count, refuse the batch (0 dispatches run, pso_failed >= 1) and never wait for ever.
  int caught_timeout = 0;
  {
    Env e;
    if (!env_init(&e, EXEC_CHECK_FATAL)) return 0;
    GfxDevice *gd = (GfxDevice *)e.dev;
    gfxDeviceSetPsoWaitTimeoutMs(gd, 60u);
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    comp_set_hold(92, 1);
    ID3D12PipelineState *pso = make_cs_pso(&e, 92);
    void *a_v = NULL, *l_v = NULL;
    e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_v);
    e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v);
    ID3D12CommandAllocator *ca = (ID3D12CommandAllocator *)a_v;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)l_v;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->Close(cl);

    void *lists[1] = { cl };
    uint64_t t0_neg = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    q->v->ExecuteCommandLists(q, 1, lists);
    uint64_t dt_neg_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0_neg) / 1000000ull;
    execDrain(e.exec);
    GfxPsoWaitStats ws = gfxPsoWaitStats(gd);
    pthread_mutex_lock(&g_edev->mu);
    uint64_t disps = g_edev->dispatches_executed;
    pthread_mutex_unlock(&g_edev->mu);
    int healthy = (ws.timeouts == 0 && e.exec_faults == 0 && disps == 1);
    if (!healthy && ws.timeouts == 1 && ws.timed_out_ops >= 1 && dt_neg_ms < 2000ull &&
        gfxDropCounts(e.dev).failed_disp >= 1 && disps == 0 && execFaultCounts(e.exec).pso_failed >= 1) caught_timeout = 1;

    comp_set_hold(92, 0);
    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso); q->v->Release(q);
    env_destroy(&e);
  }

  if (caught_exec && caught_order && caught_timeout) {
    fprintf(stderr, "NEG CONTROL DETECTED REAL BYPASSED-GATE/TIMEOUT VIOLATIONS (exec=%d order=%d timeout=%d, expected non-zero exit)\n",
            caught_exec, caught_order, caught_timeout);
    return 1;
  }
  fprintf(stderr, "ERROR: neg control failed to catch real violations (exec=%d order=%d timeout=%d)!\n",
          caught_exec, caught_order, caught_timeout);
  return 0;
}

// J: the key of the stage cache differs for TG64 (unset/0/1), FORCE_DUAL, GPU_TRIPWIRES, HW_RT_COMPILE, FAST_MATH, FAULT_TRAP and the toolchain's
// version, also from end to end on disk.

static int run_f4_key_probe(const char *cache_dir) {
  unsetenv("XNATIVE_NO_STAGE_CACHE");
  if (cache_dir && *cache_dir) setenv("XNATIVE_CACHE_DIR", cache_dir, 1);

  size_t len = 0;
  uint8_t *blob = make_fssm_shader(105, SHADER_STAGE_COMPUTE, &len);
  ShaderCompileOpts opt;
  memset(&opt, 0, sizeof opt);
  opt.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderEnvFlags();
  if (gfxNativeBindEnabled()) opt.flags |= SHADER_OPT_NATIVE_BIND;   // as stageEx does (on by default): the key of the file it writes
  char hex[65];
  gfxStageCacheKeyHex(hex, SHADER_STAGE_COMPUTE, &opt, NULL, blob, len);

  uint32_t attempts = 0;
  if (cache_dir && *cache_dir) {
    Env e;
    if (!env_init(&e, EXEC_CHECK_FATAL)) { free(blob); return 2; }
    D3D12_COMPUTE_PIPELINE_STATE_DESC d = {.pRootSignature = e.rs, .CS = {blob, len}};
    void *pso = NULL;
    HRESULT hr = e.dev->v->CreateComputePipelineState(e.dev, &d, &IID_ID3D12PipelineState, &pso);
    if (hr != S_OK || !pso) { env_destroy(&e); free(blob); return 3; }
    ID3D12PipelineState *p = (ID3D12PipelineState *)pso;
    HRESULT ehr = gfxPsoEnsure((GfxDevice *)e.dev, (GfxPso *)p, "f4_probe");
    if (ehr != S_OK) { p->v->Release(p); env_destroy(&e); free(blob); return 4; }
    pthread_mutex_lock(&g_comp.mu);
    attempts = g_comp.sh[105].attempts;
    pthread_mutex_unlock(&g_comp.mu);
    p->v->Release(p);
    env_destroy(&e);
  }
  printf("KEY=%s ATTEMPTS=%u FLAGS=0x%x\n", hex, attempts, opt.flags);
  free(blob);
  return 0;
}

// Deletes the stage files in dir and counts them. Anything else stays, so the rmdir after it fails.
static int drop_stage_files(const char *dir) {
  DIR *d = opendir(dir);
  int n = 0;
  for (struct dirent *de; d && (de = readdir(d)) != NULL;) {
    if (strlen(de->d_name) != 67u || strspn(de->d_name, "0123456789abcdef") != 64u || strcmp(de->d_name + 64, ".st")) continue;
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
    n += unlink(p) == 0;
  }
  if (d) closedir(d);
  return n;
}
static int run_probe_child(const char *exe, const char *cache_dir,
                           const char *tg64, const char *fdual, const char *tw, const char *hwrt,
                           const char *gpu_metal,
                           char out_key[65], uint32_t *out_attempts) {
  int pfd[2];
  if (pipe(pfd) != 0) return 0;
  pid_t pid = fork();
  if (pid < 0) { close(pfd[0]); close(pfd[1]); return 0; }
  if (pid == 0) {
    close(pfd[0]);
    dup2(pfd[1], 1);
    close(pfd[1]);
    unsetenv("XNATIVE_NO_STAGE_CACHE");
    unsetenv("XNATIVE_MSC_CS");
    unsetenv("XNATIVE_MSC_VS");
    unsetenv("XNATIVE_MSC_PS");
    unsetenv("XNATIVE_MSC_MESH");
    unsetenv("XNATIVE_TG64");
    unsetenv("XNATIVE_FORCE_DUAL");
    unsetenv("XNATIVE_GPU_TRIPWIRES");
    unsetenv("XNATIVE_HW_RT_COMPILE");
    if (tg64) setenv("XNATIVE_TG64", tg64, 1);
    if (fdual) setenv("XNATIVE_FORCE_DUAL", fdual, 1);
    if (tw) setenv("XNATIVE_GPU_TRIPWIRES", tw, 1);
    if (hwrt) setenv("XNATIVE_HW_RT_COMPILE", hwrt, 1);
    if (gpu_metal) setenv("GPU_METAL", gpu_metal, 1);
    execl(exe, exe, "--f4-key-probe", cache_dir ? cache_dir : "", (char *)NULL);
    _exit(127);
  }
  close(pfd[1]);
  char buf[512];
  size_t n = 0;
  while (n + 1 < sizeof buf) {
    ssize_t r = read(pfd[0], buf + n, sizeof buf - 1 - n);
    if (r > 0) n += (size_t)r;
    else break;
  }
  close(pfd[0]);
  buf[n] = 0;
  int st = 0;
  waitpid(pid, &st, 0);
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return 0;
  const char *kp = strstr(buf, "KEY=");
  const char *ap = strstr(buf, "ATTEMPTS=");
  if (!kp || !ap || strlen(kp + 4) < 64) return 0;
  memcpy(out_key, kp + 4, 64);
  out_key[64] = 0;
  if (out_attempts) *out_attempts = (uint32_t)strtoul(ap + 9, NULL, 10);
  return 1;
}

// The ray shaders whose lanes take branches for themselves (kXnRtBranch) carry that flag beside the route, only with XNATIVE_HEAVY=1 or XNATIVE_RT_BRANCHES=1. Neither is set here.
static uint32_t branches(uint64_t hash) { (void)hash; return xnHeavyOn() ? SHADER_OPT_RT_BRANCH : 0u; }
static void test_j_stage_cache_key_f4(const char *self_exe) {
  static const uint8_t blob[] = "F4_TEST_SHADER_BYTECODE_PAYLOAD!";
  const char *tc1 = "Apple metal version 32023.921 (metalfe-32023.921.6)";
  const char *tc2 = "Apple metal version 32024.100 (metalfe-32024.100.1)";

  // 1. Canonical padding independence: two ShaderCompileOpts with opposite garbage padding hash identically.
  ShaderCompileOpts pa, pb;
  memset(&pa, 0xAA, sizeof pa);
  memset(&pb, 0x55, sizeof pb);
  pa.flags = pb.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  pa.simd_width = pb.simd_width = 32;
  pa.static_sampler_base = pb.static_sampler_base = 0;
  pa.target_uint_mask = pb.target_uint_mask = 0;
  pa.target_sint_mask = pb.target_sint_mask = 0;
  pa.extra_attr_mask = pb.extra_attr_mask = 0;
  pa.extra_attr_l_mask = pb.extra_attr_l_mask = 0;
  pa.extra_attr_h_mask = pb.extra_attr_h_mask = 0;
  pa.attr_width_a = pb.attr_width_a = 0;
  pa.has_vfetch_map = pb.has_vfetch_map = 0;
  memset(pa.vfetch_slot, 0, sizeof pa.vfetch_slot);
  memset(pb.vfetch_slot, 0, sizeof pb.vfetch_slot);
  memset(pa.vfetch_instanced, 0, sizeof pa.vfetch_instanced);
  memset(pb.vfetch_instanced, 0, sizeof pb.vfetch_instanced);
  memset(pa.vfetch_step, 0, sizeof pa.vfetch_step);
  memset(pb.vfetch_step, 0, sizeof pb.vfetch_step);
  char ka[65], kb[65];
  gfxStageCacheKeyHex(ka, SHADER_STAGE_COMPUTE, &pa, tc1, blob, sizeof blob);
  gfxStageCacheKeyHex(kb, SHADER_STAGE_COMPUTE, &pb, tc1, blob, sizeof blob);
  CHECK(strcmp(ka, kb) == 0, "F4 padding must not affect stage-cache key (%s vs %s)", ka, kb);

  // No mesh is sent to our own Metal text by default; XNATIVE_R65_MESH_FALLBACK=1 turns the rules for it on.
  uint64_t vehicle = 0x760d54e01171e71dull;
  static const uint64_t kR65[4] = {0x760d54e01171e71dull, 0x90f9b8f025e7b4e0ull, 0x0c3798fa2b9c67b4ull, 0x840e647ea69fffe3ull};
  ShaderCompileOpts opt5 = {.extra_attr_l_mask = 0x1542u, .extra_attr_h_mask = 0x1542u};
  ShaderCompileOpts opt4 = {.extra_attr_l_mask = 0x0542u, .extra_attr_h_mask = 0x0542u};
  const char *saved_r65 = getenv("XNATIVE_R65_MESH_FALLBACK");
  char saved_r65_buf[64] = {0};
  if (saved_r65) snprintf(saved_r65_buf, sizeof saved_r65_buf, "%s", saved_r65);
  unsetenv("XNATIVE_R65_MESH_FALLBACK");
  for (int i = 0; i < 4; i++)
    CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, kR65[i]) == 0, "R65 mesh %016llx eligible for MSC by default", (unsigned long long)kR65[i]);
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, vehicle ^ 1, &opt5) == 0, "5-pair mesh eligible for MSC by default");
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, vehicle, &opt5) == 0, "R65 body with 5 pairs eligible for MSC by default");
  setenv("XNATIVE_R65_MESH_FALLBACK", "0", 1);
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, vehicle, &opt5) == 0, "XNATIVE_R65_MESH_FALLBACK=0 keeps MSC");
  // With the switch: every rule applies, exactly.
  setenv("XNATIVE_R65_MESH_FALLBACK", "1", 1);
  uint32_t route = gfxStageRouteFlags(SHADER_STAGE_MESH, vehicle);
  CHECK(route == SHADER_OPT_NO_MSC, "R65 fallback: vehicle tangent mesh must use MSL");
  CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, 0x90f9b8f025e7b4e0ull) == route, "R65 fallback: vehicle trim must use MSL");
  CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, 0x0c3798fa2b9c67b4ull) == route, "R65 fallback: alternate wheel container must use MSL");
  CHECK(gfxStageRouteFlags(SHADER_STAGE_MESH, 0x840e647ea69fffe3ull) == route, "R65 fallback: wheel must use MSL");
  CHECK(!gfxStageRouteFlags(SHADER_STAGE_MESH, vehicle ^ 1), "R65 fallback: unrelated mesh still eligible for MSC");
  CHECK(!gfxStageRouteFlags(SHADER_STAGE_PIXEL, vehicle), "R65 fallback: mesh rule does not change pixel shaders");
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, vehicle ^ 1, &opt5) == SHADER_OPT_NO_MSC,
        "R80 fallback: 5-pair dual-basis vehicle mesh variant must route to MSL");
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_MESH, vehicle ^ 1, &opt4) == 0,
        "R80 fallback: 4-pair non-vehicle mesh stays eligible for MSC");
  CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_PIXEL, vehicle ^ 1, &opt5) == 0,
        "R80 fallback: 5-pair rule applies strictly to mesh stage");
  if (saved_r65) setenv("XNATIVE_R65_MESH_FALLBACK", saved_r65_buf, 1);
  else unsetenv("XNATIVE_R65_MESH_FALLBACK");
  // XNATIVE_RT_SHADOW_FIX: each leak-plug shader alone, both, the two plain ones, all four, or none; only under --hw-rt only, only compute.
  {
    const char *saved = getenv("XNATIVE_RT_SHADOW_FIX");
    char keep[32] = "";
    if (saved) snprintf(keep, sizeof keep, "%s", saved);
    const uint32_t on = SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE;
    static const struct { const char *v; int trace, upsample, distant; } kFix[] = {{NULL, 1, 1, 0}, {"off", 0, 0, 0}, {"trace", 1, 0, 0}, {"upsample", 0, 1, 0}, {"both", 1, 1, 0}, {"distant", 0, 0, 1}, {"shadows", 1, 1, 1}, {"all", 1, 1, 0}, {"6fe22a37,3948da53,a893c749", 1, 0, 1}, {"1", 0, 0, 0}};
    for (int m = XN_HW_RT_OFF; m <= XN_HW_RT_ONLY; m++) {
      g_test_hw_rt = (XnHwRtMode)m;
      for (size_t i = 0; i < sizeof kFix / sizeof kFix[0]; i++) {
        if (kFix[i].v) setenv("XNATIVE_RT_SHADOW_FIX", kFix[i].v, 1); else unsetenv("XNATIVE_RT_SHADOW_FIX");
        const char *nm = kFix[i].v ? kFix[i].v : "unset";
        const int only = m == XN_HW_RT_ONLY;
        CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_LEAKPLUG_TRACE) == (only && kFix[i].trace ? on : 0u), "shadow fix %s mode %d: trace route", nm, m);
        CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_LEAKPLUG_UPSAMPLE) == (only && kFix[i].upsample ? on : 0u), "shadow fix %s mode %d: upsample route", nm, m);
        CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_DISTANT_TRACE) == (only && kFix[i].distant ? on : 0u), "shadow fix %s mode %d: distant trace route", nm, m);
        CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_DISTANT_UPSAMPLE) == (only && kFix[i].distant ? on : 0u), "shadow fix %s mode %d: distant upsample route", nm, m);
        CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_LEAKPLUG_TRACE ^ 1) == 0u, "shadow fix %s mode %d: unrelated compute routed", nm, m);
        CHECK(gfxStageRouteFlags(SHADER_STAGE_PIXEL, XN_RT_LEAKPLUG_TRACE) == 0u, "shadow fix %s mode %d: pixel routed", nm, m);
      }
    }
    // Ray shaders with a pack row that traces the Metal scene keep the converter's stage by default; the fallback, a
    // stage without the native binding, is our own version. Named in the list, our own version is the stage itself.
    unsetenv("XNATIVE_RT_SHADOW_FIX");
    for (int m = XN_HW_RT_OFF; m <= XN_HW_RT_ONLY; m++) {
      g_test_hw_rt = (XnHwRtMode)m;
      for (size_t i = 0; i < sizeof kXnRtOwn / sizeof kXnRtOwn[0]; i++) {
        const uint32_t want = m == XN_HW_RT_ONLY ? on | branches(kXnRtOwn[i]) : 0u;
        ShaderCompileOpts bound = {.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND}, plain = {.flags = SHADER_OPT_ENGINE_ABI};
        CHECK(xnRtShaderIndex(kXnRtOwn[i]) && kXnRtShaders[xnRtShaderIndex(kXnRtOwn[i]) - 1u].pack == XN_RTS_PACK_METAL, "own ray version %zu: no pack row", i);
        CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, kXnRtOwn[i], &bound) == (kXnRtOwn[i] == XN_RT_SHADOWS_MIXED ? want : 0u), "own ray version %zu mode %d: base stage", i, m);
        CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, kXnRtOwn[i], &plain) == want, "own ray version %zu mode %d: fallback stage", i, m);
      }
      ShaderCompileOpts plain = {.flags = SHADER_OPT_ENGINE_ABI};
      CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, XN_RT_LEAKPLUG_TRACE ^ 1, &plain) == 0u, "own ray version mode %d: unrelated fallback routed", m);
    }
    {   // a request for our own version that failed is made again, later each time, and never given up
      XnRtOwnAsk a = {0};
      CHECK(xnRtOwnMayAsk(&a, 0) && xnRtOwnMayAsk(&a, 500), "own ray version: nothing failed yet");
      xnRtOwnFailed(&a, 1000);
      CHECK(!xnRtOwnMayAsk(&a, 1000) && !xnRtOwnMayAsk(&a, 1059) && xnRtOwnMayAsk(&a, 1060), "own ray version: again after 60 frames");
      xnRtOwnFailed(&a, 1060);
      CHECK(!xnRtOwnMayAsk(&a, 1179) && xnRtOwnMayAsk(&a, 1180), "own ray version: then after 120");
      for (int i = 0; i < 40; i++) xnRtOwnFailed(&a, 5000);
      CHECK(!xnRtOwnMayAsk(&a, 5000 + 107999) && xnRtOwnMayAsk(&a, 5000 + 108000), "own ray version: never given up");
    }
    setenv("XNATIVE_RT_SHADOW_FIX", "a403e76e", 1);
    CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, 0xa403e76ec4754f54ull) == (on | branches(0xa403e76ec4754f54ull)), "own ray version asked for by name");
    setenv("XNATIVE_RT_BRANCHES", "1", 1);
    CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, 0xa403e76ec4754f54ull) == (on | SHADER_OPT_RT_BRANCH), "the fast ray walks asked for by their switch");
    unsetenv("XNATIVE_RT_BRANCHES");
    g_test_hw_rt = XN_HW_RT_OFF;
    if (saved) setenv("XNATIVE_RT_SHADOW_FIX", keep, 1); else unsetenv("XNATIVE_RT_SHADOW_FIX");
    ShaderCompileOpts pr = pa;
    gfxStageCacheKeyHex(ka, SHADER_STAGE_COMPUTE, &pr, tc1, blob, sizeof blob);
    pr.flags |= SHADER_OPT_RT_NATIVE;
    gfxStageCacheKeyHex(kb, SHADER_STAGE_COMPUTE, &pr, tc1, blob, sizeof blob);
    CHECK(strcmp(ka, kb) != 0, "a native ray stage must not reuse the stock stage");
  }
  // CS_RaytraceShadows_Mixed: ours by default, its pack row back with XNATIVE_PACK_ALL=1 or without the shadow fix. That setting moves no other shader.
  {
    const char *names[2] = {"XNATIVE_RT_SHADOW_FIX", "XNATIVE_PACK_ALL"};
    char keep[2][64] = {"", ""};
    int had[2];
    for (int i = 0; i < 2; i++) { const char *v = getenv(names[i]); had[i] = v != NULL; if (v) snprintf(keep[i], sizeof keep[i], "%s", v); }
    const uint32_t on = SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE;
    static const struct { const char *fix, *pack; int ours; } kMark[] = {{NULL, NULL, 1}, {"all", NULL, 1}, {NULL, "0", 1}, {NULL, "1", 0}, {"off", NULL, 0}, {"61b8195a", "1", 1}};
    CHECK(kXnRtShaders[xnRtShaderIndex(0x61b8195a0e2fad8dull) - 1u].pack == XN_RTS_PACK_METAL, "shadow mark: the way back needs a pack row that traces the Metal scene");
    for (int m = XN_HW_RT_OFF; m <= XN_HW_RT_ONLY; m++) for (size_t i = 0; i < sizeof kMark / sizeof kMark[0]; i++) {
      g_test_hw_rt = (XnHwRtMode)m;
      if (kMark[i].fix) setenv(names[0], kMark[i].fix, 1); else unsetenv(names[0]);
      if (kMark[i].pack) setenv(names[1], kMark[i].pack, 1); else unsetenv(names[1]);
      CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, 0x61b8195a0e2fad8dull) == (m == XN_HW_RT_ONLY && kMark[i].ours ? on : 0u), "shadow mark: case %zu mode %d", i, m);
      const ShaderCompileOpts plain = {.flags = SHADER_OPT_ENGINE_ABI};
      CHECK(gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, 0x61b8195a0e2fad8dull, &plain) == (m == XN_HW_RT_ONLY ? on : 0u), "shadow mark: case %zu mode %d: with the pack's version our own stays the fallback", i, m);
      if (!kMark[i].fix) CHECK(gfxStageRouteFlags(SHADER_STAGE_COMPUTE, XN_RT_SCREEN_PROBES) == 0u && gfxStageRouteFlagsOpts(SHADER_STAGE_COMPUTE, XN_RT_SCREEN_PROBES, &plain) == (m == XN_HW_RT_ONLY ? on | branches(XN_RT_SCREEN_PROBES) : 0u), "shadow mark: case %zu mode %d moved another shader", i, m);
    }
    g_test_hw_rt = XN_HW_RT_OFF;
    for (int i = 0; i < 2; i++) if (had[i]) setenv(names[i], keep[i], 1); else unsetenv(names[i]);
  }
  // Both routes must coexist in a warm cache (the kill switch's MSL stage never reuses the MSC stage or its classes).
  gfxStageCacheKeyHex(ka, SHADER_STAGE_MESH, &pa, tc1, blob, sizeof blob);
  pa.flags |= route;
  gfxStageCacheKeyHex(kb, SHADER_STAGE_MESH, &pa, tc1, blob, sizeof blob);
  CHECK(strcmp(ka, kb) != 0, "MSL fallback must not reuse the MSC stage or its slot classes");

  // 2. Every codegen-affecting input changes the stage-cache key.
  ShaderCompileOpts base;
  memset(&base, 0, sizeof base);
  base.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  char k_base[65], k_tg0[65], k_tg1[65], k_fd_empty[65], k_fd_zero[65], k_fd_one[65];
  char k_tw[65], k_no_rt[65], k_no_fm[65], k_ft[65], k_tc2[65];
  gfxStageCacheKeyHex(k_base, SHADER_STAGE_COMPUTE, &base, tc1, blob, sizeof blob);

  ShaderCompileOpts o = base;
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags("0", NULL, NULL, NULL);
  gfxStageCacheKeyHex(k_tg0, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags("1", NULL, NULL, NULL);
  gfxStageCacheKeyHex(k_tg1, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, "", NULL, NULL);
  gfxStageCacheKeyHex(k_fd_empty, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, "0", NULL, NULL);
  gfxStageCacheKeyHex(k_fd_zero, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, "1", NULL, NULL);
  gfxStageCacheKeyHex(k_fd_one, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, NULL, "1", NULL);
  gfxStageCacheKeyHex(k_tw, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, NULL, NULL, "1");
  gfxStageCacheKeyHex(k_no_rt, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  gfxStageCacheKeyHex(k_no_fm, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_FAULT_TRAP | shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  gfxStageCacheKeyHex(k_ft, SHADER_STAGE_COMPUTE, &o, tc1, blob, sizeof blob);
  gfxStageCacheKeyHex(k_tc2, SHADER_STAGE_COMPUTE, &base, tc2, blob, sizeof blob);

  CHECK(strcmp(k_base, k_tg0) != 0, "F4: TG64 unset and =0 must produce distinct stage-cache keys");
  CHECK(strcmp(k_base, k_tg1) != 0, "F4: TG64 unset and =1 must produce distinct stage-cache keys");
  CHECK(strcmp(k_tg0, k_tg1) != 0, "F4: TG64 =0 and =1 must produce distinct stage-cache keys");
  CHECK(strcmp(k_base, k_fd_empty) == 0, "F4: FORCE_DUAL=\"\" must match unset key (matching codegen)");
  CHECK(strcmp(k_base, k_fd_zero) == 0, "F4: FORCE_DUAL=0 must match unset key (matching codegen)");
  CHECK(strcmp(k_base, k_fd_one) != 0, "F4: FORCE_DUAL=1 must produce distinct stage-cache key");
  CHECK(strcmp(k_base, k_tw) != 0, "F4: GPU_TRIPWIRES=1 must produce distinct stage-cache key");
  CHECK(strcmp(k_base, k_no_rt) != 0, "F4: HW_RT_COMPILE=1 must produce distinct stage-cache key");
  CHECK(strcmp(k_base, k_no_fm) != 0, "F4: FAST_MATH flip must produce distinct stage-cache key");
  CHECK(strcmp(k_base, k_ft) != 0, "F4: FAULT_TRAP flip must produce distinct stage-cache key");
  CHECK(strcmp(k_base, k_tc2) != 0, "F4: Metal toolchain version change must produce distinct stage-cache key");
  // Options that come without SHADER_OPT_ENV_RESOLVED must be replaced as shaderBuildGpuOptions() does, not ORed into shaderEnvFlags().
  ShaderCompileOpts stray_o = base;
  stray_o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_TG64_ON | SHADER_OPT_GPU_TRIPWIRES;
  ShaderCompileOpts plain_o = base;
  plain_o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH;
  char k_stray[65], k_plain[65];
  gfxStageCacheKeyHex(k_stray, SHADER_STAGE_COMPUTE, &stray_o, tc1, blob, sizeof blob);
  gfxStageCacheKeyHex(k_plain, SHADER_STAGE_COMPUTE, &plain_o, tc1, blob, sizeof blob);
  CHECK(strcmp(k_stray, k_plain) == 0, "F4: unresolved stray env bits must match plain unresolved key");

  const char *real_tc = shaderToolchainVersion();
  CHECK(real_tc && *real_tc, "F4: shaderToolchainVersion() must be non-empty");

  // 3. End-to-end real process-env + disk stage-cache collision check across child processes.
  char cdir[] = XN_TEST_TMP "/xn_f4_sc_XXXXXX";
  if (mkdtemp(cdir)) {
    char p_unset[65] = "", p_tg0[65] = "", p_fd_empty[65] = "", p_fd1[65] = "", p_tw[65] = "", p_unset2[65] = "";
    uint32_t a_unset = 99, a_tg0 = 99, a_fd_empty = 99, a_fd1 = 99, a_tw = 99, a_unset2 = 99;
    CHECK(run_probe_child(self_exe, cdir, NULL, NULL, NULL, NULL, NULL, p_unset, &a_unset), "F4 child unset failed");
    CHECK(a_unset == 1, "F4 cold unset expected 1 compile attempt, got %u", a_unset);
    CHECK(run_probe_child(self_exe, cdir, "0", NULL, NULL, NULL, NULL, p_tg0, &a_tg0), "F4 child TG64=0 failed");
    CHECK(strcmp(p_unset, p_tg0) != 0, "F4 child keys collided for TG64 unset vs =0 (%s)", p_unset);
    CHECK(a_tg0 == 1, "F4 TG64=0 falsely hit unset stage cache (attempts=%u)", a_tg0);
    CHECK(run_probe_child(self_exe, cdir, NULL, "", NULL, NULL, NULL, p_fd_empty, &a_fd_empty), "F4 child FORCE_DUAL='' failed");
    CHECK(strcmp(p_unset, p_fd_empty) == 0, "F4 FORCE_DUAL='' must share key with unset");
    CHECK(a_fd_empty == 0, "F4 FORCE_DUAL='' should hit unset stage cache (attempts=%u)", a_fd_empty);
    CHECK(run_probe_child(self_exe, cdir, NULL, "1", NULL, NULL, NULL, p_fd1, &a_fd1), "F4 child FORCE_DUAL=1 failed");
    CHECK(strcmp(p_unset, p_fd1) != 0 && a_fd1 == 1, "F4 FORCE_DUAL=1 must miss unset cache (attempts=%u)", a_fd1);
    CHECK(run_probe_child(self_exe, cdir, NULL, NULL, "1", NULL, NULL, p_tw, &a_tw), "F4 child TRIPWIRES=1 failed");
    CHECK(strcmp(p_unset, p_tw) != 0 && a_tw == 1, "F4 TRIPWIRES=1 must miss unset cache (attempts=%u)", a_tw);
    CHECK(run_probe_child(self_exe, cdir, NULL, NULL, NULL, NULL, NULL, p_unset2, &a_unset2), "F4 child unset repeat failed");
    CHECK(strcmp(p_unset, p_unset2) == 0 && a_unset2 == 0, "F4 repeat unset must hit cache (attempts=%u)", a_unset2);

    // Clean up exact cache files & directories created and assert clean removal (no stray metallib/ subdir).
    char fp[512];
    snprintf(fp, sizeof fp, "%s/stages", cdir);
    const int nst = drop_stage_files(fp);
    CHECK(nst == 4, "F4: 4 kinds of environment left %d stage files", nst);
    CHECK(rmdir(fp) == 0, "F4 cleanup rmdir(%s) failed", fp);
    CHECK(rmdir(cdir) == 0, "F4 cleanup rmdir(%s) failed (stray files left behind)", cdir);
  } else {
    CHECK(0, "mkdtemp failed for F4 stage cache test");
  }

  // 4. If asking the toolchain for its version fails (an error, no number, another program, only a prefix), the stage cache on disk is not used.
  const char *bad_scripts[4] = {
    "#!/bin/sh\necho 'error: broken toolchain'\nexit 1\n",
    "#!/bin/sh\necho 'metal version unavailable'\nexit 0\n",
    "#!/bin/sh\necho 'Metal compiler unavailable for Xcode version 27'\nexit 0\n",
    "#!/bin/sh\necho 'nonmetal version 27'\nexit 0\n",
  };
  for (int si = 0; si < 4; si++) {
    char bdir[] = XN_TEST_TMP "/xn_f4_badtc_XXXXXX";
    if (mkdtemp(bdir)) {
      char bad_metal[512];
      snprintf(bad_metal, sizeof bad_metal, "%s/bad_metal.sh", bdir);
      FILE *bf = fopen(bad_metal, "wb");
      if (bf) {
        fputs(bad_scripts[si], bf);
        fclose(bf);
        chmod(bad_metal, 0755);
        char k1[65] = "", k2[65] = "";
        uint32_t a1 = 99, a2 = 99;
        CHECK(run_probe_child(self_exe, bdir, NULL, NULL, NULL, NULL, bad_metal, k1, &a1), "F4 bad-metal[%d] child 1 failed", si);
        CHECK(a1 == 1, "F4 bad-metal[%d] run 1 expected 1 compile attempt, got %u", si, a1);
        CHECK(run_probe_child(self_exe, bdir, NULL, NULL, NULL, NULL, bad_metal, k2, &a2), "F4 bad-metal[%d] child 2 failed", si);
        CHECK(a2 == 1, "F4 bad-metal[%d] run 2 must bypass persistent disk cache (attempts=%u)", si, a2);
        unlink(bad_metal);
      } else {
        CHECK(0, "failed to write bad_metal.sh");
      }
      CHECK(rmdir(bdir) == 0, "F4 bad-metal[%d] cleanup rmdir(%s) failed (persistent stages/ should not be created)", si, bdir);
    } else {
      CHECK(0, "mkdtemp failed for F4 bad-metal test");
    }
  }

  // 5. "Metal Version 27" and "metalfe-27" are both accepted and give different keys.
  const char *good_scripts[2] = {
    "#!/bin/sh\necho 'Metal Version 27'\nexit 0\n",
    "#!/bin/sh\necho 'Apple (metalfe-27)'\nexit 0\n",
  };
  char gdir[] = XN_TEST_TMP "/xn_f4_goodtc_XXXXXX";
  if (mkdtemp(gdir)) {
    char gk[2][65] = {"", ""};
    for (int gi = 0; gi < 2; gi++) {
      char good_metal[512];
      snprintf(good_metal, sizeof good_metal, "%s/good_metal_%d.sh", gdir, gi);
      FILE *gf = fopen(good_metal, "wb");
      if (gf) {
        fputs(good_scripts[gi], gf);
        fclose(gf);
        chmod(good_metal, 0755);
        char k2[65] = "";
        uint32_t a1 = 99, a2 = 99;
        CHECK(run_probe_child(self_exe, gdir, NULL, NULL, NULL, NULL, good_metal, gk[gi], &a1), "F4 good-metal[%d] child 1 failed", gi);
        CHECK(a1 == 1, "F4 good-metal[%d] cold expected 1 compile attempt, got %u", gi, a1);
        CHECK(run_probe_child(self_exe, gdir, NULL, NULL, NULL, NULL, good_metal, k2, &a2), "F4 good-metal[%d] child 2 failed", gi);
        CHECK(strcmp(gk[gi], k2) == 0 && a2 == 0, "F4 good-metal[%d] warm must hit stage cache (attempts=%u)", gi, a2);
        unlink(good_metal);
      } else {
        CHECK(0, "failed to write good_metal_%d.sh", gi);
      }
    }
    CHECK(strcmp(gk[0], gk[1]) != 0, "F4 distinct valid banners must produce distinct keys");
    char fp[512];
    snprintf(fp, sizeof fp, "%s/stages", gdir);
    const int nst = drop_stage_files(fp);
    CHECK(nst == 2, "F4: 2 toolchain versions left %d stage files", nst);
    CHECK(rmdir(fp) == 0, "F4 good-metal cleanup rmdir(%s) failed", fp);
    CHECK(rmdir(gdir) == 0, "F4 good-metal cleanup rmdir(%s) failed", gdir);
  } else {
    CHECK(0, "mkdtemp failed for F4 good-metal test");
  }
  printf("PASS test_j_stage_cache_key_f4\n");
}

// (k): gfxWorklistPrecompile fails loudly, and the manifest_digest

static void f5_hex32(char out[65], const uint8_t dig[32]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out[2 * i]     = H[dig[i] >> 4];
    out[2 * i + 1] = H[dig[i] & 15];
  }
  out[64] = '\0';
}

static int f5_file_sha256(const char *path, char out_hex[65], uint64_t *out_bytes) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  uint8_t buf[4096];
  uint64_t total = 0;
  for (;;) {
    size_t n = fread(buf, 1, sizeof buf, f);
    if (n) { CC_SHA256_Update(&ctx, buf, (CC_LONG)n); total += n; }
    if (n < sizeof buf) {
      if (ferror(f)) { fclose(f); return 0; }
      break;
    }
  }
  fclose(f);
  uint8_t dig[32];
  CC_SHA256_Final(dig, &ctx);
  f5_hex32(out_hex, dig);
  if (out_bytes) *out_bytes = total;
  return 1;
}

static char *f5_read_all(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return NULL; }
  if (sz && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
  fclose(f);
  buf[sz] = '\0';
  if (out_len) *out_len = (size_t)sz;
  return buf;
}

static int f5_json_get_str(const char *json, const char *field, char *out, size_t cap) {
  char pat[128];
  snprintf(pat, sizeof pat, "\"%s\": \"", field);
  const char *p = strstr(json, pat);
  if (!p) return 0;
  p += strlen(pat);
  size_t n = 0;
  while (*p && *p != '"' && n + 1 < cap) {
    if (*p == '\\' && p[1]) {
      p++;
      if (*p == '"' || *p == '\\') out[n++] = *p++;
      else { out[n++] = '\\'; if (n + 1 < cap) out[n++] = *p++; }
    } else {
      out[n++] = *p++;
    }
  }
  if (*p != '"') return 0;
  out[n] = '\0';
  return 1;
}

static int f5_json_get_u64(const char *json, const char *field, uint64_t *out) {
  char pat[128];
  snprintf(pat, sizeof pat, "\"%s\": ", field);
  const char *p = strstr(json, pat);
  if (!p) return 0;
  p += strlen(pat);
  char *end = NULL;
  unsigned long long v = strtoull(p, &end, 10);
  if (end == p) return 0;
  *out = (uint64_t)v;
  return 1;
}

// Extract sorted 64-hex keys from a JSON array field (either ["<64hex>", ...] or [{"key": "<64hex>", ...}, ...]).
static int f5_json_get_keys(const char *json, const char *field, char keys[][65], int max_keys, int *out_n) {
  char pat[128];
  snprintf(pat, sizeof pat, "\"%s\": [", field);
  const char *p = strstr(json, pat);
  if (!p) return 0;
  p += strlen(pat);
  const char *end = strchr(p, ']');
  if (!end) return 0;
  int n = 0;
  while (p < end) {
    const char *q = NULL;
    if (*p == '"') {
      q = p + 1;
    } else if (*p == '{') {
      const char *kp = strstr(p, "\"key\": \"");
      if (!kp || kp >= end) return 0;
      q = kp + 8;
      const char *obj_end = strchr(q, '}');
      if (!obj_end || obj_end > end) return 0;
      p = obj_end;
    } else {
      p++;
      continue;
    }
    if (q + 64 >= end || q[64] != '"') return 0;
    if (n >= max_keys) return 0;
    memcpy(keys[n], q, 64);
    keys[n][64] = '\0';
    n++;
    if (*p == '"') p = q + 65;
    else p++;
  }
  *out_n = n;
  return 1;
}

static void f5_write_wl_item(FILE *f, uint32_t kind, uint32_t targets,
                             const uint8_t *b0, size_t l0,
                             const uint8_t *b1, size_t l1,
                             const uint8_t *b2, size_t l2) {
  XnWorkItemHdr h;
  memset(&h, 0, sizeof h);
  h.magic = GFX_WORKLIST_MAGIC;
  h.kind = kind;
  h.desc.targets = targets;
  h.desc.mesh = (kind == 1u) ? 1u : 0u;
  h.desc.samples = 1u;
  h.blob_len[0] = (uint32_t)l0;
  h.blob_len[1] = (uint32_t)l1;
  h.blob_len[2] = (uint32_t)l2;
  CHECK(fwrite(&h, sizeof h, 1, f) == 1, "F5 write wl hdr");
  if (l0) CHECK(fwrite(b0, 1, l0, f) == l0, "F5 write wl b0");
  if (l1) CHECK(fwrite(b1, 1, l1, f) == l1, "F5 write wl b1");
  if (l2) CHECK(fwrite(b2, 1, l2, f) == l2, "F5 write wl b2");
}

static void f5_verify_manifest_digest(const char *manifest_path, const char *wl_path,
                                      uint32_t exp_expected, uint32_t exp_compiled,
                                      uint32_t exp_refused, uint32_t exp_failed,
                                      char out_digest[65]) {
  size_t mlen = 0;
  char *json = f5_read_all(manifest_path, &mlen);
  CHECK(json != NULL && mlen > 0, "F5 manifest %s must exist and be non-empty", manifest_path);
  if (!json) return;

  uint64_t ver = 0, wl_bytes = 0, ec = 999, cc = 999, rc = 999, fc = 999;
  char build_id[128] = "", shader_fp[128] = "", wl_sha[128] = "", got_digest[128] = "";
  CHECK(f5_json_get_u64(json, "version", &ver) && ver == 1, "F5 manifest version==1");
  CHECK(f5_json_get_str(json, "gpuc_build_id", build_id, sizeof build_id) && strcmp(build_id, XN_GPUC_BUILD_ID) == 0,
        "F5 manifest gpuc_build_id matches XN_GPUC_BUILD_ID");
  CHECK(f5_json_get_str(json, "shader_fingerprint", shader_fp, sizeof shader_fp) && strlen(shader_fp) == 64,
        "F5 manifest shader_fingerprint is 64hex");
  CHECK(f5_json_get_str(json, "worklist_sha256", wl_sha, sizeof wl_sha) && strlen(wl_sha) == 64,
        "F5 manifest worklist_sha256 is 64hex");
  CHECK(f5_json_get_u64(json, "worklist_bytes", &wl_bytes), "F5 manifest worklist_bytes");
  CHECK(f5_json_get_u64(json, "expected_count", &ec) && ec == exp_expected, "F5 expected_count=%llu want %u", (unsigned long long)ec, exp_expected);
  CHECK(f5_json_get_u64(json, "compiled_count", &cc) && cc == exp_compiled, "F5 compiled_count=%llu want %u", (unsigned long long)cc, exp_compiled);
  CHECK(f5_json_get_u64(json, "refused_count", &rc) && rc == exp_refused, "F5 refused_count=%llu want %u", (unsigned long long)rc, exp_refused);
  CHECK(f5_json_get_u64(json, "failed_count", &fc) && fc == exp_failed, "F5 failed_count=%llu want %u", (unsigned long long)fc, exp_failed);
  CHECK(f5_json_get_str(json, "manifest_digest", got_digest, sizeof got_digest) && strlen(got_digest) == 64,
        "F5 manifest_digest is 64hex");

  char actual_wl_sha[65] = "";
  uint64_t actual_wl_bytes = 0;
  CHECK(f5_file_sha256(wl_path, actual_wl_sha, &actual_wl_bytes), "F5 hash worklist file");
  CHECK(strcmp(wl_sha, actual_wl_sha) == 0, "F5 worklist_sha256 matches actual file");
  CHECK(wl_bytes == actual_wl_bytes, "F5 worklist_bytes (%llu) matches actual file (%llu)",
        (unsigned long long)wl_bytes, (unsigned long long)actual_wl_bytes);

  char k_exp[16][65], k_cmp[16][65], k_ref[16][65], k_fai[16][65];
  int n_exp = 0, n_cmp = 0, n_ref = 0, n_fai = 0;
  CHECK(f5_json_get_keys(json, "expected", k_exp, 16, &n_exp) && (uint32_t)n_exp == exp_expected, "F5 expected keys=%d", n_exp);
  CHECK(f5_json_get_keys(json, "compiled", k_cmp, 16, &n_cmp) && (uint32_t)n_cmp == exp_compiled, "F5 compiled keys=%d", n_cmp);
  CHECK(f5_json_get_keys(json, "refused",  k_ref, 16, &n_ref) && (uint32_t)n_ref == exp_refused,  "F5 refused keys=%d", n_ref);
  CHECK(f5_json_get_keys(json, "failed",   k_fai, 16, &n_fai) && (uint32_t)n_fai == exp_failed,   "F5 failed keys=%d", n_fai);

  // Verify strictly ascending lexicographical order in expected, compiled, refused, and failed.
  for (int i = 1; i < n_exp; i++) CHECK(strcmp(k_exp[i - 1], k_exp[i]) < 0, "F5 expected keys must be strictly sorted");
  for (int i = 1; i < n_cmp; i++) CHECK(strcmp(k_cmp[i - 1], k_cmp[i]) < 0, "F5 compiled keys must be strictly sorted");
  for (int i = 1; i < n_ref; i++) CHECK(strcmp(k_ref[i - 1], k_ref[i]) < 0, "F5 refused keys must be strictly sorted");
  for (int i = 1; i < n_fai; i++) CHECK(strcmp(k_fai[i - 1], k_fai[i]) < 0, "F5 failed keys must be strictly sorted");
  // Verify compiled + refused + failed partition expected.
  CHECK(n_cmp + n_ref + n_fai == n_exp, "F5 outcome sets must partition expected");
  for (int i = 0; i < n_exp; i++) {
    int hits = 0;
    for (int j = 0; j < n_cmp; j++) if (strcmp(k_exp[i], k_cmp[j]) == 0) hits++;
    for (int j = 0; j < n_ref; j++) if (strcmp(k_exp[i], k_ref[j]) == 0) hits++;
    for (int j = 0; j < n_fai; j++) if (strcmp(k_exp[i], k_fai[j]) == 0) hits++;
    CHECK(hits == 1, "F5 expected key %d must appear in exactly one outcome set (hits=%d)", i, hits);
  }

  // Independently recompute canonical LF-delimited manifest_digest via CommonCrypto CC_SHA256.
  char canon[4096];
  size_t off = (size_t)snprintf(canon, sizeof canon,
                                "version=1\ngpuc_build_id=%s\nshader_fingerprint=%s\nworklist_sha256=%s\nworklist_bytes=%llu\nexpected=",
                                build_id, shader_fp, wl_sha, (unsigned long long)wl_bytes);
  for (int i = 0; i < n_exp; i++) off += (size_t)snprintf(canon + off, sizeof canon - off, "%s%s", i ? "," : "", k_exp[i]);
  off += (size_t)snprintf(canon + off, sizeof canon - off, "\ncompiled=");
  for (int i = 0; i < n_cmp; i++) off += (size_t)snprintf(canon + off, sizeof canon - off, "%s%s", i ? "," : "", k_cmp[i]);
  off += (size_t)snprintf(canon + off, sizeof canon - off, "\nrefused=");
  for (int i = 0; i < n_ref; i++) off += (size_t)snprintf(canon + off, sizeof canon - off, "%s%s", i ? "," : "", k_ref[i]);
  off += (size_t)snprintf(canon + off, sizeof canon - off, "\nfailed=");
  for (int i = 0; i < n_fai; i++) off += (size_t)snprintf(canon + off, sizeof canon - off, "%s%s", i ? "," : "", k_fai[i]);
  off += (size_t)snprintf(canon + off, sizeof canon - off, "\n");
  CHECK(off < sizeof canon - 1, "F5 canonical digest buffer overflow");

  uint8_t dig[32];
  CC_SHA256(canon, (CC_LONG)off, dig);
  char recomputed[65];
  f5_hex32(recomputed, dig);
  CHECK(strcmp(got_digest, recomputed) == 0, "F5 manifest_digest mismatch: json=%s recomputed=%s", got_digest, recomputed);
  if (out_digest) memcpy(out_digest, got_digest, 65);
  free(json);
}

static int f5_precompile_capture_stderr(const char *wl, const char *cache_dir, uint32_t jobs,
                                        char *err_buf, size_t err_cap) {
  if (err_buf && err_cap) err_buf[0] = '\0';
  char tmp[] = XN_TEST_TMP "/xn_f5_err_XXXXXX";
  int fd = mkostemp(tmp, O_CLOEXEC);
  if (fd < 0) return gfxWorklistPrecompile((void *)1, wl, cache_dir, jobs);
  unlink(tmp);
  fflush(stderr);
  int saved = dup(STDERR_FILENO);
  if (saved >= 0) dup2(fd, STDERR_FILENO);
  int rc = gfxWorklistPrecompile((void *)1, wl, cache_dir, jobs);
  fflush(stderr);
  if (saved >= 0) {
    dup2(saved, STDERR_FILENO);
    close(saved);
  }
  if (err_buf && err_cap > 1) {
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, err_buf, err_cap - 1);
    if (n > 0) err_buf[n] = '\0';
  }
  close(fd);
  return rc;
}

static int f5_is_valid_utf8(const char *s, size_t n) {
  const unsigned char *p = (const unsigned char *)s;
  size_t i = 0;
  while (i < n) {
    unsigned char c = p[i];
    if (c < 0x80u) { i++; }
    else if (c >= 0xC2u && c <= 0xDFu) {
      if (i + 1 >= n || (p[i + 1] & 0xC0u) != 0x80u) return 0;
      i += 2;
    } else if (c >= 0xE0u && c <= 0xEFu) {
      if (i + 2 >= n || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u) return 0;
      if ((c == 0xE0u && p[i + 1] < 0xA0u) || (c == 0xEDu && p[i + 1] >= 0xA0u)) return 0;
      i += 3;
    } else if (c >= 0xF0u && c <= 0xF4u) {
      if (i + 3 >= n || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u || (p[i + 3] & 0xC0u) != 0x80u) return 0;
      if ((c == 0xF0u && p[i + 1] < 0x90u) || (c == 0xF4u && p[i + 1] >= 0x90u)) return 0;
      i += 4;
    } else {
      return 0;
    }
  }
  return 1;
}

static void test_k_worklist_precompile_f5(void) {
  comp_reset();
  atomic_store(&g_mock_cache_fail_persist, 0);
  atomic_store(&g_mock_cache_disabled, 0);
  char dir[] = XN_TEST_TMP "/xn_f5_unit_XXXXXX";
  if (!mkdtemp(dir)) { CHECK(0, "F5 mkdtemp failed"); return; }

  char cdir1[512], cdir2[512], wl[512], mpath[640], pdir[640];
  snprintf(cdir1, sizeof cdir1, "%s/c1", dir);
  snprintf(cdir2, sizeof cdir2, "%s/c2", dir);
  CHECK(mkdir(cdir1, 0755) == 0 && mkdir(cdir2, 0755) == 0, "F5 mkdir cache dirs");

  // 1. Invalid arguments return 2.
  CHECK(gfxWorklistPrecompile(NULL, "x.xnw", cdir1, 1) == 2, "F5 NULL device must return 2");
  CHECK(gfxWorklistPrecompile((void *)1, "", cdir1, 1) == 2, "F5 empty worklist path must return 2");
  CHECK(gfxWorklistPrecompile((void *)1, "x.xnw", "", 1) == 2, "F5 empty cache_dir must return 2");
  CHECK(gfxWorklistPrecompile((void *)1, XN_TEST_TMP "/dir/", cdir1, 1) == 2, "F5 trailing-slash path must return 2");

  // 2. Empty worklist returns 1 and unlinks any stale manifest.
  snprintf(wl, sizeof wl, "%s/empty.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.empty.xnw.manifest.json", cdir1);
  FILE *sf = fopen(mpath, "wb");
  CHECK(sf != NULL, "F5 create stale manifest");
  if (sf) { fputs("{\"stale\":true}\n", sf); fclose(sf); }
  FILE *ef = fopen(wl, "wb");
  CHECK(ef != NULL, "F5 create empty worklist");
  if (ef) fclose(ef);
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 empty worklist must fail loudly (rc=1)");
  struct stat st;
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 stale manifest must be removed on empty worklist");
  unlink(wl);

  // Build valid test shaders for malformed / mixed / all-good worklists.
  size_t l_cs1 = 0, l_cs2 = 0, l_cs_ref = 0, l_cs_hl = 0, l_cs_hlp = 0, l_vs = 0, l_ps = 0, l_ms = 0, l_ps_ref = 0;
  uint8_t *b_cs1    = make_fssm_shader(10, SHADER_STAGE_COMPUTE, &l_cs1);
  uint8_t *b_cs2    = make_fssm_shader(11, SHADER_STAGE_COMPUTE, &l_cs2);
  uint8_t *b_cs_ref = make_fssm_shader(12, SHADER_STAGE_COMPUTE, &l_cs_ref);
  uint8_t *b_cs_hl  = make_fssm_shader(13, SHADER_STAGE_COMPUTE, &l_cs_hl);
  uint8_t *b_vs     = make_fssm_shader(14, SHADER_STAGE_VERTEX,  &l_vs);
  uint8_t *b_ps     = make_fssm_shader(15, SHADER_STAGE_PIXEL,   &l_ps);
  uint8_t *b_ms     = make_fssm_shader(16, SHADER_STAGE_MESH,    &l_ms);
  uint8_t *b_cs_hlp = make_fssm_shader(17, SHADER_STAGE_COMPUTE, &l_cs_hlp);
  uint8_t *b_ps_ref = make_fssm_shader(18, SHADER_STAGE_PIXEL,   &l_ps_ref);
  comp_set_fail(12, 1);
  comp_set_fail_host_limit(13, 1);
  comp_set_fail_host_limit(17, 2); // prefixed "0x0040 ds_read_b128: host-limit: ..."
  comp_set_fail(18, 1);

  // 3a. Truncated header after 1 valid item -> rc=1, no manifest written.
  snprintf(wl, sizeof wl, "%s/trunc_hdr.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.trunc_hdr.xnw.manifest.json", cdir1);
  FILE *f = fopen(wl, "wb");
  if (f) {
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);
    uint8_t tail[16] = {0x58, 0x4E, 0x57, 0x31};
    fwrite(tail, 1, sizeof tail, f);
    fclose(f);
  }
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 2) == 1, "F5 truncated header must return 1");
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 truncated header must not write manifest");
  unlink(wl);

  // 3b. Bad magic on 2nd item -> rc=1, no manifest written.
  snprintf(wl, sizeof wl, "%s/bad_magic.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.bad_magic.xnw.manifest.json", cdir1);
  f = fopen(wl, "wb");
  if (f) {
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);
    XnWorkItemHdr badh; memset(&badh, 0, sizeof badh); badh.magic = 0xDEADBEEFu; badh.kind = 2u;
    fwrite(&badh, sizeof badh, 1, f);
    fclose(f);
  }
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 2) == 1, "F5 bad magic must return 1");
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 bad magic must not write manifest");
  unlink(wl);

  // 3c. Invalid kind (> 2) -> rc=1, no manifest written.
  snprintf(wl, sizeof wl, "%s/bad_kind.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.bad_kind.xnw.manifest.json", cdir1);
  f = fopen(wl, "wb");
  if (f) {
    XnWorkItemHdr badk; memset(&badk, 0, sizeof badk); badk.magic = GFX_WORKLIST_MAGIC; badk.kind = 3u;
    fwrite(&badk, sizeof badk, 1, f);
    fclose(f);
  }
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 invalid kind must return 1");
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 invalid kind must not write manifest");
  unlink(wl);

  // 3d. Oversized blob_len -> rc=1, no manifest written.
  snprintf(wl, sizeof wl, "%s/oversize.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.oversize.xnw.manifest.json", cdir1);
  f = fopen(wl, "wb");
  if (f) {
    XnWorkItemHdr bado; memset(&bado, 0, sizeof bado); bado.magic = GFX_WORKLIST_MAGIC; bado.kind = 2u;
    bado.blob_len[2] = GFX_WORKLIST_MAX_BLOB + 1u;
    fwrite(&bado, sizeof bado, 1, f);
    fclose(f);
  }
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 oversized blob must return 1");
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 oversized blob must not write manifest");
  unlink(wl);

  // 3e. Truncated blob -> rc=1, no manifest written.
  snprintf(wl, sizeof wl, "%s/trunc_blob.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.trunc_blob.xnw.manifest.json", cdir1);
  f = fopen(wl, "wb");
  if (f) {
    XnWorkItemHdr badb; memset(&badb, 0, sizeof badb); badb.magic = GFX_WORKLIST_MAGIC; badb.kind = 2u;
    badb.blob_len[2] = 64u;
    fwrite(&badb, sizeof badb, 1, f);
    fwrite("SHORT", 1, 5, f);
    fclose(f);
  }
  CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 truncated blob must return 1");
  CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 truncated blob must not write manifest");
  unlink(wl);

  // 3f. Unexpected or missing stage blobs rejected up front during parse -> rc=1, no manifest written.
  struct {
    const char *name;
    uint32_t kind;
    const uint8_t *b0; size_t l0;
    const uint8_t *b1; size_t l1;
    const uint8_t *b2; size_t l2;
  } bad_slots[] = {
    {"cs_missing_b2", 2u, NULL, 0, NULL, 0, NULL, 0},
    {"cs_extra_b0",   2u, b_vs, l_vs, NULL, 0, b_cs1, l_cs1},
    {"cs_extra_b1",   2u, NULL, 0, b_ps, l_ps, b_cs1, l_cs1},
    {"vs_missing_b0", 0u, NULL, 0, b_ps_ref, l_ps_ref, NULL, 0},
    {"vs_extra_b2",   0u, b_vs, l_vs, b_ps, l_ps, b_cs1, l_cs1},
    {"ms_extra_b2",   1u, b_ms, l_ms, b_ps, l_ps, b_cs1, l_cs1},
  };
  for (size_t bi = 0; bi < sizeof bad_slots / sizeof bad_slots[0]; bi++) {
    snprintf(wl, sizeof wl, "%s/%s.xnw", dir, bad_slots[bi].name);
    snprintf(mpath, sizeof mpath, "%s/precompile.%s.xnw.manifest.json", cdir1, bad_slots[bi].name);
    f = fopen(wl, "wb");
    if (f) {
      f5_write_wl_item(f, bad_slots[bi].kind, 1u,
                       bad_slots[bi].b0, bad_slots[bi].l0,
                       bad_slots[bi].b1, bad_slots[bi].l1,
                       bad_slots[bi].b2, bad_slots[bi].l2);
      fclose(f);
    }
    CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 %s must fail parse loudly (rc=1)", bad_slots[bi].name);
    CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 %s must not write manifest", bad_slots[bi].name);
    unlink(wl);
  }

  // 3g. kind vs desc.mesh mismatch rejected up front during parse -> rc=1, no manifest written.
  struct { const char *name; uint32_t kind; uint32_t mesh; const uint8_t *b0; size_t l0; const uint8_t *b2; size_t l2; } bad_mesh[] = {
    {"ms_mesh0", 1u, 0u, b_ms, l_ms, NULL, 0},
    {"vs_mesh1", 0u, 1u, b_vs, l_vs, NULL, 0},
    {"cs_mesh1", 2u, 1u, NULL, 0, b_cs1, l_cs1},
  };
  for (size_t mi = 0; mi < sizeof bad_mesh / sizeof bad_mesh[0]; mi++) {
    snprintf(wl, sizeof wl, "%s/%s.xnw", dir, bad_mesh[mi].name);
    snprintf(mpath, sizeof mpath, "%s/precompile.%s.xnw.manifest.json", cdir1, bad_mesh[mi].name);
    f = fopen(wl, "wb");
    if (f) {
      XnWorkItemHdr mh;
      memset(&mh, 0, sizeof mh);
      mh.magic = GFX_WORKLIST_MAGIC;
      mh.kind = bad_mesh[mi].kind;
      mh.desc.mesh = bad_mesh[mi].mesh;
      mh.desc.samples = 1u;
      mh.blob_len[0] = (uint32_t)bad_mesh[mi].l0;
      mh.blob_len[2] = (uint32_t)bad_mesh[mi].l2;
      fwrite(&mh, sizeof mh, 1, f);
      if (bad_mesh[mi].l0) fwrite(bad_mesh[mi].b0, 1, bad_mesh[mi].l0, f);
      if (bad_mesh[mi].l2) fwrite(bad_mesh[mi].b2, 1, bad_mesh[mi].l2, f);
      fclose(f);
    }
    CHECK(gfxWorklistPrecompile((void *)1, wl, cdir1, 1) == 1, "F5 %s must fail parse loudly (rc=1)", bad_mesh[mi].name);
    CHECK(stat(mpath, &st) != 0 && errno == ENOENT, "F5 %s must not write manifest", bad_mesh[mi].name);
    unlink(wl);
  }

  // 4. A mixed list: 2 compiled, 1 refused, 5 failed (host limit twice, bad input, execPipeline==0, wrong stage) -> rc=1 and exactly this manifest.
  snprintf(wl, sizeof wl, "%s/mixed.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.mixed.xnw.manifest.json", cdir1);
  f = fopen(wl, "wb");
  if (f) {
    static const uint8_t bad_blob[] = "NOT_A_VALID_TSHD_BLOB";
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);              // compiled
    f5_write_wl_item(f, 0u, 1u, b_vs, l_vs, b_ps, l_ps, NULL, 0);             // compiled
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs_ref, l_cs_ref);        // refused (SHADER_REFUSED)
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs_hl, l_cs_hl);          // failed (direct host-limit:)
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs_hlp, l_cs_hlp);        // failed (prefixed 0x0040 ds_read_b128: host-limit:)
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, bad_blob, sizeof bad_blob); // failed (SHADER_BAD_INPUT)
    f5_write_wl_item(f, 0u, 9u, b_vs, l_vs, b_ps, l_ps, NULL, 0);             // failed (execPipeline==0 with quotes/backslash/UTF-8)
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_vs, l_vs);                // failed (stage mismatch: VS blob in CS record)
    fclose(f);
  }
  char err_log[8192];
  CHECK(f5_precompile_capture_stderr(wl, cdir1, 3, err_log, sizeof err_log) == 1,
        "F5 mixed worklist with failures/refusals must return 1");
  char mixed_dig[65] = "";
  f5_verify_manifest_digest(mpath, wl, 8, 2, 1, 5, mixed_dig);
  char want_line[1024];
  snprintf(want_line, sizeof want_line,
           "[PRECOMPILE] MANIFEST: path=%s digest=%s expected=8 compiled=2 refused=1 failed=5",
           mpath, mixed_dig);
  CHECK(strstr(err_log, want_line) != NULL,
        "F5 mixed stderr must contain exact MANIFEST summary line (want: %s)", want_line);
  // Strings in the JSON are escaped, invalid UTF-8 replaced; the reason for a wrong stage.
  size_t mjson_len = 0;
  char *mjson = f5_read_all(mpath, &mjson_len);
  CHECK(mjson != NULL && f5_is_valid_utf8(mjson, mjson_len),
        "F5 manifest JSON must be strictly valid UTF-8 even with truncated/invalid reason bytes");
  CHECK(mjson && strstr(mjson, "mock execPipeline \\\"error\\\" \\\\ path \xE2\x80\x94 trunc\\uFFFD\\uFFFDbad\\uFFFD") != NULL,
        "F5 manifest JSON must escape quotes/backslash and replace invalid UTF-8 bytes with \\uFFFD");
  CHECK(mjson && strstr(mjson, "shader stage mismatch") != NULL,
        "F5 manifest JSON must record shader stage mismatch failure");
  free(mjson);
  unlink(mpath);
  unlink(wl);

  // 5. All-good worklist with duplicate entry dedup + multi-thread digest determinism (jobs=1 vs jobs=4).
  snprintf(wl, sizeof wl, "%s/good.xnw", dir);
  f = fopen(wl, "wb");
  if (f) {
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);    // unique #1 (CS)
    f5_write_wl_item(f, 0u, 1u, b_vs, l_vs, b_ps, l_ps, NULL, 0);   // unique #2 (VS+PS)
    f5_write_wl_item(f, 1u, 1u, b_ms, l_ms, b_ps, l_ps, NULL, 0);   // unique #3 (MS+PS)
    f5_write_wl_item(f, 0u, 0u, b_vs, l_vs, NULL, 0, NULL, 0);      // unique #4 (VS depth-only)
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);    // duplicate of #1 -> deduped
    fclose(f);
  }
  char mpath1[640], mpath2[640], dig1[65] = "", dig2[65] = "";
  snprintf(mpath1, sizeof mpath1, "%s/precompile.good.xnw.manifest.json", cdir1);
  snprintf(mpath2, sizeof mpath2, "%s/precompile.good.xnw.manifest.json", cdir2);
  CHECK(f5_precompile_capture_stderr(wl, cdir1, 1, err_log, sizeof err_log) == 0,
        "F5 all-good worklist (jobs=1) must return 0");
  f5_verify_manifest_digest(mpath1, wl, 4, 4, 0, 0, dig1);
  snprintf(want_line, sizeof want_line,
           "[PRECOMPILE] MANIFEST: path=%s digest=%s expected=4 compiled=4 refused=0 failed=0",
           mpath1, dig1);
  CHECK(strstr(err_log, want_line) != NULL,
        "F5 all-good stderr must contain exact MANIFEST summary line (want: %s)", want_line);
  CHECK(f5_precompile_capture_stderr(wl, cdir2, 4, err_log, sizeof err_log) == 0,
        "F5 all-good worklist (jobs=4) must return 0");
  f5_verify_manifest_digest(mpath2, wl, 4, 4, 0, 0, dig2);
  CHECK(strcmp(dig1, dig2) == 0, "F5 manifest_digest must be identical across thread counts (%s vs %s)", dig1, dig2);

  // 5b. An entry a game could not finish, with a good one behind it: only the torn one is left out.
  char wl_torn[512];
  snprintf(wl_torn, sizeof wl_torn, "%s/torn.xnw", dir);
  snprintf(mpath, sizeof mpath, "%s/precompile.torn.xnw.manifest.json", cdir2);
  f = fopen(wl_torn, "wb");
  if (f) {
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs1, l_cs1);
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, b_cs2, l_cs2);
    CHECK(fflush(f) == 0 && ftruncate(fileno(f), (off_t)ftello(f) - 5) == 0 && fseeko(f, 0, SEEK_END) == 0, "F5 cut an entry short");
    f5_write_wl_item(f, 0u, 1u, b_vs, l_vs, b_ps, l_ps, NULL, 0);
    fclose(f);
  }
  CHECK(f5_precompile_capture_stderr(wl_torn, cdir2, 1, err_log, sizeof err_log) == 0, "F5 a torn entry in the middle must not stop the build");
  CHECK(strstr(err_log, "torn entry skipped") && strstr(err_log, "expected=2 compiled=2 refused=0 failed=0"),
        "F5 the entries around a torn one are built, and it is said");
  unlink(mpath);
  unlink(wl_torn);

  // 6. An archive that cannot be written must never be called complete. 6a. <cache_dir>/pipelines cannot be written although <cache_dir> can.
  snprintf(pdir, sizeof pdir, "%s/pipelines", cdir1);
  if (geteuid() != 0) {
    CHECK(chmod(pdir, 0555) == 0, "F5 chmod 0555 pipelines dir");
    CHECK(f5_precompile_capture_stderr(wl, cdir1, 1, err_log, sizeof err_log) == 1,
          "F5 unwritable pipelines dir must fail loudly (rc=1)");
    CHECK(stat(mpath1, &st) != 0 && errno == ENOENT,
          "F5 unwritable pipelines dir must unlink stale manifest and write none");
    CHECK(chmod(pdir, 0755) == 0, "F5 restore pipelines dir mode");
  }
  // 6b. Archive flush persistence failure (unpersisted > 0, sealed_shards == 0).
  atomic_store(&g_mock_cache_fail_persist, 1);
  CHECK(f5_precompile_capture_stderr(wl, cdir1, 1, err_log, sizeof err_log) == 1,
        "F5 unpersisted pipeline archive must fail loudly (rc=1)");
  CHECK(stat(mpath1, &st) != 0 && errno == ENOENT,
        "F5 unpersisted pipeline archive must not write manifest");
  CHECK(strstr(err_log, "NOT sealed:") != NULL,
        "F5 failed persistence DONE line must not claim sealed");
  // 6c. Cold compiles with zero sealed shards (compiled > 0, sealed_shards == 0).
  atomic_store(&g_mock_cache_fail_persist, 2);
  CHECK(f5_precompile_capture_stderr(wl, cdir1, 1, err_log, sizeof err_log) == 1,
        "F5 zero sealed shards after cold compiles must fail loudly (rc=1)");
  CHECK(stat(mpath1, &st) != 0 && errno == ENOENT,
        "F5 zero sealed shards must not write manifest");
  atomic_store(&g_mock_cache_fail_persist, 0);
  // 6d. Cache unavailable / execCacheCounters returns 0.
  atomic_store(&g_mock_cache_disabled, 1);
  CHECK(f5_precompile_capture_stderr(wl, cdir1, 1, err_log, sizeof err_log) == 1,
        "F5 missing pipeline cache must fail loudly (rc=1)");
  CHECK(stat(mpath1, &st) != 0 && errno == ENOENT,
        "F5 missing pipeline cache must not write manifest");
  atomic_store(&g_mock_cache_disabled, 0);

  free(b_cs1); free(b_cs2); free(b_cs_ref); free(b_cs_hl); free(b_cs_hlp); free(b_vs); free(b_ps); free(b_ms); free(b_ps_ref);
  unlink(mpath1); unlink(mpath2); unlink(wl);
  // Each finished precompile leaves its stamp in the cache directory.
  snprintf(pdir, sizeof pdir, "%s/precompile_stamp.json", cdir1); CHECK(unlink(pdir) == 0, "F5 stamp in cdir1");
  snprintf(pdir, sizeof pdir, "%s/precompile_stamp.json", cdir2); CHECK(unlink(pdir) == 0, "F5 stamp in cdir2");
  snprintf(pdir, sizeof pdir, "%s/pipelines", cdir1); rmdir(pdir);
  snprintf(pdir, sizeof pdir, "%s/pipelines", cdir2); rmdir(pdir);
  // A precompile that succeeded also leaves its stamp in the cache dir.
  snprintf(pdir, sizeof pdir, "%s/precompile_stamp.json", cdir1); unlink(pdir);
  snprintf(pdir, sizeof pdir, "%s/precompile_stamp.json", cdir2); unlink(pdir);
  CHECK(rmdir(cdir1) == 0, "F5 cleanup rmdir(cdir1)");
  CHECK(rmdir(cdir2) == 0, "F5 cleanup rmdir(cdir2)");
  CHECK(rmdir(dir) == 0, "F5 cleanup rmdir(dir)");
  printf("PASS test_k_worklist_precompile_f5\n");
}

static void test_l_d11_pso_refusal_event_fence_and_queue_reuse(void) {
  // Through gfx_queue.c, gfx_fence.c and exec.c: 1. An ExecuteCommandLists refused for its PSO fails Signal(f0, 1) and Signal(f1, 1) on Q0, wakes a
  // waiting HANDLE event on f0, gives GetCompletedValue()==UINT64_MAX and DXGI_ERROR_DEVICE_REMOVED for later registrations, and its label outputs
  // fail the WAIT_LABEL on Q1. 2. A new queue in the place of the destroyed one (index 0) starts without that failure: Signal(f2, 1) succeeds.
  Env e;
  CHECK(env_init(&e, 0u) == 1, "L: env_init");
  comp_set_fail(91, 1);
  ID3D12PipelineState *bad_pso = make_cs_pso(&e, 91);
  CHECK(bad_pso != NULL, "L: bad_pso created lazily");

  uint64_t label_va = 0, bad_va = 0;
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "L: reserve label");
  CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "L: commit label");
  uint32_t zero = 0;
  CHECK(memHostWrite(e.mem, label_va, &zero, 4, &bad_va), "L: zero label");

  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  void *alp = NULL, *clp = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alp) == S_OK, "L: alloc");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alp, NULL, &IID_ID3D12GraphicsCommandList6, &clp) == S_OK, "L: list");
  ID3D12CommandAllocator *al = (ID3D12CommandAllocator *)alp;
  ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)clp;
  cl->v->SetComputeRootSignature(cl, e.rs);
  cl->v->SetPipelineState(cl, bad_pso);
  cl->v->Dispatch(cl, 1, 1, 1);
  CHECK(gfxListWriteLabel(cl, label_va, 4, 77u) == S_OK, "L: write label 77");
  CHECK(cl->v->Close(cl) == S_OK, "L: Close");

  void *f0p = NULL, *f1p = NULL, *f2p = NULL, *flblp = NULL;
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f0p) == S_OK, "L: f0");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f1p) == S_OK, "L: f1");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f2p) == S_OK, "L: f2");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &flblp) == S_OK, "L: flbl");
  ID3D12Fence *f0 = (ID3D12Fence *)f0p;
  ID3D12Fence *f1 = (ID3D12Fence *)f1p;
  ID3D12Fence *f2 = (ID3D12Fence *)f2p;
  ID3D12Fence *flbl = (ID3D12Fence *)flblp;

  _Atomic int ev0 = 0, ev1 = 0, ev0_post = 0, ev_lbl = 0;
  CHECK(f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev0) == S_OK, "L: reg ev0");
  CHECK(f1->v->SetEventOnCompletion(f1, 1, (HANDLE)&ev1) == S_OK, "L: reg ev1");
  CHECK(flbl->v->SetEventOnCompletion(flbl, 1, (HANDLE)&ev_lbl) == S_OK, "L: reg ev_lbl");

  // Q1 waits on label_va == 77, which Q0's refused list would write -> must fail.
  CHECK(gfxQueueWaitLabel(q1, label_va, 4, 0xffffffffull, EXEC_CMP_EQ, 77u) == S_OK, "L: Q1 wait label 77");
  CHECK(q1->v->Signal(q1, flbl, 1) == S_OK, "L: Q1 Signal flbl");

  void *lists[1] = {cl};
  q0->v->ExecuteCommandLists(q0, 1, lists);
  CHECK(q0->v->Signal(q0, f0, 1) == S_OK, "L: Signal f0");
  CHECK(q0->v->Signal(q0, f1, 1) == S_OK, "L: Signal f1");
  execDrain(e.exec);

  CHECK(execIsDead(e.exec) == 0, "L: scoped pso-failed keeps exec alive");
  CHECK(execFaultCounts(e.exec).pso_failed == 1, "L: pso_failed==1");
  CHECK(atomic_load(&ev0) == 1, "L: B1/C5 pre-registered ev0 woken on scoped failure");
  CHECK(atomic_load(&ev1) == 1, "L: C3 second Signal(f1,1) also failed and woke ev1");
  CHECK(atomic_load(&ev_lbl) == 1, "L: C4 PSO-refused label output woke dependent Q1 waiter");
  CHECK(f0->v->GetCompletedValue(f0) == UINT64_MAX, "L: B1 f0 GetCompletedValue==UINT64_MAX");
  CHECK(f1->v->GetCompletedValue(f1) == UINT64_MAX, "L: C3 f1 GetCompletedValue==UINT64_MAX");
  CHECK(flbl->v->GetCompletedValue(flbl) == UINT64_MAX, "L: C4 flbl GetCompletedValue==UINT64_MAX");
  CHECK(f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev0_post) == (HRESULT)0x887A0005u,
        "L: C5 post-failure SetEventOnCompletion returns DXGI_ERROR_DEVICE_REMOVED");

  // Release failed q0 (index 0) and create fresh q_new reusing index 0 -> Signal(f2, 1) must succeed.
  uint32_t old_idx = gfxQueueIndex(q0);
  q0->v->Release(q0);
  ID3D12CommandQueue *q_new = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  CHECK(gfxQueueIndex(q_new) == old_idx, "L: reused queue index %u", old_idx);
  CHECK(q_new->v->Signal(q_new, f2, 1) == S_OK, "L: Signal f2 on reused queue");
  execDrain(e.exec);
  CHECK(f2->v->GetCompletedValue(f2) == 1, "L: C3 reused queue Signal(f2,1) succeeded (got %llu)",
        (unsigned long long)f2->v->GetCompletedValue(f2));

  q_new->v->Release(q_new); q1->v->Release(q1);
  flbl->v->Release(flbl); f2->v->Release(f2); f1->v->Release(f1); f0->v->Release(f0);
  cl->v->Release(cl); al->v->Release(al); bad_pso->v->Release(bad_pso);
  env_destroy(&e);
  printf("PASS test_l_d11_pso_refusal_event_fence_and_queue_reuse\n");
}

// M: the wait for a PSO has a limit for each queue, does not disturb other queues, and after it the failure reaches the fences and labels that depend
// on it.
typedef struct {
  ID3D12CommandQueue *q;
  ID3D12Fence *f;
  uint64_t val;
  _Atomic int started;
  _Atomic int done;
  HRESULT hr;
} SignalArgs;

static void *signal_thread_fn(void *arg) {
  SignalArgs *a = (SignalArgs *)arg;
  atomic_store_explicit(&a->started, 1, memory_order_release);
  a->hr = a->q->v->Signal(a->q, a->f, a->val);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void test_m_bounded_pso_wait_per_queue_isolation_and_d11(void) {
  unsigned f0_err = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "M: env_init");
  GfxDevice *gd = (GfxDevice *)e.dev;
  // The limit is GFX_PSO_WAIT_DEFAULT_MS by default, and 0 does not turn it off.
  CHECK(gfxDevicePsoWaitTimeoutMs(gd) == GFX_PSO_WAIT_DEFAULT_MS, "M: default timeout=%u", gfxDevicePsoWaitTimeoutMs(gd));
  gfxDeviceSetPsoWaitTimeoutMs(gd, 0u);
  CHECK(gfxDevicePsoWaitTimeoutMs(gd) == GFX_PSO_WAIT_DEFAULT_MS, "M: 0 clamps to default=%u", gfxDevicePsoWaitTimeoutMs(gd));
  gfxDeviceSetPsoWaitTimeoutMs(gd, 250u);
  CHECK(gfxDevicePsoWaitTimeoutMs(gd) == 250u, "M: tight bound set to 250ms");

  uint64_t label_va = 0, bad_va = 0;
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &label_va) == MEM_OK, "M: reserve label");
  CHECK(memCommit(e.mem, label_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "M: commit label");
  uint32_t zero = 0;
  CHECK(memHostWrite(e.mem, label_va, &zero, 4, &bad_va), "M: zero label");

  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE); // independent sibling queue
  ID3D12CommandQueue *q2 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE); // label-dependent queue on q0
  CHECK(q0 && q1 && q2, "M: queues");

  comp_set_hold(95, 1);
  ID3D12PipelineState *pso_stuck = make_cs_pso(&e, 95);
  ID3D12PipelineState *pso_fast  = make_cs_pso(&e, 96);
  ID3D12PipelineState *pso_after = make_cs_pso(&e, 97);
  ID3D12PipelineState *pso_early = make_cs_pso(&e, 101);
  CHECK(pso_stuck && pso_fast && pso_after && pso_early, "M: psos");
  CHECK(gfxPsoEnsure(gd, (GfxPso *)pso_early, "M-early") == S_OK, "M: precompile pso_early");

  void *al0p = NULL, *cl0p = NULL, *al1p = NULL, *cl1p = NULL, *al1bp = NULL, *cl1bp = NULL, *alep = NULL, *clep = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al0p) == S_OK, "M: al0");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al0p, NULL, &IID_ID3D12GraphicsCommandList6, &cl0p) == S_OK, "M: cl0");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1p) == S_OK, "M: al1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p) == S_OK, "M: cl1");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1bp) == S_OK, "M: al1b");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1bp, NULL, &IID_ID3D12GraphicsCommandList6, &cl1bp) == S_OK, "M: cl1b");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alep) == S_OK, "M: ale");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alep, NULL, &IID_ID3D12GraphicsCommandList6, &clep) == S_OK, "M: cle");
  ID3D12CommandAllocator *al0 = (ID3D12CommandAllocator *)al0p, *al1 = (ID3D12CommandAllocator *)al1p,
                         *al1b = (ID3D12CommandAllocator *)al1bp, *ale = (ID3D12CommandAllocator *)alep;
  ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)cl0p, *cl1 = (ID3D12GraphicsCommandList6 *)cl1p,
                             *cl1b = (ID3D12GraphicsCommandList6 *)cl1bp, *cle = (ID3D12GraphicsCommandList6 *)clep;

  // Earlier work submitted on q0 before gated cl0.
  cle->v->SetComputeRootSignature(cle, e.rs);
  cle->v->SetPipelineState(cle, pso_early);
  cle->v->Dispatch(cle, 1, 1, 1);
  CHECK(cle->v->Close(cle) == S_OK, "M: cle Close");

  // cl0 has a ready dispatch (pso_early) and a stuck one (pso_stuck): after the time limit timed_out_ops must be 1, and drop_failed_disp must count
  // both.
  cl0->v->SetComputeRootSignature(cl0, e.rs);
  cl0->v->SetPipelineState(cl0, pso_early);
  cl0->v->Dispatch(cl0, 1, 1, 1);
  cl0->v->SetPipelineState(cl0, pso_stuck);
  cl0->v->Dispatch(cl0, 1, 1, 1);
  CHECK(gfxListWriteLabel(cl0, label_va, 4, 88u) == S_OK, "M: cl0 write label 88");
  CHECK(cl0->v->Close(cl0) == S_OK, "M: cl0 Close");

  cl1->v->SetComputeRootSignature(cl1, e.rs);
  cl1->v->SetPipelineState(cl1, pso_fast);
  cl1->v->Dispatch(cl1, 2, 1, 1);
  CHECK(cl1->v->Close(cl1) == S_OK, "M: cl1 Close");

  cl1b->v->SetComputeRootSignature(cl1b, e.rs);
  cl1b->v->SetPipelineState(cl1b, pso_after);
  cl1b->v->Dispatch(cl1b, 3, 1, 1);
  CHECK(cl1b->v->Close(cl1b) == S_OK, "M: cl1b Close");

  void *f0p = NULL, *fq1p = NULL, *fdepp = NULL, *fearlp = NULL;
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f0p) == S_OK, "M: f0");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fq1p) == S_OK, "M: fq1");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fdepp) == S_OK, "M: fdep");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fearlp) == S_OK, "M: fearly");
  ID3D12Fence *f0 = (ID3D12Fence *)f0p, *fq1 = (ID3D12Fence *)fq1p,
              *fdep = (ID3D12Fence *)fdepp, *fearly = (ID3D12Fence *)fearlp;

  _Atomic int ev0 = 0, ev_dep = 0, ev0_post = 0;
  CHECK(f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev0) == S_OK, "M: reg ev0");
  CHECK(fdep->v->SetEventOnCompletion(fdep, 1, (HANDLE)&ev_dep) == S_OK, "M: reg ev_dep");
  CHECK(gfxQueueWaitLabel(q2, label_va, 4, 0xffffffffull, EXEC_CMP_EQ, 88u) == S_OK, "M: q2 wait label 88");
  CHECK(q2->v->Signal(q2, fdep, 1) == S_OK, "M: q2 Signal fdep");

  // Submit earlier work on q0 before launching gated cl0.
  void *le[1] = { cle };
  q0->v->ExecuteCommandLists(q0, 1, le);
  CHECK(q0->v->Signal(q0, fearly, 1) == S_OK, "M: q0 Signal fearly=1");

  comp_wait_started(95);
  uint64_t t_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  SubmitArgs sa = { .q = q0, .cl = cl0 };
  pthread_t t1, t_sig;
  CHECK(pthread_create(&t1, NULL, submit_thread_fn, &sa) == 0, "M: pthread_create t1");
  wait_pso_waiters(&e, 1);

  // q0->Signal(f0, 1) from another thread while q0 waits for cl0's PSO: q->submit_mu must hold t_sig behind cl0.
  SignalArgs siga = { .q = q0, .f = f0, .val = 1 };
  CHECK(pthread_create(&t_sig, NULL, signal_thread_fn, &siga) == 0, "M: pthread_create t_sig");
  while (!atomic_load_explicit(&siga.started, memory_order_acquire)) sched_yield();

  // While q0 waits for pso_stuck: (1) its earlier work (fearly==1) completes, (2) q1 compiles pso_fast, runs, and completes fq1==1 before q0's time
  // is up, (3) the later Signal (t_sig / f0) stays behind cl0.
  void *l1[1] = { cl1 };
  q1->v->ExecuteCommandLists(q1, 1, l1);
  CHECK(q1->v->Signal(q1, fq1, 1) == S_OK, "M: q1 Signal fq1=1");
  // Wait only for fearly and fq1, not with execWaitIdleNoFault: q2 waits on WAIT_LABEL(label_va==88) for cl0 on purpose.
  {
    uint64_t dl = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 150000000ull;
    while ((fearly->v->GetCompletedValue(fearly) < 1 || fq1->v->GetCompletedValue(fq1) < 1) &&
           clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < dl) {
      sched_yield();
    }
  }
  CHECK(fearly->v->GetCompletedValue(fearly) == 1, "M: earlier q0 work fearly==1 completed while q0 gated");
  CHECK(fq1->v->GetCompletedValue(fq1) == 1, "M: sibling q1 completed fq1==1 while q0 gated");
  CHECK(atomic_load_explicit(&sa.returned, memory_order_acquire) == 0,
        "M: sibling q1 must finish STRICTLY BEFORE q0 times out (sa.returned=%d)", atomic_load(&sa.returned));
  CHECK(gfxPsoWaitStats(gd).timeouts == 0,
        "M: sibling q1 must finish STRICTLY BEFORE q0 times out (timeouts=%llu)", (unsigned long long)gfxPsoWaitStats(gd).timeouts);
  CHECK(atomic_load_explicit(&siga.done, memory_order_acquire) == 0 && f0->v->GetCompletedValue(f0) == 0,
        "M: same-queue Signal(f0) must NOT overtake gated cl0 (sig_done=%d f0=%llu)",
        atomic_load(&siga.done), (unsigned long long)f0->v->GetCompletedValue(f0));

  // Join Thread 1 (bounded timeout ~250ms) and Thread 2 (q0->Signal ordered strictly after timeout refusal!).
  pthread_join(t1, NULL);
  pthread_join(t_sig, NULL);
  uint64_t t_elapsed_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t_start) / 1000000ull;
  CHECK(t_elapsed_ms >= 200ull && t_elapsed_ms < 5000ull, "M: bounded timeout elapsed=%llums", (unsigned long long)t_elapsed_ms);
  CHECK(siga.hr == S_OK, "M: ordered post-timeout Signal returned S_OK");

  // Sibling q1 continues healthy work after q0 timeout.
  void *l1b[1] = { cl1b };
  q1->v->ExecuteCommandLists(q1, 1, l1b);
  CHECK(q1->v->Signal(q1, fq1, 2) == S_OK, "M: q1 Signal fq1=2 after q0 timeout");
  execDrain(e.exec);

  GfxPsoWaitStats ws = gfxPsoWaitStats(gd);
  CHECK(ws.timeouts == 1, "M: timeouts=%llu (want 1)", (unsigned long long)ws.timeouts);
  CHECK(ws.waits >= 1, "M: waits=%llu (want >=1)", (unsigned long long)ws.waits);
  CHECK(ws.max_wait_ns >= 200000000ull, "M: max_wait_ns=%llu (want >=200ms)", (unsigned long long)ws.max_wait_ns);
  CHECK(ws.total_wait_ns >= ws.max_wait_ns, "M: total_wait_ns >= max_wait_ns");
  CHECK(ws.timed_out_ops == 1, "M: timed_out_ops=%llu (want exact 1 unready op)", (unsigned long long)ws.timed_out_ops);
  CHECK(gfxDropCounts(e.dev).failed_disp == 2,
        "M: drop_failed_disp=%llu (want ALL 2 discarded dispatches in refused batch)", (unsigned long long)gfxDropCounts(e.dev).failed_disp);
  CHECK(execIsDead(e.exec) == 0, "M: scoped pso-wait-timeout keeps exec alive");
  CHECK(execFaultCounts(e.exec).pso_failed >= 1, "M: execFaultCounts.pso_failed >= 1");
  CHECK(atomic_load(&ev0) == 1, "M: same-queue Signal f0 waiter woken after ordered refusal");
  CHECK(atomic_load(&ev_dep) == 1, "M: dependent q2 label waiter woken");
  CHECK(f0->v->GetCompletedValue(f0) == UINT64_MAX, "M: f0==UINT64_MAX");
  CHECK(fdep->v->GetCompletedValue(fdep) == UINT64_MAX, "M: fdep==UINT64_MAX");
  CHECK(f0->v->SetEventOnCompletion(f0, 1, (HANDLE)&ev0_post) == (HRESULT)0x887A0005u, "M: post-timeout f0 returns DEVICE_REMOVED");
  CHECK(fq1->v->GetCompletedValue(fq1) == 2, "M: independent sibling q1 still healthy (fq1=%llu)", (unsigned long long)fq1->v->GetCompletedValue(fq1));

  // The held worker goes on; the wait that ran out must be in pso_stuck's record.
  comp_set_hold(95, 0);
  gfxBgPsoStop(gd);
  GfxPsoX11Rec mrecs[16];
  uint32_t mnr = gfxPsoLatencyCopy(gd, mrecs, 16);
  int saw_timeout_wait_rec = 0;
  for (uint32_t i = 0; i < mnr; i++) {
    if (mrecs[i].wait_ns >= 200000000ull) saw_timeout_wait_rec = 1;
  }
  CHECK(saw_timeout_wait_rec, "M: timed-out gate wait (>=200ms) recorded in X11 latency ring");

  fearly->v->Release(fearly); fdep->v->Release(fdep); fq1->v->Release(fq1); f0->v->Release(f0);
  cle->v->Release(cle); ale->v->Release(ale);
  cl1b->v->Release(cl1b); al1b->v->Release(al1b);
  cl1->v->Release(cl1); al1->v->Release(al1);
  cl0->v->Release(cl0); al0->v->Release(al0);
  pso_early->v->Release(pso_early); pso_after->v->Release(pso_after); pso_fast->v->Release(pso_fast); pso_stuck->v->Release(pso_stuck);
  q2->v->Release(q2); q1->v->Release(q1); q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0_err) printf("PASS test_m_bounded_pso_wait_per_queue_isolation_and_d11\n");
}

// N: the log of compile times. Ready, waited for, failed and WAIT_HIT; a list that is never submitted does not stamp first_use_ns; the triangle and
// the rectangle form have records of their own; a stage that fails with lazy_pso==0 is in the ring too.
static void test_n_x11_compile_latency_log(void) {
  unsigned f0_err = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "N: env_init");
  GfxDevice *gd = (GfxDevice *)e.dev;
  gfxDeviceSetPsoLogForTest(gd, 1);
  // stderr goes to a file, so that the [PSO_X11*], [PSO_X11_USE*] and [PSO_X11_WAIT*] lines are checked beside the ring in memory.
  FILE *cap_fp = tmpfile();
  int saved_stderr = -1;
  if (cap_fp) {
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    if (saved_stderr >= 0) dup2(fileno(cap_fp), STDERR_FILENO);
  }
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12Resource *rtv_res = make_tex2d_rtv(&e);
  CHECK(q0 && rtv_res, "N: q0 & rtv_res");

  // 1. Pre-compiled (ready before first submit): first_use_ns >= compile_end_ns, wait_ns == 0.
  ID3D12PipelineState *pso_pre = make_cs_pso(&e, 98);
  CHECK(pso_pre != NULL, "N: pso_pre");
  CHECK(gfxPsoEnsure(gd, (GfxPso *)pso_pre, "TestN-Prewarm") == S_OK, "N: prewarm pso_pre");
  void *al0p = NULL, *cl0p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al0p) == S_OK, "N: al0");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al0p, NULL, &IID_ID3D12GraphicsCommandList6, &cl0p) == S_OK, "N: cl0");
  ID3D12CommandAllocator *al0 = (ID3D12CommandAllocator *)al0p;
  ID3D12GraphicsCommandList6 *cl0 = (ID3D12GraphicsCommandList6 *)cl0p;
  cl0->v->SetComputeRootSignature(cl0, e.rs);
  cl0->v->SetPipelineState(cl0, pso_pre);
  cl0->v->Dispatch(cl0, 1, 1, 1);
  CHECK(cl0->v->Close(cl0) == S_OK, "N: cl0 Close");
  void *l0[1] = { cl0 };
  q0->v->ExecuteCommandLists(q0, 1, l0);

  // 2. Cold gate hit during ExecuteCommandLists: wait_ns >= 15ms, first_use_ns >= created_ns.
  comp_set_hold(99, 1);
  ID3D12PipelineState *pso_cold = make_cs_pso(&e, 99);
  CHECK(pso_cold != NULL, "N: pso_cold");
  void *al1p = NULL, *cl1p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al1p) == S_OK, "N: al1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p) == S_OK, "N: cl1");
  ID3D12CommandAllocator *al1 = (ID3D12CommandAllocator *)al1p;
  ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)cl1p;
  cl1->v->SetComputeRootSignature(cl1, e.rs);
  cl1->v->SetPipelineState(cl1, pso_cold);
  cl1->v->Dispatch(cl1, 1, 1, 1);
  CHECK(cl1->v->Close(cl1) == S_OK, "N: cl1 Close");
  comp_wait_started(99);
  SubmitArgs sa = { .q = q0, .cl = cl1 };
  pthread_t t1;
  CHECK(pthread_create(&t1, NULL, submit_thread_fn, &sa) == 0, "N: pthread_create t1");
  wait_pso_waiters(&e, 1);
  struct timespec ts = { 0, 20000000L }; // 20ms deterministic gate dwell
  nanosleep(&ts, NULL);
  comp_set_hold(99, 0);
  pthread_join(t1, NULL);

  // 3. Failed compile: recorded with failed==1, stage_outcome==FAIL, pipe_outcome==FAIL, handle==0.
  comp_set_fail(100, 1);
  ID3D12PipelineState *pso_bad = make_cs_pso(&e, 100);
  CHECK(pso_bad != NULL, "N: pso_bad");
  void *al2p = NULL, *cl2p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al2p) == S_OK, "N: al2");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p) == S_OK, "N: cl2");
  ID3D12CommandAllocator *al2 = (ID3D12CommandAllocator *)al2p;
  ID3D12GraphicsCommandList6 *cl2 = (ID3D12GraphicsCommandList6 *)cl2p;
  cl2->v->SetComputeRootSignature(cl2, e.rs);
  cl2->v->SetPipelineState(cl2, pso_bad);
  cl2->v->Dispatch(cl2, 1, 1, 1);
  CHECK(cl2->v->Close(cl2) == S_OK, "N: cl2 Close");
  void *l2[1] = { cl2 };
  q0->v->ExecuteCommandLists(q0, 1, l2);

  // 4. Unsubmitted list + WAIT_HIT outcome: binding & recording without ExecuteCommandLists must not stamp first_use_ns.
  atomic_store_explicit(&g_mock_pipe_outcome, EXEC_PIPE_OUTCOME_WAIT_HIT, memory_order_release);
  ID3D12PipelineState *pso_unsub = make_cs_pso(&e, 102);
  CHECK(pso_unsub != NULL, "N: pso_unsub");
  CHECK(gfxPsoEnsure(gd, (GfxPso *)pso_unsub, "TestN-WaitHit") == S_OK, "N: compile pso_unsub");
  atomic_store_explicit(&g_mock_pipe_outcome, EXEC_PIPE_OUTCOME_COMPILED, memory_order_release);
  void *al3p = NULL, *cl3p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al3p) == S_OK, "N: al3");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al3p, pso_unsub, &IID_ID3D12GraphicsCommandList6, &cl3p) == S_OK, "N: cl3");
  ID3D12CommandAllocator *al3 = (ID3D12CommandAllocator *)al3p;
  ID3D12GraphicsCommandList6 *cl3 = (ID3D12GraphicsCommandList6 *)cl3p;
  cl3->v->SetComputeRootSignature(cl3, e.rs);
  cl3->v->SetPipelineState(cl3, pso_unsub);
  cl3->v->Dispatch(cl3, 1, 1, 1);
  CHECK(cl3->v->Close(cl3) == S_OK, "N: cl3 Close (intentionally unsubmitted!)");

  // 5. Base vs RECT variant independence on a single graphics PSO (independent first_use_ns & wait_ns).
  ID3D12PipelineState *pso_gfx = make_gfx_pso(&e, 103, 104);
  CHECK(pso_gfx != NULL, "N: pso_gfx");
  CHECK(gfxPsoEnsure(gd, (GfxPso *)pso_gfx, "TestN-GfxBase") == S_OK, "N: precompile base gfx");
  // Submit base draw first (wait_ns == 0), then submit cold held RECT draw (wait_ns >= 15ms).
  void *dh_p = NULL;
  D3D12_DESCRIPTOR_HEAP_DESC dhd = { .Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1 };
  CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &dhd, &IID_ID3D12DescriptorHeap, &dh_p) == S_OK, "N: rtv heap");
  ID3D12DescriptorHeap *rtv_heap = (ID3D12DescriptorHeap *)dh_p;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_h;
  rtv_heap->v->GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv_h);
  e.dev->v->CreateRenderTargetView(e.dev, rtv_res, NULL, rtv_h);
  D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
  D3D12_RECT sc = { 0, 0, 64, 64 };

  void *al4p = NULL, *cl4p = NULL, *al5p = NULL, *cl5p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al4p) == S_OK, "N: al4");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al4p, NULL, &IID_ID3D12GraphicsCommandList6, &cl4p) == S_OK, "N: cl4");
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &al5p) == S_OK, "N: al5");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al5p, NULL, &IID_ID3D12GraphicsCommandList6, &cl5p) == S_OK, "N: cl5");
  ID3D12CommandAllocator *al4 = (ID3D12CommandAllocator *)al4p, *al5 = (ID3D12CommandAllocator *)al5p;
  ID3D12GraphicsCommandList6 *cl4 = (ID3D12GraphicsCommandList6 *)cl4p, *cl5 = (ID3D12GraphicsCommandList6 *)cl5p;

  cl4->v->SetGraphicsRootSignature(cl4, e.rs);
  cl4->v->SetPipelineState(cl4, pso_gfx);
  cl4->v->OMSetRenderTargets(cl4, 1, &rtv_h, 0, NULL);
  cl4->v->RSSetViewports(cl4, 1, &vp);
  cl4->v->RSSetScissorRects(cl4, 1, &sc);
  cl4->v->IASetPrimitiveTopology(cl4, 4u); // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
  cl4->v->DrawInstanced(cl4, 3, 1, 0, 0);
  CHECK(cl4->v->Close(cl4) == S_OK, "N: cl4 Close");
  void *l4[1] = { cl4 };
  q0->v->ExecuteCommandLists(q0, 1, l4);

  comp_set_hold_rect(103, 1);
  cl5->v->SetGraphicsRootSignature(cl5, e.rs);
  cl5->v->SetPipelineState(cl5, pso_gfx);
  cl5->v->OMSetRenderTargets(cl5, 1, &rtv_h, 0, NULL);
  cl5->v->RSSetViewports(cl5, 1, &vp);
  cl5->v->RSSetScissorRects(cl5, 1, &sc);
  cl5->v->IASetPrimitiveTopology(cl5, 17u); // D3D_PRIMITIVE_TOPOLOGY_RECTLIST
  cl5->v->DrawInstanced(cl5, 3, 1, 0, 0);
  CHECK(cl5->v->Close(cl5) == S_OK, "N: cl5 Close");
  comp_wait_rect_started(103);
  SubmitArgs sa_rect = { .q = q0, .cl = cl5 };
  pthread_t t_rect;
  CHECK(pthread_create(&t_rect, NULL, submit_thread_fn, &sa_rect) == 0, "N: pthread_create t_rect");
  wait_pso_waiters(&e, 1);
  nanosleep(&ts, NULL);
  comp_set_hold_rect(103, 0);
  pthread_join(t_rect, NULL);
  execDrain(e.exec);

  GfxPsoWaitStats ws = gfxPsoWaitStats(gd);
  CHECK(ws.x11_records == 6, "N: x11_records=%llu (want 6: pre, cold, bad, unsub, gfx_base, gfx_rect)", (unsigned long long)ws.x11_records);
  CHECK(ws.waits >= 2 && ws.timeouts == 0, "N: waits=%llu timeouts=%llu", (unsigned long long)ws.waits, (unsigned long long)ws.timeouts);

  GfxPsoX11Rec recs[16];
  uint32_t nr = gfxPsoLatencyCopy(gd, recs, 16);
  CHECK(nr == 6, "N: gfxPsoLatencyCopy=%u (want 6)", nr);
  if (nr == 6) {
    // Record 0: prewarmed pso_pre
    CHECK(recs[0].seq == 1 && recs[0].kind == 2u && recs[0].failed == 0 && recs[0].handle != 0, "N: rec0 ok");
    CHECK(recs[0].created_ns > 0 && recs[0].compile_start_ns >= recs[0].created_ns && recs[0].compile_end_ns >= recs[0].compile_start_ns, "N: rec0 timestamps ordered");
    CHECK(recs[0].first_use_ns >= recs[0].compile_end_ns, "N: rec0 prewarmed first_use_ns >= compile_end_ns");
    CHECK(recs[0].wait_ns == 0, "N: rec0 prewarmed wait_ns==0 (got %llu)", (unsigned long long)recs[0].wait_ns);
    CHECK(recs[0].stage_metallib_bytes > 0 && recs[0].stage_outcome == GFX_PSO_STAGE_MISS && recs[0].pipe_outcome == GFX_PSO_PIPE_COMPILED,
          "N: rec0 bytes=%llu st=%u pi=%u", (unsigned long long)recs[0].stage_metallib_bytes, recs[0].stage_outcome, recs[0].pipe_outcome);
    // Record 1: cold gate-hit pso_cold
    CHECK(recs[1].seq == 2 && recs[1].kind == 2u && recs[1].failed == 0 && recs[1].handle != 0, "N: rec1 ok");
    CHECK(recs[1].first_use_ns >= recs[1].created_ns, "N: rec1 first_use_ns >= created_ns");
    CHECK(recs[1].wait_ns >= 10000000ull, "N: rec1 gate wait_ns=%llu (want >=10ms)", (unsigned long long)recs[1].wait_ns);
    CHECK(recs[1].stage_metallib_bytes > 0 && recs[1].stage_outcome == GFX_PSO_STAGE_MISS && recs[1].pipe_outcome == GFX_PSO_PIPE_COMPILED,
          "N: rec1 bytes=%llu st=%u pi=%u", (unsigned long long)recs[1].stage_metallib_bytes, recs[1].stage_outcome, recs[1].pipe_outcome);
    // Record 2: failed pso_bad
    CHECK(recs[2].seq == 3 && recs[2].kind == 2u && recs[2].failed == 1 && recs[2].handle == 0, "N: rec2 failed");
    CHECK(recs[2].stage_outcome == GFX_PSO_STAGE_FAIL && recs[2].pipe_outcome == GFX_PSO_PIPE_FAIL,
          "N: rec2 outcomes st=%u pi=%u", recs[2].stage_outcome, recs[2].pipe_outcome);
    // Record 3: unsubmitted WAIT_HIT pso_unsub -> first_use_ns must stay 0 & pipe_outcome == WAIT_HIT.
    CHECK(recs[3].seq == 4 && recs[3].kind == 2u && recs[3].failed == 0 && recs[3].handle != 0, "N: rec3 ok");
    CHECK(recs[3].first_use_ns == 0, "N: unsubmitted pso_unsub must NOT stamp first_use_ns (got %llu)", (unsigned long long)recs[3].first_use_ns);
    CHECK(recs[3].pipe_outcome == GFX_PSO_PIPE_WAIT_HIT, "N: rec3 pipe_outcome=%u (want WAIT_HIT=%u)", recs[3].pipe_outcome, GFX_PSO_PIPE_WAIT_HIT);
    // Record 4 & 5: base gfx (is_rect==0, wait_ns==0) vs RECT gfx (is_rect==1, wait_ns>=10ms, distinct first_use_ns)
    CHECK(recs[4].kind == 0u && recs[4].is_rect == 0u && recs[4].failed == 0 && recs[4].wait_ns == 0 && recs[4].first_use_ns > 0,
          "N: rec4 gfx base rect=%u wait=%llu fu=%llu", recs[4].is_rect, (unsigned long long)recs[4].wait_ns, (unsigned long long)recs[4].first_use_ns);
    CHECK(recs[5].kind == 0u && recs[5].is_rect == 1u && recs[5].failed == 0 && recs[5].wait_ns >= 10000000ull && recs[5].first_use_ns > recs[4].first_use_ns,
          "N: rec5 gfx rect=%u wait=%llu fu=%llu (base fu=%llu)", recs[5].is_rect, (unsigned long long)recs[5].wait_ns,
          (unsigned long long)recs[5].first_use_ns, (unsigned long long)recs[4].first_use_ns);
  }

  cl5->v->Release(cl5); al5->v->Release(al5);
  cl4->v->Release(cl4); al4->v->Release(al4);
  rtv_heap->v->Release(rtv_heap); pso_gfx->v->Release(pso_gfx);
  cl3->v->Release(cl3); al3->v->Release(al3); pso_unsub->v->Release(pso_unsub);
  cl2->v->Release(cl2); al2->v->Release(al2); pso_bad->v->Release(pso_bad);
  cl1->v->Release(cl1); al1->v->Release(al1); pso_cold->v->Release(pso_cold);
  cl0->v->Release(cl0); al0->v->Release(al0); pso_pre->v->Release(pso_pre);
  rtv_res->v->Release(rtv_res); q0->v->Release(q0);
  env_destroy(&e);

  // 6. A stage that fails with lazy_pso == 0 must be recorded too.
  {
    Env ee;
    memset(&ee, 0, sizeof ee);
    pthread_mutex_init(&ee.fault_mu, NULL);
    comp_reset();
    tex_reset_counters();
    MemErr me = MEM_OK;
    ee.mem = memCreate(NULL, &me);
    ee.tex = texCreate(ee.mem);
    ExecConfig ec = { .queues = 2, .view_rows = 64, .sampler_rows = 32, .ended = on_exec_ended, .fault = on_exec_fault, .ctx = &ee, .clock_hz = 100000000ull };
    ExecErr xerr = EXEC_OK;
    ee.exec = execCreate(NULL, ee.mem, &ec, &xerr);
    GfxConfig gc = { .fault = on_gfx_fault, .log = on_gfx_log, .set_event = on_gfx_set_event, .ctx = &ee,
                     .queues = 2, .view_rows = 64, .sampler_rows = 32, .timestamp_hz = 100000000ull, .lazy_pso = 0 };
    void *edev = NULL;
    CHECK(gfxCreateDevice(ee.mem, ee.tex, ee.exec, &gc, &IID_ID3D12Device2, &edev) == S_OK, "N-eager: create dev");
    ee.dev = (ID3D12Device2 *)edev;
    ((GfxDevice *)edev)->kept_draws = g_kept_draws;
    D3D12_ROOT_SIGNATURE_DESC rsd = {0}; void *rsb = NULL; size_t rsl = 0;
    CHECK(gfxSerializeRootSignature(&rsd, &rsb, &rsl) == S_OK, "N-eager: ser rs");
    void *rs = NULL;
    CHECK(ee.dev->v->CreateRootSignature(ee.dev, 0, rsb, rsl, &IID_ID3D12RootSignature, &rs) == S_OK, "N-eager: rs");
    free(rsb);
    ee.rs = (ID3D12RootSignature *)rs;

    comp_set_fail(105, 1);
    ID3D12PipelineState *bad_eager = make_cs_pso(&ee, 105);
    CHECK(bad_eager == NULL, "N-eager: failed stage returns NULL PSO");
    GfxPsoX11Rec erecs[4];
    uint32_t enr = gfxPsoLatencyCopy((GfxDevice *)ee.dev, erecs, 4);
    CHECK(enr == 1 && erecs[0].failed == 1 && erecs[0].stage_outcome == GFX_PSO_STAGE_FAIL &&
          erecs[0].pipe_outcome == GFX_PSO_PIPE_FAIL && erecs[0].handle == 0,
          "N-eager: stage failure recorded (nr=%u fail=%u st=%u pi=%u)",
          enr, enr ? erecs[0].failed : 99u, enr ? erecs[0].stage_outcome : 99u, enr ? erecs[0].pipe_outcome : 99u);
    env_destroy(&ee);
  }
  if (saved_stderr >= 0) {
    fflush(stderr);
    dup2(saved_stderr, STDERR_FILENO);
    close(saved_stderr);
    saved_stderr = -1;
  }
  if (cap_fp) {
    fseek(cap_fp, 0, SEEK_END);
    long sz = ftell(cap_fp);
    fseek(cap_fp, 0, SEEK_SET);
    char *lbuf = (sz > 0) ? (char *)calloc((size_t)sz + 1u, 1u) : NULL;
    if (lbuf) {
      size_t rd = fread(lbuf, 1u, (size_t)sz, cap_fp);
      lbuf[rd] = '\0';
      CHECK(strstr(lbuf, "[PSO_X11 #") != NULL, "N-log: emitted [PSO_X11 #...] line");
      const char *u_line = strstr(lbuf, "[PSO_X11_USE #");
      CHECK(u_line != NULL && strstr(u_line, "lead_ms=") != NULL,
            "N-log: emitted [PSO_X11_USE #...] update with lead_ms for prewarmed PSO");
      const char *w_line = strstr(lbuf, "[PSO_X11_WAIT #");
      CHECK(w_line != NULL && strstr(w_line, "wait_ms=") != NULL && strstr(w_line, "total_wait_ms=") != NULL,
            "N-log: emitted [PSO_X11_WAIT #...] update with wait_ms for cold PSO");
      // Verify at least one emitted wait_ms is genuinely > 0.000.
      double parsed_w = 0.0;
      if (w_line) {
        const char *wm = strstr(w_line, "wait_ms=");
        if (wm) parsed_w = strtod(wm + 8, NULL);
      }
      CHECK(parsed_w >= 10.0, "N-log: emitted [PSO_X11_WAIT] wait_ms=%.3f >= 10ms", parsed_w);
      free(lbuf);
    } else {
      CHECK(0, "N-log: captured stderr buffer was empty (sz=%ld)", sz);
    }
    fclose(cap_fp);
  }
  if (g_fails == f0_err) printf("PASS test_n_x11_compile_latency_log\n");
}

// O: 1. A GPU clock write in flight on the same address protects a WAIT_LABEL from failing because a refused batch would have written `va`. 2.
// gfxQueuePreWaitPsos without a lock, and gfxQueueRefusePreWaitTimeout. 3. gfxDeviceQuiescePsoWorkers waits for a late worker and lets no new
// background work start.
typedef struct { uint32_t id; uint32_t delay_ms; } UnholdArg;
static void *unhold_after_fn(void *raw) {
  UnholdArg *a = (UnholdArg *)raw;
  struct timespec ts = { 0, (long)a->delay_ms * 1000000L };
  nanosleep(&ts, NULL);
  comp_set_hold(a->id, 0);
  return NULL;
}

static void test_o_clock_overlap_prewait_and_teardown_quiesce(void) {
  unsigned f0_err = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "O: env_init");
  GfxDevice *gd = (GfxDevice *)e.dev;

  // Part 1: Overlapping-address healthy GPU clock write
  uint64_t clk_va = 0, bad_va = 0;
  CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &clk_va) == MEM_OK, "O: reserve clk page");
  CHECK(memCommit(e.mem, clk_va, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "O: commit clk page");
  uint64_t clk_va2 = clk_va + 16;
  uint32_t z = 0;
  CHECK(memHostWrite(e.mem, clk_va, &z, 4, &bad_va) && memHostWrite(e.mem, clk_va2, &z, 4, &bad_va), "O: zero clk VAs");

  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q2 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  void *fcp = NULL, *fc2p = NULL;
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fcp) == S_OK, "O: f_clk");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fc2p) == S_OK, "O: f_clk2");
  ID3D12Fence *f_clk = (ID3D12Fence *)fcp, *f_clk2 = (ID3D12Fence *)fc2p;

  // 1a: the clock write ends with the wanted value -> the waiter succeeds (1).
  pthread_mutex_lock(&g_edev->mu);
  g_edev->hold_clock_commit = 1;
  pthread_mutex_unlock(&g_edev->mu);
  ExecOp clk_op = { EXEC_OP_LABEL, 0 };
  ExecLabel clk_lbl = { .va = clk_va, .value = 0, .bytes = 4, .clock = 1 };
  ExecStream clk_s = { .version = EXEC_VERSION, .nops = 1, .ops = &clk_op, .nlabels = 1, .labels = &clk_lbl };
  CHECK(execSubmit(e.exec, 0, &clk_s) != 0, "O1a: submit clock label");
  CHECK(ed_wait_clock_held(g_edev, 2000000000ull), "O1a: clock ticket held in flight");

  CHECK(gfxQueueWaitLabel(q2, clk_va, 4, 0xffffffffull, EXEC_CMP_EQ, 0x12345678u) == S_OK, "O1a: q2 wait clk_va");
  CHECK(q2->v->Signal(q2, f_clk, 1) == S_OK, "O1a: q2 signal f_clk");
  ExecLabel ref_lbl = { .va = clk_va, .value = 0x12345678u, .bytes = 4, .clock = 0 };
  execQueueFailProducerLabels(e.exec, 1, &ref_lbl, 1);
  struct timespec t20 = { 0, 20000000L };
  nanosleep(&t20, NULL);
  CHECK(f_clk->v->GetCompletedValue(f_clk) == 0,
        "O1a: healthy in-flight clock write must NOT be failed early (got %llu)", (unsigned long long)f_clk->v->GetCompletedValue(f_clk));
  ed_release_held_clock(g_edev, 0x12345678u);
  execDrain(e.exec);
  CHECK(f_clk->v->GetCompletedValue(f_clk) == 1,
        "O1a: matching retired clock value must succeed f_clk==1 (got %llu)", (unsigned long long)f_clk->v->GetCompletedValue(f_clk));

  // 1b: it ends with another value -> then the waiter fails (UINT64_MAX).
  pthread_mutex_lock(&g_edev->mu);
  g_edev->hold_clock_commit = 1;
  pthread_mutex_unlock(&g_edev->mu);
  ExecLabel clk_lbl2 = { .va = clk_va2, .value = 0, .bytes = 4, .clock = 1 };
  ExecStream clk_s2 = { .version = EXEC_VERSION, .nops = 1, .ops = &clk_op, .nlabels = 1, .labels = &clk_lbl2 };
  CHECK(execSubmit(e.exec, 0, &clk_s2) != 0, "O1b: submit clock label 2");
  CHECK(ed_wait_clock_held(g_edev, 2000000000ull), "O1b: clock ticket 2 held in flight");

  CHECK(gfxQueueWaitLabel(q2, clk_va2, 4, 0xffffffffull, EXEC_CMP_EQ, 0x12345678u) == S_OK, "O1b: q2 wait clk_va2");
  CHECK(q2->v->Signal(q2, f_clk2, 1) == S_OK, "O1b: q2 signal f_clk2");
  ExecLabel ref_lbl2 = { .va = clk_va2, .value = 0x12345678u, .bytes = 4, .clock = 0 };
  execQueueFailProducerLabels(e.exec, 1, &ref_lbl2, 1);
  nanosleep(&t20, NULL);
  CHECK(f_clk2->v->GetCompletedValue(f_clk2) == 0,
        "O1b: clock2 in-flight must NOT fail early (got %llu)", (unsigned long long)f_clk2->v->GetCompletedValue(f_clk2));
  ed_release_held_clock(g_edev, 0x99999999u);
  execDrain(e.exec);
  CHECK(f_clk2->v->GetCompletedValue(f_clk2) == UINT64_MAX,
        "O1b: non-matching retired clock value must fail f_clk2==UINT64_MAX (got %llu)", (unsigned long long)f_clk2->v->GetCompletedValue(f_clk2));

  // Part 2: Unlocked pre-wait gfxQueuePreWaitPsos + gfxQueueRefusePreWaitTimeout (1x timeout, zero double-wait)
  gfxDeviceSetPsoWaitTimeoutMs(gd, 80u);
  comp_set_hold(106, 1);
  ID3D12PipelineState *pso_pw = make_cs_pso(&e, 106);
  void *alpw_p = NULL, *clpw_p = NULL, *fpw_p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alpw_p) == S_OK, "O2: alpw");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alpw_p, NULL, &IID_ID3D12GraphicsCommandList6, &clpw_p) == S_OK, "O2: clpw");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fpw_p) == S_OK, "O2: fpw");
  ID3D12CommandAllocator *alpw = (ID3D12CommandAllocator *)alpw_p;
  ID3D12GraphicsCommandList6 *clpw = (ID3D12GraphicsCommandList6 *)clpw_p;
  ID3D12Fence *fpw = (ID3D12Fence *)fpw_p;
  clpw->v->SetComputeRootSignature(clpw, e.rs);
  clpw->v->SetPipelineState(clpw, pso_pw);
  clpw->v->Dispatch(clpw, 1, 1, 1);
  CHECK(clpw->v->Close(clpw) == S_OK, "O2: clpw Close");
  void *lpw[1] = { clpw };
  GfxPsoPreWait pw;
  int pw_ok = gfxQueuePreWaitPsos(q1, 1, lpw, &pw);
  CHECK(pw_ok == 0 && pw.timed_out == 1, "O2: pre-wait timed out cleanly");
  CHECK(pw.items_heap == NULL && pw.nitems == 1u, "O2: <=64 timeout snapshot stored inline (zero malloc)");
  gfxQueueRefusePreWaitTimeout(q1, 1, lpw, &pw);
  gfxQueuePreWaitFlushLogs(q1, &pw);
  CHECK(q1->v->Signal(q1, fpw, 1) == S_OK, "O2: q1 signal fpw");
  execDrain(e.exec);
  CHECK(gfxPsoWaitStats(gd).timeouts == 1, "O2: single timeout counted (got %llu)", (unsigned long long)gfxPsoWaitStats(gd).timeouts);
  CHECK(fpw->v->GetCompletedValue(fpw) == UINT64_MAX, "O2: fpw==UINT64_MAX after pre-wait timeout refusal");
  comp_set_hold(106, 0);

  // Part 3: teardown in the real order (gfxDeviceQuiescePsoWorkers waits for a late worker and lets no new background work in)
  comp_set_hold(107, 1);
  ID3D12PipelineState *pso_late = make_cs_pso(&e, 107);
  void *all_p = NULL, *cll_p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &all_p) == S_OK, "O3: all");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, all_p, pso_late, &IID_ID3D12GraphicsCommandList6, &cll_p) == S_OK, "O3: cll");
  ID3D12CommandAllocator *all = (ID3D12CommandAllocator *)all_p;
  ID3D12GraphicsCommandList6 *cll = (ID3D12GraphicsCommandList6 *)cll_p;
  comp_wait_started(107);
  UnholdArg ua = { .id = 107, .delay_ms = 25u };
  pthread_t t_unhold;
  CHECK(pthread_create(&t_unhold, NULL, unhold_after_fn, &ua) == 0, "O3: create unhold thread");
  gfxDeviceQuiescePsoWorkers(e.dev);
  pthread_join(t_unhold, NULL);
  CHECK(atomic_load_explicit(&gd->pso_quiesced, memory_order_acquire) == 1, "O3: pso_quiesced set");
  CHECK(atomic_load_explicit(&((GfxPso *)pso_late)->lazy_pending, memory_order_acquire) == 0,
        "O3: late in-flight worker drained cleanly BEFORE gfxDeviceQuiescePsoWorkers returned");
  // Attempting to promote another PSO after quiesce must return -1 immediately without spawning work.
  ID3D12PipelineState *pso_after_q = make_cs_pso(&e, 108);
  CHECK(gfxBgPsoPromote(gd, (GfxPso *)pso_after_q, 0, 1, 0) == -1, "O3: promote rejected after quiesce");

  pso_after_q->v->Release(pso_after_q);
  cll->v->Release(cll); all->v->Release(all); pso_late->v->Release(pso_late);
  fpw->v->Release(fpw); clpw->v->Release(clpw); alpw->v->Release(alpw); pso_pw->v->Release(pso_pw);
  f_clk2->v->Release(f_clk2); f_clk->v->Release(f_clk);
  q2->v->Release(q2); q1->v->Release(q1); q0->v->Release(q0);
  memDecommit(e.mem, clk_va, MEM_PAGE); memRelease(e.mem, clk_va, MEM_PAGE);
  env_destroy(&e);
  if (g_fails == f0_err) printf("PASS test_o_clock_overlap_prewait_and_teardown_quiesce\n");
}

// P: 1. The order of a queue (OrderReserve -> PreWait -> OrderWait -> Execute -> OrderRelease): no Signal overtakes a batch that waits, and
// OrderTryAcquire returns 0 at once (DO_NOT_WAIT). 2. allocReset() drops the last reference to a ready PSO that only a GfxBlob holds, without a
// deadlock on gfxLock(d). 3. A PSO that is ready after the deadline (ready_ns > deadline_ns) still counts as too late, with the exact timed_out_ops.
// 4. An 8-byte WAIT_LABEL at `va` with a refused 8-byte write at `va-4` and a clock write at `va+4` that ends with another value wakes with
// UINT64_MAX. 5. A batch of 48 lists counts all 48 dropped dispatches and fails its labels.
typedef struct {
  ID3D12CommandQueue *q;
  ID3D12GraphicsCommandList6 *cl;
  ID3D12Fence *f_exec;
  _Atomic int reserved;
  _Atomic int prewait_done;
} P1ExecArg;
static void *p1_exec_fn(void *raw) {
  P1ExecArg *a = (P1ExecArg *)raw;
  uint64_t turn = gfxQueueOrderReserve(a->q);
  atomic_store_explicit(&a->reserved, 1, memory_order_release);
  void *arr[1] = { a->cl };
  GfxPsoPreWait pw;
  int ok = gfxQueuePreWaitPsos(a->q, 1, arr, &pw);
  atomic_store_explicit(&a->prewait_done, ok, memory_order_release);
  gfxQueueOrderWait(a->q, turn);
  if (ok > 0) {
    a->q->v->ExecuteCommandLists(a->q, 1, arr);
    a->q->v->Signal(a->q, a->f_exec, 1);
  } else {
    gfxQueueRefusePreWaitTimeout(a->q, 1, arr, &pw);
  }
  gfxQueueOrderRelease(a->q, turn);
  gfxQueuePreWaitFlushLogs(a->q, &pw);
  return NULL;
}

typedef struct {
  ID3D12CommandQueue *q;
  ID3D12Fence *f_sig;
  _Atomic int entered;
  _Atomic int done;
} P1SigArg;
static void *p1_sig_fn(void *raw) {
  P1SigArg *a = (P1SigArg *)raw;
  uint64_t turn = gfxQueueOrderReserve(a->q);
  atomic_store_explicit(&a->entered, 1, memory_order_release);
  gfxQueueOrderWait(a->q, turn);
  a->q->v->Signal(a->q, a->f_sig, 1);
  gfxQueueOrderRelease(a->q, turn);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

static void test_p_r3_regressions(void) {
  unsigned f0_err = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "P: env_init");
  GfxDevice *gd = (GfxDevice *)e.dev;
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q2 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  CHECK(q0 && q1 && q2, "P: queues");

  // P1: Per-queue FIFO order across pre-wait prevents Signal overtake & DO_NOT_WAIT never blocks
  comp_set_hold(110, 1);
  ID3D12PipelineState *pso110 = make_cs_pso(&e, 110);
  void *al1p = NULL, *cl1p = NULL, *fe_p = NULL, *fs_p = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al1p) == S_OK, "P1: al1");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al1p, NULL, &IID_ID3D12GraphicsCommandList6, &cl1p) == S_OK, "P1: cl1");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fe_p) == S_OK, "P1: fe");
  CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fs_p) == S_OK, "P1: fs");
  ID3D12CommandAllocator *al1 = (ID3D12CommandAllocator *)al1p;
  ID3D12GraphicsCommandList6 *cl1 = (ID3D12GraphicsCommandList6 *)cl1p;
  ID3D12Fence *f_exec = (ID3D12Fence *)fe_p, *f_sig = (ID3D12Fence *)fs_p;
  cl1->v->SetComputeRootSignature(cl1, e.rs);
  cl1->v->SetPipelineState(cl1, pso110);
  cl1->v->Dispatch(cl1, 1, 1, 1);
  CHECK(cl1->v->Close(cl1) == S_OK, "P1: cl1 Close");
  comp_wait_started(110);

  P1ExecArg ea = { .q = q0, .cl = cl1, .f_exec = f_exec };
  pthread_t te, ts;
  CHECK(pthread_create(&te, NULL, p1_exec_fn, &ea) == 0, "P1: create te");
  while (!atomic_load_explicit(&ea.reserved, memory_order_acquire)) sched_yield();
  wait_pso_waiters(&e, 1);

  // While q0 is pre-waiting, DO_NOT_WAIT TryAcquire on q0 must fail immediately (0), while sibling q1 succeeds (1).
  uint64_t try_t0 = 99, try_t1 = 99;
  CHECK(gfxQueueOrderTryAcquire(q0, &try_t0) == 0, "P1: TryAcquire on contended q0 must return 0");
  CHECK(gfxQueueOrderTryAcquire(q1, &try_t1) == 1, "P1: TryAcquire on sibling q1 must succeed");
  gfxQueueOrderRelease(q1, try_t1);

  // Spawn concurrent Signal on same queue q0 -> must not overtake pre-waiting batch.
  P1SigArg sa = { .q = q0, .f_sig = f_sig };
  CHECK(pthread_create(&ts, NULL, p1_sig_fn, &sa) == 0, "P1: create ts");
  while (!atomic_load_explicit(&sa.entered, memory_order_acquire)) sched_yield();
  struct timespec t20 = { 0, 20000000L };
  nanosleep(&t20, NULL);
  CHECK(atomic_load_explicit(&sa.done, memory_order_acquire) == 0 &&
        f_sig->v->GetCompletedValue(f_sig) == 0,
        "P1: Signal on q0 must NOT overtake pre-waiting ExecuteCommandLists!");

  comp_set_hold(110, 0);
  pthread_join(te, NULL);
  pthread_join(ts, NULL);
  execDrain(e.exec);
  CHECK(atomic_load_explicit(&ea.prewait_done, memory_order_acquire) == 1, "P1: pre-wait succeeded");
  CHECK(f_exec->v->GetCompletedValue(f_exec) == 1 && f_sig->v->GetCompletedValue(f_sig) == 1,
        "P1: both ExecuteCommandLists and Signal completed in strict FIFO order");
  f_sig->v->Release(f_sig); f_exec->v->Release(f_exec);
  cl1->v->Release(cl1); al1->v->Release(al1); pso110->v->Release(pso110);

  // P2: allocReset() releasing the last ref of a ready PSO held only in GfxBlob.used_psos (no deadlock)
  {
    ID3D12PipelineState *pso_last = make_cs_pso(&e, 111);
    CHECK(pso_last && gfxPsoEnsure(gd, (GfxPso *)pso_last, "P2-Ready") == S_OK, "P2: compile ready pso");
    void *al2p = NULL, *cl2p = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al2p) == S_OK, "P2: al2");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al2p, NULL, &IID_ID3D12GraphicsCommandList6, &cl2p) == S_OK, "P2: cl2");
    ID3D12CommandAllocator *al2 = (ID3D12CommandAllocator *)al2p;
    ID3D12GraphicsCommandList6 *cl2 = (ID3D12GraphicsCommandList6 *)cl2p;
    cl2->v->SetComputeRootSignature(cl2, e.rs);
    cl2->v->SetPipelineState(cl2, pso_last);
    cl2->v->Dispatch(cl2, 1, 1, 1);
    CHECK(cl2->v->Close(cl2) == S_OK, "P2: cl2 Close (abandoned, never submitted)");
    // Release app's ref to pso_last AND cl2 before allocReset so GfxBlob.used_psos holds the VERY last ref.
    pso_last->v->Release(pso_last);
    cl2->v->Release(cl2);
    CHECK(al2->v->Reset(al2) == S_OK, "P2: allocReset dropping last PSO ref must NOT deadlock on gfxLock");
    al2->v->Release(al2);
  }

  // P3: Post-deadline completion (ready_ns > deadline_ns) must not sneak past gate or vanish from snapshot
  {
    ID3D12PipelineState *pso_post = make_cs_pso(&e, 112);
    CHECK(pso_post && gfxPsoEnsure(gd, (GfxPso *)pso_post, "P3-Late") == S_OK, "P3: compile pso_post");
    GfxPso *gp = (GfxPso *)pso_post;
    uint64_t rns = atomic_load_explicit(&gp->ready_ns[0], memory_order_acquire);
    CHECK(rns > 0ull, "P3: ready_ns published under pso_wait_mu");
    // Simulate a deadline strictly before ready_ns (e.g. start_ns + 5ms < rns):
    uint64_t fake_start = (rns > 20000000ull) ? (rns - 20000000ull) : 1ull;
    GfxPsoWaitItem item = { .pso = gp, .is_rect = 0u, .timed_out = 0u };
    GfxPsoWaitResult wres;
    int wok = gfxPsoWaitAll(gd, &item, 1u, fake_start, 5u, &wres);
    CHECK(wok == 0 && wres.timed_out == 1 && item.timed_out == 1u,
          "P3: post-deadline ready_ns must be classified as timed_out (wok=%d to=%d item=%u)",
          wok, wres.timed_out, item.timed_out);
    pso_post->v->Release(pso_post);
  }

  // P4: Overlapping 8-byte WAIT_LABEL at `va` with refused 8-byte write at `va-4` + non-matching clock at `va+4`
  {
    uint64_t va_base = 0, bad_va = 0;
    CHECK(memReserve(e.mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va_base) == MEM_OK, "P4: reserve");
    CHECK(memCommit(e.mem, va_base, MEM_PAGE, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_R, 1) == MEM_OK, "P4: commit");
    uint64_t z64[2] = { 0, 0 };
    CHECK(memHostWrite(e.mem, va_base, z64, sizeof z64, &bad_va), "P4: zero page");
    uint64_t wait_va = va_base + 8u;     // 8-byte aligned wait on [va_base+8, va_base+16)
    uint64_t fail_va = wait_va - 4u;     // 8-byte refused write on [va_base+4, va_base+12) -> overlaps low 4B of wait_va.
    uint64_t clk_va  = wait_va + 4u;     // a 4-byte clock write in flight on [va_base+12, va_base+16) -> the high half of wait_va

    void *f4p = NULL;
    CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &f4p) == S_OK, "P4: f4");
    ID3D12Fence *f4 = (ID3D12Fence *)f4p;

    pthread_mutex_lock(&g_edev->mu);
    g_edev->hold_clock_commit = 1;
    pthread_mutex_unlock(&g_edev->mu);
    ExecOp cop = { EXEC_OP_LABEL, 0 };
    ExecLabel clbl = { .va = clk_va, .value = 0, .bytes = 4, .clock = 1 };
    ExecStream cs = { .version = EXEC_VERSION, .nops = 1, .ops = &cop, .nlabels = 1, .labels = &clbl };
    CHECK(execSubmit(e.exec, 0, &cs) != 0, "P4: submit clock at va+4");
    CHECK(ed_wait_clock_held(g_edev, 2000000000ull), "P4: clock held");

    // Queue 2 waits 8-byte EQ on wait_va for value whose low 32 bits match fail_lbl's high 32 bits (0xCAFEBABE).
    CHECK(gfxQueueWaitLabel(q2, wait_va, 8, ~0ull, EXEC_CMP_EQ, 0x00000001CAFEBABEull) == S_OK, "P4: wait 8B at va");
    CHECK(q2->v->Signal(q2, f4, 1) == S_OK, "P4: signal f4");

    // Refused 8-byte write at va-4 whose upper 32 bits are 0xCAFEBABE overlaps [va, va+4).
    ExecLabel flbl = { .va = fail_va, .value = 0xCAFEBABE00000000ull, .bytes = 8, .clock = 0 };
    execQueueFailProducerLabels(e.exec, 1, &flbl, 1);
    nanosleep(&t20, NULL);
    CHECK(f4->v->GetCompletedValue(f4) == 0,
          "P4: 8B waiter must stay alive while overlapping clock at va+4 is in flight (got %llu)",
          (unsigned long long)f4->v->GetCompletedValue(f4));

    // Retire clock at va+4 with NON-matching value 0x99999999 -> look() must check va-4 and wake waiter with UINT64_MAX.
    ed_release_held_clock(g_edev, 0x99999999u);
    execDrain(e.exec);
    CHECK(f4->v->GetCompletedValue(f4) == UINT64_MAX,
          "P4: 8B waiter must fail UINT64_MAX after non-matching clock retires (got %llu)",
          (unsigned long long)f4->v->GetCompletedValue(f4));
    f4->v->Release(f4);
    memDecommit(e.mem, va_base, MEM_PAGE); memRelease(e.mem, va_base, MEM_PAGE);
  }

  q2->v->Release(q2); q1->v->Release(q1); q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0_err) printf("PASS test_p_r3_regressions\n");
}

// Q: 1. The locks of PresentX: `order_turn -> present_submit_mu`, cap_v2_gate_mu inside. a: a PresentX that waits on queue A's order_turn does not
// hold present_submit_mu, so one on queue B completes at once. b: frame N-1 sets cap_v2_gate_busy=1 and lets both locks go before it waits on the
// pace fence; frame N on queue B sleeps on cap_v2_gate_cv without a lock, so a Signal on B completes at once. 2. gfxQueueOrderTryAcquire uses trylock
// on order_mu. 3. Nothing is written to stderr while order_turn is held, after a time-out (a) and a failed compile (b); execFaultCounts.total is
// raised before gfxQueueOrderRelease, the lines and callbacks come after it, each once. 4. gfxPsoMarkQuiesced(gd, gp, 1) marks only the rectangle
// form (rect_done=1, ready_ns[1]>0); a ready_ns that is zero or after the deadline counts as not ready. 5. Up to 64 items need no heap; b: 70 first
// uses and 1 time-out give all their lines after FlushLogs, and nothing is dropped. 6. [PSO_X11_USE #seq] and [PSO_X11_WAIT #seq] survive 260 PSOs in
// a ring of 256; b: a rectangle PSO (`p->rect == 1`, slot 0) says `rect=1` in both.
typedef struct {
  pthread_mutex_t *present_mu;
  ID3D12CommandQueue *qa;
  _Atomic int entered;
  _Atomic int done;
} Q1aPresentAArg;
static void *q1a_present_a_fn(void *raw) {
  Q1aPresentAArg *a = (Q1aPresentAArg *)raw;
  atomic_store_explicit(&a->entered, 1, memory_order_release);
  // PresentX's order of locks: order_turn -> present_submit_mu
  uint64_t turn = gfxQueueOrderReserve(a->qa);
  gfxQueueOrderWait(a->qa, turn);
  pthread_mutex_lock(a->present_mu);
  pthread_mutex_unlock(a->present_mu);
  gfxQueueOrderRelease(a->qa, turn);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

typedef struct {
  pthread_mutex_t *gate_mu;
  pthread_cond_t *gate_cv;
  int *gate_busy;
  pthread_mutex_t *present_mu;
  ID3D12CommandQueue *qb;
  _Atomic int entered;
  _Atomic int done;
} Q1bPresentBArg;
static void *q1b_present_b_fn(void *raw) {
  Q1bPresentBArg *a = (Q1bPresentBArg *)raw;
  atomic_store_explicit(&a->entered, 1, memory_order_release);
  // As PresentX: waits on cap_v2_gate_cv without order_turn and present_submit_mu.
  pthread_mutex_lock(a->gate_mu);
  while (*a->gate_busy) pthread_cond_wait(a->gate_cv, a->gate_mu);
  pthread_mutex_unlock(a->gate_mu);
  uint64_t turn = gfxQueueOrderReserve(a->qb);
  gfxQueueOrderWait(a->qb, turn);
  pthread_mutex_lock(a->present_mu);
  pthread_mutex_unlock(a->present_mu);
  gfxQueueOrderRelease(a->qb, turn);
  atomic_store_explicit(&a->done, 1, memory_order_release);
  return NULL;
}

typedef struct {
  GfxQueue *q;
  _Atomic int locked;
  _Atomic int release;
} Q2OrderMuArg;
static void *q2_hold_order_mu_fn(void *raw) {
  Q2OrderMuArg *a = (Q2OrderMuArg *)raw;
  pthread_mutex_lock(&a->q->order_mu);
  atomic_store_explicit(&a->locked, 1, memory_order_release);
  while (!atomic_load_explicit(&a->release, memory_order_acquire)) sched_yield();
  pthread_mutex_unlock(&a->q->order_mu);
  return NULL;
}

static void test_q_r4_regressions(void) {
  unsigned f0_err = g_fails;
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "Q: env_init");
  GfxDevice *gd = (GfxDevice *)e.dev;
  ID3D12CommandQueue *q0 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  ID3D12CommandQueue *q1 = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
  CHECK(q0 && q1, "Q: queues");

  // Q1a: Queue A PresentX blocked on cold-PSO order_turn never stalls sibling Queue B PresentX
  {
    pthread_mutex_t present_mu = PTHREAD_MUTEX_INITIALIZER;
    // Simulate a cold PSO batch holding q0's order_turn (ahead of Queue A's PresentX).
    uint64_t cold_turn = gfxQueueOrderReserve(q0);
    gfxQueueOrderWait(q0, cold_turn);

    Q1aPresentAArg pa = { .present_mu = &present_mu, .qa = q0 };
    pthread_t t_pa;
    CHECK(pthread_create(&t_pa, NULL, q1a_present_a_fn, &pa) == 0, "Q1a: create t_pa");
    while (!atomic_load_explicit(&pa.entered, memory_order_acquire)) sched_yield();
    struct timespec t10 = { 0, 10000000L };
    nanosleep(&t10, NULL);
    CHECK(atomic_load_explicit(&pa.done, memory_order_acquire) == 0,
          "Q1a: Queue A PresentX waiting on q0 order_turn");

    // Sibling Queue B DO_NOT_WAIT PresentX (order_turn -> trylock present_mu) must succeed immediately.
    uint64_t bturn = 0;
    int got_b = gfxQueueOrderTryAcquire(q1, &bturn);
    int got_mu = (got_b && pthread_mutex_trylock(&present_mu) == 0) ? 1 : 0;
    CHECK(got_b == 1 && got_mu == 1,
          "Q1a: sibling Queue B DO_NOT_WAIT PresentX succeeded without stalling on Queue A (got_b=%d got_mu=%d)",
          got_b, got_mu);
    if (got_mu) pthread_mutex_unlock(&present_mu);
    if (got_b) gfxQueueOrderRelease(q1, bturn);

    gfxQueueOrderRelease(q0, cold_turn);
    pthread_join(t_pa, NULL);
    CHECK(atomic_load_explicit(&pa.done, memory_order_acquire) == 1, "Q1a: Queue A PresentX finished");
    pthread_mutex_destroy(&present_mu);
  }

  // Q1b: cap_v2_gate_busy of frame N-1 and a Signal on queue B never deadlock
  {
    pthread_mutex_t present_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
    int gate_busy = 1;
    void *fbp = NULL;
    CHECK(e.dev->v->CreateFence(e.dev, 0, 0, &IID_ID3D12Fence, &fbp) == S_OK, "Q1b: fb");
    ID3D12Fence *fb = (ID3D12Fence *)fbp;

    // Frame N-1 has let present_submit_mu and order_turn(q0) go while gate_busy=1.
    Q1bPresentBArg pb = { .gate_mu = &gate_mu, .gate_cv = &gate_cv, .gate_busy = &gate_busy,
                          .present_mu = &present_mu, .qb = q1 };
    pthread_t t_pb;
    CHECK(pthread_create(&t_pb, NULL, q1b_present_b_fn, &pb) == 0, "Q1b: create t_pb");
    while (!atomic_load_explicit(&pb.entered, memory_order_acquire)) sched_yield();
    struct timespec t10 = { 0, 10000000L };
    nanosleep(&t10, NULL);
    // Signal on queue B must acquire q1's order_turn immediately while t_pb sleeps on cap_v2_gate_cv.
    uint64_t sturn = gfxQueueOrderReserve(q1);
    gfxQueueOrderWait(q1, sturn);
    CHECK(q1->v->Signal(q1, fb, 1) == S_OK, "Q1b: Signal on q1 succeeded without deadlock");
    gfxQueueOrderRelease(q1, sturn);
    execDrain(e.exec);
    CHECK(fb->v->GetCompletedValue(fb) == 1, "Q1b: Frame N-1 pace fence satisfied on q1");

    pthread_mutex_lock(&gate_mu);
    gate_busy = 0;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mu);
    pthread_join(t_pb, NULL);
    CHECK(atomic_load_explicit(&pb.done, memory_order_acquire) == 1, "Q1b: second PresentX on q1 completed");
    fb->v->Release(fb);
    pthread_cond_destroy(&gate_cv);
    pthread_mutex_destroy(&gate_mu);
    pthread_mutex_destroy(&present_mu);
  }

  // Q2: DO_NOT_WAIT gfxQueueOrderTryAcquire uses trylock on q->order_mu (zero blocking)
  {
    Q2OrderMuArg qa = { .q = (GfxQueue *)q0 };
    pthread_t t_hold;
    CHECK(pthread_create(&t_hold, NULL, q2_hold_order_mu_fn, &qa) == 0, "Q2: create holder");
    while (!atomic_load_explicit(&qa.locked, memory_order_acquire)) sched_yield();
    uint64_t turn = 99;
    int got = gfxQueueOrderTryAcquire(q0, &turn);
    CHECK(got == 0 && turn == 0ull, "Q2: TryAcquire returned 0 immediately while order_mu held (got=%d)", got);
    atomic_store_explicit(&qa.release, 1, memory_order_release);
    pthread_join(t_hold, NULL);
    got = gfxQueueOrderTryAcquire(q0, &turn);
    CHECK(got == 1, "Q2: TryAcquire succeeds after order_mu released");
    if (got) gfxQueueOrderRelease(q0, turn);
  }

  // Q3a: Zero stderr I/O while order_turn held on TIMEOUT; execFaultCounts visible before OrderRelease, no double-count
  {
    gfxDeviceSetPsoLogForTest(gd, 1);
    gfxDeviceSetPsoWaitTimeoutMs(gd, 50u);
    ID3D12PipelineState *pso_pre = make_cs_pso(&e, 114);
    CHECK(pso_pre && gfxPsoEnsure(gd, (GfxPso *)pso_pre, "Q3a-pre") == S_OK, "Q3a: precompile pso_pre");
    comp_set_hold(115, 1);
    ID3D12PipelineState *pso_to = make_cs_pso(&e, 115);
    void *alp = NULL, *clp = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alp) == S_OK, "Q3a: al");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alp, NULL, &IID_ID3D12GraphicsCommandList6, &clp) == S_OK, "Q3a: cl");
    ID3D12CommandAllocator *al = (ID3D12CommandAllocator *)alp;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)clp;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso_pre);
    cl->v->Dispatch(cl, 1, 1, 1);
    cl->v->SetPipelineState(cl, pso_to);
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "Q3a: cl Close");
    comp_wait_started(115);

    uint64_t ef_before = execFaultCounts(e.exec).total;
    uint32_t ef_cb_before = e.exec_faults;
    uint32_t gf_cb_before = e.gfx_faults;
    int saved_err = dup(STDERR_FILENO);
    FILE *cap_f = tmpfile();
    CHECK(saved_err >= 0 && cap_f != NULL, "Q3a: stderr capture setup");
    fflush(stderr);
    dup2(fileno(cap_f), STDERR_FILENO);

    uint64_t turn = gfxQueueOrderReserve(q0);
    void *arr[1] = { cl };
    GfxPsoPreWait pw;
    int rc = gfxQueuePreWaitPsos(q0, 1, arr, &pw);
    gfxQueueOrderWait(q0, turn);
    gfxQueueRefusePreWaitTimeout(q0, 1, arr, &pw);
    fflush(stderr);
    long bytes_during_turn = ftell(cap_f);
    uint64_t ef_during_turn = execFaultCounts(e.exec).total;
    uint32_t ef_cb_during = e.exec_faults;
    uint32_t gf_cb_during = e.gfx_faults;
    gfxQueueOrderRelease(q0, turn);

    gfxQueuePreWaitFlushLogs(q0, &pw);
    fflush(stderr);
    long bytes_after_flush = ftell(cap_f);
    uint64_t ef_after_flush = execFaultCounts(e.exec).total;
    uint32_t ef_cb_after = e.exec_faults;
    uint32_t gf_cb_after = e.gfx_faults;
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    char lbuf[4096];
    memset(lbuf, 0, sizeof lbuf);
    rewind(cap_f);
    size_t nr = fread(lbuf, 1, sizeof lbuf - 1u, cap_f);
    lbuf[nr] = '\0';
    fclose(cap_f);

    CHECK(rc == 0 && pw.timed_out == 1 && pw.compile_failed == 0, "Q3a: pre-wait timed out");
    if (bytes_during_turn) printf("Q3a: written while order_turn was held: %.*s\n", (int)bytes_during_turn, lbuf);
    CHECK(strstr(lbuf, "[PSO_STRICT_WAIT]") != NULL, "Q3a: the slow wait is still reported after the turn");
    CHECK(bytes_during_turn == 0 && ef_cb_during == ef_cb_before && gf_cb_during == gf_cb_before,
          "Q3a: ZERO stderr bytes and ZERO fault callbacks while order_turn held (bytes=%ld ecb=%u gcb=%u)",
          bytes_during_turn, ef_cb_during - ef_cb_before, gf_cb_during - gf_cb_before);
    CHECK(ef_during_turn == ef_before + 1ull,
          "Q3a: execFaultCounts.total MUST already be incremented before OrderRelease for --stop-frame (delta=%llu)",
          (unsigned long long)(ef_during_turn - ef_before));
    CHECK(bytes_after_flush > 0 && strstr(lbuf, "[PSO_X11_USE #") != NULL &&
          strstr(lbuf, "[PSO_WAIT_TIMEOUT]") != NULL &&
          ef_cb_after == ef_cb_before + 1u && gf_cb_after == gf_cb_before + 1u &&
          ef_after_flush == ef_before + 1ull,
          "Q3a: deferred logs + callbacks emitted after release with zero double-counting (bytes=%ld ef=%llu ecb=%u gcb=%u)",
          bytes_after_flush, (unsigned long long)(ef_after_flush - ef_before),
          ef_cb_after - ef_cb_before, gf_cb_after - gf_cb_before);
    comp_set_hold(115, 0);
    gfxDeviceSetPsoLogForTest(gd, 0);
    cl->v->Release(cl); al->v->Release(al); pso_to->v->Release(pso_to); pso_pre->v->Release(pso_pre);
  }

  // Q3b: no stderr under order_turn after a failed compile; the fault counted before OrderRelease, [PSO_SUBMIT_FAIL] after it
  {
    comp_set_fail(119, 1);
    ID3D12PipelineState *pso_fail = make_cs_pso(&e, 119);
    CHECK(pso_fail != NULL, "Q3b: pso_fail");
    // Ensure async compile failure completes before redirecting stderr so worker [PSO_FAILED] log never races redirect.
    CHECK(gfxPsoEnsure(gd, (GfxPso *)pso_fail, "Q3b-pre-fail") != S_OK, "Q3b: pre-complete compile failure");
    void *alp = NULL, *clp = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &alp) == S_OK, "Q3b: al");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alp, NULL, &IID_ID3D12GraphicsCommandList6, &clp) == S_OK, "Q3b: cl");
    ID3D12CommandAllocator *al = (ID3D12CommandAllocator *)alp;
    ID3D12GraphicsCommandList6 *cl = (ID3D12GraphicsCommandList6 *)clp;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso_fail);
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "Q3b: cl Close");

    uint64_t ef_before = execFaultCounts(e.exec).total;
    uint32_t ef_cb_before = e.exec_faults;
    uint32_t gf_cb_before = e.gfx_faults;
    uint64_t fd_before = gfxDropCounts(e.dev).failed_disp;
    int saved_err = dup(STDERR_FILENO);
    FILE *cap_f = tmpfile();
    CHECK(saved_err >= 0 && cap_f != NULL, "Q3b: stderr capture setup");
    fflush(stderr);
    dup2(fileno(cap_f), STDERR_FILENO);

    uint64_t turn = gfxQueueOrderReserve(q0);
    void *arr[1] = { cl };
    GfxPsoPreWait pw;
    int rc = gfxQueuePreWaitPsos(q0, 1, arr, &pw);
    gfxQueueOrderWait(q0, turn);
    gfxQueueRefusePreWaitTimeout(q0, 1, arr, &pw);
    fflush(stderr);
    long bytes_during_turn = ftell(cap_f);
    uint64_t ef_during_turn = execFaultCounts(e.exec).total;
    uint32_t ef_cb_during = e.exec_faults;
    uint32_t gf_cb_during = e.gfx_faults;
    gfxQueueOrderRelease(q0, turn);

    gfxQueuePreWaitFlushLogs(q0, &pw);
    fflush(stderr);
    long bytes_after_flush = ftell(cap_f);
    uint64_t ef_after_flush = execFaultCounts(e.exec).total;
    uint32_t ef_cb_after = e.exec_faults;
    uint32_t gf_cb_after = e.gfx_faults;
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    char lbuf[4096];
    memset(lbuf, 0, sizeof lbuf);
    rewind(cap_f);
    size_t nr = fread(lbuf, 1, sizeof lbuf - 1u, cap_f);
    lbuf[nr] = '\0';
    fclose(cap_f);

    CHECK(rc == 0 && pw.compile_failed == 1 && pw.timed_out == 0,
          "Q3b: compile failure caught by pre-wait (rc=%d cf=%d to=%d)", rc, pw.compile_failed, pw.timed_out);
    CHECK(bytes_during_turn == 0 && ef_cb_during == ef_cb_before && gf_cb_during == gf_cb_before,
          "Q3b: ZERO stderr bytes and ZERO fault callbacks while order_turn held (bytes=%ld)", bytes_during_turn);
    CHECK(ef_during_turn == ef_before + 1ull && gfxDropCounts(e.dev).failed_disp == fd_before + 1ull,
          "Q3b: execFaultCounts & failed_disp already updated before OrderRelease (ef=%llu fd=%llu)",
          (unsigned long long)(ef_during_turn - ef_before), (unsigned long long)(gfxDropCounts(e.dev).failed_disp - fd_before));
    CHECK(bytes_after_flush > 0 && strstr(lbuf, "[PSO_SUBMIT_FAIL]") != NULL &&
          ef_cb_after == ef_cb_before + 1u && gf_cb_after == gf_cb_before + 1u &&
          ef_after_flush == ef_before + 1ull,
          "Q3b: [PSO_SUBMIT_FAIL] + callbacks emitted strictly after release with zero double-count (bytes=%ld ef=%llu)",
          bytes_after_flush, (unsigned long long)(ef_after_flush - ef_before));
    comp_set_fail(119, 0);
    cl->v->Release(cl); al->v->Release(al); pso_fail->v->Release(pso_fail);
  }

  // Q4: Variant-specific quiesce (is_rect=1 leaves base untouched!) + zero/post-deadline ready_ns fails closed
  {
    ID3D12PipelineState *pso_q4 = make_cs_pso(&e, 116);
    CHECK(pso_q4 && gfxPsoEnsure(gd, (GfxPso *)pso_q4, "Q4-ready") == S_OK, "Q4: compile pso_q4");
    GfxPso *gp4 = (GfxPso *)pso_q4;
    uint64_t rns4 = atomic_load_explicit(&gp4->ready_ns[0], memory_order_acquire);
    CHECK(rns4 > 0ull, "Q4: compiled PSO has non-zero ready_ns");
    CHECK(gfxPsoItemReadyByDeadline(gp4, 0u, rns4) == 1 &&
          gfxPsoItemReadyByDeadline(gp4, 0u, rns4 - 1ull) == 0,
          "Q4: gfxPsoItemReadyByDeadline enforces strict <= deadline_ns");
    // Zero ready_ns on a marked-ready PSO must fail closed (never treated as ready by any deadline).
    atomic_store_explicit(&gp4->ready_ns[0], 0ull, memory_order_release);
    CHECK(gfxPsoItemReadyByDeadline(gp4, 0u, UINT64_MAX) == 0,
          "Q4: zero ready_ns must fail closed in gfxPsoItemReadyByDeadline");
    // Quiescing only the queued RECT variant (is_rect=1) must not clobber an actively compiling base variant (is_rect=0).
    atomic_store_explicit(&gp4->lazy_pending, 1, memory_order_release);
    atomic_store_explicit(&gp4->rect_done, 0, memory_order_release);
    atomic_store_explicit(&gp4->ready_ns[0], 0ull, memory_order_release);
    atomic_store_explicit(&gp4->ready_ns[1], 0ull, memory_order_release);
    gfxPsoMarkQuiesced(gd, gp4, 1);
    CHECK(atomic_load_explicit(&gp4->lazy_pending, memory_order_acquire) == 1 &&
          atomic_load_explicit(&gp4->ready_ns[0], memory_order_acquire) == 0ull &&
          atomic_load_explicit(&gp4->rect_done, memory_order_acquire) == 1 &&
          atomic_load_explicit(&gp4->ready_ns[1], memory_order_acquire) > 0ull,
          "Q4: gfxPsoMarkQuiesced(is_rect=1) marks ONLY RECT variant quiesced without touching base variant");
    // Quiescing the triangle form (is_rect=0) clears lazy_pending and stamps ready_ns[0].
    gfxPsoMarkQuiesced(gd, gp4, 0);
    CHECK(atomic_load_explicit(&gp4->lazy_pending, memory_order_acquire) == 0 &&
          atomic_load_explicit(&gp4->ready_ns[0], memory_order_acquire) > 0ull,
          "Q4: gfxPsoMarkQuiesced(is_rect=0) marks base variant quiesced");
    pso_q4->v->Release(pso_q4);
  }

  // Q5: Multi-PSO (16 distinct held PSOs) inline timeout snapshot uses zero malloc (items_heap == NULL)
  {
    gfxDeviceSetPsoWaitTimeoutMs(gd, 50u);
    ID3D12PipelineState *psos[16];
    void *al5p = NULL, *cl5p = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al5p) == S_OK, "Q5: al5");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al5p, NULL, &IID_ID3D12GraphicsCommandList6, &cl5p) == S_OK, "Q5: cl5");
    ID3D12CommandAllocator *al5 = (ID3D12CommandAllocator *)al5p;
    ID3D12GraphicsCommandList6 *cl5 = (ID3D12GraphicsCommandList6 *)cl5p;
    cl5->v->SetComputeRootSignature(cl5, e.rs);
    for (int i = 0; i < 16; i++) {
      comp_set_hold((uint32_t)(80 + i), 1);
      psos[i] = make_cs_pso(&e, (uint32_t)(80 + i));
      cl5->v->SetPipelineState(cl5, psos[i]);
      cl5->v->Dispatch(cl5, 1, 1, 1);
    }
    CHECK(cl5->v->Close(cl5) == S_OK, "Q5: cl5 Close");
    uint64_t to_before = gfxPsoWaitStats(gd).timed_out_ops;
    void *arr[1] = { cl5 };
    GfxPsoPreWait pw16;
    int rc16 = gfxQueuePreWaitPsos(q1, 1, arr, &pw16);
    CHECK(rc16 == 0 && pw16.timed_out == 1 && pw16.items_heap == NULL && pw16.nitems == 16u,
          "Q5: 16-PSO timeout snapshot stored inline with zero malloc (rc=%d heap=%p n=%u)",
          rc16, (void *)pw16.items_heap, pw16.nitems);
    gfxQueueRefusePreWaitTimeout(q1, 1, arr, &pw16);
    gfxQueuePreWaitFlushLogs(q1, &pw16);
    uint64_t to_after = gfxPsoWaitStats(gd).timed_out_ops;
    CHECK(to_after - to_before == 16ull, "Q5: all 16 timed-out PSO ops preserved (delta=%llu)",
          (unsigned long long)(to_after - to_before));
    for (int i = 0; i < 16; i++) comp_set_hold((uint32_t)(80 + i), 0);
    cl5->v->Release(cl5); al5->v->Release(al5);
    for (int i = 0; i < 16; i++) psos[i]->v->Release(psos[i]);
  }

  // Q5b: 70 precompiled first-use PSOs (>64 inline cap) + 1 timed-out PSO -> zero drops, [PSO_WAIT_TIMEOUT] preserved.
  {
    gfxDeviceSetPsoLogForTest(gd, 1);
    gfxDeviceSetPsoWaitTimeoutMs(gd, 50u);
    ID3D12PipelineState *psos70[70];
    void *al5bp = NULL, *cl5bp = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al5bp) == S_OK, "Q5b: al");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al5bp, NULL, &IID_ID3D12GraphicsCommandList6, &cl5bp) == S_OK, "Q5b: cl");
    ID3D12CommandAllocator *al5b = (ID3D12CommandAllocator *)al5bp;
    ID3D12GraphicsCommandList6 *cl5b = (ID3D12GraphicsCommandList6 *)cl5bp;
    cl5b->v->SetComputeRootSignature(cl5b, e.rs);
    for (int i = 0; i < 70; i++) {
      psos70[i] = make_cs_pso(&e, (uint32_t)(1 + i));
      CHECK(psos70[i] && gfxPsoEnsure(gd, (GfxPso *)psos70[i], "Q5b-pre") == S_OK, "Q5b: ensure %d", i);
      cl5b->v->SetPipelineState(cl5b, psos70[i]);
      cl5b->v->Dispatch(cl5b, 1, 1, 1);
    }
    comp_set_hold(120, 1);
    ID3D12PipelineState *pso_to70 = make_cs_pso(&e, 120);
    CHECK(pso_to70 != NULL, "Q5b: pso_to70");
    cl5b->v->SetPipelineState(cl5b, pso_to70);
    cl5b->v->Dispatch(cl5b, 1, 1, 1);
    CHECK(cl5b->v->Close(cl5b) == S_OK, "Q5b: Close");
    comp_wait_started(120);

    int saved_err = dup(STDERR_FILENO);
    FILE *cap_f = tmpfile();
    CHECK(saved_err >= 0 && cap_f != NULL, "Q5b: stderr capture");
    fflush(stderr);
    dup2(fileno(cap_f), STDERR_FILENO);

    void *arr[1] = { cl5b };
    GfxPsoPreWait pw70;
    int rc70 = gfxQueuePreWaitPsos(q1, 1, arr, &pw70);
    gfxQueueRefusePreWaitTimeout(q1, 1, arr, &pw70);
    fflush(stderr);
    long bytes_before = ftell(cap_f);
    uint32_t dropped_before = pw70.logs.dropped;
    gfxQueuePreWaitFlushLogs(q1, &pw70);
    fflush(stderr);
    long bytes_after = ftell(cap_f);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    char *lbuf = calloc(1, (size_t)bytes_after + 64u);
    CHECK(lbuf != NULL, "Q5b: alloc lbuf");
    if (lbuf) {
      rewind(cap_f);
      size_t nr = fread(lbuf, 1, (size_t)bytes_after, cap_f);
      lbuf[nr] = '\0';
      uint32_t use_hits = 0;
      for (const char *p = lbuf; (p = strstr(p, "[PSO_X11_USE #")) != NULL; p += 14) use_hits++;
      CHECK(rc70 == 0 && pw70.timed_out == 1 && bytes_before == 0 && dropped_before == 0u &&
            pw70.logs.extra == NULL && use_hits == 70u && strstr(lbuf, "[PSO_WAIT_TIMEOUT]") != NULL,
            "Q5b: all 70 [PSO_X11_USE] + [PSO_WAIT_TIMEOUT] preserved with 0 drops & freed extra (use=%u drop=%u extra=%p)",
            use_hits, dropped_before, (void *)pw70.logs.extra);
      free(lbuf);
    }
    fclose(cap_f);
    // Q5c: a timed-out GfxPsoPreWait that is thrown away because the gate is closed, with up to 64 items and with more, frees its PSO references,
    // items_heap and logs.extra and commits no refusal.
    {
      uint64_t ef_pre = execFaultCounts(e.exec).total;
      GfxPsoPreWait pw_in;
      int rc_in = gfxQueuePreWaitPsos(q1, 1, arr, &pw_in);
      CHECK(rc_in == 0 && pw_in.timed_out == 1 && pw_in.items_heap == NULL && pw_in.nitems == 1u,
            "Q5c-inline: 1-item timed-out snapshot uses items_inline (rc=%d heap=%p n=%u)",
            rc_in, pw_in.items_heap, pw_in.nitems);
      gfxQueuePreWaitDiscard(&pw_in);
      CHECK(pw_in.items_heap == NULL && pw_in.nitems == 0u && pw_in.logs.extra == NULL &&
            pw_in.need_refusal_fault == 0 && execFaultCounts(e.exec).total == ef_pre,
            "Q5c-inline: gfxQueuePreWaitDiscard freed inline PSO refs with 0 faults");

      // Create 66 distinct unready PSOs (all blocked on held shader 120) so items_heap is allocated (>64).
      ID3D12PipelineState *cold66[66];
      void *al66p = NULL, *cl66p = NULL;
      CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &al66p) == S_OK, "Q5c: al66");
      CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al66p, NULL, &IID_ID3D12GraphicsCommandList6, &cl66p) == S_OK, "Q5c: cl66");
      ID3D12CommandAllocator *al66 = (ID3D12CommandAllocator *)al66p;
      ID3D12GraphicsCommandList6 *cl66 = (ID3D12GraphicsCommandList6 *)cl66p;
      cl66->v->SetComputeRootSignature(cl66, e.rs);
      for (int i = 0; i < 66; i++) {
        cold66[i] = make_cs_pso(&e, 120);
        CHECK(cold66[i] != NULL, "Q5c: cold66[%d]", i);
        cl66->v->SetPipelineState(cl66, cold66[i]);
        cl66->v->Dispatch(cl66, 1, 1, 1);
      }
      CHECK(cl66->v->Close(cl66) == S_OK, "Q5c: cl66 Close");
      void *arr66[1] = { cl66 };
      GfxPsoPreWait pw66_d;
      int rc66_d = gfxQueuePreWaitPsos(q1, 1, arr66, &pw66_d);
      CHECK(rc66_d == 0 && pw66_d.timed_out == 1 && pw66_d.items_heap != NULL && pw66_d.nitems == 66u,
            "Q5c-heap: 66-item unready timed-out snapshot allocated items_heap (rc=%d heap=%p n=%u)",
            rc66_d, pw66_d.items_heap, pw66_d.nitems);
      gfxQueuePreWaitDiscard(&pw66_d);
      CHECK(pw66_d.items_heap == NULL && pw66_d.nitems == 0u && pw66_d.logs.extra == NULL &&
            pw66_d.need_refusal_fault == 0 && execFaultCounts(e.exec).total == ef_pre,
            "Q5c-heap: gfxQueuePreWaitDiscard freed items_heap, 66 PSO refs & logs.extra with 0 faults");
      cl66->v->Release(cl66);
      al66->v->Release(al66);
      for (int i = 0; i < 66; i++) cold66[i]->v->Release(cold66[i]);
    }
    comp_set_hold(120, 0);
    gfxDeviceSetPsoLogForTest(gd, 0);
    cl5b->v->Release(cl5b); al5b->v->Release(al5b); pso_to70->v->Release(pso_to70);
    for (int i = 0; i < 70; i++) psos70[i]->v->Release(psos70[i]);
  }

  // Q6: [PSO_X11_USE] & [PSO_X11_WAIT] survive 260-PSO eviction of 256-slot x11_ring + native RECT prints rect=1.
  {
    ID3D12PipelineState *pso_evict = make_cs_pso(&e, 117);
    CHECK(pso_evict && gfxPsoEnsure(gd, (GfxPso *)pso_evict, "Q6-pre") == S_OK, "Q6: prewarm pso_evict");
    uint64_t seq_evict = atomic_load_explicit(&((GfxPso *)pso_evict)->x11_slot_seq[0], memory_order_acquire);
    CHECK(seq_evict > 0ull, "Q6: pso_evict got X11 seq=%llu", (unsigned long long)seq_evict);

    ID3D12PipelineState *pso_rect_nat = make_gfx_pso_topo(&e, 121, 122, 17u);
    CHECK(pso_rect_nat && ((GfxPso *)pso_rect_nat)->rect == 1 &&
          gfxPsoEnsure(gd, (GfxPso *)pso_rect_nat, "Q6b-rect") == S_OK, "Q6b: native RECT PSO compiled");
    uint64_t seq_rect = atomic_load_explicit(&((GfxPso *)pso_rect_nat)->x11_slot_seq[0], memory_order_acquire);
    CHECK(seq_rect > 0ull, "Q6b: native RECT PSO got X11 seq=%llu", (unsigned long long)seq_rect);

    // Compile 260 distinct PSOs to completely overwrite all 256 slots of d->x11_ring.
    for (int i = 0; i < 260; i++) {
      ID3D12PipelineState *tmp = make_cs_pso(&e, (uint32_t)(1 + (i % 70)));
      CHECK(tmp && gfxPsoEnsure(gd, (GfxPso *)tmp, "Q6-fill") == S_OK, "Q6: fill %d", i);
      tmp->v->Release(tmp);
    }

    // Verify pso_evict's slot in x11_ring was actually overwritten.
    uint32_t idx = (uint32_t)((seq_evict - 1ull) % gd->x11_ring_cap);
    CHECK(gd->x11_ring[idx].seq != seq_evict,
          "Q6: ring slot %u was evicted (slot_seq=%llu != %llu)",
          idx, (unsigned long long)gd->x11_ring[idx].seq, (unsigned long long)seq_evict);

    // Now the PSO log goes on; first use and wait of the compute and the rectangle PSO that left the ring.
    gfxDeviceSetPsoLogForTest(gd, 1);
    int saved_err = dup(STDERR_FILENO);
    FILE *cap_f = tmpfile();
    CHECK(saved_err >= 0 && cap_f != NULL, "Q6: stderr capture setup");
    fflush(stderr);
    dup2(fileno(cap_f), STDERR_FILENO);

    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    gfxPsoNoteFirstUse(gd, (GfxPso *)pso_evict, 0u, now);
    gfxPsoNoteFirstUse(gd, (GfxPso *)pso_rect_nat, 0u, now);
    uint64_t rns_e = atomic_load_explicit(&((GfxPso *)pso_evict)->ready_ns[0], memory_order_acquire);
    GfxPsoWaitItem wi = { .pso = (GfxPso *)pso_evict, .is_rect = 0u, .timed_out = 0u };
    GfxPsoWaitResult wr;
    (void)gfxPsoWaitAll(gd, &wi, 1u, rns_e > 10000000ull ? (rns_e - 10000000ull) : 1ull, 1u, &wr);
    uint64_t rns_r = atomic_load_explicit(&((GfxPso *)pso_rect_nat)->ready_ns[0], memory_order_acquire);
    GfxPsoWaitItem wr_item = { .pso = (GfxPso *)pso_rect_nat, .is_rect = 0u, .timed_out = 0u };
    (void)gfxPsoWaitAll(gd, &wr_item, 1u, rns_r > 10000000ull ? (rns_r - 10000000ull) : 1ull, 1u, &wr);
    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    char q6buf[4096];
    memset(q6buf, 0, sizeof q6buf);
    rewind(cap_f);
    size_t nr = fread(q6buf, 1, sizeof q6buf - 1u, cap_f);
    q6buf[nr] = '\0';
    fclose(cap_f);
    gfxDeviceSetPsoLogForTest(gd, 0);

    char want_use[96], want_wait[96], want_rect_use[96], want_rect_wait[96];
    snprintf(want_use, sizeof want_use, "[PSO_X11_USE #%llu]", (unsigned long long)seq_evict);
    snprintf(want_wait, sizeof want_wait, "[PSO_X11_WAIT #%llu]", (unsigned long long)seq_evict);
    snprintf(want_rect_use, sizeof want_rect_use, "[PSO_X11_USE #%llu] kind=GFX rect=1", (unsigned long long)seq_rect);
    snprintf(want_rect_wait, sizeof want_rect_wait, "[PSO_X11_WAIT #%llu] kind=GFX rect=1", (unsigned long long)seq_rect);
    CHECK(strstr(q6buf, want_use) != NULL, "Q6: evicted PSO still emitted %s (got: %.200s)", want_use, q6buf);
    CHECK(strstr(q6buf, want_wait) != NULL, "Q6: evicted PSO still emitted %s (got: %.200s)", want_wait, q6buf);
    CHECK(strstr(q6buf, want_rect_use) != NULL, "Q6b: native RECT PSO emitted %s (got: %.300s)", want_rect_use, q6buf);
    CHECK(strstr(q6buf, want_rect_wait) != NULL, "Q6b: native RECT PSO emitted %s (got: %.300s)", want_rect_wait, q6buf);

    // Q6c: a rectangle PSO (slot 0, pso->rect == 1) that times out must say rect=1 in [PSO_WAIT_TIMEOUT], GfxPsoWaitResult.timed_out_is_rect,
    // gfxFault and execFault.
    {
      comp_set_hold(123, 1);
      ID3D12PipelineState *pso_rect_to = make_gfx_pso_topo(&e, 123, 124, 17u);
      CHECK(pso_rect_to && ((GfxPso *)pso_rect_to)->rect == 1, "Q6c: cold native RECT PSO created");
      GfxPsoWaitItem wi_to = { .pso = (GfxPso *)pso_rect_to, .is_rect = 0u, .timed_out = 0u };
      GfxPsoWaitResult wr_to;
      memset(&wr_to, 0, sizeof wr_to);
      GfxPsoLogBuf lbuf_to;
      memset(&lbuf_to, 0, sizeof lbuf_to);
      int rc_to = gfxPsoWaitAllDeferred(gd, &wi_to, 1u, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 20u, &wr_to, &lbuf_to);
      int saved_err2 = dup(STDERR_FILENO);
      FILE *cap_f2 = tmpfile();
      CHECK(saved_err2 >= 0 && cap_f2 != NULL, "Q6c: stderr capture setup");
      fflush(stderr);
      dup2(fileno(cap_f2), STDERR_FILENO);
      gfxPsoFlushLogBuf(gd, &lbuf_to);
      fflush(stderr);
      dup2(saved_err2, STDERR_FILENO);
      close(saved_err2);
      char q6cbuf[2048];
      memset(q6cbuf, 0, sizeof q6cbuf);
      rewind(cap_f2);
      size_t nr2 = fread(q6cbuf, 1, sizeof q6cbuf - 1u, cap_f2);
      q6cbuf[nr2] = '\0';
      fclose(cap_f2);
      CHECK(rc_to == 0 && wr_to.timed_out == 1 && wr_to.timed_out_is_rect == 1u,
            "Q6c: timed-out native RECT PSO reports timed_out_is_rect=1 (rc=%d to=%d rect=%u)",
            rc_to, wr_to.timed_out, wr_to.timed_out_is_rect);
      CHECK(strstr(q6cbuf, "[PSO_WAIT_TIMEOUT]") != NULL && strstr(q6cbuf, "(rect=1 ") != NULL,
            "Q6c: deferred [PSO_WAIT_TIMEOUT] reports rect=1 for native RECT PSO (got: %.300s)", q6cbuf);
      // Direct fallback (log_buf == NULL) also reports rect=1.
      int saved_err3 = dup(STDERR_FILENO);
      FILE *cap_f3 = tmpfile();
      CHECK(saved_err3 >= 0 && cap_f3 != NULL, "Q6c: fallback stderr setup");
      fflush(stderr);
      dup2(fileno(cap_f3), STDERR_FILENO);
      GfxPsoWaitResult wr_to2;
      memset(&wr_to2, 0, sizeof wr_to2);
      int rc_to2 = gfxPsoWaitAll(gd, &wi_to, 1u, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 20u, &wr_to2);
      fflush(stderr);
      dup2(saved_err3, STDERR_FILENO);
      close(saved_err3);
      char q6cbuf2[2048];
      memset(q6cbuf2, 0, sizeof q6cbuf2);
      rewind(cap_f3);
      size_t nr3 = fread(q6cbuf2, 1, sizeof q6cbuf2 - 1u, cap_f3);
      q6cbuf2[nr3] = '\0';
      fclose(cap_f3);
      CHECK(rc_to2 == 0 && wr_to2.timed_out == 1 && wr_to2.timed_out_is_rect == 1u &&
            strstr(q6cbuf2, "[PSO_WAIT_TIMEOUT]") != NULL && strstr(q6cbuf2, "(rect=1 ") != NULL,
            "Q6c: fallback [PSO_WAIT_TIMEOUT] reports rect=1 for native RECT PSO (got: %.300s)", q6cbuf2);
      comp_set_hold(123, 0);
      pso_rect_to->v->Release(pso_rect_to);
    }
    pso_rect_nat->v->Release(pso_rect_nat);
    pso_evict->v->Release(pso_evict);
  }

  q1->v->Release(q1); q0->v->Release(q0);
  env_destroy(&e);
  if (g_fails == f0_err) printf("PASS test_q_r4_regressions\n");
}

static void test_target_variants(void) {
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "format variant env");
  ID3D12PipelineState *ps = make_gfx_pso_format(&e, 62, 63, 3, 0, 0, 24);
  GfxPso *base = (GfxPso *)ps;
  ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12Resource *rt = make_tex2d_format(&e, 0, 26);
  CHECK(ps && rt && q, "format variant resources");
  const uint32_t formats[8] = {26}, missing[8] = {0};
  CHECK(!gfxPsoForTargets(base, missing), "missing attachments still refused");
  D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
  void *heap = NULL, *ap = NULL, *lp = NULL;
  CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &heap) == S_OK, "format heap");
  ID3D12DescriptorHeap *dh = heap;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
  dh->v->GetCPUDescriptorHandleForHeapStart(dh, &rtv);
  e.dev->v->CreateRenderTargetView(e.dev, rt, NULL, rtv);
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
        &IID_ID3D12CommandAllocator, &ap) == S_OK, "format allocator");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
        &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "format list");
  ID3D12CommandAllocator *a = ap;
  ID3D12GraphicsCommandList6 *cl = lp;
  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  cl->v->RSSetViewports(cl, 1, &vp);
  cl->v->RSSetScissorRects(cl, 1, &sc);
  cl->v->OMSetRenderTargets(cl, 1, &rtv, 0, NULL);
  cl->v->IASetPrimitiveTopology(cl, 4);
  cl->v->SetGraphicsRootSignature(cl, e.rs);
  cl->v->SetPipelineState(cl, ps);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  GfxPso *v = gfxPsoForTargets(base, formats);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  CHECK(v && v != base && v == gfxPsoForTargets(base, formats), "cached variant");
  CHECK(base->rtv[0] == 24 && base->lazy->desc.format[0] == 90, "base remains unchanged");
  GfxPso *packed = gfxPsoForTargets(base, (uint32_t[8]){115});
  CHECK(packed && packed->rtv[0] == 115 && packed->lazy->desc.format[0] == 70, "packed RT uses RGBA8");
  CHECK(cl->v->Close(cl) == S_OK, "format close");
  q->v->ExecuteCommandLists(q, 1, &lp);
  execDrain(e.exec);
  CHECK(gfxDropCounts(e.dev).fmt_draw == 0 && g_edev->draws_executed == 2, "mismatched draws execute");
  CHECK(v && v->h && v->h == g_edev->last_draw_pipe && execObject(v->h)->color[0] == 92,
        "bound R11G11B10 target reaches pipeline");
  ps->v->Release(ps);
  cl->v->Release(cl); a->v->Release(a); dh->v->Release(dh);
  rt->v->Release(rt); q->v->Release(q);
  env_destroy(&e);
}

// Opening a list for writing changes no byte of it, torn or not, and reads on behind a torn entry (xn_worklist.h, gfx_pso.c wlOpen).
static void test_worklist_torn(void) {
  char dir[] = XN_TEST_TMP "/xn_torn_XXXXXX", used[128], declared[128];
  if (!mkdtemp(dir)) { CHECK(0, "torn list: temp dir"); return; }
  snprintf(used, sizeof used, "%s/used.xnw", dir);
  snprintf(declared, sizeof declared, "%s/used.declared.xnw", dir);
  const uint8_t blob[700] = {1, 2, 3};
  const off_t whole = (off_t)(sizeof(XnWorkItemHdr) + sizeof blob);
  for (int round = 0; round < 2; round++) {   // 0: torn at the end; 1: a good one behind it, drawn as a rectangle list
    FILE *f = fopen(used, "wb");
    if (!f) { CHECK(0, "torn list: create"); break; }
    f5_write_wl_item(f, 2u, 0u, NULL, 0, NULL, 0, blob, sizeof blob);
    f5_write_wl_item(f, 2u, 1u, NULL, 0, NULL, 0, blob, sizeof blob);
    CHECK(fflush(f) == 0 && ftruncate(fileno(f), 2 * whole - 5) == 0 && fseeko(f, 0, SEEK_END) == 0, "torn list: cut");
    if (round == 1) {
      const uint32_t rect = 1u;
      f5_write_wl_item(f, 0u, 2u, blob, sizeof blob, NULL, 0, NULL, 0);
      CHECK(fflush(f) == 0 && pwrite(fileno(f), &rect, sizeof rect, 2 * whole - 5 + (off_t)offsetof(XnWorkItemHdr, want_rect)) == (ssize_t)sizeof rect,
            "torn list: a rectangle form");
    }
    fclose(f);
    const off_t want = round == 0 ? 2 * whole - 5 : 3 * whole - 5;
    gfxPsoRectVsResetForTest();
    gfxWorklistSetOutput(used);
    gfxWorklistSetOutput(NULL);
    GfxRectAlsoStats got;
    gfxPsoRectAlsoStats(&got);
    CHECK(got.known_vs == (uint32_t)round, "torn list, round %d: %u vertex shaders read behind the torn entry", round, got.known_vs);
    struct stat st;
    CHECK(stat(used, &st) == 0 && st.st_size == want, "torn list, round %d: %lld bytes, not %lld", round, (long long)st.st_size, (long long)want);
  }
  gfxPsoRectVsResetForTest();
  unlink(used); unlink(declared);
  CHECK(rmdir(dir) == 0, "torn list: cleanup");
}

static void test_selective_prewarm(void) {
  char dir[] = XN_TEST_TMP "/xn_hint_XXXXXX", used[128], declared[128], hints[128];
  if (!mkdtemp(dir)) { CHECK(0, "prewarm temp dir"); return; }
  snprintf(used, sizeof used, "%s/used.xnw", dir);
  snprintf(declared, sizeof declared, "%s/used.declared.xnw", dir);
  snprintf(hints, sizeof hints, "%s/hints", dir);
  Env e;
  gfxWorklistSetOutput(used);
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "prewarm recording env");
  ID3D12PipelineState *seed = make_cs_pso(&e, 1);
  CHECK(seed != NULL, "declare CS");
  if (seed) seed->v->Release(seed);
  env_destroy(&e);
  gfxWorklistSetOutput(NULL);
  size_t len = 0;
  char *bytes = f5_read_all(declared, &len);
  CHECK(bytes && len > sizeof(XnWorkItemHdr), "read declared CS");
  if (!bytes || len <= sizeof(XnWorkItemHdr)) goto done;
  uint64_t key = gfxHash(bytes, sizeof(XnWorkItemHdr)) ^
      gfxHash(bytes + sizeof(XnWorkItemHdr), len - sizeof(XnWorkItemHdr)) * 0x94d049bb133111ebull;
  FILE *fp = fopen(hints, "w");
  if (!fp) { CHECK(0, "open hint file"); goto done; }
  for (unsigned i = 1; i <= 8192; i++) fprintf(fp, "%016x\r\n", i);
  fclose(fp);
  CHECK(gfxWorklistSetPrewarm(hints), "accept 8192 CRLF hints");
  fp = fopen(hints, "a");
  if (!fp) { CHECK(0, "append hint"); goto done; }
  fprintf(fp, "%016llx\n", (unsigned long long)key);
  fclose(fp);
  CHECK(!gfxWorklistSetPrewarm(hints), "reject oversized list");
  fp = fopen(hints, "w");
  if (!fp) { CHECK(0, "rewrite hints"); goto done; }
  fprintf(fp, "%016llx\r\n%016llx\r\n%016llx", (unsigned long long)key, (unsigned long long)key,
          (unsigned long long)(key ^ 0x4c45474143590000ull));
  fclose(fp);
  CHECK(gfxWorklistSetPrewarm(hints), "load duplicate hints");
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "prewarm playback env");
  GfxDevice *gd = (GfxDevice *)e.dev;
  comp_set_hold(1, 1);
  ID3D12PipelineState *other = make_cs_pso(&e, 2);
  ID3D12PipelineState *warm = make_cs_pso(&e, 1);
  ID3D12PipelineState *dup = make_cs_pso(&e, 1);
  CHECK(other && warm && dup, "create lazy PSOs");
  if (other && warm && dup) {
    CHECK(!((GfxPso *)other)->lazy->prewarm && !((GfxPso *)dup)->lazy->prewarm,
          "unselected and duplicate PSOs remain lazy");
    CHECK(((GfxPso *)warm)->lazy->prewarm, "select matching PSO without output file");
    CHECK(((GfxPso *)warm)->lazy->prewarm_legacy && !((GfxPso *)dup)->lazy->prewarm_legacy &&
          !((GfxPso *)other)->lazy->prewarm_legacy && !((GfxPso *)warm)->lazy->prewarm_stipple,
          "one legacy companion job per matching declaration");
    CHECK(((GfxPso *)dup)->lazy->hinted && !((GfxPso *)other)->lazy->hinted,
          "duplicate declaration still protects its first draw");
    if (((GfxPso *)warm)->lazy->prewarm) comp_wait_started(1);
    comp_set_hold(1, 0);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)warm, "hint") == S_OK, "join speculative compile");
    pthread_mutex_lock(&g_comp.mu);
    CHECK(g_comp.sh[1].attempts == 1 && !g_comp.sh[2].attempts, "only one background build");
    pthread_mutex_unlock(&g_comp.mu);
    comp_set_fail(2, 1);
    CHECK(gfxPsoTryPrewarm(gd, (GfxPso *)other) != S_OK, "speculative failure");
    comp_set_fail(2, 0);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)other, "retry") == S_OK, "demand retries speculation");
  }
  if (dup) dup->v->Release(dup);
  if (warm) warm->v->Release(warm);
  if (other) other->v->Release(other);
  env_destroy(&e);
done:
  gfxWorklistSetPrewarm(NULL);
  free(bytes);
  unlink(used); unlink(declared); unlink(hints); rmdir(dir);
}

static int mock_packed_shader(Exec *e, uint64_t hash) {
  (void)e;
  return hash != 0;
}

static void test_packed_prewarm(void) {
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "packed prewarm env");
  GfxDevice *gd = (GfxDevice *)e.dev;
  gd->cfg.async_pso = 1;
  gd->cfg.packed_shader = mock_packed_shader;
  ID3D12PipelineState *packed = make_gfx_pso_depth(&e, 120, 121, 3, 1, 0);
  CHECK(packed && !((GfxPso *)packed)->async_eligible, "native effects are unknown");
  CHECK(packed && ((GfxPso *)packed)->lazy->prewarm, "warm packed graphics on declaration");
  if (packed) {
    if (((GfxPso *)packed)->lazy->prewarm) comp_wait_started(120);
    packed->v->Release(packed);
  }
  ID3D12PipelineState *packed_cs = make_cs_pso(&e, 2);
  CHECK(packed_cs && ((GfxPso *)packed_cs)->lazy->prewarm, "warm packed compute on declaration");
  if (packed_cs) {
    if (((GfxPso *)packed_cs)->lazy->prewarm) comp_wait_started(2);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)packed_cs, "packed") == S_OK, "demand joins packed compute");
    packed_cs->v->Release(packed_cs);
  }
  gfxDeviceQuiescePsoWorkers(e.dev);
  pthread_mutex_lock(&g_comp.mu);
  CHECK(g_comp.sh[120].attempts == 1 && g_comp.sh[2].attempts == 1, "one build per packed PSO");
  pthread_mutex_unlock(&g_comp.mu);
  env_destroy(&e);
}

static void test_async_pso(void) {
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "async env");
  GfxDevice *gd = (GfxDevice *)e.dev;
  ID3D12PipelineState *stock = make_gfx_pso_depth(&e, 120, 121, 3, 1, 0);
  CHECK(stock && !((GfxPso *)stock)->async_eligible, "async disabled by default");
  stock->v->Release(stock);
  gd->cfg.async_pso = 1;
  ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12Resource *rt = make_tex2d_rtv(&e);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
  void *heap = NULL;
  CHECK(e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &heap) == S_OK, "async RTV");
  ID3D12DescriptorHeap *dh = heap;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
  dh->v->GetCPUDescriptorHandleForHeapStart(dh, &rtv);
  e.dev->v->CreateRenderTargetView(e.dev, rt, NULL, rtv);

  ID3D12Resource *depth = make_tex2d_target(&e, 1);
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  CHECK(depth && e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &heap) == S_OK, "async DSV");
  ID3D12DescriptorHeap *ds_heap = heap;
  D3D12_CPU_DESCRIPTOR_HANDLE dsv;
  ds_heap->v->GetCPUDescriptorHandleForHeapStart(ds_heap, &dsv);
  e.dev->v->CreateDepthStencilView(e.dev, depth, NULL, dsv);
  ID3D12PipelineState *color = make_gfx_pso(&e, 120, 121);
  ID3D12PipelineState *writer = make_gfx_pso_depth(&e, 120, 121, 3, 1, 1);
  CHECK(color && !((GfxPso *)color)->async_eligible, "color initialization stays synchronous");
  CHECK(writer && ((GfxPso *)writer)->async_eligible, "depth writer");
  ID3D12PipelineState *shadow = make_gfx_pso_depth(&e, 118, 0, 3, 1, 1);
  CHECK(shadow && ((GfxPso *)shadow)->async_eligible, "depth-only without a pixel shader");
  ID3D12PipelineState *bad_shadow = make_gfx_pso_depth(&e, 125, 0, 3, 1, 1);
  CHECK(bad_shadow && !((GfxPso *)bad_shadow)->async_eligible, "depth-only atomic blocks");
  bad_shadow->v->Release(bad_shadow);
  ID3D12PipelineState *stencil = make_gfx_pso_depth(&e, 120, 121, 3, TEST_DSV | TEST_STENCIL, 0);
  CHECK(stencil && ((GfxPso *)stencil)->async_eligible, "depth-tested stencil writer");
  stencil->v->Release(stencil);
  ID3D12PipelineState *lighting = make_gfx_pso_depth(&e, 120, 121, 3, TEST_DSV | TEST_DEPTH_DISABLED, 0);
  CHECK(lighting && !((GfxPso *)lighting)->async_eligible, "bound DSV without depth test stays synchronous");
  lighting->v->Release(lighting);
  color->v->Release(color);
  ID3D12PipelineState *pure = make_gfx_pso_depth(&e, 120, 121, 3, 1, 0);
  ID3D12PipelineState *store = make_gfx_pso_depth(&e, 122, 123, 3, 1, 0);
  ID3D12PipelineState *cs = make_cs_pso(&e, 124);
  CHECK(pure && ((GfxPso *)pure)->async_eligible, "pure graphics");
  CHECK(store && !((GfxPso *)store)->async_eligible, "buffer store blocks");
  CHECK(cs && !((GfxPso *)cs)->async_eligible, "compute blocks");
  for (unsigned i = 125; i <= 127; ++i) {
    ID3D12PipelineState *bad = make_gfx_pso_depth(&e, i, 121, 3, 1, 0);
    CHECK(bad && !((GfxPso *)bad)->async_eligible, "atomic/image/unknown geometry %u blocks", i);
    bad->v->Release(bad);
  }

  // The first draw of a hinted pipeline arrives while it is being built ahead: it must be promoted at the submit, also with async skips on.
  ID3D12PipelineState *hinted = make_gfx_pso_depth(&e, 117, 121, 3, 1, 0);
  CHECK(hinted && ((GfxPso *)hinted)->async_eligible, "hinted raster eligible before selection");
  ((GfxPso *)hinted)->lazy->prewarm = 1;
  comp_set_hold(120, 1);
  // Two recordings per cold variant. Hold a warm-base PSO's stipple build
  // on the worker as well as an unmasked depth-only build.
  const unsigned expected_draws[] = {0, 1, 2, 2, 2, 3, 3, 4, 5, 6};
  for (int pass = 0; pass < 10; ++pass) {
    uint32_t held = pass == 8 ? 117 : pass == 2 ? 123 : pass == 3 ? 124 : pass < 6 ? 121 : 118;
    int demand = pass == 2 || pass == 3 || pass == 8;
    if (demand || pass == 4 || pass == 6) comp_set_hold(held, 1);
    if (pass == 9) {
      pthread_mutex_lock(&g_comp.mu);
      CHECK(g_comp.sh[117].attempts == 1, "hint and late demand share one build");
      pthread_mutex_unlock(&g_comp.mu);
    }
    if (pass == 8) {
      gfxBgPsoPrewarm(gd, (GfxPso *)hinted);
      comp_wait_started(117);
      CHECK(atomic_load(&((GfxPso *)hinted)->lazy->utility_pending), "hint in flight before first use");
      GfxPsoStats hud = gfxPsoStats(e.dev);
      CHECK(hud.async_pso_inflight && hud.async_pso_queued > hud.async_pso_completed,
            "held explicit hint contributes to compilation HUD");
    }
    void *ap = NULL, *lp = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
          &IID_ID3D12CommandAllocator, &ap) == S_OK, "async allocator");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
          &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "async list");
    ID3D12CommandAllocator *a = ap;
    ID3D12GraphicsCommandList6 *cl = lp;
    if (pass == 3) {
      cl->v->SetComputeRootSignature(cl, e.rs);
      cl->v->SetPipelineState(cl, cs);
      cl->v->Dispatch(cl, 1, 1, 1);
    } else {
      D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
      D3D12_RECT sc = {0, 0, 64, 64};
      D3D12_RESOURCE_BARRIER ab[] = {
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {NULL, rt}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {NULL, depth}},
      };
      cl->v->ResourceBarrier(cl, 2, ab);
      cl->v->RSSetViewports(cl, 1, &vp);
      cl->v->RSSetScissorRects(cl, 1, &sc);
      cl->v->OMSetRenderTargets(cl, (pass == 6 || pass == 7) ? 0 : 1, &rtv, 0, &dsv);
      cl->v->IASetPrimitiveTopology(cl, 4);
      cl->v->SetGraphicsRootSignature(cl, e.rs);
      cl->v->SetPipelineState(cl, pass >= 8 ? hinted : pass == 2 ? store : pass >= 6 ? shadow : writer);
      if (pass == 4 || pass == 5 || pass == 9) gfxSetSampleMaskX(cl, 1);
      cl->v->DrawInstanced(cl, 3, 1, 0, 0);
      if (!pass || pass == 4) cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    }
    if (cl->v->Close(cl) != S_OK) {
      GfxRefusal reason = gfxLastRefusal(e.dev);
      CHECK(0, "async close pass %d %s %s %s", pass, reason.where, reason.why, e.last_gfx_fault_detail);
      comp_set_hold(120, 0);
      comp_set_hold(held, 0);
      cl->v->Release(cl);
      a->v->Release(a);
      break;
    }
    if (!pass) {
      comp_wait_started(120);
      GfxPsoStats active = gfxPsoStats(e.dev);
      CHECK(active.async_pso_inflight == 1 && active.async_pso_queued == active.async_pso_completed + 1,
            "one pinned job despite repeated draws");
      CHECK(atomic_load(&gd->async_pso_skipped) == 2 && atomic_load(&((GfxPso *)writer)->lazy->utility_pending),
            "two omissions, one utility job");
      CHECK(!atomic_load(&((GfxPso *)writer)->bg_queued), "no demand job");
    }
    SubmitArgs sa = {.q = q, .cl = cl};
    if (pass == 4) {
      pthread_mutex_lock(&g_comp.mu);
      while (g_comp.sh[121].attempts < 2) pthread_cond_wait(&g_comp.cv, &g_comp.mu);
      pthread_mutex_unlock(&g_comp.mu);
      CHECK(atomic_load(&((GfxPso *)writer)->lazy->utility_pending) & (1u << VARIANT_STIPPLE),
            "stipple worker holds its own pin");
    }
    if (pass == 6) comp_wait_started(held);
    if (demand) {
      comp_wait_started(held);
      pthread_t thread;
      CHECK(!pthread_create(&thread, NULL, submit_thread_fn, &sa), "submit blocked work");
      wait_pso_waiters(&e, 1);
      CHECK(!atomic_load(&sa.returned), "submission waits for shader %u", held);
      comp_set_hold(held, 0);
      pthread_join(thread, NULL);
    } else {
      submit_thread_fn(&sa);
    }
    execDrain(e.exec);
    pthread_mutex_lock(&g_edev->mu);
    CHECK(g_edev->draws_executed == expected_draws[pass], "async draw count pass %d", pass);
    pthread_mutex_unlock(&g_edev->mu);
    if (!pass) {
      comp_set_hold(120, 0);
      CHECK(gfxPsoEnsure(gd, (GfxPso *)writer, "async test") == S_OK, "published ready");
    } else if (pass == 4 || pass == 6) {
      comp_set_hold(held, 0);
      GfxPso *p = (GfxPso *)(pass == 4 ? writer : shadow);
      while (atomic_load(&p->lazy->utility_pending)) sched_yield();
      CHECK(pass == 4 ? atomic_load(&p->stippled[0]) != 0 : p->h != 0, "worker published variant");
    }
    cl->v->Release(cl);
    a->v->Release(a);
  }
  GfxDropCounts counts = gfxDropCounts(e.dev);
  CHECK(counts.async_pso_skipped == 5 && counts.async_stipple_skipped == 2 &&
        counts.async_depth_write_skipped == 5 && !e.exec_faults, "only pending raster draws skipped");
  pthread_mutex_lock(&g_comp.mu);
  CHECK(atomic_load(&((GfxPso *)hinted)->stippled[0]), "first hinted masked draw uses its companion");
  CHECK(g_comp.sh[117].attempts <= 2, "at most one geometry build per variant");
  pthread_mutex_unlock(&g_comp.mu);
  hinted->v->Release(hinted);
  ID3D12PipelineState *retry = make_gfx_pso_depth(&e, 116, 121, 3, 1, 0);
  GfxPso *rp = (GfxPso *)retry;
  CHECK(rp && rp->async_eligible, "speculative retry test uses an eligible raster PSO");
  if (rp) {
    rp->lazy->prewarm = 1;
    comp_set_fail(116, 1);
    gfxBgPsoPrewarm(gd, rp);
    while (atomic_load(&rp->lazy->utility_pending)) sched_yield();
    CHECK(atomic_load(&rp->lazy_pending) && !rp->lazy->failed, "failed async hint remains lazy");
    comp_set_fail(116, 0);
    CHECK(gfxPsoEnsure(gd, rp, "hint retry") == S_OK && rp->h, "late demand retries failed async hint");
    pthread_mutex_lock(&g_comp.mu);
    CHECK(g_comp.sh[116].attempts == 2, "one speculative attempt and one demand attempt");
    pthread_mutex_unlock(&g_comp.mu);
    retry->v->Release(retry);
  }
  // Both speculative workers are busy and a compile that is waited for is held. Promoting the last hint must pass the queue without a second
  // reference or build.
  ID3D12PipelineState *spec[4];
  for (unsigned i = 0; i < 4; ++i) {
    spec[i] = make_gfx_pso_depth(&e, 110 + i, 121, 3, 1, 1);
    GfxPso *p = (GfxPso *)spec[i];
    CHECK(p && p->async_eligible, "utility priority fixture %u", i);
    p->lazy->prewarm = 1;
    if (i < 2) comp_set_hold(110 + i, 1);
    gfxBgPsoPrewarm(gd, p);
    if (i < 2) comp_wait_started(110 + i);
  }
  {
    ID3D12PipelineState *busy = make_cs_pso(&e, 114);
    comp_set_hold(114, 1);
    void *allocator = NULL, *list = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
          &IID_ID3D12CommandAllocator, &allocator) == S_OK, "priority allocator");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, busy,
          &IID_ID3D12GraphicsCommandList6, &list) == S_OK, "priority list");
    comp_wait_started(114);
    ID3D12GraphicsCommandList6 *cl = list;
    uint64_t before = gfxPsoStats(e.dev).async_pso_queued;
    cl->v->SetPipelineState(cl, spec[3]);
    // In arrival order this test would deadlock on its own holds.
    uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 5000000000ull;
    pthread_mutex_lock(&g_comp.mu);
    while (!g_comp.sh[113].started && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) {
      struct timespec wait = {0, 50000000};
      (void)pthread_cond_timedwait_relative_np(&g_comp.cv, &g_comp.mu, &wait);
    }
    CHECK(!g_comp.sh[112].started && g_comp.sh[113].started && g_comp.sh[113].attempts == 1,
          "live promotion overtakes spec during demand");
    pthread_mutex_unlock(&g_comp.mu);
    CHECK(gfxPsoStats(e.dev).async_pso_queued == before, "promotion retains the original pin");
    comp_set_hold(114, 0);
    comp_set_hold(110, 0);
    comp_set_hold(111, 0);
    cl->v->Close(cl);
    cl->v->Release(cl);
    ((ID3D12CommandAllocator *)allocator)->v->Release(allocator);
    busy->v->Release(busy);
  }
  for (unsigned i = 0; i < 4; ++i) {
    while (atomic_load(&((GfxPso *)spec[i])->lazy->utility_pending)) sched_yield();
    spec[i]->v->Release(spec[i]);
  }
  writer->v->Release(writer);
  shadow->v->Release(shadow);
  // Drop the caller's last reference while the utility job is still held.
  comp_set_hold(119, 1);
  ID3D12PipelineState *late = make_gfx_pso_depth(&e, 119, 121, 3, 1, 0);
  void *ap = NULL, *lp = NULL;
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
        &IID_ID3D12CommandAllocator, &ap) == S_OK, "shutdown allocator");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, late,
        &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "shutdown list");
  comp_wait_started(119);
  ID3D12GraphicsCommandList6 *cl = lp;
  ID3D12CommandAllocator *a = ap;
  cl->v->Close(cl);
  cl->v->Release(cl);
  a->v->Release(a);
  late->v->Release(late);
  UnholdArg release = {.id = 119, .delay_ms = 20};
  pthread_t worker;
  CHECK(!pthread_create(&worker, NULL, unhold_after_fn, &release), "release held utility worker");
  gfxDeviceQuiescePsoWorkers(e.dev);
  pthread_mutex_lock(&g_comp.mu);
  GfxPsoStats drained = gfxPsoStats(e.dev);
  CHECK(!drained.async_pso_inflight && drained.async_pso_completed >= 5 &&
        drained.async_pso_completed == drained.async_pso_queued, "worker counts balanced after quiesce");
  CHECK(g_comp.sh[119].done_seq && g_comp.sh[120].attempts == 2, "utility drained and deduplicated");
  pthread_mutex_unlock(&g_comp.mu);
  pthread_join(worker, NULL);
  cs->v->Release(cs);
  store->v->Release(store);
  pure->v->Release(pure);
  ds_heap->v->Release(ds_heap);
  depth->v->Release(depth);
  dh->v->Release(dh);
  rt->v->Release(rt);
  q->v->Release(q);
  env_destroy(&e);
}

static void test_live_budget(int native) {
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "live budget env");
  GfxDevice *gd = (GfxDevice *)e.dev;
  gd->cfg.async_pso = gd->live_pso_budget = 1;
  gd->live_budget_ms = 48; // the bounded wait of 48/14 ms (by default live_budget_ms=-1 means 0 ms)
  xnProfNoteFrame(1, 100);
  ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  ID3D12Resource *rt = make_tex2d_format(&e, 0, 26);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
  void *heap = NULL, *ap = NULL, *lp = NULL;
  CHECK(rt && e.dev->v->CreateDescriptorHeap(e.dev, &hd, &IID_ID3D12DescriptorHeap, &heap) == S_OK, "live RTV");
  ID3D12DescriptorHeap *dh = heap;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
  dh->v->GetCPUDescriptorHandleForHeapStart(dh, &rtv);
  e.dev->v->CreateRenderTargetView(e.dev, rt, NULL, rtv);
  ID3D12PipelineState *ready = make_gfx_pso_format(&e, 118, 121, 3, 0, 0, 26);
  ID3D12PipelineState *cold = make_gfx_pso_format(&e, 120, 121, 3, 0, 0, 26);
  ID3D12PipelineState *unsafe = make_gfx_pso_format(&e, 120, 123, 3, 0, 0, 26);
  CHECK(cold && ((GfxPso *)cold)->live_raster && !((GfxPso *)unsafe)->live_raster, "non-DSV raster vs UAV");
  {
    // Pixel shaders of depth-tested scene geometry that write a UAV (buffer_store_dword / image_store) use the bounded budget and keep stores_image=1
    // and async_eligible=0.
    ID3D12PipelineState *oit_buf = make_gfx_pso_format(&e, 120, 123, 3, TEST_DSV, 0, 26);
    ID3D12PipelineState *oit_img = make_gfx_pso_format(&e, 120, 126, 3, TEST_DSV, 0, 26);
    ID3D12PipelineState *bad_op  = make_gfx_pso_format(&e, 120, 127, 3, TEST_DSV, 0, 26);
    CHECK(oit_buf && ((GfxPso *)oit_buf)->live_raster && ((GfxPso *)oit_buf)->live_raster_uav &&
          atomic_load(&((GfxPso *)oit_buf)->stores_image) && !((GfxPso *)oit_buf)->async_eligible,
          "depth-tested scene buffer-store PS uses live budget with stores_image=1");
    CHECK(oit_img && ((GfxPso *)oit_img)->live_raster && ((GfxPso *)oit_img)->live_raster_uav &&
          atomic_load(&((GfxPso *)oit_img)->stores_image) && !((GfxPso *)oit_img)->async_eligible,
          "depth-tested scene image-store PS uses live budget with stores_image=1");
    CHECK(bad_op && !((GfxPso *)bad_op)->live_raster, "depth-tested unknown PS opcode still rejected");
    // Format variants inherit live_raster only for depth-tested scene passes (never 0-DSV init passes).
    uint32_t alt_fmt[8] = {24, 0, 0, 0, 0, 0, 0, 0};
    GfxPso *fv_dsv = gfxPsoForTargets((GfxPso *)oit_buf, alt_fmt);
    GfxPso *fv_nodsv = gfxPsoForTargets((GfxPso *)cold, alt_fmt);
    CHECK(fv_dsv && fv_dsv->live_raster && fv_dsv->live_raster_uav && atomic_load(&fv_dsv->stores_image),
          "depth-tested format variant inherits live_raster and live_raster_uav");
    CHECK(fv_nodsv && !fv_nodsv->live_raster, "non-DSV format variant stays strict");
    bad_op->v->Release(bad_op);
    oit_img->v->Release(oit_img);
    oit_buf->v->Release(oit_buf);
  }
  CHECK(gfxPsoEnsure(gd, (GfxPso *)ready, "ready") == S_OK, "live ready neighbor");
  ((GfxPso *)cold)->lazy->hinted = 1;
  comp_set_hold(120, 1);
  CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
        &IID_ID3D12CommandAllocator, &ap) == S_OK, "live allocator");
  CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
        &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "live list");
  ID3D12CommandAllocator *a = ap;
  ID3D12GraphicsCommandList6 *cl = lp;
  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  D3D12_RESOURCE_BARRIER ab = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {NULL, rt}};
  cl->v->ResourceBarrier(cl, 1, &ab);
  cl->v->RSSetViewports(cl, 1, &vp);
  cl->v->RSSetScissorRects(cl, 1, &sc);
  cl->v->OMSetRenderTargets(cl, 1, &rtv, 0, NULL);
  cl->v->IASetPrimitiveTopology(cl, 4);
  cl->v->SetGraphicsRootSignature(cl, e.rs);
  cl->v->SetPipelineState(cl, ready);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  cl->v->SetPipelineState(cl, cold);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  gfxSetSampleMaskX(cl, 1);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  gfxSetSampleMaskX(cl, 15);
  cl->v->SetPipelineState(cl, ready);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  CHECK(cl->v->Close(cl) == S_OK, "close without waiting for masked compiler");
  comp_wait_started(120);
  SubmitArgs sa = {.q = q, .cl = cl};
  for (int i = 0; i < 4; ++i) {
    GfxPso extra[5] = {0};
    if (i == 2) {
      xnProfNoteFrame(2, 100);
      for (unsigned j = 0; j < 5; ++j) gfxLiveEncounter(gd, &extra[j], 0);
    }
    if (i == 3) {
      comp_set_hold(120, 0);
      while (atomic_load(&((GfxPso *)cold)->lazy->utility_pending)) sched_yield();
    }
    uint64_t before = gfxDropCounts(gd).live_budget_wait_ns;
    submit_thread_fn(&sa);
    execDrain(e.exec);
    GfxDropCounts c = gfxDropCounts(gd);
    uint64_t spent = c.live_budget_wait_ns - before;
    CHECK(spent < 250000000 && (i == 0 ? spent >= 47000000 :
          i == 2 ? spent >= 13000000 && spent < 45000000 : spent < 5000000),
          "shared quiet/burst cap pass %d, waited %llu ns", i, (unsigned long long)spent);
    CHECK(c.live_budget_skipped == (i == 3 ? 6u : 2u * (i + 1)) &&
          c.live_budget_stipple_skipped == c.live_budget_skipped / 2, "base/stipple omissions %d", i);
    pthread_mutex_lock(&g_edev->mu);
    CHECK(g_edev->draws_executed == (i == 3 ? 10u : 2u * (i + 1)), "both neighbors and immutable resubmit %d", i);
    pthread_mutex_unlock(&g_edev->mu);
  }
  if (native) {
    ExecNbFallbackFn fallback = atomic_load(&mock_fallback);
    CHECK(fallback != NULL, "native registry is attached");
    if (fallback) {
      ExecHandle h = atomic_load(&((GfxPso *)cold)->stippled[0]);
      comp_set_hold(120, 1);
      uint64_t queued = gfxPsoStats(gd).async_pso_queued;
      for (int i = 0; i < 2; ++i) {
        int deferred = 0;
        CHECK(!fallback(gd, h, &deferred) && deferred, "encoder defers without joining compiler");
      }
      CHECK(gfxPsoStats(gd).async_pso_queued == queued + 1 &&
            gfxDropCounts(gd).live_budget_fallback_skipped == 2, "one pinned fallback job for two draws");
      comp_set_hold(120, 0);
      while (atomic_load(&((GfxPso *)cold)->lazy->utility_pending)) sched_yield();
      int deferred = 0;
      ExecHandle fh = fallback(gd, h, &deferred);
      CHECK(fh && fh != h && !deferred && fallback(gd, h, NULL) == fh, "recovered exact masked fallback");

      // A depth-tested PSO on a display format (nrt=1, rtv[0]=28, dsv=55, dw=1) must take its fallback later (no NB_SYNC_FALLBACK); a 2D one (dsv=0)
      // must not.
      {
        size_t vl = 0, pl = 0;
        uint8_t *vb = make_fssm_shader(160, SHADER_STAGE_VERTEX, &vl);
        uint8_t *pb = make_fssm_shader(161, SHADER_STAGE_PIXEL, &pl);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
        memset(&desc, 0, sizeof desc);
        desc.pRootSignature = e.rs;
        desc.VS = (D3D12_SHADER_BYTECODE){ vb, vl };
        desc.PS = (D3D12_SHADER_BYTECODE){ pb, pl };
        desc.SampleMask = 0xffffffffu;
        desc.RasterizerState = (D3D12_RASTERIZER_DESC){ .FillMode = 3, .CullMode = 1, .DepthClipEnable = 1 };
        desc.PrimitiveTopologyType = 3u;
        desc.DSVFormat = 55u; /* D16_UNORM */
        desc.DepthStencilState.DepthEnable = 1u;
        desc.DepthStencilState.DepthWriteMask = 1u;
        desc.DepthStencilState.DepthFunc = 4u;
        desc.NumRenderTargets = 1u;
        desc.RTVFormats[0] = 28u; /* R8G8B8A8_UNORM (display_rt format) */
        desc.SampleDesc.Count = 1u;
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 15u;
        void *p3d_v = NULL, *p2d_v = NULL;
        CHECK(e.dev->v->CreateGraphicsPipelineState(e.dev, &desc, &IID_ID3D12PipelineState, &p3d_v) == S_OK && p3d_v,
              "NB: 3D display_rt PSO");
        desc.DSVFormat = 0u;
        desc.DepthStencilState.DepthEnable = 0u;
        desc.DepthStencilState.DepthWriteMask = 0u;
        CHECK(e.dev->v->CreateGraphicsPipelineState(e.dev, &desc, &IID_ID3D12PipelineState, &p2d_v) == S_OK && p2d_v,
              "NB: 2D UI display_rt PSO");
        free(vb); free(pb);
        GfxPso *p3d = (GfxPso *)p3d_v, *p2d = (GfxPso *)p2d_v;
        CHECK(gfxPsoEnsure(gd, p3d, "w12a_3d") == S_OK && p3d->h, "NB: 3D display_rt base built");
        CHECK(gfxPsoEnsure(gd, p2d, "w12a_2d") == S_OK && p2d->h, "NB: 2D UI display_rt base built");
        ExecHandle h3d = gfxPsoStipple(gd, p3d, 0);
        ExecHandle h2d = gfxPsoStipple(gd, p2d, 0);
        CHECK(h3d && h2d, "NB: registered native-bind handles for 3D and 2D display_rt");
        comp_set_hold(160, 1);
        uint64_t sync_fb0 = atomic_load(&gd->nb_sync_fb_n);
        uint64_t def_fb0 = gfxDropCounts(gd).live_budget_fallback_skipped;
        int def3d = 0;
        ExecHandle r3d = fallback(gd, h3d, &def3d);
        CHECK(!r3d && def3d == 1 &&
              gfxDropCounts(gd).live_budget_fallback_skipped == def_fb0 + 1 &&
              atomic_load(&gd->nb_sync_fb_n) == sync_fb0,
              "NB: 3D display_rt (dsv=55, dw=1) deferred asynchronously with zero NB_SYNC_FALLBACK");
        comp_set_hold(160, 0);
        while (atomic_load(&p3d->lazy->utility_pending)) sched_yield();
        int def2d = 0;
        ExecHandle r2d = fallback(gd, h2d, &def2d);
        CHECK(r2d && !def2d && atomic_load(&gd->nb_sync_fb_n) == sync_fb0 + 1,
              "NB: 2D UI display_rt (dsv=0) still builds synchronously (never deferred)");
        ((ID3D12PipelineState *)p3d_v)->v->Release((ID3D12PipelineState *)p3d_v);
        ((ID3D12PipelineState *)p2d_v)->v->Release((ID3D12PipelineState *)p2d_v);
      }
    }
  }
  CHECK(!gfxPsoWaitStats(gd).timeouts && !e.exec_faults, "no live budget timeout or executor fault");
  // With live_pso_budget one failed graphics PSO leaves out its draw, without refusing the whole batch or blocking the queue's fence.
  {
    comp_set_fail(124, 1);
    ID3D12PipelineState *bad_draw = make_gfx_pso_format(&e, 124, 121, 3, 0, 0, 26);
    void *ap2 = NULL, *lp2 = NULL;
    CHECK(bad_draw && e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
          &IID_ID3D12CommandAllocator, &ap2) == S_OK, "R80 bad-draw alloc");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap2, NULL,
          &IID_ID3D12GraphicsCommandList6, &lp2) == S_OK, "R80 bad-draw list");
    ID3D12CommandAllocator *a2 = ap2;
    ID3D12GraphicsCommandList6 *cl2 = lp2;
    cl2->v->RSSetViewports(cl2, 1, &vp);
    cl2->v->RSSetScissorRects(cl2, 1, &sc);
    cl2->v->OMSetRenderTargets(cl2, 1, &rtv, 0, NULL);
    cl2->v->IASetPrimitiveTopology(cl2, 4);
    cl2->v->SetGraphicsRootSignature(cl2, e.rs);
    cl2->v->SetPipelineState(cl2, ready);
    cl2->v->DrawInstanced(cl2, 3, 1, 0, 0);
    cl2->v->SetPipelineState(cl2, bad_draw);
    cl2->v->DrawInstanced(cl2, 3, 1, 0, 0);
    cl2->v->SetPipelineState(cl2, ready);
    cl2->v->DrawInstanced(cl2, 3, 1, 0, 0);
    CHECK(cl2->v->Close(cl2) == S_OK, "R80 bad-draw close");
    while (!gfxVariantReady((GfxPso *)bad_draw, 0)) sched_yield();
    pthread_mutex_lock(&g_edev->mu);
    uint32_t d_before = g_edev->draws_executed;
    pthread_mutex_unlock(&g_edev->mu);
    SubmitArgs sa2 = {.q = q, .cl = cl2};
    submit_thread_fn(&sa2);
    execDrain(e.exec);
    pthread_mutex_lock(&g_edev->mu);
    uint32_t d_after = g_edev->draws_executed;
    pthread_mutex_unlock(&g_edev->mu);
    CHECK(d_after == d_before + 2u, "R80 failed draw omitted while both healthy neighbor draws ran (%u -> %u)", d_before, d_after);
    CHECK(gfxDropCounts(gd).failed_draw >= 1u && !e.exec_faults && !execIsDead(e.exec),
          "R80 failed draw counted cleanly with zero execFault / queue deadlock");
    cl2->v->Release(cl2); a2->v->Release(a2); bad_draw->v->Release(bad_draw);
    comp_set_fail(124, 0);
  }
  cl->v->Release(cl); a->v->Release(a);
  unsafe->v->Release(unsafe); cold->v->Release(cold); ready->v->Release(ready);
  dh->v->Release(dh); rt->v->Release(rt); q->v->Release(q);
  env_destroy(&e);
}

// Idle boot-CS prewarm: default on, two UTILITY idle workers, overflow refill, dedup, clean teardown
static int idle_wait(uint32_t id, uint32_t min_attempts, int started, int ms) {
  for (int k = 0; k < ms; k++) {
    pthread_mutex_lock(&g_comp.mu);
    int ok = started ? g_comp.sh[id].started : g_comp.sh[id].finished && g_comp.sh[id].attempts >= min_attempts;
    pthread_mutex_unlock(&g_comp.mu);
    if (ok) return 1;
    usleep(1000);
  }
  return 0;
}
static uint32_t idle_attempts(uint32_t id) {
  pthread_mutex_lock(&g_comp.mu);
  uint32_t a = g_comp.sh[id].attempts;
  pthread_mutex_unlock(&g_comp.mu);
  return a;
}
static int idle_handed(ID3D12PipelineState *p) {
  return p && ((GfxPso *)p)->lazy && atomic_load(&((GfxPso *)p)->lazy->utility_pending) != 0;
}
// Must run after every other in-process test: it moves the process-wide 3D frame counter past 90.
static void test_r85_idle_cs_prewarm(void) {
  enum { ID0 = 40, N = 5 };
  GfxIdleCsStats a, b;
  gfxBgPsoIdleCsStats(&a);
  CHECK(xnProf3dFrame() < 90, "test starts before 3D frame 90 (%llu)", (unsigned long long)xnProf3dFrame());
  if (xnProf3dFrame() >= 90) return;
  gfxBgPsoIdleCsConfigForTest(2);   // a 2-deep idle queue: the rest parks in the overflow

  // 1) Boot compute PSOs wait for frame 90; 2 queued + 3 parked; one declared twice is taken once; teardown gives every reference and job count back
  // with nothing compiled (env_destroy then checks for live COM objects).
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env 1");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;
    ID3D12PipelineState *ps[N];
    for (int k = 0; k < N; k++) ps[k] = make_cs_pso(&e, ID0 + k);
    ID3D12PipelineState *dup = make_cs_pso(&e, ID0);
    gfxBgPsoIdleCsStats(&b);
    CHECK(b.queued - a.queued == N && b.overflowed - a.overflowed == N - 2 && b.deduped - a.deduped == 1 &&
          b.dropped == a.dropped && b.depth == N, "queued %llu overflowed %llu deduped %llu depth %u",
          (unsigned long long)(b.queued - a.queued), (unsigned long long)(b.overflowed - a.overflowed),
          (unsigned long long)(b.deduped - a.deduped), b.depth);
    for (int k = 0; k < N; k++) CHECK(idle_handed(ps[k]), "boot CS %d handed to the idle path", k);
    CHECK(dup && !idle_handed(dup), "duplicate work key not handed over");
    CHECK(atomic_load(&gd->idle_prewarm_inflight) == N, "one job count per handed item");
    // The idle hydration is silent: the HUD's async_pso_inflight ("Compiling N shaders") stays 0.
    CHECK(atomic_load(&gd->async_pso_inflight) == 0 && gfxPsoStats(gd).async_pso_inflight == 0 &&
          gfxPsoStats(gd).idle_prewarm_inflight == N, "idle prewarm not in the HUD count (%llu)",
          (unsigned long long)atomic_load(&gd->async_pso_inflight));
    gfxBgPsoIdleTick();   // before frame 90: nothing runs
    usleep(20000);
    for (int k = 0; k < N; k++) CHECK(idle_attempts(ID0 + k) == 0, "no idle compile before frame 90 (%d)", k);
    for (int k = 0; k < N; k++) ps[k]->v->Release(ps[k]);   // the guest lets go: the idle pins keep them alive
    dup->v->Release(dup);
    gfxBgPsoStop(gd);
    gfxBgPsoIdleCsStats(&b);
    CHECK(b.depth == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0 && atomic_load(&gd->async_pso_inflight) == 0 &&
          atomic_load(&gd->idle_prewarm_underflow) == 0, "stop drops queue + overflow (depth %u)", b.depth);
    env_destroy(&e);
  }

  // 1b) Promotion before frame 90, when the idle workers take nothing. A dispatch that needs a parked PSO takes a job of its own (counted in the
  // overlay's async_pso_inflight while it runs); the idle item keeps its count in the silent bucket. Both return to 0, here because stop drops the
  // item.
  {
    enum { P0 = ID0 + 10, PN = 3 };
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env 3");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;
    ID3D12PipelineState *ps[PN];
    for (int k = 0; k < PN; k++) ps[k] = make_cs_pso(&e, P0 + k);
    for (int k = 0; k < PN; k++) CHECK(idle_handed(ps[k]), "boot CS %d handed to the idle path", k);
    CHECK(atomic_load(&gd->idle_prewarm_inflight) == PN && atomic_load(&gd->async_pso_inflight) == 0,
          "%d parked idle items are silent (async %llu idle %llu)", PN,
          (unsigned long long)atomic_load(&gd->async_pso_inflight), (unsigned long long)atomic_load(&gd->idle_prewarm_inflight));
    comp_set_hold(P0 + 1, 1);
    const uint64_t q0 = gfxPsoStats(gd).async_pso_queued;
    CHECK(gfxBgPsoPromote(gd, (GfxPso *)ps[1], 0, 1, 0) == 2, "the demand for a parked boot CS takes a job");
    CHECK(idle_wait(P0 + 1, 0, 1, 5000), "the promoted compile runs");
    CHECK(atomic_load(&gd->async_pso_inflight) == 1 && gfxPsoStats(gd).async_pso_queued == q0 + 1 &&
          atomic_load(&gd->idle_prewarm_inflight) == PN,
          "promoted job visible in the HUD count (async %llu idle %llu)",
          (unsigned long long)atomic_load(&gd->async_pso_inflight), (unsigned long long)atomic_load(&gd->idle_prewarm_inflight));
    comp_set_hold(P0 + 1, 0);
    for (int k = 0; k < 2000 && (atomic_load(&gd->async_pso_inflight) || atomic_load(&((GfxPso *)ps[1])->lazy_pending)); k++) usleep(1000);
    CHECK(atomic_load(&gd->async_pso_inflight) == 0 && !atomic_load(&((GfxPso *)ps[1])->lazy_pending),
          "promoted job finished: HUD count back to 0");
    CHECK(atomic_load(&gd->idle_prewarm_inflight) == PN, "the idle items still hold their own counts");
    CHECK(idle_attempts(P0 + 1) == 1 && idle_attempts(P0) == 0, "one demand compile, no idle compile");
    for (int k = 0; k < PN; k++) ps[k]->v->Release(ps[k]);
    gfxBgPsoStop(gd);   // drops the parked idle items from the idle bucket (the completion path is case 2)
    CHECK(atomic_load(&gd->idle_prewarm_inflight) == 0 && atomic_load(&gd->async_pso_inflight) == 0 &&
          atomic_load(&gd->idle_prewarm_underflow) == 0, "no leak, no underflow");
    env_destroy(&e);
  }
  // 1c) g_pw_gfx_mode, graphics PSOs before frame 90. Mode 1 (default) leaves a graphics PSO declared at the start alone; mode 2 hands it over
  // silently, once for each work key, up to the cap, and stop drops the items with every reference and job count.
  {
    enum { G0 = ID0 + 60 };
    gfxBgPsoIdleCsStats(&a);
    CHECK(a.gfx_mode == 1, "post-boot graphics prewarm is mode 1 by default (%u)", a.gfx_mode);
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env 1c");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;
    ID3D12PipelineState *g0 = make_gfx_pso_depth(&e, G0, G0 + 1, 3, 1, 1);
    gfxBgPsoIdleCsStats(&b);
    CHECK(g0 && !idle_handed(g0) && b.gfx_queued == a.gfx_queued, "mode 1 leaves a boot graphics PSO alone");
    gfxBgPsoGfxPrewarmConfigForTest(2, (uint32_t)a.gfx_queued + 2u);
    ID3D12PipelineState *g1 = make_gfx_pso_depth(&e, G0 + 2, G0 + 3, 3, 1, 1);
    ID3D12PipelineState *g1d = make_gfx_pso_depth(&e, G0 + 2, G0 + 3, 3, 1, 1);
    ID3D12PipelineState *g2 = make_gfx_pso_depth(&e, G0 + 4, G0 + 5, 3, 1, 1);
    ID3D12PipelineState *g3 = make_gfx_pso_depth(&e, G0 + 6, G0 + 7, 3, 1, 1);
    gfxBgPsoIdleCsStats(&b);
    CHECK(g1 && g1d && g2 && g3 && idle_handed(g1) && !idle_handed(g1d) && idle_handed(g2) && !idle_handed(g3),
          "mode 2 hands boot graphics over (dup deduped, third over the cap)");
    CHECK(b.gfx_queued - a.gfx_queued == 2 && b.gfx_boot - a.gfx_boot == 2 && b.gfx_capped - a.gfx_capped == 1 &&
          b.deduped - a.deduped == 1 && b.queued - a.queued == 2 && b.depth == 2,
          "gfx queued %llu boot %llu capped %llu deduped %llu depth %u",
          (unsigned long long)(b.gfx_queued - a.gfx_queued), (unsigned long long)(b.gfx_boot - a.gfx_boot),
          (unsigned long long)(b.gfx_capped - a.gfx_capped), (unsigned long long)(b.deduped - a.deduped), b.depth);
    CHECK(atomic_load(&gd->idle_prewarm_inflight) == 2 && atomic_load(&gd->async_pso_inflight) == 0 &&
          gfxPsoStats(gd).async_pso_inflight == 0, "graphics idle items are silent (HUD 0)");
    gfxBgPsoIdleTick();
    usleep(20000);
    CHECK(idle_attempts(G0 + 2) == 0 && idle_attempts(G0 + 4) == 0, "no idle compile before frame 90");
    g0->v->Release(g0); g1->v->Release(g1); g1d->v->Release(g1d); g2->v->Release(g2); g3->v->Release(g3);
    gfxBgPsoStop(gd);
    gfxBgPsoIdleCsStats(&b);
    CHECK(b.depth == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0 && atomic_load(&gd->async_pso_inflight) == 0 &&
          atomic_load(&gd->idle_prewarm_underflow) == 0, "stop drops the graphics items (depth %u)", b.depth);
    gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
    env_destroy(&e);
  }
  // 2) After frame 90, with nobody waiting, two idle workers compile at once (never a third), and the overflow is fed in until every boot PSO is
  // built.
  {
    gfxBgPsoIdleCsStats(&a);
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env 2");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;
    comp_set_hold(ID0, 1); comp_set_hold(ID0 + 1, 1);
    ID3D12PipelineState *ps[N];
    for (int k = 0; k < N; k++) ps[k] = make_cs_pso(&e, ID0 + k);
    for (int k = 0; k < N; k++) CHECK(idle_handed(ps[k]), "handed again after stop forgot the keys (%d)", k);
    // The exit-teardown stop (gfxPsoIdleCsHalt): past frame 90 with nothing demanded, no queued idle item
    // starts while it holds; the items stay queued (pinned) until the test hook lifts it.
    gfxPsoIdleCsHalt();
    for (uint64_t f = 1; xnProf3dFrame() < 90; f++) xnProfNoteFrame(f, 100);
    gfxBgPsoIdleTick();
    usleep(30000);
    gfxBgPsoIdleCsStats(&b);
    for (int k = 0; k < N; k++) CHECK(idle_attempts(ID0 + k) == 0, "no idle compile while stopped (%d)", k);
    CHECK(b.depth == N, "stopped items stay queued (depth %u)", b.depth);
    gfxPsoIdleCsLog("test-stopped");
    XnFrameProf fp0; xnProfSnapshotFrame(&fp0);   // Start a fresh frame window for pso_ms
    uint64_t spec_ns0 = 0, spec_cnt0 = 0; xnProfSpecPsoTotals(&spec_ns0, &spec_cnt0);
    gfxBgPsoIdleCsConfigForTest(2);   // lifts the stop and wakes the workers (same 2-deep queue)
    CHECK(idle_wait(ID0, 0, 1, 5000) && idle_wait(ID0 + 1, 0, 1, 5000), "two idle workers run at once");
    usleep(30000);
    CHECK(idle_attempts(ID0 + 2) == 0, "no third idle worker while two are compiling");
    comp_set_hold(ID0, 0); comp_set_hold(ID0 + 1, 0);
    for (int k = 0; k < N; k++) {
      CHECK(idle_wait(ID0 + k, 1, 0, 5000), "boot CS %d warmed (parked ones re-fed)", k);
      CHECK(idle_attempts(ID0 + k) == 1, "one compile for boot CS %d", k);
    }
    for (int k = 0; k < 200 && atomic_load(&((GfxPso *)ps[N - 1])->lazy_pending); k++) usleep(1000);
    for (int k = 0; k < N; k++) CHECK(!atomic_load(&((GfxPso *)ps[k])->lazy_pending), "boot CS %d ready", k);
    for (int k = 0; k < 2000; k++) { gfxBgPsoIdleCsStats(&b); if (b.warmed - a.warmed == N && !b.depth) break; usleep(1000); }
    CHECK(b.warmed - a.warmed == N && b.refilled - a.refilled >= N - 2 && b.depth == 0,
          "warmed %llu refilled %llu depth %u", (unsigned long long)(b.warmed - a.warmed),
          (unsigned long long)(b.refilled - a.refilled), b.depth);
    // These compiles are speculative: none counts in the frame's pso_ms/pso_cnt, all in the spec totals, and the scope is the worker's own.
    XnFrameProf fp1; xnProfSnapshotFrame(&fp1);
    uint64_t spec_ns1 = 0, spec_cnt1 = 0; xnProfSpecPsoTotals(&spec_ns1, &spec_cnt1);
    CHECK(fp1.pso_cnt == 0 && fp1.pso_ns == 0, "idle prewarm compiles kept out of pso_ms (cnt %llu)",
          (unsigned long long)fp1.pso_cnt);
    CHECK(spec_cnt1 - spec_cnt0 >= N, "idle compiles counted as speculative (%llu)",
          (unsigned long long)(spec_cnt1 - spec_cnt0));
    CHECK(!xnProfSpecCompile(), "no speculative scope on a non-worker thread");
    gfxPsoIdleCsLog("test");
    gfxBgPsoIdleCsConfigForTest(0xffffffffu);
    for (int k = 0; k < N; k++) ps[k]->v->Release(ps[k]);
    gfxBgPsoStop(gd);
    CHECK(atomic_load(&gd->async_pso_inflight) == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0 &&
          atomic_load(&gd->idle_prewarm_underflow) == 0, "no job count left after stop");
    CHECK(atomic_load(&gd->idle_prewarm_completed) >= N, "idle completions in the idle bucket (%llu)",
          (unsigned long long)atomic_load(&gd->idle_prewarm_completed));
    env_destroy(&e);
  }

  // 3) After frame 90, mode 1: a graphics PSO declared now goes to the idle queue and is built without touching the overlay's count; with both idle
  // workers busy a draw that needs a queued one has it built at once by a live worker; one the guest has released is skipped; halt and stop drop the
  // rest.
  {
    enum { H0 = ID0 + 70 };   // shader ids 110..123 (< MAX_TEST_SHADERS)
    _Static_assert(H0 + 13 < MAX_TEST_SHADERS, "case 3 shader ids in range");
    comp_reset();   // every earlier compile has finished (case 2 drained); fresh per-id counters
    uint32_t base[14];   // process-wide attempt counters: compare deltas (other tests used these shader ids)
    for (int k = 0; k < 14; k++) base[k] = idle_attempts(H0 + k);
#define DA(k_) (idle_attempts(H0 + (k_)) - base[(k_)])
    gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
    gfxBgPsoIdleCsStats(&a);
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "env 3");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;
    CHECK(xnProf3dFrame() >= 90, "case 3 runs past 3D frame 90");
    // a) warmed silently.
    comp_set_hold(H0, 1);
    ID3D12PipelineState *g0 = make_gfx_pso_depth(&e, H0, H0 + 1, 3, 1, 1);
    // Counted under the queue lock at the hand-over. Not idle_handed(): an idle worker is free here, and it clears that
    // bit as soon as it takes the item, which can be before this thread looks.
    gfxBgPsoIdleCsStats(&b);
    CHECK(g0 && b.gfx_queued - a.gfx_queued == 1, "post-boot graphics PSO handed to the idle path");
    CHECK(idle_wait(H0, 0, 1, 5000), "an idle worker compiles it");
    CHECK(atomic_load(&gd->async_pso_inflight) == 0 && atomic_load(&gd->idle_prewarm_inflight) == 1,
          "silent while compiling (async %llu idle %llu)", (unsigned long long)atomic_load(&gd->async_pso_inflight),
          (unsigned long long)atomic_load(&gd->idle_prewarm_inflight));
    comp_set_hold(H0, 0);
    for (int k = 0; k < 5000 && (atomic_load(&((GfxPso *)g0)->lazy_pending) || atomic_load(&gd->idle_prewarm_inflight)); k++) usleep(1000);
    gfxBgPsoIdleCsStats(&b);
    CHECK(!atomic_load(&((GfxPso *)g0)->lazy_pending) && b.gfx_warmed - a.gfx_warmed == 1 &&
          b.gfx_queued - a.gfx_queued == 1 && b.gfx_boot == a.gfx_boot && DA(0) == 1,
          "warmed by the idle worker (gfx warmed %llu queued %llu)", (unsigned long long)(b.gfx_warmed - a.gfx_warmed),
          (unsigned long long)(b.gfx_queued - a.gfx_queued));
    // b) both idle workers held; a queued third is promoted by a live demand.
    comp_set_hold(H0 + 2, 1); comp_set_hold(H0 + 4, 1);
    ID3D12PipelineState *ga = make_gfx_pso_depth(&e, H0 + 2, H0 + 3, 3, 1, 1);
    ID3D12PipelineState *gb = make_gfx_pso_depth(&e, H0 + 4, H0 + 5, 3, 1, 1);
    CHECK(idle_wait(H0 + 2, 0, 1, 5000) && idle_wait(H0 + 4, 0, 1, 5000), "two idle workers busy");
    ID3D12PipelineState *gc = make_gfx_pso_depth(&e, H0 + 6, H0 + 7, 3, 1, 1);
    CHECK(gc && idle_handed(gc), "third handed (queued behind the busy idle workers)");
    usleep(20000);
    CHECK(DA(6) == 0, "no third idle worker");
    CHECK(gfxQueueLiveVariant(gd, (GfxPso *)gc, 0) == 1, "live promotion of a queued idle graphics PSO");
    for (int k = 0; k < 5000 && atomic_load(&((GfxPso *)gc)->lazy_pending); k++) usleep(1000);
    CHECK(!atomic_load(&((GfxPso *)gc)->lazy_pending) && DA(6) == 1,
          "the live worker compiled it while both idle workers were busy");
    for (int k = 0; k < 2000 && atomic_load(&gd->async_pso_inflight); k++) usleep(1000);
    CHECK(atomic_load(&gd->async_pso_inflight) == 0, "live job done, HUD back to 0");
    // c) a queued graphics PSO the guest released is skipped.
    ID3D12PipelineState *gr = make_gfx_pso_depth(&e, H0 + 8, H0 + 9, 3, 1, 1);
    CHECK(gr && idle_handed(gr), "to-be-released PSO handed");
    gr->v->Release(gr);
    gfxBgPsoIdleCsStats(&a);
    comp_set_hold(H0 + 2, 0); comp_set_hold(H0 + 4, 0);
    for (int k = 0; k < 5000; k++) { gfxBgPsoIdleCsStats(&b); if (!b.depth && !atomic_load(&gd->idle_prewarm_inflight)) break; usleep(1000); }
    CHECK(b.depth == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0, "idle queue drained");
    CHECK(b.gfx_released - a.gfx_released == 1 && DA(8) == 0,
          "released graphics PSO skipped (released %llu attempts %u)",
          (unsigned long long)(b.gfx_released - a.gfx_released), DA(8));
    CHECK(DA(6) == 1, "the promoted PSO is not compiled twice");
    // d) halt: a new item is queued but never starts; stop drops it.
    gfxPsoIdleCsHalt();
    ID3D12PipelineState *gh = make_gfx_pso_depth(&e, H0 + 10, H0 + 11, 3, 1, 1);
    CHECK(gh && idle_handed(gh), "handed while halted");
    usleep(30000);
    CHECK(DA(10) == 0, "no idle compile while halted");
    // Mode 0: nothing is handed over.
    gfxBgPsoGfxPrewarmConfigForTest(0, 0);
    gfxBgPsoIdleCsStats(&a);
    ID3D12PipelineState *g_off = make_gfx_pso_depth(&e, H0 + 12, H0 + 13, 3, 1, 1);
    gfxBgPsoIdleCsStats(&b);
    CHECK(g_off && !idle_handed(g_off) && b.gfx_queued == a.gfx_queued, "mode 0 hands nothing");
    gfxBgPsoGfxPrewarmConfigForTest(1, 0);
    g0->v->Release(g0); ga->v->Release(ga); gb->v->Release(gb); gc->v->Release(gc); gh->v->Release(gh); g_off->v->Release(g_off);
    gfxBgPsoStop(gd);
    gfxBgPsoIdleCsConfigForTest(0xffffffffu);   // lifts the halt for anything after
    CHECK(atomic_load(&gd->async_pso_inflight) == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0 &&
          atomic_load(&gd->idle_prewarm_underflow) == 0, "no job count left after stop");
#undef DA
    gfxPsoIdleCsLog("test-gfx");
    env_destroy(&e);
  }

  // 5) The kernel's level of memory pressure (1 normal, 2 warn, 4 critical) instead of free bytes.
  {
    GfxIdleCsStats pa, pb;
    gfxPsoIdleSetMemPressure(1);
    gfxBgPsoIdleCsStats(&pa);
    CHECK(!pa.mem_paused, "normal pressure is not paused");
    gfxPsoIdleSetMemPressure(2);
    gfxBgPsoIdleCsStats(&pb);
    CHECK(pb.mem_paused == 1 && pb.mem_pauses - pa.mem_pauses == 1, "warn pressure pauses (one 0->1 edge)");
    gfxPsoIdleSetMemPressure(4);
    gfxBgPsoIdleCsStats(&pb);
    CHECK(pb.mem_paused == 1 && pb.mem_pauses - pa.mem_pauses == 1, "critical stays paused, no second edge");
    gfxPsoIdleSetMemPressure(1);
    gfxBgPsoIdleCsStats(&pb);
    CHECK(!pb.mem_paused && pb.mem_pauses - pa.mem_pauses == 1, "normal pressure resumes");
  }

  printf("PASS test_r85_idle_cs_prewarm\n");
}

// Draws left out instead of waited for (live_budget_ms, live_class_vodka), the count of waits, and the index of sibling pipelines with its hand-over
// to the idle queue. Runs after test_r85_idle_cs_prewarm: frame >= 90.
typedef struct {
  Env e;
  GfxDevice *gd;
  ID3D12CommandQueue *q;
  ID3D12Resource *rt;
  ID3D12DescriptorHeap *dh;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
} R863Ctx;
extern uint32_t g_xn_unready_wait;
static int r863_init(R863Ctx *x, int budget_ms, int vodka, int live) {   // budget_ms -1, vodka 0: as in the game
  memset(x, 0, sizeof *x);
  int ok = env_init(&x->e, EXEC_CHECK_FATAL);
  if (!ok) return 0;
  x->gd = (GfxDevice *)x->e.dev;
  if (budget_ms >= 0) x->gd->live_budget_ms = budget_ms;
  x->gd->live_class_vodka = vodka;
  if (live) x->gd->cfg.async_pso = x->gd->live_pso_budget = 1;
  x->q = make_queue(&x->e, D3D12_COMMAND_LIST_TYPE_DIRECT);
  x->rt = make_tex2d_format(&x->e, 0, 26);
  D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
  void *heap = NULL;
  if (!x->q || !x->rt || x->e.dev->v->CreateDescriptorHeap(x->e.dev, &hd, &IID_ID3D12DescriptorHeap, &heap) != S_OK) return 0;
  x->dh = heap;
  x->dh->v->GetCPUDescriptorHandleForHeapStart(x->dh, &x->rtv);
  x->e.dev->v->CreateRenderTargetView(x->e.dev, x->rt, NULL, x->rtv);
  return 1;
}
static void r863_destroy(R863Ctx *x) {
  if (x->dh) x->dh->v->Release(x->dh);
  if (x->rt) x->rt->v->Release(x->rt);
  if (x->q) x->q->v->Release(x->q);
  env_destroy(&x->e);
}
static uint64_t r863_draws(void) {
  pthread_mutex_lock(&g_edev->mu);
  uint64_t n = g_edev->draws_executed;
  pthread_mutex_unlock(&g_edev->mu);
  return n;
}
static ID3D12PipelineState *make_w12a_pso(Env *e, uint32_t vs_id, uint32_t ps_id, UINT dsv_fmt,
                                          int depth_en, int depth_wr, UINT nrt, UINT rtv_fmt, UINT write_mask);
// Record one draw with `pso` into a fresh list and submit it (ExecuteCommandLists on this thread); returns the ns spent.
static uint64_t r863_submit_draw(R863Ctx *x, ID3D12PipelineState *pso) {
  void *ap = NULL, *lp = NULL;
  if (x->e.dev->v->CreateCommandAllocator(x->e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &ap) != S_OK ||
      x->e.dev->v->CreateCommandList(x->e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
                                     &IID_ID3D12GraphicsCommandList6, &lp) != S_OK) { CHECK(0, "list"); return 0; }
  ID3D12CommandAllocator *a = ap;
  ID3D12GraphicsCommandList6 *cl = lp;
  D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
  D3D12_RECT sc = {0, 0, 64, 64};
  cl->v->RSSetViewports(cl, 1, &vp);
  cl->v->RSSetScissorRects(cl, 1, &sc);
  cl->v->OMSetRenderTargets(cl, 1, &x->rtv, 0, NULL);
  cl->v->IASetPrimitiveTopology(cl, 4);
  cl->v->SetGraphicsRootSignature(cl, x->e.rs);
  cl->v->SetPipelineState(cl, pso);
  cl->v->DrawInstanced(cl, 3, 1, 0, 0);
  CHECK(cl->v->Close(cl) == S_OK, "close");
  SubmitArgs sa = {.q = x->q, .cl = cl};
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  submit_thread_fn(&sa);
  uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  execDrain(x->e.exec);
  cl->v->Release(cl); a->v->Release(a);
  return dt;
}
typedef struct { uint32_t id; unsigned ms; } R863Release;
static void *r863_release_after(void *arg) {
  R863Release *r = arg;
  usleep(r->ms * 1000u);
  comp_set_hold(r->id, 0);
  return NULL;
}
static void r863_wait_ready(GfxPso *p) {
  for (int k = 0; k < 5000 && !gfxVariantReady(p, 0); k++) usleep(1000);
  for (int k = 0; k < 5000 && atomic_load(&p->lazy->utility_pending); k++) usleep(1000);
}
static int r863_file_has(const char *path, uint64_t key) {
  size_t len = 0;
  char *b = f5_read_all(path, &len);
  char want[18];
  snprintf(want, sizeof want, "%016llx\n", (unsigned long long)key);
  int hit = b && memmem(b, len, want, 17) != NULL;
  free(b);
  return hit;
}
static unsigned r863_lines(const char *path) {
  size_t len = 0;
  char *b = f5_read_all(path, &len);
  unsigned n = 0;
  for (size_t i = 0; b && i < len; i++) n += b[i] == '\n';
  free(b);
  return n;
}
// Default: a draw whose pipeline is still building is waited for and drawn, never left out. Rectangle forms made ahead: a pipeline's rectangle-list
// form is made together with it when the game draws its vertex shader as a rectangle list. a) the idle builder makes a pipeline ahead -> it makes the
// rectangle form in the same go, and a later rectangle draw finds it ready; b) a pipeline whose vertex shader was never drawn as a rectangle list
// gets none; c) a draw first uses the triangle form of a ready pipeline -> the rectangle form goes to the idle builder; d) one that fails ahead
// leaves nothing behind: the real draw builds it again, and succeeds; e) the vertex shader of a rectangle form that a draw asked for is learnt: its
// other pipelines get the form ahead. Runs after test_r85_idle_cs_prewarm: the idle workers need the frame counter past 90.
static int rect_wait_done(ID3D12PipelineState *p, int ms) {
  for (int k = 0; k < ms; k++) {
    if (atomic_load(&((GfxPso *)p)->rect_done)) return 1;
    usleep(1000);
  }
  return 0;
}
static int rect_wait_base(ID3D12PipelineState *p, int ms) {
  for (int k = 0; k < ms; k++) {
    if (!atomic_load(&((GfxPso *)p)->lazy_pending)) return 1;
    usleep(1000);
  }
  return 0;
}
static uint64_t rect_vs_hash(uint32_t vs_id) {   // the hash the engine keeps for this vertex shader (guest_hash[0])
  size_t n = 0;
  uint8_t *b = make_fssm_shader(vs_id, SHADER_STAGE_VERTEX, &n);
  uint64_t h = b ? gfxHash(b, n) : 0;
  free(b);
  return h;
}
static void test_rect_form_made_ahead(void) {
  unsigned f0 = g_fails;
  // Plain mock shaders: the ids other tests of this file use for ordinary vertex / pixel shaders (many other ids stand
  // for special instructions in make_fssm_shader). env_init resets the mock compiler, so reuse is safe.
  enum { VA = 75, PA = 76, VB = 77, PB = 78, VC = 79, PC = 80, VD = 62, PD = 63, VE = 70, PE = 71, PE2 = 104 };
  Env e;
  CHECK(env_init(&e, EXEC_CHECK_FATAL), "rect ahead: env");
  GfxDevice *gd = (GfxDevice *)e.dev;
  gd->cfg.async_pso = gd->live_pso_budget = 1;
  for (uint64_t f = 1; xnProf3dFrame() < 90; f++) xnProfNoteFrame(f, 100);
  gfxBgPsoIdleCsConfigForTest(0xffffffffu);
  gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
  GfxRectAlsoStats s0, s1;
  gfxPsoRectAlsoStats(&s0);

  // a) the vertex shader is known as rectangle-drawn before the pipeline is announced
  gfxPsoRectVsNoteForTest(rect_vs_hash(VA));
  ID3D12PipelineState *pa = make_gfx_pso(&e, VA, PA);
  CHECK(pa != NULL, "rect ahead a: pso");
  // No shader pack in this test: desc.guest_hash stays 0 and the engine hashes the stored vertex shader itself.
  CHECK(((GfxPso *)pa)->lazy && ((GfxPso *)pa)->lazy->blob[0] &&
        gfxHash(((GfxPso *)pa)->lazy->blob[0], ((GfxPso *)pa)->lazy->blob_len[0]) == rect_vs_hash(VA),
        "rect ahead a: the test's hash is the engine's");
  gfxBgPsoIdleTick();
  CHECK(rect_wait_base(pa, 5000), "rect ahead a: the idle builder made the pipeline");
  CHECK(rect_wait_done(pa, 5000), "rect ahead a: and its rectangle form in the same go");
  ExecHandle a_rect = ((GfxPso *)pa)->h_rect;
  CHECK(a_rect != 0 && a_rect != ((GfxPso *)pa)->h, "rect ahead a: a pipeline of its own (rect %u, triangles %u)", a_rect, ((GfxPso *)pa)->h);
  uint32_t a_att = idle_attempts(VA);
  CHECK(gfxPsoHandle(gd, (GfxPso *)pa, 1, "rect_a") == a_rect, "rect ahead a: a rectangle draw gets the form made ahead");
  CHECK(idle_attempts(VA) == a_att, "rect ahead a: without a further compile (%u -> %u)", a_att, idle_attempts(VA));

  // b) a vertex shader never drawn as a rectangle list
  ID3D12PipelineState *pb = make_gfx_pso(&e, VB, PB);
  CHECK(pb != NULL && rect_wait_base(pb, 5000), "rect ahead b: the pipeline is made ahead");
  usleep(50000);
  CHECK(!atomic_load(&((GfxPso *)pb)->rect_done), "rect ahead b: no rectangle form for a vertex shader the game never draws that way");

  // c) first use of the triangle form by a draw
  ID3D12PipelineState *pc = make_gfx_pso(&e, VC, PC);
  CHECK(pc != NULL && rect_wait_base(pc, 5000), "rect ahead c: the pipeline is made ahead");
  usleep(20000);
  CHECK(!atomic_load(&((GfxPso *)pc)->rect_done), "rect ahead c: no rectangle form yet");
  gfxPsoRectVsNoteForTest(rect_vs_hash(VC));
  GfxRectAlsoStats c0, c1;
  gfxPsoRectAlsoStats(&c0);
  gfxPsoNoteFirstUseDeferred(gd, (GfxPso *)pc, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), NULL);
  gfxBgPsoIdleTick();
  CHECK(rect_wait_done(pc, 5000), "rect ahead c: the first triangle draw hands the rectangle form to the idle builder");
  gfxPsoRectAlsoStats(&c1);
  CHECK(c1.queued - c0.queued == 1, "rect ahead c: handed over once (%llu)", (unsigned long long)(c1.queued - c0.queued));
  CHECK(((GfxPso *)pc)->h_rect != 0, "rect ahead c: built");

  // d) a failure ahead leaves nothing behind
  ID3D12PipelineState *pd = make_gfx_pso(&e, VD, PD);
  CHECK(pd != NULL && rect_wait_base(pd, 5000), "rect ahead d: the pipeline is made ahead");
  comp_set_fail(VD, 1);
  gfxPsoRectVsNoteForTest(rect_vs_hash(VD));
  GfxRectAlsoStats d0, d1;
  gfxPsoRectAlsoStats(&d0);
  CHECK(gfxPsoTryPrewarmRect(gd, (GfxPso *)pd) == -1, "rect ahead d: the build ahead fails");
  gfxPsoRectAlsoStats(&d1);
  CHECK(d1.failed - d0.failed == 1 && !atomic_load(&((GfxPso *)pd)->rect_done) && ((GfxPso *)pd)->h_rect == 0,
        "rect ahead d: and leaves nothing behind (done %d)", atomic_load(&((GfxPso *)pd)->rect_done));
  comp_set_fail(VD, 0);
  CHECK(gfxPsoHandle(gd, (GfxPso *)pd, 1, "rect_d") != 0 && atomic_load(&((GfxPso *)pd)->rect_done),
        "rect ahead d: the real rectangle draw builds it");

  // e) a rectangle draw teaches the vertex shader
  ID3D12PipelineState *pe = make_gfx_pso(&e, VE, PE);
  CHECK(pe != NULL && rect_wait_base(pe, 5000), "rect ahead e: the first pipeline is made ahead");
  CHECK(!gfxPsoRectLikely((GfxPso *)pe), "rect ahead e: its vertex shader is not known yet");
  CHECK(gfxPsoHandle(gd, (GfxPso *)pe, 1, "rect_e") != 0, "rect ahead e: a rectangle draw builds the form");
  ID3D12PipelineState *pe2 = make_gfx_pso(&e, VE, PE2);
  gfxBgPsoIdleTick();
  CHECK(pe2 != NULL && rect_wait_base(pe2, 5000) && rect_wait_done(pe2, 5000),
        "rect ahead e: another pipeline with that vertex shader gets its rectangle form ahead");

  gfxPsoRectAlsoStats(&s1);
  CHECK(s1.built - s0.built >= 3 && s1.failed - s0.failed == 1 && s1.known_vs >= 4,
        "rect ahead: built %llu failed %llu vertex shaders %u", (unsigned long long)(s1.built - s0.built),
        (unsigned long long)(s1.failed - s0.failed), s1.known_vs);
  gfxPsoRectLog("test");
  pa->v->Release(pa); pb->v->Release(pb); pc->v->Release(pc); pd->v->Release(pd); pe->v->Release(pe); pe2->v->Release(pe2);
  gfxBgPsoStop(gd);
  CHECK(atomic_load(&gd->async_pso_inflight) == 0 && atomic_load(&gd->idle_prewarm_inflight) == 0,
        "rect ahead: no job count left after stop");
  env_destroy(&e);
  if (g_fails == f0) printf("PASS test_rect_form_made_ahead\n");
}

static void test_no_skipped_draws(void) {
  CHECK(xnProf3dFrame() >= 90, "no skipped draws: runs in world");
  gfxBgPsoGfxPrewarmConfigForTest(0, 0);
  for (int old_way = 0; old_way < 2; old_way++) {
    R863Ctx x;
    if (old_way) setenv("XNATIVE_SKIP_UNREADY_DRAWS", "1", 1); else unsetenv("XNATIVE_SKIP_UNREADY_DRAWS");
    CHECK(r863_init(&x, -1, 0, 1), "no skipped draws env");
    setenv("XNATIVE_SKIP_UNREADY_DRAWS", "1", 1);
    CHECK(x.gd->skip_unready_draws == old_way, "switch read (%d)", old_way);
    comp_set_hold(3, 1);
    ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 3, 4, 3, 0, 0, 26);
    CHECK(cold && ((GfxPso *)cold)->live_raster, "cold PSO is one the old way may leave out");
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t d0 = r863_draws();
    R863Release rel = {3, 60};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r863_release_after, &rel) == 0, "release thread");
    uint64_t spent = r863_submit_draw(&x, cold);
    uint64_t ran = r863_draws() - d0, skipped = gfxDropCounts(x.gd).live_budget_skipped - c0.live_budget_skipped;
    pthread_join(th, NULL);
    if (old_way) CHECK(ran == 0 && skipped == 1, "old way: draw left out (ran %llu skipped %llu)", (unsigned long long)ran, (unsigned long long)skipped);
    else CHECK(ran == 1 && skipped == 0 && spent >= 20000000ull, "default: waited %llu ns, ran %llu skipped %llu",
               (unsigned long long)spent, (unsigned long long)ran, (unsigned long long)skipped);
    r863_wait_ready((GfxPso *)cold);
    cold->v->Release(cold);
    r863_destroy(&x);
  }
}
// Visibility queries: draws between Begin and End carry their slot and no other draw does, a query may span two passes,
// the resolve comes after the draws with a barrier behind it, and two heaps never share a slot.
static void test_visibility_queries(void) {
  gfxBgPsoGfxPrewarmConfigForTest(0, 0);
  extern uint32_t g_xn_queries_told;
  for (int told = 0; told < 2; told++) {              // 1: QUERIES_TOLD, nothing is counted and every answer is "visible"
    const int on = !told;
    R863Ctx x;
    g_xn_queries_told = (uint32_t)told;
    int ok = r863_init(&x, -1, 0, 0);
    CHECK(ok, "queries env (%d)", on);
    if (!ok) { g_xn_queries_told = 0; return; }
    ID3D12PipelineState *pso = make_gfx_pso_format(&x.e, 3, 4, 3, 0, 0, 26);
    uint32_t hd0[3] = {0, 4, 0}, hd1[3] = {0, 8, 0}, hdt[3] = {1, 8, 0}, hdbig[3] = {0, 20000, 0};
    void *h0 = NULL, *h1 = NULL, *ht = NULL, *hbig = NULL, *buf = NULL, *ap = NULL, *lp = NULL;
    ID3D12Device *dv = (ID3D12Device *)x.e.dev;
    CHECK(dv->v->CreateQueryHeap(dv, (void *)hd0, &IID_IUnknown, &h0) == S_OK && h0, "occlusion heap");
    CHECK(dv->v->CreateQueryHeap(dv, (void *)hd1, &IID_IUnknown, &h1) == S_OK && h1, "second occlusion heap");
    CHECK(dv->v->CreateQueryHeap(dv, (void *)hdt, &IID_IUnknown, &ht) == S_OK && ht, "timestamp heap exists");
    CHECK(((GfxQueryHeap *)h1)->base >= ((GfxQueryHeap *)h0)->base + 4 && ((GfxQueryHeap *)ht)->slots == 0, "heaps do not share slots");
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1, .DepthOrArraySize = 1,
                              .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1 /* row major */};
    CHECK(dv->v->CreateCommittedResource(dv, &hp, 0, &rd, 0, NULL, &IID_ID3D12Resource, &buf) == S_OK, "result buffer");
    CHECK(dv->v->CreateCommandAllocator(dv, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &ap) == S_OK &&
          dv->v->CreateCommandList(dv, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL, &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "list");
    ID3D12GraphicsCommandList6 *cl = lp;
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl->v->RSSetViewports(cl, 1, &vp);
    cl->v->RSSetScissorRects(cl, 1, &sc);
    cl->v->OMSetRenderTargets(cl, 1, &x.rtv, 0, NULL);
    cl->v->IASetPrimitiveTopology(cl, 4);
    cl->v->SetGraphicsRootSignature(cl, x.e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);            // before any query
    cl->v->BeginQuery(cl, h1, 0, 2);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->OMSetRenderTargets(cl, 1, &x.rtv, 0, NULL);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->EndQuery(cl, h1, 0, 2);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);            // after it
    cl->v->BeginQuery(cl, h1, 0, 3);                 // draws nothing
    cl->v->EndQuery(cl, h1, 0, 3);
    cl->v->BeginQuery(cl, h1, 0, 99);                // out of range: refused, not carried over
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->EndQuery(cl, h1, 0, 99);
    cl->v->BeginQuery(cl, h1, 0, 4);                 // as the game does it: one query around the others
    for (uint32_t k = 5; k < 7; k++) {
      cl->v->BeginQuery(cl, h1, 0, k);
      cl->v->DrawInstanced(cl, 3, 1, 0, 0);
      cl->v->EndQuery(cl, h1, 0, k);
    }
    cl->v->EndQuery(cl, h1, 0, 4);
    cl->v->BeginQuery(cl, h0, 0, 0);                 // not numbered right after the outer one: reported, not miscounted in silence
    cl->v->BeginQuery(cl, h0, 0, 2);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->EndQuery(cl, h0, 0, 2);
    cl->v->ResolveQueryData(cl, h1, 0, 2, 2, buf, 256);
    cl->v->ResolveQueryData(cl, h1, 1, 2, 1, buf, 512);
    cl->v->ResolveQueryData(cl, h1, 0, 4, 3, buf, 1024);
    cl->v->BeginQuery(cl, h1, 0, 2);                 // the slot again after its answer was read, and that answer read twice
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->EndQuery(cl, h1, 0, 2);
    cl->v->ResolveQueryData(cl, h1, 0, 2, 1, buf, 1280);
    cl->v->ResolveQueryData(cl, h1, 0, 2, 1, buf, 1288);
    CHECK(cl->v->Close(cl) == S_OK, "query list closes");
    if (told) {
      uint64_t got[162], bad = 0; const uint64_t va = ((ID3D12Resource *)buf)->v->GetGPUVirtualAddress(buf);
      CHECK(memHostRead(x.e.mem, va, got, sizeof got, &bad), "answers can be read");
      CHECK(got[32] == 1000000u && got[33] == 1000000u && got[34] == 0 && got[64] == 1 && got[65] == 0 && got[128] == 1000000u && got[130] == 1000000u && got[131] == 0 && got[160] == 1000000u && got[161] == 1000000u,
            "told: every asked answer is \"visible\" and nothing beside it is written (%llu %llu)", (unsigned long long)got[32], (unsigned long long)got[64]);
    }
    char tr[256] = "";
    pthread_mutex_lock(&g_edev->mu); g_edev->qtrace = tr; pthread_mutex_unlock(&g_edev->mu);
    SubmitArgs sa = {.q = x.q, .cl = cl};
    submit_thread_fn(&sa);
    execDrain(x.e.exec);
    pthread_mutex_lock(&g_edev->mu); g_edev->qtrace = NULL; pthread_mutex_unlock(&g_edev->mu);
    uint32_t b = ((GfxQueryHeap *)h1)->base;
    char draws[32] = "", want[32], res[64], rb[64], ri[64];
    for (const char *p = tr; *p; p++) {
      if (strchr("BRZ", *p)) { while (p[1] && !strchr("PBRZ", p[1])) p++; continue; }
      if (*p != 'P' && strlen(draws) < 31) draws[strlen(draws)] = *p;
    }
    snprintf(want, sizeof want, on ? "0%u%u00%u%u%u%u" : "000000000", b + 3, b + 3, b + 6, b + 7, ((GfxQueryHeap *)h0)->base + 3, b + 3);
    snprintf(res, sizeof res, "R%u+2Bc", b + 2);
    snprintf(rb, sizeof rb, "R%u+1bBc", b + 2);
    snprintf(ri, sizeof ri, "R%u+3i2Bc", b + 4);
    const char *r1 = strstr(tr, res), *r2 = strstr(tr, rb), *lastp = r1;
    while (lastp && lastp > tr && *lastp != 'P') lastp--;
    CHECK(!strcmp(draws, want), "draw slots: got %s want %s (%s)", draws, want, tr);
    if (on) CHECK(r1 && r2 && lastp && r1 > lastp && r2 > r1, "resolves after the draws, a barrier behind each (%s)", tr);
    else CHECK(!strchr(tr, 'R') && !strchr(tr, 'Z'), "told: nothing zeroed or resolved (%s)", tr);
    if (on) {   // the slots start from zero: one zeroing for neighbours, before their draws, and a new one after a read
      char z1[32], z2[64];
      snprintf(z1, sizeof z1, "Z%u+5Bc", b + 2);
      snprintf(z2, sizeof z2, "Z%u+1BcP%uR%u+1BcR%u+1Bc", b + 2, b + 3, b + 2, b + 2);
      const char *p1 = strstr(tr, z1), *p2 = strstr(tr, z2);
      char first[8]; snprintf(first, sizeof first, "P%u", b + 3);
      CHECK(p1 && strstr(tr, first) > p1, "five neighbouring slots zeroed at once, before the first counted draw (%s)", tr);
      CHECK(p2 && p2 > r2, "a slot used again after its read is zeroed again, and can be read twice (%s)", tr);
    }
    if (on) CHECK(strstr(tr, ri), "the outer query also gets the two counts inside it (%s)", tr);
    uint64_t asked = atomic_load(&x.gd->query_asked), done = atomic_load(&x.gd->query_done);
    CHECK(asked == 8u && done == 8u, "results asked %llu recorded %llu", (unsigned long long)asked, (unsigned long long)done);
    CHECK(atomic_load(&x.gd->query_bad) == (on ? 3u : 0u) && atomic_load(&x.gd->query_ended) == (on ? 7u : 0u) &&
          atomic_load(&x.gd->query_empty) == (on ? 1u : 0u) && atomic_load(&x.gd->query_resolves) == (on ? 5u : 0u),
          "query counters: bad %llu", (unsigned long long)atomic_load(&x.gd->query_bad));
    CHECK(dv->v->CreateQueryHeap(dv, (void *)hdbig, &IID_IUnknown, &hbig) != S_OK && !hbig, "too many slots is refused");
    cl->v->Release(cl); ((IUnknown *)ap)->v->Release(ap); ((IUnknown *)buf)->v->Release(buf);
    ((IUnknown *)h0)->v->Release(h0); ((IUnknown *)h1)->v->Release(h1); ((IUnknown *)ht)->v->Release(ht);
    pso->v->Release(pso);
    r863_destroy(&x);
  }
  g_xn_queries_told = 0;
}
static void test_pso(void) {
  CHECK(xnProf3dFrame() >= 90, "runs in world (3D frame %llu)", (unsigned long long)xnProf3dFrame());
  uint64_t frame = xnProf3dFrame();
  gfxBgPsoGfxPrewarmConfigForTest(0, 0);   // keeps the prewarm after frame 90 from compiling test PSOs
  // (a): the default budget in the world means no wait: the variant is queued with live priority and the draw left out; once compiled the same draw
  // runs.
  {
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "P1 default env");
    CHECK(x.gd->live_budget_ms == -1 && !x.gd->live_class_vodka, "P1 defaults (-1, default class)");
    comp_set_hold(3, 1);
    ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 3, 4, 3, 0, 0, 26);
    CHECK(cold && ((GfxPso *)cold)->live_raster, "P1 default class: a no-depth colour PSO is live");
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t d0 = r863_draws();
    uint64_t spent = r863_submit_draw(&x, cold);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    comp_wait_started(3);   // the live job was queued and runs although nothing waited for it
    CHECK(spent < 20000000ull && c1.live_budget_wait_ns == c0.live_budget_wait_ns,
          "P1 no live wait in world (%llu ns)", (unsigned long long)spent);
    CHECK(c1.live_wait_skipped == c0.live_wait_skipped + 1 && c1.live_wait_cnt == c0.live_wait_cnt,
          "P1 wait skipped, not run");
    CHECK(c1.live_budget_skipped == c0.live_budget_skipped + 1 && c1.live_nodepth_skipped == c0.live_nodepth_skipped + 1 &&
          c1.live_depthonly_skipped == c0.live_depthonly_skipped && r863_draws() == d0, "P1 cold draw omitted (no-depth class)");
    comp_set_hold(3, 0);
    r863_wait_ready((GfxPso *)cold);
    d0 = r863_draws();
    (void)r863_submit_draw(&x, cold);
    CHECK(r863_draws() == d0 + 1 && gfxDropCounts(x.gd).live_budget_skipped == c1.live_budget_skipped, "P1 compiled draw runs");
    // Classes under the default: depth-only casters and DSV-less UAV scene PS stay live / strict as before.
    ID3D12PipelineState *donly = make_gfx_pso_format(&x.e, 5, 0, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *uav = make_gfx_pso_format(&x.e, 5, 123, 3, TEST_DSV, 0, 26);
    CHECK(donly && ((GfxPso *)donly)->live_raster && uav && ((GfxPso *)uav)->live_raster_uav, "P1 default class unchanged");
    donly->v->Release(donly); uav->v->Release(uav); cold->v->Release(cold);
    r863_destroy(&x);
  }
  // kept_draws, on unless it is 0: colour without a depth test is never live, so its draw is waited for and not
  // left out; depth-only casters and depth-tested scene pixels stay live. The rest of this file runs with 0 (g_kept_draws).
  for (int level = 0; level < 3; level++) {
    const int on = level > 0;
    R863Ctx x;
    g_kept_draws = level;
    CHECK(r863_init(&x, -1, 0, 1), "kept draws env");
    g_kept_draws = 0;
    ID3D12PipelineState *flat = make_gfx_pso_format(&x.e, 3, 4, 3, 0, 0, 26);
    ID3D12PipelineState *donly = make_gfx_pso_format(&x.e, 5, 0, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *uav = make_gfx_pso_format(&x.e, 5, 123, 3, TEST_DSV, 0, 26);
    CHECK(flat && ((GfxPso *)flat)->live_raster == !on && (!on || !((GfxPso *)flat)->async_eligible), "kept draws %d: colour without a depth test", on);
    CHECK(donly && ((GfxPso *)donly)->live_raster && uav && ((GfxPso *)uav)->live_raster_uav, "kept draws %d: the others stay live", on);
    if (on) {   // a slow compile: submission waits for it and the draw runs
      R863Release rel = {3, 30};
      pthread_t th;
      comp_set_hold(3, 1);
      ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 3, 4, 3, 0, 0, 28);
      CHECK(cold != NULL, "kept draws: cold pipeline");
      CHECK(pthread_create(&th, NULL, r863_release_after, &rel) == 0, "kept draws release thread");
      GfxDropCounts c0 = gfxDropCounts(x.gd);
      uint64_t d0 = r863_draws();
      (void)r863_submit_draw(&x, cold);
      pthread_join(th, NULL);
      CHECK(r863_draws() == d0 + 1 && gfxDropCounts(x.gd).live_budget_skipped == c0.live_budget_skipped, "kept draws: waited for, drawn, not left out");
      cold->v->Release(cold);
    }
    ID3D12PipelineState *shadow = make_w12a_pso(&x.e, 5, 0, 55u, 1, 1, 0u, 0u, 0u);
    CHECK(shadow && ((GfxPso *)shadow)->nrt == 0 && ((GfxPso *)shadow)->live_raster == (level < 2), "kept draws %d: a shadow map", level);
    shadow->v->Release(shadow);
    flat->v->Release(flat); donly->v->Release(donly); uav->v->Release(uav);
    r863_destroy(&x);
  }
  // (b): live_budget_ms 48 waits up to that long (live_wait_cnt / max); a variant that is ready before ends the wait early (live_wait_ready) and the
  // draw runs.
  {
    R863Ctx x;
    CHECK(r863_init(&x, 48, 0, 1), "P1 48 ms env");
    xnProfNoteFrame(++frame, 100);
    comp_set_hold(6, 1);
    ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 6, 4, 3, 0, 0, 26);
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t spent = r863_submit_draw(&x, cold);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(spent >= 47000000ull && c1.live_wait_cnt == c0.live_wait_cnt + 1 && c1.live_wait_ready == c0.live_wait_ready &&
          c1.live_wait_max_ns >= 47000000ull && c1.live_wait_skipped == c0.live_wait_skipped,
          "P1 =48: waited the cap (%llu ns) then skipped", (unsigned long long)spent);
    comp_set_hold(6, 0);
    r863_wait_ready((GfxPso *)cold);
    xnProfNoteFrame(++frame, 100);
    comp_set_hold(8, 1);
    ID3D12PipelineState *cold2 = make_gfx_pso_format(&x.e, 8, 4, 3, 0, 0, 26);
    R863Release rel = {8, 10};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r863_release_after, &rel) == 0, "P1 release thread");
    uint64_t d0 = r863_draws();
    spent = r863_submit_draw(&x, cold2);
    pthread_join(th, NULL);
    GfxDropCounts c2 = gfxDropCounts(x.gd);
    CHECK(c2.live_wait_cnt == c1.live_wait_cnt + 1 && c2.live_wait_ready == c1.live_wait_ready + 1 && spent < 45000000ull &&
          r863_draws() == d0 + 1 && c2.live_budget_skipped == c1.live_budget_skipped,
          "P1 =48: ready inside the cap -> live_wait_ready, draw runs (%llu ns)", (unsigned long long)spent);
    cold2->v->Release(cold2); cold->v->Release(cold);
    r863_destroy(&x);
  }
  // g_xn_unready_wait: the first picture waits for a pipeline, and only once for one that does not come in time.
  {
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "unready wait env");
    x.gd->skip_unready_draws = 1; g_xn_unready_wait = 30;
    xnProfNoteFrame(++frame, 100);
    comp_set_hold(8, 1);
    ID3D12PipelineState *soon = make_gfx_pso_format(&x.e, 8, 4, 3, 0, 0, 26);
    R863Release rel = {8, 10};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r863_release_after, &rel) == 0, "unready wait release thread");
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t d0 = r863_draws(), spent = r863_submit_draw(&x, soon);
    pthread_join(th, NULL);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(r863_draws() == d0 + 1 && c1.live_budget_skipped == c0.live_budget_skipped && spent < 29000000ull,
          "unready wait: ready in time, the draw is there (%llu ns)", (unsigned long long)spent);
    comp_set_hold(6, 1);
    ID3D12PipelineState *never = make_gfx_pso_format(&x.e, 6, 4, 3, 0, 0, 26);
    xnProfNoteFrame(++frame, 100);
    spent = r863_submit_draw(&x, never);
    CHECK(spent >= 29000000ull && spent < 60000000ull && ((GfxPso *)never)->live_gave_up, "unready wait: not ready, waited %llu ns", (unsigned long long)spent);
    xnProfNoteFrame(++frame, 100);
    spent = r863_submit_draw(&x, never);
    GfxDropCounts c2 = gfxDropCounts(x.gd);
    CHECK(spent < 10000000ull && c2.live_budget_skipped == c1.live_budget_skipped + 2, "unready wait: the next picture does not wait (%llu ns)", (unsigned long long)spent);
    comp_set_hold(6, 0);
    r863_wait_ready((GfxPso *)never);
    g_xn_unready_wait = 0;
    soon->v->Release(soon); never->v->Release(never);
    r863_destroy(&x);
  }
  // XNATIVE_MISSED_LIST: a draw left out puts its shader pair into the file; the next session loads that pair when it is announced.
  {
    extern void gfxMissedResetForTest(void);
    extern uint32_t gfxMissedHandedForTest(void);
    char path[] = XN_TEST_TMP "/xn_missed_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0, "missed list file");
    close(fd);
    setenv("XNATIVE_MISSED_LIST", path, 1);
    gfxMissedResetForTest();
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "missed list env");
    x.gd->skip_unready_draws = 1;
    xnProfNoteFrame(++frame, 100);
    comp_set_hold(8, 1);
    ID3D12PipelineState *a = make_gfx_pso_format(&x.e, 8, 4, 3, 0, 0, 26);
    CHECK(gfxMissedHandedForTest() == 0, "missed list: an empty list hands nothing over");
    r863_submit_draw(&x, a);
    r863_submit_draw(&x, a);
    comp_set_hold(8, 0);
    r863_wait_ready((GfxPso *)a);
    unsigned long long v = 0, p = 0; char more[8] = "";
    FILE *mf = fopen(path, "r");
    const int got = mf ? fscanf(mf, "%16llx %16llx %7s", &v, &p, more) : 0;
    if (mf) fclose(mf);
    const uint64_t *h = ((GfxPso *)a)->lazy->desc.guest_hash;
    CHECK(got == 2 && v == h[0] && p == h[1], "missed list: the pair is in the file once (%d fields)", got);
    gfxMissedResetForTest();
    ID3D12PipelineState *b = make_gfx_pso_format(&x.e, 8, 4, 3, 0, 0, 24), *c = make_gfx_pso_format(&x.e, 5, 4, 3, 0, 0, 26);
    CHECK(gfxMissedHandedForTest() == 1, "missed list: the listed pair is handed over, another is not (%u)", gfxMissedHandedForTest());
    r863_wait_ready((GfxPso *)b);
    // " g": the general form is made as well, right after the normal one, however long that one takes, and without any draw.
    mf = fopen(path, "w");
    if (mf) { fprintf(mf, "%016llx %016llx g\n", v, p); fclose(mf); }
    gfxMissedResetForTest();
    atomic_store(&mock_fallback_base, 0);
    comp_set_msc_abi(8, 1);   // only a pipeline with a bind table has a general form
    comp_set_hold(8, 1);
    ID3D12PipelineState *g = make_gfx_pso_format(&x.e, 8, 4, 3, 0, 0, 28);
    usleep(30000);
    comp_set_hold(8, 0);
    r863_wait_ready((GfxPso *)g);
    for (int i = 0; i < 2000 && !atomic_load(&mock_fallback_base); i++) usleep(1000);
    CHECK(((GfxPso *)g)->h && atomic_load(&mock_fallback_base) == ((GfxPso *)g)->h, "missed list: the general form follows the normal one (%u, %u)", atomic_load(&mock_fallback_base), ((GfxPso *)g)->h);
    while (atomic_load(&((GfxPso *)g)->lazy->utility_pending)) sched_yield();
    g->v->Release(g);
    comp_set_msc_abi(8, 0);
    // " c": a compute job that waited for its general form is written down once, and the next session makes that form ahead, before any job asks.
    fclose(fopen(path, "w"));
    gfxMissedResetForTest();
    atomic_store(&mock_fallback_base, 0);
    comp_set_msc_abi(176, 1);
    ID3D12PipelineState *k = make_cs_pso(&x.e, 176);
    CHECK(k && gfxPsoEnsure(x.gd, (GfxPso *)k, "test") == S_OK, "missed list: a compute pipeline");
    usleep(30000);
    CHECK(!atomic_load(&mock_fallback_base), "missed list: a compute shader that is not listed gets no general form ahead");
    CHECK(atomic_load(&mock_fallback) && atomic_load(&mock_fallback)(x.gd, ((GfxPso *)k)->h, NULL) != 0, "missed list: the job builds its general form on the spot");
    gfxMissedNote((GfxPso *)k, 1);
    mf = fopen(path, "r");
    char line[2][64] = {"", ""};
    if (mf) { (void)!fgets(line[0], 64, mf); (void)!fgets(line[1], 64, mf); fclose(mf); }
    char expect[64];
    snprintf(expect, sizeof expect, "%016llx %016llx c\n", 0ull, (unsigned long long)((GfxPso *)k)->lazy->desc.guest_hash[2]);
    CHECK(!strcmp(line[0], expect) && !line[1][0], "missed list: the compute shader is in the file once: %s%s", line[0], line[1]);
    while (atomic_load(&((GfxPso *)k)->lazy->utility_pending)) sched_yield();
    k->v->Release(k);
    gfxMissedResetForTest();
    atomic_store(&mock_fallback_base, 0);
    k = make_cs_pso(&x.e, 176);
    CHECK(k && gfxPsoEnsure(x.gd, (GfxPso *)k, "test") == S_OK, "missed list: the compute pipeline of the next session");
    for (int i = 0; i < 2000 && !atomic_load(&mock_fallback_base); i++) usleep(1000);
    CHECK(((GfxPso *)k)->h && atomic_load(&mock_fallback_base) == ((GfxPso *)k)->h, "missed list: its general form is made without any job asking");
    while (atomic_load(&((GfxPso *)k)->lazy->utility_pending)) sched_yield();
    k->v->Release(k);
    comp_set_msc_abi(176, 0);
    unsetenv("XNATIVE_MISSED_LIST");
    gfxMissedResetForTest();
    unlink(path);
    c->v->Release(c); b->v->Release(b); a->v->Release(a);
    r863_destroy(&x);
  }
  // (c) live_class_vodka: only depth-tested scene geometry (DSV, RT, no image store) is live; a colour draw without depth is waited for, and the wait
  // counted by length and shader.
  {
    R863Ctx x;
    CHECK(r863_init(&x, -1, 1, 1), "P1 vodka env");
    ID3D12PipelineState *scene = make_gfx_pso_format(&x.e, 5, 4, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *donly = make_gfx_pso_format(&x.e, 5, 0, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *nodep = make_gfx_pso_format(&x.e, 5, 4, 3, TEST_DSV | TEST_DEPTH_DISABLED, 0, 26);
    ID3D12PipelineState *uav = make_gfx_pso_format(&x.e, 5, 123, 3, TEST_DSV, 0, 26);
    ID3D12PipelineState *cs = make_cs_pso(&x.e, 9);
    comp_set_hold(7, 1);
    ID3D12PipelineState *strict = make_gfx_pso_format(&x.e, 7, 4, 3, 0, 0, 26);
    CHECK(scene && ((GfxPso *)scene)->live_raster, "vodka: depth-tested scene geometry is live");
    {   // a second object of a pipeline that must be waited for is made ahead too
      if (xnProf3dFrame() < 100) xnProfNoteFrame(100, 100);
      gfxPwPauseForTest(1);
      gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
      ID3D12PipelineState *one = make_gfx_pso_format(&x.e, 5, 4, 3, 0, 0, 28), *two = make_gfx_pso_format(&x.e, 5, 4, 3, 0, 0, 28);
      CHECK(one && two && ((GfxPso *)one)->lazy->work_key && ((GfxPso *)one)->lazy->work_key == ((GfxPso *)two)->lazy->work_key, "copies: two objects, one key");
      CHECK(atomic_load(&((GfxPso *)one)->ahead) == GFX_AHEAD_QUEUED && atomic_load(&((GfxPso *)two)->ahead) == GFX_AHEAD_COPY,
            "copies: the second one is handed over as well (%u, %u)", atomic_load(&((GfxPso *)one)->ahead), atomic_load(&((GfxPso *)two)->ahead));
      gfxBgPsoGfxPrewarmConfigForTest(0, 0);
      gfxPwPauseForTest(0);
      gfxBgPsoIdleTick();
      r863_wait_ready((GfxPso *)two);
      while (atomic_load(&((GfxPso *)one)->lazy->utility_pending) || atomic_load(&((GfxPso *)two)->lazy->utility_pending)) sched_yield();
      one->v->Release(one); two->v->Release(two);
    }
    CHECK(donly && !((GfxPso *)donly)->live_raster, "vodka: depth-only caster is strict");
    CHECK(nodep && !((GfxPso *)nodep)->live_raster, "vodka: depth-disabled colour is strict");
    CHECK(uav && !((GfxPso *)uav)->live_raster && !((GfxPso *)uav)->live_raster_uav, "vodka: UAV-storing PS is strict");
    CHECK(strict && !((GfxPso *)strict)->live_raster, "vodka: DSV-less colour is strict");
    CHECK(cs && gfxPsoStrictReason((GfxPso *)cs) == GFX_STRICT_DISPATCH &&
          gfxPsoStrictReason((GfxPso *)strict) == GFX_STRICT_NOT_LIVE &&
          gfxPsoStrictReason((GfxPso *)scene) == GFX_STRICT_QUERY, "P3 reasons: dispatch / not_live / live-class");
    {
      GfxPso *f = calloc(1, sizeof *f);
      if (f) {
        f->live_raster = 1; f->nrt = 1; f->rtv[0] = 87;
        CHECK(gfxPsoStrictReason(f) == GFX_STRICT_DISPLAY_RT, "P3 reason: display RT");
        atomic_store(&f->stores_image, 1);
        CHECK(gfxPsoStrictReason(f) == GFX_STRICT_STORES_IMAGE, "P3 reason: stores_image");
        CHECK(!strcmp(gfxPsoStrictReasonName(GFX_STRICT_QUERY), "query") &&
              !strcmp(gfxPsoStrictReasonName(GFX_STRICT_NOT_LIVE), "not_live"), "P3 reason names");
        free(f);
      }
    }
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    R863Release rel = {7, 150};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r863_release_after, &rel) == 0, "P3 release thread");
    uint64_t d0 = r863_draws();
    uint64_t spent = r863_submit_draw(&x, strict);
    pthread_join(th, NULL);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(spent >= 140000000ull && r863_draws() == d0 + 1, "P3 strict draw waited (%llu ns) and ran", (unsigned long long)spent);
    CHECK(c1.strict_wait_n == c0.strict_wait_n + 1 && c1.strict_why[GFX_STRICT_NOT_LIVE] == c0.strict_why[GFX_STRICT_NOT_LIVE] + 1 &&
          c1.strict_wait_ge16 == c0.strict_wait_ge16 + 1 && c1.strict_wait_ge100 == c0.strict_wait_ge100 + 1 &&
          c1.strict_wait_ge1000 == c0.strict_wait_ge1000 && c1.strict_wait_max_ns >= 140000000ull &&
          atomic_load(&x.gd->strict_wait_logged) >= 1, "P3 strict wait counted, bucketed, logged");
    CHECK(c1.live_budget_skipped == c0.live_budget_skipped, "P3 strict draw never skipped");
    cs->v->Release(cs); strict->v->Release(strict); uav->v->Release(uav); nodep->v->Release(nodep);
    donly->v->Release(donly); scene->v->Release(scene);
    r863_destroy(&x);
  }
  // (a) the sibling index, (b) the hand-over to the idle queue at first use, warm and hit.
  {
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "P4 env");
    ID3D12PipelineState *A = make_gfx_pso_format(&x.e, 10, 11, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *B = make_gfx_pso_format(&x.e, 12, 11, 3, TEST_DSV, 1, 26);   // same PS
    ID3D12PipelineState *C = make_gfx_pso_format(&x.e, 10, 13, 3, TEST_DSV, 1, 26);   // same VS
    ID3D12PipelineState *D = make_gfx_pso_format(&x.e, 10, 11, 3, TEST_DSV, 1, 28);   // other RT format
    ID3D12PipelineState *E = make_gfx_pso_format(&x.e, 10, 11, 3, 0, 0, 26);          // no DSV
    ID3D12PipelineState *F = make_gfx_pso_format(&x.e, 14, 15, 3, TEST_DSV, 1, 26);   // unrelated
    CHECK(A && B && C && D && E && F, "P4 PSOs");
    GfxPso *out[8] = {0};
    uint32_t n = gfxPsoSiblings((GfxPso *)A, out, 8);
    CHECK(n == 2 && out[0] == (GfxPso *)B && out[1] == (GfxPso *)C,
          "P4 siblings of A = {B (PS), C (VS)} (n=%u)", n);
    for (uint32_t i = 0; i < n; i++) gfxLifeDrop(&out[i]->o);
    n = gfxPsoSiblings((GfxPso *)A, out, 1);
    CHECK(n == 1 && out[0] == (GfxPso *)B, "P4 bounded by max");
    for (uint32_t i = 0; i < n; i++) gfxLifeDrop(&out[i]->o);
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    gfxPsoNoteFirstUseDeferred(x.gd, (GfxPso *)A, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), NULL);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(c1.sib_queued == c0.sib_queued + 2 && atomic_load(&((GfxPso *)B)->lazy->sib_queued) &&
          atomic_load(&((GfxPso *)C)->lazy->sib_queued) && !atomic_load(&((GfxPso *)D)->lazy->sib_queued),
          "P4 first use of A hands B and C to the idle queue");
    for (int k = 0; k < 5000 && (atomic_load(&((GfxPso *)B)->lazy_pending) || atomic_load(&((GfxPso *)C)->lazy_pending)); k++)
      usleep(1000);
    for (int k = 0; k < 5000 && gfxDropCounts(x.gd).sib_warmed < c0.sib_warmed + 2; k++) usleep(1000);
    GfxDropCounts c2 = gfxDropCounts(x.gd);
    CHECK(!atomic_load(&((GfxPso *)B)->lazy_pending) && c2.sib_warmed == c0.sib_warmed + 2, "P4 idle workers warmed B and C");
    gfxPsoNoteFirstUseDeferred(x.gd, (GfxPso *)A, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), NULL);
    gfxPsoNoteFirstUseDeferred(x.gd, (GfxPso *)B, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), NULL);
    GfxDropCounts c3 = gfxDropCounts(x.gd);
    CHECK(c3.sib_hit == c2.sib_hit + 1 && c3.sib_queued == c2.sib_queued, "P4 B's first use is a sibling hit; A's 2nd use queues nothing");
    CHECK(gfxPsoSiblings((GfxPso *)A, out, 8) == 0, "P4 used / queued siblings are not offered again");
    F->v->Release(F); E->v->Release(E); D->v->Release(D); C->v->Release(C); B->v->Release(B); A->v->Release(A);
    r863_destroy(&x);
  }
  // P4 (c): automatic hint harvest into the --prewarm-pso file (deduped, atomic replace, idempotent).
  {
    char dir[] = XN_TEST_TMP "/xn_r863_XXXXXX", hints[128];
    if (!mkdtemp(dir)) { CHECK(0, "auto-hint temp dir"); return; }
    snprintf(hints, sizeof hints, "%s/hints", dir);
    FILE *fp = fopen(hints, "w");
    if (!fp) { CHECK(0, "auto-hint file"); return; }
    fprintf(fp, "0000000000000001\n");
    fclose(fp);
    CHECK(gfxWorklistSetPrewarm(hints), "auto-hint: hint file installed");
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 0), "auto-hint env");
    ID3D12PipelineState *G = make_gfx_pso_format(&x.e, 16, 17, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *H = make_gfx_pso_format(&x.e, 18, 17, 3, TEST_DSV, 1, 26);
    CHECK(G && H && ((GfxPso *)G)->lazy->work_key && !((GfxPso *)G)->lazy->prewarm, "auto-hint: unhinted PSOs with work keys");
    const uint64_t kg = ((GfxPso *)G)->lazy->work_key, kh = ((GfxPso *)H)->lazy->work_key;
    CHECK(gfxPsoEnsure(x.gd, (GfxPso *)G, "AutoHint") == S_OK && gfxPsoEnsure(x.gd, (GfxPso *)H, "AutoHint") == S_OK,
          "auto-hint: demand compiles");
    fp = fopen(hints, "a");   // another process already recorded H
    if (fp) { fprintf(fp, "%016llx\n", (unsigned long long)kh); fclose(fp); }
    uint64_t before = gfxDropCounts(x.gd).auto_hints_added;
    CHECK(gfxPsoAutoHintFlush() == 1 && r863_file_has(hints, kg) && r863_file_has(hints, 1) && r863_lines(hints) == 3,
          "auto-hint: G appended once, H deduped against the file, original kept");
    CHECK(gfxPsoAutoHintFlush() == 0 && r863_lines(hints) == 3, "auto-hint: second flush adds nothing");
    CHECK(gfxDropCounts(x.gd).auto_hints_added == before + 1, "auto-hint: counted");
    CHECK(gfxWorklistSetPrewarm(hints), "auto-hint: the harvested file is a valid hint file");
    H->v->Release(H); G->v->Release(G);
    r863_destroy(&x);
    gfxWorklistSetPrewarm(NULL);
    unlink(hints); rmdir(dir);
  }
  gfxBgPsoGfxPrewarmConfigForTest(1, 0);
  printf("PASS test_pso\n");
}

// 1) rasterOnly accepts LDS atomics (gds=0) and rejects GDS / GWS / ordered_count / UAV stores. 2) gfxBgPsoPromote sets bg_urgent=1 also when
// bg_compiling==1 (and waitForUnreadyUnlocked marks pw_compiling). 3) loadClassPipelines runs after psoPublishReadyAndNotify and without lz->mu, so
// waiters go on before it. 4) gfxPsoIdleSetMemPressure pauses PW_STRICT_ITEM only at critical (>=4), not at warn (2).
typedef struct {
  _Atomic int calls;
  _Atomic int ready_in_hook;
  _Atomic int unlocked_in_hook;
  _Atomic int hold_hook;
  _Atomic int entered_hook;
  _Atomic uint64_t hook_exit_ns;
} R8668bClassProbe;

static R8668bClassProbe g_r8668b_cls;

static void r8668b_class_hook(GfxDevice *d, GfxPso *p, int is_rect, int pending) {
  (void)d; (void)pending;
  const int ready = gfxPsoReady(p, is_rect);
  int unlocked = 0;
  if (p && p->lazy && pthread_mutex_trylock(&p->lazy->mu) == 0) {
    unlocked = 1;
    pthread_mutex_unlock(&p->lazy->mu);
  }
  atomic_store_explicit(&g_r8668b_cls.ready_in_hook, ready, memory_order_release);
  atomic_store_explicit(&g_r8668b_cls.unlocked_in_hook, unlocked, memory_order_release);
  atomic_fetch_add_explicit(&g_r8668b_cls.calls, 1, memory_order_acq_rel);
  atomic_store_explicit(&g_r8668b_cls.entered_hook, 1, memory_order_release);
  while (atomic_load_explicit(&g_r8668b_cls.hold_hook, memory_order_acquire)) usleep(1000);
  atomic_store_explicit(&g_r8668b_cls.hook_exit_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_release);
}

typedef struct {
  ID3D12CommandQueue *q;
  ID3D12GraphicsCommandList6 *cl;
  _Atomic int done;
  _Atomic uint64_t done_ns;
} R8668bSubmitWait;

static void *r8668b_submit_fn(void *arg) {
  R8668bSubmitWait *w = arg;
  void *lists[1] = { w->cl };
  w->q->v->ExecuteCommandLists(w->q, 1, lists);
  atomic_store_explicit(&w->done_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_release);
  atomic_store_explicit(&w->done, 1, memory_order_release);
  return NULL;
}

static int test_pso_fixes(int neg) {
  unsigned f0 = g_fails;
  // Ensure 3D frame counter is past BG_PW_IDLE_MIN_FRAME (90) even when invoked standalone.
  for (uint64_t f = 1; xnProf3dFrame() < 95; f++) xnProfNoteFrame(f, 100);

  int neg_lds_bad = 0, neg_promote_bad = 0, neg_class_bad = 0, neg_pressure_bad = 0;

  // 1: LDS (gds=0) accepted; GDS / GWS / ordered_count / UAV stores rejected
  {
    if (neg) gfxR8668bLegacyForTest(GFX_R8668B_LEGACY_LDS);
    R863Ctx x;
    CHECK(r863_init(&x, -1, 1, 1), "1: env");
    ID3D12PipelineState *lds_vs = make_gfx_pso_format(&x.e, 128, 4, 3, TEST_DSV, 1, 26);   // ds_add_rtn_u32 gds=0
    ID3D12PipelineState *lds_ps = make_gfx_pso_format(&x.e, 5, 128, 3, TEST_DSV, 1, 26);   // ds_add_rtn_u32 gds=0
    ID3D12PipelineState *gds_vs = make_gfx_pso_format(&x.e, 129, 4, 3, TEST_DSV, 1, 26);   // ds_add_u32 gds=1
    ID3D12PipelineState *gws_vs = make_gfx_pso_format(&x.e, 130, 4, 3, TEST_DSV, 1, 26);   // ds_gws_barrier
    ID3D12PipelineState *ord_vs = make_gfx_pso_format(&x.e, 131, 4, 3, TEST_DSV, 1, 26);   // ds_ordered_count
    ID3D12PipelineState *uav_ps = make_gfx_pso_format(&x.e, 5, 123, 3, TEST_DSV, 0, 26);   // buffer store
    ID3D12PipelineState *img_ps = make_gfx_pso_format(&x.e, 5, 126, 3, TEST_DSV, 0, 26);   // image store
    if (neg) {
      if (lds_vs && !((GfxPso *)lds_vs)->live_raster && lds_ps && !((GfxPso *)lds_ps)->live_raster)
        neg_lds_bad = 1;
    } else {
      CHECK(lds_vs && ((GfxPso *)lds_vs)->live_raster, "1: VS with LDS atomic (gds=0) is live_raster");
      CHECK(lds_ps && ((GfxPso *)lds_ps)->live_raster, "1: PS with LDS atomic (gds=0) is live_raster");
      CHECK(gds_vs && !((GfxPso *)gds_vs)->live_raster, "1: GDS (gds=1) stays non-live");
      CHECK(gws_vs && !((GfxPso *)gws_vs)->live_raster, "1: ds_gws_barrier stays non-live");
      CHECK(ord_vs && !((GfxPso *)ord_vs)->live_raster, "1: ds_ordered_count stays non-live");
      CHECK(uav_ps && !((GfxPso *)uav_ps)->live_raster, "1: UAV buffer store stays non-live");
      CHECK(img_ps && !((GfxPso *)img_ps)->live_raster, "1: image store stays non-live");
    }
    img_ps->v->Release(img_ps); uav_ps->v->Release(uav_ps); ord_vs->v->Release(ord_vs);
    gws_vs->v->Release(gws_vs); gds_vs->v->Release(gds_vs); lds_ps->v->Release(lds_ps); lds_vs->v->Release(lds_vs);
    r863_destroy(&x);
    gfxR8668bLegacyForTest(0);
  }

  // 2: bg_urgent=1 also when bg_compiling==1 (and pw_compiling -> MarkUrgent)
  {
    if (neg) gfxR8668bLegacyForTest(GFX_R8668B_LEGACY_PROMOTE);
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "2: env");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "a2");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "l2");
    ID3D12CommandAllocator *ca = a_v;
    ID3D12GraphicsCommandList6 *cl = l_v;
    comp_set_hold(135, 1);
    ID3D12PipelineState *pso = make_cs_pso(&e, 135);
    GfxPso *gp = (GfxPso *)pso;
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);   // enqueues to normal bg worker
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "2: Close");
    comp_wait_started(135);             // bg worker popped it: bg_compiling == 1.
    CHECK(atomic_load(&gp->bg_compiling) == 1, "2: bg_compiling==1 before ExecuteCommandLists");

    R8668bSubmitWait sw = { .q = q, .cl = cl };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r8668b_submit_fn, &sw) == 0, "2: submit thread");
    wait_pso_waiters(&e, 1);
    const int urg_seen = atomic_load_explicit(&gp->bg_urgent, memory_order_acquire);
    comp_set_hold(135, 0);
    pthread_join(th, NULL);
    execDrain(e.exec);
    if (neg) {
      if (urg_seen == 0) neg_promote_bad = 1;
    } else {
      CHECK(urg_seen == 1, "2: ExecuteCommandLists promoted in-flight bg_compiling PSO -> bg_urgent=1");
    }
    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso); q->v->Release(q);
    env_destroy(&e);
    gfxR8668bLegacyForTest(0);
  }

  // 3: loadClassPipelines after psoPublishReadyAndNotify, without lz->mu
  {
    if (neg) gfxR8668bLegacyForTest(GFX_R8668B_LEGACY_CLASS);
    memset(&g_r8668b_cls, 0, sizeof g_r8668b_cls);
    atomic_store(&g_r8668b_cls.hold_hook, 1);
    gfxPsoClassHookForTest(r8668b_class_hook);

    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "3: env");
    ID3D12CommandQueue *q = make_queue(&e, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    void *a_v = NULL, *l_v = NULL;
    CHECK(e.dev->v->CreateCommandAllocator(e.dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, &IID_ID3D12CommandAllocator, &a_v) == S_OK, "a3");
    CHECK(e.dev->v->CreateCommandList(e.dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, a_v, NULL, &IID_ID3D12GraphicsCommandList6, &l_v) == S_OK, "l3");
    ID3D12CommandAllocator *ca = a_v;
    ID3D12GraphicsCommandList6 *cl = l_v;
    comp_set_hold(136, 1);
    ID3D12PipelineState *pso = make_cs_pso(&e, 136);
    cl->v->SetComputeRootSignature(cl, e.rs);
    cl->v->SetPipelineState(cl, pso);
    cl->v->Dispatch(cl, 1, 1, 1);
    CHECK(cl->v->Close(cl) == S_OK, "3: Close");
    comp_wait_started(136);

    R8668bSubmitWait sw = { .q = q, .cl = cl };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r8668b_submit_fn, &sw) == 0, "3: submit thread");
    wait_pso_waiters(&e, 1);
    comp_set_hold(136, 0);   // base compile finishes -> enters class hook (held)
    for (int k = 0; k < 5000 && !atomic_load_explicit(&g_r8668b_cls.entered_hook, memory_order_acquire); k++) usleep(1000);
    CHECK(atomic_load(&g_r8668b_cls.entered_hook) == 1, "3: entered class-pipeline hook");

    // Up to 40 ms while the class hook is held: ExecuteCommandLists must finish meanwhile.
    for (int k = 0; k < 40 && !atomic_load_explicit(&sw.done, memory_order_acquire); k++) usleep(1000);
    const int unblocked_during_class = atomic_load_explicit(&sw.done, memory_order_acquire);
    const int ready_in_hook = atomic_load_explicit(&g_r8668b_cls.ready_in_hook, memory_order_acquire);
    const int unlocked_in_hook = atomic_load_explicit(&g_r8668b_cls.unlocked_in_hook, memory_order_acquire);
    atomic_store_explicit(&g_r8668b_cls.hold_hook, 0, memory_order_release);
    pthread_join(th, NULL);
    execDrain(e.exec);

    if (neg) {
      if (!unblocked_during_class && !ready_in_hook && !unlocked_in_hook) neg_class_bad = 1;
    } else {
      CHECK(ready_in_hook == 1, "3: PSO already published before loadClassPipelines");
      CHECK(unlocked_in_hook == 1, "3: lz->mu already unlocked before loadClassPipelines");
      CHECK(unblocked_during_class == 1, "3: ExecuteCommandLists unblocked while loadClassPipelines still running");
    }
    gfxPsoClassHookForTest(NULL);
    cl->v->Release(cl); ca->v->Release(ca); pso->v->Release(pso); q->v->Release(q);
    env_destroy(&e);
    gfxR8668bLegacyForTest(0);
  }

  // 4: PW_STRICT_ITEM pauses only at critical (>=4), goes on at warn (2)
  {
    // 4: PW_STRICT_ITEM pauses only at critical (>=4), goes on at warn (2)
    if (neg) gfxR8668bLegacyForTest(GFX_R8668B_LEGACY_STRICT_PAUSE);
    gfxBgPsoIdleCsConfigForTest(0xffffffffu);
    gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
    gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
    gfxPsoIdleSetMemPressure(1);
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "4: env");
    GfxDevice *gd = (GfxDevice *)e.dev;
    gd->cfg.async_pso = gd->live_pso_budget = 1;

    // Set VM pressure to warn (2): non-strict idle pauses, PW_STRICT_ITEM must still warm.
    gfxPsoIdleSetMemPressure(2);
    GfxIdleCsStats s_warn;
    gfxBgPsoIdleCsStats(&s_warn);
    CHECK(s_warn.mem_paused == 1 && s_warn.mem_strict_paused == 0,
          "4: warn(2) sets mem_paused=1 mem_strict_paused=0 (got %u/%u)",
          s_warn.mem_paused, s_warn.mem_strict_paused);

    // Queue a non-strict live graphics PSO (142) and a strict graphics PSO (140 + GDS op 129 -> !live_raster).
    ID3D12PipelineState *non_strict = make_gfx_pso_format(&e, 142, 4, 3, TEST_DSV, 1, 26);
    ID3D12PipelineState *strict_w   = make_gfx_pso_format(&e, 140, 129, 3, TEST_DSV, 0, 26);
    CHECK(non_strict && strict_w && !((GfxPso *)strict_w)->live_raster && ((GfxPso *)non_strict)->live_raster,
          "4: created strict + non-strict graphics PSOs");
    gfxBgPsoIdleTick();

    for (int k = 0; k < 200 && atomic_load(&((GfxPso *)strict_w)->lazy_pending); k++) usleep(1000);
    const int strict_warmed_at_warn = !atomic_load(&((GfxPso *)strict_w)->lazy_pending);
    const int non_strict_paused_at_warn = atomic_load(&((GfxPso *)non_strict)->lazy_pending) != 0;

    if (neg) {
      if (!strict_warmed_at_warn) neg_pressure_bad = 1;
    } else {
      CHECK(strict_warmed_at_warn == 1, "4: PW_STRICT_ITEM still warms at pressure=2 (warn)");
      CHECK(non_strict_paused_at_warn == 1, "4: non-strict idle item stays paused at pressure=2 (warn)");

      // Escalate to critical (4): PW_STRICT_ITEM must pause.
      gfxPsoIdleSetMemPressure(4);
      GfxIdleCsStats s_crit;
      gfxBgPsoIdleCsStats(&s_crit);
      CHECK(s_crit.mem_paused == 1 && s_crit.mem_strict_paused == 1,
            "4: critical(4) sets mem_strict_paused=1");
      ID3D12PipelineState *strict_c = make_gfx_pso_format(&e, 144, 129, 3, TEST_DSV, 0, 26);
      CHECK(strict_c && !((GfxPso *)strict_c)->live_raster, "4: created strict_c");
      gfxBgPsoIdleTick();
      usleep(35000);
      CHECK(atomic_load(&((GfxPso *)strict_c)->lazy_pending) != 0,
            "4: PW_STRICT_ITEM paused at pressure=4 (critical)");

      // Drop critical (4) -> warn (2): strict_c wakes & warms while non_strict remains paused.
      gfxPsoIdleSetMemPressure(2);
      for (int k = 0; k < 2000 && atomic_load(&((GfxPso *)strict_c)->lazy_pending); k++) usleep(1000);
      CHECK(!atomic_load(&((GfxPso *)strict_c)->lazy_pending),
            "4: dropping 4->2 wakes and drains PW_STRICT_ITEM");
      CHECK(atomic_load(&((GfxPso *)non_strict)->lazy_pending) != 0,
            "4: non-strict item stays paused at pressure=2");
      strict_c->v->Release(strict_c);
    }

    // Restore normal pressure (1) so non_strict drains cleanly before teardown.
    gfxPsoIdleSetMemPressure(1);
    for (int k = 0; k < 2000 && atomic_load(&((GfxPso *)non_strict)->lazy_pending); k++) usleep(1000);
    if (!neg) CHECK(!atomic_load(&((GfxPso *)non_strict)->lazy_pending), "4: pressure=1 drains non-strict item");
    strict_w->v->Release(strict_w);
    non_strict->v->Release(non_strict);
    gfxBgPsoStop(gd);
    env_destroy(&e);
    gfxR8668bLegacyForTest(0);
  }

  if (neg) {
    printf("neg-r86-68b: lds=%d promote=%d class=%d pressure=%d\n",
           neg_lds_bad, neg_promote_bad, neg_class_bad, neg_pressure_bad);
    if (neg_lds_bad && neg_promote_bad && neg_class_bad && neg_pressure_bad) {
      printf("NEG CONTROL DETECTED ALL 4 R86-68B REGRESSIONS (lds=1 promote=1 class=1 pressure=1)\n");
      return 1;
    }
    printf("NEG CONTROL FAILED\n");
    return 0;
  }
  if (g_fails == f0) printf("PASS test_pso_fixes\n");
  return 0;
}

// StencilEnable=TRUE without a stencil plane is valid and does nothing
static void test_stencil_without_stencil_plane(void) {
  unsigned f0 = g_fails;
  Env e;
  env_init(&e, 1);

  size_t vlen = 0, plen = 0;
  uint8_t *vblob = make_fssm_shader(140, SHADER_STAGE_VERTEX, &vlen);
  uint8_t *pblob = make_fssm_shader(141, SHADER_STAGE_PIXEL, &plen);

  struct {
    const char *name;
    UINT dsv_fmt;
    uint32_t want_se;
    uint32_t want_sw;
  } cases[] = {
    { "D32_FLOAT (40)",           40u, 0u, 0u },
    { "D16_UNORM (55)",           55u, 0u, 0u },
    { "DXGI_FORMAT_UNKNOWN (0)",   0u, 0u, 0u },
    { "D32_FLOAT_S8X24_UINT (20)",20u, 1u, 1u },
    { "D24_UNORM_S8_UINT (45)",   45u, 1u, 1u },
  };

  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
    memset(&d, 0, sizeof d);
    d.pRootSignature = e.rs;
    d.VS = (D3D12_SHADER_BYTECODE){ vblob, vlen };
    d.PS = (D3D12_SHADER_BYTECODE){ pblob, plen };
    d.SampleMask = 0xffffffffu;
    d.RasterizerState = (D3D12_RASTERIZER_DESC){ .FillMode = 3, .CullMode = 1, .DepthClipEnable = 1 };
    d.PrimitiveTopologyType = 3u;
    d.DSVFormat = cases[i].dsv_fmt;
    d.DepthStencilState.DepthEnable = cases[i].dsv_fmt != 0u ? 1u : 0u;
    d.DepthStencilState.DepthWriteMask = 1u;
    d.DepthStencilState.DepthFunc = 4u;
    d.DepthStencilState.StencilEnable = 1u;
    d.DepthStencilState.StencilReadMask = 0xffu;
    d.DepthStencilState.StencilWriteMask = 0xffu;
    // Use valid ops when stencil plane exists; zeroed/invalid ops on no-stencil DSV must also be ignored cleanly.
    if (cases[i].want_se) {
      d.DepthStencilState.FrontFace = (D3D12_DEPTH_STENCILOP_DESC){1, 1, 3, 8};
      d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
    }
    d.NumRenderTargets = 1u;
    d.RTVFormats[0] = 28u;
    d.SampleDesc.Count = 1u;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = 15u;

    void *pso_v = NULL;
    HRESULT hr = e.dev->v->CreateGraphicsPipelineState(e.dev, &d, &IID_ID3D12PipelineState, &pso_v);
    CHECK(hr == S_OK && pso_v != NULL, "%s: CreateGraphicsPipelineState failed hr=0x%x", cases[i].name, (unsigned)hr);
    if (pso_v) {
      GfxPso *gp = (GfxPso *)pso_v;
      CHECK(gp->stencil_enable == cases[i].want_se, "%s: stencil_enable=%u want %u",
            cases[i].name, gp->stencil_enable, cases[i].want_se);
      CHECK(gp->stencil_write == cases[i].want_sw, "%s: stencil_write=%u want %u",
            cases[i].name, gp->stencil_write, cases[i].want_sw);
      ID3D12PipelineState *pso = (ID3D12PipelineState *)pso_v;
      pso->v->Release(pso);
    }
  }

  free(vblob);
  free(pblob);
  env_destroy(&e);
  if (g_fails == f0) printf("PASS test_stencil_without_stencil_plane\n");
}

// 1) A waited-for PSO that a background worker is already compiling: bgPwWorker runs at USER_INITIATED (-8) and is raised to USER_INTERACTIVE while
// somebody waits (pthread_override_qos_class_start_np). 2) dsv != 0 && depth_enable && dw == 0 (ray tracing in the shader, image_msaa_load,
// image_store_pck, s_endpgm_ordered_ps_done, UAV scene shaders with RenderTargetWriteMask==0) is left out, not waited for. 3) So is dsv != 0 &&
// depth_enable && dw == 1 on the display formats (24/28/87, dsv=55). 4) Waited for as ever: 2D (dsv==0), effects and UAV passes without depth,
// occlusion queries (query != 0), and compute.
static ID3D12PipelineState *make_w12a_pso(Env *e, uint32_t vs_id, uint32_t ps_id, UINT dsv_fmt,
                                          int depth_en, int depth_wr, UINT nrt, UINT rtv_fmt, UINT write_mask) {
  size_t vl = 0, pl = 0;
  uint8_t *vb = make_fssm_shader(vs_id, SHADER_STAGE_VERTEX, &vl);
  uint8_t *pb = ps_id ? make_fssm_shader(ps_id, SHADER_STAGE_PIXEL, &pl) : NULL;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
  memset(&d, 0, sizeof d);
  d.pRootSignature = e->rs;
  d.VS = (D3D12_SHADER_BYTECODE){ vb, vl };
  if (pb) d.PS = (D3D12_SHADER_BYTECODE){ pb, pl };
  d.SampleMask = 0xffffffffu;
  d.RasterizerState = (D3D12_RASTERIZER_DESC){ .FillMode = 3, .CullMode = 1, .DepthClipEnable = 1 };
  d.PrimitiveTopologyType = 3u;
  d.DSVFormat = dsv_fmt;
  d.DepthStencilState.DepthEnable = depth_en ? 1u : 0u;
  d.DepthStencilState.DepthWriteMask = depth_wr ? 1u : 0u;
  d.DepthStencilState.DepthFunc = 4u;
  d.NumRenderTargets = nrt;
  for (UINT i = 0; i < nrt && i < 8u; i++) {
    d.RTVFormats[i] = rtv_fmt;
    d.BlendState.RenderTarget[i].RenderTargetWriteMask = (uint8_t)write_mask;
  }
  d.SampleDesc.Count = 1u;
  void *pso = NULL;
  HRESULT hr = e->dev->v->CreateGraphicsPipelineState(e->dev, &d, &IID_ID3D12PipelineState, &pso);
  free(vb);
  free(pb);
  return hr == S_OK ? (ID3D12PipelineState *)pso : NULL;
}

static void test_pso_freeze_fixes(void) {
  unsigned f0 = g_fails;
  for (uint64_t f = 1; xnProf3dFrame() < 95; f++) xnProfNoteFrame(f, 100);

  // A draw waits for a strict pipeline already being compiled in the background.
  {
    gfxBgPsoIdleCsConfigForTest(0xffffffffu);
    gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
    gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
    gfxPsoIdleSetMemPressure(1);
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "1: env");
    comp_set_hold(146, 1);
    // Strict graphics PSO (dsv=0, display_rt=28) -> handed straight to idle strict prewarm.
    ID3D12PipelineState *strict_p = make_w12a_pso(&x.e, 146, 4, 0u, 0, 0, 1u, 28u, 15u);
    CHECK(strict_p != NULL, "1: created strict PSO");
    gfxBgPsoIdleTick();
    comp_wait_started(146);
    CHECK(atomic_load(&((GfxPso *)strict_p)->pw_compiling) >= 1u,
          "1: bgPwWorker is actively compiling strict PSO (pw_compiling>=1)");
    ID3D12Resource *rt28 = make_tex2d_format(&x.e, 0, 28);
    D3D12_DESCRIPTOR_HEAP_DESC rhd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
    void *rhp = NULL, *ap = NULL, *lp = NULL;
    CHECK(rt28 && x.e.dev->v->CreateDescriptorHeap(x.e.dev, &rhd, &IID_ID3D12DescriptorHeap, &rhp) == S_OK, "1: rt28");
    ID3D12DescriptorHeap *rdh = rhp;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv28;
    rdh->v->GetCPUDescriptorHandleForHeapStart(rdh, &rtv28);
    x.e.dev->v->CreateRenderTargetView(x.e.dev, rt28, NULL, rtv28);
    CHECK(x.e.dev->v->CreateCommandAllocator(x.e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
          &IID_ID3D12CommandAllocator, &ap) == S_OK, "1: alloc");
    CHECK(x.e.dev->v->CreateCommandList(x.e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
          &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "1: list");
    ID3D12CommandAllocator *ca = ap;
    ID3D12GraphicsCommandList6 *cl = lp;
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl->v->RSSetViewports(cl, 1, &vp);
    cl->v->RSSetScissorRects(cl, 1, &sc);
    cl->v->OMSetRenderTargets(cl, 1, &rtv28, 0, NULL);
    cl->v->IASetPrimitiveTopology(cl, 4);
    cl->v->SetGraphicsRootSignature(cl, x.e.rs);
    cl->v->SetPipelineState(cl, strict_p);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    CHECK(cl->v->Close(cl) == S_OK, "1: close");

    R8668bSubmitWait sw = { .q = x.q, .cl = cl };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r8668b_submit_fn, &sw) == 0, "1: submit thread");
    wait_pso_waiters(&x.e, 1);
    CHECK(gfxDropCounts(x.gd).strict_joined_lowqos >= 1u, "1: strict_joined_lowqos accounted");
    comp_set_hold(146, 0);
    pthread_join(th, NULL);
    execDrain(x.e.exec);
    cl->v->Release(cl); ca->v->Release(ca); rdh->v->Release(rdh); rt28->v->Release(rt28); strict_p->v->Release(strict_p);
    r863_destroy(&x);
  }

  // 2 and 3: depth-tested 3D on a display format (dw=1/dw=0) and the not_live kinds -> left out, no wait
  {
    gfxBgPsoGfxPrewarmConfigForTest(0, 0);
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "2/3: env");
    // Create matching RTVs (format 28 + 3x format 26) and DSVs (format 55 + 20) so no format-variant override happens.
    ID3D12Resource *rt28 = make_tex2d_format(&x.e, 0, 28);
    ID3D12Resource *ds55 = make_tex2d_format(&x.e, 1, 55);
    ID3D12Resource *ds20 = make_tex2d_format(&x.e, 1, 20);
    D3D12_DESCRIPTOR_HEAP_DESC rhd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 4};
    D3D12_DESCRIPTOR_HEAP_DESC dhd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV, .NumDescriptors = 2};
    void *rhp = NULL, *dhp = NULL;
    CHECK(rt28 && ds55 && ds20 &&
          x.e.dev->v->CreateDescriptorHeap(x.e.dev, &rhd, &IID_ID3D12DescriptorHeap, &rhp) == S_OK &&
          x.e.dev->v->CreateDescriptorHeap(x.e.dev, &dhd, &IID_ID3D12DescriptorHeap, &dhp) == S_OK, "views");
    ID3D12DescriptorHeap *rdh = rhp, *ddh = dhp;
    UINT rstep = x.e.dev->v->GetDescriptorHandleIncrementSize(x.e.dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    UINT dstep = x.e.dev->v->GetDescriptorHandleIncrementSize(x.e.dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    D3D12_CPU_DESCRIPTOR_HANDLE r0, d0h;
    rdh->v->GetCPUDescriptorHandleForHeapStart(rdh, &r0);
    ddh->v->GetCPUDescriptorHandleForHeapStart(ddh, &d0h);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv28 = r0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv26_3[3] = { {r0.ptr + rstep}, {r0.ptr + 2u * rstep}, {r0.ptr + 3u * rstep} };
    D3D12_CPU_DESCRIPTOR_HANDLE dsv55 = d0h, dsv20 = {d0h.ptr + dstep};
    x.e.dev->v->CreateRenderTargetView(x.e.dev, rt28, NULL, rtv28);
    for (int i = 0; i < 3; i++) x.e.dev->v->CreateRenderTargetView(x.e.dev, x.rt, NULL, rtv26_3[i]);
    x.e.dev->v->CreateDepthStencilView(x.e.dev, ds55, NULL, dsv55);
    x.e.dev->v->CreateDepthStencilView(x.e.dev, ds20, NULL, dsv20);

    // 2a: dsv=20, depth_enable=1, dw=0, nrt=1, inline RT (image_bvh64_intersect_ray, id=148)
    comp_set_hold(152, 1);
    ID3D12PipelineState *rt_3d = make_w12a_pso(&x.e, 152, 148, 20u, 1, 0, 1u, 26u, 15u);
    CHECK(rt_3d && ((GfxPso *)rt_3d)->live_raster && !((GfxPso *)rt_3d)->live_raster_uav &&
          !atomic_load(&((GfxPso *)rt_3d)->stores_image) &&
          gfxPsoStrictReason((GfxPso *)rt_3d) == GFX_STRICT_QUERY,
          "2a: dsv=20 dw=0 inline-RT (image_bvh64_intersect_ray) is live_raster with img=0");
    // 2b: dsv=20, depth_enable=1, dw=0, nrt=1, image_msaa_load (id=149) and s_endpgm_ordered_ps_done (id=151)
    ID3D12PipelineState *msaa_3d = make_w12a_pso(&x.e, 153, 149, 20u, 1, 0, 1u, 26u, 15u);
    ID3D12PipelineState *ord_3d  = make_w12a_pso(&x.e, 153, 151, 20u, 1, 0, 1u, 26u, 15u);
    CHECK(msaa_3d && ((GfxPso *)msaa_3d)->live_raster, "2b: image_msaa_load is live_raster");
    CHECK(ord_3d && ((GfxPso *)ord_3d)->live_raster, "2b: s_endpgm_ordered_ps_done is live_raster");
    // 2c: dsv=20, depth_enable=1, dw=0, nrt=3, image_store_pck (id=150) & write_mask=0 UAV scene pass
    comp_set_hold(154, 1);
    ID3D12PipelineState *uav3_3d = make_w12a_pso(&x.e, 154, 150, 20u, 1, 0, 3u, 26u, 0u);
    CHECK(uav3_3d && ((GfxPso *)uav3_3d)->live_raster && ((GfxPso *)uav3_3d)->live_raster_uav &&
          gfxPsoStrictReason((GfxPso *)uav3_3d) == GFX_STRICT_QUERY,
          "2c: nrt=3 dsv=20 dw=0 write_mask=0 image_store_pck is live_raster_uav");

    // 3: dsv=55, depth_enable=1, dw=1 (and dw=0), nrt=1, display_rt formats 28/24/87
    comp_set_hold(155, 1);
    ID3D12PipelineState *disp3d_dw1 = make_w12a_pso(&x.e, 155, 4, 55u, 1, 1, 1u, 28u, 15u);
    ID3D12PipelineState *disp3d_dw0 = make_w12a_pso(&x.e, 155, 4, 55u, 1, 0, 1u, 87u, 15u);
    ID3D12PipelineState *disp3d_r10 = make_w12a_pso(&x.e, 155, 4, 55u, 1, 1, 1u, 24u, 15u);
    CHECK(disp3d_dw1 && ((GfxPso *)disp3d_dw1)->live_raster &&
          gfxPsoStrictReason((GfxPso *)disp3d_dw1) == GFX_STRICT_QUERY,
          "3: display_rt (28) with dsv=55 dw=1 is live (not GFX_STRICT_DISPLAY_RT)");
    CHECK(disp3d_dw0 && gfxPsoStrictReason((GfxPso *)disp3d_dw0) == GFX_STRICT_QUERY &&
          disp3d_r10 && gfxPsoStrictReason((GfxPso *)disp3d_r10) == GFX_STRICT_QUERY,
          "3: display_rt (87 dw=0, 24 dw=1) with dsv=55 is live");

    // Helper block macro: submit one draw with exact matching RTVs/DSV and return elapsed ns.
#define W12A_SUBMIT(PSO_EXPR, NRT_V, RTV_PTR, DSV_PTR, OUT_NS) do { \
      void *ap_ = NULL, *lp_ = NULL; \
      CHECK(x.e.dev->v->CreateCommandAllocator(x.e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &ap_) == S_OK && \
            x.e.dev->v->CreateCommandList(x.e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap_, NULL, &IID_ID3D12GraphicsCommandList6, &lp_) == S_OK, "list"); \
      ID3D12CommandAllocator *a_ = ap_; ID3D12GraphicsCommandList6 *cl_ = lp_; \
      D3D12_VIEWPORT vp_ = {0, 0, 64, 64, 0, 1}; D3D12_RECT sc_ = {0, 0, 64, 64}; \
      cl_->v->RSSetViewports(cl_, 1, &vp_); cl_->v->RSSetScissorRects(cl_, 1, &sc_); \
      cl_->v->OMSetRenderTargets(cl_, (NRT_V), (RTV_PTR), 0, (DSV_PTR)); \
      cl_->v->IASetPrimitiveTopology(cl_, 4); cl_->v->SetGraphicsRootSignature(cl_, x.e.rs); \
      cl_->v->SetPipelineState(cl_, (PSO_EXPR)); cl_->v->DrawInstanced(cl_, 3, 1, 0, 0); \
      CHECK(cl_->v->Close(cl_) == S_OK, "close"); \
      SubmitArgs sa_ = {.q = x.q, .cl = cl_}; \
      uint64_t t0_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); \
      submit_thread_fn(&sa_); \
      (OUT_NS) = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0_; \
      execDrain(x.e.exec); \
      cl_->v->Release(cl_); a_->v->Release(a_); \
    } while (0)

    // Submit all 3 cold 3D PSOs while held: must skip asynchronously with zero strict wait.
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t d0 = r863_draws();
    uint64_t t_rt = 0, t_uav3 = 0, t_disp = 0;
    W12A_SUBMIT(rt_3d, 1u, &rtv26_3[0], &dsv20, t_rt);
    W12A_SUBMIT(uav3_3d, 3u, rtv26_3, &dsv20, t_uav3);
    W12A_SUBMIT(disp3d_dw1, 1u, &rtv28, &dsv55, t_disp);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(t_rt < 25000000ull && t_uav3 < 25000000ull && t_disp < 25000000ull,
          "2/3: cold 3D draws returned immediately without blocking (%llu/%llu/%llu ns)",
          (unsigned long long)t_rt, (unsigned long long)t_uav3, (unsigned long long)t_disp);
    CHECK(c1.live_budget_skipped == c0.live_budget_skipped + 3u &&
          c1.strict_wait_n == c0.strict_wait_n && r863_draws() == d0,
          "2/3: all 3 cold 3D draws skipped asynchronously with zero strict wait");
    comp_set_hold(152, 0); comp_set_hold(154, 0); comp_set_hold(155, 0);
    r863_wait_ready((GfxPso *)rt_3d);
    r863_wait_ready((GfxPso *)uav3_3d);
    r863_wait_ready((GfxPso *)disp3d_dw1);

    // Part 4: Negative controls (must still strictly wait — never skipped)
    // 4a: 2D UI display_rt (dsv=0, rtv=28)
    comp_set_hold(156, 1);
    ID3D12PipelineState *ui_2d = make_w12a_pso(&x.e, 156, 4, 0u, 0, 0, 1u, 28u, 15u);
    CHECK(ui_2d && gfxPsoStrictReason((GfxPso *)ui_2d) == GFX_STRICT_DISPLAY_RT,
          "4a: 2D UI display_rt (dsv=0) stays GFX_STRICT_DISPLAY_RT");
    // 4b: Depth-disabled fullscreen post-FX / one-shot init on display_rt (dsv=55, depth_enable=0, rtv=28)
    comp_set_hold(157, 1);
    ID3D12PipelineState *pfx_nodep = make_w12a_pso(&x.e, 157, 4, 55u, 0, 0, 1u, 28u, 15u);
    CHECK(pfx_nodep && gfxPsoStrictReason((GfxPso *)pfx_nodep) == GFX_STRICT_DISPLAY_RT,
          "4b: depth-disabled display_rt (dsv=55, depth_enable=0) stays GFX_STRICT_DISPLAY_RT");
    // 4c: Depth-disabled UAV one-shot init (dsv=20, depth_enable=0, image_store_pck)
    comp_set_hold(158, 1);
    ID3D12PipelineState *init_uav = make_w12a_pso(&x.e, 158, 150, 20u, 0, 0, 1u, 26u, 15u);
    CHECK(init_uav && !((GfxPso *)init_uav)->live_raster &&
          gfxPsoStrictReason((GfxPso *)init_uav) == GFX_STRICT_NOT_LIVE,
          "4c: depth-disabled UAV init (depth_enable=0) stays GFX_STRICT_NOT_LIVE");
    // 4e: Compute PSO
    ID3D12PipelineState *cs_p = make_cs_pso(&x.e, 159);
    CHECK(cs_p && !((GfxPso *)cs_p)->live_raster &&
          gfxPsoStrictReason((GfxPso *)cs_p) == GFX_STRICT_DISPATCH,
          "4e: compute PSO stays GFX_STRICT_DISPATCH");

    // Verify ui_2d, pfx_nodep, and init_uav actually strictly wait on submit (never skipped).
    ID3D12PipelineState *strict_cases[3] = { ui_2d, pfx_nodep, init_uav };
    uint32_t strict_ids[3] = { 156u, 157u, 158u };
    const D3D12_CPU_DESCRIPTOR_HANDLE *strict_rtvs[3] = { &rtv28, &rtv28, &rtv26_3[0] };
    const D3D12_CPU_DESCRIPTOR_HANDLE *strict_dsvs[3] = { NULL, &dsv55, &dsv20 };
    for (int i = 0; i < 3; i++) {
      GfxDropCounts sb0 = gfxDropCounts(x.gd);
      uint64_t sd0 = r863_draws();
      R863Release rel = { strict_ids[i], 60u };
      pthread_t rth;
      CHECK(pthread_create(&rth, NULL, r863_release_after, &rel) == 0, "4: release thread %d", i);
      uint64_t spent = 0;
      W12A_SUBMIT(strict_cases[i], 1u, strict_rtvs[i], strict_dsvs[i], spent);
      pthread_join(rth, NULL);
      GfxDropCounts sb1 = gfxDropCounts(x.gd);
      CHECK(spent >= 50000000ull && sb1.strict_wait_n == sb0.strict_wait_n + 1u &&
            sb1.live_budget_skipped == sb0.live_budget_skipped && r863_draws() == sd0 + 1u,
            "4: neg-control %d strictly waited (%llu ns) and ran without skipping",
            i, (unsigned long long)spent);
    }
#undef W12A_SUBMIT

    cs_p->v->Release(cs_p); init_uav->v->Release(init_uav); pfx_nodep->v->Release(pfx_nodep); ui_2d->v->Release(ui_2d);
    disp3d_r10->v->Release(disp3d_r10); disp3d_dw0->v->Release(disp3d_dw0); disp3d_dw1->v->Release(disp3d_dw1);
    uav3_3d->v->Release(uav3_3d); ord_3d->v->Release(ord_3d); msaa_3d->v->Release(msaa_3d); rt_3d->v->Release(rt_3d);
    ddh->v->Release(ddh); rdh->v->Release(rdh); ds20->v->Release(ds20); ds55->v->Release(ds55); rt28->v->Release(rt28);
    r863_destroy(&x);
    gfxBgPsoGfxPrewarmConfigForTest(1, 0);
  }

  if (g_fails == f0) printf("PASS test_pso_freeze_fixes\n");
}

// 1) Constants behind s_endpgm (as in the game's G-buffer mesh shaders, nrt=3 dsv=20 dw=1): live_raster=1; a branch into the middle of an instruction
// is still rejected. 2) s_swappc_b64 into a fetch shader is allowed in vertex shaders, not in pixel shaders. 3) A depth-tested scene draw whose
// vertex shader has buffer_store_dword (nrt=1 dsv=20 dw=0, stipple 0 and 1) is left out without a wait; with dsv=0, depth_enable=0 or vodka it is
// waited for.
static void test_stipple_and_cfg_raster(void) {
  unsigned f0 = g_fails;
  for (uint64_t f = 1; xnProf3dFrame() < 95; f++) xnProfNoteFrame(f, 100);
  gfxBgPsoGfxPrewarmConfigForTest(0, 0);

  R863Ctx x;
  CHECK(r863_init(&x, -1, 0, 1), "env");

  ID3D12Resource *rt28 = make_tex2d_format(&x.e, 0, 28);
  ID3D12Resource *ds20 = make_tex2d_format(&x.e, 1, 20);
  D3D12_DESCRIPTOR_HEAP_DESC rhd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 4};
  D3D12_DESCRIPTOR_HEAP_DESC dhd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV, .NumDescriptors = 1};
  void *rhp = NULL, *dhp = NULL;
  CHECK(rt28 && ds20 &&
        x.e.dev->v->CreateDescriptorHeap(x.e.dev, &rhd, &IID_ID3D12DescriptorHeap, &rhp) == S_OK &&
        x.e.dev->v->CreateDescriptorHeap(x.e.dev, &dhd, &IID_ID3D12DescriptorHeap, &dhp) == S_OK, "views");
  ID3D12DescriptorHeap *rdh = rhp, *ddh = dhp;
  UINT rstep = x.e.dev->v->GetDescriptorHandleIncrementSize(x.e.dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  D3D12_CPU_DESCRIPTOR_HANDLE r0, dsv20;
  rdh->v->GetCPUDescriptorHandleForHeapStart(rdh, &r0);
  ddh->v->GetCPUDescriptorHandleForHeapStart(ddh, &dsv20);
  D3D12_CPU_DESCRIPTOR_HANDLE rtv28 = r0;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv26_3[3] = { {r0.ptr + rstep}, {r0.ptr + 2u * rstep}, {r0.ptr + 3u * rstep} };
  x.e.dev->v->CreateRenderTargetView(x.e.dev, rt28, NULL, rtv28);
  for (int i = 0; i < 3; i++) x.e.dev->v->CreateRenderTargetView(x.e.dev, x.rt, NULL, rtv26_3[i]);
  x.e.dev->v->CreateDepthStencilView(x.e.dev, ds20, NULL, dsv20);

  // 1) Trailing const pool after s_endpgm (id=162) -> live_raster=1; mid-inst branch (id=163) -> !live_raster
  comp_set_hold(162, 1);
  ID3D12PipelineState *constpool_gbuf = make_w12a_pso(&x.e, 162, 4, 20u, 1, 1, 3u, 26u, 15u);
  ID3D12PipelineState *midbranch_bad  = make_w12a_pso(&x.e, 163, 4, 20u, 1, 1, 3u, 26u, 15u);
  CHECK(constpool_gbuf && ((GfxPso *)constpool_gbuf)->live_raster && !((GfxPso *)constpool_gbuf)->live_raster_uav &&
        !atomic_load(&((GfxPso *)constpool_gbuf)->stores_image) &&
        gfxPsoStrictReason((GfxPso *)constpool_gbuf) == GFX_STRICT_QUERY,
        "1: trailing const pool after s_endpgm (nrt=3 dsv=20 dw=1) is live_raster with img=0");
  CHECK(midbranch_bad && !((GfxPso *)midbranch_bad)->live_raster,
        "1: branch into interior of multi-word instruction is still rejected");

  // 2) s_swappc_b64 (id=164): allowed in VS (fetch shader), rejected in PS
  ID3D12PipelineState *vs_swappc = make_w12a_pso(&x.e, 164, 4, 20u, 1, 1, 1u, 26u, 15u);
  ID3D12PipelineState *ps_swappc = make_w12a_pso(&x.e, 165, 164, 20u, 1, 1, 1u, 26u, 15u);
  CHECK(vs_swappc && ((GfxPso *)vs_swappc)->live_raster && !((GfxPso *)vs_swappc)->live_raster_uav,
        "2: VS fetch-shader s_swappc_b64 is live_raster");
  CHECK(ps_swappc && !((GfxPso *)ps_swappc)->live_raster,
        "2: PS s_swappc_b64 is still rejected");

  // 3) 3D depth-tested scene color VS buffer_store_dword (id=123, nrt=1 dsv=20 dw=0)
  comp_set_hold(123, 1);
  ID3D12PipelineState *vs_uav_3d    = make_w12a_pso(&x.e, 123, 166, 20u, 1, 0, 1u, 26u, 15u);
  ID3D12PipelineState *vs_uav_nodsv = make_w12a_pso(&x.e, 123, 166, 0u,  0, 0, 1u, 26u, 15u);
  ID3D12PipelineState *vs_uav_nodep = make_w12a_pso(&x.e, 123, 166, 20u, 0, 0, 1u, 26u, 15u);
  CHECK(vs_uav_3d && ((GfxPso *)vs_uav_3d)->live_raster && ((GfxPso *)vs_uav_3d)->live_raster_uav &&
        !((GfxPso *)vs_uav_3d)->async_eligible && gfxPsoStrictReason((GfxPso *)vs_uav_3d) == GFX_STRICT_QUERY,
        "3: 3D depth-tested scene color VS buffer_store_dword is live_raster_uav");
  CHECK(vs_uav_nodsv && !((GfxPso *)vs_uav_nodsv)->live_raster &&
        vs_uav_nodep && !((GfxPso *)vs_uav_nodep)->live_raster,
        "3: VS buffer_store_dword with dsv=0 or depth_enable=0 stays strict");

  // 4) Cold stippled 3D draws (dw=0 & dw=1) on !live_raster PSOs (id=129 GDS op) skip asynchronously.
  comp_set_hold(129, 1);
  ID3D12PipelineState *nl_3d_dw0 = make_w12a_pso(&x.e, 129, 167, 20u, 1, 0, 1u, 26u, 15u);
  ID3D12PipelineState *nl_3d_dw1 = make_w12a_pso(&x.e, 129, 168, 20u, 1, 1, 3u, 26u, 15u);
  ID3D12PipelineState *nl_2d_ui  = make_w12a_pso(&x.e, 129, 169, 0u,  0, 0, 1u, 28u, 15u);
  ID3D12PipelineState *nl_nodep  = make_w12a_pso(&x.e, 129, 170, 20u, 0, 0, 1u, 26u, 15u);
  CHECK(nl_3d_dw0 && !((GfxPso *)nl_3d_dw0)->live_raster &&
        nl_3d_dw1 && !((GfxPso *)nl_3d_dw1)->live_raster,
        "4: GDS-op base PSOs have live_raster=0");

#define W12B_SUBMIT(PSO_EXPR, NRT_V, RTV_PTR, DSV_PTR, MASKED, OUT_NS) do { \
    void *ap_ = NULL, *lp_ = NULL; \
    CHECK(x.e.dev->v->CreateCommandAllocator(x.e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, &ap_) == S_OK && \
          x.e.dev->v->CreateCommandList(x.e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap_, NULL, &IID_ID3D12GraphicsCommandList6, &lp_) == S_OK, "list"); \
    ID3D12CommandAllocator *a_ = ap_; ID3D12GraphicsCommandList6 *cl_ = lp_; \
    D3D12_VIEWPORT vp_ = {0, 0, 64, 64, 0, 1}; D3D12_RECT sc_ = {0, 0, 64, 64}; \
    cl_->v->RSSetViewports(cl_, 1, &vp_); cl_->v->RSSetScissorRects(cl_, 1, &sc_); \
    cl_->v->OMSetRenderTargets(cl_, (NRT_V), (RTV_PTR), 0, (DSV_PTR)); \
    cl_->v->IASetPrimitiveTopology(cl_, 4); cl_->v->SetGraphicsRootSignature(cl_, x.e.rs); \
    if (MASKED) gfxSetSampleMaskX(cl_, 1); \
    cl_->v->SetPipelineState(cl_, (PSO_EXPR)); cl_->v->DrawInstanced(cl_, 3, 1, 0, 0); \
    CHECK(cl_->v->Close(cl_) == S_OK, "close"); \
    SubmitArgs sa_ = {.q = x.q, .cl = cl_}; \
    uint64_t t0_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); \
    submit_thread_fn(&sa_); \
    (OUT_NS) = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0_; \
    execDrain(x.e.exec); \
    cl_->v->Release(cl_); a_->v->Release(a_); \
  } while (0)

  // 5 draws whose compilers are held: a) constpool_gbuf (nrt=3 dsv=20 dw=1, stipple=1) b) vs_uav_3d (nrt=1 dsv=20 dw=0, stipple=0) c) vs_uav_3d
  // (nrt=1 dsv=20 dw=0, stipple=1) d) nl_3d_dw0 (!live_raster, dsv=20 dw=0, stipple=1) e) nl_3d_dw1 (!live_raster, dsv=20 dw=1, stipple=1)
  GfxDropCounts c0 = gfxDropCounts(x.gd);
  uint64_t d0 = r863_draws();
  uint64_t t_a = 0, t_b = 0, t_c = 0, t_d = 0, t_e = 0;
  W12B_SUBMIT(constpool_gbuf, 3u, rtv26_3,     &dsv20, 1, t_a);
  W12B_SUBMIT(vs_uav_3d,      1u, &rtv26_3[0], &dsv20, 0, t_b);
  W12B_SUBMIT(vs_uav_3d,      1u, &rtv26_3[0], &dsv20, 1, t_c);
  W12B_SUBMIT(nl_3d_dw0,      1u, &rtv26_3[0], &dsv20, 1, t_d);
  W12B_SUBMIT(nl_3d_dw1,      3u, rtv26_3,     &dsv20, 1, t_e);
  GfxDropCounts c1 = gfxDropCounts(x.gd);
  CHECK(t_a < 25000000ull && t_b < 25000000ull && t_c < 25000000ull &&
        t_d < 25000000ull && t_e < 25000000ull,
        "all 5 cold 3D draws returned immediately (%llu/%llu/%llu/%llu/%llu ns)",
        (unsigned long long)t_a, (unsigned long long)t_b, (unsigned long long)t_c,
        (unsigned long long)t_d, (unsigned long long)t_e);
  CHECK(c1.strict_wait_n == c0.strict_wait_n && r863_draws() == d0 &&
        c1.live_budget_skipped == c0.live_budget_skipped + 5u &&
        c1.live_budget_stipple_skipped == c0.live_budget_stipple_skipped + 4u,
        "0 strict waits, 5 live skips (4 stipple), 0 draws executed while cold");

  // Release compilers -> stipple variants finish asynchronously -> subsequent stippled draws RUN.
  comp_set_hold(162, 0); comp_set_hold(123, 0); comp_set_hold(129, 0);
  for (int k = 0; k < 5000 && (!gfxVariantReady((GfxPso *)nl_3d_dw0, VARIANT_STIPPLE) ||
                               !gfxVariantReady((GfxPso *)nl_3d_dw1, VARIANT_STIPPLE) ||
                               !gfxVariantReady((GfxPso *)constpool_gbuf, VARIANT_STIPPLE) ||
                               !gfxVariantReady((GfxPso *)vs_uav_3d, VARIANT_STIPPLE)); k++) usleep(1000);
  CHECK(gfxVariantHandle((GfxPso *)nl_3d_dw0, VARIANT_STIPPLE) != 0 &&
        gfxVariantHandle((GfxPso *)nl_3d_dw1, VARIANT_STIPPLE) != 0 &&
        gfxVariantHandle((GfxPso *)constpool_gbuf, VARIANT_STIPPLE) != 0 &&
        gfxVariantHandle((GfxPso *)vs_uav_3d, VARIANT_STIPPLE) != 0,
        "all async stipple variants compiled and published");
  uint64_t t_warm = 0;
  W12B_SUBMIT(nl_3d_dw0, 1u, &rtv26_3[0], &dsv20, 1, t_warm);
  CHECK(r863_draws() == d0 + 1u, "warm stippled 3D draw executes cleanly");

  // Negative controls: 2D UI stipple (dsv=0) and depth-disabled stipple (depth_enable=0) must strictly wait.
  comp_set_hold(169, 1);
  comp_set_hold(170, 1);
  ID3D12PipelineState *neg_psos[2] = { nl_2d_ui, nl_nodep };
  uint32_t neg_ids[2] = { 169u, 170u };
  const D3D12_CPU_DESCRIPTOR_HANDLE *neg_rtvs[2] = { &rtv28, &rtv26_3[0] };
  const D3D12_CPU_DESCRIPTOR_HANDLE *neg_dsvs[2] = { NULL, &dsv20 };
  for (int i = 0; i < 2; i++) {
    GfxDropCounts sb0 = gfxDropCounts(x.gd);
    uint64_t sd0 = r863_draws();
    R863Release rel = { neg_ids[i], 60u };
    pthread_t rth;
    CHECK(pthread_create(&rth, NULL, r863_release_after, &rel) == 0, "neg release thread %d", i);
    uint64_t spent = 0;
    W12B_SUBMIT(neg_psos[i], 1u, neg_rtvs[i], neg_dsvs[i], 1, spent);
    pthread_join(rth, NULL);
    GfxDropCounts sb1 = gfxDropCounts(x.gd);
    CHECK(spent >= 50000000ull && sb1.strict_wait_n == sb0.strict_wait_n + 1u &&
          sb1.live_budget_skipped == sb0.live_budget_skipped && r863_draws() == sd0 + 1u,
          "neg-control %d (2D/depth-disabled stipple) strictly waited (%llu ns) and ran",
          i, (unsigned long long)spent);
  }
#undef W12B_SUBMIT

  nl_nodep->v->Release(nl_nodep); nl_2d_ui->v->Release(nl_2d_ui);
  nl_3d_dw1->v->Release(nl_3d_dw1); nl_3d_dw0->v->Release(nl_3d_dw0);
  vs_uav_nodep->v->Release(vs_uav_nodep); vs_uav_nodsv->v->Release(vs_uav_nodsv); vs_uav_3d->v->Release(vs_uav_3d);
  ps_swappc->v->Release(ps_swappc); vs_swappc->v->Release(vs_swappc);
  midbranch_bad->v->Release(midbranch_bad); constpool_gbuf->v->Release(constpool_gbuf);
  ddh->v->Release(ddh); rdh->v->Release(rdh); ds20->v->Release(ds20); rt28->v->Release(rt28);
  r863_destroy(&x);

  {
    R863Ctx vx;
    CHECK(r863_init(&vx, -1, 1, 1), "vodka env");
    ID3D12PipelineState *v_uav = make_w12a_pso(&vx.e, 123, 166, 20u, 1, 0, 1u, 26u, 15u);
    CHECK(v_uav && !((GfxPso *)v_uav)->live_raster && !((GfxPso *)v_uav)->live_raster_uav,
          "vodka: VS buffer_store_dword stays strict");
    v_uav->v->Release(v_uav);
    r863_destroy(&vx);
  }
  gfxBgPsoGfxPrewarmConfigForTest(1, 0);
  if (g_fails == f0) printf("PASS test_stipple_and_cfg_raster\n");
}

// 3D pipelines before frame 90 are never waited for; a waited-for PSO is raised and promoted at once; .st.classes come later while pso_waiters > 0;
// speculative and demanded pso_ms are counted apart.
static void test_live_zero_wait_pre_f90(void) {
  const uint32_t f0 = g_fails;
  CHECK(xnProf3dFrame() >= 1 && xnProf3dFrame() < 90,
        "1: runs on active 3D frame before 90 (got %llu)", (unsigned long long)xnProf3dFrame());
  // (a) Positive control: default live_budget_ms == -1 must not stall ExecuteCommandLists on 3D frame < 90.
  {
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "1a: env");
    CHECK(x.gd->live_budget_ms == -1, "1a: default live_budget_ms=-1");
    comp_set_hold(170, 1);
    ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 170, 171, 3, 0, 0, 26);
    CHECK(cold && ((GfxPso *)cold)->live_raster, "1a: 3D scene PSO is live_raster");
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t d0 = r863_draws();
    uint64_t spent = r863_submit_draw(&x, cold);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    comp_wait_started(170);
    CHECK(spent < 15000000ull && c1.live_budget_wait_ns == c0.live_budget_wait_ns,
          "1a: default budget has 0 ns live wait even on 3D frame < 90 (spent=%llu ns)",
          (unsigned long long)spent);
    CHECK(c1.live_wait_skipped == c0.live_wait_skipped + 1 && c1.live_wait_cnt == c0.live_wait_cnt &&
          c1.live_budget_skipped == c0.live_budget_skipped + 1 && r863_draws() == d0,
          "1a: cold live draw skipped without stalling; async live compile queued");
    comp_set_hold(170, 0);
    r863_wait_ready((GfxPso *)cold);
    d0 = r863_draws();
    (void)r863_submit_draw(&x, cold);
    CHECK(r863_draws() == d0 + 1 && gfxDropCounts(x.gd).live_budget_skipped == c1.live_budget_skipped,
          "1a: compiled draw renders on next frame");
    // Safety negative control: non-live UAV shader (123 -> !live_raster) is never skipped on 3D frame < 90.
    ID3D12PipelineState *strict_uav = make_gfx_pso_format(&x.e, 172, 123, 3, 0, 0, 26);
    CHECK(strict_uav && !((GfxPso *)strict_uav)->live_raster, "1a: non-DSV UAV stays strict");
    GfxDropCounts cu0 = gfxDropCounts(x.gd);
    uint64_t du0 = r863_draws();
    (void)r863_submit_draw(&x, strict_uav);
    CHECK(r863_draws() == du0 + 1 && gfxDropCounts(x.gd).live_budget_skipped == cu0.live_budget_skipped,
          "1a: safety neg control: non-live UAV draw never skipped");
    strict_uav->v->Release(strict_uav);
    cold->v->Release(cold);
    r863_destroy(&x);
  }
  // (b) Negative control: explicit live_budget_ms 48 still enforces bounded wait on 3D frame < 90.
  {
    R863Ctx x;
    CHECK(r863_init(&x, 48, 0, 1), "1b: env");
    comp_set_hold(173, 1);
    ID3D12PipelineState *cold = make_gfx_pso_format(&x.e, 173, 171, 3, 0, 0, 26);
    GfxDropCounts c0 = gfxDropCounts(x.gd);
    uint64_t spent = r863_submit_draw(&x, cold);
    GfxDropCounts c1 = gfxDropCounts(x.gd);
    CHECK(spent >= 47000000ull && c1.live_wait_cnt == c0.live_wait_cnt + 1 &&
          c1.live_wait_skipped == c0.live_wait_skipped,
          "1b: neg control: explicit live_budget_ms 48 still waits (spent=%llu ns)",
          (unsigned long long)spent);
    comp_set_hold(173, 0);
    r863_wait_ready((GfxPso *)cold);
    cold->v->Release(cold);
    r863_destroy(&x);
  }
  if (g_fails == f0) printf("PASS test_live_zero_wait_pre_f90\n");
}

static void test_pso_zero_stall(void) {
  const uint32_t f0 = g_fails;
  for (uint64_t f = 1; xnProf3dFrame() < 95; f++) xnProfNoteFrame(f, 100);

  // 2: PSO A is held in bgPwWorker (pw_compiling==1) and a batch [A, B] submitted, B not built: B must compile at once on an urgent worker while A is
  // held, and A is raised with bg_urgent=1.
  {
    gfxBgPsoIdleCsConfigForTest(0xffffffffu);
    gfxBgPsoGfxPrewarmConfigForTest(1, 4096u);
    gfxBgPsoStrictPrewarmConfigForTest(1, 8192u);
    gfxPsoIdleSetMemPressure(1);
    R863Ctx x;
    CHECK(r863_init(&x, -1, 0, 1), "2: env");
    comp_set_hold(174, 1);
    ID3D12PipelineState *pso_a = make_gfx_pso_format(&x.e, 174, 129, 3, 0, 0, 26); // strict (!live_raster, dsv=0)
    CHECK(pso_a && !((GfxPso *)pso_a)->live_raster, "2: A is strict");
    gfxBgPsoIdleTick();
    comp_wait_started(174);
    CHECK(atomic_load(&((GfxPso *)pso_a)->pw_compiling) >= 1u, "2: bgPwWorker compiling A");

    // Create genuinely cold strict PSO B with idle prewarm paused so B is not already compiling.
    gfxPwPauseForTest(1);
    ID3D12PipelineState *pso_b = make_gfx_pso_format(&x.e, 175, 129, 3, 0, 0, 26);
    CHECK(pso_b && !((GfxPso *)pso_b)->live_raster && atomic_load(&((GfxPso *)pso_b)->pw_compiling) == 0u,
          "2: B is genuinely cold strict");

    void *ap = NULL, *lp = NULL;
    CHECK(x.e.dev->v->CreateCommandAllocator(x.e.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
          &IID_ID3D12CommandAllocator, &ap) == S_OK, "2: alloc");
    CHECK(x.e.dev->v->CreateCommandList(x.e.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ap, NULL,
          &IID_ID3D12GraphicsCommandList6, &lp) == S_OK, "2: list");
    ID3D12CommandAllocator *ca = ap;
    ID3D12GraphicsCommandList6 *cl = lp;
    D3D12_VIEWPORT vp = {0, 0, 64, 64, 0, 1};
    D3D12_RECT sc = {0, 0, 64, 64};
    cl->v->RSSetViewports(cl, 1, &vp);
    cl->v->RSSetScissorRects(cl, 1, &sc);
    cl->v->OMSetRenderTargets(cl, 1, &x.rtv, 0, NULL);
    cl->v->IASetPrimitiveTopology(cl, 4);
    cl->v->SetGraphicsRootSignature(cl, x.e.rs);
    cl->v->SetPipelineState(cl, pso_a);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    cl->v->SetPipelineState(cl, pso_b);
    cl->v->DrawInstanced(cl, 3, 1, 0, 0);
    CHECK(cl->v->Close(cl) == S_OK, "2: close");

    const uint64_t j0 = gfxDropCounts(x.gd).strict_joined_lowqos;
    R8668bSubmitWait sw = { .q = x.q, .cl = cl };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, r8668b_submit_fn, &sw) == 0, "2: submit thread");
    wait_pso_waiters(&x.e, 1);

    // B must finish compiling while A is still held in bgPwWorker.
    for (int k = 0; k < 2000 && atomic_load(&((GfxPso *)pso_b)->lazy_pending); k++) usleep(1000);
    CHECK(!atomic_load(&((GfxPso *)pso_b)->lazy_pending),
          "2: cold strict PSO B compiled immediately without waiting on pw_compiling PSO A");
    CHECK(atomic_load(&((GfxPso *)pso_a)->bg_urgent) == 1, "2: A marked bg_urgent=1");

    comp_set_hold(174, 0);
    gfxPwPauseForTest(0);
    pthread_join(th, NULL);
    execDrain(x.e.exec);
    CHECK(gfxDropCounts(x.gd).strict_joined_lowqos > j0, "2: strict_joined_lowqos incremented");
    cl->v->Release(cl); ca->v->Release(ca);
    pso_b->v->Release(pso_b); pso_a->v->Release(pso_a);
    gfxBgPsoStop(x.gd);
    r863_destroy(&x);
  }

  // Part 3: Deferred .st.classes loading while d->pso_waiters > 0 + drain + zero-leak destroy
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "3: env");
    GfxDevice *gd = (GfxDevice *)e.dev;
    comp_set_msc_abi(176, 1);
    comp_set_msc_abi(177, 1);
    comp_set_msc_abi(178, 1);

    // (3a) With pso_waiters > 0: psoClassRun stashes .st.classes instead of running inline on urgent worker.
    ID3D12PipelineState *p1 = make_cs_pso(&e, 176);
    const uint64_t def0 = gfxPsoClassDeferredForTest();
    const uint64_t drn0 = gfxPsoClassDrainedForTest();
    atomic_store_explicit(&gd->pso_waiters, 1u, memory_order_release);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)p1, "W14C_Defer") == S_OK, "3a: compile p1");
    CHECK(gfxPsoClassDeferredForTest() == def0 + 1u && gfxPsoClassDrainedForTest() == drn0,
          "3a: .st.classes deferred while pso_waiters > 0 (def=%llu drn=%llu)",
          (unsigned long long)(gfxPsoClassDeferredForTest() - def0),
          (unsigned long long)(gfxPsoClassDrainedForTest() - drn0));

    // Once pso_waiters drops to 0, draining completes the stashed .st.classes load.
    atomic_store_explicit(&gd->pso_waiters, 0u, memory_order_release);
    gfxPsoDrainDeferredClasses(gd);
    CHECK(gfxPsoClassDrainedForTest() == drn0 + 1u,
          "3a: deferred .st.classes drained once pso_waiters == 0");

    // (3b) Negative control: with pso_waiters == 0, .st.classes runs inline (not deferred).
    ID3D12PipelineState *p2 = make_cs_pso(&e, 177);
    const uint64_t def1 = gfxPsoClassDeferredForTest();
    CHECK(gfxPsoEnsure(gd, (GfxPso *)p2, "W14C_Inline") == S_OK, "3b: compile p2");
    CHECK(gfxPsoClassDeferredForTest() == def1,
          "3b: neg control: pso_waiters == 0 runs .st.classes inline without deferring");

    // (3c) Teardown/destroy safety: stash while pso_waiters > 0, then destroy PSO before draining (0 leaks under ASan!).
    ID3D12PipelineState *p3 = make_cs_pso(&e, 178);
    const uint64_t def2 = gfxPsoClassDeferredForTest();
    atomic_store_explicit(&gd->pso_waiters, 1u, memory_order_release);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)p3, "W14C_LeakCheck") == S_OK, "3c: compile p3");
    CHECK(gfxPsoClassDeferredForTest() == def2 + 1u, "3c: p3 stashed");
    atomic_store_explicit(&gd->pso_waiters, 0u, memory_order_release);
    p3->v->Release(p3); // destroys p3 while still on g_cls_defer_head -> clsDeferDestroy frees cleanly.
    // (3d) The end of a real wait hands what was parked to a utility worker; no other build comes to load it.
    ID3D12PipelineState *p4 = make_cs_pso(&e, 176);
    ID3D12PipelineState *cold = make_cs_pso(&e, 182);   // nobody builds it: the wait runs into its limit
    const uint64_t def3 = gfxPsoClassDeferredForTest(), drn3 = gfxPsoClassDrainedForTest();
    atomic_store_explicit(&gd->pso_waiters, 1u, memory_order_release);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)p4, "W14C_Wake") == S_OK, "3d: compile p4");
    CHECK(gfxPsoClassDeferredForTest() == def3 + 1u, "3d: p4 stashed");
    atomic_store_explicit(&gd->pso_waiters, 0u, memory_order_release);
    GfxPsoWaitItem wi = {.pso = (GfxPso *)cold};
    gfxPwPauseForTest(1);
    CHECK(!gfxPsoWaitAll(gd, &wi, 1, 0, 20, NULL), "3d: the wait for the cold pipeline times out");
    CHECK(gfxPsoClassDrainedForTest() == drn3, "3d: the waiting thread itself loads nothing");
    gfxPwPauseForTest(0);
    for (int i = 0; i < 2000 && gfxPsoClassDrainedForTest() < drn3 + 1u; i++) usleep(1000);
    CHECK(gfxPsoClassDrainedForTest() == drn3 + 1u, "3d: p4's version loaded after the wait (got %llu)",
          (unsigned long long)(gfxPsoClassDrainedForTest() - drn3));
    cold->v->Release(cold);
    p4->v->Release(p4);
    p2->v->Release(p2);
    p1->v->Release(p1);
    comp_set_msc_abi(176, 0);
    comp_set_msc_abi(177, 0);
    comp_set_msc_abi(178, 0);
    env_destroy(&e);
  }

  // Part 4: psoNoteProfCompile: unpromoted GFX_PRIO_SPEC -> spec bucket; promoted & urgent -> pso_ms
  {
    Env e;
    CHECK(env_init(&e, EXEC_CHECK_FATAL), "4: env");
    GfxDevice *gd = (GfxDevice *)e.dev;
    XnFrameProf fp;
    xnProfSnapshotFrame(&fp); // clear window
    uint64_t sp_ns0 = 0, sp_cnt0 = 0;
    xnProfSpecPsoTotals(&sp_ns0, &sp_cnt0);

    // (4a) Unpromoted GFX_PRIO_SPEC prewarm (g_pw_prewarm_q) must not pollute pso_ms/pso_cnt.
    ID3D12PipelineState *sp = make_cs_pso(&e, 179);
    gfxPsoCompileScope(GFX_PRIO_SPEC, (GfxPso *)sp);
    CHECK(gfxPsoTryPrewarm(gd, (GfxPso *)sp) == S_OK, "4a: prewarm");
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    xnProfSnapshotFrame(&fp);
    uint64_t sp_ns1 = 0, sp_cnt1 = 0;
    xnProfSpecPsoTotals(&sp_ns1, &sp_cnt1);
    CHECK(fp.pso_cnt == 0 && fp.pso_ns == 0 && sp_cnt1 == sp_cnt0 + 1u,
          "4a: unpromoted GFX_PRIO_SPEC prewarm routed to spec bucket (pso_cnt=%llu spec_delta=%llu)",
          (unsigned long long)fp.pso_cnt, (unsigned long long)(sp_cnt1 - sp_cnt0));

    // (4b) Negative control: promoted GFX_PRIO_SPEC prewarm (bg_urgent==1, strict wait joined!) must stay in pso_ms.
    ID3D12PipelineState *pr = make_cs_pso(&e, 180);
    atomic_store_explicit(&((GfxPso *)pr)->bg_urgent, 1, memory_order_release);
    gfxPsoCompileScope(GFX_PRIO_SPEC, (GfxPso *)pr);
    CHECK(gfxPsoTryPrewarm(gd, (GfxPso *)pr) == S_OK, "4b: promoted prewarm");
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    xnProfSnapshotFrame(&fp);
    CHECK(fp.pso_cnt == 1u, "4b: neg control: promoted prewarm counted in pso_ms (cnt=%llu)",
          (unsigned long long)fp.pso_cnt);

    // (4c) Negative control: urgent demand compile must stay in pso_ms.
    ID3D12PipelineState *dm = make_cs_pso(&e, 181);
    gfxPsoCompileScope(GFX_PRIO_URGENT, (GfxPso *)dm);
    CHECK(gfxPsoEnsure(gd, (GfxPso *)dm, "W14C_Demand") == S_OK, "4c: demand compile");
    gfxPsoCompileScope(GFX_PRIO_URGENT, NULL);
    xnProfSnapshotFrame(&fp);
    CHECK(fp.pso_cnt == 1u, "4c: neg control: urgent demand compile counted in pso_ms (cnt=%llu)",
          (unsigned long long)fp.pso_cnt);

    dm->v->Release(dm);
    pr->v->Release(pr);
    sp->v->Release(sp);
    env_destroy(&e);
  }
  gfxBgPsoGfxPrewarmConfigForTest(1, 0);
  if (g_fails == f0) printf("PASS test_pso_zero_stall\n");
}

int main(int argc, char **argv) {
  g_xn_unready_wait = 0;   // most tests here look at what happens without this wait; it has a block of its own
  if (argc > 1 && strcmp(argv[1], "--f4-key-probe") == 0) {
    return run_f4_key_probe(argc > 2 ? argv[2] : "");
  }
  // The test shaders must always reach our mock shaderCompile and never the stage cache on disk, and the converter's lock is off, or shaders held on
  // several workers would block each other.
  setenv("XNATIVE_NO_STAGE_CACHE", "1", 1);
  setenv("XNATIVE_SKIP_UNREADY_DRAWS", "1", 1);   // test_no_skipped_draws covers the default
  setenv("XNATIVE_MSC_CS", "0", 1);
  setenv("XNATIVE_MSC_VS", "0", 1);
  setenv("XNATIVE_MSC_PS", "0", 1);
  setenv("XNATIVE_MSC_MESH", "0", 1);

  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    return run_neg_control();
  }
  if (argc > 1 && strcmp(argv[1], "--queries") == 0) {
    test_visibility_queries();
    printf("test_pso_gate --queries: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--r86-91a") == 0) {
    test_stencil_without_stencil_plane();
    printf("test_pso_gate --r86-91a: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--w12a") == 0) {
    test_pso_freeze_fixes();
    printf("test_pso_gate --w12a: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--w12b-stipple") == 0) {
    test_stipple_and_cfg_raster();
    printf("test_pso_gate --w12b-stipple: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--w14c") == 0) {
    xnProfNoteFrame(1, 100);
    test_live_zero_wait_pre_f90();
    test_pso_zero_stall();
    printf("test_pso_gate --w14c: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--r86-68b") == 0) {
    test_pso_fixes(0);
    printf("test_pso_gate --r86-68b: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  if (argc > 1 && strcmp(argv[1], "--neg-r86-68b") == 0) {
    return test_pso_fixes(1);
  }

  if (argc > 1 && strcmp(argv[1], "--live-fallback") == 0) {
    // Native binding is process-wide and cached on first use.
    setenv("XNATIVE_GPUC2", "1", 1);
    setenv("XNATIVE_NATIVE_BIND", "1", 1);
    test_live_budget(1);
    printf("test_pso_gate --live-fallback: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails != 0;
  }
  test_a_and_b_cold_gate_and_unlocked_wait();
  test_c_urgent_promotion();
  test_bg_normal_cap();    // the cap on compiles nobody waits for, their QoS, promotion
  test_d_k3_fail_loud();
  test_e_q2_exec_fail_loud();
  test_g_shared_cold_gfx_pso_and_resubmit();
  test_h_rect_variant_consistency();
  test_i_remap_ordering_while_gated();
  test_j_stage_cache_key_f4(argv[0]);
  test_k_worklist_precompile_f5();
  test_l_d11_pso_refusal_event_fence_and_queue_reuse();
  test_m_bounded_pso_wait_per_queue_isolation_and_d11();
  test_n_x11_compile_latency_log();
  test_o_clock_overlap_prewait_and_teardown_quiesce();
  test_p_r3_regressions();
  test_q_r4_regressions();
  test_target_variants();
  test_worklist_torn();
  test_selective_prewarm();
  test_packed_prewarm();
  test_async_pso();
  test_live_budget(0);
  test_live_zero_wait_pre_f90(); // Runs before 3D frame 90.
  test_r85_idle_cs_prewarm();   // last: moves the 3D frame counter past 90
  test_rect_form_made_ahead();  // after it: needs the counter past 90 too
  test_no_skipped_draws();
  test_visibility_queries();
  test_pso();             // needs the 3D frame past 90
  test_pso_fixes(0);    // All 4 [PSO_STRICT_WAIT] freeze fixes (needs 3D frame past 90)
  test_stencil_without_stencil_plane(); // StencilEnable without stencil plane is no-op
  test_pso_freeze_fixes(); // raised QoS; depth-tested 3D and UAV shaders left out
  test_stipple_and_cfg_raster(); // stippled 3D left out; constants behind the program; vertex shader stores
  test_pso_zero_stall();   // raise and promote at once, .classes later, pso_ms accounting

  if (g_fails != 0) {
    fprintf(stderr, "TEST FAIL: test_pso_gate: %u checks, %u failures\n", g_checks, g_fails);
    return 1;
  }
  printf("test_pso_gate: %u checks, 0 failures\n", g_checks);
  return 0;
}

// AS_CHECK (src/exec/exec_as_check.inc) is off here: gfx_queue.c only names these.
uint32_t g_xn_as_check;
void execAsHomeNote(const XnAsHomeJob *j, uint32_t n) { (void)j; (void)n; }
// As in gfx_mock_backend.c, which this test doesn't link.
__attribute__((weak)) uint32_t execNbLearnInto(const char *path) { (void)path; return 0u; }
__attribute__((weak)) int shaderReadsFormats(const uint8_t *code, size_t len) { (void)code; (void)len; return 0; }
