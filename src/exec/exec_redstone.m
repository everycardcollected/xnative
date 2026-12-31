// exec_redstone.m: runs the network of exec_redstone.h.
// One picture: the motion at a third of the size, taken from the nearest neighbour (dilate). Then "splat": every pixel is thrown along
// its motion, the nearest one wins. Once all the way back, which gives the motion forward (with the camera's own movement where a pixel
// did not move by itself), and once half the way from each side. After that the 191 steps of the network: 0 to 151 work out the motion
// from the two pictures, 152 to 189 how to mix, 190 writes the picture; ours in its place (redstone_even, redstone_made) mends two faults
// of it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <simd/simd.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_redstone.h"
#include "exec_fg_cam.h"
#include "xn_repo_paths.h"

enum { STEPS = 191, PROGRAMS = STEPS + 7, SIZES = 92, RING = 6, SCRATCH = 0x37b1240 };   // the network's working memory, AMD's number for up to 3840x2160
enum { B_WEIGHTS = 0, B_SCRATCH = 1, B_FRAME = 2, B_SIZES = 3, B_NUMBERS = 4 };
typedef struct { uint32_t x, y, z, w; } U4;
typedef struct { U4 sizes[SIZES], groups[STEPS], local[STEPS]; } Table;   // groups.w: may run beside the step before it
// redstone.plan (tools/redstone/plan.py): which steps run in which order, and what differs from AMD's table. own: the shared program of steps that differ only in numbers.
typedef struct { uint32_t step, beside; } Run;
typedef struct { uint32_t own, groups_z, local_z, pair, numbers[16]; } Change;   // pair: steps 151, 152 and 190 are the short forms (picture.h), the same for all steps
typedef struct { uint32_t magic, runs; Run run[STEPS]; Change change[STEPS]; } Plan;
enum { PLAN_MAGIC = 0x31504e58, NO_SHARED = 0xffffffffu };
typedef struct { uint32_t in[2], out[2], small[2], reversed, pad; float mv_scale[2], amount, sign; } Move;   // == redstone_move.metal
typedef struct { simd_float4x4 to_cur, to_prev2; uint32_t out[2], small[2]; uint32_t cam, pad[3]; } Forward;
typedef struct {   // AMD's CsFrameInterpolationConstants
  uint32_t render[2], display[2]; int32_t reset; uint32_t transfer; int32_t hudless, flags; float lum[2], rect_min[2], rect_max[2]; uint32_t pad1[2]; float bar[3]; uint32_t pad2;
} FrameConst;
_Static_assert(sizeof(FrameConst) == 0x50, "AMD's layout");
typedef struct { FrameConst frame; uint8_t p0[256 - sizeof(FrameConst)]; Move move[4]; uint8_t p1[256 - 4 * sizeof(Move)]; Forward fwd; } PerFrame;

@interface XnRedstone : NSObject {
 @public
  id<MTLDevice> dev; uint32_t w, h, nw, nh, sw, sh;   // the picture, what the network works at, the thrown motion
  Table table; Plan plan;
  id<MTLComputePipelineState> step[STEPS], dilate, splat, forward, unpack, pair, even, made, less;   // less: the smaller copies, only with a smaller network; even, made: in place of the last step, NULL when the folder is older
  id<MTLBuffer> weights, scratch, sizes, numbers, ring[RING], thrown[3];
  id<MTLTexture> mv[2], depth[2], ahead, flow[2], half_way[2], moves, seen, none, shares, small[2]; int seen_as_is;   // seen_as_is: half_way are the thrown buffers themselves, nothing to copy
  id<MTLSamplerState> linear;
  id<MTL4ArgumentTable> args; id<MTLResidencySet> live; id<MTLFence> mine[2]; void *whose[2]; int used[2];   // mine: one picture's work after the last one's, they share the working memory. A fence
  // orders one queue only and the presents come from two, so each queue has its own, told apart by the caller's fence; between the queues the caller's events order the work
 
  uint64_t n; int have, cam_have[2]; simd_double4x4 vp, back; double anchor[3];   // this picture's world to clip; back: the last picture's clip to the one before it; anchor: what vp counts from
}
@end
@implementation XnRedstone
@end

static BOOL dir_of(char out[PATH_MAX]) {
  const char *other = getenv("XNATIVE_REDSTONE_LIVE");   // for tests
  if (other && *other) return strlcpy(out, other, PATH_MAX) < PATH_MAX && xnRepoIsDir(out);
  return xnRepoPath(out, PATH_MAX, "data/redstone/live") && xnRepoIsDir(out);
}
static NSString *in_dir(const char *root, NSString *name) { return [@(root) stringByAppendingPathComponent:name]; }
static NSString *table_name(uint32_t w, uint32_t h) { return [NSString stringWithFormat:@"%ux%u.bin", w, h]; }

int xnRedstoneHere(uint32_t w, uint32_t h) {
  char root[PATH_MAX] = "";
  if (!dir_of(root)) return 0;
  NSFileManager *m = NSFileManager.defaultManager;
  return [m fileExistsAtPath:in_dir(root, table_name(w, h))] && [m fileExistsAtPath:in_dir(root, @"weights.bin")] && [m fileExistsAtPath:in_dir(root, @"redstone.metallib")];
}

// AMD's own order when the folder has no plan: every step, one after the other.
static BOOL read_plan(XnRedstone *r, const char *root) {
  Plan *p = &r->plan; NSData *d = [NSData dataWithContentsOfFile:in_dir(root, @"redstone.plan")];
  if (!d) {
    p->runs = STEPS;
    for (uint32_t i = 0; i < STEPS; i++) { p->run[i] = (Run){i, r->table.groups[i].w}; p->change[i].own = NO_SHARED; }
    return YES;
  }
  if (d.length != sizeof *p) return NO;
  memcpy(p, d.bytes, sizeof *p);
  BOOL ok = p->magic == PLAN_MAGIC && p->runs > 0 && p->runs <= STEPS && !p->run[0].beside;
  for (uint32_t i = 0; ok && i < p->runs; i++) ok = p->run[i].step < STEPS;
  for (uint32_t i = 0; ok && i < STEPS; i++) {
    const Change *c = &p->change[i];
    if (c->groups_z) r->table.groups[i].z = c->groups_z;
    if (c->local_z) r->table.local[i].z = c->local_z;
    ok = c->pair == p->change[0].pair;
  }
  return ok;
}
static NSString *program_of(const XnRedstone *r, uint32_t i) {
  const uint32_t own = r->plan.change[i].own;
  return own == NO_SHARED ? [NSString stringWithFormat:@"mlfi_4k_pass%u", i] : [NSString stringWithFormat:@"mlfi_shared_%u", own];
}

static id<MTLTexture> tex(XnRedstone *r, MTLPixelFormat f, uint32_t w, uint32_t h) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModePrivate; t.hazardTrackingMode = MTLHazardTrackingModeUntracked;
  id<MTLTexture> x = [r->dev newTextureWithDescriptor:t];
  if (x) [r->live addAllocation:x];
  return x;
}
static id<MTLBuffer> buf(XnRedstone *r, size_t n, MTLResourceOptions o) {
  id<MTLBuffer> b = [r->dev newBufferWithLength:n options:o | MTLResourceHazardTrackingModeUntracked];
  if (b) [r->live addAllocation:b];
  return b;
}

// The network only works out the motion and how to mix; the last step takes the pixels from the two real pictures. So it may work at a smaller size than the picture
// (on two smaller copies made here: it takes its size from them), with our last step for that (tools/redstone/redstone_small.metal) in redstone_small.metallib beside the library.
int xnRedstoneNetHere(uint32_t w, uint32_t h, uint32_t net_h) {
  char root[PATH_MAX] = "";
  if (!net_h || net_h >= h) return xnRedstoneHere(w, h);
  return net_h * w % h == 0 && xnRedstoneHere(net_h * w / h, net_h) && dir_of(root) && [NSFileManager.defaultManager fileExistsAtPath:in_dir(root, @"redstone_small.metallib")];
}
void *xnRedstoneCreate(void *device, uint32_t w, uint32_t h) { return xnRedstoneCreateNet(device, w, h, 0); }
void *xnRedstoneCreateNet(void *device, uint32_t w, uint32_t h, uint32_t net_h) {
  @autoreleasepool {
    const double t0 = CFAbsoluteTimeGetCurrent();
    char root[PATH_MAX] = "";
    const uint32_t nw = net_h && net_h < h ? net_h * w / h : w, nh = net_h && net_h < h ? net_h : h; const int less = nh != h;
    if (!device || !xnRedstoneNetHere(w, h, net_h) || !dir_of(root)) { fprintf(stderr, "[Redstone] nothing made for %ux%u, network %ux%u, in data/redstone/live (tools/redstone/make.sh)\n", w, h, nw, nh); return NULL; }
    XnRedstone *r = [XnRedstone new];
    r->dev = (__bridge id<MTLDevice>)device; r->w = w; r->h = h; r->nw = nw; r->nh = nh; r->sw = w / 3; r->sh = h / 3;
    NSError *e = nil;
    NSData *t = [NSData dataWithContentsOfFile:in_dir(root, table_name(nw, nh))], *wd = [NSData dataWithContentsOfFile:in_dir(root, @"weights.bin") options:NSDataReadingMappedIfSafe error:&e];
    if (t.length != sizeof r->table || !wd.length) { fprintf(stderr, "[Redstone] data/redstone/live is damaged\n"); return NULL; }
    memcpy(&r->table, t.bytes, sizeof r->table);
    if (!read_plan(r, root)) { fprintf(stderr, "[Redstone] data/redstone/live/redstone.plan is damaged\n"); return NULL; }
    int32_t *const like = calloc(PROGRAMS, sizeof *like);   // -1: does not run; another step: the same program as that one; itself: to be made
    for (int i = 0; i < PROGRAMS; i++) like[i] = i < STEPS || (i == STEPS + 4 && !r->plan.change[0].pair) ? -1 : i;
    for (uint32_t k = 0; k < r->plan.runs; k++) {
      const uint32_t i = r->plan.run[k].step, own = r->plan.change[i].own; like[i] = (int32_t)i;
      for (uint32_t j = 0; own != NO_SHARED && j < k; j++) if (r->plan.change[r->plan.run[j].step].own == own) { like[i] = like[r->plan.run[j].step]; break; }
    }
    r->live = [r->dev newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&e];
    id<MTLLibrary> lib = r->live ? [r->dev newLibraryWithURL:[NSURL fileURLWithPath:in_dir(root, @"redstone.metallib")] error:&e] : nil;
    if (!lib) { fprintf(stderr, "[Redstone] library: %s\n", e.localizedDescription.UTF8String ?: "?"); free(like); return NULL; }
    const BOOL ours = r->plan.magic == PLAN_MAGIC && !r->plan.change[0].pair && [lib.functionNames containsObject:@"redstone_made"];
    if (!ours) like[STEPS + 5] = like[STEPS + 6] = -1;
    // The finished GPU programs are kept beside the library: preparing them takes minutes, reading them a moment. A system update makes them useless, then they are made again.
    NSURL *kept = [NSURL fileURLWithPath:in_dir(root, @"redstone.gpu")];
    MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new]; ad.url = kept;
    id<MTLBinaryArchive> archive = [NSFileManager.defaultManager fileExistsAtPath:kept.path] ? [r->dev newBinaryArchiveWithDescriptor:ad error:&e] : nil;
    id<MTLComputePipelineState> __strong *made = (id<MTLComputePipelineState> __strong *)calloc(PROGRAMS, sizeof *made);
    MTLComputePipelineDescriptor *__strong *how = (MTLComputePipelineDescriptor *__strong *)calloc(PROGRAMS, sizeof *how);
    BOOL *missed = calloc(PROGRAMS, sizeof *missed);
    dispatch_apply(PROGRAMS, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t i) {
      static NSString *const own[] = {@"redstone_dilate", @"redstone_splat", @"redstone_forward", @"redstone_unpack", @"redstone_pair", @"redstone_even", @"redstone_made"};
      if (like[i] != (int32_t)i) return;
      NSString *name = i < STEPS ? program_of(r, (uint32_t)i) : own[i - STEPS];
      NSError *err = nil; MTLComputePipelineDescriptor *pd = how[i] = [MTLComputePipelineDescriptor new];
      pd.computeFunction = [lib newFunctionWithName:name];
      if (pd.computeFunction && archive) { pd.binaryArchives = @[archive]; made[i] = [r->dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&err]; pd.binaryArchives = nil; }
      if (pd.computeFunction && !made[i]) { missed[i] = YES; err = nil; made[i] = [r->dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone reflection:nil error:&err]; }
      const U4 l = i < STEPS ? r->table.local[i] : (U4){8, 8, 1, 0};
      if (!made[i] || made[i].maxTotalThreadsPerThreadgroup < l.x * l.y * l.z || (l.x == 32 && made[i].threadExecutionWidth != 32)) {
        fprintf(stderr, "[Redstone] %s: %s\n", name.UTF8String, err.localizedDescription.UTF8String ?: "missing or of the wrong width"); made[i] = nil;
      }
    });
    for (int i = 0; i < STEPS; i++) r->step[i] = like[i] < 0 ? nil : made[like[i]];
    r->dilate = made[STEPS]; r->splat = made[STEPS + 1]; r->forward = made[STEPS + 2]; r->unpack = made[STEPS + 3]; r->pair = made[STEPS + 4]; r->even = made[STEPS + 5]; r->made = made[STEPS + 6];
    BOOL bad = NO;
    for (int i = 0; i < PROGRAMS; i++) { bad |= like[i] == i && made[i] == nil; made[i] = nil; }
    free(made);
    int fresh = 0;
    for (int i = 0; i < PROGRAMS; i++) fresh += missed[i];
    if (!bad && fresh) {
      id<MTLBinaryArchive> to = [r->dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e]; BOOL ok = to != nil;
      for (int i = 0; ok && i < PROGRAMS; i++) if (like[i] == i) ok = [to addComputePipelineFunctionsWithDescriptor:how[i] error:&e];
      NSString *part = [kept.path stringByAppendingFormat:@".%d", getpid()];
      ok = ok && [to serializeToURL:[NSURL fileURLWithPath:part] error:&e] && rename(part.fileSystemRepresentation, kept.fileSystemRepresentation) == 0;
      fprintf(stderr, "[Redstone] %d GPU programs prepared, %s\n", fresh, ok ? "kept for the next time" : e.localizedDescription.UTF8String ?: "not kept");
    }
    for (int i = 0; i < PROGRAMS; i++) how[i] = nil;
    free(how); free(missed); free(like);
    if (bad) return NULL;
    if (less) {
      id<MTLLibrary> sl = ours ? [r->dev newLibraryWithURL:[NSURL fileURLWithPath:in_dir(root, @"redstone_small.metallib")] error:&e] : nil; id<MTLFunction> f = [sl newFunctionWithName:@"redstone_made_small"];
      r->made = f ? [r->dev newComputePipelineStateWithFunction:f error:&e] : nil;
      f = [sl newFunctionWithName:@"redstone_less"]; r->less = f ? [r->dev newComputePipelineStateWithFunction:f error:&e] : nil;
      if (!r->made || !r->less) { fprintf(stderr, "[Redstone] no last step for a smaller network: %s\n", ours ? e.localizedDescription.UTF8String ?: "?" : "the library is older"); return NULL; }
    }
    r->weights = [r->dev newBufferWithBytes:wd.bytes length:wd.length options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    r->sizes = [r->dev newBufferWithBytes:r->table.sizes length:sizeof r->table.sizes options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    r->numbers = [r->dev newBufferWithBytes:r->plan.change length:sizeof r->plan.change options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!r->weights || !r->sizes || !r->numbers) return NULL;
    [r->live addAllocation:r->weights]; [r->live addAllocation:r->sizes]; [r->live addAllocation:r->numbers];
    const int pair = r->plan.change[0].pair != 0;
    int ok = (r->scratch = buf(r, SCRATCH, MTLResourceStorageModePrivate)) != nil;
    for (int i = 0; i < RING; i++) ok &= (r->ring[i] = buf(r, sizeof(PerFrame), MTLResourceStorageModeShared)) != nil;
    for (int i = 0; i < 3; i++) ok &= (r->thrown[i] = buf(r, (size_t)r->sw * r->sh * 8, MTLResourceStorageModePrivate)) != nil;
    for (int i = 0; i < 2; i++) {
      ok &= (r->mv[i] = tex(r, MTLPixelFormatRG16Float, r->sw, r->sh)) != nil;
      ok &= (r->depth[i] = tex(r, MTLPixelFormatR32Float, r->sw, r->sh)) != nil;
      if (!pair) ok &= (r->flow[i] = tex(r, MTLPixelFormatRG16Float, nw / 8, nh / 8)) != nil;
    }
    const NSUInteger row = (NSUInteger)r->sw * 8, need = [r->dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRG32Uint];
    r->seen_as_is = ok && need && row % need == 0;
    if (pair) ok &= (r->flow[0] = tex(r, MTLPixelFormatRGBA16Float, nw / 8, nh / 8)) != nil && (r->moves = tex(r, MTLPixelFormatRGBA16Float, r->sw, r->sh)) != nil && (r->seen = tex(r, MTLPixelFormatR8Uint, r->sw, r->sh)) != nil;
    for (int i = 0; i < 2 && !pair; i++) {
      if (r->seen_as_is) {
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Uint width:r->sw height:r->sh mipmapped:NO];
        t.usage = MTLTextureUsageShaderRead; t.storageMode = MTLStorageModePrivate; t.hazardTrackingMode = MTLHazardTrackingModeUntracked;
        r->half_way[i] = [r->thrown[1 + i] newTextureWithDescriptor:t offset:0 bytesPerRow:row]; if (!r->half_way[i]) { r->seen_as_is = 0; i = -1; }
      } else ok &= (r->half_way[i] = tex(r, MTLPixelFormatRG32Uint, r->sw, r->sh)) != nil;
    }
    if (ours) ok &= (r->shares = tex(r, MTLPixelFormatRGBA16Float, r->table.sizes[90].x, r->table.sizes[90].y)) != nil;
    ok &= (r->ahead = tex(r, MTLPixelFormatRG16Float, r->sw, r->sh)) != nil && (r->none = tex(r, MTLPixelFormatRGBA8Unorm, 1, 1)) != nil;
    for (int i = 0; i < 2 && less; i++) ok &= (r->small[i] = tex(r, MTLPixelFormatBGRA8Unorm, nw, nh)) != nil;
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear; s.supportArgumentBuffers = YES;   // clamps at the edge
    for (int i = 0; i < 2; i++) r->mine[i] = [r->dev newFence];
    r->linear = [r->dev newSamplerStateWithDescriptor:s];
    MTL4ArgumentTableDescriptor *a = [MTL4ArgumentTableDescriptor new];
    a.maxBufferBindCount = 5; a.maxTextureBindCount = 11; a.maxSamplerStateBindCount = 1;
    r->args = [r->dev newArgumentTableWithDescriptor:a error:&e];
    if (!ok || !r->linear || !r->mine[0] || !r->mine[1] || !r->args) { fprintf(stderr, "[Redstone] no memory\n"); return NULL; }
    [r->live commit]; [r->live requestResidency];
    fprintf(stderr, "[Redstone] %ux%u, network %ux%u: ready, %.0f ms, %.0f MB\n", w, h, nw, nh, (CFAbsoluteTimeGetCurrent() - t0) * 1e3, r->live.allocatedSize / 1048576.0);
    return (void *)CFBridgingRetain(r);
  }
}
void xnRedstoneFree(void *h) { if (h) CFRelease(h); }

static simd_double4x4 to_double(const float m[16]) {
  simd_double4x4 r;
  for (int c = 0; c < 4; c++) r.columns[c] = simd_make_double4(m[c * 4], m[c * 4 + 1], m[c * 4 + 2], m[c * 4 + 3]);
  return r;
}
static simd_float4x4 to_float(simd_double4x4 m) {   // scaled: only ratios count, and the numbers of a far plane are large
  double big = 0;
  for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) big = fmax(big, fabs(m.columns[c][i]));
  const double k = big > 0 && isfinite(big) ? 1.0 / big : 1.0;
  simd_float4x4 r;
  for (int c = 0; c < 4; c++) r.columns[c] = simd_float(m.columns[c] * k);
  return r;
}
static uint64_t numbers_at(uint64_t base, uint32_t step) { return base + step * sizeof(Change) + offsetof(Change, numbers); }
static BOOL finite(simd_double4x4 m) { for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) if (!isfinite(m.columns[c][i])) return NO; return YES; }

int xnRedstoneEncode(void *handle, const XnRedstoneFrame *f) {
  XnRedstone *r = (__bridge XnRedstone *)handle;
  id<MTLTexture> color = (__bridge id<MTLTexture>)f->color, prev = (__bridge id<MTLTexture>)f->prev_color, depth = (__bridge id<MTLTexture>)f->depth, motion = (__bridge id<MTLTexture>)f->motion, out = (__bridge id<MTLTexture>)f->output;
  if (!r || !color || !prev || !depth || !motion || !out || color.width != r->w || color.height != r->h || out.width != r->w || out.height != r->h || prev.width != r->w || prev.height != r->h) return 0;
  // The encoder first: refused here, nothing of the history has moved.
  id<MTL4CommandBuffer> cmd = (__bridge id<MTL4CommandBuffer>)f->command_buffer;
  [cmd useResidencySet:r->live];
  id<MTL4ComputeCommandEncoder> e = [cmd computeCommandEncoder];
  if (!e) return 0;

  const BOOL begin = f->reset || !r->have;
  const int now = (int)(r->n & 1), before = now ^ 1;

  // clip space of the last picture to the one before it, and to this one
  const simd_double4x4 vp = f->cam_valid ? simd_mul(to_double(f->view_to_clip), to_double(f->world_to_view)) : matrix_identity_double4x4;
  Forward fw = {.to_cur = matrix_identity_float4x4, .to_prev2 = matrix_identity_float4x4, .out = {r->w, r->h}, .small = {r->sw, r->sh}};
  simd_double4x4 back = matrix_identity_double4x4; int back_ok = 0;
  if (!begin && f->cam_valid && r->cam_have[0]) {
    _Static_assert(sizeof r->vp == 16 * sizeof(double), "four columns without gaps");
    xn_fg_cam_move_anchor((double *)&r->vp, r->anchor, f->anchor);   // both cameras must count from the same point
    const simd_double4x4 to_cur = simd_mul(vp, simd_inverse(r->vp));
    back = simd_mul(r->vp, simd_inverse(vp)); back_ok = finite(back) && finite(to_cur);
    if (back_ok && r->cam_have[1]) { fw.to_cur = to_float(to_cur); fw.to_prev2 = to_float(r->back); fw.cam = 1; }
  }
  r->vp = vp; memcpy(r->anchor, f->anchor, sizeof r->anchor); r->cam_have[0] = f->cam_valid; r->back = back; r->cam_have[1] = back_ok;

  id<MTLBuffer> cb = r->ring[r->n % RING];
  PerFrame *p = cb.contents;
  p->frame = (FrameConst){.render = {(uint32_t)depth.width, (uint32_t)depth.height}, .display = {r->nw, r->nh}, .lum = {0, 1}, .rect_max = {1, 1}};
  const Move m = {.in = {(uint32_t)depth.width, (uint32_t)depth.height}, .out = {r->w, r->h}, .small = {r->sw, r->sh}, .reversed = f->depth_reversed != 0,
                  .mv_scale = {f->mv_x / (float)motion.width, f->mv_y / (float)motion.height}, .amount = 1, .sign = 1};
  p->move[0] = p->move[1] = p->move[2] = p->move[3] = m;
  p->move[1].amount = 1; p->move[2].amount = .5f; p->move[2].sign = -1; p->move[3].amount = .5f;
  p->fwd = fw;
  r->n++; r->have = 1;

  e.label = @"Redstone";
  id<MTL4ArgumentTable> a = r->args;
  if (f->wait) [e waitForFence:(__bridge id<MTLFence>)f->wait beforeEncoderStages:MTLStageDispatch | MTLStageBlit];
  const int q = r->used[0] && r->whose[0] != f->wait;
  if (r->used[q] && r->whose[q] == f->wait) [e waitForFence:r->mine[q] beforeEncoderStages:MTLStageDispatch | MTLStageBlit];
  r->whose[q] = f->wait; r->used[q] = 1;
  [e setArgumentTable:a];
  const MTLSize g8 = MTLSizeMake(8, 8, 1), small = MTLSizeMake((r->sw + 7) / 8, (r->sh + 7) / 8, 1);
  void (^barrier)(void) = ^{ [e barrierAfterEncoderStages:MTLStageDispatch | MTLStageBlit beforeEncoderStages:MTLStageDispatch | MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice]; };
  const uint64_t at = cb.gpuAddress, moves = at + offsetof(PerFrame, move);
  [a setSamplerState:r->linear.gpuResourceID atIndex:0];

  if (!begin) for (int i = 0; i < 3; i++) [e fillBuffer:r->thrown[i] range:NSMakeRange(0, r->thrown[i].length) value:0];
  [a setAddress:moves atIndex:0];
  [a setTexture:motion.gpuResourceID atIndex:0]; [a setTexture:depth.gpuResourceID atIndex:1]; [a setTexture:r->mv[now].gpuResourceID atIndex:2]; [a setTexture:r->depth[now].gpuResourceID atIndex:3];
  [e setComputePipelineState:r->dilate];
  [e dispatchThreadgroups:small threadsPerThreadgroup:g8];
  for (int i = 0; i < 2 && r->less && !begin; i++) {   // beside it
    [a setTexture:(i ? color : prev).gpuResourceID atIndex:0]; [a setTexture:r->small[i].gpuResourceID atIndex:1];
    [e setComputePipelineState:r->less]; [e dispatchThreadgroups:MTLSizeMake((r->nw + 7) / 8, (r->nh + 7) / 8, 1) threadsPerThreadgroup:g8];
  }
  if (!begin) {
    void (^throw_)(int, id<MTLTexture>, id<MTLTexture>, id<MTLBuffer>) = ^(int k, id<MTLTexture> v, id<MTLTexture> z, id<MTLBuffer> to) {
      [a setAddress:moves + (uint64_t)k * sizeof(Move) atIndex:0]; [a setAddress:to.gpuAddress atIndex:1];
      [a setTexture:v.gpuResourceID atIndex:0]; [a setTexture:z.gpuResourceID atIndex:1];
      [e setComputePipelineState:r->splat];
      [e dispatchThreadgroups:small threadsPerThreadgroup:g8];
    };
    barrier();
    throw_(1, r->mv[now], r->depth[now], r->thrown[0]);   // all the way back to the last picture
    throw_(3, r->mv[now], r->depth[now], r->thrown[2]);   // half the way back
    barrier();
    [a setAddress:at + offsetof(PerFrame, fwd) atIndex:0]; [a setAddress:r->thrown[0].gpuAddress atIndex:1];
    [a setTexture:r->mv[before].gpuResourceID atIndex:0]; [a setTexture:r->depth[before].gpuResourceID atIndex:1]; [a setTexture:r->ahead.gpuResourceID atIndex:2];
    [e setComputePipelineState:r->forward];
    [e dispatchThreadgroups:small threadsPerThreadgroup:g8];
    barrier();
    throw_(2, r->ahead, r->depth[before], r->thrown[1]);   // the last picture, half the way forward
    const int pair = r->plan.change[0].pair != 0;
    if (pair) {   // beside the first step of the network
      barrier();
      [e setComputePipelineState:r->pair];
      [a setAddress:moves atIndex:0]; [a setAddress:r->thrown[1].gpuAddress atIndex:1]; [a setAddress:r->thrown[2].gpuAddress atIndex:2];
      [a setTexture:r->moves.gpuResourceID atIndex:0]; [a setTexture:r->seen.gpuResourceID atIndex:1];
      [e dispatchThreadgroups:small threadsPerThreadgroup:g8];
    } else if (!r->seen_as_is) {
      barrier();
      [e setComputePipelineState:r->unpack];
      [a setAddress:moves atIndex:0];
      for (int i = 0; i < 2; i++) {
        [a setAddress:r->thrown[1 + i].gpuAddress atIndex:1]; [a setTexture:r->half_way[i].gpuResourceID atIndex:0];
        [e dispatchThreadgroups:small threadsPerThreadgroup:g8];
      }
    }
    [a setAddress:r->weights.gpuAddress atIndex:B_WEIGHTS]; [a setAddress:r->scratch.gpuAddress atIndex:B_SCRATCH];
    [a setAddress:at atIndex:B_FRAME]; [a setAddress:r->sizes.gpuAddress atIndex:B_SIZES];
    [a setTexture:(r->less ? r->small[0] : prev).gpuResourceID atIndex:1]; [a setTexture:(r->less ? r->small[1] : color).gpuResourceID atIndex:2];
    [a setTexture:(pair ? r->moves : r->half_way[0]).gpuResourceID atIndex:5]; [a setTexture:(pair ? r->seen : r->half_way[1]).gpuResourceID atIndex:6]; [a setTexture:r->none.gpuResourceID atIndex:7];
    id<MTLComputePipelineState> set = nil;
    for (uint32_t k = 0; k < r->plan.runs; k++) {
      const uint32_t i = r->plan.run[k].step; const U4 g = r->table.groups[i], l = r->table.local[i];
      if (!r->plan.run[k].beside && !(pair && k == 0)) barrier();
      if (r->plan.change[i].own != NO_SHARED) [a setAddress:numbers_at(r->numbers.gpuAddress, i) atIndex:B_NUMBERS];
      if (i == 151) { [a setTexture:r->flow[0].gpuResourceID atIndex:9]; if (!pair) [a setTexture:r->flow[1].gpuResourceID atIndex:10]; }
      if (i == 152) { [a setTexture:r->flow[0].gpuResourceID atIndex:3]; if (!pair) [a setTexture:r->flow[1].gpuResourceID atIndex:4]; [a setTexture:out.gpuResourceID atIndex:9]; }
      if (i == STEPS - 1 && r->made) {   // the network's shares without the comb, then the picture
        [a setTexture:r->shares.gpuResourceID atIndex:8]; [e setComputePipelineState:r->even];
        [e dispatchThreadgroups:MTLSizeMake((r->shares.width + 7) / 8, (r->shares.height + 7) / 8, 1) threadsPerThreadgroup:g8];
        barrier(); [a setTexture:prev.gpuResourceID atIndex:1]; [a setTexture:color.gpuResourceID atIndex:2]; [e setComputePipelineState:set = r->made]; [e dispatchThreadgroups:MTLSizeMake((r->w + 7) / 8, (r->h + 7) / 8, 1) threadsPerThreadgroup:g8];
        continue;
      }
      if (r->step[i] != set) [e setComputePipelineState:set = r->step[i]];
      [e dispatchThreadgroups:MTLSizeMake(g.x, g.y, g.z) threadsPerThreadgroup:MTLSizeMake(l.x, l.y, l.z)];
    }
  }
  [e updateFence:r->mine[q] afterEncoderStages:MTLStageDispatch | MTLStageBlit];
  if (f->update) [e updateFence:(__bridge id<MTLFence>)f->update afterEncoderStages:MTLStageDispatch | MTLStageBlit];
  [e endEncoding];
  return begin ? 2 : 1;
}
