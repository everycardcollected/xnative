// Dematerialize against an async present (P2). A P2 runs on its own queue and is no ticket, so "every ticket has ended" does
// not mean that it has stopped reading a plane. ExecObject.p2_read_ev holds the p2DoneEvent value of the last P2 that does.
//  1. With EXEC_DEMAT_REQUIRE_IDLE the texture is refused until that value is reached.
//  2. Without it the texture is dematerialized, but its storage stays on the residency ledger until that value is reached,
//     and leaves it when the P2 completes.
// No GPU work touches these two textures: the test only stamps p2_read_ev = 1, a value that no present has reached yet, and
// looks at the ledger. So a program without the wait removes storage that nothing uses. The one real present, which brings
// value 1, reads a third texture, and runs only when both checks have passed.
// GPU test: refuses to run without XN_GPU_LEASE_HELD=1.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "xn_ledger.h"
#include "exec.h"
#include "exec_dev.h"

static _Atomic int g_faults, g_shown, g_marks;
static char g_fault[256];
static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  if (atomic_fetch_add(&g_faults, 1) == 0) snprintf(g_fault, sizeof g_fault, "%s: %s", name ? name : "?", detail ? detail : "");
}
static void on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx; (void)ticket;
  if (failed) atomic_fetch_add(&g_faults, 1);
}
static void on_show(void *ctx, void *tex, uint64_t frame_no, ExecPresentReleaseFn release, void *release_ctx) {
  (void)ctx; (void)tex; (void)frame_no;
  atomic_fetch_add(&g_shown, 1);
  if (release) release(release_ctx);
}
static void on_mark(void *ctx) { (void)ctx; atomic_fetch_add(&g_marks, 1); }

static BOOL wait_for(_Atomic int *v, int want) {
  for (int i = 0; i < 5000 && atomic_load(v) < want; i++) usleep(1000);
  return atomic_load(v) >= want;
}
// Everything deferred before this call has run: deferred functions run on one thread, a pass at a time, and the second mark
// is queued only after the pass of the first one began.
static BOOL settle(Exec *e) {
  execDrain(e);
  for (int i = 0; i < 2; i++) {
    const int n = atomic_load(&g_marks);
    execDeferAfterQueued(e, on_mark, NULL);
    if (!wait_for(&g_marks, n + 1)) return NO;
  }
  return YES;
}
#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, " (faults=%d %s)\n", atomic_load(&g_faults), g_fault); return 1; } while (0)

static int run(Exec *e, Mem *mem) {
  XnLedger *l = memLedger(mem);
  const ExecTextureDesc td = {.format = MTLPixelFormatBGRA8Unorm, .type = MTLTextureType2D, .width = 256, .height = 256,
                              .depth = 1, .levels = 1, .slices = 1, .samples = 1,
                              .usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget};
  const uint32_t rowless = EXEC_DEMAT_ROWLESS | EXEC_DEMAT_ALLOW_WRITTEN;
  ExecHandle h[4];   // 0: idle required, 1: not required, 2: presented, 3: no P2 reads it
  ExecObject *o[4];
  for (int i = 0; i < 4; i++) {
    h[i] = execTexture(e, &td);
    o[i] = h[i] ? execObject(h[i]) : NULL;
    if (!o[i] || !o[i]->object || o[i]->lazy) FAIL("texture %d", i);
  }
  id<MTLTexture> t1 = (__bridge id<MTLTexture>)o[1]->object, t3 = (__bridge id<MTLTexture>)o[3]->object;
  if (!settle(e)) FAIL("deferred work did not run");
  if (!xnLedgerContains(l, (__bridge void *)t1) || !xnLedgerContains(l, (__bridge void *)t3)) FAIL("textures not on the ledger");

  // Control: no P2 reads it.
  if (!execTextureDematerializeEx(e, h[3], rowless | EXEC_DEMAT_REQUIRE_IDLE)) FAIL("control texture was refused");
  if (!settle(e)) FAIL("deferred work did not run");
  if (xnLedgerContains(l, (__bridge void *)t3)) FAIL("control storage still on the ledger");

  int bad = 0;
  atomic_store(&o[0]->p2_read_ev, 1ull);
  const BOOL took0 = execTextureDematerializeEx(e, h[0], rowless | EXEC_DEMAT_REQUIRE_IDLE) != 0;
  if (took0) { fprintf(stderr, "FAIL: idle demat accepted a texture that a P2 still reads\n"); bad = 1; }

  atomic_store(&o[1]->p2_read_ev, 1ull);
  if (!execTextureDematerializeEx(e, h[1], rowless)) FAIL("demat without the idle flag was refused");
  if (!settle(e)) FAIL("deferred work did not run");
  if (!xnLedgerContains(l, (__bridge void *)t1)) {
    fprintf(stderr, "FAIL: storage left the residency ledger while a P2 still reads it\n"); bad = 1;
  }
  if (bad) {   // no present will bring value 1: take the stamps back, or the drops at exit wait 5 s each for it
    atomic_store(&o[0]->p2_read_ev, 0ull);
    atomic_store(&o[1]->p2_read_ev, 0ull);
    return 1;
  }

  execPresentPlanes(e, 0, h[2], 0, 1ull);
  if (!wait_for(&g_shown, 1)) FAIL("the present was never shown");
  if (atomic_load(&o[2]->p2_read_ev) != 1ull)
    FAIL("the present did not run as an async P2 (p2_read_ev=%llu)", (unsigned long long)atomic_load(&o[2]->p2_read_ev));
  for (int i = 0; i < 5000 && xnLedgerContains(l, (__bridge void *)t1); i++) usleep(1000);
  if (xnLedgerContains(l, (__bridge void *)t1)) FAIL("storage still on the ledger 5 s after its P2 ended");
  if (!execTextureDematerializeEx(e, h[0], rowless | EXEC_DEMAT_REQUIRE_IDLE)) FAIL("idle demat still refused after the P2 ended");
  if (!settle(e)) FAIL("deferred work did not run");
  if (!xnLedgerVerify(l) || atomic_load(&g_faults)) FAIL("ledger or executor");
  for (int i = 0; i < 4; i++) execReleaseAfterQueued(e, h[i]);
  return settle(e) ? 0 : 1;
}

int main(void) {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1") != 0) {
    fprintf(stderr, "test_exec_p2_demat REFUSED: XN_GPU_LEASE_HELD=1 required\n");
    return 2;
  }
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) { fprintf(stderr, "Metal 4 device required\n"); return 77; }
    MemErr me = MEM_OK;
    Mem *mem = memCreate((__bridge void *)dev, &me);
    if (!mem) { fprintf(stderr, "FAIL: memCreate %d\n", me); return 1; }
    const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 1, .view_rows = 64, .sampler_rows = 16,
                           .ended = on_ended, .fault = on_fault};
    ExecErr ee = EXEC_OK;
    Exec *e = execCreate((__bridge void *)dev, mem, &ec, &ee);
    if (!e) { fprintf(stderr, "FAIL: execCreate %d\n", ee); memDestroy(mem); return 1; }
    execSetPresentSink(e, on_show, NULL, NULL);
    const int rc = run(e, mem);
    execSetPresentSink(e, NULL, NULL, NULL);
    execDestroy(e);
    memDestroy(mem);
    if (rc == 0) printf("test_exec_p2_demat: PASS\n");
    return rc;
  }
}
