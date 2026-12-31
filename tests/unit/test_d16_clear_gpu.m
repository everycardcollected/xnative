// What a clear leaves in a depth target, through the executor, on the real GPU.
//
// test_d16_clear_gpu 0 = all right, 1 = wrong values. Needs XN_GPU_LEASE_HELD=1 (xn_lock.py gpu)
//
// 16 bits: the nearest step, as D3D12 asks. 32 bits: the value itself, bit for bit. Four ways lead to Metal's clearDepth:
// words, held back EXEC_OP_CLEAR, joined with what follows
// words, at once the same with EXEC_ORDER_TOTAL
// pass, held back a pass that only clears becomes such a clear
// pass, at once the same with EXEC_ORDER_TOTAL: a real pass
// The sums of the 32-bit results are printed, so that two builds can be compared.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"

enum { SLICES = 256, SIDE = 8, ROW = 256, EACH = ROW * SIDE, PAGES = (SLICES * EACH + MEM_PAGE - 1) / MEM_PAGE };
static Mem *mem; static Exec *ex; static uint64_t io;
static _Atomic uint32_t faults; static char said[256];
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s; engine: %s\n", what, said); if (ex) execDrain(ex); _exit(MEM_LIMIT_BROKEN); }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) { (void)u; if (!atomic_fetch_add(&faults, 1)) snprintf(said, sizeof said, "%s: %s", name ? name : "?", detail ? detail : ""); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }

static const char *const WAY[4] = {"words, held back", "words, at once", "pass, held back", "pass, at once"};
typedef struct { uint32_t fmt; ExecHandle h; const char *name; } Target;
static ExecOp op[2 * SLICES]; static ExecClear clr[SLICES]; static ExecPass pass[SLICES]; static ExecCopy cp[SLICES];
static uint32_t want_words(uint32_t fmt, float v) {
  uint32_t b;
  if (fmt != 250) { memcpy(&b, &v, 4); return b; }
  const double x = v < 0 ? 0 : v > 1 ? 1 : v;   // a float times 65535 is exact in a double
  uint32_t k = (uint32_t)(x * 65535.0);
  if (x * 65535.0 - k >= 0.5) k++;
  return k;
}
typedef struct { uint32_t n, bad, uneven; int lo, hi; float first; uint32_t got, want; uint64_t sum; } Res;
// Clears slice i to v[i] and compares every texel. Before that, another value goes in, so that a clear that never came shows.
static void batch(const Target *t, int way, const float *v, uint32_t n, Res *res) {
  for (int turn = 0; turn < 2; turn++) {
    memset(op, 0, sizeof op); memset(clr, 0, sizeof clr); memset(pass, 0, sizeof pass); memset(cp, 0, sizeof cp);
    for (uint32_t i = 0; i < n; i++) {
      const float x = turn ? v[i] : v[i] < 0.5f ? 1 : 0;
      if (way < 2) {
        clr[i] = (ExecClear){.texture = t->h, .slice = (uint16_t)i, .plane = t->fmt == 260 ? 1 : 0, .words = {want_words(t->fmt, x)}};
        op[i] = (ExecOp){EXEC_OP_CLEAR, i};
      } else {
        pass[i] = (ExecPass){.width = SIDE, .height = SIDE, .layers = 1};
        pass[i].depth = (ExecTarget){.texture = t->h, .slice = (uint16_t)i, .load = EXEC_CLEAR, .clear = {x}};
        if (t->fmt == 260) pass[i].stencil = (ExecTarget){.texture = t->h, .slice = (uint16_t)i, .load = EXEC_CLEAR, .clear = {7}};
        op[i] = (ExecOp){EXEC_OP_PASS, i};
      }
      cp[i] = (ExecCopy){.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = t->h, .from_slice = (uint16_t)i, .plane = t->fmt == 260 ? 1 : 0, .to_va = io + (uint64_t)i * EACH, .bytes = EACH, .row_bytes = ROW, .size = {SIDE, SIDE, 1}};
      op[n + i] = (ExecOp){EXEC_OP_COPY, i};
    }
    ExecStream s = {.version = EXEC_VERSION, .flags = way & 1 ? EXEC_ORDER_TOTAL : 0, .ops = op, .nops = 2 * n, .clears = clr, .nclears = n, .passes = pass, .npasses = n, .copies = cp, .ncopies = n};
    memLimitCheck();
    if (!execSubmit(ex, 0, &s)) stop("a submit was refused");
    execDrain(ex);
    if (atomic_load(&faults)) stop("the engine reports a fault");
  }
  uint64_t bad = 0;
  const uint8_t *p = memHostBegin(mem, io, (uint64_t)n * EACH, MEM_R, &bad);
  if (!p) stop("the guest's memory cannot be read");
  const uint32_t size = t->fmt == 250 ? 2 : 4;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t got = 0; const uint32_t want = want_words(t->fmt, v[i]);
    int even = 1;
    memcpy(&got, p + (uint64_t)i * EACH, size);
    for (uint32_t y = 0; y < SIDE; y++) for (uint32_t x = 0; x < SIDE; x++) even &= !memcmp(p + (uint64_t)i * EACH + y * ROW + x * size, &got, size);
    res->uneven += !even; res->n++; res->sum = (res->sum ^ got) * 1099511628211ull;
    if (got == want) continue;
    if (!res->bad++) { res->first = v[i]; res->got = got; res->want = want; }
    if ((int)(got - want) < res->lo) res->lo = (int)(got - want);
    if ((int)(got - want) > res->hi) res->hi = (int)(got - want);
  }
  memHostEnd(mem, io, (uint64_t)n * EACH);
}
static uint64_t seed = 1;
static uint32_t rnd(void) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 32); }
static uint32_t values(int set, uint32_t fmt, float *v) {   // returns how many
  uint32_t n = 0;
  if (set == 0) for (uint32_t k = 0; k < 65536; k++) v[n++] = (float)(k / 65535.0);
  if (set == 1) for (uint32_t k = 0; k < 65535; k++) { const float h = (float)((k + 0.5) / 65535.0); v[n++] = nextafterf(h, 0); v[n++] = h; v[n++] = nextafterf(h, 1); }
  if (set == 2) for (uint32_t k = 0; k < 65536; k++) v[n++] = (float)((rnd() >> 8) / 16777216.0);
  if (set == 3) {
    const float edge[] = {0, 1, 1e-30f, 1e-6f, nextafterf(1, 0), 0.5f, 0.25f};
    for (uint32_t i = 0; i < sizeof edge / 4; i++) v[n++] = edge[i];
    if (fmt == 250) { v[n++] = -1; v[n++] = 1.5f; }   // outside: the nearest end
  }
  return n;
}
static int test_main(void) { @autoreleasepool {
  static const char *const SET[4] = {"every step", "around the middle", "random", "edges"};
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_d16_clear_gpu, through xn_lock.py gpu\n"); return 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = 64, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp mo = {EXEC_OP_MAP, 0}; ExecMap mp = {.va = io, .pages = PAGES};
  ExecStream map = {.version = EXEC_VERSION, .nops = 1, .ops = &mo, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages};
  if (!execSubmit(ex, 0, &map)) stop("the memory was not mapped");
  execDrain(ex);
  Target t[3] = {{250, 0, "D16"}, {252, 0, "D32"}, {260, 0, "D32S8"}};
  static float v[3 * 65536];
  uint32_t wrong = 0;
  for (uint32_t f = 0; f < 3; f++) {
    if (!(t[f].h = execTexture(ex, &(ExecTextureDesc){.format = t[f].fmt, .type = 3, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1, .slices = SLICES, .samples = 1, .usage = 5}))) stop("no texture");
    for (int set = 0; set < 4; set++) {
      seed = 1;
      const uint32_t n = values(set, t[f].fmt, v);
      if (f && set == 1) continue;
      for (int way = 0; way < 4; way++) {
        Res r = {0};
        for (uint32_t i = 0; i < n; i += SLICES) @autoreleasepool { batch(&t[f], way, v + i, n - i < SLICES ? n - i : SLICES, &r); }
        printf("%s %-5s %-17s %-18s %6u values, %u wrong, %u uneven", r.bad || r.uneven ? "WRONG" : "ok   ", t[f].name, WAY[way], SET[set], r.n, r.bad, r.uneven);
        if (r.bad) printf(", by %d to %d, the first %.9g: %x instead of %x", r.lo, r.hi, (double)r.first, r.got, r.want);
        printf(", sum %016llx\n", (unsigned long long)r.sum);
        wrong += r.bad || r.uneven;
      }
    }
  }
  execDrain(ex);
  memLimitReport();
  printf("%s\n", wrong ? "FAILED" : "ALL RIGHT");
  return wrong != 0;
} }
int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  return memLimitRc(test_main());
}
