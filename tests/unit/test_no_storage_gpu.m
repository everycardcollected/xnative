// A draw or dispatch names a texture in a fixed slot while the texture's storage is not there yet. What does it read? On the console: the bytes that
// lie in memory then. On the real GPU, through the executor's calls that the game's side makes. test_no_storage_gpu the orders that have to be right,
// and the planted cases that have to be counted test_no_storage_gpu held a texture with one level, a part of which is due: the parts that are there
// have to show. This one is known to fail. Needs XN_GPU_LEASE_HELD=1. With XNATIVE_ASYNC_COMPUTE=1, the game's setting, which it sets itself.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "mem_limit.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"
#include "gpu_abi.h"
#include "xn_alarm.h"
#include "xn_no_storage.h"
#include "xn_prof.h"
#include "xn_tm.h"
#include "xn_tm_tex.h"

enum { PAGES = 256, VIEW_ROWS = 4096, TEXELS = 64, OWNER_ID = 77 };
enum { UPLOAD, REVIVE, EARLY, WAYS };                  // the ways in which xn_tm_game.c (send) hands conversions over
enum { DISPATCH0, DISPATCH1, DRAW0, SHADERS };         // DISPATCH1: on the compute queue
static const char *const shader_name[] = {"dispatch", "dispatch on the compute queue", "draw"}, *const way_name[] = {"upload", "revive", "early"};
static id<MTLDevice> dev;
static Mem *mem;
static Exec *ex;
static ExecHandle looker, drawer, target;
static uint64_t io;
static uint32_t fails, checks, next_row = 1, next_out;
static _Atomic uint32_t engine_faults, due_now;
static char engine_said[256];
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said); if (ex) { execGate(ex, 0); execDrain(ex); } _exit(MEM_LIMIT_BROKEN); }
static int limit_idle(uint64_t ns) { execGate(ex, 0); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; fprintf(stderr, "FAIL "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
static void *guest(uint64_t va, size_t n, int how) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, how, &bad);
  if (!p) stop("the guest's memory cannot be used");
  return p;
}
static uint32_t say_due(void *ctx, uint32_t id) { (void)ctx; return id == OWNER_ID ? atomic_load(&due_now) : 0; }

// The resolver takes an address whose lower half is below 0x1000 for an empty table, so the descriptors start behind that.
static uint64_t desc_va(uint32_t row) { return io + 0x1000 + row * 32ull; }
// io: page 0 the descriptors, page 1 the results, page 2 labels, from page 16 on the textures' bytes.
typedef struct { XnTmTex *t; TexLayout l; ExecHandle h; uint64_t va; uint32_t row, want, levels, by_level; } T;
static T make(uint32_t w, uint32_t h, uint32_t levels, uint32_t want) {
  T x = {.va = io + 16 * MEM_PAGE, .want = want, .levels = levels};
  char why[96] = "";
  const TexDesc d = {.format = 71, .dimension = 2, .width = w, .height = h, .depth = 1, .levels = levels, .slices = 1, .samples = 1, .mode = 27};
  if (texLayout(&d, &x.l, why) != TEX_OK || !(x.t = xnTmTexMake(&d, why))) stop(why);
  if (x.l.bytes > (PAGES - 16) * (uint64_t)MEM_PAGE) stop("the texture is too large");
  const uint64_t v = want * 0x10001ull;                // BC1: both ends the same, all indices 0
  uint8_t *p = guest(x.va, x.l.bytes, MEM_W);
  for (uint64_t i = 0; i < x.l.bytes; i += 8) memcpy(p + i, &v, 8);
  memHostEnd(mem, x.va, x.l.bytes);
  TexFormat f;
  if (texFormat(71, &f, why) != TEX_OK) stop(why);
  const ExecTextureDesc td = {.format = f.metal, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, .width = w, .height = h, .depth = 1, .levels = levels, .slices = 1, .samples = 1};
  x.h = execTextureLazyByLevel(ex, &td);
  x.by_level = x.h != 0;
  if (!x.h && (x.h = execTextureLazy(ex, &td))) execTexturePlace(x.h);
  if (!x.h) stop("no texture");
  if (x.by_level) { execTextureId(x.h, OWNER_ID); execTextureFirst(ex, x.h, 0, 0); }
  x.row = next_row++;
  if (!execViewRow(ex, x.row, 1, x.h, 0, 0, 0)) stop("no row");
  const uint32_t desc[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, x.row, 1, ~x.row, 0};
  if (desc_va(x.row + 1) > io + MEM_PAGE) stop("no room for a descriptor");
  memcpy(guest(desc_va(x.row), 32, MEM_W), desc, 32);
  memHostEnd(mem, desc_va(x.row), 32);
  return x;
}
static void drop(T *x) { execRowReleaseAfterQueued(ex, x->row); execReleaseAfterQueued(ex, x->h); execDrain(ex); xnTmTexFree(x->t); }
// half: 0 all bytes, 1 the first half, 2 the second.
static void convert(const T *x, int way, int half) {
  static GpuConvertJob j[4096];
  const uint64_t mid = x->l.bytes / 2 / 65536 * 65536;
  const XnTmRange r = {.id = OWNER_ID, .handle = x->h, .va = x->va, .lo = half == 2 ? mid : 0, .hi = half == 1 ? mid : x->l.bytes, .mips = (1u << x->levels) - 1};
  const uint32_t n = xnTmTexJobs(x->t, &r, 0, j, 4096);
  if (!n || n > 4096 || r.lo >= r.hi) stop("no conversions, or too many");
  if (way == REVIVE) execConvertMaintRevive(ex, j, n); else if (way == EARLY) execConvertMaintEarlyRo(ex, j, n); else execConvertMaintUpload(ex, j, n);
}
typedef struct { uint32_t right, zero, wrong, sample; } Seen;
static void free_stream(ExecStream *s, void *ctx) { (void)ctx; free(s); }
static uint64_t look(const T *x, int shader) {         // hands it over; the result is there after a drain
  typedef struct { uint32_t desc_lo, want; uint64_t out_va; } Look;
  struct { ExecStream s; ExecOp op; ExecDispatch d; ExecDraw w; ExecPass p; ExecRaster r; ExecBind b; _Alignas(256) uint8_t up[256]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const uint64_t out = io + MEM_PAGE + next_out++ % 1024 * 16;
  memset(guest(out, 16, MEM_W), 0, 16);
  memHostEnd(mem, out, 16);
  const Look k = {(uint32_t)desc_va(x->row), x->want, out};
  memcpy(m->up, &k, sizeof k);
  const ExecStageData user = {.user_at = 0, .user_words = sizeof k / 4};
  m->b = (ExecBind){.geometry = user, .pixel = user, .compute = user, .view_heap = io, .nviews = 1};
  m->d = (ExecDispatch){.pipeline = looker, .count = {1, 1, 1}};
  m->w = (ExecDraw){.pipeline = drawer, .count = {3}, .instances = 1};
  m->p = (ExecPass){.color[0] = {.texture = target, .load = EXEC_CLEAR}, .width = 8, .height = 8, .layers = 1, .draws = 1};
  m->r = (ExecRaster){.viewport = {0, 0, 8, 8, 0, 1}, .scissor = {0, 0, 8, 8}, .depth_bounds = {0, 1}, .topology = 4, .depth_clip = 1, .shading_rate = {1, 1}};
  m->op = (ExecOp){shader == DRAW0 ? EXEC_OP_PASS : EXEC_OP_DISPATCH, 0};
  m->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &m->op, .nbinds = 1, .binds = &m->b, .upload = m->up, .upload_bytes = 256, .done = free_stream};
  if (shader == DRAW0) { m->s.npasses = 1; m->s.passes = &m->p; m->s.ndraws = 1; m->s.draws = &m->w; m->s.nrasters = 1; m->s.rasters = &m->r; }
  else { m->s.ndispatches = 1; m->s.dispatches = &m->d; }
  memLimitCheck();
  if (!execSubmit(ex, shader == DISPATCH1, &m->s)) stop("a submit was refused");
  return out;
}
static Seen seen(uint64_t out) {
  Seen s;
  execDrain(ex);
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  memcpy(&s, guest(out, sizeof s, MEM_R), sizeof s);
  memHostEnd(mem, out, sizeof s);
  if (s.right + s.zero + s.wrong != TEXELS) { fprintf(stderr, "%u + %u + %u texels\n", s.right, s.zero, s.wrong); stop("a look did not read its texels"); }
  return s;
}
static XnNoStorages *counts(void) {                    // the executor's own
  id engine = (__bridge id)execDevOf(ex);
  Ivar iv = class_getInstanceVariable(object_getClass(engine), "noStorage");
  if (!iv) stop("the counter was not found");
  return (XnNoStorages *)((uint8_t *)(__bridge void *)engine + ivar_getOffset(iv));
}
static uint64_t alarmed(const char *kind) {
  XnAlarmState s;
  xnAlarmGet(XN_ALARM_EMPTY_BINDING, &s);
  for (uint32_t i = 0; i < s.nkinds; i++) if (!strcmp(s.kinds[i].kind, kind)) return s.kinds[i].bad;
  return 0;
}
static void frame(void) { xnProfNoteFrame(xnProf3dFrame() + 1, 1000); }

// The texture is made and named, its conversions are queued, and the look is handed over behind them, all before the executor has come
// to any of it (gate), or while it works (no gate).
static void behind_its_upload(uint32_t w, uint32_t h, uint32_t levels, int way, int shader, int gate) {
  static uint32_t colour = 0x0841;
  colour = (colour * 5 + 0x1235) & 0xffff; if (!colour) colour = 1;
  const uint64_t was = atomic_load(&counts()->binds);
  if (gate) execGate(ex, 1);
  T x = make(w, h, levels, colour);
  convert(&x, way, 0);
  const uint64_t out = look(&x, shader);
  if (gate) execGate(ex, 0);
  const Seen s = seen(out);
  CHECK(s.right == TEXELS, "%ux%u, %u levels, %s, %s%s: %u texels right, %u zero, %u wrong (%x)", w, h, levels, way_name[way], shader_name[shader], gate ? ", all queued at once" : "", s.right, s.zero, s.wrong, s.sample);
  CHECK(atomic_load(&counts()->binds) == was, "%ux%u, %s, %s: counted as a stand-in", w, h, way_name[way], shader_name[shader]);
  drop(&x);
}
// Planted: nothing was ever queued for the texture. It reads as zero, and each binding is counted, with its name and its frames.
static void never_filled(uint32_t w, uint32_t h, uint32_t levels, int shader) {
  static const char kind[] = "texture without storage yet: a stand-in";
  const uint64_t was = atomic_load(&counts()->binds), alarm = alarmed(kind);
  T x = make(w, h, levels, 0x1234);
  const uint64_t f = xnProf3dFrame();
  Seen s = seen(look(&x, shader));
  CHECK(s.zero == TEXELS, "planted, %s: %u texels zero", shader_name[shader], s.zero);
  frame(); frame();
  (void)look(&x, shader); (void)look(&x, shader);      // two in one ticket, or one each: both count
  execDrain(ex);
  const XnNoStorage *r = xnNoStorageOf(counts(), x.h, 0);
  CHECK(atomic_load(&counts()->binds) == was + 3, "planted, %s: %llu bindings counted, not 3", shader_name[shader], atomic_load(&counts()->binds) - was);
  CHECK(alarmed(kind) == alarm + 3, "planted, %s: the alarm counts %llu", shader_name[shader], alarmed(kind) - alarm);
  CHECK(r && r->width == w && r->height == h && r->binds[XN_NOST_NONE] == 3 && r->first == f && r->last == f + 2 && !atomic_load(&r->shown) && r->shader && r->stage == (shader == DRAW0 ? 1u : 2u),
        "planted, %s: the record is wrong", shader_name[shader]);
  frame();
  convert(&x, REVIVE, 0);
  s = seen(look(&x, shader));
  CHECK(s.right == TEXELS && r && atomic_load(&r->shown) == f + 4 && atomic_load(&counts()->binds) == was + 3, "planted, %s, then filled: %u texels right, shown %llu", shader_name[shader], s.right, r ? atomic_load(&r->shown) : 0);
  drop(&x);
}
// One level, by level; half of it is converted, and the owner says that the other half is due: it has a page, or an edit in a queue that
// waits brings one. The console reads what has a page. must: the half that is there has to show.
static void held(int shader, int must) {
  const uint64_t was = atomic_load(&counts()->binds);
  T x = make(2048, 1024, 1, 0x4321);
  if (!x.by_level) stop("the texture is not made by level");
  atomic_store(&due_now, 1);
  convert(&x, UPLOAD, 1);
  Seen s = seen(look(&x, shader));
  printf("half there, half due, %s: %u texels right, %u zero, %u wrong; %llu bindings of a stand-in counted\n", shader_name[shader], s.right, s.zero, s.wrong, atomic_load(&counts()->binds) - was);
  if (must) CHECK(s.right && !s.wrong, "half there, half due, %s: nothing of the half that is there shows", shader_name[shader]);
  else {
    const XnNoStorage *r = xnNoStorageOf(counts(), x.h, 0);
    CHECK(s.right || (r && r->binds[XN_NOST_HELD] == 1), "half there, half due, %s: a stand-in, and it is not counted", shader_name[shader]);
  }
  atomic_store(&due_now, 0);
  convert(&x, UPLOAD, 2);
  frame();
  s = seen(look(&x, shader));
  CHECK(s.right == TEXELS, "the other half came, %s: %u texels right", shader_name[shader], s.right);
  drop(&x);
}
static int test_main(int argc, char **argv) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1") || argc > 2 || (argc == 2 && strcmp(argv[1], "held"))) { fprintf(stderr, "usage: XN_GPU_LEASE_HELD=1 test_no_storage_gpu [held], through xn_lock.py gpu\n"); return 2; }
  setenv("XNATIVE_ASYNC_COMPUTE", "1", 1);
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 2048);
  NSString *dir = [@(argv[0]) stringByDeletingLastPathComponent];
  NSData *cs = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"no_storage_0.metallib"]], *vs = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"no_storage_1.metallib"]],
         *ps = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"no_storage_2.metallib"]];
  if (!cs || !vs || !ps) { fprintf(stderr, "no no_storage_*.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) return MEM_LIMIT_BROKEN;
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) return MEM_LIMIT_BROKEN;
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) return MEM_LIMIT_BROKEN;
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = VIEW_ROWS, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) return MEM_LIMIT_BROKEN;
  mem_limit_idle = limit_idle;
  execSetQueueType(ex, 1, EXEC_QUEUE_COMPUTE);
  execKernels(ex, texKernelSource());
  const ExecOp op = {EXEC_OP_MAP, 0};
  const ExecMap mp = {.va = io, .pages = PAGES};
  if (!execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = pages})) stop("the map was refused");
  execDrain(ex);
  char why[160] = "";
  const ExecBindSlot slot = {.user_word = 0, .space = 0, .opcode_class = 2 /* BIND_OP_VIEW */, .first_byte = 0};
  looker = execPipeline(ex, &(ExecPipelineDesc){.compute_lib = cs.bytes, .compute_bytes = cs.length, .group = {8, 8, 1}, .bind_slots = &slot, .nbind_slots = 1, .bind_plan_hash = 1}, why);
  if (!looker) stop(why);
  drawer = execPipeline(ex, &(ExecPipelineDesc){.geometry_lib = vs.bytes, .geometry_bytes = vs.length, .pixel_lib = ps.bytes, .pixel_bytes = ps.length, .targets = 1, .format = {MTLPixelFormatRGBA8Unorm},
                                               .samples = 1, .write_mask = {15}, .pixel_bind_slots = &slot, .npixel_bind_slots = 1, .pixel_bind_plan_hash = 2, .guest_hash = {kXnWatched[0].hash, 5}}, why);
  if (!drawer) stop(why);
  target = execTexture(ex, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2D, .usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, .width = 8, .height = 8, .depth = 1, .levels = 1, .slices = 1, .samples = 1});
  if (!target || !execPlacesStart(ex)) stop("no target, or no places");
  execLevelsDue(ex, say_due, NULL);
  frame();
  uint32_t draws = 0;
  if (argc == 2) for (int s = 0; s < SHADERS; s++) held(s, 1);
  else {
    static const struct { uint32_t w, h, levels; } size[] = {{128, 128, 1}, {128, 128, 8}, {2048, 1024, 1}, {2048, 1024, 12}};   // the last two are made by level
    for (uint32_t i = 0; i < 4; i++) for (int way = 0; way < WAYS; way++) for (int s = 0; s < SHADERS; s++) for (int gate = 0; gate < 2; gate++) for (int again = 0; again < 3; again++) {
      behind_its_upload(size[i].w, size[i].h, size[i].levels, way, s, gate);
      draws += s == DRAW0;
    }
    for (uint32_t i = 0; i < 4; i += 2) for (int s = 0; s < SHADERS; s++) { never_filled(size[i].w, size[i].h, size[i].levels, s); draws += s == DRAW0 ? 4 : 0; }
    for (int s = 0; s < SHADERS; s++) { held(s, 0); draws += s == DRAW0 ? 2 : 0; }
    id engine = (__bridge id)execDevOf(ex);
    Ivar iv = class_getInstanceVariable(object_getClass(engine), "watched");
    if (!iv) stop("the draw counts were not found");
    const XnWatched *w = (const XnWatched *)((uint8_t *)(__bridge void *)engine + ivar_getOffset(iv));
    CHECK(w[0].asked == draws && w[0].encoded == draws && w[0].instances == draws && !w[1].asked, "draws of the first watched vertex shader: %llu asked, %llu encoded, not %u; of the second %llu", w[0].asked, w[0].encoded, draws, w[1].asked);
  }
  execNoStorageSay(ex, 4);
  execLevelsDue(ex, NULL, NULL);
  execReleaseAfterQueued(ex, target);
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  (void)execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  memLimitReport();
  printf("%s: %u of %u checks failed\n", fails ? "FAILED" : "ALL RIGHT", fails, checks);
  return fails != 0;
} }
int main(int argc, char **argv) { setvbuf(stdout, NULL, _IOLBF, 0); return memLimitRc(test_main(argc, argv)); }
