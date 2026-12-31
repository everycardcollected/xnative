// XNATIVE_RUN_OVER_LABELS (dispatch_run, exec_metal.m) on the real GPU, through execSubmit.
//
//   test_run_labels_gpu          0 = all right
//   test_run_labels_gpu --neg    plants faults in the streams, one at a time; 0 = each was found
//   test_run_labels_gpu --chain  XNATIVE_WAIT_CHAIN (exec_bar_chain.h): a wait that reaches its job through a step in between. Without
//                                the switch results have to be wrong (else this tests nothing), with it none may be
//
// 1. Random streams of dispatches (direct, and with arguments in memory), labels, list marks and barriers, legal for the console: what
//    a dispatch reads was written in front of a barrier. Every word is compared with the same stream worked through on the processor.
//    Some labels write the arguments of a dispatch behind them with no barrier between: the run must break there.
// 2. A label is never seen before everything in front of it is done: the processor watches the label while long jobs run.
// 3. Two halves of long jobs with a label between them overlap with the switch and do not without it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <execinfo.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
extern uint32_t g_xn_run_over_labels, g_xn_wait_chain, g_xn_wait_reads;
uint64_t execWaitChainLost(int read);
uint64_t execRunLabelsPast(void), execRunLabelsWaits(void);

enum { PAGES = 256, SLOTS = 96, WORDS = 1024, OPS = 220, LABELS = 256 };
static const uint64_t ARGS_AT = 8ull << 20, LABEL_AT = 9ull << 20;
enum { FAULT_NONE, FAULT_NO_BARRIER, FAULT_LABEL_EARLY, FAULTS };
static const char *const fault_name[FAULTS] = {"", "the barriers are left out", "the label stands in front of the jobs"};
typedef struct { uint64_t src, dst; uint32_t add, spin; uint32_t pad[2]; } Job;

static Mem *mem;
static Exec *ex;
static ExecHandle job;
static uint64_t io;
static uint32_t fails, quiet, fault;
static _Atomic uint32_t engine_faults;
static char said[256];
static int vis; static uint32_t early;   // XNATIVE_BAR_VIS_MODE is on; jobs whose results came after their label, as the processor saw it
#define CHECK(x, ...) do { if (!(x)) { if (!quiet && fails < 30) { fprintf(stderr, "FAIL "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } fails++; } } while (0)
static _Noreturn void stop(const char *w) { fprintf(stderr, "STOP: %s; engine: %s\n", w, said); if (ex) execDrain(ex); _exit(MEM_LIMIT_BROKEN); }
static uint32_t rnd(uint32_t n) { static uint64_t x = 0x9E3779B97F4A7C15ull; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return (uint32_t)(x >> 24) % n; }
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *n, const char *d) { (void)u; if (!atomic_fetch_add(&engine_faults, 1)) snprintf(said, sizeof said, "%s: %s", n ? n : "?", d ? d : ""); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void *host(uint64_t va, size_t n, uint32_t how) { uint64_t bad = 0; void *p = memHostBegin(mem, va, n, how, &bad); if (!p) stop("no access to the guest's memory"); return p; }
static void put(uint64_t va, const void *from, size_t n) { memcpy(host(va, n, MEM_W), from, n); memHostEnd(mem, va, n); }
static void get(uint64_t va, void *to, size_t n) { memcpy(to, host(va, n, MEM_R), n); memHostEnd(mem, va, n); }
static uint64_t slot_va(uint32_t s) { return io + (uint64_t)s * WORDS * 4; }
static double now_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

// a stream under construction, and the same on the processor
static ExecOp ops[OPS + 8];
static ExecDispatch disp[OPS];
static ExecBind bind[OPS];
static ExecBarrier bars[OPS];
static ExecLabel labels[LABELS];
static uint8_t up[OPS * 256];
static uint32_t nops, ndisp, nbars, nlabels;
static uint32_t want[SLOTS][WORDS], args[OPS][3], label_want[LABELS * 2];
static void begin(void) { nops = ndisp = nbars = nlabels = 0; memset(bind, 0, sizeof bind); memset(disp, 0, sizeof disp); }
static uint32_t work(uint32_t v, uint32_t add, uint32_t spin) {
  uint32_t w = v | 1u;
  for (uint32_t i = 0; i < spin; i++) w = w * 1664525u + 1013904223u;
  v = v * 31u + add;
  return spin ? v + (w & 1u) * 2u : v;
}
static void add_job(uint64_t src, uint64_t dst, uint32_t add, uint32_t spin, uint32_t groups, int indirect) {
  const uint32_t i = ndisp++;
  const Job k = {.src = src, .dst = dst, .add = add, .spin = spin};
  memcpy(up + i * 256, &k, sizeof k);
  bind[i].compute = (ExecStageData){.user_at = i * 256, .user_words = sizeof k / 4};
  disp[i] = (ExecDispatch){.pipeline = job, .bind = i, .count = {groups, 1, 1}};
  if (indirect) { disp[i].flags = EXEC_DRAW_INDIRECT; disp[i].args_va = io + ARGS_AT + i * 16; disp[i].args_stride = 12; disp[i].args_max = 1; disp[i].count[0] = disp[i].count[1] = disp[i].count[2] = 0; }
  ops[nops++] = (ExecOp){EXEC_OP_DISPATCH, i};
}
static void add_label(uint64_t va, uint64_t v, uint32_t bytes) { labels[nlabels] = (ExecLabel){.va = va, .value = v, .bytes = bytes}; ops[nops++] = (ExecOp){EXEC_OP_LABEL, nlabels++}; }
static void add_barrier(void) {
  if (fault == FAULT_NO_BARRIER) return;
  bars[nbars] = (ExecBarrier){.after = EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY, .before = EXEC_STAGE_COMPUTE | EXEC_STAGE_COPY};
  ops[nops++] = (ExecOp){EXEC_OP_BARRIER, nbars++};
}
static void add_step(uint32_t after, uint32_t before) { bars[nbars] = (ExecBarrier){.after = after, .before = before}; ops[nops++] = (ExecOp){EXEC_OP_BARRIER, nbars++}; }
static void go(void) {
  memLimitCheck();
  static ExecStream s;   // the engine keeps the pointer until the stream is through; every go() is followed by a drain
  s = (ExecStream){.version = EXEC_VERSION, .nops = nops, .ops = ops, .ndispatches = ndisp, .dispatches = disp, .nbinds = ndisp, .binds = bind, .nbarriers = nbars, .barriers = bars,
                  .nlabels = nlabels, .labels = labels, .upload = up, .upload_bytes = ndisp * 256};
  if (!execSubmit(ex, 0, &s)) stop("a submit was refused");
}

// 1
static void random_stream(uint32_t n) {
  static uint32_t first[SLOTS][WORDS], got[WORDS];
  uint8_t used[SLOTS] = {0};                            // 1 read, 2 written since the last barrier
  begin();
  for (uint32_t s = 0; s < SLOTS; s++) for (uint32_t i = 0; i < WORDS; i++) first[s][i] = want[s][i] = rnd(1u << 30);
  memset(label_want, 0, sizeof label_want);
  memset(args, 0, sizeof args);
  while (nops < OPS - 8 && ndisp < OPS - 8) {
    const uint32_t what = rnd(20);
    if (what < 13) {
      uint32_t src, dst, tries = 0;
      do { src = rnd(SLOTS); dst = rnd(SLOTS); } while ((src == dst || used[src] & 2 || used[dst]) && ++tries < 200);
      if (tries >= 200) { add_barrier(); memset(used, 0, sizeof used); continue; }
      const uint32_t groups = rnd(8) ? 1 + rnd(WORDS / 64) : 0, add = rnd(1000), spin = rnd(3) ? rnd(64) : 2000 + rnd(6000);
      const int ind = rnd(4) != 0, by_label = ind && nlabels < LABELS && !rnd(5);
      const uint32_t i = ndisp;
      if (by_label) add_label(io + ARGS_AT + i * 16, groups, 4);            // the arguments come from the label just in front
      if (ind) { args[i][0] = by_label ? 16 - groups : groups; args[i][1] = args[i][2] = 1; }
      add_job(slot_va(src), slot_va(dst), add, spin, groups, ind);
      used[src] |= 1; used[dst] |= 2;
      for (uint32_t w = 0; w < groups * 64; w++) want[dst][w] = work(want[src][w], add, spin);
    } else if (what < 18) {
      if (nlabels == LABELS) continue;
      const uint32_t at = rnd(LABELS), v = rnd(1u << 30);
      add_label(io + LABEL_AT + at * 8, v, rnd(2) ? 4 : 8);
      label_want[at * 2] = v; if (labels[nlabels - 1].bytes == 8) label_want[at * 2 + 1] = 0;
    } else if (what < 19) ops[nops++] = (ExecOp){EXEC_OP_LIST, 0};
    else { add_barrier(); memset(used, 0, sizeof used); }
  }
  put(io, first, sizeof first);
  for (uint32_t i = 0; i < ndisp; i++) put(io + ARGS_AT + i * 16, args[i], 12);
  static const uint32_t none[LABELS * 2];
  put(io + LABEL_AT, none, sizeof none);
  go(); execDrain(ex);
  if (atomic_load(&engine_faults)) stop("the engine refused or lost a stream: nothing is tested");
  for (uint32_t s = 0; s < SLOTS; s++) {
    get(slot_va(s), got, sizeof got);
    uint32_t bad = 0, at = 0;
    for (uint32_t i = 0; i < WORDS; i++) if (got[i] != want[s][i] && !bad++) at = i;
    CHECK(!bad, "stream %u: slot %u: %u words wrong, the first %u", n, s, bad, at);
  }
  uint32_t lab[LABELS * 2];
  get(io + LABEL_AT, lab, sizeof lab);
  for (uint32_t i = 0; i < LABELS * 2; i++) CHECK(lab[i] == label_want[i], "stream %u: label word %u is %u, not %u", n, i, lab[i], label_want[i]);
}

// 2 and 3: `each` long jobs, a label, `each` more, a label. Returns the time.
static double halves(uint32_t each, uint32_t spin, int watch) {
  static uint32_t got[WORDS];
  begin();
  const uint32_t zero[4] = {0}, one[3] = {1, 1, 1};
  static const uint32_t none[WORDS];
  put(io + LABEL_AT, zero, sizeof zero);
  if (fault == FAULT_LABEL_EARLY) add_label(io + LABEL_AT, 1, 4);
  for (uint32_t h = 0; h < 2; h++) {
    for (uint32_t i = 0; i < each; i++) {
      const uint32_t d = 1 + h * each + i;
      put(slot_va(d), none, sizeof none);
      put(io + ARGS_AT + ndisp * 16, one, sizeof one);
      add_job(slot_va(0), slot_va(d), 7 + d, spin, 1, 1);
    }
    if (h || fault != FAULT_LABEL_EARLY) add_label(io + LABEL_AT + h * 8, 1, 4);
  }
  uint32_t src[WORDS];
  for (uint32_t i = 0; i < WORDS; i++) src[i] = 1000 + i * 3;
  put(io, src, sizeof src);
  const double t0 = now_ms();
  go();
  if (watch) {
    for (uint32_t h = 0; h < 2; h++) {
      uint32_t seen = 0;   // opened and closed at every look: a thread may hold one place of the guest's memory at a time
      while (!seen && now_ms() - t0 < 5000) get(io + LABEL_AT + h * 8, &seen, sizeof seen);
      CHECK(seen, "label %u never came", h);
      atomic_thread_fence(memory_order_seq_cst);
      for (uint32_t i = 0; i < each; i++) {
        const uint32_t d = 1 + h * each + i;
        get(slot_va(d), got, 64 * 4);
        uint32_t bad = 0;
        for (uint32_t w = 0; w < 64; w++) bad += got[w] == 0;               // no result is 0
        // With XNATIVE_BAR_VIS_MODE above 0 the wait in front of a label orders the GPU but does not make results visible to the processor, so a
        // program that polls a label can read old bytes, with the switch and without it. That is the barrier setting's doing: counted and printed
        // there, a failure only with the plain setting.
        if (bad && vis) early++;
        else CHECK(!bad, "label %u was seen while job %u still had %u words to write", h, d, bad);
      }
    }
  }
  execDrain(ex);
  if (atomic_load(&engine_faults)) stop("the engine refused or lost a stream: nothing is tested");
  const uint32_t facts = memGpuRangeBarFacts(mem, io + LABEL_AT, 8, 0);   // with any of these the engine leaves the label where it is
  if (facts) { fprintf(stderr, "label page at %#llx: facts %#x\n", (unsigned long long)(io + LABEL_AT), facts); stop("the labels lie where no run may go past them"); }
  return now_ms() - t0;
}

// chains. `each` slow jobs, barriers with nothing drawn between them, `each` jobs that read what the first ones wrote.
enum { CH_PLAIN, CH_COPY, CH_LONG, CH_READ, CH_LABEL, CH_SAME, CH_SHAPES };
static const char *const chain_name[CH_SHAPES] = {"compute, pixel, compute", "compute, vertex, copy and compute", "compute, pixel, vertex, compute", "pixel read to compute read",
                                                  "compute, pixel, label, compute", "both barriers from one call (nothing to hand on)"};
static uint32_t chain_wrong(uint32_t shape, int indirect) {
  enum { EACH = 8 };
  static uint32_t got[WORDS], src[WORDS];
  static const uint32_t none[WORDS];
  const uint32_t one[3] = {1, 1, 1}, spin = 1500000;
  static uint32_t first[EACH][64]; static int have;   // what the slow jobs write: a second of work here, so once
  const uint32_t C = EXEC_STAGE_COMPUTE, P = EXEC_STAGE_PIXEL, G = EXEC_STAGE_GEOMETRY;
  begin();
  for (uint32_t i = 0; i < WORDS; i++) src[i] = 1000 + i * 3;
  if (!have) { have = 1; for (uint32_t i = 0; i < EACH; i++) for (uint32_t w = 0; w < 64; w++) first[i][w] = work(src[w], 7 + i, spin); }
  put(io, src, sizeof src);
  for (uint32_t i = 1; i <= 2 * EACH; i++) put(slot_va(i), none, sizeof none);
  if (shape == CH_SAME) add_barrier();   // the first job then waits for the round before, whose requests are done with
  for (uint32_t i = 0; i < EACH; i++) add_job(io, slot_va(1 + i), 7 + i, spin, 1, 0);
  switch (shape) {
  case CH_PLAIN: add_step(C, P); add_step(P, C); break;
  case CH_COPY: add_step(C, G); add_step(G, EXEC_STAGE_COPY | C); break;
  case CH_LONG: add_step(C, P); add_step(P, G); add_step(G, C); break;
  case CH_READ: add_step(C, P); add_step(P | EXEC_BARRIER_CHAIN_ONLY | EXEC_BARRIER_RAR, C); break;
  case CH_LABEL: add_step(C, P); add_label(io + LABEL_AT, 1, 4); add_step(P, C); break;
  default: add_step(C, P); add_step(P | EXEC_BARRIER_SAME_CALL, C); break;
  }
  for (uint32_t i = 0; i < EACH; i++) {
    if (indirect) put(io + ARGS_AT + ndisp * 16, one, sizeof one);
    add_job(slot_va(1 + i), slot_va(1 + EACH + i), 100 + i, 0, 1, indirect);
  }
  go(); execDrain(ex);
  if (atomic_load(&engine_faults)) stop("the engine refused or lost a stream: nothing is tested");
  uint32_t bad = 0;
  for (uint32_t i = 0; i < EACH; i++) {
    get(slot_va(1 + EACH + i), got, 64 * 4);
    int b = 0;
    for (uint32_t w = 0; w < 64; w++) b |= got[w] != work(first[i][w], 100 + i, 0);
    bad += (uint32_t)b;
  }
  return bad;
}
static int chains(void) {
  enum { TIMES = 20 };
  int rc = 0;
  for (uint32_t labels_on = 0; labels_on < 2; labels_on++)
    for (uint32_t ind = 0; ind < 2; ind++)
      for (uint32_t shape = 0; shape < CH_SHAPES; shape++) {
        uint32_t bad[5] = {0}; uint64_t lost[5] = {0};   // the last: WAIT_CHAIN 2 with WAIT_READS 1
        g_xn_run_over_labels = labels_on;
        for (uint32_t mode = 0; mode < 5; mode++) {
          const uint64_t l0 = execWaitChainLost(shape == CH_READ);
          g_xn_wait_chain = mode == 4 ? 2 : mode; g_xn_wait_reads = mode == 4;
          for (uint32_t i = 0; i < TIMES; i++) bad[mode] += chain_wrong(shape, (int)ind);
          lost[mode] = execWaitChainLost(shape == CH_READ) - l0;
        }
        g_xn_wait_reads = 0;
        // Indirect dispatches wait for everything before them, whatever the barriers say, and a label waits for what is before it and is waited for.
        const int must = shape != CH_SAME && shape != CH_LABEL && !ind;
        const int ok = shape == CH_SAME ? !lost[1] && !lost[2] && !lost[3] && !lost[4]
                                        : lost[1] && !bad[3] && !bad[4] && (shape == CH_READ || !bad[2]) && (!must || (bad[0] && bad[1]));
        rc |= !ok;
        printf("%s labels %u %s: %s: wrong results of %u: off %u, counting %u, on %u, on with all reads %u, with those of compute and copies %u; counted %llu\n", ok ? "ok    " : "FAILED", labels_on, ind ? "indirect" : "direct  ", chain_name[shape],
               TIMES * 8, bad[0], bad[1], bad[2], bad[3], bad[4], (unsigned long long)lost[1]);
      }
  // The random streams of part 1 stay right with the switch, too.
  g_xn_run_over_labels = 1; g_xn_wait_chain = 3;
  for (uint32_t i = 0; i < 150; i++) random_stream(i);
  return rc | (fails != 0);
}

static int test_main(int argc, char **argv) { @autoreleasepool {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"), chain = argc > 1 && !strcmp(argv[1], "--chain");
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1") || (argc > 1 && !neg && !chain)) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_run_labels_gpu [--neg | --chain], through the queue\n"); return 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 768);
  NSData *lib = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"run_labels.metallib"]];
  if (!lib) { fprintf(stderr, "no run_labels.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO + (11ull << 30), MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 1024, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  ExecOp op = {EXEC_OP_MAP, 0};
  ExecMap mp = {.va = io, .pages = PAGES};
  if (!execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages})) stop("mapping");
  execDrain(ex);
  char why[160] = "";
  job = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = lib.bytes, .compute_bytes = lib.length, .group = {64, 1, 1}}, why);
  if (!job) stop(why);
  const char *bv = getenv("XNATIVE_BAR_VIS_MODE"); vis = !neg && bv && atoi(bv) > 0;
  int rc = 0;
  if (chain) rc = chains();
  else if (neg) {
    quiet = 1;
    g_xn_run_over_labels = 1;
    for (fault = 1; fault < FAULTS; fault++) {
      fails = 0;
      if (fault == FAULT_NO_BARRIER) for (uint32_t i = 0; i < 40; i++) random_stream(i);
      else for (uint32_t i = 0; i < 5; i++) halves(6, 3000000, 1);
      printf("%s %s (%u)\n", fails ? "found " : "MISSED", fault_name[fault], fails);
      rc |= !fails;
    }
  } else {
    for (uint32_t on = 0; on < 2; on++) {
      g_xn_run_over_labels = on;
      const uint64_t past = execRunLabelsPast();
      early = 0;
      const uint32_t f0 = fails;
      for (uint32_t i = 0; i < 300; i++) random_stream(i);
      for (uint32_t i = 0; i < 10; i++) halves(6, 3000000, 1);
      const uint64_t went = execRunLabelsPast() - past;
      printf("switch %u: %u faults, %llu labels gone past\n", on, fails - f0, (unsigned long long)went);
      if (vis) printf("switch %u: NOT ORDERED FOR THE PROCESSOR: %u of 120 jobs still had words to write when their label was seen\n", on, early);
      CHECK(on ? went > 100 : !went, "switch %u: %llu labels gone past", on, (unsigned long long)went);
    }
    double best[2] = {1e9, 1e9};
    for (uint32_t i = 0; i < 12; i++) { g_xn_run_over_labels = i & 1; const double t = halves(6, 6000000, 0); if (t < best[i & 1]) best[i & 1] = t; }
    printf("two halves with a label between them: %.2f ms without, %.2f ms with the switch\n", best[0], best[1]);
    CHECK(best[1] < best[0] * 0.8, "the halves do not overlap");
    CHECK(!execRunLabelsWaits(), "%llu waits of the title were skipped", (unsigned long long)execRunLabelsWaits());
    rc = fails != 0;
  }
  if (atomic_load(&engine_faults)) { fprintf(stderr, "engine faults: %u, %s\n", atomic_load(&engine_faults), said); rc = 1; }
  execDrain(ex);
  printf("%s\n", rc ? "FAILED" : "all right");
  return rc;
} }
static void crashed(int sig) {   // where it was, without a debugger
  void *at[48];
  backtrace_symbols_fd(at, backtrace(at, 48), 2);
  signal(sig, SIG_DFL); raise(sig);
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGSEGV, crashed); signal(SIGBUS, crashed);
  return memLimitRc(test_main(argc, argv)); }
