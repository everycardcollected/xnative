// XN_TEXMEM_SKIP_ZERO on the real GPU. The heaps are filled with a pattern, then textures are made in them by conversion
// calls that bring all, a part, or nothing usable of their levels. Then every block of every level, slice and depth is read back: what a job
// brought must be there, all else must be zero, and the pattern nowhere. The answer is worked out on the CPU from the jobs themselves.
//
// Shapes: whole and partial tiles, sizes that end inside a block, all small levels down to 1 x 1 that share a tile, slices, cube, depth,
// block-compressed and plain, tiled and linear. Calls: all jobs; one missing; half; a level or a slice missing; a range that cuts through tiles; a job
// that is refused before the call or inside it; level by level; two textures in one call. After each partial one the rest comes.
// Order: dispatches that read a level before, between and behind its uploads, all queued at once.
// Each once with the switch off and on, and with direct writing and with copies. Faults: tests/places/skip_zero_mutants.py; with -DFILL_REFUSE
// (only there) the engine also refuses a job behind the decision, in the middle of the call.
//
// Safety: the test touches a heap only when the engine has nothing on the GPU, waits for its own command buffers, and holds every heap it
// touches, which is on its own residency list. At most 1 GiB. Needs XN_GPU_LEASE_HELD=1.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "tex.h"
#include "tex_internal.h"
#include "exec.h"
#include "exec_dev.h"
#include "gpu_abi.h"
#include "xn_prof.h"
#include "xn_texmem_parts.h"
#include "xn_tm.h"
#include "xn_tm_direct.h"
#include "xn_tm_tex.h"
#ifdef FILL_REFUSE
extern uint32_t g_fill_refuse_at;   // the fault's: the n-th job from now on is refused when it is encoded
#endif

enum { PAGES = 256, VIEW_ROWS = 4096, TEXELS = 64, OWNER_ID = 77, JOBS = 8192, PATTERN = 0xE5, HEAPS = 12 };
static const uint64_t kBack = 24ull << 20;
static id<MTLDevice> dev;
static id<MTLCommandQueue> own;                        // the test's; nothing of the engine runs when it is used
static id<MTLResidencySet> own_set;
static id<MTLBuffer> back;
static id<MTLHeap> heaps[HEAPS];
static uint32_t nheaps;
static Mem *mem;
static Exec *ex;
static ExecHandle looker;
static uint64_t io;
static uint32_t fails, checks, next_row = 1, next_out, cases, again;
static uint64_t blocks_right, blocks_zero, left_out;
static _Atomic uint32_t engine_faults, engine_failed;
static char engine_said[256];
static int skip_zero, direct;
static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 11) % n); }
static uint32_t at(uint32_t n, uint32_t m) { return n >> m ? n >> m : 1; }
uint32_t xnTexmemParts(void) { return (XN_TEXMEM_PARTS & ~(uint32_t)XN_TEXMEM_SKIP_ZERO) | (skip_zero ? XN_TEXMEM_SKIP_ZERO : 0); }   // read at execCreate
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_failed, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static const char *now_shape = "none", *now_call = "none", *now_step = "the start";   // for stop()
static _Noreturn void stop(const char *what) {
  fprintf(stderr, "STOP: %s; skipzero %s, %s; shape: %s; call: %s; step: %s; case %u; engine: %s\n", what, skip_zero ? "on" : "off", direct ? "direct" : "copies", now_shape, now_call, now_step, cases,
          engine_said[0] ? engine_said : "nothing");
  if (ex) { execGate(ex, 0); execDrain(ex); } _exit(MEM_LIMIT_BROKEN); }
static int limit_idle(uint64_t ns) { execGate(ex, 0); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
#define CHECK(x, ...) do { checks++; if (!(x) && fails++ < 40) { fprintf(stderr, "FAIL skipzero %s, %s: ", skip_zero ? "on" : "off", direct ? "direct" : "copies"); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
static void *guest(uint64_t va, size_t n, int how) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, how, &bad);
  if (!p) stop("the guest's memory cannot be used");
  return p;
}
static void no_faults(const char *what) { if (atomic_load(&engine_faults) || atomic_load(&engine_failed)) { fprintf(stderr, "%s: ", what); stop("the engine reports a fault"); } }

// a texture, and on the CPU: which guest bytes each of its blocks comes from, and which blocks have come
typedef struct { const char *name; uint32_t format, dim, type, w, h, d, levels, slices, mode, writes; } Shape;
static const Shape around = {"BC1, read around its uploads", 71, 2, MTLTextureType2D, 1028, 516, 1, 3, 1, 27, 0};
static const Shape shapes[] = {
  {"BC1, whole tiles, few levels", 71, 2, MTLTextureType2D, 1024, 512, 1, 2, 1, 27, 0},
  {"BC1, large, by level", 71, 2, MTLTextureType2D, 2048, 1024, 1, 12, 1, 27, 0},
  {"BC7, large, by level, partial tiles", 98, 2, MTLTextureType2D, 1300, 900, 1, 11, 1, 27, 0},
  {"BC7, ends inside a block, to 1 x 1", 98, 2, MTLTextureType2D, 259, 131, 1, 9, 1, 27, 0},
  {"BC1, ends inside a block, to 1 x 1", 72, 2, MTLTextureType2D, 517, 1030, 1, 11, 1, 27, 0},
  {"BC3, only small levels", 77, 2, MTLTextureType2D, 16, 16, 1, 5, 1, 27, 0},
  {"BC5, slices", 83, 2, MTLTextureType2DArray, 260, 260, 1, 9, 5, 27, 0},
  {"BC4, cube", 80, 2, MTLTextureTypeCube, 128, 128, 1, 8, 6, 27, 0},
  {"RGBA8, to 1 x 1", 28, 2, MTLTextureType2D, 300, 200, 1, 9, 1, 27, 0},
  {"RGBA8, can be written, to 1 x 1", 28, 2, MTLTextureType2D, 300, 200, 1, 9, 1, 27, 1},
  {"RGBA16F, slices, can be written", 10, 2, MTLTextureType2DArray, 130, 70, 1, 8, 3, 27, 1},
  {"R8, odd size", 61, 2, MTLTextureType2D, 77, 45, 1, 7, 1, 27, 0},
  {"R16F, odd size, can be written", 54, 2, MTLTextureType2D, 99, 33, 1, 7, 1, 27, 1},
  {"RGBA8, linear", 28, 2, MTLTextureType2D, 333, 65, 1, 1, 1, 0, 0},
  {"BC1, linear", 71, 2, MTLTextureType2D, 260, 132, 1, 1, 1, 0, 0},
  {"BC1, depth", 71, 3, MTLTextureType3D, 68, 36, 9, 7, 1, 9, 0},
  {"RGBA8, depth", 28, 3, MTLTextureType3D, 40, 30, 20, 6, 1, 9, 0},
};
enum { SHAPES = sizeof shapes / sizeof *shapes };
typedef struct { const Shape *s; TexDesc desc; TexLayout l; TexFormat f; XnTmTex *t; ExecHandle h; uint64_t va; uint32_t blocks, first[16]; uint32_t *from; uint8_t *came, *src; GpuConvertJob *job; uint32_t n; } T;
static uint32_t blocks_x(const T *x, uint32_t m) { return (at(x->s->w, m) + x->f.block_w - 1u) / x->f.block_w; }
static uint32_t blocks_y(const T *x, uint32_t m) { return (at(x->s->h, m) + x->f.block_h - 1u) / x->f.block_h; }
static uint32_t layers(const T *x, uint32_t m) { return x->s->slices * at(x->s->d, m); }
static T plan(const Shape *s, uint64_t va, uint64_t room) {
  T x = {.s = s, .va = va};
  now_shape = s->name; now_step = "the layout";
  char why[96] = "";
  const uint32_t modes[] = {s->mode, 27, 25, 24, 9, 5};
  int ok = 0;
  for (uint32_t i = 0; i < sizeof modes / sizeof *modes && !ok; i++) {
    x.desc = (TexDesc){.format = s->format, .dimension = s->dim, .width = s->w, .height = s->h, .depth = s->d, .levels = s->levels, .slices = s->slices, .samples = 1, .mode = modes[i]};
    ok = texLayout(&x.desc, &x.l, why) == TEX_OK && (x.t = xnTmTexMake(&x.desc, why)) != NULL;
    if (!ok && s->mode == 0) break;
  }
  if (!ok || texFormat(s->format, &x.f, why) != TEX_OK) { fprintf(stderr, "%s: ", s->name); stop(why); }
  if (x.l.bytes > room) { fprintf(stderr, "%s: ", s->name); stop("the texture is too large"); }
  for (uint32_t m = 0; m < s->levels; m++) { x.first[m] = x.blocks; x.blocks += blocks_x(&x, m) * blocks_y(&x, m) * layers(&x, m); }
  x.from = malloc(x.blocks * 4ull); x.came = calloc(x.blocks, 1); x.src = malloc(x.l.bytes); x.job = malloc(JOBS * sizeof *x.job);
  uint8_t *where = malloc(x.l.bytes), *rows = malloc(x.blocks * (uint64_t)x.f.bytes);
  if (!x.from || !x.came || !x.src || !x.job || !where || !rows) stop("no memory");
  const uint32_t b = x.f.bytes;
  if (b >= 4) for (uint64_t i = 0; i + b <= x.l.bytes; i += b) { const uint32_t v = (uint32_t)i; memcpy(where + i, &v, 4); }
  for (uint32_t m = 0; m < s->levels; m++)
    for (uint32_t k = 0; k < s->slices; k++) {
      const uint32_t w = blocks_x(&x, m), h = blocks_y(&x, m), d = at(s->d, m), n = w * h * d;
      uint32_t *to = x.from + x.first[m] + k * n;
      if (b >= 4) {
        if (texUntile(&x.desc, &x.l, 0, m + k * s->levels, where, rows, (size_t)w * b) != TEX_OK) stop("no way from the tiles");
        for (uint32_t i = 0; i < n; i++) memcpy(&to[i], rows + (uint64_t)i * b, 4);
      } else for (uint32_t i = 0; i < n; i++) to[i] = (uint32_t)texTexel(&x.desc, &x.l, 0, m + k * s->levels, i % w, i / w % h, i / w / h);
      for (uint32_t i = 0; i < n; i++) if ((uint64_t)to[i] + b > x.l.bytes) stop("a block lies outside of its texture");
    }
  free(where); free(rows);
  return x;
}
static void bytes_new(T *x) {                          // other bytes for each case, none of them zero or the pattern
  for (uint64_t i = 0; i < x->l.bytes; i++) x->src[i] = (uint8_t)(1u + rnd(200));
  memcpy(guest(x->va, x->l.bytes, MEM_W), x->src, x->l.bytes);
  memHostEnd(mem, x->va, x->l.bytes);
}
static void make(T *x) {
  const Shape *s = x->s;
  const ExecTextureDesc td = {.format = x->f.metal, .type = s->type, .width = s->w, .height = s->h, .depth = s->d, .levels = s->levels, .slices = s->slices, .samples = 1,
    .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView | (s->writes ? MTLTextureUsageShaderWrite : 0u)};
  if (!(x->h = execTextureLazyByLevel(ex, &td))) {     // too small for that, or plain
    if (!(x->h = execTextureLazy(ex, &td))) stop("no texture");
    execTexturePlace(x->h);
  }
  execTextureId(x->h, OWNER_ID); execTextureFirst(ex, x->h, 0, 0);
  memset(x->came, 0, x->blocks);
}
static uint32_t jobs_of(T *x, uint64_t lo, uint64_t hi) {
  const XnTmRange r = {.id = OWNER_ID, .handle = x->h, .va = x->va, .lo = lo, .hi = hi, .mips = UINT32_MAX};
  x->n = xnTmTexJobs(x->t, &r, 0, x->job, JOBS);
  if (x->n > JOBS) stop("too many conversions");
  return x->n;
}
static int maybe;                                      // the call broke off: what its jobs bring may be there or zero
static void comes(T *x, const GpuConvertJob *j) {      // what this job brings
  const uint32_t w = blocks_x(x, j->level), h = blocks_y(x, j->level), x0 = j->param[6] & 65535, y0 = j->param[6] >> 16, x1 = x0 + (j->param[7] & 65535), y1 = y0 + (j->param[7] >> 16);
  if (j->level >= x->s->levels || j->slice >= layers(x, j->level)) stop("a job for something the texture does not have");
  const uint64_t lo = j->va - x->va, hi = lo + j->bytes;
  for (uint32_t b = y0; b < y1 && b < h; b++)
    for (uint32_t a = x0; a < x1 && a < w; a++) {
      const uint32_t i = x->first[j->level] + (j->slice * h + b) * w + a;
      if (x->from[i] >= lo && x->from[i] + (uint64_t)x->f.bytes <= hi) x->came[i] = maybe ? 2 : 1;
    }
}

// A level of a plain format that comes in several pieces is zeroed all the same (XN_FILL_PLAIN): Metal may hold it compressed.
static int pieces(const T *x) {
  if (x->f.block_w > 1) return 0;
  for (uint32_t i = 0; i < x->n; i++) for (uint32_t k = 0; k < i; k++) if (x->job[i].level == x->job[k].level && x->job[i].slice == x->job[k].slice) return 1;
  return 0;
}
// Without the GPU: does the CPU's answer fit the jobs? All jobs together must bring every block.
static int plans(void) {
  int bad = 0;
  for (uint32_t i = 0; i <= SHAPES; i++) {
    const Shape *s = i < SHAPES ? &shapes[i] : &around;
    T x = plan(s, 1ull << 32, i < SHAPES ? (PAGES - 16) * (uint64_t)MEM_PAGE : 1ull << 20);
    x.h = 1;
    const uint32_t n = jobs_of(&x, 0, x.l.bytes);
    uint32_t none = 0, parts = 0;
    for (uint32_t k = 0; k < n; k++) { comes(&x, &x.job[k]); parts += !(x.job[k].param[5] & 1); }
    for (uint32_t k = 0; k < x.blocks; k++) none += !x.came[k];
    printf("%-40s mode %2u, %8llu bytes, %5u jobs, %u of them parts, %s, %u of %u blocks without a job\n", s->name, x.desc.mode, x.l.bytes, n, parts, pieces(&x) ? "in pieces" : "whole", none, x.blocks);
    uint32_t whole_cuts = 0, part_cuts = 0;            // jobs of ranges that end inside the texture: with their whole rectangle, and without
    for (uint64_t lo = 0; lo < x.l.bytes; lo += 65536)
      for (uint32_t k = jobs_of(&x, lo, MIN(lo + 65536, x.l.bytes)); k--;) if (x.job[k].param[5] & 1) whole_cuts++; else part_cuts++;
    printf("    cut: %u jobs that write their whole rectangle, %u that do not\n", whole_cuts, part_cuts);
    bad |= !n || none || parts || x.blocks * (uint64_t)x.f.bytes > kBack;
    xnTmTexFree(x.t); free(x.from); free(x.came); free(x.src); free(x.job);
  }
  return bad;
}

// the heaps
static void tick(void) {                               // a ticket that uses no texture: with its end, what was let go before is free
  const ExecOp op = {EXEC_OP_LABEL, 0};
  const ExecLabel lb = {.va = io + 2 * MEM_PAGE, .value = 1, .bytes = 4};
  if (!execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nlabels = 1, .labels = &lb})) stop("a label was refused");
  execDrain(ex);
  xnProfNoteFrame(xnProf3dFrame() + 1, 1000);
}
static id<MTLTexture> metal_of(const T *x) {
  const ExecObject *o = execObject(x->h);
  return o && !execTextureIsLazy(x->h) && o->object ? (__bridge id<MTLTexture>)o->object : nil;
}
static int known(id<MTLHeap> h) { for (uint32_t i = 0; i < nheaps; i++) if (heaps[i] == h) return 1; return 0; }
static int know(const T *x) {                          // 0: its heap had no pattern, so the case says nothing
  id<MTLTexture> t = metal_of(x);
  if (!t) stop("the texture has no storage");
  if (!t.heap) stop("the texture lies in no shared heap");
  if (known(t.heap)) return 1;
  if (nheaps == HEAPS) stop("too many heaps");
  heaps[nheaps++] = t.heap;
  [own_set addAllocation:t.heap]; [own_set commit]; [own_set requestResidency];
  return 0;
}
static void run_own(id<MTLCommandBuffer> cb) {
  [cb commit]; [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) stop("the test's own command buffer failed");
}
// The engine keeps its last 64 views for writing parts of plain textures (nonbcWrCache), and each keeps its texture's place, also after the release.
// 64 newer ones, of a texture outside of the heaps, push them out.
static uint32_t pushed_out;
static void views_out(void) {
  static const Shape s = {"64 slices outside of the heaps", 28, 2, MTLTextureType2DArray, 16, 16, 1, 1, 64, 0, 1};
  const char *const shape = now_shape, *const step = now_step;
  T x = plan(&s, io + 16 * MEM_PAGE, (PAGES - 16) * (uint64_t)MEM_PAGE);
  bytes_new(&x);
  const ExecTextureDesc td = {.format = x.f.metal, .type = s.type, .width = s.w, .height = s.h, .depth = 1, .levels = 1, .slices = s.slices, .samples = 1,
    .usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView};
  if (!(x.h = execTextureLazy(ex, &td))) stop("no texture");
  if (jobs_of(&x, 0, x.l.bytes) < 64) stop("too few conversions to push out the views");
  for (uint32_t i = 0; i < x.n; i++) x.job[i].param[5] &= ~1u;   // a part of its slice, as far as the engine knows
  execConvertMaintUpload(ex, x.job, x.n);
  execDrain(ex);
  no_faults("pushing out the views");
  execReleaseAfterQueued(ex, x.h);
  execDrain(ex);
  xnTmTexFree(x.t); free(x.from); free(x.came); free(x.src); free(x.job);
  pushed_out++;
  now_shape = shape; now_step = step;
}
static void all_free(uint64_t left) {
  ExecPlacesStats p = {0};
  for (int i = 0; i < 2000; i++) {
    tick(); execPlacesLook(ex);
    if (!execPlacesStats(ex, &p)) stop("no places");
    if (p.places <= left && !p.waiting_bytes) return;
    if (i == 20) views_out();
    usleep(500);
  }
  fprintf(stderr, "%llu places, %llu bytes in them, %llu bytes waiting\n", p.places, p.place_bytes, p.waiting_bytes);
  stop("places are still in use long after the last texture went");
}
static void pattern(uint64_t left) { @autoreleasepool {   // all of every heap that is known. The anchor's texture is overwritten too; nobody reads it
  all_free(left);
  memLimitCheck();
  if (!nheaps) return;
  id<MTLCommandBuffer> cb = [own commandBuffer];
  id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
  for (uint32_t i = 0; i < nheaps; i++) {
    id<MTLBuffer> over = [heaps[i] newBufferWithLength:heaps[i].size options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked offset:0];
    if (!over) stop("no buffer over a heap");
    [e fillBuffer:over range:NSMakeRange(0, over.length) value:PATTERN];
  }
  [e endEncoding];
  run_own(cb);
} }
static void drop(T *x) { if (x->h) { execReleaseAfterQueued(ex, x->h); x->h = 0; } execDrain(ex); }

// every block
static void look_at_all(const T *x, const char *what) { @autoreleasepool {
  now_step = what;
  execDrain(ex);
  id<MTLTexture> t = metal_of(x);
  if (!t) stop("the texture has no storage any more");
  // A texture by level starts with the finest level that its conversions bring (levels_need); finer ones have no storage, and no row shows them.
  const uint32_t held = x->s->levels - (uint32_t)t.mipmapLevelCount, b = x->f.bytes;
  if (held >= x->s->levels || held != (execTextureHeld(x->h) == UINT32_MAX ? 0 : execTextureHeld(x->h))) stop("the texture does not hold the levels it says");
  uint32_t lost = 0;
  for (uint32_t i = 0; i < x->first[held]; i++) lost += x->came[i] == 1;
  CHECK(!lost, "%s, %s: %u blocks were brought for levels that are not held (first held: %u)", x->s->name, what, lost, held);
  left_out += held;
  const uint64_t all = x->blocks * (uint64_t)b;
  if (all > kBack) stop("the buffer to read into is too small");
  id<MTLCommandBuffer> cb = [own commandBuffer];
  id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
  [e fillBuffer:back range:NSMakeRange(0, (all + 15) & ~15ull) value:0x3C];
  for (uint32_t m = held; m < x->s->levels; m++) {
    const uint32_t w = blocks_x(x, m), h = blocks_y(x, m), n = layers(x, m);
    for (uint32_t k = 0; k < n; k++)
      [e copyFromTexture:t sourceSlice:x->s->dim == 3 ? 0 : k sourceLevel:m - held sourceOrigin:MTLOriginMake(0, 0, x->s->dim == 3 ? k : 0) sourceSize:MTLSizeMake(at(x->s->w, m), at(x->s->h, m), 1)
                toBuffer:back destinationOffset:(x->first[m] + (uint64_t)k * w * h) * b destinationBytesPerRow:(uint64_t)w * b destinationBytesPerImage:(uint64_t)w * h * b];
  }
  [e endEncoding];
  run_own(cb);
  const uint8_t *got = back.contents;
  uint8_t zero[16] = {0}, old[16];
  if (x->f.metal == MTLPixelFormatBC1_RGBA || x->f.metal == MTLPixelFormatBC1_RGBA_sRGB) memset(zero + 4, 0xff, 4);
  memset(old, PATTERN, sizeof old);
  uint32_t left = 0, wrong = 0, bad_at = UINT32_MAX;
  for (uint32_t i = x->first[held]; i < x->blocks; i++) {
    const uint8_t *g = got + (uint64_t)i * b;
    const int is = x->came[i] && !memcmp(g, x->src + x->from[i], b);
    if (is || (x->came[i] != 1 && !memcmp(g, zero, b))) { if (is) blocks_right++; else blocks_zero++; continue; }
    if (!memcmp(g, old, b)) left++; else wrong++;
    if (bad_at == UINT32_MAX) bad_at = i;
  }
  uint32_t m = 0;
  while (bad_at != UINT32_MAX && m + 1 < x->s->levels && x->first[m + 1] <= bad_at) m++;
  const uint32_t in = bad_at == UINT32_MAX ? 0 : bad_at - x->first[m], w = blocks_x(x, m), h = blocks_y(x, m);
  CHECK(!left && !wrong, "%s, %s: %u blocks show old memory, %u are wrong; the first: level %u, layer %u, block %u, %u, which %s, reads %02x%02x%02x%02x", x->s->name, what, left, wrong,
        m, in / (w * h), in % w, in / w % h, bad_at != UINT32_MAX && x->came[bad_at] ? "a job brought" : "no job brought", bad_at == UINT32_MAX ? 0 : got[(uint64_t)bad_at * b],
        bad_at == UINT32_MAX ? 0 : got[(uint64_t)bad_at * b + (b > 1)], bad_at == UINT32_MAX || b < 4 ? 0 : got[(uint64_t)bad_at * b + 2], bad_at == UINT32_MAX || b < 4 ? 0 : got[(uint64_t)bad_at * b + 3]);
} }

// calls
enum { ALL, ONE_AWAY, HALF, LEVEL_AWAY, SLICE_AWAY, CUT, REFUSED_BEFORE, REFUSED_INSIDE, LEVEL_BY_LEVEL, TWO, REFUSED_LATE, HOWS };
static const char *const how_name[HOWS] = {"all jobs", "one job is missing", "half of the jobs", "a level is missing", "a slice is missing", "a range that cuts through tiles", "a job is refused before the call",
  "a job is refused inside the call", "level by level", "two textures in one call", "a job is refused behind the decision"};
static uint64_t zeroed(void) { ExecLevelsStats s = {0}; execLevelsStats(ex, &s); return s.zero_bytes; }
static void send(T *x, const GpuConvertJob *j, uint32_t n) {
  if (!n) return;
  execConvertMaintUpload(ex, j, n);
  for (uint32_t i = 0; i < n; i++) comes(x, &j[i]);
}
static void one_case(T *x, int how, int fine, T *other) {
  static GpuConvertJob list[JOBS * 2], rest[JOBS];
  if (how == SLICE_AWAY && layers(x, 0) < 2) return;
  if (how == LEVEL_AWAY && x->s->levels < 2) return;
#ifndef FILL_REFUSE
  if (how == REFUSED_LATE) return;
#endif
  now_shape = x->s->name; now_call = how_name[how];
  for (int tries = 0;; tries++) {
    now_step = "the pattern";
    if (tries == HEAPS) stop("the new textures never get a place in a heap that holds the pattern");
    pattern(1);
    now_step = "making it";
    bytes_new(x); make(x);
    now_step = "the first call";
    const uint32_t all = jobs_of(x, 0, x->l.bytes);
    if (!all) stop("no conversions");
    uint32_t n = 0, r = 0, refused = 0;
    const uint32_t which = rnd(all), level = x->job[which].level, slice = x->job[which].slice;
    uint64_t lo = 0, hi = x->l.bytes;
    if (how == CUT) {                                  // 64 KiB pages, whose jobs can fill their whole rectangle, or pieces of 16 KiB
      const uint32_t one = fine || x->l.bytes <= 65536 ? 16384 : 65536, parts = (uint32_t)((x->l.bytes + one - 1) / one), a = rnd(parts), b = a + 1 + rnd(parts - a - (a == 0 && parts > 1));
      lo = a * (uint64_t)one; hi = MIN(b * (uint64_t)one, x->l.bytes);
      n = jobs_of(x, lo, hi);
      memcpy(list, x->job, n * sizeof *list);
      (void)jobs_of(x, 0, x->l.bytes);
      r = all; memcpy(rest, x->job, r * sizeof *rest);
      if (!n) { drop(x); return; }                     // only padding there
    } else for (uint32_t i = 0; i < all; i++) {
      const GpuConvertJob *j = &x->job[i];
      const int away = how == ONE_AWAY || how == REFUSED_BEFORE || how == REFUSED_INSIDE ? i == which : how == HALF ? i != which && rnd(2) : how == LEVEL_AWAY ? j->level == level : how == SLICE_AWAY ? j->slice == slice : 0;
      if (away) rest[r++] = *j; else list[n++] = *j;
    }
    if (!n) { drop(x); return; }                       // it was the only job
    for (uint32_t i = n; how != LEVEL_BY_LEVEL && i > 1; i--) { const uint32_t q = rnd(i); const GpuConvertJob a = list[i - 1]; list[i - 1] = list[q]; list[q] = a; }
    const uint64_t zero0 = zeroed();
    if (how == LEVEL_BY_LEVEL) {
      for (uint32_t a = 0, b; a < n; a = b) { for (b = a + 1; b < n && list[b].level == list[a].level; b++) {} send(x, list + a, b - a); }
    } else if (how == TWO) {
      bytes_new(other); make(other);
      const uint32_t m = jobs_of(other, 0, other->l.bytes);
      memcpy(list + n, other->job, m * sizeof *list);
      for (uint32_t i = 0; i < n; i++) comes(x, &list[i]);
      for (uint32_t i = 0; i < m; i++) comes(other, &list[n + i]);
      execConvertMaintUpload(ex, list, n + m);
    } else if (how == REFUSED_BEFORE || how == REFUSED_INSIDE) {
      for (uint32_t i = 0; i < n; i++) comes(x, &list[i]);
      const uint32_t p = rnd(n + 1);
      memmove(list + p + 1, list + p, (n - p) * sizeof *list);
      list[p] = rest[0];
      if (how == REFUSED_BEFORE) list[p].kernel = 9; else list[p].slice = 60000;   // a kernel that is not there; a slice that is not there
      execConvertMaintUpload(ex, list, n + 1);
      refused = 1;
    } else if (how == REFUSED_LATE) {
#ifdef FILL_REFUSE
      execDrain(ex);
      g_fill_refuse_at = 1 + rnd(n);
#endif
      execConvertMaintUpload(ex, list, n);
      refused = 1;
    } else send(x, list, n);
    execDrain(ex);
    if (refused) {
      if (!atomic_exchange(&engine_faults, 0)) stop("the engine did not refuse the job");
      tick();                                          // the one submission that goes with a failed upload
      atomic_store(&engine_failed, 0); atomic_store(&engine_faults, 0); engine_said[0] = 0;
    }
    no_faults(how_name[how]);
    const uint64_t zero1 = zeroed();
    if (!know(x) || (how == TWO && !know(other))) { drop(x); if (how == TWO) drop(other); again++; continue; }
    cases++;
    if (how == ALL) CHECK(!skip_zero ? zero1 > zero0 : zero1 == zero0 || pieces(x), "%s, all jobs: %llu bytes zeroed", x->s->name, zero1 - zero0);
    if (how == REFUSED_LATE) {                         // the call broke off: what it had not encoded is zero, and what it had is zero or there
      id<MTLTexture> t = metal_of(x);
      if (!t) { drop(x); return; }
      maybe = 1;
      for (uint32_t i = 0; i < n; i++) comes(x, &list[i]);
      maybe = 0;
      look_at_all(x, how_name[how]);
      memcpy(rest, list, n * sizeof *rest); r = n;
    } else look_at_all(x, how_name[how]);
    if (how == TWO) { look_at_all(other, "the second texture of a call"); drop(other); }
    if (r) {
      now_step = "the call with the rest";
      send(x, rest, r);
      execDrain(ex);
      no_faults("the rest");
      look_at_all(x, "then the rest came");
    }
    drop(x);
    return;
  }
}

// order: read before, between and behind the uploads, nothing waited for in between
typedef struct { uint32_t right, zero, wrong, sample; } Seen;
static uint64_t desc_va(uint32_t row) { return io + 0x1000 + row * 32ull; }
static void free_stream(ExecStream *s, void *ctx) { (void)ctx; free(s); }
static uint64_t look(uint32_t row, uint32_t want, uint32_t queue) {   // a dispatch that reads the first level of the row
  typedef struct { uint32_t desc_lo, want; uint64_t out_va; } Look;
  struct { ExecStream s; ExecOp op; ExecDispatch d; ExecBind b; _Alignas(256) uint8_t up[256]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const uint64_t out = io + MEM_PAGE + next_out++ % 1024 * 16;
  const Look k = {(uint32_t)desc_va(row), want, out};
  memcpy(m->up, &k, sizeof k);
  m->b = (ExecBind){.compute = {.user_at = 0, .user_words = sizeof k / 4}, .view_heap = io, .nviews = 1};
  m->d = (ExecDispatch){.pipeline = looker, .count = {1, 1, 1}};
  m->op = (ExecOp){EXEC_OP_DISPATCH, 0};
  m->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &m->op, .nbinds = 1, .binds = &m->b, .ndispatches = 1, .dispatches = &m->d, .upload = m->up, .upload_bytes = 256, .done = free_stream};
  if (!execSubmit(ex, queue, &m->s)) stop("a submit was refused");
  return out;
}
static void in_order(void) {
  enum { MANY = 8, TURNS = 12, READS = 4 };
  const Shape s = around;
  const uint16_t c = 0x2945;                           // BC1: both ends the same, all indices 0
  const uint64_t v = c * 0x10001ull;
  T x[MANY];
  const uint64_t each = 1ull << 20;
  for (uint32_t i = 0; i < MANY; i++) x[i] = plan(&around, io + 16 * MEM_PAGE + i * each, each);
  for (uint32_t turn = 0; turn < TURNS; turn++) {
    uint64_t out[MANY][READS];
    uint32_t row[MANY];
    int counts = 1;
    now_shape = s.name; now_call = "reads around the uploads"; now_step = "one turn";
    pattern(1);
    memset(guest(io + MEM_PAGE, MEM_PAGE, MEM_W), 0, MEM_PAGE);
    memHostEnd(mem, io + MEM_PAGE, MEM_PAGE);
    for (uint32_t i = 0; i < MANY; i++) {
      uint8_t *p = guest(x[i].va, x[i].l.bytes, MEM_W);
      for (uint64_t k = 0; k + 8 <= x[i].l.bytes; k += 8) memcpy(p + k, &v, 8);
      memHostEnd(mem, x[i].va, x[i].l.bytes);
      make(&x[i]);
      row[i] = next_row++;
      if (desc_va(row[i] + 1) > io + MEM_PAGE) stop("no room for a descriptor");
      if (!execViewRow(ex, row[i], 1, x[i].h, 0, 0, 0)) stop("no row");
      const uint32_t desc[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, row[i], 1, ~row[i], 0};
      memcpy(guest(desc_va(row[i]), 32, MEM_W), desc, 32);
      memHostEnd(mem, desc_va(row[i]), 32);
    }
    const uint32_t q = turn & 1;                       // the reads on the compute queue every other time
    for (uint32_t i = 0; i < MANY; i++) {
      const uint32_t n = jobs_of(&x[i], 0, x[i].l.bytes), half = turn % 3 ? 1 + rnd(n - 1) : n;
      out[i][0] = look(row[i], c, q);
      execConvertMaintUpload(ex, x[i].job, half);
      out[i][1] = look(row[i], c, q);
      if (half < n) execConvertMaintUpload(ex, x[i].job + half, n - half);
      out[i][2] = look(row[i], c, 0);
      out[i][3] = look(row[i], c, q);
    }
    memLimitCheck();
    execDrain(ex);
    no_faults("the reads around the uploads");
    for (uint32_t i = 0; i < MANY; i++) counts &= know(&x[i]);
    for (uint32_t i = 0; i < MANY; i++)
      for (uint32_t k = 0; k < READS; k++) {
        Seen g;
        memcpy(&g, guest(out[i][k], sizeof g, MEM_R), sizeof g);
        memHostEnd(mem, out[i][k], sizeof g);
        if (g.right + g.zero + g.wrong != TEXELS) stop("a look did not read its texels");
        if (counts) CHECK(!g.wrong && (k < 2 || g.right == TEXELS), "read %u around the uploads, texture %u of turn %u: %u texels right, %u zero, %u wrong (%x)", k, i, turn, g.right, g.zero, g.wrong, g.sample);
      }
    cases += counts ? 1 : 0; again += !counts;
    for (uint32_t i = 0; i < MANY; i++) { execRowReleaseAfterQueued(ex, row[i]); drop(&x[i]); }
  }
  for (uint32_t i = 0; i < MANY; i++) { xnTmTexFree(x[i].t); free(x[i].from); free(x[i].came); free(x[i].src); free(x[i].job); }
}

static void with_engine(NSData *cs) {
  MemErr me = MEM_OK;
  static uint32_t pages[PAGES];
  next_row = 1; next_out = 0;
  if (!(mem = memCreateWithResidency((__bridge void *)dev, &me, 0))) stop("no memory system");
  memSetGpuFallback(mem, 1);
  if (memReserve(mem, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &io) != MEM_OK || memPages(mem, PAGES, 1, pages) != MEM_OK) stop("no memory");
  for (uint32_t i = 1; i < PAGES; i++) pages[i] = pages[0] + i;
  if (memMap(mem, io, pages, PAGES, MEM_W) != MEM_OK) stop("no memory");
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 8, .view_rows = VIEW_ROWS, .sampler_rows = 16, .ended = on_ended, .fault = on_fault};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) stop("no executor");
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
  if (!execPlacesStart(ex)) stop("no places");
  for (int i = 0; direct && xnTmDirectState() != XN_TMD_STATE_ON; i++) { if (i == 10000) stop("direct writing does not come on"); usleep(1000); }
  tick();
  // The anchor keeps the first heap from going back to macOS.
  static const Shape small = {"the anchor", 71, 2, MTLTextureType2D, 64, 64, 1, 1, 1, 27, 0};
  T anchor = plan(&small, io + 8 * MEM_PAGE, 8 * MEM_PAGE);
  bytes_new(&anchor); make(&anchor);
  (void)jobs_of(&anchor, 0, anchor.l.bytes);
  send(&anchor, anchor.job, anchor.n);
  execDrain(ex);
  no_faults("the anchor");
  (void)know(&anchor);
  T other = plan(&shapes[3], io + 8 * MEM_PAGE + 4 * MEM_PAGE, 4 * MEM_PAGE);
  for (uint32_t s = 0; s < SHAPES; s++) {
    T x = plan(&shapes[s], io + 16 * MEM_PAGE, (PAGES - 16) * (uint64_t)MEM_PAGE);
    for (int how = 0; how < HOWS; how++)
      for (int k = 0; k < (how == ALL || how == LEVEL_BY_LEVEL || how == TWO ? 1 : how == CUT ? 6 : 2); k++) one_case(&x, how, k & 1, &other);
    xnTmTexFree(x.t); free(x.from); free(x.came); free(x.src); free(x.job);
  }
  in_order();
  no_faults("the end");
  char line[512];
  if (xnTmDirectLine(line, sizeof line)) printf("%s\n", line);
  drop(&anchor);
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  (void)execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  for (uint32_t i = 0; i < nheaps; i++) { [own_set removeAllocation:heaps[i]]; heaps[i] = nil; }
  [own_set commit];
  nheaps = 0;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  mem = NULL;
}
static int test_main(int argc, char **argv) { @autoreleasepool {
  if (argc > 1 && !strcmp(argv[1], "plans")) return plans();   // no GPU
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "needs XN_GPU_LEASE_HELD=1, through xn_lock.py gpu\n"); return 2; }
  setenv("XNATIVE_ASYNC_COMPUTE", "1", 1);
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);
  NSData *cs = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"no_storage_0.metallib"]];
  if (!cs) { fprintf(stderr, "no no_storage_0.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  NSError *e = nil;
  own = [dev newCommandQueue];
  own_set = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
  back = [dev newBufferWithLength:kBack options:MTLResourceStorageModeShared];
  if (!own || !own_set || !back) { fprintf(stderr, "no queue, set or buffer\n"); return MEM_LIMIT_BROKEN; }
  [own_set addAllocation:back]; [own_set commit];
  [own addResidencySet:own_set];
  for (direct = 0; direct < 2; direct++) {            // once on, it stays on in this process
    setenv("XNATIVE_TM_DIRECT", direct ? "1" : "0", 1);
    for (skip_zero = 0; skip_zero < 2; skip_zero++) {
      const uint32_t c0 = cases, a0 = again, p0 = pushed_out;
      const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), r0 = blocks_right, z0 = blocks_zero, l0 = left_out;
      with_engine(cs);
      printf("skipzero %s, %s: %u cases (%u once more, for a new heap), %llu blocks as brought, %llu zero, %llu levels not held at a look, views pushed out %u times, %.1f s\n", skip_zero ? "on" : "off", direct ? "direct" : "copies", cases - c0, again - a0,
             blocks_right - r0, blocks_zero - z0, left_out - l0, pushed_out - p0, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9);
    }
  }
  memLimitReport();
  printf("%s: %u of %u checks failed\n", fails ? "FAILED" : "ALL RIGHT", fails, checks);
  return fails != 0;
} }
int main(int argc, char **argv) { setvbuf(stdout, NULL, _IOLBF, 0); return memLimitRc(test_main(argc, argv)); }
