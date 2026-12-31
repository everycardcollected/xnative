// Plays a slice of a recorded game trace (xn_mc2rec: its texture formats, swizzle modes, shared pages, overlapping placed textures, CPU faults,
// DirectStorage writes, raw GPU writes) on real Metal 4 through mem, tex, exec, gfx and the H check: no fault, no H violation, and guest memory byte
// for byte as in a plain shadow array.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "exec.h"
#include "exec_dev.h"
#include "gfx.h"
#include "gfx_internal.h"
#include "mem.h"
#include "tex.h"
#include "xn_h.h"
#include "xn_mc2rec.h"
#include "xn_ra.h"

#define C(o, m, ...) (o)->v->m((o), ##__VA_ARGS__)

enum {
  ARENA_BLOCKS = 128,                // 128 x 256 KiB = 32 MiB
  BLOCK_PAGES  = 4,
  BLOCK_BYTES  = BLOCK_PAGES * MEM_PAGE,
  ARENA_PAGES  = ARENA_BLOCKS * BLOCK_PAGES,
  ARENA_BYTES  = ARENA_BLOCKS * BLOCK_BYTES,
  MAX_LIVE_TWINS = 512,
};

static _Atomic int g_exec_faults = 0;
static _Atomic int g_gfx_faults = 0;
static _Atomic uint64_t g_last_ended = 0;
static void *g_dev = NULL;
static Tex *g_tex = NULL;
static Exec *g_exec = NULL;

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
  return g_tex ? texMapped(g_tex, va, pages, n, jobs, max) : 0;
}
static uint64_t on_tex_run(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  (void)ctx;
  return execConvertSync(g_exec, jobs, n);
}
static void on_alarm(int sig) {
  (void)sig;
  const char msg[] = "[FAIL] test_coh_trace_replay deadline exceeded!\n";
  (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
  _exit(2);
}

static uint32_t mix32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352du;
  x ^= x >> 15; x *= 0x846ca68bu;
  return x ^ (x >> 16);
}

// H callbacks
static uint32_t h_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) {
  return xn_coh_h_handles((const XnRa *)texRa((Tex *)ctx), after, out, cap);
}
static uint32_t h_claims(void *ctx, uint32_t h, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  return xn_coh_h_parts((const XnRa *)texRa((Tex *)ctx), h, first, (XnCohHPart *)out, cap, found);
}
static uint64_t h_seq(void *ctx, uint32_t h, uint32_t slot) {
  return xn_coh_h_seq((const XnRa *)texRa((Tex *)ctx), h, slot);
}
static uint32_t h_jobs(void *ctx, uint32_t h, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  return xn_coh_h_jobs((const XnRa *)texRa((Tex *)ctx), h, lo, hi, (XnCohConvertJob *)out, max);
}
static void h_describe(void *ctx, uint32_t h, uint32_t pg, char *buf, uint32_t cap) {
  xn_coh_h_describe((const XnRa *)texRa((Tex *)ctx), h, pg, (uint8_t *)buf, cap);
}
static void *h_ring(void *ctx, uint64_t bytes) { return execHRing((Exec *)ctx, bytes); }
static void h_probe(void *ctx, uint32_t q, const GpuConvertJob *j, const XnHDst *d, uint32_t n,
                    void (*cb)(void *, uint64_t), void *cc) {
  execConvertHOnQueue((Exec *)ctx, q, j, (const ExecHDst *)d, n, cb, cc);
}
static void h_wait(void *ctx, uint64_t t) { execWaitTicket((Exec *)ctx, t); }

typedef struct {
  uint64_t trace_blk; // trace_va >> 18
  int used;
} BlockMap;

typedef struct {
  uint32_t trace_tid;
  ID3D12Resource *res;
  ExecHandle h;
  uint64_t local_va;
  uint64_t bytes;
  uint32_t width, height, fmt, mode;
  int writable;
} LiveTwin;

typedef struct {
  Mem *mem;
  Tex *tex;
  Exec *exec;
  ID3D12Device2 *dev;
  ID3D12CommandQueue *q0;
  ID3D12CommandAllocator *alloc;
  ID3D12Fence *fence;
  uint64_t fence_val;
  XnH *h;
  uint64_t base_va;
  uint32_t phys_base;
  uint64_t scratch_va;
  uint8_t *shadow;
  BlockMap bmap[ARENA_BLOCKS];
  uint32_t nblocks;
  LiveTwin twins[MAX_LIVE_TWINS];
  uint32_t ntwins;
  uint32_t step;
} Replay;

static int map_trace_range(Replay *r, uint64_t trace_va, uint64_t bytes, uint64_t *out_va, int create) {
  if (!bytes || bytes > BLOCK_BYTES) return 0;
  uint64_t blk = trace_va >> 18;
  uint64_t off = trace_va & (BLOCK_BYTES - 1ull);
  if (off + bytes > BLOCK_BYTES) return 0; // crosses 256 KiB block boundary
  for (uint32_t i = 0; i < r->nblocks; i++) {
    if (r->bmap[i].used && r->bmap[i].trace_blk == blk) {
      *out_va = r->base_va + (uint64_t)i * BLOCK_BYTES + off;
      return 1;
    }
  }
  if (!create || r->nblocks >= ARENA_BLOCKS) return 0;
  uint32_t idx = r->nblocks++;
  r->bmap[idx].trace_blk = blk;
  r->bmap[idx].used = 1;
  *out_va = r->base_va + (uint64_t)idx * BLOCK_BYTES + off;
  return 1;
}

static void sync_tex(Replay *r) {
  GpuConvertJob jobs[128];
  for (;;) {
    uint32_t n = texSync(r->tex, jobs, 128);
    if (!n) break;
    execConvertMaintUpload(r->exec, jobs, n < 128 ? n : 128);
  }
  texHanded(r->tex);
}

static void cpu_fault_write(Replay *r, uint64_t local_va, uint32_t len, uint32_t seed) {
  if (len == 0 || len > 64) len = 4;
  uint64_t off = local_va - r->base_va;
  if (off + len > ARENA_BYTES) return;
  uint8_t pat[64];
  for (uint32_t i = 0; i < len; i++) pat[i] = (uint8_t)(mix32(seed + i) & 0xffu);
  // As the guest's CPU does: where lacks==0x0 a store completes without a fault. memFault only where the part is write-protected.
  uint32_t pg = memPageAt(r->mem, local_va);
  uint32_t part = (uint32_t)((local_va % MEM_PAGE) / 16384ull);
  char info[128] = "";
  if (pg != MEM_NONE) memHInspectPage(r->mem, pg, part, local_va, info, sizeof info);
  if (strstr(info, "lacks=0x0")) {
    memcpy((void *)(uintptr_t)local_va, pat, len);
  } else {
    MemVerdict mv = memFault(r->mem, local_va, len, MEM_W);
    if (mv.what == MEM_FAULT_BY_HAND) {
      memcpy(mv.hand, pat, len);
      memFaultDone(r->mem, local_va, len);
    } else if (mv.what == MEM_FAULT_RETRY) {
      memcpy((void *)(uintptr_t)local_va, pat, len);
    } else {
      return;
    }
  }
  memcpy(r->shadow + off, pat, len);
}

static void host_write(Replay *r, uint64_t local_va, uint32_t len, uint32_t seed) {
  uint64_t off = local_va - r->base_va;
  if (!len || off + len > ARENA_BYTES) return;
  if (len > 4096) len = 4096;
  uint64_t bad = 0;
  uint8_t *p = (uint8_t *)memHostBegin(r->mem, local_va, len, MEM_W, &bad);
  if (!p) return;
  for (uint32_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t)(mix32(seed + i) & 0xffu);
    p[i] = b;
    r->shadow[off + i] = b;
  }
  memHostEnd(r->mem, local_va, len);
}

static void probe_all_live(Replay *r, uint64_t round) {
  sync_tex(r);
  uint32_t batch = 0;
  for (uint32_t i = 0; i < r->ntwins; i++) {
    if (!r->twins[i].res || !r->twins[i].h) continue;
    if ((batch++ % 16u) == 0) xnHFrame(r->h, round * 100ull + batch / 16u);
    xnHProbeInLane(r->h, XN_H_QUEUE_MAINT, r->twins[i].h, XN_H_CLS_USE, 0, 0);
  }
  xnHDrain(r->h);
}

int main(int argc, char **argv) {
  const char *trace_path = getenv("XNATIVE_COH_TRACE");
  uint32_t max_records = 1500000;
  if (argc > 1) trace_path = argv[1];
  if (argc > 2) max_records = (uint32_t)strtoul(argv[2], NULL, 0);
  if (!trace_path || !*trace_path) {
    fprintf(stderr, "usage: test_coh_trace_replay <mc2.trace> [max_records] (or set XNATIVE_COH_TRACE)\n");
    return 2;
  }

  @autoreleasepool {
    signal(SIGALRM, on_alarm);
    alarm(60);

    FILE *fp = fopen(trace_path, "rb");
    if (!fp) { fprintf(stderr, "[FAIL] cannot open trace %s\n", trace_path); return 1; }
    XnrecFileHeader fh;
    if (fread(&fh, sizeof fh, 1, fp) != 1 || memcmp(fh.magic, XNREC_MAGIC, 7) != 0) {
      fprintf(stderr, "[FAIL] invalid trace header\n"); fclose(fp); return 1;
    }

    id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
    if (!mtl || ![mtl supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "[FAIL] Metal 4 required\n"); return 1; }

    Replay r = {0};
    MemErr me;
    r.mem = memCreate((__bridge void *)mtl, &me);
    r.tex = texCreate(r.mem);
    g_tex = r.tex;
    ExecConfig ecfg = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 1024, .sampler_rows = 16,
                       .ended = on_ended, .fault = on_exec_fault, .mapped = on_mapped};
    ExecErr ee;
    r.exec = execCreate((__bridge void *)mtl, r.mem, &ecfg, &ee);
    g_exec = r.exec;
    texSetRun(r.tex, on_tex_run, r.exec);
    texSetWaitTicket(r.tex, (void (*)(void *, uint64_t))execWaitTicket, r.exec);
    execKernels(r.exec, texKernelSource());

    GfxConfig gcfg = {.fault = on_gfx_fault, .queues = 2, .view_rows = 1024, .sampler_rows = 16,
                      .timestamp_hz = 1000000000ull, .lazy_pso = 1};
    gfxCreateDevice(r.mem, r.tex, r.exec, &gcfg, &IID_ID3D12Device2, (void **)&r.dev);
    g_dev = r.dev;
    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    C(r.dev, CreateCommandQueue, &qd, &IID_ID3D12CommandQueue, (void **)&r.q0);
    C(r.dev, CreateCommandAllocator, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&r.alloc);
    C(r.dev, CreateFence, 0, 0, &IID_ID3D12Fence, (void **)&r.fence);

    // Reserve ARENA_PAGES + 1 scratch page
    uint32_t total_pages = ARENA_PAGES + 1;
    if (memReserve(r.mem, 0, (uint64_t)total_pages * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &r.base_va) != MEM_OK) return 1;
    if (memPages(r.mem, total_pages, 1, &r.phys_base) != MEM_OK) return 1;
    uint32_t *pgs = malloc(total_pages * sizeof *pgs);
    for (uint32_t i = 0; i < total_pages; i++) pgs[i] = r.phys_base + i;
    memMap(r.mem, r.base_va, pgs, total_pages, MEM_R | MEM_W);
    ExecMap em = {.va = r.base_va, .first_page = 0, .pages = total_pages};
    gfxQueueMapPages(r.q0, &em, 1, pgs, total_pages, NULL, NULL);
    execDrain(r.exec);
    free(pgs);
    r.scratch_va = r.base_va + (uint64_t)ARENA_PAGES * MEM_PAGE;
    r.shadow = calloc(1, ARENA_BYTES);

    // Seed initial deterministic non-zero bytes in the first 32 blocks (filled lazily as blocks map)
    XnHConfig hcfg = {.twins = 16, .budget = 16u << 20, .ring = 64u << 20, .quiet = 1};
    XnHClaims hcl = {.ctx = r.tex, .handles = h_handles, .claims = h_claims, .seq_now = h_seq,
                     .jobs = h_jobs, .describe = h_describe};
    XnHExec hex = {.ctx = r.exec, .ring = h_ring, .probe = h_probe, .wait = h_wait};
    r.h = xnHCreate(&hcfg, &hcl, &hex);

    uint32_t n_rec = 0, n_twins = 0, n_rem = 0, n_faults = 0, n_ds = 0, n_raw = 0, n_probes = 0;
    uint8_t payload[1024];
    XnrecHdr rh;
    while (n_rec < max_records && fread(&rh, sizeof rh, 1, fp) == 1) {
      n_rec++;
      if (rh.len > sizeof payload) {
        fseek(fp, rh.len, SEEK_CUR);
        continue;
      }
      if (rh.len && fread(payload, rh.len, 1, fp) != 1) break;

      if (rh.type == XNREC_TWIN_CREATE && rh.len >= sizeof(XnrecTwin) && r.ntwins < MAX_LIVE_TWINS) {
        XnrecTwin tw;
        memcpy(&tw, payload, sizeof tw);
        // Filter to concrete 2D/1D textures <= 256 KiB, non-depth/stencil single-plane non-DCC supported formats
        if (tw.bytes == 0 || tw.bytes > BLOCK_BYTES || tw.planes != 1 || tw.nmeta != 0 || tw.mode >= 25u || tw.dim < 1 || tw.dim > 2 || tw.slices != 1 || tw.levels > 8)
          continue;
        TexFormat tf; char why[96];
        if (texFormat(tw.format, &tf, why) != TEX_OK || tf.depth || tf.stencil) continue;
        uint64_t local_va = 0;
        if (!map_trace_range(&r, tw.va, tw.bytes, &local_va, 1)) continue;
        // Seed initial bytes in this range before placing
        if (n_twins == 0 || (r.step & 7u) == 0) host_write(&r, local_va, (uint32_t)(tw.bytes < 1024 ? tw.bytes : 1024), 0x10000u + n_twins);
        D3D12_RESOURCE_DESC td = {
          .Dimension = tw.dim == 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D,
          .Width = tw.width, .Height = tw.dim == 1 ? 1 : tw.height,
          .DepthOrArraySize = 1, .MipLevels = (uint16_t)(tw.levels ? tw.levels : 1),
          .Format = tw.format, .SampleDesc = {1, 0},
          .Layout = (tw.mode <= 31u) ? (0x100u + tw.mode) : 0u,
          .Flags = tw.writable ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : 0u,
        };
        ID3D12Resource *res = NULL;
        if (gfxCreatePlacedResourceAtVa(r.dev, local_va, &td, 0, NULL, &IID_ID3D12Resource, (void **)&res) == S_OK && res) {
          ExecHandle eh = gfxResourceTex(res, NULL, NULL, NULL);
          r.twins[r.ntwins++] = (LiveTwin){tw.tid, res, eh, local_va, tw.bytes, tw.width, tw.height, tw.format, tw.mode, tw.writable};
          n_twins++;
          r.step++;
          if ((n_twins % 32u) == 0) sync_tex(&r);
        }
      } else if (rh.type == XNREC_TWIN_REMOVE && rh.len >= sizeof(XnrecU64x2)) {
        XnrecU64x2 u; memcpy(&u, payload, sizeof u);
        for (uint32_t i = 0; i < r.ntwins; i++) {
          if (r.twins[i].res && r.twins[i].trace_tid == (uint32_t)u.a) {
            C(r.twins[i].res, Release);
            r.twins[i].res = NULL;
            r.twins[i].h = 0;
            n_rem++;
            break;
          }
        }
      } else if (rh.type == XNREC_FAULT && rh.len >= sizeof(XnrecFault)) {
        XnrecFault fl; memcpy(&fl, payload, sizeof fl);
        if (fl.access == MEM_W && fl.fva) {
          uint64_t local_va = 0;
          uint32_t fbytes = fl.fbytes && fl.fbytes <= 64 ? fl.fbytes : 4u;
          if (map_trace_range(&r, fl.fva, fbytes, &local_va, 0)) {
            cpu_fault_write(&r, local_va, fbytes, 0x200000u + n_faults);
            n_faults++;
          }
        }
      } else if (rh.type == XNREC_DS_WRITE && rh.len >= sizeof(XnrecDsWrite)) {
        XnrecDsWrite ds; memcpy(&ds, payload, sizeof ds);
        if (!ds.phys && ds.ok == 1 && ds.bytes) {
          uint64_t local_va = 0;
          uint64_t len = ds.bytes < 4096 ? ds.bytes : 4096;
          if (map_trace_range(&r, ds.va, len, &local_va, 0)) {
            host_write(&r, local_va, (uint32_t)len, 0x300000u + n_ds);
            n_ds++;
          }
        }
      } else if (rh.type == XNREC_SUBMIT_OPS && rh.len >= sizeof(XnrecOpsHdr) + sizeof(XnrecOperand)) {
        XnrecOpsHdr oh; memcpy(&oh, payload, sizeof oh);
        uint32_t nops = oh.n;
        for (uint32_t k = 0; k < nops && sizeof oh + (k + 1) * sizeof(XnrecOperand) <= rh.len; k++) {
          XnrecOperand op;
          memcpy(&op, payload + sizeof oh + k * sizeof(XnrecOperand), sizeof op);
          if ((op.cls == XNREC_O_COPY_RAW || op.cls == XNREC_O_BUILD_AS) && (op.flags & XNREC_F_W) && op.a) {
            uint64_t local_va = 0;
            uint32_t len = (op.cls == XNREC_O_BUILD_AS || op.b == 0 || op.b > 256) ? 256u : (uint32_t)op.b;
            if (map_trace_range(&r, op.a, len, &local_va, 0) && n_raw < 64) {
              // Raw GPU write into window[] via gfxCopyMemory + mirror into shadow.
              uint8_t pat[256];
              for (uint32_t b = 0; b < len; b++) pat[b] = (uint8_t)(mix32(0x400000u + n_raw * 256u + b) & 0xffu);
              uint64_t bad = 0;
              void *sp = memHostBegin(r.mem, r.scratch_va, len, MEM_W, &bad);
              if (sp) { memcpy(sp, pat, len); memHostEnd(r.mem, r.scratch_va, len); }
              ID3D12GraphicsCommandList6 *cl = NULL;
              C(r.alloc, Reset);
              C(r.dev, CreateCommandList, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.alloc, NULL, &IID_ID3D12GraphicsCommandList6, (void **)&cl);
              gfxCopyMemory(cl, local_va, r.scratch_va, len);
              C(cl, Close);
              void *ls[1] = {cl};
              C(r.q0, ExecuteCommandLists, 1, ls);
              uint64_t fv = ++r.fence_val;
              C(r.q0, Signal, r.fence, fv);
              C(r.fence, SetEventOnCompletion, fv, NULL);
              execDrain(r.exec);
              C(cl, Release);
              memcpy(r.shadow + (local_va - r.base_va), pat, len);
              n_raw++;
            }
          }
        }
      }

      if ((n_rec % 300000u) == 0 && n_twins > 0) {
        n_probes++;
        probe_all_live(&r, n_probes);
      }
    }
    fclose(fp);

    // Final H verification across all live twins + byte-exact guest memory check vs shadow.
    n_probes++;
    probe_all_live(&r, n_probes);
    XnHTotals ht = {0};
    xnHTotalsGet(r.h, &ht);

    // Verify all mapped arena blocks match shadow byte-for-byte.
    uint64_t mem_mismatches = 0;
    uint8_t *got_blk = malloc(BLOCK_BYTES);
    for (uint32_t b = 0; b < r.nblocks; b++) {
      uint64_t va = r.base_va + (uint64_t)b * BLOCK_BYTES;
      uint64_t bad = 0;
      void *p = memHostBegin(r.mem, va, BLOCK_BYTES, MEM_R, &bad);
      if (p) {
        memcpy(got_blk, p, BLOCK_BYTES);
        memHostEnd(r.mem, va, BLOCK_BYTES);
        if (memcmp(got_blk, r.shadow + (uint64_t)b * BLOCK_BYTES, BLOCK_BYTES) != 0) {
          for (uint32_t i = 0; i < BLOCK_BYTES; i++)
            if (got_blk[i] != r.shadow[(uint64_t)b * BLOCK_BYTES + i]) mem_mismatches++;
        }
      }
    }
    free(got_blk);

    int ef = atomic_load(&g_exec_faults), gf = atomic_load(&g_gfx_faults);
    int zc = memZeroClean(r.mem);
    printf("=== test_coh_trace_replay: recs=%u blocks=%u twins=%u rem=%u faults=%u ds=%u raw=%u rounds=%u ===\n",
           n_rec, r.nblocks, n_twins, n_rem, n_faults, n_ds, n_raw, n_probes);
    printf("    H: parts=%llu agree=%llu inlane_viol=%llu bg_viol=%llu raced=%llu | shadow_mismatches=%llu exec_faults=%d gfx_faults=%d zero_clean=%d\n",
           (unsigned long long)ht.parts, (unsigned long long)ht.agree,
           (unsigned long long)ht.inlane_viol, (unsigned long long)ht.bg_viol,
           (unsigned long long)ht.raced, (unsigned long long)mem_mismatches, ef, gf, zc);

    // Clean teardown
    xnHDestroy(r.h);
    for (uint32_t i = 0; i < r.ntwins; i++) if (r.twins[i].res) C(r.twins[i].res, Release);
    execDrain(r.exec);
    uint32_t *unmap = malloc(total_pages * sizeof *unmap);
    for (uint32_t i = 0; i < total_pages; i++) unmap[i] = MEM_NONE;
    ExecMap em_u = {.va = r.base_va, .first_page = 0, .pages = total_pages};
    gfxQueueMapPages(r.q0, &em_u, 1, unmap, total_pages, NULL, NULL);
    execDrain(r.exec);
    free(unmap);
    C(r.fence, Release);
    C(r.alloc, Release);
    C(r.q0, Release);
    g_dev = NULL;
    C(r.dev, Release);
    g_tex = NULL;
    texDestroy(r.tex);
    execDestroy(r.exec);
    memRelease(r.mem, r.base_va, (uint64_t)total_pages * MEM_PAGE);
    memFree(r.mem, r.phys_base, total_pages);
    memDestroy(r.mem);
    free(r.shadow);
    alarm(0);

    return (ht.inlane_viol == 0 && ht.bg_viol == 0 && mem_mismatches == 0 && ef == 0 && gf == 0 && zc == 1) ? 0 : 1;
  }
}
