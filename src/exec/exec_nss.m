// exec_nss.m: Metal side of exec_nss.h.
#import <Metal/Metal.h>
#include "exec_nss.h"
#include "xn_repo_paths.h"
#import "../nss/NSSMetal.h"

struct XnNss {
  void *up;              // NSSUpscaler, retained
  uint32_t size[4];
  int logged;
  uint32_t pictures;
};

XnNss *xnNssCreate(void *device, const char *dir, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h) {
  @autoreleasepool {
    char path[PATH_MAX] = "";
    if (dir && *dir) snprintf(path, sizeof path, "%s", dir);
    else if (!xnRepoPath(path, sizeof path, "data/nss")) path[0] = 0;
    if (!path[0] || !xnRepoIsDir(path)) { fprintf(stderr, "[NSS] no data/nss, tools/nss_data.sh makes it: Arm's upscaler is not available\n"); return NULL; }
    [NSSUpscaler setLogHandler:^(NSString *s) { fprintf(stderr, "[NSS] %s\n", s.UTF8String); }];
    NSSUpscalerDescriptor *n = [NSSUpscalerDescriptor new];
    n.inputWidth = in_w; n.inputHeight = in_h; n.outputWidth = out_w; n.outputHeight = out_h;
    n.quality = NSSQualityMid;
    n.resourceDirectory = [NSURL fileURLWithPath:@(path) isDirectory:YES];
    NSError *err = nil;
    const double t0 = CFAbsoluteTimeGetCurrent();
    NSSUpscaler *up = [[NSSUpscaler alloc] initWithDevice:(__bridge id<MTLDevice>)device descriptor:n error:&err];
    fprintf(stderr, "[NSS] %ux%u -> %ux%u quality %ld: %s, %.0f ms\n", in_w, in_h, out_w, out_h, (long)n.quality, up ? "ready" : err.localizedDescription.UTF8String ?: "failed",
            (CFAbsoluteTimeGetCurrent() - t0) * 1e3);
    if (!up) return NULL;
    XnNss *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->up = (void *)CFBridgingRetain(up);
    s->size[0] = in_w; s->size[1] = in_h; s->size[2] = out_w; s->size[3] = out_h;
    return s;
  }
}

uint32_t g_xn_nss_test;
int xnNssEncode(XnNss *s, void *command_buffer, const XnFsr4Frame *f) {
  if (!s || !f || !command_buffer || f->in_w != s->size[0] || f->in_h != s->size[1] || f->out_w != s->size[2] || f->out_h != s->size[3]) return 0;
  @autoreleasepool {
    NSSUpscaler *up = (__bridge NSSUpscaler *)s->up;
    up.colorTexture = (__bridge id<MTLTexture>)f->color;
    up.depthTexture = (__bridge id<MTLTexture>)f->depth;
    up.motionTexture = (__bridge id<MTLTexture>)f->motion;
    up.outputTexture = (__bridge id<MTLTexture>)f->output;
    // NSS_TEST, only for finding faults: 1 the jitter with the other sign (32: y once more, so 32 alone turns y, 33 turns x), 2 none, 4 every picture without the last one, 8 no motion, 16 no exposure of its own
    const uint32_t test = __atomic_load_n(&g_xn_nss_test, __ATOMIC_RELAXED);
    const float js = test & 2u ? 0.f : test & 1u ? -1.f : 1.f, jy = test & 32u ? -js : js;
    up.jitterOffsetX = f->jitter_x * js; up.jitterOffsetY = f->jitter_y * jy;
    up.motionVectorScaleX = f->mv_x; up.motionVectorScaleY = f->mv_y;
    up.depthReversed = f->depth_reversed != 0;
    if (test & 8u) up.motionVectorScaleX = up.motionVectorScaleY = 0;
    up.reset = f->reset != 0 || (test & 4u);
    // As FSR 4: brightness from the picture itself. Arm's network and its blending expect a middle around 0.1; NSS_TEST 16: the game's values as they are.
    up.autoExposure = !(test & 16u);
    up.preExposure = 1.0f;
    [up encodeToMTL4CommandBuffer:(__bridge id<MTL4CommandBuffer>)command_buffer fence:nil];
    up.colorTexture = nil; up.depthTexture = nil; up.motionTexture = nil; up.outputTexture = nil;   // let go of the game's images
    if (++s->pictures % 300 == 100) fprintf(stderr, "[NSS] picture %u, exposure %g, jitter %g %g\n", s->pictures, (double)up.exposureNow, (double)f->jitter_x, (double)f->jitter_y);
    if (!s->logged) { s->logged = 1; fprintf(stderr, "[NSS] first picture, the game's pre-exposure %g\n", (double)f->pre_exposure); }
  }
  return 1;
}

void xnNssDestroy(XnNss *s) {
  if (!s) return;
  CFBridgingRelease(s->up);
  free(s);
}
