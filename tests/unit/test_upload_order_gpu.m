// An upload against older GPU work that writes the bytes it reads, on the real GPU. Page X holds A and the texture shows A. The older
// work writes B over X; it is queued first and cannot run yet: an event holds back the GPU queue. Then the upload is put, as a revive or
// as a normal one that a descriptor write boosts, and behind it a copy out of the texture, which stands for a later draw. The copy and
// the texture must show B. Exec alone: who owns the texture changes nothing here.
//
// usage: test_upload_order_gpu [--neg]. --neg: this program was linked with an exec that does not look for such work
// (tests/unit/upload_order_mutant.py). Every case in which the work is still queued in exec must then show A, all others pass.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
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

enum { W = 64, WORDS = MEM_PAGE / 4, X = 0, SRC = 1, OUT = 2, BACK = 3, ELSE = 4, X_AGAIN = 5, NVA = 6 };   // X_AGAIN: a second address of X's page
enum { P_A = 1, P_B = 2, P_OUT = 3, P_BACK = 4 };
static const uint32_t FILL_WORD = 0x5AC35AC3u;
static Mem *M;
static Exec *E;
static uint64_t base;
static uint32_t phys;
static _Atomic int faults;
static int bad, old_bytes, cases_queued;
static uint32_t got[WORDS];

static void on_fault(void *c, const char *name, const char *detail) {
  (void)c;
  fprintf(stderr, "[exec-fault] %s: %s\n", name, detail ? detail : "");
  atomic_fetch_add(&faults, 1);
}
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
static uint64_t at(uint32_t page) { return base + (uint64_t)page * MEM_PAGE; }
static uint32_t word(uint32_t pattern, uint32_t i) { return pattern == FILL_WORD ? pattern : ((pattern + 1) * 0x9E3779B9u ^ i * 0x85EBCA6Bu) | 1u; }
static void host(uint32_t page, uint32_t pattern) {
  uint32_t *p = memHostBegin(M, at(page), MEM_PAGE, MEM_W, NULL);
  if (!p) DIE("no host write");
  for (uint32_t i = 0; i < WORDS; i++) p[i] = word(pattern, i);
  memHostEnd(M, at(page), MEM_PAGE);
}
static int page_holds(uint32_t page, uint32_t pattern) {
  if (!memHostRead(M, at(page), got, MEM_PAGE, NULL)) DIE("no host read");
  for (uint32_t i = 0; i < WORDS; i++) if (got[i] != word(pattern, i)) return 0;
  return 1;
}

// Exec's first queue with a descriptor is the one its graphics tickets go to. If that ever changes, X shows B before the signal: a failure.
static id<MTL4CommandQueue> hw0;
static id (*make_queue)(id, SEL, MTL4CommandQueueDescriptor *, NSError **);
static id keep_queue(id self, SEL op, MTL4CommandQueueDescriptor *d, NSError **err) {
  id q = make_queue(self, op, d, err);
  if (!hw0) hw0 = q;
  return q;
}

static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(E, ns) || execIsDead(E); }   // for the memory limit; at every check the GPU queue is let go and exec's gate is open

static id<MTLSharedEvent> held_by;   // order() holds the GPU queue with it. Let go early, the cases are wrong, but every page stays where it is
static void limit_release(void) { held_by.signaledValue = 1ull << 62; }

typedef struct { ExecOp op; ExecCopy copy; ExecClear clear; ExecMap map; uint32_t page; ExecStream s; } Work;   // alive until the drain
static void put(Work *w, uint32_t kind) {
  w->op = (ExecOp){kind, 0};
  w->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &w->op};
  if (kind == EXEC_OP_COPY) { w->s.ncopies = 1; w->s.copies = &w->copy; }
  if (kind == EXEC_OP_CLEAR) { w->s.nclears = 1; w->s.clears = &w->clear; }
  if (kind == EXEC_OP_MAP) { w->s.nmaps = 1; w->s.maps = &w->map; w->s.npage_list = 1; w->s.page_list = &w->page; }
  if (!execSubmit(E, 0, &w->s)) DIE("exec refused operation %u", kind);
}
enum { K_COPY, K_FILL, K_CLEAR, K_KINDS };
static const char *const kinds[] = {"copy to memory", "fill", "buffer clear"};
static uint32_t write_b(Work *w, int kind, uint32_t page) {   // returns the pattern it leaves
  if (kind == K_CLEAR) {
    w->clear = (ExecClear){.words = {FILL_WORD, FILL_WORD, FILL_WORD, FILL_WORD}, .to_va = at(page), .bytes = MEM_PAGE};
    put(w, EXEC_OP_CLEAR);
    return FILL_WORD;
  }
  w->copy = kind == K_COPY ? (ExecCopy){.kind = EXEC_COPY_MEMORY, .from_va = at(SRC), .to_va = at(page), .bytes = MEM_PAGE}
                           : (ExecCopy){.kind = EXEC_COPY_FILL, .to_va = at(page), .bytes = MEM_PAGE, .fill = FILL_WORD};
  put(w, EXEC_OP_COPY);
  return kind == K_COPY ? P_B : FILL_WORD;
}
static void committed(uint64_t before) {   // waits until exec has handed over all it has: no further ticket for 30 ms
  uint64_t last = before;
  for (int ms = 0, still = 0; ms < 3000; ms++) {
    const uint64_t now = execCommitted(E);
    still = now == last ? still + 1 : 0;
    last = now;
    if (now > before && still >= 30) return;
    usleep(1000);
  }
  DIE("exec has committed nothing in 3 s");
}

enum { REVIVE, BOOST };
enum { QUEUED, SENT };   // the older work when the upload is put: still queued in exec, or already with the GPU
static void order(id<MTLSharedEvent> ev, int path, int kind, uint32_t to, int where) {
  memLimitCheck();
  static uint64_t turn;
  static Work w, use;
  char why[96] = "";
  const TexDesc d = {.format = 28, .dimension = 2, .width = W, .height = WORDS / W, .depth = 1, .levels = 1, .slices = 1, .samples = 1};   // linear
  XnTmTex *l = xnTmTexMake(&d, why);
  if (!l || xnTmTexBytes(l) != MEM_PAGE) DIE("layout: %s", why);
  const ExecHandle h = execTexture(E, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .width = W, .height = WORDS / W,
                                      .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = MTLTextureUsageShaderRead});   // written ones are not boosted
  if (!h) DIE("no texture");
  host(X, P_A); host(SRC, P_B); host(OUT, P_OUT); host(BACK, P_BACK);
  GpuConvertJob in[16], out[16];
  const uint32_t n = xnTmTexJobs(l, &(XnTmRange){.handle = h, .va = at(X), .hi = MEM_PAGE}, 0, in, 16);
  const uint32_t nb = xnTmTexBackJobs(l, at(BACK), h, at(BACK), at(BACK) + MEM_PAGE, out, 16);
  if (!n || n > 16 || !nb || nb > 16) DIE("%u jobs, %u back", n, nb);
  use.copy = (ExecCopy){.kind = EXEC_COPY_FROM_TEXTURE, .from_texture = h, .to_va = at(OUT), .bytes = MEM_PAGE, .row_bytes = W * 4, .size = {W, WORDS / W, 1}};
  execConvertMaintUpload(E, in, n);
  put(&use, EXEC_OP_COPY);
  execDrain(E);
  if (!page_holds(OUT, P_A)) DIE("the texture does not show A before the test");
  host(OUT, P_OUT);

  const ExecCounts c0 = execCount(E);
  const uint64_t t0 = execCommitted(E);
  [hw0 waitForEvent:ev value:++turn];
  if (where == QUEUED) execGate(E, 1);
  const uint32_t b = write_b(&w, kind, to);
  if (where == SENT) committed(t0);
  const int unfinished = page_holds(X, P_A);   // when the upload is put
  int boosted = 1;
  if (path == REVIVE) execConvertMaintRevive(E, in, n);
  else { execConvertMaintUpload(E, in, n); if (where == QUEUED) boosted = execBoostMaintUploadForTex(E, h); }
  put(&use, EXEC_OP_COPY);
  if (where == QUEUED) { execGate(E, 0); committed(t0); }
  const int held = page_holds(X, P_A) && page_holds(OUT, P_OUT);   // the GPU has done none of it
  ev.signaledValue = turn;
  execDrain(E);
  const ExecCounts c1 = execCount(E);
  const uint64_t ahead = c1.uploads_ahead - c0.uploads_ahead, kept = c1.uploads_kept - c0.uploads_kept;

  const int near_x = to != ELSE;
  const uint32_t want = near_x ? b : P_A;
  const int arrived = page_holds(to, b), use_ok = page_holds(OUT, want), use_a = page_holds(OUT, P_A);
  execConvert(E, out, nb);
  execDrain(E);
  const int tex_ok = page_holds(BACK, want), tex_a = page_holds(BACK, P_A);
  const int counts = where == SENT || (near_x ? kept && !ahead : ahead && !kept);
  const int set = unfinished && held && boosted && arrived, ok = set && use_ok && tex_ok;
  const int stale = set && near_x && where == QUEUED && use_a && tex_a;
  printf("%s, %s %s, %s: %s (ahead %llu, kept %llu)\n", path == REVIVE ? "revive" : "boosted", kinds[kind],
         to == X ? "over its bytes" : to == X_AGAIN ? "over its bytes by another address" : "elsewhere", where == QUEUED ? "queued" : "with the GPU",
         ok ? counts ? "ok" : "FAILED: right bytes, but the counts are wrong" : stale ? "FAILED: the old bytes" : !set ? "FAILED: the case was not set up" : "FAILED for another reason",
         (unsigned long long)ahead, (unsigned long long)kept);
  if (!set) printf("  unfinished %d, held %d, boosted %d, the write arrived %d\n", unfinished, held, boosted, arrived);
  cases_queued += near_x && where == QUEUED;
  if (stale) old_bytes++; else bad += !(ok && counts);
  execRelease(E, h, 0);
  execDrain(E);
  xnTmTexFree(l);
}

static int test_main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  alarm(60);
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) DIE("Metal 4 is needed");
    memLimitStart(dev, 3072);
    Method m = class_getInstanceMethod(object_getClass(dev), @selector(newMTL4CommandQueueWithDescriptor:error:));
    if (!m) DIE("no method for a queue with a descriptor");
    make_queue = (id (*)(id, SEL, MTL4CommandQueueDescriptor *, NSError **))method_getImplementation(m);
    MemErr me;
    ExecErr ee;
    if (!(M = memCreate((__bridge void *)dev, &me))) DIE("memCreate: %s", memText(me));
    const ExecConfig c = {.queues = 2, .view_rows = 256, .sampler_rows = 8, .fault = on_fault};
    method_setImplementation(m, (IMP)keep_queue);
    E = execCreate((__bridge void *)dev, M, &c, &ee);
    method_setImplementation(m, (IMP)make_queue);
    if (!E) DIE("execCreate: %d", ee);
    mem_limit_idle = limit_idle;
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    if (!hw0 || !ev) DIE("no queue or no event");
    held_by = ev;
    mem_limit_release = limit_release;
    execKernels(E, texKernelSource());
    if (memReserve(M, 0, (uint64_t)NVA * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &base) != MEM_OK || memPages(M, NVA, 1, &phys) != MEM_OK) DIE("memory");
    static Work map[NVA];
    for (uint32_t i = 0; i < NVA; i++) {
      const uint32_t p = phys + (i == X_AGAIN ? X : i);
      if (memMap(M, at(i), &p, 1, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
      map[i].map = (ExecMap){.va = at(i), .pages = 1};
      map[i].page = p;
      put(&map[i], EXEC_OP_MAP);
    }
    execDrain(E);

    for (int path = REVIVE; path <= BOOST; path++) {
      for (int k = 0; k < K_KINDS; k++) order(ev, path, k, X, QUEUED);
      order(ev, path, K_COPY, X_AGAIN, QUEUED);
      order(ev, path, K_COPY, ELSE, QUEUED);
      order(ev, path, K_COPY, X, SENT);        // here exec's waits between GPU queues keep the order by themselves
    }
    mem_limit_idle = NULL;   // order() ends with a drain
    execDestroy(E);
    const int f = atomic_load(&faults);
    memLimitReport();
    printf("upload_order_gpu: %d wrong, %d of %d show the old bytes, %d faults\n", bad, old_bytes, cases_queued, f);
    if (neg) {
      const int all = old_bytes == cases_queued && !bad && !f;
      puts(all ? "caught in every case" : "NOT caught as expected");
      return !all;
    }
    return bad || old_bytes || f;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
