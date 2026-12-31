// test_text_facts_gpu.m: what plays when a line of src/gfx/text_facts.tsv is wrong? The real line of 7bab502958b34831, its bind plan and its slots, through the executor's own calls; two small
// shaders stand for the version of today and the one made with facts. The line is right for the data here. Then every single thing it says is made wrong once: the version of today
// must play each time, and the line must not count as held. GPU, a few ms. Needs XN_GPU_LEASE_HELD=1.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "exec_native_bind.h"
#include "gpu_abi.h"
enum { PAGES = 16, NSLOTS = 40 };
static const uint64_t PLAN = 0xbedb1ef6eef53f68ull;
static const struct { uint8_t kind, user; uint16_t byte; } at[NSLOTS] = {{1, 4, 288}, {1, 4, 320}, {4, 4, 480}, {2, 4, 704}, {2, 4, 800}, {2, 4, 832}, {2, 4, 864}, {2, 4, 896}, {2, 4, 960}, {2, 4, 992}, {2, 4, 1056}, {2, 4, 1088}, {2, 4, 1152}, {2, 4, 1184}, {2, 4, 1216}, {2, 4, 1248}, {2, 4, 1312}, {2, 4, 1344}, {2, 4, 1376}, {2, 4, 1504}, {2, 4, 1664}, {2, 4, 1696}, {2, 4, 1760}, {2, 4, 1824}, {2, 4, 1856}, {2, 4, 1888}, {2, 4, 1984}, {2, 4, 2016}, {1, 4, 2112}, {1, 4, 2144}, {1, 4, 2176}, {1, 4, 2208}, {1, 5, 0}, {1, 5, 32}, {1, 5, 128}, {1, 5, 192}, {1, 5, 224}, {4, 5, 224}, {1, 5, 256}, {1, 5, 288}};
static Mem *mem; static Exec *ex; static uint64_t io;
static NSData *lib[2];
static ExecBindSlot slot[NSLOTS];
static _Atomic uint32_t faults, wanted;
static uint32_t fails, checks;
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; fprintf(stderr, "FAIL "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&faults, 1); }
static void on_fault(void *u, const char *n, const char *d) { (void)u; fprintf(stderr, "engine: %s: %s\n", n ? n : "?", d ? d : ""); atomic_fetch_add(&faults, 1); }
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s\n", what); _exit(MEM_LIMIT_BROKEN); }
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
static void put(uint64_t va, const void *from, size_t n) { uint64_t bad; void *p = memHostBegin(mem, va, n, MEM_W, &bad); if (!p) stop("the guest's memory cannot be used"); memcpy(p, from, n); memHostEnd(mem, va, n); }
static uint32_t get(uint64_t va) { uint64_t bad; const void *p = memHostBegin(mem, va, 4, MEM_R, &bad); if (!p) stop("no result"); uint32_t v; memcpy(&v, p, 4); memHostEnd(mem, va, 4); return v; }
static ExecHandle pipe_of(int kind) {
  char why[160] = "";
  const ExecHandle h = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = lib[kind].bytes, .compute_bytes = lib[kind].length, .group = {64, 1, 1}, .bind_slots = slot, .nbind_slots = NSLOTS, .bind_plan_hash = PLAN}, why);
  if (!h) stop(why);
  return h;
}
static ExecHandle fallback(void *ud, ExecHandle h, int *late) { (void)ud; (void)h; (void)late; return 0; }
static void ask(void *ud, ExecHandle h, const void *proof, uint32_t stages) { (void)ud; (void)h; (void)proof; if (stages == (4u | 0x20000000u)) atomic_fetch_add(&wanted, 1); }
static void free_stream(ExecStream *s, void *c) { (void)c; free(s); }
static uint32_t play(ExecHandle pipe) {   // 1: today's version, 2: the one made with facts, 0: neither
  struct { ExecStream s; ExecOp op; ExecDispatch d; ExecBind b; _Alignas(256) uint32_t up[64]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const uint64_t out = io + MEM_PAGE; const uint32_t zero = 0; put(out, &zero, 4);
  m->up[4] = (uint32_t)(io + 0x1000); m->up[5] = (uint32_t)(io + 0x3000); m->up[8] = (uint32_t)out; m->up[9] = (uint32_t)(out >> 32);
  const ExecStageData user = {.user_at = 0, .user_words = 16};
  m->b = (ExecBind){.geometry = user, .pixel = user, .compute = user, .view_heap = io, .nviews = 1};
  m->d = (ExecDispatch){.pipeline = pipe, .count = {1, 1, 1}};
  m->op = (ExecOp){EXEC_OP_DISPATCH, 0};
  m->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &m->op, .nbinds = 1, .binds = &m->b, .ndispatches = 1, .dispatches = &m->d, .upload = (const uint8_t *)m->up, .upload_bytes = 256, .done = free_stream};
  memLimitCheck();
  if (!execSubmit(ex, 0, &m->s)) stop("a submit was refused");
  execDrain(ex);
  if (atomic_load(&faults)) stop("the engine reports a fault");
  return get(out);
}
static uint64_t held(void) { uint64_t h, a; execNbTextUses(PLAN, &h, &a); return h; }
static uint64_t asked(void) { uint64_t h, a; execNbTextUses(PLAN, &h, &a); return a; }
static void data(const VariantProof *line) {   // tables in which everything the line says is so, and nothing more
  for (uint32_t i = 0; i < NSLOTS; i++) {
    slot[i] = (ExecBindSlot){.user_word = at[i].user, .opcode_class = at[i].kind, .first_byte = at[i].byte};
    const uint64_t va = io + (at[i].user == 4 ? 0x1000u : 0x3000u) + at[i].byte, buf = io + 2 * MEM_PAGE;
    if (at[i].kind == BIND_OP_VIEW) {
      const uint32_t w[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, i + 1u, 1, ~(i + 1u), 0};
      put(va, w, 32);
    } else if (at[i].kind == BIND_OP_CB) {
      uint32_t n = vproofLookupMinBuf(line, (uint16_t)i, 0xffffu, 0u); if (!n) n = 256;
      const uint32_t w[4] = {(uint32_t)buf, (uint32_t)(buf >> 32) | 16u << 16, (n + 15u) / 16u, 0x11014facu};   // slot 37 reads the same words as rows
      put(va, w, 16);
    } else if (at[i].byte != 224) {
      const uint32_t w[4] = {(uint32_t)buf, (uint32_t)(buf >> 32) | 32u << 16, 100, 0x11014facu};
      put(va, w, 16);
    }
  }
  for (uint32_t k = 0; k < 2; k++) { const uint64_t buf = io + 2 * MEM_PAGE; const uint32_t w[4] = {(uint32_t)buf, (uint32_t)(buf >> 32) | 4u << 16, 100, 0x11014facu}; put(io + 0x1000 + (k ? 1920 : 160), w, 16); }
}
static int test_main(char **argv) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_text_facts_gpu, through the queue\n"); return 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  NSString *dir = [@(argv[0]) stringByDeletingLastPathComponent];
  for (int k = 0; k < 2; k++) if (!(lib[k] = [NSData dataWithContentsOfFile:[dir stringByAppendingFormat:@"/text_facts_%d.metallib", k + 1]])) stop("no text_facts_*.metallib beside the program");
  setenv("XNATIVE_HEAVY", "1", 1);   // the whole list
  VariantProof *line = (VariantProof *)(uintptr_t)execNbTextFacts(PLAN, NSLOTS);   // the list in the program; made wrong on purpose below
  if (!line) stop("no line for this plan in text_facts.tsv");
  const VariantProof right = *line;
  MemErr me = MEM_OK; static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) stop("no memory");
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) stop("no pages");
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) stop("no map");
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = 4096, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) stop("no executor");
  mem_limit_idle = limit_idle;
  const ExecOp op = {EXEC_OP_MAP, 0}; const ExecMap mp = {.va = io, .pages = PAGES};
  if (!execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages})) stop("the map was refused");
  execDrain(ex);
  const ExecHandle tex = execTexture(ex, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead, .width = 8, .height = 8, .depth = 1, .levels = 1, .slices = 1, .samples = 1});
  if (!tex) stop("no texture");
  for (uint32_t i = 0; i < NSLOTS; i++) if (at[i].kind == BIND_OP_VIEW && !execViewRow(ex, i + 1u, 1, tex, 0, (vproofBit(right.uint_view_mask, i) ? 75u : vproofBit(right.sint_view_mask, i) ? 76u : 77u) << 20, 0)) stop("no row");
  data(&right);
  execSetNativeBindHooks(ex, fallback, ask, NULL);
  // the line wrong from the start: nobody asks for the version with facts, and today's plays
  line->min_bufs[0].min_bytes += 16u;
  const ExecHandle wrong = pipe_of(0);
  uint32_t v = 0;
  for (int i = 0; i < 5; i++) { v = play(wrong); CHECK(v == 1, "wrong from the start: version %u played", v); }
  CHECK(!atomic_load(&wanted), "wrong from the start, and the version with facts was asked for");
  CHECK(held() == 0 && asked() == 5, "wrong from the start: held %llu of %llu, not 0 of 5", held(), asked());
  printf("a wrong line for 7bab502958b34831: today's version played 5 times, facts held %llu of %llu\n", held(), asked());
  // the line right: asked for once, and it plays as soon as it is there
  *line = right;
  const ExecHandle base = pipe_of(0), facts = pipe_of(1);
  v = play(base); CHECK(v == 1 && atomic_load(&wanted) == 1, "right, not built yet: version %u played, asked for %u times", v, atomic_load(&wanted));
  v = play(base); CHECK(v == 1 && atomic_load(&wanted) == 1, "right, not built yet: version %u, asked for %u times", v, atomic_load(&wanted));
  execInstallSpecializedPipe(ex, base, facts, NULL);
  v = play(base); CHECK(v == 2 && held() == 3, "right: version %u played, held %llu", v, held());
  // then every single thing wrong once, with the version ready to play
  uint32_t planted = 0;
#define PLANT(change, ...) do { *line = right; change; const uint64_t h = held(); v = play(base); planted++; CHECK(v == 1 && held() == h, __VA_ARGS__); *line = right; } while (0)
  for (uint32_t i = 0; i < right.n_min_bufs; i++) PLANT(line->min_bufs[i].min_bytes += right.min_bufs[i].bp_slot == 0xfffeu ? 1u : 32u, "least size %x:%u:%u too large: version %u", right.min_bufs[i].bp_slot, right.min_bufs[i].user_word, right.min_bufs[i].first_byte, v);
  for (uint32_t i = 0; i < NSLOTS; i++) {
    const uint64_t b = 1ull << i;
    if (right.float_view_mask[0] & b) PLANT(line->float_view_mask[0] &= ~b; line->uint_view_mask[0] |= b, "slot %u isn't of whole numbers: version %u", i, v);
    if (right.uint_view_mask[0] & b) PLANT(line->uint_view_mask[0] &= ~b; line->float_view_mask[0] |= b, "slot %u isn't of floats: version %u", i, v);
    if (right.nonnull_mask[0] & b) PLANT(line->null_mask[0] |= b, "slot %u isn't empty: version %u", i, v);
  }
  v = play(base); CHECK(v == 2, "right again: version %u", v);
  // the line right and the game's data other than in the recordings
  { const uint32_t none[8] = {0}; put(io + 0x1000 + 960, none, 32); v = play(base); planted++; CHECK(v == 1, "slot 8 empty: version %u", v); }
  data(&right); v = play(base); CHECK(v == 2, "slot 8 filled again: version %u", v);
  { uint32_t w[4] = {(uint32_t)(io + 2 * MEM_PAGE), (uint32_t)(io >> 32) | 16u << 16, 36, 0x11014facu}; put(io + 0x1000 + 288, w, 16); v = play(base); planted++; CHECK(v == 1, "slot 0 one row too short: version %u", v); }
  data(&right); v = play(base); CHECK(v == 2, "slot 0 long enough again: version %u", v);
  execDrain(ex); mem_limit_idle = NULL; execDestroy(ex); ex = NULL;
  printf("%s: %u of %u checks failed, %u planted faults\n", fails ? "FAILED" : "ALL RIGHT", fails, checks, planted);
  return fails != 0;
} }
int main(int argc, char **argv) { (void)argc; setvbuf(stdout, NULL, _IOLBF, 0); return memLimitRc(test_main(argv)); }
