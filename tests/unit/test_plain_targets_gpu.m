// Change the storage at the head of a pass. A LOAD must keep every pixel outside the scissor,
// and a row made before the change must see what the pass writes. Needs XN_GPU_LEASE_HELD=1.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "exec.h"
#include "exec_dev.h"

enum { W = 128, H = 64, ROW = 7, RT = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead };
extern uint32_t g_xn_plain_targets, g_xn_tiles;
static Exec *ex;
static _Atomic uint32_t faults;
static int bad;
#define DIE(...) do { fprintf(stderr, "FAIL " __VA_ARGS__); fputc('\n', stderr); _exit(MEM_LIMIT_BROKEN); } while (0)
#define CHECK(ok, ...) do { if (!(ok)) { fprintf(stderr, "FAIL " __VA_ARGS__); fputc('\n', stderr); bad++; } } while (0)
static void on_fault(void *ctx, const char *name, const char *detail) {
  (void)ctx;
  fprintf(stderr, "FAIL exec %s: %s\n", name ?: "?", detail ?: "");
  atomic_fetch_add(&faults, 1);
}
static void on_ended(void *ctx, uint64_t ticket, int failed) {
  (void)ctx;
  if (failed) { fprintf(stderr, "FAIL ticket %llu\n", ticket); atomic_fetch_add(&faults, 1); }
}
static int limit_idle(uint64_t ns) { return execWaitIdleNoFault(ex, ns) || execIsDead(ex); }

// Only the thread making the lazy texture can change it. No work is queued for it.
static __thread ExecHandle making;
static __thread uint32_t attempts;
static _Atomic int refuse_bgra;
static _Atomic uint64_t texture_bytes;
typedef struct { uint32_t calls, w, h, targets, loads, plain; } Seen;
static Seen seen;   // the first descriptor of one submit, read after execDrain
static void watch(id<MTLDevice> dev) {
  const SEL make = @selector(newTextureWithDescriptor:);
  Method tm = class_getInstanceMethod(object_getClass(dev), make);
  if (!tm) DIE("no texture method");
  const IMP new_texture = method_getImplementation(tm);
  id texture = ^void *(void *self, void *desc) {
    MTLTextureDescriptor *t = (__bridge MTLTextureDescriptor *)desc;
    if (t.pixelFormat == MTLPixelFormatBGRA8Unorm && !t.allowGPUOptimizedContents && atomic_exchange(&refuse_bgra, 0)) return NULL;
    void *made = ((void *(*)(void *, SEL, void *))new_texture)(self, make, desc);
    if (made) atomic_fetch_add(&texture_bytes, ((__bridge id<MTLTexture>)made).allocatedSize);
    if (making && t.width == W && t.height == H && t.pixelFormat == MTLPixelFormatR32Float) {
      ExecObject *o = execObject(making);
      if (!made || !o || !o->lazy || o->object) DIE("lazy texture was not being made");
      // The lock is open here. Change just the form, so a check of usage alone misses it.
      if (!attempts++) {
        if (o->plain || !t.allowGPUOptimizedContents) DIE("lazy texture already plain");
        o->plain = 1;
      }
    }
    return made;
  };
  method_setImplementation(tm, imp_implementationWithBlock(texture));

  const SEL encode = @selector(renderCommandEncoderWithDescriptor:);
  Method rm = class_getInstanceMethod(object_getClass([dev newCommandBuffer]), encode);
  if (!rm) DIE("no render encoder method");
  const IMP render = method_getImplementation(rm);
  id encoder = ^void *(void *self, void *desc) {
    MTL4RenderPassDescriptor *q = (__bridge MTL4RenderPassDescriptor *)desc;
    if (!seen.calls++) {
      seen.w = (uint32_t)q.tileWidth; seen.h = (uint32_t)q.tileHeight;
      for (int k = 0; k < 10; k++) {
        MTLRenderPassAttachmentDescriptor *a = k < 8 ? (MTLRenderPassAttachmentDescriptor *)q.colorAttachments[k] : k == 8 ? q.depthAttachment : q.stencilAttachment;
        if (!a.texture) continue;
        seen.targets++;
        seen.loads += a.loadAction == MTLLoadActionLoad;
        seen.plain += !a.texture.allowGPUOptimizedContents;
      }
    }
    return ((void *(*)(void *, SEL, void *))render)(self, encode, desc);
  };
  method_setImplementation(rm, imp_implementationWithBlock(encoder));
}

static id<MTLTexture> metal(ExecHandle h) {
  const ExecObject *o = execObject(h);
  if (!o || !o->object || o->lazy) DIE("texture %u has no storage", h);
  return (__bridge id<MTLTexture>)o->object;
}
static ExecHandle target(uint32_t fmt, uint32_t levels) {
  const ExecTextureDesc d = {.format = fmt, .type = MTLTextureType2D, .usage = RT | (levels > 1 ? MTLTextureUsagePixelFormatView : 0),
                             .width = W << (levels - 1), .height = H << (levels - 1), .depth = 1, .levels = levels, .slices = 1, .samples = 1};
  ExecHandle h = execTexture(ex, &d);
  if (!h) DIE("no target of format %u", fmt);
  return h;
}
static const int32_t box[][4] = {{0, 0, W, H}, {11, 9, 97, 51}, {5, 12, 23, 25}, {79, 44, 101, 56}};
// Only the last pass can draw. Keep clear passes separate so they reach the encoder.
static Seen run(const char *what, uint32_t on, uint32_t tiles, ExecPass *p, uint32_t n, ExecHandle pipe, uint32_t area, uint32_t word) {
  memLimitCheck();
  __atomic_store_n(&g_xn_plain_targets, on, __ATOMIC_RELAXED);
  __atomic_store_n(&g_xn_tiles, tiles, __ATOMIC_RELAXED);
  const ExecOp ops[] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
  const ExecDraw draw = {.pipeline = pipe, .count = {3}, .instances = 1};
  const ExecBind bind = {.pixel = {.user_words = 1}};
  _Alignas(256) uint8_t up[256] = {0};
  memcpy(up, &word, sizeof word);
  ExecRaster r = {.viewport = {0, 0, W, H, 0, 1}, .depth_bounds = {0, 1}, .topology = 4, .depth_clip = 1, .shading_rate = {1, 1},
                  .stencil_ref_front = area, .stencil_ref_back = area};
  memcpy(r.scissor, box[area], sizeof r.scissor);
  p[n - 1].draws = pipe != 0;
  ExecStream s = {.version = EXEC_VERSION, .flags = pipe && n == 1 ? 0 : EXEC_ORDER_TOTAL, .ops = ops, .nops = n, .passes = p, .npasses = n,
                  .draws = &draw, .ndraws = pipe != 0, .binds = &bind, .nbinds = 1, .rasters = &r, .nrasters = 1, .upload = up, .upload_bytes = sizeof up};
  seen = (Seen){0};
  if (!execSubmit(ex, 0, &s)) DIE("%s submit refused", what);
  execDrain(ex);
  CHECK(seen.calls == n, "%s saw %u render encoders, wanted %u", what, seen.calls, n);
  return seen;
}
static void tiles9(const char *what, Seen s, uint32_t w, uint32_t h) {
  CHECK(s.w == w && s.h == h, "TILES 9, %s got %ux%u, wanted %ux%u", what, s.w, s.h, w, h);
}

static const char *const plane[] = {"RG8", "RGBA8 A", "RGBA8 B", "R32", "depth", "stencil"};
static uint32_t expected(int k, uint32_t n) {
  const uint32_t v = 85 * n;
  if (k == 0) return v | (255 - v) << 8;
  if (k == 1) return 0xff0000ff | v << 8;
  if (k == 2) return 0xff00ff00 | v << 16;
  if (k == 5) return n;
  const float f = k == 3 ? n * 0.25f : 1 - n * 0.25f;
  uint32_t bits;
  memcpy(&bits, &f, 4);
  return bits;
}
static const uint32_t region[] = {0, 0, 0, W, H, 1};
static void pixels(const char *what, ExecHandle h, int k, const uint8_t *marks) {
  const uint32_t bytes = k == 0 ? 2 : k == 5 ? 1 : 4;
  uint8_t buf[W * H * 4];
  memLimitCheck();
  if (!execReadTexturePlane(ex, h, 0, 0, k < 4 ? 0 : k - 3, region, buf, W * H * bytes)) DIE("%s cannot read %s", what, plane[k]);
  for (int i = 0; i < W * H; i++) {
    uint32_t got = 0, want = expected(k, marks[i]);
    memcpy(&got, buf + i * bytes, bytes);
    if (got == want) continue;
    CHECK(0, "%s %s at %d,%d got %08x, wanted %08x", what, plane[k], i % W, i / W, got, want);
    break;
  }
}
static void scene(ExecHandle pipe, const uint32_t *formats) {
  static const char *const step[] = {"", "first draw", "load into plain", "load into compressed"};
  ExecHandle h[5];
  for (int k = 0; k < 5; k++) h[k] = target(formats[k], 1);
  ExecPass p = {.width = W, .height = H, .layers = 1,
                .color = {{.texture = h[0], .clear = {0, 1}}, {.texture = h[1], .clear = {1, 0, 0, 1}},
                          {.texture = h[2], .clear = {0, 1, 0, 1}}, {.texture = h[3]}},
                .depth = {.texture = h[4], .clear = {1}}, .stencil = {.texture = h[4]}};
  uint8_t marks[W * H] = {0};
  Seen six = {0};
  for (uint32_t n = 1; n <= 3; n++) {
    const uint32_t on = n == 2;
    const char *what = step[n];
    p.depth.load = p.stencil.load = n == 1 ? EXEC_CLEAR : EXEC_LOAD;
    for (int k = 0; k < 4; k++) p.color[k].load = p.depth.load;
    const Seen s = run(what, on, n == 1 ? 6 : 9, &p, 1, pipe, n, n);
    CHECK(s.targets == 6 && s.loads == (n == 1 ? 0u : 6u) && s.plain == 6 * on,
          "%s has %u attachments, %u loads, %u plain", what, s.targets, s.loads, s.plain);
    if (n == 1) six = s;
    else tiles9(what, s, on ? 16 : six.w, on ? 16 : six.h);
    for (int k = 0; k < 5; k++)
      CHECK(metal(h[k]).allowGPUOptimizedContents == !on && execObject(h[k])->plain == on, "%s wrong storage for %s", what, plane[k]);
    // Both small rectangles cross the edge of the first one. Everything else must survive.
    const int32_t *b = box[n];
    for (int y = b[1]; y < b[3]; y++) memset(marks + y * W + b[0], n, b[2] - b[0]);
    for (int k = 0; k < 6; k++) pixels(what, h[k == 5 ? 4 : k], k, marks);
  }
  for (int k = 0; k < 5; k++) execReleaseAfterQueued(ex, h[k]);
}

static void view_case(ExecHandle show) {
  // The view qualifies by its format. Its root alone would not.
  const ExecHandle root = target(MTLPixelFormatRGBA8Unorm, 2), out = target(MTLPixelFormatRGBA8Unorm, 1);
  const ExecHandle view = execTextureView(ex, root, MTLPixelFormatRGBA8Unorm_sRGB, 1, 1, 0, 1);
  if (!view || !execObject(view)->view || execObject(view)->parent != root || !execViewRow(ex, ROW, 1, view, 0, 0, 0)) DIE("no view or shader row");
  id<MTLTexture> old = metal(root);
  for (int on = 0; on <= 1; on++) {
    const char *when = on ? "after exchange" : "before exchange";
    // Keep the write and the row read in one stream. Even a stale row still has live storage here.
    ExecPass p[] = {
      {.width = W, .height = H, .layers = 1, .color[0] = {.texture = view, .load = EXEC_CLEAR, .clear = {1 - on, on, 0, 1}}},
      {.width = W, .height = H, .layers = 1, .color[0] = {.texture = out, .load = EXEC_CLEAR, .clear = {0, 0, 1, 1}}}
    };
    const Seen s = run(when, on, 9, p, 2, show, 0, ROW);
    if (on) tiles9("plain view", s, 16, 16);
    CHECK(metal(root).allowGPUOptimizedContents == !on && execObject(root)->plain == on && (metal(root) != old) == on,
          "view %s has the wrong root storage", when);
    CHECK(metal(view).parentTexture == metal(root) && metal(view).parentRelativeLevel == 1, "view %s is not on level 1 of the root", when);
    const uint32_t want = on ? 0xff00ff00 : 0xff0000ff;
    for (int k = 0; k < 2; k++) {
      const char *which = k ? "shader row" : "root level 1";
      uint32_t buf[W * H];
      memLimitCheck();
      if (!execReadTexture(ex, k ? out : root, k ? 0 : 1, 0, region, buf, sizeof buf)) DIE("view %s cannot read %s", when, which);
      for (int i = 0; i < W * H; i++) if (buf[i] != want) {
        CHECK(0, "view %s %s at %d,%d got %08x, wanted %08x", when, which, i % W, i / W, buf[i], want);
        break;
      }
    }
  }
  execRowReleaseAfterQueued(ex, ROW);
  execReleaseAfterQueued(ex, view);
  execReleaseAfterQueued(ex, root);
  execReleaseAfterQueued(ex, out);
}
static void formats_and_tiles(void) {
  const ExecHandle a = target(MTLPixelFormatBGRA8Unorm, 1), b = target(MTLPixelFormatRGBA16Float, 1);
  id<MTLTexture> first = metal(a), second = metal(b);
  ExecPass p = {.width = W, .height = H, .layers = 1, .color = {{.texture = a, .load = EXEC_CLEAR}, {.texture = b, .load = EXEC_CLEAR}}};
  Seen six = run("BGRA first", 0, 6, &p, 1, 0, 0, 0);
  Seen s = run("BGRA first", 1, 9, &p, 1, 0, 0, 0);
  CHECK(metal(a) == first && metal(b) == second && s.targets == 2 && !s.plain, "BGRA first changed the storage of a target");
  tiles9("BGRA first", s, six.w, six.h);

  // Refuse just the second exchange. Looking at the switch or the first target alone would give small tiles.
  p.color[0].texture = b; p.color[1].texture = a;
  six = run("compressed pair", 0, 6, &p, 1, 0, 0, 0);
  atomic_store(&refuse_bgra, 1);
  s = run("mixed pair", 1, 9, &p, 1, 0, 0, 0);
  CHECK(!atomic_load(&refuse_bgra) && s.targets == 2 && s.plain == 1 && !metal(b).allowGPUOptimizedContents && metal(a).allowGPUOptimizedContents,
        "TILES 9 did not get one plain and one compressed target");
  tiles9("mixed pair", s, six.w, six.h);
  execReleaseAfterQueued(ex, a);
  execReleaseAfterQueued(ex, b);

  p = (ExecPass){.width = W, .height = H, .layers = 1};
  six = run("no targets", 0, 6, &p, 1, 0, 0, 0);
  s = run("no targets", 1, 9, &p, 1, 0, 0, 0);
  CHECK(!six.targets && !s.targets && six.w == 16 && six.h == 16, "no targets, mode 6 got %ux%u", six.w, six.h);
  tiles9("no targets", s, six.w, six.h);
}
static void lazy(void) {
  memLimitCheck();
  const ExecTextureDesc d = {.format = MTLPixelFormatR32Float, .type = MTLTextureType2D, .width = W, .height = H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = RT};
  const ExecHandle h = execTextureLazy(ex, &d);
  if (!h || !execTextureIsLazy(h)) DIE("no lazy texture");
  attempts = 0;
  making = h;
  const int made = execTextureMaterialize(ex, h);
  making = 0;
  if (!made || execTextureIsLazy(h)) DIE("lazy texture got no storage");
  const ExecObject *o = execObject(h);
  const BOOL optimized = metal(h).allowGPUOptimizedContents;
  CHECK(attempts == 2 && o->usage == RT && o->plain == 1 && !optimized,
        "lazy texture made %u times, plain %u, allowGPUOptimizedContents %d, usage %u", attempts, o->plain, optimized, o->usage);
  execReleaseAfterQueued(ex, h);
}

static int test_main(const char *program) { @autoreleasepool {
  const char *lease = getenv("XN_GPU_LEASE_HELD");
  if (!lease || strcmp(lease, "1")) { fprintf(stderr, "needs XN_GPU_LEASE_HELD=1, through xn_lock.py gpu\n"); return 2; }
  alarm(60);
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) return 77;
  memLimitStart(dev, 1024);   // includes Mem and Exec's fixed buffers. Count the test textures separately.
  MemErr me = MEM_OK;
  Mem *mem = memCreate((__bridge void *)dev, &me);
  if (!mem) DIE("memCreate %s", memText(me));
  memSetGpuFallback(mem, 1);
  const ExecConfig ec = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 64, .sampler_rows = 8, .fault = on_fault, .ended = on_ended};
  ExecErr ee = EXEC_OK;
  if (!(ex = execCreate((__bridge void *)dev, mem, &ec, &ee))) DIE("execCreate %d", ee);
  mem_limit_idle = limit_idle;
  NSString *dir = [@(program) stringByDeletingLastPathComponent];
  NSData *lib[3];
  for (int i = 0; i < 3; i++) {
    NSString *file = [NSString stringWithFormat:@"plain_targets_%d.metallib", i];
    if (!(lib[i] = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:file]])) DIE("no %s", file.UTF8String);
  }
  const uint32_t fmt[] = {MTLPixelFormatRG8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Float, MTLPixelFormatDepth32Float_Stencil8};
  char why[160];
  const ExecHandle paint = execPipeline(ex, &(ExecPipelineDesc){
    .geometry_lib = lib[0].bytes, .geometry_bytes = lib[0].length, .pixel_lib = lib[1].bytes, .pixel_bytes = lib[1].length,
    .targets = 4, .format = {fmt[0], fmt[1], fmt[2], fmt[3]}, .depth_format = fmt[4], .samples = 1, .write_mask = {15, 15, 15, 15},
    .depth = {1, 1, MTLCompareFunctionAlways, 1, 255, 255}, .stencil_front = {0, 0, MTLStencilOperationReplace, MTLCompareFunctionAlways},
    .stencil_back = {0, 0, MTLStencilOperationReplace, MTLCompareFunctionAlways}}, why);
  if (!paint) DIE("scene pipeline %s", why);
  const ExecHandle show = execPipeline(ex, &(ExecPipelineDesc){
    .geometry_lib = lib[0].bytes, .geometry_bytes = lib[0].length, .pixel_lib = lib[2].bytes, .pixel_bytes = lib[2].length,
    .targets = 1, .format = {MTLPixelFormatRGBA8Unorm}, .samples = 1, .write_mask = {15}}, why);
  if (!show) DIE("row pipeline %s", why);
  watch(dev);
  scene(paint, fmt);
  view_case(show);
  formats_and_tiles();
  execDrain(ex);
  lazy();
  execReleaseAfterQueued(ex, paint);
  execReleaseAfterQueued(ex, show);
  execDrain(ex);
  const uint64_t bytes = atomic_load(&texture_bytes);
  CHECK(bytes < 64000000, "test textures used %llu bytes including replacements", bytes);
  mem_limit_idle = NULL;
  execDestroy(ex);
  memDestroy(mem);
  memLimitReport();
  const uint32_t f = atomic_load(&faults);
  printf("plain_targets_gpu: %d wrong, %u faults\n", bad, f);
  return bad || f;
} }
int main(int argc, char **argv) { (void)argc; return memLimitRc(test_main(argv[0])); }
