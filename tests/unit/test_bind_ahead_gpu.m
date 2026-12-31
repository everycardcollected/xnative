// XNATIVE_QUICK_BIND on the engine's real path: a stream is submitted,
// the exec thread makes its binds, and the GPU runs with them.
//
// test_bind_ahead_gpu 0 = in mode 0 no bind was made by exec_quick_bind.inc, in 1 to 3 all were, in 2 they are the same as those of the slow way,
// in 3 the planted ones were found, and every dispatch of every mode wrote its own answer
//
// Needs XN_GPU_LEASE_HELD=1; at most 768 MiB.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "exec_dev.h"
#include "../../src/gpuc/backend/dxil_abi.h"

enum { N = 1024, PAGES = 64, TURNS = 8, DESCS = MEM_PAGE, IN = 8 * MEM_PAGE, OUT = 16 * MEM_PAGE };
static Mem *mem;
static Exec *ex;
static uint64_t io;
static uint32_t fails;
static _Atomic uint32_t faults;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

static void on_fault(void *u, const char *name, const char *detail) { (void)u; if (!atomic_fetch_add(&faults, 1)) fprintf(stderr, "engine: %s: %s\n", name ? name : "?", detail ? detail : ""); }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&faults, 1); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s\n", what); if (ex) execDrain(ex); _exit(1); }
static void guest(uint64_t va, void *p, size_t n, int write) {
  uint64_t bad = 0;
  void *h = memHostBegin(mem, va, n, write ? MEM_W : MEM_R, &bad);
  if (!h) stop("guest memory");
  if (write) memcpy(h, p, n); else memcpy(p, h, n);
  memHostEnd(mem, va, n);
}
static void submit(ExecStream *s) {
  memLimitCheck();
  s->version = EXEC_VERSION;
  if (!execSubmit(ex, 0, s)) stop("a submit was refused");
  execDrain(ex);
}
// N dispatches, each with descriptors of its own, so no bind can be reused. Returns how many wrote the wrong answer.
static uint32_t turn(ExecHandle pipe, uint32_t salt) {
  static uint32_t desc[N][2][4], in[N], out[N], user[N][4];
  static ExecOp op[N]; static ExecDispatch d[N]; static ExecBind b[N];
  memset(out, 0, sizeof out);
  for (uint32_t i = 0; i < N; i++) {
    in[i] = salt * N + i;
    for (int k = 0; k < 2; k++) {
      const uint64_t va = io + (k ? OUT : IN) + 4ull * i;
      desc[i][k][0] = (uint32_t)va; desc[i][k][1] = (uint32_t)(va >> 32); desc[i][k][2] = 4; desc[i][k][3] = 0;
    }
    user[i][0] = (uint32_t)(io + DESCS + 32ull * i);
    op[i] = (ExecOp){EXEC_OP_DISPATCH, i};
    d[i] = (ExecDispatch){.pipeline = pipe, .bind = i, .count = {1, 1, 1}};
    b[i] = (ExecBind){.compute = {.user_at = 16 * i, .user_words = 4}, .view_heap = io, .sampler_heap = io};
  }
  guest(io + DESCS, desc, sizeof desc, 1); guest(io + IN, in, sizeof in, 1); guest(io + OUT, out, sizeof out, 1);
  submit(&(ExecStream){.nops = N, .ops = op, .ndispatches = N, .dispatches = d, .nbinds = N, .binds = b, .upload = (const uint8_t *)user, .upload_bytes = sizeof user});
  guest(io + OUT, out, sizeof out, 0);
  uint32_t wrong = 0;
  for (uint32_t i = 0; i < N; i++) wrong += out[i] != (in[i] ^ 0x5a5a5a5au);
  return wrong;
}

int main(int argc, char **argv) { @autoreleasepool {
  (void)argc;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!getenv("XN_GPU_LEASE_HELD")) { fprintf(stderr, "run it under the GPU lock\n"); return 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  memLimitStart(dev, 768);
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingString:@"/ahead_gpu.metallib"]];
  if (!lib) stop("the metallib is missing beside the program");
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES], gone[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 0; i < PAGES; i++) { pages[i] = pages[0] + i; gone[i] = MEM_NONE; }
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 256, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages});

  static DxilAbi abi;
  abi.user_cb_slot = UINT32_MAX; abi.gx = abi.gy = abi.gz = 1;
  abi.n_res_heap = 2;
  abi.res_heap[0] = (DxilResEntry){.kind = DX_BIND_RAW_SRV, .bp_slot = 0xfffe, .user_word = 0, .first_byte = 0};
  abi.res_heap[1] = (DxilResEntry){.kind = DX_BIND_RAW_UAV, .bp_slot = 0xfffe, .user_word = 0, .first_byte = 16};
  ExecPipelineDesc p = {.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {1, 1, 1}, .guest_group = {1, 1, 1}, .guest_hash = {0, 0, 0xa4ead}, .key = {1},
                        .msc_abi = &abi, .msc_abi_bytes = sizeof abi, .stage_stores = XN_STAGE_STORES_KNOWN | XN_STAGE_STORES_MEM};
  char why[160] = "";
  const ExecHandle pipe = execPipeline(ex, &p, why);
  if (!pipe) stop(why);
  uint32_t salt = 1;
  // XNATIVE_QUICK_BIND (exec_quick_bind.inc)
  ExecTestQuick qw, qn;
  for (uint32_t mode = 0; mode < 4; mode++) {
    execTestQuickBind(mode, &qw);
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < TURNS; i++) wrong += turn(pipe, salt++);
    execTestQuickBind(0, &qn);
    const unsigned long long made = qn.made - qw.made, cmp = qn.compared - qw.compared, differ = qn.differ - qw.differ, planted = qn.planted - qw.planted, found = qn.found - qw.found;
    printf("quick %u: made %llu, left %llu, compared %llu, differ %llu, planted %llu, found %llu; wrong answers %u\n", mode, made, (unsigned long long)(qn.left - qw.left), cmp, differ, planted, found, wrong);
    CHECK(!wrong, "quick %u: %u of %u", mode, wrong, N * TURNS);
    CHECK(made == (mode ? N * TURNS : 0u), "quick %u: %llu of %u binds", mode, made, N * TURNS);
    CHECK(cmp == (mode > 1u ? made : 0u) && !differ && found == planted && (planted != 0u) == (mode == 3u), "quick %u", mode);
  }
  CHECK(!atomic_load(&faults), "the engine reported %u faults", atomic_load(&faults));
  submit(&(ExecStream){.nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = gone});
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  puts(fails ? "test_bind_ahead_gpu: FAIL" : "test_bind_ahead_gpu: PASS");
  return memLimitRc(fails ? 1 : 0);
} }
