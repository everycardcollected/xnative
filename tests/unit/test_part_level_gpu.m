// A texture made by level of which only a part is loaded. A draw or dispatch reads what is there, zero for the rest, and
// never what lay in that memory before; a whole coarser level takes the place of one with gaps; none is shown with a conversion queued. All
// of it also through a view of the other array kind (msc_typeview_id). On the real GPU, pixels read through the view that the row has and
// through the one that a shader declaring an array gets. Once as usual, once with XN_TEXMEM_SKIP_ZERO. Faults: tests/places/part_level_mutants.py.
// Needs XN_GPU_LEASE_HELD=1.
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
#include "xn_tm_tex.h"

enum { PAGES = 256, VIEW_ROWS = 4096, TEXELS = 64, OWNER_ID = 77, W = 2048, H = 1024, MOST = 12 };
static id<MTLDevice> dev;
static id<MTLCommandQueue> own;                        // the test's, for its reads: nothing of the engine runs then
static id<MTLComputePipelineState> flat, layered;
static Mem *mem;
static Exec *ex;
static ExecHandle looker;
static uint64_t io;
static uint32_t fails, checks, next_row = 1, next_out;
static _Atomic uint32_t engine_faults, due_now;
static char engine_said[256];
static int skip_zero;
uint32_t xnTexmemParts(void) { return (XN_TEXMEM_PARTS & ~(uint32_t)XN_TEXMEM_SKIP_ZERO) | (skip_zero ? XN_TEXMEM_SKIP_ZERO : 0); }   // read at execCreate
static void on_ended(void *u, uint64_t t, int failed) { (void)u; (void)t; if (failed) atomic_fetch_add(&engine_faults, 1); }
static void on_fault(void *u, const char *name, const char *detail) {
  (void)u;
  if (!atomic_fetch_add(&engine_faults, 1)) snprintf(engine_said, sizeof engine_said, "%s: %s", name ? name : "?", detail ? detail : "");
}
static _Noreturn void stop(const char *what) { fprintf(stderr, "STOP: %s; engine: %s\n", what, engine_said); if (ex) { execGate(ex, 0); execDrain(ex); } _exit(MEM_LIMIT_BROKEN); }
static int limit_idle(uint64_t ns) { execGate(ex, 0); return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; fprintf(stderr, "FAIL %s", skip_zero ? "skipzero, " : ""); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
static void *guest(uint64_t va, size_t n, int how) {
  uint64_t bad = 0;
  void *p = memHostBegin(mem, va, n, how, &bad);
  if (!p) stop("the guest's memory cannot be used");
  return p;
}
static uint32_t say_due(void *ctx, uint32_t id) {
  (void)ctx;
  return id == OWNER_ID ? atomic_load(&due_now) : 0;
}

static uint64_t desc_va(uint32_t row) { return io + 0x1000 + row * 32ull; }   // the resolver takes a table below 0x1000 for empty
// io: page 0 the descriptors, page 1 the results, page 2 a label, from page 16 on the texture's bytes.
typedef struct { XnTmTex *t; TexLayout l; ExecHandle h; uint64_t va; uint32_t row, levels; } T;
static uint32_t colour(uint32_t level, int old) { return old ? 0xf81f : 0x0841 * (level + 1) + 0x0200; }   // 5, 6, 5 bits
static void level_bytes(const T *x, uint32_t level, uint64_t *lo, uint64_t *hi) {
  XnTmMip m[64];
  const uint32_t n = xnTmTexMips(x->t, m, 64);
  *lo = UINT64_MAX; *hi = 0;
  for (uint32_t i = 0; i < n && i < 64; i++) if (m[i].mip == level) { *lo = MIN(*lo, m[i].at); *hi = MAX(*hi, m[i].at + m[i].bytes); }
  if (*lo >= *hi) stop("a level has no bytes");
}
static T make(uint32_t levels) {
  T x = {.va = io + 16 * MEM_PAGE, .levels = levels};
  char why[96] = "";
  const TexDesc d = {.format = 71, .dimension = 2, .width = W, .height = H, .depth = 1, .levels = levels, .slices = 1, .samples = 1, .mode = 27};
  if (texLayout(&d, &x.l, why) != TEX_OK || !(x.t = xnTmTexMake(&d, why))) stop(why);
  if (x.l.bytes > (PAGES - 16) * (uint64_t)MEM_PAGE) stop("the texture is too large");
  TexFormat f;
  if (texFormat(71, &f, why) != TEX_OK) stop(why);
  const ExecTextureDesc td = {.format = f.metal, .type = MTLTextureType2D, .usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, .width = W, .height = H, .depth = 1, .levels = levels, .slices = 1, .samples = 1};
  if (!(x.h = execTextureLazyByLevel(ex, &td))) stop("the texture is not made by level");
  execTextureId(x.h, OWNER_ID); execTextureFirst(ex, x.h, 0, 0);
  x.row = next_row++;
  if (!execViewRow(ex, x.row, 1, x.h, 0, 0, 0)) stop("no row");
  const uint32_t desc[8] = {XN_DESC_IMAGE_W0, 0, 0, 0, x.row, 1, ~x.row, 0};
  if (desc_va(x.row + 1) > io + MEM_PAGE) stop("no room for a descriptor");
  memcpy(guest(desc_va(x.row), 32, MEM_W), desc, 32);
  memHostEnd(mem, desc_va(x.row), 32);
  return x;
}
static void drop(T *x) { execRowReleaseAfterQueued(ex, x->row); execReleaseAfterQueued(ex, x->h); execDrain(ex); xnTmTexFree(x->t); }
// Converts one level from bytes of its colour. half: 0 all of it, 1 the first half of its bytes, 2 the second. Level 6 on: they share a tail.
static void convert(const T *x, uint32_t level, int half, int old) {
  static GpuConvertJob j[4096];
  uint64_t lo, hi;
  execDrain(ex);                                       // whoever reads these bytes has ended
  level_bytes(x, level, &lo, &hi);
  uint8_t *p = guest(x->va + lo, hi - lo, MEM_W);
  const uint64_t v = colour(level, old) * 0x10001ull;  // BC1: both ends the same, all indices 0
  for (uint64_t i = 0; i < hi - lo; i += 8) memcpy(p + i, &v, 8);
  memHostEnd(mem, x->va + lo, hi - lo);
  const uint64_t mid = lo + (hi - lo) / 2 / 65536 * 65536;
  if (half && (mid <= lo || (hi - lo) & 0x1ffff)) stop("this level has no halves");
  const XnTmRange r = {.id = OWNER_ID, .handle = x->h, .va = x->va, .lo = half == 2 ? mid : lo, .hi = half == 1 ? mid : hi, .mips = 1u << level};
  const uint32_t n = xnTmTexJobs(x->t, &r, 0, j, 4096);
  if (!n || n > 4096) stop("no conversions, or too many");
  for (uint32_t i = 0; i < n; i++) if (j[i].level != level) stop("a conversion for another level");
  execConvertMaintUpload(ex, j, n);
}
typedef struct { uint32_t right, zero, wrong, sample; } Seen;
static void free_stream(ExecStream *s, void *ctx) { (void)ctx; free(s); }
static uint64_t look(const T *x, uint32_t want) {      // a dispatch that reads level 0 of the row
  typedef struct { uint32_t desc_lo, want; uint64_t out_va; } Look;
  struct { ExecStream s; ExecOp op; ExecDispatch d; ExecBind b; _Alignas(256) uint8_t up[256]; } *m = NULL;
  if (posix_memalign((void **)&m, 256, sizeof *m)) stop("no memory");
  memset(m, 0, sizeof *m);
  const uint64_t out = io + MEM_PAGE + next_out++ % 1024 * 16;
  memset(guest(out, 16, MEM_W), 0, 16);
  memHostEnd(mem, out, 16);
  const Look k = {(uint32_t)desc_va(x->row), want, out};
  memcpy(m->up, &k, sizeof k);
  m->b = (ExecBind){.compute = {.user_at = 0, .user_words = sizeof k / 4}, .view_heap = io, .nviews = 1};
  m->d = (ExecDispatch){.pipeline = looker, .count = {1, 1, 1}};
  m->op = (ExecOp){EXEC_OP_DISPATCH, 0};
  m->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &m->op, .nbinds = 1, .binds = &m->b, .ndispatches = 1, .dispatches = &m->d, .upload = m->up, .upload_bytes = 256, .done = free_stream};
  memLimitCheck();
  if (!execSubmit(ex, 0, &m->s)) stop("a submit was refused");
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
static void frame(void) { xnProfNoteFrame(xnProf3dFrame() + 1, 1000); }
// What `level` of the view t shows, read by the test's own queue.
static Seen read_level(id<MTLTexture> t, uint32_t level, uint32_t want) { @autoreleasepool {
  id<MTLBuffer> out = [dev newBufferWithLength:sizeof(Seen) options:MTLResourceStorageModeShared];
  memset(out.contents, 0, sizeof(Seen));
  const uint32_t in[2] = {level, want};
  id<MTLCommandBuffer> cb = [own commandBuffer];
  id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
  [e setComputePipelineState:t.textureType == MTLTextureType2DArray ? layered : flat];
  [e setTexture:t atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; [e setBytes:in length:sizeof in atIndex:1];
  [e dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) stop("the test's own read failed");
  Seen s;
  memcpy(&s, out.contents, sizeof s);
  return s;
} }
// The next dispatch reads the levels [from, to) and no others; `gaps`, one of them or 99, is half there. from == to: nothing but zero.
static void shows(const T *x, const char *when, uint32_t from, uint32_t to, uint32_t gaps) { @autoreleasepool {
  frame();
  const Seen s = seen(look(x, colour(from, 0)));
  const uint32_t right = from == to ? 0 : gaps == from ? TEXELS / 2 : TEXELS;
  CHECK(s.right == right && s.zero == TEXELS - right, "%s: a dispatch reads %u texels right, %u zero, %u wrong (%x); wanted %u right and the rest zero", when, s.right, s.zero, s.wrong, s.sample, right);
  if (from == to) return;
  void *b = NULL, *v = NULL;
  if (!execTestTypeView(ex, x->row, MTLTextureType2DArray, &b, &v)) { CHECK(0, "%s: the row has no texture, or none as an array", when); return; }
  for (int k = 0; k < 2; k++) {
    id<MTLTexture> t = (__bridge id<MTLTexture>)(k ? v : b);
    const char *kind = k ? "as an array" : "the row";
    CHECK(t.textureType == (k ? MTLTextureType2DArray : MTLTextureType2D) && t.width == W >> from && t.mipmapLevelCount == to - from,
          "%s, %s: %lu levels from width %lu, wanted %u from %u", when, kind, (unsigned long)t.mipmapLevelCount, (unsigned long)t.width, to - from, W >> from);
    for (uint32_t m = 0; m < t.mipmapLevelCount; m++) {
      uint32_t level = 0;                              // which one of the game's it is, by its size
      while (level < MOST && W >> level != t.width >> m) level++;
      const Seen q = read_level(t, m, colour(level, 0));
      const uint32_t r = level == gaps ? TEXELS / 2 : TEXELS;
      CHECK(q.right == r && q.zero == TEXELS - r, "%s, %s, level %u: %u texels right, %u zero, %u wrong (%x)", when, kind, level, q.right, q.zero, q.wrong, q.sample);
    }
  }
} }
typedef struct { void *heap; uint64_t at; } Place;
static Place place_of(const T *x) { @autoreleasepool {
  const ExecObject *o = execObject(x->h);
  id<MTLTexture> t = o && o->object ? (__bridge id<MTLTexture>)o->object : nil;
  return (Place){(__bridge void *)t.heap, t.heapOffset};
} }
static void tick(void) {                               // a ticket that uses no texture: with its end, what was let go before is free
  const ExecOp op = {EXEC_OP_LABEL, 0};
  const ExecLabel lb = {.va = io + 2 * MEM_PAGE, .value = 1, .bytes = 4};
  if (!execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nlabels = 1, .labels = &lb})) stop("a label was refused");
  execDrain(ex);
  frame();
}
static void all_free(void) {                           // no texture is left, and no place in use
  ExecPlacesStats p = {0};
  for (int i = 0; i < 1000; i++) {
    tick(); execPlacesLook(ex);
    if (!execPlacesStats(ex, &p)) stop("no places");
    if (!p.places) return;
    usleep(1000);
  }
  stop("places are still in use a second after the last texture went");
}
// A texture whose place was full of another one's bytes just before (magenta: any of it counts as wrong). `was`: that place.
static T on_old_bytes(uint32_t levels, Place *was) { @autoreleasepool {
  all_free();
  T old = make(levels);
  for (uint32_t m = 0; m < levels; m++) convert(&old, m, 0, 1);
  const Seen s = seen(look(&old, colour(0, 1)));
  if (s.right != TEXELS) stop("the old texture does not show its bytes");
  *was = place_of(&old);
  drop(&old);
  all_free();
  return make(levels);
} }
static void same_place(const T *x, Place was, const char *what) {
  const Place p = place_of(x);
  if (!was.heap || p.heap != was.heap || p.at != was.at) { fprintf(stderr, "%s: ", what); stop("the new texture did not get the old one's place, so this says nothing"); }
}
static void one_level(void) {
  Place was;
  T x = on_old_bytes(1, &was);
  shows(&x, "one level, nothing there", 0, 0, 99);
  atomic_store(&due_now, 1);
  convert(&x, 0, 1, 0);
  shows(&x, "one level, half there, half due", 0, 1, 0);
  same_place(&x, was, "one level");
  shows(&x, "one level, half there, a frame on", 0, 1, 0);
  // Another conversion is queued: what shows stays.
  const ExecConvert soon = {.texture = x.h, .level = 0};
  execDrain(ex);
  execConvertExpect(&soon, 1);
  shows(&x, "one level, half there, the rest is queued", 0, 1, 0);
  execDrain(ex);
  atomic_fetch_sub(&((ExecObject *)execObject(x.h))->queued_level[0], 1);
  convert(&x, 0, 2, 0);
  atomic_store(&due_now, 0);
  shows(&x, "one level, the other half came", 0, 1, 99);
  convert(&x, 0, 0, 0);
  shows(&x, "one level, once more", 0, 1, 99);
  drop(&x);
}
static void queued_first(void) {                       // never shown until then, and a conversion is queued: it stays hidden
  Place was;
  T x = on_old_bytes(1, &was);
  atomic_store(&due_now, 1);
  const ExecConvert soon = {.texture = x.h, .level = 0};
  execConvertExpect(&soon, 1);
  convert(&x, 0, 1, 0);
  shows(&x, "half there, a conversion queued", 0, 0, 99);
  execDrain(ex);
  atomic_fetch_sub(&((ExecObject *)execObject(x.h))->queued_level[0], 1);
  shows(&x, "half there, none queued any more", 0, 1, 0);
  same_place(&x, was, "a conversion queued");
  atomic_store(&due_now, 0);
  drop(&x);
}
static void coarser_later(void) {
  ExecLevelsStats a, b;
  Place was;
  T x = on_old_bytes(4, &was);
  execLevelsStats(ex, &a);
  atomic_store(&due_now, 1);
  convert(&x, 0, 1, 0);
  shows(&x, "four levels, half of level 0", 0, 1, 0);
  same_place(&x, was, "four levels");
  convert(&x, 2, 0, 0);
  shows(&x, "four levels, then level 2", 2, 3, 99);
  convert(&x, 3, 0, 0);
  shows(&x, "four levels, then level 3", 2, 4, 99);
  convert(&x, 1, 0, 0);
  shows(&x, "four levels, then level 1", 1, 4, 99);
  convert(&x, 0, 2, 0);                                // what its gaps are was not forgotten while it showed
  shows(&x, "four levels, all there", 0, 4, 99);
  atomic_store(&due_now, 0);
  execLevelsStats(ex, &b);
  CHECK(b.shown_last > a.shown_last && b.shown_due == a.shown_due && b.shown_never == a.shown_never && b.shown_queued == a.shown_queued,
        "four levels: %llu times a last resort, %llu levels given for good with a part due", b.shown_last - a.shown_last, b.shown_due - a.shown_due);
  drop(&x);
}
// A whole level before one that is announced and not there. No draw is next at first: the wish for new rows must not get lost then.
static void whole_before_queued(void) {
  Place was;
  T x = on_old_bytes(2, &was), other = make(1);
  const ExecConvert soon = {.texture = x.h, .level = 1};
  execConvertExpect(&soon, 1);
  convert(&x, 0, 0, 0);
  for (int i = 0; i < 3; i++) { convert(&other, 0, 0, 0); execDrain(ex); frame(); }   // flushes without a draw
  convert(&x, 0, 0, 0);                                // the same bytes hold level 0 of both
  shows(&x, "two levels, level 0 whole, level 1 announced", 0, 1, 99);
  same_place(&x, was, "level 1 announced");
  execDrain(ex);
  atomic_fetch_sub(&((ExecObject *)execObject(x.h))->queued_level[1], 1);
  shows(&x, "two levels, level 1 does not come", 0, 1, 99);
  convert(&x, 1, 0, 0);
  shows(&x, "two levels, level 1 came after all", 0, 2, 99);
  drop(&other); drop(&x);
}
// The missing part turns out to have no page: the level counts like any other from then on.
static void page_goes(void) {
  Place was;
  T x = on_old_bytes(2, &was);
  atomic_store(&due_now, 1);
  convert(&x, 0, 1, 0);
  shows(&x, "two levels, half of level 0", 0, 1, 0);
  same_place(&x, was, "two levels");
  convert(&x, 1, 0, 0);
  shows(&x, "two levels, then level 1", 1, 2, 99);
  atomic_store(&due_now, 0);
  shows(&x, "two levels, nothing due any more", 0, 2, 0);
  drop(&x);
}
// A part of level 0 has bytes, level 1 has no page and nobody expects one, the levels behind are whole: the rows show those.
static void hole_behind(void) {
  Place was;
  T x = on_old_bytes(4, &was);
  convert(&x, 0, 1, 0);
  shows(&x, "a hole, half of level 0 alone", 0, 1, 0);
  same_place(&x, was, "a hole");
  convert(&x, 3, 0, 0);
  shows(&x, "a hole, then level 3", 3, 4, 99);
  convert(&x, 2, 0, 0);
  shows(&x, "a hole, then level 2", 2, 4, 99);
  convert(&x, 0, 1, 0);
  shows(&x, "a hole, half of level 0 once more", 2, 4, 99);
  convert(&x, 1, 0, 0);
  shows(&x, "a hole, then level 1", 0, 4, 0);
  drop(&x);
}
static const char kernels[] = "#include <metal_stdlib>\n" "using namespace metal;\n"
  "struct Seen { atomic_uint right, zero, wrong, sample; };\n"
  "static void judge(device Seen &o, float4 c, uint want) {\n"
  "  const uint3 q = uint3(round(c.rgb * float3(31, 63, 31))); const uint v = q.r << 11 | q.g << 5 | q.b;\n"
  "  atomic_fetch_add_explicit(all(c == 0.0f) ? &o.zero : v == want && c.a == 1.0f ? &o.right : &o.wrong, 1, memory_order_relaxed);\n"
  "  if (v != want) atomic_store_explicit(&o.sample, v | 1u << 31, memory_order_relaxed);\n}\n"
  "static uint2 where(uint2 at, uint w, uint h) { return (at * 2 + 1) * uint2(w, h) / 16; }\n"
  "kernel void flat_(texture2d<float> t [[texture(0)]], device Seen &o [[buffer(0)]], constant uint *in [[buffer(1)]], uint2 at [[thread_position_in_grid]]) {\n"
  "  judge(o, t.read(where(at, t.get_width(in[0]), t.get_height(in[0])), in[0]), in[1]); }\n"
  "kernel void layered_(texture2d_array<float> t [[texture(0)]], device Seen &o [[buffer(0)]], constant uint *in [[buffer(1)]], uint2 at [[thread_position_in_grid]]) {\n"
  "  judge(o, t.read(where(at, t.get_width(in[0]), t.get_height(in[0])), 0, in[0]), in[1]); }\n";
static id<MTLComputePipelineState> kernel_of(id<MTLLibrary> l, NSString *name) {
  NSError *e = nil;
  id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:name] error:&e];
  if (!p) stop(e.localizedDescription.UTF8String ?: "no kernel");
  return p;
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
  g_xn_levels_check = 1;
  execLevelsDue(ex, say_due, NULL);
  frame();
  one_level(); queued_first(); coarser_later(); whole_before_queued(); page_goes(); hole_behind();
  if (atomic_load(&engine_faults)) stop("the engine reports a fault");
  execLevelsDue(ex, NULL, NULL);
  static uint32_t none[PAGES];
  for (uint32_t i = 0; i < PAGES; i++) none[i] = MEM_NONE;
  (void)execSubmit(ex, 0, &(ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &op, .nmaps = 1, .maps = &mp, .npage_list = PAGES, .page_list = none});
  execDrain(ex);
  mem_limit_idle = NULL;
  execDestroy(ex); ex = NULL;
  memRelease(mem, io, (uint64_t)PAGES * MEM_PAGE);
  memFree(mem, pages[0], PAGES);
  memDestroy(mem);
  mem = NULL;
}
static int test_main(int argc, char **argv) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  (void)argc;
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "needs XN_GPU_LEASE_HELD=1, through xn_lock.py gpu\n"); return 2; }
  setenv("XNATIVE_ASYNC_COMPUTE", "1", 1);
  dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 2048);
  NSData *cs = [NSData dataWithContentsOfFile:[[@(argv[0]) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"no_storage_0.metallib"]];
  if (!cs) { fprintf(stderr, "no no_storage_0.metallib beside the program\n"); return MEM_LIMIT_BROKEN; }
  NSError *e = nil;
  id<MTLLibrary> l = [dev newLibraryWithSource:@(kernels) options:nil error:&e];
  if (!l) { fprintf(stderr, "%s\n", e.localizedDescription.UTF8String); return MEM_LIMIT_BROKEN; }
  own = [dev newCommandQueue]; flat = kernel_of(l, @"flat_"); layered = kernel_of(l, @"layered_");
  for (skip_zero = 0; skip_zero < 2; skip_zero++) with_engine(cs);
  memLimitReport();
  printf("%s: %u of %u checks failed\n", fails ? "FAILED" : "ALL RIGHT", fails, checks);
  return fails != 0;
} }
int main(int argc, char **argv) { setvbuf(stdout, NULL, _IOLBF, 0); return memLimitRc(test_main(argc, argv)); }
