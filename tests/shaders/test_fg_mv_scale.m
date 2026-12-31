// Which motionVectorScale MTL4FXFrameInterpolator wants for our motion texture. A 1920x1080 pair: a white bar at X = 400..480 moves +40 output pixels
// to X = 440..520. The 1120x624 RG16Float motion texture holds prev - cur in render pixels = (-40 * 1120/1920, 0). At t = 0.5 the bar must be at X =
// 420..500 (centroid 460.0). Each case uses the same descriptor as exec_metal.m (fgInterpObj) and reports the bar on row 540. Needs the GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { OW = 1920, OH = 1080, IW = 1120, IH = 624, ROW = 540 };
static const float kTargetL = 420.0f, kTargetR = 500.0f, kTargetC = 460.0f;

static id<MTLTexture> make_tex(id<MTLDevice> dev, id<MTLResidencySet> rs, MTLPixelFormat fmt, unsigned w, unsigned h,
                               MTLTextureUsage usage, MTLStorageMode mode) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
  td.usage = usage;
  td.storageMode = mode;
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  if (t) [rs addAllocation:t];
  return t;
}

// BGRA8 frame: black with a full-height white bar over [x0, x1).
static void fill_bar(id<MTLTexture> t, unsigned x0, unsigned x1) {
  uint32_t *px = calloc((size_t)OW * OH, 4);
  for (unsigned y = 0; y < OH; ++y)
    for (unsigned x = 0; x < OW; ++x) px[(size_t)y * OW + x] = (x >= x0 && x < x1) ? 0xffffffffu : 0xff000000u;
  [t replaceRegion:MTLRegionMake2D(0, 0, OW, OH) mipmapLevel:0 withBytes:px bytesPerRow:OW * 4];
  free(px);
}

typedef struct { const char *name; float sx, sy; } Case;
typedef struct { float left, right, centroid, peak, ghost; int ok; } Bar;

// Row analysis on the green channel: half-max edges, intensity-weighted centroid of pixel centres, and the energy left
// outside the expected [420, 500) bar (a cross-fade or a wrong-direction warp shows up there).
static Bar analyse(const uint8_t *row) {
  Bar b = {-1, -1, -1, 0, 0, 0};
  double sw = 0, sx = 0;
  for (unsigned x = 0; x < OW; ++x) {
    float v = row[x * 4 + 1];
    if (v > b.peak) b.peak = v;
    if (v > 16) { sw += v; sx += (x + 0.5) * v; }
    if (v > 16 && (x < (unsigned)kTargetL - 2 || x >= (unsigned)kTargetR + 2)) b.ghost += v / 255.0f;
  }
  float half = b.peak * 0.5f;
  for (unsigned x = 0; x < OW; ++x)
    if (row[x * 4 + 1] >= half && b.peak > 16) { if (b.left < 0) b.left = (float)x; b.right = (float)(x + 1); }
  b.centroid = sw > 0 ? (float)(sx / sw) : -1;
  b.ok = sw > 0 && fabsf(b.centroid - kTargetC) <= 2.0f && fabsf(b.left - kTargetL) <= 3.0f &&
         fabsf(b.right - kTargetR) <= 3.0f;
  return b;
}

static int run_case(id<MTLDevice> dev, id<MTL4Compiler> compiler, const Case *c, Bar *out) {
  MTLFXFrameInterpolatorDescriptor *fd = [MTLFXFrameInterpolatorDescriptor new];
  fd.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
  fd.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
  fd.depthTextureFormat = MTLPixelFormatR32Float;
  fd.motionTextureFormat = MTLPixelFormatRG16Float;
  fd.inputWidth = IW;
  fd.inputHeight = IH;
  fd.outputWidth = OW;
  fd.outputHeight = OH;
  id<MTL4FXFrameInterpolator> fi = [fd newFrameInterpolatorWithDevice:dev compiler:compiler];
  if (!fi) { fprintf(stderr, "[FG_MV] %s: newFrameInterpolator FAILED\n", c->name); return 1; }

  id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
  id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:NULL];
  MTLTextureUsage cu = fi.colorTextureUsage | MTLTextureUsageShaderRead;
  id<MTLTexture> prev = make_tex(dev, rs, MTLPixelFormatBGRA8Unorm, OW, OH, cu, MTLStorageModeShared);
  id<MTLTexture> curr = make_tex(dev, rs, MTLPixelFormatBGRA8Unorm, OW, OH, cu, MTLStorageModeShared);
  id<MTLTexture> depth = make_tex(dev, rs, MTLPixelFormatR32Float, IW, IH, fi.depthTextureUsage | MTLTextureUsageShaderRead,
                                  MTLStorageModeShared);
  id<MTLTexture> motion = make_tex(dev, rs, MTLPixelFormatRG16Float, IW, IH,
                                   fi.motionTextureUsage | MTLTextureUsageShaderRead, MTLStorageModeShared);
  id<MTLTexture> output = make_tex(dev, rs, MTLPixelFormatBGRA8Unorm, OW, OH,
                                   fi.outputTextureUsage | MTLTextureUsageShaderRead, MTLStorageModePrivate);
  id<MTLBuffer> readback = [dev newBufferWithLength:(size_t)OW * 4 options:MTLResourceStorageModeShared];
  if (!q || !rs || !prev || !curr || !depth || !motion || !output || !readback) {
    fprintf(stderr, "[FG_MV] %s: resource creation FAILED\n", c->name);
    return 1;
  }
  [rs addAllocation:readback];
  [rs commit];
  [q addResidencySet:rs];

  fill_bar(prev, 400, 480);
  fill_bar(curr, 440, 520);
  float *z = malloc((size_t)IW * IH * 4);
  _Float16 *mv = malloc((size_t)IW * IH * 4);
  const _Float16 mvx = (_Float16)(-40.0f * ((float)IW / (float)OW));  // -23.3333 render px (prev - cur)
  for (size_t i = 0; i < (size_t)IW * IH; ++i) { z[i] = 0.5f; mv[2 * i] = mvx; mv[2 * i + 1] = 0; }
  [depth replaceRegion:MTLRegionMake2D(0, 0, IW, IH) mipmapLevel:0 withBytes:z bytesPerRow:IW * 4];
  [motion replaceRegion:MTLRegionMake2D(0, 0, IW, IH) mipmapLevel:0 withBytes:mv bytesPerRow:IW * 4];
  free(z);
  free(mv);

  id<MTLFence> fence = [dev newFence];
  fi.fence = fence;
  int rc = 0;
  // Pass 0 fills the history (shouldResetHistory = YES, as exec does on its first pair); pass 1 is the steady result. Both are reported.
  for (int pass = 0; pass < 2 && !rc; ++pass) {
    fi.colorTexture = curr;
    fi.prevColorTexture = prev;
    fi.depthTexture = depth;
    fi.motionTexture = motion;
    fi.outputTexture = output;
    fi.motionVectorScaleX = c->sx;
    fi.motionVectorScaleY = c->sy;
    fi.jitterOffsetX = 0.0f;
    fi.jitterOffsetY = 0.0f;
    fi.deltaTime = 0.0333f;
    fi.nearPlane = 0.15f;
    fi.farPlane = 10000.0f;
    fi.fieldOfView = 41.32f;
    fi.aspectRatio = 16.0f / 9.0f;
    fi.depthReversed = YES;
    fi.shouldResetHistory = pass == 0;

    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    [cb beginCommandBufferWithAllocator:alloc];
    [fi encodeToCommandBuffer:cb];
    id<MTL4ComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc waitForFence:fence beforeEncoderStages:MTLStageBlit | MTLStageDispatch];
    [enc copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, ROW, 0)
              sourceSize:MTLSizeMake(OW, 1, 1) toBuffer:readback destinationOffset:0
  destinationBytesPerRow:OW * 4 destinationBytesPerImage:OW * 4];
    [enc endEncoding];
    [cb endCommandBuffer];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *opt = [MTL4CommitOptions new];
    __block int failed = 0;
    [opt addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
      (void)alloc;
      if (f.error) { fprintf(stderr, "[FG_MV] %s: GPU error %s\n", c->name, f.error.description.UTF8String); failed = 1; }
      dispatch_semaphore_signal(done);
    }];
    [q commit:(id<MTL4CommandBuffer>[]){cb} count:1 options:opt];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
      fprintf(stderr, "[FG_MV] %s: timeout\n", c->name);
      return 1;  // never reuse resources the GPU may still own
    }
    if (failed) { rc = 1; break; }
    Bar b = analyse(readback.contents);
    printf("[FG_MV] case=%-14s scale=(%9.4f,%8.4f) pass=%d left=%6.1f right=%6.1f centroid=%8.3f (target %.1f, err %+7.3f) "
           "peak=%3.0f ghost=%7.2f %s\n",
           c->name, c->sx, c->sy, pass, b.left, b.right, b.centroid, kTargetC, b.centroid - kTargetC, b.peak, b.ghost,
           b.ok ? "HIT" : "miss");
    *out = b;
  }
  [q removeResidencySet:rs];
  return rc;
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) return 77;
    if (![MTLFXFrameInterpolatorDescriptor supportsMetal4FX:dev]) {
      fprintf(stderr, "[FG_MV] MTL4FX frame interpolation unsupported\n");
      return 77;
    }
    id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:NULL];
    if (!compiler) return 1;
    const float ox = (float)OW / IW, oy = (float)OH / IH;
    const Case cases[] = {
      {"render_px", 1.0f, 1.0f},           // xnative default (fgMvScale = 1)
      {"output_px", ox, oy},               // XNATIVE_FG_MV_OUT=1
      {"render_px_neg", -1.0f, -1.0f},     // sign sanity
      {"output_px_neg", -ox, -oy},
    };
    const unsigned n = sizeof cases / sizeof cases[0];
    Bar bars[sizeof cases / sizeof cases[0]];
    int rc = 0, best = -1;
    for (unsigned i = 0; i < n; ++i) {
      if (run_case(dev, compiler, &cases[i], &bars[i])) { rc = 1; continue; }
      if (best < 0 || fabsf(bars[i].centroid - kTargetC) < fabsf(bars[best].centroid - kTargetC)) best = (int)i;
    }
    if (best >= 0)
      printf("[FG_MV] best=%s scale=(%.4f,%.4f) centroid=%.3f err=%+.3f %s\n", cases[best].name, cases[best].sx,
             cases[best].sy, bars[best].centroid, bars[best].centroid - kTargetC,
             bars[best].ok ? "HIT 460" : "no case hit 460 within 2 px");
    printf("[FG_MV] rc=%d\n", rc ? rc : (best >= 0 && bars[best].ok) ? 0 : 2);
    return rc ? rc : (best >= 0 && bars[best].ok) ? 0 : 2;
  }
}
