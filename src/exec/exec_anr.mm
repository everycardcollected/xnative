// exec_anr.mm: Metal host side of exec_anr.h.
#import <Metal/Metal.h>
#include <atomic>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "exec_anr.h"
#include "xn_repo_paths.h"
#include "anr_live.h"

// What the package's hook answers in its own setting: always one picture in between.
extern "C" int fsr4_anr_selected_mode(void) { return 1; }
extern "C" int fsr4_anr_multiplier(void) { return 2; }

static std::atomic<uint64_t> g_size{0};   // what was prepared: another size would load the network again in the middle of a picture
static uint64_t size_key(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return uint64_t(a) << 48 | uint64_t(b) << 32 | uint64_t(c) << 16 | d; }

int xnAnrSetup(void) {
  char root[PATH_MAX] = "";
  if (!xnRepoPath(root, sizeof root, "data/anr") || !xnRepoIsDir(root)) return 0;
  const std::string runtime = std::string(root) + "/runtime_v20";
  if (!xnRepoIsDir(runtime.c_str())) return 0;
  setenv("FSR4_ANR_RUNTIME", runtime.c_str(), 0);
  setenv("FSR4_ROOT", root, 0);                    // build/anr_helpers_ui_v2.metallib
  setenv("FSR4_ANR_STATUS_DISABLED", "1", 0);      // no status file
  return 1;
}

static int encode(const XnAnrFrame *f) {
  Fsr4AnrFrame a = {};
  a.structSize = sizeof a; a.abiVersion = FSR4_ANR_FG_ABI;
  a.device = f->device; a.commandBuffer = f->command_buffer; a.owner = const_cast<void *>(f->owner); a.fence = f->fence;
  a.color = f->color; a.depth = f->depth; a.motion = f->motion; a.output = f->output;
  a.rw = f->in_w; a.rh = f->in_h; a.uw = f->out_w; a.uh = f->out_h;
  a.motionScaleX = f->mv_x; a.motionScaleY = f->mv_y;
  a.nearPlane = f->near_plane; a.farPlane = f->far_plane; a.deltaTime = f->dt; a.fieldOfView = f->fov; a.aspectRatio = float(f->out_w) / float(f->out_h);
  a.reset = f->reset; a.depthReversed = f->depth_reversed;
  a.colorEncoding = 1;   // display values
  const int r = fsr4_anr_encode_frame(&a);
  if (r == 0) {
    static std::atomic<int> said{0};
    if (said.fetch_add(1) < 8) { Fsr4AnrStatus s = {}; fsr4_anr_get_status(&s); fprintf(stderr, "[ANR] refused: %s\n", s.reason); }
  }
  return r;
}

int xnAnrEncode(const XnAnrFrame *f) {
  if (!f || g_size.load(std::memory_order_acquire) != size_key(f->in_w, f->in_h, f->out_w, f->out_h)) return 0;
  return encode(f);
}

int xnAnrPrepare(void *device, const void *owner, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h) {
  @autoreleasepool {
    id<MTLDevice> d = (__bridge id<MTLDevice>)device;
    const double t0 = CFAbsoluteTimeGetCurrent();
    id<MTLTexture> (^tex)(MTLPixelFormat, uint32_t, uint32_t) = ^(MTLPixelFormat p, uint32_t w, uint32_t h) {
      MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:p width:w height:h mipmapped:NO];
      t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModePrivate;
      return [d newTextureWithDescriptor:t];
    };
    id<MTLTexture> c = tex(MTLPixelFormatBGRA8Unorm, out_w, out_h), o = tex(MTLPixelFormatBGRA8Unorm, out_w, out_h), z = tex(MTLPixelFormatR32Float, in_w, in_h), m = tex(MTLPixelFormatRG16Float, in_w, in_h);
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; id<MTL4CommandAllocator> al = [d newCommandAllocator]; id<MTL4CommandBuffer> cb = [d newCommandBuffer]; id<MTLSharedEvent> ev = [d newSharedEvent];
    if (!c || !o || !z || !m || !q || !al || !cb || !ev) return 0;
    [cb beginCommandBufferWithAllocator:al];
    XnAnrFrame f = {};
    f.device = device; f.command_buffer = (__bridge void *)cb; f.owner = owner;
    f.color = (__bridge void *)c; f.output = (__bridge void *)o; f.depth = (__bridge void *)z; f.motion = (__bridge void *)m;
    f.in_w = in_w; f.in_h = in_h; f.out_w = out_w; f.out_h = out_h; f.mv_x = f.mv_y = 1; f.near_plane = 0.1f; f.far_plane = 10000; f.dt = 1.f / 30; f.fov = 60; f.depth_reversed = 1; f.reset = 1;
    const int r = encode(&f);
    [cb endCommandBuffer];
    const id<MTL4CommandBuffer> list[] = {cb};
    [q commit:list count:1]; [q signalEvent:ev value:1];
    const bool done = [ev waitUntilSignaledValue:1 timeoutMS:10000];
    const int ok = r != 0 && done;
    if (ok) g_size.store(size_key(in_w, in_h, out_w, out_h), std::memory_order_release);
    fprintf(stderr, "[ANR] %ux%u, depth and motion %ux%u: %s, %.0f ms\n", out_w, out_h, in_w, in_h, ok ? "ready" : "not available", (CFAbsoluteTimeGetCurrent() - t0) * 1e3);
    return ok;
  }
}

void xnAnrForget(void *device, const void *owner) { fsr4_anr_release_owner(device, const_cast<void *>(owner)); }
