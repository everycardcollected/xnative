// A texture's storage stays while a copy back to guest memory is still queued, on the real executor and GPU.
// A texture is drawn. Its export is queued behind a wait that the test holds back, so exec has not taken it. Then the storage is asked
// back the way the texture memory does it (EXEC_DEMAT_REQUIRE_IDLE), and the wait is let go. Guest memory has to get the drawn bytes, and
// after the export the storage has to go when it is asked back again. On lane 0 and on lane 1, several colours each.
// Exit code 0: right; 1: the storage went too early or never. Needs XN_GPU_LEASE_HELD=1 (xn_lock.py gpu); at most 1 GiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "tex.h"
#include "exec.h"
#include "exec_dev.h"
#include "xn_tm_tex.h"

enum { SIDE = 1024, BYTES = SIDE * SIDE * 4, AT_COLOUR = 0, AT_BACK = 16 << 20, ALL = 32 << 20, PAGES = ALL / MEM_PAGE, TRIES = 4, JOBS = 4096 };
static Mem *mem;
static Exec *ex;
static uint64_t io;
static ExecFence *gate;
static uint64_t cell;
static _Atomic uint64_t held_to;   // the value that the held lane waits for
static _Atomic uint32_t engine_faults;
static char engine_said[256];
static void let_go(void) { const uint64_t v = atomic_load(&held_to); if (v) execFenceSet(gate, v); }
static _Noreturn void stop(const char *what) {
  fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said);
  if (ex) { let_go(); execDrain(ex); }
  _exit(MEM_LIMIT_BROKEN);
}
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static int limit_idle(uint64_t ns) { let_go(); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static uint32_t *guest(uint64_t va, int how) {
  uint64_t bad = 0;
  uint32_t *p = memHostBegin(mem, va, BYTES, how, &bad);
  if (!p) stop("the guest's memory cannot be used");
  return p;
}
static void paint(uint64_t va, uint32_t c) {
  uint32_t *p = guest(va, MEM_W);
  for (uint32_t i = 0; i < BYTES / 4; i++) p[i] = c;
  memHostEnd(mem, va, BYTES);
}
static int once(uint32_t lane, uint32_t try, const XnTmTex *layout) {
  static GpuConvertJob job[JOBS];
  static uint64_t gates;
  const uint32_t drawn = 0xff000000u | (lane + 1) << 16 | (try + 1) << 8 | 0x55u, before = 0x11223344u;
  const ExecTextureDesc td = {.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1, .slices = 1, .samples = 1};
  const uint32_t give = EXEC_DEMAT_ROWLESS | EXEC_DEMAT_ALLOW_WRITTEN | EXEC_DEMAT_REQUIRE_IDLE;
  memLimitCheck();
  const ExecHandle h = execTexture(ex, &td);
  if (!h) stop("no texture");
  paint(io + AT_COLOUR, drawn);
  paint(io + AT_BACK, before);
  ExecOp op = {EXEC_OP_COPY, 0};
  ExecCopy c = {.kind = EXEC_COPY_TO_TEXTURE, .to_texture = h, .from_va = io + AT_COLOUR, .bytes = BYTES, .row_bytes = SIDE * 4, .size = {SIDE, SIDE, 1}};
  ExecStream s = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .ncopies = 1, .copies = &c};
  if (!execSubmit(ex, 0, &s)) stop("the copy was refused");
  execDrain(ex);   // the texture is drawn, and nothing uses it any more
  const uint32_t n = xnTmTexBackJobs(layout, io + AT_BACK, h, io + AT_BACK, io + AT_BACK + BYTES, job, JOBS);
  if (!n || n > JOBS) stop("no jobs");
  const uint64_t v = ++gates;
  atomic_store(&held_to, v);
  execWait(ex, lane, gate, v);
  execConvertAsyncOnQueue(ex, lane, job, n, NULL, NULL);
  usleep(20000);   // time to take what can be taken
  if (atomic_load_explicit(&execObject(h)->last_used_ticket, memory_order_acquire) > execEnded(ex)) stop("the export was not held back");
  const int early = execTextureDematerializeEx(ex, h, give) != 0;
  let_go();
  execDrain(ex);
  const uint32_t *p = guest(io + AT_BACK, MEM_R);
  uint32_t bad = 0, other = 0;
  for (uint32_t i = 0; i < BYTES / 4; i++) if (p[i] != drawn && !bad++) other = p[i];
  memHostEnd(mem, io + AT_BACK, BYTES);
  int late = early;
  for (int i = 0; i < 1000 && !late; i++) if (!(late = execTextureDematerializeEx(ex, h, give) != 0)) usleep(1000);
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  printf("  lane %u, try %u: storage asked back while the export is queued: %s; %u of %u words wrong", lane, try, early ? "GIVEN" : "refused", bad, BYTES / 4);
  if (bad) printf(", the first is %08x%s", other, other == before ? " (nothing was written)" : "");
  printf("; asked again after it: %s\n", early ? "-" : late ? "given" : "REFUSED");
  execReleaseAfterQueued(ex, h);
  execDrain(ex);
  return bad || early || !late;
}
static int test_main(void) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "test_export_hold_gpu REFUSED: XN_GPU_LEASE_HELD=1 required, through xn_lock.py gpu\n"); return 2; }
  setenv("XNATIVE_ASYNC_COMPUTE", "1", 1);   // the game's: three hardware queues
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], none[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, ALL, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; none[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = 64, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  if (!(gate = execFence(ex, &cell))) stop("no fence");
  mem_limit_idle = limit_idle;
  execSetQueueType(ex, 1, EXEC_QUEUE_COMPUTE);
  execKernels(ex, texKernelSource());
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  ExecStream map = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages};
  if (!execSubmit(ex, 0, &map)) stop("the memory was not mapped");
  execDrain(ex);
  char why[160] = "";
  const TexDesc d = {.format = 28, .dimension = 2, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .mode = 27};
  XnTmTex *layout = xnTmTexMake(&d, why);
  if (!layout) stop(why);
  if (xnTmTexBytes(layout) != BYTES) stop("the layout has another size than its texels");
  uint32_t wrong = 0;
  for (uint32_t lane = 0; lane < 2; lane++) for (uint32_t t = 0; t < TRIES; t++) wrong += (uint32_t)once(lane, t, layout);
  map.page_list = none;
  if (!execSubmit(ex, 0, &map)) stop("the memory was not unmapped");
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  xnTmTexFree(layout);
  memRelease(mem, io, ALL);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  memLimitReport();
  printf("%s: %u of %u wrong\n", wrong ? "FAILED" : "ALL RIGHT", wrong, 2 * TRIES);
  return wrong != 0;
} }
int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  return memLimitRc(test_main());
}
