// G-T1: do two GPU addresses of the same memory see each other's writes, and with which barrier? G-T2: what does a dispatch with a barrier after each
// op cost? The layout is mem.m's (heapOf / make / opened): an extent is a placement heap (Shared, untracked, 64 KiB sparse-compatible) with a dense
// Shared buffer over it at offset 0; a guest window is a Private placement-sparse buffer (64 KiB pages) whose pages the MTL4 queue maps onto the
// heap's tiles (updateBufferMappings). Every kernel forms its address from a u64 table + offset (tab[view] + off); no buffer is bound directly.
// Residency: extent C is never window-mapped but in the residency set; extent B is neither, and runs last: a GPU fault there is reported, not a
// failure. Barriers for each case: none (K0 only: a race), one without visibility (must show old values), Device, or Device|ResourceAlias, both ways
// (window write -> dense read, dense write -> window read). K0 one compute encoder, K1 two commits on one queue (queue barrier), K2 two queues
// ordered by an event, KR a render pass whose fragment stage writes, read by a compute encoder (128x128 viewport, one 64 KiB page a draw, attachments
// 1920x1080 RGBA16F + D32F). A CPU thread writes other pages of extent A through the dense contents during all of G-T1; in the end the CPU checks
// them and the GPU reads one through the window. Timestamps are MTL4TimestampGranularityRelaxed, each in its own encoder, because precise ones
// together with ResourceAlias barriers have corrupted overlapping work; the commit feedback times are the cross-check. An iteration: prime (the
// reader view reads the page, so its caches hold the bytes before) -> write (the writer view, a new seed) -> the barrier -> check. A word that
// differs counts as stale (the seed before), zero, or other. A planted wrong write (case "checker") must be caught. G-T2: OPS ops a command buffer,
// each writes one window page and sets its bit in a mask; the export kernel (one threadgroup for each of 16 candidate pages) copies the pages whose
// bit is set into a buffer. Cost per op = (ops + exports) - (ops alone), for 0 pages written and 1; compute ops, and render ops where each export
// splits the pass. Run with the GPU lease. The watchdog ends the test if a wait exceeds five seconds.
// Use --no-nonresident to skip extent B or --only-nonresident to test it alone.
// --neg runs the checker alone. --emit-msl FILE writes the shader without using the GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
  PG = 65536, WORDS = PG / 4, NP = 32,    // extent: 32 tiles (2 MiB)
  PROBE_P = 4,                            // G-T1 pages: window pages 0..3
  NC = 16, CAND0 = 8, SCRATCH = 6,        // Candidate window pages 8..23; scratch window page 6
  CPU_P0 = 24,                            // CPU writer: the heap tiles under window pages 24..31
  WAIT_MS = 5000, MAX_IT = 10000, CAP_IT = 2000, BATCH = 200, OPS = 200,
  NCASE = 40, CW = 8, FLW = MAX_IT / 32 + 1,
  NPARAM = 4096, NALLOC = 3 * BATCH + 8, NTS = 64,
  RTW = 1920, RTH = 1080,
};
enum { T_DENSE_A = 0, T_WIN = 1, T_DENSE_B = 2, T_DENSE_C = 3, T_STAGE = 4, T_MASK = 5, NTAB = 8 };
enum { V_NOBAR = -1, V_NONE = 0, V_DEV = 1, V_ALIAS = 2 };
static const char *vis_name(int v) { return v == V_NOBAR ? "no barrier" : v == V_NONE ? "exec only" : v == V_DEV ? "Device" : "Dev|Alias"; }
static MTL4VisibilityOptions vis_of(int v) {
  return v == V_DEV ? MTL4VisibilityOptionDevice : v == V_ALIAS ? (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias) : MTL4VisibilityOptionNone;
}
static uint32_t perm(uint32_t w) { return (w * 7u + 3u) % NP; }   // window page -> heap tile (a bijection on 32)
static uint32_t pat(uint32_t s, uint32_t i) {                     // the MSL pat()
  uint32_t x = s * 0x9E3779B1u ^ (i * 0x85EBCA77u);
  x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12;
  return x | 1u;
}
typedef struct { uint32_t expect, prev, slot, view, iter, flag0; uint64_t off; } P;   // 32 B, the MSL struct P

static NSString *msl(void) {
  return @"#include <metal_stdlib>\nusing namespace metal;\n"
          "struct P { uint expect; uint prev; uint slot; uint view; uint iter; uint flag0; ulong off; };\n"
          "static inline uint pat(uint s, uint i) { uint x = s * 0x9E3779B1u ^ (i * 0x85EBCA77u); x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12; return x | 1u; }\n"
          "kernel void wr(device const ulong *tab [[buffer(0)]], constant P &p [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
          "  device uint *pg = (device uint *)(tab[p.view] + p.off); pg[i] = pat(p.expect, i);\n}\n"
          "kernel void ck(device const ulong *tab [[buffer(0)]], constant P &p [[buffer(1)]], device atomic_uint *cnt [[buffer(2)]],\n"
          "               device atomic_uint *flags [[buffer(3)]], uint i [[thread_position_in_grid]]) {\n"
          "  device const uint *pg = (device const uint *)(tab[p.view] + p.off); uint v = pg[i];\n"
          "  if (v == pat(p.expect, i)) return;\n"
          "  atomic_fetch_add_explicit(&cnt[p.slot], 1u, memory_order_relaxed);\n"
          "  if (v == pat(p.prev, i)) atomic_fetch_add_explicit(&cnt[p.slot + 1u], 1u, memory_order_relaxed);\n"
          "  else if (v == 0u) atomic_fetch_add_explicit(&cnt[p.slot + 2u], 1u, memory_order_relaxed);\n"
          "  if (p.flag0 != 0xFFFFFFFFu) atomic_fetch_or_explicit(&flags[p.flag0 + (p.iter >> 5)], 1u << (p.iter & 31u), memory_order_relaxed);\n}\n"
          "kernel void nop(device const ulong *tab [[buffer(0)]], uint i [[thread_position_in_grid]]) {}\n"
          // The op writes one page and sets its candidate bit (flag0: candidate index, or none)
          "kernel void opk(device const ulong *tab [[buffer(0)]], constant P &p [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
          "  device uint *pg = (device uint *)(tab[p.view] + p.off); pg[i] = pat(p.expect, i);\n"
          "  if (i == 0u && p.flag0 != 0xFFFFFFFFu) atomic_fetch_or_explicit((device atomic_uint *)(tab[5]) + p.iter, 1u << p.flag0, memory_order_relaxed);\n}\n"
          // the conditional export: threadgroup c copies candidate page c (window, from p.off) to lane image page c if its bit is set
          "kernel void expk(device const ulong *tab [[buffer(0)]], constant P &p [[buffer(1)]], uint c [[threadgroup_position_in_grid]],\n"
          "                 uint t [[thread_position_in_threadgroup]]) {\n"
          "  uint m = ((device const uint *)(tab[5]))[p.iter];\n"
          "  if (((m >> c) & 1u) == 0u) return;\n"
          "  device const uint *s = (device const uint *)(tab[p.view] + p.off + ulong(c) * 65536ul);\n"
          "  device uint *d = (device uint *)(tab[4] + ulong(c) * 65536ul);\n"
          "  for (uint k = 0u; k < 64u; k++) d[t + k * 256u] = s[t + k * 256u];\n}\n"
          "struct VO { float4 pos [[position]]; };\n"
          "vertex VO fs_v(uint vid [[vertex_id]]) { float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u)); VO o; o.pos = float4(uv * 2.0 - 1.0, 0.0, 1.0); return o; }\n"
          // the fragment writer: pixel (x, y) of the 128x128 viewport writes word y*128+x of the page; G-T2's bit as opk
          "fragment float4 fs_w(VO in [[stage_in]], device const ulong *tab [[buffer(0)]], constant P &p [[buffer(1)]]) {\n"
          "  uint x = uint(in.pos.x), y = uint(in.pos.y); uint i = y * 128u + x;\n"
          "  if (x < 128u && y < 128u) {\n"
          "    device uint *pg = (device uint *)(tab[p.view] + p.off); pg[i] = pat(p.expect, i);\n"
          "    if (i == 0u && p.flag0 != 0xFFFFFFFFu) atomic_fetch_or_explicit((device atomic_uint *)(tab[5]) + p.iter, 1u << p.flag0, memory_order_relaxed);\n"
          "  }\n"
          "  return float4(0.0);\n}\n";
}

// the GPU state
static id<MTLDevice> g_dev;
static id<MTL4CommandQueue> g_q1, g_q2;
static id<MTLSharedEvent> g_ev;
static uint64_t g_evv;                                 // the highest event value encoded
static id<MTLResidencySet> g_rs;
static id<MTLHeap> g_heapA, g_heapB, g_heapC;
static id<MTLBuffer> g_denseA, g_denseB, g_denseC, g_win, g_tab, g_par, g_cnt, g_flags, g_stage, g_mask;
static id<MTLComputePipelineState> g_wr, g_ck, g_nop, g_opk, g_expk;
static id<MTLRenderPipelineState> g_rp;
static id<MTLTexture> g_color, g_depth;
static id<MTL4CounterHeap> g_ts;
static double g_tsfreq;
static id<MTL4CommandAllocator> g_al[NALLOC];
static uint32_t g_nal;
static _Atomic uint64_t g_done, g_err;                 // commit feedbacks received; feedbacks with an error
static uint64_t g_committed;
// Completion, independent of feedback: after every commit the queue signals its own event (q1: g_cev[0], q2: g_cev[1])
// with the next value of its counter. "Signal after all prior GPU work on this queue completes" (MTL4CommandQueue.h).
static id<MTLSharedEvent> g_cev[2];
static uint64_t g_cevv[2];
static int g_watchdog;
static int g_invalid;                                  // reasons the probe's answers are not data (each printed)
static void invalid(const char *why) { g_invalid++; printf("G-T1/G-T2 INVALID: %s\n", why); }
static uint32_t g_pi;                                  // params entries used in this batch
static uint32_t g_seed = 0x1000u, g_last[NP];          // the last seed written to each heap tile of A

static id<MTL4CommandBuffer> cb_begin(void) {
  if (g_nal >= NALLOC) { fprintf(stderr, "allocator pool exhausted\n"); exit(3); }
  id<MTL4CommandBuffer> cb = [g_dev newCommandBuffer];
  [cb beginCommandBufferWithAllocator:g_al[g_nal++]];
  return cb;
}
// One MTL4CommitOptions for each commit: with one object shared by all commits only the first gives feedback.
static void commit(id<MTL4CommandQueue> q, id<MTL4CommandBuffer> cb) {
  [cb endCommandBuffer];
  const id<MTL4CommandBuffer> l[] = {cb};
  MTL4CommitOptions *o = [MTL4CommitOptions new];
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    if (f.error) {
      if (atomic_fetch_add(&g_err, 1) < 4) fprintf(stderr, "GPU error: %s\n", f.error.localizedDescription.UTF8String);
    }
    atomic_fetch_add(&g_done, 1);
  }];
  [q commit:l count:1 options:o];
  g_committed++;
  const int qi = q == g_q1 ? 0 : 1;
  [q signalEvent:g_cev[qi] value:++g_cevv[qi]];
}
static int all_done(void) {
  return atomic_load(&g_done) >= g_committed && g_cev[0].signaledValue >= g_cevv[0] && g_cev[1].signaledValue >= g_cevv[1];
}
// Every commit so far complete (feedback), the event past every value encoded; then the batch's allocators and
// params are free. The watchdog force-signals the event so no queue stays blocked.
static int drain(const char *what) {
  int i = 0;
  for (; i < WAIT_MS * 5 && !all_done(); i++) usleep(200);
  if (!all_done()) {
    g_watchdog++;
    // The two completion sources say which failed: queue events complete but feedback short = lost feedback (the GPU
    // finished); a queue event short = that queue's GPU work did not finish (or waits on g_ev).
    fprintf(stderr, "WATCHDOG: %s after %d ms: feedback %llu of %llu commits; queue events q1 %llu of %llu, q2 %llu of %llu; "
            "g_ev %llu of %llu encoded; forcing g_ev to %llu\n", what, WAIT_MS,
            (unsigned long long)atomic_load(&g_done), (unsigned long long)g_committed,
            (unsigned long long)g_cev[0].signaledValue, (unsigned long long)g_cevv[0], (unsigned long long)g_cev[1].signaledValue,
            (unsigned long long)g_cevv[1], (unsigned long long)g_ev.signaledValue, (unsigned long long)g_evv, (unsigned long long)g_evv);
    g_ev.signaledValue = g_evv;
    for (i = 0; i < WAIT_MS * 5 && !all_done(); i++) usleep(200);
    return 0;
  }
  for (uint32_t k = 0; k < g_nal; k++) [g_al[k] reset];
  g_nal = 0;
  g_pi = 0;
  return 1;
}
static uint64_t par(uint32_t expect, uint32_t prev, uint32_t slot, uint32_t view, uint32_t iter, uint32_t flag0, uint64_t off) {
  if (g_pi >= NPARAM) { fprintf(stderr, "params exhausted\n"); exit(3); }
  P *p = (P *)g_par.contents + g_pi;
  *p = (P){expect, prev, slot, view, iter, flag0, off};
  return g_par.gpuAddress + (uint64_t)(g_pi++) * sizeof(P);
}
static id<MTL4ArgumentTable> table(void) {
  MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
  td.maxBufferBindCount = 4;
  NSError *err = nil;
  id<MTL4ArgumentTable> at = [g_dev newArgumentTableWithDescriptor:td error:&err];
  if (!at) { fprintf(stderr, "argument table: %s\n", err.localizedDescription.UTF8String); exit(3); }
  [at setAddress:g_tab.gpuAddress atIndex:0];
  [at setAddress:g_cnt.gpuAddress atIndex:2];
  [at setAddress:g_flags.gpuAddress atIndex:3];
  return at;
}
static void d_wr(id<MTL4ComputeCommandEncoder> e, id<MTL4ArgumentTable> at, uint32_t view, uint64_t off, uint32_t seed) {
  [at setAddress:par(seed, 0, 0, view, 0, 0xFFFFFFFFu, off) atIndex:1];
  [e setComputePipelineState:g_wr];
  [e setArgumentTable:at];
  [e dispatchThreadgroups:MTLSizeMake(WORDS / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
}
static void d_ck(id<MTL4ComputeCommandEncoder> e, id<MTL4ArgumentTable> at, uint32_t view, uint64_t off, uint32_t expect, uint32_t prev,
                 uint32_t slot, uint32_t iter, uint32_t flag0) {
  [at setAddress:par(expect, prev, slot, view, iter, flag0, off) atIndex:1];
  [e setComputePipelineState:g_ck];
  [e setArgumentTable:at];
  [e dispatchThreadgroups:MTLSizeMake(WORDS / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
}
static void d_nop(id<MTL4ComputeCommandEncoder> e, id<MTL4ArgumentTable> at) {
  [e setComputePipelineState:g_nop];
  [e setArgumentTable:at];
  [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
}
static const MTLStages kAll = MTLStageDispatch | MTLStageFragment | MTLStageVertex | MTLStageBlit;
// a timestamp in its own encoder (Relaxed may group a pass's timestamps): after the queue's prior work
static void ts_enc(id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> at, uint32_t idx) {
  id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
  d_nop(e, at);
  [e writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed intoHeap:g_ts atIndex:idx];
  [e endEncoding];
}
static double ts_us(uint32_t a, uint32_t b) {
  NSData *d = [g_ts resolveCounterRange:NSMakeRange(a, b - a + 1)];
  if (!d || d.length < (b - a + 1) * sizeof(MTL4TimestampHeapEntry)) return -1;
  const MTL4TimestampHeapEntry *t = d.bytes;
  const uint64_t t0 = t[0].timestamp, t1 = t[b - a].timestamp;
  return t1 > t0 && g_tsfreq > 0 ? (double)(t1 - t0) / g_tsfreq * 1e6 : -1;
}
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

// the CPU writer: the heap tiles under window pages CPU_P0.. through the dense contents
static _Atomic int g_cpu_stop;
static _Atomic uint32_t g_cpu_gen;
static void *cpu_writer(void *arg) {
  (void)arg;
  volatile uint32_t *base = (volatile uint32_t *)g_denseA.contents;
  uint32_t gen = 0;
  do {   // at least one whole pass: the end check compares against the last completed pass's seed
    gen++;
    for (uint32_t w = CPU_P0; w < NP; w++) {
      volatile uint32_t *pg = base + (size_t)perm(w) * WORDS;
      for (uint32_t i = 0; i < WORDS; i++) pg[i] = pat(0x80000000u | gen, i);
    }
    atomic_store(&g_cpu_gen, gen);
  } while (!atomic_load(&g_cpu_stop));
  return NULL;
}

// G-T1 cases
typedef struct { const char *kind; int k, dir, vis; uint32_t its, bad_its, bad, stale, zero, other, prime; double us_iter, us_wall; } Case;
static Case g_case[NCASE];
static int g_ncase;
static int g_seed_fault_at = -1;                       // checker: this iteration writes a wrong seed

static void cnt_zero(void) { memset(g_cnt.contents, 0, g_cnt.length); memset(g_flags.contents, 0, g_flags.length); }
// The views of an iteration: dir 0 writes the window, reads the dense; dir 1 the reverse.
static void views(int dir, uint32_t it, uint32_t *wv, uint64_t *wo, uint32_t *rv, uint64_t *ro, uint32_t *tile) {
  const uint32_t wp = it % PROBE_P, hp = perm(wp);
  *tile = hp;
  const uint32_t vw = T_WIN, vd = T_DENSE_A;
  const uint64_t ow = (uint64_t)wp * PG, od = (uint64_t)hp * PG;
  if (dir == 0) { *wv = vw; *wo = ow; *rv = vd; *ro = od; }
  else { *wv = vd; *wo = od; *rv = vw; *ro = ow; }
}
static void enc_bar(id<MTL4ComputeCommandEncoder> e, int vis) {
  if (vis != V_NOBAR) [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:vis_of(vis)];
}
static void render_write(id<MTL4CommandBuffer> cb, id<MTL4ArgumentTable> rat, uint32_t view, uint64_t off, uint32_t seed, uint32_t mask_slot,
                         uint32_t cand, MTLLoadAction load) {
  MTL4RenderPassDescriptor *rp = [MTL4RenderPassDescriptor new];
  rp.colorAttachments[0].texture = g_color;
  rp.colorAttachments[0].loadAction = load;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.depthAttachment.texture = g_depth;
  rp.depthAttachment.loadAction = load;
  rp.depthAttachment.storeAction = MTLStoreActionStore;
  id<MTL4RenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
  // WAR: earlier dispatches read this page (prime, or an export)
  [re barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageFragment visibilityOptions:MTL4VisibilityOptionNone];
  [re setRenderPipelineState:g_rp];
  [rat setAddress:par(seed, 0, 0, view, mask_slot, cand, off) atIndex:1];
  [re setArgumentTable:rat atStages:MTLRenderStageFragment];
  [re setViewport:(MTLViewport){0, 0, 128, 128, 0, 1}];
  [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [re endEncoding];
}

// One case: `its` iterations (K0: up to MAX_IT; the others CAP_IT or 2.5 s), in batches of BATCH.
static void run_case(const char *kind, int k, int dir, int vis, uint32_t its) {
  if (g_ncase >= NCASE || g_watchdog) return;
  const int ci = g_ncase++;
  Case *c = &g_case[ci];
  *c = (Case){.kind = kind, .k = k, .dir = dir, .vis = vis};
  const uint32_t slot = (uint32_t)ci * CW, flag0 = (uint32_t)ci * FLW;
  id<MTL4ArgumentTable> at1 = table(), at2 = table(), rat = table();
  const double w0 = now_s();
  double gpu_us = 0;
  uint32_t done = 0;
  while (done < its && !g_watchdog) {
    if (k != 0 && done > 0 && now_s() - w0 > 2.5) break;
    const uint32_t n = its - done < BATCH ? its - done : BATCH;
    id<MTL4CommandBuffer> cb = NULL;
    id<MTL4ComputeCommandEncoder> e = NULL;
    if (k == 0) {   // K0: one compute encoder, timestamps around it
      cb = cb_begin();
      ts_enc(cb, at1, 0);
      e = [cb computeCommandEncoder];
      [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
    }
    if (k == 3) {   // KR: one command buffer per batch, timestamps around it
      cb = cb_begin();
      ts_enc(cb, at1, 0);
    }
    for (uint32_t b = 0; b < n; b++) {
      const uint32_t it = done + b;
      uint32_t wv, rv, tile;
      uint64_t wo, ro;
      views(dir, it, &wv, &wo, &rv, &ro, &tile);
      const uint32_t prev = g_last[tile], seed = ++g_seed;
      const uint32_t wseed = (int)it == g_seed_fault_at ? seed ^ 0x5A5A5A5Au : seed;
      if (k == 0) {
        d_ck(e, at1, rv, ro, prev, 0, slot + 3, it, 0xFFFFFFFFu);
        enc_bar(e, vis == V_NOBAR ? V_NOBAR : V_NONE);
        d_wr(e, at1, wv, wo, wseed);
        enc_bar(e, vis);
        d_ck(e, at1, rv, ro, seed, prev, slot, it, flag0);
        enc_bar(e, vis == V_NOBAR ? V_NOBAR : V_NONE);
      } else if (k == 1) {   // K1: prime + write in one commit, the check in the next (queue barrier)
        id<MTL4CommandBuffer> c1 = cb_begin();
        id<MTL4ComputeCommandEncoder> e1 = [c1 computeCommandEncoder];
        [e1 barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
        d_ck(e1, at1, rv, ro, prev, 0, slot + 3, it, 0xFFFFFFFFu);
        enc_bar(e1, V_NONE);
        d_wr(e1, at1, wv, wo, wseed);
        [e1 endEncoding];
        commit(g_q1, c1);
        id<MTL4CommandBuffer> c2 = cb_begin();
        id<MTL4ComputeCommandEncoder> e2 = [c2 computeCommandEncoder];
        [e2 barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:vis_of(vis)];
        d_ck(e2, at2, rv, ro, seed, prev, slot, it, flag0);
        [e2 endEncoding];
        commit(g_q1, c2);
      } else if (k == 2) {   // K2: q2 primes, q1 writes (its own barrier + nop carries the visibility), q2 checks
        id<MTL4CommandBuffer> cp = cb_begin();
        id<MTL4ComputeCommandEncoder> ep = [cp computeCommandEncoder];
        [ep barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
        d_ck(ep, at2, rv, ro, prev, 0, slot + 3, it, 0xFFFFFFFFu);
        [ep endEncoding];
        commit(g_q2, cp);
        const uint64_t v1 = ++g_evv;
        [g_q2 signalEvent:g_ev value:v1];
        [g_q1 waitForEvent:g_ev value:v1];
        id<MTL4CommandBuffer> cw = cb_begin();
        id<MTL4ComputeCommandEncoder> ew = [cw computeCommandEncoder];
        [ew barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
        d_wr(ew, at1, wv, wo, wseed);
        if (vis != V_NONE) { enc_bar(ew, vis); d_nop(ew, at1); }
        [ew endEncoding];
        commit(g_q1, cw);
        const uint64_t v2 = ++g_evv;
        [g_q1 signalEvent:g_ev value:v2];
        [g_q2 waitForEvent:g_ev value:v2];
        id<MTL4CommandBuffer> cc = cb_begin();
        id<MTL4ComputeCommandEncoder> ec = [cc computeCommandEncoder];
        [ec barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:vis_of(vis)];
        d_ck(ec, at2, rv, ro, seed, prev, slot, it, flag0);
        [ec endEncoding];
        commit(g_q2, cc);
      } else {   // KR: prime (compute) -> fragment write -> compute check after a Fragment->Dispatch queue barrier
        id<MTL4ComputeCommandEncoder> ep = [cb computeCommandEncoder];
        [ep barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
        d_ck(ep, at1, rv, ro, prev, 0, slot + 3, it, 0xFFFFFFFFu);
        [ep endEncoding];
        render_write(cb, rat, wv, wo, wseed, 0, 0xFFFFFFFFu, MTLLoadActionDontCare);
        id<MTL4ComputeCommandEncoder> ec = [cb computeCommandEncoder];
        [ec barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageDispatch visibilityOptions:vis_of(vis)];
        d_ck(ec, at2, rv, ro, seed, prev, slot, it, flag0);
        [ec endEncoding];
      }
      g_last[tile] = wseed;
    }
    if (k == 0) { [e endEncoding]; ts_enc(cb, at1, 1); commit(g_q1, cb); }
    if (k == 3) { ts_enc(cb, at1, 1); commit(g_q1, cb); }
    if (!drain(kind)) break;
    if (k == 0 || k == 3) { const double us = ts_us(0, 1); if (us > 0) gpu_us += us; }
    done += n;
  }
  c->its = done;
  c->us_wall = done ? (now_s() - w0) * 1e6 / done : 0;
  c->us_iter = done && gpu_us > 0 ? gpu_us / done : -1;
  const uint32_t *cn = (const uint32_t *)g_cnt.contents + slot;
  c->bad = cn[0]; c->stale = cn[1]; c->zero = cn[2]; c->other = cn[0] - cn[1] - cn[2]; c->prime = cn[3];
  const uint32_t *fl = (const uint32_t *)g_flags.contents + flag0;
  for (uint32_t w = 0; w < FLW; w++) c->bad_its += (uint32_t)__builtin_popcount(fl[w]);
}
static void print_case(const Case *c) {
  printf("  %-26s %s  %-10s: %5u iterations: %u bad (stale %u, zero %u, other %u words) in %u iterations, prime %u: coherent %s;",
         c->kind, c->dir ? "dense->window" : "window->dense", vis_name(c->vis), c->its, c->bad, c->stale, c->zero, c->other, c->bad_its, c->prime,
         c->bad || c->prime ? "NO" : "yes");
  if (c->us_iter > 0) printf(" GPU %.2f us/iteration;", c->us_iter);
  printf(" wall %.1f us/iteration\n", c->us_wall);
}

// Per variant the GPU time (us) of one command buffer of OPS ops (min of 3)
static double gt2(int render, int exports, int written, MTL4VisibilityOptions op_exp_vis, int check) {
  id<MTL4ArgumentTable> at = table(), rat = table();
  double best = -1;
  for (int rep = 0; rep < 3 && !g_watchdog; rep++) {
    memset(g_mask.contents, 0, g_mask.length);
    memset(g_stage.contents, 0, g_stage.length);
    uint32_t seed_of[NC] = {0};
    id<MTL4CommandBuffer> cb = cb_begin();
    ts_enc(cb, at, 2);
    id<MTL4ComputeCommandEncoder> e = NULL;
    if (!render) { e = [cb computeCommandEncoder]; [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone]; }
    for (uint32_t op = 0; op < OPS; op++) {
      const uint32_t cand = op % NC, seed = ++g_seed;
      const uint32_t wpage = written ? CAND0 + cand : SCRATCH;
      const uint32_t bit = written ? cand : 0xFFFFFFFFu;
      if (written) seed_of[cand] = seed;
      if (!render) {
        if (op) [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [at setAddress:par(seed, 0, 0, T_WIN, op, bit, (uint64_t)wpage * PG) atIndex:1];
        [e setComputePipelineState:g_opk];
        [e setArgumentTable:at];
        [e dispatchThreadgroups:MTLSizeMake(WORDS / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        if (exports) {
          [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:op_exp_vis];
          [at setAddress:par(0, 0, 0, T_WIN, op, 0, (uint64_t)CAND0 * PG) atIndex:1];
          [e setComputePipelineState:g_expk];
          [e setArgumentTable:at];
          [e dispatchThreadgroups:MTLSizeMake(NC, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
      } else if (!exports) {
        // one render pass for every op (opened at op 0, closed after the last): no split
        if (op == 0) {
          MTL4RenderPassDescriptor *rp = [MTL4RenderPassDescriptor new];
          rp.colorAttachments[0].texture = g_color;
          rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
          rp.colorAttachments[0].storeAction = MTLStoreActionStore;
          rp.depthAttachment.texture = g_depth;
          rp.depthAttachment.loadAction = MTLLoadActionLoad;
          rp.depthAttachment.storeAction = MTLStoreActionStore;
          id<MTL4RenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:g_rp];
          [re setViewport:(MTLViewport){0, 0, 128, 128, 0, 1}];
          for (uint32_t o = 0; o < OPS; o++) {
            const uint32_t cd = o % NC, sd = o ? ++g_seed : seed;
            [rat setAddress:par(sd, 0, 0, T_WIN, o, written ? cd : 0xFFFFFFFFu, (uint64_t)(written ? CAND0 + cd : SCRATCH) * PG) atIndex:1];
            [re setArgumentTable:rat atStages:MTLRenderStageFragment];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
          }
          [re endEncoding];
        }
      } else {
        // the split: each op's render pass ends, the export runs, the next op opens a new pass (Load/Store)
        render_write(cb, rat, T_WIN, (uint64_t)wpage * PG, seed, op, bit, MTLLoadActionLoad);
        id<MTL4ComputeCommandEncoder> ex = [cb computeCommandEncoder];
        [ex barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageDispatch visibilityOptions:op_exp_vis];
        [at setAddress:par(0, 0, 0, T_WIN, op, 0, (uint64_t)CAND0 * PG) atIndex:1];
        [ex setComputePipelineState:g_expk];
        [ex setArgumentTable:at];
        [ex dispatchThreadgroups:MTLSizeMake(NC, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [ex endEncoding];
      }
    }
    if (e) [e endEncoding];
    ts_enc(cb, at, 3);
    commit(g_q1, cb);
    if (!drain("G-T2")) return -1;
    const double us = ts_us(2, 3);
    if (us > 0 && (best < 0 || us < best)) best = us;
    if (check && exports && written) {   // every candidate's lane image holds its last op's bytes
      uint32_t badp = 0;
      for (uint32_t c = 0; c < NC; c++) {
        const uint32_t *s = (const uint32_t *)g_stage.contents + (size_t)c * WORDS;
        for (uint32_t i = 0; i < WORDS; i += 97) if (s[i] != pat(seed_of[c], i)) { badp++; break; }
      }
      if (badp) printf("  G-T2 %s exports: %u of %u lane images not their last op's bytes\n", render ? "render" : "compute", badp, NC);
      check = 0;
    }
  }
  return best;
}

// setup
static id<MTLHeap> make_heap(id<MTLBuffer> __strong *dense) {
  MTLHeapDescriptor *d = [MTLHeapDescriptor new];
  d.type = MTLHeapTypePlacement;
  d.storageMode = MTLStorageModeShared;
  d.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  d.size = (NSUInteger)NP * PG;
  d.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
  id<MTLHeap> h = [g_dev newHeapWithDescriptor:d];
  *dense = h ? [h newBufferWithLength:(NSUInteger)NP * PG options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked offset:0] : nil;
  return h;
}
static void fill_tile(id<MTLBuffer> dense, uint32_t tile, uint32_t seed) {
  uint32_t *p = (uint32_t *)dense.contents + (size_t)tile * WORDS;
  for (uint32_t i = 0; i < WORDS; i++) p[i] = pat(seed, i);
}
static uint32_t tile_bad(id<MTLBuffer> dense, uint32_t tile, uint32_t seed, uint32_t *zeros) {
  const uint32_t *p = (const uint32_t *)dense.contents + (size_t)tile * WORDS;
  uint32_t bad = 0, z = 0;
  for (uint32_t i = 0; i < WORDS; i++) if (p[i] != pat(seed, i)) { bad++; z += p[i] == 0; }
  if (zeros) *zeros = z;
  return bad;
}

// Extents C (never window-mapped, resident) and B (never window-mapped, never resident): a GPU read of CPU bytes and a GPU write read back by the
// CPU, through the table. ext 0 = C, 1 = B.
static void residency(int from, int to, uint32_t sslot) {
  for (int ext = from; ext < to && !g_watchdog; ext++) {
    id<MTLBuffer> dn = ext ? g_denseB : g_denseC;
    const uint32_t view = ext ? T_DENSE_B : T_DENSE_C, s0 = ++g_seed, s1 = ++g_seed;
    fill_tile(dn, 0, s0);
    memset((uint32_t *)dn.contents + WORDS, 0, PG);
    ((uint32_t *)g_cnt.contents)[sslot] = ((uint32_t *)g_cnt.contents)[sslot + 1] = ((uint32_t *)g_cnt.contents)[sslot + 2] = 0;
    const uint64_t e0 = atomic_load(&g_err);
    id<MTL4ArgumentTable> at = table();
    id<MTL4CommandBuffer> cb = cb_begin();
    id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
    d_ck(e, at, view, 0, s0, 0, sslot, 0, 0xFFFFFFFFu);
    d_wr(e, at, view, PG, s1);
    [e endEncoding];
    commit(g_q1, cb);
    drain(ext ? "extent B" : "extent C");
    const uint32_t rd_bad = ((const uint32_t *)g_cnt.contents)[sslot], rd_zero = ((const uint32_t *)g_cnt.contents)[sslot + 2];
    uint32_t wz = 0;
    const uint32_t wr_bad = tile_bad(dn, 1, s1, &wz);
    printf("G-T1 residency, extent %c (never window-mapped, %s): GPU read of CPU bytes through the table: %u words wrong (%u zero); "
           "a GPU write read by the CPU: %u words wrong (%u zero); GPU errors %llu\n",
           ext ? 'B' : 'C', ext ? "never in a residency set" : "in the residency set", rd_bad, rd_zero, wr_bad, wz,
           (unsigned long long)(atomic_load(&g_err) - e0));
  }
}

int main(int argc, char **argv) {
  @autoreleasepool {
    int neg = 0, nonres = 1, only_nonres = 0;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--neg")) neg = 1;
      else if (!strcmp(argv[i], "--no-nonresident")) nonres = 0;
      else if (!strcmp(argv[i], "--only-nonresident")) only_nonres = 1;
      else if (!strcmp(argv[i], "--emit-msl") && i + 1 < argc)
        return [msl() writeToFile:[NSString stringWithUTF8String:argv[i + 1]] atomically:YES encoding:NSUTF8StringEncoding error:nil] ? 0 : 3;
      else { fprintf(stderr, "usage: test_gt1_alias [--neg] [--no-nonresident | --only-nonresident] [--emit-msl F]\n"); return 2; }
    }
    const char *lease = getenv("XN_GPU_LEASE_HELD");
    if (!lease || strcmp(lease, "1")) { fprintf(stderr, "test_gt1_alias: refusing to open Metal without the GPU lease (XN_GPU_LEASE_HELD=1)\n"); return 2; }
    g_dev = MTLCreateSystemDefaultDevice();
    if (!g_dev || ![g_dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "no Metal 4 device\n"); return 2; }
    NSError *err = nil;
    MTLCompileOptions *co = [MTLCompileOptions new];
    co.languageVersion = MTLLanguageVersion4_0;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:msl() options:co error:&err];
    if (!lib) { fprintf(stderr, "compile: %s\n", err.localizedDescription.UTF8String); return 3; }
    id<MTLComputePipelineState> __strong *ps[] = {&g_wr, &g_ck, &g_nop, &g_opk, &g_expk};
    NSString *pn[] = {@"wr", @"ck", @"nop", @"opk", @"expk"};
    for (int i = 0; i < 5; i++) {
      *ps[i] = [g_dev newComputePipelineStateWithFunction:[lib newFunctionWithName:pn[i]] error:&err];
      if (!*ps[i]) { fprintf(stderr, "pso %s: %s\n", pn[i].UTF8String, err.localizedDescription.UTF8String); return 3; }
    }
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [lib newFunctionWithName:@"fs_v"];
    rd.fragmentFunction = [lib newFunctionWithName:@"fs_w"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    g_rp = [g_dev newRenderPipelineStateWithDescriptor:rd error:&err];
    if (!g_rp) { fprintf(stderr, "render pso: %s\n", err.localizedDescription.UTF8String); return 3; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:RTW height:RTH mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    g_color = [g_dev newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float;
    g_depth = [g_dev newTextureWithDescriptor:td];
    // extents A (window-mapped), B (never mapped, never resident), C (never mapped, resident); the window over A
    g_heapA = make_heap(&g_denseA);
    g_heapB = make_heap(&g_denseB);
    g_heapC = make_heap(&g_denseC);
    g_win = [g_dev newBufferWithLength:(NSUInteger)NP * PG options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked
                placementSparsePageSize:MTLSparsePageSize64];
    if (!g_heapA || !g_heapB || !g_heapC || !g_denseA || !g_denseB || !g_denseC || !g_win || !g_color || !g_depth) {
      fprintf(stderr, "setup: heap, dense, window or attachment allocation failed\n");
      return 3;
    }
    const MTLResourceOptions sh = MTLResourceStorageModeShared;
    g_tab = [g_dev newBufferWithLength:NTAB * 8 options:sh];
    g_par = [g_dev newBufferWithLength:NPARAM * sizeof(P) options:sh];
    g_cnt = [g_dev newBufferWithLength:NCASE * CW * 4 + 64 options:sh];
    g_flags = [g_dev newBufferWithLength:NCASE * FLW * 4 options:sh];
    g_stage = [g_dev newBufferWithLength:(NSUInteger)NC * PG options:sh];
    g_mask = [g_dev newBufferWithLength:OPS * 4 options:sh];
    uint64_t *tab = g_tab.contents;
    tab[T_DENSE_A] = g_denseA.gpuAddress; tab[T_WIN] = g_win.gpuAddress; tab[T_DENSE_B] = g_denseB.gpuAddress;
    tab[T_DENSE_C] = g_denseC.gpuAddress; tab[T_STAGE] = g_stage.gpuAddress; tab[T_MASK] = g_mask.gpuAddress;
    MTL4CounterHeapDescriptor *chd = [MTL4CounterHeapDescriptor new];
    chd.type = MTL4CounterHeapTypeTimestamp;
    chd.count = NTS;
    g_ts = [g_dev newCounterHeapWithDescriptor:chd error:&err];
    if (!g_ts) { fprintf(stderr, "counter heap: %s\n", err.localizedDescription.UTF8String); return 3; }
    g_tsfreq = (double)[g_dev queryTimestampFrequency];
    g_rs = [g_dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
    if (!g_rs) { fprintf(stderr, "residency set: %s\n", err.localizedDescription.UTF8String); return 3; }
    // B's heap and its dense buffer are left out on purpose
    for (id<MTLAllocation> a in @[ g_heapA, g_heapC, g_win, g_tab, g_par, g_cnt, g_flags, g_stage, g_mask, g_color, g_depth ]) [g_rs addAllocation:a];
    [g_rs commit];
    [g_rs requestResidency];
    g_q1 = [g_dev newMTL4CommandQueue];
    g_q2 = [g_dev newMTL4CommandQueue];
    [g_q1 addResidencySet:g_rs];
    [g_q2 addResidencySet:g_rs];
    g_ev = [g_dev newSharedEvent];
    g_cev[0] = [g_dev newSharedEvent];
    g_cev[1] = [g_dev newSharedEvent];
    for (int i = 0; i < NALLOC; i++) g_al[i] = [g_dev newCommandAllocator];
    // map window page w -> tile perm(w), then verify: the CPU's bytes through the window, a GPU write back
    for (uint32_t t = 0; t < NP; t++) { g_last[t] = ++g_seed; fill_tile(g_denseA, t, g_last[t]); }
    MTL4UpdateSparseBufferMappingOperation ops[NP];
    for (uint32_t w = 0; w < NP; w++) ops[w] = (MTL4UpdateSparseBufferMappingOperation){MTLSparseTextureMappingModeMap, NSMakeRange(w, 1), perm(w)};
    [g_q1 updateBufferMappings:g_win heap:g_heapA operations:ops count:NP];
    const uint32_t sslot = (NCASE - 1) * CW;
    {
      id<MTL4ArgumentTable> at = table();
      id<MTL4CommandBuffer> cb = cb_begin();
      id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
      [e barrierAfterQueueStages:MTLStageResourceState | kAll beforeStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
      for (uint32_t w = 0; w < NP; w++) d_ck(e, at, T_WIN, (uint64_t)w * PG, g_last[perm(w)], 0, sslot, 0, 0xFFFFFFFFu);
      enc_bar(e, V_ALIAS);
      g_last[perm(0)] = ++g_seed;
      d_wr(e, at, T_WIN, 0, g_last[perm(0)]);
      [e endEncoding];
      commit(g_q1, cb);
      if (!drain("setup")) return 3;
    }
    const uint32_t map_bad = ((const uint32_t *)g_cnt.contents)[sslot];
    uint32_t z = 0;
    const uint32_t back_bad = tile_bad(g_denseA, perm(0), g_last[perm(0)], &z);
    printf("G-T1 setup: %u window pages mapped onto a %u-tile placement heap (page w -> tile (7w+3) mod 32); CPU bytes read through the "
           "window: %u words wrong; a GPU write through the window read by the CPU: %u words wrong; GPU errors %llu\n",
           NP, NP, map_bad, back_bad, (unsigned long long)atomic_load(&g_err));
    if (map_bad || back_bad || atomic_load(&g_err)) { fprintf(stderr, "setup: the mapping does not hold\n"); return 3; }
    cnt_zero();
    if (only_nonres) {   // extent B alone (the lead runs it as its own lease: a fault must not take the other cases with it)
      residency(1, 2, sslot);
      if (g_ev.signaledValue < g_evv) g_ev.signaledValue = g_evv;
      drain("exit");
      printf("G-T1 non-resident probe: %s (watchdog %d, GPU errors %llu: reported, not judged)\n", g_watchdog ? "INVALID" : "ran", g_watchdog,
             (unsigned long long)atomic_load(&g_err));
      return g_watchdog ? 1 : 0;
    }

    // the checker: one seeded wrong write must be found (in --neg alone)
    g_seed_fault_at = 7;
    run_case("checker (seeded fault)", 0, 0, V_ALIAS, 64);
    g_seed_fault_at = -1;
    const Case *ck = &g_case[0];
    const int caught = !g_watchdog && ck->its == 64 && ck->bad_its == 1 && ck->bad >= WORDS - 64;
    printf("G-T1 checker: the seeded wrong write at iteration 7 %s (%u iterations flagged, %u words)\n", caught ? "found" : "NOT found", ck->bad_its, ck->bad);
    if (neg) {
      printf("G-T1 --neg: %s\n", caught ? "caught (the seeded wrong write was detected)" : "MISSED");
      drain("exit");
      return caught ? 1 : 0;
    }

    // G-T1 under the CPU writer
    pthread_t cpu;
    pthread_create(&cpu, NULL, cpu_writer, NULL);
    const char *kn[] = {"K0 one compute encoder", "K1 two commits, one queue", "K2 two queues + event", "KR fragment writer"};
    for (int dir = 0; dir < 2; dir++) run_case(kn[0], 0, dir, V_NOBAR, MAX_IT);
    for (int k = 0; k < 4; k++)
      for (int dir = 0; dir < 2; dir++)
        for (int v = V_NONE; v <= V_ALIAS; v++) run_case(kn[k], k, dir, v, k == 0 ? MAX_IT : CAP_IT);
    atomic_store(&g_cpu_stop, 1);
    pthread_join(cpu, NULL);
    const uint32_t gen = atomic_load(&g_cpu_gen);
    uint32_t cpu_bad = 0;
    for (uint32_t w = CPU_P0; w < NP; w++) cpu_bad += tile_bad(g_denseA, perm(w), 0x80000000u | gen, NULL);
    // the GPU reads a CPU-written tile through the window
    {
      id<MTL4ArgumentTable> at = table();
      id<MTL4CommandBuffer> cb = cb_begin();
      id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
      [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
      ((uint32_t *)g_cnt.contents)[sslot] = 0;
      d_ck(e, at, T_WIN, (uint64_t)CPU_P0 * PG, 0x80000000u | gen, 0, sslot, 0, 0xFFFFFFFFu);
      [e endEncoding];
      commit(g_q1, cb);
      drain("cpu tile");
    }
    const uint32_t cpu_gpu_bad = ((const uint32_t *)g_cnt.contents)[sslot];
    const uint64_t err_g1 = atomic_load(&g_err);

    printf("G-T1 (dense/window alias, %d cases; the CPU writer ran %u passes over %u other tiles of the extent):\n", g_ncase - 1, gen, NP - CPU_P0);
    for (int i = 1; i < g_ncase; i++) print_case(&g_case[i]);
    printf("  CPU writer: its tiles after the run: %u words wrong; the GPU reading one through the window: %u words wrong\n", cpu_bad, cpu_gpu_bad);
    // the answers per kind and direction
    // Planned: K0 race control x 2 directions, then 4 kinds x 2 directions x 3 options = 26 cases. Every one must have
    // run (K0 all MAX_IT iterations, the others at least one batch) with its GPU time measured where it is timed.
    enum { PLANNED = 2 + 4 * 2 * 3 };
    int n_of[4] = {0}, bad_of[4] = {0};   // index vis + 1
    for (int i = 1; i < g_ncase; i++) {
      const Case *c = &g_case[i];
      const int short_run = c->k == 0 ? c->its != MAX_IT : c->its == 0;
      const int untimed = (c->k == 0 || c->k == 3) && !(c->us_iter > 0);
      if (short_run || untimed) {
        char why[160];
        snprintf(why, sizeof why, "case %s %s %s: %u iterations%s", c->kind, c->dir ? "dense->window" : "window->dense", vis_name(c->vis),
                 c->its, untimed ? ", GPU time not measured" : "");
        invalid(why);
        continue;   // not counted as data
      }
      n_of[c->vis + 1]++;
      bad_of[c->vis + 1] += c->bad || c->prime;
    }
    if (g_ncase - 1 != PLANNED) { char why[96]; snprintf(why, sizeof why, "%d of %d planned cases ran", g_ncase - 1, PLANNED); invalid(why); }
    if (gen == 0) invalid("the CPU writer completed no pass");
    char ans[4][64];
    for (int v = 0; v < 4; v++) {
      if (!n_of[v]) snprintf(ans[v], sizeof ans[v], "no data (0 cases)");
      else snprintf(ans[v], sizeof ans[v], "%s (%d of %d cases incoherent)", bad_of[v] ? "INCOHERENT" : "coherent", bad_of[v], n_of[v]);
    }
    printf("G-T1 answer: Device|ResourceAlias: %s; Device alone: %s; negative control (execution barrier, no visibility): %s; "
           "race control (no barrier): %s\n", ans[V_ALIAS + 1], ans[V_DEV + 1], ans[V_NONE + 1], ans[V_NOBAR + 1]);
    if (n_of[V_NONE + 1] && !bad_of[V_NONE + 1])
      printf("G-T1 note: the negative control is coherent, so this probe does not show that a visibility barrier is required\n");

    // barrier unit cost: M dispatches (one page each) with each barrier between them, one encoder (min of 3)
    {
      id<MTL4ArgumentTable> at = table();
      enum { M = 1000 };
      double base = -1, cost[4] = {-1, -1, -1, -1};
      for (int v = V_NOBAR; v <= V_ALIAS && !g_watchdog; v++) {
        double best = -1;
        for (int rep = 0; rep < 3; rep++) {
          id<MTL4CommandBuffer> cb = cb_begin();
          ts_enc(cb, at, 4);
          id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
          [e barrierAfterQueueStages:kAll beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionNone];
          for (int m = 0; m < M; m++) {
            d_wr(e, at, T_DENSE_A, (uint64_t)perm(4 + (m & 1)) * PG, 0x7000u + (uint32_t)m);
            if (m + 1 < M) enc_bar(e, v);
          }
          [e endEncoding];
          ts_enc(cb, at, 5);
          commit(g_q1, cb);
          if (!drain("barrier cost")) break;
          const double us = ts_us(4, 5);
          if (us > 0 && (best < 0 || us < best)) best = us;
        }
        if (v == V_NOBAR) base = best;
        else cost[v] = best;
      }
      printf("G-T1 barrier unit cost (%d one-page dispatches in one encoder, Relaxed timestamps, min of 3): no barrier %.1f us",
             M, base);
      for (int v = V_NONE; v <= V_ALIAS; v++)
        printf("; %s %.1f us (%+.2f us per barrier)", vis_name(v), cost[v], base > 0 && cost[v] > 0 ? (cost[v] - base) / (M - 1) : 0.0);
      printf("\n");
      if (!(base > 0)) invalid("barrier unit cost: the no-barrier baseline was not measured");
      for (int v = V_NONE; v <= V_ALIAS; v++)
        if (!(cost[v] > 0)) { char why[96]; snprintf(why, sizeof why, "barrier unit cost: %s not measured", vis_name(v)); invalid(why); }
    }

    // G-T2
    {
      const MTL4VisibilityOptions va = MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias;
      const double c0 = gt2(0, 0, 0, va, 0), c0e = gt2(0, 1, 0, va, 0), c1 = gt2(0, 0, 1, va, 0), c1e = gt2(0, 1, 1, va, 1);
      const double c1d = gt2(0, 1, 1, MTL4VisibilityOptionDevice, 0);
      const double r0 = gt2(1, 0, 0, va, 0), r0e = gt2(1, 1, 0, va, 0), r1 = gt2(1, 0, 1, va, 0), r1e = gt2(1, 1, 1, va, 1);
      const double per = 1.0 / OPS;
      printf("G-T2 conditional export (%d ops per command buffer, a %d-page candidate superset per op, Relaxed timestamps, min of 3):\n", OPS, NC);
      printf("  compute ops, no page written (dispatch + barrier only): %.1f -> %.1f us: %+.2f us per op\n", c0, c0e, (c0e - c0) * per);
      printf("  compute ops, one page written (a 64 KiB export): %.1f -> %.1f us: %+.2f us per op (Device only for op->export: %+.2f us per op)\n",
             c1, c1e, (c1e - c1) * per, (c1d - c1) * per);
      printf("  render ops (one pass) vs a pass split per op (%dx%d RGBA16F + D32F, Load/Store), no page written: %.1f -> %.1f us: %+.2f us per op\n",
             RTW, RTH, r0, r0e, (r0e - r0) * per);
      printf("  render ops, one page written: %.1f -> %.1f us: %+.2f us per op\n", r1, r1e, (r1e - r1) * per);
      printf("  per 1000 exporting ops: compute %.2f ms, render-pass split %.2f ms\n", (c1e - c1) * per, (r1e - r1) * per);
      const double all[] = {c0, c0e, c1, c1e, c1d, r0, r0e, r1, r1e};
      for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
        if (!(all[i] > 0)) { char why[64]; snprintf(why, sizeof why, "G-T2 variant %u of 9 not measured", i + 1); invalid(why); }
    }

    // residency: C (resident, never window-mapped), then B (never resident) last
    const uint64_t err_before_res = atomic_load(&g_err);
    residency(0, nonres ? 2 : 1, sslot);

    // exit: every commit complete and no queue blocked on the event
    if (g_ev.signaledValue < g_evv) g_ev.signaledValue = g_evv;
    drain("exit");
    const int valid = caught && !g_watchdog && !g_invalid && err_g1 == 0 && err_before_res == 0 && !cpu_bad;
    printf("G-T1/G-T2 probe: %s (checker %s, watchdog %d, %d invalid items, GPU errors before the residency cases %llu, CPU writer %u words wrong)\n",
           valid ? "ran" : "INVALID", caught ? "caught" : "missed", g_watchdog, g_invalid, (unsigned long long)err_before_res, cpu_bad);
    return valid ? 0 : 1;
  }
}
