// middle.m: how close are Redstone's made pictures to REAL ones? middle FOLDER NET[,NET...] OUTFOLDER: for every run of five pictures in a row in FOLDER (run_f*.txt, XNATIVE_FG_DUMP_RUN=5)
// the pair (first, third) and then (third, fifth) goes through the network, with the movement of two pictures added up; the made picture then belongs where the fourth one is, which is real.
// Writes made_f<fourth>_<net>.bin (BGRA8). NET: the network's height, 0 for the picture's own. The movement is twice that of play, so all errors are larger than in play, for every NET alike.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "exec_redstone.h"
#define CHECK(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "middle: %d: %s\n", __LINE__, #__VA_ARGS__); exit(1); } } while (0)
typedef struct { uint32_t w, h, iw, ih; float mx, my; int rev, cam, fmt; float w2v[16], v2c[16]; double anchor[3]; } Info;
static NSString *D;
static int info(unsigned long long f, Info *o) {
  FILE *t = fopen([D stringByAppendingFormat:@"/run_f%llu.txt", f].fileSystemRepresentation, "r"); if (!t) return 0;
  int ok = fscanf(t, "%u %u %u %u %f %f %d %d %d", &o->w, &o->h, &o->iw, &o->ih, &o->mx, &o->my, &o->rev, &o->cam, &o->fmt) == 9;
  for (int i = 0; i < 32; i++) ok &= fscanf(t, "%f", i < 16 ? &o->w2v[i] : &o->v2c[i - 16]) == 1;
  ok &= fscanf(t, "%lf %lf %lf", o->anchor, o->anchor + 1, o->anchor + 2) == 3; fclose(t); return ok;
}
static NSData *part(unsigned long long f, const char *n) { return [NSData dataWithContentsOfFile:[D stringByAppendingFormat:@"/run_f%llu_%s.bin", f, n]]; }
static id<MTLTexture> tex(id<MTLDevice> d, MTLPixelFormat f, uint32_t w, uint32_t h, NSData *from, uint32_t texel) {
  MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  t.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; t.storageMode = MTLStorageModeShared; id<MTLTexture> x = [d newTextureWithDescriptor:t]; CHECK(x);
  if (from) { CHECK(from.length == (size_t)w * h * texel); [x replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:from.bytes bytesPerRow:w * texel]; }
  return x;
}
static NSData *two(NSData *now, NSData *before, const Info *i) {   // this picture's place two pictures ago: its movement, and that of the place it lands on
  NSMutableData *o = [NSMutableData dataWithLength:now.length]; const __fp16 *a = now.bytes, *b = before.bytes; __fp16 *c = o.mutableBytes; const int w = (int)i->iw, h = (int)i->ih;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    const int k = (y * w + x) * 2; const float dx = a[k] * i->mx, dy = a[k + 1] * i->my; const int X = MAX(0, MIN(w - 1, (int)lrintf(x + dx))), Y = MAX(0, MIN(h - 1, (int)lrintf(y + dy))), q = (Y * w + X) * 2;
    c[k] = a[k] + b[q]; c[k + 1] = a[k + 1] + b[q + 1];
  }
  return o;
}
int main(int argc, char **argv) {
  @autoreleasepool {
    CHECK(argc == 4); D = @(argv[1]); id<MTLDevice> d = MTLCreateSystemDefaultDevice(); CHECK(d);
    NSMutableArray<NSNumber *> *all = [NSMutableArray array];
    for (NSString *n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:D error:nil]) { unsigned long long f; if ([n hasSuffix:@".txt"] && sscanf(n.UTF8String, "run_f%llu", &f) == 1) [all addObject:@(f)]; }
    [all sortUsingSelector:@selector(compare:)]; NSSet *have = [NSSet setWithArray:all];
    id<MTL4CommandQueue> q = [d newMTL4CommandQueue]; id<MTL4CommandBuffer> cb = [d newCommandBuffer]; id<MTL4CommandAllocator> al = [d newCommandAllocator]; id<MTLSharedEvent> ev = [d newSharedEvent]; uint64_t turn = 0;
    for (NSString *ns in [@(argv[2]) componentsSeparatedByString:@","]) {
      const uint32_t net = (uint32_t)ns.intValue; void *r = NULL; unsigned long long last = 0; int runs = 0;
      for (NSNumber *n in all) @autoreleasepool {
        const unsigned long long f = n.unsignedLongLongValue; int whole = f > last; for (int k = 1; k < 5; k++) whole &= [have containsObject:@(f + (uint64_t)k)];
        if (!whole) continue;
        last = f + 4; Info i[5]; for (int k = 0; k < 5; k++) CHECK(info(f + k, &i[k]) && i[k].fmt == 1);
        if (!r) { r = xnRedstoneCreateNet((__bridge void *)d, i[0].w, i[0].h, net); CHECK(r); }
        id<MTLTexture> o = tex(d, MTLPixelFormatBGRA8Unorm, i[0].w, i[0].h, nil, 4);
        for (int s = 0; s < 3; s++) {
          const int k = s * 2, b = s ? k - 2 : 0; const Info *n = &i[k];
          id<MTLTexture> c = tex(d, MTLPixelFormatBGRA8Unorm, n->w, n->h, part(f + k, "cur_bgra8"), 4), p = tex(d, MTLPixelFormatBGRA8Unorm, n->w, n->h, part(f + b, "cur_bgra8"), 4), z = tex(d, MTLPixelFormatR32Float, n->iw, n->ih, part(f + k, "depth_r32f"), 4);
          id<MTLTexture> m = tex(d, MTLPixelFormatRG16Float, n->iw, n->ih, k ? two(part(f + k, "motion_rg16f"), part(f + k - 1, "motion_rg16f"), n) : part(f, "motion_rg16f"), 4);
          id<MTLResidencySet> rs = [d newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil]; for (id<MTLTexture> t in @[c, p, z, m, o]) [rs addAllocation:t]; [rs commit]; [q addResidencySet:rs];
          XnRedstoneFrame x = {.command_buffer = (__bridge void *)cb, .color = (__bridge void *)c, .prev_color = (__bridge void *)p, .depth = (__bridge void *)z, .motion = (__bridge void *)m, .output = (__bridge void *)o,
            .mv_x = n->mx, .mv_y = n->my, .depth_reversed = n->rev, .reset = !s, .cam_valid = n->cam};
          memcpy(x.world_to_view, n->w2v, 64); memcpy(x.view_to_clip, n->v2c, 64); memcpy(x.anchor, n->anchor, 24);
          [al reset]; [cb beginCommandBufferWithAllocator:al]; CHECK(xnRedstoneEncode(r, &x) == (s ? 1 : 2)); [cb endCommandBuffer];
          MTL4CommitOptions *co = [MTL4CommitOptions new]; dispatch_semaphore_t done = dispatch_semaphore_create(0); __block NSError *fault = nil;
          [co addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { fault = fb.error; dispatch_semaphore_signal(done); }];
          [q commit:&cb count:1 options:co]; [q signalEvent:ev value:++turn]; CHECK([ev waitUntilSignaledValue:turn timeoutMS:20000]); CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20000000000ll)));
          [q removeResidencySet:rs];
          if (fault) { fprintf(stderr, "middle: %s\n", fault.localizedDescription.UTF8String); return 1; }
        }
        NSMutableData *out = [NSMutableData dataWithLength:(size_t)i[0].w * i[0].h * 4]; [o getBytes:out.mutableBytes bytesPerRow:i[0].w * 4 fromRegion:MTLRegionMake2D(0, 0, i[0].w, i[0].h) mipmapLevel:0];
        CHECK([out writeToFile:[NSString stringWithFormat:@"%s/made_f%llu_%u.bin", argv[3], f + 3, net] atomically:NO]); runs++;
      }
      printf("network %u: %d pictures made\n", net, runs); fflush(stdout); xnRedstoneFree(r); CHECK(runs);
    }
  }
  return 0;
}
