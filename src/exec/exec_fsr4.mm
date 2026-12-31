#include "exec_fsr4.h"
#include "fsr4_path.h"
#include "xn_repo_paths.h"
#include "fsr411_runtime.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <strings.h>

static_assert(XN_FSR4_CFG_LITE == 0 && XN_FSR4_CFG_LITE_RG == 1 &&
              XN_FSR4_CFG_FULL == 2 && XN_FSR4_CFG_FULL_RG == 3,
              "XnFsr4CfgMode ABI mismatch with EXEC_FSR4_MODE_*");

static const char *mode_name(XnFsr4CfgMode m) {
  switch (m) {
    case XN_FSR4_CFG_LITE:    return "lite";
    case XN_FSR4_CFG_LITE_RG: return "lite-rg";
    case XN_FSR4_CFG_FULL:    return "full";
    case XN_FSR4_CFG_FULL_RG: return "full-rg";
  }
  return "lite-rg";
}

static bool env_bool_on(const char *name) {
  const char *ev = std::getenv(name);
  if (!ev || !*ev) return false;
  return std::strcmp(ev, "1") == 0 || strcasecmp(ev, "true") == 0 ||
         strcasecmp(ev, "yes") == 0 || strcasecmp(ev, "on") == 0;
}

// 0 only in tests/unit/test_fsr4_lamp_gpu.m.
uint32_t g_xn_fsr4_history16 = 1u;
static bool ten_bits(void) { return !__atomic_load_n(&g_xn_fsr4_history16, __ATOMIC_RELAXED); }

// Each executor owns its history, precompiled sessions and scratch. Only the
// submit thread encodes. GPU completion never dereferences this object.
struct XnFsr4 {
  fsr411::Runtime runtime;
  fsr411::View view;
  fsr411::Options options;
  XnFsr4CfgMode mode;
  std::string reported;
  unsigned retry = 0;

  XnFsr4(id<MTLDevice> device, const std::string &root, XnFsr4CfgMode cfg_mode)
      : runtime(device, root, root + "/build"), mode(cfg_mode) {
    const bool lite = (cfg_mode == XN_FSR4_CFG_LITE || cfg_mode == XN_FSR4_CFG_LITE_RG);
    const bool reduced = (cfg_mode == XN_FSR4_CFG_LITE_RG || cfg_mode == XN_FSR4_CFG_FULL_RG);
    options.allowCompile = false;
    options.modelLite = lite;
    options.profile = lite ? fsr411::Profile::Int8Lite : fsr411::Profile::ExactFast;
    options.backend = fsr411::Backend::Native;
    options.reducedGrid.enabled = reduced;
    options.reducedGrid.fastHistory = ten_bits();

    // FSR 4.1.2 pixelization fix (XNATIVE_FSR4_PIXEL_FIX=1, off by default). Uses precompiled *_px2 POST metallib on 4.1.2 Lite full-grid
    // only; ignored on RG / 4.1.1 Full.
    if (env_bool_on("XNATIVE_FSR4_PIXEL_FIX")) {
      if (lite && !reduced) {
        const float strength = 0.5f; // fsr412::kPixelFixStrength -> pixelFixFloor = 0.6f
        options.pixelFixFloor = 1.0f - 0.8f * strength;
        options.pixelFix = options.pixelFixFloor < 1.0f;
        if (options.pixelFix) {
          fprintf(stderr, "[FSR4] pixelFix (px2) enabled via XNATIVE_FSR4_PIXEL_FIX (strength=%.2f floor=%.2f)\n",
                  strength, options.pixelFixFloor);
        }
      } else {
        fprintf(stderr, "[FSR4] XNATIVE_FSR4_PIXEL_FIX=1 ignored for mode=%s (applies to lite full-grid only)\n",
                mode_name(cfg_mode));
      }
    }

    // Sharpening of the finished frame (RCAS), 0..1; 0 is off.
    const float sharp = 0.3f;
    options.rcas = sharp > 0.0f;
    options.sharpness = sharp;
  }
};

XnFsr4 *xnFsr4Create(void *device, const char *root, int mode) {
  id<MTLDevice> gpu = (__bridge id<MTLDevice>)device;
  if (![gpu supportsFamily:MTLGPUFamilyApple10]) {
    fprintf(stderr, "[FSR4] Apple10 tensor hardware unavailable, using MetalFX Temporal\n");
    return nullptr;
  }
  XnFsr4CfgMode cfg_mode = (mode >= XN_FSR4_CFG_LITE && mode <= XN_FSR4_CFG_FULL_RG)
      ? static_cast<XnFsr4CfgMode>(mode)
      : XN_FSR4_CFG_LITE_RG;
  std::string resolved;
  if (root && *root) {
    resolved = root;
  } else if (const char *ev = std::getenv("XNATIVE_FSR4_ROOT"); ev && *ev) {
    resolved = ev;
  } else {
    char repo_fsr4[PATH_MAX] = "";
    if (xnRepoPath(repo_fsr4, sizeof repo_fsr4, "data/fsr4") && xnRepoIsDir(repo_fsr4))
      resolved = repo_fsr4;
    else
      resolved = XN_FSR4_ROOT;
  }
  return new XnFsr4(gpu, resolved, cfg_mode);
}

void xnFsr4Destroy(XnFsr4 *state) { delete state; }

// First load runs a synchronous MPP layout probe on a different queue.
// Do that before any game tickets can wait on the submission thread.
bool fsr411::Runtime::xnWarm(int tier, const Fsr4InputPrepared &input, const Options &options,
                             bool reduced, std::string &error) {
  if (!ensure_helpers(error)) return false;
  Session *session = options.modelLite
      ? ensure_lite_session(tier, input, options, Kernels::Mpp, error)
      : ensure_session(tier, input, options, Kernels::Mpp, error);
  if (!session) return false;
  if (!reduced) return true;
  if (!session->native.count(13)) {
    error = "reduced-grid session lacks native post_cnb (pass 13)";
    return false;
  }
  return ensure_rg_library(error) &&
         ensure_rg_heads_table(options.modelLite, options.ultraPerformance, false, error);
}

int xnFsr4Prewarm(XnFsr4 *s, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh) {
  if (!s || !rw || !rh || !uw || !uh || rw > uw || rh > uh) return 0;
  const uint32_t alignedUW = (uw + 7u) & ~7u;
  const uint32_t alignedUH = (uh + 7u) & ~7u;
  const int outTier = fsr411::required_tier(alignedUW, alignedUH);
  if (!outTier) return 0;
  @autoreleasepool {
    // A hint for the Series X scene plane (1080p, 1440p, 4K). No view, history,
    // frame slot or shared event is touched. A different key still loads on demand.
    const double start = CFAbsoluteTimeGetCurrent();
    Fsr4InputPrepared input = {};
    input.depthReversed = input.lowResMV = input.autoExposure = 1;
    auto options = s->options;
    const auto grid = fsr41x_rg::compute(rw, rh, uw, uh, options.colorspace, options.modelLite,
                                         options.reducedGrid, true, false);
    if (options.reducedGrid.enabled) {
      options.profile = options.modelLite ? fsr411::Profile::Int8Lite : fsr411::Profile::ExactFast;
      options.pixelFix = false;
      if (grid.active) {
        options.tier = grid.netTier;
        options.ultraPerformance = grid.ultraPerformance;
      }
    }
    const int tier = grid.active ? grid.netTier : outTier;
    if (tier != 1080 && tier != 2160 && tier != 4320) return 0;
    std::string error;
    bool ok = s->runtime.xnWarm(tier, input, options, grid.active, error);
    fprintf(stderr, "[FSR4] prewarm mode=%s tier=%d %ux%u -> %ux%u rg=%d px=%d %.1f ms %s\n",
            mode_name(s->mode), tier, rw, rh, uw, uh, int(grid.active), int(options.pixelFix),
            (CFAbsoluteTimeGetCurrent() - start) * 1e3, ok ? "ready" : error.c_str());
    return ok;
  }
}

static Fsr4InputSurface surface(id<MTLTexture> t) {
  return {uint32_t(t.width), uint32_t(t.height), 0, 0};
}

static bool readable(id<MTLTexture> t) {
  return t && !t.framebufferOnly && (!t.usage || (t.usage & MTLTextureUsageShaderRead));
}

static int encodeFrame(XnFsr4 *s, void *command_buffer, const XnFsr4Frame *f) {
  if (!s || !f) return 0;
  if (s->retry) { --s->retry; return 0; }
  s->options.reducedGrid.fastHistory = ten_bits();
  id cb = (__bridge id)command_buffer;
  fsr411::Frame frame;
  frame.color = (__bridge id<MTLTexture>)f->color;
  frame.depth = (__bridge id<MTLTexture>)f->depth;
  frame.motion = (__bridge id<MTLTexture>)f->motion;
  frame.output = (__bridge id<MTLTexture>)f->output;
  auto &i = frame.input;
  i.geometry.color = surface(frame.color);
  i.geometry.depth = surface(frame.depth);
  i.geometry.motion = surface(frame.motion);
  i.geometry.output = surface(frame.output);
  i.geometry.maxInputWidth = i.geometry.color.width;
  i.geometry.maxInputHeight = i.geometry.color.height;
  i.rw = f->in_w; i.rh = f->in_h;
  i.uw = f->out_w; i.uh = f->out_h;
  i.jitterX = f->jitter_x; i.jitterY = f->jitter_y;
  i.mvScaleX = f->mv_x; i.mvScaleY = f->mv_y;
  i.preExposure = f->pre_exposure;
  i.depthReversed = f->depth_reversed;
  i.reset = f->reset;
  i.autoExposure = 1;
  i.inputContentProperties = i.rw != frame.color.width || i.rh != frame.color.height;

  std::string error;
  const auto depth = frame.depth.pixelFormat;
  const bool metal4 = cb && [cb respondsToSelector:@selector(beginCommandBufferWithAllocator:)];
  if (!cb || (!metal4 && (![(id<MTLCommandBuffer>)cb retainedReferences] ||
                          [(id<MTLCommandBuffer>)cb status] != MTLCommandBufferStatusNotEnqueued)) ||
      !readable(frame.color) || !readable(frame.depth) || !readable(frame.motion) ||
      frame.color.pixelFormat != MTLPixelFormatRGBA16Float ||
      (depth != MTLPixelFormatDepth32Float_Stencil8 && depth != MTLPixelFormatDepth32Float &&
       depth != MTLPixelFormatR32Float) || frame.motion.pixelFormat != MTLPixelFormatRG16Float ||
      (frame.output.pixelFormat != MTLPixelFormatRGBA16Float &&
       frame.output.pixelFormat != MTLPixelFormatRG11B10Float) || frame.output.framebufferOnly ||
      frame.output == frame.color || !(frame.output.usage & MTLTextureUsageShaderWrite) ||
      i.uw != frame.output.width || i.uh != frame.output.height ||
      i.rw > i.uw || i.rh > i.uh || !i.mvScaleX || !i.mvScaleY) {
    error = "incompatible Series X textures or motion scale";
  } else if (s->runtime.encode(cb, s->view, frame, s->options, error)) {
    if (s->reported != s->view.variantKey) {
      s->reported = s->view.variantKey;
      fprintf(stderr, "[FSR4] mode=%s %ux%u -> %ux%u %s backend=%s m4=%d rg=%d px=%d reversed=%d ae=%d rcas=%d(%.2f)\n",
              mode_name(s->mode), i.rw, i.rh, i.uw, i.uh, s->reported.c_str(), s->view.backendLabel.c_str(),
              int(metal4), int(s->view.rgActive), int(s->options.pixelFix), i.depthReversed, i.autoExposure,
              int(s->options.rcas), s->options.sharpness);
    }
    return 1;
  }
  s->view.invalidate();
  s->reported.clear();
  s->retry = 119; // Avoid reloading a missing graph on every frame.
  fprintf(stderr, "[FSR4] using MetalFX Temporal: %s\n", error.c_str());
  return 0;
}

int xnFsr4Encode(XnFsr4 *s, void *command_buffer, const XnFsr4Frame *f) {
  // Runtime setup and encode can create temporary Metal objects, notably
  // on a variant change. Drain them here even when the caller keeps an
  // outer pool across many operations. The command buffer retains its inputs.
  @autoreleasepool {
    return encodeFrame(s, command_buffer, f);
  }
}
