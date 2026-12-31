// Check the order of imports, fills and view retirement on the GPU.
//   A-RT-FILL     poison convert jobs (kernel XN_RT_CONV_POISON) write P = 0x7FD37FD3 over exactly their ranges (a
//                 0xA5 sentinel around them stays); a job that breaks the 256 B rule is refused (a fault, bytes untouched).
//   A-FILL-ORDER  one convert call [imports of twin T, poison of T's footprint] (the lane order: imports, fill, run):
//                 the twin holds the pre-poison guest image (the fill waited for the imports), guest = P over the
//                 footprint; then the whole-span flush (PX1: texJobsRange(.., to_title = 1), rows None) restores the
//                 guest bytes exactly. Control: [poison, imports] makes the twin read P (the order is observable).
//   A-RT-RETIRE   read-through on: execRtSet of T, then a long async GPU job (poison over 4 MiB x 512), then 200
//                 re-sets of T (each a new view, the old one retiring): views retire while their stamp has not ended
//                 ("retiring" > 0 seen while execEnded < execCommitted), never pool_full; after execDrain and one more
//                 apply nothing is left retiring; after the clear, no page of T has a bit (R4) and the flushed mark is
//                 refused for a cleared id.
// --neg: A-FILL-ORDER encodes the fill before the imports (must fail: "the fill overtook the imports").
// Exit 0 pass, 1 fail, 77 no Metal 4 device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec.h"
#include "mem.h"
#include "tex.h"
#include "tex_rt.h"
#include "xn_rt.h"
#include "xn_rt_exec.h"

int xnReadthroughFlag(void) { return 1; }  // strong: read-through on (xn_rt.o has the weak 0)

static int g_fail, g_neg;
static _Atomic uint32_t g_faults;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  atomic_fetch_add(&g_faults, 1u);
  printf("  fault %s: %s\n", name, detail);
}
static Mem *g_mem;
static Exec *g_ex;
static BOOL map_gpu(uint64_t va, const uint32_t *pages, uint32_t n) {
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = va, .first_page = 0, .pages = n};
  ExecStream s = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = n, .page_list = pages};
  if (!execSubmit(g_ex, 0, &s)) return NO;
  execDrain(g_ex);
  return YES;
}
static BOOL region(uint32_t npages, uint64_t *va, uint32_t *pages) {
  if (memReserve(g_mem, 0, (uint64_t)npages * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, va) != MEM_OK || memPages(g_mem, npages, 1, &pages[0]) != MEM_OK) return NO;
  for (uint32_t i = 1; i < npages; i++) pages[i] = pages[0] + i;
  return memMap(g_mem, *va, pages, npages, MEM_R | MEM_W) == MEM_OK;
}
static void gw(uint64_t va, const void *p, uint64_t n) { uint64_t bad = 0; CHECK(memHostWrite(g_mem, va, p, n, &bad), "host write 0x%llx", (unsigned long long)va); }
static void gr(uint64_t va, void *p, uint64_t n) { uint64_t bad = 0; CHECK(memHostRead(g_mem, va, p, n, &bad), "host read 0x%llx", (unsigned long long)va); }
static uint32_t poison_jobs(const GpuConvertJob *exp, uint32_t n, uint32_t handle, GpuConvertJob *out, uint32_t max) {
  uint64_t va[64], by[64];
  XnRtRange r[64];
  char why[96];
  for (uint32_t k = 0; k < n && k < 64; k++) va[k] = exp[k].va, by[k] = exp[k].bytes;
  uint32_t m = xnRtPoisonRanges(va, by, n < 64 ? n : 64, r, 64, why);
  CHECK(m, "footprint refused: %s", why);
  return xnRtPoisonJobs(r, m, handle, out, max);
}

// ---- A-RT-FILL ----
static void a_rt_fill(uint64_t io) {
  printf("[A-RT-FILL]\n");
  const uint64_t n = 1ull << 20;
  uint8_t *buf = malloc(n);
  memset(buf, 0xa5, n);
  gw(io, buf, n);
  XnRtRange r[2] = {{io + 0x100, io + 0x100 + 0x10000}, {io + 0x40000, io + 0x40100}};
  GpuConvertJob j[3];
  xnRtPoisonJobs(r, 2, 0, j, 2);
  ExecTextureDesc td = {.type = 2, .format = 70, .width = 16, .height = 16, .levels = 1, .slices = 1, .usage = 1};
  ExecHandle h = execTexture(g_ex, &td);  // a live texture for the jobs' handle check
  j[0].texture = j[1].texture = h;
  execConvertSync(g_ex, j, 2);
  gr(io, buf, n);
  uint64_t wrong = 0;
  for (uint64_t b = 0; b < n; b++) {
    const uint64_t a = io + b;
    int in = (a >= r[0].va && a < r[0].end) || (a >= r[1].va && a < r[1].end);
    uint8_t want = in ? (uint8_t)(XN_RT_POISON >> (8 * (a & 3))) : 0xa5;
    wrong += buf[b] != want;
  }
  CHECK(!wrong, "A-RT-FILL: %llu bytes differ from P-in-range / 0xA5-outside", (unsigned long long)wrong);
  uint32_t f0 = atomic_load(&g_faults);
  j[2] = j[1], j[2].va = io + 0x80010, j[2].bytes = 0x100;  // unaligned: refused
  execConvertSync(g_ex, &j[2], 1);
  uint8_t chk[0x120];
  gr(io + 0x80000, chk, sizeof chk);
  uint32_t touched = 0;
  for (uint32_t i = 0; i < sizeof chk; i++) touched += chk[i] != 0xa5;
  CHECK(atomic_load(&g_faults) > f0 && !touched, "A-RT-FILL: unaligned poison job not refused (faults %u -> %u, %u bytes written)", f0,
        atomic_load(&g_faults), touched);
  printf("  P bytes exact over 2 ranges (%llu wrong), unaligned job refused\n", (unsigned long long)wrong);
  execReleaseAfterQueued(g_ex, h);
  free(buf);
}

// ---- A-FILL-ORDER and the PX1 whole-span flush ----
typedef struct { Tex *tex; TexId id; ExecHandle h; TexDesc td; TexLayout tl; uint64_t va; uint8_t *lin, *tiled; } Twin;
static void read_twin(Twin *t, uint8_t *out) {
  uint32_t rg[6] = {0, 0, 0, t->td.width, t->td.height, 1};
  CHECK(execReadTexture(g_ex, t->h, 0, 0, rg, out, (size_t)t->td.width * t->td.height * 4), "execReadTexture");
}
static void a_fill_order(Twin *t) {
  printf("[A-FILL-ORDER]\n");
  GpuConvertJob imp[64], exp[64], all[128];
  uint32_t ni = texJobsRange(t->tex, t->id, t->va, t->va + t->tl.bytes, 0, imp, 64);
  uint32_t ne = texJobsRange(t->tex, t->id, t->va, t->va + t->tl.bytes, 1, exp, 64);
  CHECK(ni && ne && ni <= 64 && ne <= 64, "texJobsRange: %u imports, %u exports", ni, ne);
  uint32_t np = poison_jobs(exp, ne, t->h, all + ni, 64);
  memcpy(all, imp, ni * sizeof *imp);
  if (g_neg) memmove(all, all + ni, np * sizeof *all), memcpy(all + np, imp, ni * sizeof *imp);  // planted: fill first
  const size_t lb = (size_t)t->td.width * t->td.height * 4;
  uint8_t *got = malloc(lb), *g = malloc(t->tl.bytes);
  gw(t->va, t->tiled, t->tl.bytes);
  execConvertSync(g_ex, all, ni + np);  // imports, then the fill: one call, one ticket
  read_twin(t, got);
  CHECK(!memcmp(got, t->lin, lb), "A-FILL-ORDER: the twin does not hold the pre-poison image (the fill overtook the imports)");
  gr(t->va, g, t->tl.bytes);
  uint64_t notp = 0, cov = 0;
  for (uint32_t k = 0; k < np; k++)
    for (uint64_t b = all[ni + k].va; b < all[ni + k].va + all[ni + k].bytes; b++, cov++)
      notp += g[b - t->va] != (uint8_t)(XN_RT_POISON >> (8 * (b & 3)));
  CHECK(!notp && cov, "A-FILL-ORDER: %llu of %llu footprint bytes are not P", (unsigned long long)notp, (unsigned long long)cov);
  execConvertSync(g_ex, exp, ne);  // PX1: the whole span (rows None)
  gr(t->va, g, t->tl.bytes);
  uint64_t diff = 0;
  for (uint32_t k = 0; k < ne; k++)
    for (uint64_t b = exp[k].va; b < exp[k].va + exp[k].bytes; b++) diff += g[b - t->va] != t->tiled[b - t->va];
  CHECK(!diff, "PX1: %llu bytes differ after the whole-span flush", (unsigned long long)diff);
  // control: [poison, imports] imports P (the order is observable by this fixture)
  memmove(all, all + ni, np * sizeof *all), memcpy(all + np, imp, ni * sizeof *imp);
  execConvertSync(g_ex, all, ni + np);
  read_twin(t, got);
  CHECK(memcmp(got, t->lin, lb), "A-FILL-ORDER control: [poison, imports] still gave the image (the fixture cannot see order)");
  gw(t->va, t->tiled, t->tl.bytes);
  execConvertSync(g_ex, imp, ni);  // restore the twin
  printf("  %u import + %u poison jobs: twin = pre-poison image, guest = P (%llu bytes); flush restored (%llu wrong); control differs\n", ni, np,
         (unsigned long long)cov, (unsigned long long)diff);
  free(got), free(g);
}

// ---- A-RT-RETIRE ----
static void live_counts(uint64_t *views, uint64_t *retiring, uint64_t *full) {
  char *s = NULL;
  size_t n = 0;
  FILE *f = open_memstream(&s, &n);
  execRtReport(g_ex, f, "fixture");
  fclose(f);
  const char *l = s ? strstr(s, "[RT-LIVE]") : NULL;
  unsigned long long v = ~0ull, r = ~0ull, rf = ~0ull;
  if (l) {
    const char *a = strstr(l, "pool_full "), *b = strstr(l, "views ");
    if (a) sscanf(a, "pool_full %llu", &rf);
    if (b) sscanf(b, "views %llu (retiring %llu)", &v, &r);
  }
  *views = v, *retiring = r, *full = rf;
  free(s);
}
static void a_rt_retire(Twin *t, uint64_t io) {
  printf("[A-RT-RETIRE]\n");
  XnRtPlane p;
  char why[96];
  CHECK(texRtPlane(&t->td, 0, &p, why) == TEX_OK, "texRtPlane: %s", why);
  XnRtTwinSrc src = {.handle = t->h, .id = 1, .va = t->va, .bytes = t->tl.bytes, .plane_at = p.at, .plane_bytes = p.bytes, .format = t->td.format,
                     .mode = t->td.mode, .dim = t->td.dimension, .width = t->td.width, .height = t->td.height, .depth = 1, .levels = 1, .slices = 1};
  uint32_t skipped = 0;
  CHECK(execRtSet(g_ex, &src, 1, 0, 8, &skipped) == 1, "execRtSet of T (skipped %u)", skipped);
  static GpuConvertJob longj[512];
  XnRtRange r = {io, io + (4ull << 20)};
  for (uint32_t k = 0; k < 512; k++) xnRtPoisonJobs(&r, 1, t->h, &longj[k], 1);
  execConvertAsync(g_ex, longj, 512, NULL, NULL);
  uint64_t seen_retiring_in_flight = 0, views, retiring, full;
  for (uint32_t i = 0; i < 200; i++) {
    CHECK(execRtSet(g_ex, &src, 1, 0, 8, &skipped) == 1, "re-set %u", i);
    live_counts(&views, &retiring, &full);
    if (retiring && retiring != ~0ull && execEnded(g_ex) < execCommitted(g_ex)) seen_retiring_in_flight++;
    CHECK(full == 0, "pool_full %llu at re-set %u", (unsigned long long)full, i);
  }
  execDrain(g_ex);
  CHECK(execRtSet(g_ex, &src, 1, 0, 8, &skipped) == 1, "set after drain");
  live_counts(&views, &retiring, &full);
  CHECK(retiring <= 1, "after drain: %llu views still retiring (want at most the one this set dropped)", (unsigned long long)retiring);
  CHECK(views == 1, "after drain: %llu live views (want 1)", (unsigned long long)views);
  CHECK(execRtFlushed(g_ex, &src.id, 1) == 1, "flushed mark of a set entry");
  CHECK(execRtClear(g_ex, &src.id, 1), "execRtClear");
  CHECK(execRtPagesSet(g_ex, t->va, t->va + t->tl.bytes) == 0, "R4: pages of T still set after the clear");
  CHECK(execRtFlushed(g_ex, &src.id, 1) == 0, "flushed mark of a cleared entry");
  execDrain(g_ex);
  uint32_t none = 999;
  execRtClear(g_ex, &none, 1);  // an apply that frees what ended
  live_counts(&views, &retiring, &full);
  CHECK(views == 0 && retiring == 0, "after clear and drain: views %llu retiring %llu", (unsigned long long)views, (unsigned long long)retiring);
  CHECK(seen_retiring_in_flight > 0, "no re-set saw a view retiring while a ticket was in flight (GPU job too short?)");
  printf("  200 re-sets under a long job: retiring seen in flight %llu times, pool_full 0, all freed after drain\n",
         (unsigned long long)seen_retiring_in_flight);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  g_neg = argc > 1 && !strcmp(argv[1], "--neg");
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "Metal 4 device required\n"); return 77; }
    MemErr me = MEM_OK;
    g_mem = memCreate((__bridge void *)dev, &me);
    if (!g_mem) { fprintf(stderr, "memCreate %d\n", me); return 1; }
    memSetGpuFallback(g_mem, 1);
    uint64_t io = 0, tva = 0;
    uint32_t iop[64], tp[8];
    if (!region(64, &io, iop) || !region(8, &tva, tp)) { fprintf(stderr, "guest regions\n"); return 1; }
    Twin t = {.tex = texCreate(g_mem), .va = tva};
    ExecConfig ec = {.queues = 2, .view_rows = 256, .sampler_rows = 16, .fault = on_fault};
    ExecErr ee = EXEC_OK;
    g_ex = execCreate((__bridge void *)dev, g_mem, &ec, &ee);
    if (!g_ex || !t.tex) { fprintf(stderr, "execCreate %d\n", ee); return 1; }
    execKernels(g_ex, texKernelSource());
    if (!map_gpu(io, iop, 64) || !map_gpu(tva, tp, 8)) { fprintf(stderr, "GPU map\n"); return 1; }
    a_rt_fill(io);
    // T: 256x256 R8G8B8A8_UNORM, 64KB_S tiling (footprint 256 KiB, 256 B aligned)
    t.td = (TexDesc){.format = 28u, .dimension = 2u, .width = 256, .height = 256, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 9u};
    char why[96];
    if (texLayout(&t.td, &t.tl, why) != TEX_OK || t.tl.bytes > 8ull * MEM_PAGE) { fprintf(stderr, "texLayout: %s\n", why); return 1; }
    ExecTextureDesc xd = {.type = 2, .format = 70, .width = 256, .height = 256, .levels = 1, .slices = 1, .usage = 1 | 2};
    t.h = execTexture(g_ex, &xd);
    if (!t.h || texAdd(t.tex, &t.td, t.va, t.h, 0, 0, &t.id) != TEX_OK) { fprintf(stderr, "twin\n"); return 1; }
    t.lin = malloc(256 * 256 * 4), t.tiled = calloc(1, t.tl.bytes);
    for (uint32_t i = 0; i < 256 * 256 * 4; i++) t.lin[i] = (uint8_t)(i * 2654435761u >> 13);
    if (texTile(&t.td, &t.tl, 0, 0, t.lin, 256 * 4, t.tiled) != TEX_OK) { fprintf(stderr, "texTile\n"); return 1; }
    a_fill_order(&t);
    a_rt_retire(&t, io);
    execDrain(g_ex);
    printf(g_fail ? "rt_live_gpu: FAIL (%d failures)\n" : "rt_live_gpu: PASS (%d failures)\n", g_fail);
    return g_fail != 0;
  }
}
