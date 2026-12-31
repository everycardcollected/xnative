// What memory shows after a write, on real Metal 4 with the whole library (gfx, mem, tex, exec, coherence.rs, the shader translator): CPU stores,
// copies, clears, unordered writes, barriers, page edits and DirectStorage against samples and reads on the same and other queues. The H check with a
// write-back left out must notice it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <ctype.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "gfx.h"
#include "gfx_internal.h"
#include "mem_limit.h"
#include "exec_dev.h"
#include "xn_h.h"
#include "xn_ledger.h"
#include "xn_ra.h"
#include "xn_tm_free.h"
#include "xn_tm_game.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)

static _Atomic int g_exec_faults = 0;
static _Atomic int g_gfx_faults = 0;
static _Atomic uint64_t g_last_ended = 0;
static void *g_dev = NULL;
static Tex *g_tex = NULL;
static Exec *g_exec = NULL;
static const char *g_only;   // argument 2: run the F cases that start with this
#define ON(x) (!g_only || !strncmp(g_only, x, strlen(g_only) > 2 && isdigit((unsigned char)g_only[2]) ? 3 : 2))
static int g_caught;   // cases that failed the way their planted fault makes them fail, and not for another reason
static int g_late;     // argument "late": planted fault, GPU writes to a copy's memory are not reported; the F8 and F9 cases must fail
static int g_hole;     // argument "hole": planted fault, unmaps are announced as if no work could overtake them; only the F10 cases run, and both must fail
static int g_nobytes;   // argument 2 "F1x": F1 without the dispatches of f_bytes before the return
static int g_early;   // argument "early": the planted fault, storage goes back without asking the GPU; the F6 cases must fail
static XnTmGame *g_tm = NULL;   // argument "new": the texture memory owner has the read-only textures, as in the game

static void on_exec_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_exec_faults, 1);
  fprintf(stderr, "  [EXEC FAULT %s] %s\n", name, detail);
}
static void on_gfx_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_gfx_faults, 1);
  fprintf(stderr, "  [GFX FAULT %s] %s\n", name, detail);
}
static void on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx;
  uint64_t cur = atomic_load_explicit(&g_last_ended, memory_order_relaxed);
  while (ticket > cur &&
         !atomic_compare_exchange_weak_explicit(&g_last_ended, &cur, ticket,
                                                memory_order_release, memory_order_relaxed)) {}
  if (g_dev) gfxEnded(g_dev, ticket, failed);
}
static uint32_t on_mapped(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                          GpuConvertJob *jobs, uint32_t max) {
  (void)ctx;
  uint32_t mine = 0;
  if (g_tm && (mine = xnTmGameMapped(g_tm, va, pages, n, jobs, max)) > max) return mine;
  const uint32_t old = g_tex ? texMapped(g_tex, va, pages, n, jobs + mine, max - mine) : 0;
  if (g_tm && old <= max - mine) xnTmGameMappedDone(g_tm);
  return mine + old;
}
static void on_edit_queued(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n) {
  (void)ctx;
  if (g_tm && g_hole && n && pages[0] == MEM_NONE) xnTmEditQueuedInOrder(xnTmGameOwner(g_tm), va, pages, n);
  else if (g_tm) xnTmGameEditQueued(g_tm, va, pages, n);
}
static uint64_t on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  (void)ctx;
  return execConvertSync(g_exec, jobs, n);
}

static void on_alarm(int sig) {
  (void)sig;
  const char msg[] = "[FAIL] test_coh_litmus deadline exceeded (hang!)\n";
  (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
  _exit(2);
}

static uint32_t mix32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  return x ^ (x >> 16);
}

// 4KB_S tile pixel offset inside a 32x32 RGBA8 tile (4096 bytes).
static uint32_t tile4ks_off(uint32_t x, uint32_t y) {
  const uint32_t ord[10] = {x >> 4, y >> 4, x >> 3, y >> 3, x >> 2, y >> 2, y >> 1, y, x >> 1, x};
  uint32_t p = 0;
  for (int i = 0; i < 10; i++) p = (p << 1) | (ord[i] & 1u);
  return p * 4u;
}

typedef struct {
  uint64_t src_va;
  uint64_t dst_va;
  uint32_t mode;
  uint32_t row;
  uint32_t width;
  uint32_t height;
  uint32_t salt;
  uint32_t flag;
} LitmusArgs;

typedef struct {
  id<MTLDevice> mtl;
  Mem *mem;
  Tex *tex;
  Exec *exec;
  ID3D12Device2 *dev;
  ID3D12CommandQueue *q0;
  ID3D12CommandQueue *q1;
  ID3D12Fence *fence;
  uint64_t fence_val;
  ID3D12CommandAllocator *alloc0;
  ID3D12CommandAllocator *alloc1;
  ID3D12DescriptorHeap *view_heap;
  ID3D12DescriptorHeap *rtv_heap;
  ExecHandle pipe;
  uint64_t base_va;     // 16 virtual pages reserved
  uint32_t phys_base;   // 16 physical pages allocated
  uint64_t scratch_va;  // page 0..1: scratch/upload/readback/label
  uint32_t next_view;
  uint32_t next_rtv;
  int passed;
  int failed;
} Env;

static jmp_buf *g_case;   // the case that runs now; NULL: die_msg ends the program
static pthread_t g_case_thread;
static char g_case_why[192];
static void die_msg(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die_msg(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  char why[160];
  vsnprintf(why, sizeof why, fmt, ap);
  va_end(ap);
  fprintf(stderr, "[FATAL] %s\n", why);
  if (g_case && pthread_equal(g_case_thread, pthread_self())) {   // costs this case only, as a failure
    snprintf(g_case_why, sizeof g_case_why, "NOT RUN, its setup failed: %.140s", why);
    longjmp(*g_case, 1);
  }
  exit(memLimitRc(1));
}

// For the memory limit, at a memLimitCheck(). Every case waits on this one fence only, and for values far below this one. The scan
// thread goes first: it sends work of its own.
static Env *g_limit_env;
static int limit_idle(uint64_t ns) {
  Env *e = g_limit_env;
  C(e->fence, Signal, 1ull << 62);
  if (g_tm) xnTmGameStop(g_tm);
  return execWaitIdleNoFault(e->exec, ns) || execIsDead(e->exec);   // a dead one takes nothing more
}

static void mem_write(Env *e, uint64_t va, const void *src, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(e->mem, va, n, MEM_W, &bad);
  if (!p) die_msg("memHostBegin(W, 0x%llx, %zu) failed at 0x%llx", (unsigned long long)va, n, (unsigned long long)bad);
  memcpy(p, src, n);
  memHostEnd(e->mem, va, n);
}

static void mem_read(Env *e, uint64_t va, void *dst, size_t n) {
  uint64_t bad = 0;
  void *p = memHostBegin(e->mem, va, n, MEM_R, &bad);
  if (!p) die_msg("memHostBegin(R, 0x%llx, %zu) failed at 0x%llx", (unsigned long long)va, n, (unsigned long long)bad);
  memcpy(dst, p, n);
  memHostEnd(e->mem, va, n);
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(ID3D12Device2 *dev, ID3D12DescriptorHeap *h, uint32_t i) {
  D3D12_CPU_DESCRIPTOR_HANDLE r; D3D12_DESCRIPTOR_HEAP_DESC d;
  C(h, GetCPUDescriptorHandleForHeapStart, &r);
  C(h, GetDesc, &d);
  r.ptr += (uint64_t)i * C(dev, GetDescriptorHandleIncrementSize, d.Type);
  return r;
}

static uint32_t make_srv_row(Env *e, ID3D12Resource *res) {
  uint32_t slot = e->next_view++;
  C(e->dev, CreateShaderResourceView, res, NULL, cpu_at(e->dev, e->view_heap, slot));
  D3D12_GPU_DESCRIPTOR_HANDLE gh;
  C(e->view_heap, GetGPUDescriptorHandleForHeapStart, &gh);
  uint32_t inc = C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  uint32_t iw[8] = {0};
  mem_read(e, gh.ptr + (uint64_t)slot * inc, iw, sizeof iw);
  return iw[4] & 0xffffffu;
}

static uint32_t make_uav_row(Env *e, ID3D12Resource *res) {
  uint32_t slot = e->next_view++;
  C(e->dev, CreateUnorderedAccessView, res, NULL, NULL, cpu_at(e->dev, e->view_heap, slot));
  D3D12_GPU_DESCRIPTOR_HANDLE gh;
  C(e->view_heap, GetGPUDescriptorHandleForHeapStart, &gh);
  uint32_t inc = C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  uint32_t iw[8] = {0};
  mem_read(e, gh.ptr + (uint64_t)slot * inc, iw, sizeof iw);
  return iw[4] & 0xffffffu;
}

static void sync_tex(Env *e) {
  GpuConvertJob jobs[128];
  for (;;) {
    uint32_t n = texSync(e->tex, jobs, 128);
    if (!n) break;
    execConvertMaintUpload(e->exec, jobs, n < 128 ? n : 128);
  }
  texHanded(e->tex);
  if (g_tm) g_xn_tm_ops->sync(g_tm);
}

static void run_litmus_kernel(Env *e, uint32_t q, const LitmusArgs *args, int do_sync, int do_drain) {
  memLimitCheck();
  if (do_sync) sync_tex(e);
  // execSubmit keeps the pointer: a stream and what it points to must live until its work has run. No case has 64 in flight.
  static struct { ExecOp op; ExecDispatch disp; ExecBind bind; ExecStream s; LitmusArgs args; } ring[64];
  static uint32_t next;
  __typeof__(&ring[0]) k = &ring[next++ % 64u];
  k->args = *args;
  k->op = (ExecOp){EXEC_OP_DISPATCH, 0};
  k->disp = (ExecDispatch){
    .pipeline = e->pipe,
    .count = {(args->width + 7u) / 8u, (args->height + 7u) / 8u, 1u},
  };
  if (k->disp.count[0] == 0) k->disp.count[0] = 1;
  if (k->disp.count[1] == 0) k->disp.count[1] = 1;
  k->bind = (ExecBind){.compute = {.user_at = 0, .user_words = (uint32_t)(sizeof(*args) / 4)}};
  k->s = (ExecStream){
    .version = EXEC_VERSION,
    .nops = 1, .ops = &k->op,
    .ndispatches = 1, .dispatches = &k->disp,
    .nbinds = 1, .binds = &k->bind,
    .upload = (const uint8_t *)&k->args, .upload_bytes = sizeof(*args),
  };
  ExecRefusal ref;
  if (execCheckWith(e->exec, &k->s, &ref, 1)) die_msg("execCheckWith failed: %s", ref.what);
  if (!execSubmit(e->exec, q, &k->s)) die_msg("execSubmit(q=%u) failed", q);
  if (do_drain) execDrain(e->exec);
}

static void sample_tex_pixels(Env *e, uint32_t q, uint32_t row, uint32_t w, uint32_t h, uint32_t *out, int do_sync) {
  uint64_t out_va = e->scratch_va + 32768ull;
  uint32_t poison[1024];
  for (uint32_t i = 0; i < w * h && i < 1024; i++) poison[i] = 0xdeadbeefu;
  mem_write(e, out_va, poison, (size_t)w * h * 4u);
  LitmusArgs a = {.dst_va = out_va, .mode = 0, .row = row, .width = w, .height = h};
  run_litmus_kernel(e, q, &a, do_sync, 1);
  mem_read(e, out_va, out, (size_t)w * h * 4u);
}

static ID3D12Resource *place_tex(Env *e, uint64_t va, uint32_t w, uint32_t h, uint32_t layout, uint32_t flags) {
  D3D12_RESOURCE_DESC td = {
    .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
    .Width = w, .Height = h, .DepthOrArraySize = 1, .MipLevels = 1,
    .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
    .Layout = layout, .Flags = flags,
  };
  ID3D12Resource *res = NULL;
  HRESULT hr = gfxCreatePlacedResourceAtVa(e->dev, va, &td, 0, NULL, &IID_ID3D12Resource, (void **)&res);
  if (hr != S_OK || !res) die_msg("gfxCreatePlacedResourceAtVa(0x%llx, %ux%u, layout=0x%x) hr=0x%x",
                                  (unsigned long long)va, w, h, layout, (unsigned)hr);
  return res;
}

static void map_pages(Env *e, uint32_t vpage_idx, const uint32_t *phys, uint32_t n) {
  uint64_t va = e->base_va + (uint64_t)vpage_idx * MEM_PAGE;
  MemErr me = memMap(e->mem, va, phys, n, MEM_R | MEM_W);
  if (me != MEM_OK) die_msg("memMap: %s", memText(me));
  ExecMap em = {.va = va, .first_page = 0, .pages = n};
  memLimitCheck();
  if (gfxQueueMapPages(e->q0, &em, 1, phys, n, NULL, NULL) != S_OK) die_msg("gfxQueueMapPages failed");
  execDrain(e->exec);
}

static void record_res(Env *e, const char *name, int ok, const char *detail) {
  if (ok) {
    e->passed++;
    printf("  [PASS] %s%s%s\n", name, detail && *detail ? " — " : "", detail ? detail : "");
  } else {
    e->failed++;
    printf("  [FAIL] %s%s%s\n", name, detail && *detail ? " — " : "", detail ? detail : "");
  }
  fflush(stdout);
}

// Runs one case (or group). A setup that fails is recorded as a failure under `name`, and the next case runs.
static void run_case(Env *e, const char *name, void (^body)(void)) {
  memLimitCheck();
  jmp_buf here, *const outer = g_case;
  g_case_thread = pthread_self();
  g_case = &here;
  if (setjmp(here)) record_res(e, name, 0, g_case_why); else body();
  g_case = outer;
}

// L1: CPU store -> GPU sample (both linear mode=0 and tiled mode=5)
static void test_L1_cpu_store_to_gpu_sample(Env *e) {
  uint64_t va_lin = e->base_va + 2 * MEM_PAGE;
  uint64_t va_til = e->base_va + 3 * MEM_PAGE;
  // Linear 16x4 (pitch 256 -> 1024B), Tiled 32x32 (4KB_S -> 4096B)
  uint8_t lin_buf[1024];
  memset(lin_buf, 0, sizeof lin_buf);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++) {
      uint32_t v = mix32(0x1100u + y * 16u + x);
      memcpy(lin_buf + y * 256u + x * 4u, &v, 4);
    }
  mem_write(e, va_lin, lin_buf, sizeof lin_buf);

  uint8_t til_buf[4096];
  memset(til_buf, 0, sizeof til_buf);
  for (uint32_t y = 0; y < 32; y++)
    for (uint32_t x = 0; x < 32; x++) {
      uint32_t v = mix32(0x2200u + y * 32u + x);
      memcpy(til_buf + tile4ks_off(x, y), &v, 4);
    }
  mem_write(e, va_til, til_buf, sizeof til_buf);

  ID3D12Resource *r_lin = place_tex(e, va_lin, 16, 4, 0x100, 0);
  ID3D12Resource *r_til = place_tex(e, va_til, 32, 32, 0x105, 0);
  uint32_t row_lin = make_srv_row(e, r_lin);
  uint32_t row_til = make_srv_row(e, r_til);

  uint32_t got_lin[64] = {0}, got_til[1024] = {0};
  sample_tex_pixels(e, 0, row_lin, 16, 4, got_lin, 1);
  sample_tex_pixels(e, 0, row_til, 32, 32, got_til, 1);

  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 4 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++) {
      uint32_t want = mix32(0x1100u + y * 16u + x);
      if (got_lin[y * 16 + x] != want) {
        snprintf(msg, sizeof msg, "linear (%u,%u) got=0x%08x want=0x%08x", x, y, got_lin[y * 16 + x], want);
        ok = 0;
      }
    }
  for (uint32_t y = 0; y < 32 && ok; y++)
    for (uint32_t x = 0; x < 32 && ok; x++) {
      uint32_t want = mix32(0x2200u + y * 32u + x);
      if (got_til[y * 32 + x] != want) {
        snprintf(msg, sizeof msg, "tiled (%u,%u) got=0x%08x want=0x%08x", x, y, got_til[y * 32 + x], want);
        ok = 0;
      }
    }
  C(r_lin, Release);
  C(r_til, Release);
  execDrain(e->exec);
  record_res(e, "L1_cpu_store_to_gpu_sample", ok, msg);
}

// L2: a store beside a texture in a shared 16 KiB part must not leave the part writable (mem.m); L2b: memFaultNoHand never returns BY_HAND and marks
// the texture dirty. One store of the guest's CPU: what mem's fault handler says, then the store, as the runtime does it.
static int cpu_store(Env *e, uint64_t va, uint32_t v, int no_hand) {
  const MemVerdict mv = no_hand ? memFaultNoHand(e->mem, va, 4) : memFault(e->mem, va, 4, MEM_W);
  if (mv.what == MEM_FAULT_BY_HAND && !no_hand) { memcpy(mv.hand, &v, 4); memFaultDone(e->mem, va, 4); return 1; }
  if (mv.what != MEM_FAULT_RETRY) return 0;
  memcpy((void *)(uintptr_t)va, &v, 4);
  return 1;
}
// L2 in pixels, for both engines: a store next to the texture never hides a later one inside it. The case below checks the table of the store by hand
// as well, and when it gives up storing by hand; the texture memory owner has neither.
static void test_L2_pixels(Env *e) {
  const uint64_t va = e->base_va + 4 * MEM_PAGE;
  uint32_t px[256] = {0}, got[64] = {0};
  for (uint32_t i = 0; i < 256; i++) px[i] = mix32(0x3100u + i);
  mem_write(e, va, px, sizeof px);
  ID3D12Resource *r = place_tex(e, va, 16, 4, 0x100, 0);
  const uint32_t row = make_srv_row(e, r);
  int ok = 1;
  char msg[160] = "";
  for (int round = 0; round < 24 && ok; round++) {
    const uint32_t outside = (uint32_t)round % 10u, x = (uint32_t)round % 16u, y = (uint32_t)round / 16u, v = mix32(0x7700u + (uint32_t)round);
    sample_tex_pixels(e, 0, row, 16, 4, got, 1);   // up to date: the part is protected
    for (uint32_t k = 0; k < outside && ok; k++) ok = cpu_store(e, va + 0x2000 + k * 4, k, 0);
    if (round & 1) sample_tex_pixels(e, 0, row, 16, 4, got, 1);
    ok = ok && cpu_store(e, va + y * 256 + x * 4, v, round % 3 == 2);
    if (!ok) { snprintf(msg, sizeof msg, "round %d: a store was refused", round); break; }
    px[y * 64 + x] = v;
    sample_tex_pixels(e, 0, row, 16, 4, got, 1);
    for (uint32_t i = 0; i < 64 && ok; i++) if (got[i] != px[i / 16 * 64 + i % 16]) {
      snprintf(msg, sizeof msg, "round %d, texel %u: 0x%08x, want 0x%08x", round, i, got[i], px[i / 16 * 64 + i % 16]);
      ok = 0;
    }
  }
  C(r, Release);
  execDrain(e->exec);
  record_res(e, "L2_store_next_to_the_texture", ok, msg);
}

static void test_L2_shared_part_by_hand_no_leak(Env *e) {
  uint64_t va = e->base_va + 4 * MEM_PAGE;
  uint32_t pg = memPageAt(e->mem, va);
  uint8_t init_buf[1024];
  memset(init_buf, 0, sizeof init_buf);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++) {
      uint32_t v = mix32(0x3100u + y * 16u + x);
      memcpy(init_buf + y * 256u + x * 4u, &v, 4);
    }
  mem_write(e, va, init_buf, sizeof init_buf);

  ID3D12Resource *r = place_tex(e, va, 16, 4, 0x100, 0);
  uint32_t row = make_srv_row(e, r);
  uint32_t got[64] = {0};
  sample_tex_pixels(e, 0, row, 16, 4, got, 1); // Now r is Both with lacks=MEM_W on part 0.

  // Step A: CPU writes NON-texture bytes at +0x2000 in the same 16 KiB part 0.
  MemVerdict mv1 = memFault(e->mem, va + 0x2000ull, 4, MEM_W);
  int ok = 1;
  char msg[256] = "";
  if (mv1.what == MEM_FAULT_BY_HAND) {
    uint32_t dummy = 0x12345678u;
    memcpy(mv1.hand, &dummy, 4);
    memFaultDone(e->mem, va + 0x2000ull, 4);
  }
  char minfo[256] = "";
  memHInspectPage(e->mem, pg, 0, va, minfo, sizeof minfo);
  if (mv1.what != MEM_FAULT_BY_HAND) {
    snprintf(msg, sizeof msg, "non-tex write verdict=%d (want BY_HAND=3); %s", (int)mv1.what, minfo);
    ok = 0;
  } else if (!strstr(minfo, "lacks=0x2")) {
    snprintf(msg, sizeof msg, "lacks leaked after BY_HAND! %s", minfo);
    ok = 0;
  }

  // Step B: write inside the texture at +0x10 (pixel (4,0)): through the host pointer if part 0 lost its protection, else through memFault.
  uint32_t new_px = 0xfeedfaceu;
  if (strstr(minfo, "lacks=0x0")) {
    // Replicate exact guest CPU behavior: page is already PROT_WRITE so CPU writes with zero fault.
    memcpy((void *)(uintptr_t)(va + 0x10ull), &new_px, 4);
  } else {
    MemVerdict mv2 = memFault(e->mem, va + 0x10ull, 4, MEM_W);
    if (mv2.what == MEM_FAULT_BY_HAND) {
      memcpy(mv2.hand, &new_px, 4);
      memFaultDone(e->mem, va + 0x10ull, 4);
    } else if (mv2.what == MEM_FAULT_RETRY) {
      memcpy((void *)(uintptr_t)(va + 0x10ull), &new_px, 4);
    } else {
      snprintf(msg, sizeof msg, "in-tex write verdict=%d", (int)mv2.what);
      ok = 0;
    }
  }
  sample_tex_pixels(e, 0, row, 16, 4, got, 1);
  if (ok && got[4] != new_px) {
    snprintf(msg, sizeof msg, "GPU saw stale pixel 0x%08x (want 0x%08x) after shared-part write!", got[4], new_px);
    ok = 0;
  }

  // Step C (L2b): memFaultNoHand (for helpers like h_maskmov) on a Both part must return RETRY, never BY_HAND.
  if (ok) {
    MemVerdict mv3 = memFaultNoHand(e->mem, va + 0x2004ull, 4);
    if (mv3.what != MEM_FAULT_RETRY) {
      snprintf(msg, sizeof msg, "memFaultNoHand returned verdict=%d (want RETRY=2)", (int)mv3.what);
      ok = 0;
    } else {
      // Since NoHand stripped lacks on part 0, texture must have transitioned Both->Cpu so direct write is uploaded.
      uint32_t px2 = 0xcafebabeu;
      memcpy((void *)(uintptr_t)(va + 0x14ull), &px2, 4);
      sample_tex_pixels(e, 0, row, 16, 4, got, 1);
      if (got[5] != px2) {
        snprintf(msg, sizeof msg, "after memFaultNoHand, GPU saw stale 0x%08x (want 0x%08x)", got[5], px2);
        ok = 0;
      }
    }
  }
  // Step D (L2c): Hot shared part cap (BY_HAND_CAP=8) — 8 non-tex writes stay BY_HAND, 9th lifts lacks & marks Cpu.
  if (ok) {
    for (int k = 0; k < 8 && ok; k++) {
      MemVerdict mvk = memFault(e->mem, va + 0x2010ull + (uint64_t)k * 4ull, 4, MEM_W);
      if (mvk.what != MEM_FAULT_BY_HAND) {
        snprintf(msg, sizeof msg, "BY_HAND hit %d/%d got verdict=%d (want BY_HAND)", k + 1, 8, (int)mvk.what);
        ok = 0;
      } else {
        uint32_t v = (uint32_t)(0x100 + k);
        memcpy(mvk.hand, &v, 4);
        memFaultDone(e->mem, va + 0x2010ull + (uint64_t)k * 4ull, 4);
      }
    }
    if (ok) {
      MemVerdict mv9 = memFault(e->mem, va + 0x2040ull, 4, MEM_W);
      if (mv9.what == MEM_FAULT_BY_HAND) {
        uint32_t v = 0x109;
        memcpy(mv9.hand, &v, 4);
        memFaultDone(e->mem, va + 0x2040ull, 4);
      }
      memHInspectPage(e->mem, pg, 0, va, minfo, sizeof minfo);
      if (!strstr(minfo, "lacks=0x0")) {
        snprintf(msg, sizeof msg, "9th non-tex write did not lift lacks on hot shared part: %s", minfo);
        ok = 0;
      } else {
        // Direct store inside texture with 0 fault must now be picked up by next sync.
        uint32_t px3 = 0x13579bdfu;
        memcpy((void *)(uintptr_t)(va + 0x18ull), &px3, 4);
        sample_tex_pixels(e, 0, row, 16, 4, got, 1);
        if (got[6] != px3) {
          snprintf(msg, sizeof msg, "after BY_HAND_CAP lift, GPU saw stale 0x%08x (want 0x%08x)", got[6], px3);
          ok = 0;
        }
      }
    }
  }
  C(r, Release);
  execDrain(e->exec);
  record_res(e, "L2_shared_part_by_hand_no_leak", ok, msg);
}

// L3: GPU CopyTextureRegion + ClearRenderTargetView -> CPU guest read
static void test_L3_gpu_copy_and_rt_to_cpu_read(Env *e) {
  uint64_t va = e->base_va + 5 * MEM_PAGE;
  uint64_t up_va = e->scratch_va;
  // Committed upload buffer for CopyTextureRegion
  D3D12_HEAP_PROPERTIES hp_up = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
                            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *up = NULL;
  if (C(e->dev, CreateCommittedResource, &hp_up, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up) != S_OK)
    die_msg("CreateCommittedResource(up)");
  up_va = C(up, GetGPUVirtualAddress);

  uint32_t src_px[16 * 64]; // 16 rows, 256B pitch
  memset(src_px, 0, sizeof src_px);
  for (uint32_t y = 0; y < 16; y++)
    for (uint32_t x = 0; x < 16; x++)
      src_px[y * 64 + x] = mix32(0x4300u + y * 16u + x);
  mem_write(e, up_va, src_px, sizeof src_px);

  ID3D12Resource *rt = place_tex(e, va, 16, 16, 0x100, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  ID3D12GraphicsCommandList6 *cl = NULL;
  C(e->alloc0, Reset);
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl);
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {.pResource = rt, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION src_loc = {.pResource = up, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 256}}};
  C(cl, CopyTextureRegion, &dst_loc, 0, 0, 0, &src_loc, NULL);
  C(cl, Close);
  void *lists[1] = {cl};
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists);
  uint64_t fv = ++e->fence_val;
  C(e->q0, Signal, e->fence, fv);
  C(e->fence, SetEventOnCompletion, fv, NULL);
  execDrain(e->exec);

  uint32_t got[16 * 64] = {0};
  mem_read(e, va, got, sizeof got);
  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 16 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++)
      if (got[y * 64 + x] != src_px[y * 64 + x]) {
        snprintf(msg, sizeof msg, "CopyTextureRegion (%u,%u) got=0x%08x want=0x%08x", x, y, got[y * 64 + x], src_px[y * 64 + x]);
        ok = 0;
      }

  // Now ClearRenderTargetView on the same placed RT -> CPU read
  if (ok) {
    uint32_t rslot = e->next_rtv++;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, rslot);
    C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
    C(e->alloc0, Reset);
    C(cl, Reset, e->alloc0, NULL);
    const float col[4] = {0.25f, 0.5f, 0.75f, 1.0f}; // 0xFFBF8040
    C(cl, ClearRenderTargetView, rtv, col, 0, NULL);
    C(cl, Close);
    memLimitCheck();
    C(e->q0, ExecuteCommandLists, 1, lists);
    fv = ++e->fence_val;
    C(e->q0, Signal, e->fence, fv);
    C(e->fence, SetEventOnCompletion, fv, NULL);
    execDrain(e->exec);
    mem_read(e, va, got, sizeof got);
    uint32_t want = 0xFFBF8040u;
    for (uint32_t y = 0; y < 16 && ok; y++)
      for (uint32_t x = 0; x < 16 && ok; x++)
        if (got[y * 64 + x] != want) {
          snprintf(msg, sizeof msg, "ClearRTV (%u,%u) got=0x%08x want=0x%08x", x, y, got[y * 64 + x], want);
          ok = 0;
        }
  }
  C(cl, Release);
  C(rt, Release);
  C(up, Release);
  execDrain(e->exec);
  record_res(e, "L3_gpu_copy_and_rt_to_cpu_read", ok, msg);
}

// L4: Bindless UAV write on shared 16 KiB part must not clobber neighbor bytes
static void test_L4_uav_write_shared_page_no_clobber(Env *e) {
  uint64_t va_page = e->base_va + 6 * MEM_PAGE;
  uint64_t va_a = va_page + 0x0000ull; // 16x4 linear = 1024B [0x0000..0x0400)
  uint64_t va_b = va_page + 0x1000ull; // 16x4 linear = 1024B [0x1000..0x1400) — same 16 KiB part 0.

  uint8_t page_init[16384];
  for (uint32_t i = 0; i < sizeof page_init; i++) page_init[i] = (uint8_t)(mix32(0x5500u + i) & 0xffu);
  mem_write(e, va_page, page_init, sizeof page_init);

  ID3D12Resource *ra = place_tex(e, va_a, 16, 4, 0x100, 0);
  ID3D12Resource *rb = place_tex(e, va_b, 16, 4, 0x100, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  uint32_t row_a = make_srv_row(e, ra);
  uint32_t row_b_uav = make_uav_row(e, rb);
  (void)row_a;

  // Upload both into Both first
  sync_tex(e);
  execDrain(e->exec);

  // GPU writes B via UAV kernel (sets uavDirty bit for row_b_uav)
  LitmusArgs wa = {.mode = 1, .row = row_b_uav, .width = 16, .height = 4, .salt = 0x7700u};
  run_litmus_kernel(e, 0, &wa, 1, 1);
  // Drain again to ensure gfxEnded's eager UAV write-back finishes
  execDrain(e->exec);

  uint8_t page_got[16384] = {0};
  mem_read(e, va_page, page_got, sizeof page_got);

  int ok = 1;
  char msg[200] = "";
  // 1) Check B's pixels updated to mix32(0x7700 + y*16 + x)
  for (uint32_t y = 0; y < 4 && ok; y++) {
    for (uint32_t x = 0; x < 16 && ok; x++) {
      uint32_t got_px = 0, want_px = mix32(0x7700u + y * 16u + x);
      memcpy(&got_px, page_got + 0x1000u + y * 256u + x * 4u, 4);
      if (got_px != want_px) {
        snprintf(msg, sizeof msg, "UAV B (%u,%u) got=0x%08x want=0x%08x", x, y, got_px, want_px);
        ok = 0;
      }
    }
  }
  // 2) Check A [0x0000..0x0400) AND sentinel gap [0x0400..0x1000) AND [0x1400..0x4000) UNCORRUPTED.
  for (uint32_t off = 0; off < 16384 && ok; off++) {
    if (off >= 0x1000u && off < 0x1400u) continue;
    if (page_got[off] != page_init[off]) {
      snprintf(msg, sizeof msg, "neighbor byte +0x%x clobbered! got=0x%02x want=0x%02x", off, page_got[off], page_init[off]);
      ok = 0;
    }
  }
  C(ra, Release);
  C(rb, Release);
  execDrain(e->exec);
  record_res(e, "L4_uav_write_shared_page_no_clobber", ok, msg);
}

// L5: a raw GPU read and a label after a texture write in one ExecuteCommandLists: the write-back must come before the read.
static void test_L5_intra_batch_raw_read_after_tex_write(Env *e) {
  uint64_t va_tex = e->base_va + 7 * MEM_PAGE;
  uint64_t va_out = e->base_va + 8 * MEM_PAGE;
  uint64_t va_lbl = e->scratch_va + 49152ull;

  // Seed guest memory of va_tex with OLD sentinel 0xAAAAAAAA, va_out with 0x55555555
  uint32_t old_buf[256], out_init[256];
  for (int i = 0; i < 256; i++) { old_buf[i] = 0xAAAAAAAAu; out_init[i] = 0x55555555u; }
  mem_write(e, va_tex, old_buf, sizeof old_buf);
  mem_write(e, va_out, out_init, sizeof out_init);

  D3D12_HEAP_PROPERTIES hp_up = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
                            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *up = NULL;
  C(e->dev, CreateCommittedResource, &hp_up, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up);
  uint64_t up_va = C(up, GetGPUVirtualAddress);
  uint32_t new_px[4 * 64]; // 16x4 linear, 256B pitch
  memset(new_px, 0, sizeof new_px);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++)
      new_px[y * 64 + x] = mix32(0x9900u + y * 16u + x);
  mem_write(e, up_va, new_px, sizeof new_px);

  ID3D12Resource *t = place_tex(e, va_tex, 16, 4, 0x100, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  // Pre-upload so t is active in Both
  sync_tex(e);
  execDrain(e->exec);

  // Two command lists in one ExecuteCommandLists: cl0: CopyTextureRegion writes the new pixels into t. cl1: gfxCopyMemory reads the raw guest bytes
  // of va_tex into va_out and writes a label.
  ID3D12GraphicsCommandList6 *cl0 = NULL, *cl1 = NULL;
  C(e->alloc0, Reset);
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl0);
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {.pResource = t, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION src_loc = {.pResource = up, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 4, 1, 256}}};
  C(cl0, CopyTextureRegion, &dst_loc, 0, 0, 0, &src_loc, NULL);
  C(cl0, Close);

  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl1);
  gfxCopyMemory(cl1, va_out, va_tex, 1024);
  gfxListWriteLabel(cl1, va_lbl, 8, 0xCAFEBABE12345678ull);
  C(cl1, Close);

  void *lists[2] = {cl0, cl1};
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 2, lists);
  uint64_t fv = ++e->fence_val;
  C(e->q0, Signal, e->fence, fv);
  C(e->fence, SetEventOnCompletion, fv, NULL);
  execDrain(e->exec);

  uint32_t got[4 * 64] = {0};
  mem_read(e, va_out, got, sizeof got);
  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 4 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++)
      if (got[y * 64 + x] != new_px[y * 64 + x]) {
        snprintf(msg, sizeof msg, "intra-batch raw read (%u,%u) got=0x%08x want=0x%08x (stale before deferred wb!)",
                 x, y, got[y * 64 + x], new_px[y * 64 + x]);
        ok = 0;
      }
  // L5b: Cross-submit raw GPU read after texture write (no CPU drain between submit 1 and submit 2)
  if (ok) {
    uint32_t px2[4 * 64];
    memset(px2, 0, sizeof px2);
    for (uint32_t y = 0; y < 4; y++)
      for (uint32_t x = 0; x < 16; x++)
        px2[y * 64 + x] = mix32(0xAA00u + y * 16u + x);
    mem_write(e, up_va, px2, sizeof px2);
    mem_write(e, va_out, out_init, sizeof out_init);
    C(e->alloc0, Reset);
    C(cl0, Reset, e->alloc0, NULL);
    C(cl0, CopyTextureRegion, &dst_loc, 0, 0, 0, &src_loc, NULL);
    C(cl0, Close);
    C(cl1, Reset, e->alloc0, NULL);
    gfxCopyMemory(cl1, va_out, va_tex, 1024);
    C(cl1, Close);
    void *l0[1] = {cl0}, *l1[1] = {cl1};
    memLimitCheck();
    C(e->q0, ExecuteCommandLists, 1, l0);
    memLimitCheck();
    C(e->q0, ExecuteCommandLists, 1, l1);
    fv = ++e->fence_val;
    C(e->q0, Signal, e->fence, fv);
    C(e->fence, SetEventOnCompletion, fv, NULL);
    execDrain(e->exec);
    mem_read(e, va_out, got, sizeof got);
    for (uint32_t y = 0; y < 4 && ok; y++)
      for (uint32_t x = 0; x < 16 && ok; x++)
        if (got[y * 64 + x] != px2[y * 64 + x]) {
          snprintf(msg, sizeof msg, "L5b cross-submit raw read (%u,%u) got=0x%08x want=0x%08x",
                   x, y, got[y * 64 + x], px2[y * 64 + x]);
          ok = 0;
        }
  }
  C(cl0, Release);
  C(cl1, Release);
  C(t, Release);
  C(up, Release);
  execDrain(e->exec);
  record_res(e, "L5_intra_batch_raw_read_after_tex_write", ok, msg);
}

// L6: Cross-queue fence hazard (q0 writes tex -> Signal -> q1 Wait -> q1 samples)
static void test_L6_cross_queue_fence_hazard(Env *e) {
  uint64_t va = e->base_va + 9 * MEM_PAGE;
  D3D12_HEAP_PROPERTIES hp_up = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
                            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *up = NULL;
  C(e->dev, CreateCommittedResource, &hp_up, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up);
  uint64_t up_va = C(up, GetGPUVirtualAddress);
  uint32_t src_px[16 * 64];
  memset(src_px, 0, sizeof src_px);
  for (uint32_t y = 0; y < 16; y++)
    for (uint32_t x = 0; x < 16; x++)
      src_px[y * 64 + x] = mix32(0x6600u + y * 16u + x);
  mem_write(e, up_va, src_px, sizeof src_px);

  ID3D12Resource *t = place_tex(e, va, 16, 16, 0x105, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  uint32_t row = make_srv_row(e, t);

  ID3D12GraphicsCommandList6 *cl = NULL;
  C(e->alloc0, Reset);
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl);
  D3D12_TEXTURE_COPY_LOCATION dst_loc = {.pResource = t, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION src_loc = {.pResource = up, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, 256}}};
  C(cl, CopyTextureRegion, &dst_loc, 0, 0, 0, &src_loc, NULL);
  C(cl, Close);
  void *lists[1] = {cl};
  // Submit on q0, Signal fence, Wait on q1 (no CPU drain between q0 and q1)
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists);
  uint64_t fv = ++e->fence_val;
  C(e->q0, Signal, e->fence, fv);
  C(e->q1, Wait, e->fence, fv);

  // Sample on q1 immediately (async across queues)
  uint32_t got[256] = {0};
  sample_tex_pixels(e, gfxQueueIndex(e->q1), row, 16, 16, got, 0);

  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 16 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++)
      if (got[y * 16 + x] != src_px[y * 64 + x]) {
        snprintf(msg, sizeof msg, "cross-queue (%u,%u) got=0x%08x want=0x%08x", x, y, got[y * 16 + x], src_px[y * 64 + x]);
        ok = 0;
      }
  C(cl, Release);
  C(t, Release);
  C(up, Release);
  execDrain(e->exec);
  record_res(e, "L6_cross_queue_fence_hazard", ok, msg);
}

// L7: Order of a page edit and conversions (async upload + remap va->new_phys + sample, no drain between)
static void test_L7_mapedit_convert_order(Env *e) {
  uint64_t va = e->base_va + 10 * MEM_PAGE;
  uint64_t va_alt = e->base_va + 11 * MEM_PAGE;
  uint32_t p0 = e->phys_base + 10;
  uint32_t p1 = e->phys_base + 11;

  // Fill p0 (via va) with pattern A, p1 (via va_alt) with pattern B
  uint8_t patA[1024], patB[1024];
  memset(patA, 0, sizeof patA);
  memset(patB, 0, sizeof patB);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++) {
      uint32_t a = mix32(0xA100u + y * 16u + x);
      uint32_t b = mix32(0xB200u + y * 16u + x);
      memcpy(patA + y * 256u + x * 4u, &a, 4);
      memcpy(patB + y * 256u + x * 4u, &b, 4);
    }
  mem_write(e, va, patA, sizeof patA);
  mem_write(e, va_alt, patB, sizeof patB);

  ID3D12Resource *t = place_tex(e, va, 16, 4, 0x100, 0);
  uint32_t row = make_srv_row(e, t);

  // Back-to-back async (no drain!):
  // 1) Queue dirty upload of p0 (pattern A) on MAINT
  sync_tex(e);
  // 2) Immediately remap GPU VA -> p1 (pattern B) on MAPS queue
  ExecMap em = {.va = va, .first_page = 0, .pages = 1};
  memLimitCheck();
  if (gfxQueueMapPages(e->q0, &em, 1, &p1, 1, NULL, NULL) != S_OK) die_msg("gfxQueueMapPages remap");
  // 3) Immediately sample t on q0 (no drain between step 1, 2, 3)
  uint64_t out_va = e->scratch_va + 32768ull;
  LitmusArgs sa = {.dst_va = out_va, .mode = 0, .row = row, .width = 16, .height = 4};
  run_litmus_kernel(e, 0, &sa, 0, 1);

  uint32_t got[64] = {0};
  mem_read(e, out_va, got, sizeof got);
  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 4 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++) {
      uint32_t want = mix32(0xB200u + y * 16u + x);
      if (got[y * 16 + x] != want) {
        snprintf(msg, sizeof msg, "after async remap (%u,%u) got=0x%08x want=0x%08x (pattern A leaked?)",
                 x, y, got[y * 16 + x], want);
        ok = 0;
      }
    }
  // Restore va -> p0 cleanly
  C(t, Release);
  execDrain(e->exec);
  map_pages(e, 10, &p0, 1);
  record_res(e, "L7_mapedit_convert_order", ok, msg);
}

// L8: TexId destroy + immediate reuse at exact same VA while GPU work in flight
static void test_L8_texid_destroy_and_immediate_reuse(Env *e) {
  uint64_t va = e->base_va + 12 * MEM_PAGE;
  D3D12_HEAP_PROPERTIES hp_up = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 65536, .Height = 1,
                            .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  ID3D12Resource *up = NULL;
  C(e->dev, CreateCommittedResource, &hp_up, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up);
  uint64_t up_va = C(up, GetGPUVirtualAddress);
  uint32_t pat1[4 * 64], pat2[4 * 64];
  memset(pat1, 0, sizeof pat1);
  memset(pat2, 0, sizeof pat2);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++) {
      pat1[y * 64 + x] = mix32(0x8100u + y * 16u + x);
      pat2[y * 64 + x] = mix32(0x8200u + y * 16u + x);
    }
  mem_write(e, up_va, pat1, sizeof pat1);
  mem_write(e, up_va + 4096, pat2, sizeof pat2);

  ID3D12Resource *t1 = place_tex(e, va, 16, 4, 0x100, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  ID3D12GraphicsCommandList6 *cl = NULL;
  C(e->alloc0, Reset);
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl);
  D3D12_TEXTURE_COPY_LOCATION d1 = {.pResource = t1, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION s1 = {.pResource = up, .Type = 1, .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 4, 1, 256}}};
  C(cl, CopyTextureRegion, &d1, 0, 0, 0, &s1, NULL);
  C(cl, Close);
  void *lists[1] = {cl};
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists);
  // Immediately Release t1 without draining.
  C(t1, Release);

  // Immediately create t2 at exact same VA, write pat2 via GPU copy, sample & read CPU.
  ID3D12Resource *t2 = place_tex(e, va, 16, 4, 0x100, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  uint32_t row2 = make_srv_row(e, t2);
  C(e->alloc1, Reset);
  ID3D12GraphicsCommandList6 *cl2 = NULL;
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc1, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl2);
  D3D12_TEXTURE_COPY_LOCATION d2 = {.pResource = t2, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION s2 = {.pResource = up, .Type = 1, .PlacedFootprint = {4096, {DXGI_FORMAT_R8G8B8A8_UNORM, 16, 4, 1, 256}}};
  C(cl2, CopyTextureRegion, &d2, 0, 0, 0, &s2, NULL);
  C(cl2, Close);
  void *lists2[1] = {cl2};
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists2);
  uint64_t fv = ++e->fence_val;
  C(e->q0, Signal, e->fence, fv);
  C(e->fence, SetEventOnCompletion, fv, NULL);
  execDrain(e->exec);

  uint32_t got_gpu[64] = {0}, got_cpu[4 * 64] = {0};
  sample_tex_pixels(e, 0, row2, 16, 4, got_gpu, 1);
  mem_read(e, va, got_cpu, sizeof got_cpu);

  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 4 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++) {
      uint32_t want = pat2[y * 64 + x];
      if (got_gpu[y * 16 + x] != want || got_cpu[y * 64 + x] != want) {
        snprintf(msg, sizeof msg, "(%u,%u) gpu=0x%08x cpu=0x%08x want=0x%08x", x, y, got_gpu[y * 16 + x], got_cpu[y * 64 + x], want);
        ok = 0;
      }
    }
  C(cl, Release);
  C(cl2, Release);
  C(t2, Release);
  C(up, Release);
  execDrain(e->exec);
  record_res(e, "L8_texid_destroy_and_immediate_reuse", ok, msg);
}

// L9: GPU raw-memory write into window[] over a Both placed twin, as a BVH build does
// Tests both gfxCopyMemory (CopyBufferRegion) AND raw GPU shader/AS write.
static void test_L9_raw_window_write_invalidates_both_twin(Env *e) {
  uint64_t va_tex = e->base_va + 13 * MEM_PAGE;
  uint64_t va_src = e->scratch_va + 16384ull;

  // Initial bytes in va_tex: simulated pre-build BVH header 0x81020006 at +0x100 (row 1, col 0).
  uint32_t init_px[4 * 64];
  memset(init_px, 0, sizeof init_px);
  init_px[64] = 0x81020006u;
  mem_write(e, va_tex, init_px, sizeof init_px);

  ID3D12Resource *t = place_tex(e, va_tex, 16, 4, 0x100, 0);
  uint32_t row = make_srv_row(e, t);
  uint32_t got[64] = {0};
  sample_tex_pixels(e, 0, row, 16, 4, got, 1); // t is now Both with twin containing 0x81020006.

  // Sub-case A: GPU CopyBufferRegion / gfxCopyMemory writes 0x80020006 over va_tex + 0x100.
  uint32_t built_hdr = 0x80020006u;
  mem_write(e, va_src, &built_hdr, 4);
  ID3D12GraphicsCommandList6 *cl = NULL;
  C(e->alloc0, Reset);
  C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl);
  gfxCopyMemory(cl, va_tex + 0x100ull, va_src, 4);
  C(cl, Close);
  void *lists[1] = {cl};
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists);
  uint64_t fv = ++e->fence_val;
  C(e->q0, Signal, e->fence, fv);
  C(e->fence, SetEventOnCompletion, fv, NULL);
  execDrain(e->exec);

  // Sample t: twin must reflect the raw GPU write 0x80020006 (not stale 0x81020006).
  sample_tex_pixels(e, 0, row, 16, 4, got, 1);
  int ok = 1;
  char msg[180] = "";
  if (got[16] != built_hdr) {
    snprintf(msg, sizeof msg, "after gfxCopyMemory(+0x100): twin has 0x%08x (want 0x%08x, +0x103 BVH bug!)", got[16], built_hdr);
    ok = 0;
  }

  C(cl, Release);
  C(t, Release);
  execDrain(e->exec);
  record_res(e, "L9_raw_window_write_invalidates_both_twin", ok, msg);
}

// L10: DirectStorage host write (memPageHostBegin) -> GPU texture sample
static void test_L10_directstorage_host_write_to_gpu_sample(Env *e) {
  uint64_t va = e->base_va + 14 * MEM_PAGE;
  uint32_t pg = memPageAt(e->mem, va);
  uint32_t init_px[4 * 64], new_px[4 * 64];
  memset(init_px, 0, sizeof init_px);
  memset(new_px, 0, sizeof new_px);
  for (uint32_t y = 0; y < 4; y++)
    for (uint32_t x = 0; x < 16; x++) {
      init_px[y * 64 + x] = mix32(0xD100u + y * 16u + x);
      new_px[y * 64 + x] = mix32(0xD200u + y * 16u + x);
    }
  mem_write(e, va, init_px, sizeof init_px);

  ID3D12Resource *t = place_tex(e, va, 16, 4, 0x100, 0);
  uint32_t row = make_srv_row(e, t);
  uint32_t got[64] = {0};
  sample_tex_pixels(e, 0, row, 16, 4, got, 1); // Both state

  // DirectStorage path: memPageHostBegin on physical page -> memcpy -> memPageHostEnd
  void *hp = memPageHostBegin(e->mem, pg, 0, sizeof new_px);
  if (!hp) die_msg("memPageHostBegin failed");
  memcpy(hp, new_px, sizeof new_px);
  memPageHostEnd(e->mem, pg);

  sample_tex_pixels(e, 0, row, 16, 4, got, 1);
  int ok = 1;
  char msg[160] = "";
  for (uint32_t y = 0; y < 4 && ok; y++)
    for (uint32_t x = 0; x < 16 && ok; x++)
      if (got[y * 16 + x] != new_px[y * 64 + x]) {
        snprintf(msg, sizeof msg, "after DS memPageHostBegin (%u,%u) got=0x%08x want=0x%08x",
                 x, y, got[y * 16 + x], new_px[y * 64 + x]);
        ok = 0;
      }
  C(t, Release);
  execDrain(e->exec);
  record_res(e, "L10_directstorage_host_write_to_gpu_sample", ok, msg);
}

// L11: the H check on real Metal (changing RT, dropped WB -> 100% caught)
static uint32_t l11_h_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) {
  return xn_coh_h_handles((const XnRa *)texRa((Tex *)ctx), after, out, cap);
}
static uint32_t l11_h_claims(void *ctx, uint32_t h, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  return xn_coh_h_parts((const XnRa *)texRa((Tex *)ctx), h, first, (XnCohHPart *)out, cap, found);
}
static uint64_t l11_h_seq(void *ctx, uint32_t h, uint32_t slot) {
  return xn_coh_h_seq((const XnRa *)texRa((Tex *)ctx), h, slot);
}
static uint32_t l11_h_jobs(void *ctx, uint32_t h, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  return xn_coh_h_jobs((const XnRa *)texRa((Tex *)ctx), h, lo, hi, (XnCohConvertJob *)out, max);
}
static void *l11_h_ring(void *ctx, uint64_t bytes) { return execHRing((Exec *)ctx, bytes); }
static void l11_h_probe(void *ctx, uint32_t q, const GpuConvertJob *j, const XnHDst *d, uint32_t n, void (*cb)(void *, uint64_t), void *cc) {
  execConvertHOnQueue((Exec *)ctx, q, j, (const ExecHDst *)d, n, cb, cc);
}
static void l11_h_wait(void *ctx, uint64_t t) { execWaitTicket((Exec *)ctx, t); }

static void test_L11_h_oracle_wb_negative_control(Env *e) {
  uint64_t va = e->base_va + 15 * MEM_PAGE;
  uint32_t init_px[4 * 64];
  for (int i = 0; i < 4 * 64; i++) init_px[i] = 0x11223344u;
  mem_write(e, va, init_px, sizeof init_px);

  ID3D12Resource *rt = place_tex(e, va, 16, 4, 0x100, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  ExecHandle h_tex = gfxResourceTex(rt, NULL, NULL, NULL);
  sync_tex(e);
  execDrain(e->exec);

  // Spin up real XnH on our real Exec + Tex.
  XnHConfig hcfg = {.twins = 4, .budget = 1u << 20, .ring = 4u << 20, .quiet = 1};
  XnHClaims hcl = {.ctx = e->tex, .handles = l11_h_handles, .claims = l11_h_claims, .seq_now = l11_h_seq, .jobs = l11_h_jobs};
  XnHExec hex = {.ctx = e->exec, .ring = l11_h_ring, .probe = l11_h_probe, .wait = l11_h_wait};
  XnH *h = xnHCreate(&hcfg, &hcl, &hex);
  if (!h) die_msg("xnHCreate failed");

  // 1) Clean probe: guest and twin agree -> 0 violations.
  xnHProbeInLane(h, 0, h_tex, XN_H_CLS_USE, 0, 0);
  xnHDrain(h);
  XnHTotals t0 = {0};
  xnHTotalsGet(h, &t0);

  // 2) The planted fault: the GPU clears the RT texture and nobody tells the coherence core, which still claims Both.
  uint32_t rslot = e->next_rtv++;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, rslot);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  ExecOp op = {EXEC_OP_CLEAR, 0};
  ExecClear clr = {.texture = h_tex, .words = {0x3f800000u, 0, 0, 0x3f800000u}}; // float (1,0,0,1) -> 0xFF0000FF
  ExecStream st = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nclears = 1, .clears = &clr};
  memLimitCheck();
  if (!execSubmit(e->exec, 0, &st)) die_msg("L11 direct clear failed");
  // Probe in-lane on queue 0 right after the clear.
  xnHProbeInLane(h, 0, h_tex, XN_H_CLS_WB, 0, 0);
  xnHDrain(h);
  XnHTotals t1 = {0};
  xnHTotalsGet(h, &t1);

  xnHDestroy(h);
  C(rt, Release);
  execDrain(e->exec);

  int ok = (t0.agree >= 1 && t0.inlane_viol == 0 && t1.inlane_viol >= 1);
  char msg[160] = "";
  snprintf(msg, sizeof msg, "clean(agree=%llu viol=%llu) dropped_wb(viol=%llu)",
           (unsigned long long)t0.agree, (unsigned long long)t0.inlane_viol, (unsigned long long)t1.inlane_viol);
  record_res(e, "L11_h_oracle_wb_negative_control", ok, msg);
}

// F: storage that nothing can reach goes back (argument "new" only)
// 512x512 BC1 textures, two pages each, in memory and a heap of their own. Every block has one colour out of eight, so a pixel
// says which block of which pattern it came from. Sampled 16 pixels apart: every fourth block, all over the texture.
enum { F_TEX = 8, F_DIM = 512, F_BLOCKS = F_DIM / 4, F_PITCH = F_BLOCKS * 8, F_BYTES = F_PITCH * F_BLOCKS, F_BC1 = 71 /* DXGI_FORMAT_BC1_UNORM */ };
_Static_assert(F_BYTES == 2 * MEM_PAGE, "two pages");
typedef struct { ID3D12DescriptorHeap *heap; uint64_t va, heap_va; uint32_t phys; } Free;

enum { F_ONE = 0x80000000u };   // seed F_ONE | c: every block has colour c
static uint32_t f_colour(uint32_t seed, uint32_t bx, uint32_t by) { return seed & F_ONE ? seed & 7u : mix32(seed + by * F_BLOCKS + bx) >> 7 & 7u; }
static void f_fill(Env *e, uint64_t va, uint32_t seed) {
  uint16_t *b = malloc(F_BYTES);
  for (uint32_t i = 0; i < F_BLOCKS * F_BLOCKS; i++) {
    const uint32_t c = f_colour(seed, i % F_BLOCKS, i / F_BLOCKS);
    b[i * 4] = b[i * 4 + 1] = (uint16_t)((c & 1 ? 0xf800 : 0) | (c & 2 ? 0x07e0 : 0) | (c & 4 ? 0x001f : 0));
    b[i * 4 + 2] = b[i * 4 + 3] = 0;
  }
  mem_write(e, va, b, F_BYTES);
  free(b);
}
static ID3D12Resource *f_make(Env *e, uint64_t va) {
  D3D12_RESOURCE_DESC td = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_DIM, .Height = F_DIM, .DepthOrArraySize = 1,
                            .MipLevels = 1, .Format = F_BC1, .SampleDesc = {1, 0}, .Layout = 0x100};
  ID3D12Resource *res = NULL;
  const HRESULT hr = gfxCreatePlacedResourceAtVa(e->dev, va, &td, 0, NULL, &IID_ID3D12Resource, (void **)&res);
  if (hr != S_OK || !res) die_msg("f_make hr=0x%x", (unsigned)hr);
  if (g_tm && !((GfxResource *)res)->tm_id) die_msg("f_make: the owner refused the texture");
  return res;
}
static uint32_t f_view(Env *e, Free *f, uint32_t slot, ID3D12Resource *res) {
  uint32_t w[8];
  C(e->dev, CreateShaderResourceView, res, NULL, cpu_at(e->dev, f->heap, slot));
  mem_read(e, f->heap_va + slot * 32ull, w, sizeof w);
  return w[4] & 0xffffffu;
}
// The wait lets a scan that already runs end: it may have read the descriptor.
static void f_unview(Env *e, Free *f, uint32_t slot) { const uint32_t w[8] = {0}; usleep(5000); mem_write(e, f->heap_va + slot * 32ull, w, sizeof w); }
// How many of the 1024 samples are not the pattern's.
static void f_sample(Env *e, uint32_t q, uint32_t row) {   // queued only
  static uint32_t none[1024];
  const uint64_t out_va = e->scratch_va + 32768ull;
  memset(none, 0xaa, sizeof none);
  mem_write(e, out_va, none, sizeof none);
  LitmusArgs a = {.dst_va = out_va, .mode = 0, .row = row, .width = 32, .height = 32, .salt = 16};
  run_litmus_kernel(e, q, &a, 1, 0);
}
static XnTmGameStats f_stats(void) { XnTmGameStats s = {0}; if (g_tm) xnTmGameStatsGet(g_tm, &s); return s; }
static uint32_t f_read(Env *e, uint32_t seed) {   // the work has ended
  static uint32_t got[1024];
  const uint64_t out_va = e->scratch_va + 32768ull;
  mem_read(e, out_va, got, sizeof got);
  uint32_t bad = 0, zero = 0, none = 0;
  for (uint32_t i = 0; i < 1024; i++) {
    const uint32_t c = f_colour(seed, i % 32 * 4, i / 32 * 4), want = 0xff000000u | (c & 1 ? 0xffu : 0) | (c & 2 ? 0xff00u : 0) | (c & 4 ? 0xff0000u : 0);
    if (got[i] == want) continue;
    zero += !got[i], none += got[i] == 0xaaaaaaaau;
    if (!bad++) {
      XnTmStats s = {0};
      if (g_tm) xnTmStatsGet(xnTmGameOwner(g_tm), &s);
      printf("  seed %u, sample %u: %08x, not %08x; jobs %llu, late %llu", seed, i, got[i], want, (unsigned long long)f_stats().jobs, (unsigned long long)s.late);
    }
  }
  if (bad) {
    printf("; %u wrong: %u are 0, %u never written; got", bad, zero, none);
    for (uint32_t i = 0; i < 4; i++) printf(" %08x", got[i]);
    printf(", want");
    for (uint32_t i = 0; i < 4; i++) { const uint32_t c = f_colour(seed, i * 4, 0); printf(" %08x", 0xff000000u | (c & 1 ? 0xffu : 0) | (c & 2 ? 0xff00u : 0) | (c & 4 ? 0xff0000u : 0)); }
    printf("\n");
  }
  return bad;
}
static uint32_t f_result(Env *e, uint32_t seed) { execDrain(e->exec); return f_read(e, seed); }
static uint32_t f_wrong(Env *e, uint32_t row, uint32_t seed) { f_sample(e, 0, row); return f_result(e, seed); }
// `n` more complete scans, each with what follows it.
static void f_scans(Env *e, uint32_t n) {
  XnTmFreeStats s = {0};
  if (!xnTmGameScans(g_tm, &s)) die_msg("no scan worker");
  const uint64_t want = s.scans + n;
  for (int i = 0; i < 20000 && s.scans < want; i++) { xnTmGamePresent(g_tm); usleep(200); xnTmGameScans(g_tm, &s); }
  if (s.scans < want) die_msg("the scans stopped: %llu of %llu, incomplete %llu, behind %llu", (unsigned long long)s.scans,
                              (unsigned long long)want, (unsigned long long)s.incomplete, (unsigned long long)s.behind);
  (void)e;
}
static uint64_t f_bytes(Env *e, ID3D12Resource *res) {
  uint64_t bytes = 0;
  // Storage leaves with the next work, and is counted until that has ended.
  for (int i = 0; i < 3; i++) { LitmusArgs a = {.mode = 99, .width = 8, .height = 8}; run_litmus_kernel(e, 0, &a, 0, 1); }
  execTexturePhysBytes(e->exec, &((GfxResource *)res)->tex, 1, &bytes);
  return bytes;
}
#define F_CHECK(c, ...) do { if (ok && !(c)) { ok = 0; snprintf(msg, sizeof msg, __VA_ARGS__); } } while (0)

// Both engines: a texture sampled twice, then a second one, then the first again.
static void test_F0_sampling(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  uint32_t bad, row[2];
  ID3D12Resource *t[2];
  for (uint32_t i = 0; i < 2; i++) {
    f_fill(e, f->va + i * (uint64_t)F_BYTES, 700 + i);
    t[i] = f_make(e, f->va + i * (uint64_t)F_BYTES);
    row[i] = f_view(e, f, i, t[i]);
    for (uint32_t k = 0; k < 2; k++) { bad = f_wrong(e, row[i], 700 + i); F_CHECK(!bad, "texture %u, sample %u: %u wrong", i, k, bad); }
  }
  bad = f_wrong(e, row[0], 700); F_CHECK(!bad, "the first texture again: %u wrong", bad);
  f_bytes(e, t[0]);
  bad = f_wrong(e, row[0], 700); F_CHECK(!bad, "after three other dispatches: %u wrong", bad);
  for (uint32_t i = 0; i < 2; i++) { f_unview(e, f, i); C(t[i], Release); }
  execDrain(e->exec);
  record_res(e, "F0_sampling", ok, msg);
}

static void test_F1_freed_and_back(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  uint32_t bad;
  f_fill(e, f->va, 100);
  ID3D12Resource *t = f_make(e, f->va);
  uint32_t row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 100); F_CHECK(!bad, "first use: %u of 1024 wrong", bad);
  const uint64_t full = f_bytes(e, t), was = f_stats().given_back;
  F_CHECK(full >= F_BYTES, "only %llu bytes of storage", (unsigned long long)full);
  f_scans(e, 3); F_CHECK(f_stats().given_back == was, "freed while a descriptor names it");
  f_unview(e, f, 0);
  f_scans(e, 1); F_CHECK(f_stats().given_back == was, "freed after one scan");
  f_scans(e, 1); F_CHECK(f_stats().given_back == was + 1, "not freed after two scans: given_back %llu kept %llu", (unsigned long long)f_stats().given_back, (unsigned long long)f_stats().kept);
  const uint64_t left = g_nobytes ? 0 : f_bytes(e, t); F_CHECK(!left, "%llu of %llu bytes still there", (unsigned long long)left, (unsigned long long)full);
  // It comes back unchanged.
  row = f_view(e, f, 1, t);
  bad = f_wrong(e, row, 100); F_CHECK(!bad, "back again: %u of 1024 wrong", bad);
  record_res(e, "F1_freed_after_two_scans_and_back", ok, msg);

  // One page is written while the copy is away, the other one is not.
  ok = 1; msg[0] = 0;
  uint32_t n = (uint32_t)f_stats().given_back;
  f_unview(e, f, 1); f_scans(e, 2);
  F_CHECK(f_stats().given_back == n + 1, "not freed");
  f_fill(e, f->va, 200);
  row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 200); F_CHECK(!bad, "after a CPU write while away: %u of 1024 wrong", bad);
  // Other physical pages are mapped there while it is away.
  n = (uint32_t)f_stats().given_back;
  f_unview(e, f, 0); f_scans(e, 2);
  F_CHECK(f_stats().given_back == n + 1, "not freed the second time");
  const uint64_t other = f->va + 2 * MEM_PAGE;
  f_fill(e, other, 300);
  uint32_t pg[2] = {f->phys + 2, f->phys + 3};
  ExecMap em = {.va = f->va, .first_page = 0, .pages = 2};
  memLimitCheck();
  if (memMap(e->mem, f->va, pg, 2, MEM_R | MEM_W) != MEM_OK || gfxQueueMapPages(e->q0, &em, 1, pg, 2, NULL, NULL) != S_OK) die_msg("remap");
  row = f_view(e, f, 0, t);   // not drained: the edit is still queued
  bad = f_wrong(e, row, 300); F_CHECK(!bad, "after other pages came while away: %u of 1024 wrong", bad);
  pg[0] = f->phys; pg[1] = f->phys + 1;
  memLimitCheck();
  if (memMap(e->mem, f->va, pg, 2, MEM_R | MEM_W) != MEM_OK || gfxQueueMapPages(e->q0, &em, 1, pg, 2, NULL, NULL) != S_OK) die_msg("remap back");
  bad = f_wrong(e, row, 200); F_CHECK(!bad, "after the first pages came back in use: %u of 1024 wrong", bad);
  f_unview(e, f, 0);
  C(t, Release);
  execDrain(e->exec);
  record_res(e, "F2_memory_changed_while_away", ok, msg);
}

static int g_listed;   // argument "listed": the planted fault, something goes on the resident list and off it again in each round; F3 must fail
static void test_F3_neighbours(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  ID3D12Resource *t[F_TEX]; uint32_t row[F_TEX], bad;
  for (uint32_t i = 0; i < F_TEX; i++) {
    f_fill(e, f->va + i * (uint64_t)F_BYTES, 1000 + i * 77777);
    t[i] = f_make(e, f->va + i * (uint64_t)F_BYTES);
    row[i] = f_view(e, f, i, t[i]);
  }
  for (uint32_t i = 0; i < F_TEX; i++) { bad = f_wrong(e, row[i], 1000 + i * 77777); F_CHECK(!bad, "texture %u at first: %u wrong", i, bad); }
  XnLedgerStats l0 = {0}, l1 = {0};
  xnLedgerSnapshot(memLedger(e->mem), &l0);
  for (uint32_t round = 0; round < 4 && ok; round++) {
    const uint64_t was = f_stats().given_back;
    id<MTLBuffer> planted = g_listed ? [e->mtl newBufferWithLength:16384 options:MTLResourceStorageModeShared] : nil;
    if (planted) xnLedgerAddMtl(memLedger(e->mem), planted, XN_LEDGER_EXEC_MISC, XN_LEDGER_AUTO_BYTES, 0);
    for (uint32_t i = round & 1; i < F_TEX; i += 2) f_unview(e, f, i);
    f_scans(e, 2);
    F_CHECK(f_stats().given_back == was + F_TEX / 2, "round %u: %llu freed, not %u", round, (unsigned long long)(f_stats().given_back - was), F_TEX / 2);
    for (uint32_t i = round & 1; i < F_TEX; i += 2) { const uint64_t b = f_bytes(e, t[i]); F_CHECK(!b, "round %u: texture %u still has %llu bytes", round, i, (unsigned long long)b); }
    for (uint32_t i = ~round & 1; i < F_TEX; i += 2) { bad = f_wrong(e, row[i], 1000 + i * 77777); F_CHECK(!bad, "round %u: neighbour %u: %u wrong", round, i, bad); }
    for (uint32_t i = round & 1; i < F_TEX; i += 2) row[i] = f_view(e, f, i, t[i]);
    for (uint32_t i = 0; i < F_TEX; i++) { bad = f_wrong(e, row[i], 1000 + i * 77777); F_CHECK(!bad, "round %u: texture %u afterwards: %u wrong", round, i, bad); }
    if (planted) { execDrain(e->exec); xnLedgerRemoveMtl(memLedger(e->mem), planted); }
  }
  xnLedgerSnapshot(memLedger(e->mem), &l1);
  // What lies in a shared heap is in the ledger for the statistics only; the heap is on the resident list. So the list's own changes count.
  printf("  F3: in 4 rounds %llu commits of the resident list, %llu requests; %llu entries of the ledger came and %llu went\n", (unsigned long long)(l1.total_commits - l0.total_commits),
         (unsigned long long)(l1.residency_requests - l0.residency_requests), (unsigned long long)(l1.total_adds - l0.total_adds), (unsigned long long)(l1.total_removes - l0.total_removes));
  F_CHECK(l0.total_commits == l1.total_commits && l0.residency_requests == l1.residency_requests && !l1.dirty, "the resident list changed: %llu commits, %llu requests, dirty %d",
          (unsigned long long)(l1.total_commits - l0.total_commits), (unsigned long long)(l1.residency_requests - l0.residency_requests), l1.dirty);
  for (uint32_t i = 0; i < F_TEX; i++) { f_unview(e, f, i); C(t[i], Release); }
  execDrain(e->exec);
  g_caught += g_listed && !strncmp(msg, "the resident list changed", 25);
  record_res(e, "F3_neighbours_of_a_freed_texture", ok, msg);
}

// The cache of placed textures, as xnative_d3d12_bridge.inc uses it.
static XnRaPlacedKey f_key(uint64_t va) {
  return (XnRaPlacedKey){.va = va, .bytes = F_BYTES, .width = F_DIM, .height = F_DIM, .format = F_BC1, .layout = 0x100, .depth = 1, .mips = 1, .dim = 3, .samples = 1};
}
static uint32_t f_cached_view(Env *e, Free *f, uint32_t slot, int *hit) {
  XnRa *ra = gfxDeviceRa(e->dev);
  const XnRaPlacedKey k = f_key(f->va);
  uint64_t id = 0, ptr = 0, wid = 0, wptr = 0;
  ID3D12Resource *res;
  if ((*hit = xn_ra_placed_lookup_pin(ra, &k, &id, &ptr))) { res = (ID3D12Resource *)(uintptr_t)ptr; C(res, AddRef); }
  else {
    res = f_make(e, f->va);
    id = ((GfxResource *)res)->ra_tex_id;
    C(res, AddRef);
    if (xn_ra_placed_register(ra, &k, id, (uint64_t)(uintptr_t)res, &wid, &wptr) != 1) die_msg("placed_register");
  }
  f_scans(e, 3);   // pinned and not named yet: it must survive
  const uint32_t row = f_view(e, f, slot, res);
  if (xn_ra_placed_unpin(ra, id)) die_msg("evicted while pinned");
  C(res, Release);
  return row;
}
static uint64_t f_records(void) { XnTmStats s = {0}; xnTmStatsGet(xnTmGameOwner(g_tm), &s); return s.records; }
static void test_F4_record_ends(Env *e, Free *f) {
  int ok = 1, hit = 0; char msg[160] = "";
  uint32_t bad, w[8];
  const uint64_t none = f_records(), ended = f_stats().ended;
  f_fill(e, f->va, 400);
  uint32_t row = f_cached_view(e, f, 0, &hit);
  bad = f_wrong(e, row, 400); F_CHECK(!hit && !bad, "first: hit %d, %u wrong", hit, bad);
  f_scans(e, 4); F_CHECK(f_records() == none + 1, "the record ended while a descriptor names it");
  // An open command list keeps it, with its storage gone.
  ID3D12GraphicsCommandList *l = NULL;
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList, (void **)&l) != S_OK) die_msg("list");
  C(l, SetDescriptorHeaps, 1, (void *const *)&f->heap);
  mem_read(e, f->heap_va, w, sizeof w);
  const uint64_t back = f_stats().given_back;
  f_unview(e, f, 0);
  f_scans(e, 5);
  F_CHECK(f_stats().given_back == back + 1, "its storage was not freed");
  F_CHECK(f_records() == none + 1 && f_stats().ended == ended, "the record ended under an open command list");
  row = f_cached_view(e, f, 1, &hit);
  bad = f_wrong(e, row, 400); F_CHECK(hit && !bad, "used again before its end: hit %d, %u wrong", hit, bad);
  C(l, Close);
  C(l, Release);
  f_unview(e, f, 1);
  f_scans(e, 5);
  F_CHECK(f_records() == none && f_stats().ended == ended + 1, "the record did not end: %llu records, ended %llu, waiting %llu",
          (unsigned long long)(f_records() - none), (unsigned long long)(f_stats().ended - ended), (unsigned long long)f_stats().waiting);
  // The game needs it again: a new record, with what is in memory now.
  f_fill(e, f->va, 500);
  row = f_cached_view(e, f, 2, &hit);
  bad = f_wrong(e, row, 500); F_CHECK(!hit && !bad, "made again: hit %d, %u wrong", hit, bad);
  f_unview(e, f, 2);
  f_scans(e, 5); F_CHECK(f_records() == none, "the second record did not end");
  F_CHECK(!f_stats().ended_use, "ended_use %llu", (unsigned long long)f_stats().ended_use);
  record_res(e, "F4_record_ends_without_users", ok, msg);

  // Negative control: a descriptor kept outside the heaps comes back after its record has ended.
  ok = 1; msg[0] = 0;
  execDrain(e->exec);
  f_scans(e, 1);   // forgets the ended records whose work is done
  mem_write(e, f->heap_va, w, sizeof w);
  const uint64_t seen = f_stats().ended_use;
  f_scans(e, 1);
  F_CHECK(f_stats().ended_use == seen + 1, "ended_use %llu", (unsigned long long)f_stats().ended_use);
  f_unview(e, f, 0);
  record_res(e, "F5_late_descriptor_is_counted", ok, msg);
}
static void f_execute(Env *e, ID3D12GraphicsCommandList6 *cl) {
  void *lists[1] = {cl};
  C(cl, Close);
  memLimitCheck();
  C(e->q0, ExecuteCommandLists, 1, lists);
}
// The copy's memory is written by the GPU through another, writable texture at the same address: one texel of it is one block.
static void f_clear_alias(Env *e, ID3D12GraphicsCommandList6 *cl, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t c) {
  const float v = (float)((c & 1 ? 0xf800 : 0) | (c & 2 ? 0x07e0 : 0) | (c & 4 ? 0x001f : 0)) / 65535.0f, col[4] = {v, v, 0, 0};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  C(cl, ClearRenderTargetView, rtv, col, 0, NULL);
  f_execute(e, cl);
}
// A write that nobody reported ("late"). In place, the barrier of f_now asks the old engine itself; away, only the report says that the copy is old.
static int late_caught(const char *msg) { return !strncmp(msg, "old content after", 17) || !strncmp(msg, "written through an alias while away", 35) || !strncmp(msg, "written while away", 18); }
// The game says that t has the memory now that something else was drawn into. Without that, a descriptor written before the draw may go on
// showing the old bytes: two resources that share memory need this barrier between their uses, or what is read is undefined.
static int g_bare;   // argument "bare": without that barrier; the cases of F8 and F9 must then fail
static void f_now(Env *e, ID3D12GraphicsCommandList6 *cl, ID3D12Resource *t) {
  if (!g_tm || g_bare) return;
  const D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {.pResourceAfter = t}};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  C(cl, ResourceBarrier, 1, &b);
  f_execute(e, cl);
}
static void test_F8_written_later(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  uint32_t bad;
  ID3D12GraphicsCommandList6 *cl = NULL;
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  f_fill(e, f->va, 800);
  ID3D12Resource *t = f_make(e, f->va), *rt = NULL, *up = NULL;
  uint32_t row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 800); F_CHECK(!bad, "first use: %u wrong", bad);
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 11 /* R16G16B16A16_UNORM */, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the writable alias");
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  f_clear_alias(e, cl, rtv, 5);
  f_now(e, cl, t);
  bad = f_wrong(e, row, F_ONE | 5); F_CHECK(!bad, "old content after a write through an alias: %u wrong", bad);
  uint64_t was = f_stats().given_back;
  f_unview(e, f, 0); f_scans(e, 2);
  F_CHECK(f_stats().given_back == was + 1, "not freed");
  f_clear_alias(e, cl, rtv, 3);
  f_scans(e, 2);
  row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, F_ONE | 3); F_CHECK(!bad, "written through an alias while away: %u wrong", bad);
  g_caught += late_caught(msg);
  record_res(e, "F8_written_through_an_alias", ok, msg);

  // A copy command writes into the read-only texture itself, whose storage is gone.
  ok = 1; msg[0] = 0;
  C(rt, Release);
  execDrain(e->exec);
  was = f_stats().given_back;
  f_unview(e, f, 0); f_scans(e, 2);
  F_CHECK(f_stats().given_back == was + 1, "not freed");
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = F_BYTES, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  if (C(e->dev, CreateCommittedResource, &hp, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up) != S_OK) die_msg("upload buffer");
  f_fill(e, C(up, GetGPUVirtualAddress), 900);
  D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = t, .Type = 0, .SubresourceIndex = 0};
  D3D12_TEXTURE_COPY_LOCATION src = {.pResource = up, .Type = 1, .PlacedFootprint = {0, {F_BC1, F_DIM, F_DIM, 1, F_PITCH}}};
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  C(cl, CopyTextureRegion, &dst, 0, 0, 0, &src, NULL);
  f_execute(e, cl);
  row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 900); F_CHECK(!bad, "after a copy into it: %u wrong", bad);
  {   // guest memory is the truth: the bytes must have gone back there
    uint16_t *b = malloc(F_BYTES), want;
    mem_read(e, f->va, b, F_BYTES);
    bad = 0;
    for (uint32_t i = 0; i < F_BLOCKS * F_BLOCKS; i++) {
      const uint32_t c = f_colour(900, i % F_BLOCKS, i / F_BLOCKS);
      want = (uint16_t)((c & 1 ? 0xf800 : 0) | (c & 2 ? 0x07e0 : 0) | (c & 4 ? 0x001f : 0));
      bad += b[i * 4] != want;
    }
    free(b);
    F_CHECK(!bad, "guest memory is old after a copy into it: %u of %u blocks wrong", bad, F_BLOCKS * F_BLOCKS);
  }
  was = f_stats().given_back;
  f_unview(e, f, 0); f_scans(e, 2);
  F_CHECK(f_stats().given_back == was + 1, "not freed after the copy");
  row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 900); F_CHECK(!bad, "copied into, freed and back: %u wrong", bad);
  g_caught += !strncmp(msg, "guest memory is old", 19);
  record_res(e, "F8_destination_of_a_copy", ok, msg);
  f_unview(e, f, 0);
  C(up, Release);
  C(cl, Release);
  C(t, Release);
  execDrain(e->exec);
}
// The other GPU writes to a read-only texture's memory. Each is done twice: with the copy in place, and with its storage gone.
// (Resolves are not among them: gfx_cmdlist.c refuses ResolveSubresource and the queries, so they write nothing.)
// Two 32-bit words make a block. Both get the colour in either half: the first texel of the block is then colour c, for c = 1..3.
enum { W_DEPTH, W_UAV_CLEAR, W_UAV_SHADER, W_KINDS };
enum { F_NO_HTILE = (int)0x80000000u };   // as in tex_layout.c; without it HTILE comes before the depth data
typedef struct { int kind; ID3D12Resource *res; D3D12_CPU_DESCRIPTOR_HANDLE cpu; D3D12_GPU_DESCRIPTOR_HANDLE gpu; uint32_t row; } Late;
static uint32_t late_word(uint32_t c) { const uint32_t v = (c & 1 ? 0xf800u : 0) | (c & 2 ? 0x07e0u : 0); return v | v << 16; }
static void late_write(Env *e, ID3D12GraphicsCommandList6 *cl, const Late *w, uint32_t c) {
  execDrain(e->exec);
  if (w->kind == W_UAV_SHADER) {
    LitmusArgs a = {.mode = 1, .row = w->row, .width = F_BLOCKS * 2, .height = F_BLOCKS, .salt = late_word(c), .flag = 1};
    run_litmus_kernel(e, 0, &a, 1, 1);
    execDrain(e->exec);   // a shader's writes are known once the work has ended
    return;
  }
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  if (w->kind == W_DEPTH) {
    // As depth the colour is in the low half; the high half makes it a number between 0.5 and 1.
    const uint32_t bits = 0x3f000000u | (late_word(c) & 0xffffu);
    float v;
    memcpy(&v, &bits, 4);
    C(cl, ClearDepthStencilView, w->cpu, D3D12_CLEAR_FLAG_DEPTH, v, 0, 0, NULL);
  } else {
    const uint32_t v = late_word(c);
    const UINT px[4] = {v & 255u, v >> 8 & 255u, v >> 16 & 255u, v >> 24};
    C(cl, SetDescriptorHeaps, 1, (void *const *)&e->view_heap);
    C(cl, ClearUnorderedAccessViewUint, w->gpu, w->cpu, w->res, px, 0, NULL);
  }
  f_execute(e, cl);
}
// What the owner was told of the last surface made, and how often of a write to one.
static const XnTmOps *g_real_ops;
static uint64_t g_told_va, g_told_bytes;
static _Atomic int g_told_writes;
// Armed: guest bytes that another thread of the game writes right behind each look of the owner (sync).
static struct { Env *e; uint64_t va; const void *from; size_t n; } g_behind_sync;
static void sync_then_write(XnTmGame *g) {
  g_real_ops->sync(g);
  if (g_behind_sync.n) mem_write(g_behind_sync.e, g_behind_sync.va, g_behind_sync.from, g_behind_sync.n);
}
static void log_surface(XnTmGame *g, TexId id, uint64_t va, uint64_t bytes) { g_told_va = va; g_told_bytes = bytes; g_real_ops->surface(g, id, va, bytes); }
static void log_surface_wrote(XnTmGame *g, uint32_t q, TexId id, uint64_t at) {
  atomic_fetch_add(&g_told_writes, 1);
  if (!g_late) g_real_ops->surface_wrote(g, q, id, at);   // late: the planted fault
}
// A depth texture with HTILE, as the game has them: the HTILE bytes come first, the depth data after them. A clear writes the
// depth data only. The read-only texture lies over the depth data alone (over_both 0), or over the HTILE and the first page of
// the depth data (1): there the HTILE half must stay as it was. It is linear, so its first 64 rows of blocks are its first page.
typedef struct { uint32_t wrong[2], not_cleared[2]; } Half;   // of 512 samples a page
static uint32_t f_rgb(uint32_t c) { return 0xff000000u | (c & 1 ? 0xffu : 0) | (c & 2 ? 0xff00u : 0) | (c & 4 ? 0xff0000u : 0); }
static Half f_halves(Env *e, uint32_t row, uint32_t seed, uint32_t c, int over_both) {
  static uint32_t got[1024];
  Half h = {0};
  f_sample(e, 0, row);
  execDrain(e->exec);
  mem_read(e, e->scratch_va + 32768ull, got, sizeof got);
  for (uint32_t i = 0; i < 1024; i++) {
    const uint32_t pg = i / 32 * 4 * F_PITCH / (uint32_t)MEM_PAGE, was = f_colour(seed, i % 32 * 4, i / 32 * 4);
    h.wrong[pg] += got[i] != f_rgb(over_both && !pg ? was : c);
    h.not_cleared[pg] += got[i] != f_rgb(c);
  }
  return h;
}
// The first four pages as they are, past the access checks: a CPU read of HTILE the GPU has written aborts, in either engine.
static void f_pages(Env *e, Free *f, uint32_t *to) {
  for (uint32_t i = 0; i < 4; i++) {
    const void *b = memPageBytes(e->mem, f->phys + i);
    if (!b) die_msg("page %u has no bytes", i);
    memcpy((uint8_t *)to + i * MEM_PAGE, b, MEM_PAGE);
  }
}
// The old engine refreshes a texture when a view of it is made or copied, not at each submit. So it is measured twice here, and
// only reported: it is what the new one is compared with, not what is under test.
static void f_old_says(Env *e, const char *name, uint32_t same, uint32_t again, uint32_t of) {
  (void)e;
  printf("  [OLD ENGINE] %s: after the write %u of %u wrong through the same view, %u through a view made again\n", name, same, of, again);
}
static void f_depth_htile(Env *e, Free *f, ID3D12GraphicsCommandList6 *cl, ID3D12DescriptorHeap *dsv, const char *name, int over_both) {
  int ok = 1; char msg[160] = "";
  const uint32_t seed = 1150 + 10 * (uint32_t)over_both;
  Late w = {.kind = W_DEPTH, .cpu = cpu_at(e->dev, dsv, 0)};
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS * 2, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 40 /* D32_FLOAT */, .SampleDesc = {1, 0}, .Layout = 0x118, .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  const uint64_t va = f->va + (over_both ? 0 : MEM_PAGE);
  f_fill(e, f->va, seed + 1); f_fill(e, f->va + F_BYTES, seed + 2); f_fill(e, va, seed);
  const uint32_t words = MEM_PAGE / 4;
  uint32_t *was = malloc(4 * MEM_PAGE), *now = malloc(4 * MEM_PAGE);
  f_pages(e, f, was);
  ID3D12Resource *t = f_make(e, va);
  uint32_t row = f_view(e, f, 0, t);
  uint32_t bad = f_wrong(e, row, seed); F_CHECK(!bad, "first use: %u wrong", bad);
  // The depth texture comes last: once it is there, the CPU may not touch its HTILE page (case F11).
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&w.res) != S_OK || !w.res) die_msg("%s: the depth texture", name);
  C(e->dev, CreateDepthStencilView, w.res, NULL, w.cpu);
  const GfxResource *dr = (const GfxResource *)w.res;
  const uint64_t data = dr->layout.plane_offset[0], all = dr->bytes;
  if (data != MEM_PAGE || all != data + F_BYTES) die_msg("%s: depth data at %llu, %llu bytes in all", name, (unsigned long long)data, (unsigned long long)all);
  printf("  %s: HTILE bytes 0..%llu, depth data %llu..%llu, texture %llu..%llu", name, (unsigned long long)data, (unsigned long long)data,
         (unsigned long long)all, (unsigned long long)(va - f->va), (unsigned long long)(va - f->va + F_BYTES));
  if (g_tm) printf("; told as written: %llu..%llu", (unsigned long long)(g_told_va - f->va), (unsigned long long)(g_told_va - f->va + g_told_bytes));
  printf("\n");
  if (g_tm) F_CHECK(g_told_va == f->va && g_told_bytes >= all, "told of fewer bytes than the texture has");
  for (uint32_t c = 1; c <= (g_tm ? 2u : 1u); c++) {
    if (c == 2) {   // the same with its storage gone
      const uint64_t given = f_stats().given_back;
      f_unview(e, f, 0); f_scans(e, 2);
      F_CHECK(f_stats().given_back == given + 1, "not freed");
    }
    const int told = atomic_load(&g_told_writes);
    late_write(e, cl, &w, c);
    if (c == 2) { f_scans(e, 2); row = f_view(e, f, 0, t); }   // the new descriptor says it, too
    else f_now(e, cl, t);
    Half h = f_halves(e, row, seed, c, over_both);
    if (!g_tm) {
      const Half first = h;
      row = f_view(e, f, 0, t);
      h = f_halves(e, row, seed, c, over_both);
      f_old_says(e, name, first.wrong[0] + first.wrong[1], h.wrong[0] + h.wrong[1], 1024);
    }
    if (g_tm) F_CHECK(atomic_load(&g_told_writes) > told, "the clear was not told");
    printf("    clear %u: samples not the cleared colour: page 0 %u, page 1 %u of 512; not as wanted: %u, %u; guest words changed, page 0..3:", c,
           h.not_cleared[0], h.not_cleared[1], h.wrong[0], h.wrong[1]);
    f_pages(e, f, now);
    uint32_t diff[4] = {0};
    for (uint32_t i = 0; i < 4 * words; i++) diff[i / words] += now[i] != was[i];
    printf(" %u %u %u %u of %u\n", diff[0], diff[1], diff[2], diff[3], words);
    if (g_tm) F_CHECK(!(h.wrong[0] + h.wrong[1]), "%s: %u and %u wrong of 512 each", c == 1 ? "old content after the write" : "written while away", h.wrong[0], h.wrong[1]);
    F_CHECK(!diff[0] && !diff[3], "written outside the depth data: %u words before, %u after", diff[0], diff[3]);
  }
  g_caught += late_caught(msg);
  record_res(e, name, ok, msg);
  execDrain(e->exec);
  f_unview(e, f, 0);
  free(was); free(now);
  C(w.res, Release);
  C(t, Release);
  execDrain(e->exec);
}
// A new texture where a depth texture that still exists has its HTILE. Of that page the old engine knows only metadata, and it
// ends the program when the CPU touches such a page, unless a texture lies there too. Textures of the new owner count as well.
enum { H_HOST_W, H_HOST_R, H_PAGE_W, H_CPU_W, H_CPU_R, H_KINDS };   // F11<digit> runs one alone; page: as DirectStorage writes
static ID3D12Resource *f_depth(Env *e, uint64_t va) {
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS * 2, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 40 /* D32_FLOAT */, .SampleDesc = {1, 0}, .Layout = 0x118, .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
  ID3D12Resource *z = NULL;
  if (gfxCreatePlacedResourceAtVa(e->dev, va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&z) != S_OK || !z) die_msg("the depth texture");
  if (((GfxResource *)z)->layout.plane_offset[0] != MEM_PAGE) die_msg("the HTILE is not the first page");
  return z;
}
// Eight bytes, as the guest's own instruction would touch them.
static uint64_t f_guest(Env *e, uint64_t va, uint32_t access, uint64_t v) {
  const MemVerdict mv = memFault(e->mem, va, 8, access);
  void *at = mv.what == MEM_FAULT_BY_HAND ? mv.hand : mv.what == MEM_FAULT_RETRY ? (void *)(uintptr_t)va : NULL;
  if (!at) die_msg("memFault: %d", (int)mv.what);
  if (access == MEM_W) memcpy(at, &v, 8); else memcpy(&v, at, 8);
  if (mv.what == MEM_FAULT_BY_HAND) memFaultDone(e->mem, va, 8);
  return v;
}
static void f_over_htile(Env *e, Free *f, int how, const char *name) {
  int ok = 1; char msg[160] = "";
  const uint32_t before = 1300 + 2 * (uint32_t)how, after = before + 1;
  f_fill(e, f->va, before);
  ID3D12Resource *z = f_depth(e, f->va), *t = f_make(e, f->va);
  uint32_t row = f_view(e, f, 0, t);
  uint32_t bad = f_wrong(e, row, before); F_CHECK(!bad, "first use: %u wrong", bad);
  const uint8_t *page = memPageBytes(e->mem, f->phys);
  static uint8_t got[MEM_PAGE];
  if (how == H_HOST_W) {
    f_fill(e, f->va, after);
  } else if (how == H_HOST_R) {
    mem_read(e, f->va, got, sizeof got);
    F_CHECK(!memcmp(got, page, sizeof got), "read other bytes than the page has");
  } else if (how == H_PAGE_W) {
    f_fill(e, f->va + 2 * F_BYTES, after);   // the bytes, made elsewhere
    for (uint32_t i = 0; i < 2; i++) {
      void *to = memPageHostBegin(e->mem, f->phys + i, 0, MEM_PAGE);
      if (!to) die_msg("memPageHostBegin");
      memcpy(to, memPageBytes(e->mem, f->phys + 4 + i), MEM_PAGE);
      memPageHostEnd(e->mem, f->phys + i);
    }
  } else {   // the first block of each part of the HTILE page
    static uint32_t px[1024];
    uint32_t want[4] = {0};
    for (uint32_t p = 0; p < 4; p++) {
      const uint64_t at = p * (MEM_PAGE / 4);
      if (how == H_CPU_R) {
        uint64_t is;
        memcpy(&is, page + at, 8);
        F_CHECK(f_guest(e, f->va + at, MEM_R, 0) == is, "part %u: read other bytes than the page has", p);
        continue;
      }
      const uint32_t c = f_colour(before, 0, p * 16) ^ 7u;
      const uint64_t half = (c & 1 ? 0xf800u : 0) | (c & 2 ? 0x07e0u : 0) | (c & 4 ? 0x001fu : 0);
      f_guest(e, f->va + at, MEM_W, half | half << 16);
      want[p] = f_rgb(c);
    }
    if (how == H_CPU_W) {
      row = f_view(e, f, 0, t);
      bad = f_wrong(e, row, before); F_CHECK(bad == 4, "%u samples changed, not the 4 written", bad);
      mem_read(e, e->scratch_va + 32768ull, px, sizeof px);
      for (uint32_t p = 0; p < 4; p++) F_CHECK(px[p * 128] == want[p], "part %u: %08x, not %08x", p, px[p * 128], want[p]);
    }
  }
  if (how == H_HOST_W || how == H_PAGE_W) {
    row = f_view(e, f, 0, t);
    bad = f_wrong(e, row, after); F_CHECK(!bad, "after the write: %u wrong", bad);
  }
  record_res(e, name, ok, msg);
  execDrain(e->exec);
  f_unview(e, f, 0);
  C(t, Release);
  C(z, Release);
  execDrain(e->exec);
}
static void test_F11_cpu_over_htile(Env *e, Free *f) {
  static const char *const name[H_KINDS] = {"F11_host_write_over_htile", "F11_host_read_over_htile", "F11_page_write_over_htile", "F11_cpu_write_over_htile", "F11_cpu_read_over_htile"};
  for (int how = 0; how < H_KINDS; how++)
    if (!g_only || strlen(g_only) < 4 || g_only[3] == '0' + how) run_case(e, name[how], ^{ f_over_htile(e, f, how, name[how]); });
}
// The check itself must work: with nothing but HTILE on the page, a CPU access still ends the program. Only alone: F12w, F12r.
static void test_F12_only_htile(Env *e, Free *f) {
  f_fill(e, f->va, 1350);
  f_fill(e, f->va + 2 * F_BYTES, 1350);
  ID3D12Resource *z = f_depth(e, f->va);
  ID3D12Resource *t = f_make(e, f->va + 2 * F_BYTES);   // the new owner has a texture, but elsewhere
  const uint32_t bad = f_wrong(e, f_view(e, f, 0, t), 1350);
  if (bad) die_msg("the other texture: %u wrong", bad);
  printf("  F12: the CPU touches the HTILE now\n");
  if (g_only[3] == 'r') { static uint8_t got[MEM_PAGE]; mem_read(e, f->va, got, sizeof got); } else f_fill(e, f->va, 1351);
  record_res(e, "F12_only_htile", 0, "the access was let through");
  f_unview(e, f, 0);
  C(t, Release);
  C(z, Release);
  execDrain(e->exec);
}
static void test_F9_other_writes(Env *e, Free *f) {
  static const char *const name[W_KINDS] = {"F9_depth_clear_over_it", "F9_uav_clear_over_it", "F9_uav_shader_write_over_it"};
  ID3D12GraphicsCommandList6 *cl = NULL;
  ID3D12DescriptorHeap *dsv = NULL;
  D3D12_DESCRIPTOR_HEAP_DESC dh = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, 0, 0};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  if (C(e->dev, CreateDescriptorHeap, &dh, &IID_ID3D12DescriptorHeap, (void **)&dsv) != S_OK) die_msg("depth heap");
  for (int kind = 0; kind < W_KINDS; kind++) run_case(e, name[kind], ^{
    int ok = 1; char msg[160] = "";
    uint32_t bad; const uint32_t seed = 1100 + (uint32_t)kind;
    Late w = {.kind = kind};
    f_fill(e, f->va, seed);
    ID3D12Resource *t = f_make(e, f->va);
    uint32_t row = f_view(e, f, 0, t);
    bad = f_wrong(e, row, seed); F_CHECK(!bad, "first use: %u wrong", bad);
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS * 2, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                              .Format = kind == W_DEPTH ? 40 /* D32_FLOAT */ : 28 /* R8G8B8A8_UNORM */, .SampleDesc = {1, 0},
                              .Layout = kind == W_DEPTH ? 0x118 /* depth has a tile mode of its own; a clear writes the same word everywhere */ : 0x100,
                              .Flags = kind == W_DEPTH ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | F_NO_HTILE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&w.res) != S_OK || !w.res) die_msg("%s: the writable alias", name[kind]);
    if (kind == W_DEPTH) { w.cpu = cpu_at(e->dev, dsv, 0); C(e->dev, CreateDepthStencilView, w.res, NULL, w.cpu); }
    else {
      const uint32_t slot = e->next_view;
      w.row = make_uav_row(e, w.res);
      w.cpu = cpu_at(e->dev, e->view_heap, slot);
      C(e->view_heap, GetGPUDescriptorHandleForHeapStart, &w.gpu);
      w.gpu.ptr += (uint64_t)slot * C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    late_write(e, cl, &w, 1);
    f_now(e, cl, t);
    bad = f_wrong(e, row, F_ONE | 1);
    if (g_tm) F_CHECK(!bad, "old content after the write: %u wrong", bad);
    else { row = f_view(e, f, 0, t); f_old_says(e, name[kind], bad, f_wrong(e, row, F_ONE | 1), 1024); }
    if (g_tm) {
      const uint64_t was = f_stats().given_back;
      f_unview(e, f, 0); f_scans(e, 2);
      F_CHECK(f_stats().given_back == was + 1, "not freed");
      late_write(e, cl, &w, 2);
      f_scans(e, 2);
      row = f_view(e, f, 0, t);
      bad = f_wrong(e, row, F_ONE | 2); F_CHECK(!bad, "written while away: %u wrong", bad);
    }
    g_caught += late_caught(msg);
    record_res(e, name[kind], ok, msg);
    execDrain(e->exec);
    f_unview(e, f, 0);
    C(w.res, Release);
    C(t, Release);
    execDrain(e->exec);
  });
  run_case(e, "F9_depth_clear_with_htile", ^{ f_depth_htile(e, f, cl, dsv, "F9_depth_clear_with_htile", 0); });
  run_case(e, "F9_depth_clear_htile_under_it", ^{ f_depth_htile(e, f, cl, dsv, "F9_depth_clear_htile_under_it", 1); });
  C(dsv, Release);
  C(cl, Release);
}
// Work that samples the copy is queued behind a fence nobody has signalled. The copy must not even be offered for release
// before that work has run, whatever the scans say. q: the queue of the sampling work; `blocked`: the queue that waits.
static void f_pending(Env *e, Free *f, const char *name, ID3D12CommandQueue *q, ID3D12CommandQueue *blocked, int back) {
  if (!ON(name)) return;
  int ok = 1; char msg[160] = "";
  uint32_t bad;
  f_fill(e, f->va, 600);
  ID3D12Resource *t = f_make(e, f->va);
  uint32_t row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, 600); F_CHECK(!bad, "first use: %u wrong", bad);
  const uint64_t full = f_bytes(e, t);
  f_scans(e, 2);
  const uint64_t go = ++e->fence_val, after = ++e->fence_val;
  C(blocked, Wait, e->fence, go);
  f_sample(e, gfxQueueIndex(q), row);
  C(blocked, Signal, e->fence, after);
  f_unview(e, f, 0);
  XnTmFreeStats f0 = {0}, f1 = {0};
  const XnTmGameStats s0 = f_stats();
  xnTmGameScans(g_tm, &f0);
  for (int i = 0; i < 500; i++) { xnTmGamePresent(g_tm); usleep(200); }
  xnTmGameScans(g_tm, &f1);
  XnTmGameStats s1 = f_stats();
  F_CHECK(s1.given_back == s0.given_back && s1.kept == s0.kept, "offered for release before the work ran: given back %llu, refused %llu",
          (unsigned long long)(s1.given_back - s0.given_back), (unsigned long long)(s1.kept - s0.kept));
  F_CHECK(f1.behind > f0.behind, "no scan had to wait");
  uint64_t bytes = 0;
  execTexturePhysBytes(e->exec, &((GfxResource *)t)->tex, 1, &bytes);
  F_CHECK(bytes == full, "%llu of %llu bytes left", (unsigned long long)bytes, (unsigned long long)full);
  uint32_t row2 = 0;
  if (back) { row2 = f_view(e, f, 1, t); F_CHECK(row2 == row, "another row"); }
  C(e->fence, Signal, go);
  bad = f_result(e, 600); F_CHECK(!bad, "the waiting work: %u of 1024 wrong", bad);
  if (back) {
    f_scans(e, 4);
    s1 = f_stats(); F_CHECK(s1.given_back == s0.given_back, "freed although it is named again");
    bad = f_wrong(e, row2, 600); F_CHECK(!bad, "named again: %u wrong", bad);
    f_unview(e, f, 1);
  }
  f_scans(e, 3);
  s1 = f_stats(); F_CHECK(s1.given_back == s0.given_back + 1, "not freed once the work has run: given back %llu, refused %llu", (unsigned long long)(s1.given_back - s0.given_back), (unsigned long long)(s1.kept - s0.kept));
  C(t, Release);
  execDrain(e->exec);
  g_caught += !strncmp(msg, "offered for release before", 26);
  record_res(e, name, ok, msg);
}
static void test_F6_not_before_the_gpu(Env *e, Free *f) {
  ID3D12CommandQueue *copy = NULL;
  D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_COPY};
  if (C(e->dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&copy) != S_OK) die_msg("copy queue");
  f_pending(e, f, "F6_direct_queue_behind_a_fence", e->q0, e->q0, 0);
  f_pending(e, f, "F6_compute_queue_behind_a_fence", e->q1, e->q1, 0);
  f_pending(e, f, "F6_only_the_copy_queue_is_behind", e->q0, copy, 0);
  f_pending(e, f, "F7_direct_named_again_meanwhile", e->q0, e->q0, 1);
  f_pending(e, f, "F7_compute_named_again_meanwhile", e->q1, e->q1, 1);
  C(copy, Release);
}
// An unmap is queued on queue 0, behind a fence nobody has signalled. Work queued later on queue 1 overtakes it, so it runs while
// the pages are still there and must find the texture as guest memory is.
static int f_overtake(Env *e, ID3D12Fence *side, uint64_t v, uint32_t row) {   // 0: it did not run while queue 0 waits
  f_sample(e, gfxQueueIndex(e->q1), row);
  C(e->q1, Signal, side, v);
  for (int i = 0; i < 25000 && C(side, GetCompletedValue) < v; i++) usleep(200);
  return C(side, GetCompletedValue) >= v;
}
// The copy has nothing: no tile (0), or tiles full of zeros (black).
static int f_empty(Env *e) {
  static uint32_t got[1024];
  mem_read(e, e->scratch_va + 32768ull, got, sizeof got);
  for (uint32_t i = 0; i < 1024; i++) if (got[i] & 0xffffffu) return 0;
  return 1;
}
static void f_overtaken(Env *e, Free *f, const char *name, int away) {
  int ok = 1; char msg[160] = "";
  uint32_t bad, none[2] = {MEM_NONE, MEM_NONE}, pg[2] = {f->phys, f->phys + 1};
  const uint32_t first = 1200 + 10 * (uint32_t)away, before = first + 1, now = first + 2;
  const ExecMap em = {.va = f->va, .first_page = 0, .pages = 2};
  ID3D12Fence *side = NULL;
  if (C(e->dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&side) != S_OK) die_msg("second fence");
  f_fill(e, f->va, first);
  ID3D12Resource *t = f_make(e, f->va);
  uint32_t row = f_view(e, f, 0, t);
  bad = f_wrong(e, row, first); F_CHECK(!bad, "first use: %u wrong", bad);
  const uint64_t go = ++e->fence_val;
  C(e->q0, Wait, e->fence, go);
  // The control: the same without an unmap. Queue 1 runs past queue 0 and sees what the CPU wrote.
  f_fill(e, f->va, before);
  int ran = f_overtake(e, side, 1, row);
  F_CHECK(ran, "control: queue 1 did not run while queue 0 waits");
  if (ran) { bad = f_read(e, before); F_CHECK(!bad, "control, no unmap queued: %u wrong", bad); }
  if (away) {
    // Scans go on only when queue 0 has run.
    C(e->fence, Signal, go);
    execDrain(e->exec);
    const uint64_t was = f_stats().given_back;
    f_unview(e, f, 0); f_scans(e, 2);
    F_CHECK(f_stats().given_back == was + 1, "not freed");
    const uint64_t left = f_bytes(e, t);   // its dispatches take the tiles away; until then the old bytes are still there
    F_CHECK(!left, "%llu bytes still there", (unsigned long long)left);
    C(e->q0, Wait, e->fence, go + 1);
    e->fence_val = go + 1;
  }
  memLimitCheck();
  if (gfxQueueMapPages(e->q0, &em, 1, none, 2, NULL, NULL) != S_OK) die_msg("unmap");
  f_fill(e, f->va, now);   // the CPU's own mapping stays
  if (away) row = f_view(e, f, 0, t);
  ran = f_overtake(e, side, 2, row);
  F_CHECK(ran, "queue 1 did not run while queue 0 waits");
  F_CHECK(C(e->fence, GetCompletedValue) < e->fence_val, "queue 0 was let go too early");
  if (ran && ok && (bad = f_read(e, now))) {
    // Why: the sync skipped the parts because an unmap is announced, so the copy is as it was made last, or empty.
    if (away ? f_empty(e) : !f_read(e, before)) F_CHECK(0, "skipped for an unmap that has not run: %s", away ? "the copy is empty" : "the copy is old");
    else F_CHECK(0, "%u wrong, but neither %s nor right", bad, away ? "empty" : "old");
  }
  // Then the unmap runs, and the pages come back.
  C(e->fence, Signal, e->fence_val);
  execDrain(e->exec);
  memLimitCheck();
  if (gfxQueueMapPages(e->q0, &em, 1, pg, 2, NULL, NULL) != S_OK) die_msg("map again");
  bad = f_wrong(e, row, now); F_CHECK(!bad, "mapped again: %u wrong", bad);
  g_caught += !strncmp(msg, "skipped for an unmap", 20);
  record_res(e, name, ok, msg);
  f_unview(e, f, 0);
  C(t, Release);
  execDrain(e->exec);
  C(side, Release);
}
static void test_F10_unmap_overtaken(Env *e, Free *f) {
  f_overtaken(e, f, "F10_unmap_overtaken_copy_in_place", 0);
  f_overtaken(e, f, "F10_unmap_overtaken_copy_away", 1);
}
// F13: a copy command into a part of a read-only texture, and a write to other bytes of the texture after it was queued
// The copy waits behind a fence. Meanwhile the CPU, or DirectStorage, writes elements the copy does not touch. In the end every
// byte of the memory has to be: the copy's where it copied, the later writer's where that wrote, and otherwise what was there.
static int g_known;   // known failures of the old engine
typedef struct { uint32_t level, slice, x, y, z, w, h, d; } CopyBox;   // texels; w 0: the whole level
typedef struct {
  const char *name;
  uint32_t format, dim, w, h, d, levels, slices, mode;
  uint32_t ncopies; CopyBox copy[3];
  int level, slice;     // what is written meanwhile: every element there that is not copied; -1: any
  int ds;               // by page, as DirectStorage does
  int share;            // the copy and the writer must meet in one 16 KiB part, or the case proves nothing
} CopyCase;
static uint8_t cc_byte(uint32_t tag, uint64_t at) { return (uint8_t)((mix32((uint32_t)(at >> 2) * 4u + tag) >> (at & 3) * 8 & 0x3fu) | tag << 6); }   // the two top bits say who wrote it
static int cc_copied(const CopyCase *c, const TexDesc *td, uint32_t block, uint32_t level, uint32_t slice, uint32_t x, uint32_t y, uint32_t z) {   // x y: elements
  for (uint32_t i = 0; i < c->ncopies; i++) {
    const CopyBox *b = &c->copy[i];
    if (b->level != level || (td->dimension != 3 && b->slice != slice)) continue;
    if (!b->w) return 1;
    if (x * block >= b->x && x * block < b->x + b->w && y * block >= b->y && y * block < b->y + b->h && z >= b->z && z < b->z + b->d) return 1;
  }
  return 0;
}
typedef struct { Env *e; Free *f; const CopyCase *c; uint8_t *mine, *data; uint64_t bytes; _Atomic int done; } CcWriter;
static void *cc_write(void *p) {   // on a thread of its own: the old engine makes the writer wait for the copy
  CcWriter *w = p;
  for (uint64_t pg = 0; pg * MEM_PAGE < w->bytes; pg++) {
    const uint64_t lo = pg * MEM_PAGE, hi = lo + MEM_PAGE < w->bytes ? lo + MEM_PAGE : w->bytes;
    uint8_t *hp = NULL;
    for (uint64_t at = lo; at < hi;) {
      if (!w->mine[at]) { at++; continue; }
      uint64_t n = 1;
      while (at + n < hi && w->mine[at + n]) n++;
      if (!w->c->ds) mem_write(w->e, w->f->va + at, w->data + at, n);
      else {
        if (!hp && !(hp = memPageHostBegin(w->e->mem, w->f->phys + (uint32_t)pg, 0, MEM_PAGE))) { fprintf(stderr, "memPageHostBegin\n"); abort(); }
        memcpy(hp + (at - lo), w->data + at, n);
      }
      at += n;
    }
    if (hp) memPageHostEnd(w->e->mem, w->f->phys + (uint32_t)pg);
  }
  atomic_store(&w->done, 1);
  return NULL;
}
static uint32_t cc_mip(uint32_t v, uint32_t k) { return v >> k ? v >> k : 1; }
// Where element (x, y, z) of a level lies in the texture's memory. x y: elements (blocks of a block format), not texels.
static uint64_t cc_at(const TexDesc *td, const TexLayout *l, uint32_t eb, uint32_t level, uint32_t slice, uint32_t x, uint32_t y, uint32_t z) {
  const uint64_t at = texTexel(td, l, 0, level + slice * td->levels, x, y, z);
  if (at >= l->bytes || l->bytes - at < eb) die_msg("element (%u,%u,%u) of level %u, slice %u is outside the test's buffers: %llu of %llu", x, y, z, level, slice, (unsigned long long)at, (unsigned long long)l->bytes);
  return at;
}
static void f_copy_into(Env *e, Free *f, ID3D12GraphicsCommandList6 *cl, const CopyCase *c) {
  enum { CC_UP = 4 << 20 };
  int ok = 1; char msg[160] = "";
  D3D12_RESOURCE_DESC rd = {.Dimension = c->dim == 3 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = c->w, .Height = c->h,
                            .DepthOrArraySize = (UINT16)(c->dim == 3 ? c->d : c->slices), .MipLevels = (UINT16)c->levels, .Format = c->format, .SampleDesc = {1, 0}, .Layout = 0x100 | c->mode};
  ID3D12Resource *t = NULL, *up = NULL;
  execDrain(e->exec);
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&t) != S_OK || !t) die_msg("%s: the texture", c->name);
  const GfxResource *r = (GfxResource *)t;
  if (g_tm && !r->tm_id) die_msg("%s: the owner refused the texture", c->name);
  const TexDesc td = r->td;
  TexLayout l;
  if (texLayout(&td, &l, NULL) != TEX_OK || l.bytes > F_TEX * (uint64_t)F_BYTES) die_msg("%s: layout", c->name);
  const uint32_t eb = r->tf.bytes, block = r->tf.block_w;
  uint8_t *init = malloc(l.bytes), *want = malloc(l.bytes), *mine = calloc(l.bytes, 1), *data = malloc(l.bytes), *got = malloc(l.bytes), *theirs = calloc(l.bytes, 1);
  for (uint64_t i = 0; i < l.bytes; i++) init[i] = cc_byte(1, i), data[i] = cc_byte(3, i);
  memcpy(want, init, l.bytes);
  mem_write(e, f->va, init, l.bytes);

  // The copies' source, and what they and the writer leave in memory.
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = CC_UP + 65536, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  if (C(e->dev, CreateCommittedResource, &hp, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up) != S_OK) die_msg("upload buffer");
  const uint64_t up_va = C(up, GetGPUVirtualAddress);
  uint64_t up_at = 0;
  // A list that reads the texture first, so that its copy is up to date before the other writer comes. Else the conversion for
  // the copy command could still take that writer's bytes along, and writing them all back would do no harm.
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  {
    D3D12_TEXTURE_COPY_LOCATION to = {.pResource = up, .Type = 1, .PlacedFootprint = {CC_UP, {c->format, block, block, 1, 256}}}, from = {.pResource = t, .Type = 0, .SubresourceIndex = 0};
    const D3D12_BOX one = {0, 0, 0, block, block, 1};
    C(cl, CopyTextureRegion, &to, 0, 0, 0, &from, &one);
  }
  f_execute(e, cl);
  execDrain(e->exec);
  C(e->alloc0, Reset);
  C(cl, Reset, e->alloc0, NULL);
  for (uint32_t i = 0; i < c->ncopies; i++) {
    CopyBox b = c->copy[i];
    if (!b.w) b.w = cc_mip(c->w, b.level), b.h = cc_mip(c->h, b.level), b.d = cc_mip(c->dim == 3 ? c->d : 1, b.level);
    const uint32_t ew = (b.w + block - 1) / block, eh = (b.h + block - 1) / block, pitch = (ew * eb + 255) & ~255u;
    if (up_at + (uint64_t)pitch * eh * b.d > CC_UP) die_msg("%s: upload buffer too small", c->name);
    uint8_t *src = calloc((size_t)pitch * eh, b.d);
    for (uint32_t z = 0; z < b.d; z++) for (uint32_t y = 0; y < eh; y++) for (uint32_t x = 0; x < ew; x++) {
      const uint64_t at = cc_at(&td, &l, eb, b.level, b.slice, b.x / block + x, b.y / block + y, b.z + z);
      for (uint32_t k = 0; k < eb; k++) src[(size_t)(z * eh + y) * pitch + x * eb + k] = want[at + k] = cc_byte(2, at + k), theirs[at + k] = 1;
    }
    mem_write(e, up_va + up_at, src, (size_t)pitch * eh * b.d);
    free(src);
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = t, .Type = 0, .SubresourceIndex = b.level + b.slice * td.levels};
    D3D12_TEXTURE_COPY_LOCATION from = {.pResource = up, .Type = 1, .PlacedFootprint = {up_at, {c->format, ew * block, eh * block, b.d, pitch}}};
    const D3D12_BOX box = {0, 0, 0, b.w, b.h, b.d};
    C(cl, CopyTextureRegion, &dst, b.x, b.y, b.z, &from, &box);
    up_at = (up_at + (uint64_t)pitch * eh * b.d + 65535) & ~65535ull;
  }
  uint64_t nmine = 0, shared = 0;
  for (uint32_t s = 0; s < td.slices; s++) for (uint32_t k = 0; k < td.levels; k++) {
    if ((c->level >= 0 && (uint32_t)c->level != k) || (c->slice >= 0 && (uint32_t)c->slice != s)) continue;
    const uint32_t ew = (cc_mip(td.width, k) + block - 1) / block, eh = (cc_mip(td.height, k) + block - 1) / block, ed = td.dimension == 3 ? cc_mip(td.depth, k) : 1;
    for (uint32_t z = 0; z < ed; z++) for (uint32_t y = 0; y < eh; y++) for (uint32_t x = 0; x < ew; x++) {
      if (cc_copied(c, &td, block, k, s, x, y, z)) continue;
      const uint64_t at = cc_at(&td, &l, eb, k, s, x, y, z);
      for (uint32_t b = 0; b < eb; b++) want[at + b] = data[at + b], mine[at + b] = 1, nmine++;
    }
  }
  for (uint64_t p = 0; p < l.bytes; p += 16384) {
    int a = 0, b = 0;
    for (uint64_t i = p; i < p + 16384 && i < l.bytes; i++) a |= mine[i], b |= theirs[i];
    shared += a && b;
  }
  F_CHECK(nmine, "nothing is written meanwhile");
  F_CHECK(!c->share || shared, "the two writers do not meet in one 16 KiB part");

  const uint64_t go = ++e->fence_val;
  C(e->q0, Wait, e->fence, go);
  f_execute(e, cl);
  CcWriter w = {.e = e, .f = f, .c = c, .mine = mine, .data = data, .bytes = l.bytes};
  pthread_t th;
  if (pthread_create(&th, NULL, cc_write, &w)) die_msg("thread");
  for (int i = 0; i < 2000 && !atomic_load(&w.done); i++) usleep(200);
  const int early = atomic_load(&w.done);
  C(e->fence, Signal, go);
  pthread_join(th, NULL);
  execDrain(e->exec);
  F_CHECK(!g_tm || early, "the writer had to wait");   // else the copy may have run first, and the case proves nothing

  mem_read(e, f->va, got, l.bytes);
  uint64_t old = 0, lost = 0, other = 0;
  for (uint64_t i = 0; i < l.bytes; i++) if (got[i] != want[i]) { if (mine[i]) old++; else if (theirs[i]) lost++; else other++; }
  F_CHECK(!old, "later writes are lost: %llu of %llu bytes, and %llu copied, %llu other bytes wrong", (unsigned long long)old, (unsigned long long)nmine, (unsigned long long)lost, (unsigned long long)other);
  F_CHECK(!lost && !other, "%llu copied and %llu other bytes wrong", (unsigned long long)lost, (unsigned long long)other);
  // What a shader sees, for the formats the kernel can compare.
  if (block == 1 && c->dim == 2 && c->slices == 1) for (uint32_t k = 0; k < c->levels; k++) {
    static uint32_t px[1024];
    const uint32_t lw = cc_mip(c->w, k), lh = cc_mip(c->h, k), step = lw > 32 ? lw / 32 : 1, nw = lw / step < 32 ? lw / step : 32, nh = lh / step < 32 ? (lh / step ? lh / step : 1) : 32;
    D3D12_SHADER_RESOURCE_VIEW_DESC vd = {.Format = c->format, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                                          .Texture2D = {.MostDetailedMip = k, .MipLevels = 1}};
    uint32_t d[8], bad = 0;
    C(e->dev, CreateShaderResourceView, t, &vd, cpu_at(e->dev, f->heap, 2 + k));
    mem_read(e, f->heap_va + (2 + k) * 32ull, d, sizeof d);
    LitmusArgs a = {.dst_va = e->scratch_va + 32768ull, .mode = 0, .row = d[4] & 0xffffffu, .width = nw, .height = nh, .salt = step};
    run_litmus_kernel(e, 0, &a, 1, 1);
    mem_read(e, a.dst_va, px, (size_t)nw * nh * 4);
    for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) {
      uint32_t v = 0;
      memcpy(&v, want + cc_at(&td, &l, eb, k, 0, x * step, y * step, 0), eb);
      bad += (px[y * nw + x] & (eb == 4 ? ~0u : 0xffu)) != v;
    }
    F_CHECK(!bad, "level %u as a shader sees it: %u of %u wrong", k, bad, nw * nh);
    f_unview(e, f, 2 + k);
  }
  g_caught += !strncmp(msg, "later writes are lost", 21);
  // The old engine loses the copy here, and that is known: the writer's fault reads the part back ahead of the waiting copy,
  // which leaves it as "in memory", so nothing brings the copied bytes there later.
  if (!g_tm && c->share && early && lost && !old && !other) { g_known++; printf("  [KNOWN] %s: the old engine loses the copy, %llu bytes\n", c->name, (unsigned long long)lost); }
  else record_res(e, c->name, ok, msg);
  C(up, Release);
  C(t, Release);
  execDrain(e->exec);
  free(init), free(want), free(mine), free(data), free(got), free(theirs);
}
enum { F13_CASES = 12 };   // without the owner the cases with .share are known to lose the copy, see f_copy_into
static void test_F13_copy_into_a_part(Env *e, Free *f) {
  static const CopyCase c[F13_CASES] = {   // modes: 9 is 64 KiB blocks, 5 is 4 KiB blocks, 0 linear
    {"F13_level_cpu_writes_another", 28, 2, 256, 256, 1, 3, 1, 9, 1, {{.level = 1}}, 0, -1, 0, 0},
    {"F13_level_directstorage_writes_another", 28, 2, 256, 256, 1, 3, 1, 9, 1, {{.level = 1}}, 0, -1, 1, 0},
    {"F13_tail_level_beside_another", 28, 2, 256, 256, 1, 9, 1, 9, 1, {{.level = 4}}, 5, -1, 0, 1},
    {"F13_tail_level_beside_all_others", 28, 2, 256, 256, 1, 9, 1, 9, 1, {{.level = 4}}, -1, -1, 0, 1},
    {"F13_small_levels_4k_blocks", 28, 2, 64, 64, 1, 7, 1, 5, 1, {{.level = 1}}, -1, -1, 0, 1},
    {"F13_box_in_a_level", 28, 2, 256, 256, 1, 1, 1, 9, 1, {{0, 0, 35, 21, 0, 90, 77, 1}}, 0, -1, 0, 1},
    {"F13_box_in_a_level_one_byte", 61, 2, 256, 256, 1, 9, 1, 9, 2, {{0, 0, 35, 21, 0, 91, 77, 1}, {5, 0, 3, 1, 0, 3, 5, 1}}, -1, -1, 0, 1},
    {"F13_box_in_a_level_linear", 61, 2, 300, 100, 1, 1, 1, 0, 1, {{0, 0, 33, 7, 0, 101, 50, 1}}, 0, -1, 0, 1},
    {"F13_one_slice_of_three", 28, 2, 128, 128, 1, 3, 3, 9, 1, {{.level = 0, .slice = 1}}, -1, -1, 0, 0},
    {"F13_three_copies_in_a_list", 28, 2, 128, 128, 1, 8, 2, 9, 3, {{.level = 0, .slice = 1}, {.level = 3, .slice = 0}, {5, 1, 1, 1, 0, 2, 2, 1}}, -1, -1, 0, 1},
    {"F13_block_format_uneven_size", F_BC1, 2, 250, 130, 1, 8, 1, 9, 3, {{0, 0, 100, 60, 0, 150, 70, 1}, {.level = 2}, {.level = 6}}, -1, -1, 0, 1},
    {"F13_depths_of_a_volume", 28, 3, 64, 64, 16, 3, 1, 9, 2, {{0, 0, 9, 3, 5, 40, 30, 7}, {1, 0, 0, 0, 2, 32, 32, 3}}, -1, -1, 0, 1},
  };
  ID3D12GraphicsCommandList6 *cl = NULL;
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  for (uint32_t i = 0; i < F13_CASES; i++) { const CopyCase *cc = &c[i]; run_case(e, cc->name, ^{ f_copy_into(e, f, cl, cc); }); }
  C(cl, Release);
}
// An aliasing barrier that names the texture: what a surface over it was given shows through the descriptor written before.
// 0: the barrier in a submit of its own; 1: in the same list as the write; 2: in the next list of the same submit.
static void test_F15_barrier(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  ID3D12GraphicsCommandList6 *cl[2] = {NULL, NULL};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  for (int i = 0; i < 2; i++) {
    if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl[i]) != S_OK) die_msg("list");
    C(cl[i], Close);
  }
  f_fill(e, f->va, 800);
  ID3D12Resource *t = f_make(e, f->va), *rt = NULL;
  const uint32_t row = f_view(e, f, 0, t);
  uint32_t bad = f_wrong(e, row, 800); F_CHECK(!bad, "first use: %u wrong", bad);
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 11, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the writable alias");
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {.pResourceBefore = rt, .pResourceAfter = t}};
  const XnTmGameStats b0 = f_stats();
  for (uint32_t i = 0; i < 9; i++) {
    const uint32_t how = i % 3, c = 1 + i % 6;
    const float v = (float)((c & 1 ? 0xf800 : 0) | (c & 2 ? 0x07e0 : 0) | (c & 4 ? 0x001f : 0)) / 65535.0f, col[4] = {v, v, 0, 0};
    execDrain(e->exec);
    C(e->alloc0, Reset);
    C(cl[0], Reset, e->alloc0, NULL);
    C(cl[0], ClearRenderTargetView, rtv, col, 0, NULL);
    if (how == 1) C(cl[0], ResourceBarrier, 1, &b);
    if (how != 1) {
      if (C(cl[0], Close) != S_OK) die_msg("the list with the write");
      C(cl[1], Reset, e->alloc0, NULL);
      C(cl[1], ResourceBarrier, 1, &b);
      if (C(cl[1], Close) != S_OK) die_msg("the list with the barrier");
      void *l[2] = {cl[0], cl[1]};
      if (how == 2) C(e->q0, ExecuteCommandLists, 2, l);
      else { C(e->q0, ExecuteCommandLists, 1, l); C(e->q0, ExecuteCommandLists, 1, l + 1); }
    } else {
      if (C(cl[0], Close) != S_OK) die_msg("the list with both");
      void *l[1] = {cl[0]};
      C(e->q0, ExecuteCommandLists, 1, l);
    }
    bad = f_wrong(e, row, F_ONE | c); F_CHECK(!bad, "round %u, barrier %s: %u wrong", i, how == 0 ? "in its own submit" : how == 1 ? "in the same list" : "in the next list", bad);
  }
  const XnTmGameStats b1 = f_stats();
  F_CHECK(b1.barrier_waits >= b0.barrier_waits + 9 && b1.barrier_max_ns && b1.barrier_max_ns <= b1.home_max_ns && b1.barrier_ns <= b1.home_ns, "%llu waits of barriers counted for 9",
          (unsigned long long)(b1.barrier_waits - b0.barrier_waits));
  f_unview(e, f, 0);
  C(rt, Release); C(t, Release);
  execDrain(e->exec);
  C(cl[0], Release); C(cl[1], Release);
  record_res(e, "F15_aliasing_barrier", ok, msg);
}
// The same in the list of the write, behind an ordinary barrier that the aliasing barrier joins. At the end of a list its place is then
// behind all commands. 0: the list ends there; 1: two aliasing barriers in a row; 2: another list follows in the same call; 3: a command
// follows that has nothing to do with it. The texture, and guest memory, must have what was drawn.
static void test_F15_joined(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  static const char *const name[4] = {"at the end", "twice at the end", "at the end, a list behind it", "a command behind it"};
  ID3D12GraphicsCommandList6 *cl[2] = {NULL, NULL};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  for (int i = 0; i < 2; i++) {
    if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl[i]) != S_OK) die_msg("list");
    C(cl[i], Close);
  }
  f_fill(e, f->va, 830);
  ID3D12Resource *t = f_make(e, f->va), *rt = NULL;
  const uint32_t row = f_view(e, f, 0, t);
  uint32_t bad = f_wrong(e, row, 830); F_CHECK(!bad, "first use: %u wrong", bad);
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 11, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the writable alias");
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  const D3D12_RESOURCE_BARRIER alias = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {.pResourceBefore = rt, .pResourceAfter = t}};
  D3D12_RESOURCE_BARRIER read = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
  read.Transition.pResource = (void *)rt; read.Transition.Subresource = D3D12_REQ_SUBRESOURCE_ALL;
  read.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; read.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  uint32_t wrong[4] = {0}, old[4] = {0};
  uint16_t *b = malloc(F_BYTES);
  for (uint32_t i = 0; i < 12; i++) {
    const uint32_t how = i % 4, c = 1 + i % 3;
    const uint16_t want = (uint16_t)((c & 1 ? 0xf800 : 0) | (c & 2 ? 0x07e0 : 0));
    const float v = (float)want / 65535.0f, col[4] = {v, v, 0, 0};
    execDrain(e->exec);
    C(e->alloc0, Reset);
    C(cl[0], Reset, e->alloc0, NULL);
    C(cl[0], ClearRenderTargetView, rtv, col, 0, NULL);
    C(cl[0], ResourceBarrier, 1, &read);
    C(cl[0], ResourceBarrier, 1, &alias);
    if (how == 1) C(cl[0], ResourceBarrier, 1, &alias);
    if (how == 3) gfxCopyMemory(cl[0], e->scratch_va + 49152, e->scratch_va + 45056, 256);
    if (C(cl[0], Close) != S_OK) die_msg("the list");
    void *l[2] = {cl[0], cl[1]};
    if (how == 2) {
      C(cl[1], Reset, e->alloc0, NULL);
      gfxCopyMemory(cl[1], e->scratch_va + 49152, e->scratch_va + 45056, 256);
      if (C(cl[1], Close) != S_OK) die_msg("the list behind it");
    }
    memLimitCheck();
    C(e->q0, ExecuteCommandLists, how == 2 ? 2 : 1, l);
    wrong[how] += f_wrong(e, row, F_ONE | c);
    mem_read(e, f->va, b, F_BYTES);
    for (uint32_t k = 0; k < F_BLOCKS * F_BLOCKS; k++) old[how] += b[k * 4] != want;
  }
  free(b);
  for (uint32_t k = 0; k < 4; k++) printf("  F15_joined, %s: in 3 rounds %u of 3072 samples and %u of %u blocks in guest memory wrong\n", name[k], wrong[k], old[k], 3u * F_BLOCKS * F_BLOCKS);
  for (uint32_t k = 0; k < 4; k++) F_CHECK(!wrong[k] && !old[k], "%s: %u samples and %u blocks wrong", name[k], wrong[k], old[k]);
  f_unview(e, f, 0);
  C(rt, Release); C(t, Release);
  execDrain(e->exec);
  C(cl[0], Release); C(cl[1], Release);
  record_res(e, "F15_joined_barrier", ok, msg);
}
// A shader writes level 1 of a surface, and its list has a barrier for level 0 only. The texture lies on level 1. The list that samples it
// comes in the same call, before the end of the shader's work can say what was written.
// 0: an earlier list has put level 1 into that state; 1: no barrier has ever named it; 2: as 0, but the aliasing barrier comes in the next
// list; 3: the other way round: level 1 has left that state, the shader writes level 0, and the CPU's newer bytes of level 1 must stay.
static void no_destroy(GfxObj *o) { (void)o; }
static void test_F17_unnamed_level(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  static const char *const name[4] = {"put there by an earlier list", "never named", "barrier in the next list", "known to be elsewhere"};
  enum { WORDS = sizeof(LitmusArgs) / 4, SW = F_BLOCKS * 4, SH = F_BLOCKS * 2 };
  static GfxPso store, look;
  static const int no_vt;
  ID3D12RootSignature *rs = NULL;
  D3D12_ROOT_PARAMETER par = {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, WORDS}};
  D3D12_ROOT_SIGNATURE_DESC rsd = {.NumParameters = 1, .pParameters = &par};
  void *blob = NULL; size_t blen = 0;
  if (gfxSerializeRootSignature(&rsd, &blob, &blen) != S_OK || C(e->dev, CreateRootSignature, 0, blob, blen, &IID_ID3D12RootSignature, (void **)&rs) != S_OK) die_msg("root signature");
  free(blob);
  for (int i = 0; i < 2; i++) {
    GfxPso *p = i ? &look : &store;
    gfxObjInit(&p->o, (GfxDevice *)e->dev, K_PSO, &no_vt, no_destroy);
    p->h = e->pipe; p->compute = 1; p->rs = (GfxRootSig *)rs; p->map[2].n = WORDS;
    for (uint32_t k = 0; k < WORDS; k++) p->map[2].w[k] = (GfxBindWord){.src = GFX_SRC_CONST, .param = 0, .index = k};
    atomic_store(&p->stores_image, !i);
  }
  ID3D12GraphicsCommandList6 *cl[2] = {NULL, NULL};
  execDrain(e->exec);
  C(e->alloc0, Reset);
  for (int i = 0; i < 2; i++) {
    if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl[i]) != S_OK) die_msg("list");
    C(cl[i], Close);
  }
  const D3D12_RESOURCE_DESC sd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = SW, .Height = SH, .DepthOrArraySize = 1, .MipLevels = 2,
                                  .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  uint32_t wrong[4] = {0}, each[12];
  for (uint32_t i = 0; i < 12; i++) {
    const uint32_t how = i % 4, c = 1 + i % 3;
    ID3D12Resource *s = NULL;
    execDrain(e->exec);
    if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &sd, 0, NULL, &IID_ID3D12Resource, (void **)&s) != S_OK || !s) die_msg("the surface");
    const GfxResource *sr = (const GfxResource *)s;
    const uint64_t l1 = texTexel(&sr->td, &sr->layout, 0, 1, 0, 0, 0);
    if (l1 % MEM_PAGE || l1 + F_BYTES > F_TEX * (uint64_t)F_BYTES || texTexel(&sr->td, &sr->layout, 0, 1, 0, 1, 0) != l1 + F_PITCH) die_msg("level 1 at %llu", (unsigned long long)l1);
    f_fill(e, f->va + l1, 840 + i);
    ID3D12Resource *t = f_make(e, f->va + l1);
    const uint32_t trow = f_view(e, f, 0, t);
    uint32_t bad = f_wrong(e, trow, 840 + i); F_CHECK(!bad, "round %u, first use: %u wrong", i, bad);
    uint32_t row[2];
    for (uint32_t m = 0; m < 2; m++) {
      const uint32_t slot = 100 + m;
      const D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D, .Texture2D = {.MipSlice = m}};
      C(e->dev, CreateUnorderedAccessView, s, NULL, &ud, cpu_at(e->dev, e->view_heap, slot));
      D3D12_GPU_DESCRIPTOR_HANDLE gh; uint32_t w[8];
      C(e->view_heap, GetGPUDescriptorHandleForHeapStart, &gh);
      mem_read(e, gh.ptr + (uint64_t)slot * C(e->dev, GetDescriptorHandleIncrementSize, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), w, sizeof w);
      row[m] = w[4] & 0xffffffu;
    }
    D3D12_RESOURCE_BARRIER move = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}, alias = {.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING, .Aliasing = {.pResourceBefore = s, .pResourceAfter = t}};
    move.Transition.pResource = (void *)s;
    if (how != 1) {   // the earlier list, long done; it stores nothing
      move.Transition.Subresource = 1;
      move.Transition.StateBefore = how == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      move.Transition.StateAfter = how == 3 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      C(e->alloc0, Reset); C(cl[0], Reset, e->alloc0, NULL);
      C(cl[0], ResourceBarrier, 1, &move);
      f_execute(e, cl[0]);
      execDrain(e->exec);
    }
    f_fill(e, f->va + l1, 860 + i);   // the newest bytes of level 1, until the shader writes it
    static uint32_t none[1024];
    memset(none, 0xaa, sizeof none);
    mem_write(e, e->scratch_va + 32768ull, none, sizeof none);
    sync_tex(e);
    const uint32_t m = how != 3;
    const LitmusArgs wa = {.mode = 1, .row = row[m], .width = m ? SW / 2 : SW, .height = m ? SH / 2 : SH, .salt = late_word(c), .flag = 1},
                     la = {.dst_va = e->scratch_va + 32768ull, .mode = 0, .row = trow, .width = 32, .height = 32, .salt = 16};
    move.Transition.Subresource = 0;
    move.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; move.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    C(e->alloc0, Reset); C(cl[0], Reset, e->alloc0, NULL);
    C(cl[0], ResourceBarrier, 1, &move);
    C(cl[0], SetComputeRootSignature, rs); C(cl[0], SetPipelineState, (ID3D12PipelineState *)&store);
    C(cl[0], SetComputeRoot32BitConstants, 0, WORDS, &wa, 0);
    C(cl[0], Dispatch, (wa.width + 7) / 8, (wa.height + 7) / 8, 1);
    if (how != 2) C(cl[0], ResourceBarrier, 1, &alias);
    if (C(cl[0], Close) != S_OK) die_msg("the list that stores");
    C(cl[1], Reset, e->alloc0, NULL);
    if (how == 2) C(cl[1], ResourceBarrier, 1, &alias);
    C(cl[1], SetComputeRootSignature, rs); C(cl[1], SetPipelineState, (ID3D12PipelineState *)&look);
    C(cl[1], SetComputeRoot32BitConstants, 0, WORDS, &la, 0);
    C(cl[1], Dispatch, 4, 4, 1);
    if (C(cl[1], Close) != S_OK) die_msg("the list that samples");
    void *l[2] = {cl[0], cl[1]};
    memLimitCheck();
    C(e->q0, ExecuteCommandLists, 2, l);
    wrong[how] += each[i] = f_result(e, how == 3 ? 860 + i : F_ONE | c);
    f_unview(e, f, 0);
    C(t, Release); C(s, Release);
    execDrain(e->exec);
  }
  for (uint32_t k = 0; k < 4; k++) printf("  F17_unnamed_level, %s: in 3 rounds %u of 3072 samples wrong (%u, %u, %u)\n", name[k], wrong[k], each[k], each[k + 4], each[k + 8]);
  for (uint32_t k = 0; k < 4; k++) F_CHECK(!wrong[k], "%s: %u samples wrong", name[k], wrong[k]);
  C(cl[0], Release); C(cl[1], Release); C(rs, Release);
  execDrain(e->exec);
  record_res(e, "F17_unnamed_level", ok, msg);
}
// A plane of a present: nothing names the texture, and it must be there and hold the bytes of now.
static void test_F15_plane(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  f_fill(e, f->va, 811);
  ID3D12Resource *t = f_make(e, f->va);
  F_CHECK(!f_bytes(e, t), "it has storage before anybody asked");
  gfxResourceRevive(t);
  F_CHECK(f_bytes(e, t) >= F_BYTES, "no storage for the present: %llu bytes", (unsigned long long)f_bytes(e, t));
  f_scans(e, 4);
  F_CHECK(!f_bytes(e, t), "it keeps its storage: %llu bytes", (unsigned long long)f_bytes(e, t));
  C(t, Release);
  execDrain(e->exec);
  record_res(e, "F15_plane", ok, msg);
}
// The counts of textures that stay behind a surface: a surface of the same description made where a named texture is.
static void test_F15_same_surface(Env *e, Free *f) {
  int ok = 1; char msg[160] = "";
  ID3D12GraphicsCommandList6 *cl = NULL;
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  D3D12_RESOURCE_DESC d = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 128, .Height = 128, .DepthOrArraySize = 1, .MipLevels = 1,
                           .Format = 28, .SampleDesc = {1, 0}, .Layout = 0x109};
  ID3D12Resource *t = NULL, *rt = NULL;
  f_fill(e, f->va, 820);
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &d, 0, NULL, &IID_ID3D12Resource, (void **)&t) != S_OK || !t || !((GfxResource *)t)->tm_id) die_msg("the texture");
  D3D12_SHADER_RESOURCE_VIEW_DESC vd = {.Format = 28, .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, .Texture2D = {.MipLevels = 1}};
  C(e->dev, CreateShaderResourceView, t, &vd, cpu_at(e->dev, f->heap, 0));
  const uint64_t was = f_stats().same_surface;
  XnTmStats s0, s1;
  xnTmStatsGet(xnTmGameOwner(g_tm), &s0);
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &d, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the surface");
  F_CHECK(f_stats().same_surface == was + 1, "the surface of the same description was not counted");
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  f_clear_alias(e, cl, rtv, 5);
  f_clear_alias(e, cl, rtv, 3);   // its sync still takes the bytes for the new descriptor
  f_clear_alias(e, cl, rtv, 6);   // and this one leaves the texture behind
  for (int i = 0; i < 3; i++) xnTmGamePresent(g_tm);
  xnTmStatsGet(xnTmGameOwner(g_tm), &s1);
  F_CHECK(s1.left_long[1] == s0.left_long[1] + 1 && s1.left_long[0] == s0.left_long[0], "behind for frames: %llu and %llu more, not 0 and 1",
          (unsigned long long)(s1.left_long[0] - s0.left_long[0]), (unsigned long long)(s1.left_long[1] - s0.left_long[1]));
  f_unview(e, f, 0);
  C(rt, Release); C(t, Release);
  execDrain(e->exec);
  C(cl, Release);
  record_res(e, "F15_same_surface", ok, msg);
}
// No case, only a note of what happens: the game leaves the barrier of f_now out. The owner says which texture it is.
static void note_no_barrier(Env *e, Free *f) {
  ID3D12GraphicsCommandList6 *cl = NULL;
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  f_fill(e, f->va, 830);
  ID3D12Resource *t = f_make(e, f->va), *rt = NULL;
  uint32_t row = f_view(e, f, 0, t);
  const uint32_t first = f_wrong(e, row, 830);
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = F_BLOCKS, .Height = F_BLOCKS, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 11, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the writable alias");
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  f_clear_alias(e, cl, rtv, 5);
  f_sample(e, 0, row);
  execDrain(e->exec);
  const uint32_t fresh = f_read(e, F_ONE | 5), old = f_read(e, 830);
  for (int i = 0; i < 4; i++) xnTmGamePresent(g_tm);
  f_scans(e, 2);   // names it
  row = f_view(e, f, 0, t);
  const uint32_t again = f_wrong(e, row, F_ONE | 5);
  printf("  [NOTE] drawn through another texture, no barrier: first use %u wrong; then %u of 1024 are not the new bytes, %u not the old ones; with a new descriptor %u wrong\n", first, fresh, old, again);
  f_unview(e, f, 0);
  C(rt, Release); C(t, Release);
  execDrain(e->exec);
  C(cl, Release);
}
// A 128x128 BC1 texture of 8 KiB, and a surface of 8 KiB in the other half of the same 16 KiB. The surface is drawn, and the texture's
// bytes are written: by address in the same list, or by the CPU after the owner's look for that list and before the surface is reported.
// The texture shows the new bytes through its old descriptor. With the surface drawn alone, it is not behind.
static void test_F16_next_door(Env *e, Free *f) {
  enum { AT = 8192, DIM = 128 };
  int ok = 1; char msg[160] = "";
  ID3D12GraphicsCommandList6 *cl = NULL;
  execDrain(e->exec);
  C(e->alloc0, Reset);
  if (C(e->dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, e->alloc0, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl) != S_OK) die_msg("list");
  C(cl, Close);
  f_fill(e, f->va, F_ONE | 1);
  D3D12_RESOURCE_DESC td = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = DIM, .Height = DIM, .DepthOrArraySize = 1, .MipLevels = 1, .Format = F_BC1, .SampleDesc = {1, 0}, .Layout = 0x100};
  D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = DIM / 4, .Height = DIM / 4, .DepthOrArraySize = 1, .MipLevels = 1,
                            .Format = 11, .SampleDesc = {1, 0}, .Layout = 0x100, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = F_BYTES, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = 1};
  D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
  ID3D12Resource *t = NULL, *rt = NULL, *raw = NULL, *up = NULL;
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va + AT, &td, 0, NULL, &IID_ID3D12Resource, (void **)&t) != S_OK || !t || !((GfxResource *)t)->tm_id) die_msg("the texture");
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &rd, 0, NULL, &IID_ID3D12Resource, (void **)&rt) != S_OK || !rt) die_msg("the surface");
  if (gfxCreatePlacedResourceAtVa(e->dev, f->va, &bd, 0, NULL, &IID_ID3D12Resource, (void **)&raw) != S_OK || !raw) die_msg("the buffer");
  if (C(e->dev, CreateCommittedResource, &hp, 0, &bd, 0xAC3, NULL, &IID_ID3D12Resource, (void **)&up) != S_OK) die_msg("upload buffer");
  if (((GfxResource *)t)->bytes > AT || ((GfxResource *)rt)->bytes > AT) die_msg("they take %llu and %llu bytes", (unsigned long long)((GfxResource *)t)->bytes, (unsigned long long)((GfxResource *)rt)->bytes);
  const uint32_t row = f_view(e, f, 0, t);
  const D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(e->dev, e->rtv_heap, e->next_rtv++);
  C(e->dev, CreateRenderTargetView, rt, NULL, rtv);
  static uint8_t bytes[AT];
  for (uint32_t i = 0; i < 6; i++) {
    const uint32_t c = 1 + i;
    const float v = (float)(i + 1) / 8.0f, col[4] = {v, v, v, v};
    if (i) {   // the first round shows the start, so the texture is up to date
      execDrain(e->exec);
      f_fill(e, C(up, GetGPUVirtualAddress), F_ONE | c);
      C(e->alloc0, Reset);
      C(cl, Reset, e->alloc0, NULL);
      if (i & 1) C(cl, CopyBufferRegion, raw, AT, up, 0, AT);
      C(cl, ClearRenderTargetView, rtv, col, 0, NULL);
      if (!(i & 1)) {
        mem_read(e, C(up, GetGPUVirtualAddress), bytes, AT);
        g_behind_sync.e = e; g_behind_sync.va = f->va + AT; g_behind_sync.from = bytes; g_behind_sync.n = AT;
      }
      f_execute(e, cl);
      g_behind_sync.n = 0;
    }
    static uint32_t got[1024], none[1024];
    memset(none, 0xaa, sizeof none);
    mem_write(e, e->scratch_va + 32768ull, none, sizeof none);
    LitmusArgs a = {.dst_va = e->scratch_va + 32768ull, .mode = 0, .row = row, .width = 32, .height = 32, .salt = 4};
    run_litmus_kernel(e, 0, &a, 1, 0);
    execDrain(e->exec);
    mem_read(e, e->scratch_va + 32768ull, got, sizeof got);
    uint32_t bad = 0;
    for (uint32_t k = 0; k < 1024; k++) bad += got[k] != f_rgb(c);
    F_CHECK(!bad, "round %u, written %s: %u of 1024 samples are not the bytes of now: %08x, not %08x", i, i & 1 ? "by address" : "by the CPU", bad, got[0], f_rgb(c));
  }
  f_clear_alias(e, cl, rtv, 7);
  if (g_tm) g_xn_tm_ops->sync(g_tm);
  XnTmStats s = {0};
  if (g_tm) xnTmStatsGet(xnTmGameOwner(g_tm), &s);
  printf("  F16: %llu behind\n", (unsigned long long)s.behind);
  F_CHECK(!s.behind, "%llu textures behind a surface that has none of their bytes", (unsigned long long)s.behind);
  f_unview(e, f, 0);
  C(rt, Release); C(t, Release); C(raw, Release); C(up, Release);
  execDrain(e->exec);
  C(cl, Release);
  record_res(e, "F16_next_door", ok, msg);
}
static void test_F(Env *e) {
  Free f = {0};
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  D3D12_GPU_DESCRIPTOR_HANDLE gh;
  uint32_t pg[F_TEX * 2];
  if (C(e->dev, CreateDescriptorHeap, &hd, &IID_ID3D12DescriptorHeap, (void **)&f.heap) != S_OK) die_msg("heap");
  C(f.heap, GetGPUDescriptorHandleForHeapStart, &gh);
  f.heap_va = gh.ptr;
  if (memReserve(e->mem, 0, F_TEX * (uint64_t)F_BYTES, MEM_PAGE, MEM_LO, MEM_HI, &f.va) != MEM_OK || memPages(e->mem, F_TEX * 2, 1, &f.phys) != MEM_OK) die_msg("memory");
  for (uint32_t i = 0; i < F_TEX * 2; i++) pg[i] = f.phys + i;
  ExecMap em = {.va = f.va, .first_page = 0, .pages = F_TEX * 2};
  memLimitCheck();
  if (memMap(e->mem, f.va, pg, F_TEX * 2, MEM_R | MEM_W) != MEM_OK || gfxQueueMapPages(e->q0, &em, 1, pg, F_TEX * 2, NULL, NULL) != S_OK) die_msg("map");
  execDrain(e->exec);
  if (g_early) atomic_store(&g_xn_tm_free_early_for_test, 1);
  Free *const fp = &f;
  if (g_hole) run_case(e, "F10_unmap_overtaken", ^{ test_F10_unmap_overtaken(e, fp); });
  else if (g_late) { run_case(e, "F8_written_later", ^{ test_F8_written_later(e, fp); }); run_case(e, "F9_other_writes", ^{ test_F9_other_writes(e, fp); }); }
  else if (!g_early) {
    if (ON("F0")) run_case(e, "F0_sampling", ^{ test_F0_sampling(e, fp); });
    if (g_tm && ON("F1")) run_case(e, "F1_freed_and_back", ^{ test_F1_freed_and_back(e, fp); });
    if (g_tm && ON("F3")) run_case(e, "F3_neighbours", ^{ test_F3_neighbours(e, fp); });
    if (g_tm && ON("F4")) run_case(e, "F4_record_ends", ^{ test_F4_record_ends(e, fp); });
    if (g_tm && ON("F8")) run_case(e, "F8_written_later", ^{ test_F8_written_later(e, fp); });
    if (ON("F9")) run_case(e, "F9_other_writes", ^{ test_F9_other_writes(e, fp); });
    if (ON("F11")) run_case(e, "F11_cpu_over_htile", ^{ test_F11_cpu_over_htile(e, fp); });
    if (ON("F13")) run_case(e, "F13_copy_into_a_part", ^{ test_F13_copy_into_a_part(e, fp); });
    if (g_only && ON("F12")) run_case(e, "F12_only_htile", ^{ test_F12_only_htile(e, fp); });
    if (g_tm && ON("F10")) run_case(e, "F10_unmap_overtaken", ^{ test_F10_unmap_overtaken(e, fp); });
  }
  if (g_tm && !g_early && !g_late && !g_hole && ON("F15")) {
    run_case(e, "F15_aliasing_barrier", ^{ test_F15_barrier(e, fp); });
    run_case(e, "F15_joined", ^{ test_F15_joined(e, fp); });
    run_case(e, "F15_plane", ^{ test_F15_plane(e, fp); });
    run_case(e, "F15_same_surface", ^{ test_F15_same_surface(e, fp); });
  }
  if (g_tm && !g_early && !g_late && !g_hole && ON("F15")) run_case(e, "note_no_barrier", ^{ note_no_barrier(e, fp); });
  if (g_tm && !g_early && !g_late && !g_hole && !g_bare && ON("F17")) run_case(e, "F17_unnamed_level", ^{ test_F17_unnamed_level(e, fp); });
  if (g_tm && !g_early && !g_late && !g_hole && ON("F16")) run_case(e, "F16_next_door", ^{ test_F16_next_door(e, fp); });
  if (g_tm && !g_late && !g_hole && (ON("F6") || ON("F7"))) run_case(e, "F6_not_before_the_gpu", ^{ test_F6_not_before_the_gpu(e, fp); });
  for (uint32_t i = 0; i < F_TEX * 2; i++) pg[i] = MEM_NONE;
  memLimitCheck();
  gfxQueueMapPages(e->q0, &em, 1, pg, F_TEX * 2, NULL, NULL);
  execDrain(e->exec);
  C(f.heap, Release);
  memRelease(e->mem, f.va, F_TEX * (uint64_t)F_BYTES);
  memFree(e->mem, f.phys, F_TEX * 2);
}

static void no_copied_into(XnTmGame *g, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to) { (void)g; (void)q; (void)ids; (void)n; (void)s; (void)from; (void)to; }
static int test_main(int argc, char **argv) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);   // an abort must not lose the last lines
    signal(SIGALRM, on_alarm);
    alarm(60);

    Env e = {0};
    e.mtl = MTLCreateSystemDefaultDevice();
    if (!e.mtl || ![e.mtl supportsFamily:MTLGPUFamilyMetal4]) die_msg("Metal 4 required");
    memLimitStart(e.mtl, 3072);

    MemErr me;
    e.mem = memCreate((__bridge void *)e.mtl, &me);
    if (!e.mem) die_msg("memCreate: %s", memText(me));
    e.tex = texCreate(e.mem);
    if (!e.tex) die_msg("texCreate failed");
    g_tex = e.tex;

    ExecConfig ecfg = {
      .flags = EXEC_CHECK_FATAL, .queues = 3, .view_rows = 256, .sampler_rows = 8,
      .ended = on_ended, .fault = on_exec_fault, .mapped = on_mapped, .edit_queued = on_edit_queued,
    };
    ExecErr ee;
    e.exec = execCreate((__bridge void *)e.mtl, e.mem, &ecfg, &ee);
    if (!e.exec) die_msg("execCreate: %d", ee);
    g_exec = e.exec;
    g_early = argc > 1 && !strcmp(argv[1], "early");
    g_only = argc > 2 ? argv[2] : NULL;
    g_nobytes = g_only && !strcmp(g_only, "F1x");
    g_late = argc > 1 && !strcmp(argv[1], "late");
    g_hole = argc > 1 && !strcmp(argv[1], "hole");
    g_bare = argc > 1 && !strcmp(argv[1], "bare");
    g_listed = argc > 1 && !strcmp(argv[1], "listed");
    if (g_listed) g_only = "F3";
    const int use_tm = g_bare || g_listed || g_early || g_late || g_hole || (argc > 1 && !strcmp(argv[1], "new"));
    setenv("XNATIVE_MEMGATE", "1", 1);   // the counts
    if (use_tm && !(g_tm = xnTmGameCreate(e.mem, e.tex, e.exec, 256))) die_msg("xnTmGameCreate");
    if (g_tm && !xnTmGameShare(g_tm)) die_msg("no shared heaps");   // as the game does; without them no storage is ever given back
    static XnTmOps ops;
    if (g_tm) {
      g_real_ops = g_xn_tm_ops; ops = *g_real_ops; ops.surface = log_surface; ops.surface_wrote = log_surface_wrote; ops.sync = sync_then_write;
      if (g_late) ops.copied_into = no_copied_into;
      g_xn_tm_ops = &ops;
    }
    texSetRun(e.tex, on_tex_run, e.exec);
    texSetWaitTicket(e.tex, (void (*)(void *, uint64_t))execWaitTicket, e.exec);
    execKernels(e.exec, texKernelSource());

    GfxConfig gcfg = {
      .fault = on_gfx_fault, .queues = 3, .view_rows = 256, .sampler_rows = 8,
      .timestamp_hz = 1000000000ull, .lazy_pso = 1,
    };
    if (gfxCreateDevice(e.mem, e.tex, e.exec, &gcfg, &IID_ID3D12Device2, (void **)&e.dev) != S_OK)
      die_msg("gfxCreateDevice failed");
    g_dev = e.dev;

    D3D12_COMMAND_QUEUE_DESC qd0 = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_COMMAND_QUEUE_DESC qd1 = {.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE};
    C(e.dev, CreateCommandQueue, &qd0, &IID_ID3D12CommandQueue, (void **)&e.q0);
    C(e.dev, CreateCommandQueue, &qd1, &IID_ID3D12CommandQueue, (void **)&e.q1);
    C(e.dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&e.fence);
    g_limit_env = &e;
    mem_limit_idle = limit_idle;
    C(e.dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&e.alloc0);
    C(e.dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&e.alloc1);

    D3D12_DESCRIPTOR_HEAP_DESC vhd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 32, 0, 0};
    C(e.dev, CreateDescriptorHeap, &vhd, &IID_ID3D12DescriptorHeap, (void **)&e.view_heap);
    C(e.dev, CreateDescriptorHeap, &rhd, &IID_ID3D12DescriptorHeap, (void **)&e.rtv_heap);

    NSData *lib = [NSData dataWithContentsOfFile:@"build/coh_litmus.metallib"];
    if (!lib || lib.length == 0) die_msg("missing build/coh_litmus.metallib");
    ExecPipelineDesc pdesc = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {8, 8, 1}};
    char why[160] = "";
    e.pipe = execPipeline(e.exec, &pdesc, why);
    if (!e.pipe) die_msg("execPipeline: %s", why);

    // Reserve & map 16 virtual pages backed by 16 physical pages
    if (memReserve(e.mem, 0, 16 * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &e.base_va) != MEM_OK) die_msg("memReserve");
    if (memPages(e.mem, 16, 1, &e.phys_base) != MEM_OK) die_msg("memPages");
    uint32_t pgs[16];
    for (uint32_t i = 0; i < 16; i++) pgs[i] = e.phys_base + i;
    map_pages(&e, 0, pgs, 16);
    e.scratch_va = e.base_va;

    printf("=== test_coh_litmus (real Metal 4 + libxnative_core + libxnative_gfx) ===\n");
    Env *const ep = &e;
    if (!g_early && !g_late && !g_hole && !g_only) {
    run_case(ep, "L1_cpu_store_to_gpu_sample", ^{ test_L1_cpu_store_to_gpu_sample(ep); });
    if (!g_tm) run_case(ep, "L2_shared_part_by_hand_no_leak", ^{ test_L2_shared_part_by_hand_no_leak(ep); });   // the old engine's own table
    run_case(ep, "L2_pixels", ^{ test_L2_pixels(ep); });
    run_case(ep, "L3_gpu_copy_and_rt_to_cpu_read", ^{ test_L3_gpu_copy_and_rt_to_cpu_read(ep); });
    run_case(ep, "L4_uav_write_shared_page_no_clobber", ^{ test_L4_uav_write_shared_page_no_clobber(ep); });
    run_case(ep, "L5_intra_batch_raw_read_after_tex_write", ^{ test_L5_intra_batch_raw_read_after_tex_write(ep); });
    run_case(ep, "L6_cross_queue_fence_hazard", ^{ test_L6_cross_queue_fence_hazard(ep); });
    run_case(ep, "L7_mapedit_convert_order", ^{ test_L7_mapedit_convert_order(ep); });
    run_case(ep, "L8_texid_destroy_and_immediate_reuse", ^{ test_L8_texid_destroy_and_immediate_reuse(ep); });
    run_case(ep, "L9_raw_window_write_invalidates_both_twin", ^{ test_L9_raw_window_write_invalidates_both_twin(ep); });
    run_case(ep, "L10_directstorage_host_write_to_gpu_sample", ^{ test_L10_directstorage_host_write_to_gpu_sample(ep); });
    run_case(ep, "L11_h_oracle_wb_negative_control", ^{ test_L11_h_oracle_wb_negative_control(ep); });
    }
    test_F(&e);

    int ef = atomic_load(&g_exec_faults), gf = atomic_load(&g_gfx_faults);
    int zc = memZeroClean(e.mem);
    memLimitReport();
    if (g_known) printf("=== known failures of the old engine: %d ===\n", g_known);
    printf("=== summary: passed=%d, failed=%d, exec_faults=%d, gfx_faults=%d, zero_clean=%d ===\n",
           e.passed, e.failed, ef, gf, zc);

    if (g_tm) {   // a run that never used the owner proves nothing
      XnTmStats ts = {0};
      XnTmGameStats gs = {0};
      xnTmStatsGet(xnTmGameOwner(g_tm), &ts);
      xnTmGameStatsGet(g_tm, &gs);
      xnTmGameStop(g_tm);
      printf("=== texmem: taken=%llu shared=%llu refused=%llu jobs=%llu exports=%llu copied_into=%llu late=%llu bad_use=%llu behind=%llu ===\n",
             (unsigned long long)gs.taken, (unsigned long long)gs.shared, (unsigned long long)gs.refused, (unsigned long long)gs.jobs,
             (unsigned long long)gs.exports, (unsigned long long)gs.copied, (unsigned long long)ts.late, (unsigned long long)ts.bad_use, (unsigned long long)ts.behind);
      if (!gs.taken || !gs.jobs || ts.bad_use) e.failed++;
    }

    execDrain(e.exec);
    execRelease(e.exec, e.pipe, atomic_load(&g_last_ended));
    uint32_t unmap[16];
    for (uint32_t i = 0; i < 16; i++) unmap[i] = MEM_NONE;
    ExecMap em_unmap = {.va = e.base_va, .first_page = 0, .pages = 16};
    gfxQueueMapPages(e.q0, &em_unmap, 1, unmap, 16, NULL, NULL);
    execDrain(e.exec);
    mem_limit_idle = NULL;   // nothing is under way any more, and what it uses goes now
    C(e.rtv_heap, Release);
    C(e.view_heap, Release);
    C(e.alloc1, Release);
    C(e.alloc0, Release);
    C(e.fence, Release);
    C(e.q1, Release);
    C(e.q0, Release);
    g_dev = NULL;
    C(e.dev, Release);
    XnTmGame *tm = g_tm;
    g_tm = NULL;
    xnTmGameDestroy(tm);
    g_tex = NULL;
    texDestroy(e.tex);
    execDestroy(e.exec);
    memRelease(e.mem, e.base_va, 16 * MEM_PAGE);
    memFree(e.mem, e.phys_base, 16);
    memDestroy(e.mem);
    alarm(0);

    if (g_early) {
      printf("planted fault, storage goes back without asking the GPU: %d of 5 cases failed for that reason, %s\n", g_caught, g_caught == 5 ? "as they must" : "BUT ALL MUST");
      return g_caught == 5 ? 0 : 1;
    }
    if (g_hole) {
      printf("parts skipped for an unmap that other work overtakes: %d of 2 cases failed for that reason, %s\n", g_caught, g_caught == 2 ? "as they must" : "BUT BOTH MUST");
      return g_caught == 2 ? 0 : 1;
    }
    if (g_listed) {
      printf("planted fault, the resident list changes: F3 %s\n", g_caught == 1 ? "failed for that reason, as it must" : "DID NOT FAIL FOR THAT REASON");
      return g_caught == 1 ? 0 : 1;
    }
    if (g_late) {
      printf("planted fault, GPU writes are not reported: %d of 7 cases failed for that reason, %s\n", g_caught, g_caught == 7 ? "as they must" : "BUT ALL MUST");
      return g_caught == 7 ? 0 : 1;
    }
    return (e.failed == 0 && ef == 0 && gf == 0 && zc == 1) ? 0 : 1;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
