// Page edits against conversions on the real GPU: what a texture holds when an edit and the conversion that reads its pages are
// queued at the same time. Layouts come from xn_tm_tex, but nothing here depends on which memory system is in use.
//
// usage: test_map_order_gpu [--neg]. --neg: this program was linked with an exec that looks only at the head of each queue for
// older conversions (tests/unit/map_order_mutant.py). The cases `behind` must then fail because the edit went first, all others pass.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "exec.h"
#include "exec_dev.h"
#include "exec_upload.h"
#include "mem.h"
#include "mem_limit.h"
#include "xn_tm_tex.h"

enum { W = 64, WORDS = MEM_PAGE / 4, X = 0, X2 = 1, Y = 2, Z = 3, Z2 = 4, FILL = 5, ALT = 6, NVA = 7 };   // pages of the address range
enum { PA = 0, PA2 = 1, PY = 2, PZ = 3, PZ2 = 4, PF = 5, PB = 6 };
static Mem *M;
static Exec *E;
static uint64_t base;
static uint32_t phys;
static _Atomic int faults;
static int bad, went_first;
static uint32_t got[2 * WORDS], unmapped[2 * WORDS];

static void on_fault(void *c, const char *name, const char *detail) {
  (void)c;
  fprintf(stderr, "[exec-fault] %s: %s\n", name, detail ? detail : "");
  atomic_fetch_add(&faults, 1);
}
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
static uint64_t at(uint32_t page) { return base + (uint64_t)page * MEM_PAGE; }
static uint32_t word(uint32_t pattern, uint32_t i) { return ((pattern + 1) * 0x9E3779B9u ^ i * 0x85EBCA6Bu) | 1u; }   // never 0
static void host(uint32_t page, uint32_t pattern) {
  uint32_t *p = memHostBegin(M, at(page), MEM_PAGE, MEM_W, NULL);
  if (!p) DIE("no host write");
  for (uint32_t i = 0; i < WORDS; i++) p[i] = word(pattern, i);
  memHostEnd(M, at(page), MEM_PAGE);
}

static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(E, ns) || execIsDead(E); }   // for the memory limit; exec's gate is open at every check

typedef struct { ExecOp op; ExecMap map; uint32_t page; ExecCopy copy; ExecStream s; } Work;   // alive until the drain
static void edit(Work *w, uint32_t va_page, uint32_t page) {   // on queue 1
  *w = (Work){.op = {EXEC_OP_MAP, 0}, .map = {.va = at(va_page), .pages = 1}, .page = page};
  w->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &w->op, .nmaps = 1, .maps = &w->map, .npage_list = 1, .page_list = &w->page};
  if (!execSubmit(E, 1, &w->s)) DIE("the edit was refused");
}
static void older(Work *w) {   // on queue 0: what the edit goes ahead of
  *w = (Work){.op = {EXEC_OP_COPY, 0}, .copy = {.kind = EXEC_COPY_FILL, .to_va = at(FILL), .bytes = 4096, .fill = 7}};
  w->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &w->op, .ncopies = 1, .copies = &w->copy};
  if (!execSubmit(E, 0, &w->s)) DIE("the fill was refused");
}
typedef struct { XnTmTex *l; ExecHandle h; uint32_t pages; } Tx;
static Tx make(uint32_t pages) {
  char why[96] = "";
  const uint32_t height = pages * (MEM_PAGE / (W * 4));
  const TexDesc d = {.format = 28, .dimension = 2, .width = W, .height = height, .depth = 1, .levels = 1, .slices = 1, .samples = 1};   // linear
  Tx t = {xnTmTexMake(&d, why), 0, pages};
  if (!t.l || xnTmTexBytes(t.l) != (uint64_t)pages * MEM_PAGE) DIE("layout: %s", why);
  t.h = execTexture(E, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .width = W, .height = height, .depth = 1,
                                          .levels = 1, .slices = 1, .samples = 1, .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite});
  if (!t.h) DIE("no texture");
  return t;
}
typedef void (*Send)(Exec *, const GpuConvertJob *, uint32_t);
static uint32_t convert(const Tx *t, uint32_t page, Send send, uint32_t bits) {
  GpuConvertJob j[16];
  const uint32_t n = xnTmTexJobs(t->l, &(XnTmRange){.handle = t->h, .va = at(page), .hi = (uint64_t)t->pages * MEM_PAGE}, 0, j, 16);
  if (!n || n > 16) DIE("%u jobs", n);
  for (uint32_t i = 0; i < n; i++) j[i].param[5] |= bits;
  send(E, j, n);
  return n;
}
static void look(const Tx *t) {   // the texture's texels -> got
  memLimitCheck();
  GpuConvertJob j[16];
  const uint64_t bytes = (uint64_t)t->pages * MEM_PAGE;
  const uint32_t n = xnTmTexBackJobs(t->l, at(Z), t->h, at(Z), at(Z) + bytes, j, 16);
  if (!n || n > 16) DIE("%u jobs back", n);
  host(Z, 40); host(Z2, 41);
  execConvert(E, j, n);
  execDrain(E);
  const void *p = memHostBegin(M, at(Z), bytes, MEM_R, NULL);
  if (!p) DIE("no host read");
  memcpy(got, p, bytes);
  memHostEnd(M, at(Z), bytes);
}
static int holds(uint32_t page, uint32_t pattern) {
  for (uint32_t i = 0; i < WORDS; i++) if (got[page * WORDS + i] != word(pattern, i)) return 0;
  return 1;
}
static void restore(void) {
  static Work a, b;
  edit(&a, X, phys + PA); edit(&b, X2, phys + PA2);
  execDrain(E);
}

// The conversion of X is queued before the edit, `behind`: with another conversion ahead of it in its queue. It must read page A.
// The other one is a normal upload on every path: exec joins two early ones, or two revives, into one item, and then nothing
// stands in front of X.
static uint32_t by_path[2];   // the paths on which an edit went first: remap, unmap
static void order(uint32_t path, const char *how, Send send, int behind, int unmap) {
  memLimitCheck();
  static Work fill, map;
  Tx t = make(1), other = make(1);
  execGate(E, 1);
  older(&fill);
  if (behind) convert(&other, Y, execConvertMaintUpload, 0);
  convert(&t, X, send, 0);
  edit(&map, X, unmap ? MEM_NONE : phys + PB);
  execGate(E, 0);
  execDrain(E);
  look(&t);
  const int ok = holds(0, PA), first = unmap ? !memcmp(got, unmapped, MEM_PAGE) : holds(0, PB);
  printf("%s, %s, %s: %s\n", how, behind ? "behind another conversion" : "at the head of its queue", unmap ? "unmap" : "remap",
         ok ? "ok" : first ? "FAILED: the edit went ahead of an older conversion of its page" : "FAILED for another reason");
  if (behind) { look(&other); if (!holds(0, PY)) { puts("  FAILED: the other conversion is wrong"); bad++; } }
  if (!ok && first && behind) went_first++, by_path[unmap] |= 1u << path; else bad += !ok;
  restore();
  execRelease(E, t.h, 0); execRelease(E, other.h, 0);
  xnTmTexFree(t.l); xnTmTexFree(other.l);
}

// The edit is queued before the conversion and unmaps its page. bits = 0: this is what a conversion reads there.
static void gone(uint32_t bits) {
  memLimitCheck();
  static Work map;
  Tx t = make(1);
  convert(&t, Y, execConvertMaintUpload, 0);
  execDrain(E);
  const uint64_t left = execCount(E).converts_left;
  execGate(E, 1);
  edit(&map, X, MEM_NONE);
  convert(&t, X, execConvertMaintUpload, bits);
  execGate(E, 0);
  execDrain(E);
  look(&t);
  if (!bits) {
    memcpy(unmapped, got, MEM_PAGE);
    uint32_t nz = 0;
    for (uint32_t i = 0; i < WORDS; i++) nz += got[i] != 0;
    printf("a conversion of an unmapped page: %u of %u words are not zero, the first is %08x\n", nz, WORDS, got[0]);
    if (holds(0, PA) || holds(0, PY)) { puts("  FAILED: the page was not unmapped, or the conversion did not run: the cases below would show nothing"); bad++; }
  } else {
    const int ok = holds(0, PY) && execCount(E).converts_left == left + 1;
    printf("the same, to be left out: %s\n", ok ? "ok, the texture keeps its bytes" : "FAILED");
    bad += !ok;
  }
  restore();
  execRelease(E, t.h, 0); xnTmTexFree(t.l);
}
#ifdef EXEC_CONV_P5_LEAVE
// One of its two pages is gone: the conversion runs, and the page that is there arrives.
static void half(void) {
  memLimitCheck();
  static Work map;
  Tx t = make(2);
  execGate(E, 1);
  edit(&map, X, MEM_NONE);
  const uint32_t n = convert(&t, X, execConvertMaintUpload, EXEC_CONV_P5_LEAVE);
  execGate(E, 0);
  execDrain(E);
  look(&t);
  const int ok = holds(1, PA2), same = !memcmp(got, unmapped, MEM_PAGE);
  printf("one page of two unmapped, %u jobs: %s; the lost page's texels %s\n", n, ok ? "ok" : "FAILED", same ? "read as an unmapped page" : "are something else");
  bad += !ok;
  restore();
  execRelease(E, t.h, 0); xnTmTexFree(t.l);
}
#endif

static int test_main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  alarm(60);
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) DIE("Metal 4 is needed");
    memLimitStart(dev, 3072);
    MemErr me;
    ExecErr ee;
    if (!(M = memCreate((__bridge void *)dev, &me))) DIE("memCreate: %s", memText(me));
    const ExecConfig c = {.queues = 2, .view_rows = 256, .sampler_rows = 8, .fault = on_fault};
    if (!(E = execCreate((__bridge void *)dev, M, &c, &ee))) DIE("execCreate: %d", ee);
    mem_limit_idle = limit_idle;
    execKernels(E, texKernelSource());
    if (memReserve(M, 0, (uint64_t)NVA * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base) != MEM_OK || memPages(M, NVA, 1, &phys) != MEM_OK) DIE("memory");
    static Work map[NVA];
    for (uint32_t i = 0; i < NVA; i++) {
      const uint32_t p = phys + i;
      if (memMap(M, at(i), &p, 1, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
      edit(&map[i], i, p);
    }
    execDrain(E);
    host(X, PA); host(X2, PA2); host(Y, PY); host(ALT, PB);

    gone(0);
    static const struct { const char *name; Send send; } kind[] = {
      {"normal", execConvertMaintUpload}, {"early", execConvertMaintEarlyRo}, {"revive", execConvertMaintRevive}};
    for (uint32_t k = 0; k < 3; k++) for (int b = 0; b < 2; b++) for (int u = 0; u < 2; u++) order(k, kind[k].name, kind[k].send, b, u);
#ifdef EXEC_CONV_P5_LEAVE
    gone(EXEC_CONV_P5_LEAVE);
    half();
#endif
    execDrain(E);
    mem_limit_idle = NULL;
    execDestroy(E);
    memLimitReport();
    const int f = atomic_load(&faults);
    printf("map_order_gpu: %d wrong, %d edits ahead of an older conversion, %d faults\n", bad, went_first, f);
    if (neg) {   // on each path, for a remap and for an unmap
      const int all = by_path[0] == 7 && by_path[1] == 7 && !bad && !f;
      puts(all ? "caught on every path" : "NOT caught as expected");
      return !all;
    }
    return bad || went_first || f;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
