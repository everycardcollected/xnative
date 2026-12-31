// replay.mm: runs the light steps recorded in a game again, outside it. GPU, seconds. Used by picture_check.py.
// Every line "= picture.key.number of the job.entry.part hash" is one output's content.
//   replay TAPE OUT KEY=LIBRARY[,GX,GY,GZ] ...   every recorded job whose key is named runs with that library; jobs not named keep what the game wrote
//   -f A:B only these pictures   -chain 0  feed every job the recorded inputs (default 1: what a changed job wrote is what the next one reads, by content)
//   -keep KEY:ENTRY,ENTRY..      write these outputs to OUT/<picture>.<key>.<entry>.<part>
// Prints for each job and output how many bytes differ from what the game wrote: with the game's own libraries this must be 0.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include <map>
#include <set>
#include <string>
#include <vector>
struct Entry { uint64_t va, id, meta; };
static id<MTLDevice> D; static std::string T;
static NSMutableDictionary<NSString *, NSData *> *now_;   // recorded content -> what the replay wrote in its place
static NSData *blob(NSArray *b, bool chain) {
  NSString *n = b[0]; if (chain && now_[n]) return now_[n];
  const uint64_t size = [b[1] unsignedLongLongValue]; NSString *p = [NSString stringWithFormat:@"%s/blobs/%@", T.c_str(), n]; NSData *raw = [NSData dataWithContentsOfFile:[p stringByAppendingString:@".raw"]]; if (raw) return raw;
  NSData *z = [NSData dataWithContentsOfFile:[p stringByAppendingString:@".z"]]; if (!z) { fprintf(stderr, "missing content %s\n", n.UTF8String); exit(2); }
  NSMutableData *o = [NSMutableData dataWithLength:size]; uLongf m = size; if (uncompress((Bytef *)o.mutableBytes, &m, (const Bytef *)z.bytes, z.length) != Z_OK || m != size) { fprintf(stderr, "bad content %s\n", n.UTF8String); exit(2); } return o;
}
static id<MTLSamplerState> samp(const uint32_t *w, bool cmp) {
  static const MTLSamplerAddressMode a[8] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeMirrorClampToEdge, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeClampToEdge};
  MTLSamplerDescriptor *s = [MTLSamplerDescriptor new]; s.sAddressMode = a[w[0] & 7]; s.tAddressMode = a[w[0] >> 3 & 7]; s.rAddressMode = a[w[0] >> 6 & 7];
  s.magFilter = w[2] >> 20 & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest; s.minFilter = w[2] >> 22 & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  const uint32_t mip = w[2] >> 26 & 3; s.mipFilter = mip == 2 ? MTLSamplerMipFilterLinear : mip == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterNotMipmapped;
  s.lodMinClamp = (w[1] & 4095) / 256.f; s.lodMaxClamp = (w[1] >> 12 & 4095) / 256.f; s.maxAnisotropy = (w[2] >> 21 | w[2] >> 23) & 1 ? 1u << MIN(w[0] >> 9 & 7, 4u) : 1u;
  if (cmp) s.compareFunction = (MTLCompareFunction)(w[0] >> 12 & 7);
  s.supportArgumentBuffers = YES; return [D newSamplerStateWithDescriptor:s];
}
static bool bc(unsigned f) { return f >= 130 && f <= 153; }
int main(int argc, char **argv) { @autoreleasepool {
  D = MTLCreateSystemDefaultDevice(); now_ = [NSMutableDictionary new]; T = argv[1]; const std::string O = argv[2]; bool chain = true; uint64_t A = 0, B = UINT64_MAX;
  std::string hkey; std::map<int, int> hist; std::map<int, NSData *> last; uint64_t lastf = 0;   // -hist KEY:TO<FROM,TO<FROM..: that job reads at entry TO what itself wrote at entry FROM one picture earlier, whatever was recorded
  struct Lib { id<MTLComputePipelineState> p; }; std::map<std::string, Lib> libs; std::map<std::string, std::set<int>> keep; [[NSFileManager defaultManager] createDirectoryAtPath:@(O.c_str()) withIntermediateDirectories:YES attributes:nil error:nil];
  for (int i = 3; i < argc; i++) { std::string a = argv[i];
    if (a == "-chain") { chain = atoi(argv[++i]); continue; }
    if (a == "-f") { sscanf(argv[++i], "%llu:%llu", &A, &B); continue; }
    if (a == "-hist") { std::string k = argv[++i]; char *e = (char *)k.c_str() + k.find(':'); hkey = k.substr(0, k.find(':')); while (*e) { const int to = (int)strtol(e + 1, &e, 10), from = (int)strtol(e + 1, &e, 10); hist[to] = from; } continue; }
    if (a == "-keep") { std::string k = argv[++i]; char *e = (char *)k.c_str() + k.find(':'); while (*e) keep[k.substr(0, k.find(':'))].insert((int)strtol(e + 1, &e, 10)); continue; }
    const size_t q = a.find('='); NSError *x = nil; id<MTLLibrary> l = [D newLibraryWithURL:[NSURL fileURLWithPath:@(a.substr(q + 1).c_str())] error:&x]; id<MTLFunction> f = [l newFunctionWithName:l.functionNames.firstObject];
    id<MTLComputePipelineState> p = f ? [D newComputePipelineStateWithFunction:f error:&x] : nil; if (!p) { fprintf(stderr, "%s: %s\n", a.c_str(), x.localizedDescription.UTF8String); return 1; } libs[a.substr(0, q)] = {p};
  }
  NSMutableArray *jobs = [NSMutableArray new]; for (NSString *l in [[NSString stringWithContentsOfFile:@((T + "/index.jsonl").c_str()) encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"]) if (l.length) { NSError *x = nil; id j = [NSJSONSerialization JSONObjectWithData:[l dataUsingEncoding:NSUTF8StringEncoding] options:0 error:&x]; if (!j) { fprintf(stderr, "bad line: %s\n", x.localizedDescription.UTF8String); return 1; } [jobs addObject:j]; }
  [jobs sortUsingDescriptors:@[[NSSortDescriptor sortDescriptorWithKey:@"f" ascending:YES], [NSSortDescriptor sortDescriptorWithKey:@"seq" ascending:YES]]];
  id<MTLCommandQueue> q = [D newCommandQueue]; uint64_t bad = 0, good = 0;
  for (NSDictionary *j in jobs) @autoreleasepool {
    const uint64_t f = [j[@"f"] unsignedLongLongValue]; if (f < A || f > B || ![j[@"what"] isEqual:@"cs"]) continue;
    NSString *key = j[@"key"]; auto it = libs.find(key.UTF8String); if (it == libs.end()) continue;
    NSArray *b = j[@"blobs"], *res = j[@"res"], *sm = j[@"samp"]; NSMutableArray *live = [NSMutableArray new], *tx = [NSMutableArray new]; std::vector<Entry> h(res.count + 1), sh(sm.count + 1);
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder]; std::map<int, id> obj; std::map<std::string, id<MTLTexture>> shared;   // one texture bound twice stays one
    for (NSDictionary *r in res) {
      const int i = [r[@"i"] intValue]; if (r[@"none"]) { h[i] = {0, 0, [r[@"meta"] unsignedLongLongValue]}; if (![r[@"none"] isEqual:@"null"] && ![r[@"none"] isEqual:@"no bytes"]) fprintf(stderr, "f%llu %s entry %d: %s\n", f, key.UTF8String, i, [r[@"none"] UTF8String]); continue; }
      const NSUInteger p0 = [r[@"part"] unsignedIntegerValue];
      if (r[@"va"]) { NSData *d = blob(b[p0], chain); id<MTLBuffer> u = [D newBufferWithLength:d.length + 256 options:MTLResourceStorageModeShared]; memcpy(u.contents, d.bytes, d.length); [live addObject:u]; obj[i] = u; h[i] = {u.gpuAddress, 0, [r[@"meta"] unsignedLongLongValue]}; continue; }
      unsigned fmt = [r[@"fmt"] unsignedIntValue]; if (fmt == 260) fmt = 252; if (fmt == 261) fmt = 13; NSArray *sz = r[@"size"], *sw = r[@"swizzle"];
      MTLTextureDescriptor *t = [MTLTextureDescriptor new]; t.pixelFormat = (MTLPixelFormat)fmt; t.textureType = (MTLTextureType)[r[@"type"] unsignedIntValue]; t.width = [sz[0] unsignedIntegerValue]; t.height = [sz[1] unsignedIntegerValue]; t.depth = [sz[2] unsignedIntegerValue]; t.mipmapLevelCount = [r[@"levels"] unsignedIntegerValue]; t.arrayLength = [r[@"slices"] unsignedIntegerValue]; t.storageMode = MTLStorageModePrivate;
      t.usage = MTLTextureUsageShaderRead | ([r[@"kind"] intValue] == 2 ? MTLTextureUsageShaderWrite | (fmt == 53 ? MTLTextureUsageShaderAtomic : 0) : 0) | MTLTextureUsagePixelFormatView;
      std::string sk = [NSString stringWithFormat:@"%@.%lu.%lu.%lu.%lu.%lu.%lu", r[@"root"], (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth, (unsigned long)t.mipmapLevelCount, (unsigned long)t.arrayLength, (unsigned long)t.textureType].UTF8String;
      bool twice = false; for (NSDictionary *o in res) twice |= o != r && o[@"root"] && [o[@"root"] isEqual:r[@"root"]] && ([o[@"kind"] intValue] == 2 || [r[@"kind"] intValue] == 2);
      const bool depth = fmt >= 250 && fmt <= 262; if (twice && !depth) t.usage |= MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
      if (twice && !depth && shared.count(sk)) { id<MTLTexture> y = shared[sk]; if (y.pixelFormat != t.pixelFormat) y = [y newTextureViewWithPixelFormat:t.pixelFormat]; if (!y) { fprintf(stderr, "no view\n"); return 1; } obj[i] = y; [tx addObject:y]; h[i] = {0, y.gpuResourceID._impl, 0}; continue; }
      id<MTLTexture> x = [D newTextureWithDescriptor:t]; if (twice && !depth) shared[sk] = x; if (!x) { fprintf(stderr, "no texture\n"); return 1; }
      const unsigned faces = t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1, sl = (unsigned)t.arrayLength * faces, parts = [r[@"parts"] unsignedIntValue];
      for (unsigned p = 0; p < parts; p++) { const unsigned l = p / sl, s = p % sl; const NSUInteger w = MAX(t.width >> l, 1ul), hh = MAX(t.height >> l, 1ul), dd = t.textureType == MTLTextureType3D ? MAX(t.depth >> l, 1ul) : 1, rows = bc(fmt) ? (hh + 3) / 4 : hh; NSData *d = blob(b[p0 + p], chain); if (hkey == key.UTF8String && hist.count(i) && lastf + 1 == f && last.count(hist[i])) d = last[hist[i]]; id<MTLBuffer> u = [D newBufferWithBytes:d.bytes length:d.length options:MTLResourceStorageModeShared];
        [bl copyFromBuffer:u sourceOffset:0 sourceBytesPerRow:d.length / dd / rows sourceBytesPerImage:d.length / dd sourceSize:MTLSizeMake(w, hh, dd) toTexture:x destinationSlice:s destinationLevel:l destinationOrigin:MTLOriginMake(0, 0, 0)]; }
      obj[i] = x; [tx addObject:x]; id<MTLTexture> v = x; const unsigned z[4] = {[sw[0] unsignedIntValue], [sw[1] unsignedIntValue], [sw[2] unsignedIntValue], [sw[3] unsignedIntValue]};
      if (z[0] != 2 || z[1] != 3 || z[2] != 4 || z[3] != 5) { v = [x newTextureViewWithPixelFormat:x.pixelFormat textureType:x.textureType levels:NSMakeRange(0, t.mipmapLevelCount) slices:NSMakeRange(0, sl) swizzle:MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)z[0], (MTLTextureSwizzle)z[1], (MTLTextureSwizzle)z[2], (MTLTextureSwizzle)z[3])]; [tx addObject:v]; }
      h[i] = {0, v.gpuResourceID._impl, 0};
    }
    [bl endEncoding]; for (NSUInteger i = 0; i < sm.count; i++) { uint32_t w[4]; for (int k = 0; k < 4; k++) w[k] = [sm[i][@"w"][(NSUInteger)k] unsignedIntValue]; id<MTLSamplerState> s = samp(w, [sm[i][@"cmp"] boolValue]); [live addObject:s]; sh[i] = {s.gpuResourceID._impl, 0, [sm[i][@"bias"] unsignedLongLongValue]}; }
    MTLSize n = MTLSizeMake([j[@"groups"][0] unsignedIntegerValue], [j[@"groups"][1] unsignedIntegerValue], [j[@"groups"][2] unsignedIntegerValue]); const MTLSize g = MTLSizeMake([j[@"threads"][0] unsignedIntegerValue], [j[@"threads"][1] unsignedIntegerValue], [j[@"threads"][2] unsignedIntegerValue]);
    if ([j[@"indirect"] intValue]) { const uint32_t *a = (const uint32_t *)blob(b[0], false).bytes; n = MTLSizeMake(a[0], a[1], a[2]); }
    id<MTLBuffer> hb = [D newBufferWithBytes:h.data() length:h.size() * 24 options:MTLResourceStorageModeShared], sb = [D newBufferWithBytes:sh.data() length:sh.size() * 24 options:MTLResourceStorageModeShared], tb = [D newBufferWithLength:64 options:MTLResourceStorageModeShared];
    if (n.width && n.height && n.depth) {
      id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder]; [e setComputePipelineState:it->second.p]; [e setBuffer:hb offset:0 atIndex:0]; [e setBuffer:sb offset:0 atIndex:1]; [e setBuffer:tb offset:0 atIndex:2];
      for (id x in live) if ([x conformsToProtocol:@protocol(MTLBuffer)]) [e useResource:x usage:MTLResourceUsageRead | MTLResourceUsageWrite];
      for (id<MTLTexture> x in tx) [e useResource:x usage:x.usage & MTLTextureUsageShaderWrite ? MTLResourceUsageRead | MTLResourceUsageWrite : MTLResourceUsageRead];
      [e dispatchThreadgroups:n threadsPerThreadgroup:g]; [e endEncoding];
    }
    bl = [cb blitCommandEncoder]; struct Out { int entry; unsigned part; NSArray *was; id<MTLBuffer> is; uint64_t n; }; std::vector<Out> outs;
    for (NSArray *a in j[@"after"]) { const int i = [a[0] intValue]; const unsigned p0 = [a[1] unsignedIntValue], m = [a[2] unsignedIntValue];
      if ([obj[i] conformsToProtocol:@protocol(MTLBuffer)]) { outs.push_back({i, 0, b[p0], obj[i], [b[p0][1] unsignedLongLongValue]}); continue; }
      id<MTLTexture> x = obj[i]; const unsigned sl = (unsigned)x.arrayLength * (x.textureType == MTLTextureTypeCube ? 6 : 1);
      for (unsigned p = 0; p < m; p++) { const unsigned l = p / sl, s = p % sl; const NSUInteger w = MAX(x.width >> l, 1ul), hh = MAX(x.height >> l, 1ul), dd = x.textureType == MTLTextureType3D ? MAX(x.depth >> l, 1ul) : 1; const uint64_t bytes = [b[p0 + p][1] unsignedLongLongValue]; id<MTLBuffer> u = [D newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        [bl copyFromTexture:x sourceSlice:s sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, hh, dd) toBuffer:u destinationOffset:0 destinationBytesPerRow:bytes / dd / hh destinationBytesPerImage:bytes / dd]; outs.push_back({i, p, b[p0 + p], u, bytes}); } }
    [bl endEncoding]; [cb commit]; [cb waitUntilCompleted]; if (cb.error) { fprintf(stderr, "f%llu %s: %s\n", f, key.UTF8String, cb.error.localizedDescription.UTF8String); return 3; }
    printf("f%llu %s groups %lu,%lu,%lu:", f, key.UTF8String, (unsigned long)n.width, (unsigned long)n.height, (unsigned long)n.depth);
    if (hkey == key.UTF8String) { lastf = f; for (auto &x : hist) for (auto &o : outs) if (o.entry == x.second && !o.part) last[x.second] = [NSData dataWithBytes:o.is.contents length:o.n]; }
    std::string sums; for (auto &o : outs) { unsigned char h[32]; CC_SHA256(o.is.contents, (CC_LONG)o.n, h); sums += [NSString stringWithFormat:@"= %llu.%@.%@.%d.%u %02x%02x%02x%02x%02x%02x%02x%02x\n", f, key, j[@"seq"], o.entry, o.part, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]].UTF8String; }
    for (auto &o : outs) {
      NSData *was = blob(o.was, false); const uint8_t *x = (const uint8_t *)was.bytes, *y = (const uint8_t *)o.is.contents; uint64_t d = 0; if (memcmp(x, y, o.n)) for (uint64_t k = 0; k < o.n; k++) d += x[k] != y[k];
      if (d) { bad++; printf(" %d.%u %llu of %llu", o.entry, o.part, d, o.n); if (chain) now_[o.was[0]] = [NSData dataWithBytes:y length:o.n]; } else good++;
      auto k = keep.find(key.UTF8String); if (k != keep.end() && k->second.count(o.entry) && !o.part) [[NSData dataWithBytesNoCopy:(void *)y length:o.n freeWhenDone:NO] writeToFile:[NSString stringWithFormat:@"%s/%llu.%@.%d", O.c_str(), f, key, o.entry] atomically:NO];
    }
    printf("\n%s", sums.c_str());
  }
  printf("outputs the same %llu, different %llu\n", good, bad); return 0;
} }
